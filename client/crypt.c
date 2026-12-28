/* Kodiak client: keys and encrypted private messages (see crypt.h).
 *
 * A sealed message is
 *     1 (version) | a fresh public key E | ChaCha20-Poly1305 text and tag
 * under a key made (HKDF-SHA256) from two Diffie-Hellman results: E with the
 * reader's key, which hides the text, and the writer's own key with the
 * reader's, which proves who wrote it. The text starts with the time it was
 * written and is padded, so its exact length does not show. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <openssl/evp.h>
#include <openssl/kdf.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include "crypt.h"

static uint8_t master[64];                   /* 32 for signing, 32 the message keys come from */
static uint8_t sign_pub[32], box_priv[32], box_pub[32];
static int ready, have_server;
static char idpath[1100];

static void config_file(char *out, size_t n, const char *name)
{
    char dir[1024], *slash;
    const char *cfg = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
    if (cfg && *cfg)
        snprintf(dir, sizeof dir, "%s/kodiak", cfg);
    else
        snprintf(dir, sizeof dir, "%s/.config/kodiak", home ? home : ".");
    snprintf(out, n, "%s/%s", dir, name);
    if ((slash = strrchr(dir, '/'))) {
        *slash = 0;
        mkdir(dir, 0700);
        *slash = '/';
    }
    mkdir(dir, 0700);
}

static int pub_of(int type, const uint8_t priv[32], uint8_t pub[32])
{
    size_t l = 32;
    EVP_PKEY *k = EVP_PKEY_new_raw_private_key(type, NULL, priv, 32);
    int ok = k && EVP_PKEY_get_raw_public_key(k, pub, &l) == 1 && l == 32;
    EVP_PKEY_free(k);
    return ok;
}

static int hkdf(const uint8_t *secret, size_t slen, const uint8_t *info, size_t ilen, uint8_t out[32])
{
    size_t l = 32;
    EVP_PKEY_CTX *c = EVP_PKEY_CTX_new_id(EVP_PKEY_HKDF, NULL);
    int ok = c && EVP_PKEY_derive_init(c) > 0 && EVP_PKEY_CTX_set_hkdf_md(c, EVP_sha256()) > 0
        && EVP_PKEY_CTX_set1_hkdf_salt(c, (const unsigned char *)"kodiak", 6) > 0
        && EVP_PKEY_CTX_set1_hkdf_key(c, secret, (int)slen) > 0
        && EVP_PKEY_CTX_add1_hkdf_info(c, info, (int)ilen) > 0 && EVP_PKEY_derive(c, out, &l) > 0 && l == 32;
    EVP_PKEY_CTX_free(c);
    return ok;
}

static int dh(const uint8_t priv[32], const uint8_t pub[32], uint8_t out[32])
{
    size_t l = 32;
    EVP_PKEY *k = EVP_PKEY_new_raw_private_key(EVP_PKEY_X25519, NULL, priv, 32);
    EVP_PKEY *p = EVP_PKEY_new_raw_public_key(EVP_PKEY_X25519, NULL, pub, 32);
    EVP_PKEY_CTX *c = k ? EVP_PKEY_CTX_new(k, NULL) : NULL;
    /* derive fails by itself on the few public keys that would give away a constant result */
    int ok = c && p && EVP_PKEY_derive_init(c) > 0 && EVP_PKEY_derive_set_peer(c, p) > 0 && EVP_PKEY_derive(c, out, &l) > 0;
    EVP_PKEY_CTX_free(c);
    EVP_PKEY_free(k);
    EVP_PKEY_free(p);
    return ok;
}

int crypt_init(char *err, size_t errlen)
{
    if (ready)
        return 0;
    config_file(idpath, sizeof idpath, "identity");
    int fd = open(idpath, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0 && errno == ENOENT) {
        /* made complete under another name first: two Kodiaks starting
         * together then agree on one identity instead of each having half */
        char tmp[1150];
        snprintf(tmp, sizeof tmp, "%s.%d", idpath, (int)getpid());
        fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd < 0 || RAND_bytes(master, 64) != 1 || write(fd, master, 64) != 64 || fsync(fd)) {
            snprintf(err, errlen, "Could not make %s: %s", idpath, strerror(errno));
            if (fd >= 0) {
                close(fd);
                unlink(tmp);
            }
            return -1;
        }
        close(fd);
        if (link(tmp, idpath) && errno != EEXIST) {
            snprintf(err, errlen, "Could not make %s: %s", idpath, strerror(errno));
            unlink(tmp);
            return -1;
        }
        unlink(tmp);
        fd = open(idpath, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    }
    struct stat sb;
    if (fd < 0 || fstat(fd, &sb) || sb.st_size != 64 || read(fd, master, 64) != 64) {
        snprintf(err, errlen, "%s cannot be read as a Kodiak identity.", idpath);
        if (fd >= 0)
            close(fd);
        return -1;
    }
    close(fd);
    if (sb.st_mode & 077)
        chmod(idpath, 0600);
    if (!pub_of(EVP_PKEY_ED25519, master, sign_pub)) {
        snprintf(err, errlen, "This computer's OpenSSL cannot use Kodiak's keys.");
        return -1;
    }
    ready = 1;
    return 0;
}

