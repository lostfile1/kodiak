/* social.inc - part of main.c (included there, not compiled by itself).
 *
 * Links and pictures in chat, voice calls with one person, "is typing",
 * polls, the server's welcome text, server settings for administrators,
 * and files dropped onto the windows. */

/* ------------------------------------------------------------ frames the server does not answer */

static void send_plain(Buf *b)
{
    msg_end(b);
    if (A.conn && conn_send(A.conn, b)) {
        A.dead = 1;
        snprintf(A.dead_why, sizeof A.dead_why, "The connection to the server was lost.");
    }
}

/* ------------------------------------------------------------ links */

static int url_len(const char *p)
{
    static const char *schemes[] = { "https://", "http://", "ftp://" };
    for (int i = 0; i < 3; i++) {
        size_t sl = strlen(schemes[i]);
        if (strncmp(p, schemes[i], sl))
            continue;
        size_t n = sl;
        while (p[n] && (unsigned char)p[n] > ' ' && p[n] != '"' && p[n] != '<' && p[n] != '>' && p[n] != '\\' && p[n] != '`' && n < 1500)
            n++;
        while (n > sl && strchr(".,;:!?)'", p[n - 1]))  /* punctuation after a link is not part of it */
            n--;
        return n > sl ? (int)n : 0;
    }
    return 0;
}

/* The little arrow shown after a link: double-click it to open the page. */
static WMPixmap *link_icon(void)
{
    static WMPixmap *pix;
    static const char *art[11] = {
        "...........",
        "...#######.",
        ".....#####.",
        "......####.",
        ".....##.##.",
        "....##..##.",
        "...##...##.",
        "..##.....#.",
        ".##........",
        ".#.........",
        "...........",
    };
    if (pix)
        return pix;
    RImage *img = RCreateImage(11, 11, False);
    if (!img)
        return NULL;
    RColor fg = { WMRedComponentOfColor(A.c_link) >> 8, WMGreenComponentOfColor(A.c_link) >> 8, WMBlueComponentOfColor(A.c_link) >> 8, 255 };
    for (int y = 0; y < 11; y++)
        for (int x = 0; x < 11; x++) {
            unsigned char *o = img->data + (y * 11 + x) * 3;
            int on = art[y][x] == '#';
            o[0] = on ? fg.red : A.bg_rgb[0];
            o[1] = on ? fg.green : A.bg_rgb[1];
            o[2] = on ? fg.blue : A.bg_rgb[2];
        }
    pix = WMCreatePixmapFromRImage(A.scr, img, 0);
    RReleaseImage(img);
    return pix;
}

/* Hand a web address to the desktop's browser. Only an address that is
 * plainly one (checked again here) is ever passed along, as a single
 * argument and never through a shell. */
static void open_url(const char *url)
{
    if (url_len(url) != (int)strlen(url))
        return;
    pid_t pid = fork();
    if (pid == 0) {
        if (fork() == 0) {                      /* the grandchild runs the browser and belongs to nobody */
            int nul = open("/dev/null", O_RDWR);
            if (nul >= 0) {
                dup2(nul, 0);
                dup2(nul, 1);
                dup2(nul, 2);
            }
            for (int i = 3; i < 1024; i++)
                close(i);
            setsid();
            execlp("xdg-open", "xdg-open", url, (char *)NULL);
            const char *b = getenv("BROWSER");
            if (b && *b && !strchr(b, ' '))
                execlp(b, b, url, (char *)NULL);
            _exit(127);
        }
        _exit(0);
    }
    if (pid > 0)
        waitpid(pid, NULL, 0);
    chat_note("Opening %s", url);
}

/* Chat text: :name: becomes the server's emoji of that name, and web
 * addresses are underlined with an arrow after them to double-click. */
static void text_rich(WMText *t, WMFont *f, WMColor *c, const char *text)
{
    const char *p = text, *start = text;
    while (*p) {
        int ul = (p == text || !isalnum((unsigned char)p[-1])) ? url_len(p) : 0;
        if (ul) {
            char *url = strndup(p, (size_t)ul);
            if (p > start) {
                char *seg = strndup(start, (size_t)(p - start));
                text_add(t, f, c, seg);
                free(seg);
            }
            void *tb = WMCreateTextBlockWithText(t, url, f, A.c_link, False, (unsigned short)ul);
            if (tb) {
                unsigned int first = 0, kanji = 0, under = 0;
                int script = 0;
                WMRulerMargins margins;
                WMGetTextBlockProperties(t, tb, &first, &kanji, &under, &script, &margins);
                WMSetTextBlockProperties(t, tb, first, kanji, True, script, &margins);
                block_add(t, tb);
            }
            if (link_icon())
                block_add(t, WMCreateTextBlockWithPixmap(t, link_icon(), url, c, False, 0));
            free(url);
            start = p = p + ul;
            continue;
        }
        if (*p == ':') {
            const char *q = strchr(p + 1, ':');
            Emoji *e = q && q - p - 1 >= 1 && q - p - 1 <= 24 ? find_emoji(p + 1, (size_t)(q - p - 1)) : NULL;
            if (e && e->pix) {
                if (p > start) {
                    char *seg = strndup(start, (size_t)(p - start));
                    text_add(t, f, c, seg);
                    free(seg);
                }
                block_add(t, WMCreateTextBlockWithPixmap(t, e->pix, e->name, c, False, 0));
                start = p = q + 1;
                continue;
            }
        }
        p++;
    }
    if (*start)
        text_add(t, f, c, start);
}

/* ------------------------------------------------------------ pictures in chat */

#define PIC_KEEP 40
static struct { unsigned serial; int w, h; uint8_t *rgb; } pics[PIC_KEEP];
static unsigned pic_serial;

/* Any picture file, shrunk to fit 240 by 180 (never enlarged), as the
 * protocol's u16 width, u16 height, RGB. Only our own files are ever
 * decoded; what arrives from others is already plain pixels. */
