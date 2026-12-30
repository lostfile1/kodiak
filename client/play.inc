/* play.inc - part of main.c (included there, not compiled by itself).
 *
 * The whiteboard of a room, and games between two people. */

/* ------------------------------------------------------------ something to draw on */

typedef struct Canvas {
    WMFrame *f;
    Pixmap pm;
    GC gc;
    int w, h;
    void (*mouse)(void *data, int what, int x, int y);      /* what: 0 pressed, 1 moved while pressed, 2 released */
    void *data;
} Canvas;

static void canvas_show(Canvas *c)
{
    XCopyArea(A.dpy, c->pm, WMWidgetXID(c->f), c->gc, 0, 0, (unsigned)c->w, (unsigned)c->h, 0, 0);
}

static void canvas_event(XEvent *ev, void *data)
{
    Canvas *c = data;
    if (ev->type == Expose)
        canvas_show(c);
    else if (ev->type == ButtonPress && ev->xbutton.button == 1)
        c->mouse(c->data, 0, ev->xbutton.x, ev->xbutton.y);
    else if (ev->type == MotionNotify && (ev->xmotion.state & Button1Mask))
        c->mouse(c->data, 1, ev->xmotion.x, ev->xmotion.y);
    else if (ev->type == ButtonRelease && ev->xbutton.button == 1)
        c->mouse(c->data, 2, ev->xbutton.x, ev->xbutton.y);
}

static void canvas_new(Canvas *c, WMWidget *parent, int x, int y, int w, int h, void (*mouse)(void *, int, int, int), void *data)
{
    c->f = WMCreateFrame(parent);
    WMSetFrameRelief(c->f, WRFlat);
    place(c->f, x, y, w, h);
    c->w = w;
    c->h = h;
    c->mouse = mouse;
    c->data = data;
    c->pm = XCreatePixmap(A.dpy, DefaultRootWindow(A.dpy), (unsigned)w, (unsigned)h, (unsigned)WMScreenDepth(A.scr));
    c->gc = XCreateGC(A.dpy, c->pm, 0, NULL);
    WMCreateEventHandler(WMWidgetView(c->f), ExposureMask | ButtonPressMask | ButtonReleaseMask | PointerMotionMask | ButtonMotionMask, canvas_event, c);
}

/* After its window has been destroyed. */
static void canvas_free(Canvas *c)
{
    if (c->pm) {
        XFreePixmap(A.dpy, c->pm);
        XFreeGC(A.dpy, c->gc);
        c->pm = 0;
    }
}

static void box(Canvas *c, unsigned long col, int x, int y, int w, int h)
{
    XSetForeground(A.dpy, c->gc, col);
    XFillRectangle(A.dpy, c->pm, c->gc, x, y, (unsigned)w, (unsigned)h);
}

static void disc(Canvas *c, unsigned long col, int x, int y, int d)
{
    XSetForeground(A.dpy, c->gc, col);
    XFillArc(A.dpy, c->pm, c->gc, x, y, (unsigned)d, (unsigned)d, 0, 360 * 64);
}

/* ------------------------------------------------------------ the whiteboard */

static struct {
    WMWindow *win;
    Canvas c, pal;
    uint32_t room;
    int color, width;
    uint8_t stroke[2 + 4 * 512];                /* being drawn, as it will be sent */
    int len;
    WMButton *wipe, *play;
    WMLabel *say;
    char word[60];                              /* drawing game: what we are to draw */
    uint32_t drawer;                            /* whose turn it is, 0 when no game is on */
    uint32_t groom;                             /* the room it is played in */
    double ends;
    int shown;
} BD;

static void guess_show(void);

static unsigned long board_color(int i)
{
    static const uint8_t rgb[8][3] = { { 0x20, 0x20, 0x24 }, { 0xd0, 0x30, 0x30 }, { 0x2a, 0x64, 0xc8 }, { 0x24, 0x90, 0x48 },
                                       { 0xe8, 0x9a, 0x20 }, { 0x8a, 0x48, 0xb0 }, { 0x8a, 0x5a, 0x38 }, { 0xff, 0xff, 0xff } };
    return px(rgb[i & 7][0], rgb[i & 7][1], rgb[i & 7][2]);
}

static void stroke_draw(const uint8_t *s, size_t l)
{
    XPoint p[512];
    int n = 0;
    if (l < 6 || (l - 2) % 4 || l > sizeof BD.stroke)
        return;
    int w = s[1] < 1 ? 1 : s[1] > 20 ? 20 : s[1];
    for (size_t i = 2; i + 3 < l; i += 4)
        p[n++] = (XPoint){ (short)rd16(s + i), (short)rd16(s + i + 2) };
    XSetForeground(A.dpy, BD.c.gc, board_color(s[0]));
    XSetLineAttributes(A.dpy, BD.c.gc, (unsigned)w, LineSolid, CapRound, JoinRound);
    if (n > 1)
        XDrawLines(A.dpy, BD.c.pm, BD.c.gc, p, n, CoordModeOrigin);
    else
        XFillArc(A.dpy, BD.c.pm, BD.c.gc, p[0].x - w / 2, p[0].y - w / 2, (unsigned)w, (unsigned)w, 0, 360 * 64);
}

static void board_blank(void)
{
    box(&BD.c, board_color(7), 0, 0, BOARD_W, BOARD_H);
}

static void board_flush(void)
{
    if (BD.len >= 6 && A.conn) {
        begin(T_DRAW);
        msg_u32(&rq, F_ROOM_ID, BD.room);
        msg_put(&rq, F_STROKE, BD.stroke, (size_t)BD.len);
        submit(K_NONE, NULL, NULL, 0);
    }
}

