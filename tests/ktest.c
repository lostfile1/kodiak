/* End-to-end protocol test: drives a running kodiakd through every feature. */
#define _GNU_SOURCE
#include "../client/knet.h"
#include <time.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <sys/stat.h>

static int fails;
#define CHECK(c, what) do { if (c) printf("ok    %s\n", what); else { printf("FAIL  %s\n", what); fails++; } } while (0)

static Conn *login(const char *host, int port, const char *user, const char *pw, const char *nick, Msg *m, Buf *st)
{
    char err[200];
    Conn *c = conn_open(host, port, err, sizeof err);
    if (!c) { printf("FAIL  connect: %s\n", err); exit(1); }
    Buf b = {0};
    msg_begin(&b, T_LOGIN, 1);
    msg_u16(&b, F_VERSION, K_VERSION);
    msg_str(&b, F_LOGIN, user); msg_str(&b, F_PASSWORD, pw); msg_str(&b, F_NICK, nick);
    msg_end(&b);
    conn_send(c, &b); buf_free(&b);
    if (conn_read_frame(c, st, m)) { conn_close(c); return NULL; }
    return c;
}

/* Send a request and wait for the frame with the same txn, counting events seen on the way. */
static int events;
static int call(Conn *c, Buf *b, uint32_t txn, Buf *st, Msg *m)
{
    msg_end(b);
    if (conn_send(c, b)) return -1;
    for (;;) {
        if (conn_read_frame(c, st, m)) return -1;
        if (m->txn == txn) return 0;
        events++;
    }
}

static int wait_event(Conn *c, uint16_t type, Buf *st, Msg *m)
{
    for (int i = 0; i < 20; i++) {
        if (conn_read_frame(c, st, m)) return -1;
        if (m->type == type) return 0;
    }
    return -1;
}

static int run_xfer(const char *host, int port, Conn *main, Msg *rep, int upload, const char *local, uint64_t size)
{
    Xfer *x = calloc(1, sizeof *x);
    int p[2]; if (pipe(p)) return -1;
    size_t l; const uint8_t *tok = msg_get(rep, F_TOKEN, &l);
    if (!tok || l != 16) return -1;
    memcpy(x->token, tok, 16);
    memcpy(x->fp, conn_fingerprint(main), 32);
    snprintf(x->host, sizeof x->host, "%s", host); x->port = port;
    snprintf(x->local, sizeof x->local, "%s", local);
    x->upload = upload; x->size = size; x->notify_fd = p[1];
    msg_get_u64(rep, F_OFFSET, &x->offset);
    xfer_start(x);
    char ch; if (read(p[0], &ch, 1) != 1) return -1;
    if (x->state != XF_DONE) printf("      transfer error: %s\n", x->err);
    return x->state == XF_DONE ? 0 : -1;
}