static size_t picture_make(const char *path, uint8_t *out, char *msg, size_t msglen)
{
    struct stat sb;
    RImage *img = NULL;
    if (stat(path, &sb) || !S_ISREG(sb.st_mode) || sb.st_size > 64 * 1024 * 1024) {
        snprintf(msg, msglen, "That is not a picture file Kodiak can use.");
        return 0;
    }
    if (!(img = RLoadImage(WMScreenRContext(A.scr), path, 0))) {
        snprintf(msg, msglen, "Could not read that picture: %s", RMessageForError(RErrorCode));
        return 0;
    }
    int w = img->width, h = img->height;
    if (w > 240 || h > 180) {
        double k = (double)w / 240 > (double)h / 180 ? (double)w / 240 : (double)h / 180;
        w = (int)(img->width / k);
        h = (int)(img->height / k);
    }
    if (w < 1)
        w = 1;
    if (h < 1)
        h = 1;
    int step = img->format == RRGBAFormat ? 4 : 3;
    out[0] = (uint8_t)(w >> 8); out[1] = (uint8_t)w; out[2] = (uint8_t)(h >> 8); out[3] = (uint8_t)h;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int x0 = x * img->width / w, x1 = (x + 1) * img->width / w, y0 = y * img->height / h, y1 = (y + 1) * img->height / h;
            uint64_t sum[3] = { 0, 0, 0 }, n = 0;
            if (x1 <= x0)
                x1 = x0 + 1;
            if (y1 <= y0)
                y1 = y0 + 1;
            for (int sy = y0; sy < y1; sy++)
                for (int sx = x0; sx < x1; sx++) {
                    const unsigned char *px = img->data + ((size_t)sy * (size_t)img->width + (size_t)sx) * (size_t)step;
                    unsigned a = step == 4 ? px[3] : 255;
                    for (int k = 0; k < 3; k++)         /* see-through parts are laid on white */
                        sum[k] += (px[k] * a + 255 * (255 - a)) / 255;
                    n++;
                }
            for (int k = 0; k < 3; k++)
                out[4 + (y * w + x) * 3 + k] = (uint8_t)(sum[k] / n);
        }
    RReleaseImage(img);
    return 4 + (size_t)w * (size_t)h * 3;
}

/* A picture's line in a chat view, from the store below. */
static void picture_draw(WMText *t, const Item *it)
{
    char buf[160], key[24];
    int i;
    stamp(t, it->when);
    snprintf(buf, sizeof buf, "%s: ", it->nick);
    text_add(t, A.cbold, it->mine ? A.c_me : A.c_nick, buf);
    for (i = 0; i < PIC_KEEP; i++)
        if (pics[i].rgb && pics[i].serial == it->pic)
            break;
    RImage *img = i < PIC_KEEP ? RCreateImage(pics[i].w, pics[i].h, False) : NULL;
    WMPixmap *pix = NULL;
    if (img) {
        memcpy(img->data, pics[i].rgb, (size_t)pics[i].w * (size_t)pics[i].h * 3);
        pix = WMCreatePixmapFromRImage(A.scr, img, 0);
        RReleaseImage(img);
    }
    if (pix) {
        snprintf(key, sizeof key, "pic:%u", it->pic);
        block_add(t, WMCreateTextBlockWithPixmap(t, pix, key, A.c_text, False, 0));
        WMReleasePixmap(pix);
    } else
        text_add(t, A.cfont, A.c_dim, "[an older picture]");
    text_end(t);
}

/* Put a picture (as the protocol carries it) into a chat view. */
static void picture_show(WMText *t, const char *nick, const uint8_t *d, size_t l, int mine, uint64_t when)
{
    if (l < 4)
        return;
    int w = rd16(d), h = rd16(d + 2);
    if (w < 1 || h < 1 || w > PICTURE_MAX_SIDE || h > PICTURE_MAX_SIDE || l != 4 + (size_t)w * (size_t)h * 3)
        return;
    int slot = (int)(pic_serial % PIC_KEEP);    /* the oldest gives way */
    free(pics[slot].rgb);
    pics[slot].serial = ++pic_serial;
    pics[slot].w = w;
    pics[slot].h = h;
    pics[slot].rgb = malloc((size_t)w * (size_t)h * 3);
    memcpy(pics[slot].rgb, d + 4, (size_t)w * (size_t)h * 3);
    Item it = { .kind = IT_PIC, .pic = pic_serial, .mine = mine, .when = when, .nick = (char *)nick, .text = "[picture]" };
    view_add(t, &it);
    log_chat(t, nick, "[picture]", 0);
}

static void picview_close(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (A.picwin) {
        WMDestroyWidget(A.picwin);
        A.picwin = NULL;
    }
}

/* A picture from chat, enlarged in a window of its own. */
static void picture_view(unsigned serial)
{
    int i;
    for (i = 0; i < PIC_KEEP; i++)
        if (pics[i].rgb && pics[i].serial == serial)
            break;
    if (i == PIC_KEEP) {
        chat_note("That picture is too far back to enlarge.");
        return;
    }
    int k = pics[i].w <= 120 && pics[i].h <= 90 ? 4 : pics[i].w <= 180 ? 3 : 2;
    RImage *img = RCreateImage(pics[i].w, pics[i].h, False), *big = NULL;
    if (!img)
        return;
    memcpy(img->data, pics[i].rgb, (size_t)pics[i].w * (size_t)pics[i].h * 3);
    big = RScaleImage(img, pics[i].w * k, pics[i].h * k);
    RReleaseImage(img);
    if (!big)
        return;
    WMPixmap *pix = WMCreatePixmapFromRImage(A.scr, big, 0);
    picview_close(NULL, NULL);
    A.picwin = WMCreateWindowWithStyle(A.scr, "picture", WMTitledWindowMask | WMClosableWindowMask | WMMiniaturizableWindowMask);
    WMSetWindowTitle(A.picwin, "Picture");
    WMResizeWidget(A.picwin, big->width + 16, big->height + 16);
    WMSetWindowCloseAction(A.picwin, picview_close, NULL);
    WMLabel *l = WMCreateLabel(A.picwin);
    place(l, 8, 8, big->width, big->height);
    WMSetLabelImagePosition(l, WIPImageOnly);
    WMSetLabelImage(l, pix);
    WMReleasePixmap(pix);
    RReleaseImage(big);
    show_window(A.picwin);
}

