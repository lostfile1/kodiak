/*
 * wmkodiak: a 64x64 dockapp for Window Maker's dock or clip.
 *
 * Shows what the Kodiak client is doing: online or not, users on the
 * server, unread messages, running transfers and their progress.
 * Double-click it to bring Kodiak forward, or to start it.
 *
 * Plain Xlib, no other libraries. It reads the small status files that
 * running clients keep up to date.
 */
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <signal.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/select.h>
#include <sys/types.h>

static const unsigned char font[][7] = {
    /* 0-9 */
    {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}, {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E},
    {0x0E,0x11,0x01,0x02,0x04,0x08,0x1F}, {0x1F,0x02,0x04,0x02,0x01,0x11,0x0E},
    {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}, {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E},
    {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}, {0x1F,0x01,0x02,0x04,0x08,0x08,0x08},
    {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}, {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C},
    /* A-Z */
    {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}, {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E},
    {0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}, {0x1C,0x12,0x11,0x11,0x11,0x12,0x1C},
    {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}, {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10},
    {0x0E,0x11,0x10,0x17,0x11,0x11,0x0F}, {0x11,0x11,0x11,0x1F,0x11,0x11,0x11},
    {0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}, {0x07,0x02,0x02,0x02,0x02,0x12,0x0C},
    {0x11,0x12,0x14,0x18,0x14,0x12,0x11}, {0x10,0x10,0x10,0x10,0x10,0x10,0x1F},
    {0x11,0x1B,0x15,0x15,0x11,0x11,0x11}, {0x11,0x11,0x19,0x15,0x13,0x11,0x11},
    {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}, {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10},
    {0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}, {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11},
    {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}, {0x1F,0x04,0x04,0x04,0x04,0x04,0x04},
    {0x11,0x11,0x11,0x11,0x11,0x11,0x0E}, {0x11,0x11,0x11,0x11,0x11,0x0A,0x04},
    {0x11,0x11,0x11,0x15,0x15,0x15,0x0A}, {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11},
    {0x11,0x11,0x11,0x0A,0x04,0x04,0x04}, {0x1F,0x01,0x02,0x04,0x08,0x10,0x1F},
    /* % - */
    {0x18,0x19,0x02,0x04,0x08,0x13,0x03}, {0x00,0x00,0x00,0x1F,0x00,0x00,0x00},
};

static Display *dpy;
static Window win, iconwin;
static Pixmap buf;
static GC gc;
static unsigned long c_bg, c_face, c_hi, c_lo, c_dim, c_text, c_green, c_amber, c_red, c_blue, c_off;

static struct { int pid, connected, users, unread, transfers, progress, running; } st, shown;
static int most;

static unsigned long color(const char *name)
{
    XColor c, exact;
    if (XAllocNamedColor(dpy, DefaultColormap(dpy, DefaultScreen(dpy)), name, &c, &exact))
        return c.pixel;
    return WhitePixel(dpy, DefaultScreen(dpy));
}

static int glyph(char ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'A' && ch <= 'Z') return 10 + ch - 'A';
    if (ch == '%') return 36;
    if (ch == '-') return 37;
    return -1;
}

static void text(int x, int y, const char *s, unsigned long col)
{
    XSetForeground(dpy, gc, col);
    for (; *s; s++, x += 6) {
        int g = glyph(*s);
        if (g < 0)
            continue;
        for (int r = 0; r < 7; r++)
            for (int b = 0; b < 5; b++)
                if (font[g][r] & (0x10 >> b))
                    XDrawPoint(dpy, buf, gc, x + b, y + r);
    }
}

static void row(int y, const char *label, int value, unsigned long col)
{
    char n[16];
    snprintf(n, sizeof n, "%d", value > 9999 ? 9999 : value < 0 ? 0 : value);
    text(8, y, label, c_dim);
    text(57 - 6 * (int)strlen(n), y, n, col);
}

