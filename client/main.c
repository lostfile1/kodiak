/*
 * Kodiak: a chat, file sharing and news client for Window Maker.
 *
 * Built on WINGs (Window Maker's own toolkit) so it looks and behaves like
 * the rest of the desktop: application icon in the dock with a live status
 * badge, a Window Maker application menu, WINGs file panels, urgency hints
 * for private messages and settings kept in ~/GNUstep/Defaults/Kodiak.
 */
#include <WINGs/WINGs.h>
#include <WMaker.h>
#include <wraster.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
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
#include "knet.h"

#define KODIAK_VERSION "0.3.1"

enum { TAB_CHAT, TAB_FILES, TAB_NEWS, TAB_XFERS };
enum { K_NONE, K_USERS, K_FILES, K_DL, K_UL, K_RELOAD_FILES, K_NEWS, K_NEWSGET,
       K_WALK, K_ROOMS, K_ROOMJOIN, K_ROOMCREATE, K_ACCTS, K_RELOAD_ACCTS, K_AVATAR };

typedef struct {
    uint32_t id, perms;
    uint16_t icon;
    char nick[100];
    WMPixmap *av;       /* their profile picture, once fetched */
    int av_asked;
} User;
typedef struct { int dir; uint64_t size, mtime; char name[256]; } File;
typedef struct { uint32_t id, parent; uint64_t time; int depth; char author[64]; char subject[200]; } Post;
typedef struct { uint32_t txn; int kind; char *a, *b; uint64_t n; } Pending;
typedef struct Room {
    uint32_t id;
    char name[64];
    WMWindow *win;
    WMText *text;
    WMList *list;
    WMTextField *in;
    uint32_t *m;
    int nm;
    struct Room *next;
} Room;
typedef struct { uint32_t id, count; char name[64]; } RoomInfo;
typedef struct { char remote[1300], local[2048]; int depth; } Walk;
typedef struct { char host[256]; int port; uint32_t users; char name[64], desc[204]; } Listed;
typedef struct { uint32_t perms; char name[40]; } Acct;
typedef struct PM { uint32_t uid; char nick[100]; WMWindow *win; WMText *text; WMTextField *in; struct PM *next; } PM;

static struct {
    WMScreen *scr;
    Display *dpy;
    WMAppContext *wmapp;
    WMUserDefaults *ud;
    WMFont *font, *bold, *small;
    WMColor *black, *white, *gray, *dark, *blue, *red, *green, *navy;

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

    WMButton *bup, *breload, *bdl, *bul, *bmk, *bdel, *bfolder;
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
    time_t last_ping;

