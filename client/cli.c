/*
 * kodiak-cli: a terminal client for Kodiak servers.
 *
 * For SSH sessions and machines without X. It speaks the same protocol as
 * the Window Maker client through the same network code (knet.c): chat,
 * rooms, private messages, files, news and messages for people who are
 * away. Type /help once connected.
 *
 *   kodiak-cli [-l LOGIN] [-n NICK] host[:port]
 */
#define _GNU_SOURCE
#include "knet.h"
#include "crypt.h"
#include <ctype.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

typedef struct { uint32_t id, perms; char nick[100]; } User;

static Conn *conn;
static char host[256];
static int port = K_DEFAULT_PORT;
static uint32_t txn = 1, my_id, perms, room;       /* room 0 is the main chat */
static char room_name[64] = "main chat", cwd[1024];
static User *users;
static int nusers;
static int xpipe[2];
static int bot;                     /* --bot: lines for a program to read, not a person */

/* the reply call() is waiting for */
static uint32_t want_txn;
static uint8_t *reply_copy;
static Msg reply;
static int got_reply;

static void out(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    fflush(stdout);
}

static void stamp(uint64_t when)
{
    char ts[16];
    time_t t = when ? (time_t)when : time(NULL);
    if (bot)
        return;
    fmt_time(ts, sizeof ts, "%H:%M", t);
    out("[%s] ", ts);
}

static User *find_user(uint32_t id)
{
    for (int i = 0; i < nusers; i++)
        if (users[i].id == id)
            return &users[i];
    return NULL;
}

static const char *nick_of(uint32_t id)
{
    User *u = find_user(id);
    return u ? u->nick : "someone";
}

static void put_user(const uint8_t *d, size_t l)
{
    if (l < 10)
        return;
    User u, *old;
    memset(&u, 0, sizeof u);
    u.id = rd32(d);
    u.perms = rd32(d + 6);
    memcpy(u.nick, d + 10, l - 10 < sizeof u.nick - 1 ? l - 10 : sizeof u.nick - 1);
    text_clean(u.nick, 0);
    if ((old = find_user(u.id)))
        *old = u;
    else {
        users = realloc(users, sizeof(User) * (size_t)(nusers + 1));
        users[nusers++] = u;
    }
}

/* Text from the network, made safe for a terminal (text_clean also turns
 * escape characters into '?'). */
static char *str(const Msg *m, uint16_t id, int multiline)
{
    char *s = msg_dup_str(m, id);
    text_clean(s, multiline);
    return s;
}

/* A field for a bot line: one line, no tabs, so fields stay apart. */
static char *flat(char *s)
{
    for (char *p = s; *p; p++)
        if (*p == '\t' || *p == '\n' || *p == '\r')
            *p = ' ';
    return s;
}

/* The last message we said and the last one we heard where we are now, for
 * /edit, /delete and /reply. */
static uint64_t last_mine, last_heard;

static const char *server_key(void)
{
    static char s[300];
    snprintf(s, sizeof s, "%s:%d", host, port);
    return s;
}

/* The text of a private message, opened if it was encrypted; *how says
 * which. NULL when it cannot be read. */
static char *pm_text(const Msg *m, const char *nick, const char **how)
{
    size_t kl, sl;
    const uint8_t *k = msg_get(m, F_PUBKEY, &kl), *s = msg_get(m, F_SEALED, &sl);
    *how = "not encrypted";
    if (!s)
        return str(m, F_TEXT, 1);
    char *t = k && kl == 32 ? crypt_open(k, s, sl, NULL) : NULL;
    if (t) {
        int known = crypt_peer_check(server_key(), nick, k);
        text_clean(t, 1);
        *how = known == 2 ? "KEY CHANGED, see /key" : "encrypted";
        if (!known)
            crypt_peer_trust(server_key(), nick, k);
        char *file = strstr(t, "\nKF1 ");        /* the key to a file, of no use here */
        if (file)
            *file = 0;
    }
    return t;
}

static void poll_out(const Msg *m)
{
    char *q = str(m, F_TEXT, 0), *by = str(m, F_NICK, 0);
    uint32_t flags = 0;
    size_t pos = 0, l;
    uint16_t id;
    const uint8_t *d;
    int n = 0;
    msg_get_u32(m, F_FLAGS, &flags);
    if (bot)
        out("poll\t%s\t%s\t%s", flags & FL_CLOSED ? "closed" : "open", flat(by), flat(q));
    else {
        stamp(0);
        out("-- poll by %s%s: %s\n", by, flags & FL_CLOSED ? " (ended)" : "", q);
    }
    while (msg_next(m, &pos, &id, &d, &l))
        if (id == F_OPTION && l > 4) {
            char *o = malloc(l - 3);
            memcpy(o, d + 4, l - 4);
            o[l - 4] = 0;
            text_clean(o, 0);
            if (bot)
                out("\t%s=%u", flat(o), rd32(d));
            else
                out("       %d) %s - %u\n", ++n, o, rd32(d));
            free(o);
        }
    if (bot)
        out("\n");
    else if (!(flags & FL_CLOSED))
        out("       vote with /vote N\n");
    free(q);
    free(by);
}

/* The same events as below, one per line with tabs between the fields,
 * for a program: kind, then what belongs to it. Our own lines are left
 * out, so a bot that answers chat does not talk to itself. */
