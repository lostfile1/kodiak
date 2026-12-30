/*
 * kodiak-dj: a radio for a Kodiak room.
 *
 * Logs in like any other user, sits in one room and plays the music files
 * of a folder into it, one after another, for as long as it runs. It needs
 * no screen and no sound card: the files are decoded by ffmpeg, encoded
 * with Opus and sent; nothing is played on this computer. While nobody
 * else is in the room it stays quiet, so an empty room costs nothing.
 *
 *   KODIAK_PASSWORD=... kodiak-dj -l radio -r Lounge server.example ~/Music
 */
#define _GNU_SOURCE
#include <dirent.h>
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
#include "knet.h"
#include "voice.h"

static Conn *conn;
static char host[256], folder[2048], room_name[64] = "Radio", room_pass[64];
static const char *login = "", *nick = "Radio";
static int port = K_DEFAULT_PORT, shuffle, always, notify[2];
static uint32_t txn = 1, my_id, room;
static uint32_t members[512];
static int nmembers;

static char **tracks;
static int ntracks, next_track;

static uint32_t want_txn;
static int got_reply, reply_ok, lost, skip_asked;
static uint32_t reply_room;
static uint8_t *reply_copy;
static Msg reply;
static time_t last_skip;

/* what people asked for, and what is still to be said to the room */
static struct { char *path; uint32_t who; } wanted[20];
static int nwanted;

/* the vote on what comes next */
enum { CHOICES = 4 };
static int voting = 1, poll_on, choice[CHOICES], nchoices;
static uint32_t votes[CHOICES];
static char *answers[12];
static int nanswers;