static void draw(void)
{
    XSetForeground(dpy, gc, c_bg);
    XFillRectangle(dpy, buf, gc, 0, 0, 64, 64);
    /* sunken display, the classic dockapp look */
    XSetForeground(dpy, gc, c_face);
    XFillRectangle(dpy, buf, gc, 4, 4, 56, 56);
    XSetForeground(dpy, gc, c_lo);
    XDrawLine(dpy, buf, gc, 3, 3, 60, 3);
    XDrawLine(dpy, buf, gc, 3, 3, 3, 60);
    XSetForeground(dpy, gc, c_hi);
    XDrawLine(dpy, buf, gc, 60, 4, 60, 60);
    XDrawLine(dpy, buf, gc, 4, 60, 60, 60);

    unsigned long lamp = !st.running ? c_off : st.connected ? c_green : c_amber;
    XSetForeground(dpy, gc, lamp);
    XFillArc(dpy, buf, gc, 7, 8, 7, 7, 0, 360 * 64);
    text(17, 8, !st.running ? "KODIAK" : st.connected ? "ONLINE" : "OFFLINE", st.running && st.connected ? c_text : c_dim);
    XSetForeground(dpy, gc, c_lo);
    XDrawLine(dpy, buf, gc, 7, 18, 56, 18);

    row(22, "USR", st.connected ? st.users : 0, st.connected ? c_text : c_dim);
    row(32, "MSG", st.unread, st.unread ? c_red : c_dim);
    row(42, "XFR", st.transfers, st.transfers ? c_blue : c_dim);

    XSetForeground(dpy, gc, c_lo);
    XFillRectangle(dpy, buf, gc, 8, 52, 48, 5);
    if (st.transfers) {
        XSetForeground(dpy, gc, c_blue);
        XFillRectangle(dpy, buf, gc, 8, 52, 48 * st.progress / 100, 5);
    }
    XCopyArea(dpy, buf, iconwin, gc, 0, 0, 64, 64, 0, 0);
    XCopyArea(dpy, buf, win, gc, 0, 0, 64, 64, 0, 0);
    XFlush(dpy);
}

/* Every running Kodiak (there is one per server) keeps a small file:
 * $XDG_RUNTIME_DIR/kodiak.PID.status, or /tmp/kodiak-UID.PID.status. The
 * tile shows them all together. */
static void read_one(const char *path)
{
    char line[128];
    int pid = 0, v, connected = 0, users = 0, unread = 0, transfers = 0, progress = 0;
    struct stat sb;
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return;
    if (fstat(fd, &sb) || !S_ISREG(sb.st_mode) || sb.st_uid != getuid()) {      /* only our own are believed */
        close(fd);
        return;
    }
    FILE *f = fdopen(fd, "r");
    while (f && fgets(line, sizeof line, f)) {
        if (sscanf(line, "pid=%d", &v) == 1) pid = v;
        else if (sscanf(line, "connected=%d", &v) == 1) connected = v;
        else if (sscanf(line, "users=%d", &v) == 1) users = v;
        else if (sscanf(line, "unread=%d", &v) == 1) unread = v;
        else if (sscanf(line, "transfers=%d", &v) == 1) transfers = v;
        else if (sscanf(line, "progress=%d", &v) == 1) progress = v < 0 ? 0 : v > 100 ? 100 : v;
    }
    if (f)
        fclose(f);
    if (pid < 2 || kill(pid, 0)) {
        unlink(path);                           /* left behind by one that did not end properly */
        return;
    }
    if (!st.running || unread > most) {         /* a double click brings up the one with the most news */
        st.pid = pid;
        most = unread;
    }
    st.running = 1;
    st.connected |= connected;
    st.users += users;
    st.unread += unread;
    if (transfers) {
        st.progress = (st.progress * st.transfers + progress * transfers) / (st.transfers + transfers);
        st.transfers += transfers;
    }
}

static void read_status(void)
{
    const char *rt = getenv("XDG_RUNTIME_DIR"), *dir = rt && *rt ? rt : "/tmp";
    char start[40], path[600];
    struct dirent *e;
    if (rt && *rt)
        snprintf(start, sizeof start, "kodiak.");
    else
        snprintf(start, sizeof start, "kodiak-%d.", (int)getuid());
    memset(&st, 0, sizeof st);
    most = -1;
    DIR *d = opendir(dir);
    while (d && (e = readdir(d))) {
        size_t n = strlen(e->d_name);
        if (n > 7 && !strncmp(e->d_name, start, strlen(start)) && !strcmp(e->d_name + n - 7, ".status")) {
            snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
            read_one(path);
        }
    }
    if (d)
        closedir(d);
}

/* Only one tile per session: a second copy leaves quietly. */
static int already_running(void)
{
    char path[300], comm[64] = "", proc[64];
    const char *rt = getenv("XDG_RUNTIME_DIR");
    int pid = 0;
    if (rt && *rt)
        snprintf(path, sizeof path, "%s/wmkodiak.pid", rt);
    else
        snprintf(path, sizeof path, "/tmp/wmkodiak-%d.pid", (int)getuid());
    FILE *f = fopen(path, "r");
    if (f) {
        if (fscanf(f, "%d", &pid) != 1)
            pid = 0;
        fclose(f);
    }
    if (pid > 1 && pid != (int)getpid() && kill(pid, 0) == 0) {
        snprintf(proc, sizeof proc, "/proc/%d/comm", pid);
        if ((f = fopen(proc, "r"))) {
            if (!fgets(comm, sizeof comm, f))
                comm[0] = 0;
            fclose(f);
        }
        if (!strncmp(comm, "wmkodiak", 8))
            return 1;
    }
    if ((f = fopen(path, "w"))) {
        fprintf(f, "%d\n", (int)getpid());
        fclose(f);
    }
    return 0;
}