static void bot_event(const Msg *m, uint32_t uid, uint32_t rid)
{
    size_t l;
    const uint8_t *d;
    char *nick = str(m, F_NICK, 0), *text = str(m, F_TEXT, 1);
    flat(nick);
    flat(text);
    switch (m->type) {
    case E_CHAT:
        d = msg_get(m, F_EMOTE, &l);
        if (uid != my_id)
            out("%s\t%s\t%s\t%s\n", d && l == 1 && d[0] == 1 ? "emote" : "chat", rid ? "room" : "main", nick, text);
        break;
    case E_PM: {
        const char *how;
        char *t = pm_text(m, nick, &how);
        if (t)
            out("pm\t%s\t%s\t%s\n", nick, flat(t), how[0] == 'e' ? "encrypted" : how[0] == 'K' ? "key-changed" : "plain");
        free(t);
        break;
    }
    case E_CHAT_EDIT: out("edit\t%s\t%s\n", rid ? "room" : "main", text); break;
    case E_CHAT_DELETE: out("delete\t%s\n", rid ? "room" : "main"); break;
    case E_MUTED: out("muted\t%s\t%s\n", rid ? "room" : "main", text); break;
    case E_PERMS: msg_get_u32(m, F_PERMS, &perms); break;
    case E_ROOM_KICKED: room = 0; out("putout\t%s\n", text); break;
    case E_MAIL: {
        char *from = str(m, F_AUTHOR, 0);
        out("mail\t%s\t%s\n", flat(from), text);
        free(from);
        break;
    }
    case E_USER_JOIN:
    case E_USER_CHANGE:
        if ((d = msg_get(m, F_USER, &l)) && l >= 10) {
            int known = find_user(rd32(d)) != NULL;
            char before[100];
            snprintf(before, sizeof before, "%s", known ? nick_of(rd32(d)) : "");
            put_user(d, l);
            if (!known)
                out("join\t%s\n", nick_of(rd32(d)));
            else if (strcmp(before, nick_of(rd32(d))))
                out("nick\t%s\t%s\n", before, nick_of(rd32(d)));
        }
        break;
    case E_USER_LEAVE:
        out("leave\t%s\n", nick_of(uid));
        for (int i = 0; i < nusers; i++)
            if (users[i].id == uid) {
                memmove(&users[i], &users[i + 1], sizeof(User) * (size_t)(nusers - i - 1));
                nusers--;
                break;
            }
        break;
    case E_ROOM_JOIN: out("roomjoin\t%s\n", nick_of(uid)); break;
    case E_ROOM_LEAVE: out("roomleave\t%s\n", nick_of(uid)); break;
    case E_ROOM_TOPIC: out("topic\t%s\t%s\n", nick, text); break;
    case E_MUSIC_INFO: out("music\t%s\t%s\n", nick_of(uid), text); break;
    case E_NEWS_POSTED: out("news\n"); break;
    case E_BROADCAST: out("announce\t%s\n", text); break;
    case E_PICTURE: if (uid != my_id) out("picture\t%s\t%s\n", rid ? "room" : "main", nick); break;
    case E_POLL: poll_out(m); break;
    case E_KICKED:
        out("kicked\t%s\n", text);
        exit(0);
    default: break;
    }
    free(nick);
    free(text);
}

static void on_event(const Msg *m)
{
    uint32_t uid = 0, rid = 0;
    size_t l;
    const uint8_t *d;
    msg_get_u32(m, F_USER_ID, &uid);
    msg_get_u32(m, F_ROOM_ID, &rid);
    uint64_t mid = 0;
    if (m->type == E_CHAT && rid == room && msg_get_u64(m, F_MSG_ID, &mid))
        *(uid == my_id ? &last_mine : &last_heard) = mid;
    if (bot) {
        bot_event(m, uid, rid);
        return;
    }
    switch (m->type) {
    case E_CHAT: {
        char *nick = str(m, F_NICK, 0), *text = str(m, F_TEXT, 0);
        uint64_t when = 0;
        msg_get_u64(m, F_TIME, &when);
        d = msg_get(m, F_EMOTE, &l);
        char *quote = str(m, F_QUOTE, 0);
        stamp(when);
        if (rid)
            out("(room) ");
        if (*quote)
            out("(> %.60s) ", quote);
        free(quote);
        out(d && l == 1 && d[0] == 1 ? "* %s %s\n" : "<%s> %s\n", nick, text);
        free(nick);
        free(text);
        break;
    }
    case E_PM: {
        const char *how;
        char *nick = str(m, F_NICK, 0), *text = pm_text(m, nick, &how);
        stamp(0);
        if (text)
            out("*private, %s* <%s> %s   (answer with /msg %s ...)\n", how, nick, text, nick);
        else
            out("*private* %s sent something that could not be read: altered, repeated, or for another key\n", nick);
        free(nick);
        free(text);
        break;
    }
    case E_MAIL: {
        char *from = str(m, F_AUTHOR, 0), *text = str(m, F_TEXT, 1);
        stamp(0);
        out("*left for you* by %s: %s\n", from, text);
        free(from);
        free(text);
        break;
    }
    case E_USER_JOIN:
    case E_USER_CHANGE:
        if ((d = msg_get(m, F_USER, &l)) && l >= 10) {
            int known = find_user(rd32(d)) != NULL;
            char before[100];
            snprintf(before, sizeof before, "%s", known ? nick_of(rd32(d)) : "");
            put_user(d, l);
            stamp(0);
            if (!known)
                out("-- %s joined\n", nick_of(rd32(d)));
            else if (strcmp(before, nick_of(rd32(d))))
                out("-- %s is now known as %s\n", before, nick_of(rd32(d)));
            else
                out("-- %s changed their profile\n", before);
        }
        break;
    case E_USER_LEAVE:
        stamp(0);
        out("-- %s left\n", nick_of(uid));
        for (int i = 0; i < nusers; i++)
            if (users[i].id == uid) {
                memmove(&users[i], &users[i + 1], sizeof(User) * (size_t)(nusers - i - 1));
                nusers--;
                break;
            }
        break;
    case E_ROOM_JOIN:
        stamp(0);
        out("-- %s joined the room\n", nick_of(uid));
        break;
    case E_ROOM_LEAVE:
        stamp(0);
        out("-- %s left the room\n", nick_of(uid));
        break;
    case E_ROOM_TOPIC: {
        char *t = str(m, F_TEXT, 0), *who = str(m, F_NICK, 0);
        stamp(0);
        out("-- %s set the room topic: %s\n", who, t);
        free(t);
        free(who);
        break;
    }
    case E_MUSIC_INFO: {
        char *t = str(m, F_TEXT, 0);
        stamp(0);
        if (*t)
            out("-- %s is playing music in the room: %s (not heard in a terminal)\n", nick_of(uid), t);
        else
            out("-- the music stopped\n");
        free(t);
        break;
    }
    case E_POLL:
        poll_out(m);
        break;
    case E_GUESS: {
        char *t = str(m, F_TEXT, 0), *word = str(m, F_BODY, 0);
        stamp(0);
        out("-- %s\n", t);
        if (*word)
            out("-- it is your turn, but there is nothing to draw on here\n");
        free(t);
        free(word);
        break;
    }
    case E_PICTURE: {
        char *nick = str(m, F_NICK, 0);
        stamp(0);
        out("-- %s showed a picture (not seen in a terminal)\n", nick);
        free(nick);
        break;
    }
    case E_CHAT_EDIT: {
        char *t = str(m, F_TEXT, 0);
        stamp(0);
        out("-- a message was changed to: %s\n", t);
        free(t);
        break;
    }
    case E_CHAT_DELETE:
        stamp(0);
        out("-- a message was deleted\n");
        break;
    case E_MUTED: {
        char *t = str(m, F_TEXT, 0);
        stamp(0);
        out("-- %s\n", t);
        free(t);
        break;
    }
    case E_PERMS:
        msg_get_u32(m, F_PERMS, &perms);
        out("-- an administrator changed what you are allowed to do here\n");
        break;
    case E_ROOM_INFO: {
        uint32_t slow = 0;
        msg_get_u32(m, F_COUNT, &slow);
        out("-- %s runs this room%s", uid ? nick_of(uid) : "nobody here", slow ? "" : "\n");
        if (slow)
            out("; one line every %u seconds\n", slow);
        break;
    }
    case E_ROOM_KICKED: {
        char *t = str(m, F_TEXT, 0);
        room = 0;
        snprintf(room_name, sizeof room_name, "main chat");
        out("-- %s You are back in the main chat.\n", t);
        free(t);
        break;
    }
    case E_GAME: {
        char *t = str(m, F_TEXT, 0), *nick = str(m, F_NICK, 0);
        if (strstr(t, " invite "))
            out("-- %s wants to play %.*s, which needs the windowed client\n", nick, (int)strcspn(t, " "), t);
        free(t);
        free(nick);
        break;
    }
    case E_NEWS_POSTED:
        stamp(0);
        out("-- there is a new post on the news board (/news)\n");
        break;
    case E_BROADCAST: {
        char *t = str(m, F_TEXT, 1);
        stamp(0);
        out("*** SERVER ANNOUNCEMENT: %s\n", t);
        free(t);
        break;
    }
    case E_KICKED: {
        char *t = str(m, F_TEXT, 0);
        out("\n%s\n", *t ? t : "You were disconnected.");
        free(t);
        exit(0);
    }
    default:
        break;      /* voice and room-list changes mean nothing in a terminal */
    }
}