/* Double-click on something drawn inside chat text: a link's arrow or a picture. */
static Bool text_dclick(WMTextDelegate *self, void *description)
{
    (void)self;
    const char *what = description;
    if (!what)
        return True;
    if (!strncmp(what, "pic:", 4))
        picture_view((unsigned)strtoul(what + 4, NULL, 10));
    else if (url_len(what))
        open_url(what);
    return True;
}
static WMTextDelegate chat_delegate = { NULL, text_dclick };

/* Send a picture file to the main chat (room 0, nobody), a room, or one person. */
static void picture_send(const char *path, uint32_t room, uint32_t uid, WMText *echo)
{
    static uint8_t data[4 + 240 * 180 * 3];
    char msg[300];
    if (!need_conn())
        return;
    size_t n = picture_make(path, data, msg, sizeof msg);
    if (!n) {
        alert("%s", msg);
        return;
    }
    begin(T_PICTURE);
    if (uid)
        msg_u32(&rq, F_USER_ID, uid);
    else
        msg_u32(&rq, F_ROOM_ID, room);
    msg_put(&rq, F_DATA, data, n);
    submit(K_NONE, NULL, NULL, 0);
    if (uid && echo)                            /* the server only sends it on to the other person */
        picture_show(echo, A.nick, data, n, 1, 0);
}

/* "/pic" with no file named: choose one. */
static void picture_pick(WMWindow *owner, uint32_t room, uint32_t uid, WMText *echo)
{
    if (!need_conn())
        return;
    char *path = pick_file(owner, "Choose a picture to show");
    if (path) {
        picture_send(path, room, uid, echo);
        wfree(path);
        flush_alerts();
    }
}

static void picture_menu(void)
{
    picture_pick(A.win, 0, 0, NULL);
}

/* A "~/..." or plain path typed after a command. */
static void typed_path(const char *in, char *out, size_t n)
{
    const char *home = getenv("HOME");
    while (*in == ' ')
        in++;
    if (in[0] == '~' && in[1] == '/' && home)
        snprintf(out, n, "%s%s", home, in + 1);
    else
        snprintf(out, n, "%s", in);
}

static void got_picture(const Msg *m, uint32_t uid)
{
    size_t l = 0;
    const uint8_t *d = msg_get(m, F_DATA, &l);
    char *nick = msg_dup_str(m, F_NICK);
    uint32_t rid = 0, flags = 0;
    uint64_t when = 0;
    text_clean(nick, 0);
    msg_get_u32(m, F_ROOM_ID, &rid);
    msg_get_u32(m, F_FLAGS, &flags);
    msg_get_u64(m, F_TIME, &when);
    if (d && !(uid != A.myid && (ignored_id(uid) || is_ignored(nick)))) {
        if (flags & FL_PRIVATE) {
            PM *p = pm_open(uid, nick, 0);
            picture_show(p->text, nick, d, l, 0, when);
            play_named("message");
            if (focus_window() != WMWidgetXID(p->win)) {
                A.unread_pm++;
                set_urgent(p->win, 1);
            }
        } else if (rid) {
            Room *r = find_room(rid);
            if (r) {
                picture_show(r->text, nick, d, l, uid == A.myid, when);
                if (uid != A.myid && focus_window() != WMWidgetXID(r->win))
                    set_urgent(r->win, 1);
            }
        } else {
            picture_show(A.chat, nick, d, l, uid == A.myid, when);
            if (uid != A.myid && !(is_focused() && A.tab == TAB_CHAT))
                A.unread_chat++;
        }
        update_status();
    }
    free(nick);
}

/* ------------------------------------------------------------ a voice call with one person */

static PM *find_pm(uint32_t uid)
{
    for (PM *p = A.pms; p; p = p->next)
        if (uid && p->uid == uid)
            return p;
    return NULL;
}

/* Hang up, if a call is on. */
static void call_end(void)
{
    PM *p = find_pm(A.call_uid);
    if (p && p->call)
        WMSetButtonSelected(p->call, False);
    if (A.call_uid) {
        mic_close();
        A.call_uid = 0;
        ptt_update();
    }
}

/* The Call switch in a message window: while both people have it ticked
 * they hear each other. Nothing is heard from someone whose window is
 * not ticked on this side. */
static void call_toggle(WMWidget *w, void *data)
{
    PM *p = data;
    int on = WMGetButtonSelected((WMButton *)w);
    call_end();
    if (!on)
        return;
    const char *why = !A.conn || !p->uid || !find_user(p->uid) ? "That person is no longer connected."
                    : !(A.perms & P_PM) ? "Guests cannot make calls on this server." : !voice_available() ? voice_error() : NULL;
    if (!why) {
        for (Room *o = A.rooms; o; o = o->next)         /* the microphone goes to one place at a time */
            WMSetButtonSelected(o->talk, False);
        mic_close();
        A.talk_room = 0;
        if (mic_open())
            why = voice_error();
    }
    if (why) {
        WMSetButtonSelected(p->call, False);
        WMRunAlertPanel(A.scr, p->win, "Call", why, "OK", NULL, NULL);
        return;
    }
    A.call_uid = p->uid;
    ptt_update();
    text_note(p->text, A.ptt ? "Call on: hold your talk key to speak. They hear you once they tick Call too."
                             : "Call on: your microphone is open. They hear you once they tick Call too.");
}

/* Voice arrived from one person directly. */
static void call_heard(uint32_t uid, const uint8_t *d, size_t l, int seq)
{
    User *u = find_user(uid);
    if (!u || ignored_id(uid))
        return;
    if (A.call_uid == uid) {
        voice_play(uid, d, (int)l, seq);
        int started = now_s() - u->spoke > 0.6;
        u->spoke = A.last_voice = now_s();
        if (started)
            WMRedisplayWidget(A.users);
        return;
    }
    PM *p = pm_open(uid, u->nick, 0);                   /* not answered yet: say so, now and then */
    if (now_s() - p->call_noted > 20) {
        p->call_noted = now_s();
        text_note(p->text, "is calling you. Tick Call to talk with them.");
        chat_note("%s is calling you. Double-click their name and tick Call to answer.", u->nick);
        play_named("message");
        if (focus_window() != WMWidgetXID(p->win)) {
            A.unread_pm++;
            set_urgent(p->win, 1);
            update_status();
        }
    }
}

