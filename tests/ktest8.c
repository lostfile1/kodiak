/* End-to-end checks of what 0.8 added: messages that wait, rooms that stay,
 * invites, files for one person and the drawing game. Run a second time with
 * "again" after the server was restarted, it checks what had to survive. */
#define _GNU_SOURCE
#include "../client/knet.h"
#include <openssl/err.h>
#include <openssl/evp.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "kt.h"

static int in(P *p, const char *user, const char *pw, const char *nick, const uint8_t *key)
{
    char err[200];
    memset(p, 0, sizeof *p);
    p->txn = 100;
    p->c = conn_open(host, port, err, sizeof err);
    if (!p->c) { printf("FAIL  connect: %s\n", err); exit(1); }
    msg_begin(&b, T_LOGIN, 1);
    msg_u16(&b, F_VERSION, K_VERSION);
    msg_str(&b, F_LOGIN, user); msg_str(&b, F_NICK, nick); msg_str(&b, F_PASSWORD, pw);
    if (key) msg_put(&b, F_PUBKEY, key, 32);
    msg_end(&b);
    if (conn_send(p->c, &b) || conn_read_frame(p->c, &p->st, &p->m) || p->m.type != (T_LOGIN | T_OK)) return 0;
    p->id = u(p, F_USER_ID);
    p->perms = u(p, F_PERMS);
    return 1;
}

static void out(P *p) { conn_close(p->c); usleep(300000); }

static int same(P *p, uint16_t f, const void *want, size_t n) { size_t l = 0; const uint8_t *d = msg_get(&p->m, f, &l); return d && l == n && !memcmp(d, want, n); }

static int signup(const char *name, const char *pw, const char *code)
{
    char err[200];
    P p;
    memset(&p, 0, sizeof p);
    p.c = conn_open(host, port, err, sizeof err);
    if (!p.c) return 0;
    int r = rq(&p, T_REGISTER, code ? "sss" : "ss", F_LOGIN, name, F_PASSWORD, pw, F_INVITE, code);
    conn_close(p.c);
    return r;
}

/* Both directions of a transfer connection. */
static int xfer(const uint8_t *ticket, uint8_t *data, int n, int up)
{
    char err[200];
    P p;
    memset(&p, 0, sizeof p);
    p.c = conn_open(host, port, err, sizeof err);
    if (!p.c) return -1;
    int got = -1;
    if (rq(&p, T_XFER, "b", F_TOKEN, ticket, 16)) {
        if (up) {
            if (!conn_write(p.c, data, (size_t)n) && !conn_read_frame(p.c, &p.st, &p.m) && p.m.type == (T_XFER | T_OK)) got = n;
        } else {
            got = 0;
            while (got < n) {
                int r = conn_read(p.c, data + got, (size_t)(n - got));
                if (r <= 0) break;
                got += r;
            }
        }
    }
    conn_close(p.c);
    return got;
}

static void quiet(const Msg *m, void *ud) { (void)m; (void)ud; }

static uint32_t room_named(P *p, const char *name)
{
    if (!rq(p, T_ROOM_LIST, "")) return 0;
    size_t pos = 0, len;
    uint16_t id;
    const uint8_t *d;
    while (msg_next(&p->m, &pos, &id, &d, &len))
        if (id == F_ROOM && len == 8 + strlen(name) && !memcmp(d + 8, name, len - 8)) return (uint32_t)d[0] << 24 | d[1] << 16 | d[2] << 8 | d[3];
    return 0;
}