const char *crypt_path(void) { return idpath; }
const uint8_t *crypt_signkey(void) { return ready ? sign_pub : NULL; }
const uint8_t *crypt_pubkey(void) { return have_server ? box_pub : NULL; }

void crypt_use_server(const uint8_t fp[32])
{
    uint8_t info[11 + 32];
    memcpy(info, "kodiak-box-", 11);
    memcpy(info + 11, fp, 32);
    have_server = ready && hkdf(master + 32, 32, info, sizeof info, box_priv) && pub_of(EVP_PKEY_X25519, box_priv, box_pub);
}

int crypt_login(Conn *c, Buf *b, const char *login)
{
    uint8_t msg[15 + 32 + 256], sig[64];
    size_t l = strlen(login), sl = 64;
    if (!ready || l > 255)
        return -1;
    memcpy(msg, "kodiak-login-1", 15);           /* with its closing zero */
    if (conn_binding(c, msg + 15))
        return -1;
    memcpy(msg + 47, login, l);
    for (size_t i = 47; i < 47 + l; i++)         /* the server compares names in lower case */
        if (msg[i] >= 'A' && msg[i] <= 'Z')
            msg[i] = (uint8_t)(msg[i] + 32);
    EVP_PKEY *k = EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, NULL, master, 32);
    EVP_MD_CTX *m = EVP_MD_CTX_new();
    int ok = k && m && EVP_DigestSignInit(m, NULL, NULL, NULL, k) == 1 && EVP_DigestSign(m, sig, &sl, msg, 47 + l) == 1;
    EVP_MD_CTX_free(m);
    EVP_PKEY_free(k);
    if (!ok)
        return -1;
    msg_put(b, F_SIGN_KEY, sign_pub, 32);
    msg_put(b, F_SIGNATURE, sig, 64);
    return 0;
}

/* The key for one message, from both Diffie-Hellman results and everyone's public keys. */
static int message_key(const uint8_t a[32], const uint8_t b[32], const uint8_t e[32], const uint8_t from[32], const uint8_t to[32], uint8_t out[32])
{
    uint8_t secret[64], info[11 + 96];
    memcpy(secret, a, 32);
    memcpy(secret + 32, b, 32);
    memcpy(info, "kodiak-pm-1", 11);
    memcpy(info + 11, e, 32);
    memcpy(info + 43, from, 32);
    memcpy(info + 75, to, 32);
    int ok = hkdf(secret, 64, info, sizeof info, out);
    OPENSSL_cleanse(secret, sizeof secret);
    return ok;
}

/* The key is used for this one message only, so the nonce can be fixed. */
static int cipher(int enc, const uint8_t key[32], const uint8_t *in, int len, uint8_t *out, uint8_t tag[16])
{
    static const uint8_t nonce[12];
    int n = 0, f = 0;
    EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
    int ok = c && EVP_CipherInit_ex(c, EVP_chacha20_poly1305(), NULL, key, nonce, enc) == 1
        && (enc || EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_AEAD_SET_TAG, 16, tag) == 1)
        && EVP_CipherUpdate(c, out, &n, in, len) == 1 && EVP_CipherFinal_ex(c, out + n, &f) == 1
        && (!enc || EVP_CIPHER_CTX_ctrl(c, EVP_CTRL_AEAD_GET_TAG, 16, tag) == 1);
    EVP_CIPHER_CTX_free(c);
    return ok;
}

size_t crypt_seal(const uint8_t peer[32], const char *text, size_t len, uint8_t *out)
{
    uint8_t epriv[32], a[32], b[32], key[32];
    if (!have_server || len > SEAL_MAX || RAND_bytes(epriv, 32) != 1)
        return 0;
    size_t body = (8 + len + 1 + 63) / 64 * 64;
    uint8_t *plain = calloc(1, body);
    if (!plain)
        return 0;
    uint64_t now = (uint64_t)time(NULL);
    for (int i = 0; i < 8; i++)
        plain[i] = (uint8_t)(now >> (56 - 8 * i));
    memcpy(plain + 8, text, len);
    out[0] = 1;
    int ok = pub_of(EVP_PKEY_X25519, epriv, out + 1) && dh(epriv, peer, a) && dh(box_priv, peer, b)
        && message_key(a, b, out + 1, box_pub, peer, key) && cipher(1, key, plain, (int)body, out + 33, out + 33 + body);
    OPENSSL_cleanse(epriv, 32);
    OPENSSL_cleanse(key, 32);
    OPENSSL_cleanse(plain, body);
    free(plain);
    return ok ? 33 + body + 16 : 0;
}