    User *u; int nu;
    File *f; int nf;
    char cwd[1024];
    Post *p; int np;
    uint32_t shown_post;
    Xfer **x; int nx, next_xid;
    Pending pend[64];
    PM *pms;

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
static void walk_next(void);
static void fill_xfers(void);
static void rooms_refresh(void);
static void room_fill(Room *r);
static void accounts_reload(void);
static void place(WMWidget *w, int x, int y, int wd, int ht);

/* ------------------------------------------------------------ small helpers */

static void alert(const char *fmt, ...)
{
    char buf[600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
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
        snprintf(dir, sizeof dir, "%s", d);
    else {
        snprintf(dir, sizeof dir, "%s/Downloads", getenv("HOME") ? getenv("HOME") : ".");
    }
    mkdir(dir, 0755);
    return dir;
}

/* ------------------------------------------------------------ requests */

static void remember(uint32_t txn, int kind, const char *a, const char *b, uint64_t n)
{
    for (int i = 0; i < 64; i++)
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

static Window focus_window(void)
{
    Window w = None;
    int revert;
    XGetInputFocus(A.dpy, &w, &revert);
    return w;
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
    FILE *f = fopen(tmp, "w");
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
    else
        snprintf(s, sizeof s, "Not connected");
    WMSetLabelText(A.status, s);
    snprintf(s, sizeof s, A.conn ? "Kodiak - %s" : "Kodiak", A.server);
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
            for (PM *q = A.pms; q; q = q->next)
                set_urgent(q->win, 0);
            update_status();
        }
    for (Room *r = A.rooms; r; r = r->next)
        if (fw == WMWidgetXID(r->win))
            set_urgent(r->win, 0);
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

static void text_add(WMText *t, WMFont *f, WMColor *c, const char *s)
{
    WMSetTextDefaultFont(t, f);
    WMSetTextDefaultColor(t, c);
    WMAppendTextStream(t, s);
}

static void text_end(WMText *t)
{
    WMThawText(t);
    WMScrollText(t, 1 << 24);       /* clamps to the end of the text */
}

/* Begin a new line with a timestamp. WMText only honours a newline that is
 * followed by more text in the same call, so the break goes in front. */
static void stamp(WMText *t, uint64_t when)
{
    char ts[16];
    time_t tt = when ? (time_t)when : time(NULL);
    int started = WMGetHangedData(t) != NULL;
    strftime(ts, sizeof ts, started ? "\n%H:%M " : "%H:%M ", localtime(&tt));
    WMHangData(t, t);
    text_add(t, A.small, A.dark, ts);
}

static void chat_line(WMText *t, const char *nick, const char *text, int emote, int mine, uint64_t when)
{
    char buf[160];
    WMFreezeText(t);
    stamp(t, when);
    if (emote) {
        snprintf(buf, sizeof buf, "* %s ", nick);
        text_add(t, A.bold, A.navy, buf);
        text_add(t, A.font, A.navy, text);
    } else {
        snprintf(buf, sizeof buf, "%s: ", nick);
        text_add(t, A.bold, mine ? A.dark : A.blue, buf);
        text_add(t, A.font, A.black, text);
    }
    text_end(t);
}

static void text_note(WMText *t, const char *msg)
{
    WMFreezeText(t);
    stamp(t, 0);
    text_add(t, A.font, A.dark, msg);
    text_end(t);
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
    if (*s && need_conn()) {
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
    WMDrawString(A.scr, d, admin ? A.red : guest ? A.dark : A.black, f, r->pos.x + 22,
                 r->pos.y + (r->size.height - (int)WMFontHeight(f)) / 2, u->nick, strlen(u->nick));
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
    WMResizeWidget(p->in, w - 16, 24);
}

static void pm_close(WMWidget *w, void *data)
{
    (void)w;
    PM *p = data, **pp = &A.pms;
    while (*pp && *pp != p)
        pp = &(*pp)->next;
    if (*pp)
        *pp = p->next;
    WMRemoveNotificationObserver(p);
    WMDestroyWidget(p->win);
    free(p);
}

static void pm_send(void *self, WMNotification *n)
{
    PM *p = self;
    if ((long)WMGetNotificationClientData(n) != WMReturnTextMovement)
        return;
    char *s = field(p->in);
    if (*s && need_conn()) {
        if (!find_user(p->uid)) {
            WMRunAlertPanel(A.scr, p->win, "Kodiak", "That user is no longer connected.", "OK", NULL, NULL);
        } else {
            begin(T_PM_SEND);
            msg_u32(&rq, F_USER_ID, p->uid);
            msg_str(&rq, F_TEXT, s);
            submit(K_NONE, NULL, NULL, 0);
            chat_line(p->text, A.nick, s, 0, 1, 0);
            WMSetTextFieldText(p->in, "");
        }
    }
    wfree(s);
    WMSetFocusToWidget(p->in);
}

static PM *pm_open(uint32_t uid, const char *nick, int focus)
{
    PM *p;
    char title[160];
    for (p = A.pms; p; p = p->next)
        if (uid && p->uid == uid) {
            if (focus)
                XMapRaised(A.dpy, WMWidgetXID(p->win));
            return p;
        }
    p = calloc(1, sizeof *p);
    p->uid = uid;
    snprintf(p->nick, sizeof p->nick, "%s", nick);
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
    p->in = WMCreateTextField(p->win);
    WMAddNotificationObserver(pm_send, p, WMTextDidEndEditingNotification, p->in);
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
    char q[200];
    snprintf(q, sizeof q, "Disconnect %s from the server?", A.u[row].nick);
    if (WMRunAlertPanel(A.scr, A.win, "Disconnect user", q, "Cancel", "Disconnect", NULL) != WAPRAlternate)
        return;
    begin(T_KICK);
    msg_u32(&rq, F_USER_ID, A.u[row].id);
    submit(K_NONE, NULL, NULL, 0);
}

/* ------------------------------------------------------------ files */

static void show_path(void)
{
    char s[1100];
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
    snprintf(up, sizeof up, "%s", A.cwd);
    char *s = strrchr(up, '/');
    if (s)
        *s = 0;
    else
        up[0] = 0;
    reload_files(up);
}

/* Downloads wait in the transfer list and start two at a time, because a
 * ticket from the server is only good for a minute. */
static void queue_download(const char *remote, const char *local, const char *name, uint64_t size)
{
    for (int i = 0; i < A.nx; i++)
        if ((A.x[i]->state == XF_RUN || A.x[i]->state == XF_WAIT) && !strcmp(A.x[i]->local, local))
            return;
    Xfer *x = calloc(1, sizeof *x);
    x->id = ++A.next_xid;
    x->state = XF_WAIT;
    x->size = size;
    snprintf(x->remote, sizeof x->remote, "%s", remote);
    snprintf(x->local, sizeof x->local, "%s", local);
    snprintf(x->name, sizeof x->name, "%s", name);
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
        if (x->state != XF_WAIT || x->asked || x->upload)
            continue;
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

static void queue_changed(void)
{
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
    join_path(remote, sizeof remote, A.cwd, f->name);
    queue_download(remote, local, f->name, f->size);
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
    snprintf(w->remote, sizeof w->remote, "%s", remote);
    snprintf(w->local, sizeof w->local, "%s", local);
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
            queue_download(r, lp, shown, size);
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
    join_path(remote, sizeof remote, A.cwd, f->name);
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
        char p[1300];
        join_path(p, sizeof p, A.cwd, A.f[row].name);
        reload_files(p);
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
    WMSetFilePanelCanChooseDirectories(panel, False);
    WMSetFilePanelCanChooseFiles(panel, True);
    if (!WMRunModalFilePanelForDirectory(panel, A.win, getenv("HOME"), "Upload a file", NULL))
        return;
    char *path = WMGetFilePanelFileName(panel);
    struct stat sb;
    if (!path || stat(path, &sb) || !S_ISREG(sb.st_mode)) {
        WMRunAlertPanel(A.scr, A.win, "Upload", "Choose a regular file to upload.", "OK", NULL, NULL);
        if (path)
            wfree(path);
        return;
    }
    const char *name = strrchr(path, '/');
    name = name ? name + 1 : path;
    char remote[1300];
    join_path(remote, sizeof remote, A.cwd, name);
    begin(T_FILE_UPLOAD);
    msg_str(&rq, F_PATH, remote);
    msg_u64(&rq, F_SIZE, (uint64_t)sb.st_size);
    submit(K_UL, path, name, (uint64_t)sb.st_size);
    wfree(path);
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
    join_path(remote, sizeof remote, A.cwd, A.f[row].name);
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
    strftime(date, sizeof date, "%Y-%m-%d %H:%M", localtime(&t));
    int dw = WMWidthOfString(A.font, "0000-00-00 00:00", 16);
    int sw = WMWidthOfString(A.font, sz, strlen(sz));
    char name[264];
    fit(f->dir ? A.bold : A.font, f->name, name, sizeof name, w - 28 - dw - 110);
    WMDrawString(A.scr, d, A.black, f->dir ? A.bold : A.font, x + 26, ty, name, strlen(name));
    WMDrawString(A.scr, d, A.dark, A.font, x + w - dw - 18 - sw, ty, sz, strlen(sz));
    WMDrawString(A.scr, d, A.dark, A.font, x + w - dw - 8, ty, date, strlen(date));
}

/* ------------------------------------------------------------ news */

static void reload_news(void)
{
    if (!A.conn || !(A.perms & P_NEWS_READ))
        return;
    begin(T_NEWS_LIST);
    submit(K_NEWS, NULL, NULL, 0);
}

static void add_thread(Post *src, int n, Post *dst, int *nd, uint32_t parent, int depth)
{
    if (parent == 0) {                    /* newest threads first */
        for (int i = n - 1; i >= 0; i--)
            if (src[i].parent == 0) {
                dst[*nd] = src[i];
                dst[(*nd)++].depth = 0;
                add_thread(src, n, dst, nd, src[i].id, 1);
            }
    } else {                              /* replies oldest first */
        for (int i = 0; i < n; i++)
            if (src[i].parent == parent && depth < 30) {
                dst[*nd] = src[i];
                dst[(*nd)++].depth = depth;
                add_thread(src, n, dst, nd, src[i].id, depth + 1);
            }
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
    strftime(date, sizeof date, "%b %d %H:%M", localtime(&t));
    snprintf(who, sizeof who, "%s, %s", p->author, date);
    int ww = WMWidthOfString(A.small, who, strlen(who));
    int x = r->pos.x + 6 + p->depth * 14, y = r->pos.y + (r->size.height - (int)WMFontHeight(A.font)) / 2;
    if (p->depth) {
        GC gc = WMColorGC(A.dark);
        XDrawLine(A.dpy, d, gc, x - 8, r->pos.y + 2, x - 8, r->pos.y + r->size.height / 2);
        XDrawLine(A.dpy, d, gc, x - 8, r->pos.y + r->size.height / 2, x - 3, r->pos.y + r->size.height / 2);
    }
    WMDrawString(A.scr, d, A.black, p->depth ? A.font : A.bold, x, y, p->subject, strlen(p->subject));
    XFillRectangle(A.dpy, d, WMColorGC((state & WLDSSelected) ? A.white : A.gray),
                   r->pos.x + r->size.width - ww - 14, r->pos.y, ww + 14, r->size.height);
    WMDrawString(A.scr, d, A.dark, A.small, r->pos.x + r->size.width - ww - 8, y + 1, who, strlen(who));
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
        snprintf(s, sizeof s, "%s", A.p[row].subject);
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

static void add_xfer(const Msg *m, int upload, const char *local, const char *name, uint64_t size)
{
    size_t l;
    const uint8_t *tok = msg_get(m, F_TOKEN, &l);
    if (!tok || l != 16)
        return;
    Xfer *x = calloc(1, sizeof *x);
    x->id = ++A.next_xid;
    x->upload = upload;
    memcpy(x->token, tok, 16);
    memcpy(x->fp, conn_fingerprint(A.conn), 32);
    snprintf(x->host, sizeof x->host, "%s", A.host);
    x->port = A.port;
    snprintf(x->local, sizeof x->local, "%s", local);
    snprintf(x->name, sizeof x->name, "%s", name);
    snprintf(x->remote_dir, sizeof x->remote_dir, "%s", A.cwd);
    x->size = size;
    msg_get_u64(m, F_OFFSET, &x->offset);
    if (x->offset > size)
        x->offset = 0;
    x->notify_fd = A.xpipe[1];
    A.x = realloc(A.x, sizeof(Xfer *) * (A.nx + 1));
    A.x[A.nx++] = x;
    xfer_start(x);
    fill_xfers();
    update_status();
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

    WMColor *c = A.dark;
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
        done += A.x[i]->state == XF_DONE && A.x[i]->upload && !strcmp(A.x[i]->remote_dir, A.cwd);
    if (done != seen_done && A.conn)
        reload_files(A.cwd);
    seen_done = done;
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
    paint_user(r && index >= 0 && index < r->nm ? find_user(r->m[index]) : NULL, d, state, rc);
}

static void room_layout(void *self, WMNotification *n)
{
    (void)n;
    Room *r = self;
    int w = WMWidgetWidth(r->win), h = WMWidgetHeight(r->win);
    place(r->text, 8, 8, w - 24 - 130, h - 48);
    place(r->list, w - 138, 8, 130, h - 48);
    place(r->in, 8, h - 32, w - 16, 24);
}

static void room_destroy(Room *r)
{
    Room **pp = &A.rooms;
    while (*pp && *pp != r)
        pp = &(*pp)->next;
    if (*pp)
        *pp = r->next;
    WMRemoveNotificationObserver(r);
    WMDestroyWidget(r->win);
    free(r->m);
    free(r);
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
    if (*s && need_conn()) {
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

static Room *room_open(uint32_t id, const char *name)
{
    char title[100];
    Room *r = calloc(1, sizeof *r);
    r->id = id;
    snprintf(r->name, sizeof r->name, "%s", name);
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
    r->list = WMCreateList(r->win);
    WMSetListUserDrawProc(r->list, draw_member);
    WMSetListUserDrawItemHeight(r->list, 20);
    WMHangData(r->list, r);
    r->in = WMCreateTextField(r->win);
    WMAddNotificationObserver(room_send, r, WMTextDidEndEditingNotification, r->in);
    WMSetViewNotifySizeChanges(WMWidgetView(r->win), True);
    WMAddNotificationObserver(room_layout, r, WMViewSizeDidChangeNotification, WMWidgetView(r->win));
    room_layout(r, NULL);
    show_window(r->win);
    WMSetFocusToWidget(r->in);
    r->next = A.rooms;
    A.rooms = r;
    return r;
}

static void room_join(uint32_t id)
{
    Room *r = find_room(id);
    if (r) {
        XMapRaised(A.dpy, WMWidgetXID(r->win));
        return;
    }
    begin(T_ROOM_JOIN);
    msg_u32(&rq, F_ROOM_ID, id);
    submit(K_ROOMJOIN, NULL, NULL, 0);
}

static void got_room_join(const Msg *m)
{
    uint32_t id = 0;
    char *name = msg_dup_str(m, F_NAME);
    text_clean(name, 0);
    size_t pos = 0, l;
    uint16_t fid;
    const uint8_t *d;
    if (msg_get_u32(m, F_ROOM_ID, &id)) {
        Room *r = find_room(id);
        if (!r)
            r = room_open(id, name);
        r->nm = 0;
        while (msg_next(m, &pos, &fid, &d, &l))
            if (fid == F_USER_ID && l == 4) {
                r->m = realloc(r->m, sizeof(uint32_t) * (r->nm + 1));
                r->m[r->nm++] = rd32(d);
            }
        room_fill(r);
        char note[120];
        snprintf(note, sizeof note, "You joined %s. Close this window to leave.", r->name);
        text_note(r->text, note);
    }
    free(name);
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
            r->count = rd32(d + 4);
            memcpy(r->name, d + 8, l - 8 < sizeof r->name - 1 ? l - 8 : sizeof r->name - 1);
            text_clean(r->name, 0);
        }
    if (!A.rwin)
        return;
    int sel = WMGetListSelectedItemRow(A.rlist);
    WMClearList(A.rlist);
    for (int i = 0; i < A.nrl; i++) {
        char line[120];
        snprintf(line, sizeof line, "%s   (%u)", A.rl[i].name, A.rl[i].count);
        WMAddListItem(A.rlist, line);
    }
    if (sel >= 0 && sel < A.nrl)
        WMSelectListItem(A.rlist, sel);
}

static void rooms_join(WMWidget *w, void *d)
{
    (void)w; (void)d;
    int row = WMGetListSelectedItemRow(A.rlist);
    if (row >= 0 && row < A.nrl && need_conn())
        room_join(A.rl[row].id);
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
        begin(T_ROOM_CREATE);
        msg_str(&rq, F_NAME, name);
        submit(K_ROOMCREATE, NULL, NULL, 0);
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

/* Connect, and make sure the user trusts who answered. */
static Conn *open_trusted(const char *host, int port, WMWindow *owner)
{
    char err[300];
    for (int attempt = 0; attempt < 2; attempt++) {
        Conn *c = conn_open(host, port, err, sizeof err);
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
    char *addr = field(A.taddr), host[256];
    int port = K_TRACKER_PORT;
    snprintf(host, sizeof host, "%s", addr);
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
    int rc = conn_send(c, &b) || conn_read_frame(c, &store, &m);
    buf_free(&b);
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
    WMDrawString(A.scr, d, A.dark, A.small, r->pos.x + r->size.width - uw - 8, r->pos.y + 5, users, strlen(users));
    if (e->port == K_DEFAULT_PORT)
        snprintf(second, sizeof second, "%s   %s", e->host, e->desc);
    else
        snprintf(second, sizeof second, "%s:%d   %s", e->host, e->port, e->desc);
    fit(A.small, second, shown, sizeof shown, r->size.width - 16);
    WMDrawString(A.scr, d, A.dark, A.small, r->pos.x + 8, r->pos.y + 19, shown, strlen(shown));
}

static void tracker_close(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (A.twin) {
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
        snprintf(line, sizeof line, "%s%s", A.ac[i].name, (A.ac[i].perms & P_ACCOUNTS) ? "  (admin)" : "");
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
    WMSetLabelTextColor(label(A.awin, "Leave the password empty to keep the current one.", 266, 84, 262, A.small), A.dark);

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
    struct stat sb;
    WMOpenPanel *panel = WMGetOpenPanel(A.scr);
    WMSetFilePanelCanChooseDirectories(panel, False);
    WMSetFilePanelCanChooseFiles(panel, True);
    if (!WMRunModalFilePanelForDirectory(panel, A.pwin, getenv("HOME"), "Choose a picture", NULL))
        return;
    char *path = WMGetFilePanelFileName(panel);
    if (!path)
        return;
    RImage *img = NULL, *sq = NULL, *sm = NULL;
    if (stat(path, &sb) || !S_ISREG(sb.st_mode) || sb.st_size > 64 * 1024 * 1024)
        snprintf(msg, sizeof msg, "That is not a picture file Kodiak can use.");
    else if (!(img = RLoadImage(WMScreenRContext(A.scr), path, 0)))
        snprintf(msg, sizeof msg, "Could not read that picture: %s", RMessageForError(RErrorCode));
    else {
        int side = img->width < img->height ? img->width : img->height;
        sq = RGetSubImage(img, (img->width - side) / 2, (img->height - side) / 2, side, side);
        sm = sq ? RSmoothScaleImage(sq, AVATAR_SIZE, AVATAR_SIZE) : NULL;
        if (!sm)
            snprintf(msg, sizeof msg, "Could not scale that picture.");
    }
    if (sm) {
        int step = sm->format == RRGBAFormat ? 4 : 3;
        for (int i = 0; i < AVATAR_SIZE * AVATAR_SIZE; i++) {
            memcpy(A.ed_pic + i * 4, sm->data + i * step, 3);
            A.ed_pic[i * 4 + 3] = step == 4 ? sm->data[i * 4 + 3] : 255;
        }
        A.ed_has = 1;
        profile_preview();
    } else
        WMRunAlertPanel(A.scr, A.pwin, "Profile", msg, "OK", NULL, NULL);
    if (sm)
        RReleaseImage(sm);
    if (sq)
        RReleaseImage(sq);
    if (img)
        RReleaseImage(img);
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
        snprintf(A.nick, sizeof A.nick, "%s", nick);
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
    WMSetLabelTextColor(label(A.pwin, "Your own picture is shown instead of the icon.", 90, 122, 232, A.small), A.dark);
    place(button(A.pwin, "Save", profile_save), 232, 148, 86, 26);
    place(button(A.pwin, "Cancel", profile_close), 138, 148, 86, 26);
    show_window(A.pwin);
    profile_preview();
    WMSetFocusToWidget(A.pnick);
}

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
    fill_users();
}

static void got_files(const Msg *m, const char *path)
{
    size_t pos = 0, l;
    uint16_t id;
    const uint8_t *d;
    A.nf = 0;
    WMClearList(A.files);
    while (msg_next(m, &pos, &id, &d, &l)) {
        if (id != F_ENTRY || l < 18 || l - 17 > 255)
            continue;
        File f;
        memset(&f, 0, sizeof f);
        f.dir = d[0] == 1;
        f.size = rd64(d + 1);
        f.mtime = rd64(d + 9);
        memcpy(f.name, d + 17, l - 17);
        /* Never trust a name from the network as a path: no separators, no dot names. */
        if (strchr(f.name, '/') || f.name[0] == '.' || strlen(f.name) != l - 17)
            continue;
        char shown[256];
        memcpy(shown, f.name, sizeof shown);
        text_clean(shown, 0);
        if (strcmp(shown, f.name))
            continue;                   /* not valid text: not a name we will create on disk */
        A.f = realloc(A.f, sizeof(File) * (A.nf + 1));
        A.f[A.nf++] = f;
        WMAddListItem(A.files, f.name);
    }
    snprintf(A.cwd, sizeof A.cwd, "%s", path);
    show_path();
    WMSetButtonEnabled(A.bup, A.cwd[0] != 0);
}

static void got_news(const Msg *m)
{
    size_t pos = 0, l;
    uint16_t id;
    const uint8_t *d;
    Post *raw = NULL;
    int n = 0;
    while (msg_next(m, &pos, &id, &d, &l)) {
        if (id != F_POST || l < 18)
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
    strftime(date, sizeof date, "%A, %B %d %Y at %H:%M", localtime(&t));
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

static void on_reply(const Msg *m, Pending *p)
{
    if (m->type == T_ERROR) {
        char *t = msg_dup_str(m, F_TEXT);
        if (p->kind == K_DL) {                  /* shown on the transfer's own row instead */
            for (int i = 0; i < A.nx; i++)
                if (A.x[i]->id == (int)p->n && A.x[i]->state == XF_WAIT) {
                    snprintf(A.x[i]->err, sizeof A.x[i]->err, "%s", *t ? t : "refused by the server");
                    A.x[i]->state = XF_FAIL;
                }
            pump_queue();
            WMRedisplayWidget(A.xlist);
            update_status();
        } else if (p->kind == K_WALK)
            walk_reply(NULL, p->a, p->b, (int)p->n);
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
    case K_FILES: got_files(m, p->a); break;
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
            snprintf(x->host, sizeof x->host, "%s", A.host);
            x->port = A.port;
            msg_get_u64(m, F_SIZE, &x->size);
            msg_get_u64(m, F_OFFSET, &x->offset);
            if (x->offset > x->size)
                x->offset = 0;
            xfer_start(x);
        }
        update_status();
        break;
    case K_WALK: walk_reply(m, p->a, p->b, (int)p->n); break;
    case K_ROOMS: got_rooms(m); break;
    case K_ROOMJOIN: got_room_join(m); break;
    case K_ROOMCREATE: {
        uint32_t rid = 0;
        if (msg_get_u32(m, F_ROOM_ID, &rid))
            room_join(rid);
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
    case K_ACCTS: got_accounts(m); break;
    case K_RELOAD_ACCTS: accounts_reload(); break;
    case K_UL: add_xfer(m, 1, p->a, p->b, p->n); break;
    }
}

static void on_frame(const Msg *m, void *ud)
{
    (void)ud;
    if (m->txn) {
        for (int i = 0; i < 64; i++)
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
        d = msg_get(m, F_EMOTE, &l);
        int emote = d && l == 1 && d[0] == 1;
        Room *room = rid ? find_room(rid) : NULL;
        if (rid) {
            if (room) {
                chat_line(room->text, nick, text, emote, uid == A.myid, when);
                if (uid != A.myid && focus_window() != WMWidgetXID(room->win))
                    set_urgent(room->win, 1);
            }
            free(nick);
            free(text);
            break;
        }
        chat_line(A.chat, nick, text, emote, uid == A.myid, when);
        if (uid != A.myid && !(is_focused() && A.tab == TAB_CHAT))
            A.unread_chat++;
        free(nick);
        free(text);
        update_status();
        break;
    }
    case E_PM: {
        char *nick = msg_dup_str(m, F_NICK), *text = msg_dup_str(m, F_TEXT);
        text_clean(nick, 0);
        uint64_t when = 0;
        msg_get_u64(m, F_TIME, &when);
        PM *p = pm_open(uid, nick, 0);
        chat_line(p->text, nick, text, 0, 0, when);
        if (focus_window() != WMWidgetXID(p->win)) {
            if (!A.unread_pm)
                chat_note("Private message from %s. Double-click their name to open it.", nick);
            A.unread_pm++;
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
            if ((old = find_user(u.id))) {
                if (strcmp(old->nick, u.nick))
                    chat_note("%s is now known as %s", old->nick, u.nick);
                user_release(old);          /* their picture may have changed */
                *old = u;
                if (u.id == A.myid)
                    snprintf(A.nick, sizeof A.nick, "%s", u.nick);
            } else {
                A.u = realloc(A.u, sizeof(User) * (A.nu + 1));
                A.u[A.nu++] = u;
                chat_note("%s joined", u.nick);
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
                user_release(&A.u[i]);
                memmove(&A.u[i], &A.u[i + 1], sizeof(User) * (A.nu - i - 1));
                A.nu--;
                break;
            }
        fill_users();
        break;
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
        break;
    }
    case E_ROOM_CHANGE:
    case E_ROOM_CLOSED:
        if (A.rwin)
            rooms_refresh();
        break;
    case E_NEWS_POSTED:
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
        WMFreezeText(A.chat);
        stamp(A.chat, 0);
        text_add(A.chat, A.bold, A.red, "Server announcement: ");
        text_add(A.chat, A.bold, A.black, text);
        text_end(A.chat);
        free(text);
        break;
    }
    case E_KICKED: {
        char *text = msg_dup_str(m, F_TEXT);
        A.dead = 1;
        snprintf(A.dead_why, sizeof A.dead_why, "%s", *text ? text : "You were disconnected.");
        free(text);
        break;
    }
    }
}

static void reap(void)
{
    if (A.dead && A.conn) {
        char why[200];
        snprintf(why, sizeof why, "%s", A.dead_why);
        disconnect(NULL);
        alert("%s", why);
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
    WMDeleteInputHandler(A.in);
    A.in = NULL;
    conn_close(A.conn);
    A.conn = NULL;
    for (int i = 0; i < 64; i++)
        if (A.pend[i].txn) {
            free(A.pend[i].a);
            free(A.pend[i].b);
            A.pend[i].txn = 0;
        }
    /* User numbers mean nothing on the next connection, so an open message
     * window must not quietly start talking to whoever gets that number. */
    for (PM *p = A.pms; p; p = p->next)
        if (p->uid) {
            p->uid = 0;
            text_note(p->text, "Disconnected. This conversation has ended.");
        }
    while (A.rooms)
        room_destroy(A.rooms);
    rooms_close(NULL, NULL);
    accounts_close(NULL, NULL);
    A.nwalks = A.walking = 0;
    for (int i = 0; i < A.nx; i++)
        if (A.x[i]->state == XF_WAIT) {
            snprintf(A.x[i]->err, sizeof A.x[i]->err, "disconnected before it started");
            A.x[i]->state = XF_FAIL;
        }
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

static int do_connect(const char *host, int port, const char *login, const char *pass, const char *nick)
{
    WMWindow *owner = A.cwin ? A.cwin : A.win;
    disconnect(NULL);
    WMSetLabelText(A.status, "Connecting...");
    XFlush(A.dpy);
    Conn *c = open_trusted(host, port, owner);
    if (!c) {
        update_status();
        return 0;
    }
    Buf b = { 0 }, store = { 0 };
    Msg m;
    msg_begin(&b, T_LOGIN, 1);
    msg_u16(&b, F_VERSION, K_VERSION);
    msg_str(&b, F_LOGIN, login);
    msg_str(&b, F_PASSWORD, pass);
    msg_str(&b, F_NICK, nick);
    msg_u16(&b, F_ICON, A.has_pic ? ICON_CUSTOM : (uint16_t)A.icon);
    if (A.has_pic)
        msg_put(&b, F_AVATAR, A.pic, AVATAR_BYTES);
    msg_end(&b);
    int rc = conn_send(c, &b) || conn_read_frame(c, &store, &m);
    buf_free(&b);
    if (rc || m.type != (T_LOGIN | T_OK)) {
        char *t = rc ? strdup("The server closed the connection.") : msg_dup_str(&m, F_TEXT);
        WMRunAlertPanel(A.scr, owner, "Could not log in", *t ? t : "The server refused the login.", "OK", NULL, NULL);
        free(t);
        buf_free(&store);
        conn_close(c);
        update_status();
        return 0;
    }
    char *name = msg_dup_str(&m, F_SERVER_NAME), *motd = msg_dup_str(&m, F_MOTD), *mynick = msg_dup_str(&m, F_NICK);
    text_clean(name, 0);
    text_clean(motd, 0);
    text_clean(mynick, 0);
    msg_get_u32(&m, F_USER_ID, &A.myid);
    msg_get_u32(&m, F_PERMS, &A.perms);
    snprintf(A.server, sizeof A.server, "%s", *name ? name : host);
    snprintf(A.host, sizeof A.host, "%s", host);
    /* the server has the last word on the nickname (it keeps them unique) */
    snprintf(A.nick, sizeof A.nick, "%s", *mynick ? mynick : *nick ? nick : (*login ? login : "guest"));
    free(mynick);
    A.port = port;
    A.conn = c;
    A.txn = 1;
    A.dead = 0;
    A.last_ping = time(NULL);
    conn_set_nonblocking(c);
    A.in = WMAddInputHandler(conn_fd(c), WIReadMask, net_ready, NULL);

    WMFreezeText(A.chat);
    stamp(A.chat, 0);
    text_add(A.chat, A.bold, A.black, "Connected to ");
    text_add(A.chat, A.bold, A.blue, A.server);
    if (*motd) {
        stamp(A.chat, 0);
        text_add(A.chat, A.font, A.navy, motd);
    }
    text_end(A.chat);
    free(name);
    free(motd);
    buf_free(&store);

    WMSetButtonEnabled(A.bkick, (A.perms & P_KICK) != 0);
    WMSetButtonEnabled(A.bndel, (A.perms & P_NEWS_DELETE) != 0);
    WMSetButtonEnabled(A.bdel, (A.perms & P_DELETE) != 0);
    begin(T_USER_LIST);
    submit(K_USERS, NULL, NULL, 0);
    reload_files("");
    reload_news();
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
        WMDestroyWidget(A.cwin);
        A.cwin = NULL;
    }
}

static void connect_go(WMWidget *w, void *d)
{
    (void)w; (void)d;
    char *host = field(A.fhost), *port = field(A.fport), *login = field(A.flogin), *pass = field(A.fpass), *nick = field(A.fnick);
    int p = atoi(port);
    if (!*host) {
        WMRunAlertPanel(A.scr, A.cwin, "Connect", "Enter the server's address.", "OK", NULL, NULL);
    } else {
        if (p <= 0 || p > 65535)
            p = K_DEFAULT_PORT;
        WMSetUDStringForKey(A.ud, nick, "Nickname");
        WMSynchronizeUserDefaults(A.ud);
        if (do_connect(host, p, login, pass, nick))
            connect_close(NULL, NULL);
    }
    memset(pass, 0, strlen(pass));
    wfree(host); wfree(port); wfree(login); wfree(pass); wfree(nick);
}

static void bm_double(WMWidget *w, void *d)
{
    bm_select(w, d);
    char *login = field(A.flogin);
    if (!*login)                /* guest bookmarks connect straight away */
        connect_go(NULL, NULL);
    else
        WMSetFocusToWidget(A.fpass);
    wfree(login);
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
    WMResizeWidget(A.cwin, 484, 262);
    WMSetWindowCloseAction(A.cwin, connect_close, NULL);

    WMLabel *l = WMCreateLabel(A.cwin);
    WMSetLabelText(l, "Bookmarks");
    WMSetLabelFont(l, A.bold);
    WMMoveWidget(l, 12, 8);
    WMResizeWidget(l, 150, 18);
    A.bmlist = WMCreateList(A.cwin);
    WMMoveWidget(A.bmlist, 12, 28);
    WMResizeWidget(A.bmlist, 156, 188);
    WMSetListAction(A.bmlist, bm_select, NULL);
    WMSetListDoubleAction(A.bmlist, bm_double, NULL);
    WMButton *b = button(A.cwin, "Save", bm_save);
    WMMoveWidget(b, 12, 224);
    WMResizeWidget(b, 74, 26);
    b = button(A.cwin, "Remove", bm_remove);
    WMMoveWidget(b, 94, 224);
    WMResizeWidget(b, 74, 26);

    A.fname = row(A.cwin, "Name:", 28, "");
    A.fhost = row(A.cwin, "Address:", 58, "");
    A.fport = row(A.cwin, "Port:", 88, "10700");
    A.flogin = row(A.cwin, "Login:", 118, "");
    A.fpass = row(A.cwin, "Password:", 148, "");
    WMSetTextFieldSecure(A.fpass, True);
    A.fnick = row(A.cwin, "Nickname:", 178, nick ? nick : (getenv("USER") ? getenv("USER") : ""));
    l = WMCreateLabel(A.cwin);
    WMSetLabelText(l, "Leave Login empty to join as a guest.");
    WMSetLabelFont(l, A.small);
    WMSetLabelTextColor(l, A.dark);
    WMMoveWidget(l, 260, 204);
    WMResizeWidget(l, 214, 16);

    b = button(A.cwin, "Connect", connect_go);
    WMMoveWidget(b, 384, 224);
    WMResizeWidget(b, 86, 26);
    b = button(A.cwin, "Cancel", connect_close);
    WMMoveWidget(b, 290, 224);
    WMResizeWidget(b, 86, 26);
    b = button(A.cwin, "Find...", show_tracker);
    WMMoveWidget(b, 196, 224);
    WMResizeWidget(b, 86, 26);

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

static void quit(void)
{
    disconnect(NULL);
    unlink(A.status_path);
    exit(0);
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
       M_FIND, M_ROOMS, M_ACCOUNTS, M_TAB = 100 };

static void menu_action(void *data, int code, Time t)
{
    (void)code; (void)t;
    long what = (long)data;
    switch (what) {
    case M_ABOUT: about(); break;
    case M_CONNECT: show_connect(NULL, NULL); break;
    case M_DISCONNECT: disconnect(NULL); break;
    case M_NICK: show_profile(NULL, NULL); break;
    case M_FIND: show_tracker(NULL, NULL); break;
    case M_ROOMS: show_rooms(NULL, NULL); break;
    case M_ACCOUNTS: show_accounts(NULL, NULL); break;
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
    WMMenuAddItem(server, "Disconnect", menu_action, (void *)M_DISCONNECT, NULL, NULL);
    WMMenuAddItem(server, "Rooms...", menu_action, (void *)M_ROOMS, NULL, NULL);
    WMMenuAddItem(server, "Announcement...", menu_action, (void *)M_BROADCAST, NULL, NULL);
    WMMenuAddItem(server, "Accounts...", menu_action, (void *)M_ACCOUNTS, NULL, NULL);
    WMMenuAddSubmenu(menu, "Server", server);
    WMMenuAddItem(view, "Chat", menu_action, (void *)(long)(M_TAB + TAB_CHAT), NULL, NULL);
    WMMenuAddItem(view, "Files", menu_action, (void *)(long)(M_TAB + TAB_FILES), NULL, NULL);
    WMMenuAddItem(view, "News", menu_action, (void *)(long)(M_TAB + TAB_NEWS), NULL, NULL);
    WMMenuAddItem(view, "Transfers", menu_action, (void *)(long)(M_TAB + TAB_XFERS), NULL, NULL);
    WMMenuAddSubmenu(menu, "View", view);
    WMMenuAddItem(menu, "Profile...", menu_action, (void *)M_NICK, NULL, NULL);
    WMMenuAddItem(menu, "Download Folder...", menu_action, (void *)M_FOLDER, NULL, NULL);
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
    place(A.bfolder, cw - m - 140, ch - m - bh, 140, bh);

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
    WMSetLabelTextColor(A.status, A.dark);

    WMWidget *p = A.page[TAB_CHAT];
    A.chat = make_text(p);
    A.users = make_list(p, draw_user, 20);
    WMSetListDoubleAction(A.users, user_message, NULL);
    A.input = WMCreateTextField(p);
    WMAddNotificationObserver(input_done, NULL, WMTextDidEndEditingNotification, A.input);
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
    WMSetListDoubleAction(A.files, files_open, NULL);
    A.bdl = button(p, "Download", files_download);
    A.bul = button(p, "Upload...", files_upload);
    A.bmk = button(p, "New Folder...", files_mkdir);
    A.bdel = button(p, "Delete", files_delete);
    WMSetButtonEnabled(A.bdel, False);
    A.bfolder = button(p, "Download Folder...", files_folder);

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
    do_connect(a->host, a->port, "", "", a->nick);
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
        snprintf(hostbuf, sizeof hostbuf, "%s", host);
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

    const char *rt = getenv("XDG_RUNTIME_DIR");
    if (rt && *rt)
        snprintf(A.status_path, sizeof A.status_path, "%s/kodiak.status", rt);
    else
        snprintf(A.status_path, sizeof A.status_path, "/tmp/kodiak-%d.status", (int)getuid());

    if (pipe(A.xpipe) || pipe(A.sigpipe))
        return 1;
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
    WMAddPersistentTimerHandler(500, tick, NULL);

    if (!nick)
        nick = WMGetUDStringForKey(A.ud, "Nickname");
    if (!nick || !*nick)
        nick = getenv("USER") ? getenv("USER") : "";
    if (host && !*login) {
        /* connect once the window is on screen, so the text views lay out properly */
        static struct Auto au;
        snprintf(au.host, sizeof au.host, "%s", host);
        snprintf(au.nick, sizeof au.nick, "%s", nick);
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
        if (!A.wmapp || !WMProcessEvent(A.wmapp, &ev))
            WMHandleEvent(&ev);
    }
}