static int again(const char *pw)
{
    P a;
    CHECK(in(&a, "admin", pw, "Admin", NULL), "log in after the restart");
    uint32_t r = room_named(&a, "Stays");
    CHECK(r, "the permanent room is still there");
    CHECK(!room_named(&a, "Goes"), "the ordinary one is not");
    CHECK(rq(&a, T_ROOM_JOIN, "4", F_ROOM_ID, r) && is(&a, F_TEXT, "the topic") && u(&a, F_COUNT) == 1, "with its topic and its whiteboard");
    CHECK(ev(&a, E_ROOM_INFO) && u(&a, F_USER_ID) == a.id && u(&a, F_FLAGS) == FL_KEEP, "its owner still runs it");
    CHECK(rq(&a, T_CHAT_HISTORY, "4", F_ROOM_ID, r) && msg_get(&a.m, F_LINE, NULL), "and what was said is still there");
    P w;
    uint8_t key[32];
    memset(key, 7, 32);
    CHECK(in(&w, "waiter", "waiter-pass-1", "Waiter", key), "someone with a message waiting logs in");
    CHECK(ev(&w, E_PM) && is(&w, F_TEXT, "across a restart") && u(&w, F_FLAGS) == FL_LATE, "it was kept through the restart");
    uint8_t drop[16], ticket[16];
    int got = 0;
    if (ev(&w, E_PM)) {
        char *t = msg_dup_str(&w.m, F_TEXT);
        for (int i = 0; i < 16 && strlen(t) == 32; i++) { unsigned v = 0; sscanf(t + i * 2, "%2x", &v); drop[i] = (uint8_t)v; }
        if (strlen(t) == 32 && rq(&w, T_DROP_GET, "b", F_DROP, drop, 16)) {
            static uint8_t all[300000];
            memcpy(ticket, msg_get(&w.m, F_TOKEN, NULL), 16);
            got = xfer(ticket, all, sizeof all, 0) == sizeof all && all[1000] == (uint8_t)(1000 * 7 + 1000 / 251);
        }
        free(t);
    }
    CHECK(got, "and so was the file");
    CHECK(rq(&a, T_ROOM_SET, "44", F_ROOM_ID, r, F_FLAGS, 0) && rq(&a, T_ROOM_LEAVE, "4", F_ROOM_ID, r) && !room_named(&a, "Stays"), "a room that need not stay any more closes when empty");
    out(&a); out(&w);
    return 0;
}