/* ------------------------------------------------------------ "is typing" */

/* Tell the others we are typing, at most every three seconds, and not for
 * commands. where: 0 the main chat, a room number, or a person. */
static void typing_tell(WMTextField *in, double *last, uint32_t room, uint32_t uid)
{
    static Buf tb;
    char *s = WMGetTextFieldText(in);
    int worth = s && *s && *s != '/';
    if (s)
        wfree(s);
    if (!worth || !A.conn || now_s() - *last < 3 || (uid && !(A.perms & P_PM)))
        return;
    *last = now_s();
    msg_begin(&tb, T_TYPING, 0);
    if (uid)
        msg_u32(&tb, F_USER_ID, uid);
    else
        msg_u32(&tb, F_ROOM_ID, room);
    send_plain(&tb);
}

static void typing_main(void *self, WMNotification *n)
{
    (void)self; (void)n;
    typing_tell(A.input, &A.typed_at, 0, 0);
}

static void typing_room(void *self, WMNotification *n)
{
    (void)n;
    Room *r = self;
    typing_tell(r->in, &r->typed_at, r->id, 0);
}

static void typing_pm(void *self, WMNotification *n)
{
    (void)n;
    PM *p = self;
    if (p->uid)
        typing_tell(p->in, &p->typed_at, 0, p->uid);
}

static void pm_title(PM *p)
{
    static const char *how[] = { "", "   [encrypted]", "   [not encrypted]", "   [KEY CHANGED]" };
    char title[240];
    snprintf(title, sizeof title, "Message - %s%s%s", p->nick, how[p->crypt], now_s() < p->typing_until ? "   (typing...)" : "");
    WMSetWindowTitle(p->win, title);
}

static void got_typing(const Msg *m, uint32_t uid)
{
    uint32_t rid = 0, flags = 0;
    User *u = find_user(uid);
    msg_get_u32(m, F_ROOM_ID, &rid);
    msg_get_u32(m, F_FLAGS, &flags);
    if (!u || uid == A.myid || ignored_id(uid))
        return;
    if (flags & FL_PRIVATE) {
        PM *p = find_pm(uid);
        if (p) {
            p->typing_until = now_s() + 5;
            pm_title(p);
        }
    } else if (rid) {
        Room *r = find_room(rid);
        if (r) {
            r->typing_until = now_s() + 5;
            copy_str(r->typing_nick, sizeof r->typing_nick, u->nick);
            room_title(r);
        }
    } else {
        A.typing_until = now_s() + 5;
        copy_str(A.typing_nick, sizeof A.typing_nick, u->nick);
        update_status();
    }
}

/* Someone's line arrived, so they are no longer typing it; and twice a
 * second, notes that have run out are taken down. */
static void typing_clear(uint32_t uid, Room *room, PM *pm)
{
    User *u = find_user(uid);
    if (pm && pm->typing_until) {
        pm->typing_until = 0;
        pm_title(pm);
    } else if (room && room->typing_until && u && !strcmp(room->typing_nick, u->nick)) {
        room->typing_until = 0;
        room_title(room);
    } else if (!room && !pm && A.typing_until && u && !strcmp(A.typing_nick, u->nick)) {
        A.typing_until = 0;
        update_status();
    }
}

static void typing_tick(void)
{
    double now = now_s();
    if (A.typing_until && now > A.typing_until) {
        A.typing_until = 0;
        update_status();
    }
    for (Room *r = A.rooms; r; r = r->next)
        if (r->typing_until && now > r->typing_until) {
            r->typing_until = 0;
            room_title(r);
        }
    for (PM *p = A.pms; p; p = p->next)
        if (p->typing_until && now > p->typing_until) {
            p->typing_until = 0;
            pm_title(p);
        }
}

/* ------------------------------------------------------------ polls */

static PollState *poll_of(uint32_t room)
{
    Room *r = room ? find_room(room) : NULL;
    return room ? (r ? &r->poll : NULL) : &A.poll;
}

static WMText *poll_text(uint32_t room)
{
    Room *r = room ? find_room(room) : NULL;
    return room ? (r ? r->text : NULL) : A.chat;
}

static void poll_ask(uint32_t room)
{
    if (!A.conn)
        return;
    begin(T_POLL_GET);
    msg_u32(&rq, F_ROOM_ID, room);
    submit(K_POLL, NULL, NULL, room);
}

static void poll_fill(void)
{
    PollState *p = poll_of(A.poll_room);
    Room *r = A.poll_room ? find_room(A.poll_room) : NULL;
    char line[300];
    if (!A.pollwin)
        return;
    int sel = WMGetListSelectedItemRow(A.polllist);
    WMClearList(A.polllist);
    snprintf(line, sizeof line, "Poll in %s%s", r ? "the room " : "the main chat", r ? r->name : "");
    WMSetWindowTitle(A.pollwin, line);
    if (!p || !p->have) {
        WMSetLabelText(A.pollq, "No poll here yet. New Poll... starts one.");
        WMSetLabelText(A.pollby, "");
        return;
    }
    WMSetLabelText(A.pollq, p->q);
    snprintf(line, sizeof line, "Asked by %s.%s", p->by, p->closed ? "  Voting has ended." : "  Select a choice and press Vote; you can change it.");
    WMSetLabelText(A.pollby, line);
    for (int i = 0; i < p->nopt; i++) {
        snprintf(line, sizeof line, "%u vote%s   %s%s", p->votes[i], p->votes[i] == 1 ? " " : "s", p->opt[i], p->mine == i ? "   (yours)" : "");
        WMAddListItem(A.polllist, line);
    }
    if (sel >= 0 && sel < p->nopt)
        WMSelectListItem(A.polllist, sel);
}

static void poll_print(WMText *t, const PollState *p, const char *head)
{
    char line[400];
    snprintf(line, sizeof line, "%s %s", head, p->q);
    text_note(t, line);
    for (int i = 0; i < p->nopt; i++) {
        snprintf(line, sizeof line, "    %d)  %s   -   %u vote%s", i + 1, p->opt[i], p->votes[i], p->votes[i] == 1 ? "" : "s");
        text_note(t, line);
    }
}

