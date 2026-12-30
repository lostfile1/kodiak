/*
 * Kodiak: a chat, file sharing and news client for Window Maker.
 *
 * Built on WINGs (Window Maker's own toolkit) so it looks and behaves like
 * the rest of the desktop: application icon in the dock with a live status
 * badge, a Window Maker application menu, WINGs file panels, urgency hints
 * for private messages and settings kept in ~/GNUstep/Defaults/Kodiak.
 */
#define _GNU_SOURCE
#include <WINGs/WINGs.h>
#include <WMaker.h>
#include <wraster.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/XKBlib.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <dirent.h>
#include <poll.h>
#include <pthread.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include "knet.h"
#include "voice.h"
#include "crypt.h"
#include "uvoice.h"
#include "games.h"
#include "textwidth.h"

#define KODIAK_VERSION "0.8.0"
#define PENDING_MAX 4096        /* requests that can be waiting for an answer at once */

enum { TAB_CHAT, TAB_FILES, TAB_NEWS, TAB_XFERS };
enum { K_NONE, K_USERS, K_FILES, K_DL, K_UL, K_RELOAD_FILES, K_NEWS, K_NEWSGET,
       K_WALK, K_ROOMS, K_ROOMJOIN, K_ROOMCREATE, K_ACCTS, K_RELOAD_ACCTS, K_AVATAR,
       K_QUIET, K_SAY, K_SEARCH, K_INFO, K_HISTORY, K_MEMBERS, K_BANS, K_LOG,
       K_ASSETS, K_ASSET, K_MUSICGO, K_REJOIN, K_USERINFO, K_BANNER, K_AGREED, K_CONFIG, K_CONFIGSET, K_POLL,
       K_PMKEY, K_KEYS, K_KEYCHANGED, K_BOARD, K_UDP,
       K_MEMBER, K_PMSENT, K_PING, K_SYNC, K_INVITES, K_INVITE, K_INVITEGONE };

typedef struct {
    uint32_t id, perms;
    uint16_t icon;
    char nick[100];
    WMPixmap *av;       /* their profile picture, once fetched */
    int av_asked;
    double spoke;       /* when their voice was last heard */
    uint32_t flags;     /* UF_AWAY */
} User;
typedef struct { int dir; uint64_t size, mtime; char name[256]; char path[1300]; } File;   /* path: where it is on the server */
typedef struct { uint32_t id, parent; uint64_t time; int depth; char author[64]; char subject[200]; } Post;
typedef struct { uint32_t txn; int kind; char *a, *b; uint64_t n; } Pending;
typedef struct { int have, closed, nopt, mine; char q[204], by[100]; char opt[8][84]; uint32_t votes[8]; } PollState;
typedef struct { char key[40], kind[48], help[200]; char *value; } Setting;

/* What is shown in a chat view, kept so that it can be drawn again after a
 * message in it was changed or deleted. */
enum { IT_LINE, IT_NOTE, IT_PIC, IT_HELLO, IT_MOTD, IT_ALERT, IT_NEW };
typedef struct {
    int kind, emote, mine, edited;
    unsigned pic;               /* IT_PIC: its number in the picture store */
    uint64_t id, reply_to, when;
    char *nick, *text, *quote;
} Item;
typedef struct View { WMText *t; Item *it; int n; struct View *next; } View;

typedef struct Room {
    uint32_t id;
    char name[64];
    WMWindow *win;
    WMText *text;
    WMList *list;
    WMTextField *in;
    WMButton *talk, *bmusic, *bdraw, *bmanage;
    int keep;                   /* stays when everyone has left */
    uint32_t owner, slow;       /* who runs it (0: nobody here); seconds between lines */
    int informed, waiting;      /* waiting: something in it has not been looked at */
    double drew_at;
    char topic[124];
    char music[128];            /* what is being played into the room, if anything */
    uint32_t dj;
    char password[64];          /* what we joined with, to come back after a dropped connection */
    PollState poll;
    double typed_at, typing_until;
    char typing_nick[100];
    uint32_t *m;
    int nm;
    struct Room *next;
} Room;
typedef struct { uint32_t id, count; int locked; char name[64]; } RoomInfo;
typedef struct { char remote[1300], local[2048]; int depth; } Walk;
typedef struct { char host[256]; int port; uint32_t users; char name[64], desc[204]; } Listed;
typedef struct { uint32_t perms; char name[40]; } Acct;
typedef struct { char name[28]; WMPixmap *pix, *icon; int asked, failed; } Emoji;
typedef struct { char name[28]; int16_t *pcm; size_t n; int asked; } Snd;
typedef struct { char path[4096], title[128]; } Track;
enum { PC_ASK, PC_ON, PC_OFF, PC_CHANGED };     /* a conversation: key not here yet, encrypted, not encrypted, key changed */
typedef struct PM {
    uint32_t uid;               /* 0 while they are not here */
    char login[64], server[300];/* their account, if they have one, and where: it stays the same when they come back */
    int told_away;
    uint64_t late_at;
    int leaving;                /* one of their connections ended; is there another? */
    struct Offer *offers; int noffers;      /* files waiting to be fetched */
    char *held_file;            /* to be sent once their key is here */
    char nick[100];
    WMWindow *win;
    WMText *text;
    WMTextField *in;
    WMButton *call;             /* the voice call switch */
    WMPopUpButton *more;
    uint8_t key[32];            /* theirs, to encrypt with */
    int haskey, crypt, waiting;
    char *held;                 /* typed before their key was here */
    double call_noted, typed_at, typing_until;
    struct PM *next;
} PM;

static struct {
    WMScreen *scr;
    Display *dpy;
    WMAppContext *wmapp;
    WMUserDefaults *ud;
    WMFont *font, *bold, *small;
    WMColor *black, *white, *gray, *dark, *blue, *red, *green, *navy;
    WMColor *dim;               /* less important text */

    WMWindow *win;
    WMTabView *tabs;
    WMTabViewItem *item[4];
    WMFrame *page[4];
    WMLabel *status;
    int tab;

    WMText *chat;
    WMList *users;
    WMTextField *input;
    WMButton *bpm, *bkick, *brooms;

    WMButton *bup, *breload, *bdl, *bul, *bmk, *bdel, *bsearch, *binfo;
    char search[80], note[100];         /* the search being shown, and the server's note about this folder */
    struct { int ready, dir; uint64_t size, when; char path[1300], text[600]; } info;
    WMLabel *pathl;
    WMList *files;

    WMList *posts;
    WMText *body;
    WMButton *bnew, *breply, *bndel;

    WMList *xlist;
    WMButton *bcancel, *bclear;

    /* connect window */
    WMWindow *cwin;
    WMList *bmlist;
    WMTextField *fname, *fhost, *fport, *flogin, *fpass, *fnick;

    /* rooms */
    WMWindow *rwin;
    WMList *rlist;
    RoomInfo *rl; int nrl;
    Room *rooms;
    int vpipe[2];               /* the voice engine pokes this when a frame is ready to send */
    uint32_t talk_room;         /* the room the microphone is on in, 0 for none */
    double last_voice;

    /* tracker window */
    WMWindow *twin;
    WMTextField *taddr;
    WMList *tlist;
    Listed *ts; int nts;

    /* accounts window */
    WMWindow *awin;
    WMList *alist;
    WMTextField *alogin, *apass;
    WMButton *aperm[13];
    Acct *ac; int nac;

    /* speech, members, messages, password, bans, log */
    WMWindow *swin, *mwin, *memwin, *pwwin, *bwin, *lwin;
    WMButton *son;
    WMTextField *scmd, *pwold, *pwnew, *pwnew2;
    WMText *mtext, *ltext;
    WMList *memlist, *blist;
    Acct *mem; int nmem;
    struct { uint64_t when; char line[420]; } *bans; int nbans;

    /* the server's emoji and sounds */
    Emoji *emo; int nemo;
    Snd *snd; int nsnd;
    int asset_pending, hist_asked;
    WMWindow *ewin;
    WMList *elist, *slist;

    /* music played into a room */
    WMWindow *muswin;
    WMList *muslist;
    WMLabel *musroom, *musnow;
    WMButton *musmute;
    Track *mq; int nmq;                 /* up next */
    char (*mwait)[2048]; int nmwait;    /* server files being fetched to play */
    uint32_t music_room;
    char music_title[128];

    /* profile window */
    WMWindow *pwin;
    WMTextField *pnick;
    WMPopUpButton *picon;
    WMLabel *ppreview;
    int icon;
    uint8_t pic[AVATAR_BYTES], ed_pic[AVATAR_BYTES];    /* own picture: saved, and being edited */
    int has_pic, ed_has, av_pending;

    /* folder downloads: folders still to be listed */
    Walk *walks; int nwalks, walking;

    /* compose window */
    WMWindow *nwin;
    WMTextField *nsubject;
    WMText *nbody;
    uint32_t nparent;

    Conn *conn;
    WMHandlerID in;
    int dead;
    char dead_why[200];
    uint32_t txn, myid, perms;
    char host[256], server[128], nick[100];
    int port;
    time_t last_ping, since, drop_at;
    int drops;                  /* how often the connection was lost, and why the last time */
    char drop_why[200];

    User *u; int nu;
    File *f; int nf;
    char cwd[1024];
    Post *p; int np;
    uint32_t shown_post;
    Xfer **x; int nx, next_xid;
    Pending pend[PENDING_MAX];
    PM *pms;

    /* the look of chat views */
    WMFont *cfont, *cbold, *csmall;
    WMColor *c_bg, *c_text, *c_dim, *c_nick, *c_me, *c_emote, *c_link, *c_alert;
    uint8_t bg_rgb[3];

    /* people we ignore; away; looking someone up */
    char **ign; int nign;
    int away, away_auto;
    time_t last_input;
    WMWindow *iwin;
    uint32_t info_uid;

    /* push to talk, and a voice call with one person */
    int ptt, ptt_code, ptt_grabbed, ptt_down;
    uint32_t call_uid;

    /* chat log search, preferences */
    WMWindow *lswin, *prefwin;
    WMTextField *lsfield, *pf_away, *pf_about, *pf_key;
    WMText *lstext;
    WMButton *pf_rc, *pf_logs, *pf_ptt;
    WMPopUpButton *pf_dark;
    WMSlider *pf_vol[3];
    WMPopUpButton *pf_size;

    /* welcome text, server settings, polls, typing, pictures */
    int must_agree;
    WMWindow *wwin, *setwin, *pollwin, *picwin;
    char whash[20];
    WMList *setlist, *polllist;
    WMLabel *sethelp, *pollq, *pollby;
    WMTextField *setfield;
    WMText *settext;
    Setting *sets; int nsets;
    PollState poll;                     /* the main chat's */
    uint32_t poll_room;
    double typed_at, typing_until;
    char typing_nick[100];

    /* coming back after a dropped connection */
    char rc_host[256], rc_login[64], rc_pass[256], rc_nick[100];
    int rc_port, rc_want, rc_tries, rc_nrooms, kicked;
    WMHandlerID rc_timer;
    struct { char name[64], pass[64]; } rc_room[16];

    /* messages to pick from; running a room; login keys; voice over UDP */
    View *views;
    WMWindow *msgwin, *rmwin, *keywin, *keyhelp;
    WMList *msglist, *rmlist, *keylist;
    WMTextField *rmslow, *rmpass, *keypass;
    WMButton *rmkeep;
    WMLabel *rmowner;
    uint64_t msgids[100]; int nmsgs;
    uint32_t msgroom, rmroom;
    uint8_t keys[20][32]; int nkeys;
    WMButton *fkey, *pf_noise, *pf_echo;
    int rc_key;
    WMHandlerID udp_in;
    int busy, cancel;           /* waiting for a server that is not A.conn; the user has had enough of that */

    char *alerts[16]; int nalerts, alerting;
    int unread_chat, unread_pm, news_flag;
    int icon_sig;
    int xpipe[2], sigpipe[2];
    char status_path[300];
} A;

static void update_status(void);
static void reload_files(const char *path);
static void reload_news(void);
static void disconnect(const char *why);
static void show_connect(WMWidget *w, void *d);
static WMButton *button(WMWidget *parent, const char *text, WMAction *act);
static int check_fingerprint(const char *host, int port, const uint8_t *fp);
static void pump_queue(void);
static void fetch_avatars(void);
static int load_picture(const char *path, uint8_t out[AVATAR_BYTES], char *msg, size_t msglen);
static void walk_next(void);
static void fill_xfers(void);
static void got_files(const Msg *m, const char *path, const char *query);
static void rooms_refresh(void);
static void room_fill(Room *r);
static void accounts_reload(void);
static void place(WMWidget *w, int x, int y, int wd, int ht);
static void show_info(void);
static int do_connect(const char *host, int port, const char *login, const char *pass, const char *nick, int quiet);
static void log_chat(WMText *t, const char *nick, const char *text, int emote);
static int is_ignored(const char *nick);
static int ignored_id(uint32_t uid);
static int mic_open(void);
static void mic_close(void);
static void ptt_update(void);
static void chat_style(WMText *t);
static void reap(void);
static WMText *make_text(WMWidget *parent);
static void got_rooms(const Msg *m);
static void room_join(uint32_t id, const char *password);
static void after_login(void);
static void call_end(void);
static WMTextDelegate chat_delegate;
static void poll_ask(uint32_t room);
static int poll_command(const char *s, uint32_t room, WMWindow *owner);
static void picture_send(const char *path, uint32_t room, uint32_t uid, WMText *echo);
static void picture_pick(WMWindow *owner, uint32_t room, uint32_t uid, WMText *echo);
static void typed_path(const char *in, char *out, size_t n);
static void away_toggle(void);
static void call_toggle(WMWidget *w, void *data);
static void typing_main(void *self, WMNotification *n);
static void typing_room(void *self, WMNotification *n);
static void typing_pm(void *self, WMNotification *n);
static void pm_title(PM *p);
static void drop_here(WMWidget *w);
static void room_title(Room *r);
static char *pick_file(WMWindow *owner, const char *title);
static void rc_forget(void);
static void info_close(WMWidget *w, void *d);
static Room *find_room(uint32_t id);
static void text_rich(WMText *t, WMFont *f, WMColor *c, const char *text);
static void play_named(const char *name);
static void send_sound(const char *name, uint32_t room);
static void show_music(WMWidget *w, void *d);
static void music_room_gone(uint32_t id);
static void music_fill(void);
static void music_command(Room *r, const char *s);
static void music_next(void);
static void music_go(const char *path, const char *title);
static void music_arrivals(void);
static void queue_xfer(int upload, const char *remote, const char *local, const char *name, uint64_t size);
static void queue_changed(void);
static WMPixmap *avatar_pixmap(const uint8_t *rgba, int size);
static void picture_draw(WMText *t, const Item *it);
static View *view_of(WMText *t, int make);
static void view_redraw(View *v);
static void view_drop(WMText *t);
static void item_free(Item *it);
static int msg_command(const char *s, uint32_t room, WMText *t, WMWindow *win);
static void msgs_fill(void);
static void msgs_close(WMWidget *w, void *d);
static int runs_room(const Room *r);
static void show_manage(WMWidget *w, void *d);
static void manage_fill(void);
static void show_board(Room *r);
static void show_board_btn(WMWidget *w, void *d);
static void board_left(uint32_t room);
static void handle_event(XEvent *ev);
static PM *find_pm(uint32_t uid);
static void pm_say(PM *p, const char *text);
static void pm_ask_key(PM *p);
static void pm_trust(PM *p);
static void pm_more(WMWidget *w, void *d);
static void game_offer(PM *p, int kind);
static void game_answer(PM *p, int yes);
static void games_left(uint32_t uid);
static void keys_close(WMWidget *w, void *d);
static void keys_reload(void);
static void udp_stop(void);
static void perms_buttons(void);
static void voice_arrived(uint32_t room, uint32_t uid, const uint8_t *d, int len, int seq);
static PM *pm_open(uint32_t uid, const char *nick, int focus);
static PM *pm_make(uint32_t uid, const char *login, const char *nick, int focus);
static PM *pm_of_login(const char *login);
static const char *server_key(void);
static int pm_known(PM *p, const uint8_t *key);
static void pm_remember(PM *p, const uint8_t *key);
static void pm_gone(uint32_t uid);
static void pm_look_again(void);
static void ask_member(const char *login);
static void got_member(const Msg *m, const char *login);
static void got_sent(const Msg *m, const char *login);
static void members_write(WMWidget *w, void *d);
static void send_file(PM *p, const char *path);
static void send_file_pick(PM *p);
static void send_file_to(uint32_t uid, const char *nick, const char *path);
static int file_offered(PM *p, char *text);
static void get_files(PM *p);
static void sealed_done(Xfer *x);
static void sync_done(Xfer *x);
static void sync_start(void);
static void sync_stop(void);
static void got_sync(const Msg *m, const char *remote, const char *local, int depth);
static void seen_note(uint32_t room, uint64_t id);
static void seen_save(void);
static uint64_t seen_last(uint32_t room);
static int notify_rule(uint32_t room);
static int notify_command(const char *s, uint32_t room, WMText *t);
static int about_me(const char *text, const char *quote);
static void got_guess(const Msg *m, uint32_t uid);
static void got_ping(uint64_t sent);
static void soundboard_fill(void);
static void soundboard_rooms(uint32_t want);
static uint32_t soundboard_room(void);
static void invites_reload(void);
static int wm_theme(void);
static int safe_name(const char *name, size_t len);
static const char *bm_get(WMPropList *dict, const char *key);
enum { NT_ALL, NT_NAME, NT_NONE };              /* which lines of a room call for attention */

/* ------------------------------------------------------------ small helpers */

