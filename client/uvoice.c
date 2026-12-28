/* Kodiak client: voice over UDP (see uvoice.h, and "Voice over UDP" in doc/PROTOCOL.md). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <openssl/evp.h>
#include "uvoice.h"

static int fd = -1;
static uint8_t id[8], key[32];
static uint64_t sent, top, window;
static uint16_t seq;
static double heard_at, pinged_at;

static double mono(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static void be64(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; i++)
        p[i] = (uint8_t)(v >> (56 - 8 * i));
}

static int box(int enc, uint64_t ctr, const uint8_t head[16], const uint8_t *in, int len, uint8_t *out, uint8_t *tag)
{
    uint8_t nonce[12] = { enc ? 0 : 1 };
    int n = 0, f = 0;
    be64(nonce + 4, ctr);
    EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
    int ok = c && EVP_CipherInit_ex(c, EVP_chacha20_poly1305(), NULL, key, nonce, enc) == 1
        && (enc || EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_AEAD_SET_TAG, 16, tag) == 1)
        && EVP_CipherUpdate(c, NULL, &n, head, 16) == 1 && EVP_CipherUpdate(c, out, &n, in, len) == 1
        && EVP_CipherFinal_ex(c, out + n, &f) == 1
        && (!enc || EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_AEAD_GET_TAG, 16, tag) == 1);
    EVP_CIPHER_CTX_free(c);
    return ok;
}

static int packet(const uint8_t *plain, int len)
{
    uint8_t p[1500];
    if (fd < 0 || len > 1400)
        return -1;
    memcpy(p, id, 8);
    be64(p + 8, ++sent);
    if (!box(1, sent, p, plain, len, p + 16, p + 16 + len))
        return -1;
    return send(fd, p, (size_t)len + 32, 0) == len + 32 ? 0 : -1;
}

int uvoice_open(Conn *c, int port, const uint8_t new_id[8], const uint8_t new_key[32])
{
    struct sockaddr_storage to;
    socklen_t tl = sizeof to;
    uvoice_close();
    /* the same address the normal connection reached */
    if (getpeername(conn_fd(c), (struct sockaddr *)&to, &tl))
        return -1;
    if (to.ss_family == AF_INET)
        ((struct sockaddr_in *)&to)->sin_port = htons((uint16_t)port);
    else if (to.ss_family == AF_INET6)
        ((struct sockaddr_in6 *)&to)->sin6_port = htons((uint16_t)port);
    else
        return -1;
    fd = socket(to.ss_family, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd >= 0 && connect(fd, (struct sockaddr *)&to, tl)) {
        close(fd);
        fd = -1;
    }
    memcpy(id, new_id, 8);
    memcpy(key, new_key, 32);
    sent = top = window = 0;
    heard_at = pinged_at = 0;
    uvoice_tick();
    return fd;
}

void uvoice_close(void)
{
    if (fd >= 0)
        close(fd);
    fd = -1;
    OPENSSL_cleanse(key, sizeof key);
}

int uvoice_fd(void) { return fd; }
int uvoice_live(void) { return fd >= 0 && heard_at > 0 && mono() - heard_at < 8; }

void uvoice_tick(void)
{
    static const uint8_t ping[8];
    if (fd >= 0 && mono() - pinged_at > 2.5) {
        pinged_at = mono();
        packet(ping, sizeof ping);
    }
}

int uvoice_send(int private_, uint32_t target, const uint8_t *audio, int len)
{
    uint8_t p[1400];
    if (!uvoice_live() || len < 1 || len > 1290)
        return -1;
    p[0] = private_ ? 3 : 2;
    for (int i = 0; i < 4; i++)
        p[1 + i] = (uint8_t)(target >> (24 - 8 * i));
    seq++;
    p[5] = (uint8_t)(seq >> 8);
    p[6] = (uint8_t)seq;
    memcpy(p + 7, audio, (size_t)len);
    return packet(p, len + 7);
}

void uvoice_read(void (*heard)(uint32_t room, uint32_t user, const uint8_t *audio, int len, int seq))
{
    uint8_t p[2048], plain[2048];
    for (int k = 0; fd >= 0 && k < 200; k++) {
        ssize_t n = recv(fd, p, sizeof p, 0);
        if (n < 0 && errno == ECONNREFUSED)
            continue;                            /* an old "port closed" answer; the next read clears it */
        if (n <= 0)
            break;
        if (n < 32 + 11 || memcmp(p, id, 8))
            continue;
        uint64_t ctr = rd64(p + 8);
        if (!ctr || (ctr <= top && (top - ctr >= 64 || (window >> (top - ctr) & 1))))
            continue;                            /* seen before */
        int len = (int)n - 32;
        if (!box(0, ctr, p, p + 16, len, plain, p + 16 + len))
            continue;
        if (ctr > top) {
            window = ctr - top >= 64 ? 1 : window << (ctr - top) | 1;
            top = ctr;
        } else
            window |= 1ull << (top - ctr);
        heard_at = mono();
        if ((plain[0] == 2 || plain[0] == 3) && len > 11)
            heard(plain[0] == 2 ? rd32(plain + 1) : 0, rd32(plain + 5), plain + 11, len - 11, rd16(plain + 9));
    }
}