static void board_mouse(void *data, int what, int x, int y)
{
    static double began;
    (void)data;
    x = x < 0 ? 0 : x >= BOARD_W ? BOARD_W - 1 : x;
    y = y < 0 ? 0 : y >= BOARD_H ? BOARD_H - 1 : y;
    uint8_t p[4] = { (uint8_t)(x >> 8), (uint8_t)x, (uint8_t)(y >> 8), (uint8_t)y };
    if (what == 0) {
        BD.stroke[0] = (uint8_t)BD.color;
        BD.stroke[1] = (uint8_t)BD.width;
        BD.len = 2;
        began = now_s();
    }
    if (!BD.len || !A.conn)
        return;
    if (BD.drawer && BD.groom == BD.room && !(BD.drawer == A.myid && BD.word[0])) {
        BD.len = 0;                             /* someone else's turn */
        return;
    }
    if (what < 2 && (BD.len == 2 || memcmp(BD.stroke + BD.len - 4, p, 4))) {
        memcpy(BD.stroke + BD.len, p, 4);
        BD.len += 4;
        uint8_t seg[10] = { BD.stroke[0], BD.stroke[1] };       /* only the newest bit needs drawing */
        int from = BD.len >= 10 ? BD.len - 8 : BD.len - 4;
        memcpy(seg + 2, BD.stroke + from, (size_t)(BD.len - from));
        stroke_draw(seg, (size_t)(2 + BD.len - from));
        canvas_show(&BD.c);
    }
    if (what == 2) {
        board_flush();
        BD.len = 0;
    } else if (BD.len > 1800 || (now_s() - began > 0.25 && BD.len > 6)) {
        board_flush();                          /* others see a long line grow; it carries on from its last point */
        memmove(BD.stroke + 2, BD.stroke + BD.len - 4, 4);
        BD.len = 6;
        began = now_s();
    }
}

static void palette_draw(void)
{
    static const int width[3] = { 2, 5, 12 };
    box(&BD.pal, px(0xae, 0xaa, 0xae), 0, 0, BD.pal.w, BD.pal.h);
    for (int i = 0; i < 8; i++) {
        if (i == BD.color)
            box(&BD.pal, px(0, 0, 0), i * 30, 0, 28, 26);
        box(&BD.pal, board_color(i), i * 30 + 3, 3, 22, 20);
    }
    for (int i = 0; i < 3; i++) {
        if (width[i] == BD.width)
            box(&BD.pal, px(0xff, 0xff, 0xff), 256 + i * 30, 0, 28, 26);
        disc(&BD.pal, px(0x20, 0x20, 0x24), 256 + i * 30 + 14 - width[i] / 2 - 1, 13 - width[i] / 2 - 1, width[i] + 2);
    }
    canvas_show(&BD.pal);
}

static void palette_mouse(void *data, int what, int x, int y)
{
    static const int width[3] = { 2, 5, 12 };
    (void)data; (void)y;
    if (what)
        return;
    if (x < 240)
        BD.color = x / 30;
    else if (x >= 256 && x < 346)
        BD.width = width[(x - 256) / 30];
    palette_draw();
}

static void board_close(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (BD.win) {
        WMDestroyWidget(BD.win);
        BD.win = NULL;
        canvas_free(&BD.c);
        canvas_free(&BD.pal);
    }
    BD.room = 0;
}

/* We are no longer in that room. */
static void board_left(uint32_t room)
{
    if (BD.groom == room)
        BD.drawer = 0;
    if (BD.win && BD.room == room)
        board_close(NULL, NULL);
}

static void board_wipe(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (!need_conn())
        return;
    begin(T_DRAW_CLEAR);
    msg_u32(&rq, F_ROOM_ID, BD.room);
    submit(K_NONE, NULL, NULL, 0);
}

/* The line under the whiteboard: how the drawing game stands. */
static void guess_show(void)
{
    char s[200] = "";
    int left = (int)(BD.ends - now_s() + 0.5);
    if (!BD.win)
        return;
    int here = BD.groom == BD.room && BD.drawer;
    User *u = here ? find_user(BD.drawer) : NULL;
    left = left < 0 ? 0 : left;
    if (here && BD.drawer == A.myid && BD.word[0])
        snprintf(s, sizeof s, "Draw this, without letters: %s   (%d s)", BD.word, left);
    else if (here && left)
        snprintf(s, sizeof s, "%.40s is drawing. Say what it is in the room.   (%d s)", u ? u->nick : "Someone", left);
    WMSetLabelText(BD.say, s);
    WMSetButtonText(BD.play, here ? "Stop" : "Play...");
    Room *r = find_room(BD.room);
    WMSetButtonEnabled(BD.wipe, r && (runs_room(r) || (here && BD.drawer == A.myid)));
}

static void guess_tick(void)
{
    int left = (int)(BD.ends - now_s());
    if (BD.win && BD.drawer && left != BD.shown) {
        BD.shown = left;
        guess_show();
    }
}

static void guess_button(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (!need_conn())
        return;
    int on = BD.drawer && BD.groom == BD.room;
    if (!on && WMRunAlertPanel(A.scr, BD.win, "Draw and Guess", "Everyone in the room draws in turn; the others type what they think it is in the room. Start a game?", "Start", "Cancel", NULL) != WAPRDefault)
        return;
    if (!BD.win || !A.conn)
        return;
    begin(T_GUESS);
    msg_u32(&rq, F_ROOM_ID, BD.room);
    if (on)
        msg_u8(&rq, F_KIND, 0);
    submit(K_NONE, NULL, NULL, 0);
}

static void got_guess(const Msg *m, uint32_t uid)
{
    uint32_t rid = 0, left = 0;
    size_t l;
    const uint8_t *k = msg_get(m, F_KIND, &l);
    char *text = msg_dup_str(m, F_TEXT), *word = msg_dup_str(m, F_BODY), note[200];
    int kind = k && l == 1 ? k[0] : 0;
    msg_get_u32(m, F_ROOM_ID, &rid);
    msg_get_u32(m, F_COUNT, &left);
    text_clean(text, 0);
    text_clean(word, 0);
    Room *r = find_room(rid);
    if (r) {
        text_note(r->text, text);
        BD.groom = rid;
        BD.drawer = kind == 3 ? 0 : uid;
        BD.ends = kind == 4 ? 0 : now_s() + (left > 600 ? 600 : left);
        if (kind != 2)
            BD.word[0] = 0;
        if (kind == 1 && uid == A.myid && *word) {
            copy_str(BD.word, sizeof BD.word, word);
            snprintf(note, sizeof note, "Your turn. Draw this on the whiteboard: %.50s", word);
            text_note(r->text, note);
            show_board(r);
            play_named("mention");
        }
        guess_show();
    }
    free(text);
    free(word);
}