static void alert(const char *fmt, ...)
{
    char buf[600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    text_clean(buf, 1);
    if (A.nalerts < 16)
        A.alerts[A.nalerts++] = strdup(buf);
}

/* Alerts raised while handling network data are shown afterwards, one at a
 * time, so a modal panel never runs in the middle of parsing a frame. */
static void flush_alerts(void)
{
    if (A.alerting)
        return;
    A.alerting = 1;
    while (A.nalerts) {
        char *msg = A.alerts[0];
        memmove(A.alerts, A.alerts + 1, sizeof(char *) * --A.nalerts);
        WMRunAlertPanel(A.scr, A.win, "Kodiak", msg, "OK", NULL, NULL);
        free(msg);
    }
    show_info();
    A.alerting = 0;
}

static void human(uint64_t n, char *out, size_t len)
{
    const char *u[] = { "bytes", "KB", "MB", "GB", "TB" };
    double v = (double)n;
    int i = 0;
    while (v >= 1024 && i < 4) {
        v /= 1024;
        i++;
    }
    if (i == 0)
        snprintf(out, len, "%llu %s", (unsigned long long)n, n == 1 ? "byte" : u[0]);
    else
        snprintf(out, len, "%.*f %s", v < 10 ? 1 : 0, v, u[i]);
}

static void join_path(char *out, size_t len, const char *dir, const char *name)
{
    if (*dir)
        snprintf(out, len, "%s/%s", dir, name);
    else
        snprintf(out, len, "%s", name);
}

static char *field(WMTextField *f)
{
    char *s = WMGetTextFieldText(f);
    return s ? s : wstrdup("");
}

static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static User *find_user(uint32_t id)
{
    for (int i = 0; i < A.nu; i++)
        if (A.u[i].id == id)
            return &A.u[i];
    return NULL;
}

static const char *download_dir(void)
{
    static char dir[1024];
    char *d = WMGetUDStringForKey(A.ud, "DownloadFolder");
    if (d && *d)
        copy_str(dir, sizeof dir, d);
    else {
        snprintf(dir, sizeof dir, "%s/Downloads", getenv("HOME") ? getenv("HOME") : ".");
    }
    mkdir(dir, 0755);
    return dir;
}

/* Other Kodiaks (one per server) share the defaults: read what they have
 * stored since, so that storing ours does not undo it. */
static void ud_fresh(void)
{
    WMSynchronizeUserDefaults(A.ud);
}

/* ------------------------------------------------------------ requests */

static void remember(uint32_t txn, int kind, const char *a, const char *b, uint64_t n)
{
    for (int i = 0; i < PENDING_MAX; i++)
        if (A.pend[i].txn == 0) {
            A.pend[i].txn = txn;
            A.pend[i].kind = kind;
            A.pend[i].a = a ? strdup(a) : NULL;
            A.pend[i].b = b ? strdup(b) : NULL;
            A.pend[i].n = n;
            return;
        }
}

static Buf rq;
static uint32_t begin(uint16_t type)
{
    if (++A.txn == 0)
        A.txn = 1;
    msg_begin(&rq, type, A.txn);
    return A.txn;
}

static void submit(int kind, const char *a, const char *b, uint64_t n)
{
    if (!A.conn)
        return;
    msg_end(&rq);
    remember(A.txn, kind, a, b, n);
    if (conn_send(A.conn, &rq)) {
        A.dead = 1;
        snprintf(A.dead_why, sizeof A.dead_why, "The connection to the server was lost.");
    }
}

static int need_conn(void)
{
    if (A.conn)
        return 1;
    WMRunAlertPanel(A.scr, A.win, "Not connected", "Connect to a server first.", "OK", NULL, NULL);
    return 0;
}

/* ------------------------------------------------------------ dock icon, status */

static unsigned long px(int r, int g, int b)
{
    WMColor *c = WMCreateRGBColor(A.scr, r << 8 | r, g << 8 | g, b << 8 | b, False);
    unsigned long p = WMColorPixel(c);
    WMReleaseColor(c);
    return p;
}

static void round_rect(Display *d, Drawable w, GC gc, int x, int y, int wd, int ht, int r)
{
    XFillRectangle(d, w, gc, x + r, y, wd - 2 * r, ht);
    XFillRectangle(d, w, gc, x, y + r, wd, ht - 2 * r);
    XFillArc(d, w, gc, x, y, 2 * r, 2 * r, 0, 360 * 64);
    XFillArc(d, w, gc, x + wd - 2 * r - 1, y, 2 * r, 2 * r, 0, 360 * 64);
    XFillArc(d, w, gc, x, y + ht - 2 * r - 1, 2 * r, 2 * r, 0, 360 * 64);
    XFillArc(d, w, gc, x + wd - 2 * r - 1, y + ht - 2 * r - 1, 2 * r, 2 * r, 0, 360 * 64);
}

/* The application icon is redrawn whenever the state changes: a status
 * lamp (grey offline, green online) and a red badge counting unread chat
 * lines and private messages. Window Maker shows it in the dock. */
static void update_icon(void)
{
    int unread = A.unread_chat + A.unread_pm;
    int busy = 0;
    for (int i = 0; i < A.nx; i++)
        busy |= A.x[i]->state == XF_RUN;
    int sig = 1 + (A.conn ? 1 : 0) + (busy ? 2 : 0) + (unread > 99 ? 99 : unread) * 4;
    if (sig == A.icon_sig)
        return;
    A.icon_sig = sig;

    Display *d = A.dpy;
    Window root = DefaultRootWindow(d);
    const int S = 48;
    Pixmap pm = XCreatePixmap(d, root, S, S, WMScreenDepth(A.scr));
    Pixmap mask = XCreatePixmap(d, root, S, S, 1);
    GC gc = XCreateGC(d, pm, 0, NULL), mgc = XCreateGC(d, mask, 0, NULL);

    XSetForeground(d, mgc, 0);
    XFillRectangle(d, mask, mgc, 0, 0, S, S);
    XSetForeground(d, mgc, 1);
    round_rect(d, mask, mgc, 1, 1, S - 2, S - 2, 9);

    XSetForeground(d, gc, px(22, 30, 48));
    XFillRectangle(d, pm, gc, 0, 0, S, S);
    XSetForeground(d, gc, px(44, 62, 96));
    round_rect(d, pm, gc, 3, 3, S - 6, S - 6, 8);
    XSetForeground(d, gc, px(58, 82, 124));
    round_rect(d, pm, gc, 3, 3, S - 6, 18, 8);

    XSetForeground(d, gc, px(240, 244, 250));
    XSetLineAttributes(d, gc, 5, LineSolid, CapRound, JoinRound);
    XDrawLine(d, pm, gc, 14, 11, 14, 36);
    XDrawLine(d, pm, gc, 31, 11, 16, 24);
    XDrawLine(d, pm, gc, 20, 22, 32, 36);

    XSetLineAttributes(d, gc, 1, LineSolid, CapButt, JoinMiter);
    XSetForeground(d, gc, px(16, 22, 36));
    XFillArc(d, pm, gc, 33, 33, 11, 11, 0, 360 * 64);
    XSetForeground(d, gc, A.conn ? (busy ? px(255, 190, 40) : px(70, 220, 110)) : px(120, 126, 138));
    XFillArc(d, pm, gc, 35, 35, 7, 7, 0, 360 * 64);

    if (unread) {
        char n[8];
        snprintf(n, sizeof n, unread > 99 ? "99+" : "%d", unread);
        int tw = WMWidthOfString(A.small, n, strlen(n));
        int bw = tw + 8 < 16 ? 16 : tw + 8;
        XSetForeground(d, gc, px(214, 48, 49));
        round_rect(d, pm, gc, S - bw - 1, 1, bw, 16, 7);
        XSetForeground(d, mgc, 1);
        round_rect(d, mask, mgc, S - bw - 1, 1, bw, 16, 7);
        WMDrawString(A.scr, pm, A.white, A.small, S - bw - 1 + (bw - tw) / 2, 2, n, strlen(n));
    }
    XFreeGC(d, gc);
    XFreeGC(d, mgc);

    WMPixmap *wp = WMCreatePixmapFromXPixmaps(A.scr, pm, mask, S, S, WMScreenDepth(A.scr));
    WMSetApplicationIconPixmap(A.scr, wp);
    if (A.win)
        WMSetWindowMiniwindowPixmap(A.win, wp);
    for (PM *p = A.pms; p; p = p->next)
        WMSetWindowMiniwindowPixmap(p->win, wp);
    WMReleasePixmap(wp);
}

/* The urgency hint makes Window Maker draw attention to a window (and
 * bounce the application icon, if the user has that turned on). */
static void set_urgent(WMWindow *win, int on)
{
    XWMHints *h = XGetWMHints(A.dpy, WMWidgetXID(win));
    if (!h)
        return;
    if (on)
        h->flags |= XUrgencyHint;
    else
        h->flags &= ~XUrgencyHint;
    XSetWMHints(A.dpy, WMWidgetXID(win), h);
    XFree(h);
}

/* Which window has the keyboard. The toolkit gives it sometimes to the
 * window and sometimes to the field inside it, so for one of ours the way
 * up is followed to the window itself: the one the window manager knows. */
static Window focus_window(void)
{
    static Window last, last_top;
    static Atom state;
    Window w = None, root, parent, *kids;
    int revert;
    unsigned n;
    XGetInputFocus(A.dpy, &w, &revert);
    if (!A.win || w <= PointerRoot || (w ^ WMWidgetXID(A.win)) & ~0x1fffffUL)
        return w;                               /* another program's */
    if (w == last)
        return last_top;
    if (!state)
        state = XInternAtom(A.dpy, "WM_STATE", False);
    last = last_top = w;
    for (int up = 0; up < 8; up++) {
        Atom type = None;
        int fmt;
        unsigned long len, left;
        unsigned char *data = NULL;
        XGetWindowProperty(A.dpy, w, state, 0, 0, False, AnyPropertyType, &type, &fmt, &len, &left, &data);
        if (data)
            XFree(data);
        if (type != None)
            return last_top = w;
        if (!XQueryTree(A.dpy, w, &root, &parent, &kids, &n))
            break;
        if (kids)
            XFree(kids);
        if (parent == root || parent == None)
            break;
        w = parent;
    }
    last = None;                                /* not managed (yet): look again next time */
    return last_top;
}

/* A small status file lets the wmkodiak dockapp show what is going on. */
static void write_status_file(void)
{
    char tmp[320];
    int running = 0, pct = 0;
    uint64_t tot = 0, done = 0;
    for (int i = 0; i < A.nx; i++) {
        if (A.x[i]->state == XF_RUN) {
            tot += A.x[i]->size;
            done += A.x[i]->done;
        }
        running += A.x[i]->state == XF_RUN || A.x[i]->state == XF_WAIT;
    }
    if (tot)
        pct = (int)(done * 100 / tot);
    snprintf(tmp, sizeof tmp, "%s.tmp", A.status_path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
    FILE *f = fd >= 0 ? fdopen(fd, "w") : NULL;
    if (!f)
        return;
    fprintf(f, "pid=%d\nconnected=%d\nusers=%d\nunread=%d\ntransfers=%d\nprogress=%d\n",
            (int)getpid(), A.conn ? 1 : 0, A.nu, A.unread_chat + A.unread_pm, running, pct);
    fclose(f);
    rename(tmp, A.status_path);
}

static void update_status(void)
{
    char s[400], t[64];
    if (A.conn)
        snprintf(s, sizeof s, "Connected to %s as %s   -   %d user%s online", A.server, A.nick, A.nu, A.nu == 1 ? "" : "s");
    else if (A.rc_want && A.rc_timer)
        snprintf(s, sizeof s, "Not connected   -   trying to reconnect to %s", A.rc_host);
    else
        snprintf(s, sizeof s, "Not connected");
    WMSetLabelText(A.status, s);
    snprintf(s, sizeof s, A.conn ? "Kodiak - %s" : "Kodiak", A.server);
    if (A.conn && now_s() < A.typing_until)
        snprintf(s + strlen(s), sizeof s - strlen(s), "   (%.40s is typing...)", A.typing_nick);
    WMSetWindowTitle(A.win, s);
    snprintf(t, sizeof t, A.unread_chat ? "Chat (%d)" : "Chat", A.unread_chat);
    WMSetTabViewItemLabel(A.item[TAB_CHAT], t);
    WMSetTabViewItemLabel(A.item[TAB_NEWS], A.news_flag ? "News *" : "News");
    int running = 0;
    for (int i = 0; i < A.nx; i++)
        running += A.x[i]->state == XF_RUN || A.x[i]->state == XF_WAIT;
    snprintf(t, sizeof t, running ? "Transfers (%d)" : "Transfers", running);
    WMSetTabViewItemLabel(A.item[TAB_XFERS], t);
    WMRedisplayWidget(A.tabs);
    update_icon();
    write_status_file();
}

/* WINGs keeps the X input focus on the toplevel window, so asking the
 * server is the reliable way to know whether the user is looking at us. */
static int is_focused(void)
{
    return A.win && focus_window() == WMWidgetXID(A.win);
}

static void mark_read(void)
{
    /* private messages count as read once their window has the focus */
    Window fw = focus_window();
    for (PM *p = A.pms; p && A.unread_pm; p = p->next)
        if (fw == WMWidgetXID(p->win)) {
            A.unread_pm = 0;
            for (PM *q = A.pms; q; q = q->next) {
                set_urgent(q->win, 0);
                q->waiting = 0;
            }
            update_status();
        }
    for (Room *r = A.rooms; r; r = r->next)
        if (fw == WMWidgetXID(r->win)) {
            set_urgent(r->win, 0);
            r->waiting = 0;
        }
    if (A.mwin && fw == WMWidgetXID(A.mwin) && A.unread_pm) {
        A.unread_pm = 0;
        set_urgent(A.mwin, 0);
        update_status();
    }
    if (!is_focused())
        return;
    int before = A.unread_chat + A.unread_pm + A.news_flag;
    if (A.tab == TAB_CHAT)
        A.unread_chat = 0;
    if (A.tab == TAB_NEWS)
        A.news_flag = 0;
    if (before != A.unread_chat + A.unread_pm + A.news_flag)
        update_status();
}

/* ------------------------------------------------------------ chat */

/* WMText "appends" after wherever its cursor is, and a click in the text
 * moves the cursor: lines added after someone clicked (to select and copy,
 * say) would land in the middle. So every block goes in through here, the
 * last one added is remembered on the widget, and text_tail() puts the
 * cursor back at the end before a new line is begun. */
static void block_add(WMText *t, void *tb)
{
    if (tb) {
        WMAppendTextBlock(t, tb);
        WMHangData(t, tb);
    }
}

static void text_tail(WMText *t)
{
    void *last = WMGetHangedData(t), *tb = last ? WMRemoveTextBlock(t) : NULL, **held = NULL;
    int n = 0;
    if (tb == last) {                           /* the usual case: nobody touched it */
        if (tb)
            WMAppendTextBlock(t, tb);
        return;
    }
    /* The cursor is somewhere in the middle. Taking everything from there
     * to the end off, and putting it back, leaves the cursor at the end. */
    while (tb) {
        held = realloc(held, sizeof(void *) * (size_t)(n + 1));
        held[n++] = tb;
        if (tb == last)
            break;
        tb = WMRemoveTextBlock(t);
    }
    for (int i = 0; i < n; i++)
        WMAppendTextBlock(t, held[i]);
    free(held);
}

/* Add text in one font and colour. A newline in it starts a new line. */
static void text_add(WMText *t, WMFont *f, WMColor *c, const char *text)
{
    int first = 0;
    char *all = strdup(text), *s = all;
    text_clean(all, 1);                         /* a name cut to fit a buffer may end in half a letter */
    for (;;) {
        size_t n = strcspn(s, "\n");
        if (n > 60000)
            n = 60000;                          /* a block's length is a short */
        if (n || (first && s[n]))               /* an empty line in the middle is kept, a newline at the very end is not */
            block_add(t, WMCreateTextBlockWithText(t, n ? s : " ", f, c, (unsigned short)first, (unsigned short)(n ? n : 1)));
        if (!s[n])
            break;
        first = s[n] == '\n';
        s += n + (s[n] == '\n');
    }
    free(all);
}

static int text_batch;          /* many lines are being added: scroll once, afterwards */

/* Show the end of the text. WMScrollText() compares unsigned positions, so
 * a step bigger than the scrollable distance flies past the end and leaves
 * the view blank; and while the text is shorter than the window it reports
 * "scrolled" for ever. So: a text that cannot go back up a pixel after going
 * down one is a short one and needs nothing; otherwise go down a pixel at a
 * time (exact for a line or two), then in steps known to be safe. */
static void text_end(WMText *t)
{
    int i = 0;
    if (text_batch)
        return;
    WMThawText(t);
    if (!WMScrollText(t, 1) || !WMScrollText(t, -1))
        return;
    while (i < 64 && WMScrollText(t, 1))
        i++;
    if (i == 64)
        for (i = 0; i < 65536 && WMScrollText(t, 64); i++)
            ;
}

/* Begin a new line with a timestamp. WMText only honours a newline that is
 * followed by more text in the same call, so the break goes in front. */
static void stamp(WMText *t, uint64_t when)
{
    char ts[16];
    time_t tt = when ? (time_t)when : time(NULL);
    int started = WMGetHangedData(t) != NULL;
    text_tail(t);
    fmt_time(ts, sizeof ts, started ? "\n%H:%M " : "%H:%M ", tt);
    text_add(t, A.csmall, A.c_dim, ts);
}

static void item_free(Item *it)
{
    free(it->nick);
    free(it->text);
    free(it->quote);
}

static View *view_of(WMText *t, int make)
{
    View *v;
    for (v = A.views; v; v = v->next)
        if (v->t == t)
            return v;
    if (!make)
        return NULL;
    v = calloc(1, sizeof *v);
    v->t = t;
    v->next = A.views;
    A.views = v;
    return v;
}

static void view_drop(WMText *t)
{
    for (View **pp = &A.views; *pp; pp = &(*pp)->next)
        if ((*pp)->t == t) {
            View *v = *pp;
            *pp = v->next;
            for (int i = 0; i < v->n; i++)
                item_free(&v->it[i]);
            free(v->it);
            free(v);
            return;
        }
}

/* Message numbers belong to one connection. */
static void view_forget_ids(View *v)
{
    for (int i = 0; v && i < v->n; i++)
        v->it[i].id = v->it[i].reply_to = 0;
}

static void item_draw(WMText *t, const Item *it)
{
    char buf[240];
    WMFreezeText(t);
    if (it->kind == IT_PIC) {
        picture_draw(t, it);
        return;
    }
    if (it->kind == IT_NEW) {
        text_tail(t);
        text_add(t, A.cbold, A.c_alert, WMGetHangedData(t) ? "\n\342\200\224\342\200\224  New since you were last here  \342\200\224\342\200\224" : "\342\200\224\342\200\224  New since you were last here  \342\200\224\342\200\224");
        text_end(t);
        return;
    }
    stamp(t, it->when);
    switch (it->kind) {
    case IT_NOTE:
        text_add(t, A.cfont, A.c_dim, it->text);
        break;
    case IT_HELLO:
        text_add(t, A.cbold, A.c_text, "Connected to ");
        text_add(t, A.cbold, A.c_nick, it->text);
        break;
    case IT_MOTD:
        text_add(t, A.cfont, A.c_emote, it->text);
        break;
    case IT_ALERT:
        text_add(t, A.cbold, A.c_alert, "Server announcement: ");
        text_add(t, A.cbold, A.c_text, it->text);
        break;
    default: {
        int answer = it->reply_to && it->quote && *it->quote;
        if (answer) {                           /* what it answers, on a line of its own above it */
            snprintf(buf, sizeof buf, "> %.200s", it->quote);
            text_add(t, A.csmall, A.c_dim, buf);
        }
        snprintf(buf, sizeof buf, it->emote ? "%s* %s " : "%s%s: ", answer ? "\n    " : "", it->nick);
        text_add(t, A.cbold, it->emote ? A.c_emote : it->mine ? A.c_me : A.c_nick, buf);
        text_rich(t, A.cfont, it->emote ? A.c_emote : A.c_text, it->text);
        if (it->edited)
            text_add(t, A.csmall, A.c_dim, "  (edited)");
    }
    }
    text_end(t);
}

/* Clear a chat view and put everything back, as it is now. */
static void view_redraw(View *v)
{
    int was = text_batch;
    if (!v)
        return;
    text_batch = 1;
    WMFreezeText(v->t);
    WMClearText(v->t);
    WMHangData(v->t, NULL);
    for (int i = 0; i < v->n; i++)
        item_draw(v->t, &v->it[i]);
    text_batch = was;
    text_end(v->t);
}

/* Add something to a chat view and show it. */
static void view_add(WMText *t, const Item *src)
{
    View *v = view_of(t, 1);
    if (v->n >= 1200) {                         /* very long: the oldest go */
        for (int i = 0; i < 400; i++)
            item_free(&v->it[i]);
        memmove(v->it, v->it + 400, sizeof(Item) * (size_t)(v->n - 400));
        v->n -= 400;
        view_redraw(v);
    }
    if (v->n % 64 == 0)
        v->it = realloc(v->it, sizeof(Item) * (size_t)(v->n + 64));
    Item *it = &v->it[v->n++];
    *it = *src;
    it->nick = strdup(src->nick ? src->nick : "");
    it->text = strdup(src->text ? src->text : "");
    it->quote = src->quote ? strdup(src->quote) : NULL;
    if (!it->when)
        it->when = (uint64_t)time(NULL);
    item_draw(t, it);
}

static void chat_line(WMText *t, const char *nick, const char *text, int emote, int mine, uint64_t when)
{
    Item it = { .kind = IT_LINE, .emote = emote, .mine = mine, .when = when, .nick = (char *)nick, .text = (char *)text };
    view_add(t, &it);
    log_chat(t, nick, text, emote);
}

/* A line of the main chat or a room, with its number and what it answers. */
static void chat_msg(WMText *t, Item *it)
{
    it->kind = IT_LINE;
    view_add(t, it);
    log_chat(t, it->nick, it->text, it->emote);
}

static void text_item(WMText *t, int kind, const char *text)
{
    Item it = { .kind = kind, .text = (char *)text };
    view_add(t, &it);
}

static void text_note(WMText *t, const char *msg)
{
    text_item(t, IT_NOTE, msg);
}

static void chat_note(const char *fmt, ...)
{
    char buf[500];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    text_note(A.chat, buf);
}

static void send_chat(void)
{
    char *s = field(A.input);
    if (!strncmp(s, "/sound ", 7) && s[7]) {
        send_sound(s + 7, 0);
        WMSetTextFieldText(A.input, "");
    } else if (!strcmp(s, "/pic") || !strncmp(s, "/pic ", 5)) {
        char path[4096];
        typed_path(s + 4, path, sizeof path);
        WMSetTextFieldText(A.input, "");
        if (*path)
            picture_send(path, 0, 0, NULL);
        else
            picture_pick(A.win, 0, 0, NULL);
    } else if (!strcmp(s, "/away")) {
        away_toggle();
        WMSetTextFieldText(A.input, "");
    } else if (notify_command(s, 0, A.chat) || msg_command(s, 0, A.chat, A.win)) {
        WMSetTextFieldText(A.input, "");
    } else if (poll_command(s, 0, A.win)) {
        WMSetTextFieldText(A.input, "");
    } else if (*s && need_conn()) {
        int emote = !strncmp(s, "/me ", 4);
        begin(T_CHAT_SEND);
        msg_str(&rq, F_TEXT, emote ? s + 4 : s);
        if (emote)
            msg_u8(&rq, F_EMOTE, 1);
        submit(K_NONE, NULL, NULL, 0);
        WMSetTextFieldText(A.input, "");
    }
    wfree(s);
    WMSetFocusToWidget(A.input);
}

static void input_done(void *self, WMNotification *n)
{
    (void)self;
    if ((long)WMGetNotificationClientData(n) == WMReturnTextMovement)
        send_chat();
}

static void fill_users(void)
{
    WMClearList(A.users);
    for (int i = 0; i < A.nu; i++)
        WMAddListItem(A.users, A.u[i].nick);
    fetch_avatars();
    update_status();
}

static void draw_row_bg(Drawable d, int state, WMRect *r)
{
    XFillRectangle(A.dpy, d, WMColorGC((state & WLDSSelected) ? A.white : A.gray),
                   r->pos.x, r->pos.y, r->size.width, r->size.height);
}

/* User icons: twelve by twelve silhouettes, one colour each. Icon 0 means
 * "none" and shows a plain dot coloured by role instead. */
static const struct { const char *name; unsigned char r, g, b; unsigned short rows[12]; } icons[] = {
    { "None", 0, 0, 0, { 0 } },
    { "Smiley", 0xc7, 0x9a, 0x00, { 0x1F8, 0x7FE, 0x7FE, 0xEF7, 0xEF7, 0xFFF, 0xFFF, 0xDFB, 0xE07, 0x7FE, 0x7FE, 0x1F8 } },
    { "Heart", 0xc0, 0x39, 0x2b, { 0x000, 0x71C, 0xFBE, 0xFFE, 0xFFE, 0xFFE, 0x7FC, 0x3F8, 0x1F0, 0x0E0, 0x040, 0x000 } },
    { "Star", 0xd6, 0x89, 0x10, { 0x060, 0x060, 0x0F0, 0xFFF, 0x7FE, 0x3FC, 0x1F8, 0x3FC, 0x3FC, 0x79E, 0x606, 0x000 } },
    { "Cat", 0x7d, 0x3c, 0x98, { 0x801, 0xC03, 0xE07, 0xFFF, 0xFFF, 0xCF3, 0xCF3, 0xFFF, 0xF9F, 0x7FE, 0x3FC, 0x1F8 } },
    { "Robot", 0x2e, 0x86, 0xc1, { 0x060, 0x060, 0x7FE, 0x7FE, 0x666, 0x666, 0x7FE, 0x7FE, 0x606, 0x7FE, 0x30C, 0x30C } },
    { "Ghost", 0x5d, 0x6d, 0x7e, { 0x1F8, 0x7FE, 0x7FE, 0xE67, 0xE67, 0xFFF, 0xFFF, 0xFFF, 0xFFF, 0xFFF, 0xDB6, 0x924 } },
    { "Bolt", 0xb7, 0x95, 0x0b, { 0x03C, 0x078, 0x0F0, 0x1E0, 0x3FC, 0x7F8, 0x070, 0x0E0, 0x0C0, 0x180, 0x100, 0x000 } },
    { "Note", 0x11, 0x7a, 0x65, { 0x07F, 0x07F, 0x041, 0x041, 0x041, 0x041, 0x041, 0x3CF, 0x7DF, 0x79E, 0x30C, 0x000 } },
    { "Diamond", 0x1f, 0x61, 0x8d, { 0x060, 0x0F0, 0x1F8, 0x3FC, 0x7FE, 0xFFF, 0xFFF, 0x7FE, 0x3FC, 0x1F8, 0x0F0, 0x060 } },
    { "Skull", 0x42, 0x49, 0x49, { 0x1F8, 0x7FE, 0xFFF, 0xFFF, 0xC63, 0xC63, 0xFFF, 0x79E, 0x3FC, 0x2D4, 0x3FC, 0x000 } },
    { "Invader", 0x1e, 0x84, 0x49, { 0x000, 0x000, 0x204, 0x108, 0x3FC, 0x6F6, 0xFFF, 0xBFD, 0xA05, 0x198, 0x000, 0x000 } },
};
#define NICONS ((int)(sizeof icons / sizeof icons[0]))

static void draw_icon(Drawable d, int x, int y, int icon)
{
    GC gc = WMColorGC(A.black);
    XSetForeground(A.dpy, gc, px(icons[icon].r, icons[icon].g, icons[icon].b));
    for (int r = 0; r < 12; r++)
        for (int c = 0; c < 12; c++)
            if (icons[icon].rows[r] & (0x800 >> c))
                XDrawPoint(A.dpy, d, gc, x + c, y + r);
    XSetForeground(A.dpy, gc, WMColorPixel(A.black));
}

/* Profile pictures travel as 32x32 RGBA. Lists show them at half size. */
static WMPixmap *avatar_pixmap(const uint8_t *rgba, int size)
{
    RImage *img = RCreateImage(AVATAR_SIZE, AVATAR_SIZE, True), *use = img;
    if (!img)
        return NULL;
    memcpy(img->data, rgba, AVATAR_BYTES);
    if (size != AVATAR_SIZE && (use = RSmoothScaleImage(img, size, size)) == NULL)
        use = img;
    WMPixmap *p = WMCreatePixmapFromRImage(A.scr, use, 128);
    if (use != img)
        RReleaseImage(use);
    RReleaseImage(img);
    return p;
}

static void user_release(User *u)
{
    if (u->av)
        WMReleasePixmap(u->av);
    u->av = NULL;
    u->av_asked = 0;
}

/* Ask for the pictures we do not have yet, a few at a time. */
static void fetch_avatars(void)
{
    for (int i = 0; i < A.nu && A.av_pending < 8 && A.conn; i++) {
        User *u = &A.u[i];
        if (u->icon != ICON_CUSTOM || u->av || u->av_asked)
            continue;
        begin(T_AVATAR_GET);
        msg_u32(&rq, F_USER_ID, u->id);
        submit(K_AVATAR, NULL, NULL, u->id);
        u->av_asked = 1;
        A.av_pending++;
    }
}

/* One row of a user list: icon (or role dot), then the nickname. Admins
 * are shown in red, guests in grey, and your own name in bold. */
static void paint_user(User *u, Drawable d, int state, WMRect *r)
{
    draw_row_bg(d, state, r);
    if (!u)
        return;
    int admin = (u->perms & P_KICK) != 0, guest = !(u->perms & P_PM);
    if (u->av)
        WMDrawPixmap(u->av, d, r->pos.x + 2, r->pos.y + (r->size.height - 16) / 2);
    else if (u->icon >= 1 && u->icon < NICONS)
        draw_icon(d, r->pos.x + 4, r->pos.y + (r->size.height - 12) / 2, u->icon);
    else
        XFillArc(A.dpy, d, WMColorGC(admin ? A.red : guest ? A.dark : A.green),
                 r->pos.x + 5, r->pos.y + (r->size.height - 9) / 2, 9, 9, 0, 360 * 64);
    WMFont *f = (u->id == A.myid) ? A.bold : A.font;
    int away = (u->flags & UF_AWAY) != 0, ign = u->id != A.myid && is_ignored(u->nick);
    WMDrawString(A.scr, d, away || ign ? A.dim : admin ? A.red : guest ? A.dim : A.black, f, r->pos.x + 22,
                 r->pos.y + (r->size.height - (int)WMFontHeight(f)) / 2, u->nick, strlen(u->nick));
    if (away || ign) {                                  /* a small note after the name */
        const char *tag = ign ? "ignored" : "away";
        int nx = r->pos.x + 22 + WMWidthOfString(f, u->nick, strlen(u->nick)) + 6;
        if (nx + WMWidthOfString(A.small, tag, strlen(tag)) < r->pos.x + (int)r->size.width - 2)
            WMDrawString(A.scr, d, A.dim, A.small, nx, r->pos.y + (r->size.height - (int)WMFontHeight(A.small)) / 2, tag, strlen(tag));
        if (ign) {
            int y = r->pos.y + r->size.height / 2;
            XDrawLine(A.dpy, d, WMColorGC(A.dark), r->pos.x + 22, y, r->pos.x + 22 + WMWidthOfString(f, u->nick, strlen(u->nick)), y);
        }
    }
    if (u->spoke && now_s() - u->spoke < 0.6) {         /* talking right now */
        int cx = r->pos.x + r->size.width - 20, cy = r->pos.y + r->size.height / 2;
        GC gc = WMColorGC(A.green);
        XFillArc(A.dpy, d, gc, cx - 3, cy - 3, 6, 6, 0, 360 * 64);
        XDrawArc(A.dpy, d, gc, cx - 6, cy - 6, 12, 12, -50 * 64, 100 * 64);
        XDrawArc(A.dpy, d, gc, cx - 9, cy - 9, 18, 18, -50 * 64, 100 * 64);
    }
}

static void draw_user(WMList *l, int index, Drawable d, char *text, int state, WMRect *r)
{
    (void)l; (void)text;
    paint_user(index >= 0 && index < A.nu ? &A.u[index] : NULL, d, state, r);
}

/* ------------------------------------------------------------ private messages */

static void pm_layout(void *self, WMNotification *n)
{
    (void)n;
    PM *p = self;
    int w = WMWidgetWidth(p->win), h = WMWidgetHeight(p->win);
    WMMoveWidget(p->text, 8, 8);
    WMResizeWidget(p->text, w - 16, h - 48);
    WMMoveWidget(p->in, 8, h - 32);
    WMResizeWidget(p->in, w - 16 - 150, 24);
    place(p->more, w - 152, h - 31, 84, 22);
    WMMoveWidget(p->call, w - 62, h - 31);
    WMResizeWidget(p->call, 56, 22);
}

static void pm_close(WMWidget *w, void *data)
{
    (void)w;
    PM *p = data, **pp = &A.pms;
    while (*pp && *pp != p)
        pp = &(*pp)->next;
    if (*pp)
        *pp = p->next;
    if (p->uid && A.call_uid == p->uid)
        call_end();
    WMRemoveNotificationObserver(p);
    view_drop(p->text);
    WMDestroyWidget(p->win);
    free(p->held);
    free(p->held_file);
    free(p->offers);
    free(p);
}

static void pm_send(void *self, WMNotification *n)
{
    PM *p = self;
    if ((long)WMGetNotificationClientData(n) != WMReturnTextMovement)
        return;
    char *s = field(p->in);
    if ((!strcmp(s, "/pic") || !strncmp(s, "/pic ", 5)) && p->uid && need_conn()) {
        char path[4096];
        typed_path(s + 4, path, sizeof path);
        WMSetTextFieldText(p->in, "");
        if (*path)
            picture_send(path, 0, p->uid, p->text);
        else
            picture_pick(p->win, 0, p->uid, p->text);
    } else if (!strcmp(s, "/get")) {
        WMSetTextFieldText(p->in, "");
        if (need_conn())
            get_files(p);
    } else if (!strcmp(s, "/file") || !strncmp(s, "/file ", 6)) {
        char path[4096];
        typed_path(s + 5, path, sizeof path);
        WMSetTextFieldText(p->in, "");
        if (need_conn() && *path)
            send_file(p, path);
        else if (A.conn)
            send_file_pick(p);
    } else if (!strcmp(s, "/trust") || !strcmp(s, "/accept") || !strcmp(s, "/decline")) {
        WMSetTextFieldText(p->in, "");
        if (s[1] == 't')
            pm_trust(p);
        else if (p->uid && need_conn())
            game_answer(p, s[1] == 'a');
    } else if (*s && need_conn()) {
        int here = p->uid && find_user(p->uid), elsewhere = strcmp(p->server, server_key()) != 0;
        if (elsewhere || (!here && !p->login[0])) {
            WMRunAlertPanel(A.scr, p->win, "Kodiak", elsewhere ? "This conversation was on another server." : "That user is no longer connected.", "OK", NULL, NULL);
        } else {
            pm_say(p, s);
            WMSetTextFieldText(p->in, "");
        }
    }
    wfree(s);
    WMSetFocusToWidget(p->in);
}

static PM *pm_open(uint32_t uid, const char *nick, int focus) { return pm_make(uid, "", nick, focus); }

/* The window for messages with one person, known by their number while they
 * are here and by their account (when it has been told) at any time. */
static PM *pm_make(uint32_t uid, const char *login, const char *nick, int focus)
{
    PM *p;
    char title[160];
    for (p = A.pms; p; p = p->next)
        if (uid && p->uid == uid) {
            if (focus) {
                XMapRaised(A.dpy, WMWidgetXID(p->win));
                WMSetFocusToWidget(p->in);
            }
            return p;
        }
    if ((p = *login ? pm_of_login(login) : NULL)) {
        if (uid)
            p->uid = uid;
        if (focus)
            XMapRaised(A.dpy, WMWidgetXID(p->win));
        return p;
    }
    p = calloc(1, sizeof *p);
    p->uid = uid;
    copy_str(p->login, sizeof p->login, login);
    copy_str(p->server, sizeof p->server, server_key());
    copy_str(p->nick, sizeof p->nick, nick);
    p->win = WMCreateWindowWithStyle(A.scr, "message",
                                     WMTitledWindowMask | WMClosableWindowMask | WMMiniaturizableWindowMask | WMResizableWindowMask);
    snprintf(title, sizeof title, "Message - %s", nick);
    WMSetWindowTitle(p->win, title);
    WMSetWindowMinSize(p->win, 260, 160);
    WMResizeWidget(p->win, 380, 260);
    WMSetWindowCloseAction(p->win, pm_close, p);
    if (WMGetApplicationIconPixmap(A.scr))
        WMSetWindowMiniwindowPixmap(p->win, WMGetApplicationIconPixmap(A.scr));
    WMSetWindowMiniwindowTitle(p->win, nick);
    p->text = WMCreateText(p->win);
    WMSetTextHasVerticalScroller(p->text, True);
    WMSetTextEditable(p->text, False);
    WMSetTextRelief(p->text, WRSunken);
    chat_style(p->text);
    p->in = WMCreateTextField(p->win);
    WMAddNotificationObserver(pm_send, p, WMTextDidEndEditingNotification, p->in);
    WMAddNotificationObserver(typing_pm, p, WMTextDidChangeNotification, p->in);
    p->call = WMCreateSwitchButton(p->win);
    WMSetButtonText(p->call, "Call");
    WMSetButtonAction(p->call, call_toggle, p);
    WMSetButtonEnabled(p->call, voice_available());
    p->more = WMCreatePopUpButton(p->win);
    WMSetPopUpButtonPullsDown(p->more, True);
    WMSetPopUpButtonText(p->more, "More");
    WMAddPopUpButtonItem(p->more, "Safety...");
    WMAddPopUpButtonItem(p->more, "Chess");
    WMAddPopUpButtonItem(p->more, "Checkers");
    WMAddPopUpButtonItem(p->more, "Battleship");
    WMAddPopUpButtonItem(p->more, "Go");
    WMAddPopUpButtonItem(p->more, "Connect 4");
    WMAddPopUpButtonItem(p->more, "Send File");
    WMAddPopUpButtonItem(p->more, "Get File");
    WMSetPopUpButtonAction(p->more, pm_more, p);
    drop_here(p->text);
    drop_here(p->in);
    WMSetViewNotifySizeChanges(WMWidgetView(p->win), True);
    WMAddNotificationObserver(pm_layout, p, WMViewSizeDidChangeNotification, WMWidgetView(p->win));
    pm_layout(p, NULL);
    WMRealizeWidget(p->win);
    WMMapSubwidgets(p->win);
    if (!focus) {
        /* An incoming message must not grab the keyboard from whatever the
         * user is typing, so its window starts as a miniwindow. */
        XWMHints *h = XGetWMHints(A.dpy, WMWidgetXID(p->win));
        if (h) {
            h->flags |= StateHint;
            h->initial_state = IconicState;
            XSetWMHints(A.dpy, WMWidgetXID(p->win), h);
            XFree(h);
        }
    }
    WMMapWidget(p->win);
    if (A.wmapp)
        WMAppAddWindow(A.wmapp, WMWidgetXID(p->win));
    if (focus)
        WMSetFocusToWidget(p->in);
    p->next = A.pms;
    A.pms = p;
    pm_ask_key(p);
    return p;
}

static void user_message(WMWidget *w, void *d)
{
    (void)w; (void)d;
    int row = WMGetListSelectedItemRow(A.users);
    if (row < 0 || row >= A.nu)
        return;
    if (A.u[row].id == A.myid)
        return;
    for (PM *p = A.pms; p; p = p->next)         /* a message already received can always be read */
        if (p->uid == A.u[row].id) {
            pm_open(p->uid, p->nick, 1);
            return;
        }
    if (!(A.perms & P_PM)) {
        WMRunAlertPanel(A.scr, A.win, "Kodiak", "Guests cannot send private messages on this server.", "OK", NULL, NULL);
        return;
    }
    pm_open(A.u[row].id, A.u[row].nick, 1);
}

static void user_kick(WMWidget *w, void *d)
{
    (void)w; (void)d;
    int row = WMGetListSelectedItemRow(A.users);
    if (row < 0 || row >= A.nu || !need_conn())
        return;
    char q[260];
    uint32_t who = A.u[row].id;
    snprintf(q, sizeof q, "Disconnect %s? A ban also keeps their address and account from coming back.", A.u[row].nick);
    int r = WMRunAlertPanel(A.scr, A.win, "Disconnect user", q, "Cancel", "Disconnect", "Ban...");
    if (r == WAPRAlternate) {
        begin(T_KICK);
        msg_u32(&rq, F_USER_ID, who);
        submit(K_NONE, NULL, NULL, 0);
    } else if (r == WAPROther && A.conn) {
        char *why = WMRunInputPanel(A.scr, A.win, "Ban", "Reason (for your own records):", "", "Ban", "Cancel");
        if (why) {
            begin(T_BAN);
            msg_u32(&rq, F_USER_ID, who);
            msg_str(&rq, F_TEXT, why);
            submit(K_NONE, NULL, NULL, 0);
            wfree(why);
        }
    }
}

/* ------------------------------------------------------------ files */

static void show_path(void)
{
    char s[1300];
    if (A.search[0])
        snprintf(s, sizeof s, "Search: %s", A.search);
    else if (A.note[0])
        snprintf(s, sizeof s, "/%s   (%s)", A.cwd, A.note);
    else
        snprintf(s, sizeof s, "/%s", A.cwd);
    WMSetLabelText(A.pathl, s);
}

static void reload_files(const char *path)
{
    if (!A.conn)
        return;
    begin(T_FILE_LIST);
    msg_str(&rq, F_PATH, path);
    submit(K_FILES, path, NULL, 0);
}

static void files_reload(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (need_conn())
        reload_files(A.cwd);
}

static void files_up(WMWidget *w, void *d)
{
    (void)w; (void)d;
    char up[1024];
    copy_str(up, sizeof up, A.cwd);
    if (A.search[0]) {                  /* "Up" from search results goes back to the folder */
        reload_files(up);
        return;
    }
    char *s = strrchr(up, '/');
    if (s)
        *s = 0;
    else
        up[0] = 0;
    reload_files(up);
}

/* Downloads wait in the transfer list and start two at a time, because a
 * ticket from the server is only good for a minute. */
static void queue_xfer(int upload, const char *remote, const char *local, const char *name, uint64_t size)
{
    for (int i = 0; i < A.nx; i++)
        if ((A.x[i]->state == XF_RUN || A.x[i]->state == XF_WAIT) && A.x[i]->upload == upload && !strcmp(A.x[i]->local, local))
            return;
    Xfer *x = calloc(1, sizeof *x);
    x->id = ++A.next_xid;
    x->upload = upload;
    x->state = XF_WAIT;
    copy_str(x->remote_dir, sizeof x->remote_dir, remote);
    char *cutat = strrchr(x->remote_dir, '/');
    if (cutat)
        *cutat = 0;
    else
        x->remote_dir[0] = 0;
    x->size = size;
    copy_str(x->remote, sizeof x->remote, remote);
    copy_str(x->local, sizeof x->local, local);
    copy_str(x->name, sizeof x->name, name);
    x->notify_fd = A.xpipe[1];
    A.x = realloc(A.x, sizeof(Xfer *) * (A.nx + 1));
    A.x[A.nx++] = x;
}

static void pump_queue(void)
{
    int active = 0;
    if (!A.conn)
        return;
    for (int i = 0; i < A.nx; i++)
        active += A.x[i]->state == XF_RUN || (A.x[i]->state == XF_WAIT && A.x[i]->asked);
    for (int i = 0; i < A.nx && active < 2; i++) {
        Xfer *x = A.x[i];
        if (x->state != XF_WAIT || x->asked)
            continue;
        if (x->sealed) {                        /* for one person; always from the start */
            begin(x->upload ? T_DROP_PUT : T_DROP_GET);
            if (!x->upload)
                msg_put(&rq, F_DROP, x->drop, 16);
            else {
                msg_u64(&rq, F_SIZE, x->size);
                if (x->to_login[0])
                    msg_str(&rq, F_LOGIN, x->to_login);
                else
                    msg_u32(&rq, F_USER_ID, x->to);
            }
            submit(K_DL, NULL, NULL, (uint64_t)x->id);
            x->asked = 1;
            active++;
            continue;
        }
        if (x->upload) {
            begin(T_FILE_UPLOAD);
            msg_str(&rq, F_PATH, x->remote);
            msg_u64(&rq, F_SIZE, x->size);
            submit(K_DL, NULL, NULL, (uint64_t)x->id);
            x->asked = 1;
            active++;
            continue;
        }
        char part[sizeof x->local + 8];
        struct stat sb;
        uint64_t have = 0;
        snprintf(part, sizeof part, "%s.part", x->local);
        if (!stat(part, &sb) && (uint64_t)sb.st_size <= x->size)
            have = (uint64_t)sb.st_size;        /* resume an interrupted download */
        begin(T_FILE_DOWNLOAD);
        msg_str(&rq, F_PATH, x->remote);
        msg_u64(&rq, F_OFFSET, have);
        submit(K_DL, NULL, NULL, (uint64_t)x->id);
        x->asked = 1;
        active++;
    }
}

/* Transfers that have ended and have something to be done about it. */
static void xfers_ended(void)
{
    for (int i = 0; i < A.nx; i++) {
        Xfer *x = A.x[i];
        if (x->told || x->state == XF_RUN || x->state == XF_WAIT)
            continue;
        if (x->sealed)
            sealed_done(x);
        else if (x->copy_root[0])
            sync_done(x);
        x->told = 1;
    }
}

static void queue_changed(void)
{
    xfers_ended();
    fill_xfers();
    pump_queue();
    update_status();
}

static void start_download(File *f)
{
    char local[2048], remote[1300];
    struct stat sb;
    snprintf(local, sizeof local, "%s/%s", download_dir(), f->name);
    if (!stat(local, &sb)) {
        char q[600];
        snprintf(q, sizeof q, "\"%s\" is already in your download folder. Replace it?", f->name);
        if (WMRunAlertPanel(A.scr, A.win, "Download", q, "Cancel", "Replace", NULL) != WAPRAlternate)
            return;
        unlink(local);
    }
    (void)remote;
    queue_xfer(0, f->path, local, f->name, f->size);
    queue_changed();
}

/* Folder downloads: list one folder at a time, queue its files, and put
 * its subfolders on the list of folders still to visit. */
static void walk_add(const char *remote, const char *local, int depth)
{
    if (depth > 24 || A.nwalks > 20000)
        return;
    A.walks = realloc(A.walks, sizeof(Walk) * (A.nwalks + 1));
    Walk *w = &A.walks[A.nwalks++];
    copy_str(w->remote, sizeof w->remote, remote);
    copy_str(w->local, sizeof w->local, local);
    w->depth = depth;
}

static void walk_next(void)
{
    if (A.walking || !A.nwalks || !A.conn)
        return;
    Walk w = A.walks[--A.nwalks];
    mkdir(w.local, 0755);
    begin(T_FILE_LIST);
    msg_str(&rq, F_PATH, w.remote);
    submit(K_WALK, w.remote, w.local, (uint64_t)w.depth);
    A.walking = 1;
}

static void walk_reply(const Msg *m, const char *remote, const char *local, int depth)
{
    size_t pos = 0, l;
    uint16_t id;
    const uint8_t *d;
    A.walking = 0;
    while (m && msg_next(m, &pos, &id, &d, &l)) {
        char name[256], r[1300], lp[2048];
        struct stat sb;
        if (id != F_ENTRY || l < 18 || l - 17 > 255)
            continue;
        memcpy(name, d + 17, l - 17);
        name[l - 17] = 0;
        if (strchr(name, '/') || name[0] == '.' || strlen(name) != l - 17)
            continue;                           /* same suspicion as the file list */
        char checked[256];
        memcpy(checked, name, sizeof checked);
        text_clean(checked, 0);
        if (strcmp(checked, name))
            continue;
        join_path(r, sizeof r, remote, name);
        if (snprintf(lp, sizeof lp, "%s/%s", local, name) >= (int)sizeof lp)
            continue;
        if (d[0] == 1)
            walk_add(r, lp, depth + 1);
        else if (A.nx < 20000) {
            uint64_t size = rd64(d + 1);
            if (!stat(lp, &sb)) {
                if ((uint64_t)sb.st_size == size)
                    continue;                   /* already have it */
                unlink(lp);
            }
            char shown[256];
            const char *rel = strstr(r, A.cwd) == r && A.cwd[0] ? r + strlen(A.cwd) + 1 : r;
            snprintf(shown, sizeof shown, "%.250s", rel);
            queue_xfer(0, r, lp, shown, size);
        }
    }
    walk_next();
    if (!A.walking)
        chat_note("Folder download queued. See the Transfers tab.");
    queue_changed();
}

static void start_folder(File *f)
{
    char local[2048], remote[1300];
    snprintf(local, sizeof local, "%s/%s", download_dir(), f->name);
    copy_str(remote, sizeof remote, f->path);
    walk_add(remote, local, 0);
    walk_next();
}

static void files_open(WMWidget *w, void *d)
{
    (void)w; (void)d;
    int row = WMGetListSelectedItemRow(A.files);
    if (row < 0 || row >= A.nf || !need_conn())
        return;
    if (A.f[row].dir) {
        reload_files(A.f[row].path);
    } else if (!(A.perms & P_DOWNLOAD))
        WMRunAlertPanel(A.scr, A.win, "Kodiak", "You are not allowed to download from this server.", "OK", NULL, NULL);
    else
        start_download(&A.f[row]);
}

/* The Download button: a file, or a whole folder with everything in it. */
static void files_download(WMWidget *w, void *d)
{
    (void)w; (void)d;
    int row = WMGetListSelectedItemRow(A.files);
    if (row < 0 || row >= A.nf || !need_conn())
        return;
    if (!(A.perms & P_DOWNLOAD))
        WMRunAlertPanel(A.scr, A.win, "Kodiak", "You are not allowed to download from this server.", "OK", NULL, NULL);
    else if (A.f[row].dir)
        start_folder(&A.f[row]);
    else
        start_download(&A.f[row]);
}

/* Upload a folder: make each folder on the server (quietly, it may be
 * there already), then queue every file. Hidden files and links are left
 * out. */
static int upload_tree(const char *local, const char *remote, int depth, int *count)
{
    DIR *d = opendir(local);
    struct dirent *e;
    if (!d)
        return 0;
    begin(T_FILE_MKDIR);
    msg_str(&rq, F_PATH, remote);
    submit(K_QUIET, NULL, NULL, 0);
    while ((e = readdir(d)) && *count < 20000) {
        char lp[4096], rp[1300], shown[256];
        struct stat sb;
        if (e->d_name[0] == '.' || strlen(e->d_name) > 255)
            continue;
        if (snprintf(lp, sizeof lp, "%s/%s", local, e->d_name) >= (int)sizeof lp || lstat(lp, &sb))
            continue;
        if (snprintf(rp, sizeof rp, "%s/%s", remote, e->d_name) >= (int)sizeof rp)
            continue;
        if (S_ISDIR(sb.st_mode) && depth < 24)
            upload_tree(lp, rp, depth + 1, count);
        else if (S_ISREG(sb.st_mode)) {
            const char *rel = A.cwd[0] && strstr(rp, A.cwd) == rp ? rp + strlen(A.cwd) + 1 : rp;
            snprintf(shown, sizeof shown, "%.250s", rel);
            queue_xfer(1, rp, lp, shown, (uint64_t)sb.st_size);
            (*count)++;
        }
    }
    closedir(d);
    return 1;
}

/* Queue one file or folder from this computer for the folder being shown. */
static void upload_path(const char *path_in)
{
    char path[4096], remote[1300];
    struct stat sb;
    if (!A.conn)
        return;
    if (!(A.perms & P_UPLOAD)) {
        alert("You are not allowed to upload to this server.");
        return;
    }
    copy_str(path, sizeof path, path_in);
    while (strlen(path) > 1 && path[strlen(path) - 1] == '/')
        path[strlen(path) - 1] = 0;
    if (stat(path, &sb) || !(S_ISREG(sb.st_mode) || S_ISDIR(sb.st_mode))) {
        alert("%s is not a file or a folder that can be uploaded.", path);
        return;
    }
    if (A.search[0])
        reload_files(A.cwd);            /* uploads go to the folder, not into a list of search results */
    const char *name = strrchr(path, '/');
    name = name ? name + 1 : path;
    if (!*name || name[0] == '.')
        return;
    join_path(remote, sizeof remote, A.cwd, name);
    if (S_ISDIR(sb.st_mode)) {
        int count = 0;
        if (!(A.perms & P_MKDIR))
            alert("You are not allowed to create folders on this server, so a folder cannot be uploaded.");
        else {
            upload_tree(path, remote, 0, &count);
            chat_note("Uploading the folder %s: %d file%s queued.", name, count, count == 1 ? "" : "s");
            begin(T_PING);
            submit(K_RELOAD_FILES, NULL, NULL, 0);      /* refresh once the folders have been made */
        }
    } else
        queue_xfer(1, remote, path, name, (uint64_t)sb.st_size);
}

static void files_upload(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (!need_conn())
        return;
    if (!(A.perms & P_UPLOAD)) {
        WMRunAlertPanel(A.scr, A.win, "Kodiak", "You are not allowed to upload to this server.", "OK", NULL, NULL);
        return;
    }
    WMOpenPanel *panel = WMGetOpenPanel(A.scr);
    WMSetFilePanelCanChooseDirectories(panel, True);
    WMSetFilePanelCanChooseFiles(panel, True);
    if (!WMRunModalFilePanelForDirectory(panel, A.win, getenv("HOME"), "Upload a file or a folder", NULL))
        return;
    char *path = WMGetFilePanelFileName(panel);
    if (path) {
        upload_path(path);
        queue_changed();
        wfree(path);
        flush_alerts();
    }
}

/* Search the whole shared folder by name. */
static void files_search(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (!need_conn())
        return;
    char *q = WMRunInputPanel(A.scr, A.win, "Search Files", "Find files and folders whose name contains:", A.search, "Search", "Cancel");
    if (q && strlen(q) >= 2) {
        begin(T_FILE_SEARCH);
        msg_str(&rq, F_TEXT, q);
        submit(K_SEARCH, q, NULL, 0);
    }
    if (q)
        wfree(q);
}

/* Size, date and description of the selected item. */
static void files_info(WMWidget *w, void *d)
{
    (void)w; (void)d;
    int row = WMGetListSelectedItemRow(A.files);
    if (row < 0 || row >= A.nf || !need_conn())
        return;
    begin(T_FILE_INFO);
    msg_str(&rq, F_PATH, A.f[row].path);
    submit(K_INFO, A.f[row].path, NULL, (uint64_t)A.f[row].dir);
}

/* Shown after the reply has been handled, so no panel runs inside the network code. */
static void show_info(void)
{
    char msg[900], sz[32], date[40];
    time_t t = (time_t)A.info.when;
    if (!A.info.ready)
        return;
    A.info.ready = 0;
    human(A.info.size, sz, sizeof sz);
    fmt_time(date, sizeof date, "%Y-%m-%d %H:%M", t);
    const char *name = strrchr(A.info.path, '/');
    name = name ? name + 1 : A.info.path;
    if (A.info.dir)
        snprintf(msg, sizeof msg, "Folder, changed %s\n%s", date, A.info.text[0] ? A.info.text : "No description.");
    else
        snprintf(msg, sizeof msg, "%s, changed %s\n%s", sz, date, A.info.text[0] ? A.info.text : "No description.");
    int can = (A.perms & (P_UPLOAD | P_DELETE)) != 0;
    if (WMRunAlertPanel(A.scr, A.win, name, msg, "OK", can ? "Describe..." : NULL, NULL) != WAPRAlternate || !A.conn)
        return;
    char *text = WMRunInputPanel(A.scr, A.win, name, "Description (leave empty to remove it):", A.info.text, "Save", "Cancel");
    if (text) {
        begin(T_FILE_COMMENT);
        msg_str(&rq, F_PATH, A.info.path);
        msg_str(&rq, F_TEXT, text);
        submit(K_NONE, NULL, NULL, 0);
        wfree(text);
    }
}

static void files_mkdir(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (!need_conn())
        return;
    char *name = WMRunInputPanel(A.scr, A.win, "New Folder", "Name for the new folder:", "", "Create", "Cancel");
    if (name && *name) {
        char remote[1300];
        join_path(remote, sizeof remote, A.cwd, name);
        begin(T_FILE_MKDIR);
        msg_str(&rq, F_PATH, remote);
        submit(K_RELOAD_FILES, NULL, NULL, 0);
    }
    if (name)
        wfree(name);
}

static void files_delete(WMWidget *w, void *d)
{
    (void)w; (void)d;
    int row = WMGetListSelectedItemRow(A.files);
    if (row < 0 || row >= A.nf || !need_conn())
        return;
    char q[600], remote[1300];
    snprintf(q, sizeof q, "Delete \"%s\" from the server? This cannot be undone.", A.f[row].name);
    if (WMRunAlertPanel(A.scr, A.win, "Delete", q, "Cancel", "Delete", NULL) != WAPRAlternate)
        return;
    copy_str(remote, sizeof remote, A.f[row].path);
    begin(T_FILE_DELETE);
    msg_str(&rq, F_PATH, remote);
    submit(K_RELOAD_FILES, NULL, NULL, 0);
}

static void files_folder(WMWidget *w, void *d)
{
    (void)w; (void)d;
    WMOpenPanel *panel = WMGetOpenPanel(A.scr);
    WMSetFilePanelCanChooseDirectories(panel, True);
    WMSetFilePanelCanChooseFiles(panel, False);
    if (WMRunModalFilePanelForDirectory(panel, A.win, download_dir(), "Choose the download folder", NULL)) {
        char *path = WMGetFilePanelFileName(panel);
        if (path) {
            WMSetUDStringForKey(A.ud, path, "DownloadFolder");
            WMSynchronizeUserDefaults(A.ud);
            wfree(path);
        }
    }
}

/* Shorten a string with "..." until it fits in `room` pixels. */
static void fit(WMFont *font, const char *in, char *out, size_t len, int room)
{
    snprintf(out, len - 4, "%s", in);
    int n = strlen(out);
    if (WMWidthOfString(font, out, n) <= room)
        return;
    while (n > 1) {
        n--;
        while (n > 0 && (out[n] & 0xC0) == 0x80)    /* never cut a UTF-8 sequence in half */
            n--;
        strcpy(out + n, "...");
        if (WMWidthOfString(font, out, n + 3) <= room)
            return;
    }
}

static void draw_file(WMList *l, int index, Drawable d, char *text, int state, WMRect *r)
{
    (void)l; (void)text;
    draw_row_bg(d, state, r);
    if (index < 0 || index >= A.nf)
        return;
    File *f = &A.f[index];
    int x = r->pos.x, y = r->pos.y, h = r->size.height, w = r->size.width;
    int ty = y + (h - (int)WMFontHeight(A.font)) / 2;
    Display *dp = A.dpy;
    GC gc = WMColorGC(A.black);
    if (f->dir) {                                   /* a little folder */
        XSetForeground(dp, gc, px(232, 184, 72));
        XFillRectangle(dp, d, gc, x + 5, y + h / 2 - 4, 13, 9);
        XFillRectangle(dp, d, gc, x + 5, y + h / 2 - 6, 6, 3);
        XSetForeground(dp, gc, px(120, 90, 20));
        XDrawRectangle(dp, d, gc, x + 5, y + h / 2 - 4, 13, 9);
    } else {                                        /* a little sheet of paper */
        XSetForeground(dp, gc, px(255, 255, 255));
        XFillRectangle(dp, d, gc, x + 7, y + h / 2 - 6, 9, 12);
        XSetForeground(dp, gc, px(90, 90, 90));
        XDrawRectangle(dp, d, gc, x + 7, y + h / 2 - 6, 9, 12);
        XDrawLine(dp, d, gc, x + 9, y + h / 2 - 2, x + 14, y + h / 2 - 2);
        XDrawLine(dp, d, gc, x + 9, y + h / 2 + 1, x + 14, y + h / 2 + 1);
    }
    XSetForeground(dp, gc, WMColorPixel(A.black));
    char sz[32] = "", date[32] = "";
    time_t t = (time_t)f->mtime;
    if (!f->dir)
        human(f->size, sz, sizeof sz);
    fmt_time(date, sizeof date, "%Y-%m-%d %H:%M", t);
    int dw = WMWidthOfString(A.font, "0000-00-00 00:00", 16);
    int sw = WMWidthOfString(A.font, sz, strlen(sz));
    char name[1310];
    fit(f->dir ? A.bold : A.font, A.search[0] ? f->path : f->name, name, sizeof name, w - 28 - dw - 110);
    WMDrawString(A.scr, d, A.black, f->dir ? A.bold : A.font, x + 26, ty, name, strlen(name));
    WMDrawString(A.scr, d, A.dim, A.font, x + w - dw - 18 - sw, ty, sz, strlen(sz));
    WMDrawString(A.scr, d, A.dim, A.font, x + w - dw - 8, ty, date, strlen(date));
}

/* ------------------------------------------------------------ news */

static void reload_news(void)
{
    if (!A.conn || !(A.perms & P_NEWS_READ))
        return;
    begin(T_NEWS_LIST);
    submit(K_NEWS, NULL, NULL, 0);
}

/* Put the posts in the order they are shown. Each is placed once, whatever
 * the server says about who answers whom (even each other, in a circle). */
static void add_thread(Post *src, int n, Post *dst, int *nd, uint32_t parent, int depth)
{
    for (int k = 0; k < n; k++) {
        int i = depth ? k : n - 1 - k;      /* newest threads first, replies oldest first */
        if (src[i].parent != parent || src[i].depth || depth > 500)
            continue;
        src[i].depth = 1;                   /* taken */
        dst[*nd] = src[i];
        dst[(*nd)++].depth = depth;
        if (src[i].id)
            add_thread(src, n, dst, nd, src[i].id, depth + 1);
    }
}

static void draw_post(WMList *l, int index, Drawable d, char *text, int state, WMRect *r)
{
    (void)l; (void)text;
    draw_row_bg(d, state, r);
    if (index < 0 || index >= A.np)
        return;
    Post *p = &A.p[index];
    char date[32], who[110];
    time_t t = (time_t)p->time;
    fmt_time(date, sizeof date, "%b %d %H:%M", t);
    snprintf(who, sizeof who, "%s, %s", p->author, date);
    int ww = WMWidthOfString(A.small, who, strlen(who));
    int x = r->pos.x + 6 + (p->depth < 12 ? p->depth : 12) * 14, y = r->pos.y + (r->size.height - (int)WMFontHeight(A.font)) / 2;
    if (p->depth) {
        GC gc = WMColorGC(A.dark);
        XDrawLine(A.dpy, d, gc, x - 8, r->pos.y + 2, x - 8, r->pos.y + r->size.height / 2);
        XDrawLine(A.dpy, d, gc, x - 8, r->pos.y + r->size.height / 2, x - 3, r->pos.y + r->size.height / 2);
    }
    WMDrawString(A.scr, d, A.black, p->depth ? A.font : A.bold, x, y, p->subject, strlen(p->subject));
    XFillRectangle(A.dpy, d, WMColorGC((state & WLDSSelected) ? A.white : A.gray),
                   r->pos.x + r->size.width - ww - 14, r->pos.y, ww + 14, r->size.height);
    WMDrawString(A.scr, d, A.dim, A.small, r->pos.x + r->size.width - ww - 8, y + 1, who, strlen(who));
}

static void news_select(WMWidget *w, void *d)
{
    (void)w; (void)d;
    int row = WMGetListSelectedItemRow(A.posts);
    if (row < 0 || row >= A.np || !A.conn)
        return;
    begin(T_NEWS_GET);
    msg_u32(&rq, F_NEWS_ID, A.p[row].id);
    submit(K_NEWSGET, NULL, NULL, 0);
}

static void compose_close(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (A.nwin) {
        WMRemoveNotificationObserver(&A.nsubject);
        WMDestroyWidget(A.nwin);
        A.nwin = NULL;
    }
}

static void compose_post(WMWidget *w, void *d)
{
    (void)w; (void)d;
    char *subject = field(A.nsubject);
    char *body = WMGetTextStream(A.nbody);
    if (!*subject) {
        WMRunAlertPanel(A.scr, A.nwin, "News", "Give the post a subject.", "OK", NULL, NULL);
    } else if (need_conn()) {
        begin(T_NEWS_POST);
        if (A.nparent)
            msg_u32(&rq, F_PARENT_ID, A.nparent);
        msg_str(&rq, F_SUBJECT, subject);
        msg_str(&rq, F_BODY, body ? body : "");
        submit(K_NONE, NULL, NULL, 0);
        compose_close(NULL, NULL);
    }
    wfree(subject);
    if (body)
        wfree(body);
}

static void focus_body(void *data)
{
    (void)data;
    if (A.nwin)
        WMSetFocusToWidget(A.nbody);
}

/* Return or Tab in the subject line moves on to the body. */
static void subject_done(void *self, WMNotification *n)
{
    (void)self;
    long how = (long)WMGetNotificationClientData(n);
    if (how == WMReturnTextMovement || how == WMTabTextMovement)
        WMAddTimerHandler(1, focus_body, NULL);
}

static void compose(uint32_t parent, const char *subject)
{
    if (!need_conn())
        return;
    if (!(A.perms & P_NEWS_POST)) {
        WMRunAlertPanel(A.scr, A.win, "News", "You are not allowed to post on this server.", "OK", NULL, NULL);
        return;
    }
    compose_close(NULL, NULL);
    A.nparent = parent;
    A.nwin = WMCreateWindowWithStyle(A.scr, "compose", WMTitledWindowMask | WMClosableWindowMask | WMMiniaturizableWindowMask);
    WMSetWindowTitle(A.nwin, parent ? "Reply" : "New Post");
    WMResizeWidget(A.nwin, 440, 330);
    WMSetWindowCloseAction(A.nwin, compose_close, NULL);
    WMLabel *l = WMCreateLabel(A.nwin);
    WMSetLabelText(l, "Subject:");
    WMMoveWidget(l, 10, 12);
    WMResizeWidget(l, 60, 20);
    A.nsubject = WMCreateTextField(A.nwin);
    WMMoveWidget(A.nsubject, 72, 10);
    WMResizeWidget(A.nsubject, 358, 24);
    WMSetTextFieldText(A.nsubject, subject);
    WMAddNotificationObserver(subject_done, &A.nsubject, WMTextDidEndEditingNotification, A.nsubject);
    A.nbody = WMCreateText(A.nwin);
    WMSetTextHasVerticalScroller(A.nbody, True);
    WMSetTextRelief(A.nbody, WRSunken);
    WMSetTextEditable(A.nbody, True);
    WMSetTextDefaultFont(A.nbody, A.font);
    WMSetTextDefaultColor(A.nbody, A.black);
    WMMoveWidget(A.nbody, 10, 42);
    WMResizeWidget(A.nbody, 420, 240);
    WMButton *b = WMCreateCommandButton(A.nwin);
    WMSetButtonText(b, "Post");
    WMMoveWidget(b, 350, 294);
    WMResizeWidget(b, 80, 26);
    WMSetButtonAction(b, compose_post, NULL);
    b = WMCreateCommandButton(A.nwin);
    WMSetButtonText(b, "Cancel");
    WMMoveWidget(b, 262, 294);
    WMResizeWidget(b, 80, 26);
    WMSetButtonAction(b, compose_close, NULL);
    WMRealizeWidget(A.nwin);
    WMMapSubwidgets(A.nwin);
    WMMapWidget(A.nwin);
    if (A.wmapp)
        WMAppAddWindow(A.wmapp, WMWidgetXID(A.nwin));
    WMSetFocusToWidget(*subject ? (WMWidget *)A.nbody : (WMWidget *)A.nsubject);
}

static void news_new(WMWidget *w, void *d)
{
    (void)w; (void)d;
    compose(0, "");
}

static void news_reply(WMWidget *w, void *d)
{
    (void)w; (void)d;
    int row = WMGetListSelectedItemRow(A.posts);
    if (row < 0 || row >= A.np)
        return;
    char s[220];
    if (!strncmp(A.p[row].subject, "Re: ", 4))
        copy_str(s, sizeof s, A.p[row].subject);
    else
        snprintf(s, sizeof s, "Re: %s", A.p[row].subject);
    s[119] = 0;
    compose(A.p[row].id, s);
}

static void news_delete(WMWidget *w, void *d)
{
    (void)w; (void)d;
    int row = WMGetListSelectedItemRow(A.posts);
    if (row < 0 || row >= A.np || !need_conn())
        return;
    if (WMRunAlertPanel(A.scr, A.win, "Delete post", "Delete this post and every reply to it?", "Cancel", "Delete", NULL) != WAPRAlternate)
        return;
    begin(T_NEWS_DELETE);
    msg_u32(&rq, F_NEWS_ID, A.p[row].id);
    submit(K_NONE, NULL, NULL, 0);
}

/* ------------------------------------------------------------ transfers */

static void fill_xfers(void)
{
    int sel = WMGetListSelectedItemRow(A.xlist);
    WMClearList(A.xlist);
    for (int i = 0; i < A.nx; i++)
        WMAddListItem(A.xlist, A.x[i]->name);
    if (sel >= 0 && sel < A.nx)
        WMSelectListItem(A.xlist, sel);
}

static void draw_xfer(WMList *l, int index, Drawable d, char *text, int state, WMRect *r)
{
    (void)l; (void)text;
    draw_row_bg(d, state, r);
    if (index < 0 || index >= A.nx)
        return;
    Xfer *x = A.x[index];
    int X = r->pos.x, Y = r->pos.y, W = r->size.width;
    uint64_t done = x->done;
    int pct = x->state == XF_WAIT ? 0 : x->size ? (int)(done * 100 / x->size) : 100;
    char line[400], a[32], b[32], sp[32];
    human(done, a, sizeof a);
    human(x->size, b, sizeof b);
    human((uint64_t)x->speed, sp, sizeof sp);
    snprintf(line, sizeof line, "%s  %s", x->upload ? "Upload:" : "Download:", x->name);
    WMDrawString(A.scr, d, A.black, A.bold, X + 8, Y + 4, line, strlen(line));

    int bx = X + 8, by = Y + 23, bw = W - 16, bh = 10;
    GC gc = WMColorGC(A.black);
    XSetForeground(A.dpy, gc, px(150, 150, 150));
    XFillRectangle(A.dpy, d, gc, bx, by, bw, bh);
    unsigned long col = x->state == XF_FAIL ? px(200, 60, 60) : x->state == XF_CANCEL ? px(120, 120, 120)
                      : x->state == XF_DONE ? px(60, 160, 90) : px(70, 110, 190);
    XSetForeground(A.dpy, gc, col);
    XFillRectangle(A.dpy, d, gc, bx, by, (int)((long)bw * pct / 100), bh);
    XSetForeground(A.dpy, gc, px(60, 60, 60));
    XDrawRectangle(A.dpy, d, gc, bx, by, bw, bh);
    XSetForeground(A.dpy, gc, WMColorPixel(A.black));

    WMColor *c = A.dim;
    if (x->state == XF_WAIT)
        snprintf(line, sizeof line, "Waiting   %s", b);
    else if (x->state == XF_RUN)
        snprintf(line, sizeof line, "%d%%   %s of %s   %s/s", pct, a, b, sp);
    else if (x->state == XF_DONE)
        snprintf(line, sizeof line, "Finished   %s", b);
    else if (x->state == XF_CANCEL)
        snprintf(line, sizeof line, "Cancelled at %d%%", pct);
    else {
        snprintf(line, sizeof line, "Failed: %s", x->err);
        c = A.red;
    }
    WMDrawString(A.scr, d, c, A.small, X + 8, Y + 37, line, strlen(line));
}

static void xfer_cancel(WMWidget *w, void *d)
{
    (void)w; (void)d;
    int row = WMGetListSelectedItemRow(A.xlist);
    if (row < 0 || row >= A.nx)
        return;
    if (A.x[row]->state == XF_RUN)
        A.x[row]->cancel = 1;
    else if (A.x[row]->state == XF_WAIT) {
        A.x[row]->state = XF_CANCEL;
        queue_changed();
    }
}

static void xfer_clear(WMWidget *w, void *d)
{
    (void)w; (void)d;
    int n = 0;
    xfers_ended();
    for (int i = 0; i < A.nx; i++) {
        if (A.x[i]->state == XF_RUN || A.x[i]->state == XF_WAIT)
            A.x[n++] = A.x[i];
        else
            free(A.x[i]);
    }
    A.nx = n;
    fill_xfers();
    update_status();
}

static void xfer_event(int fd, int mask, void *data)
{
    (void)mask; (void)data;
    char buf[32];
    if (read(fd, buf, sizeof buf) < 0) { /* nothing to drain */ }
    /* an upload that just finished belongs in the folder we are looking at */
    static int seen_done;
    int done = 0;
    for (int i = 0; i < A.nx; i++)
        done += A.x[i]->state == XF_DONE && A.x[i]->upload && !A.x[i]->sealed && !strcmp(A.x[i]->remote_dir, A.cwd);
    if (done != seen_done && A.conn)
        reload_files(A.cwd);
    seen_done = done;
    xfers_ended();
    music_arrivals();
    pump_queue();
    WMRedisplayWidget(A.xlist);
    update_status();
}

/* ------------------------------------------------------------ window helpers */

static void show_window(WMWindow *w)
{
    if (WMGetApplicationIconPixmap(A.scr))
        WMSetWindowMiniwindowPixmap(w, WMGetApplicationIconPixmap(A.scr));
    WMRealizeWidget(w);
    WMMapSubwidgets(w);
    WMMapWidget(w);
    if (A.wmapp)
        WMAppAddWindow(A.wmapp, WMWidgetXID(w));
}

static WMLabel *label(WMWidget *parent, const char *text, int x, int y, int w, WMFont *font)
{
    WMLabel *l = WMCreateLabel(parent);
    WMSetLabelText(l, text);
    if (font)
        WMSetLabelFont(l, font);
    WMMoveWidget(l, x, y);
    WMResizeWidget(l, w, 18);
    return l;
}

/* ------------------------------------------------------------ chat rooms */

static Room *find_room(uint32_t id)
{
    for (Room *r = A.rooms; r; r = r->next)
        if (r->id == id)
            return r;
    return NULL;
}

static void room_fill(Room *r)
{
    WMClearList(r->list);
    for (int i = 0; i < r->nm; i++) {
        User *u = find_user(r->m[i]);
        WMAddListItem(r->list, u ? u->nick : "?");
    }
}

static void draw_member(WMList *l, int index, Drawable d, char *text, int state, WMRect *rc)
{
    (void)text;
    Room *r = WMGetHangedData(l);
    User *u = r && index >= 0 && index < r->nm ? find_user(r->m[index]) : NULL;
    paint_user(u, d, state, rc);
    if (u && u->id == r->owner) {               /* who runs the room */
        int w = WMWidthOfString(A.small, "runs it", 7);
        if (!(u->spoke && now_s() - u->spoke < 0.6) && WMWidthOfString(A.bold, u->nick, strlen(u->nick)) + w + 32 < (int)rc->size.width)
            WMDrawString(A.scr, d, A.dim, A.small, rc->pos.x + (int)rc->size.width - w - 3,
                         rc->pos.y + (rc->size.height - (int)WMFontHeight(A.small)) / 2, "runs it", 7);
    }
}

static void room_layout(void *self, WMNotification *n)
{
    (void)n;
    Room *r = self;
    int w = WMWidgetWidth(r->win), h = WMWidgetHeight(r->win);
    place(r->text, 8, 8, w - 24 - 130, h - 48);
    place(r->list, w - 138, 8, 130, h - 80);
    place(r->bdraw, w - 138, h - 66, 60, 26);
    place(r->bmanage, w - 74, h - 66, 66, 26);
    place(r->in, 8, h - 32, w - 16 - 152, 24);
    place(r->bmusic, w - 152, h - 33, 78, 26);
    place(r->talk, w - 66, h - 31, 60, 22);
}

static void room_destroy(Room *r)
{
    Room **pp = &A.rooms;
    while (*pp && *pp != r)
        pp = &(*pp)->next;
    if (*pp)
        *pp = r->next;
    WMRemoveNotificationObserver(r);
    view_drop(r->text);
    WMDestroyWidget(r->win);
    if (A.talk_room == r->id) {
        mic_close();
        A.talk_room = 0;
        ptt_update();
    }
    music_room_gone(r->id);
    board_left(r->id);
    seen_save();
    free(r->m);
    free(r);
    soundboard_rooms(soundboard_room());
    manage_fill();                              /* closes itself when its room is gone */
    msgs_fill();
}

/* Closing a room's window leaves the room. */
static void room_close(WMWidget *w, void *data)
{
    (void)w;
    Room *r = data;
    if (A.conn) {
        begin(T_ROOM_LEAVE);
        msg_u32(&rq, F_ROOM_ID, r->id);
        submit(K_NONE, NULL, NULL, 0);
    }
    room_destroy(r);
}

static void room_send(void *self, WMNotification *n)
{
    Room *r = self;
    if ((long)WMGetNotificationClientData(n) != WMReturnTextMovement)
        return;
    char *s = field(r->in);
    if (!strncmp(s, "/sound ", 7) && s[7]) {
        send_sound(s + 7, r->id);
        WMSetTextFieldText(r->in, "");
    } else if (!strcmp(s, "/pic") || !strncmp(s, "/pic ", 5)) {
        char path[4096];
        typed_path(s + 4, path, sizeof path);
        WMSetTextFieldText(r->in, "");
        if (*path)
            picture_send(path, r->id, 0, NULL);
        else
            picture_pick(r->win, r->id, 0, NULL);
    } else if (notify_command(s, r->id, r->text) || msg_command(s, r->id, r->text, r->win)) {
        WMSetTextFieldText(r->in, "");
    } else if (poll_command(s, r->id, r->win)) {
        WMSetTextFieldText(r->in, "");
    } else if (!strncmp(s, "/play ", 6) || !strcmp(s, "/skip") || !strcmp(s, "/stop")) {
        music_command(r, s);            /* the Music window, from the keyboard */
        WMSetTextFieldText(r->in, "");
    } else if (!strncmp(s, "/topic", 6) && (s[6] == ' ' || !s[6]) && need_conn()) {
        begin(T_ROOM_TOPIC);
        msg_u32(&rq, F_ROOM_ID, r->id);
        msg_str(&rq, F_TEXT, s[6] ? s + 7 : "");
        submit(K_NONE, NULL, NULL, 0);
        WMSetTextFieldText(r->in, "");
    } else if (*s && need_conn()) {
        int emote = !strncmp(s, "/me ", 4);
        begin(T_CHAT_SEND);
        msg_u32(&rq, F_ROOM_ID, r->id);
        msg_str(&rq, F_TEXT, emote ? s + 4 : s);
        if (emote)
            msg_u8(&rq, F_EMOTE, 1);
        submit(K_NONE, NULL, NULL, 0);
        WMSetTextFieldText(r->in, "");
    }
    wfree(s);
    WMSetFocusToWidget(r->in);
}

static void room_title(Room *r)
{
    char title[520];
    int n = snprintf(title, sizeof title, "Room - %s", r->name);
    if (r->topic[0])
        n += snprintf(title + n, sizeof title - (size_t)n, ": %s", r->topic);
    if (r->music[0])
        n += snprintf(title + n, sizeof title - (size_t)n, "   [playing: %s]", r->music);
    if (n < (int)sizeof title && now_s() < r->typing_until)
        snprintf(title + n, sizeof title - (size_t)n, "   (%.40s is typing...)", r->typing_nick);
    WMSetWindowTitle(r->win, title);
}

/* The Talk switch: the microphone is live in one room at a time. */
static void room_talk(WMWidget *w, void *data)
{
    Room *r = data;
    int on = WMGetButtonSelected((WMButton *)w);
    if (A.talk_room && A.talk_room != r->id)
        for (Room *o = A.rooms; o; o = o->next)
            if (o->id == A.talk_room)
                WMSetButtonSelected(o->talk, False);
    call_end();                         /* the microphone goes to one place at a time */
    mic_close();
    A.talk_room = 0;
    if (on && need_conn()) {
        if (mic_open()) {
            WMSetButtonSelected(r->talk, False);
            WMRunAlertPanel(A.scr, r->win, "Voice", voice_error(), "OK", NULL, NULL);
        } else
            A.talk_room = r->id;
    } else if (on)
        WMSetButtonSelected(r->talk, False);
    ptt_update();
}

/* The voice engine has frames ready: pass them on to the room. */
static void voice_ready(int fd, int mask, void *data)
{
    (void)mask; (void)data;
    static Buf vb;
    char drain[64];
    uint8_t frame[1300];
    int n, kind = AUDIO_VOICE;
    if (read(fd, drain, sizeof drain) < 0) { /* nothing to drain */ }
    while ((n = voice_next_frame(frame, sizeof frame, &kind)) > 0) {
        uint32_t room = kind == AUDIO_MUSIC ? A.music_room : A.talk_room;
        uint32_t person = kind == AUDIO_VOICE ? A.call_uid : 0;
        if (!A.conn || (!room && !person))
            continue;
        if (kind == AUDIO_VOICE && !uvoice_send(person != 0, person ? person : room, frame, n))
            goto sent;                          /* over UDP; the connection below is for when that does not work */
        msg_begin(&vb, kind == AUDIO_MUSIC ? T_MUSIC : T_VOICE, 0);
        if (person)
            msg_u32(&vb, F_USER_ID, person);
        else
            msg_u32(&vb, F_ROOM_ID, room);
        msg_put(&vb, F_AUDIO, frame, (size_t)n);
        msg_end(&vb);
        if (conn_send(A.conn, &vb)) {
            A.dead = 1;
            snprintf(A.dead_why, sizeof A.dead_why, "The connection to the server was lost.");
            break;
        }
    sent:;
        User *me = kind == AUDIO_VOICE ? find_user(A.myid) : NULL;
        if (me) {
            int started = now_s() - me->spoke > 0.6;
            me->spoke = A.last_voice = now_s();
            if (started) {
                WMRedisplayWidget(A.users);
                for (Room *r = A.rooms; r; r = r->next)
                    WMRedisplayWidget(r->list);
            }
        }
    }
    /* a track came to its end (or could not be played): on to the next */
    int done = music_take_finished();
    if (done == 2)
        alert("\"%s\" could not be played. It may not be an audio file ffmpeg understands.", A.music_title);
    if (done)
        music_next();
    if (done == 2)
        flush_alerts();
}

static Room *room_open(uint32_t id, const char *name)
{
    char title[100];
    Room *r = calloc(1, sizeof *r);
    r->id = id;
    copy_str(r->name, sizeof r->name, name);
    r->win = WMCreateWindowWithStyle(A.scr, "room",
                                     WMTitledWindowMask | WMClosableWindowMask | WMMiniaturizableWindowMask | WMResizableWindowMask);
    snprintf(title, sizeof title, "Room - %s", name);
    WMSetWindowTitle(r->win, title);
    WMSetWindowMiniwindowTitle(r->win, name);
    if (WMGetApplicationIconPixmap(A.scr))
        WMSetWindowMiniwindowPixmap(r->win, WMGetApplicationIconPixmap(A.scr));
    WMSetWindowMinSize(r->win, 360, 200);
    WMResizeWidget(r->win, 520, 320);
    WMSetWindowCloseAction(r->win, room_close, r);
    r->text = WMCreateText(r->win);
    WMSetTextHasVerticalScroller(r->text, True);
    WMSetTextEditable(r->text, False);
    WMSetTextRelief(r->text, WRSunken);
    chat_style(r->text);
    r->list = WMCreateList(r->win);
    WMSetListUserDrawProc(r->list, draw_member);
    WMSetListUserDrawItemHeight(r->list, 20);
    WMHangData(r->list, r);
    r->in = WMCreateTextField(r->win);
    WMAddNotificationObserver(room_send, r, WMTextDidEndEditingNotification, r->in);
    WMAddNotificationObserver(typing_room, r, WMTextDidChangeNotification, r->in);
    drop_here(r->text);
    drop_here(r->in);
    r->talk = WMCreateSwitchButton(r->win);
    WMSetButtonText(r->talk, "Talk");
    WMSetButtonAction(r->talk, room_talk, r);
    WMSetButtonEnabled(r->talk, voice_available());
    r->bmusic = WMCreateCommandButton(r->win);
    WMSetButtonText(r->bmusic, "Music...");
    WMSetButtonAction(r->bmusic, show_music, r);
    r->bdraw = WMCreateCommandButton(r->win);
    WMSetButtonText(r->bdraw, "Draw...");
    WMSetButtonAction(r->bdraw, show_board_btn, r);
    r->bmanage = WMCreateCommandButton(r->win);
    WMSetButtonText(r->bmanage, "Manage");
    WMSetButtonAction(r->bmanage, show_manage, r);
    WMSetButtonEnabled(r->bmanage, False);
    WMSetViewNotifySizeChanges(WMWidgetView(r->win), True);
    WMAddNotificationObserver(room_layout, r, WMViewSizeDidChangeNotification, WMWidgetView(r->win));
    room_layout(r, NULL);
    show_window(r->win);
    WMSetFocusToWidget(r->in);
    r->next = A.rooms;
    A.rooms = r;
    soundboard_rooms(soundboard_room());
    return r;
}

static void room_join(uint32_t id, const char *password)
{
    Room *r = find_room(id);
    if (r) {
        XMapRaised(A.dpy, WMWidgetXID(r->win));
        return;
    }
    begin(T_ROOM_JOIN);
    msg_u32(&rq, F_ROOM_ID, id);
    if (password && *password)
        msg_str(&rq, F_PASSWORD, password);
    submit(K_ROOMJOIN, password, NULL, 0);
}

static void got_room_join(const Msg *m, const char *password)
{
    uint32_t id = 0;
    char *name = msg_dup_str(m, F_NAME), *topic = msg_dup_str(m, F_TEXT);
    text_clean(name, 0);
    text_clean(topic, 0);
    size_t pos = 0, l;
    uint16_t fid;
    const uint8_t *d;
    if (msg_get_u32(m, F_ROOM_ID, &id)) {
        Room *r = find_room(id);
        if (!r)
            r = room_open(id, name);
        char *playing = msg_dup_str(m, F_SUBJECT);
        text_clean(playing, 0);
        copy_str(r->topic, sizeof r->topic, topic);
        copy_str(r->password, sizeof r->password, password ? password : "");
        copy_str(r->music, sizeof r->music, playing);
        r->dj = 0;
        msg_get_u32(m, F_PARENT_ID, &r->dj);
        free(playing);
        room_title(r);
        uint32_t drawn = 0;
        if (msg_get_u32(m, F_COUNT, &drawn))
            text_note(r->text, "There is something on the whiteboard. Press Draw... to see it.");
        r->nm = 0;
        while (msg_next(m, &pos, &fid, &d, &l))
            if (fid == F_USER_ID && l == 4) {
                r->m = realloc(r->m, sizeof(uint32_t) * (r->nm + 1));
                r->m[r->nm++] = rd32(d);
            }
        room_fill(r);
        begin(T_CHAT_HISTORY);              /* what was said before we came in */
        msg_u32(&rq, F_ROOM_ID, id);
        submit(K_HISTORY, NULL, NULL, 0);
        poll_ask(id);
    }
    free(name);
    free(topic);
}

/* Earlier lines of the main chat or of a room, shown when we arrive. */
static void got_history(const Msg *m)
{
    uint32_t rid = 0;
    size_t pos = 0, l;
    uint16_t id;
    const uint8_t *d;
    int lines = 0, have = 0, marked = 0;
    Item it = { 0 };
    msg_get_u32(m, F_ROOM_ID, &rid);
    uint64_t before = seen_last(rid);           /* the last thing said while we were here */
    Room *r = rid ? find_room(rid) : NULL;
    WMText *t = rid ? (r ? r->text : NULL) : A.chat;
    if (!t)
        return;
    text_batch = 1;
    for (;;) {                                  /* a LINE, then what is known about it */
        int more = msg_next(m, &pos, &id, &d, &l);
        if ((!more || id == F_LINE) && have) {
            if (!lines++ && !rid)
                text_note(t, "Earlier:");
            if (!is_ignored(it.nick)) {         /* earlier chat is filtered like live chat */
                if (before && it.id > before && !it.mine && !marked++)
                    text_item(t, IT_NEW, "");
                chat_msg(t, &it);
            }
            seen_note(rid, it.id);
            item_free(&it);
            memset(&it, 0, sizeof it);
            have = 0;
        }
        if (!more)
            break;
        if (id == F_LINE && l >= 11 && 11 + (size_t)rd16(d + 9) <= l && rd16(d + 9) < 100) {
            size_t nl = rd16(d + 9);
            it.when = rd64(d);
            it.emote = d[8] == 1;
            it.nick = strndup((const char *)d + 11, nl);
            it.text = strndup((const char *)d + 11 + nl, l - 11 - nl);
            text_clean(it.nick, 0);
            text_clean(it.text, 0);
            have = 1;
        } else if (!have)
            continue;
        else if (id == F_MSG_ID && l == 8)
            it.id = rd64(d);
        else if (id == F_REPLY_TO && l == 8)
            it.reply_to = rd64(d);
        else if (id == F_FLAGS && l == 4) {
            it.mine = (rd32(d) & LF_MINE) != 0;
            it.edited = (rd32(d) & LF_EDITED) != 0;
        } else if (id == F_QUOTE) {
            free(it.quote);
            it.quote = strndup((const char *)d, l);
            text_clean(it.quote, 0);
        }
    }
    if (r) {
        char note[200];
        snprintf(note, sizeof note, "You joined %s. Close this window to leave.%s", r->name,
                 voice_available() ? " Tick Talk to speak." : "");
        text_note(t, note);
    } else if (lines)
        text_note(t, "Now:");
    text_batch = 0;
    if (r || lines)
        text_end(t);
}

static void rooms_refresh(void)
{
    if (!A.conn)
        return;
    begin(T_ROOM_LIST);
    submit(K_ROOMS, NULL, NULL, 0);
}

static void got_rooms(const Msg *m)
{
    size_t pos = 0, l;
    uint16_t id;
    const uint8_t *d;
    A.nrl = 0;
    while (msg_next(m, &pos, &id, &d, &l))
        if (id == F_ROOM && l > 8) {
            A.rl = realloc(A.rl, sizeof(RoomInfo) * (A.nrl + 1));
            RoomInfo *r = &A.rl[A.nrl++];
            memset(r, 0, sizeof *r);
            r->id = rd32(d);
            r->count = rd32(d + 4) & ~FLAG_TOP;
            r->locked = (rd32(d + 4) & FLAG_TOP) != 0;
            memcpy(r->name, d + 8, l - 8 < sizeof r->name - 1 ? l - 8 : sizeof r->name - 1);
            text_clean(r->name, 0);
        }
    if (!A.rwin)
        return;
    int sel = WMGetListSelectedItemRow(A.rlist);
    WMClearList(A.rlist);
    for (int i = 0; i < A.nrl; i++) {
        char line[120];
        snprintf(line, sizeof line, "%s   (%u)%s", A.rl[i].name, A.rl[i].count, A.rl[i].locked ? "   private" : "");
        WMAddListItem(A.rlist, line);
    }
    if (sel >= 0 && sel < A.nrl)
        WMSelectListItem(A.rlist, sel);
}

static void rooms_join(WMWidget *w, void *d)
{
    (void)w; (void)d;
    int row = WMGetListSelectedItemRow(A.rlist);
    if (row < 0 || row >= A.nrl || !need_conn())
        return;
    if (A.rl[row].locked && !find_room(A.rl[row].id)) {
        char *pw = WMRunInputPanel(A.scr, A.rwin, A.rl[row].name, "This room is private. Its password:", "", "Join", "Cancel");
        if (pw && *pw)
            room_join(A.rl[row].id, pw);
        if (pw)
            wfree(pw);
    } else
        room_join(A.rl[row].id, NULL);
}

static void rooms_new(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (!need_conn())
        return;
    if (!(A.perms & P_ROOMS)) {
        WMRunAlertPanel(A.scr, A.rwin ? A.rwin : A.win, "Rooms", "You are not allowed to create rooms on this server.", "OK", NULL, NULL);
        return;
    }
    char *name = WMRunInputPanel(A.scr, A.rwin ? A.rwin : A.win, "New Room", "Name for the room:", "", "Create", "Cancel");
    if (name && *name) {
        char *pw = WMRunInputPanel(A.scr, A.rwin ? A.rwin : A.win, name,
                                   "Password, to make it private (leave empty for an open room):", "", "Create", "Cancel");
        if (pw) {
            begin(T_ROOM_CREATE);
            msg_str(&rq, F_NAME, name);
            if (*pw)
                msg_str(&rq, F_PASSWORD, pw);
            submit(K_ROOMCREATE, pw, NULL, 0);
            wfree(pw);
        }
    }
    if (name)
        wfree(name);
}

static void rooms_close(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (A.rwin) {
        WMDestroyWidget(A.rwin);
        A.rwin = NULL;
    }
}

static void show_rooms(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (!need_conn())
        return;
    if (A.rwin) {
        XMapRaised(A.dpy, WMWidgetXID(A.rwin));
        return;
    }
    A.rwin = WMCreateWindowWithStyle(A.scr, "rooms", WMTitledWindowMask | WMClosableWindowMask | WMMiniaturizableWindowMask);
    WMSetWindowTitle(A.rwin, "Rooms");
    WMResizeWidget(A.rwin, 300, 300);
    WMSetWindowCloseAction(A.rwin, rooms_close, NULL);
    label(A.rwin, "Everyone is in the main chat. Rooms are extra.", 12, 8, 280, A.small);
    A.rlist = WMCreateList(A.rwin);
    place(A.rlist, 12, 30, 276, 222);
    WMSetListDoubleAction(A.rlist, rooms_join, NULL);
    place(button(A.rwin, "Join", rooms_join), 12, 262, 80, 26);
    place(button(A.rwin, "New Room...", rooms_new), 178, 262, 110, 26);
    show_window(A.rwin);
    rooms_refresh();
}

/* ------------------------------------------------------------ tracker */

/* A server may take half a minute to answer, or never do it. So connecting,
 * and the first question and answer, happen in a thread, while the windows
 * go on working: above all, they can be closed. */
typedef struct {
    char host[256], err[300];
    int port, rc, done, left;           /* left: nobody waits for it any more, the thread cleans up */
    Conn *c;
    Buf b, store;
    Msg m;
} Job;
static pthread_mutex_t job_lock = PTHREAD_MUTEX_INITIALIZER;

static void job_free(Job *j)
{
    if (j->b.d)
        memset(j->b.d, 0, j->b.len);    /* there may be a password in it */
    buf_free(&j->b);
    buf_free(&j->store);
    free(j);
}

static void *job_run(void *arg)
{
    Job *j = arg;
    if (!j->c)
        j->rc = (j->c = conn_open(j->host, j->port, j->err, sizeof j->err)) ? 0 : -1;
    else
        j->rc = conn_send(j->c, &j->b) || conn_read_frame(j->c, &j->store, &j->m) ? -1 : 0;
    pthread_mutex_lock(&job_lock);
    j->done = 1;
    int left = j->left;
    pthread_mutex_unlock(&job_lock);
    if (left) {
        conn_close(j->c);
        job_free(j);
    }
    return NULL;
}

/* Wait for a job. 1: it is done, and still the caller's. 0: the user gave up
 * on it, and it (its connection too) is not the caller's any more. */
static int job_wait(Job *j)
{
    pthread_t t;
    pthread_attr_t at;
    int done = 0;
    A.busy = 1;
    A.cancel = 0;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&t, &at, job_run, j))
        job_run(j);                     /* no thread to be had: the old way, then */
    pthread_attr_destroy(&at);
    for (;;) {
        while (!A.cancel && XPending(A.dpy)) {
            XEvent ev;
            XNextEvent(A.dpy, &ev);
            handle_event(&ev);
        }
        pthread_mutex_lock(&job_lock);
        done = j->done;
        if (A.cancel && !done)
            j->left = 1;
        pthread_mutex_unlock(&job_lock);
        if (done || A.cancel)
            break;
        struct pollfd p = { ConnectionNumber(A.dpy), POLLIN, 0 };
        XFlush(A.dpy);
        poll(&p, 1, 20);
    }
    if (done && A.cancel) {
        conn_close(j->c);
        job_free(j);
        done = 0;
    }
    A.busy = 0;
    return done;
}