static void on_frame(const Msg *m, void *ud)
{
    (void)ud;
    if (m->txn == 0) {
        on_event(m);
        return;
    }
    if (m->txn == want_txn && !got_reply) {
        free(reply_copy);
        reply_copy = malloc(m->len + 1);
        memcpy(reply_copy, m->body, m->len);
        reply = *m;
        reply.body = reply_copy;
        got_reply = 1;
    }
}

static void lost(void)
{
    out(bot ? "lost\n" : "\nThe connection to the server was lost.\n");
    exit(1);
}

/* Send the request in `b` and wait for its answer, showing whatever else
 * arrives meanwhile. Returns 1 on success; prints the server's reason and
 * returns 0 on refusal. */
static int call(Buf *b, uint32_t id)
{
    msg_end(b);
    want_txn = id;
    got_reply = 0;
    if (conn_send(conn, b))
        lost();
    for (int waited = 0; !got_reply && waited < 30000;) {
        struct pollfd p = { conn_fd(conn), POLLIN, 0 };
        if (poll(&p, 1, 200) == 0)
            waited += 200;
        if (conn_pump(conn, on_frame, NULL) < 0 && !got_reply)
            lost();
    }
    if (!got_reply) {
        out("The server did not answer.\n");
        return 0;
    }
    if (reply.type == T_ERROR) {
        char *t = str(&reply, F_TEXT, 0);
        out("! %s\n", *t ? t : "The server refused.");
        free(t);
        return 0;
    }
    return 1;
}

static uint32_t next(Buf *b, uint16_t type)
{
    if (++txn == 0)
        txn = 1;
    msg_begin(b, type, txn);
    return txn;
}

static void human(uint64_t n, char *o, size_t len)
{
    const char *u[] = { "B", "KB", "MB", "GB", "TB" };
    double v = (double)n;
    int i = 0;
    while (v >= 1024 && i < 4) {
        v /= 1024;
        i++;
    }
    snprintf(o, len, i ? "%.1f %s" : "%.0f %s", v, u[i]);
}

/* ------------------------------------------------------------ trust on first use */

static int trusted(const uint8_t *fp)
{
    char path[1100], dir[1024], line[400], key[300], text[96], answer[16];
    const char *cfg = getenv("XDG_CONFIG_HOME");
    if (cfg && *cfg)
        snprintf(dir, sizeof dir, "%s/kodiak", cfg);
    else
        snprintf(dir, sizeof dir, "%s/.config/kodiak", getenv("HOME") ? getenv("HOME") : ".");
    snprintf(path, sizeof path, "%s/known_servers", dir);
    snprintf(key, sizeof key, "%s:%d", host, port);
    fp_text(fp, text);
    int seen_other = 0;
    FILE *f = fopen(path, "r");
    while (f && fgets(line, sizeof line, f)) {
        char k[300], v[100];
        if (sscanf(line, "%299s %99s", k, v) == 2 && !strcmp(k, key)) {
            if (!strcmp(v, text)) {
                fclose(f);
                return 1;
            }
            seen_other = 1;
        }
    }
    if (f)
        fclose(f);
    if (seen_other)
        out("WARNING: %s is NOT presenting the identity it had before.\n"
            "Someone may be intercepting the connection, or the server was reinstalled.\n", key);
    else
        out("First connection to %s.\n", key);
    if (bot) {
        if (seen_other) {
            fprintf(stderr, "kodiak-cli: refusing to connect; remove the old line for %s from %s if the change is expected\n", key, path);
            return 0;
        }
        fprintf(stderr, "kodiak-cli: trusting %s from now on, fingerprint %s\n", key, text);
    } else {
        out("Fingerprint: %s\nTrust it? (yes/no) ", text);
        if (!fgets(answer, sizeof answer, stdin) || strncasecmp(answer, "y", 1))
            return 0;
    }
    char parent[1024];
    snprintf(parent, sizeof parent, "%s", dir);
    char *slash = strrchr(parent, '/');
    if (slash) {
        *slash = 0;
        mkdir(parent, 0700);
    }
    mkdir(dir, 0700);
    /* rewrite the file without any older entry for this server */
    char tmp[1110];
    snprintf(tmp, sizeof tmp, "%s.new", path);
    FILE *o = fopen(tmp, "w");
    if (!o)
        return 1;       /* trusted for this session only */
    f = fopen(path, "r");
    while (f && fgets(line, sizeof line, f)) {
        char k[300];
        if (sscanf(line, "%299s", k) == 1 && strcmp(k, key))
            fputs(line, o);
    }
    if (f)
        fclose(f);
    fprintf(o, "%s %s\n", key, text);
    fclose(o);
    rename(tmp, path);
    return 2;           /* newly trusted: the caller reconnects, the server has stopped waiting */
}