/* A poll as the server describes it: from an event (something changed)
 * or from the answer to asking how things stand. */
static void got_poll(const Msg *m, int event, uint32_t asked_room)
{
    uint32_t room = asked_room, flags = 0, mine = 0;
    size_t pos = 0, l;
    uint16_t id;
    const uint8_t *d;
    char *q = msg_dup_str(m, F_TEXT), *by = msg_dup_str(m, F_NICK), head[200];
    msg_get_u32(m, F_ROOM_ID, &room);
    msg_get_u32(m, F_FLAGS, &flags);
    PollState *p = poll_of(room), old;
    WMText *t = poll_text(room);
    if (p && t && *q) {
        old = *p;
        text_clean(q, 0);
        text_clean(by, 0);
        memset(p, 0, sizeof *p);
        p->have = 1;
        p->closed = (flags & FL_CLOSED) != 0;
        p->mine = -1;
        copy_str(p->q, sizeof p->q, q);
        copy_str(p->by, sizeof p->by, by);
        while (msg_next(m, &pos, &id, &d, &l))
            if (id == F_OPTION && l > 4 && p->nopt < 8) {
                p->votes[p->nopt] = rd32(d);
                size_t n = l - 4 < sizeof p->opt[0] - 1 ? l - 4 : sizeof p->opt[0] - 1;
                memcpy(p->opt[p->nopt], d + 4, n);
                text_clean(p->opt[p->nopt], 0);
                p->nopt++;
            }
        int same = old.have && !strcmp(old.q, p->q) && !strcmp(old.by, p->by);
        if (!event) {
            if (msg_get_u32(m, F_COUNT, &mine) && (int)mine < p->nopt)
                p->mine = (int)mine;
            if (!p->closed)
                text_note(t, "A poll is running here. Type /poll to see it and vote.");
        } else {
            if (same)
                p->mine = old.mine;             /* the server only reports totals; our own choice is remembered here */
            if (!same) {
                snprintf(head, sizeof head, "%s asks:", p->by);
                poll_print(t, p, head);
                text_note(t, "Vote with /vote and the number, or type /poll for the window.");
                play_named("news");
            } else if (p->closed && !old.closed)
                poll_print(t, p, "The poll has ended:");
        }
        if (A.poll_room == room)
            poll_fill();
    }
    free(q);
    free(by);
}

static void poll_vote_n(uint32_t room, int choice)
{
    PollState *p = poll_of(room);
    if (!need_conn() || !p)
        return;
    begin(T_POLL_VOTE);
    msg_u32(&rq, F_ROOM_ID, room);
    msg_u32(&rq, F_COUNT, (uint32_t)choice);
    submit(K_NONE, NULL, NULL, 0);
    if (p->have && !p->closed && choice >= 0 && choice < p->nopt)
        p->mine = choice;
}

/* "Question | choice | choice ..." */
static void poll_create(uint32_t room, const char *spec, WMWindow *owner)
{
    char buf[1200], *part, *save = NULL;
    int n = 0;
    if (!need_conn())
        return;
    copy_str(buf, sizeof buf, spec);
    begin(T_POLL_CREATE);
    msg_u32(&rq, F_ROOM_ID, room);
    for (part = strtok_r(buf, "|", &save); part; part = strtok_r(NULL, "|", &save)) {
        while (*part == ' ')
            part++;
        size_t l = strlen(part);
        while (l && part[l - 1] == ' ')
            part[--l] = 0;
        if (!*part)
            continue;
        msg_str(&rq, n ? F_NAME : F_TEXT, part);
        n++;
    }
    if (n < 3 || n > 9) {
        WMRunAlertPanel(A.scr, owner, "Poll", "Write the question and two to eight choices with | between them:\nLunch? | Pizza | Curry | Soup", "OK", NULL, NULL);
        return;                                 /* the request was only being built; nothing was sent */
    }
    submit(K_NONE, NULL, NULL, 0);
}

static void poll_close_win(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (A.pollwin) {
        WMDestroyWidget(A.pollwin);
        A.pollwin = NULL;
    }
}

static void poll_vote_btn(WMWidget *w, void *d)
{
    (void)w; (void)d;
    PollState *p = poll_of(A.poll_room);
    int row = WMGetListSelectedItemRow(A.polllist);
    if (!p || !p->have || p->closed || row < 0 || row >= p->nopt)
        return;
    poll_vote_n(A.poll_room, row);
    poll_fill();
}

static void poll_new_btn(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (!need_conn())
        return;
    char *spec = WMRunInputPanel(A.scr, A.pollwin, "New Poll", "Question, then the choices, with | between them:", "Lunch? | Pizza | Curry | Soup", "Start", "Cancel");
    if (spec) {
        poll_create(A.poll_room, spec, A.pollwin);
        wfree(spec);
    }
}

static void poll_end_btn(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (!need_conn())
        return;
    begin(T_POLL_CLOSE);
    msg_u32(&rq, F_ROOM_ID, A.poll_room);
    submit(K_NONE, NULL, NULL, 0);
}

static void show_poll(uint32_t room)
{
    A.poll_room = room;
    if (A.pollwin) {
        XMapRaised(A.dpy, WMWidgetXID(A.pollwin));
        poll_fill();
        return;
    }
    A.pollwin = WMCreateWindowWithStyle(A.scr, "poll", WMTitledWindowMask | WMClosableWindowMask | WMMiniaturizableWindowMask);
    WMResizeWidget(A.pollwin, 400, 300);
    WMSetWindowCloseAction(A.pollwin, poll_close_win, NULL);
    A.pollq = label(A.pollwin, "", 12, 8, 376, A.bold);
    A.pollby = label(A.pollwin, "", 12, 28, 376, A.small);
    WMSetLabelTextColor(A.pollby, A.dark);
    A.polllist = WMCreateList(A.pollwin);
    place(A.polllist, 12, 50, 376, 204);
    WMSetListDoubleAction(A.polllist, poll_vote_btn, NULL);
    place(button(A.pollwin, "Vote", poll_vote_btn), 12, 262, 80, 26);
    place(button(A.pollwin, "New Poll...", poll_new_btn), 196, 262, 96, 26);
    place(button(A.pollwin, "End Poll", poll_end_btn), 298, 262, 90, 26);
    show_window(A.pollwin);
    poll_fill();
}

