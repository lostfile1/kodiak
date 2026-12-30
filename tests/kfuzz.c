/* Throws malformed and random requests at a server to check that it never
 * crashes or stops answering. Use a scratch server: it logs in as "admin"
 * and random requests may create or delete things.
 *   KTEST_PASSWORD=... ./kfuzz host port [rounds] */
#include "../client/knet.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static uint32_t rnd(void) { static uint32_t s = 0x9E3779B9; s ^= s << 13; s ^= s >> 17; s ^= s << 5; return s; }

static Conn *login(const char *host, int port, const char *user, const char *pw)
{
    char err[200]; Buf b = {0}, st = {0}; Msg m;
    Conn *c = conn_open(host, port, err, sizeof err);
    if (!c) return NULL;
    msg_begin(&b, T_LOGIN, 1); msg_u16(&b, F_VERSION, K_VERSION);
    msg_str(&b, F_LOGIN, user); msg_str(&b, F_PASSWORD, pw); msg_str(&b, F_NICK, "fuzz"); msg_end(&b);
    if (conn_send(c, &b) || conn_read_frame(c, &st, &m) || m.type != (T_LOGIN | T_OK)) { conn_close(c); c = NULL; }
    buf_free(&b); buf_free(&st);
    return c;
}

int main(int argc, char **argv)
{
    const char *host = argc > 1 ? argv[1] : "127.0.0.1";
    int port = argc > 2 ? atoi(argv[2]) : K_DEFAULT_PORT, rounds = argc > 3 ? atoi(argv[3]) : 20000;
    const char *pw = getenv("KTEST_PASSWORD") ? getenv("KTEST_PASSWORD") : "";
    static const uint16_t types[] = { 1, 2, 3, 4, 5, 6, 7, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x17, 0x18, 0x19, 0x1a,
                                      0x1c, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x42, 0x43, 0x44, 0x45, 0x80, 0x81, 0x82, 0x91, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9a, 0x9b, 0xa0, 0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xab, 0xac, 0xad, 0xb0, 0xb1, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6,
                                      0x30, 0x31, 0x32, 0x33, 0x41, 0x50, 0x60, 0x61, 0x70, 0x71, 0x72, 0x7f, 0x8001, 0xffff, 0 };
    static const char *strings[] = { "", "..", "../../etc/passwd", "/", "a/b/c", ".x", "admin", "guest", "\xff\xfe", "x\ny",
                                     "Test Folder", "%s%s%n", "a\\b", "\xe2\x9c\x93" };
    Buf b = {0}, st = {0}; Msg m; char err[200];
    signal(SIGPIPE, SIG_IGN);
    int relogins = 0, sent = 0;
    Conn *c = login(host, port, "admin", pw);
    if (!c) { puts("FAIL  cannot log in"); return 1; }

    for (int i = 0; i < rounds; i++) {
        uint16_t type = rnd() % 8 ? types[rnd() % (sizeof types / sizeof *types)] : (uint16_t)rnd();
        if (type == T_KICK || type == T_VOICE || type == T_MUSIC || type == T_TYPING) continue;     /* sound frames are never answered */
        msg_begin(&b, type, 1 + rnd() % 1000);
        int nf = rnd() % 5;
        for (int f = 0; f < nf; f++) {
            uint16_t id = rnd() % 6 ? 1 + rnd() % 56 : (uint16_t)rnd();
            uint8_t junk[64]; size_t len = rnd() % 4 == 0 ? rnd() % sizeof junk : 0;
            for (size_t k = 0; k < len; k++) junk[k] = (uint8_t)rnd();
            switch (rnd() % 5) {
            case 0: msg_put(&b, id, junk, len); break;
            case 1: msg_u32(&b, id, rnd() % 3 ? rnd() % 8 : rnd()); break;
            case 2: msg_u64(&b, id, rnd() % 2 ? rnd() % 100 : ((uint64_t)rnd() << 32) | rnd()); break;
            case 3: msg_u16(&b, id, (uint16_t)rnd()); break;
            default: msg_str(&b, id, strings[rnd() % (sizeof strings / sizeof *strings)]);
            }
        }
        msg_end(&b);
        if (rnd() % 400 == 0) b.len -= b.len > 12 ? 3 : 0;          /* a frame cut short */
        sent++;
        if (conn_send(c, &b) || conn_read_frame(c, &st, &m)) {      /* the server may hang up on nonsense; it must still be there */
            conn_close(c);
            if (!(c = login(host, port, "admin", pw))) { printf("FAIL  server stopped answering after %d frames\n", sent); return 1; }
            relogins++;
        }
    }
    conn_close(c);

    /* raw garbage straight after the handshake, and absurd lengths */
    for (int i = 0; i < 200; i++) {
        Conn *g = conn_open(host, port, err, sizeof err);
        if (!g) { puts("FAIL  server stopped accepting connections"); return 1; }
        uint8_t junk[300]; size_t len = 1 + rnd() % sizeof junk;
        for (size_t k = 0; k < len; k++) junk[k] = (uint8_t)rnd();
        if (i % 3 == 0) { junk[0] = 0xff; junk[1] = 0xff; junk[2] = 0xff; junk[3] = 0xff; }
        Buf raw = { junk, len, len };
        conn_send(g, &raw);
        conn_close(g);
    }
    c = login(host, port, "admin", pw);
    printf("%s  server alive after %d random frames (%d reconnects) and 200 garbage connections\n", c ? "ok  " : "FAIL", sent, relogins);
    if (c) conn_close(c);
    return c ? 0 : 1;
}
