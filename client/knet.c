/* Kodiak client: frames, TLS connection, transfer threads. No GUI code here. */
#include "knet.h"
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/sha.h>
#include <openssl/x509.h>

#define MAX_FRAME (16u * 1024 * 1024)

/* ------------------------------------------------------------ frames */

static void buf_need(Buf *b, size_t extra)
{
    if (b->len + extra <= b->cap)
        return;
    size_t cap = b->cap ? b->cap * 2 : 256;
    while (cap < b->len + extra)
        cap *= 2;
    b->d = realloc(b->d, cap);
    if (!b->d)
        abort();
    b->cap = cap;
}

void buf_free(Buf *b) { free(b->d); b->d = NULL; b->len = b->cap = 0; }

static void wr16(uint8_t *p, uint16_t v) { p[0] = v >> 8; p[1] = v; }
static void wr32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) << 32 | rd32(p + 4); }

void msg_begin(Buf *b, uint16_t type, uint32_t txn)
{
    b->len = 0;
    buf_need(b, 10);
    wr32(b->d, 0);
    wr16(b->d + 4, type);
    wr32(b->d + 6, txn);
    b->len = 10;
}

void msg_put(Buf *b, uint16_t id, const void *data, size_t len)
{
    buf_need(b, 6 + len);
    wr16(b->d + b->len, id);
    wr32(b->d + b->len + 2, (uint32_t)len);
    if (len)
        memcpy(b->d + b->len + 6, data, len);
    b->len += 6 + len;
}

void msg_str(Buf *b, uint16_t id, const char *s) { msg_put(b, id, s, strlen(s)); }
void msg_u8(Buf *b, uint16_t id, uint8_t v) { msg_put(b, id, &v, 1); }
void msg_u16(Buf *b, uint16_t id, uint16_t v) { uint8_t t[2]; wr16(t, v); msg_put(b, id, t, 2); }
void msg_u32(Buf *b, uint16_t id, uint32_t v) { uint8_t t[4]; wr32(t, v); msg_put(b, id, t, 4); }
void msg_u64(Buf *b, uint16_t id, uint64_t v)
{
    uint8_t t[8];
    wr32(t, (uint32_t)(v >> 32));
    wr32(t + 4, (uint32_t)v);
    msg_put(b, id, t, 8);
}
void msg_end(Buf *b) { wr32(b->d, (uint32_t)(b->len - 4)); }

int msg_next(const Msg *m, size_t *pos, uint16_t *id, const uint8_t **data, size_t *len)
{
    if (m->len - *pos < 6)
        return 0;
    size_t l = rd32(m->body + *pos + 2);
    if (m->len - *pos - 6 < l)
        return 0;
    *id = rd16(m->body + *pos);
    *data = m->body + *pos + 6;
    *len = l;
    *pos += 6 + l;
    return 1;
}

const uint8_t *msg_get(const Msg *m, uint16_t id, size_t *len)
{
    size_t pos = 0, l;
    uint16_t fid;
    const uint8_t *d;
    while (msg_next(m, &pos, &fid, &d, &l))
        if (fid == id) {
            if (len)
                *len = l;
            return d;
        }
    return NULL;
}

/* Text from the network is made safe to draw: bytes that are not valid
 * UTF-8 become '?', and so do control characters (newline and tab stay
 * when `multiline` is set; otherwise they become spaces). */
void text_clean(char *s, int multiline)
{
    unsigned char *p = (unsigned char *)s;
    while (*p) {
        int n = *p < 0x80 ? 1 : (*p & 0xE0) == 0xC0 ? 2 : (*p & 0xF0) == 0xE0 ? 3 : (*p & 0xF8) == 0xF0 ? 4 : 0;
        int ok = n > 0;
        for (int i = 1; ok && i < n; i++)
            ok = (p[i] & 0xC0) == 0x80;
        if (ok && n == 2)
            ok = *p >= 0xC2;                                    /* no overlong forms */
        if (ok && n == 3)
            ok = !(*p == 0xE0 && p[1] < 0xA0) && !(*p == 0xED && p[1] >= 0xA0);   /* nor surrogates */
        if (ok && n == 4)
            ok = !(*p == 0xF0 && p[1] < 0x90) && (*p < 0xF4 || (*p == 0xF4 && p[1] < 0x90));
        if (!ok) {
            *p++ = '?';
            continue;
        }
        if (n == 1 && (*p < 0x20 || *p == 0x7F)) {
            if (*p == '\n' || *p == '\t')
                *p = multiline ? *p : ' ';
            else
                *p = '?';
        }
        p += n;
    }
}