/* conn_open() without standing still. NULL with an empty err: given up. */
static Conn *patient_open(const char *host, int port, char *err, size_t n)
{
    Job *j = calloc(1, sizeof *j);
    copy_str(j->host, sizeof j->host, host);
    j->port = port;
    err[0] = 0;
    if (!job_wait(j))
        return NULL;
    Conn *c = j->c;
    copy_str(err, n, j->err);
    job_free(j);
    return c;
}

/* Send one message and read the answer. 0 when that worked, -1 when not, 1
 * when the user gave up: then the connection is gone already. */
static int patient_ask(Conn *c, Buf *b, Buf *store, Msg *m)
{
    Job *j = calloc(1, sizeof *j);
    j->c = c;
    j->b = *b;
    memset(b, 0, sizeof *b);
    if (!job_wait(j))
        return 1;
    int rc = j->rc;
    *store = j->store;
    *m = j->m;
    memset(&j->store, 0, sizeof j->store);
    job_free(j);
    return rc;
}

/* Connect, and make sure the user trusts who answered. */
static Conn *open_trusted(const char *host, int port, WMWindow *owner)
{
    char err[300];
    for (int attempt = 0; attempt < 2; attempt++) {
        Conn *c = patient_open(host, port, err, sizeof err);
        if (!c && !*err)
            return NULL;
        if (!c) {
            WMRunAlertPanel(A.scr, owner, "Could not connect", err, "OK", NULL, NULL);
            return NULL;
        }
        int trust = check_fingerprint(host, port, conn_fingerprint(c));
        if (trust == 1)
            return c;
        conn_close(c);          /* 2: just trusted, the other end has stopped waiting; go again */
        if (trust == 0)
            return NULL;
    }
    return NULL;
}