static void poll_menu(void)
{
    show_poll(0);
}

/* "/poll ...", "/vote N" and "/endpoll" typed into the main chat or a
 * room. Returns 1 if the line was one of them. */
static int poll_command(const char *s, uint32_t room, WMWindow *owner)
{
    if (!strcmp(s, "/poll"))
        show_poll(room);
    else if (!strncmp(s, "/poll ", 6))
        poll_create(room, s + 6, owner);
    else if (!strncmp(s, "/vote ", 6)) {
        PollState *p = poll_of(room);
        int n = atoi(s + 6);
        if (p && p->have && n >= 1 && n <= p->nopt)
            poll_vote_n(room, n - 1);
        else
            WMRunAlertPanel(A.scr, owner, "Poll", "Give the number of one of the choices, as in /vote 2", "OK", NULL, NULL);
    } else if (!strcmp(s, "/endpoll")) {
        if (need_conn()) {
            begin(T_POLL_CLOSE);
            msg_u32(&rq, F_ROOM_ID, room);
            submit(K_NONE, NULL, NULL, 0);
        }
    } else
        return 0;
    return 1;
}

/* ------------------------------------------------------------ the server's welcome text */

static void welcome_hash(const char *text, char out[20])
{
    uint64_t h = 1469598103934665603ull;
    for (const unsigned char *p = (const unsigned char *)text; *p; p++)
        h = (h ^ *p) * 1099511628211ull;
    snprintf(out, 20, "%016llx", (unsigned long long)h);
}

/* Which welcome text (by its hash) was last read or accepted on this server. */
static int welcome_seen(const char *hash, int store)
{
    char key[300];
    snprintf(key, sizeof key, "%s:%d", A.host, A.port);
    if (store)
        ud_fresh();
    WMPropList *all = WMGetUDObjectForKey(A.ud, "Welcomes"), *k = WMCreatePLString(key);
    WMPropList *have = all && WMIsPLDictionary(all) ? WMGetFromPLDictionary(all, k) : NULL;
    int seen = have && WMIsPLString(have) && !strcmp(WMGetFromPLString(have), hash);
    if (store && !seen) {
        WMPropList *dict = all && WMIsPLDictionary(all) ? WMRetainPropList(all) : WMCreatePLDictionary(NULL, NULL);
        WMPropList *v = WMCreatePLString(hash);
        WMPutInPLDictionary(dict, k, v);
        WMSetUDObjectForKey(A.ud, dict, "Welcomes");
        WMSynchronizeUserDefaults(A.ud);
        WMReleasePropList(v);
        WMReleasePropList(dict);
    }
    WMReleasePropList(k);
    return seen;
}

static void welcome_agree(void)
{
    begin(T_AGREE);
    submit(K_AGREED, NULL, NULL, 0);
}

static void welcome_done(WMWidget *w, void *d)
{
    (void)w;
    int accept = d != NULL;
    if (!A.wwin)
        return;
    WMDestroyWidget(A.wwin);
    A.wwin = NULL;
    if (accept)
        welcome_seen(A.whash, 1);
    if (A.must_agree && A.conn) {
        if (accept)
            welcome_agree();
        else {
            rc_forget();
            disconnect("You did not accept the server's welcome text, so you were disconnected.");
        }
    }
}

static void welcome_refuse(WMWidget *w, void *d)
{
    (void)d;
    welcome_done(w, NULL);
}

/* The welcome text arrived. Text that was already read (or accepted) here
 * is not put in front of the user again, unless they asked to see it. */
static void got_banner(const Msg *m, int asked)
{
    char *text = msg_dup_str(m, F_TEXT), title[200];
    text_clean(text, 1);
    welcome_hash(text, A.whash);
    int seen = welcome_seen(A.whash, 0), must = A.must_agree && !asked;
    if (!*text || (seen && !asked)) {
        if (must)
            welcome_agree();
        free(text);
        return;
    }
    if (A.wwin) {
        WMDestroyWidget(A.wwin);
        A.wwin = NULL;
    }
    A.wwin = WMCreateWindowWithStyle(A.scr, "welcome", WMTitledWindowMask | (must ? 0 : WMClosableWindowMask));
    snprintf(title, sizeof title, "Welcome to %s", A.server);
    WMSetWindowTitle(A.wwin, title);
    WMResizeWidget(A.wwin, 480, 340);
    WMSetWindowCloseAction(A.wwin, welcome_done, A.wwin);
    WMText *t = make_text(A.wwin);
    place(t, 10, 10, 460, must ? 260 : 284);
    WMFreezeText(t);
    text_add(t, A.font, A.black, text);
    WMThawText(t);
    if (must) {
        WMSetLabelTextColor(label(A.wwin, "This server asks you to accept this before you can use it.", 10, 276, 460, A.small), A.dim);
        place(button(A.wwin, "Disconnect", welcome_refuse), 268, 302, 100, 26);
        WMButton *ok = WMCreateCommandButton(A.wwin);
        WMSetButtonText(ok, "I Accept");
        WMSetButtonAction(ok, welcome_done, A.wwin);
        place(ok, 376, 302, 94, 26);
    } else {
        WMButton *ok = WMCreateCommandButton(A.wwin);
        WMSetButtonText(ok, "OK");
        WMSetButtonAction(ok, welcome_done, A.wwin);
        place(ok, 384, 302, 86, 26);
    }
    show_window(A.wwin);
    XMapRaised(A.dpy, WMWidgetXID(A.wwin));
    free(text);
}

static void welcome_menu(void)
{
    if (!need_conn())
        return;
    begin(T_BANNER_GET);
    submit(K_BANNER, NULL, NULL, 1);            /* 1: asked for, so show it even if it was read before */
}

/* ------------------------------------------------------------ server settings (administrators) */

