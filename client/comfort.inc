/* comfort.inc - part of main.c (included there, not compiled by itself).
 *
 * Preferences, the look of chat, reconnecting after a dropped connection,
 * ignoring people, away, looking someone up, sound levels and push to talk,
 * and chat logs. */

/* ------------------------------------------------------------ preferences kept in the defaults */

static int pref_yes(const char *key, int dflt)
{
    char *v = WMGetUDStringForKey(A.ud, key);
    return v && *v ? !strcasecmp(v, "YES") : dflt;
}

static int pref_int(const char *key, int dflt, int lo, int hi)
{
    char *v = WMGetUDStringForKey(A.ud, key);
    int n = v && *v ? atoi(v) : dflt;
    return n < lo ? lo : n > hi ? hi : n;
}

static void pref_put(const char *key, const char *value)
{
    WMSetUDStringForKey(A.ud, value, key);
}

static void pref_put_int(const char *key, int n)
{
    char b[24];
    snprintf(b, sizeof b, "%d", n);
    pref_put(key, b);
}

/* ------------------------------------------------------------ the look of chat */

/* Chat views have their own colours and fonts, so that they can be dark
 * and larger than the rest of the windows. Read once, at startup. */
/* 0 light, 1 dark, 2 the colours of the Window Maker theme */
static int pref_look(void)
{
    int r = pref_int("ChatLook", -1, -1, 2);
    return r < 0 ? pref_yes("DarkChat", 0) : r;
}

static void theme_load(void)
{
    int look = pref_look(), dark = look == 1, size = pref_int("ChatSize", 12, 9, 24);
    A.cfont = WMSystemFontOfSize(A.scr, size);
    A.cbold = WMBoldSystemFontOfSize(A.scr, size);
    A.csmall = WMSystemFontOfSize(A.scr, size > 11 ? size - 2 : size);
    if (look == 2 && wm_theme())
        return;
    if (dark) {
        A.c_bg = WMCreateRGBColor(A.scr, 0x1e1e, 0x1f1f, 0x2424, False);
        A.c_text = WMCreateRGBColor(A.scr, 0xe6e6, 0xe6e6, 0xe6e6, False);
        A.c_dim = WMCreateRGBColor(A.scr, 0x8a8a, 0x8f8f, 0x9898, False);
        A.c_nick = WMCreateRGBColor(A.scr, 0x7f7f, 0xb4b4, 0xffff, False);
        A.c_me = WMCreateRGBColor(A.scr, 0xb0b0, 0xb6b6, 0xc0c0, False);
        A.c_emote = WMCreateRGBColor(A.scr, 0xc9c9, 0xa6a6, 0xffff, False);
        A.c_link = WMCreateRGBColor(A.scr, 0x6f6f, 0xd0d0, 0xd0d0, False);
        A.c_alert = WMCreateRGBColor(A.scr, 0xffff, 0x7a7a, 0x7a7a, False);
        A.bg_rgb[0] = 0x1e; A.bg_rgb[1] = 0x1f; A.bg_rgb[2] = 0x24;
    } else {
        A.c_bg = A.white;
        A.c_text = A.black;
        A.c_dim = A.dark;
        A.c_nick = A.blue;
        A.c_me = A.dark;
        A.c_emote = A.navy;
        A.c_link = WMCreateRGBColor(A.scr, 0x1a1a, 0x6a6a, 0x8a8a, False);
        A.c_alert = A.red;
        A.bg_rgb[0] = A.bg_rgb[1] = A.bg_rgb[2] = 255;
    }
}

static void chat_style(WMText *t)
{
    WMSetTextBackgroundColor(t, A.c_bg);
    WMSetTextForegroundColor(t, A.c_text);
    WMSetTextDefaultFont(t, A.cfont);
    WMSetTextDefaultColor(t, A.c_text);
    WMSetTextDelegate(t, &chat_delegate);
}

/* ------------------------------------------------------------ ignoring people */

static void ignore_load(void)
{
    for (int i = 0; i < A.nign; i++)
        free(A.ign[i]);
    A.nign = 0;
    WMPropList *l = WMGetUDObjectForKey(A.ud, "Ignored");
    if (!l || !WMIsPLArray(l))
        return;
    int n = WMGetPropListItemCount(l);
    for (int i = 0; i < n && i < 500; i++) {
        WMPropList *it = WMGetFromPLArray(l, i);
        if (it && WMIsPLString(it)) {
            A.ign = realloc(A.ign, sizeof(char *) * (size_t)(A.nign + 1));
            A.ign[A.nign++] = strdup(WMGetFromPLString(it));
        }
    }
}