int main(int argc, char **argv)
{
    const char *pw = getenv("KTEST_PASSWORD");
    if (argc < 3 || !pw) { fprintf(stderr, "usage: KTEST_PASSWORD=... ktest8 HOST PORT [again]\n"); return 2; }
    host = argv[1];
    port = atoi(argv[2]);
    if (argc > 3) {
        again(pw);
        printf(fails ? "%d FAILED\n" : "ALL 0.8 RESTART CHECKS PASSED\n", fails);
        return fails > 0;
    }
    P a, w, x, g;
    uint8_t k1[32], k2[32], sealed[200];
    memset(k1, 7, 32); memset(k2, 9, 32); memset(sealed, 0xa5, sizeof sealed);
    CHECK(in(&a, "admin", pw, "Admin", k2), "log in");

    /* invites, on a server that is closed otherwise */
    CHECK(rq(&a, T_CONFIG_SET, "ss", F_NAME, "registration", F_TEXT, "closed"), "close registration");
    CHECK(!signup("waiter", "waiter-pass-1", NULL), "nobody can sign up");
    CHECK(rq(&a, T_INVITE_ADD, "48", F_COUNT, 1, F_TIME, (uint64_t)3), "make an invite");
    char *code = msg_dup_str(&a.m, F_INVITE);
    CHECK(strlen(code) == 16, "the code");
    CHECK(rq(&a, T_INVITE_LIST, "") && msg_get(&a.m, F_INVITE, NULL), "it is listed");
    CHECK(!signup("waiter", "waiter-pass-1", "wrongwrongwrong1"), "a made-up code does nothing");
    CHECK(signup("waiter", "waiter-pass-1", code), "the invite creates an account");
    CHECK(!signup("another", "waiter-pass-1", code), "once");
    CHECK(rq(&a, T_INVITE_ADD, "") , "another one");
    free(code); code = msg_dup_str(&a.m, F_INVITE);
    CHECK(rq(&a, T_INVITE_DEL, "s", F_INVITE, code) && !signup("another", "waiter-pass-1", code), "a withdrawn invite is worth nothing");
    free(code);

    /* private messages that wait */
    CHECK(rq(&a, T_MEMBER_KEY, "s", F_LOGIN, "waiter") && !msg_get(&a.m, F_PUBKEY, NULL), "a member who was never here has no key");
    CHECK(rq(&a, T_PM_SEND, "ss", F_LOGIN, "waiter", F_TEXT, "read me later") && u(&a, F_FLAGS) == FL_LATE, "a message to someone away is kept");
    CHECK(!rq(&a, T_PM_SEND, "ss", F_LOGIN, "nobody", F_TEXT, "hello"), "but not for a name nobody has");
    CHECK(in(&w, "waiter", "waiter-pass-1", "Waiter", k1), "the member arrives");
    CHECK(ev(&w, E_PM) && is(&w, F_TEXT, "read me later") && is(&w, F_AUTHOR, "admin") && u(&w, F_USER_ID) == a.id && u(&w, F_FLAGS) == FL_LATE, "and gets it, with who it is from");
    CHECK(!rq(&w, T_INVITE_ADD, ""), "members without the right cannot invite");
    out(&w);
    CHECK(rq(&a, T_MEMBER_KEY, "s", F_LOGIN, "waiter") && same(&a, F_PUBKEY, k1, 32) && !u(&a, F_USER_ID), "their key is known while they are away");
    CHECK(rq(&a, T_PM_SEND, "sbb", F_LOGIN, "waiter", F_SEALED, sealed, 200, F_PUBKEY, k1, 32), "an encrypted message is kept");
    CHECK(in(&w, "waiter", "waiter-pass-1", "Waiter", NULL), "they log in where that key is not");
    flush(&w);
    CHECK(!had(&w, E_PM), "nothing unreadable is handed over");
    CHECK(rq(&a, T_PM_SEND, "ss", F_LOGIN, "waiter", F_TEXT, "now") && ev(&w, E_PM) && is(&w, F_TEXT, "now") && !u(&w, F_FLAGS), "a plain one arrives at once");
    out(&w);
    CHECK(in(&w, "waiter", "waiter-pass-1", "Waiter", k2), "then with another key");
    flush(&w);
    CHECK(!had(&w, E_PM), "which is not the right one either");
    out(&w);
    CHECK(in(&w, "waiter", "waiter-pass-1", "Waiter", k1) && ev(&w, E_PM) && same(&w, F_SEALED, sealed, 200) && same(&w, F_PUBKEY, k2, 32), "where the key is, it is delivered untouched");
    flush(&w);
    CHECK(!had(&w, E_PM), "once");
    CHECK(in(&g, "", "", "Guest", NULL), "a guest");
    CHECK(!rq(&g, T_PM_SEND, "ss", F_LOGIN, "waiter", F_TEXT, "hello") && !rq(&g, T_MEMBER_KEY, "s", F_LOGIN, "waiter"), "guests cannot write to members who are away");

    /* a file for one person */
    enum { N = 300000 };
    static uint8_t data[N], back[N + 10];
    for (int i = 0; i < N; i++) data[i] = (uint8_t)(i * 7 + i / 251);
    uint8_t ticket[16], drop[16];
    size_t l;
    CHECK(!rq(&g, T_DROP_PUT, "48", F_USER_ID, w.id, F_SIZE, (uint64_t)N), "guests cannot send files");
    CHECK(!rq(&a, T_DROP_PUT, "48", F_USER_ID, w.id, F_SIZE, (uint64_t)1 << 50), "nor anyone one too large");
    CHECK(rq(&a, T_DROP_PUT, "48", F_USER_ID, w.id, F_SIZE, (uint64_t)N) && msg_get(&a.m, F_DROP, &l) && l == 16, "offer a file");
    memcpy(ticket, msg_get(&a.m, F_TOKEN, NULL), 16);
    memcpy(drop, msg_get(&a.m, F_DROP, NULL), 16);
    CHECK(!rq(&w, T_DROP_GET, "b", F_DROP, drop, 16), "it is not there before it was sent");
    CHECK(xfer(ticket, data, N, 1) == N, "send it");
    CHECK(rq(&a, T_PM_SEND, "4b4", F_USER_ID, w.id, F_SEALED, sealed, 200, F_COUNT, 0), "tell them");
    CHECK(!rq(&a, T_DROP_GET, "b", F_DROP, drop, 16) && !rq(&g, T_DROP_GET, "b", F_DROP, drop, 16), "nobody else can fetch it, the sender included");
    CHECK(rq(&w, T_DROP_GET, "b", F_DROP, drop, 16) && uu(&w, F_SIZE) == N, "the one it is for can");
    memcpy(ticket, msg_get(&w.m, F_TOKEN, NULL), 16);
    CHECK(xfer(ticket, back, N + 10, 0) == N && !memcmp(data, back, N), "and gets it whole");
    CHECK(rq(&w, T_DROP_GET, "b4", F_DROP, drop, 16, F_FLAGS, 1) && !rq(&w, T_DROP_GET, "b", F_DROP, drop, 16), "after which the server forgets it");

    /* rooms that stay */
    CHECK(rq(&g, T_PING, "") && !rq(&g, T_ROOM_CREATE, "s", F_NAME, "Guest room"), "guests make no rooms");
    CHECK(rq(&w, T_ROOM_CREATE, "s", F_NAME, "Goes"), "an ordinary room");
    uint32_t goes = u(&w, F_ROOM_ID);
    CHECK(rq(&a, T_ROOM_CREATE, "s", F_NAME, "Stays"), "another");
    uint32_t r = u(&a, F_ROOM_ID);
    CHECK(rq(&w, T_ROOM_JOIN, "4", F_ROOM_ID, r) && !rq(&w, T_ROOM_SET, "44", F_ROOM_ID, r, F_FLAGS, FL_KEEP), "only whoever runs a room can make it stay");
    CHECK(rq(&a, T_ROOM_SET, "44", F_ROOM_ID, r, F_FLAGS, FL_KEEP), "make it permanent");
    CHECK(rq(&a, T_ROOM_TOPIC, "4s", F_ROOM_ID, r, F_TEXT, "the topic") && rq(&a, T_CHAT_SEND, "4s", F_ROOM_ID, r, F_TEXT, "remember this"), "topic and a line");

    /* drawing and guessing */
    flush(&a); flush(&w);
    CHECK(!rq(&g, T_GUESS, "4", F_ROOM_ID, r), "only people in the room start the game");
    CHECK(rq(&w, T_GUESS, "4", F_ROOM_ID, r), "start the drawing game");
    CHECK(ev(&a, E_GUESS) && u(&a, F_USER_ID) == a.id && u(&a, F_COUNT) > 70, "it is the first person's turn");
    char *word = msg_dup_str(&a.m, F_BODY), line[200];
    CHECK(strlen(word) >= 3, "who is told the word");
    CHECK(ev(&w, E_GUESS) && !msg_get(&w.m, F_BODY, NULL), "and the others are not");
    uint8_t st1[10] = { 1, 3, 0, 10, 0, 10, 0, 50, 0, 60 };
    CHECK(!rq(&w, T_DRAW, "4b", F_ROOM_ID, r, F_STROKE, st1, 10), "only they can draw");
    CHECK(rq(&a, T_DRAW, "4b", F_ROOM_ID, r, F_STROKE, st1, 10) && ev(&w, E_DRAW), "they draw");
    snprintf(line, sizeof line, "it is a %s", word);
    CHECK(!rq(&a, T_CHAT_SEND, "4s", F_ROOM_ID, r, F_TEXT, line), "they cannot give it away");
    CHECK(rq(&w, T_CHAT_SEND, "4s", F_ROOM_ID, r, F_TEXT, "a dishwasher") && ev(&a, E_CHAT) && is(&a, F_TEXT, "a dishwasher"), "a wrong guess is ordinary chat");
    flush(&a);
    CHECK(rq(&w, T_CHAT_SEND, "4s", F_ROOM_ID, r, F_TEXT, line), "the right one");
    CHECK(ev(&a, E_GUESS) && strstr(msg_dup_str(&a.m, F_TEXT), "got it"), "is announced");
    CHECK(!had(&a, E_CHAT), "without being repeated");
    CHECK(ev(&a, E_GUESS) && strstr(msg_dup_str(&a.m, F_TEXT), word), "the turn ends when everyone has it");
    flush(&w);
    sleep(5);
    int turn = 0;
    for (int i = 0; i < 4 && !turn; i++) if (ev(&w, E_GUESS)) turn = msg_get(&w.m, F_BODY, NULL) && u(&w, F_USER_ID) == w.id;
    CHECK(turn, "then it is the next person's");
    flush(&w);
    CHECK(!rq(&w, T_GUESS, "4b", F_ROOM_ID, r, F_KIND, "", 1), "only whoever runs the room can stop it");
    CHECK(rq(&a, T_GUESS, "4b", F_ROOM_ID, r, F_KIND, "", 1) && ev(&w, E_GUESS) && strstr(msg_dup_str(&w.m, F_TEXT), "Points"), "which gives the points");
    CHECK(rq(&w, T_DRAW, "4b", F_ROOM_ID, r, F_STROKE, st1, 10), "the whiteboard is everyone's again");

    /* an old OpenSSL error lying about must not look like a lost connection */
    {
        static int none;
        ERR_raise(ERR_LIB_EVP, EVP_R_BAD_DECRYPT);
        conn_set_nonblocking(g.c);
        CHECK(!conn_pump(g.c, quiet, &none) && !conn_pump(g.c, quiet, &none), "an error from somewhere else does not end a connection");
        out(&g);
        CHECK(in(&g, "", "", "Guest", NULL), "the guest again");
    }

    /* leave it for the restart */
    CHECK(rq(&w, T_ROOM_LEAVE, "4", F_ROOM_ID, r) && rq(&a, T_ROOM_LEAVE, "4", F_ROOM_ID, r), "everyone leaves");
    CHECK(room_named(&g, "Stays") == r, "the permanent room stays, empty");
    CHECK(rq(&g, T_ROOM_JOIN, "4", F_ROOM_ID, r) && !rq(&g, T_ROOM_SET, "44", F_ROOM_ID, r, F_FLAGS, 0) && rq(&g, T_ROOM_LEAVE, "4", F_ROOM_ID, r), "a visitor cannot change that");
    CHECK(rq(&w, T_ROOM_LEAVE, "4", F_ROOM_ID, goes) && !room_named(&g, "Goes"), "the ordinary one closes");
    out(&w);
    CHECK(rq(&a, T_PM_SEND, "ss", F_LOGIN, "waiter", F_TEXT, "across a restart"), "a message to keep");
    CHECK(rq(&a, T_DROP_PUT, "s8", F_LOGIN, "waiter", F_SIZE, (uint64_t)N), "and a file for someone away");
    memcpy(ticket, msg_get(&a.m, F_TOKEN, NULL), 16);
    char hexed[40] = "";
    for (int i = 0; i < 16; i++) sprintf(hexed + i * 2, "%02x", msg_get(&a.m, F_DROP, NULL)[i]);
    CHECK(xfer(ticket, data, N, 1) == N && rq(&a, T_PM_SEND, "ss", F_LOGIN, "waiter", F_TEXT, hexed), "which is sent");

    /* what a deleted account leaves behind */
    CHECK(rq(&a, T_INVITE_ADD, ""), "one more invite");
    code = msg_dup_str(&a.m, F_INVITE);
    CHECK(signup("shortlived", "waiter-pass-1", code) && in(&x, "shortlived", "waiter-pass-1", "Short", k1), "one more member");
    CHECK(rq(&x, T_ROOM_CREATE, "s", F_NAME, "Orphan") && rq(&x, T_ROOM_SET, "44", F_ROOM_ID, u(&x, F_ROOM_ID), F_FLAGS, FL_KEEP), "with a permanent room");
    uint32_t orphan = room_named(&x, "Orphan");
    CHECK(rq(&a, T_ACCT_DELETE, "s", F_LOGIN, "shortlived"), "is deleted");
    usleep(700000);
    CHECK(rq(&a, T_INVITE_ADD, ""), "and someone else");
    code = msg_dup_str(&a.m, F_INVITE);
    CHECK(rq(&a, T_ACCT_SET, "ss4", F_LOGIN, "shortlived", F_PASSWORD, "waiter-pass-2", F_PERMS, 0x8df) && in(&x, "shortlived", "waiter-pass-2", "Other", k1), "gets the same name");
    CHECK(rq(&x, T_ROOM_JOIN, "4", F_ROOM_ID, orphan) && !rq(&x, T_ROOM_SET, "44", F_ROOM_ID, orphan, F_COUNT, 5), "but not the room");
    out(&x);
    CHECK(rq(&a, T_ROOM_SET, "44", F_ROOM_ID, orphan, F_FLAGS, 0) && !room_named(&a, "Orphan"), "which a moderator can close without entering it");
    out(&a); out(&g);
    printf(fails ? "%d FAILED\n" : "ALL 0.8 CHECKS PASSED\n", fails);
    return fails > 0;
}