static void settings_free(void)
{
    for (int i = 0; i < A.nsets; i++)
        free(A.sets[i].value);
    A.nsets = 0;
}

static void settings_close(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (A.setwin) {
        WMDestroyWidget(A.setwin);
        A.setwin = NULL;
    }
    settings_free();
}

static void settings_reload(void)
{
    if (!A.conn)
        return;
    begin(T_CONFIG_GET);
    submit(K_CONFIG, NULL, NULL, 0);
}

/* Show the selected setting below the list: what it does, and its value
 * in a one-line field or, for a text of several lines, a bigger box. */
static void settings_select(WMWidget *w, void *d)
{
    (void)w; (void)d;
    int row = WMGetListSelectedItemRow(A.setlist);
    char hint[300];
    if (row < 0 || row >= A.nsets)
        return;
    Setting *s = &A.sets[row];
    int lines = !strcmp(s->kind, "lines");
    if (!strcmp(s->kind, "yesno"))
        snprintf(hint, sizeof hint, "%s  (yes or no; double-click the line to switch)", s->help);
    else if (strchr(s->kind, '|'))
        snprintf(hint, sizeof hint, "%s  (one of: %s)", s->help, s->kind);
    else
        copy_str(hint, sizeof hint, s->help);
    WMSetLabelText(A.sethelp, hint);
    WMSetTextFieldText(A.setfield, lines ? "" : s->value);
    WMClearText(A.settext);
    WMFreezeText(A.settext);
    if (lines)
        WMAppendTextStream(A.settext, s->value);
    WMThawText(A.settext);
    place(A.setfield, lines ? -4000 : 10, 252, 540, 24);        /* the one not in use is moved out of sight */
    place(A.settext, lines ? 10 : -4000, 252, 540, 118);
}

static void got_settings(const Msg *m)
{
    size_t pos = 0, l;
    uint16_t id;
    const uint8_t *d;
    if (!A.setwin)
        return;
    int sel = WMGetListSelectedItemRow(A.setlist);
    settings_free();
    WMClearList(A.setlist);
    while (msg_next(m, &pos, &id, &d, &l))
        if (id == F_SETTING && l < 20000) {
            /* name, kind and help are a line each; the value is the rest */
            char *all = strndup((const char *)d, l), *kind = strchr(all, '\n'), *help = kind ? strchr(kind + 1, '\n') : NULL;
            char *value = help ? strchr(help + 1, '\n') : NULL, line[200];
            if (value) {
                *kind++ = *help++ = *value++ = 0;
                A.sets = realloc(A.sets, sizeof(Setting) * (size_t)(A.nsets + 1));
                Setting *s = &A.sets[A.nsets++];
                copy_str(s->key, sizeof s->key, all);
                copy_str(s->kind, sizeof s->kind, kind);
                copy_str(s->help, sizeof s->help, help);
                text_clean(s->key, 0);
                text_clean(s->kind, 0);
                text_clean(s->help, 0);
                s->value = strdup(value);
                text_clean(s->value, 1);
                snprintf(line, sizeof line, "%s  =  %.120s", s->key, strchr(s->value, '\n') ? "(several lines)" : s->value);
                WMAddListItem(A.setlist, line);
            }
            free(all);
        }
    if (A.nsets) {
        WMSelectListItem(A.setlist, sel >= 0 && sel < A.nsets ? sel : 0);
        settings_select(NULL, NULL);
    }
}

static void settings_set(WMWidget *w, void *d)
{
    (void)w; (void)d;
    int row = WMGetListSelectedItemRow(A.setlist);
    if (row < 0 || row >= A.nsets || !need_conn())
        return;
    int lines = !strcmp(A.sets[row].kind, "lines");
    char *v = lines ? WMGetTextStream(A.settext) : field(A.setfield);
    begin(T_CONFIG_SET);
    msg_str(&rq, F_NAME, A.sets[row].key);
    msg_str(&rq, F_TEXT, v ? v : "");
    submit(K_CONFIGSET, NULL, NULL, 0);
    if (v)
        wfree(v);
}

/* Double-click on a yes-or-no setting flips it. */
static void settings_flip(WMWidget *w, void *d)
{
    (void)w; (void)d;
    int row = WMGetListSelectedItemRow(A.setlist);
    if (row < 0 || row >= A.nsets || strcmp(A.sets[row].kind, "yesno") || !need_conn())
        return;
    begin(T_CONFIG_SET);
    msg_str(&rq, F_NAME, A.sets[row].key);
    msg_str(&rq, F_TEXT, !strcmp(A.sets[row].value, "yes") ? "no" : "yes");
    submit(K_CONFIGSET, NULL, NULL, 0);
}

static void show_settings(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (!need_conn())
        return;
    if (!(A.perms & P_ACCOUNTS)) {
        WMRunAlertPanel(A.scr, A.win, "Server Settings", "Only administrators can change the server's settings.", "OK", NULL, NULL);
        return;
    }
    if (A.setwin) {
        XMapRaised(A.dpy, WMWidgetXID(A.setwin));
        return;
    }
    A.setwin = WMCreateWindowWithStyle(A.scr, "settings", WMTitledWindowMask | WMClosableWindowMask | WMMiniaturizableWindowMask);
    WMSetWindowTitle(A.setwin, "Server Settings");
    WMResizeWidget(A.setwin, 560, 420);
    WMSetWindowCloseAction(A.setwin, settings_close, NULL);
    A.setlist = WMCreateList(A.setwin);
    place(A.setlist, 10, 10, 540, 200);
    WMSetListAction(A.setlist, settings_select, NULL);
    WMSetListDoubleAction(A.setlist, settings_flip, NULL);
    A.sethelp = label(A.setwin, "", 10, 218, 540, NULL);
    WMResizeWidget(A.sethelp, 540, 30);
    A.setfield = WMCreateTextField(A.setwin);
    A.settext = WMCreateText(A.setwin);
    WMSetTextHasVerticalScroller(A.settext, True);
    WMSetTextRelief(A.settext, WRSunken);
    WMSetTextEditable(A.settext, True);
    place(A.setfield, 10, 252, 540, 24);
    place(A.settext, -4000, 252, 540, 118);
    WMSetLabelTextColor(label(A.setwin, "Changes apply at once and are written to the server's config.toml.", 10, 386, 360, A.small), A.dim);
    place(button(A.setwin, "Set", settings_set), 464, 382, 86, 26);
    show_window(A.setwin);
    settings_reload();
}