/* Times come from the network, and localtime() fails for absurd ones. */
void fmt_time(char *out, size_t n, const char *fmt, time_t t)
{
    struct tm tm;
    if (!localtime_r(&t, &tm) || !strftime(out, n, fmt, &tm))
        snprintf(out, n, "? ");
}

void copy_str(char *out, size_t n, const char *s)
{
    size_t l = strlen(s);
    if (l >= n) {
        l = n - 1;
        while (l > 0 && ((unsigned char)s[l] & 0xC0) == 0x80)
            l--;
    }
    memmove(out, s, l);
    out[l] = 0;
}

char *msg_dup_str(const Msg *m, uint16_t id)
{
    size_t l = 0;
    const uint8_t *d = msg_get(m, id, &l);
    char *s = malloc(l + 1);
    if (!s)
        abort();
    if (d)
        memcpy(s, d, l);
    else
        l = 0;
    s[l] = 0;
    for (size_t i = 0; i < l; i++)      /* an embedded NUL would truncate the string silently */
        if (!s[i])
            s[i] = ' ';
    text_clean(s, 1);
    return s;
}

int msg_get_u32(const Msg *m, uint16_t id, uint32_t *out)
{
    size_t l;
    const uint8_t *d = msg_get(m, id, &l);
    if (!d || l != 4)
        return 0;
    *out = rd32(d);
    return 1;
}

int msg_get_u64(const Msg *m, uint16_t id, uint64_t *out)
{
    size_t l;
    const uint8_t *d = msg_get(m, id, &l);
    if (!d || l != 8)
        return 0;
    *out = rd64(d);
    return 1;
}

/* ------------------------------------------------------------ connection */

struct Conn {
    int fd;
    SSL_CTX *ctx;
    SSL *ssl;
    uint8_t fp[32];
    uint8_t *rbuf;
    size_t rlen, rcap;
    int nonblocking;
};

static void set_timeouts(int fd, int secs)
{
    struct timeval tv = { secs, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
}

static int tcp_connect(const char *host, int port, char *err, size_t errlen)
{
    char ports[16];
    struct addrinfo hints, *res, *ai;
    snprintf(ports, sizeof ports, "%d", port);
    memset(&hints, 0, sizeof hints);
    hints.ai_socktype = SOCK_STREAM;
    int rc = getaddrinfo(host, ports, &hints, &res);
    if (rc) {
        snprintf(err, errlen, "Cannot find \"%s\": %s", host, gai_strerror(rc));
        return -1;
    }
    int fd = -1;
    snprintf(err, errlen, "Could not connect to %s.", host);
    for (ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, ai->ai_protocol);
        if (fd < 0)
            continue;
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
        rc = connect(fd, ai->ai_addr, ai->ai_addrlen);
        if (rc < 0 && errno == EINPROGRESS) {
            struct pollfd p = { fd, POLLOUT, 0 };
            int e = ETIMEDOUT;
            socklen_t el = sizeof e;
            if (poll(&p, 1, 10000) == 1)
                getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &el);
            rc = e ? -1 : 0;
            errno = e;
        }
        if (rc == 0)
            break;
        snprintf(err, errlen, "Could not connect to %s: %s", host, strerror(errno));
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd >= 0) {
        int one = 1;
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        set_timeouts(fd, 20);
    }
    return fd;
}