static void show_board(Room *r)
{
    char title[120];
    if (BD.win && BD.room == r->id) {
        XMapRaised(A.dpy, WMWidgetXID(BD.win));
        return;
    }
    board_close(NULL, NULL);
    BD.room = r->id;
    BD.len = 0;
    if (!BD.width)
        BD.width = 5;
    BD.win = WMCreateWindowWithStyle(A.scr, "whiteboard", WMTitledWindowMask | WMClosableWindowMask | WMMiniaturizableWindowMask);
    snprintf(title, sizeof title, "Whiteboard - %s", r->name);
    WMSetWindowTitle(BD.win, title);
    WMResizeWidget(BD.win, BOARD_W + 16, BOARD_H + 74);
    WMSetWindowCloseAction(BD.win, board_close, NULL);
    canvas_new(&BD.c, BD.win, 8, 8, BOARD_W, BOARD_H, board_mouse, NULL);
    canvas_new(&BD.pal, BD.win, 8, BOARD_H + 16, 350, 26, palette_mouse, NULL);
    BD.wipe = button(BD.win, "Wipe", board_wipe);
    place(BD.wipe, BOARD_W - 78, BOARD_H + 16, 86, 26);
    WMSetButtonEnabled(BD.wipe, runs_room(r));
    BD.play = button(BD.win, "Play...", guess_button);
    place(BD.play, BOARD_W - 170, BOARD_H + 16, 86, 26);
    BD.say = label(BD.win, "", 8, BOARD_H + 48, BOARD_W, NULL);
    guess_show();
    board_blank();
    show_window(BD.win);
    palette_draw();
    begin(T_DRAW_GET);
    msg_u32(&rq, F_ROOM_ID, r->id);
    submit(K_BOARD, NULL, NULL, r->id);
}

static void show_board_btn(WMWidget *w, void *d)
{
    (void)w;
    show_board(d);
}

/* Everything drawn before we opened it. */
static void got_board(const Msg *m, uint32_t room)
{
    size_t pos = 0, l;
    uint16_t id;
    const uint8_t *d;
    if (!BD.win || BD.room != room)
        return;
    board_blank();
    while (msg_next(m, &pos, &id, &d, &l))
        if (id == F_STROKE)
            stroke_draw(d, l);
    canvas_show(&BD.c);
}

static void got_stroke(const Msg *m, uint32_t uid)
{
    uint32_t rid = 0;
    size_t l;
    const uint8_t *d = msg_get(m, F_STROKE, &l);
    msg_get_u32(m, F_ROOM_ID, &rid);
    Room *r = find_room(rid);
    if (!r || !d || ignored_id(uid))
        return;
    if (BD.win && BD.room == rid) {
        stroke_draw(d, l);
        canvas_show(&BD.c);
    } else if (now_s() - r->drew_at > 120) {
        char note[160];
        User *u = find_user(uid);
        r->drew_at = now_s();
        snprintf(note, sizeof note, "%s is drawing on the whiteboard. Press Draw... to see it.", u ? u->nick : "Someone");
        text_note(r->text, note);
    }
}

static void got_wipe(const Msg *m, uint32_t uid)
{
    uint32_t rid = 0;
    char note[160];
    msg_get_u32(m, F_ROOM_ID, &rid);
    Room *r = find_room(rid);
    User *u = find_user(uid);
    if (!r)
        return;
    uint32_t why = 0;
    msg_get_u32(m, F_FLAGS, &why);
    if (!why) {                                 /* 1: a turn of the drawing game begins or ends */
        snprintf(note, sizeof note, "%s wiped the whiteboard.", u ? u->nick : "Someone");
        text_note(r->text, note);
    }
    if (BD.win && BD.room == rid) {
        BD.len = 0;
        board_blank();
        canvas_show(&BD.c);
    }
}

/* ------------------------------------------------------------ games */

enum { GAME_CHESS, GAME_CHECKERS, GAME_SHIPS, GAME_GO, GAME_FOUR, GAMES };
enum { GS_OFFERED, GS_ASKED, GS_ON, GS_OVER };  /* we offered; they offered; playing; finished */
static const char *GAME_NAME[GAMES] = { "chess", "checkers", "Battleship", "Go", "Connect Four" }, *GAME_WORD[GAMES] = { "chess", "checkers", "ships", "go", "four" };

typedef struct Game {
    int kind, state, black;                     /* black: we play Black (in Battleship: they shoot first) */
    char id[12];                                /* tells apart games with the same person */
    uint32_t uid;
    char nick[100];
    Chess ch;
    Checkers ck;
    Go go;
    Four four;
    int sel, from, to;                          /* the square picked up; the last move */
    int my_draw, their_draw;
    /* Battleship */
    char mine[101], salt[33], their_promise[65];
    int placed, their_turn, waiting;            /* waiting: the square we shot at, until they say what it was */
    uint8_t shot_me[100], shot_them[100], said[100];     /* said: 1 miss, 2 hit, 3 sunk, as they told us */
    int hits_me, hits_them;
    char result[200];
    WMWindow *win;
    Canvas c;
    WMLabel *status;
    WMButton *b1, *b2;
    struct Game *next;
} Game;
static Game *games;

static void game_send(Game *g, const char *fmt, ...)
{
    char text[600];
    va_list ap;
    int n = snprintf(text, sizeof text, "%s %s ", GAME_WORD[g->kind], g->id);
    va_start(ap, fmt);
    vsnprintf(text + n, sizeof text - (size_t)n, fmt, ap);
    va_end(ap);
    if (!A.conn || !g->uid)
        return;
    begin(T_GAME);
    msg_u32(&rq, F_USER_ID, g->uid);
    msg_str(&rq, F_TEXT, text);
    submit(K_QUIET, NULL, NULL, 0);
}

static int my_turn(const Game *g)
{
    if (g->state != GS_ON)
        return 0;
    if (g->kind == GAME_SHIPS)
        return g->placed && g->their_promise[0] && !g->their_turn && g->waiting < 0;
    return (g->kind == GAME_CHESS ? g->ch.black : g->kind == GAME_GO ? g->go.black : g->kind == GAME_FOUR ? g->four.black : g->ck.black) == g->black;
}