static Conn *open_trusted(void)
{
    char err[300];
    for (int i = 0; i < 2; i++) {
        Conn *c = conn_open(host, port, err, sizeof err);
        if (!c) {
            out("%s\n", err);
            return NULL;
        }
        int t = trusted(conn_fingerprint(c));
        if (t == 1)
            return c;
        conn_close(c);
        if (t == 0)
            return NULL;
    }
    return NULL;
}

/* ------------------------------------------------------------ commands */

static void cmd_who(void)
{
    out("%d online:\n", nusers);
    for (int i = 0; i < nusers; i++)
        out("  %s%s%s\n", users[i].nick, (users[i].perms & P_KICK) ? "  (admin)" : "", users[i].id == my_id ? "  (you)" : "");
}

static User *by_nick(const char *nick)
{
    for (int i = 0; i < nusers; i++)
        if (!strcasecmp(users[i].nick, nick))
            return &users[i];
    out("! Nobody called \"%s\" is online. /who lists who is.\n", nick);
    return NULL;
}

static void cmd_rooms(Buf *b)
{
    size_t pos = 0, l;
    uint16_t id;
    const uint8_t *d;
    int n = 0;
    if (!call(b, next(b, T_ROOM_LIST)))
        return;
    while (msg_next(&reply, &pos, &id, &d, &l))
        if (id == F_ROOM && l > 8) {
            char name[64] = "";
            memcpy(name, d + 8, l - 8 < sizeof name - 1 ? l - 8 : sizeof name - 1);
            text_clean(name, 0);
            out("  %u  %s  (%u)%s\n", rd32(d), name, rd32(d + 4) & ~FLAG_TOP, (rd32(d + 4) & FLAG_TOP) ? "  private" : "");
            n++;
        }
    out(n ? "Join one with /join NUMBER [password].\n" : "No rooms are open. Make one with /newroom NAME [password].\n");
}

static void cmd_join(Buf *b, uint32_t id, const char *pw)
{
    if (room) {
        uint32_t t = next(b, T_ROOM_LEAVE);
        msg_u32(b, F_ROOM_ID, room);
        call(b, t);
        room = 0;
    }
    uint32_t t = next(b, T_ROOM_JOIN);
    msg_u32(b, F_ROOM_ID, id);
    if (pw && *pw)
        msg_str(b, F_PASSWORD, pw);
    if (!call(b, t))
        return;
    char *name = str(&reply, F_NAME, 0), *topic = str(&reply, F_TEXT, 0);
    room = id;
    last_mine = last_heard = 0;
    snprintf(room_name, sizeof room_name, "%s", name);
    out("-- you are now talking in %s%s%s. /leave returns to the main chat.\n", name, *topic ? ": " : "", topic);
    free(name);
    free(topic);
}

static void cmd_ls(Buf *b, const char *path)
{
    size_t pos = 0, l;
    uint16_t id;
    const uint8_t *d;
    uint32_t t = next(b, T_FILE_LIST);
    msg_str(b, F_PATH, path);
    if (!call(b, t))
        return;
    char *note = str(&reply, F_TEXT, 0);
    out("/%s%s%s%s\n", path, *note ? "   (" : "", note, *note ? ")" : "");
    free(note);
    while (msg_next(&reply, &pos, &id, &d, &l)) {
        if (id != F_ENTRY || l < 18 || l - 17 > 255)
            continue;
        char name[256], sz[32];
        memcpy(name, d + 17, l - 17);
        name[l - 17] = 0;
        text_clean(name, 0);
        human(rd64(d + 1), sz, sizeof sz);
        out(d[0] == 1 ? "  %s/\n" : "  %-40s %10s\n", name, sz);
    }
}

/* One transfer at a time, with a progress line; the terminal waits for it. */
static void run_xfer(int upload, const char *local, const char *name, uint64_t size)
{
    Xfer *x = calloc(1, sizeof *x);
    size_t l;
    const uint8_t *tok = msg_get(&reply, F_TOKEN, &l);
    if (!tok || l != 16) {
        free(x);
        return;
    }
    memcpy(x->token, tok, 16);
    memcpy(x->fp, conn_fingerprint(conn), 32);
    snprintf(x->host, sizeof x->host, "%s", host);
    x->port = port;
    snprintf(x->local, sizeof x->local, "%s", local);
    snprintf(x->name, sizeof x->name, "%s", name);
    x->upload = upload;
    x->size = size;
    if (!upload)
        msg_get_u64(&reply, F_SIZE, &x->size);
    msg_get_u64(&reply, F_OFFSET, &x->offset);
    x->notify_fd = xpipe[1];
    xfer_start(x);
    while (x->state == XF_RUN) {
        struct pollfd p[2] = { { xpipe[0], POLLIN, 0 }, { conn_fd(conn), POLLIN, 0 } };
        char c, a[32], bsz[32];
        poll(p, 2, 500);
        if (p[0].revents && read(xpipe[0], &c, 1) < 0) { /* drained */ }
        if (conn_pump(conn, on_frame, NULL) < 0)
            lost();
        human(x->done, a, sizeof a);
        human(x->size, bsz, sizeof bsz);
        out("\r  %s: %s of %s   ", name, a, bsz);
    }
    out(x->state == XF_DONE ? "\r  %s: done.                         \n" : "\r  %s: failed: %s\n", name, x->err);
    free(x);
}

static void cmd_get(Buf *b, const char *name)
{
    char remote[1300], local[1100], part[1110];
    struct stat sb;
    uint64_t have = 0;
    if (strchr(name, '/') || name[0] == '.') {
        out("! Give a file name in the current folder (/ls shows them, /cd changes folder).\n");
        return;
    }
    snprintf(remote, sizeof remote, "%s%s%s", cwd, *cwd ? "/" : "", name);
    snprintf(local, sizeof local, "%s", name);
    snprintf(part, sizeof part, "%s.part", local);
    if (!stat(local, &sb)) {
        out("! %s already exists here. Move it away first.\n", local);
        return;
    }
    if (!stat(part, &sb))
        have = (uint64_t)sb.st_size;            /* resume */
    uint32_t t = next(b, T_FILE_DOWNLOAD);
    msg_str(b, F_PATH, remote);
    msg_u64(b, F_OFFSET, have);
    if (call(b, t))
        run_xfer(0, local, name, 0);
}