static void say(const char *fmt, ...)
{
    char ts[32];
    time_t now = time(NULL);
    va_list ap;
    fmt_time(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", now);
    printf("%s  ", ts);
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
    fflush(stdout);
}

/* ------------------------------------------------------------ the folder */

static int is_music(const char *name)
{
    static const char *ext[] = { ".mp3", ".ogg", ".oga", ".opus", ".flac", ".wav", ".m4a", ".aac", ".wma", ".aiff", ".aif" };
    const char *dot = strrchr(name, '.');
    for (size_t i = 0; dot && i < sizeof ext / sizeof *ext; i++)
        if (!strcasecmp(dot, ext[i]))
            return 1;
    return 0;
}

static void scan(const char *dir, int depth)
{
    struct dirent **list;
    int n = scandir(dir, &list, NULL, alphasort);
    for (int i = 0; i < n; i++) {
        char path[4096];
        struct stat sb;
        const char *name = list[i]->d_name;
        if (name[0] != '.' && snprintf(path, sizeof path, "%s/%s", dir, name) < (int)sizeof path && !stat(path, &sb)) {
            if (S_ISDIR(sb.st_mode) && depth < 16)
                scan(path, depth + 1);
            else if (S_ISREG(sb.st_mode) && is_music(name) && ntracks < 100000) {
                tracks = realloc(tracks, sizeof(char *) * (size_t)(ntracks + 1));
                tracks[ntracks++] = strdup(path);
            }
        }
        free(list[i]);
    }
    if (n >= 0)
        free(list);
}

/* Read the folder again (files may have been added) and start a new pass. */
static void rescan(void)
{
    for (int i = 0; i < ntracks; i++)
        free(tracks[i]);
    ntracks = next_track = 0;
    scan(folder, 0);
    if (shuffle)
        for (int i = ntracks - 1; i > 0; i--) {
            int k = rand() % (i + 1);
            char *t = tracks[i];
            tracks[i] = tracks[k];
            tracks[k] = t;
        }
}

/* "…/Artist/03 - Song.flac" is announced as "03 - Song". */
static void title_of(const char *path, char *out, size_t n)
{
    const char *base = strrchr(path, '/');
    snprintf(out, n, "%.120s", base ? base + 1 : path);
    char *dot = strrchr(out, '.');
    if (dot && dot != out)
        *dot = 0;
    text_clean(out, 0);
}

/* ------------------------------------------------------------ requests */

static void answer(const char *fmt, ...)
{
    char text[600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    text_clean(text, 0);
    if (nanswers < 12)
        answers[nanswers++] = strdup(text);
}

/* Do all the words appear in the file's name, or in its folders' names? */
static int matches(const char *path, const char *words)
{
    char w[200], *save = NULL;
    size_t skip = strlen(folder);
    const char *rel = strlen(path) > skip ? path + skip : path;
    snprintf(w, sizeof w, "%s", words);
    for (char *t = strtok_r(w, " ", &save); t; t = strtok_r(NULL, " ", &save))
        if (!strcasestr(rel, t))
            return 0;
    return 1;
}

/* "!songs" or "!songs WORDS": what there is. */
static void songs(const char *words)
{
    char line[500] = "", title[128];
    int n = 0, shown = 0;
    for (int i = 0; i < ntracks; i++) {
        if (!matches(tracks[i], words))
            continue;
        if (n++ < 6) {
            title_of(tracks[i], title, sizeof title);
            size_t l = strlen(line);
            snprintf(line + l, sizeof line - l, "%s%.70s", shown++ ? ", " : "", title);
        }
    }
    if (!n)
        answer("Nothing here has \"%.60s\" in its name.", words);
    else if (n > shown)
        answer("%s, and %d more. Ask for one with !request and a few words of its name.", line, n - shown);
    else
        answer("%s", line);
}

/* "!request WORDS": the first file that fits is played next in turn. */
static void request(uint32_t who, const char *name, const char *words)
{
    char title[128];
    int mine = 0, at = -1;
    if (!*words) {
        answer("Say !request and a few words of the song's name. !songs shows what there is.");
        return;
    }
    for (int i = 0; i < nwanted; i++)
        mine += wanted[i].who == who;
    for (int i = 0; i < ntracks && at < 0; i++)
        if (matches(tracks[i], words))
            at = i;
    if (at < 0) {
        answer("Nothing here has \"%.60s\" in its name.", words);
        return;
    }
    title_of(tracks[at], title, sizeof title);
    for (int i = 0; i < nwanted; i++)
        if (!strcmp(wanted[i].path, tracks[at])) {
            answer("%s is already coming up.", title);
            return;
        }
    if (mine >= 3 || nwanted >= 20) {
        answer(mine >= 3 ? "%.60s, you already have three songs waiting." : "%.60s, the list is full. Try again in a while.", name);
        return;
    }
    wanted[nwanted].path = strdup(tracks[at]);
    wanted[nwanted++].who = who;
    if (nwanted == 1)
        answer("Next: %s", title);
    else
        answer("%s is number %d in line.", title, nwanted);
    say("%s asked for %s", name, title);
}

/* ------------------------------------------------------------ talking to the server */

static int listeners(void)
{
    int n = 0;
    for (int i = 0; i < nmembers; i++)
        n += members[i] != my_id;
    return n;
}

static void member(uint32_t id, int here)
{
    for (int i = 0; i < nmembers; i++)
        if (members[i] == id) {
            if (!here)
                members[i] = members[--nmembers];
            return;
        }
    if (here && nmembers < 512)
        members[nmembers++] = id;
}

static void on_frame(const Msg *m, void *ud)
{
    (void)ud;
    uint32_t uid = 0, rid = 0;
    if (m->txn) {
        if (m->txn == want_txn && !got_reply) {
            free(reply_copy);
            reply_copy = malloc(m->len + 1);
            memcpy(reply_copy, m->body, m->len);
            reply = *m;
            reply.body = reply_copy;
            reply_ok = m->type != T_ERROR;
            got_reply = 1;
        }
        return;
    }
    msg_get_u32(m, F_USER_ID, &uid);
    msg_get_u32(m, F_ROOM_ID, &rid);
    switch (m->type) {
    case E_ROOM_JOIN: if (rid == room) member(uid, 1); break;
    case E_ROOM_LEAVE: if (rid == room) member(uid, 0); break;
    case E_USER_LEAVE: member(uid, 0); break;
    case E_CHAT: {
        /* anyone in the room may move the radio along, now and then */
        char *t = msg_dup_str(m, F_TEXT), *who = msg_dup_str(m, F_NICK);
        text_clean(t, 0);
        text_clean(who, 0);
        if (rid == room && uid != my_id && !strncasecmp(t, "!request", 8) && (t[8] == ' ' || !t[8]))
            request(uid, who, t[8] ? t + 9 : "");
        else if (rid == room && uid != my_id && !strncasecmp(t, "!songs", 6) && (t[6] == ' ' || !t[6]))
            songs(t[6] ? t + 7 : "");
        free(who);
        if (rid == room && uid != my_id && (!strcasecmp(t, "!skip") || !strcasecmp(t, "!next")) && time(NULL) - last_skip >= 10) {
            last_skip = time(NULL);
            skip_asked = 1;
        }
        free(t);
        break;
    }
    case E_POLL: {
        /* how our own poll stands */
        size_t pos = 0, l;
        uint16_t id;
        const uint8_t *d;
        int n = 0;
        if (rid != room || uid != my_id)
            break;
        while (msg_next(m, &pos, &id, &d, &l))
            if (id == F_OPTION && l >= 4 && n < CHOICES)
                votes[n++] = rd32(d);
        break;
    }
    case E_KICKED: lost = 2; break;             /* thrown out: do not come straight back */
    default: break;
    }
}

static uint32_t begin(Buf *b, uint16_t type)
{
    if (++txn == 0)
        txn = 1;
    msg_begin(b, type, txn);
    return txn;
}

/* Send a request and wait (up to 30 s) for its answer. 1 = accepted. */
static int call(Buf *b, uint32_t id)
{
    time_t until = time(NULL) + 30;
    msg_end(b);
    want_txn = id;
    got_reply = 0;
    if (conn_send(conn, b)) {
        lost = lost ? lost : 1;
        return 0;
    }
    while (!got_reply && !lost && time(NULL) < until) {
        struct pollfd p = { conn_fd(conn), POLLIN, 0 };
        poll(&p, 1, 1000);
        if (conn_pump(conn, on_frame, NULL) < 0)
            lost = lost ? lost : 1;
    }
    return got_reply && reply_ok;
}

static const char *refusal(void)
{
    static char text[300];
    char *t = got_reply ? msg_dup_str(&reply, F_TEXT) : strdup("no answer");
    text_clean(t, 0);
    snprintf(text, sizeof text, "%s", t);
    free(t);
    return text;
}

/* The same trust file as kodiak-cli: a server is pinned the first time it
 * is seen, and a different identity later is refused. */
static int trusted(const uint8_t *fp)
{
    char path[1100], dir[1024], line[400], key[300], text[96];
    const char *cfg = getenv("XDG_CONFIG_HOME");
    if (cfg && *cfg)
        snprintf(dir, sizeof dir, "%s/kodiak", cfg);
    else
        snprintf(dir, sizeof dir, "%s/.config/kodiak", getenv("HOME") ? getenv("HOME") : ".");
    snprintf(path, sizeof path, "%s/known_servers", dir);
    snprintf(key, sizeof key, "%s:%d", host, port);
    fp_text(fp, text);
    int other = 0;
    FILE *f = fopen(path, "r");
    while (f && fgets(line, sizeof line, f)) {
        char k[300], v[100];
        if (sscanf(line, "%299s %99s", k, v) == 2 && !strcmp(k, key)) {
            if (!strcmp(v, text)) {
                fclose(f);
                return 1;
            }
            other = 1;
        }
    }
    if (f)
        fclose(f);
    if (other) {
        say("%s is not presenting the identity it had before; refusing. Remove its line from %s if the change is expected.", key, path);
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
    if ((f = fopen(path, "a"))) {
        fprintf(f, "%s %s\n", key, text);
        fclose(f);
    }
    say("trusting %s from now on, fingerprint %s", key, text);
    return 2;           /* the server stopped waiting while we looked: connect again */
}

/* Connect, log in and get into the room. 1 = ready, 0 = try again later,
 * -1 = no point trying again. */
static int go_online(void)
{
    char err[300];
    Buf b = { 0 }, store = { 0 };
    Msg m;
    const char *pass = getenv("KODIAK_PASSWORD");
    uint32_t flags = 0, t;
    lost = 0;
    nmembers = 0;
    room = 0;
    for (int attempt = 0; ; attempt++) {
        conn = conn_open(host, port, err, sizeof err);
        if (!conn) {
            say("cannot connect: %s", err);
            return 0;
        }
        int tr = trusted(conn_fingerprint(conn));
        if (tr == 1)
            break;
        conn_close(conn);
        conn = NULL;
        if (tr == 0 || attempt)
            return -1;
    }
    msg_begin(&b, T_LOGIN, 1);
    msg_u16(&b, F_VERSION, K_VERSION);
    msg_str(&b, F_LOGIN, login);
    msg_str(&b, F_PASSWORD, pass ? pass : "");
    msg_str(&b, F_NICK, nick);
    msg_u16(&b, F_ICON, 0);
    msg_end(&b);
    if (conn_send(conn, &b) || conn_read_frame(conn, &store, &m)) {
        say("the server closed the connection");
        return 0;
    }
    if (m.type != (T_LOGIN | T_OK)) {
        char *why = msg_dup_str(&m, F_TEXT);
        text_clean(why, 0);
        say("could not log in: %s", *why ? why : "refused");
        free(why);
        return -1;
    }
    msg_get_u32(&m, F_USER_ID, &my_id);
    msg_get_u32(&m, F_FLAGS, &flags);
    conn_set_nonblocking(conn);
    if (flags & FL_MUST_AGREE) {
        if (!getenv("KODIAK_ACCEPT")) {
            say("this server wants its welcome text accepted first; read it with a client, then set KODIAK_ACCEPT=1");
            return -1;
        }
        t = begin(&b, T_AGREE);
        call(&b, t);
    }
    /* the room: join it if it exists, otherwise make it */
    t = begin(&b, T_ROOM_LIST);
    if (!call(&b, t)) {
        say("could not list the rooms: %s", refusal());
        return lost ? 0 : -1;
    }
    size_t pos = 0, l;
    uint16_t id;
    const uint8_t *d;
    uint32_t found = 0;
    while (msg_next(&reply, &pos, &id, &d, &l))
        if (id == F_ROOM && l > 8 && l - 8 == strlen(room_name) && !strncasecmp((const char *)d + 8, room_name, l - 8))
            found = rd32(d);
    if (found) {
        t = begin(&b, T_ROOM_JOIN);
        msg_u32(&b, F_ROOM_ID, found);
        if (room_pass[0])
            msg_str(&b, F_PASSWORD, room_pass);
    } else {
        t = begin(&b, T_ROOM_CREATE);
        msg_str(&b, F_NAME, room_name);
        if (room_pass[0])
            msg_str(&b, F_PASSWORD, room_pass);
    }
    if (!call(&b, t)) {
        say("could not %s the room \"%s\": %s", found ? "join" : "create", room_name, refusal());
        return lost ? 0 : -1;
    }
    msg_get_u32(&reply, F_ROOM_ID, &reply_room);
    room = found ? found : reply_room;
    pos = 0;
    while (found && msg_next(&reply, &pos, &id, &d, &l))        /* who is already there */
        if (id == F_USER_ID && l == 4)
            member(rd32(d), 1);
    member(my_id, 1);
    t = begin(&b, T_ROOM_TOPIC);
    msg_u32(&b, F_ROOM_ID, room);
    msg_str(&b, F_TEXT, "Radio. !skip for the next track, !songs and !request WORDS to choose one, or vote.");
    call(&b, t);
    say("in the room \"%s\" on %s as %s, %d listener%s", room_name, host, nick, listeners(), listeners() == 1 ? "" : "s");
    buf_free(&b);
    buf_free(&store);
    return 1;
}

static void announce(const char *title)
{
    Buf b = { 0 };
    uint32_t t = begin(&b, T_MUSIC_INFO);
    msg_u32(&b, F_ROOM_ID, room);
    msg_str(&b, F_TEXT, title);
    call(&b, t);
    buf_free(&b);
}

/* Let the room choose between a few of the songs that are coming up. The
 * poll is an ordinary one, so every client can take part. */
static void vote_open(const char *playing)
{
    Buf b = { 0 };
    char title[CHOICES][128];
    nchoices = 0;
    memset(votes, 0, sizeof votes);
    for (int i = 0; i < ntracks && nchoices < CHOICES; i++) {
        int at = (next_track + i) % ntracks, same = 0;
        title_of(tracks[at], title[nchoices], sizeof title[0]);
        copy_str(title[nchoices], 80, title[nchoices]);         /* as long as the server lets a choice be */
        same = !strcmp(title[nchoices], playing);
        for (int k = 0; k < nchoices; k++)
            same |= !strcmp(title[k], title[nchoices]);
        if (!same)
            choice[nchoices++] = at;
    }
    if (nchoices < 2)
        return;
    uint32_t t = begin(&b, T_POLL_CREATE);
    msg_u32(&b, F_ROOM_ID, room);
    msg_str(&b, F_TEXT, "What should play next?");
    for (int i = 0; i < nchoices; i++)
        msg_str(&b, F_NAME, title[i]);
    poll_on = call(&b, t);                      /* no, while someone else's poll is running */
    buf_free(&b);
}

/* End the vote and put what won first in line. Nothing asked for with
 * !request is pushed back by it. */
static void vote_close(void)
{
    Buf b = { 0 };
    int best = -1, tied = 0;
    if (!poll_on)
        return;
    poll_on = 0;
    uint32_t t = begin(&b, T_POLL_CLOSE);
    msg_u32(&b, F_ROOM_ID, room);
    call(&b, t);
    buf_free(&b);
    for (int i = 0; i < nchoices; i++)
        if (votes[i] && (best < 0 || votes[i] > votes[best])) {
            best = i;
            tied = 1;
        } else if (votes[i] && votes[i] == votes[best] && rand() % ++tied == 0)
            best = i;                           /* a tie is decided by chance */
    if (best < 0 || choice[best] >= ntracks)
        return;
    say("voted for: %s (%u vote%s)", tracks[choice[best]], votes[best], votes[best] == 1 ? "" : "s");
    if (choice[best] >= next_track) {
        char *won = tracks[choice[best]];       /* the others keep their order */
        memmove(tracks + next_track + 1, tracks + next_track, sizeof *tracks * (size_t)(choice[best] - next_track));
        tracks[next_track] = won;
    } else if (nwanted < 20) {                  /* already played in this round */
        memmove(wanted + 1, wanted, sizeof wanted[0] * (size_t)nwanted++);
        wanted[0].path = strdup(tracks[choice[best]]);
        wanted[0].who = 0;
    }
}

/* Wait, handling whatever arrives, until the time is up or something
 * changes (frames ready, a listener came or went, the connection dropped). */
static void idle(int ms)
{
    struct pollfd p[2] = { { notify[0], POLLIN, 0 }, { conn_fd(conn), POLLIN, 0 } };
    char drain[64];
    poll(p, 2, ms);
    if (p[0].revents & POLLIN)
        if (read(notify[0], drain, sizeof drain) < 0) { /* nothing to drain */ }
    if (conn_pump(conn, on_frame, NULL) < 0)
        lost = lost ? lost : 1;
}

/* Play until the connection goes. */
static void broadcast_loop(void)
{
    Buf b = { 0 };
    time_t last_ping = time(NULL), retry_at = 0, answered = 0;
    int playing = 0;
    poll_on = 0;
    char title[128] = "";
    while (!lost) {
        int want = always || listeners() > 0;
        if (playing && (!want || skip_asked)) {         /* the room emptied, or someone asked for the next one */
            music_stop();
            playing = 0;
            if (!want) {
                announce("");
                say("nobody is listening; waiting");
            }
        }
        skip_asked = 0;
        if (!playing && poll_on)
            vote_close();
        if (!playing && want && time(NULL) >= retry_at) {
            if (next_track >= ntracks)
                rescan();
            if (!ntracks) {
                say("no music files in %s; looking again in a minute", folder);
                retry_at = time(NULL) + 60;
                continue;
            }
            char path[4096];
            int asked = nwanted > 0;
            snprintf(path, sizeof path, "%s", asked ? wanted[0].path : tracks[next_track]);
            title_of(path, title, sizeof title);
            uint32_t t = begin(&b, T_MUSIC_INFO);
            msg_u32(&b, F_ROOM_ID, room);
            msg_str(&b, F_TEXT, title);
            if (!call(&b, t)) {
                if (lost)
                    break;
                say("the server did not let the music start (%s); trying again shortly", refusal());
                retry_at = time(NULL) + 20;
                continue;                       /* the same one again, then */
            }
            if (asked) {
                free(wanted[0].path);
                memmove(wanted, wanted + 1, sizeof wanted[0] * (size_t)--nwanted);
            } else
                next_track++;
            if (music_start(path)) {
                say("skipping %s: %s", path, voice_error());
                continue;
            }
            playing = 1;
            say("playing %s", title);
            if (voting && listeners() > 0)
                vote_open(title);
        }
        idle(playing ? 200 : 1000);
        uint8_t frame[1300];
        int n, kind;
        while ((n = voice_next_frame(frame, sizeof frame, &kind)) > 0) {
            if (kind != AUDIO_MUSIC || !playing)
                continue;
            msg_begin(&b, T_MUSIC, 0);
            msg_u32(&b, F_ROOM_ID, room);
            msg_put(&b, F_AUDIO, frame, (size_t)n);
            msg_end(&b);
            if (conn_send(conn, &b)) {
                lost = lost ? lost : 1;
                break;
            }
        }
        int done = music_take_finished();
        if (done && playing) {
            if (done == 2)
                say("%s could not be played (not something ffmpeg understands?)", title);
            playing = 0;
        }
        if (nanswers && time(NULL) != answered) {       /* no more than one a second */
            answered = time(NULL);
            begin(&b, T_CHAT_SEND);
            msg_u32(&b, F_ROOM_ID, room);
            msg_str(&b, F_TEXT, answers[0]);
            msg_end(&b);
            if (conn_send(conn, &b))
                lost = lost ? lost : 1;
            free(answers[0]);
            memmove(answers, answers + 1, sizeof answers[0] * (size_t)--nanswers);
        }
        if (time(NULL) - last_ping >= 60) {
            last_ping = time(NULL);
            uint32_t t = begin(&b, T_PING);
            call(&b, t);
        }
    }
    music_stop();
    buf_free(&b);
}

static void usage(void)
{
    puts("kodiak-dj - a radio for a Kodiak room\n\n"
         "usage: kodiak-dj [-l LOGIN] [-n NICK] [-r ROOM] [-p ROOM-PASSWORD] [--shuffle] [--always] [--no-vote] host[:port] FOLDER\n\n"
         "Plays the music files in FOLDER (and the folders inside it) into ROOM,\n"
         "one after another, for as long as it runs. The room is created if it is\n"
         "not there. Without --always it is silent while nobody else is in the room.\n"
         "People in the room can say !skip for the next track, !songs to see what\n"
         "there is (or !songs WORDS), and !request WORDS to have one played next.\n"
         "While a song plays, a poll in the room decides what comes after it.\n\n"
         "  -l LOGIN     account to log in with (its password comes from $KODIAK_PASSWORD);\n"
         "               without it the radio is a guest, which most servers do not let\n"
         "               create rooms\n"
         "  -n NICK      name shown in the room (default: Radio)\n"
         "  -r ROOM      the room's name (default: Radio)\n"
         "  --no-vote    do not ask the room what to play next\n"
         "  --shuffle    a new random order on every pass through the folder\n\n"
         "It needs ffmpeg installed. Nothing is played on this computer.");
}

int main(int argc, char **argv)
{
    int have = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-l") && i + 1 < argc)
            login = argv[++i];
        else if (!strcmp(argv[i], "-n") && i + 1 < argc)
            nick = argv[++i];
        else if (!strcmp(argv[i], "-r") && i + 1 < argc)
            snprintf(room_name, sizeof room_name, "%s", argv[++i]);
        else if (!strcmp(argv[i], "-p") && i + 1 < argc)
            snprintf(room_pass, sizeof room_pass, "%s", argv[++i]);
        else if (!strcmp(argv[i], "--shuffle"))
            shuffle = 1;
        else if (!strcmp(argv[i], "--always"))
            always = 1;
        else if (!strcmp(argv[i], "--no-vote"))
            voting = 0;
        else if (argv[i][0] == '-') {
            usage();
            return strcmp(argv[i], "-h") != 0;
        } else if (have == 0) {
            snprintf(host, sizeof host, "%s", argv[i]);
            char *colon = strrchr(host, ':');
            if (colon && strchr(host, ':') == colon) {
                *colon = 0;
                port = atoi(colon + 1);
            }
            have++;
        } else if (have == 1) {
            snprintf(folder, sizeof folder, "%s", argv[i]);
            have++;
        }
    }
    if (have != 2) {
        usage();
        return 1;
    }
    if (!voice_available()) {
        puts(voice_error());
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    srand((unsigned)(time(NULL) ^ getpid()));
    if (pipe(notify))
        return 1;
    voice_init(notify[1]);
    music_set_muted(1);                         /* a radio has no speakers of its own */
    rescan();
    say("%d music file%s in %s", ntracks, ntracks == 1 ? "" : "s", folder);

    int wait = 5;
    for (;;) {
        int r = go_online();
        if (r == 1) {
            wait = 5;
            broadcast_loop();
            say(lost == 2 ? "the server disconnected the radio" : "the connection was lost");
        }
        if (conn) {
            conn_close(conn);
            conn = NULL;
        }
        if (r < 0 || lost == 2)
            return 1;                           /* refused or thrown out: for a person to look at */
        say("trying again in %d seconds", wait);
        sleep((unsigned)wait);
        wait = wait < 60 ? wait * 2 : 60;
    }
}
