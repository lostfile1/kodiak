/* Kodiak client: wire protocol and network layer (see doc/PROTOCOL.md). */
#ifndef KNET_H
#define KNET_H
#include <stdint.h>
#include <time.h>
#include <stddef.h>
#include <pthread.h>

#define K_VERSION 1
#define K_DEFAULT_PORT 10700
#define K_TRACKER_PORT 10701
#define KIND_EMOJI 1                 /* 32x32 RGBA, like a profile picture */
#define KIND_SOUND 2                 /* 16 kHz mono signed 16-bit samples, four seconds at most */
#define SOUND_MAX_BYTES (16000 * 2 * 4)
#define ERR_FULL 6                   /* error code: the server has no room right now */
#define UF_AWAY 1                    /* FLAGS on a user: away from the keyboard */
#define FL_PRIVATE 1                 /* FLAGS on voice, typing, picture: sent privately, not through a room */
#define FL_CLOSED 1                  /* FLAGS on a poll: voting has ended */
#define FL_WELCOME 1                 /* FLAGS in the login reply: there is a welcome text... */
#define FL_MUST_AGREE 2              /* ...and it must be accepted first */
#define LF_MINE 1                    /* FLAGS after a LINE in history: we wrote it... */
#define FL_LATE 1                    /* FLAGS on a private message: it waited on the server */
#define FL_KEEP 1                    /* FLAGS on ROOM_INFO, ROOM_SET: the room stays when empty */
#define LF_EDITED 2                  /* ...and it was changed afterwards */
#define BOARD_W 640                  /* the whiteboard; a stroke is u8 colour, u8 width, u16 x, u16 y ... */
#define BOARD_H 400
#define PICTURE_MAX_SIDE 240         /* a picture in chat: u16 width, u16 height, RGB pixels */
#define FLAG_TOP 0x80000000u         /* room: needs a password; account: awaits approval */
#define ICON_CUSTOM 0xffff          /* the user has a picture; fetch it with T_AVATAR_GET */
#define AVATAR_SIZE 32
#define AVATAR_BYTES (AVATAR_SIZE * AVATAR_SIZE * 4)   /* RGBA, uncompressed */