Conn *conn_open(const char *host, int port, char *err, size_t errlen)
{
    int fd = tcp_connect(host, port, err, errlen);
    if (fd < 0)
        return NULL;
    Conn *c = calloc(1, sizeof *c);
    if (!c)
        abort();
    c->fd = fd;
    c->ctx = SSL_CTX_new(TLS_client_method());
    if (!c->ctx) {
        snprintf(err, errlen, "Could not start the encryption library.");
        conn_close(c);
        return NULL;
    }
    /* TLS 1.3 only. The certificate chain is not checked: servers are
     * self-signed and the caller pins the certificate fingerprint instead. */
    SSL_CTX_set_min_proto_version(c->ctx, TLS1_3_VERSION);
    SSL_CTX_set_verify(c->ctx, SSL_VERIFY_NONE, NULL);
    SSL_CTX_set_mode(c->ctx, SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER | SSL_MODE_AUTO_RETRY);
    c->ssl = SSL_new(c->ctx);
    if (!c->ssl || SSL_set_fd(c->ssl, fd) != 1 || SSL_connect(c->ssl) != 1) {
        snprintf(err, errlen, "%s did not answer as a Kodiak server (secure handshake failed).", host);
        conn_close(c);
        return NULL;
    }
    X509 *cert = SSL_get1_peer_certificate(c->ssl);
    unsigned char *der = NULL;
    int n = cert ? i2d_X509(cert, &der) : -1;
    if (n <= 0) {
        snprintf(err, errlen, "The server did not present a certificate.");
        if (cert)
            X509_free(cert);
        conn_close(c);
        return NULL;
    }
    SHA256(der, (size_t)n, c->fp);
    OPENSSL_free(der);
    X509_free(cert);
    return c;
}

void conn_close(Conn *c)
{
    if (!c)
        return;
    if (c->ssl) {
        SSL_shutdown(c->ssl);
        SSL_free(c->ssl);
    }
    if (c->ctx)
        SSL_CTX_free(c->ctx);
    if (c->fd >= 0)
        close(c->fd);
    free(c->rbuf);
    free(c);
}

int conn_fd(Conn *c) { return c->fd; }
const uint8_t *conn_fingerprint(Conn *c) { return c->fp; }

int conn_binding(Conn *c, uint8_t out[32])
{
    static const char label[] = "EXPORTER-kodiak-login";
    return SSL_export_keying_material(c->ssl, out, 32, label, sizeof label - 1, NULL, 0, 0) == 1 ? 0 : -1;
}

void fp_text(const uint8_t fp[32], char out[96])
{
    for (int i = 0; i < 32; i++)
        sprintf(out + i * 3, "%02X%s", fp[i], i < 31 ? ":" : "");
}

void conn_set_nonblocking(Conn *c)
{
    fcntl(c->fd, F_SETFL, fcntl(c->fd, F_GETFL) | O_NONBLOCK);
    c->nonblocking = 1;
}

/* SSL_get_error() also looks at errors left behind by anything else this
 * thread did with OpenSSL: a write on an earlier connection that had died, a
 * message that could not be decrypted. Without clearing those first, one such
 * error made every later connection look broken. */
static int tls_read(SSL *s, void *d, int n) { ERR_clear_error(); return SSL_read(s, d, n); }
static int tls_write(SSL *s, const void *d, int n) { ERR_clear_error(); return SSL_write(s, d, n); }

static int wait_io(Conn *c, int sslerr, int ms)
{
    struct pollfd p = { c->fd, sslerr == SSL_ERROR_WANT_WRITE ? POLLOUT : POLLIN, 0 };
    return poll(&p, 1, ms) == 1;
}

static int ssl_write_all(Conn *c, const uint8_t *d, size_t len)
{
    while (len) {
        int n = tls_write(c->ssl, d, (int)(len > 65536 ? 65536 : len));
        if (n > 0) {
            d += n;
            len -= (size_t)n;
            continue;
        }
        int e = SSL_get_error(c->ssl, n);
        if (c->nonblocking && (e == SSL_ERROR_WANT_WRITE || e == SSL_ERROR_WANT_READ) && wait_io(c, e, 15000))
            continue;
        return -1;
    }
    return 0;
}