/* A piece as rows of 16; each square of it is drawn two pixels wide. */
static const char *PIECE[6][16] = {
    { "................", "................", "................", "......####......", ".....######.....", ".....######.....", "......####......", ".....######.....",
      "......####......", "......####......", ".....######.....", "....########....", "...##########...", "...##########...", "................", "................" },
    { "................", "................", "......##........", ".....#####......", "....#######.....", "...#########....", "..##########....", "..###.#######...",
      "...#..#######...", ".....#######....", "....#######.....", "....########....", "...##########...", "...##########...", "................", "................" },
    { "................", ".......##.......", "......####......", ".......##.......", "......####......", ".....##.###.....", "....##...###....", "....##.#####....",
      ".....######.....", "......####......", ".....######.....", "......####......", "...##########...", "..############..", "................", "................" },
    { "................", "................", "...##..##..##...", "...##########...", "...##########...", "....########....", ".....######.....", ".....######.....",
      ".....######.....", ".....######.....", "....########....", "...##########...", "..############..", "..############..", "................", "................" },
    { "................", ".......##.......", "..#....##....#..", "..##..####..##..", "..###.####.###..", "...##########...", "...##########...", "....########....",
      "....########....", ".....######.....", ".....######.....", "....########....", "...##########...", "...##########...", "................", "................" },
    { ".......##.......", "......####......", ".......##.......", "...###.##.###...", "..############..", "..############..", "..############..", "...##########...",
      "....########....", ".....######.....", "....########....", "....########....", "...##########...", "...##########...", "................", "................" },
};

static void piece_draw(Canvas *c, char p, int x, int y)
{
    const char *kinds = "pnbrqk", *k = strchr(kinds, tolower((unsigned char)p));
    int black = p >= 'a';
    if (!p || !k)
        return;
    const char **art = PIECE[k - kinds];
    unsigned long fill = black ? px(0x2c, 0x2a, 0x34) : px(0xfa, 0xf6, 0xec), edge = black ? px(0xb8, 0xb4, 0xc4) : px(0x30, 0x2c, 0x34);
    for (int j = 0; j < 32; j++)
        for (int i = 0; i < 32; i++) {
            if (art[j / 2][i / 2] != '#')
                continue;
            int rim = 0;
            for (int d = 0; d < 4; d++) {
                int a = i + (d == 0) - (d == 1), b = j + (d == 2) - (d == 3);
                rim |= a < 0 || b < 0 || a > 31 || b > 31 || art[b / 2][a / 2] != '#';
            }
            XSetForeground(A.dpy, c->gc, rim ? edge : fill);
            XDrawPoint(A.dpy, c->pm, c->gc, x + i, y + j);
        }
}

#define SQ 40
#define CELL 22

static void board_game_draw(Game *g)
{
    Move l[256];
    int chess = g->kind == GAME_CHESS;
    int n = my_turn(g) && g->sel >= 0 ? (chess ? chess_moves(&g->ch, l) : checkers_moves(&g->ck, l)) : 0;
    const char *sq = chess ? g->ch.sq : g->ck.sq;
    for (int i = 0; i < 64; i++) {
        int v = g->black ? 63 - i : i, x = v % 8 * SQ, y = v / 8 * SQ;     /* our own side is at the bottom */
        int dark = (i % 8 + i / 8) & 1;
        unsigned long col = dark ? px(0x7c, 0x86, 0xa4) : px(0xd8, 0xd8, 0xe0);
        if (i == g->from || i == g->to)
            col = dark ? px(0x8c, 0x9c, 0x68) : px(0xcc, 0xd4, 0xa0);
        if (i == g->sel)
            col = px(0xe4, 0xc0, 0x58);
        box(&g->c, col, x, y, SQ, SQ);
        if (chess)
            piece_draw(&g->c, sq[i], x + 4, y + 4);
        else if (sq[i]) {
            int black = tolower((unsigned char)sq[i]) == 'b', king = isupper((unsigned char)sq[i]);
            disc(&g->c, px(0x18, 0x18, 0x1c), x + 4, y + 4, 32);
            disc(&g->c, black ? px(0x3c, 0x3a, 0x44) : px(0xc4, 0x34, 0x30), x + 6, y + 6, 28);
            disc(&g->c, black ? px(0x54, 0x52, 0x60) : px(0xdc, 0x54, 0x4c), x + 11, y + 11, 18);
            if (king) {
                disc(&g->c, px(0xf0, 0xc8, 0x48), x + 13, y + 13, 14);
                disc(&g->c, black ? px(0x3c, 0x3a, 0x44) : px(0xc4, 0x34, 0x30), x + 17, y + 17, 6);
            }
        }
        for (int k = 0; k < n; k++)
            if (l[k].from == g->sel && l[k].to == i) {
                disc(&g->c, px(0x30, 0x80, 0x48), x + SQ / 2 - 5, y + SQ / 2 - 5, 10);
                break;
            }
    }
}

#define FCELL 48
#define GOCELL(g) ((g)->go.size > 9 ? 26 : 36)

static void go_draw(Game *g)
{
    int n = g->go.size, c = GOCELL(g), h = c / 2;
    box(&g->c, px(0xdc, 0xb4, 0x68), 0, 0, g->c.w, g->c.h);
    for (int i = 0; i < n; i++) {
        box(&g->c, px(0x50, 0x3c, 0x1c), h, h + i * c, (n - 1) * c + 1, 1);
        box(&g->c, px(0x50, 0x3c, 0x1c), h + i * c, h, 1, (n - 1) * c + 1);
    }
    for (int k = 0; k < 5; k++) {               /* the marked points */
        int e = n > 9 ? 3 : 2, x = k == 4 ? n / 2 : k & 1 ? n - 1 - e : e, y = k == 4 ? n / 2 : k & 2 ? n - 1 - e : e;
        disc(&g->c, px(0x50, 0x3c, 0x1c), h + x * c - 3, h + y * c - 3, 6);
    }
    for (int i = 0; i < n * n; i++) {
        int x = i % n * c, y = i / n * c, black = g->go.at[i] == 'b';
        if (!g->go.at[i])
            continue;
        disc(&g->c, px(0x38, 0x2c, 0x18), x + 1, y + 1, c - 2);
        disc(&g->c, black ? px(0x26, 0x26, 0x2c) : px(0xf4, 0xf2, 0xec), x + 2, y + 2, c - 4);
        if (i == g->to)
            disc(&g->c, black ? px(0xe8, 0xe8, 0xe8) : px(0x40, 0x40, 0x48), x + h - 3, y + h - 3, 6);
    }
}

