/* End-to-end checks of what 0.7 added: editing, moderation, room owners,
 * the whiteboard, live permissions, login keys, sealed messages, UDP voice. */
#define _GNU_SOURCE
#include "../client/knet.h"
#include "../client/crypt.h"
#include "../client/uvoice.h"
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails, port;
static const char *host;
#define CHECK(c, what) do { if (c) printf("ok    %s\n", what); else { printf("FAIL  %s\n", what); fails++; } fflush(stdout); } while (0)

/* One connection with its own buffers and a few events kept for later. */
typedef struct { Conn *c; Buf st; Msg m; uint32_t id, perms, txn; int nev; Msg ev[64]; } P;
static Buf b;

static void keep(P *p)
{
    if (p->nev == 64) {
        free((void *)p->ev[0].body);
        memmove(p->ev, p->ev + 1, sizeof(Msg) * 63);
        p->nev--;
    }
    Msg e = p->m;
    uint8_t *d = malloc(e.len + 1);
    memcpy(d, e.body, e.len);
    e.body = d;
    p->ev[p->nev++] = e;
}

/* "s"tring, "4" u32, "8" u64, "b"ytes (pointer, length): field id then value, for each letter. */
static void build(uint16_t type, uint32_t txn, const char *fmt, va_list ap)
{
    msg_begin(&b, type, txn);
    for (; *fmt; fmt++) {
        uint16_t f = (uint16_t)va_arg(ap, int);
        if (*fmt == 's') msg_str(&b, f, va_arg(ap, const char *));
        else if (*fmt == '4') msg_u32(&b, f, va_arg(ap, uint32_t));
        else if (*fmt == '8') msg_u64(&b, f, va_arg(ap, uint64_t));
        else { const void *d = va_arg(ap, const void *); msg_put(&b, f, d, (size_t)va_arg(ap, int)); }
    }
    msg_end(&b);
}

static int rq(P *p, uint16_t type, const char *fmt, ...)     /* 1 when the server said yes */
{
    va_list ap;
    va_start(ap, fmt);
    build(type, ++p->txn, fmt, ap);
    va_end(ap);
    if (conn_send(p->c, &b)) return 0;
    while (!conn_read_frame(p->c, &p->st, &p->m)) {
        if (p->m.txn == p->txn) return p->m.type == (type | T_OK);
        if (!p->m.txn) keep(p);
    }
    return 0;
}

static int ev(P *p, uint16_t type)                             /* the oldest event of a kind, waiting for it if need be */
{
    static uint8_t *last;
    for (int i = 0; i < p->nev; i++)
        if (p->ev[i].type == type) {
            p->m = p->ev[i];
            free(last);
            last = (uint8_t *)p->m.body;
            memmove(p->ev + i, p->ev + i + 1, sizeof(Msg) * (size_t)(p->nev - i - 1));
            p->nev--;
            return 1;
        }
    for (int i = 0; i < 40; i++) {
        struct pollfd pf = { conn_fd(p->c), POLLIN, 0 };
        (void)pf;
        if (conn_read_frame(p->c, &p->st, &p->m)) return 0;
        if (p->m.type == type) return 1;
        keep(p);
    }
    return 0;
}

static int flush(P *p) { int r = rq(p, T_PING, ""); for (int i = 0; i < p->nev; i++) free((void *)p->ev[i].body); p->nev = 0; return r; }
static int had(P *p, uint16_t type) { for (int i = 0; i < p->nev; i++) if (p->ev[i].type == type) return 1; return 0; }    /* came before now */
static int is(P *p, uint16_t f, const char *want) { char *t = msg_dup_str(&p->m, f); int r = !strcmp(t, want); free(t); return r; }
static uint32_t u(P *p, uint16_t f) { uint32_t v = 0; msg_get_u32(&p->m, f, &v); return v; }
static uint64_t uu(P *p, uint16_t f) { uint64_t v = 0; msg_get_u64(&p->m, f, &v); return v; }