enum {
    T_LOGIN = 0x01, T_SET_NICK = 0x02, T_USER_LIST = 0x03, T_SET_AVATAR = 0x04, T_AVATAR_GET = 0x05,
    T_REGISTER = 0x06, T_PASSWD = 0x07,
    T_CHAT_SEND = 0x10, T_PM_SEND = 0x11,
    T_ROOM_LIST = 0x12, T_ROOM_CREATE = 0x13, T_ROOM_JOIN = 0x14, T_ROOM_LEAVE = 0x15,
    T_VOICE = 0x16, T_CHAT_HISTORY = 0x17, T_MAIL_SEND = 0x18, T_MEMBER_LIST = 0x19, T_ROOM_TOPIC = 0x1a,
    T_MUSIC = 0x1b, T_MUSIC_INFO = 0x1c, T_ASSET_LIST = 0x80, T_ASSET_GET = 0x81, T_ASSET_SET = 0x82,
    T_TYPING = 0x90, T_POLL_CREATE = 0x91, T_POLL_VOTE = 0x92, T_POLL_CLOSE = 0x93, T_POLL_GET = 0x94,
    T_PICTURE = 0x95, T_BANNER_GET = 0x96, T_AGREE = 0x97, T_CONFIG_GET = 0x98, T_CONFIG_SET = 0x99,
    T_SET_STATUS = 0x9a, T_USER_INFO = 0x9b,
    T_CHAT_EDIT = 0xa0, T_CHAT_DELETE = 0xa1, T_MUTE = 0xa2, T_ROOM_SET = 0xa3, T_ROOM_KICK = 0xa4, T_ROOM_OWNER = 0xa5,
    T_DRAW = 0xa6, T_DRAW_GET = 0xa7, T_DRAW_CLEAR = 0xa8, T_GAME = 0xa9,
    T_KEY_LIST = 0xaa, T_KEY_ADD = 0xab, T_KEY_DEL = 0xac, T_UDP_OPEN = 0xad,
    T_MEMBER_KEY = 0xb0, T_INVITE_ADD = 0xb1, T_INVITE_LIST = 0xb2, T_INVITE_DEL = 0xb3, T_DROP_PUT = 0xb4, T_DROP_GET = 0xb5, T_GUESS = 0xb6,
    T_FILE_LIST = 0x20, T_FILE_DOWNLOAD = 0x21, T_FILE_UPLOAD = 0x22,
    T_FILE_MKDIR = 0x23, T_FILE_DELETE = 0x24, T_FILE_SEARCH = 0x25, T_FILE_COMMENT = 0x26, T_FILE_INFO = 0x27,
    T_NEWS_LIST = 0x30, T_NEWS_GET = 0x31, T_NEWS_POST = 0x32, T_NEWS_DELETE = 0x33,
    T_KICK = 0x40, T_BROADCAST = 0x41, T_BAN = 0x42, T_BAN_LIST = 0x43, T_UNBAN = 0x44, T_LOG_GET = 0x45,
    T_XFER = 0x50,
    T_TRK_REGISTER = 0x60, T_TRK_LIST = 0x61,
    T_ACCT_LIST = 0x70, T_ACCT_SET = 0x71, T_ACCT_DELETE = 0x72, T_PING = 0x7f,
    T_OK = 0x8000, T_ERROR = 0xffff,
    E_CHAT = 0x101, E_PM = 0x102, E_USER_JOIN = 0x103, E_USER_LEAVE = 0x104,
    E_USER_CHANGE = 0x105, E_NEWS_POSTED = 0x106, E_BROADCAST = 0x107,
    E_KICKED = 0x108, E_NEWS_DELETED = 0x109,
    E_ROOM_JOIN = 0x10a, E_ROOM_LEAVE = 0x10b, E_ROOM_CHANGE = 0x10c, E_ROOM_CLOSED = 0x10d,
    E_VOICE = 0x10e, E_MAIL = 0x10f, E_ROOM_TOPIC = 0x110,
    E_ASSET_CHANGE = 0x111, E_MUSIC = 0x112, E_MUSIC_INFO = 0x113,
    E_TYPING = 0x114, E_POLL = 0x115, E_PICTURE = 0x116,
    E_CHAT_EDIT = 0x117, E_CHAT_DELETE = 0x118, E_PERMS = 0x119, E_ROOM_INFO = 0x11a, E_DRAW = 0x11b,
    E_DRAW_CLEAR = 0x11c, E_GAME = 0x11d, E_ROOM_KICKED = 0x11e, E_MUTED = 0x11f, E_GUESS = 0x120
};

enum {
    F_TEXT = 1, F_LOGIN, F_PASSWORD, F_NICK, F_ICON, F_USER_ID, F_PERMS,
    F_SERVER_NAME, F_MOTD, F_USER, F_PATH, F_OFFSET, F_SIZE, F_TOKEN, F_ENTRY,
    F_NEWS_ID, F_PARENT_ID, F_SUBJECT, F_BODY, F_POST, F_EMOTE, F_ERR_CODE,
    F_VERSION, F_TIME, F_AUTHOR,
    F_ROOM_ID, F_ROOM, F_NAME, F_PORT, F_COUNT, F_HOST, F_SERVER, F_ACCOUNT, F_AVATAR,
    F_NEW_PASSWORD, F_AUDIO, F_LINE, F_BAN, F_KIND, F_DATA, F_ASSET,
    F_FLAGS, F_OPTION, F_SETTING, F_STATUS,
    F_MSG_ID, F_REPLY_TO, F_QUOTE, F_PUBKEY, F_SIGN_KEY, F_SIGNATURE, F_SEALED, F_STROKE, F_KEY, F_DROP, F_INVITE
};

enum {
    P_CHAT = 1, P_PM = 2, P_DOWNLOAD = 4, P_UPLOAD = 8, P_MKDIR = 16,
    P_DELETE = 32, P_NEWS_READ = 64, P_NEWS_POST = 128, P_NEWS_DELETE = 256,
    P_KICK = 512, P_BROADCAST = 1024, P_ROOMS = 2048, P_ACCOUNTS = 4096,
    P_USER = 2271, P_ADMIN = 0x1fff
};