static int is_ignored(const char *nick)
{
    for (int i = 0; i < A.nign; i++)
        if (!strcasecmp(A.ign[i], nick))
            return 1;
    return 0;
}

/* Is this user (by their number on this connection) someone we ignore? */
static int ignored_id(uint32_t uid)
{
    User *u = A.nign ? find_user(uid) : NULL;
    return u && u->id != A.myid && is_ignored(u->nick);
}

static void ignore_set(const char *nick, int on)
{
    ud_fresh();
    ignore_load();
    WMPropList *l = WMCreatePLArray(NULL);
    for (int i = 0; i < A.nign; i++)
        if (strcasecmp(A.ign[i], nick)) {
            WMPropList *s = WMCreatePLString(A.ign[i]);
            WMAddToPLArray(l, s);
            WMReleasePropList(s);
        }
    if (on) {
        WMPropList *s = WMCreatePLString(nick);
        WMAddToPLArray(l, s);
        WMReleasePropList(s);
    }
    WMSetUDObjectForKey(A.ud, l, "Ignored");
    WMSynchronizeUserDefaults(A.ud);
    WMReleasePropList(l);
    ignore_load();
    WMRedisplayWidget(A.users);
    for (Room *r = A.rooms; r; r = r->next)
        WMRedisplayWidget(r->list);
    if (on)
        chat_note("Ignoring %s: their chat, messages, pictures, sounds and voice are hidden from you. Choose Ignore again to undo.", nick);
    else
        chat_note("No longer ignoring %s.", nick);
}

static void ignore_toggle(WMWidget *w, void *d)
{
    (void)w; (void)d;
    int row = WMGetListSelectedItemRow(A.users);
    if (row < 0 || row >= A.nu) {
        WMRunAlertPanel(A.scr, A.win, "Ignore", "Select someone in the user list first.", "OK", NULL, NULL);
        return;
    }
    if (A.u[row].id == A.myid)
        return;
    ignore_set(A.u[row].nick, !is_ignored(A.u[row].nick));
}

/* ------------------------------------------------------------ away */

static void set_away(int on, int automatic)
{
    if (!A.conn || on == A.away)
        return;
    A.away = on;
    A.away_auto = on && automatic;
    begin(T_SET_STATUS);
    msg_u32(&rq, F_FLAGS, on ? UF_AWAY : 0);
    submit(K_QUIET, NULL, NULL, 0);
    chat_note("%s", !on ? "You are back." : automatic ? "You are marked away (nothing typed or clicked for a while)." : "You are marked away. Choose Away again when you are back.");
}

static void away_toggle(void)
{
    if (need_conn())
        set_away(!A.away, 0);
}

/* Called for every key and button press in any Kodiak window. */
static void user_active(void)
{
    A.last_input = time(NULL);
    if (A.away && A.away_auto)
        set_away(0, 0);
}

static void away_tick(void)
{
    int mins = pref_int("AwayMinutes", 10, 0, 1440);
    if (A.conn && !A.away && mins && A.last_input && time(NULL) - A.last_input >= mins * 60)
        set_away(1, 1);
}

/* Tell the server the line about ourselves (after logging in, and when it changes). */
static void send_about(void)
{
    char *a = WMGetUDStringForKey(A.ud, "About");
    if (!A.conn)
        return;
    begin(T_SET_STATUS);
    msg_str(&rq, F_TEXT, a ? a : "");
    submit(K_QUIET, NULL, NULL, 0);
}

/* ------------------------------------------------------------ looking someone up */

static void info_close(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (A.iwin) {
        WMDestroyWidget(A.iwin);
        A.iwin = NULL;
    }
}

static void info_message(WMWidget *w, void *d)
{
    (void)w; (void)d;
    User *u = find_user(A.info_uid);
    if (!u || u->id == A.myid)
        return;
    if (!(A.perms & P_PM))
        WMRunAlertPanel(A.scr, A.iwin, "Kodiak", "Guests cannot send private messages on this server.", "OK", NULL, NULL);
    else
        pm_open(u->id, u->nick, 1);
}

static void info_ignore(WMWidget *w, void *d)
{
    (void)w; (void)d;
    User *u = find_user(A.info_uid);
    if (u && u->id != A.myid) {
        ignore_set(u->nick, !is_ignored(u->nick));
        info_close(NULL, NULL);
    }
}