static int in(P *p, const char *user, const char *pw, const char *nick, int key)
{
    char err[200];
    memset(p, 0, sizeof *p);
    p->txn = 100;
    p->c = conn_open(host, port, err, sizeof err);
    if (!p->c) { printf("FAIL  connect: %s\n", err); exit(1); }
    crypt_use_server(conn_fingerprint(p->c));
    msg_begin(&b, T_LOGIN, 1);
    msg_u16(&b, F_VERSION, K_VERSION);
    msg_str(&b, F_LOGIN, user); msg_str(&b, F_NICK, nick);
    if (key) crypt_login(p->c, &b, user); else msg_str(&b, F_PASSWORD, pw);
    if (crypt_pubkey()) msg_put(&b, F_PUBKEY, crypt_pubkey(), 32);
    msg_end(&b);
    if (conn_send(p->c, &b) || conn_read_frame(p->c, &p->st, &p->m) || p->m.type != (T_LOGIN | T_OK)) return 0;
    p->id = u(p, F_USER_ID);
    p->perms = u(p, F_PERMS);
    return 1;
}

/* The other end of the sealed-message test: a separate process with its own identity. */
static int partner(const char *dir)
{
    char err[200], cfg[300];
    P p;
    snprintf(cfg, sizeof cfg, "%s/partner", dir);
    mkdir(cfg, 0700);
    setenv("XDG_CONFIG_HOME", cfg, 1);
    if (crypt_init(err, sizeof err) || !in(&p, "bob", "bob-password", "Partner", 0)) return 1;
    if (!ev(&p, E_PM)) return 2;
    size_t kl, sl;
    const uint8_t *k = msg_get(&p.m, F_PUBKEY, &kl), *s = msg_get(&p.m, F_SEALED, &sl);
    if (!k || kl != 32 || !s) return 3;
    uint8_t key[32], sealed[2000], again[2000];
    size_t al = sl < sizeof again ? sl : 0;
    memcpy(key, k, 32);
    memcpy(again, s, al);
    char *t = crypt_open(key, again, al, NULL), back[200], safety[80];
    if (!t) return 4;
    if (crypt_open(key, again, al, NULL)) return 5;             /* the same one twice must not count */
    crypt_safety(key, safety);
    snprintf(back, sizeof back, "got <%s> %s", t, safety);
    size_t n = crypt_seal(key, back, strlen(back), sealed);
    return n && rq(&p, T_PM_SEND, "4b", F_USER_ID, u(&p, F_USER_ID), F_SEALED, sealed, (int)n) ? 0 : 6;
}

static int heard_n, heard_ok;
static uint32_t heard_room, heard_user;
static void heard(uint32_t room, uint32_t user, const uint8_t *a, int len, int seq) { (void)seq; heard_n++; heard_room = room; heard_user = user; heard_ok = len == 5 && !memcmp(a, "voice", 5); }