static void four_draw(Game *g)
{
    int line[4], won = four_state(&g->four, line) == G_WON;
    box(&g->c, px(0x2c, 0x54, 0xa4), 0, 0, g->c.w, g->c.h);
    for (int i = 0; i < 42; i++) {
        int x = i % 7 * FCELL, y = i / 7 * FCELL, in = 0;
        for (int k = 0; won && k < 4; k++)
            in |= line[k] == i;
        disc(&g->c, in ? px(0xff, 0xff, 0xff) : px(0x1c, 0x38, 0x74), x + 3, y + 3, FCELL - 6);
        disc(&g->c, !g->four.at[i] ? px(0x8c, 0xa4, 0xcc) : g->four.at[i] == 'b' ? px(0xd8, 0x3c, 0x34) : px(0xf0, 0xcc, 0x3c), x + 6, y + 6, FCELL - 12);
        if (i == g->four.last && !won)
            disc(&g->c, px(0x40, 0x30, 0x20), x + FCELL / 2 - 3, y + FCELL / 2 - 3, 6);
    }
}

static void ships_draw(Game *g)
{
    box(&g->c, px(0xae, 0xaa, 0xae), 0, 0, g->c.w, g->c.h);
    for (int side = 0; side < 2; side++)        /* theirs on the left, to shoot at; ours on the right */
        for (int i = 0; i < 100; i++) {
            int x = side * (10 * CELL + 20) + i % 10 * CELL, y = 18 + i / 10 * CELL;
            int ship = side ? g->mine[i] != '.' : 0, shot = side ? g->shot_me[i] : g->shot_them[i];
            int hit = side ? shot && ship : g->said[i] >= 2, sunk = side ? hit && fleet_sunk(g->mine, g->shot_me, i) : g->said[i] == 3;
            box(&g->c, px(0x30, 0x50, 0x78), x, y, CELL, CELL);
            box(&g->c, ship ? px(0x90, 0x94, 0x9c) : px(0x58, 0x88, 0xb8), x + 1, y + 1, CELL - 1, CELL - 1);
            if (hit)
                disc(&g->c, sunk ? px(0x50, 0x10, 0x10) : px(0xd8, 0x38, 0x28), x + 4, y + 4, CELL - 8);
            else if (shot)
                disc(&g->c, px(0xe8, 0xec, 0xf0), x + 8, y + 8, CELL - 15);
        }
    WMDrawString(A.scr, g->c.pm, A.black, A.small, 0, 2, "Theirs: click to shoot", 22);
    WMDrawString(A.scr, g->c.pm, A.black, A.small, 10 * CELL + 20, 2, "Yours", 5);
}

static void game_show(Game *g)
{
    char s[300];
    if (!g->win)
        return;
    if (g->kind == GAME_SHIPS)
        ships_draw(g);
    else if (g->kind == GAME_GO)
        go_draw(g);
    else if (g->kind == GAME_FOUR)
        four_draw(g);
    else
        board_game_draw(g);
    canvas_show(&g->c);
    if (g->state == GS_OFFERED)
        snprintf(s, sizeof s, "Waiting for %.60s to accept.", g->nick);
    else if (g->state == GS_OVER)
        copy_str(s, sizeof s, g->result);
    else if (g->kind == GAME_SHIPS && !g->placed)
        snprintf(s, sizeof s, "Shuffle your fleet until you like it, then press Ready.");
    else if (g->kind == GAME_SHIPS && !g->their_promise[0])
        snprintf(s, sizeof s, "%.60s is placing their fleet.", g->nick);
    else {
        const char *extra = g->kind == GAME_CHESS && chess_check(&g->ch) ? "  Check!" : g->their_draw ? "  They offer a draw." : g->my_draw ? "  You offered a draw."
                          : g->kind == GAME_GO && g->go.passes ? (my_turn(g) ? "  They passed: pass too to end and count." : "  You passed.") : "";
        const char *side = g->kind == GAME_GO ? (g->black ? " (Black)" : " (White)") : g->kind == GAME_FOUR ? (g->black ? " (red)" : " (yellow)") : "";
        if (my_turn(g))
            snprintf(s, sizeof s, "Your move%s.%s", side, extra);
        else
            snprintf(s, sizeof s, "%.60s's move.%s", g->nick, extra);
    }
    WMSetLabelText(g->status, s);
    if (g->kind == GAME_SHIPS) {
        WMSetButtonText(g->b1, "Shuffle");
        WMSetButtonText(g->b2, g->placed || g->state == GS_OVER ? "Give Up" : "Ready");
        WMSetButtonEnabled(g->b1, g->state == GS_ON && !g->placed);
    } else if (g->kind == GAME_GO) {
        WMSetButtonText(g->b1, "Pass");
        WMSetButtonText(g->b2, "Give Up");
        WMSetButtonEnabled(g->b1, my_turn(g));
    } else {
        WMSetButtonText(g->b1, g->their_draw ? "Accept Draw" : "Offer Draw");
        WMSetButtonText(g->b2, "Give Up");
        WMSetButtonEnabled(g->b1, g->state == GS_ON && !g->my_draw);
    }
    WMSetButtonEnabled(g->b2, g->state == GS_ON);
}

static void game_over(Game *g, const char *fmt, ...)
{
    va_list ap;
    char note[300];
    if (g->state == GS_OVER)
        return;
    va_start(ap, fmt);
    vsnprintf(g->result, sizeof g->result, fmt, ap);
    va_end(ap);
    g->state = GS_OVER;
    g->sel = -1;
    PM *p = find_pm(g->uid);
    if (p) {
        snprintf(note, sizeof note, "%c%s: %s", toupper((unsigned char)GAME_NAME[g->kind][0]), GAME_NAME[g->kind] + 1, g->result);
        text_note(p->text, note);
    }
    if (g->kind == GAME_SHIPS && g->placed && g->their_promise[0])
        game_send(g, "reveal %s %s", g->mine, g->salt);          /* so that both can see it was fair */
    game_show(g);
}