int main(int argc, char **argv)
{
    const char *host = argc > 1 ? argv[1] : "127.0.0.1";
    int port = argc > 2 ? atoi(argv[2]) : K_DEFAULT_PORT;
    const char *pw = getenv("KTEST_PASSWORD") ? getenv("KTEST_PASSWORD") : "";
    Buf st = {0}, st2 = {0}, b = {0}; Msg m, m2; uint32_t v; uint64_t v64;
    signal(SIGPIPE, SIG_IGN);

    Conn *bad = login(host, port, "admin", "definitely-wrong", "x", &m, &st);
    CHECK(bad && m.type == T_ERROR, "wrong password is rejected");
    conn_close(bad);

    Conn *a = login(host, port, "admin", pw, "Alice", &m, &st);
    CHECK(a && m.type == (T_LOGIN | T_OK), "admin login");
    CHECK(msg_get_u32(&m, F_PERMS, &v) && v == P_ADMIN, "admin has all permissions");
    Conn *g = login(host, port, "", "", "Gus", &m2, &st2);
    CHECK(g && m2.type == (T_LOGIN | T_OK), "guest login");
    uint32_t gid = 0; msg_get_u32(&m2, F_USER_ID, &gid);

    { Buf s3 = {0}; Msg m3; Conn *imp = login(host, port, "", "", "admin", &m3, &s3);
      char *given = imp ? msg_dup_str(&m3, F_NICK) : strdup("");
      CHECK(imp && strcmp(given, "admin") && !strncmp(given, "admin-", 6), "a guest cannot wear an account's name");
      free(given); conn_close(imp);
      imp = login(host, port, "", "", "ALICE", &m3, &s3); given = imp ? msg_dup_str(&m3, F_NICK) : strdup("");
      CHECK(imp && strcasecmp(given, "alice"), "nor a name someone online is using");
      free(given); conn_close(imp); usleep(200000);
    }
    msg_begin(&b, T_USER_LIST, 2); CHECK(!call(a, &b, 2, &st, &m) && m.type == (T_USER_LIST | T_OK), "user list");
    int n = 0; { size_t pos = 0, l; uint16_t id; const uint8_t *d; while (msg_next(&m, &pos, &id, &d, &l)) n += id == F_USER; }
    CHECK(n == 2, "user list has both users");

    msg_begin(&b, T_CHAT_SEND, 3); msg_str(&b, F_TEXT, "hello \xe2\x9c\x93 world");
    CHECK(!call(a, &b, 3, &st, &m) && m.type == (T_CHAT_SEND | T_OK), "chat send");
    CHECK(!wait_event(g, E_CHAT, &st2, &m2), "guest receives chat");
    char *t = msg_dup_str(&m2, F_TEXT); CHECK(!strcmp(t, "hello \xe2\x9c\x93 world"), "chat text intact (UTF-8)"); free(t);

    msg_begin(&b, T_PM_SEND, 4); msg_u32(&b, F_USER_ID, gid); msg_str(&b, F_TEXT, "psst");
    CHECK(!call(a, &b, 4, &st, &m) && m.type == (T_PM_SEND | T_OK), "private message send");
    CHECK(!wait_event(g, E_PM, &st2, &m2), "guest receives private message");
    msg_begin(&b, T_PM_SEND, 5); msg_u32(&b, F_USER_ID, 1); msg_str(&b, F_TEXT, "hi");
    CHECK(!call(g, &b, 5, &st2, &m2) && m2.type == T_ERROR, "guest may not send private messages");

    /* files */
    char up[] = "/tmp/ktest-up-XXXXXX"; int fd = mkstemp(up);
    size_t size = 3 * 1024 * 1024 + 123; uint8_t *data = malloc(size);
    for (size_t i = 0; i < size; i++) data[i] = (uint8_t)(i * 2654435761u >> 13);
    if (write(fd, data, size) != (ssize_t)size) return 1;
    close(fd);

    msg_begin(&b, T_FILE_MKDIR, 6); msg_str(&b, F_PATH, "Test Folder");
    CHECK(!call(a, &b, 6, &st, &m) && m.type == (T_FILE_MKDIR | T_OK), "create folder");
    msg_begin(&b, T_FILE_UPLOAD, 7); msg_str(&b, F_PATH, "Test Folder/blob.bin"); msg_u64(&b, F_SIZE, size);
    CHECK(!call(a, &b, 7, &st, &m) && m.type == (T_FILE_UPLOAD | T_OK), "upload ticket");
    CHECK(!run_xfer(host, port, a, &m, 1, up, size), "upload 3 MB");
    msg_begin(&b, T_FILE_UPLOAD, 8); msg_str(&b, F_PATH, "x.bin"); msg_u64(&b, F_SIZE, 10);
    CHECK(!call(g, &b, 8, &st2, &m2) && m2.type == T_ERROR, "guest may not upload");

    msg_begin(&b, T_FILE_LIST, 9); msg_str(&b, F_PATH, "Test Folder");
    CHECK(!call(g, &b, 9, &st2, &m2) && m2.type == (T_FILE_LIST | T_OK), "file list");
    size_t el; const uint8_t *e = msg_get(&m2, F_ENTRY, &el);
    CHECK(e && el == 17 + 8 && e[0] == 0 && rd64(e + 1) == size && !memcmp(e + 17, "blob.bin", 8), "listing shows the upload with its size");

    /* resumed download: pretend the first megabyte is already here */
    char down[] = "/tmp/ktest-down-XXXXXX"; close(mkstemp(down)); unlink(down);
    char part[64]; snprintf(part, sizeof part, "%s.part", down);
    FILE *pf = fopen(part, "wb"); fwrite(data, 1, 1024 * 1024, pf); fclose(pf);
    msg_begin(&b, T_FILE_DOWNLOAD, 10); msg_str(&b, F_PATH, "Test Folder/blob.bin"); msg_u64(&b, F_OFFSET, 1024 * 1024);
    CHECK(!call(g, &b, 10, &st2, &m2) && m2.type == (T_FILE_DOWNLOAD | T_OK), "download ticket");
    CHECK(msg_get_u64(&m2, F_SIZE, &v64) && v64 == size, "download ticket reports size");
    CHECK(!run_xfer(host, port, g, &m2, 0, down, size), "download with resume");
    uint8_t *back = malloc(size); FILE *df = fopen(down, "rb");
    CHECK(df && fread(back, 1, size, df) == size && !memcmp(back, data, size), "downloaded bytes match the upload");
    struct stat sb; CHECK(!stat(down, &sb) && !(sb.st_mode & 0111), "download has no execute bit");

    const char *evil[] = { "../../etc/passwd", "/etc/passwd", "Test Folder/../../x", ".hidden", "a\\b", "Test Folder/.blob.bin.part" };
    int blocked = 0;
    for (int i = 0; i < 6; i++) {
        msg_begin(&b, T_FILE_DOWNLOAD, 20 + i); msg_str(&b, F_PATH, evil[i]);
        blocked += !call(g, &b, 20 + i, &st2, &m2) && m2.type == T_ERROR;
    }
    CHECK(blocked == 6, "path escapes and hidden names are refused");
    msg_begin(&b, T_XFER, 1); msg_put(&b, F_TOKEN, "0123456789abcdef", 16);
    { char err[100]; Conn *x = conn_open(host, port, err, sizeof err); Buf s3 = {0}; Msg m3; msg_end(&b); conn_send(x, &b);
      CHECK(!conn_read_frame(x, &s3, &m3) && m3.type == T_ERROR, "forged transfer ticket is refused"); conn_close(x); }

    msg_begin(&b, T_FILE_DELETE, 30); msg_str(&b, F_PATH, "Test Folder/blob.bin");
    CHECK(!call(g, &b, 30, &st2, &m2) && m2.type == T_ERROR, "guest may not delete");
    CHECK(!call(a, (msg_begin(&b, T_FILE_DELETE, 31), msg_str(&b, F_PATH, "Test Folder/blob.bin"), &b), 31, &st, &m) && m.type == (T_FILE_DELETE | T_OK), "admin deletes file");
    CHECK(!call(a, (msg_begin(&b, T_FILE_DELETE, 32), msg_str(&b, F_PATH, "Test Folder"), &b), 32, &st, &m) && m.type == (T_FILE_DELETE | T_OK), "admin deletes folder");

    /* news */
    msg_begin(&b, T_NEWS_POST, 40); msg_str(&b, F_SUBJECT, "First post"); msg_str(&b, F_BODY, "Line one\nLine two");
    CHECK(!call(a, &b, 40, &st, &m) && msg_get_u32(&m, F_NEWS_ID, &v), "news post");
    uint32_t pid = v;
    CHECK(!wait_event(g, E_NEWS_POSTED, &st2, &m2), "guest is told about the post");
    msg_begin(&b, T_NEWS_POST, 41); msg_u32(&b, F_PARENT_ID, pid); msg_str(&b, F_SUBJECT, "Re: First post"); msg_str(&b, F_BODY, "reply");
    CHECK(!call(a, &b, 41, &st, &m) && m.type == (T_NEWS_POST | T_OK), "news reply");
    msg_begin(&b, T_NEWS_GET, 42); msg_u32(&b, F_NEWS_ID, pid);
    CHECK(!call(g, &b, 42, &st2, &m2) && m2.type == (T_NEWS_GET | T_OK), "news read");
    t = msg_dup_str(&m2, F_BODY); CHECK(!strcmp(t, "Line one\nLine two"), "news body intact"); free(t);
    msg_begin(&b, T_NEWS_POST, 43); msg_str(&b, F_SUBJECT, "spam"); msg_str(&b, F_BODY, "x");
    CHECK(!call(g, &b, 43, &st2, &m2) && m2.type == T_ERROR, "guest may not post news");
    msg_begin(&b, T_NEWS_DELETE, 44); msg_u32(&b, F_NEWS_ID, pid);
    CHECK(!call(a, &b, 44, &st, &m) && m.type == (T_NEWS_DELETE | T_OK), "delete thread");
    msg_begin(&b, T_NEWS_LIST, 45);
    int left = call(a, &b, 45, &st, &m) ? 1 : 0;
    { size_t pos = 0, l; uint16_t id; const uint8_t *d;
      while (msg_next(&m, &pos, &id, &d, &l)) left += id == F_POST && l >= 8 && (rd32(d) == pid || rd32(d + 4) == pid); }
    CHECK(left == 0, "thread and reply are gone");

    /* profile pictures */
    { uint8_t pic[AVATAR_BYTES]; for (int i = 0; i < AVATAR_BYTES; i++) pic[i] = (uint8_t)(i * 7);
      msg_begin(&b, T_SET_AVATAR, 55); msg_put(&b, F_AVATAR, pic, 100);
      CHECK(!call(a, &b, 55, &st, &m) && m.type == T_ERROR, "wrong-sized picture is refused");
      msg_begin(&b, T_SET_AVATAR, 56); msg_put(&b, F_AVATAR, pic, AVATAR_BYTES);
      CHECK(!call(a, &b, 56, &st, &m) && m.type == (T_SET_AVATAR | T_OK), "set a profile picture");
      msg_begin(&b, T_AVATAR_GET, 57); msg_u32(&b, F_USER_ID, 0); size_t l = 0; const uint8_t *got;
      /* Alice's id: ask the user list */
      msg_begin(&b, T_USER_LIST, 58); call(g, &b, 58, &st2, &m2);
      uint32_t aid = 0; { size_t pos = 0, l2; uint16_t id; const uint8_t *d;
        while (msg_next(&m2, &pos, &id, &d, &l2)) if (id == F_USER && l2 >= 10 && rd16(d + 4) == ICON_CUSTOM) aid = rd32(d); }
      CHECK(aid != 0, "user list marks who has a picture");
      msg_begin(&b, T_AVATAR_GET, 59); msg_u32(&b, F_USER_ID, aid);
      CHECK(!call(g, &b, 59, &st2, &m2) && (got = msg_get(&m2, F_AVATAR, &l)) && l == AVATAR_BYTES && !memcmp(got, pic, l), "others can fetch the picture intact");
      msg_begin(&b, T_SET_AVATAR, 54); msg_put(&b, F_AVATAR, pic, 0);
      CHECK(!call(a, &b, 54, &st, &m) && m.type == (T_SET_AVATAR | T_OK), "remove the picture"); }

    /* rooms */
    msg_begin(&b, T_ROOM_CREATE, 60); msg_str(&b, F_NAME, "Test Room");
    CHECK(!call(a, &b, 60, &st, &m) && msg_get_u32(&m, F_ROOM_ID, &v), "create room");
    uint32_t rid = v;
    msg_begin(&b, T_ROOM_CREATE, 61); msg_str(&b, F_NAME, "x");
    CHECK(!call(g, &b, 61, &st2, &m2) && m2.type == T_ERROR, "guest may not create rooms");
    msg_begin(&b, T_CHAT_SEND, 62); msg_u32(&b, F_ROOM_ID, rid); msg_str(&b, F_TEXT, "nope");
    CHECK(!call(g, &b, 62, &st2, &m2) && m2.type == T_ERROR, "cannot talk in a room without joining");
    msg_begin(&b, T_ROOM_JOIN, 63); msg_u32(&b, F_ROOM_ID, rid);
    CHECK(!call(g, &b, 63, &st2, &m2) && m2.type == (T_ROOM_JOIN | T_OK), "join room");
    n = 0; { size_t pos = 0, l; uint16_t id; const uint8_t *d; while (msg_next(&m2, &pos, &id, &d, &l)) n += id == F_USER_ID; }
    CHECK(n == 2, "room has two members");
    msg_begin(&b, T_CHAT_SEND, 64); msg_u32(&b, F_ROOM_ID, rid); msg_str(&b, F_TEXT, "room talk");
    CHECK(!call(a, &b, 64, &st, &m) && m.type == (T_CHAT_SEND | T_OK), "room chat send");
    CHECK(!wait_event(g, E_CHAT, &st2, &m2) && msg_get_u32(&m2, F_ROOM_ID, &v) && v == rid, "room chat arrives tagged with the room");
    msg_begin(&b, T_ROOM_LEAVE, 65); msg_u32(&b, F_ROOM_ID, rid); call(g, &b, 65, &st2, &m2);
    msg_begin(&b, T_ROOM_LEAVE, 66); msg_u32(&b, F_ROOM_ID, rid); call(a, &b, 66, &st, &m);
    msg_begin(&b, T_ROOM_LIST, 67);
    CHECK(!call(a, &b, 67, &st, &m) && !msg_get(&m, F_ROOM, NULL), "an empty room closes");

    /* accounts */
    msg_begin(&b, T_ACCT_SET, 70); msg_str(&b, F_LOGIN, "ktest-temp"); msg_str(&b, F_PASSWORD, "temp-pass-5678"); msg_u32(&b, F_PERMS, P_USER);
    CHECK(!call(a, &b, 70, &st, &m) && m.type == (T_ACCT_SET | T_OK), "admin creates an account");
    msg_begin(&b, T_ACCT_LIST, 71);
    CHECK(!call(g, &b, 71, &st2, &m2) && m2.type == T_ERROR, "guest may not list accounts");
    { Buf s3 = {0}; Msg m3; Conn *t2 = login(host, port, "ktest-temp", "temp-pass-5678", "Temp", &m3, &s3);
      CHECK(t2 && m3.type == (T_LOGIN | T_OK) && msg_get_u32(&m3, F_PERMS, &v) && v == P_USER, "new account can log in");
      conn_close(t2); }
    msg_begin(&b, T_ACCT_DELETE, 72); msg_str(&b, F_LOGIN, "admin");
    CHECK(!call(a, &b, 72, &st, &m) && m.type == T_ERROR, "cannot delete your own account");
    msg_begin(&b, T_ACCT_DELETE, 73); msg_str(&b, F_LOGIN, "ktest-temp");
    CHECK(!call(a, &b, 73, &st, &m) && m.type == (T_ACCT_DELETE | T_OK), "admin deletes the account");
    { Buf s3 = {0}; Msg m3; Conn *t2 = login(host, port, "ktest-temp", "temp-pass-5678", "Temp", &m3, &s3);
      CHECK(t2 && m3.type == T_ERROR, "deleted account cannot log in"); conn_close(t2); }

    /* tracker, if one is given as the third argument */
    if (argc > 3) {
        char err[100]; Buf s3 = {0}; Msg m3; Conn *t = conn_open(host, atoi(argv[3]), err, sizeof err);
        msg_begin(&b, T_TRK_LIST, 1); msg_end(&b);
        CHECK(t && !conn_send(t, &b) && !conn_read_frame(t, &s3, &m3) && m3.type == (T_TRK_LIST | T_OK), "tracker answers");
        size_t l = 0; const uint8_t *e2 = t ? msg_get(&m3, F_SERVER, &l) : NULL;
        CHECK(e2 && l > 10 && rd16(e2) == port, "tracker lists this server");
        conn_close(t);
    }

    /* chat history, room passwords and topics */
    msg_begin(&b, T_CHAT_HISTORY, 80);
    CHECK(!call(g, &b, 80, &st2, &m2) && msg_get(&m2, F_LINE, NULL), "main chat history is kept");
    msg_begin(&b, T_ROOM_CREATE, 81); msg_str(&b, F_NAME, "Secret"); msg_str(&b, F_PASSWORD, "open-sesame");
    CHECK(!call(a, &b, 81, &st, &m) && msg_get_u32(&m, F_ROOM_ID, &v), "create a private room");
    rid = v;
    msg_begin(&b, T_ROOM_LIST, 82); call(g, &b, 82, &st2, &m2);
    { size_t l; const uint8_t *d = msg_get(&m2, F_ROOM, &l); CHECK(d && l > 8 && (rd32(d + 4) & FLAG_TOP), "room list marks it as private"); }
    msg_begin(&b, T_ROOM_JOIN, 83); msg_u32(&b, F_ROOM_ID, rid);
    CHECK(!call(g, &b, 83, &st2, &m2) && m2.type == T_ERROR, "no entry without the password");
    msg_begin(&b, T_ROOM_JOIN, 84); msg_u32(&b, F_ROOM_ID, rid); msg_str(&b, F_PASSWORD, "open-sesame");
    CHECK(!call(g, &b, 84, &st2, &m2) && m2.type == (T_ROOM_JOIN | T_OK), "entry with the password");
    msg_begin(&b, T_ROOM_TOPIC, 85); msg_u32(&b, F_ROOM_ID, rid); msg_str(&b, F_TEXT, "plans");
    CHECK(!call(a, &b, 85, &st, &m) && m.type == (T_ROOM_TOPIC | T_OK) && !wait_event(g, E_ROOM_TOPIC, &st2, &m2), "room topic reaches members");

    /* voice: relayed to the other members, never answered */
    msg_begin(&b, T_VOICE, 0); msg_u32(&b, F_ROOM_ID, rid); msg_put(&b, F_AUDIO, "\x01\x02\x03\x04", 4); msg_end(&b); conn_send(a, &b);
    { size_t l = 0; const uint8_t *d;
      CHECK(!wait_event(g, E_VOICE, &st2, &m2) && (d = msg_get(&m2, F_AUDIO, &l)) && l == 4 && !memcmp(d, "\x01\x02\x03\x04", 4), "voice frame is relayed to the room"); }
    msg_begin(&b, T_ROOM_LEAVE, 86); msg_u32(&b, F_ROOM_ID, rid); call(g, &b, 86, &st2, &m2);
    msg_begin(&b, T_ROOM_LEAVE, 87); msg_u32(&b, F_ROOM_ID, rid); call(a, &b, 87, &st, &m);

    /* file search, descriptions */
    msg_begin(&b, T_FILE_MKDIR, 90); msg_str(&b, F_PATH, "Findme Folder"); call(a, &b, 90, &st, &m);
    msg_begin(&b, T_FILE_SEARCH, 91); msg_str(&b, F_TEXT, "findme");
    CHECK(!call(g, &b, 91, &st2, &m2) && msg_get(&m2, F_ENTRY, NULL), "file search finds a folder by part of its name");
    msg_begin(&b, T_FILE_COMMENT, 92); msg_str(&b, F_PATH, "Findme Folder"); msg_str(&b, F_TEXT, "test notes");
    CHECK(!call(a, &b, 92, &st, &m) && m.type == (T_FILE_COMMENT | T_OK), "describe a folder");
    msg_begin(&b, T_FILE_INFO, 93); msg_str(&b, F_PATH, "Findme Folder");
    t = NULL; CHECK(!call(g, &b, 93, &st2, &m2) && (t = msg_dup_str(&m2, F_TEXT)) && !strcmp(t, "test notes"), "others can read the description"); free(t);
    msg_begin(&b, T_FILE_COMMENT, 94); msg_str(&b, F_PATH, "Findme Folder"); msg_str(&b, F_TEXT, "x");
    CHECK(!call(g, &b, 94, &st2, &m2) && m2.type == T_ERROR, "guest may not describe files");
    msg_begin(&b, T_FILE_DELETE, 95); msg_str(&b, F_PATH, "Findme Folder"); call(a, &b, 95, &st, &m);

    /* emoji and sounds */
    { uint8_t px[AVATAR_BYTES], pcm[3200]; size_t l = 0; const uint8_t *d;
      for (int i = 0; i < AVATAR_BYTES; i++) px[i] = (uint8_t)(i * 3);
      for (int i = 0; i < 3200; i++) pcm[i] = (uint8_t)(i * 5);
      msg_begin(&b, T_ASSET_SET, 130); msg_u8(&b, F_KIND, KIND_EMOJI); msg_str(&b, F_NAME, "ktest_emoji"); msg_put(&b, F_DATA, px, AVATAR_BYTES);
      CHECK(!call(g, &b, 130, &st2, &m2) && m2.type == T_ERROR, "guest may not add emoji");
      msg_begin(&b, T_ASSET_SET, 131); msg_u8(&b, F_KIND, KIND_EMOJI); msg_str(&b, F_NAME, "Bad Name!"); msg_put(&b, F_DATA, px, AVATAR_BYTES);
      CHECK(!call(a, &b, 131, &st, &m) && m.type == T_ERROR, "odd emoji names are refused");
      msg_begin(&b, T_ASSET_SET, 132); msg_u8(&b, F_KIND, KIND_EMOJI); msg_str(&b, F_NAME, "ktest_emoji"); msg_put(&b, F_DATA, px, AVATAR_BYTES);
      CHECK(!call(a, &b, 132, &st, &m) && m.type == (T_ASSET_SET | T_OK), "admin adds an emoji");
      CHECK(!wait_event(g, E_ASSET_CHANGE, &st2, &m2), "everyone is told about it");
      msg_begin(&b, T_ASSET_GET, 133); msg_u8(&b, F_KIND, KIND_EMOJI); msg_str(&b, F_NAME, "ktest_emoji");
      CHECK(!call(g, &b, 133, &st2, &m2) && (d = msg_get(&m2, F_DATA, &l)) && l == AVATAR_BYTES && !memcmp(d, px, l), "and can fetch it intact");
      msg_begin(&b, T_ASSET_SET, 134); msg_u8(&b, F_KIND, KIND_SOUND); msg_str(&b, F_NAME, "ktest_beep"); msg_put(&b, F_DATA, pcm, 3200);
      CHECK(!call(a, &b, 134, &st, &m) && m.type == (T_ASSET_SET | T_OK), "admin adds a sound");
      msg_begin(&b, T_ASSET_LIST, 135);
      n = 0; if (!call(g, &b, 135, &st2, &m2)) { size_t pos = 0, l2; uint16_t id; const uint8_t *e2; while (msg_next(&m2, &pos, &id, &e2, &l2)) n += id == F_ASSET; }
      CHECK(n >= 2, "the list shows both");
      msg_begin(&b, T_CHAT_SEND, 136); msg_str(&b, F_TEXT, "plays a sound"); msg_u8(&b, F_EMOTE, 1); msg_str(&b, F_NAME, "ktest_beep");
      call(a, &b, 136, &st, &m);
      t = NULL; CHECK(!wait_event(g, E_CHAT, &st2, &m2) && (t = msg_dup_str(&m2, F_NAME)) && !strcmp(t, "ktest_beep"), "a chat line can set off a sound"); free(t);
      msg_begin(&b, T_CHAT_SEND, 137); msg_str(&b, F_TEXT, "again"); msg_str(&b, F_NAME, "ktest_beep");
      call(a, &b, 137, &st, &m);
      CHECK(!wait_event(g, E_CHAT, &st2, &m2) && !msg_get(&m2, F_NAME, NULL), "but not twice within five seconds");
      msg_begin(&b, T_ASSET_SET, 138); msg_u8(&b, F_KIND, KIND_EMOJI); msg_str(&b, F_NAME, "ktest_emoji"); call(a, &b, 138, &st, &m);
      msg_begin(&b, T_ASSET_SET, 139); msg_u8(&b, F_KIND, KIND_SOUND); msg_str(&b, F_NAME, "ktest_beep"); call(a, &b, 139, &st, &m);
      msg_begin(&b, T_ASSET_GET, 140); msg_u8(&b, F_KIND, KIND_EMOJI); msg_str(&b, F_NAME, "ktest_emoji");
      CHECK(!call(g, &b, 140, &st2, &m2) && m2.type == T_ERROR, "removed emoji are gone"); }

    /* music in a room: one person plays, the others hear it */
    msg_begin(&b, T_ROOM_CREATE, 141); msg_str(&b, F_NAME, "Music Test");
    CHECK(!call(a, &b, 141, &st, &m) && msg_get_u32(&m, F_ROOM_ID, &v), "room for music");
    rid = v;
    msg_begin(&b, T_ROOM_JOIN, 142); msg_u32(&b, F_ROOM_ID, rid); call(g, &b, 142, &st2, &m2);
    msg_begin(&b, T_MUSIC, 0); msg_u32(&b, F_ROOM_ID, rid); msg_put(&b, F_AUDIO, "\x09\x08\x07", 3); msg_end(&b); conn_send(a, &b);
    msg_begin(&b, T_MUSIC_INFO, 143); msg_u32(&b, F_ROOM_ID, rid); msg_str(&b, F_TEXT, "Test Track");
    CHECK(!call(a, &b, 143, &st, &m) && m.type == (T_MUSIC_INFO | T_OK), "announce a track");
    t = NULL; CHECK(!wait_event(g, E_MUSIC_INFO, &st2, &m2) && (t = msg_dup_str(&m2, F_TEXT)) && !strcmp(t, "Test Track"), "the room sees what is playing"); free(t);
    msg_begin(&b, T_MUSIC_INFO, 144); msg_u32(&b, F_ROOM_ID, rid); msg_str(&b, F_TEXT, "Mine instead");
    CHECK(!call(g, &b, 144, &st2, &m2) && m2.type == T_ERROR, "one person plays at a time");
    msg_begin(&b, T_MUSIC, 0); msg_u32(&b, F_ROOM_ID, rid); msg_put(&b, F_AUDIO, "\x05\x06\x07\x08", 4); msg_end(&b); conn_send(a, &b);
    { size_t l = 0; const uint8_t *d;
      CHECK(!wait_event(g, E_MUSIC, &st2, &m2) && (d = msg_get(&m2, F_AUDIO, &l)) && l == 4 && !memcmp(d, "\x05\x06\x07\x08", 4),
            "music reaches the room, and only once a track was announced"); }
    msg_begin(&b, T_ROOM_LEAVE, 145); msg_u32(&b, F_ROOM_ID, rid); call(a, &b, 145, &st, &m);
    t = NULL; CHECK(!wait_event(g, E_MUSIC_INFO, &st2, &m2) && (t = msg_dup_str(&m2, F_TEXT)) && !*t, "music stops when the player leaves"); free(t);
    msg_begin(&b, T_ROOM_LEAVE, 146); msg_u32(&b, F_ROOM_ID, rid); call(g, &b, 146, &st2, &m2);

    /* members, messages for people who are away, own password */
    msg_begin(&b, T_ACCT_SET, 100); msg_str(&b, F_LOGIN, "ktest-away"); msg_str(&b, F_PASSWORD, "away-pass-1234"); msg_u32(&b, F_PERMS, P_USER);
    call(a, &b, 100, &st, &m);
    msg_begin(&b, T_MEMBER_LIST, 101);
    CHECK(!call(a, &b, 101, &st, &m) && msg_get(&m, F_ACCOUNT, NULL), "member list");
    msg_begin(&b, T_MEMBER_LIST, 102);
    CHECK(!call(g, &b, 102, &st2, &m2) && m2.type == T_ERROR, "guests do not get the member list");
    msg_begin(&b, T_MAIL_SEND, 103); msg_str(&b, F_LOGIN, "ktest-away"); msg_str(&b, F_TEXT, "read this later");
    CHECK(!call(a, &b, 103, &st, &m) && m.type == (T_MAIL_SEND | T_OK), "leave a message for someone who is away");
    { Buf s3 = {0}; Msg m3; Conn *aw = login(host, port, "ktest-away", "away-pass-1234", "Away", &m3, &s3);
      t = NULL; CHECK(aw && !wait_event(aw, E_MAIL, &s3, &m3) && (t = msg_dup_str(&m3, F_TEXT)) && !strcmp(t, "read this later"), "it is delivered when they log in"); free(t);
      msg_begin(&b, T_PASSWD, 104); msg_str(&b, F_PASSWORD, "wrong-old-pass"); msg_put(&b, F_NEW_PASSWORD, "new-pass-98765", 14);
      CHECK(aw && !call(aw, &b, 104, &s3, &m3) && m3.type == T_ERROR, "password change needs the current password");
      msg_begin(&b, T_PASSWD, 105); msg_str(&b, F_PASSWORD, "away-pass-1234"); msg_put(&b, F_NEW_PASSWORD, "new-pass-98765", 14);
      CHECK(aw && !call(aw, &b, 105, &s3, &m3) && m3.type == (T_PASSWD | T_OK), "change own password");
      conn_close(aw);
      aw = login(host, port, "ktest-away", "new-pass-98765", "Away", &m3, &s3);
      CHECK(aw && m3.type == (T_LOGIN | T_OK), "new password works");

      /* bans take everyone at the address, the test included, so only on the scratch server */
      if (getenv("KTEST_FULL")) {
          uint32_t awid = 0; msg_get_u32(&m3, F_USER_ID, &awid);
          msg_begin(&b, T_BAN, 106); msg_u32(&b, F_USER_ID, awid); msg_str(&b, F_TEXT, "test");
          CHECK(!call(g, &b, 106, &st2, &m2) && m2.type == T_ERROR, "guest may not ban");
          msg_begin(&b, T_BAN, 107); msg_u32(&b, F_USER_ID, awid); msg_str(&b, F_TEXT, "test");
          CHECK(!call(a, &b, 107, &st, &m) && m.type == (T_BAN | T_OK), "admin bans a user");
          CHECK(aw && !wait_event(aw, E_KICKED, &s3, &m3), "banned user is disconnected");
          usleep(500000);
          Conn *again = login(host, port, "", "", "Back", &m3, &s3);
          CHECK(again && m3.type == T_ERROR, "banned address cannot come back");
          conn_close(again);
          /* the admin shares the address and was dropped too; a banned address cannot log in at all,
           * which is why the ban list is also editable in bans.json. Here the admin is still connected. */
          msg_begin(&b, T_BAN_LIST, 108); uint64_t when = 0; size_t l; const uint8_t *d;
          int listed = !call(a, &b, 108, &st, &m) && (d = msg_get(&m, F_BAN, &l)) && l > 8;
          CHECK(listed, "ban list");
          if (listed) when = rd64(msg_get(&m, F_BAN, &l));
          msg_begin(&b, T_UNBAN, 109); msg_u64(&b, F_TIME, when);
          CHECK(!call(a, &b, 109, &st, &m) && m.type == (T_UNBAN | T_OK), "lift the ban");
          again = login(host, port, "", "", "Back", &m3, &s3);
          CHECK(again && m3.type == (T_LOGIN | T_OK), "and they can return");
          conn_close(again);
          conn_close(g);
          g = login(host, port, "", "", "Gus", &m2, &st2);     /* the ban dropped the guest too: same address */
          msg_get_u32(&m2, F_USER_ID, &gid);
      }
      conn_close(aw); }
    msg_begin(&b, T_ACCT_DELETE, 110); msg_str(&b, F_LOGIN, "ktest-away"); call(a, &b, 110, &st, &m);
    msg_begin(&b, T_LOG_GET, 111);
    CHECK(!call(a, &b, 111, &st, &m) && msg_get(&m, F_LINE, NULL), "server log for administrators");
    msg_begin(&b, T_LOG_GET, 112);
    CHECK(g && !call(g, &b, 112, &st2, &m2) && m2.type == T_ERROR, "but not for guests");

    /* the rest needs the server set up by tests/run.sh */
    if (getenv("KTEST_FULL")) {
        Buf s3 = {0}; Msg m3; char err2[100];
        Conn *r = conn_open(host, port, err2, sizeof err2);
        msg_begin(&b, T_REGISTER, 1); msg_str(&b, F_LOGIN, "ktest-self"); msg_str(&b, F_PASSWORD, "self-pass-1234"); msg_end(&b);
        CHECK(r && !conn_send(r, &b) && !conn_read_frame(r, &s3, &m3) && m3.type == (T_REGISTER | T_OK), "register an account (open registration)");
        conn_close(r);
        Conn *me = login(host, port, "ktest-self", "self-pass-1234", "Self", &m3, &s3);
        CHECK(me && m3.type == (T_LOGIN | T_OK), "and log in with it");
        r = conn_open(host, port, err2, sizeof err2);
        msg_begin(&b, T_REGISTER, 1); msg_str(&b, F_LOGIN, "admin"); msg_str(&b, F_PASSWORD, "self-pass-1234"); msg_end(&b);
        CHECK(r && !conn_send(r, &b) && !conn_read_frame(r, &s3, &m3) && m3.type == T_ERROR, "cannot register a name that exists");
        conn_close(r);

        /* folder rules: "Drop" is a drop box, "Locked" is read-only, the allowance is 1 MB */
        char small[] = "/tmp/ktest-small-XXXXXX"; int sfd = mkstemp(small); if (write(sfd, data, 2000) != 2000) return 1; close(sfd);
        msg_begin(&b, T_FILE_UPLOAD, 120); msg_str(&b, F_PATH, "Drop/gift.bin"); msg_u64(&b, F_SIZE, 2000);
        CHECK(me && !call(me, &b, 120, &s3, &m3) && m3.type == (T_FILE_UPLOAD | T_OK) && !run_xfer(host, port, me, &m3, 1, small, 2000), "upload into a drop box");
        msg_begin(&b, T_FILE_LIST, 121); msg_str(&b, F_PATH, "Drop");
        CHECK(me && !call(me, &b, 121, &s3, &m3) && m3.type == (T_FILE_LIST | T_OK) && !msg_get(&m3, F_ENTRY, NULL), "but not see what is inside");
        msg_begin(&b, T_FILE_DOWNLOAD, 122); msg_str(&b, F_PATH, "Drop/gift.bin");
        CHECK(me && !call(me, &b, 122, &s3, &m3) && m3.type == T_ERROR, "nor download from it");
        msg_begin(&b, T_FILE_SEARCH, 123); msg_str(&b, F_TEXT, "gift");
        CHECK(me && !call(me, &b, 123, &s3, &m3) && !msg_get(&m3, F_ENTRY, NULL), "nor find its contents by searching");
        msg_begin(&b, T_FILE_LIST, 124); msg_str(&b, F_PATH, "Drop");
        CHECK(!call(a, &b, 124, &st, &m) && msg_get(&m, F_ENTRY, NULL), "an administrator sees inside");
        msg_begin(&b, T_FILE_UPLOAD, 125); msg_str(&b, F_PATH, "Locked/x.bin"); msg_u64(&b, F_SIZE, 2000);
        CHECK(me && !call(me, &b, 125, &s3, &m3) && m3.type == T_ERROR, "read-only folder refuses uploads");
        msg_begin(&b, T_FILE_UPLOAD, 126); msg_str(&b, F_PATH, "toobig.bin"); msg_u64(&b, F_SIZE, 2 * 1024 * 1024);
        CHECK(me && !call(me, &b, 126, &s3, &m3) && m3.type == T_ERROR, "upload allowance is enforced");
        msg_begin(&b, T_FILE_DELETE, 127); msg_str(&b, F_PATH, "Drop/gift.bin"); call(a, &b, 127, &st, &m);
        msg_begin(&b, T_ACCT_DELETE, 128); msg_str(&b, F_LOGIN, "ktest-self"); call(a, &b, 128, &st, &m);
        conn_close(me); unlink(small);
    }

    /* ---- 0.6: status, typing, private voice, pictures, polls, settings, welcome text, limits */
    {
        uint32_t aid = 0; size_t l; const uint8_t *d;
        msg_begin(&b, T_USER_LIST, 200); call(g, &b, 200, &st2, &m2);
        { size_t pos = 0; uint16_t id; while (msg_next(&m2, &pos, &id, &d, &l)) if (id == F_USER && l > 10 && !strncmp((const char *)d + 10, "Alice", 5)) aid = (uint32_t)d[0] << 24 | d[1] << 16 | d[2] << 8 | d[3]; }

        msg_begin(&b, T_SET_STATUS, 201); msg_u32(&b, F_FLAGS, UF_AWAY); msg_str(&b, F_TEXT, "likes tea");
        CHECK(!call(g, &b, 201, &st2, &m2) && m2.type == (T_SET_STATUS | T_OK), "set away and an about line");
        CHECK(!wait_event(a, E_USER_CHANGE, &st, &m) && msg_get_u32(&m, F_FLAGS, &v) && v == UF_AWAY, "others are told someone is away");
        msg_begin(&b, T_USER_LIST, 202); call(a, &b, 202, &st, &m);
        int away = 0; { size_t pos = 0; uint16_t id; while (msg_next(&m, &pos, &id, &d, &l)) if (id == F_STATUS && l == 8 && ((uint32_t)d[0] << 24 | d[1] << 16 | d[2] << 8 | d[3]) == gid) away = d[7]; }
        CHECK(away == 1, "the user list carries who is away");
        msg_begin(&b, T_USER_INFO, 203); msg_u32(&b, F_USER_ID, gid);
        CHECK(!call(a, &b, 203, &st, &m) && m.type == (T_USER_INFO | T_OK), "look someone up");
        t = msg_dup_str(&m, F_TEXT); CHECK(!strcmp(t, "likes tea") && msg_get(&m, F_HOST, NULL), "their about line, and their address for an administrator"); free(t);
        msg_begin(&b, T_USER_INFO, 204); msg_u32(&b, F_USER_ID, aid);
        CHECK(!call(g, &b, 204, &st2, &m2) && m2.type != T_ERROR && !msg_get(&m2, F_HOST, NULL) && !msg_get(&m2, F_LOGIN, NULL), "a guest is not shown addresses or account names");
        msg_begin(&b, T_SET_STATUS, 205); msg_u32(&b, F_FLAGS, 0); call(g, &b, 205, &st2, &m2);

        msg_begin(&b, T_TYPING, 0); msg_u32(&b, F_ROOM_ID, 0); msg_end(&b); conn_send(a, &b);
        CHECK(!wait_event(g, E_TYPING, &st2, &m2) && msg_get_u32(&m2, F_USER_ID, &v) && v == aid, "typing is passed on to the main chat");
        sleep(1);
        msg_begin(&b, T_TYPING, 0); msg_u32(&b, F_USER_ID, gid); msg_end(&b); conn_send(a, &b);
        CHECK(!wait_event(g, E_TYPING, &st2, &m2) && msg_get_u32(&m2, F_FLAGS, &v) && v == FL_PRIVATE, "and privately to one person");

        msg_begin(&b, T_VOICE, 0); msg_u32(&b, F_USER_ID, gid); msg_put(&b, F_AUDIO, (const uint8_t *)"\x01\x02\x03", 3); msg_end(&b); conn_send(a, &b);
        CHECK(!wait_event(g, E_VOICE, &st2, &m2) && msg_get_u32(&m2, F_FLAGS, &v) && v == FL_PRIVATE && msg_get(&m2, F_AUDIO, &l) && l == 3, "voice goes privately to one person");

        uint8_t pic[4 + 2 * 2 * 3] = { 0, 2, 0, 2, 255, 0, 0, 0, 255, 0, 0, 0, 255, 9, 9, 9 };
        msg_begin(&b, T_PICTURE, 210); msg_u32(&b, F_ROOM_ID, 0); msg_put(&b, F_DATA, pic, sizeof pic);
        CHECK(!call(a, &b, 210, &st, &m) && m.type == (T_PICTURE | T_OK), "a picture in chat");
        CHECK(!wait_event(g, E_PICTURE, &st2, &m2) && (d = msg_get(&m2, F_DATA, &l)) && l == sizeof pic && !memcmp(d, pic, l), "arrives as it was sent");
        msg_begin(&b, T_PICTURE, 211); msg_u32(&b, F_ROOM_ID, 0); msg_put(&b, F_DATA, pic, sizeof pic);
        CHECK(!call(a, &b, 211, &st, &m) && m.type == T_ERROR, "pictures are rate limited");
        pic[1] = 3;
        msg_begin(&b, T_PICTURE, 212); msg_u32(&b, F_ROOM_ID, 0); msg_put(&b, F_DATA, pic, sizeof pic);
        CHECK(!call(g, &b, 212, &st2, &m2) && m2.type == T_ERROR, "a picture whose size does not match is refused");

        msg_begin(&b, T_POLL_CREATE, 220); msg_u32(&b, F_ROOM_ID, 0); msg_str(&b, F_TEXT, "Tea or coffee?"); msg_str(&b, F_NAME, "Tea"); msg_str(&b, F_NAME, "Coffee");
        CHECK(!call(a, &b, 220, &st, &m) && m.type == (T_POLL_CREATE | T_OK), "start a poll");
        CHECK(!wait_event(g, E_POLL, &st2, &m2), "everyone is shown the poll");
        msg_begin(&b, T_POLL_CREATE, 221); msg_u32(&b, F_ROOM_ID, 0); msg_str(&b, F_TEXT, "Mine?"); msg_str(&b, F_NAME, "a"); msg_str(&b, F_NAME, "b");
        CHECK(!call(g, &b, 221, &st2, &m2) && m2.type == T_ERROR, "a second poll cannot push the first aside");
        msg_begin(&b, T_POLL_VOTE, 222); msg_u32(&b, F_ROOM_ID, 0); msg_u32(&b, F_COUNT, 1);
        CHECK(!call(g, &b, 222, &st2, &m2) && m2.type == (T_POLL_VOTE | T_OK), "vote");
        msg_begin(&b, T_POLL_VOTE, 223); msg_u32(&b, F_ROOM_ID, 0); msg_u32(&b, F_COUNT, 0); call(g, &b, 223, &st2, &m2);
        msg_begin(&b, T_POLL_GET, 224); msg_u32(&b, F_ROOM_ID, 0); call(g, &b, 224, &st2, &m2);
        int counts[2] = { -1, -1 }, k = 0; { size_t pos = 0; uint16_t id; while (msg_next(&m2, &pos, &id, &d, &l)) if (id == F_OPTION && l >= 4 && k < 2) counts[k++] = d[3]; }
        CHECK(counts[0] == 1 && counts[1] == 0 && msg_get_u32(&m2, F_COUNT, &v) && v == 0, "changing your vote moves it, it does not add one");
        msg_begin(&b, T_POLL_CLOSE, 225); msg_u32(&b, F_ROOM_ID, 0);
        CHECK(!call(g, &b, 225, &st2, &m2) && m2.type == T_ERROR, "only its author or a moderator closes a poll");
        msg_begin(&b, T_POLL_CLOSE, 226); msg_u32(&b, F_ROOM_ID, 0);
        CHECK(!call(a, &b, 226, &st, &m) && m.type != T_ERROR, "close the poll");
        msg_begin(&b, T_POLL_VOTE, 227); msg_u32(&b, F_ROOM_ID, 0); msg_u32(&b, F_COUNT, 1);
        CHECK(!call(g, &b, 227, &st2, &m2) && m2.type == T_ERROR, "no votes after it closed");

        msg_begin(&b, T_CONFIG_GET, 230);
        CHECK(!call(g, &b, 230, &st2, &m2) && m2.type == T_ERROR, "a guest cannot read the server's settings");
        msg_begin(&b, T_CONFIG_GET, 231);
        CHECK(!call(a, &b, 231, &st, &m) && msg_get(&m, F_SETTING, NULL), "an administrator can");
        msg_begin(&b, T_CONFIG_SET, 232); msg_str(&b, F_NAME, "download_kbps"); msg_str(&b, F_TEXT, "fast");
        CHECK(!call(a, &b, 232, &st, &m) && m.type == T_ERROR, "a setting that makes no sense is refused");
        msg_begin(&b, T_CONFIG_SET, 233); msg_str(&b, F_NAME, "port"); msg_str(&b, F_TEXT, "1");
        CHECK(!call(a, &b, 233, &st, &m) && m.type == T_ERROR, "so is one that is not on the list");
        msg_begin(&b, T_CONFIG_SET, 234); msg_str(&b, F_NAME, "welcome"); msg_str(&b, F_TEXT, "Be kind.\nNo spam.");
        CHECK(!call(a, &b, 234, &st, &m) && m.type == (T_CONFIG_SET | T_OK), "set a welcome text");
        msg_begin(&b, T_CONFIG_SET, 235); msg_str(&b, F_NAME, "require_agreement"); msg_str(&b, F_TEXT, "yes"); call(a, &b, 235, &st, &m);
        { Buf s4 = {0}; Msg m4; Conn *nw = login(host, port, "", "", "Newcomer", &m4, &s4);
          CHECK(nw && msg_get_u32(&m4, F_FLAGS, &v) && v == (FL_WELCOME | FL_MUST_AGREE), "a newcomer is told there are rules to accept");
          msg_begin(&b, T_USER_LIST, 240);
          CHECK(nw && !call(nw, &b, 240, &s4, &m4) && m4.type == T_ERROR, "and can do nothing before accepting");
          msg_begin(&b, T_BANNER_GET, 241); if (nw) call(nw, &b, 241, &s4, &m4);
          t = msg_dup_str(&m4, F_TEXT); CHECK(!strcmp(t, "Be kind.\nNo spam."), "except read the welcome text"); free(t);
          msg_begin(&b, T_AGREE, 242); if (nw) call(nw, &b, 242, &s4, &m4);
          msg_begin(&b, T_USER_LIST, 243);
          CHECK(nw && !call(nw, &b, 243, &s4, &m4) && m4.type == (T_USER_LIST | T_OK), "after accepting, everything works");
          conn_close(nw); }
        msg_begin(&b, T_CONFIG_SET, 236); msg_str(&b, F_NAME, "require_agreement"); msg_str(&b, F_TEXT, "no"); call(a, &b, 236, &st, &m);
        msg_begin(&b, T_CONFIG_SET, 237); msg_str(&b, F_NAME, "welcome"); msg_str(&b, F_TEXT, ""); call(a, &b, 237, &st, &m);

        /* a 192 KB file at 64 kB/s should take about three seconds */
        char big[64]; snprintf(big, sizeof big, "/tmp/ktest-big-%d", (int)getpid());
        FILE *f = fopen(big, "wb"); for (int i = 0; f && i < 192 * 1024; i++) fputc(i * 7, f); if (f) fclose(f);
        msg_begin(&b, T_FILE_UPLOAD, 250); msg_str(&b, F_PATH, "slow.bin"); msg_u64(&b, F_SIZE, 192 * 1024);
        int up_ok = !call(a, &b, 250, &st, &m) && m.type != T_ERROR && !run_xfer(host, port, a, &m, 1, big, 192 * 1024);
        msg_begin(&b, T_CONFIG_SET, 251); msg_str(&b, F_NAME, "download_kbps"); msg_str(&b, F_TEXT, "64"); call(a, &b, 251, &st, &m);
        unlink(big);
        time_t t0 = time(NULL);
        msg_begin(&b, T_FILE_DOWNLOAD, 252); msg_str(&b, F_PATH, "slow.bin");
        int down_ok = !call(a, &b, 252, &st, &m) && m.type != T_ERROR && !run_xfer(host, port, a, &m, 0, big, 192 * 1024);
        long took = (long)(time(NULL) - t0);
        struct stat sb; CHECK(up_ok && down_ok && !stat(big, &sb) && sb.st_size == 192 * 1024 && took >= 2 && took <= 6, "the download speed limit holds a transfer back");
        msg_begin(&b, T_CONFIG_SET, 253); msg_str(&b, F_NAME, "download_kbps"); msg_str(&b, F_TEXT, "0"); call(a, &b, 253, &st, &m);
        msg_begin(&b, T_FILE_DELETE, 254); msg_str(&b, F_PATH, "slow.bin"); call(a, &b, 254, &st, &m);
        unlink(big);

        if (getenv("KTEST_FULL")) {
            msg_begin(&b, T_FILE_LIST, 255); msg_str(&b, F_PATH, "Old"); call(a, &b, 255, &st, &m);
            int fresh = 0, stale = 0; { size_t pos = 0; uint16_t id; while (msg_next(&m, &pos, &id, &d, &l)) if (id == F_ENTRY) { if (memmem(d, l, "fresh.txt", 9)) fresh = 1; if (memmem(d, l, "stale.txt", 9)) stale = 1; } }
            CHECK(fresh && !stale, "files past their folder's expiry are removed, newer ones kept");
        }
    }

    msg_begin(&b, T_KICK, 50); msg_u32(&b, F_USER_ID, gid);
    CHECK(!call(a, &b, 50, &st, &m) && m.type == (T_KICK | T_OK), "kick");
    CHECK(!wait_event(g, E_KICKED, &st2, &m2), "guest is told they were kicked");
    CHECK(conn_read_frame(g, &st2, &m2) != 0, "kicked connection closes");

    unlink(up); unlink(down);
    printf("\n%s (%d failure%s)\n", fails ? "FAILED" : "ALL PASSED", fails, fails == 1 ? "" : "s");
    return fails != 0;
}