static void show_user_info(WMWidget *w, void *d)
{
    (void)w; (void)d;
    int row = WMGetListSelectedItemRow(A.users);
    if (!need_conn())
        return;
    if (row < 0 || row >= A.nu) {
        WMRunAlertPanel(A.scr, A.win, "User Info", "Select someone in the user list first.", "OK", NULL, NULL);
        return;
    }
    begin(T_USER_INFO);
    msg_u32(&rq, F_USER_ID, A.u[row].id);
    submit(K_USERINFO, NULL, NULL, 0);
}

static void got_user_info(const Msg *m)
{
    char *nick = msg_dup_str(m, F_NICK), *about = msg_dup_str(m, F_TEXT), *login = msg_dup_str(m, F_LOGIN), *host = msg_dup_str(m, F_HOST);
    char line[300], when[40];
    uint32_t flags = 0, idle = 0;
    uint64_t since = 0;
    size_t l;
    const uint8_t *k = msg_get(m, F_KIND, &l);
    int member = k && l == 1 && k[0] == 1;
    text_clean(nick, 0);
    text_clean(about, 0);
    text_clean(login, 0);
    text_clean(host, 0);
    msg_get_u32(m, F_USER_ID, &A.info_uid);
    msg_get_u32(m, F_FLAGS, &flags);
    msg_get_u32(m, F_COUNT, &idle);
    msg_get_u64(m, F_TIME, &since);
    info_close(NULL, NULL);
    A.iwin = WMCreateWindowWithStyle(A.scr, "userinfo", WMTitledWindowMask | WMClosableWindowMask);
    WMSetWindowTitle(A.iwin, "User Info");
    WMResizeWidget(A.iwin, 380, 178);
    WMSetWindowCloseAction(A.iwin, info_close, NULL);
    label(A.iwin, nick, 12, 10, 356, A.bold);
    label(A.iwin, *about ? about : "(has not written anything about themselves)", 12, 32, 356, NULL);
    snprintf(line, sizeof line, "%s%s%s", member ? "Has an account here" : "Guest", flags & UF_AWAY ? ", away" : "",
             is_ignored(nick) ? ", ignored by you" : "");
    WMSetLabelTextColor(label(A.iwin, line, 12, 58, 356, A.small), A.dim);
    time_t tt = (time_t)since;
    fmt_time(when, sizeof when, "%H:%M on %d %b", tt);
    if (idle < 120)
        snprintf(line, sizeof line, "Connected since %s, active just now", when);
    else
        snprintf(line, sizeof line, "Connected since %s, last wrote %u minutes ago", when, idle / 60);
    WMSetLabelTextColor(label(A.iwin, line, 12, 76, 356, A.small), A.dim);
    if (*host) {
        snprintf(line, sizeof line, "Account: %s    Address: %s", *login ? login : "(none)", host);
        WMSetLabelTextColor(label(A.iwin, line, 12, 94, 356, A.small), A.dim);
    }
    WMButton *bm = button(A.iwin, "Message", info_message), *bi = button(A.iwin, is_ignored(nick) ? "Stop Ignoring" : "Ignore", info_ignore);
    place(bm, 12, 138, 100, 26);
    place(bi, 118, 138, 120, 26);
    WMSetButtonEnabled(bm, A.info_uid != A.myid);       /* nothing to send or hide from yourself */
    WMSetButtonEnabled(bi, A.info_uid != A.myid);
    place(button(A.iwin, "Close", info_close), 282, 138, 86, 26);
    show_window(A.iwin);
    free(nick);
    free(about);
    free(login);
    free(host);
}

/* ------------------------------------------------------------ push to talk */

static void ptt_load(void)
{
    char *name = WMGetUDStringForKey(A.ud, "TalkKey");
    KeySym ks = XStringToKeysym(name && *name ? name : "F8");
    A.ptt = pref_yes("PushToTalk", 0);
    A.ptt_code = ks != NoSymbol ? XKeysymToKeycode(A.dpy, ks) : 0;
}

/* The talk key is taken from the whole desktop only while it has a use:
 * push to talk is on and a room's Talk (or a call) is ticked. */