/* Has the last move decided it? `mover` is 1 when we made that move. */
static void game_judge(Game *g, int mover)
{
    const char *why = "";
    if (g->kind == GAME_GO) {
        double b, w;
        if (g->go.passes < 2)
            return;
        go_score(&g->go, &b, &w);
        game_over(g, "%s: Black has %g points, White %g.", (b > w) == g->black ? "You won" : "You lost", b, w);
        return;
    }
    if (g->kind == GAME_FOUR) {
        int fs = four_state(&g->four, NULL);
        if (fs == G_WON)
            game_over(g, mover ? "You won: four in a row." : "You lost: they have four in a row.");
        else if (fs == G_DRAWN)
            game_over(g, "A draw: the board is full.");
        return;
    }
    int st = g->kind == GAME_CHESS ? chess_state(&g->ch, &why) : checkers_state(&g->ck, &why);
    if (st == G_WON)
        game_over(g, "%s: %s.", mover ? "You won" : "You lost", why);
    else if (st == G_DRAWN)
        game_over(g, "A draw: %s.", why);
}

static void sq_name(int s, char out[3])
{
    out[0] = (char)('a' + s % 8);
    out[1] = (char)('8' - s / 8);
    out[2] = 0;
}

static int sq_from(const char *s)
{
    return s[0] >= 'a' && s[0] <= 'h' && s[1] >= '1' && s[1] <= '8' ? ('8' - s[1]) * 8 + s[0] - 'a' : -1;
}

static void game_mouse(void *data, int what, int x, int y)
{
    Game *g = data;
    if (what || !my_turn(g))
        return;
    if (g->kind == GAME_SHIPS) {
        int cx = x / CELL, cy = (y - 18) / CELL, at = cy * 10 + cx;
        if (y < 18 || cx > 9 || cy > 9 || g->shot_them[at])
            return;
        g->shot_them[at] = 1;
        g->waiting = at;
        game_send(g, "shot %d", at);
        game_show(g);
        return;
    }
    if (g->kind == GAME_GO || g->kind == GAME_FOUR) {
        int go = g->kind == GAME_GO, n = go ? g->go.size : 7, c = go ? GOCELL(g) : FCELL, col = x / c, at = go ? y / c * n + col : col;
        if (x < 0 || y < 0 || col >= n || (go && y / c >= n) || !(go ? go_play(&g->go, at) : four_play(&g->four, at)))
            return;                             /* not a legal move: nothing happens */
        g->to = go ? at : g->four.last;
        g->my_draw = g->their_draw = 0;
        game_send(g, "put %d", at);
        game_judge(g, 1);
        game_show(g);
        return;
    }
    int v = y / SQ * 8 + x / SQ;
    if (x >= 8 * SQ || y >= 8 * SQ || x < 0 || y < 0)
        return;
    int s = g->black ? 63 - v : v, chess = g->kind == GAME_CHESS;
    char piece = chess ? g->ch.sq[s] : g->ck.sq[s];
    int own = piece && (chess ? piece >= 'a' : tolower((unsigned char)piece) == 'b') == g->black;
    if (own) {
        g->sel = g->sel == s ? -1 : s;
        game_show(g);
        return;
    }
    if (g->sel < 0)
        return;
    Move l[256];
    int n = chess ? chess_moves(&g->ch, l) : checkers_moves(&g->ck, l), legal = 0;
    char promo = 0, a[3], b[3];
    for (int i = 0; i < n; i++)
        if (l[i].from == g->sel && l[i].to == s) {
            legal = 1;
            promo = l[i].promo ? 'q' : 0;
        }
    if (!legal)
        return;
    if (promo) {
        int r = WMRunAlertPanel(A.scr, g->win, "Promotion", "What should the pawn become?", "Queen", "Rook", "Knight");
        promo = r == WAPRAlternate ? 'r' : r == WAPROther ? 'n' : 'q';
        if (!my_turn(g))
            return;                             /* it ended while the question was open */
    }
    int from = g->sel;
    if (!(chess ? chess_play(&g->ch, from, s, promo) : checkers_play(&g->ck, from, s)))
        return;
    sq_name(from, a);
    sq_name(s, b);
    game_send(g, promo ? "move %s%s%c" : "move %s%s", a, b, promo);
    g->from = from;
    g->to = s;
    g->my_draw = g->their_draw = 0;             /* an offer lasts until someone moves */
    g->sel = !chess && g->ck.chain >= 0 ? g->ck.chain : -1;
    game_judge(g, 1);
    game_show(g);
}

static void game_forget(Game *g)
{
    Game **pp = &games;
    while (*pp && *pp != g)
        pp = &(*pp)->next;
    if (*pp)
        *pp = g->next;
    if (g->win) {
        WMDestroyWidget(g->win);
        canvas_free(&g->c);
    }
    free(g);
}

static void game_close(WMWidget *w, void *d)
{
    (void)w;
    Game *g = d;
    if (g->state == GS_ON || g->state == GS_OFFERED)
        game_send(g, "resign");
    game_forget(g);
}

static void game_b1(WMWidget *w, void *d)
{
    (void)w;
    Game *g = d;
    if (g->state != GS_ON)
        return;
    if (g->kind == GAME_SHIPS) {
        fleet_random(g->mine);
        game_show(g);
        return;
    }
    if (g->kind == GAME_GO) {
        if (!my_turn(g))
            return;
        go_pass(&g->go);
        g->to = -1;
        game_send(g, "pass");
        game_judge(g, 1);
        game_show(g);
        return;
    }
    game_send(g, "draw");
    g->my_draw = 1;
    if (g->their_draw)
        game_over(g, "A draw, by agreement.");
    game_show(g);
}

/* SHA-256 of a secret and the fleet, sent before the first shot: proof,
 * once both are shown at the end, that no ship was moved. */
static void fleet_promise(const char *salt, const char *board, char out[65])
{
    char all[140];
    uint8_t h[32];
    int n = snprintf(all, sizeof all, "%.32s:%.100s", salt, board);
    SHA256((const uint8_t *)all, (size_t)n, h);
    for (int i = 0; i < 32; i++)
        sprintf(out + i * 2, "%02x", h[i]);
}