int conn_write(Conn *c, const void *d, size_t n) { return ssl_write_all(c, d, n); }
int conn_read(Conn *c, void *d, int n) { return tls_read(c->ssl, d, n); }
int conn_send(Conn *c, Buf *b) { return ssl_write_all(c, b->d, b->len); }

static int ssl_read_all(Conn *c, uint8_t *d, size_t len)
{
    while (len) {
        int n = tls_read(c->ssl, d, (int)(len > 65536 ? 65536 : len));
        if (n <= 0)
            return -1;
        d += n;
        len -= (size_t)n;
    }
    return 0;
}

int conn_read_frame(Conn *c, Buf *store, Msg *out)
{
    uint8_t hdr[4];
    if (ssl_read_all(c, hdr, 4))
        return -1;
    uint32_t len = rd32(hdr);
    if (len < 6 || len > MAX_FRAME)
        return -1;
    store->len = 0;
    buf_need(store, len);
    if (ssl_read_all(c, store->d, len))
        return -1;
    store->len = len;
    out->type = rd16(store->d);
    out->txn = rd32(store->d + 2);
    out->body = store->d + 6;
    out->len = len - 6;
    return 0;
}

int conn_pump(Conn *c, void (*cb)(const Msg *m, void *ud), void *ud)
{
    int gone = 0, more;
again:
    more = 0;
    for (;;) {
        if (c->rlen >= MAX_FRAME + 4) {         /* deal with that much first: an endless stream must not fill memory */
            more = 1;
            break;
        }
        if (c->rcap - c->rlen < 16384) {
            c->rcap = c->rcap ? c->rcap * 2 : 65536;
            c->rbuf = realloc(c->rbuf, c->rcap);
            if (!c->rbuf)
                abort();
        }
        int n = tls_read(c->ssl, c->rbuf + c->rlen, (int)(c->rcap - c->rlen));
        if (n > 0) {
            c->rlen += (size_t)n;
            continue;
        }
        int e = SSL_get_error(c->ssl, n);
        if (e != SSL_ERROR_WANT_READ && e != SSL_ERROR_WANT_WRITE)
            gone = 1;
        break;
    }
    /* Each frame is copied out and removed from the buffer before the
     * callback runs, so a callback may safely cause more I/O. */
    while (c->rlen >= 4) {
        uint32_t len = rd32(c->rbuf);
        if (len < 6 || len > MAX_FRAME)
            return -1;
        if (c->rlen < 4 + (size_t)len)
            break;
        uint8_t *copy = malloc(len);
        if (!copy)
            abort();
        memcpy(copy, c->rbuf + 4, len);
        memmove(c->rbuf, c->rbuf + 4 + len, c->rlen - 4 - len);
        c->rlen -= 4 + len;
        Msg m = { rd16(copy), rd32(copy + 2), copy + 6, len - 6 };
        cb(&m, ud);
        free(copy);
    }
    if (more)
        goto again;
    return gone ? -1 : 0;
}

/* ------------------------------------------------------------ transfers */

static void xfer_fail(Xfer *x, const char *why)
{
    snprintf(x->err, sizeof x->err, "%s", why);
    x->state = x->cancel ? XF_CANCEL : XF_FAIL;
}

#define FAIL(why) do { snprintf(x->err, sizeof x->err, "%s", (why)); final = x->cancel ? XF_CANCEL : XF_FAIL; } while (0)

uint64_t sealed_size(uint64_t plain) { return plain + SEAL_TAG * (plain ? (plain + SEAL_PIECE - 1) / SEAL_PIECE : 1); }