static void ptt_update(void)
{
    Window root = DefaultRootWindow(A.dpy);
    int want = A.ptt && A.ptt_code && (A.talk_room || A.call_uid);
    if (A.ptt_grabbed && (!want || A.ptt_grabbed != A.ptt_code)) {
        XUngrabKey(A.dpy, A.ptt_grabbed, AnyModifier, root);
        A.ptt_grabbed = 0;
        if (A.ptt_down) {
            voice_talk(0);
            A.ptt_down = 0;
        }
    }
    if (want && !A.ptt_grabbed) {
        XGrabKey(A.dpy, A.ptt_code, AnyModifier, root, False, GrabModeAsync, GrabModeAsync);
        A.ptt_grabbed = A.ptt_code;
    }
}

/* The microphone for a room or a call that was just ticked: open now, or,
 * with push to talk, only while the key is held. */
static int mic_open(void)
{
    return A.ptt ? 0 : voice_talk(1);
}

static void mic_close(void)
{
    voice_talk(0);
    A.ptt_down = 0;
}

/* Returns 1 when the event was the talk key and has been dealt with. */
static int ptt_event(XEvent *ev)
{
    if (!A.ptt_grabbed || (ev->type != KeyPress && ev->type != KeyRelease) || (int)ev->xkey.keycode != A.ptt_grabbed)
        return 0;
    int down = ev->type == KeyPress;
    if (down == A.ptt_down)
        return 1;
    A.ptt_down = down;
    if (!down)
        voice_talk(0);
    else if (voice_talk(1)) {
        A.ptt_down = 0;
        chat_note("%s", voice_error());
    }
    return 1;
}

/* ------------------------------------------------------------ chat logs */

static void log_base(char *out, size_t n)
{
    const char *x = getenv("XDG_DATA_HOME"), *h = getenv("HOME");
    if (x && *x)
        snprintf(out, n, "%s/kodiak/logs", x);
    else
        snprintf(out, n, "%s/.local/share/kodiak/logs", h ? h : "/tmp");
}

/* A server, room or person's name as a file name. */
static void log_name(char *out, size_t n, const char *in)
{
    size_t k = 0;
    for (; *in && k + 1 < n && k < 80; in++) {
        unsigned char c = (unsigned char)*in;
        int keep = isalnum(c) || c == '-' || c == '_' || c >= 0x80 || (c == '.' && k > 0);
        out[k++] = keep ? (char)c : '_';
    }
    out[k] = 0;
    if (!k)
        snprintf(out, n, "_");
}

static int mkdirs(const char *path)
{
    char p[1400];
    copy_str(p, sizeof p, path);
    for (char *s = p + 1; *s; s++)
        if (*s == '/') {
            *s = 0;
            mkdir(p, 0700);
            *s = '/';
        }
    return mkdir(p, 0700) && errno != EEXIST;
}

/* One line of chat as it is shown, appended to that conversation's file. */
static void log_chat(WMText *t, const char *nick, const char *text, int emote)
{
    char base[900], host[100], where[120], name[90], path[1300], ts[32];
    if (text_batch || !A.host[0] || !pref_yes("ChatLogs", 1))
        return;                                 /* earlier chat replayed by the server is not logged twice */
    where[0] = 0;
    if (t == A.chat)
        snprintf(where, sizeof where, "main");
    for (Room *r = A.rooms; r && !where[0]; r = r->next)
        if (r->text == t) {
            log_name(name, sizeof name, r->name);
            snprintf(where, sizeof where, "room-%s", name);
        }
    for (PM *p = A.pms; p && !where[0]; p = p->next)
        if (p->text == t) {
            log_name(name, sizeof name, p->nick);
            snprintf(where, sizeof where, "with-%s", name);
        }
    if (!where[0])
        return;
    log_base(base, sizeof base);
    log_name(host, sizeof host, A.host);
    snprintf(path, sizeof path, "%s/%s", base, host);
    if (mkdirs(path))
        return;
    snprintf(path, sizeof path, "%s/%s/%s.log", base, host, where);
    int fd = open(path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0)
        return;
    time_t now = time(NULL);
    fmt_time(ts, sizeof ts, "%Y-%m-%d %H:%M", now);
    dprintf(fd, emote ? "%s * %s %s\n" : "%s <%s> %s\n", ts, nick, text);
    close(fd);
}

static void logsearch_close(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (A.lswin) {
        WMDestroyWidget(A.lswin);
        A.lswin = NULL;
    }
}