static void game_b2(WMWidget *w, void *d)
{
    (void)w;
    Game *g = d;
    if (g->state != GS_ON)
        return;
    if (g->kind == GAME_SHIPS && !g->placed) {
        uint8_t r[16];
        char promise[65];
        if (RAND_bytes(r, 16) != 1)
            return;
        for (int i = 0; i < 16; i++)
            sprintf(g->salt + i * 2, "%02x", r[i]);
        g->placed = 1;
        fleet_promise(g->salt, g->mine, promise);
        game_send(g, "ready %s", promise);
        game_show(g);
        return;
    }
    if (WMRunAlertPanel(A.scr, g->win, "Give Up", "Give this game up?", "Go On", "Give Up", NULL) == WAPRAlternate && g->state == GS_ON) {
        game_send(g, "resign");
        game_over(g, "You gave up.");
    }
}

static void game_open(Game *g)
{
    char title[160];
    int ships = g->kind == GAME_SHIPS, w = ships ? 20 * CELL + 20 : 8 * SQ, h = ships ? 10 * CELL + 18 : 8 * SQ;
    if (g->kind == GAME_GO)
        w = h = g->go.size * GOCELL(g);
    if (g->kind == GAME_FOUR) {
        w = 7 * FCELL;
        h = 6 * FCELL;
    }
    g->win = WMCreateWindowWithStyle(A.scr, "game", WMTitledWindowMask | WMClosableWindowMask | WMMiniaturizableWindowMask);
    snprintf(title, sizeof title, "%c%s - %s", toupper((unsigned char)GAME_NAME[g->kind][0]), GAME_NAME[g->kind] + 1, g->nick);
    WMSetWindowTitle(g->win, title);
    WMResizeWidget(g->win, (unsigned)w + 16, (unsigned)h + 70);
    WMSetWindowCloseAction(g->win, game_close, g);
    canvas_new(&g->c, g->win, 8, 8, w, h, game_mouse, g);
    g->status = label(g->win, "", 8, h + 14, w, NULL);
    g->b1 = WMCreateCommandButton(g->win);
    WMSetButtonAction(g->b1, game_b1, g);
    place(g->b1, 8, h + 36, 110, 26);
    g->b2 = WMCreateCommandButton(g->win);
    WMSetButtonAction(g->b2, game_b2, g);
    place(g->b2, 124, h + 36, 90, 26);
    show_window(g->win);
    game_show(g);
}

static Game *game_new(int kind, uint32_t uid, const char *nick, const char *id)
{
    Game *g = calloc(1, sizeof *g);
    g->kind = kind;
    g->uid = uid;
    copy_str(g->nick, sizeof g->nick, nick);
    copy_str(g->id, sizeof g->id, id);
    g->sel = g->from = g->to = g->waiting = -1;
    chess_new(&g->ch);
    checkers_new(&g->ck);
    go_new(&g->go, 9);
    four_new(&g->four);
    fleet_random(g->mine);
    g->next = games;
    games = g;
    return g;
}

static void game_begin(Game *g)
{
    g->state = GS_ON;
    if (g->kind == GAME_SHIPS)
        g->their_turn = g->black;
    if (!g->win)
        game_open(g);
    else
        game_show(g);
}

static Game *game_asked(uint32_t uid, int kind)
{
    for (Game *g = games; g; g = g->next)
        if (g->uid == uid && g->state == GS_ASKED && (kind < 0 || g->kind == kind))
            return g;
    return NULL;
}

static void game_answer(PM *p, int yes)
{
    Game *g = game_asked(p->uid, -1);
    if (!g) {
        text_note(p->text, "Nobody is asking for a game here.");
        return;
    }
    game_send(g, yes ? "accept" : "decline");
    if (yes)
        game_begin(g);
    else {
        text_note(p->text, "You declined the game.");
        game_forget(g);
    }
}

/* Offer a game, or accept theirs if they already offered the same one. */
static void game_offer(PM *p, int kind)
{
    char note[200], id[12];
    uint8_t r[5];
    if (!p->uid || !need_conn())
        return;
    if (!(A.perms & P_PM)) {
        WMRunAlertPanel(A.scr, p->win, "Games", "Guests cannot play games on this server.", "OK", NULL, NULL);
        return;
    }
    if (game_asked(p->uid, kind)) {
        game_answer(p, 1);
        return;
    }
    int size = 9;
    if (kind == GAME_GO) {
        int a = WMRunAlertPanel(A.scr, p->win, "Go", "How large a board? 9 by 9 takes about a quarter of an hour, 13 by 13 half an hour or more.", "9 by 9", "13 by 13", "Cancel");
        if (a == WAPROther || !p->uid || !A.conn)
            return;
        size = a == WAPRAlternate ? 13 : 9;
    }
    if (RAND_bytes(r, 5) != 1)
        return;
    snprintf(id, sizeof id, "%02x%02x%02x%02x", r[0], r[1], r[2], r[3]);
    Game *g = game_new(kind, p->uid, p->nick, id);
    g->black = r[4] & 1;                        /* chance decides who has which side */
    if (kind == GAME_GO) {
        go_new(&g->go, size);
        game_send(g, "invite %s %d", g->black ? "white" : "black", size);
    } else
        game_send(g, "invite %s", g->black ? "white" : "black");     /* the side offered to them */
    snprintf(note, sizeof note, "You invited %.60s to a game of %s.", p->nick, GAME_NAME[kind]);
    text_note(p->text, note);
    game_open(g);
}

/* Something about a game arrived. Every move is checked against the rules
 * here as well, so a program that cheats only ends its own game. */