typedef struct { uint8_t *d; size_t len, cap; } Buf;
void buf_free(Buf *b);
void msg_begin(Buf *b, uint16_t type, uint32_t txn);
void msg_put(Buf *b, uint16_t id, const void *data, size_t len);
void msg_str(Buf *b, uint16_t id, const char *s);
void msg_u8(Buf *b, uint16_t id, uint8_t v);
void msg_u16(Buf *b, uint16_t id, uint16_t v);
void msg_u32(Buf *b, uint16_t id, uint32_t v);
void msg_u64(Buf *b, uint16_t id, uint64_t v);
void msg_end(Buf *b);

typedef struct { uint16_t type; uint32_t txn; const uint8_t *body; size_t len; } Msg;
int msg_next(const Msg *m, size_t *pos, uint16_t *id, const uint8_t **data, size_t *len);
const uint8_t *msg_get(const Msg *m, uint16_t id, size_t *len);
char *msg_dup_str(const Msg *m, uint16_t id);          /* malloc'd, "" if absent, cleaned as multi-line text */
void text_clean(char *s, int multiline);               /* make network text safe to draw */
void fmt_time(char *out, size_t n, const char *fmt, time_t t);     /* strftime in local time; "?" for a time that makes no sense */
void copy_str(char *out, size_t n, const char *s);      /* as much as fits, never half a letter */
int msg_get_u32(const Msg *m, uint16_t id, uint32_t *out);
int msg_get_u64(const Msg *m, uint16_t id, uint64_t *out);
uint16_t rd16(const uint8_t *p);
uint32_t rd32(const uint8_t *p);
uint64_t rd64(const uint8_t *p);

typedef struct Conn Conn;
Conn *conn_open(const char *host, int port, char *err, size_t errlen);
void conn_close(Conn *c);
int conn_fd(Conn *c);
const uint8_t *conn_fingerprint(Conn *c);              /* 32 bytes, SHA-256 of the server certificate */
int conn_binding(Conn *c, uint8_t out[32]);            /* a value only the two ends of this connection know; 0 on success */
void fp_text(const uint8_t fp[32], char out[96]);
void conn_set_nonblocking(Conn *c);
int conn_send(Conn *c, Buf *b);                        /* 0 on success */
int conn_read_frame(Conn *c, Buf *store, Msg *out);    /* blocking; 0 on success */
int conn_write(Conn *c, const void *d, size_t n);      /* raw bytes on a transfer connection; 0 on success */
int conn_read(Conn *c, void *d, int n);                /* bytes read, 0 or less at the end */
/* Read whatever has arrived and hand over each complete frame. -1 when the connection is gone. */
int conn_pump(Conn *c, void (*cb)(const Msg *m, void *ud), void *ud);

enum { XF_RUN, XF_DONE, XF_FAIL, XF_CANCEL, XF_WAIT };   /* XF_WAIT: queued, not started yet */
typedef struct Xfer {
    int id, upload;
    char host[256];
    int port;
    uint8_t token[16], fp[32];
    char local[4096];        /* final local path */
    char name[256];
    char remote_dir[1024];
    char remote[1300];       /* full remote path, for queued downloads */
    int told;                /* the end of it has been dealt with */
    uint32_t to;             /* whom it is for or from */
    char to_login[64];
    char copy_root[2048];    /* part of a folder kept as a copy; its date on the server */
    uint64_t mtime;
    int sealed;              /* for one person: encrypted here, with this key */
    uint8_t key[32], drop[16];
    int asked;               /* a ticket has been requested from the server */
    uint64_t size, offset;
    volatile uint64_t done;
    volatile int state, cancel;
    char err[200];
    int notify_fd;
    pthread_t th;
    uint64_t last_done;      /* for the UI's speed estimate */
    double speed;
} Xfer;
/* A sealed file is a row of 64 KiB pieces, each with 16 bytes of its own to
 * show that nobody touched it, moved it or cut the end off. */
enum { SEAL_PIECE = 65536, SEAL_TAG = 16 };
uint64_t sealed_size(uint64_t plain);
int piece_crypt(int seal, const uint8_t key[32], uint64_t n, int last, const uint8_t *in, int len, uint8_t *out);   /* bytes written, -1 if it was altered */
void xfer_start(Xfer *x);
#endif