static int logsearch_file(const char *path, const char *title, const char *what, int *found)
{
    FILE *f = fopen(path, "r");
    char line[4200];
    int here = 0;
    if (!f)
        return 0;
    while (*found < 400 && fgets(line, sizeof line, f)) {
        line[strcspn(line, "\n")] = 0;
        if (!strcasestr(line, what))
            continue;
        text_clean(line, 0);
        if (!here++) {
            char head[420];
            snprintf(head, sizeof head, "%s%s", *found ? "\n\n" : "", title);
            text_add(A.lstext, A.bold, A.black, head);
        }
        char shown[4300];
        snprintf(shown, sizeof shown, "\n    %s", line);
        text_add(A.lstext, A.font, A.black, shown);
        (*found)++;
    }
    fclose(f);
    return here;
}

static void logsearch_go(WMWidget *w, void *d)
{
    (void)w; (void)d;
    char base[900], sub[1200], path[1500], title[400], *what = field(A.lsfield);
    int found = 0;
    WMClearText(A.lstext);
    WMFreezeText(A.lstext);
    log_base(base, sizeof base);
    DIR *top = *what ? opendir(base) : NULL;
    struct dirent *s, *e;
    while (top && (s = readdir(top))) {
        if (s->d_name[0] == '.')
            continue;
        snprintf(sub, sizeof sub, "%s/%s", base, s->d_name);
        DIR *sd = opendir(sub);
        while (sd && (e = readdir(sd))) {
            size_t n = strlen(e->d_name);
            if (e->d_name[0] == '.' || n < 5 || strcmp(e->d_name + n - 4, ".log"))
                continue;
            snprintf(path, sizeof path, "%s/%s", sub, e->d_name);
            snprintf(title, sizeof title, "%s  /  %.*s", s->d_name, (int)(n - 4), e->d_name);
            logsearch_file(path, title, what, &found);
        }
        if (sd)
            closedir(sd);
    }
    if (top)
        closedir(top);
    if (!*what)
        text_add(A.lstext, A.font, A.dark, "Type a word or a name and press Search.");
    else if (!found)
        text_add(A.lstext, A.font, A.dark, "Nothing found in the chat logs.");
    else if (found >= 400)
        text_add(A.lstext, A.font, A.dark, "\n\nOnly the first 400 lines are shown. Search for something more exact.");
    WMThawText(A.lstext);
    wfree(what);
}

static void logsearch_return(void *self, WMNotification *n)
{
    (void)self;
    if ((long)WMGetNotificationClientData(n) == WMReturnTextMovement)
        logsearch_go(NULL, NULL);
}

static void show_logsearch(WMWidget *w, void *d)
{
    (void)w; (void)d;
    char base[900], hint[1000];
    if (A.lswin) {
        XMapRaised(A.dpy, WMWidgetXID(A.lswin));
        return;
    }
    A.lswin = WMCreateWindowWithStyle(A.scr, "logsearch", WMTitledWindowMask | WMClosableWindowMask | WMMiniaturizableWindowMask);
    WMSetWindowTitle(A.lswin, "Search Chat Logs");
    WMResizeWidget(A.lswin, 560, 400);
    WMSetWindowCloseAction(A.lswin, logsearch_close, NULL);
    A.lsfield = WMCreateTextField(A.lswin);
    place(A.lsfield, 10, 10, 446, 24);
    WMAddNotificationObserver(logsearch_return, A.lswin, WMTextDidEndEditingNotification, A.lsfield);
    place(button(A.lswin, "Search", logsearch_go), 464, 9, 86, 26);
    A.lstext = make_text(A.lswin);
    place(A.lstext, 10, 42, 540, 326);
    log_base(base, sizeof base);
    snprintf(hint, sizeof hint, "Logs are plain text files in %s", base);
    WMSetLabelTextColor(label(A.lswin, hint, 10, 374, 540, A.small), A.dim);
    show_window(A.lswin);
    logsearch_go(NULL, NULL);
    WMSetFocusToWidget(A.lsfield);
}

/* ------------------------------------------------------------ the Preferences window */

static void audio_levels(void)
{
    audio_set_volume(0, pref_int("VolVoice", 100, 0, 150));
    audio_set_volume(1, pref_int("VolMusic", 100, 0, 150));
    audio_set_volume(2, pref_int("VolSounds", 100, 0, 150));
}

static void prefs_close(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (A.prefwin) {
        WMDestroyWidget(A.prefwin);
        A.prefwin = NULL;
    }
    audio_levels();                     /* a slider moved and not saved goes back */
}