static void got_game(const Msg *m, uint32_t uid)
{
    char *text = msg_dup_str(m, F_TEXT), *nick = msg_dup_str(m, F_NICK), word[16], id[12], verb[16], arg[140] = "", arg2[40] = "", note[300];
    text_clean(text, 0);
    text_clean(nick, 0);
    int kind = -1, n = sscanf(text, "%15s %11s %15s %139s %39s", word, id, verb, arg, arg2);
    Game *g = NULL;
    if (n >= 3 && !ignored_id(uid) && !is_ignored(nick))
        for (int i = 0; i < GAMES; i++)
            if (!strcmp(word, GAME_WORD[i]))
                kind = i;
    if (kind < 0)
        goto out;
    for (g = games; g; g = g->next)
        if (g->uid == uid && g->kind == kind && !strcmp(g->id, id))
            break;
    if (!strcmp(verb, "invite")) {
        int many = 0;
        for (Game *o = games; o; o = o->next)
            many += o->uid == uid && o->state != GS_OVER;
        if (g || many >= 4)
            goto out;
        PM *p = pm_open(uid, nick, 0);
        g = game_new(kind, uid, nick, id);
        g->state = GS_ASKED;
        g->black = !strcmp(arg, "black");
        if (kind == GAME_GO)
            go_new(&g->go, atoi(arg2) == 13 ? 13 : 9);
        snprintf(note, sizeof note, "%.60s invites you to a game of %s. Type /accept to play or /decline.", nick, GAME_NAME[kind]);
        text_note(p->text, note);
        chat_note("%s invites you to a game of %s. Double-click their name to answer.", nick, GAME_NAME[kind]);
        play_named("message");
        if (focus_window() != WMWidgetXID(p->win)) {
            A.unread_pm++;
            p->waiting = 1;
            set_urgent(p->win, 1);
            update_status();
        }
        goto out;
    }
    if (!g)
        goto out;
    if (!strcmp(verb, "accept") && g->state == GS_OFFERED) {
        play_named("message");
        game_begin(g);
    } else if (!strcmp(verb, "decline") && g->state == GS_OFFERED)
        game_over(g, "%.60s does not want to play now.", nick);
    else if (!strcmp(verb, "resign")) {
        if (g->state == GS_ASKED)
            game_forget(g);
        else
            game_over(g, "You won: %.60s gave up.", nick);
    } else if (!strcmp(verb, "reveal") && kind == GAME_SHIPS && g->state == GS_OVER && g->their_promise[0]) {
        char promise[65];
        int fair = strlen(arg2) == 32 && fleet_valid(arg);
        fleet_promise(arg2, arg, promise);
        fair &= !strcmp(promise, g->their_promise);
        for (int i = 0; fair && i < 100; i++)
            fair &= !g->said[i] || (g->said[i] >= 2) == (arg[i] != '.');
        size_t l = strlen(g->result);
        snprintf(g->result + l, sizeof g->result - l, fair ? "  Their fleet checks out." : "  Their fleet does NOT match what they said.");
        g->their_promise[0] = 0;
        game_show(g);
    } else if (g->state != GS_ON)
        goto out;
    else if (!strcmp(verb, "draw") && kind != GAME_SHIPS && kind != GAME_GO) {
        g->their_draw = 1;
        if (g->my_draw)
            game_over(g, "A draw, by agreement.");
        game_show(g);
    } else if ((!strcmp(verb, "put") || !strcmp(verb, "pass")) && (kind == GAME_GO || kind == GAME_FOUR)) {
        int pass = verb[1] == 'a' && kind == GAME_GO, ok = !my_turn(g) && (pass || (verb[1] == 'u' && isdigit((unsigned char)arg[0])));
        if (ok && pass)
            go_pass(&g->go);
        else if (ok)
            ok = kind == GAME_GO ? go_play(&g->go, atoi(arg)) : four_play(&g->four, atoi(arg));
        if (!ok) {
            game_send(g, "resign");
            game_over(g, "Stopped: their program sent a move that is not allowed.");
            goto out;
        }
        g->to = pass ? -1 : kind == GAME_GO ? atoi(arg) : g->four.last;
        g->my_draw = g->their_draw = 0;
        game_judge(g, 0);
        game_show(g);
        if (g->win && focus_window() != WMWidgetXID(g->win))
            set_urgent(g->win, 1);
    } else if (!strcmp(verb, "move") && (kind == GAME_CHESS || kind == GAME_CHECKERS)) {
        int from = strlen(arg) >= 4 ? sq_from(arg) : -1, to = from >= 0 ? sq_from(arg + 2) : -1;
        int ok = !my_turn(g) && from >= 0 && to >= 0
              && (kind == GAME_CHESS ? chess_play(&g->ch, from, to, arg[4]) : checkers_play(&g->ck, from, to));
        if (!ok) {
            game_send(g, "resign");
            game_over(g, "Stopped: their program sent a move that is not allowed.");
            goto out;
        }
        g->from = from;
        g->to = to;
        g->my_draw = g->their_draw = 0;
        game_judge(g, 0);
        game_show(g);
        if (g->win && focus_window() != WMWidgetXID(g->win))
            set_urgent(g->win, 1);
    } else if (!strcmp(verb, "ready") && kind == GAME_SHIPS && strlen(arg) == 64 && !g->their_promise[0]) {
        snprintf(g->their_promise, sizeof g->their_promise, "%.64s", arg);
        game_show(g);
    } else if (!strcmp(verb, "shot") && kind == GAME_SHIPS && g->placed && g->their_promise[0] && g->their_turn) {
        int at = atoi(arg);
        if (at < 0 || at > 99 || g->shot_me[at])
            goto out;
        g->shot_me[at] = 1;
        g->their_turn = 0;
        int hit = g->mine[at] != '.';
        g->hits_me += hit;
        game_send(g, "hit %d %d", at, !hit ? 1 : fleet_sunk(g->mine, g->shot_me, at) ? 3 : 2);
        if (g->hits_me == 17)
            game_over(g, "You lost: your whole fleet is sunk.");
        game_show(g);
    } else if (!strcmp(verb, "hit") && kind == GAME_SHIPS && g->waiting >= 0 && atoi(arg) == g->waiting) {
        int what = atoi(arg2);
        if (what < 1 || what > 3)
            goto out;
        g->said[g->waiting] = (uint8_t)what;
        g->waiting = -1;
        g->their_turn = 1;
        g->hits_them += what >= 2;
        if (g->hits_them == 17)
            game_over(g, "You won: their whole fleet is sunk.");
        game_show(g);
    }
out:
    free(text);
    free(nick);
}

/* Someone (or, with 0, everyone) has gone. */
static void games_left(uint32_t uid)
{
    for (Game *g = games, *next; g; g = next) {
        next = g->next;
        if (!g->uid || (uid && g->uid != uid))
            continue;
        if (g->state == GS_ASKED)
            game_forget(g);
        else {
            game_over(g, uid ? "%.60s left, so the game ended." : "The connection ended, and the game with it.", g->nick);
            g->uid = 0;
        }
    }
}