static void activate(void)
{
    read_status();
    if (st.running) {
        kill(st.pid, SIGUSR1);          /* Kodiak raises its window */
        return;
    }
    if (fork() == 0) {
        /* look next to this program first (installed, or the source tree), then in PATH */
        char exe[1024], path[1100];
        ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
        setsid();
        if (n > 0) {
            exe[n] = 0;
            char *slash = strrchr(exe, '/');
            if (slash) {
                *slash = 0;
                snprintf(path, sizeof path, "%s/kodiak", exe);
                execl(path, "kodiak", (char *)NULL);
                snprintf(path, sizeof path, "%s/../client/kodiak", exe);
                execl(path, "kodiak", (char *)NULL);
            }
        }
        execlp("kodiak", "kodiak", (char *)NULL);
        _exit(127);
    }
}

int main(int argc, char **argv)
{
    if (argc > 1) {
        puts("wmkodiak - Kodiak status dockapp for Window Maker\n"
             "Drag it into the dock or clip. Double-click to show or start Kodiak.");
        return 0;
    }
    dpy = XOpenDisplay(NULL);
    if (!dpy) {
        fprintf(stderr, "wmkodiak: cannot open the X display\n");
        return 1;
    }
    if (already_running()) {
        XCloseDisplay(dpy);
        return 0;
    }
    signal(SIGCHLD, SIG_IGN);
    int scr = DefaultScreen(dpy);
    Window root = RootWindow(dpy, scr);
    win = XCreateSimpleWindow(dpy, root, 0, 0, 64, 64, 0, 0, 0);
    iconwin = XCreateSimpleWindow(dpy, win, 0, 0, 64, 64, 0, 0, 0);

    XClassHint ch = { "wmkodiak", "DockApp" };
    XSetClassHint(dpy, win, &ch);
    XSetClassHint(dpy, iconwin, &ch);
    XStoreName(dpy, win, "wmkodiak");
    XSetCommand(dpy, win, argv, argc);
    XWMHints h;
    memset(&h, 0, sizeof h);
    h.flags = StateHint | IconWindowHint | WindowGroupHint;
    h.initial_state = WithdrawnState;       /* this is what makes it a dockapp */
    h.icon_window = iconwin;
    h.window_group = win;
    XSetWMHints(dpy, win, &h);
    XSizeHints sh;
    memset(&sh, 0, sizeof sh);
    sh.flags = PSize | PMinSize | PMaxSize;
    sh.width = sh.min_width = sh.max_width = 64;
    sh.height = sh.min_height = sh.max_height = 64;
    XSetWMNormalHints(dpy, win, &sh);
    Atom del = XInternAtom(dpy, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(dpy, win, &del, 1);

    buf = XCreatePixmap(dpy, root, 64, 64, DefaultDepth(dpy, scr));
    gc = XCreateGC(dpy, buf, 0, NULL);
    c_bg = color("#aeaaae");  c_face = color("#10161f"); c_hi = color("#ffffff"); c_lo = color("#2a3340");
    c_dim = color("#5f7a96"); c_text = color("#cfe6ff"); c_green = color("#46dc6e"); c_amber = color("#ffbe28");
    c_red = color("#ff5a52"); c_blue = color("#5aa0ff"); c_off = color("#3a4350");

    XSelectInput(dpy, win, ExposureMask | ButtonPressMask | StructureNotifyMask);
    XSelectInput(dpy, iconwin, ExposureMask | ButtonPressMask | StructureNotifyMask);
    XMapWindow(dpy, win);

    read_status();
    shown = st;
    draw();
    Time last_click = 0;
    for (;;) {
        while (XPending(dpy)) {
            XEvent ev;
            XNextEvent(dpy, &ev);
            if (ev.type == Expose && ev.xexpose.count == 0)
                draw();
            else if (ev.type == ButtonPress && ev.xbutton.button == Button1) {
                if (ev.xbutton.time - last_click < 400)
                    activate();
                last_click = ev.xbutton.time;
            } else if (ev.type == ClientMessage && (Atom)ev.xclient.data.l[0] == del)
                return 0;
            else if (ev.type == DestroyNotify)
                return 0;
        }
        fd_set fds;
        struct timeval tv = { 1, 0 };
        FD_ZERO(&fds);
        FD_SET(ConnectionNumber(dpy), &fds);
        select(ConnectionNumber(dpy) + 1, &fds, NULL, NULL, &tv);
        read_status();
        if (memcmp(&st, &shown, sizeof st)) {
            shown = st;
            draw();
        }
    }
}