/* Sliders are heard at once, so levels can be set by ear. */
static void prefs_slide(WMWidget *w, void *d)
{
    audio_set_volume((int)(long)d, WMGetSliderValue((WMSlider *)w));
}

static void prefs_save(WMWidget *w, void *d)
{
    (void)w; (void)d;
    static const char *vol[3] = { "VolVoice", "VolMusic", "VolSounds" };
    char *away = field(A.pf_away), *about = field(A.pf_about), *key = field(A.pf_key);
    int dark = WMGetPopUpButtonSelectedItem(A.pf_dark), size = 10 + 2 * WMGetPopUpButtonSelectedItem(A.pf_size);
    int look = dark != pref_look() || size != pref_int("ChatSize", 12, 9, 24);
    if (WMGetButtonSelected(A.pf_ptt) && XStringToKeysym(*key ? key : "F8") == NoSymbol) {
        WMRunAlertPanel(A.scr, A.prefwin, "Preferences",
                        "That is not the name of a key. Use names such as F8, Pause, Scroll_Lock or Control_R.", "OK", NULL, NULL);
        wfree(away); wfree(about); wfree(key);
        return;
    }
    text_clean(about, 0);
    ud_fresh();
    int noise = WMGetButtonSelected(A.pf_noise), echo = WMGetButtonSelected(A.pf_echo);
    int cleaner = noise != pref_yes("NoiseSuppression", 1) || echo != pref_yes("EchoCancellation", 1);
    pref_put("NoiseSuppression", noise ? "YES" : "NO");
    pref_put("EchoCancellation", echo ? "YES" : "NO");
    voice_clean(noise, echo);
    pref_put("AutoReconnect", WMGetButtonSelected(A.pf_rc) ? "YES" : "NO");
    pref_put("ChatLogs", WMGetButtonSelected(A.pf_logs) ? "YES" : "NO");
    pref_put_int("AwayMinutes", atoi(away) < 0 ? 0 : atoi(away));
    pref_put("About", about);
    for (int i = 0; i < 3; i++)
        pref_put_int(vol[i], WMGetSliderValue(A.pf_vol[i]));
    pref_put("PushToTalk", WMGetButtonSelected(A.pf_ptt) ? "YES" : "NO");
    pref_put("TalkKey", *key ? key : "F8");
    pref_put("DarkChat", dark == 1 ? "YES" : "NO");      /* what versions before 0.8 look at */
    pref_put_int("ChatLook", dark);
    pref_put_int("ChatSize", size);
    WMSynchronizeUserDefaults(A.ud);
    wfree(away); wfree(about); wfree(key);

    /* push to talk may have changed under a microphone that is open */
    int was = A.ptt;
    ptt_load();
    if ((was != A.ptt || cleaner) && (A.talk_room || A.call_uid)) {
        mic_close();
        if (mic_open())
            chat_note("%s", voice_error());
    }
    ptt_update();
    send_about();
    prefs_close(NULL, NULL);
    if (look)
        alert("The colours and the text size take effect the next time you start Kodiak.");
    flush_alerts();
}

static WMButton *pref_switch(const char *text, int y, int on)
{
    WMButton *b = WMCreateSwitchButton(A.prefwin);
    WMSetButtonText(b, text);
    place(b, 14, y, 400, 20);
    WMSetButtonSelected(b, on);
    return b;
}