int piece_crypt(int seal, const uint8_t key[32], uint64_t n, int last, const uint8_t *in, int len, uint8_t *out)
{
    /* The key is used for one file only, so the number of the piece makes a
     * nonce that is never used twice. */
    uint8_t iv[12] = { 0 };
    iv[0] = last ? 1 : 0;
    for (int i = 0; i < 8; i++) iv[4 + i] = (uint8_t)(n >> (56 - 8 * i));
    if (!seal && len < SEAL_TAG)
        return -1;
    EVP_CIPHER_CTX *e = EVP_CIPHER_CTX_new();
    int did = 0, more = 0, body = seal ? len : len - SEAL_TAG, ok = 0;
    if (!e)
        return -1;
    if (seal)
        ok = EVP_EncryptInit_ex(e, EVP_chacha20_poly1305(), NULL, key, iv) == 1 && EVP_EncryptUpdate(e, out, &did, in, body) == 1
            && EVP_EncryptFinal_ex(e, out + did, &more) == 1 && EVP_CIPHER_CTX_ctrl(e, EVP_CTRL_AEAD_GET_TAG, SEAL_TAG, out + body) == 1;
    else
        ok = EVP_DecryptInit_ex(e, EVP_chacha20_poly1305(), NULL, key, iv) == 1 && EVP_DecryptUpdate(e, out, &did, in, body) == 1
            && EVP_CIPHER_CTX_ctrl(e, EVP_CTRL_AEAD_SET_TAG, SEAL_TAG, (void *)(in + body)) == 1 && EVP_DecryptFinal_ex(e, out + did, &more) == 1;
    EVP_CIPHER_CTX_free(e);
    return ok ? (seal ? body + SEAL_TAG : body) : -1;
}

/* The sealed kind of transfer: always from the start, a piece at a time.
 * Returns 1 when all of it went through. */
static int sealed_run(Xfer *x, Conn *c, int fd, char *err, size_t errlen)
{
    uint8_t *a = malloc(SEAL_PIECE + SEAL_TAG), *z = malloc(SEAL_PIECE + SEAL_TAG);
    uint64_t pos = 0, n = 0;
    if (!a || !z)
        abort();
    while (pos < x->size && !x->cancel) {
        uint64_t left = x->size - pos;
        int wire = left > SEAL_PIECE + SEAL_TAG ? SEAL_PIECE + SEAL_TAG : (int)left, last = (uint64_t)wire == left, got = 0;
        if (x->upload) {
            while (got < wire - SEAL_TAG) {
                ssize_t r = read(fd, a + got, (size_t)(wire - SEAL_TAG - got));
                if (r <= 0) break;
                got += (int)r;
            }
            if (got != wire - SEAL_TAG) { snprintf(err, errlen, "The file changed while it was being sent."); break; }
            if (piece_crypt(1, x->key, n, last, a, got, z) != wire || ssl_write_all(c, z, (size_t)wire)) { snprintf(err, errlen, "Interrupted. Send it again."); break; }
        } else {
            while (got < wire && !x->cancel) {
                int r = tls_read(c->ssl, a + got, wire - got);
                if (r <= 0) break;
                got += r;
                x->done = pos + (uint64_t)got;
            }
            if (got != wire) { snprintf(err, errlen, "Interrupted. Fetch it again."); break; }
            int m = piece_crypt(0, x->key, n, last, a, wire, z);
            if (m < 0) { snprintf(err, errlen, "The file was altered on its way and was not kept."); break; }
            if (write(fd, z, (size_t)m) != m) { snprintf(err, errlen, "Cannot write to disk: %s", strerror(errno)); break; }
        }
        pos += (uint64_t)wire;
        n++;
        x->done = pos;
    }
    free(a);
    free(z);
    return pos == x->size;
}