static void tracker_fetch(WMWidget *w, void *d);
static void tracker_timer(void *data)
{
    (void)data;
    if (A.twin)
        tracker_fetch(NULL, NULL);
}

static void tracker_fetch(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (A.busy)
        return;
    char *addr = field(A.taddr), host[256];
    int port = K_TRACKER_PORT;
    copy_str(host, sizeof host, addr);
    char *colon = strrchr(host, ':');
    if (colon && strchr(host, ':') == colon) {
        *colon = 0;
        port = atoi(colon + 1);
    }
    if (!*host) {
        WMRunAlertPanel(A.scr, A.twin, "Find Servers", "Enter a tracker's address first.", "OK", NULL, NULL);
        wfree(addr);
        return;
    }
    ud_fresh();
    WMSetUDStringForKey(A.ud, addr, "Tracker");
    WMSynchronizeUserDefaults(A.ud);
    wfree(addr);

    Conn *c = open_trusted(host, port, A.twin);
    if (!c)
        return;
    Buf b = { 0 }, store = { 0 };
    Msg m;
    msg_begin(&b, T_TRK_LIST, 1);
    msg_end(&b);
    int rc = patient_ask(c, &b, &store, &m);
    if (rc == 1)
        return;
    A.nts = 0;
    WMClearList(A.tlist);
    if (rc || m.type != (T_TRK_LIST | T_OK)) {
        WMRunAlertPanel(A.scr, A.twin, "Find Servers", "That address did not answer as a tracker.", "OK", NULL, NULL);
    } else {
        size_t pos = 0, l;
        uint16_t id;
        const uint8_t *p;
        while (msg_next(&m, &pos, &id, &p, &l)) {
            if (id != F_SERVER || l < 10)
                continue;
            size_t hl = rd16(p + 6);
            if (8 + hl + 2 > l || hl == 0 || hl > 255)
                continue;
            size_t nl = rd16(p + 8 + hl);
            if (10 + hl + nl > l)
                continue;
            Listed e;
            memset(&e, 0, sizeof e);
            e.port = rd16(p);
            e.users = rd32(p + 2);
            memcpy(e.host, p + 8, hl);
            memcpy(e.name, p + 10 + hl, nl < sizeof e.name - 1 ? nl : sizeof e.name - 1);
            size_t dl = l - 10 - hl - nl;
            memcpy(e.desc, p + 10 + hl + nl, dl < sizeof e.desc - 1 ? dl : sizeof e.desc - 1);
            text_clean(e.name, 0);
            text_clean(e.desc, 0);
            if (strspn(e.host, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-:") != hl || !e.port)
                continue;               /* a host name from the network is only ever a host name */
            A.ts = realloc(A.ts, sizeof(Listed) * (A.nts + 1));
            A.ts[A.nts++] = e;
            WMAddListItem(A.tlist, e.name);
        }
        if (!A.nts)
            WMRunAlertPanel(A.scr, A.twin, "Find Servers", "No servers are listed on that tracker right now.", "OK", NULL, NULL);
    }
    buf_free(&store);
    conn_close(c);
}

static void tracker_return(void *self, WMNotification *n)
{
    (void)self;
    if ((long)WMGetNotificationClientData(n) == WMReturnTextMovement)
        WMAddTimerHandler(1, (WMCallback *)tracker_timer, NULL);
}

static void draw_listed(WMList *l, int index, Drawable d, char *text, int state, WMRect *r)
{
    (void)l; (void)text;
    draw_row_bg(d, state, r);
    if (index < 0 || index >= A.nts)
        return;
    Listed *e = &A.ts[index];
    char users[40], second[520], shown[520];
    snprintf(users, sizeof users, "%u online", e->users);
    int uw = WMWidthOfString(A.small, users, strlen(users));
    WMDrawString(A.scr, d, A.black, A.bold, r->pos.x + 8, r->pos.y + 3, e->name, strlen(e->name));
    WMDrawString(A.scr, d, A.dim, A.small, r->pos.x + r->size.width - uw - 8, r->pos.y + 5, users, strlen(users));
    if (e->port == K_DEFAULT_PORT)
        snprintf(second, sizeof second, "%s   %s", e->host, e->desc);
    else
        snprintf(second, sizeof second, "%s:%d   %s", e->host, e->port, e->desc);
    fit(A.small, second, shown, sizeof shown, r->size.width - 16);
    WMDrawString(A.scr, d, A.dim, A.small, r->pos.x + 8, r->pos.y + 19, shown, strlen(shown));
}

static void tracker_close(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (A.twin) {
        A.cancel = 1;
        WMRemoveNotificationObserver(&A.taddr);
        WMDestroyWidget(A.twin);
        A.twin = NULL;
    }
}

/* Put the chosen server into the connect window. */
static void tracker_choose(WMWidget *w, void *d)
{
    (void)w; (void)d;
    int row = WMGetListSelectedItemRow(A.tlist);
    if (row < 0 || row >= A.nts)
        return;
    char port[16];
    snprintf(port, sizeof port, "%d", A.ts[row].port);
    show_connect(NULL, NULL);
    WMSetTextFieldText(A.fname, A.ts[row].name);
    WMSetTextFieldText(A.fhost, A.ts[row].host);
    WMSetTextFieldText(A.fport, port);
    WMSetTextFieldText(A.flogin, "");
    WMSetTextFieldText(A.fpass, "");
    tracker_close(NULL, NULL);
    XMapRaised(A.dpy, WMWidgetXID(A.cwin));
}

static void show_tracker(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (A.twin) {
        XMapRaised(A.dpy, WMWidgetXID(A.twin));
        return;
    }
    char *saved = WMGetUDStringForKey(A.ud, "Tracker");
    A.twin = WMCreateWindowWithStyle(A.scr, "tracker", WMTitledWindowMask | WMClosableWindowMask | WMMiniaturizableWindowMask);
    WMSetWindowTitle(A.twin, "Find Servers");
    WMResizeWidget(A.twin, 440, 340);
    WMSetWindowCloseAction(A.twin, tracker_close, NULL);
    label(A.twin, "Tracker:", 12, 14, 56, NULL);
    A.taddr = WMCreateTextField(A.twin);
    place(A.taddr, 70, 10, 268, 24);
    WMSetTextFieldText(A.taddr, saved ? saved : "");
    WMAddNotificationObserver(tracker_return, &A.taddr, WMTextDidEndEditingNotification, A.taddr);
    place(button(A.twin, "Refresh", tracker_fetch), 346, 10, 82, 26);
    A.tlist = WMCreateList(A.twin);
    WMSetListUserDrawProc(A.tlist, draw_listed);
    WMSetListUserDrawItemHeight(A.tlist, 36);
    place(A.tlist, 12, 44, 416, 250);
    WMSetListDoubleAction(A.tlist, tracker_choose, NULL);
    place(button(A.twin, "Choose", tracker_choose), 342, 304, 86, 26);
    place(button(A.twin, "Cancel", tracker_close), 248, 304, 86, 26);
    show_window(A.twin);
    WMSetFocusToWidget(A.taddr);
    if (saved && *saved)
        tracker_fetch(NULL, NULL);
}

/* ------------------------------------------------------------ accounts (administrators) */

static const char *perm_names[13] = {
    "Chat", "Private messages", "Download", "Upload", "Create folders", "Delete files", "Read news",
    "Post news", "Delete news", "Kick users", "Announcements", "Create rooms", "Manage accounts"
};

static void accounts_reload(void)
{
    if (!A.conn || !A.awin)
        return;
    begin(T_ACCT_LIST);
    submit(K_ACCTS, NULL, NULL, 0);
}

static void got_accounts(const Msg *m)
{
    size_t pos = 0, l;
    uint16_t id;
    const uint8_t *d;
    A.nac = 0;
    while (msg_next(m, &pos, &id, &d, &l))
        if (id == F_ACCOUNT && l > 4 && l - 4 < sizeof A.ac[0].name) {
            A.ac = realloc(A.ac, sizeof(Acct) * (A.nac + 1));
            memset(&A.ac[A.nac], 0, sizeof(Acct));
            A.ac[A.nac].perms = rd32(d);
            memcpy(A.ac[A.nac].name, d + 4, l - 4);
            text_clean(A.ac[A.nac++].name, 0);
        }
    if (!A.awin)
        return;
    WMClearList(A.alist);
    for (int i = 0; i < A.nac; i++) {
        char line[80];
        snprintf(line, sizeof line, "%s%s", A.ac[i].name,
                 (A.ac[i].perms & FLAG_TOP) ? "  (waiting)" : (A.ac[i].perms & P_ACCOUNTS) ? "  (admin)" : "");
        WMAddListItem(A.alist, line);
    }
}

static void acct_show(uint32_t perms)
{
    for (int i = 0; i < 13; i++)
        WMSetButtonSelected(A.aperm[i], (perms >> i) & 1);
}

static void acct_select(WMWidget *w, void *d)
{
    (void)w; (void)d;
    int row = WMGetListSelectedItemRow(A.alist);
    if (row < 0 || row >= A.nac)
        return;
    WMSetTextFieldText(A.alogin, A.ac[row].name);
    WMSetTextFieldText(A.apass, "");
    acct_show(A.ac[row].perms);
}

static void acct_user(WMWidget *w, void *d) { (void)w; (void)d; acct_show(P_USER); }
static void acct_admin(WMWidget *w, void *d) { (void)w; (void)d; acct_show(P_ADMIN); }

static void acct_new(WMWidget *w, void *d)
{
    (void)w; (void)d;
    WMUnselectAllListItems(A.alist);
    WMSetTextFieldText(A.alogin, "");
    WMSetTextFieldText(A.apass, "");
    acct_show(P_USER);
    WMSetFocusToWidget(A.alogin);
}

static void acct_save(WMWidget *w, void *d)
{
    (void)w; (void)d;
    char *login = field(A.alogin), *pass = field(A.apass);
    uint32_t perms = 0;
    for (int i = 0; i < 13; i++)
        if (WMGetButtonSelected(A.aperm[i]))
            perms |= 1u << i;
    if (!*login)
        WMRunAlertPanel(A.scr, A.awin, "Accounts", "Enter a login name.", "OK", NULL, NULL);
    else if (need_conn()) {
        begin(T_ACCT_SET);
        msg_str(&rq, F_LOGIN, login);
        msg_u32(&rq, F_PERMS, perms);
        if (*pass)
            msg_str(&rq, F_PASSWORD, pass);
        submit(K_RELOAD_ACCTS, NULL, NULL, 0);
        WMSetTextFieldText(A.apass, "");
    }
    memset(pass, 0, strlen(pass));
    wfree(login);
    wfree(pass);
}

static void acct_delete(WMWidget *w, void *d)
{
    (void)w; (void)d;
    char *login = field(A.alogin), q[200];
    if (*login && need_conn()) {
        snprintf(q, sizeof q, "Delete the account \"%s\"?", login);
        if (WMRunAlertPanel(A.scr, A.awin, "Accounts", q, "Cancel", "Delete", NULL) == WAPRAlternate) {
            begin(T_ACCT_DELETE);
            msg_str(&rq, F_LOGIN, login);
            submit(K_RELOAD_ACCTS, NULL, NULL, 0);
            acct_new(NULL, NULL);
        }
    }
    wfree(login);
}

static void accounts_close(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (A.awin) {
        WMDestroyWidget(A.awin);
        A.awin = NULL;
    }
}

static void show_accounts(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (!need_conn())
        return;
    if (!(A.perms & P_ACCOUNTS)) {
        WMRunAlertPanel(A.scr, A.win, "Accounts", "Only administrators can manage accounts.", "OK", NULL, NULL);
        return;
    }
    if (A.awin) {
        XMapRaised(A.dpy, WMWidgetXID(A.awin));
        return;
    }
    A.awin = WMCreateWindowWithStyle(A.scr, "accounts", WMTitledWindowMask | WMClosableWindowMask | WMMiniaturizableWindowMask);
    WMSetWindowTitle(A.awin, "Accounts");
    WMResizeWidget(A.awin, 540, 372);
    WMSetWindowCloseAction(A.awin, accounts_close, NULL);
    label(A.awin, "Accounts", 12, 8, 150, A.bold);
    WMSetLabelTextColor(label(A.awin, "Select a waiting account and press Save to approve it.", 190, 8, 340, A.small), A.dim);
    A.alist = WMCreateList(A.awin);
    place(A.alist, 12, 28, 170, 296);
    WMSetListAction(A.alist, acct_select, NULL);

    WMSetLabelTextAlignment(label(A.awin, "Login:", 190, 32, 70, NULL), WARight);
    A.alogin = WMCreateTextField(A.awin);
    place(A.alogin, 266, 28, 262, 24);
    WMSetLabelTextAlignment(label(A.awin, "Password:", 190, 62, 70, NULL), WARight);
    A.apass = WMCreateTextField(A.awin);
    place(A.apass, 266, 58, 262, 24);
    WMSetTextFieldSecure(A.apass, True);
    WMSetLabelTextColor(label(A.awin, "Leave the password empty to keep the current one.", 266, 84, 262, A.small), A.dim);

    label(A.awin, "This account may:", 196, 108, 200, A.bold);
    for (int i = 0; i < 13; i++) {
        A.aperm[i] = WMCreateSwitchButton(A.awin);
        WMSetButtonText(A.aperm[i], perm_names[i]);
        place(A.aperm[i], i < 7 ? 196 : 366, 130 + (i < 7 ? i : i - 7) * 22, 164, 20);
    }
    place(button(A.awin, "Regular user", acct_user), 196, 296, 120, 26);
    place(button(A.awin, "Administrator", acct_admin), 324, 296, 120, 26);

    place(button(A.awin, "New", acct_new), 12, 334, 80, 26);
    place(button(A.awin, "Delete", acct_delete), 100, 334, 82, 26);
    place(button(A.awin, "Save", acct_save), 442, 334, 86, 26);
    acct_show(P_USER);
    show_window(A.awin);
    accounts_reload();
}

/* ------------------------------------------------------------ profile: nickname and icon */

static void profile_close(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (A.pwin) {
        WMDestroyWidget(A.pwin);
        A.pwin = NULL;
    }
}

/* The picture is kept, already scaled, in ~/GNUstep/Library/Kodiak. */
static void pic_path(char *out, size_t len, int make_dir)
{
    snprintf(out, len, "%s/Library/Kodiak", wusergnusteppath());
    if (make_dir) {
        char parent[1024];
        snprintf(parent, sizeof parent, "%s/Library", wusergnusteppath());
        mkdir(parent, 0755);
        mkdir(out, 0755);
    }
    snprintf(out + strlen(out), len - strlen(out), "/picture.rgba");
}

static void pic_load(void)
{
    char path[1100];
    pic_path(path, sizeof path, 0);
    FILE *f = fopen(path, "rb");
    A.has_pic = f && fread(A.pic, 1, AVATAR_BYTES, f) == AVATAR_BYTES;
    if (f)
        fclose(f);
}

static void pic_store(void)
{
    char path[1100];
    pic_path(path, sizeof path, 1);
    if (!A.has_pic) {
        unlink(path);
        return;
    }
    FILE *f = fopen(path, "wb");
    if (f) {
        fwrite(A.pic, 1, AVATAR_BYTES, f);
        fclose(f);
    }
}

static void profile_preview(void)
{
    WMPixmap *p = A.ed_has ? avatar_pixmap(A.ed_pic, AVATAR_SIZE) : NULL;
    WMSetLabelImage(A.ppreview, p);
    if (p)
        WMReleasePixmap(p);
    WMSetPopUpButtonEnabled(A.picon, !A.ed_has);     /* a picture takes the icon's place */
    WMRedisplayWidget(A.ppreview);
}

/* Any image Window Maker can read. It is cropped to a centred square and
 * scaled down to 32 by 32; only that small copy ever leaves this computer. */
static void profile_pick(WMWidget *w, void *d)
{
    (void)w; (void)d;
    char msg[300];
    WMOpenPanel *panel = WMGetOpenPanel(A.scr);
    WMSetFilePanelCanChooseDirectories(panel, False);
    WMSetFilePanelCanChooseFiles(panel, True);
    if (!WMRunModalFilePanelForDirectory(panel, A.pwin, getenv("HOME"), "Choose a picture", NULL))
        return;
    char *path = WMGetFilePanelFileName(panel);
    if (!path)
        return;
    if (load_picture(path, A.ed_pic, msg, sizeof msg)) {
        A.ed_has = 1;
        profile_preview();
    } else
        WMRunAlertPanel(A.scr, A.pwin, "Profile", msg, "OK", NULL, NULL);
    wfree(path);
}

static void profile_unpick(WMWidget *w, void *d)
{
    (void)w; (void)d;
    A.ed_has = 0;
    profile_preview();
}

static void profile_save(WMWidget *w, void *d)
{
    (void)w; (void)d;
    char *nick = field(A.pnick);
    int icon = WMGetPopUpButtonSelectedItem(A.picon);
    if (!*nick) {
        WMRunAlertPanel(A.scr, A.pwin, "Profile", "Enter a nickname.", "OK", NULL, NULL);
        wfree(nick);
        return;
    }
    int had_pic = A.has_pic;
    A.icon = icon >= 0 && icon < NICONS ? icon : 0;
    A.has_pic = A.ed_has;
    memcpy(A.pic, A.ed_pic, AVATAR_BYTES);
    pic_store();
    ud_fresh();
    WMSetUDStringForKey(A.ud, nick, "Nickname");
    WMSetUDIntegerForKey(A.ud, A.icon, "Icon");
    WMSynchronizeUserDefaults(A.ud);
    if (A.conn) {
        begin(T_SET_NICK);
        msg_str(&rq, F_NICK, nick);
        msg_u16(&rq, F_ICON, A.has_pic ? ICON_CUSTOM : (uint16_t)A.icon);
        submit(K_NONE, NULL, NULL, 0);
        if (A.has_pic || had_pic) {
            begin(T_SET_AVATAR);
            msg_put(&rq, F_AVATAR, A.pic, A.has_pic ? AVATAR_BYTES : 0);
            submit(K_NONE, NULL, NULL, 0);
        }
        copy_str(A.nick, sizeof A.nick, nick);
        update_status();
    }
    wfree(nick);
    profile_close(NULL, NULL);
}

static void show_profile(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (A.pwin) {
        XMapRaised(A.dpy, WMWidgetXID(A.pwin));
        return;
    }
    char *nick = WMGetUDStringForKey(A.ud, "Nickname");
    A.ed_has = A.has_pic;
    memcpy(A.ed_pic, A.pic, AVATAR_BYTES);
    A.pwin = WMCreateWindowWithStyle(A.scr, "profile", WMTitledWindowMask | WMClosableWindowMask);
    WMSetWindowTitle(A.pwin, "Profile");
    WMResizeWidget(A.pwin, 330, 186);
    WMSetWindowCloseAction(A.pwin, profile_close, NULL);
    WMSetLabelTextAlignment(label(A.pwin, "Nickname:", 8, 16, 76, NULL), WARight);
    A.pnick = WMCreateTextField(A.pwin);
    place(A.pnick, 90, 12, 228, 24);
    WMSetTextFieldText(A.pnick, A.conn ? A.nick : (nick ? nick : ""));
    WMSetLabelTextAlignment(label(A.pwin, "Icon:", 8, 48, 76, NULL), WARight);
    A.picon = WMCreatePopUpButton(A.pwin);
    place(A.picon, 90, 46, 150, 22);
    for (int i = 0; i < NICONS; i++)
        WMAddPopUpButtonItem(A.picon, icons[i].name);
    WMSetPopUpButtonSelectedItem(A.picon, A.icon);
    WMSetLabelTextAlignment(label(A.pwin, "Picture:", 8, 90, 76, NULL), WARight);
    A.ppreview = WMCreateLabel(A.pwin);
    place(A.ppreview, 90, 78, 40, 40);
    WMSetLabelRelief(A.ppreview, WRSunken);
    WMSetLabelImagePosition(A.ppreview, WIPImageOnly);
    place(button(A.pwin, "Choose...", profile_pick), 140, 84, 92, 26);
    place(button(A.pwin, "Remove", profile_unpick), 240, 84, 78, 26);
    WMSetLabelTextColor(label(A.pwin, "Your own picture is shown instead of the icon.", 90, 122, 232, A.small), A.dim);
    place(button(A.pwin, "Save", profile_save), 232, 148, 86, 26);
    place(button(A.pwin, "Cancel", profile_close), 138, 148, 86, 26);
    show_window(A.pwin);
    profile_preview();
    WMSetFocusToWidget(A.pnick);
}

/* ------------------------------------------------------------ speech (Zack, or any command that speaks its argument) */

static int in_path(const char *cmd)
{
    char try[1100];
    const char *path = getenv("PATH"), *p = path ? path : "/usr/local/bin:/usr/bin:/bin";
    if (strchr(cmd, '/'))
        return access(cmd, X_OK) == 0;
    while (*p) {
        size_t n = strcspn(p, ":");
        snprintf(try, sizeof try, "%.*s/%s", (int)n, p, cmd);
        if (access(try, X_OK) == 0)
            return 1;
        p += n + (p[n] == ':');
    }
    return 0;
}

/* Runs the speech command with the text as its last argument. The text is
 * reduced to plain words first: it comes from other people, and it must
 * not be read as an option or as markup by the program that speaks it. */
static int say(const char *text, int force)
{
    static double last;
    char clean[240], cmdline[300], *argv[16];
    char *on = WMGetUDStringForKey(A.ud, "Speak"), *cmd = WMGetUDStringForKey(A.ud, "SpeakCommand");
    int n = 0, argc = 0;
    if (!force && (!on || strcasecmp(on, "YES") || now_s() - last < 2.0))
        return 0;                               /* off, or still busy with the last one */
    for (const unsigned char *p = (const unsigned char *)text; *p && n < (int)sizeof clean - 1; p++) {
        int keep = (*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || strchr(".,!?'", *p);
        if (keep)
            clean[n++] = (char)*p;
        else if (n && clean[n - 1] != ' ')
            clean[n++] = ' ';
    }
    clean[n] = 0;
    copy_str(cmdline, sizeof cmdline, cmd && *cmd ? cmd : "zack");
    for (char *tok = strtok(cmdline, " "); tok && argc < 14; tok = strtok(NULL, " "))
        argv[argc++] = tok;
    if (!n || !argc || !in_path(argv[0]))
        return -1;
    argv[argc++] = clean;
    argv[argc] = NULL;
    last = now_s();
    pid_t pid = fork();
    if (pid == 0) {
        if (fork() == 0) {
            int nul = open("/dev/null", O_RDWR);
            if (nul >= 0) {
                dup2(nul, 0);
                dup2(nul, 1);
                dup2(nul, 2);
            }
            setsid();
            execvp(argv[0], argv);
            _exit(127);
        }
        _exit(0);
    }
    if (pid > 0)
        waitpid(pid, NULL, 0);
    return 0;
}

static void speak(const char *fmt, ...)
{
    char buf[300];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    say(buf, 0);
}

static void speech_close(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (A.swin) {
        WMDestroyWidget(A.swin);
        A.swin = NULL;
    }
}

static void speech_store(void)
{
    char *cmd = field(A.scmd);
    ud_fresh();
    WMSetUDStringForKey(A.ud, WMGetButtonSelected(A.son) ? "YES" : "NO", "Speak");
    WMSetUDStringForKey(A.ud, *cmd ? cmd : "zack", "SpeakCommand");
    WMSynchronizeUserDefaults(A.ud);
    wfree(cmd);
}

static void speech_test(WMWidget *w, void *d)
{
    (void)w; (void)d;
    speech_store();
    if (say("Kodiak here. You have a new message.", 1) < 0)
        WMRunAlertPanel(A.scr, A.swin, "Speech", "That command was not found. Install it, or give its full path.", "OK", NULL, NULL);
}

static void speech_save(WMWidget *w, void *d)
{
    (void)w; (void)d;
    speech_store();
    speech_close(NULL, NULL);
}

static void show_speech(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (A.swin) {
        XMapRaised(A.dpy, WMWidgetXID(A.swin));
        return;
    }
    char *on = WMGetUDStringForKey(A.ud, "Speak"), *cmd = WMGetUDStringForKey(A.ud, "SpeakCommand");
    A.swin = WMCreateWindowWithStyle(A.scr, "speech", WMTitledWindowMask | WMClosableWindowMask);
    WMSetWindowTitle(A.swin, "Speech");
    WMResizeWidget(A.swin, 380, 150);
    WMSetWindowCloseAction(A.swin, speech_close, NULL);
    A.son = WMCreateSwitchButton(A.swin);
    WMSetButtonText(A.son, "Read out private messages, mentions and arrivals");
    place(A.son, 12, 12, 356, 20);
    WMSetButtonSelected(A.son, on && !strcasecmp(on, "YES"));
    WMSetLabelTextAlignment(label(A.swin, "Command:", 8, 46, 70, NULL), WARight);
    A.scmd = WMCreateTextField(A.swin);
    place(A.scmd, 84, 42, 284, 24);
    WMSetTextFieldText(A.scmd, cmd && *cmd ? cmd : "zack");
    WMSetLabelTextColor(label(A.swin, "The words go at the end. Try: zack --voice robot", 84, 70, 290, A.small), A.dim);
    place(button(A.swin, "Test", speech_test), 12, 112, 80, 26);
    place(button(A.swin, "Save", speech_save), 282, 112, 86, 26);
    place(button(A.swin, "Cancel", speech_close), 188, 112, 86, 26);
    show_window(A.swin);
}

/* ------------------------------------------------------------ members, and messages left for people who are away */

static void mail_close(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (A.mwin) {
        WMDestroyWidget(A.mwin);
        A.mwin = NULL;
    }
}

static void mail_show(const char *from, const char *text, uint64_t when)
{
    char head[160], date[48];
    time_t t = (time_t)when;
    int fresh = !A.mwin;
    if (!A.mwin) {
        A.mwin = WMCreateWindowWithStyle(A.scr, "mail", WMTitledWindowMask | WMClosableWindowMask | WMMiniaturizableWindowMask);
        WMSetWindowTitle(A.mwin, "Messages Left for You");
        WMResizeWidget(A.mwin, 440, 300);
        WMSetWindowCloseAction(A.mwin, mail_close, NULL);
        A.mtext = WMCreateText(A.mwin);
        WMSetTextHasVerticalScroller(A.mtext, True);
        WMSetTextEditable(A.mtext, False);
        WMSetTextRelief(A.mtext, WRSunken);
        place(A.mtext, 8, 8, 424, 284);
        show_window(A.mwin);
    }
    fmt_time(date, sizeof date, "%A %B %d at %H:%M", t);
    snprintf(head, sizeof head, fresh ? "From %s, %s" : "\n \nFrom %s, %s", from, date);
    char *body = malloc(strlen(text) + 2);
    sprintf(body, "\n%s", text);
    WMFreezeText(A.mtext);
    text_add(A.mtext, A.bold, A.blue, head);
    text_add(A.mtext, A.font, A.black, body);
    text_end(A.mtext);
    free(body);
}

static void members_reload(void)
{
    if (!A.conn || !A.memwin)
        return;
    begin(T_MEMBER_LIST);
    submit(K_MEMBERS, NULL, NULL, 0);
}

static void got_members(const Msg *m)
{
    size_t pos = 0, l;
    uint16_t id;
    const uint8_t *d;
    A.nmem = 0;
    while (msg_next(m, &pos, &id, &d, &l))
        if (id == F_ACCOUNT && l > 4 && l - 4 < sizeof A.mem[0].name) {
            A.mem = realloc(A.mem, sizeof(Acct) * (A.nmem + 1));
            memset(&A.mem[A.nmem], 0, sizeof(Acct));
            A.mem[A.nmem].perms = rd32(d);              /* 1 = online right now */
            memcpy(A.mem[A.nmem].name, d + 4, l - 4);
            text_clean(A.mem[A.nmem++].name, 0);
        }
    if (!A.memwin)
        return;
    WMClearList(A.memlist);
    for (int i = 0; i < A.nmem; i++)
        WMAddListItem(A.memlist, A.mem[i].name);
}

static void draw_member_row(WMList *l, int index, Drawable d, char *text, int state, WMRect *r)
{
    (void)l;
    draw_row_bg(d, state, r);
    if (index < 0 || index >= A.nmem)
        return;
    int on = A.mem[index].perms & 1;
    if (on)
        XFillArc(A.dpy, d, WMColorGC(A.green), r->pos.x + 6, r->pos.y + (r->size.height - 9) / 2, 9, 9, 0, 360 * 64);
    else
        XDrawArc(A.dpy, d, WMColorGC(A.dark), r->pos.x + 6, r->pos.y + (r->size.height - 9) / 2, 8, 8, 0, 360 * 64);
    WMDrawString(A.scr, d, on ? A.black : A.dim, A.font, r->pos.x + 22,
                 r->pos.y + (r->size.height - (int)WMFontHeight(A.font)) / 2, text, strlen(text));
}

static void members_close(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (A.memwin) {
        WMDestroyWidget(A.memwin);
        A.memwin = NULL;
    }
}

static void members_refresh(WMWidget *w, void *d) { (void)w; (void)d; members_reload(); }

static void show_members(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (!need_conn())
        return;
    if (A.memwin) {
        XMapRaised(A.dpy, WMWidgetXID(A.memwin));
        members_reload();
        return;
    }
    A.memwin = WMCreateWindowWithStyle(A.scr, "members", WMTitledWindowMask | WMClosableWindowMask | WMMiniaturizableWindowMask);
    WMSetWindowTitle(A.memwin, "Members");
    WMResizeWidget(A.memwin, 280, 320);
    WMSetWindowCloseAction(A.memwin, members_close, NULL);
    label(A.memwin, "Green: online. The others get it when they come.", 12, 8, 260, A.small);
    A.memlist = WMCreateList(A.memwin);
    WMSetListUserDrawProc(A.memlist, draw_member_row);
    WMSetListUserDrawItemHeight(A.memlist, 20);
    place(A.memlist, 12, 30, 256, 242);
    WMSetListDoubleAction(A.memlist, members_write, NULL);
    place(button(A.memwin, "Message...", members_write), 12, 282, 100, 26);
    place(button(A.memwin, "Refresh", members_refresh), 188, 282, 80, 26);
    show_window(A.memwin);
    members_reload();
}

/* ------------------------------------------------------------ your own account: register, change password */

static void passwd_close(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (A.pwwin) {
        WMDestroyWidget(A.pwwin);
        A.pwwin = NULL;
    }
}

static void passwd_save(WMWidget *w, void *d)
{
    (void)w; (void)d;
    char *old = field(A.pwold), *new1 = field(A.pwnew), *new2 = field(A.pwnew2);
    if (strcmp(new1, new2))
        WMRunAlertPanel(A.scr, A.pwwin, "Password", "The two new passwords are not the same.", "OK", NULL, NULL);
    else if (strlen(new1) < 8)
        WMRunAlertPanel(A.scr, A.pwwin, "Password", "Use at least 8 characters.", "OK", NULL, NULL);
    else if (need_conn()) {
        begin(T_PASSWD);
        msg_str(&rq, F_PASSWORD, old);
        msg_str(&rq, F_NEW_PASSWORD, new1);
        submit(K_SAY, "Your password has been changed.", NULL, 0);
        passwd_close(NULL, NULL);
    }
    memset(old, 0, strlen(old));
    memset(new1, 0, strlen(new1));
    memset(new2, 0, strlen(new2));
    wfree(old);
    wfree(new1);
    wfree(new2);
}

static void show_passwd(WMWidget *w, void *d)
{
    (void)w; (void)d;
    static const char *names[] = { "Current:", "New:", "New again:" };
    WMTextField **f[] = { &A.pwold, &A.pwnew, &A.pwnew2 };
    if (!need_conn())
        return;
    if (A.pwwin) {
        XMapRaised(A.dpy, WMWidgetXID(A.pwwin));
        return;
    }
    A.pwwin = WMCreateWindowWithStyle(A.scr, "password", WMTitledWindowMask | WMClosableWindowMask);
    WMSetWindowTitle(A.pwwin, "Change Password");
    WMResizeWidget(A.pwwin, 330, 150);
    WMSetWindowCloseAction(A.pwwin, passwd_close, NULL);
    for (int i = 0; i < 3; i++) {
        WMSetLabelTextAlignment(label(A.pwwin, names[i], 8, 16 + i * 30, 84, NULL), WARight);
        *f[i] = WMCreateTextField(A.pwwin);
        place(*f[i], 98, 12 + i * 30, 220, 24);
        WMSetTextFieldSecure(*f[i], True);
    }
    place(button(A.pwwin, "Change", passwd_save), 232, 112, 86, 26);
    place(button(A.pwwin, "Cancel", passwd_close), 138, 112, 86, 26);
    show_window(A.pwwin);
    WMSetFocusToWidget(A.pwold);
}

/* "Register" in the connect window: ask the server for a new account
 * with the login and password typed there. */
static void register_go(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (A.busy)
        return;
    char *host = field(A.fhost), *port = field(A.fport), *login = field(A.flogin), *pass = field(A.fpass);
    int p = atoi(port);
    if (p <= 0 || p > 65535)
        p = K_DEFAULT_PORT;
    if (!*host || !*login || strlen(pass) < 8) {
        WMRunAlertPanel(A.scr, A.cwin, "Register",
                        "Fill in the address, the login name you would like and a password of at least 8 characters, then press Register.",
                        "OK", NULL, NULL);
    } else {
        char *code = WMRunInputPanel(A.scr, A.cwin, "Register", "If someone gave you an invite code, type it here. Otherwise leave this empty.", "", "Register", "Cancel");
        Conn *c = code && A.cwin ? open_trusted(host, p, A.cwin) : NULL;
        if (c) {
            Buf b = { 0 }, store = { 0 };
            Msg m;
            char *mark = strstr(code, "invite=");           /* the whole link will do */
            msg_begin(&b, T_REGISTER, 1);
            msg_str(&b, F_LOGIN, login);
            msg_str(&b, F_PASSWORD, pass);
            if (*code)
                msg_str(&b, F_INVITE, mark ? mark + 7 : code);
            msg_end(&b);
            int rc = patient_ask(c, &b, &store, &m);
            if (rc == 1)
                c = NULL;
            else if (rc)
                WMRunAlertPanel(A.scr, A.cwin, "Register", "The server did not answer.", "OK", NULL, NULL);
            else {
                char *t = msg_dup_str(&m, F_TEXT);
                text_clean(t, 0);
                WMRunAlertPanel(A.scr, A.cwin, m.type == T_ERROR ? "Could not register" : "Registered",
                                *t ? t : "Done.", "OK", NULL, NULL);
                free(t);
            }
            buf_free(&store);
            conn_close(c);
        }
        if (code)
            wfree(code);
    }
    memset(pass, 0, strlen(pass));
    wfree(host); wfree(port); wfree(login); wfree(pass);
}

/* ------------------------------------------------------------ administrators: bans and the server log */

static void bans_reload(void)
{
    if (!A.conn || !A.bwin)
        return;
    begin(T_BAN_LIST);
    submit(K_BANS, NULL, NULL, 0);
}

static void got_bans(const Msg *m)
{
    size_t pos = 0, l;
    uint16_t id;
    const uint8_t *d;
    A.nbans = 0;
    while (msg_next(m, &pos, &id, &d, &l)) {
        if (id != F_BAN || l < 9)
            continue;
        A.bans = realloc(A.bans, sizeof A.bans[0] * (A.nbans + 1));
        A.bans[A.nbans].when = rd64(d);
        /* five lines: address, account, nickname, reason, who did it */
        char raw[500], *part[5] = { "", "", "", "", "" };
        size_t n = l - 8 < sizeof raw - 1 ? l - 8 : sizeof raw - 1;
        memcpy(raw, d + 8, n);
        raw[n] = 0;
        text_clean(raw, 1);
        int k = 0;
        for (char *tok = raw; tok && k < 5; k++) {
            char *nl = strchr(tok, '\n');
            if (nl)
                *nl = 0;
            part[k] = tok;
            tok = nl ? nl + 1 : NULL;
        }
        snprintf(A.bans[A.nbans].line, sizeof A.bans[0].line, "%s   %s%s%s   by %s%s%s", part[2], part[0],
                 *part[1] ? ", account " : "", part[1], part[4], *part[3] ? ": " : "", part[3]);
        A.nbans++;
    }
    if (!A.bwin)
        return;
    WMClearList(A.blist);
    for (int i = 0; i < A.nbans; i++)
        WMAddListItem(A.blist, A.bans[i].line);
}

static void bans_lift(WMWidget *w, void *d)
{
    (void)w; (void)d;
    int row = WMGetListSelectedItemRow(A.blist);
    if (row < 0 || row >= A.nbans || !need_conn())
        return;
    begin(T_UNBAN);
    msg_u64(&rq, F_TIME, A.bans[row].when);
    submit(K_NONE, NULL, NULL, 0);
    bans_reload();
}

static void bans_close(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (A.bwin) {
        WMDestroyWidget(A.bwin);
        A.bwin = NULL;
    }
}

static void show_bans(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (!need_conn())
        return;
    if (!(A.perms & P_KICK)) {
        WMRunAlertPanel(A.scr, A.win, "Bans", "Only administrators can see the ban list.", "OK", NULL, NULL);
        return;
    }
    if (A.bwin) {
        XMapRaised(A.dpy, WMWidgetXID(A.bwin));
        bans_reload();
        return;
    }
    A.bwin = WMCreateWindowWithStyle(A.scr, "bans", WMTitledWindowMask | WMClosableWindowMask | WMMiniaturizableWindowMask);
    WMSetWindowTitle(A.bwin, "Bans");
    WMResizeWidget(A.bwin, 520, 280);
    WMSetWindowCloseAction(A.bwin, bans_close, NULL);
    label(A.bwin, "To ban someone, select them in the user list and press Kick.", 12, 8, 480, A.small);
    A.blist = WMCreateList(A.bwin);
    place(A.blist, 12, 30, 496, 202);
    place(button(A.bwin, "Lift Ban", bans_lift), 12, 242, 100, 26);
    show_window(A.bwin);
    bans_reload();
}

static void log_reload(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (!A.conn || !A.lwin)
        return;
    begin(T_LOG_GET);
    submit(K_LOG, NULL, NULL, 0);
}

static void got_log(const Msg *m)
{
    size_t pos = 0, l;
    uint16_t id;
    const uint8_t *d;
    const uint8_t **line = NULL;
    size_t *len = NULL;
    int n = 0;
    if (!A.lwin)
        return;
    while (msg_next(m, &pos, &id, &d, &l)) {
        if (id != F_LINE || l < 11 || 11 + (size_t)rd16(d + 9) > l)
            continue;
        line = realloc(line, sizeof *line * (size_t)(n + 1));
        len = realloc(len, sizeof *len * (size_t)(n + 1));
        line[n] = d;
        len[n++] = l;
    }
    WMFreezeText(A.ltext);
    WMClearText(A.ltext);
    for (int i = n - 1; i >= 0; i--) {             /* newest at the top */
        size_t nl = rd16(line[i] + 9), tl = len[i] - 11 - nl;
        char when[40], *text = malloc(tl + 1);
        time_t t = (time_t)rd64(line[i]);
        fmt_time(when, sizeof when, i == n - 1 ? "%b %d %H:%M:%S  " : "\n%b %d %H:%M:%S  ", t);
        memcpy(text, line[i] + 11 + nl, tl);
        text[tl] = 0;
        text_clean(text, 0);
        text_add(A.ltext, A.small, A.dark, when);
        text_add(A.ltext, A.font, A.black, text);
        free(text);
    }
    WMThawText(A.ltext);
    free(line);
    free(len);
}

static void log_close(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (A.lwin) {
        WMDestroyWidget(A.lwin);
        A.lwin = NULL;
    }
}

static void show_log(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (!need_conn())
        return;
    if (!(A.perms & P_ACCOUNTS)) {
        WMRunAlertPanel(A.scr, A.win, "Server Log", "Only administrators can read the server log.", "OK", NULL, NULL);
        return;
    }
    if (!A.lwin) {
        A.lwin = WMCreateWindowWithStyle(A.scr, "log", WMTitledWindowMask | WMClosableWindowMask | WMMiniaturizableWindowMask);
        WMSetWindowTitle(A.lwin, "Server Log");
        WMResizeWidget(A.lwin, 560, 360);
        WMSetWindowCloseAction(A.lwin, log_close, NULL);
        A.ltext = WMCreateText(A.lwin);
        WMSetTextHasVerticalScroller(A.ltext, True);
        WMSetTextEditable(A.ltext, False);
        WMSetTextRelief(A.ltext, WRSunken);
        place(A.ltext, 8, 8, 544, 308);
        place(button(A.lwin, "Refresh", log_reload), 472, 324, 80, 26);
        show_window(A.lwin);
    } else
        XMapRaised(A.dpy, WMWidgetXID(A.lwin));
    log_reload(NULL, NULL);
}

/* ------------------------------------------------------------ the server's emoji and sounds */

static Emoji *find_emoji(const char *name, size_t n)
{
    for (int i = 0; i < A.nemo; i++)
        if (strlen(A.emo[i].name) == n && !strncmp(A.emo[i].name, name, n))
            return &A.emo[i];
    return NULL;
}

/* One of the server's sounds, if it has one by that name and sounds are on here. */
static void play_named(const char *name)
{
    char *on = WMGetUDStringForKey(A.ud, "Sounds");
    if (on && !strcasecmp(on, "NO"))
        return;
    for (int i = 0; i < A.nsnd; i++)
        if (!strcmp(A.snd[i].name, name) && A.snd[i].pcm)
            sound_play(A.snd[i].pcm, A.snd[i].n);
}

static void assets_fill(void)
{
    if (!A.ewin)
        return;
    WMClearList(A.elist);
    for (int i = 0; i < A.nemo; i++)
        WMAddListItem(A.elist, A.emo[i].name);
    WMClearList(A.slist);
    for (int i = 0; i < A.nsnd; i++)
        WMAddListItem(A.slist, A.snd[i].name);
}

/* Ask for the earlier main chat, once per connection, when the emoji it
 * may use have arrived (or straight away if the server has none). */
static void ask_history(void)
{
    soundboard_fill();
    if (A.hist_asked || !A.conn)
        return;
    for (int i = 0; i < A.nemo; i++)
        if (!A.emo[i].pix && !A.emo[i].failed)
            return;
    A.hist_asked = 1;
    begin(T_CHAT_HISTORY);
    msg_u32(&rq, F_ROOM_ID, 0);
    submit(K_HISTORY, NULL, NULL, 0);
}

static void asset_failed(int kind, const char *name)
{
    Emoji *e = kind == KIND_EMOJI ? find_emoji(name, strlen(name)) : NULL;
    if (e)
        e->failed = 1;
    A.asset_pending -= A.asset_pending > 0;
    ask_history();
}

/* Fetch what we have only heard the name of, a few at a time. */
static void assets_fetch(void)
{
    for (int i = 0; i < A.nemo && A.asset_pending < 4 && A.conn; i++)
        if (!A.emo[i].pix && !A.emo[i].asked) {
            begin(T_ASSET_GET);
            msg_u8(&rq, F_KIND, KIND_EMOJI);
            msg_str(&rq, F_NAME, A.emo[i].name);
            submit(K_ASSET, A.emo[i].name, NULL, KIND_EMOJI);
            A.emo[i].asked = 1;
            A.asset_pending++;
        }
    for (int i = 0; i < A.nsnd && A.asset_pending < 4 && A.conn; i++)
        if (!A.snd[i].pcm && !A.snd[i].asked) {
            begin(T_ASSET_GET);
            msg_u8(&rq, F_KIND, KIND_SOUND);
            msg_str(&rq, F_NAME, A.snd[i].name);
            submit(K_ASSET, A.snd[i].name, NULL, KIND_SOUND);
            A.snd[i].asked = 1;
            A.asset_pending++;
        }
    ask_history();
}

static int asset_name_ok(const char *n)
{
    size_t l = strlen(n);
    if (!l || l > 24)
        return 0;
    for (; *n; n++)
        if (!((*n >= 'a' && *n <= 'z') || (*n >= '0' && *n <= '9') || *n == '_'))
            return 0;
    return 1;
}

static void asset_forget(int kind, const char *name)
{
    if (kind == KIND_EMOJI) {
        for (int i = 0; i < A.nemo; i++)
            if (!strcmp(A.emo[i].name, name)) {
                if (A.emo[i].pix)
                    WMReleasePixmap(A.emo[i].pix);
                if (A.emo[i].icon)
                    WMReleasePixmap(A.emo[i].icon);
                memmove(&A.emo[i], &A.emo[i + 1], sizeof(Emoji) * (size_t)(A.nemo - i - 1));
                A.nemo--;
                return;
            }
    } else
        for (int i = 0; i < A.nsnd; i++)
            if (!strcmp(A.snd[i].name, name)) {
                free(A.snd[i].pcm);
                memmove(&A.snd[i], &A.snd[i + 1], sizeof(Snd) * (size_t)(A.nsnd - i - 1));
                A.nsnd--;
                return;
            }
}

/* The server has (or has a new version of) this one: note it for fetching. */
static void asset_known(int kind, const char *name)
{
    if (!asset_name_ok(name) || (kind == KIND_EMOJI ? A.nemo >= 400 : A.nsnd >= 100))
        return;
    asset_forget(kind, name);
    if (kind == KIND_EMOJI) {
        A.emo = realloc(A.emo, sizeof(Emoji) * (size_t)(A.nemo + 1));
        memset(&A.emo[A.nemo], 0, sizeof(Emoji));
        snprintf(A.emo[A.nemo++].name, sizeof A.emo[0].name, "%s", name);
    } else if (kind == KIND_SOUND) {
        A.snd = realloc(A.snd, sizeof(Snd) * (size_t)(A.nsnd + 1));
        memset(&A.snd[A.nsnd], 0, sizeof(Snd));
        snprintf(A.snd[A.nsnd++].name, sizeof A.snd[0].name, "%s", name);
    }
}

static void assets_clear(void)
{
    while (A.nemo)
        asset_forget(KIND_EMOJI, A.emo[0].name);
    while (A.nsnd)
        asset_forget(KIND_SOUND, A.snd[0].name);
    A.asset_pending = 0;
    assets_fill();
}

static void got_assets(const Msg *m)
{
    size_t pos = 0, l;
    uint16_t id;
    const uint8_t *d;
    assets_clear();
    while (msg_next(m, &pos, &id, &d, &l))
        if (id == F_ASSET && l > 9 && l - 9 <= 24) {
            char name[28];
            memcpy(name, d + 9, l - 9);
            name[l - 9] = 0;
            asset_known(d[0], name);
        }
    assets_fill();
    assets_fetch();
}

static void got_asset(const Msg *m, int kind, const char *name)
{
    size_t l = 0;
    const uint8_t *d = msg_get(m, F_DATA, &l);
    A.asset_pending -= A.asset_pending > 0;
    if (d && kind == KIND_EMOJI && l == AVATAR_BYTES) {
        Emoji *e = find_emoji(name, strlen(name));
        if (e && !e->pix) {
            /* The text view draws pictures without their mask, so the one
             * for chat is laid on the chat's background; the list has its own. */
            uint8_t flat[AVATAR_BYTES];
            for (int i = 0; i < AVATAR_SIZE * AVATAR_SIZE; i++) {
                int a = d[i * 4 + 3];
                for (int k = 0; k < 3; k++)
                    flat[i * 4 + k] = (uint8_t)((d[i * 4 + k] * a + A.bg_rgb[k] * (255 - a)) / 255);
                flat[i * 4 + 3] = 255;
            }
            e->pix = avatar_pixmap(flat, 16);
            e->icon = avatar_pixmap(d, 16);
        }
        if (e && !e->pix)
            e->failed = 1;
        if (A.ewin)
            WMRedisplayWidget(A.elist);
    } else if (d && kind == KIND_SOUND && l >= 2 && l <= SOUND_MAX_BYTES && l % 2 == 0) {
        for (int i = 0; i < A.nsnd; i++)
            if (!strcmp(A.snd[i].name, name) && !A.snd[i].pcm) {
                A.snd[i].n = l / 2;
                A.snd[i].pcm = malloc(l);
                for (size_t k = 0; k < l / 2; k++)      /* little-endian on the wire */
                    A.snd[i].pcm[k] = (int16_t)(d[k * 2] | d[k * 2 + 1] << 8);
            }
    }
    assets_fetch();
}

static void draw_emoji(WMList *l, int index, Drawable d, char *text, int state, WMRect *r)
{
    (void)l; (void)text;
    char label[32];
    draw_row_bg(d, state, r);
    if (index < 0 || index >= A.nemo)
        return;
    if (A.emo[index].icon)
        WMDrawPixmap(A.emo[index].icon, d, r->pos.x + 4, r->pos.y + (r->size.height - 16) / 2);
    snprintf(label, sizeof label, ":%s:", A.emo[index].name);
    WMDrawString(A.scr, d, A.black, A.font, r->pos.x + 28, r->pos.y + (r->size.height - (int)WMFontHeight(A.font)) / 2,
                 label, strlen(label));
}

/* Any picture Window Maker can read, cropped to a centred square and
 * scaled to 32 by 32 RGBA. Used for profile pictures and for emoji. */
static int load_picture(const char *path, uint8_t out[AVATAR_BYTES], char *msg, size_t msglen)
{
    struct stat sb;
    RImage *img = NULL;
    int ok = 0;
    if (stat(path, &sb) || !S_ISREG(sb.st_mode) || sb.st_size > 64 * 1024 * 1024)
        snprintf(msg, msglen, "That is not a picture file Kodiak can use.");
    else if (!(img = RLoadImage(WMScreenRContext(A.scr), path, 0)))
        snprintf(msg, msglen, "Could not read that picture: %s", RMessageForError(RErrorCode));
    else {
        /* Averaged down by hand: the library's smooth scaler throws the
         * transparency away. Colours are weighted by their opacity so that
         * see-through pixels do not darken the edges. */
        int side = img->width < img->height ? img->width : img->height;
        int ox = (img->width - side) / 2, oy = (img->height - side) / 2;
        int step = img->format == RRGBAFormat ? 4 : 3;
        for (int y = 0; y < AVATAR_SIZE; y++)
            for (int x = 0; x < AVATAR_SIZE; x++) {
                int x0 = x * side / AVATAR_SIZE, x1 = (x + 1) * side / AVATAR_SIZE;
                int y0 = y * side / AVATAR_SIZE, y1 = (y + 1) * side / AVATAR_SIZE;
                uint64_t sum[3] = { 0, 0, 0 }, alpha = 0, n = 0;
                if (x1 <= x0)
                    x1 = x0 + 1;
                if (y1 <= y0)
                    y1 = y0 + 1;
                for (int sy = y0; sy < y1; sy++)
                    for (int sx = x0; sx < x1; sx++) {
                        const unsigned char *px = img->data + ((size_t)(oy + sy) * (size_t)img->width + (size_t)(ox + sx)) * (size_t)step;
                        unsigned a = step == 4 ? px[3] : 255;
                        for (int k = 0; k < 3; k++)
                            sum[k] += (uint64_t)px[k] * a;
                        alpha += a;
                        n++;
                    }
                uint8_t *o = out + (y * AVATAR_SIZE + x) * 4;
                for (int k = 0; k < 3; k++)
                    o[k] = alpha ? (uint8_t)(sum[k] / alpha) : 0;
                o[3] = (uint8_t)(alpha / n);
            }
        ok = 1;
    }
    if (img)
        RReleaseImage(img);
    return ok;
}

/* A file name turned into a name the server accepts: "Cool Cat.png" -> "cool_cat". */
static void asset_name_from(const char *path, char *out, size_t len)
{
    const char *base = strrchr(path, '/');
    size_t n = 0;
    base = base ? base + 1 : path;
    for (; *base && *base != '.' && n + 1 < len && n < 24; base++) {
        char c = *base;
        if (c >= 'A' && c <= 'Z')
            c = (char)(c - 'A' + 'a');
        out[n++] = ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) ? c : '_';
    }
    out[n] = 0;
}

static char *pick_file(WMWindow *owner, const char *title)
{
    WMOpenPanel *panel = WMGetOpenPanel(A.scr);
    WMSetFilePanelCanChooseDirectories(panel, False);
    WMSetFilePanelCanChooseFiles(panel, True);
    if (!WMRunModalFilePanelForDirectory(panel, owner, getenv("HOME"), (char *)title, NULL))
        return NULL;
    return WMGetFilePanelFileName(panel);
}

static int can_manage_assets(WMWindow *owner)
{
    if (!need_conn())
        return 0;
    if (A.perms & P_ACCOUNTS)
        return 1;
    WMRunAlertPanel(A.scr, owner, "Emoji and Sounds", "Only administrators can change the server's emoji and sounds.", "OK", NULL, NULL);
    return 0;
}

static void asset_add(int kind)
{
    char msg[300], suggested[28], *path, *name;
    uint8_t px[AVATAR_BYTES];
    static int16_t pcm[SOUND_MAX_BYTES / 2];
    size_t samples = 0;
    if (!can_manage_assets(A.ewin) || !(path = pick_file(A.ewin, kind == KIND_EMOJI ? "Choose a picture for the emoji" : "Choose a short sound")))
        return;
    if (kind == KIND_EMOJI) {
        if (!load_picture(path, px, msg, sizeof msg)) {
            WMRunAlertPanel(A.scr, A.ewin, "Emoji", msg, "OK", NULL, NULL);
            wfree(path);
            return;
        }
    } else if (!(samples = audio_load(path, pcm, SOUND_MAX_BYTES / 2)) || samples < 160) {
        WMRunAlertPanel(A.scr, A.ewin, "Sound",
                        "That file could not be read as sound. WAV files always work; other formats need ffmpeg installed.",
                        "OK", NULL, NULL);
        wfree(path);
        return;
    }
    asset_name_from(path, suggested, sizeof suggested);
    wfree(path);
    name = WMRunInputPanel(A.scr, A.ewin, kind == KIND_EMOJI ? "New Emoji" : "New Sound",
                           "Name (lower-case letters, digits and _):", suggested, "Add", "Cancel");
    if (!name)
        return;
    if (!asset_name_ok(name))
        WMRunAlertPanel(A.scr, A.ewin, "Name", "Use lower-case letters, digits and underscore only, 24 at most.", "OK", NULL, NULL);
    else if (A.conn) {
        begin(T_ASSET_SET);
        msg_u8(&rq, F_KIND, (uint8_t)kind);
        msg_str(&rq, F_NAME, name);
        if (kind == KIND_EMOJI)
            msg_put(&rq, F_DATA, px, AVATAR_BYTES);
        else {
            uint8_t *le = malloc(samples * 2);
            for (size_t i = 0; i < samples; i++) {
                le[i * 2] = (uint8_t)(pcm[i] & 0xff);
                le[i * 2 + 1] = (uint8_t)((pcm[i] >> 8) & 0xff);
            }
            msg_put(&rq, F_DATA, le, samples * 2);
            free(le);
        }
        submit(K_NONE, NULL, NULL, 0);
    }
    wfree(name);
}

static void asset_remove(int kind)
{
    int row = WMGetListSelectedItemRow(kind == KIND_EMOJI ? A.elist : A.slist);
    const char *name;
    char q[120];
    if (row < 0 || row >= (kind == KIND_EMOJI ? A.nemo : A.nsnd) || !can_manage_assets(A.ewin))
        return;
    name = kind == KIND_EMOJI ? A.emo[row].name : A.snd[row].name;
    snprintf(q, sizeof q, "Remove \"%s\" from the server for everyone?", name);
    if (WMRunAlertPanel(A.scr, A.ewin, "Remove", q, "Cancel", "Remove", NULL) != WAPRAlternate || !A.conn)
        return;
    begin(T_ASSET_SET);
    msg_u8(&rq, F_KIND, (uint8_t)kind);
    msg_str(&rq, F_NAME, name);
    submit(K_NONE, NULL, NULL, 0);
}

static void emoji_add(WMWidget *w, void *d) { (void)w; (void)d; asset_add(KIND_EMOJI); }
static void emoji_remove(WMWidget *w, void *d) { (void)w; (void)d; asset_remove(KIND_EMOJI); }
static void sound_add(WMWidget *w, void *d) { (void)w; (void)d; asset_add(KIND_SOUND); }
static void sound_remove(WMWidget *w, void *d) { (void)w; (void)d; asset_remove(KIND_SOUND); }

/* Put :name: at the end of whatever is being typed in the main chat. */
static void emoji_insert(WMWidget *w, void *d)
{
    (void)w; (void)d;
    int row = WMGetListSelectedItemRow(A.elist);
    if (row < 0 || row >= A.nemo)
        return;
    char *have = field(A.input), next[2100];
    snprintf(next, sizeof next, "%s%s:%s: ", have, *have && have[strlen(have) - 1] != ' ' ? " " : "", A.emo[row].name);
    WMSetTextFieldText(A.input, next);
    wfree(have);
    WMSelectTabViewItemAtIndex(A.tabs, TAB_CHAT);
    XMapRaised(A.dpy, WMWidgetXID(A.win));
    WMSetFocusToWidget(A.input);
}

static void sound_preview(WMWidget *w, void *d)
{
    (void)w; (void)d;
    int row = WMGetListSelectedItemRow(A.slist);
    if (row < 0 || row >= A.nsnd)
        return;
    if (!voice_available())
        WMRunAlertPanel(A.scr, A.ewin, "Sound", voice_error(), "OK", NULL, NULL);
    else if (A.snd[row].pcm)
        sound_play(A.snd[row].pcm, A.snd[row].n);
}

/* "/sound name": everyone in the chat (or room) hears one of the server's sounds. */
static void send_sound(const char *name, uint32_t room)
{
    char text[80];
    if (!need_conn())
        return;
    snprintf(text, sizeof text, "plays %s", name);
    begin(T_CHAT_SEND);
    if (room)
        msg_u32(&rq, F_ROOM_ID, room);
    msg_str(&rq, F_TEXT, text);
    msg_u8(&rq, F_EMOTE, 1);
    msg_str(&rq, F_NAME, name);
    submit(K_NONE, NULL, NULL, 0);
}

static void sound_to_chat(WMWidget *w, void *d)
{
    (void)w; (void)d;
    int row = WMGetListSelectedItemRow(A.slist);
    if (row >= 0 && row < A.nsnd)
        send_sound(A.snd[row].name, 0);
}

static void sounds_toggle(WMWidget *w, void *d)
{
    (void)d;
    ud_fresh();
    WMSetUDStringForKey(A.ud, WMGetButtonSelected((WMButton *)w) ? "YES" : "NO", "Sounds");
    WMSynchronizeUserDefaults(A.ud);
}

static void assets_close(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (A.ewin) {
        WMDestroyWidget(A.ewin);
        A.ewin = NULL;
    }
}

static void show_assets(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (A.ewin) {
        XMapRaised(A.dpy, WMWidgetXID(A.ewin));
        return;
    }
    char *on = WMGetUDStringForKey(A.ud, "Sounds");
    A.ewin = WMCreateWindowWithStyle(A.scr, "assets", WMTitledWindowMask | WMClosableWindowMask | WMMiniaturizableWindowMask);
    WMSetWindowTitle(A.ewin, "Emoji and Sounds");
    WMResizeWidget(A.ewin, 470, 372);
    WMSetWindowCloseAction(A.ewin, assets_close, NULL);

    label(A.ewin, "Emoji", 12, 8, 100, A.bold);
    WMSetLabelTextColor(label(A.ewin, "Type :name: in chat", 70, 9, 150, A.small), A.dim);
    A.elist = WMCreateList(A.ewin);
    WMSetListUserDrawProc(A.elist, draw_emoji);
    WMSetListUserDrawItemHeight(A.elist, 22);
    place(A.elist, 12, 28, 216, 226);
    WMSetListDoubleAction(A.elist, emoji_insert, NULL);
    place(button(A.ewin, "Insert", emoji_insert), 12, 262, 68, 26);
    place(button(A.ewin, "Add...", emoji_add), 86, 262, 68, 26);
    place(button(A.ewin, "Remove", emoji_remove), 160, 262, 68, 26);

    label(A.ewin, "Sounds", 242, 8, 100, A.bold);
    WMSetLabelTextColor(label(A.ewin, "Type /sound name in chat", 300, 9, 160, A.small), A.dim);
    A.slist = WMCreateList(A.ewin);
    place(A.slist, 242, 28, 216, 196);
    WMSetListDoubleAction(A.slist, sound_preview, NULL);
    place(button(A.ewin, "Listen", sound_preview), 242, 232, 104, 26);
    place(button(A.ewin, "Play to Chat", sound_to_chat), 354, 232, 104, 26);
    place(button(A.ewin, "Add...", sound_add), 242, 262, 104, 26);
    place(button(A.ewin, "Remove", sound_remove), 354, 262, 104, 26);

    WMButton *sw = WMCreateSwitchButton(A.ewin);
    WMSetButtonText(sw, "Play sounds on this computer");
    place(sw, 12, 300, 300, 20);
    WMSetButtonSelected(sw, !(on && !strcasecmp(on, "NO")));
    WMSetButtonAction(sw, sounds_toggle, NULL);
    WMSetLabelTextColor(label(A.ewin, "Sounds named message, mention, join, leave, news or announce play by themselves.", 12, 326, 450, A.small), A.dim);
    WMSetLabelTextColor(label(A.ewin, "Adding and removing is for administrators.", 12, 344, 450, A.small), A.dim);
    show_window(A.ewin);
    assets_fill();
}

/* ------------------------------------------------------------ music in a room */

static void music_fill(void)
{
    char now[200], where[140];
    if (!A.muswin)
        return;
    Room *r = find_room(A.music_room);
    WMClearList(A.muslist);
    for (int i = 0; i < A.nmq; i++)
        WMAddListItem(A.muslist, A.mq[i].title);
    snprintf(where, sizeof where, r ? "Playing into the room: %s" : "Open a room and press Music... there.", r ? r->name : "");
    WMSetLabelText(A.musroom, where);
    if (A.music_title[0])
        snprintf(now, sizeof now, "Now: %s", A.music_title);
    else if (r && r->music[0] && r->dj != A.myid) {
        User *u = find_user(r->dj);
        snprintf(now, sizeof now, "%.40s is playing: %s", u ? u->nick : "Someone", r->music);
    } else
        snprintf(now, sizeof now, "Nothing is playing.");
    WMSetLabelText(A.musnow, now);
}

static void music_tell(const char *title)
{
    if (!A.conn || !A.music_room)
        return;
    begin(T_MUSIC_INFO);
    msg_u32(&rq, F_ROOM_ID, A.music_room);
    msg_str(&rq, F_TEXT, title);
    submit(K_NONE, NULL, NULL, 0);
}

/* Start the next track in the queue, or fall silent. The room is told
 * first; the music starts when the server agrees (it refuses if someone
 * else is already playing there). */
static void music_next(void)
{
    music_stop();
    A.music_title[0] = 0;
    if (!A.nmq || !A.conn || !find_room(A.music_room)) {
        music_tell("");
        music_fill();
        return;
    }
    Track t = A.mq[0];
    memmove(&A.mq[0], &A.mq[1], sizeof(Track) * (size_t)(--A.nmq));
    begin(T_MUSIC_INFO);
    msg_u32(&rq, F_ROOM_ID, A.music_room);
    msg_str(&rq, F_TEXT, t.title);
    submit(K_MUSICGO, t.path, t.title, 0);
    music_fill();
}

static void music_go(const char *path, const char *title)
{
    if (music_start(path)) {
        alert("%s", voice_error());
        music_tell("");
        A.nmq = 0;
    } else
        copy_str(A.music_title, sizeof A.music_title, title);
    music_fill();
}

static void music_halt(void)
{
    int was = music_running() || A.music_title[0];
    music_stop();
    A.nmq = A.nmwait = 0;
    A.music_title[0] = 0;
    if (was)
        music_tell("");
    music_fill();
}

static void music_enqueue(const char *path)
{
    const char *base = strrchr(path, '/');
    Track t;
    memset(&t, 0, sizeof t);
    if (strlen(path) >= sizeof t.path || A.nmq >= 500)
        return;
    copy_str(t.path, sizeof t.path, path);
    snprintf(t.title, sizeof t.title, "%.120s", base ? base + 1 : path);
    char *dot = strrchr(t.title, '.');
    if (dot && dot != t.title)
        *dot = 0;                               /* "Song.ogg" is announced as "Song" */
    text_clean(t.title, 0);
    A.mq = realloc(A.mq, sizeof(Track) * (size_t)(A.nmq + 1));
    A.mq[A.nmq++] = t;
    if (!music_running() && !A.music_title[0])
        music_next();
    else
        music_fill();
}

static int music_ready(void)
{
    if (!need_conn())
        return 0;
    if (!voice_available()) {
        WMRunAlertPanel(A.scr, A.muswin, "Music", voice_error(), "OK", NULL, NULL);
        return 0;
    }
    if (!find_room(A.music_room)) {
        WMRunAlertPanel(A.scr, A.muswin, "Music", "Music plays into a room. Open a room and press Music... there.", "OK", NULL, NULL);
        return 0;
    }
    return 1;
}

static void music_add(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (!music_ready())
        return;
    char *path = pick_file(A.muswin, "Choose music to play");
    if (path) {
        music_enqueue(path);
        wfree(path);
    }
}

/* Play the file selected in the Files tab: it is downloaded to a cache
 * folder first, then queued. */
static void music_add_server(WMWidget *w, void *d)
{
    (void)w; (void)d;
    char dir[1100], local[2048];
    struct stat sb;
    int row = WMGetListSelectedItemRow(A.files);
    if (!music_ready())
        return;
    if (row < 0 || row >= A.nf || A.f[row].dir) {
        WMRunAlertPanel(A.scr, A.muswin, "Music", "Select a music file in the Files tab first, then press this.", "OK", NULL, NULL);
        return;
    }
    if (!(A.perms & P_DOWNLOAD)) {
        WMRunAlertPanel(A.scr, A.muswin, "Music", "You are not allowed to download from this server.", "OK", NULL, NULL);
        return;
    }
    snprintf(dir, sizeof dir, "%s/.cache", getenv("HOME") ? getenv("HOME") : "/tmp");
    mkdir(dir, 0700);
    snprintf(dir + strlen(dir), sizeof dir - strlen(dir), "/kodiak-music");
    mkdir(dir, 0700);
    snprintf(local, sizeof local, "%s/%s", dir, A.f[row].name);
    if (!stat(local, &sb) && (uint64_t)sb.st_size == A.f[row].size) {
        music_enqueue(local);                   /* fetched before */
        return;
    }
    unlink(local);
    A.mwait = realloc(A.mwait, sizeof *A.mwait * (size_t)(A.nmwait + 1));
    snprintf(A.mwait[A.nmwait++], sizeof *A.mwait, "%s", local);
    queue_xfer(0, A.f[row].path, local, A.f[row].name, A.f[row].size);
    queue_changed();
    chat_note("Fetching %s to play it.", A.f[row].name);
}

/* A download finished: was it music we were waiting for? */
static void music_arrivals(void)
{
    for (int i = 0; i < A.nmwait; i++)
        for (int k = 0; k < A.nx; k++) {
            Xfer *x = A.x[k];
            if (x->upload || strcmp(x->local, A.mwait[i]) || x->state == XF_RUN || x->state == XF_WAIT)
                continue;
            if (x->state == XF_DONE)
                music_enqueue(A.mwait[i]);
            memmove(&A.mwait[i], &A.mwait[i + 1], sizeof *A.mwait * (size_t)(A.nmwait - i - 1));
            A.nmwait--;
            i--;
            break;
        }
}

static void music_skip(WMWidget *w, void *d) { (void)w; (void)d; if (music_running() || A.nmq) music_next(); }
static void music_stop_all(WMWidget *w, void *d) { (void)w; (void)d; music_halt(); }

static void music_mute(WMWidget *w, void *d)
{
    (void)d;
    int muted = WMGetButtonSelected((WMButton *)w);
    music_set_muted(muted);
    ud_fresh();
    WMSetUDStringForKey(A.ud, muted ? "YES" : "NO", "MuteMusic");
    WMSynchronizeUserDefaults(A.ud);
}

static void music_close(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (A.muswin) {
        WMDestroyWidget(A.muswin);
        A.muswin = NULL;                        /* closing the window does not stop the music */
    }
}

/* "Music..." in a room window: that room becomes the one music plays into. */
static void show_music(WMWidget *w, void *d)
{
    (void)w;
    Room *r = d;
    if (r && r->id != A.music_room) {
        if (music_running() || A.music_title[0] || A.nmq)
            music_halt();                       /* one room at a time */
        A.music_room = r->id;
    }
    if (A.muswin) {
        XMapRaised(A.dpy, WMWidgetXID(A.muswin));
        music_fill();
        return;
    }
    char *muted = WMGetUDStringForKey(A.ud, "MuteMusic");
    A.muswin = WMCreateWindowWithStyle(A.scr, "music", WMTitledWindowMask | WMClosableWindowMask | WMMiniaturizableWindowMask);
    WMSetWindowTitle(A.muswin, "Music");
    WMResizeWidget(A.muswin, 400, 336);
    WMSetWindowCloseAction(A.muswin, music_close, NULL);
    A.musroom = label(A.muswin, "", 12, 8, 376, A.bold);
    A.musnow = label(A.muswin, "", 12, 28, 376, NULL);
    WMSetLabelTextColor(label(A.muswin, "Up next:", 12, 52, 200, A.small), A.dim);
    A.muslist = WMCreateList(A.muswin);
    place(A.muslist, 12, 70, 376, 160);
    place(button(A.muswin, "Add Files...", music_add), 12, 238, 110, 26);
    place(button(A.muswin, "Add from Files Tab", music_add_server), 128, 238, 144, 26);
    place(button(A.muswin, "Skip", music_skip), 278, 238, 52, 26);
    place(button(A.muswin, "Stop", music_stop_all), 336, 238, 52, 26);
    A.musmute = WMCreateSwitchButton(A.muswin);
    WMSetButtonText(A.musmute, "Mute music on this computer");
    place(A.musmute, 12, 274, 300, 20);
    WMSetButtonSelected(A.musmute, muted && !strcasecmp(muted, "YES"));
    WMSetButtonAction(A.musmute, music_mute, NULL);
    WMSetLabelTextColor(label(A.muswin, "Everyone in the room hears what you play. One person plays at a time.", 12, 300, 380, A.small), A.dim);
    WMSetLabelTextColor(label(A.muswin, "Playing needs ffmpeg installed; listening does not.", 12, 316, 380, A.small), A.dim);
    show_window(A.muswin);
    music_fill();
}

/* "/play FILE", "/skip" and "/stop" typed in a room. */
static void music_command(Room *r, const char *s)
{
    if (!need_conn())
        return;
    if (!voice_available()) {
        text_note(r->text, voice_error());
        return;
    }
    if (r->id != A.music_room) {
        if (music_running() || A.music_title[0] || A.nmq)
            music_halt();                       /* one room at a time */
        A.music_room = r->id;
    }
    if (!strcmp(s, "/skip")) {
        if (music_running() || A.nmq)
            music_next();
    } else if (!strcmp(s, "/stop"))
        music_halt();
    else {
        char path[4096];
        const char *f = s + 6, *home = getenv("HOME");
        struct stat sb;
        while (*f == ' ')
            f++;
        if (f[0] == '~' && f[1] == '/' && home)
            snprintf(path, sizeof path, "%s%s", home, f + 1);
        else
            copy_str(path, sizeof path, f);
        if (stat(path, &sb) || !S_ISREG(sb.st_mode))
            text_note(r->text, "That file was not found. Give the whole path, as in /play ~/Music/song.ogg");
        else
            music_enqueue(path);
    }
    music_fill();
}

/* The room music was playing into has gone (closed, or we disconnected). */
static void music_room_gone(uint32_t id)
{
    if (id && id == A.music_room) {
        music_stop();
        A.nmq = A.nmwait = 0;
        A.music_title[0] = 0;
        A.music_room = 0;
        music_fill();
    }
}

#include "comfort.inc"
#include "social.inc"
#include "extra.inc"
#include "play.inc"
#include "later.inc"

/* ------------------------------------------------------------ replies and events */

static void parse_user(const uint8_t *d, size_t l, User *u)
{
    memset(u, 0, sizeof *u);
    if (l < 10)
        return;
    u->id = rd32(d);
    u->icon = rd16(d + 4);
    u->perms = rd32(d + 6);
    size_t n = l - 10 < sizeof u->nick - 1 ? l - 10 : sizeof u->nick - 1;
    memcpy(u->nick, d + 10, n);
    text_clean(u->nick, 0);
}

static void got_users(const Msg *m)
{
    size_t pos = 0, l;
    uint16_t id;
    const uint8_t *d;
    for (int i = 0; i < A.nu; i++)
        user_release(&A.u[i]);
    A.nu = 0;
    while (msg_next(m, &pos, &id, &d, &l))
        if (id == F_USER && l >= 10) {
            A.u = realloc(A.u, sizeof(User) * (A.nu + 1));
            parse_user(d, l, &A.u[A.nu++]);
        }
    pos = 0;
    while (msg_next(m, &pos, &id, &d, &l))      /* who is away, from servers that say */
        if (id == F_STATUS && l == 8) {
            User *u = find_user(rd32(d));
            if (u)
                u->flags = rd32(d + 4);
        }
    fill_users();
}

/* A name from the network is only used as a name: one path component,
 * not hidden, clean text. */
static int safe_name(const char *name, size_t len)
{
    char check[256];
    if (len == 0 || len > 255 || name[0] == '.' || memchr(name, '/', len) || memchr(name, 0, len))
        return 0;
    memcpy(check, name, len);
    check[len] = 0;
    text_clean(check, 0);
    return !memcmp(check, name, len);
}

/* A folder listing, or (with `query`) search results, whose names are
 * whole paths; every part of such a path gets the same check. */
static void got_files(const Msg *m, const char *path, const char *query)
{
    size_t pos = 0, l;
    uint16_t id;
    const uint8_t *d;
    char *note = msg_dup_str(m, F_TEXT);
    A.nf = 0;
    WMClearList(A.files);
    while (msg_next(m, &pos, &id, &d, &l)) {
        if (id != F_ENTRY || l < 18 || l - 17 >= sizeof A.f[0].path)
            continue;
        File f;
        const char *raw = (const char *)d + 17;
        size_t n = l - 17, start = 0;
        int ok = 1;
        memset(&f, 0, sizeof f);
        f.dir = d[0] == 1;
        f.size = rd64(d + 1);
        f.mtime = rd64(d + 9);
        for (size_t i = 0; i <= n && ok; i++)
            if (i == n || raw[i] == '/') {
                ok = (query || i == n) && safe_name(raw + start, i - start);
                if (i == n)
                    memcpy(f.name, raw + start, i - start);
                start = i + 1;
            }
        if (!ok)
            continue;
        if (query)
            memcpy(f.path, raw, n);
        else
            join_path(f.path, sizeof f.path, path, f.name);
        A.f = realloc(A.f, sizeof(File) * (A.nf + 1));
        A.f[A.nf++] = f;
        WMAddListItem(A.files, f.name);
    }
    copy_str(A.cwd, sizeof A.cwd, path);
    copy_str(A.search, sizeof A.search, query ? query : "");
    text_clean(note, 0);
    copy_str(A.note, sizeof A.note, query ? "" : note);
    free(note);
    show_path();
    WMSetButtonEnabled(A.bup, A.cwd[0] != 0 || A.search[0]);
    if (query && !A.nf)
        alert("Nothing on the server has \"%s\" in its name.", query);
}

static void got_news(const Msg *m)
{
    size_t pos = 0, l;
    uint16_t id;
    const uint8_t *d;
    Post *raw = NULL;
    int n = 0;
    while (msg_next(m, &pos, &id, &d, &l)) {
        if (id != F_POST || l < 18 || n >= 20000)
            continue;
        size_t al = rd16(d + 16);
        if (18 + al > l)
            continue;
        raw = realloc(raw, sizeof(Post) * (n + 1));
        Post *p = &raw[n++];
        memset(p, 0, sizeof *p);
        p->id = rd32(d);
        p->parent = rd32(d + 4);
        p->time = rd64(d + 8);
        memcpy(p->author, d + 18, al < sizeof p->author - 1 ? al : sizeof p->author - 1);
        size_t sl = l - 18 - al;
        memcpy(p->subject, d + 18 + al, sl < sizeof p->subject - 1 ? sl : sizeof p->subject - 1);
        text_clean(p->author, 0);
        text_clean(p->subject, 0);
    }
    /* a reply whose parent is missing is shown as a thread of its own */
    for (int i = 0; i < n; i++) {
        int found = raw[i].parent == 0;
        for (int j = 0; j < n && !found; j++)
            found = raw[j].id == raw[i].parent;
        if (!found)
            raw[i].parent = 0;
    }
    free(A.p);
    A.p = calloc((size_t)(n > 0 ? n : 1), sizeof(Post));
    A.np = 0;
    add_thread(raw, n, A.p, &A.np, 0, 0);
    free(raw);
    WMClearList(A.posts);
    int sel = -1;
    for (int i = 0; i < A.np; i++) {
        WMAddListItem(A.posts, A.p[i].subject);
        if (A.p[i].id == A.shown_post)
            sel = i;
    }
    if (sel >= 0)
        WMSelectListItem(A.posts, sel);
    else {
        A.shown_post = 0;
        WMClearText(A.body);
        WMThawText(A.body);
    }
}

static void got_post(const Msg *m)
{
    char *author = msg_dup_str(m, F_AUTHOR), *subject = msg_dup_str(m, F_SUBJECT), *body = msg_dup_str(m, F_BODY);
    text_clean(author, 0);
    text_clean(subject, 0);
    uint64_t when = 0;
    char head[200], date[64];
    msg_get_u64(m, F_TIME, &when);
    msg_get_u32(m, F_NEWS_ID, &A.shown_post);
    time_t t = (time_t)when;
    fmt_time(date, sizeof date, "%A, %B %d %Y at %H:%M", t);
    snprintf(head, sizeof head, "\nFrom %s on %s", author, date);
    char *lines = malloc(strlen(body) + 4);
    sprintf(lines, "\n \n%s", body);
    WMFreezeText(A.body);
    WMClearText(A.body);
    text_add(A.body, A.bold, A.black, subject);
    text_add(A.body, A.small, A.dark, head);
    text_add(A.body, A.font, A.black, lines);
    free(lines);
    WMThawText(A.body);
    free(author);
    free(subject);
    free(body);
}

static void got_invites(const Msg *m);
static void got_invite(const Msg *m);

static void on_reply(const Msg *m, Pending *p)
{
    if (m->type == T_ERROR) {
        char *t = msg_dup_str(m, F_TEXT);
        if (p->kind == K_DL) {                  /* shown on the transfer's own row instead */
            for (int i = 0; i < A.nx; i++)
                if (A.x[i]->id == (int)p->n && A.x[i]->state == XF_WAIT) {
                    copy_str(A.x[i]->err, sizeof A.x[i]->err, *t ? t : "refused by the server");
                    A.x[i]->state = XF_FAIL;
                }
            xfers_ended();
            pump_queue();
            WMRedisplayWidget(A.xlist);
            update_status();
        } else if (p->kind == K_WALK)
            walk_reply(NULL, p->a, p->b, (int)p->n);
        else if (p->kind == K_QUIET || p->kind == K_POLL || p->kind == K_BANNER) {
            /* expected to fail sometimes (a folder that is already there, an older server) */
        } else if (p->kind == K_UDP) {          /* an older server, or switched off there */
        } else if (p->kind == K_MEMBER) {
            got_member(NULL, p->a);
        } else if (p->kind == K_SYNC) {
            got_sync(NULL, p->a, p->b, (int)p->n);
        } else if (p->kind == K_PMSENT) {
            PM *pm = pm_of_login(p->a);
            char why[400];
            text_clean(t, 0);
            snprintf(why, sizeof why, "Not delivered: %.300s", *t ? t : "the server refused it.");
            text_note(pm ? pm->text : A.chat, why);
        } else if (p->kind == K_PMKEY) {
            got_pm_key(NULL, (uint32_t)p->n);
        } else if (p->kind == K_ASSET) {
            asset_failed((int)p->n, p->a);
        } else if (p->kind == K_ASSETS) {       /* an older server: no emoji, but there is still history */
            ask_history();
        } else if (p->kind == K_MUSICGO) {      /* someone else is playing there */
            A.nmq = 0;
            A.music_title[0] = 0;
            alert("%s", *t ? t : "The server did not let the music start.");
        }
        else if (p->kind == K_AVATAR) {
            A.av_pending -= A.av_pending > 0;
            fetch_avatars();
        }
        else
            alert("%s", *t ? t : "The server refused that request.");
        free(t);
        return;
    }
    switch (p->kind) {
    case K_USERS: got_users(m); break;
    case K_FILES: got_files(m, p->a, NULL); break;
    case K_RELOAD_FILES: reload_files(A.cwd); break;
    case K_NEWS: got_news(m); break;
    case K_NEWSGET: got_post(m); break;
    case K_DL:
        for (int i = 0; i < A.nx; i++) {
            Xfer *x = A.x[i];
            size_t l;
            const uint8_t *tok = msg_get(m, F_TOKEN, &l);
            if (x->id != (int)p->n || x->state != XF_WAIT || !tok || l != 16)
                continue;
            memcpy(x->token, tok, 16);
            memcpy(x->fp, conn_fingerprint(A.conn), 32);
            copy_str(x->host, sizeof x->host, A.host);
            x->port = A.port;
            if (!x->upload && !x->sealed)
                msg_get_u64(m, F_SIZE, &x->size);
            if (x->sealed && x->upload) {
                const uint8_t *dr = msg_get(m, F_DROP, &l);
                if (dr && l == 16)
                    memcpy(x->drop, dr, 16);
            }
            msg_get_u64(m, F_OFFSET, &x->offset);
            if (x->offset > x->size || x->sealed)
                x->offset = 0;
            xfer_start(x);
        }
        update_status();
        break;
    case K_WALK: walk_reply(m, p->a, p->b, (int)p->n); break;
    case K_ROOMS: got_rooms(m); break;
    case K_ROOMJOIN: got_room_join(m, p->a); break;
    case K_REJOIN: got_rejoin(m); break;
    case K_USERINFO: got_user_info(m); break;
    case K_PMKEY: got_pm_key(m, (uint32_t)p->n); break;
    case K_KEYS: got_keys(m); break;
    case K_MEMBER: got_member(m, p->a); break;
    case K_PMSENT: got_sent(m, p->a); break;
    case K_PING: got_ping(p->n); break;
    case K_SYNC: got_sync(m, p->a, p->b, (int)p->n); break;
    case K_INVITES: got_invites(m); break;
    case K_INVITE: got_invite(m); break;
    case K_INVITEGONE: invites_reload(); break;
    case K_KEYCHANGED:
        if (p->a)
            alert("%s", p->a);
        keys_reload();
        break;
    case K_BOARD: got_board(m, (uint32_t)p->n); break;
    case K_UDP: got_udp(m); break;
    case K_BANNER: got_banner(m, (int)p->n); break;
    case K_AGREED: after_login(); break;
    case K_CONFIG: got_settings(m); break;
    case K_CONFIGSET: settings_reload(); break;
    case K_POLL: got_poll(m, 0, (uint32_t)p->n); break;
    case K_ROOMCREATE: {
        uint32_t rid = 0;
        if (msg_get_u32(m, F_ROOM_ID, &rid))
            room_join(rid, p->a);
        break;
    }
    case K_AVATAR: {
        size_t l;
        const uint8_t *px32 = msg_get(m, F_AVATAR, &l);
        User *u = find_user((uint32_t)p->n);
        A.av_pending -= A.av_pending > 0;
        if (u && px32 && l == AVATAR_BYTES && !u->av) {
            u->av = avatar_pixmap(px32, 16);
            WMRedisplayWidget(A.users);
            for (Room *r = A.rooms; r; r = r->next)
                WMRedisplayWidget(r->list);
        }
        fetch_avatars();
        break;
    }
    case K_HISTORY: got_history(m); break;
    case K_MEMBERS: got_members(m); break;
    case K_ASSETS: got_assets(m); break;
    case K_ASSET: got_asset(m, (int)p->n, p->a); break;
    case K_MUSICGO: music_go(p->a, p->b); break;
    case K_BANS: got_bans(m); break;
    case K_LOG: got_log(m); break;
    case K_ACCTS: got_accounts(m); break;
    case K_RELOAD_ACCTS: accounts_reload(); break;
    case K_SAY: alert("%s", p->a ? p->a : "Done."); break;
    case K_SEARCH: got_files(m, A.cwd, p->a); break;
    case K_INFO: {
        char *text = msg_dup_str(m, F_TEXT);
        A.info.ready = 1;
        A.info.dir = (int)p->n;
        A.info.size = A.info.when = 0;
        msg_get_u64(m, F_SIZE, &A.info.size);
        msg_get_u64(m, F_TIME, &A.info.when);
        copy_str(A.info.path, sizeof A.info.path, p->a);
        copy_str(A.info.text, sizeof A.info.text, text);
        free(text);
        break;
    }
    }
}

static void on_frame(const Msg *m, void *ud)
{
    (void)ud;
    if (m->txn) {
        for (int i = 0; i < PENDING_MAX; i++)
            if (A.pend[i].txn == m->txn) {
                Pending p = A.pend[i];
                A.pend[i].txn = 0;
                on_reply(m, &p);
                free(p.a);
                free(p.b);
                return;
            }
        return;
    }
    uint32_t uid = 0;
    size_t l;
    const uint8_t *d;
    msg_get_u32(m, F_USER_ID, &uid);
    switch (m->type) {
    case E_CHAT: {
        char *nick = msg_dup_str(m, F_NICK), *text = msg_dup_str(m, F_TEXT);
        text_clean(nick, 0);
        text_clean(text, 0);
        uint64_t when = 0;
        msg_get_u64(m, F_TIME, &when);
        uint32_t rid = 0;
        msg_get_u32(m, F_ROOM_ID, &rid);
        if (uid != A.myid && (ignored_id(uid) || is_ignored(nick))) {
            free(nick);
            free(text);
            break;
        }
        char *sound = msg_dup_str(m, F_NAME);           /* "/sound name": one of the server's sounds */
        int rule = notify_rule(rid);
        if (*sound && (!rid || find_room(rid)) && rule != NT_NONE)
            play_named(sound);
        free(sound);
        d = msg_get(m, F_EMOTE, &l);
        int emote = d && l == 1 && d[0] == 1;
        Room *room = rid ? find_room(rid) : NULL;
        typing_clear(uid, room, NULL);
        char *quote = msg_dup_str(m, F_QUOTE);
        text_clean(quote, 0);
        Item it = { .emote = emote, .mine = uid == A.myid, .when = when, .nick = nick, .text = text, .quote = quote };
        msg_get_u64(m, F_MSG_ID, &it.id);
        msg_get_u64(m, F_REPLY_TO, &it.reply_to);
        if (rid ? room != NULL : 1)
            chat_msg(room ? room->text : A.chat, &it);
        int mine = uid == A.myid, named = !mine && about_me(text, quote), calls = !mine && (rule == NT_ALL || (rule == NT_NAME && named));
        free(quote);
        seen_note(rid, it.id);
        if (A.msgwin && A.msgroom == rid)
            msgs_fill();
        if (rid) {
            if (room && calls && focus_window() != WMWidgetXID(room->win)) {
                set_urgent(room->win, 1);
                room->waiting = 1;
                if (named) {
                    speak("%s says %s", nick, text);
                    play_named("mention");
                }
            }
            free(nick);
            free(text);
            break;
        }
        if (calls && named) {
            speak("%s says %s", nick, text);            /* someone mentioned you */
            play_named("mention");
        }
        if (calls && !(is_focused() && A.tab == TAB_CHAT))
            A.unread_chat++;
        free(nick);
        free(text);
        update_status();
        break;
    }
    case E_PM: {
        char *nick = msg_dup_str(m, F_NICK), *text;
        text_clean(nick, 0);
        uint64_t when = 0;
        msg_get_u64(m, F_TIME, &when);
        if (ignored_id(uid) || is_ignored(nick)) {
            free(nick);
            break;
        }
        char *login = msg_dup_str(m, F_AUTHOR), day[60];
        uint32_t late = 0;
        text_clean(login, 0);
        PM *p = pm_make(uid, login, nick, 0);
        if (*login && !p->login[0])
            copy_str(p->login, sizeof p->login, login);
        free(login);
        typing_clear(uid, NULL, p);
        if (!(text = pm_text(m, p, &when))) {
            free(nick);
            break;
        }
        text_clean(text, 1);
        msg_get_u32(m, F_FLAGS, &late);
        if ((late & FL_LATE) && when > p->late_at + 3600) {  /* once for a row of them */
            p->late_at = when;
            char since[100];
            fmt_time(day, sizeof day, "%A, %d %B at %H:%M", (time_t)when);
            snprintf(since, sizeof since, "Kept for you since %s:", day);
            text_note(p->text, since);
        }
        d = msg_get(m, F_KIND, &l);
        int file = d && l == 1 && d[0] == 1 && file_offered(p, text);
        if (!file)
            chat_line(p->text, nick, text, 0, 0, when);
        speak(file ? "%s sends you a file." : "Message from %s. %s", nick, text);
        play_named("message");
        if (focus_window() != WMWidgetXID(p->win)) {
            if (!A.unread_pm)
                chat_note("Private message from %s. Double-click their name to open it.", nick);
            A.unread_pm++;
            p->waiting = 1;
            set_urgent(p->win, 1);
        }
        free(nick);
        free(text);
        update_status();
        break;
    }
    case E_USER_JOIN:
    case E_USER_CHANGE:
        if ((d = msg_get(m, F_USER, &l)) && l >= 10) {
            User u, *old;
            parse_user(d, l, &u);
            msg_get_u32(m, F_FLAGS, &u.flags);
            if ((old = find_user(u.id))) {
                if (strcmp(old->nick, u.nick))
                    chat_note("%s is now known as %s", old->nick, u.nick);
                user_release(old);          /* their picture may have changed */
                *old = u;
                if (u.id == A.myid)
                    copy_str(A.nick, sizeof A.nick, u.nick);
            } else {
                A.u = realloc(A.u, sizeof(User) * (A.nu + 1));
                A.u[A.nu++] = u;
                pm_look_again();
                chat_note("%s joined", u.nick);
                speak("%s joined", u.nick);
                play_named("join");
            }
            fill_users();
            for (Room *r = A.rooms; r; r = r->next)
                room_fill(r);
        }
        break;
    case E_USER_LEAVE:
        for (int i = 0; i < A.nu; i++)
            if (A.u[i].id == uid) {
                chat_note("%s left", A.u[i].nick);
                play_named("leave");
                user_release(&A.u[i]);
                memmove(&A.u[i], &A.u[i + 1], sizeof(User) * (A.nu - i - 1));
                A.nu--;
                break;
            }
        fill_users();
        games_left(uid);
        pm_gone(uid);
        break;
    case E_CHAT_EDIT:
    case E_CHAT_DELETE: {
        uint32_t rid = 0;
        uint64_t id = 0;
        char *text = m->type == E_CHAT_EDIT ? msg_dup_str(m, F_TEXT) : NULL;
        msg_get_u32(m, F_ROOM_ID, &rid);
        msg_get_u64(m, F_MSG_ID, &id);
        if (text)
            text_clean(text, 0);
        if (id)
            msg_changed(rid, id, text);
        free(text);
        break;
    }
    case E_PERMS: got_perms(m); break;
    case E_ROOM_INFO: got_room_info(m, uid); break;
    case E_DRAW: got_stroke(m, uid); break;
    case E_DRAW_CLEAR: got_wipe(m, uid); break;
    case E_GAME: got_game(m, uid); break;
    case E_GUESS: got_guess(m, uid); break;
    case E_MUTED: {
        uint32_t rid = 0;
        char *text = msg_dup_str(m, F_TEXT);
        msg_get_u32(m, F_ROOM_ID, &rid);
        Room *r = rid ? find_room(rid) : NULL;
        text_clean(text, 0);
        if (!rid || r)
            text_note(r ? r->text : A.chat, text);
        free(text);
        break;
    }
    case E_ROOM_KICKED: {
        uint32_t rid = 0;
        char *text = msg_dup_str(m, F_TEXT);
        msg_get_u32(m, F_ROOM_ID, &rid);
        Room *r = find_room(rid);
        text_clean(text, 0);
        if (r) {
            alert("%s: %s", r->name, text);
            room_destroy(r);
        }
        free(text);
        break;
    }
    case E_MAIL: {
        char *from = msg_dup_str(m, F_AUTHOR), *text = msg_dup_str(m, F_TEXT);
        uint64_t when = 0;
        msg_get_u64(m, F_TIME, &when);
        text_clean(from, 0);
        mail_show(from, text, when);
        chat_note("%s left you a message.", from);
        speak("%s left you a message. %s", from, text);
        if (focus_window() != WMWidgetXID(A.mwin)) {
            A.unread_pm++;
            set_urgent(A.mwin, 1);
        }
        free(from);
        free(text);
        update_status();
        break;
    }
    case E_ROOM_JOIN:
    case E_ROOM_LEAVE: {
        uint32_t rid = 0;
        char note[160];
        msg_get_u32(m, F_ROOM_ID, &rid);
        Room *r = find_room(rid);
        User *u = find_user(uid);
        if (!r)
            break;
        int at = -1;
        for (int i = 0; i < r->nm; i++)
            if (r->m[i] == uid)
                at = i;
        if (m->type == E_ROOM_JOIN && at < 0) {
            r->m = realloc(r->m, sizeof(uint32_t) * (r->nm + 1));
            r->m[r->nm++] = uid;
        } else if (m->type == E_ROOM_LEAVE && at >= 0) {
            memmove(&r->m[at], &r->m[at + 1], sizeof(uint32_t) * (r->nm - at - 1));
            r->nm--;
        }
        snprintf(note, sizeof note, "%s %s the room", u ? u->nick : "Someone", m->type == E_ROOM_JOIN ? "joined" : "left");
        text_note(r->text, note);
        room_fill(r);
        if (A.rmroom == rid)
            manage_fill();
        break;
    }
    case E_VOICE: {
        uint32_t rid = 0, vflags = 0;
        msg_get_u32(m, F_ROOM_ID, &rid);
        msg_get_u32(m, F_FLAGS, &vflags);
        d = msg_get(m, F_AUDIO, &l);
        if (d && l && (rid || (vflags & FL_PRIVATE)))
            voice_arrived(vflags & FL_PRIVATE ? 0 : rid, uid, d, (int)l, -1);
        break;
    }
    case E_MUSIC: {
        uint32_t rid = 0;
        msg_get_u32(m, F_ROOM_ID, &rid);
        d = msg_get(m, F_AUDIO, &l);
        if (find_room(rid) && d && l && !ignored_id(uid))
            music_play(uid, d, (int)l);
        break;
    }
    case E_MUSIC_INFO: {
        uint32_t rid = 0;
        char *title = msg_dup_str(m, F_TEXT), note[300];
        msg_get_u32(m, F_ROOM_ID, &rid);
        Room *r = find_room(rid);
        User *u = find_user(uid);
        text_clean(title, 0);
        if (r) {
            if (*title)
                snprintf(note, sizeof note, "%s is playing: %s", u ? u->nick : "Someone", title);
            else
                snprintf(note, sizeof note, "The music stopped.");
            if (*title || r->music[0])
                text_note(r->text, note);
            copy_str(r->music, sizeof r->music, title);
            r->dj = *title ? uid : 0;
            room_title(r);
            music_fill();
        }
        free(title);
        break;
    }
    case E_ASSET_CHANGE: {
        uint32_t there = 0;
        char *name = msg_dup_str(m, F_NAME);
        d = msg_get(m, F_KIND, &l);
        msg_get_u32(m, F_COUNT, &there);
        if (d && l == 1) {
            if (there)
                asset_known(d[0], name);
            else
                asset_forget(d[0], name);
            assets_fill();
            assets_fetch();
        }
        free(name);
        break;
    }
    case E_ROOM_TOPIC: {
        uint32_t rid = 0;
        char *topic = msg_dup_str(m, F_TEXT), *who = msg_dup_str(m, F_NICK), note[300];
        msg_get_u32(m, F_ROOM_ID, &rid);
        Room *r = find_room(rid);
        text_clean(topic, 0);
        text_clean(who, 0);
        if (r) {
            copy_str(r->topic, sizeof r->topic, topic);
            room_title(r);
            snprintf(note, sizeof note, *topic ? "%s set the topic: %s" : "%s cleared the topic", who, topic);
            text_note(r->text, note);
        }
        free(topic);
        free(who);
        break;
    }
    case E_ROOM_CHANGE:
    case E_ROOM_CLOSED:
        if (A.rwin)
            rooms_refresh();
        break;
    case E_NEWS_POSTED:
        play_named("news");
        if (!(is_focused() && A.tab == TAB_NEWS))
            A.news_flag = 1;
        reload_news();
        update_status();
        break;
    case E_NEWS_DELETED:
        reload_news();
        break;
    case E_BROADCAST: {
        char *text = msg_dup_str(m, F_TEXT);
        play_named("announce");
        text_item(A.chat, IT_ALERT, text);
        free(text);
        break;
    }
    case E_TYPING: got_typing(m, uid); break;
    case E_POLL: got_poll(m, 1, 0); break;
    case E_PICTURE: got_picture(m, uid); break;
    case E_KICKED: {
        char *text = msg_dup_str(m, F_TEXT);
        A.dead = A.kicked = 1;
        copy_str(A.dead_why, sizeof A.dead_why, *text ? text : "You were disconnected.");
        free(text);
        break;
    }
    }
}

static void reap(void)
{
    if (A.dead && A.conn) {
        char why[200];
        copy_str(why, sizeof why, A.dead_why);
        A.dead = 0;
        A.drops++;
        A.drop_at = time(NULL);
        copy_str(A.drop_why, sizeof A.drop_why, why);
        if (A.kicked || !rc_lost()) {           /* thrown out, or not set to come back by itself */
            rc_forget();
            disconnect(NULL);
            alert("%s", why);
        }
        A.kicked = 0;
    }
    A.dead = 0;
    flush_alerts();
}

static void net_ready(int fd, int mask, void *data)
{
    (void)fd; (void)mask; (void)data;
    if (!A.conn)
        return;
    if (conn_pump(A.conn, on_frame, NULL) < 0 && !A.dead) {
        A.dead = 1;
        snprintf(A.dead_why, sizeof A.dead_why, "The connection to the server was lost.");
    }
    reap();
}

/* ------------------------------------------------------------ connect, disconnect */

static void disconnect(const char *why)
{
    if (!A.conn)
        return;
    seen_save();
    sync_stop();
    WMDeleteInputHandler(A.in);
    A.in = NULL;
    udp_stop();
    conn_close(A.conn);
    A.conn = NULL;
    games_left(0);
    view_forget_ids(view_of(A.chat, 0));
    keys_close(NULL, NULL);
    msgs_close(NULL, NULL);
    for (int i = 0; i < PENDING_MAX; i++)
        if (A.pend[i].txn) {
            free(A.pend[i].a);
            free(A.pend[i].b);
            A.pend[i].txn = 0;
        }
    /* User numbers mean nothing on the next connection, so an open message
     * window must not quietly start talking to whoever gets that number. */
    for (PM *p = A.pms; p; p = p->next)
        if (p->uid || p->held) {
            p->uid = 0;
            free(p->held);
            p->held = NULL;
            WMSetButtonSelected(p->call, False);
            text_note(p->text, p->login[0] ? "Disconnected. This conversation goes on when you are back." : "Disconnected. This conversation has ended.");
        }
    mic_close();
    A.talk_room = A.call_uid = 0;
    ptt_update();
    A.away = A.away_auto = 0;
    info_close(NULL, NULL);
    music_room_gone(A.music_room);
    assets_clear();
    while (A.rooms)
        room_destroy(A.rooms);
    rooms_close(NULL, NULL);
    accounts_close(NULL, NULL);
    members_close(NULL, NULL);
    bans_close(NULL, NULL);
    log_close(NULL, NULL);
    passwd_close(NULL, NULL);
    A.nwalks = A.walking = 0;
    for (int i = 0; i < A.nx; i++)
        if (A.x[i]->state == XF_WAIT) {
            snprintf(A.x[i]->err, sizeof A.x[i]->err, "disconnected before it started");
            A.x[i]->state = XF_FAIL;
        }
    xfers_ended();
    WMRedisplayWidget(A.xlist);
    for (int i = 0; i < A.nu; i++)
        user_release(&A.u[i]);
    A.av_pending = 0;
    A.nu = A.nf = A.np = 0;
    A.cwd[0] = 0;
    A.shown_post = 0;
    WMClearList(A.users);
    WMClearList(A.files);
    WMClearList(A.posts);
    WMClearText(A.body);
    WMThawText(A.body);
    show_path();
    chat_note("%s", why ? why : "Disconnected.");
    update_status();
}

/* Trust on first use: the first time a server is seen its certificate
 * fingerprint is shown and remembered; a different one later is an alarm. */
static int check_fingerprint(const char *host, int port, const uint8_t *fp)
{
    char key[300], text[96], msg[700];
    ud_fresh();
    fp_text(fp, text);
    snprintf(key, sizeof key, "%s:%d", host, port);
    WMPropList *known = WMGetUDObjectForKey(A.ud, "KnownServers");
    WMPropList *k = WMCreatePLString(key);
    WMPropList *have = known && WMIsPLDictionary(known) ? WMGetFromPLDictionary(known, k) : NULL;
    int ok = 0;
    if (have && WMIsPLString(have) && !strcmp(WMGetFromPLString(have), text)) {
        ok = 1;
    } else {
        /* WINGs alert panels show about four lines, so keep these short. */
        if (have)
            snprintf(msg, sizeof msg, "This is NOT the identity %s had before. Someone may be intercepting.\n%.47s\n%s",
                     key, text, text + 48);
        else
            snprintf(msg, sizeof msg, "First connection to %s. Its fingerprint:\n%.47s\n%s", key, text, text + 48);
        int r = WMRunAlertPanel(A.scr, A.cwin ? A.cwin : A.win, have ? "Server identity changed" : "New server",
                                msg, "Cancel", have ? "Trust New Identity" : "Trust", NULL);
        if (r == WAPRAlternate) {
            WMPropList *dict = known && WMIsPLDictionary(known) ? WMRetainPropList(known) : WMCreatePLDictionary(NULL, NULL);
            WMPropList *v = WMCreatePLString(text);
            WMPutInPLDictionary(dict, k, v);
            WMSetUDObjectForKey(A.ud, dict, "KnownServers");
            WMSynchronizeUserDefaults(A.ud);
            WMReleasePropList(v);
            WMReleasePropList(dict);
            ok = 2;             /* trusted just now, after a pause for the user to read */
        }
    }
    WMReleasePropList(k);
    return ok;
}

/* Is this exactly the identity we already trust for that server? */
static int fp_known(const char *host, int port, const uint8_t *fp)
{
    char key[300], text[96];
    fp_text(fp, text);
    snprintf(key, sizeof key, "%s:%d", host, port);
    WMPropList *known = WMGetUDObjectForKey(A.ud, "KnownServers"), *k = WMCreatePLString(key);
    WMPropList *have = known && WMIsPLDictionary(known) ? WMGetFromPLDictionary(known, k) : NULL;
    int ok = have && WMIsPLString(have) && !strcmp(WMGetFromPLString(have), text);
    WMReleasePropList(k);
    return ok;
}

/* What every connection asks for once it is logged in (and, on servers
 * that require it, once the welcome text has been accepted). */
static void after_login(void)
{
    begin(T_USER_LIST);
    submit(K_USERS, NULL, NULL, 0);
    /* the emoji come first, so the earlier chat can be drawn with them */
    A.hist_asked = 0;
    begin(T_ASSET_LIST);
    submit(K_ASSETS, NULL, NULL, 0);
    reload_files("");
    reload_news();
    send_about();
    poll_ask(0);
    begin(T_UDP_OPEN);
    submit(K_UDP, NULL, NULL, 0);
    if (A.perms & P_PM)
        pm_look_again();
    if (A.perms & P_DOWNLOAD)
        sync_start();
}

/* What the buttons allow, from the permissions we have. */
static void perms_buttons(void)
{
    WMSetButtonEnabled(A.bkick, (A.perms & P_KICK) != 0);
    WMSetButtonEnabled(A.bndel, (A.perms & P_NEWS_DELETE) != 0);
    WMSetButtonEnabled(A.bdel, (A.perms & P_DELETE) != 0);
    for (Room *r = A.rooms; r; r = r->next)
        WMSetButtonEnabled(r->bmanage, runs_room(r));
}

/* Connect and log in. Normally problems are shown in a panel and the
 * result is 1 or 0. "quiet" is for coming back by itself after a dropped
 * connection: nothing is shown for a server that cannot be reached (0, try
 * again later); anything that trying again will not fix is shown and
 * answered with -1. No password (NULL): log in with this computer's key. */
static int do_connect(const char *host, int port, const char *login, const char *pass, const char *nick, int quiet)
{
    WMWindow *owner = A.cwin ? A.cwin : A.win;
    char err[300];
    Conn *c;
    if (A.busy)
        return 0;
    disconnect(NULL);
    if (!quiet)
        rc_forget();
    WMSetLabelText(A.status, quiet ? "Reconnecting..." : "Connecting...");
    XFlush(A.dpy);
    if (quiet) {
        c = patient_open(host, port, err, sizeof err);
        if (!c && !*err) {
            update_status();
            return -1;
        }
        if (c && !fp_known(host, port, conn_fingerprint(c))) {
            conn_close(c);
            alert("Kodiak did not reconnect to %s: the server's identity is not the one it had before. Connect by hand to look at it.", host);
            return -1;
        }
    } else
        c = open_trusted(host, port, owner);
    if (!c) {
        update_status();
        return 0;
    }
    Buf b = { 0 }, store = { 0 };
    Msg m;
    crypt_use_server(conn_fingerprint(c));
    msg_begin(&b, T_LOGIN, 1);
    msg_u16(&b, F_VERSION, K_VERSION);
    msg_str(&b, F_LOGIN, login);
    if (pass)
        msg_str(&b, F_PASSWORD, pass);
    else
        crypt_login(c, &b, login);              /* without a usable key the server says no, and why */
    if (crypt_pubkey())
        msg_put(&b, F_PUBKEY, crypt_pubkey(), 32);
    msg_str(&b, F_NICK, nick);
    msg_u16(&b, F_ICON, A.has_pic ? ICON_CUSTOM : (uint16_t)A.icon);
    if (A.has_pic)
        msg_put(&b, F_AVATAR, A.pic, AVATAR_BYTES);
    msg_end(&b);
    int rc = patient_ask(c, &b, &store, &m);
    if (rc == 1) {                              /* given up; the owner window may be gone */
        update_status();
        return quiet ? -1 : 0;
    }
    if (rc || m.type != (T_LOGIN | T_OK)) {
        char *t = rc ? strdup("The server closed the connection.") : msg_dup_str(&m, F_TEXT);
        uint32_t code = 0;
        size_t cl;
        const uint8_t *cd = rc ? NULL : msg_get(&m, F_ERR_CODE, &cl);
        if (cd && cl == 2)
            code = rd16(cd);
        int later = quiet && (rc || code == ERR_FULL);         /* worth another try in a while */
        if (quiet && !later)
            alert("Kodiak could not log in again: %s", *t ? t : "the server refused the login.");
        else if (!quiet)
            WMRunAlertPanel(A.scr, owner, "Could not log in", *t ? t : "The server refused the login.", "OK", NULL, NULL);
        free(t);
        buf_free(&store);
        conn_close(c);
        update_status();
        return quiet && !later ? -1 : 0;
    }
    char *name = msg_dup_str(&m, F_SERVER_NAME), *motd = msg_dup_str(&m, F_MOTD), *mynick = msg_dup_str(&m, F_NICK);
    uint32_t flags = 0;
    text_clean(name, 0);
    text_clean(motd, 0);
    text_clean(mynick, 0);
    msg_get_u32(&m, F_USER_ID, &A.myid);
    msg_get_u32(&m, F_PERMS, &A.perms);
    msg_get_u32(&m, F_FLAGS, &flags);
    copy_str(A.server, sizeof A.server, *name ? name : host);
    rc_remember(host, port, login, pass, nick);
    copy_str(A.host, sizeof A.host, A.rc_host);
    /* the server has the last word on the nickname (it keeps them unique) */
    copy_str(A.nick, sizeof A.nick, *mynick ? mynick : *A.rc_nick ? A.rc_nick : (*A.rc_login ? A.rc_login : "guest"));
    free(mynick);
    A.port = port;
    A.conn = c;
    A.txn = 1;
    A.dead = A.kicked = 0;
    A.last_ping = A.since = time(NULL);
    A.last_input = time(NULL);
    conn_set_nonblocking(c);
    A.in = WMAddInputHandler(conn_fd(c), WIReadMask, net_ready, NULL);

    text_item(A.chat, IT_HELLO, A.server);
    if (*motd)
        text_item(A.chat, IT_MOTD, motd);
    free(name);
    free(motd);
    buf_free(&store);

    perms_buttons();
    A.must_agree = (flags & FL_MUST_AGREE) != 0;
    if (flags & FL_WELCOME) {
        begin(T_BANNER_GET);            /* shown in a window; see got_banner() */
        submit(K_BANNER, NULL, NULL, 0);
    }
    if (!A.must_agree)
        after_login();
    update_status();
    net_ready(0, 0, NULL);      /* data may already be buffered inside the TLS layer */
    return 1;
}

/* ------------------------------------------------------------ connect window, bookmarks */

static WMPropList *bookmarks(void)
{
    WMPropList *b = WMGetUDObjectForKey(A.ud, "Bookmarks");
    return b && WMIsPLArray(b) ? b : NULL;
}

static const char *bm_get(WMPropList *dict, const char *key)
{
    WMPropList *k = WMCreatePLString(key);
    WMPropList *v = WMIsPLDictionary(dict) ? WMGetFromPLDictionary(dict, k) : NULL;
    WMReleasePropList(k);
    return v && WMIsPLString(v) ? WMGetFromPLString(v) : "";
}

static void bm_fill(void)
{
    WMPropList *b = bookmarks();
    WMClearList(A.bmlist);
    for (int i = 0; b && i < WMGetPropListItemCount(b); i++)
        WMAddListItem(A.bmlist, bm_get(WMGetFromPLArray(b, i), "Name"));
}

static void bm_select(WMWidget *w, void *d)
{
    (void)w; (void)d;
    WMPropList *b = bookmarks();
    int row = WMGetListSelectedItemRow(A.bmlist);
    if (!b || row < 0 || row >= WMGetPropListItemCount(b))
        return;
    WMPropList *e = WMGetFromPLArray(b, row);
    WMSetTextFieldText(A.fname, bm_get(e, "Name"));
    WMSetTextFieldText(A.fhost, bm_get(e, "Host"));
    WMSetTextFieldText(A.fport, bm_get(e, "Port"));
    WMSetTextFieldText(A.flogin, bm_get(e, "Login"));
    WMSetTextFieldText(A.fpass, "");
}

static void bm_store(WMPropList *arr)
{
    WMSetUDObjectForKey(A.ud, arr, "Bookmarks");
    WMSynchronizeUserDefaults(A.ud);
    bm_fill();
}

static void bm_save(WMWidget *w, void *d)
{
    (void)w; (void)d;
    ud_fresh();
    char *name = field(A.fname), *host = field(A.fhost), *port = field(A.fport), *login = field(A.flogin);
    if (!*host) {
        WMRunAlertPanel(A.scr, A.cwin, "Bookmark", "Enter the server's address first.", "OK", NULL, NULL);
    } else {
        /* Passwords are deliberately not stored. */
        WMPropList *e = WMCreatePLDictionary(
            WMCreatePLString("Name"), WMCreatePLString(*name ? name : host),
            WMCreatePLString("Host"), WMCreatePLString(host),
            WMCreatePLString("Port"), WMCreatePLString(port),
            WMCreatePLString("Login"), WMCreatePLString(login), NULL);
        WMPropList *old = bookmarks(), *arr = WMCreatePLArray(NULL);
        const char *nm = *name ? name : host;
        int replaced = 0;
        for (int i = 0; old && i < WMGetPropListItemCount(old); i++) {
            WMPropList *o = WMGetFromPLArray(old, i);
            if (!strcmp(bm_get(o, "Name"), nm)) {
                WMAddToPLArray(arr, e);
                replaced = 1;
            } else
                WMAddToPLArray(arr, o);
        }
        if (!replaced)
            WMAddToPLArray(arr, e);
        bm_store(arr);
        WMReleasePropList(arr);
    }
    wfree(name); wfree(host); wfree(port); wfree(login);
}

static void bm_remove(WMWidget *w, void *d)
{
    (void)w; (void)d;
    ud_fresh();
    WMPropList *old = bookmarks();
    int row = WMGetListSelectedItemRow(A.bmlist);
    if (!old || row < 0)
        return;
    WMPropList *arr = WMCreatePLArray(NULL);
    for (int i = 0; i < WMGetPropListItemCount(old); i++)
        if (i != row)
            WMAddToPLArray(arr, WMGetFromPLArray(old, i));
    bm_store(arr);
    WMReleasePropList(arr);
}

static void connect_close(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (A.cwin) {
        A.cancel = 1;
        WMRemoveNotificationObserver(&A.fpass);
        WMDestroyWidget(A.cwin);
        A.cwin = NULL;
    }
}

static void connect_timer(void *data);
static void connect_go(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (A.busy) {                               /* still trying another server, or the last one again: this one instead */
        A.cancel = 1;
        WMAddTimerHandler(50, connect_timer, NULL);
        return;
    }
    char *host = field(A.fhost), *port = field(A.fport), *login = field(A.flogin), *pass = field(A.fpass), *nick = field(A.fnick);
    int p = atoi(port);
    if (!*host) {
        WMRunAlertPanel(A.scr, A.cwin, "Connect", "Enter the server's address.", "OK", NULL, NULL);
    } else {
        if (p <= 0 || p > 65535)
            p = K_DEFAULT_PORT;
        ud_fresh();
        WMSetUDStringForKey(A.ud, nick, "Nickname");
        WMSetUDStringForKey(A.ud, WMGetButtonSelected(A.fkey) ? "YES" : "NO", "KeyLogin");
        WMSynchronizeUserDefaults(A.ud);
        if (do_connect(host, p, login, WMGetButtonSelected(A.fkey) && *login && !*pass ? NULL : pass, nick, 0) == 1)
            connect_close(NULL, NULL);
    }
    memset(pass, 0, strlen(pass));
    wfree(host); wfree(port); wfree(login); wfree(pass); wfree(nick);
}

static void bm_double(WMWidget *w, void *d)
{
    bm_select(w, d);
    char *login = field(A.flogin);
    if (!*login || WMGetButtonSelected(A.fkey))         /* no password to wait for */
        connect_go(NULL, NULL);
    else
        WMSetFocusToWidget(A.fpass);
    wfree(login);
}

static void connect_timer(void *data)
{
    (void)data;
    if (A.cwin)
        connect_go(NULL, NULL);
}

/* Return in the password box connects. */
static void pass_return(void *self, WMNotification *n)
{
    (void)self;
    if ((long)WMGetNotificationClientData(n) == WMReturnTextMovement)
        WMAddTimerHandler(1, connect_timer, NULL);
}

static WMTextField *row(WMWindow *win, const char *label, int y, const char *value)
{
    WMLabel *l = WMCreateLabel(win);
    WMSetLabelText(l, label);
    WMSetLabelTextAlignment(l, WARight);
    WMMoveWidget(l, 176, y + 2);
    WMResizeWidget(l, 78, 20);
    WMTextField *f = WMCreateTextField(win);
    WMMoveWidget(f, 260, y);
    WMResizeWidget(f, 210, 24);
    WMSetTextFieldText(f, value);
    return f;
}

static WMButton *button(WMWidget *parent, const char *text, WMAction *act)
{
    WMButton *b = WMCreateCommandButton(parent);
    WMSetButtonText(b, text);
    WMSetButtonAction(b, act, NULL);
    return b;
}

static void show_connect(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (A.cwin) {
        XMapRaised(A.dpy, WMWidgetXID(A.cwin));
        return;
    }
    char *nick = WMGetUDStringForKey(A.ud, "Nickname");
    A.cwin = WMCreateWindowWithStyle(A.scr, "connect", WMTitledWindowMask | WMClosableWindowMask | WMMiniaturizableWindowMask);
    WMSetWindowTitle(A.cwin, "Connect to Server");
    WMResizeWidget(A.cwin, 484, 288);
    WMSetWindowCloseAction(A.cwin, connect_close, NULL);

    WMLabel *l = WMCreateLabel(A.cwin);
    WMSetLabelText(l, "Bookmarks");
    WMSetLabelFont(l, A.bold);
    WMMoveWidget(l, 12, 8);
    WMResizeWidget(l, 150, 18);
    A.bmlist = WMCreateList(A.cwin);
    WMMoveWidget(A.bmlist, 12, 28);
    WMResizeWidget(A.bmlist, 156, 214);
    WMSetListAction(A.bmlist, bm_select, NULL);
    WMSetListDoubleAction(A.bmlist, bm_double, NULL);
    WMButton *b = button(A.cwin, "Save", bm_save);
    WMMoveWidget(b, 12, 250);
    WMResizeWidget(b, 74, 26);
    b = button(A.cwin, "Remove", bm_remove);
    WMMoveWidget(b, 94, 250);
    WMResizeWidget(b, 74, 26);

    A.fname = row(A.cwin, "Name:", 28, "");
    A.fhost = row(A.cwin, "Address:", 58, "");
    A.fport = row(A.cwin, "Port:", 88, "10700");
    A.flogin = row(A.cwin, "Login:", 118, "");
    A.fpass = row(A.cwin, "Password:", 148, "");
    WMSetTextFieldSecure(A.fpass, True);
    WMAddNotificationObserver(pass_return, &A.fpass, WMTextDidEndEditingNotification, A.fpass);
    A.fnick = row(A.cwin, "Nickname:", 178, nick ? nick : (getenv("USER") ? getenv("USER") : ""));
    l = WMCreateLabel(A.cwin);
    WMSetLabelText(l, "Leave Login empty to join as a guest.");
    WMSetLabelFont(l, A.small);
    WMSetLabelTextColor(l, A.dark);
    WMMoveWidget(l, 260, 228);
    WMResizeWidget(l, 214, 16);
    A.fkey = WMCreateSwitchButton(A.cwin);
    WMSetButtonText(A.fkey, "Use this computer's key");
    WMSetButtonSelected(A.fkey, pref_yes("KeyLogin", 0));
    WMSetBalloonTextForView("Log in without the password, once the key was added in Server, Login Keys.", WMWidgetView(A.fkey));
    place(A.fkey, 260, 206, 214, 20);

    place(button(A.cwin, "Connect", connect_go), 402, 250, 68, 26);
    place(button(A.cwin, "Cancel", connect_close), 328, 250, 68, 26);
    place(button(A.cwin, "Register", register_go), 254, 250, 68, 26);
    place(button(A.cwin, "Find...", show_tracker), 180, 250, 68, 26);

    bm_fill();
    WMRealizeWidget(A.cwin);
    WMMapSubwidgets(A.cwin);
    WMMapWidget(A.cwin);
    if (A.wmapp)
        WMAppAddWindow(A.wmapp, WMWidgetXID(A.cwin));
    WMSetFocusToWidget(A.fhost);
}

/* ------------------------------------------------------------ menu actions */

static void about(void)
{
    WMRunAlertPanel(A.scr, A.win, "Kodiak " KODIAK_VERSION,
                    "Chat, files and news on your own server, built for Window Maker.\n"
                    "Every connection is encrypted with TLS 1.3.",
                    "OK", NULL, NULL);
}

static void out_of_time(int sig)
{
    (void)sig;
    _exit(0);
}

/* Closing the main window ends the program, at once: the windows go first,
 * and whatever is still busy (a sound card that does not answer, a dead
 * connection) gets two seconds and no more. */
static void quit(void)
{
    signal(SIGALRM, out_of_time);
    alarm(2);
    unlink(A.status_path);
    XUnmapWindow(A.dpy, WMWidgetXID(A.win));
    for (PM *p = A.pms; p; p = p->next)
        XUnmapWindow(A.dpy, WMWidgetXID(p->win));
    for (Room *r = A.rooms; r; r = r->next)
        XUnmapWindow(A.dpy, WMWidgetXID(r->win));
    XSync(A.dpy, False);
    rc_forget();
    disconnect(NULL);
    music_stop();
    voice_talk(0);
    fflush(NULL);
    _exit(0);                                   /* exit() would take the sound library apart while it may still be playing */
}

static void broadcast(void)
{
    if (!need_conn())
        return;
    if (!(A.perms & P_BROADCAST)) {
        WMRunAlertPanel(A.scr, A.win, "Kodiak", "Only administrators can send announcements.", "OK", NULL, NULL);
        return;
    }
    char *t = WMRunInputPanel(A.scr, A.win, "Announcement", "Message for everyone on the server:", "", "Send", "Cancel");
    if (t && *t) {
        begin(T_BROADCAST);
        msg_str(&rq, F_TEXT, t);
        submit(K_NONE, NULL, NULL, 0);
    }
    if (t)
        wfree(t);
}

enum { M_ABOUT = 1, M_CONNECT, M_DISCONNECT, M_NICK, M_BROADCAST, M_FOLDER, M_HIDE, M_QUIT,
       M_FIND, M_ROOMS, M_ACCOUNTS, M_MEMBERS, M_PASSWD, M_BANS, M_LOG, M_SPEECH, M_ASSETS, M_MUSIC,
       M_PREFS, M_LOGSEARCH, M_AWAY, M_USERINFO, M_IGNORE, M_PICTURE, M_POLL, M_WELCOME, M_SETTINGS,
       M_ANOTHER, M_KEYS, M_MSGS, M_MUTE, M_KEYBOARD,
       M_DETAILS, M_COPIES, M_NOTIFY, M_BOARDSND, M_INVITES, M_TAB = 100 };

static void menu_action(void *data, int code, Time t)
{
    (void)code; (void)t;
    long what = (long)data;
    switch (what) {
    case M_ABOUT: about(); break;
    case M_CONNECT: show_connect(NULL, NULL); break;
    case M_DISCONNECT: rc_forget(); disconnect(NULL); break;
    case M_PREFS: show_prefs(NULL, NULL); break;
    case M_LOGSEARCH: show_logsearch(NULL, NULL); break;
    case M_AWAY: away_toggle(); break;
    case M_USERINFO: show_user_info(NULL, NULL); break;
    case M_IGNORE: ignore_toggle(NULL, NULL); break;
    case M_PICTURE: picture_menu(); break;
    case M_POLL: poll_menu(); break;
    case M_WELCOME: welcome_menu(); break;
    case M_SETTINGS: show_settings(NULL, NULL); break;
    case M_NICK: show_profile(NULL, NULL); break;
    case M_ANOTHER: another_server(); break;
    case M_KEYS: show_keys(); break;
    case M_MSGS: show_msgs(); break;
    case M_MUTE: user_mute(); break;
    case M_KEYBOARD: shortcuts_help(); break;
    case M_DETAILS: show_details(); break;
    case M_COPIES: show_sync(); break;
    case M_NOTIFY: show_notify(); break;
    case M_BOARDSND: show_soundboard(); break;
    case M_INVITES: show_invites(); break;
    case M_FIND: show_tracker(NULL, NULL); break;
    case M_ROOMS: show_rooms(NULL, NULL); break;
    case M_ACCOUNTS: show_accounts(NULL, NULL); break;
    case M_MEMBERS: show_members(NULL, NULL); break;
    case M_PASSWD: show_passwd(NULL, NULL); break;
    case M_BANS: show_bans(NULL, NULL); break;
    case M_LOG: show_log(NULL, NULL); break;
    case M_SPEECH: show_speech(NULL, NULL); break;
    case M_ASSETS: show_assets(NULL, NULL); break;
    case M_MUSIC: show_music(NULL, NULL); break;
    case M_BROADCAST: broadcast(); break;
    case M_FOLDER: files_folder(NULL, NULL); break;
    case M_HIDE: WMHideApplication(A.wmapp); break;
    case M_QUIT: quit(); break;
    default:
        if (what >= M_TAB && what < M_TAB + 4) {
            WMSelectTabViewItemAtIndex(A.tabs, (int)(what - M_TAB));
            XMapRaised(A.dpy, WMWidgetXID(A.win));
        }
    }
    reap();
}

/* The application menu Window Maker shows while Kodiak has the focus. */
static void make_menu(void)
{
    XWMHints *h = XGetWMHints(A.dpy, WMWidgetXID(A.win));
    Window leader = h && (h->flags & WindowGroupHint) ? h->window_group : WMWidgetXID(A.win);
    if (h)
        XFree(h);
    A.wmapp = WMAppCreateWithMain(A.dpy, DefaultScreen(A.dpy), leader);
    if (!A.wmapp)
        return;
    WMMenu *menu = WMMenuCreate(A.wmapp, "Kodiak");
    WMMenu *server = WMMenuCreate(A.wmapp, "Server");
    WMMenu *view = WMMenuCreate(A.wmapp, "View");
    WMMenuAddItem(menu, "Info...", menu_action, (void *)M_ABOUT, NULL, NULL);
    WMMenuAddItem(server, "Connect...", menu_action, (void *)M_CONNECT, NULL, NULL);
    WMMenuAddItem(server, "Find Servers...", menu_action, (void *)M_FIND, NULL, NULL);
    WMMenuAddItem(server, "Another Server...", menu_action, (void *)M_ANOTHER, NULL, NULL);
    WMMenuAddItem(server, "Disconnect", menu_action, (void *)M_DISCONNECT, NULL, NULL);
    WMMenuAddItem(server, "Connection...", menu_action, (void *)M_DETAILS, NULL, NULL);
    WMMenuAddItem(server, "Rooms...", menu_action, (void *)M_ROOMS, NULL, NULL);
    WMMenuAddItem(server, "Members...", menu_action, (void *)M_MEMBERS, NULL, NULL);
    WMMenuAddItem(server, "Change Password...", menu_action, (void *)M_PASSWD, NULL, NULL);
    WMMenuAddItem(server, "Login Keys...", menu_action, (void *)M_KEYS, NULL, NULL);
    WMMenuAddItem(server, "Welcome Text...", menu_action, (void *)M_WELCOME, NULL, NULL);
    WMMenu *chat = WMMenuCreate(A.wmapp, "Chat");
    WMMenuAddItem(chat, "Away", menu_action, (void *)M_AWAY, NULL, NULL);
    WMMenuAddItem(chat, "User Info...", menu_action, (void *)M_USERINFO, NULL, NULL);
    WMMenuAddItem(chat, "Ignore User", menu_action, (void *)M_IGNORE, NULL, NULL);
    WMMenuAddItem(chat, "Messages...", menu_action, (void *)M_MSGS, NULL, NULL);
    WMMenuAddItem(chat, "Send Picture...", menu_action, (void *)M_PICTURE, NULL, NULL);
    WMMenuAddItem(chat, "Poll...", menu_action, (void *)M_POLL, NULL, NULL);
    WMMenuAddItem(chat, "Soundboard...", menu_action, (void *)M_BOARDSND, NULL, NULL);
    WMMenuAddItem(chat, "Notifications...", menu_action, (void *)M_NOTIFY, NULL, NULL);
    WMMenuAddItem(chat, "Search Chat Logs...", menu_action, (void *)M_LOGSEARCH, NULL, NULL);
    WMMenu *admin = WMMenuCreate(A.wmapp, "Administer");
    WMMenuAddItem(admin, "Server Settings...", menu_action, (void *)M_SETTINGS, NULL, NULL);
    WMMenuAddItem(admin, "Accounts...", menu_action, (void *)M_ACCOUNTS, NULL, NULL);
    WMMenuAddItem(admin, "Invites...", menu_action, (void *)M_INVITES, NULL, NULL);
    WMMenuAddItem(admin, "Bans...", menu_action, (void *)M_BANS, NULL, NULL);
    WMMenuAddItem(admin, "Mute User...", menu_action, (void *)M_MUTE, NULL, NULL);
    WMMenuAddItem(admin, "Server Log...", menu_action, (void *)M_LOG, NULL, NULL);
    WMMenuAddItem(admin, "Announcement...", menu_action, (void *)M_BROADCAST, NULL, NULL);
    WMMenuAddSubmenu(menu, "Server", server);
    WMMenuAddSubmenu(menu, "Chat", chat);
    WMMenuAddSubmenu(menu, "Administer", admin);
    WMMenuAddItem(view, "Chat", menu_action, (void *)(long)(M_TAB + TAB_CHAT), NULL, NULL);
    WMMenuAddItem(view, "Files", menu_action, (void *)(long)(M_TAB + TAB_FILES), NULL, NULL);
    WMMenuAddItem(view, "News", menu_action, (void *)(long)(M_TAB + TAB_NEWS), NULL, NULL);
    WMMenuAddItem(view, "Transfers", menu_action, (void *)(long)(M_TAB + TAB_XFERS), NULL, NULL);
    WMMenuAddSubmenu(menu, "View", view);
    WMMenuAddItem(menu, "Profile...", menu_action, (void *)M_NICK, NULL, NULL);
    WMMenuAddItem(menu, "Emoji and Sounds...", menu_action, (void *)M_ASSETS, NULL, NULL);
    WMMenuAddItem(menu, "Music...", menu_action, (void *)M_MUSIC, NULL, NULL);
    WMMenuAddItem(menu, "Speech...", menu_action, (void *)M_SPEECH, NULL, NULL);
    WMMenuAddItem(menu, "Download Folder...", menu_action, (void *)M_FOLDER, NULL, NULL);
    WMMenuAddItem(menu, "Folder Copies...", menu_action, (void *)M_COPIES, NULL, NULL);
    WMMenuAddItem(menu, "Preferences...", menu_action, (void *)M_PREFS, NULL, NULL);
    WMMenuAddItem(menu, "Keyboard...", menu_action, (void *)M_KEYBOARD, NULL, NULL);
    WMMenuAddItem(menu, "Hide", menu_action, (void *)M_HIDE, NULL, "h");
    WMMenuAddItem(menu, "Quit", menu_action, (void *)M_QUIT, NULL, "q");
    WMAppSetMainMenu(A.wmapp, menu);
    WMRealizeMenus(A.wmapp);
    WMAppAddWindow(A.wmapp, WMWidgetXID(A.win));
}

/* ------------------------------------------------------------ main window */

static void place(WMWidget *w, int x, int y, int wd, int ht)
{
    WMMoveWidget(w, x, y);
    WMResizeWidget(w, wd < 10 ? 10 : wd, ht < 10 ? 10 : ht);
}

static void layout(void *self, WMNotification *n)
{
    (void)self; (void)n;
    int w = WMWidgetWidth(A.win), h = WMWidgetHeight(A.win);
    place(A.tabs, 6, 6, w - 12, h - 34);
    place(A.status, 8, h - 24, w - 16, 18);
    int cw = w - 16, ch = h - 34 - 26;            /* usable area inside a tab page */
    for (int i = 0; i < 4; i++)
        if (WMWidgetWidth(A.page[i]) > 20) {
            cw = WMWidgetWidth(A.page[i]);
            ch = WMWidgetHeight(A.page[i]);
            break;
        }
    const int m = 8, bh = 26, uw = 150;

    place(A.chat, m, m, cw - uw - 3 * m, ch - 3 * m - 24);
    place(A.input, m, ch - m - 24, cw - uw - 3 * m, 24);
    place(A.users, cw - uw - m, m, uw, ch - 3 * m - 2 * bh - 6);
    place(A.bpm, cw - uw - m, ch - m - 2 * bh - 6, 86, bh);
    place(A.bkick, cw - uw - m + 92, ch - m - 2 * bh - 6, uw - 92, bh);
    place(A.brooms, cw - uw - m, ch - m - bh, uw, bh);

    place(A.bup, m, m, 50, bh);
    place(A.pathl, m + 58, m + 3, cw - 58 - 90 - 3 * m, 20);
    place(A.breload, cw - m - 80, m, 80, bh);
    place(A.files, m, m + bh + 6, cw - 2 * m, ch - 3 * m - 2 * bh - 12);
    place(A.bdl, m, ch - m - bh, 90, bh);
    place(A.bul, m + 96, ch - m - bh, 90, bh);
    place(A.bmk, m + 192, ch - m - bh, 100, bh);
    place(A.bdel, m + 298, ch - m - bh, 70, bh);
    place(A.bsearch, cw - m - 152, ch - m - bh, 84, bh);
    place(A.binfo, cw - m - 62, ch - m - bh, 62, bh);

    int lh = (ch - 3 * m - bh - 6) * 2 / 5;
    place(A.posts, m, m, cw - 2 * m, lh);
    place(A.body, m, m + lh + 6, cw - 2 * m, ch - 3 * m - bh - 6 - lh);
    place(A.bnew, m, ch - m - bh, 90, bh);
    place(A.breply, m + 96, ch - m - bh, 80, bh);
    place(A.bndel, m + 182, ch - m - bh, 80, bh);

    place(A.xlist, m, m, cw - 2 * m, ch - 3 * m - bh);
    place(A.bcancel, m, ch - m - bh, 90, bh);
    place(A.bclear, m + 96, ch - m - bh, 130, bh);
}

static void tab_selected(struct WMTabViewDelegate *self, WMTabView *tv, WMTabViewItem *item)
{
    (void)self; (void)tv;
    A.tab = WMGetTabViewItemIdentifier(item);
    mark_read();
    if (A.tab == TAB_CHAT)
        WMSetFocusToWidget(A.input);
}

static WMTabViewDelegate tab_delegate = { NULL, NULL, tab_selected, NULL, NULL };

static void main_close(WMWidget *w, void *d)
{
    (void)w; (void)d;
    quit();
}

static WMList *make_list(WMWidget *parent, WMListDrawProc *draw, int height)
{
    WMList *l = WMCreateList(parent);
    WMSetListUserDrawProc(l, draw);
    WMSetListUserDrawItemHeight(l, height);
    return l;
}

static WMText *make_text(WMWidget *parent)
{
    WMText *t = WMCreateText(parent);
    WMSetTextHasVerticalScroller(t, True);
    WMSetTextEditable(t, False);
    WMSetTextRelief(t, WRSunken);
    return t;
}

static void build(void)
{
    static const char *names[] = { "Chat", "Files", "News", "Transfers" };
    A.win = WMCreateWindowWithStyle(A.scr, "kodiak",
                                    WMTitledWindowMask | WMClosableWindowMask | WMMiniaturizableWindowMask | WMResizableWindowMask);
    WMSetWindowTitle(A.win, "Kodiak");
    WMSetWindowMiniwindowTitle(A.win, "Kodiak");
    WMSetWindowCloseAction(A.win, main_close, NULL);
    WMSetWindowMinSize(A.win, 560, 340);
    WMResizeWidget(A.win, 680, 460);

    A.tabs = WMCreateTabView(A.win);
    for (int i = 0; i < 4; i++) {
        A.page[i] = WMCreateFrame(A.win);
        WMSetFrameRelief(A.page[i], WRFlat);
        A.item[i] = WMAddTabViewItemWithView(A.tabs, WMWidgetView(A.page[i]), i, names[i]);
    }
    WMSetTabViewDelegate(A.tabs, &tab_delegate);
    A.status = WMCreateLabel(A.win);
    WMSetLabelFont(A.status, A.small);
    WMSetLabelTextColor(A.status, A.dim);

    WMWidget *p = A.page[TAB_CHAT];
    A.chat = make_text(p);
    chat_style(A.chat);
    A.users = make_list(p, draw_user, 20);
    WMSetListDoubleAction(A.users, user_message, NULL);
    A.input = WMCreateTextField(p);
    WMAddNotificationObserver(input_done, NULL, WMTextDidEndEditingNotification, A.input);
    WMAddNotificationObserver(typing_main, NULL, WMTextDidChangeNotification, A.input);
    drop_here(A.chat);
    drop_here(A.users);
    drop_here(A.input);
    A.bpm = button(p, "Message", user_message);
    A.brooms = button(p, "Rooms...", show_rooms);
    A.bkick = button(p, "Kick", user_kick);
    WMSetButtonEnabled(A.bkick, False);

    p = A.page[TAB_FILES];
    A.bup = button(p, "Up", files_up);
    WMSetButtonEnabled(A.bup, False);
    A.pathl = WMCreateLabel(p);
    WMSetLabelFont(A.pathl, A.bold);
    WMSetLabelText(A.pathl, "/");
    A.breload = button(p, "Refresh", files_reload);
    A.files = make_list(p, draw_file, 22);
    drop_here(A.files);
    WMSetListDoubleAction(A.files, files_open, NULL);
    A.bdl = button(p, "Download", files_download);
    A.bul = button(p, "Upload...", files_upload);
    A.bmk = button(p, "New Folder...", files_mkdir);
    A.bdel = button(p, "Delete", files_delete);
    WMSetButtonEnabled(A.bdel, False);
    A.bsearch = button(p, "Search...", files_search);
    A.binfo = button(p, "Info...", files_info);

    p = A.page[TAB_NEWS];
    A.posts = make_list(p, draw_post, 22);
    WMSetListAction(A.posts, news_select, NULL);
    A.body = make_text(p);
    A.bnew = button(p, "New Post...", news_new);
    A.breply = button(p, "Reply...", news_reply);
    A.bndel = button(p, "Delete", news_delete);
    WMSetButtonEnabled(A.bndel, False);

    p = A.page[TAB_XFERS];
    A.xlist = make_list(p, draw_xfer, 56);
    A.bcancel = button(p, "Cancel", xfer_cancel);
    A.bclear = button(p, "Clear Finished", xfer_clear);

    WMSetViewNotifySizeChanges(WMWidgetView(A.win), True);
    WMAddNotificationObserver(layout, NULL, WMViewSizeDidChangeNotification, WMWidgetView(A.win));
    layout(NULL, NULL);
    WMRealizeWidget(A.win);
    WMMapSubwidgets(A.win);
    for (int i = 0; i < 4; i++)
        WMMapSubwidgets(A.page[i]);
    layout(NULL, NULL);
    WMMapWidget(A.win);
}

/* ------------------------------------------------------------ timers, signals, startup */

static void tick(void *data)
{
    (void)data;
    int running = 0;
    for (int i = 0; i < A.nx; i++) {
        Xfer *x = A.x[i];
        if (x->state != XF_RUN)
            continue;
        running = 1;
        uint64_t d = x->done;
        double inst = (double)(d - x->last_done) * 2.0;        /* two ticks a second */
        x->speed = x->speed > 0 ? x->speed * 0.7 + inst * 0.3 : inst;
        x->last_done = d;
    }
    if (running) {
        WMRedisplayWidget(A.xlist);
        write_status_file();
    }
    if (A.conn && time(NULL) - A.last_ping >= 60) {
        A.last_ping = time(NULL);
        begin(T_PING);
        submit(K_NONE, NULL, NULL, 0);
    }
    if (A.last_voice && now_s() - A.last_voice < 2.0) {
        WMRedisplayWidget(A.users);                 /* so the talking marks fade when people stop */
        for (Room *r = A.rooms; r; r = r->next)
            WMRedisplayWidget(r->list);
    }
    if (A.udp_in)
        uvoice_tick();
    away_tick();
    typing_tick();
    guess_tick();
    details_tick();
    if (SY.at < 0 && SY.n && A.conn && SY.next && now_s() > SY.next)
        sync_start();
    static int beat;
    if (++beat % 120 == 0)
        seen_save();
    mark_read();
    reap();
}

static void on_sigusr1(int sig)
{
    (void)sig;
    if (write(A.sigpipe[1], "r", 1) < 0) { /* nothing useful to do in a signal handler */ }
}

static void raise_event(int fd, int mask, void *data)
{
    (void)mask; (void)data;
    char buf[16];
    if (read(fd, buf, sizeof buf) < 0) { /* drained */ }
    XMapRaised(A.dpy, WMWidgetXID(A.win));     /* asked for by the wmkodiak dockapp */
    XFlush(A.dpy);
}

/* Start the wmkodiak dockapp so its tile is there without being asked for.
 * It looks next to this program first (an installed copy, or the source
 * tree), then in PATH. wmkodiak itself refuses to run twice. */
static void start_dockapp(void)
{
    char exe[1024], a[1100], b[1100];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    a[0] = b[0] = 0;
    if (n > 0) {
        exe[n] = 0;
        char *slash = strrchr(exe, '/');
        if (slash) {
            *slash = 0;
            snprintf(a, sizeof a, "%s/wmkodiak", exe);
            snprintf(b, sizeof b, "%s/../dockapp/wmkodiak", exe);
        }
    }
    pid_t pid = fork();
    if (pid == 0) {
        if (fork() == 0) {              /* detached: not our child, not our problem */
            setsid();
            if (*a)
                execl(a, "wmkodiak", (char *)NULL);
            if (*b)
                execl(b, "wmkodiak", (char *)NULL);
            execlp("wmkodiak", "wmkodiak", (char *)NULL);
            _exit(127);
        }
        _exit(0);
    }
    if (pid > 0)
        waitpid(pid, NULL, 0);
}

struct Auto { char host[256], nick[100]; int port; };

static void auto_connect(void *data)
{
    struct Auto *a = data;
    do_connect(a->host, a->port, "", "", a->nick, 0);
    reap();
}

/* Xlib's default reaction to any protocol error is to end the program,
 * which would drop the connection and every transfer. Most such errors are
 * harmless races (a window that went away), so note them and carry on. */
static int x_error(Display *d, XErrorEvent *e)
{
    char text[128];
    XGetErrorText(d, e->error_code, text, sizeof text);
    fprintf(stderr, "kodiak: X error ignored: %s (request %d)\n", text, e->request_code);
    return 0;
}

static void usage(void)
{
    puts("Kodiak " KODIAK_VERSION " - chat, files and news client for Window Maker\n\n"
         "usage: kodiak [options] [host[:port]]\n\n"
         "  -l LOGIN   account name (leave out to join as a guest)\n"
         "  -n NICK    nickname\n"
         "  -D         do not start the wmkodiak dockapp\n"
         "  -h         this help\n\n"
         "With a host and no -l, Kodiak connects as a guest straight away.\n"
         "With -l, the connect window opens so you can type the password.");
}

static void handle_event(XEvent *ev)
{
    if (ptt_event(ev))
        return;
    if (ev->type == KeyPress || ev->type == ButtonPress)
        user_active();
    if (key_event(ev))
        return;
    if (!A.wmapp || !WMProcessEvent(A.wmapp, ev))
        WMHandleEvent(ev);
}

int main(int argc, char **argv)
{
    const char *host = NULL, *login = "", *nick = NULL;
    int dockapp = 1;
    char hostbuf[256];
    int port = K_DEFAULT_PORT;

    WMInitializeApplication("Kodiak", &argc, argv);
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-l") && i + 1 < argc)
            login = argv[++i];
        else if (!strcmp(argv[i], "-n") && i + 1 < argc)
            nick = argv[++i];
        else if (!strcmp(argv[i], "-D"))
            dockapp = 0;
        else if (argv[i][0] == '-') {
            usage();
            return strcmp(argv[i], "-h") != 0;
        } else
            host = argv[i];
    }
    if (host) {
        copy_str(hostbuf, sizeof hostbuf, host);
        char *colon = strrchr(hostbuf, ':');
        if (colon && strchr(hostbuf, ':') == colon) {       /* host:port, not a bare IPv6 address */
            *colon = 0;
            port = atoi(colon + 1);
        }
        host = hostbuf;
    }

    A.dpy = XOpenDisplay(NULL);
    if (!A.dpy) {
        fprintf(stderr, "kodiak: cannot open the X display\n");
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    XSetErrorHandler(x_error);
    A.scr = WMCreateScreen(A.dpy, DefaultScreen(A.dpy));
    A.ud = WMGetStandardUserDefaults();
    A.font = WMSystemFontOfSize(A.scr, 12);
    A.bold = WMBoldSystemFontOfSize(A.scr, 12);
    A.small = WMSystemFontOfSize(A.scr, 10);
    A.black = WMBlackColor(A.scr);
    A.white = WMWhiteColor(A.scr);
    A.gray = WMGrayColor(A.scr);
    A.dark = WMDarkGrayColor(A.scr);
    A.blue = WMCreateRGBColor(A.scr, 0x1a1a, 0x4a4a, 0xa0a0, False);
    A.navy = WMCreateRGBColor(A.scr, 0x4040, 0x3030, 0x8080, False);
    A.red = WMCreateRGBColor(A.scr, 0xb0b0, 0x2020, 0x2020, False);
    A.green = WMCreateRGBColor(A.scr, 0x2020, 0x8a8a, 0x4a4a, False);
    A.dim = A.dark;
    theme_load();
    sync_load();
    seen_load();
    width_remember(A.cfont);
    width_remember(A.cbold);
    width_remember(A.csmall);
    ignore_load();
    ptt_load();
    XkbSetDetectableAutoRepeat(A.dpy, True, NULL);      /* a held talk key is one press, not a stream of them */

    const char *rt = getenv("XDG_RUNTIME_DIR");
    if (rt && *rt)
        snprintf(A.status_path, sizeof A.status_path, "%s/kodiak.%d.status", rt, (int)getpid());
    else
        snprintf(A.status_path, sizeof A.status_path, "/tmp/kodiak-%d.%d.status", (int)getuid(), (int)getpid());

    if (pipe(A.xpipe) || pipe(A.sigpipe) || pipe(A.vpipe))
        return 1;
    fcntl(A.vpipe[0], F_SETFL, O_NONBLOCK);
    fcntl(A.vpipe[1], F_SETFL, O_NONBLOCK);
    fcntl(A.vpipe[0], F_SETFD, FD_CLOEXEC);
    fcntl(A.vpipe[1], F_SETFD, FD_CLOEXEC);
    voice_init(A.vpipe[1]);
    {
        char *muted = WMGetUDStringForKey(WMGetStandardUserDefaults(), "MuteMusic");
        music_set_muted(muted && !strcasecmp(muted, "YES"));
        audio_levels();
        voice_clean(pref_yes("NoiseSuppression", 1), pref_yes("EchoCancellation", 1));
    }
    {
        char why[300];
        if (crypt_init(why, sizeof why))
            alert("Private messages cannot be encrypted: %s", why);
    }
    for (int i = 0; i < 2; i++) {
        fcntl(A.xpipe[i], F_SETFL, O_NONBLOCK);
        fcntl(A.sigpipe[i], F_SETFL, O_NONBLOCK);
        fcntl(A.xpipe[i], F_SETFD, FD_CLOEXEC);
        fcntl(A.sigpipe[i], F_SETFD, FD_CLOEXEC);
    }
    signal(SIGUSR1, on_sigusr1);

    char *wants = WMGetUDStringForKey(A.ud, "DockApp");     /* DockApp = NO; in the defaults turns it off for good */
    if (dockapp && !(wants && (!strcasecmp(wants, "NO") || !strcmp(wants, "0"))))
        start_dockapp();
    pic_load();
    A.icon = WMGetUDIntegerForKey(A.ud, "Icon");
    if (A.icon < 0 || A.icon >= NICONS)
        A.icon = 0;
    update_icon();
    build();
    A.icon_sig = 0;
    make_menu();
    update_status();
    WMAddInputHandler(A.xpipe[0], WIReadMask, xfer_event, NULL);
    WMAddInputHandler(A.sigpipe[0], WIReadMask, raise_event, NULL);
    WMAddInputHandler(A.vpipe[0], WIReadMask, voice_ready, NULL);
    WMAddPersistentTimerHandler(500, tick, NULL);

    if (!nick)
        nick = WMGetUDStringForKey(A.ud, "Nickname");
    if (!nick || !*nick)
        nick = getenv("USER") ? getenv("USER") : "";
    if (host && !*login) {
        /* connect once the window is on screen, so the text views lay out properly */
        static struct Auto au;
        copy_str(au.host, sizeof au.host, host);
        copy_str(au.nick, sizeof au.nick, nick);
        au.port = port;
        WMAddTimerHandler(200, auto_connect, &au);
    } else {
        show_connect(NULL, NULL);
        if (host) {
            char ps[16];
            snprintf(ps, sizeof ps, "%d", port);
            WMSetTextFieldText(A.fhost, host);
            WMSetTextFieldText(A.fport, ps);
            WMSetTextFieldText(A.flogin, login);
            WMSetTextFieldText(A.fnick, nick);
            WMSetFocusToWidget(A.fpass);
        }
    }
    reap();

    for (;;) {
        XEvent ev;
        WMNextEvent(A.dpy, &ev);
        handle_event(&ev);
    }
}