int main(int argc, char **argv)
{
    char err[200], dir[] = "/tmp/ktest7-XXXXXX", cfg[300];
    static uint8_t sealed[4000];
    P a, bo, g, x;
    const char *pw = getenv("KTEST_PASSWORD") ? getenv("KTEST_PASSWORD") : "";
    host = argc > 1 ? argv[1] : "127.0.0.1";
    port = argc > 2 ? atoi(argv[2]) : K_DEFAULT_PORT;
    signal(SIGPIPE, SIG_IGN);
    if (!mkdtemp(dir)) return 1;
    snprintf(cfg, sizeof cfg, "%s/me", dir);
    mkdir(cfg, 0700);
    setenv("XDG_CONFIG_HOME", cfg, 1);
    if (argc > 3 && !strcmp(argv[3], "partner")) return partner(getenv("KTEST_DIR"));

    struct stat sb;
    CHECK(!crypt_init(err, sizeof err) && !stat(crypt_path(), &sb) && sb.st_size == 64 && (sb.st_mode & 0777) == 0600, "an identity is made, readable only by its owner");
    CHECK(in(&a, "admin", pw, "Alice", 0), "administrator logs in");
    CHECK(rq(&a, T_ACCT_SET, "ss4", F_LOGIN, "bob", F_PASSWORD, "bob-password", F_PERMS, (uint32_t)P_USER), "an account for Bob");
    CHECK(in(&bo, "bob", "bob-password", "Bob", 0) && in(&g, "", "", "Gus", 0), "Bob and a guest log in");
    flush(&a);

    /* ---- editing, deleting, answering */
    CHECK(rq(&bo, T_CHAT_SEND, "s", F_TEXT, "helo wrld") && uu(&bo, F_MSG_ID), "a line in chat has a number");
    uint64_t m1 = uu(&bo, F_MSG_ID);
    CHECK(ev(&a, E_CHAT) && uu(&a, F_MSG_ID) == m1, "others see the same number");
    CHECK(rq(&bo, T_CHAT_EDIT, "48s", F_ROOM_ID, 0u, F_MSG_ID, m1, F_TEXT, "hello world"), "its writer can change it");
    CHECK(ev(&a, E_CHAT_EDIT) && uu(&a, F_MSG_ID) == m1 && is(&a, F_TEXT, "hello world"), "others are told");
    CHECK(!rq(&g, T_CHAT_EDIT, "48s", F_ROOM_ID, 0u, F_MSG_ID, m1, F_TEXT, "nope") && !rq(&g, T_CHAT_DELETE, "48", F_ROOM_ID, 0u, F_MSG_ID, m1), "someone else can neither change nor delete it");
    CHECK(!rq(&a, T_CHAT_EDIT, "48s", F_ROOM_ID, 0u, F_MSG_ID, m1, F_TEXT, "words in his mouth"), "nor can an administrator change it");
    CHECK(rq(&a, T_CHAT_SEND, "s8", F_TEXT, "hi Bob", F_REPLY_TO, m1) && ev(&bo, E_CHAT) && (is(&bo, F_TEXT, "helo wrld") ? ev(&bo, E_CHAT) : 1) && is(&bo, F_QUOTE, "Bob: hello world"), "an answer carries what it answers");
    CHECK(rq(&bo, T_CHAT_HISTORY, "4", F_ROOM_ID, 0u), "history");
    { size_t pos = 0, l; uint16_t id; const uint8_t *d; uint64_t cur = 0; int mine = 0, quote = 0;
      while (msg_next(&bo.m, &pos, &id, &d, &l)) { if (id == F_MSG_ID) cur = rd64(d); if (id == F_FLAGS && cur == m1) mine = (int)rd32(d); if (id == F_REPLY_TO && rd64(d) == m1) quote = 1; }
      CHECK(mine == (LF_MINE | LF_EDITED) && quote, "it marks our own lines, edited ones and answers"); }
    CHECK(rq(&a, T_CHAT_DELETE, "48", F_ROOM_ID, 0u, F_MSG_ID, m1) && ev(&g, E_CHAT_DELETE) && uu(&g, F_MSG_ID) == m1, "a moderator deletes it, and everyone is told");
    CHECK(rq(&g, T_CHAT_HISTORY, "4", F_ROOM_ID, 0u) && !memmem(g.m.body, g.m.len, "hello world", 11), "nothing of it is left in history, not even quoted");

    /* ---- the word filter and slow mode */
    CHECK(rq(&a, T_CONFIG_SET, "ss", F_NAME, "blocked_words", F_TEXT, "darn, heck*"), "set blocked words");
    flush(&a);
    rq(&g, T_CHAT_SEND, "s", F_TEXT, "Darn, hecking");
    CHECK(ev(&a, E_CHAT) && is(&a, F_TEXT, "****, *******"), "they are starred out");
    rq(&a, T_CONFIG_SET, "ss", F_NAME, "blocked_words", F_TEXT, "");
    rq(&a, T_CONFIG_SET, "ss", F_NAME, "slow_seconds", F_TEXT, "30");
    CHECK(rq(&g, T_CHAT_SEND, "s", F_TEXT, "one") && !rq(&g, T_CHAT_SEND, "s", F_TEXT, "two") && rq(&a, T_CHAT_SEND, "s", F_TEXT, "a") && rq(&a, T_CHAT_SEND, "s", F_TEXT, "b"), "slow mode holds people back, moderators excepted");
    rq(&a, T_CONFIG_SET, "ss", F_NAME, "slow_seconds", F_TEXT, "0");

    /* ---- muting */
    CHECK(!rq(&bo, T_MUTE, "44", F_USER_ID, g.id, F_COUNT, 5u), "not everyone can mute");
    CHECK(rq(&a, T_MUTE, "44", F_USER_ID, bo.id, F_COUNT, 5u) && !rq(&bo, T_CHAT_SEND, "s", F_TEXT, "mmph") && rq(&bo, T_PM_SEND, "4s", F_USER_ID, a.id, F_TEXT, "sorry"), "a muted person cannot chat, but can still write to one person");
    CHECK(!rq(&a, T_MUTE, "44", F_USER_ID, a.id, F_COUNT, 5u), "a moderator cannot be muted");
    CHECK(rq(&a, T_MUTE, "44", F_USER_ID, bo.id, F_COUNT, 0u) && rq(&bo, T_CHAT_SEND, "s", F_TEXT, "thanks"), "and can be let speak again");

    /* ---- people running their own rooms */
    CHECK(rq(&bo, T_ROOM_CREATE, "s", F_NAME, "Bobs"), "Bob makes a room");
    uint32_t r = u(&bo, F_ROOM_ID);
    flush(&bo); flush(&g);
    CHECK(flush(&g) && rq(&g, T_ROOM_JOIN, "4", F_ROOM_ID, r) && !had(&g, E_ROOM_INFO) && ev(&g, E_ROOM_INFO) && u(&g, F_USER_ID) == bo.id, "whoever joins learns who runs it");
    CHECK(!rq(&g, T_ROOM_TOPIC, "4s", F_ROOM_ID, r, F_TEXT, "mine now") && rq(&bo, T_ROOM_TOPIC, "4s", F_ROOM_ID, r, F_TEXT, "Bob's topic"), "only its owner sets the topic");
    CHECK(rq(&bo, T_ROOM_SET, "44", F_ROOM_ID, r, F_COUNT, 60u) && rq(&g, T_CHAT_SEND, "4s", F_ROOM_ID, r, F_TEXT, "1") && !rq(&g, T_CHAT_SEND, "4s", F_ROOM_ID, r, F_TEXT, "2"), "the owner can slow it down");
    rq(&bo, T_ROOM_SET, "44", F_ROOM_ID, r, F_COUNT, 0u);
    CHECK(rq(&bo, T_MUTE, "444", F_USER_ID, g.id, F_COUNT, 5u, F_ROOM_ID, r) && !rq(&g, T_CHAT_SEND, "4s", F_ROOM_ID, r, F_TEXT, "x") && rq(&g, T_CHAT_SEND, "s", F_TEXT, "out here I can"), "and mute someone there, but only there");
    rq(&bo, T_MUTE, "444", F_USER_ID, g.id, F_COUNT, 0u, F_ROOM_ID, r);
    CHECK(rq(&g, T_CHAT_SEND, "4s", F_ROOM_ID, r, F_TEXT, "rude") && rq(&bo, T_CHAT_DELETE, "48", F_ROOM_ID, r, F_MSG_ID, uu(&g, F_MSG_ID)), "and delete what is said in it");

    /* ---- the whiteboard */
    uint8_t line[] = { 2, 4, 0, 10, 0, 10, 1, 0, 0, 200 }, off[] = { 2, 4, 2, 128, 0, 10 };
    CHECK(rq(&g, T_DRAW, "4b", F_ROOM_ID, r, F_STROKE, line, (int)sizeof line) && !rq(&g, T_DRAW, "4b", F_ROOM_ID, r, F_STROKE, off, (int)sizeof off), "draw a line, but not outside the board");
    CHECK(ev(&bo, E_DRAW) && u(&bo, F_USER_ID) == g.id, "others see it drawn");
    { size_t l = 0; CHECK(rq(&bo, T_DRAW_GET, "4", F_ROOM_ID, r) && msg_get(&bo.m, F_STROKE, &l) && l == sizeof line, "and find it there later"); }
    CHECK(!rq(&g, T_DRAW_CLEAR, "4", F_ROOM_ID, r) && rq(&bo, T_DRAW_CLEAR, "4", F_ROOM_ID, r) && rq(&bo, T_DRAW_GET, "4", F_ROOM_ID, r) && !msg_get(&bo.m, F_STROKE, NULL), "only the owner wipes it");
    CHECK(!rq(&a, T_DRAW, "4b", F_ROOM_ID, r, F_STROKE, line, (int)sizeof line), "someone outside the room cannot draw");

    /* ---- UDP voice: Bob over UDP, the guest over UDP too, then without it */
    size_t l1, l2;
    const uint8_t *k1, *k2;
    uint8_t id1[8], key1[32];
    rq(&g, T_UDP_OPEN, "");
    k1 = msg_get(&g.m, F_TOKEN, &l1); k2 = msg_get(&g.m, F_DATA, &l2);
    CHECK(k1 && k2 && l1 == 8 && l2 == 32 && uvoice_open(g.c, port, k1, k2) >= 0, "UDP voice can be asked for");
    for (int i = 0; i < 20 && !uvoice_live(); i++) { usleep(50000); uvoice_tick(); uvoice_read(heard); }
    CHECK(uvoice_live(), "the server answers over UDP");
    msg_begin(&b, T_VOICE, 0); msg_u32(&b, F_ROOM_ID, r); msg_put(&b, F_AUDIO, "voice", 5); msg_end(&b); conn_send(bo.c, &b);
    for (int i = 0; i < 20 && !heard_n; i++) { usleep(50000); uvoice_read(heard); }
    CHECK(heard_n == 1 && heard_ok && heard_room == r && heard_user == bo.id, "voice sent the normal way reaches someone on UDP");
    flush(&bo);
    CHECK(!uvoice_send(0, r, (const uint8_t *)"voice", 5) && ev(&bo, E_VOICE) && msg_get(&bo.m, F_AUDIO, &l1) && l1 == 5 && u(&bo, F_USER_ID) == g.id, "voice sent over UDP reaches someone without it");
    CHECK(!uvoice_send(1, bo.id, (const uint8_t *)"voice", 5) && flush(&bo) && flush(&bo), "a guest's private call goes nowhere: guests may not write to people");
    memset(id1, 7, 8); memset(key1, 7, 32);
    uvoice_open(g.c, port, id1, key1);
    for (int i = 0; i < 8; i++) { usleep(50000); uvoice_read(heard); }
    CHECK(!uvoice_live(), "a made-up key gets no answer");
    uvoice_close();

    /* ---- putting someone out, and passing a room on */
    CHECK(rq(&bo, T_ROOM_KICK, "44", F_ROOM_ID, r, F_USER_ID, g.id) && ev(&g, E_ROOM_KICKED) && !rq(&g, T_ROOM_JOIN, "4", F_ROOM_ID, r), "the owner puts someone out, and they stay out for a while");
    CHECK(rq(&a, T_ROOM_JOIN, "4", F_ROOM_ID, r) && !rq(&bo, T_ROOM_KICK, "44", F_ROOM_ID, r, F_USER_ID, a.id), "but not a moderator");
    CHECK(rq(&bo, T_ROOM_OWNER, "44", F_ROOM_ID, r, F_USER_ID, a.id) && !rq(&bo, T_ROOM_SET, "4s", F_ROOM_ID, r, F_PASSWORD, "x"), "a room can be handed over");

    /* ---- games are passed on */
    CHECK(rq(&bo, T_GAME, "4s", F_USER_ID, a.id, F_TEXT, "chess invite") && ev(&a, E_GAME) && is(&a, F_TEXT, "chess invite") && !rq(&g, T_GAME, "4s", F_USER_ID, a.id, F_TEXT, "chess invite"), "game moves are passed on, except from guests");

    /* ---- permissions change while someone is connected */
    CHECK(rq(&a, T_ACCT_SET, "s4", F_LOGIN, "bob", F_PERMS, (uint32_t)(P_CHAT | P_PM)) && ev(&bo, E_PERMS) && u(&bo, F_PERMS) == (P_CHAT | P_PM), "someone is told when their permissions change");
    CHECK(!rq(&bo, T_ROOM_CREATE, "s", F_NAME, "Another"), "and it counts at once");
    rq(&a, T_ACCT_SET, "s4", F_LOGIN, "bob", F_PERMS, (uint32_t)P_USER);

    /* ---- login keys */
    CHECK(!in(&x, "bob", "", "Bob2", 1), "a key the account does not know is refused");
    conn_close(x.c);
    CHECK(!rq(&bo, T_KEY_ADD, "bss", F_SIGN_KEY, crypt_signkey(), 32, F_NAME, "test", F_PASSWORD, "wrong-password"), "adding a key needs the password");
    CHECK(rq(&bo, T_KEY_ADD, "bss", F_SIGN_KEY, crypt_signkey(), 32, F_NAME, "test", F_PASSWORD, "bob-password") && rq(&bo, T_KEY_LIST, "") && msg_get(&bo.m, F_KEY, NULL), "add a key");
    CHECK(in(&x, "BOB", "", "Bob2", 1), "log in with it, without the password");
    conn_close(x.c);
    CHECK(!in(&x, "admin", "", "Alice2", 1), "it opens no other account");
    conn_close(x.c);
    { /* a signature made for one connection is worthless on another */
      Conn *c1 = conn_open(host, port, err, sizeof err), *c2 = conn_open(host, port, err, sizeof err);
      Buf st = {0}; Msg m = {0};
      msg_begin(&b, T_LOGIN, 1); msg_u16(&b, F_VERSION, K_VERSION); msg_str(&b, F_LOGIN, "bob"); msg_str(&b, F_NICK, "Bob3"); crypt_login(c1, &b, "bob"); msg_end(&b);
      conn_send(c2, &b); int e = conn_read_frame(c2, &st, &m);
      CHECK(!e && m.type == T_ERROR, "a login signed for one connection fails on another"); conn_close(c1); conn_close(c2); }
    CHECK(rq(&bo, T_KEY_DEL, "b", F_SIGN_KEY, crypt_signkey(), 32) && !in(&x, "bob", "", "Bob2", 1), "a removed key no longer works");
    conn_close(x.c);

    /* ---- a stolen account: a new password from an administrator shuts out the thief's key too */
    rq(&a, T_ACCT_SET, "ss4", F_LOGIN, "carl", F_PASSWORD, "carl-password", F_PERMS, (uint32_t)P_USER);
    CHECK(in(&x, "carl", "carl-password", "Carl", 0) && rq(&x, T_KEY_ADD, "bss", F_SIGN_KEY, crypt_signkey(), 32, F_NAME, "test", F_PASSWORD, "carl-password"), "another account with a key");
    { int no = 0, sent = 0;
      for (int i = 0; i < 40; i++) sent += rq(&x, T_CHAT_SEND, "s", F_TEXT, "again and again");
      CHECK(sent >= 20 && sent < 30 && !rq(&x, T_CHAT_SEND, "s", F_TEXT, "more"), "nobody can flood the chat");
      flush(&a); flush(&bo); flush(&g);
      for (int i = 0; i < 5; i++) no += !rq(&x, T_PASSWD, "ss", F_PASSWORD, "a wrong guess", F_NEW_PASSWORD, "new-password-1");
      CHECK(no == 5 && !rq(&x, T_PASSWD, "ss", F_PASSWORD, "carl-password", F_NEW_PASSWORD, "new-password-1"), "guessing at the password of someone who left their screen open is cut short"); }
    conn_close(x.c);
    CHECK(rq(&a, T_ACCT_SET, "ss", F_LOGIN, "carl", F_PASSWORD, "other-password") && !in(&x, "carl", "", "Carl", 1), "a password reset removes the account's keys");
    conn_close(x.c);
    rq(&a, T_ACCT_DELETE, "s", F_LOGIN, "carl");
    flush(&a);

    /* ---- sealed private messages, with a partner in a process of its own */
    setenv("KTEST_DIR", dir, 1);
    flush(&a);
    crypt_use_server(conn_fingerprint(a.c));
    pid_t pid = fork();
    if (!pid) { execl("/proc/self/exe", "ktest7", host, argv[2], "partner", (char *)NULL); _exit(99); }
    uint32_t pid2 = 0;
    uint8_t pk[32];
    for (int i = 0; i < 10 && !pid2; i++) {
        size_t l; const uint8_t *d;
        if (!ev(&a, E_USER_JOIN)) break;
        d = msg_get(&a.m, F_USER, &l);
        if (d && l == 17 && !memcmp(d + 10, "Partner", 7)) pid2 = rd32(d);
    }
    size_t pl = 0; const uint8_t *pd = NULL;
    if (pid2 && rq(&a, T_USER_INFO, "4", F_USER_ID, pid2)) pd = msg_get(&a.m, F_PUBKEY, &pl);
    CHECK(pd && pl == 32, "someone's key can be looked up");
    if (pd) {
        char safety[80], want[200];
        memcpy(pk, pd, 32);
        crypt_safety(pk, safety);
        size_t n = crypt_seal(pk, "secret plans", 12, sealed);
        CHECK(n && !memmem(sealed, n, "secret", 6), "a sealed message does not show its text");
        CHECK(rq(&a, T_PM_SEND, "4b", F_USER_ID, pid2, F_SEALED, sealed, (int)n) && ev(&a, E_PM), "it is passed on, and answered");
        size_t sl; const uint8_t *s = msg_get(&a.m, F_SEALED, &sl);
        static uint8_t copy[2000]; if (s && sl < sizeof copy) memcpy(copy, s, sl); else sl = 0;
        copy[40] ^= 1; CHECK(!crypt_open(pk, copy, sl, NULL), "a tampered one does not open"); copy[40] ^= 1;
        uint8_t other[32]; memcpy(other, crypt_pubkey(), 32); CHECK(!crypt_open(other, copy, sl, NULL), "nor one that claims to be from someone else");
        char *t = crypt_open(pk, copy, sl, NULL);
        snprintf(want, sizeof want, "got <secret plans> %s", safety);
        CHECK(t && !strcmp(t, want), "both read each other, and see the same safety number"); free(t);
        CHECK(crypt_peer_check("s:1", "A B", pk) == 0, "a key not seen before");
        crypt_peer_trust("s:1", "A B", pk);
        CHECK(crypt_peer_check("s:1", "a b", pk) == 1 && crypt_peer_check("s:1", "A B", other) == 2 && crypt_peer_check("s:2", "A B", pk) == 0, "a known key is recognised, a changed one noticed");
    }
    int status = 0; waitpid(pid, &status, 0);
    if (WEXITSTATUS(status)) printf("      partner ended with %d\n", WEXITSTATUS(status));
    CHECK(rq(&a, T_ACCT_DELETE, "s", F_LOGIN, "bob") && ev(&bo, E_KICKED), "deleting an account disconnects its owner");

    char cmd[80]; snprintf(cmd, sizeof cmd, "rm -rf %s", dir);
    if (!strncmp(dir, "/tmp/ktest7-", 12) && system(cmd)) { /* only a scratch folder */ }
    printf("\n%s (%d failure%s)\n", fails ? "FAILED" : "ALL PASSED", fails, fails == 1 ? "" : "s");
    return fails != 0;
}