static void *xfer_thread(void *arg)
{
    Xfer *x = arg;
    /* The UI may free a transfer as soon as it sees a final state, so the
     * state is written exactly once, as the last thing this thread does
     * with the structure. */
    int final = XF_FAIL, nfd = x->notify_fd;
    char err[200] = "", part[4200];
    Buf b = { 0 }, store = { 0 };
    Msg m;
    int fd = -1;
    Conn *c = conn_open(x->host, x->port, err, sizeof err);
    if (!c) {
        FAIL(err);
        goto out;
    }
    if (memcmp(c->fp, x->fp, 32)) {
        FAIL("The server's identity changed; transfer refused.");
        goto out;
    }
    set_timeouts(c->fd, 120);
    msg_begin(&b, T_XFER, 1);
    msg_put(&b, F_TOKEN, x->token, 16);
    msg_end(&b);
    if (conn_send(c, &b) || conn_read_frame(c, &store, &m)) {
        FAIL("Connection lost.");
        goto out;
    }
    if (m.type != (T_XFER | T_OK)) {
        char *t = msg_dup_str(&m, F_TEXT);
        FAIL(*t ? t : "The server refused the transfer.");
        free(t);
        goto out;
    }
    uint8_t *buf = malloc(65536);
    if (!buf)
        abort();
    uint64_t pos = x->offset;
    if (!x->upload) {
        snprintf(part, sizeof part, "%s.part", x->local);
        /* 0644: downloads never get an execute bit. */
        fd = open(part, O_WRONLY | O_CREAT | O_CLOEXEC, x->sealed ? 0600 : 0644);
        if (fd < 0 || ftruncate(fd, (off_t)pos) || lseek(fd, (off_t)pos, SEEK_SET) < 0) {
            snprintf(err, sizeof err, "Cannot write the file: %s", strerror(errno));
            FAIL(err);
            free(buf);
            goto out;
        }
        if (x->sealed) {
            if (sealed_run(x, c, fd, err, sizeof err)) pos = x->size;
        }
        while (!x->sealed && pos < x->size && !x->cancel) {
            uint64_t want = x->size - pos;
            int n = tls_read(c->ssl, buf, (int)(want > 65536 ? 65536 : want));
            if (n <= 0)
                break;
            if (write(fd, buf, (size_t)n) != n) {
                snprintf(err, sizeof err, "Cannot write to disk: %s", strerror(errno));
                break;
            }
            pos += (uint64_t)n;
            x->done = pos;
        }
        close(fd);
        fd = -1;
        if (pos == x->size) {
            if (rename(part, x->local))
                FAIL("Could not move the finished file into place.");
            else
                final = XF_DONE;
        } else {
            if (x->sealed) unlink(part);
            FAIL(*err ? err : "Interrupted. Download it again to resume.");
        }
    } else {
        fd = open(x->local, O_RDONLY | O_CLOEXEC);
        if (fd < 0 || lseek(fd, (off_t)pos, SEEK_SET) < 0) {
            snprintf(err, sizeof err, "Cannot read the file: %s", strerror(errno));
            FAIL(err);
            free(buf);
            goto out;
        }
        int bad = 0;
        if (x->sealed) {
            if (sealed_run(x, c, fd, err, sizeof err)) pos = x->size;
        }
        while (!x->sealed && pos < x->size && !x->cancel) {
            uint64_t want = x->size - pos;
            ssize_t n = read(fd, buf, want > 65536 ? 65536 : (size_t)want);
            if (n <= 0 || ssl_write_all(c, buf, (size_t)n)) {
                bad = 1;
                break;
            }
            pos += (uint64_t)n;
            x->done = pos;
        }
        if (bad || x->cancel || pos < x->size)
            FAIL(*err ? err : "Interrupted. Upload it again to resume.");
        else if (conn_read_frame(c, &store, &m))
            FAIL("Connection lost before the server confirmed the upload.");
        else if (m.type != (T_XFER | T_OK)) {
            char *t = msg_dup_str(&m, F_TEXT);
            FAIL(*t ? t : "The server rejected the upload.");
            free(t);
        } else
            final = XF_DONE;
    }
    free(buf);
out:
    if (fd >= 0)
        close(fd);
    conn_close(c);
    buf_free(&b);
    buf_free(&store);
    x->state = final;
    if (write(nfd, "x", 1) < 0) { /* the UI also polls */ }
    return NULL;
}

void xfer_start(Xfer *x)
{
    x->state = XF_RUN;
    x->done = x->offset;
    x->last_done = x->offset;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&x->th, &at, xfer_thread, x))
        xfer_fail(x, "Could not start the transfer.");
    pthread_attr_destroy(&at);
}