static void show_prefs(WMWidget *w, void *d)
{
    (void)w; (void)d;
    static const char *vname[3] = { "Voice:", "Music:", "Effects:" }, *vkey[3] = { "VolVoice", "VolMusic", "VolSounds" };
    char num[24], *about = WMGetUDStringForKey(A.ud, "About"), *key = WMGetUDStringForKey(A.ud, "TalkKey");
    if (A.prefwin) {
        XMapRaised(A.dpy, WMWidgetXID(A.prefwin));
        return;
    }
    A.prefwin = WMCreateWindowWithStyle(A.scr, "preferences", WMTitledWindowMask | WMClosableWindowMask | WMMiniaturizableWindowMask);
    WMSetWindowTitle(A.prefwin, "Preferences");
    WMResizeWidget(A.prefwin, 430, 510);
    WMSetWindowCloseAction(A.prefwin, prefs_close, NULL);

    label(A.prefwin, "Connection", 12, 8, 200, A.bold);
    A.pf_rc = pref_switch("Reconnect by itself when the connection is lost", 30, pref_yes("AutoReconnect", 1));
    A.pf_logs = pref_switch("Keep chat logs on this computer", 52, pref_yes("ChatLogs", 1));
    label(A.prefwin, "Mark me away after", 14, 80, 126, NULL);
    A.pf_away = WMCreateTextField(A.prefwin);
    place(A.pf_away, 142, 77, 44, 24);
    snprintf(num, sizeof num, "%d", pref_int("AwayMinutes", 10, 0, 1440));
    WMSetTextFieldText(A.pf_away, num);
    label(A.prefwin, "minutes without typing (0 = never)", 192, 80, 230, NULL);
    label(A.prefwin, "About me:", 14, 110, 70, NULL);
    A.pf_about = WMCreateTextField(A.prefwin);
    place(A.pf_about, 86, 107, 330, 24);
    WMSetTextFieldText(A.pf_about, about ? about : "");

    label(A.prefwin, "Sound", 12, 144, 200, A.bold);
    for (int i = 0; i < 3; i++) {
        WMSetLabelTextAlignment(label(A.prefwin, vname[i], 14, 168 + i * 26, 56, NULL), WARight);
        A.pf_vol[i] = WMCreateSlider(A.prefwin);
        place(A.pf_vol[i], 78, 168 + i * 26, 300, 18);
        WMSetSliderMinValue(A.pf_vol[i], 0);
        WMSetSliderMaxValue(A.pf_vol[i], 150);
        WMSetSliderValue(A.pf_vol[i], pref_int(vkey[i], 100, 0, 150));
        WMSetSliderContinuous(A.pf_vol[i], True);
        WMSetSliderAction(A.pf_vol[i], prefs_slide, (void *)(long)i);
    }
    WMSetLabelTextColor(label(A.prefwin, "quiet", 78, 246, 60, A.small), A.dim);
    WMSetLabelTextAlignment(label(A.prefwin, "louder than sent", 258, 246, 120, A.small), WARight);
    A.pf_ptt = pref_switch("Push to talk: the microphone is on only while I hold", 268, pref_yes("PushToTalk", 0));
    WMResizeWidget(A.pf_ptt, 336, 20);
    A.pf_key = WMCreateTextField(A.prefwin);
    place(A.pf_key, 352, 266, 64, 24);
    WMSetTextFieldText(A.pf_key, key && *key ? key : "F8");
    WMSetLabelTextColor(label(A.prefwin, "The key works from any window while a room's Talk or a Call is ticked.", 34, 290, 386, A.small), A.dim);

    A.pf_noise = pref_switch("Take steady noise (fans, hiss) out of my microphone", 308, voice_can_clean() && pref_yes("NoiseSuppression", 1));
    A.pf_echo = pref_switch("Cancel echo from my speakers", 330, voice_can_clean() && pref_yes("EchoCancellation", 1));
    WMSetButtonEnabled(A.pf_noise, voice_can_clean());
    WMSetButtonEnabled(A.pf_echo, voice_can_clean());

    label(A.prefwin, "Appearance", 12, 360, 200, A.bold);
    label(A.prefwin, "Colours:", 14, 385, 70, NULL);
    A.pf_dark = WMCreatePopUpButton(A.prefwin);
    place(A.pf_dark, 86, 382, 220, 22);
    WMAddPopUpButtonItem(A.pf_dark, "Light");
    WMAddPopUpButtonItem(A.pf_dark, "Dark");
    WMAddPopUpButtonItem(A.pf_dark, "Like my Window Maker theme");
    WMSetPopUpButtonSelectedItem(A.pf_dark, pref_look());
    label(A.prefwin, "Text size:", 14, 412, 70, NULL);
    A.pf_size = WMCreatePopUpButton(A.prefwin);
    place(A.pf_size, 86, 409, 70, 22);
    for (int s = 10; s <= 20; s += 2) {
        snprintf(num, sizeof num, "%d", s);
        WMAddPopUpButtonItem(A.pf_size, num);
    }
    WMSetPopUpButtonSelectedItem(A.pf_size, (pref_int("ChatSize", 12, 9, 24) - 10) / 2 > 5 ? 5 : (pref_int("ChatSize", 12, 9, 24) - 10) / 2);
    WMSetLabelTextColor(label(A.prefwin, "These two take effect the next time Kodiak starts.", 14, 438, 400, A.small), A.dim);

    place(button(A.prefwin, "Cancel", prefs_close), 238, 470, 86, 26);
    place(button(A.prefwin, "Save", prefs_save), 332, 470, 86, 26);
    show_window(A.prefwin);
}