/* ------------------------------------------------------------ files dropped onto a window */

static void upload_path(const char *path_in);

static int looks_like_picture(const char *path)
{
    static const char *ext[] = { ".png", ".jpg", ".jpeg", ".gif", ".xpm", ".tif", ".tiff", ".ppm", ".bmp", ".webp" };
    const char *dot = strrchr(path, '.');
    for (int i = 0; dot && i < 10; i++)
        if (!strcasecmp(dot, ext[i]))
            return 1;
    return 0;
}

/* "file:///home/me/My%20File.png" to a path. Other kinds of address are refused. */
static int uri_to_path(const char *uri, size_t len, char *out, size_t n)
{
    size_t k = 0;
    if (len < 8 || strncmp(uri, "file://", 7))
        return 0;
    const char *p = uri + 7, *end = uri + len;
    if (*p != '/') {                            /* file://hostname/path: only this computer's own name is ours to read */
        const char *slash = memchr(p, '/', (size_t)(end - p));
        char host[256];
        if (!slash || gethostname(host, sizeof host) || (size_t)(slash - p) != strlen(host) || strncmp(p, host, strlen(host)))
            if (!slash || (size_t)(slash - p) != 9 || strncmp(p, "localhost", 9))
                return 0;
        p = slash;
    }
    for (; p < end && k + 1 < n; p++) {
        if (*p == '%' && p + 2 < end && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2])) {
            char hex[3] = { p[1], p[2], 0 };
            out[k++] = (char)strtol(hex, NULL, 16);
            p += 2;
        } else
            out[k++] = *p;
    }
    out[k] = 0;
    return k > 0 && !memchr(out, 0, k) ? 1 : 0;
}

static WMDragOperationType drop_allowed(WMView *self, WMDragOperationType request, WMArray *types)
{
    (void)self; (void)request; (void)types;
    return WDOperationCopy;
}

static WMArray *drop_types(void)
{
    static WMArray *a;
    if (!a) {
        a = WMCreateArray(1);
        WMAddToArray(a, "text/uri-list");
    }
    return a;
}

static WMArray *drop_required(WMView *self, WMDragOperationType request, WMArray *source)
{
    (void)self; (void)request;
    WMArrayIterator it;
    char *type;
    WM_ITERATE_ARRAY(source, type, it)
        if (!strcmp(type, "text/uri-list"))
            return drop_types();
    return NULL;
}

/* Where the drop landed decides what it means: the file list uploads, a
 * chat view or its typing line shows a picture there. */
static void drop_perform(WMView *self, WMArray *datas, WMArray *ops, WMPoint *where)
{
    (void)ops; (void)where;
    WMData *data = WMGetArrayItemCount(datas) ? WMGetFromArray(datas, 0) : NULL;
    if (!data || !A.conn)
        return;
    const char *bytes = WMDataBytes(data), *end = bytes + WMGetDataLength(data);
    Room *room = NULL;
    PM *pm = NULL;
    int files = self == WMWidgetView(A.files), chat = self == WMWidgetView(A.chat) || self == WMWidgetView(A.input);
    for (Room *r = A.rooms; r; r = r->next)
        if (self == WMWidgetView(r->text) || self == WMWidgetView(r->in))
            room = r;
    for (PM *p = A.pms; p; p = p->next)
        if (self == WMWidgetView(p->text) || self == WMWidgetView(p->in))
            pm = p;
    int sent = 0;
    User *on = NULL;
    if (self == WMWidgetView(A.users)) {        /* on someone's name: straight to them */
        Window r, c;                            /* asked of X: the point WINGs passes on is not relative to the list */
        int rx, ry, x, y = -1;
        unsigned mask;
        XQueryPointer(A.dpy, WMWidgetXID(A.users), &r, &c, &rx, &ry, &x, &y, &mask);
        int row = WMGetListPosition(A.users) + y / (int)WMGetListItemHeight(A.users);
        if (y >= 0 && row >= 0 && row < A.nu)
            on = &A.u[row];
        if (!on)
            return;
    }
    uint32_t on_id = on ? on->id : 0;
    char on_nick[100];
    copy_str(on_nick, sizeof on_nick, on ? on->nick : "");
    while (bytes < end) {
        const char *nl = memchr(bytes, '\n', (size_t)(end - bytes));
        size_t len = nl ? (size_t)(nl - bytes) : (size_t)(end - bytes);
        char path[4096];
        while (len && (bytes[len - 1] == '\r' || bytes[len - 1] == ' '))
            len--;
        if (len && bytes[0] != '#' && uri_to_path(bytes, len, path, sizeof path)) {
            if (on_id) {
                if (!sent++)
                    send_file_to(on_id, on_nick, path);
                else
                    alert("One file at a time, please: only the first one is being sent.");
            } else if (files)
                upload_path(path);
            else if (pm && !looks_like_picture(path))
                send_file(pm, path);
            else if (!looks_like_picture(path))
                alert("Only pictures can be dropped into a chat. To share %s, drop it on the file list in the Files tab.", strrchr(path, '/') ? strrchr(path, '/') + 1 : path);
            else if (sent++)
                alert("One picture at a time, please: only the first one was shown.");
            else if (pm && pm->uid)
                picture_send(path, 0, pm->uid, pm->text);
            else if (room)
                picture_send(path, room->id, 0, NULL);
            else if (chat)
                picture_send(path, 0, 0, NULL);
        }
        bytes = nl ? nl + 1 : end;
    }
    if (files)
        queue_changed();
}

/* Let files be dropped on this widget. */
static void drop_here(WMWidget *w)
{
    static WMDragDestinationProcs procs = { NULL, drop_required, drop_allowed, NULL, drop_perform, NULL };
    WMRegisterViewForDraggedTypes(WMWidgetView(w), drop_types());
    WMSetViewDragDestinationProcs(WMWidgetView(w), &procs);
}