static void cmd_put(Buf *b, const char *local)
{
    struct stat sb;
    char remote[1300];
    const char *name = strrchr(local, '/');
    name = name ? name + 1 : local;
    if (stat(local, &sb) || !S_ISREG(sb.st_mode)) {
        out("! %s is not a file.\n", local);
        return;
    }
    snprintf(remote, sizeof remote, "%s%s%s", cwd, *cwd ? "/" : "", name);
    uint32_t t = next(b, T_FILE_UPLOAD);
    msg_str(b, F_PATH, remote);
    msg_u64(b, F_SIZE, (uint64_t)sb.st_size);
    if (call(b, t))
        run_xfer(1, local, name, (uint64_t)sb.st_size);
}

static void cmd_news(Buf *b)
{
    size_t pos = 0, l;
    uint16_t id;
    const uint8_t *d;
    int n = 0;
    if (!call(b, next(b, T_NEWS_LIST)))
        return;
    while (msg_next(&reply, &pos, &id, &d, &l)) {
        if (id != F_POST || l < 18)
            continue;
        size_t al = rd16(d + 16);
        if (18 + al > l)
            continue;
        char author[64] = "", subject[200] = "", date[32];
        time_t t = (time_t)rd64(d + 8);
        memcpy(author, d + 18, al < sizeof author - 1 ? al : sizeof author - 1);
        memcpy(subject, d + 18 + al, l - 18 - al < sizeof subject - 1 ? l - 18 - al : sizeof subject - 1);
        text_clean(author, 0);
        text_clean(subject, 0);
        fmt_time(date, sizeof date, "%b %d", t);
        out("  %4u  %s%s  (%s, %s)\n", rd32(d), rd32(d + 4) ? "  re: " : "", subject, author, date);
        n++;
    }
    out(n ? "Read one with /read NUMBER.\n" : "The news board is empty.\n");
}

/* Whether we can write to someone encrypted. 1 yes (key is filled in), 0
 * they have no key, -1 not without a warning first. */
static int key_of(Buf *b, User *u, uint8_t key[32])
{
    static const uint8_t none[32];
    size_t l, kl;
    uint32_t t = next(b, T_USER_INFO);
    msg_u32(b, F_USER_ID, u->id);
    if (!call(b, t))
        return -1;
    const uint8_t *k = msg_get(&reply, F_PUBKEY, &l), *kind = msg_get(&reply, F_KIND, &kl);
    if (k && l != 32)
        k = NULL;
    int seen = crypt_peer_check(server_key(), u->nick, k ? k : none);
    if (k)
        memcpy(key, k, 32);
    if (seen == 2) {
        out("! %s's key is not the one they had before%s. They may have a new computer, or someone\n"
            "  may be in between. Compare /key %s by some other way; /trust %s goes on with it.\n", u->nick, k ? "" : " (they have none now)", u->nick, u->nick);
        return -1;
    }
    if (k && !seen && kind && kl == 1 && kind[0] == 1)
        crypt_peer_trust(server_key(), u->nick, k);
    return k && crypt_pubkey();
}

static void send_private(Buf *b, User *u, const char *text)
{
    uint8_t key[32], sealed[4400];
    int enc = key_of(b, u, key);
    if (enc < 0)
        return;
    size_t n = enc ? crypt_seal(key, text, strlen(text), sealed) : 0;
    if (enc && !n) {
        out("! Not sent: it could not be encrypted.\n");
        return;
    }
    uint32_t t = next(b, T_PM_SEND);
    msg_u32(b, F_USER_ID, u->id);
    if (n)
        msg_put(b, F_SEALED, sealed, n);
    else
        msg_str(b, F_TEXT, text);
    if (call(b, t))
        out("-> %s (%s): %s\n", u->nick, n ? "encrypted" : "not encrypted", text);
}

/* A private message for an account, here or not: it waits on the server. */
static void send_member(Buf *b, const char *login, const char *text)
{
    static const uint8_t none[32];
    uint8_t key[32], sealed[4400];
    char who[80];
    size_t l, n = 0;
    uint32_t t = next(b, T_MEMBER_KEY), late = 0;
    msg_str(b, F_LOGIN, login);
    if (!call(b, t))
        return;
    const uint8_t *k = msg_get(&reply, F_PUBKEY, &l);
    if (k && l != 32)
        k = NULL;
    snprintf(who, sizeof who, "@%s", login);
    int seen = crypt_peer_check(server_key(), who, k ? k : none);
    if (seen == 2) {
        out("! %s's key is not the one they had before. Compare it with them some other way; /trust %s goes on with it.\n", login, who);
        return;
    }
    if (k && crypt_pubkey()) {
        memcpy(key, k, 32);
        if (!seen)
            crypt_peer_trust(server_key(), who, k);
        if (!(n = crypt_seal(key, text, strlen(text), sealed))) {
            out("! Not sent: it could not be encrypted.\n");
            return;
        }
    }
    t = next(b, T_PM_SEND);
    msg_str(b, F_LOGIN, login);
    if (n) {
        msg_put(b, F_SEALED, sealed, n);
        msg_put(b, F_PUBKEY, key, 32);
    } else
        msg_str(b, F_TEXT, text);
    if (!call(b, t))
        return;
    msg_get_u32(&reply, F_FLAGS, &late);
    out("-> %s (%s%s): %s\n", login, n ? "encrypted" : "not encrypted", late & FL_LATE ? ", waits until they are back" : "", text);
}

static void add_key(Buf *b)
{
    char box[70] = "terminal";
    char *p = getpass("Your password: ");
    gethostname(box, sizeof box - 1);
    uint32_t t = next(b, T_KEY_ADD);
    msg_put(b, F_SIGN_KEY, crypt_signkey(), 32);
    msg_str(b, F_NAME, box);
    msg_str(b, F_PASSWORD, p ? p : "");
    if (call(b, t))
        out("-- this computer can log in without the password now: kodiak-cli -k -l LOGIN ...\n");
    if (p)
        memset(p, 0, strlen(p));
}

static void help(void)
{
    out("Type a line to say it. Commands:\n"
        "  /who                      who is online\n"
        "  /msg NICK TEXT            private message\n"
        "  /reply TEXT               answer the last thing said\n"
        "  /edit TEXT   /delete      change or take back your last line\n"
        "  /key NICK                 check that nobody is between you   /trust NICK\n"
        "  /addkey                   let this computer log in without the password\n"
        "  /me TEXT                  an action\n"
        "  /nick NAME                change your nickname\n"
        "  /rooms                    list rooms         /join N [PASSWORD]   /leave\n"
        "  /newroom NAME [PASSWORD]  make a room        /topic TEXT\n"
        "  /ls   /cd FOLDER   /get FILE   /put LOCALFILE   /find TEXT\n"
        "  /news   /read N   /post SUBJECT | TEXT   /reply N | TEXT\n"
        "  /members                  everyone with an account\n"
        "  /mail ACCOUNT TEXT        a private message that waits if they are away\n"
        "  /invite [PEOPLE [DAYS]]   a code that lets someone make an account\n"
        "  /guess   /guess stop      draw and guess, in a room\n"
        "  /poll QUESTION | A | B    ask everyone here  /vote N   /endpoll\n"
        "  /away                     mark yourself away, or back\n"
        "  /passwd                   change your password\n"
        "  /quit\n");
}