/* ------------------------------------------------------------ reconnecting */

static void rc_try(void *d);

static void rc_cancel(void)
{
    if (A.rc_timer) {
        WMDeleteTimerHandler(A.rc_timer);
        A.rc_timer = NULL;
    }
}

/* What a connection was made with, kept (in memory only) to make it again. */
static void rc_remember(const char *host, int port, const char *login, const char *pass, const char *nick)
{
    char h[256], l[64], p[256], n[100];
    copy_str(h, sizeof h, host);
    copy_str(l, sizeof l, login);
    copy_str(p, sizeof p, pass ? pass : "");
    A.rc_key = !pass;
    copy_str(n, sizeof n, nick);
    memcpy(A.rc_host, h, sizeof h);
    memcpy(A.rc_login, l, sizeof l);
    memcpy(A.rc_pass, p, sizeof p);
    memcpy(A.rc_nick, n, sizeof n);
    memset(p, 0, sizeof p);
    A.rc_port = port;
    A.rc_want = 1;
    A.rc_tries = 0;
}

/* The user asked to be disconnected (or was thrown out): stay that way. */
static void rc_forget(void)
{
    rc_cancel();
    A.cancel = 1;                               /* if we are at it just now */
    A.rc_want = 0;
    A.rc_nrooms = 0;
    memset(A.rc_pass, 0, sizeof A.rc_pass);
}

/* The connection dropped by itself. Returns 1 if we are going to try again
 * (the caller then says nothing more), 0 if the user should be told. */
static int rc_lost(void)
{
    if (!A.rc_want || !pref_yes("AutoReconnect", 1))
        return 0;
    A.rc_nrooms = 0;
    for (Room *r = A.rooms; r && A.rc_nrooms < 16; r = r->next) {
        snprintf(A.rc_room[A.rc_nrooms].name, sizeof A.rc_room[0].name, "%s", r->name);
        snprintf(A.rc_room[A.rc_nrooms].pass, sizeof A.rc_room[0].pass, "%s", r->password);
        A.rc_nrooms++;
    }
    disconnect("The connection to the server was lost. Reconnecting...");
    A.rc_tries = 0;
    A.rc_timer = WMAddTimerHandler(2000, rc_try, NULL);
    update_status();
    return 1;
}

static void rc_try(void *d)
{
    (void)d;
    A.rc_timer = NULL;
    if (A.conn || !A.rc_want)
        return;
    int r = do_connect(A.rc_host, A.rc_port, A.rc_login, A.rc_key ? NULL : A.rc_pass, A.rc_nick, 1);
    if (r == 1) {
        chat_note("Reconnected.");
        if (A.rc_nrooms) {
            begin(T_ROOM_LIST);
            submit(K_REJOIN, NULL, NULL, 0);
        }
    } else if (r == 0) {
        static const int wait[] = { 5, 10, 20, 40, 60 };
        if (!A.rc_tries)
            chat_note("The server cannot be reached. Kodiak keeps trying; Disconnect in the Server menu stops it.");
        A.rc_timer = WMAddTimerHandler(wait[A.rc_tries < 4 ? A.rc_tries : 4] * 1000, rc_try, NULL);
        A.rc_tries++;
    } else
        rc_forget();                    /* refused: the reason has been shown */
    update_status();
    reap();
}

/* Back on the server: go back into the rooms we were in, making again
 * any that closed because we were the last one there. */
static void got_rejoin(const Msg *m)
{
    got_rooms(m);
    for (int i = 0; i < A.rc_nrooms; i++) {
        int at = -1;
        for (int k = 0; k < A.nrl; k++)
            if (!strcasecmp(A.rl[k].name, A.rc_room[i].name))
                at = k;
        if (at >= 0)
            room_join(A.rl[at].id, A.rc_room[i].pass);
        else if (A.perms & P_ROOMS) {
            begin(T_ROOM_CREATE);
            msg_str(&rq, F_NAME, A.rc_room[i].name);
            if (A.rc_room[i].pass[0])
                msg_str(&rq, F_PASSWORD, A.rc_room[i].pass);
            submit(K_ROOMCREATE, A.rc_room[i].pass, NULL, 0);
        }
    }
    A.rc_nrooms = 0;
}