char *crypt_open(const uint8_t peer[32], const uint8_t *in, size_t len, uint64_t *when)
{
    static uint8_t seen[1024][32];
    static unsigned nseen;
    uint8_t a[32], b[32], key[32], tag[16];
    if (!have_server || len < 33 + 64 + 16 || len > SEAL_MAX + 200 || in[0] != 1)
        return NULL;
    for (unsigned i = 0; i < nseen && i < 1024; i++)
        if (!memcmp(seen[i], in + 1, 32))
            return NULL;                         /* the server is repeating itself */
    size_t body = len - 33 - 16;
    char *plain = malloc(body + 1);
    memcpy(tag, in + 33 + body, 16);
    int ok = plain && dh(box_priv, in + 1, a) && dh(box_priv, peer, b)
        && message_key(a, b, in + 1, peer, box_pub, key) && cipher(0, key, in + 33, (int)body, (uint8_t *)plain, tag);
    OPENSSL_cleanse(key, 32);
    if (!ok) {
        free(plain);
        return NULL;
    }
    memcpy(seen[nseen++ % 1024], in + 1, 32);
    plain[body] = 0;
    if (when)
        *when = rd64((uint8_t *)plain);
    memmove(plain, plain + 8, body - 8 + 1);
    text_clean(plain, 1);
    return plain;
}

/* ------------------------------------------------------------ whose key is whose */

static void line_name(char *out, size_t n, const char *server, const char *who)
{
    size_t k = (size_t)snprintf(out, n, "%s ", server);
    for (; *who && k + 4 < n; who++) {           /* a nickname can hold spaces */
        unsigned char c = (unsigned char)*who;
        if (c >= 'A' && c <= 'Z')
            c = (unsigned char)(c + 32);
        if (c <= ' ' || c == '%')
            k += (size_t)snprintf(out + k, n - k, "%%%02x", c);
        else
            out[k++] = (char)c;
    }
    out[k < n ? k : n - 1] = 0;
}

int crypt_peer_check(const char *server, const char *who, const uint8_t key[32])
{
    char path[1100], want[700], line[900], hex[65];
    int res = 0;
    config_file(path, sizeof path, "peers");
    line_name(want, sizeof want, server, who);
    for (int i = 0; i < 32; i++)
        snprintf(hex + i * 2, 3, "%02x", key[i]);
    FILE *f = fopen(path, "r");
    size_t wl = strlen(want);
    while (f && fgets(line, sizeof line, f))     /* the last line about someone counts */
        if (!strncmp(line, want, wl) && line[wl] == ' ')
            res = strncmp(line + wl + 1, hex, 64) ? 2 : 1;
    if (f)
        fclose(f);
    return res;
}

void crypt_peer_trust(const char *server, const char *who, const uint8_t key[32])
{
    char path[1100], want[700], line[900];
    config_file(path, sizeof path, "peers");
    line_name(want, sizeof want, server, who);
    int n = snprintf(line, sizeof line, "%s ", want);
    for (int i = 0; i < 32 && n < (int)sizeof line - 4; i++)
        n += snprintf(line + n, sizeof line - (size_t)n, "%02x", key[i]);
    line[n++] = '\n';
    int fd = open(path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd >= 0) {
        if (write(fd, line, (size_t)n) != n) { /* it will be asked about again */ }
        close(fd);
    }
}

void crypt_safety(const uint8_t peer[32], char out[80])
{
    uint8_t in[80], h[32];
    int first = memcmp(box_pub, peer, 32) < 0;   /* the same order on both ends */
    memcpy(in, "kodiak-safety-1\0", 16);
    memcpy(in + 16, first ? box_pub : peer, 32);
    memcpy(in + 48, first ? peer : box_pub, 32);
    SHA256(in, 80, h);
    int n = 0;
    for (int i = 0; i < 12; i++)                 /* 12 x 4 digits: about 160 bits */
        n += snprintf(out + n, 80 - (size_t)n, "%s%04u", i ? " " : "", (unsigned)(rd16(h + i * 2) % 10000));
}