static void command(Buf *b, char *line)
{
    char *arg = strchr(line, ' ');
    uint32_t t;
    if (arg) {
        *arg++ = 0;
        while (*arg == ' ')
            arg++;
    } else
        arg = line + strlen(line);

    if (!strcmp(line, "/help") || !strcmp(line, "/?"))
        help();
    else if (!strcmp(line, "/quit") || !strcmp(line, "/exit"))
        exit(0);
    else if (!strcmp(line, "/who"))
        cmd_who();
    else if (!strcmp(line, "/away")) {
        static int away;
        away = !away;
        t = next(b, T_SET_STATUS);
        msg_u32(b, F_FLAGS, away ? UF_AWAY : 0);
        if (call(b, t))
            out(away ? "You are marked away.\n" : "You are back.\n");
    } else if (!strcmp(line, "/poll") && *arg) {
        int n = 0;
        char *save = NULL;
        t = next(b, T_POLL_CREATE);
        msg_u32(b, F_ROOM_ID, room);
        for (char *part = strtok_r(arg, "|", &save); part; part = strtok_r(NULL, "|", &save)) {
            while (*part == ' ')
                part++;
            size_t pl = strlen(part);
            while (pl && part[pl - 1] == ' ')
                part[--pl] = 0;
            if (*part)
                msg_str(b, n++ ? F_NAME : F_TEXT, part);
        }
        call(b, t);
    } else if (!strcmp(line, "/vote") && *arg) {
        t = next(b, T_POLL_VOTE);
        msg_u32(b, F_ROOM_ID, room);
        msg_u32(b, F_COUNT, (uint32_t)(atoi(arg) - 1));
        call(b, t);
    } else if (!strcmp(line, "/endpoll")) {
        t = next(b, T_POLL_CLOSE);
        msg_u32(b, F_ROOM_ID, room);
        call(b, t);
    }
    else if (!strcmp(line, "/me") && *arg) {
        t = next(b, T_CHAT_SEND);
        if (room)
            msg_u32(b, F_ROOM_ID, room);
        msg_str(b, F_TEXT, arg);
        msg_u8(b, F_EMOTE, 1);
        call(b, t);
    } else if (!strcmp(line, "/msg") && *arg) {
        char *text = strchr(arg, ' ');
        User *u;
        if (!text) {
            out("! /msg NICK TEXT\n");
            return;
        }
        *text++ = 0;
        if ((u = by_nick(arg))) {
            User who = *u;                      /* the list may change while we ask */
            send_private(b, &who, text);
        }
    } else if (!strcmp(line, "/edit") || !strcmp(line, "/delete")) {
        int edit = line[1] == 'e';
        if (!last_mine || (edit && !*arg)) {
            out(last_mine ? "! /edit TEXT\n" : "! You have not said anything here that can be changed.\n");
            return;
        }
        t = next(b, edit ? T_CHAT_EDIT : T_CHAT_DELETE);
        msg_u32(b, F_ROOM_ID, room);
        msg_u64(b, F_MSG_ID, last_mine);
        if (edit)
            msg_str(b, F_TEXT, arg);
        if (call(b, t) && !edit)
            last_mine = 0;
    } else if (!strcmp(line, "/reply") && *arg && !(isdigit((unsigned char)*arg) && strchr(arg, '|'))) {
        if (!last_heard) {
            out("! Nobody has said anything here to answer yet.\n");
            return;
        }
        t = next(b, T_CHAT_SEND);
        if (room)
            msg_u32(b, F_ROOM_ID, room);
        msg_str(b, F_TEXT, arg);
        msg_u64(b, F_REPLY_TO, last_heard);
        call(b, t);
    } else if ((!strcmp(line, "/key") || !strcmp(line, "/trust")) && *arg) {
        static const uint8_t none[32];
        User *u = *arg == '@' ? NULL : by_nick(arg);     /* @account: whether they are here or not */
        size_t l;
        char num[80];
        if (!u && *arg != '@')
            return;
        char nick[100];
        snprintf(nick, sizeof nick, "%s", u ? u->nick : arg);
        t = next(b, u ? T_USER_INFO : T_MEMBER_KEY);
        if (u)
            msg_u32(b, F_USER_ID, u->id);
        else
            msg_str(b, F_LOGIN, arg + 1);
        if (!call(b, t))
            return;
        const uint8_t *k = msg_get(&reply, F_PUBKEY, &l);
        if (!k || l != 32)
            k = none;
        if (line[1] == 't') {
            crypt_peer_trust(server_key(), nick, k);
            out("-- going on with the key %s has now\n", nick);
        } else if (k == none)
            out("%s has no key: private messages with them are not encrypted.\n", nick);
        else {
            crypt_safety(k, num);
            out("Safety number with %s:\n  %s\nIf they see the same number (/key %s), nobody is in between.\n", nick, num, "YOU");
        }
    } else if (!strcmp(line, "/addkey") && !bot) {
        if (crypt_signkey())
            add_key(b);
    } else if (!strcmp(line, "/nick") && *arg) {
        t = next(b, T_SET_NICK);
        msg_str(b, F_NICK, arg);
        call(b, t);
    } else if (!strcmp(line, "/rooms"))
        cmd_rooms(b);
    else if (!strcmp(line, "/join") && *arg) {
        char *pw = strchr(arg, ' ');
        if (pw)
            *pw++ = 0;
        cmd_join(b, (uint32_t)strtoul(arg, NULL, 10), pw);
    } else if (!strcmp(line, "/newroom") && *arg) {
        char *pw = strrchr(arg, ' ');
        t = next(b, T_ROOM_CREATE);
        if (pw && strchr(arg, ' ') == pw) {        /* "name password": exactly one space */
            *pw++ = 0;
            msg_str(b, F_PASSWORD, pw);
        }
        msg_str(b, F_NAME, arg);
        if (call(b, t)) {
            uint32_t id = 0;
            msg_get_u32(&reply, F_ROOM_ID, &id);
            cmd_join(b, id, NULL);
        }
    } else if (!strcmp(line, "/leave")) {
        if (room) {
            t = next(b, T_ROOM_LEAVE);
            msg_u32(b, F_ROOM_ID, room);
            call(b, t);
            room = 0;
            last_mine = last_heard = 0;
            snprintf(room_name, sizeof room_name, "main chat");
            out("-- back in the main chat\n");
        }
    } else if (!strcmp(line, "/topic") && room) {
        t = next(b, T_ROOM_TOPIC);
        msg_u32(b, F_ROOM_ID, room);
        msg_str(b, F_TEXT, arg);
        call(b, t);
    } else if (!strcmp(line, "/ls"))
        cmd_ls(b, *arg ? arg : cwd);
    else if (!strcmp(line, "/cd")) {
        char want[2200];
        if (!*arg || !strcmp(arg, "/"))
            want[0] = 0;
        else if (!strcmp(arg, "..")) {
            snprintf(want, sizeof want, "%s", cwd);
            char *s = strrchr(want, '/');
            if (s)
                *s = 0;
            else
                want[0] = 0;
        } else if (arg[0] == '/')
            snprintf(want, sizeof want, "%s", arg + 1);
        else
            snprintf(want, sizeof want, "%s%s%s", cwd, *cwd ? "/" : "", arg);
        t = next(b, T_FILE_LIST);
        msg_str(b, F_PATH, want);
        if (call(b, t)) {
            snprintf(cwd, sizeof cwd, "%.1000s", want);
            out("-- now in /%s\n", cwd);
        }
    } else if (!strcmp(line, "/get") && *arg)
        cmd_get(b, arg);
    else if (!strcmp(line, "/put") && *arg)
        cmd_put(b, arg);
    else if (!strcmp(line, "/find") && *arg) {
        size_t pos = 0, l;
        uint16_t id;
        const uint8_t *d;
        int n = 0;
        t = next(b, T_FILE_SEARCH);
        msg_str(b, F_TEXT, arg);
        if (!call(b, t))
            return;
        while (msg_next(&reply, &pos, &id, &d, &l))
            if (id == F_ENTRY && l >= 18 && l - 17 < 1200) {
                char path[1200];
                memcpy(path, d + 17, l - 17);
                path[l - 17] = 0;
                text_clean(path, 0);
                out("  /%s%s\n", path, d[0] == 1 ? "/" : "");
                n++;
            }
        if (!n)
            out("Nothing found.\n");
    } else if (!strcmp(line, "/news"))
        cmd_news(b);
    else if (!strcmp(line, "/read") && *arg) {
        t = next(b, T_NEWS_GET);
        msg_u32(b, F_NEWS_ID, (uint32_t)strtoul(arg, NULL, 10));
        if (call(b, t)) {
            char *s = str(&reply, F_SUBJECT, 0), *a = str(&reply, F_AUTHOR, 0), *body = str(&reply, F_BODY, 1);
            out("\n%s\nfrom %s\n\n%s\n\n", s, a, body);
            free(s);
            free(a);
            free(body);
        }
    } else if ((!strcmp(line, "/post") || !strcmp(line, "/reply")) && *arg) {
        char *body = strchr(arg, '|');
        if (!body) {
            out("! /post SUBJECT | TEXT     or     /reply NUMBER | TEXT\n");
            return;
        }
        *body++ = 0;
        while (*body == ' ')
            body++;
        t = next(b, T_NEWS_POST);
        if (!strcmp(line, "/reply")) {
            msg_u32(b, F_PARENT_ID, (uint32_t)strtoul(arg, NULL, 10));
            msg_str(b, F_SUBJECT, "Re:");
        } else
            msg_str(b, F_SUBJECT, arg);
        msg_str(b, F_BODY, body);
        if (call(b, t))
            out("-- posted\n");
    } else if (!strcmp(line, "/members")) {
        size_t pos = 0, l;
        uint16_t id;
        const uint8_t *d;
        if (!call(b, next(b, T_MEMBER_LIST)))
            return;
        while (msg_next(&reply, &pos, &id, &d, &l))
            if (id == F_ACCOUNT && l > 4 && l - 4 < 60) {
                char name[64];
                memcpy(name, d + 4, l - 4);
                name[l - 4] = 0;
                text_clean(name, 0);
                out("  %s%s\n", name, (rd32(d) & 1) ? "  (online)" : "");
            }
    } else if (!strcmp(line, "/mail") && *arg) {
        char *text = strchr(arg, ' ');
        if (!text) {
            out("! /mail NAME TEXT\n");
            return;
        }
        *text++ = 0;
        send_member(b, arg, text);
    } else if (!strcmp(line, "/invite")) {
        int uses = 1, days = 7;
        sscanf(arg, "%d %d", &uses, &days);
        t = next(b, T_INVITE_ADD);
        msg_u32(b, F_COUNT, (uint32_t)(uses < 1 ? 1 : uses));
        msg_u64(b, F_TIME, (uint64_t)(days < 1 ? 1 : days));
        if (call(b, t)) {
            char *code = str(&reply, F_INVITE, 0);
            uint32_t web = 0;
            msg_get_u32(&reply, F_PORT, &web);
            out("-- invite code: %s\n", code);
            if (web)
                out("   or in a browser: https://%s:%u/#invite=%s\n", host, web, code);
            free(code);
        }
    } else if (!strcmp(line, "/guess")) {
        t = next(b, T_GUESS);
        msg_u32(b, F_ROOM_ID, room);
        if (!strcmp(arg, "stop"))
            msg_u8(b, F_KIND, 0);
        call(b, t);
    } else if (!strcmp(line, "/passwd")) {
        char old[200], new1[200];
        char *p = getpass("Current password: ");
        snprintf(old, sizeof old, "%s", p ? p : "");
        p = getpass("New password: ");
        snprintf(new1, sizeof new1, "%s", p ? p : "");
        p = getpass("New password again: ");
        if (!p || strcmp(p, new1))
            out("! The two new passwords are not the same.\n");
        else {
            t = next(b, T_PASSWD);
            msg_str(b, F_PASSWORD, old);
            msg_str(b, F_NEW_PASSWORD, new1);
            if (call(b, t))
                out("-- password changed\n");
        }
        memset(old, 0, sizeof old);
        memset(new1, 0, sizeof new1);
    } else
        out("! Unknown or incomplete command. /help lists them.\n");
}

int main(int argc, char **argv)
{
    const char *login = "", *nick = getenv("USER") ? getenv("USER") : "";
    char line[4200], pass[200] = "", why[300];
    int with_key = 0;
    Buf b = { 0 }, store = { 0 };
    Msg m;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-l") && i + 1 < argc)
            login = argv[++i];
        else if (!strcmp(argv[i], "-n") && i + 1 < argc)
            nick = argv[++i];
        else if (!strcmp(argv[i], "--bot"))
            bot = 1;
        else if (!strcmp(argv[i], "-k"))
            with_key = 1;
        else if (argv[i][0] == '-' || host[0]) {
            puts("kodiak-cli - terminal client for Kodiak servers\n\n"
                 "usage: kodiak-cli [--bot] [-k] [-l LOGIN] [-n NICK] host[:port]\n\n"
                 "Without -l you join as a guest. Type /help once connected.\n"
                 "The password is asked for, or taken from $KODIAK_PASSWORD.\n"
                 "-k logs in with this computer's key instead; /addkey sets that up.\n\n"
                 "--bot is for scripts: what happens is printed one event to a line,\n"
                 "fields separated by tabs (chat, pm, join, leave, ...), and lines\n"
                 "read from standard input are said or run as commands.");
            return strcmp(argv[i], "-h") != 0;
        } else {
            snprintf(host, sizeof host, "%s", argv[i]);
            char *colon = strrchr(host, ':');
            if (colon && strchr(host, ':') == colon) {
                *colon = 0;
                port = atoi(colon + 1);
            }
        }
    }
    if (!host[0]) {
        puts("usage: kodiak-cli [-l LOGIN] [-n NICK] host[:port]");
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    if (pipe(xpipe))
        return 1;
    if (crypt_init(why, sizeof why))
        fprintf(stderr, "kodiak-cli: private messages cannot be encrypted: %s\n", why);
    if (*login && !with_key) {
        const char *env = getenv("KODIAK_PASSWORD");
        char *p = env ? NULL : bot ? NULL : getpass("Password: ");
        snprintf(pass, sizeof pass, "%s", env ? env : p ? p : "");
    }
    if (bot)
        setvbuf(stdout, NULL, _IOLBF, 0);
    if (!(conn = open_trusted()))
        return 1;

    crypt_use_server(conn_fingerprint(conn));
    msg_begin(&b, T_LOGIN, 1);
    msg_u16(&b, F_VERSION, K_VERSION);
    msg_str(&b, F_LOGIN, login);
    if (with_key)
        crypt_login(conn, &b, login);
    else
        msg_str(&b, F_PASSWORD, pass);
    if (crypt_pubkey())
        msg_put(&b, F_PUBKEY, crypt_pubkey(), 32);
    msg_str(&b, F_NICK, *nick ? nick : login);
    msg_end(&b);
    memset(pass, 0, sizeof pass);
    if (conn_send(conn, &b) || conn_read_frame(conn, &store, &m)) {
        out("The server closed the connection.\n");
        return 1;
    }
    if (m.type != (T_LOGIN | T_OK)) {
        char *t = str(&m, F_TEXT, 0);
        out("Could not log in: %s\n", *t ? t : "refused");
        return 1;
    }
    char *name = str(&m, F_SERVER_NAME, 0), *motd = str(&m, F_MOTD, 0), *mine = str(&m, F_NICK, 0);
    msg_get_u32(&m, F_USER_ID, &my_id);
    msg_get_u32(&m, F_PERMS, &perms);
    uint32_t lflags = 0;
    msg_get_u32(&m, F_FLAGS, &lflags);
    if (bot)
        out("connected\t%s\t%s\n", flat(name), flat(mine));
    else
        out("Connected to %s as %s.\n%s\nType /help for commands.\n\n", name, mine, motd);
    conn_set_nonblocking(conn);
    if (lflags & FL_WELCOME) {
        /* the server's welcome text; some servers want it accepted first */
        uint32_t wt = next(&b, T_BANNER_GET);
        if (call(&b, wt)) {
            char *w = str(&reply, F_TEXT, 1), yes[16];
            if (!bot)
                out("%s\n\n", w);
            if (lflags & FL_MUST_AGREE) {
                if (bot ? getenv("KODIAK_ACCEPT") == NULL : (out("Accept this to continue? (yes/no) "), !fgets(yes, sizeof yes, stdin) || strncasecmp(yes, "y", 1))) {
                    out(bot ? "refused\tthis server wants its welcome text accepted; set KODIAK_ACCEPT=1 once you have read it\n" : "Not accepted; leaving.\n");
                    return 1;
                }
                call(&b, next(&b, T_AGREE));
            }
            free(w);
        }
    }

    if (call(&b, next(&b, T_USER_LIST))) {
        size_t pos = 0, l;
        uint16_t id;
        const uint8_t *d;
        while (msg_next(&reply, &pos, &id, &d, &l))
            if (id == F_USER)
                put_user(d, l);
    }
    uint32_t t = next(&b, T_CHAT_HISTORY);
    msg_u32(&b, F_ROOM_ID, 0);
    if (!bot && call(&b, t)) {
        size_t pos = 0, l;
        uint16_t id;
        const uint8_t *d;
        while (msg_next(&reply, &pos, &id, &d, &l)) {
            if (id != F_LINE || l < 11 || 11 + (size_t)rd16(d + 9) > l || rd16(d + 9) > 99)
                continue;
            char who[100], *text = malloc(l);
            size_t nl = rd16(d + 9);
            memcpy(who, d + 11, nl);
            who[nl] = 0;
            memcpy(text, d + 11 + nl, l - 11 - nl);
            text[l - 11 - nl] = 0;
            text_clean(who, 0);
            text_clean(text, 0);
            stamp(rd64(d));
            out(d[8] == 1 ? "* %s %s\n" : "<%s> %s\n", who, text);
            free(text);
        }
    }

    for (;;) {
        struct pollfd p[2] = { { 0, POLLIN, 0 }, { conn_fd(conn), POLLIN, 0 } };
        if (poll(p, 2, 30000) < 0 && errno != EINTR)
            break;
        if (conn_pump(conn, on_frame, NULL) < 0)
            lost();
        if (p[0].revents & (POLLIN | POLLHUP)) {
            if (!fgets(line, sizeof line, stdin))
                break;                              /* end of input: leave */
            line[strcspn(line, "\r\n")] = 0;
            if (!line[0])
                continue;
            if (line[0] == '/')
                command(&b, line);
            else {
                t = next(&b, T_CHAT_SEND);
                if (room)
                    msg_u32(&b, F_ROOM_ID, room);
                msg_str(&b, F_TEXT, line);
                call(&b, t);
            }
        } else if (!p[1].revents) {
            call(&b, next(&b, T_PING));             /* quiet for a while: keep the connection alive */
        }
    }
    return 0;
}
