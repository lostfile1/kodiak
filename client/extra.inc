/* extra.inc - part of main.c (included there, not compiled by itself).
 *
 * Changing, deleting and answering messages; finishing names with Tab and
 * the keyboard shortcuts; encrypted private messages; running a room and
 * muting people; login keys; other servers in their own windows. */

/* ------------------------------------------------------------ which chat is meant */

/* The chat the user is looking at: a room's, or the main one (NULL). */
static Room *current_room(void)
{
    Window fw = focus_window();
    for (Room *r = A.rooms; r; r = r->next)
        if (fw == WMWidgetXID(r->win))
            return r;
    return NULL;
}

/* The newest message there that is ours (or, with others, someone else's). */
static Item *last_item(WMText *t, int others)
{
    View *v = view_of(t, 0);
    for (int i = v ? v->n - 1 : -1; i >= 0; i--)
        if (v->it[i].kind == IT_LINE && v->it[i].id && v->it[i].mine == !others)
            return &v->it[i];
    return NULL;
}

/* ------------------------------------------------------------ change, delete, answer */

static void msg_edit(uint32_t room, uint64_t id, const char *text)
{
    begin(T_CHAT_EDIT);
    msg_u32(&rq, F_ROOM_ID, room);
    msg_u64(&rq, F_MSG_ID, id);
    msg_str(&rq, F_TEXT, text);
    submit(K_NONE, NULL, NULL, 0);
}

static void msg_delete(uint32_t room, uint64_t id)
{
    begin(T_CHAT_DELETE);
    msg_u32(&rq, F_ROOM_ID, room);
    msg_u64(&rq, F_MSG_ID, id);
    submit(K_NONE, NULL, NULL, 0);
}

static void msg_answer(uint32_t room, uint64_t id, const char *text)
{
    begin(T_CHAT_SEND);
    if (room)
        msg_u32(&rq, F_ROOM_ID, room);
    msg_str(&rq, F_TEXT, text);
    msg_u64(&rq, F_REPLY_TO, id);
    submit(K_NONE, NULL, NULL, 0);
}

/* Someone changed (text) or deleted (NULL) a message: it is drawn again. */
static void msg_changed(uint32_t room, uint64_t id, const char *text)
{
    Room *r = room ? find_room(room) : NULL;
    View *v = room && !r ? NULL : view_of(r ? r->text : A.chat, 0);
    int hit = 0;
    for (int i = 0; v && i < v->n; i++) {
        Item *it = &v->it[i];
        if (it->id == id) {
            hit = 1;
            if (text) {
                free(it->text);
                it->text = strdup(text);
                it->edited = 1;
            } else {
                item_free(it);
                memmove(it, it + 1, sizeof(Item) * (size_t)(v->n - i - 1));
                v->n--;
                i--;
            }
        } else if (!text && it->reply_to == id) {       /* answers stop quoting what was deleted */
            it->reply_to = 0;
            free(it->quote);
            it->quote = NULL;
            hit = 1;
        }
    }
    if (hit)
        view_redraw(v);
    msgs_fill();
}

/* "/edit", "/delete" and "/reply" typed in a chat. 1 if the line was one of them. */
static int msg_command(const char *s, uint32_t room, WMText *t, WMWindow *win)
{
    int edit = !strncmp(s, "/edit ", 6), del = !strcmp(s, "/delete"), rep = !strncmp(s, "/reply ", 7);
    if (!edit && !del && !rep)
        return 0;
    if (!need_conn())
        return 1;
    Item *it = last_item(t, rep);
    if (!it)
        WMRunAlertPanel(A.scr, win, "Messages", rep ? "Nobody has said anything here to answer yet." : "You have not said anything here that can be changed.", "OK", NULL, NULL);
    else if (edit)
        msg_edit(room, it->id, s + 6);
    else if (del)
        msg_delete(room, it->id);
    else
        msg_answer(room, it->id, s + 7);
    return 1;
}

/* The Messages window: recent messages of one chat, to pick one from. */
static void msgs_close(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (A.msgwin) {
        WMDestroyWidget(A.msgwin);
        A.msgwin = NULL;
    }
}

static void msgs_fill(void)
{
    if (!A.msgwin)
        return;
    Room *r = A.msgroom ? find_room(A.msgroom) : NULL;
    if (A.msgroom && !r) {
        msgs_close(NULL, NULL);
        return;
    }
    View *v = view_of(r ? r->text : A.chat, 0);
    char line[400];
    snprintf(line, sizeof line, "Messages - %s", r ? r->name : "Main Chat");
    WMSetWindowTitle(A.msgwin, line);
    int row = WMGetListSelectedItemRow(A.msglist);
    uint64_t keep = row >= 0 && row < A.nmsgs ? A.msgids[row] : 0;
    WMClearList(A.msglist);
    A.nmsgs = 0;
    for (int i = v ? v->n - 1 : -1; i >= 0 && A.nmsgs < 100; i--)
        if (v->it[i].kind == IT_LINE && v->it[i].id) {       /* newest first */
            snprintf(line, sizeof line, "%s: %.200s", v->it[i].nick, v->it[i].text);
            WMAddListItem(A.msglist, line);
            if (v->it[i].id == keep)
                WMSelectListItem(A.msglist, A.nmsgs);
            A.msgids[A.nmsgs++] = v->it[i].id;
        }
}

static Item *msgs_picked(void)
{
    int row = WMGetListSelectedItemRow(A.msglist);
    Room *r = A.msgroom ? find_room(A.msgroom) : NULL;
    View *v = view_of(r ? r->text : A.chat, 0);
    if (!need_conn())
        return NULL;
    if (row < 0 || row >= A.nmsgs) {
        WMRunAlertPanel(A.scr, A.msgwin, "Messages", "Select a message first.", "OK", NULL, NULL);
        return NULL;
    }
    for (int i = 0; v && i < v->n; i++)
        if (v->it[i].id == A.msgids[row])
            return &v->it[i];
    return NULL;
}

/* what: 0 reply, 1 edit, 2 delete */
static void msgs_do(WMWidget *w, void *d)
{
    (void)w;
    Item *it = msgs_picked();
    long what = (long)d;
    if (!it)
        return;
    uint64_t id = it->id;                       /* the view may be redrawn while a panel is open */
    char head[200];
    if (what == 2) {
        msg_delete(A.msgroom, id);
        return;
    }
    if (what == 1 && !it->mine) {
        WMRunAlertPanel(A.scr, A.msgwin, "Messages", "You can only change what you said yourself.", "OK", NULL, NULL);
        return;
    }
    snprintf(head, sizeof head, what ? "Change it to:" : "Answer %.40s: \"%.80s\"", it->nick, it->text);
    char *t = WMRunInputPanel(A.scr, A.msgwin, what ? "Edit" : "Reply", head, what ? it->text : "", what ? "Change" : "Send", "Cancel");
    if (t && *t && A.conn) {
        if (what)
            msg_edit(A.msgroom, id, t);
        else
            msg_answer(A.msgroom, id, t);
    }
    if (t)
        wfree(t);
}

static void show_msgs(void)
{
    static const char *name[3] = { "Reply...", "Edit...", "Delete" };
    Room *r = current_room();
    if (!need_conn())
        return;
    A.msgroom = r ? r->id : 0;
    if (!A.msgwin) {
        A.msgwin = WMCreateWindowWithStyle(A.scr, "messages", WMTitledWindowMask | WMClosableWindowMask | WMMiniaturizableWindowMask);
        WMResizeWidget(A.msgwin, 440, 300);
        WMSetWindowCloseAction(A.msgwin, msgs_close, NULL);
        A.msglist = WMCreateList(A.msgwin);
        place(A.msglist, 10, 10, 420, 220);
        WMSetListDoubleAction(A.msglist, msgs_do, (void *)0);
        for (long i = 0; i < 3; i++) {
            WMButton *b = WMCreateCommandButton(A.msgwin);
            WMSetButtonText(b, name[i]);
            WMSetButtonAction(b, msgs_do, (void *)i);
            place(b, 10 + (int)i * 96, 238, 90, 26);
        }
        WMSetLabelTextColor(label(A.msgwin, "Newest first. Moderators, and whoever runs a room, can delete anything in it.", 10, 274, 424, A.small), A.dim);
        show_window(A.msgwin);
    } else
        XMapRaised(A.dpy, WMWidgetXID(A.msgwin));
    msgs_fill();
}

/* ------------------------------------------------------------ Tab, and the other keys */

/* Finish the name (or ":emoji:") being typed; Tab again offers the next one. */
static void complete(WMTextField *in, Room *r)
{
    static char base[600], stem[100], shown[800];
    static int turn;
    char *now = field(in), cand[120];
    if (strcmp(now, shown) || !*now) {          /* something new was typed: begin again */
        char *sp = strrchr(now, ' ');
        const char *word = sp ? sp + 1 : now;
        if (!*word || strlen(word) >= sizeof stem || (size_t)(word - now) >= sizeof base) {
            wfree(now);
            return;
        }
        snprintf(base, sizeof base, "%.*s", (int)(word - now), now);
        copy_str(stem, sizeof stem, word);
        turn = 0;
    } else
        turn++;
    wfree(now);
    int emoji = stem[0] == ':', n = emoji ? A.nemo : r ? r->nm : A.nu, seen = 0, total = 0;
    size_t sl = strlen(stem);
    for (int pass = 0; pass < 2; pass++) {      /* count them, then take the one whose turn it is */
        seen = 0;
        for (int i = 0; i < n; i++) {
            User *u = emoji ? NULL : r ? find_user(r->m[i]) : &A.u[i];
            const char *name = emoji ? A.emo[i].name : u && u->id != A.myid ? u->nick : NULL;
            if (!name || strncasecmp(name, stem + emoji, sl - (size_t)emoji))
                continue;
            if (pass && seen == turn % total) {
                snprintf(cand, sizeof cand, emoji ? ":%s: " : *base ? "%s " : "%s: ", name);
                snprintf(shown, sizeof shown, "%s%s", base, cand);
                WMSetTextFieldText(in, shown);
                return;
            }
            seen++;
        }
        total = seen;
        if (!total)
            return;
    }
}

static void keyhelp_close(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (A.keyhelp) {
        WMDestroyWidget(A.keyhelp);
        A.keyhelp = NULL;
    }
}

static void shortcuts_help(void)
{
    static const char *line[][2] = {
        { "Tab", "finish the name or :emoji: being typed; again for the next one" },
        { "Up", "in an empty line: change what you said last" },
        { "F2", "messages: reply to one, change or delete it" },
        { "F3", "search the chat logs" },
        { "F4", "rooms" },
        { "F5", "in a room: the whiteboard" },
        { "F6", "go to the next window where something is waiting" },
        { "Ctrl+1 to 4", "Chat, Files, News, Transfers" },
    };
    int n = (int)(sizeof line / sizeof *line);
    if (A.keyhelp) {
        XMapRaised(A.dpy, WMWidgetXID(A.keyhelp));
        return;
    }
    A.keyhelp = WMCreateWindowWithStyle(A.scr, "keyboard", WMTitledWindowMask | WMClosableWindowMask);
    WMSetWindowTitle(A.keyhelp, "Keyboard");
    WMResizeWidget(A.keyhelp, 470, (unsigned)(24 + n * 22));
    WMSetWindowCloseAction(A.keyhelp, keyhelp_close, NULL);
    for (int i = 0; i < n; i++) {
        label(A.keyhelp, line[i][0], 14, 12 + i * 22, 90, A.bold);
        label(A.keyhelp, line[i][1], 108, 12 + i * 22, 352, NULL);
    }
    show_window(A.keyhelp);
}

/* Bring forward the next window where something is waiting to be read. */
static void next_waiting(void)
{
    for (PM *p = A.pms; p; p = p->next)
        if (p->waiting && focus_window() != WMWidgetXID(p->win)) {
            XMapRaised(A.dpy, WMWidgetXID(p->win));
            XSetInputFocus(A.dpy, WMWidgetXID(p->win), RevertToParent, CurrentTime);
            return;
        }
    for (Room *r = A.rooms; r; r = r->next)
        if (r->waiting && focus_window() != WMWidgetXID(r->win)) {
            XMapRaised(A.dpy, WMWidgetXID(r->win));
            XSetInputFocus(A.dpy, WMWidgetXID(r->win), RevertToParent, CurrentTime);
            return;
        }
    XMapRaised(A.dpy, WMWidgetXID(A.win));
    if (A.unread_chat)
        WMSelectTabViewItemAtIndex(A.tabs, TAB_CHAT);
    else if (A.news_flag)
        WMSelectTabViewItemAtIndex(A.tabs, TAB_NEWS);
}

/* Look at a key before the toolkit does. 1 when it has been dealt with. */
static int key_event(XEvent *ev)
{
    if (ev->type != KeyPress)
        return 0;
    KeySym k = XLookupKeysym(&ev->xkey, 0);
    if (k != XK_Tab && k != XK_Up && !(k >= XK_F1 && k <= XK_F6) && !(k >= XK_1 && k <= XK_4))
        return 0;
    Window at = focus_window();                 /* the event itself names whatever is under the pointer */
    WMTextField *in = NULL;
    WMText *t = NULL;
    Room *room = NULL;
    int ours = at == WMWidgetXID(A.win);
    if (ours && A.tab == TAB_CHAT) {
        in = A.input;
        t = A.chat;
    }
    for (Room *r = A.rooms; r && !in; r = r->next)
        if (at == WMWidgetXID(r->win)) {
            in = r->in;
            t = r->text;
            room = r;
            ours = 1;
        }
    for (PM *p = A.pms; p && !in; p = p->next)
        if (at == WMWidgetXID(p->win)) {
            in = p->in;
            ours = 1;
        }
    if (!ours)
        return 0;
    if ((ev->xkey.state & ControlMask) && k >= XK_1 && k <= XK_4) {
        WMSelectTabViewItemAtIndex(A.tabs, (int)(k - XK_1));
        XMapRaised(A.dpy, WMWidgetXID(A.win));
        return 1;
    }
    if (ev->xkey.state & (ControlMask | Mod1Mask))
        return 0;
    switch (k) {
    case XK_Tab:
        if (!in)
            return 0;
        complete(in, room);
        return 1;
    case XK_Up: {
        char *s = in && t ? field(in) : NULL;
        Item *it = s && !*s ? last_item(t, 0) : NULL;
        if (s)
            wfree(s);
        if (!it)
            return 0;
        char *line = malloc(strlen(it->text) + 8);
        sprintf(line, "/edit %s", it->text);
        WMSetTextFieldText(in, line);
        free(line);
        return 1;
    }
    case XK_F1: shortcuts_help(); return 1;
    case XK_F2: show_msgs(); return 1;
    case XK_F3: show_logsearch(NULL, NULL); return 1;
    case XK_F4: show_rooms(NULL, NULL); return 1;
    case XK_F5: if (room) show_board(room); return 1;
    case XK_F6: next_waiting(); return 1;
    default: return 0;
    }
}

/* ------------------------------------------------------------ encrypted private messages */

static const char *server_key(void)
{
    static char s[300];
    snprintf(s, sizeof s, "%s:%d", A.host, A.port);
    return s;
}

/* Ask the server for someone's key; got_pm_key() hears the answer. */
static void pm_ask_key(PM *p)
{
    if (!A.conn || (!p->uid && !p->login[0]))
        return;
    if (!p->uid) {
        ask_member(p->login);
        return;
    }
    begin(T_USER_INFO);
    msg_u32(&rq, F_USER_ID, p->uid);
    submit(K_PMKEY, NULL, NULL, p->uid);
}

/* A file dropped on their name before we knew their key. */
static void held_file_go(PM *p)
{
    char *f = p->held_file;
    if (!f || p->crypt == PC_ASK || p->crypt == PC_CHANGED)
        return;
    p->held_file = NULL;
    send_file(p, f);                            /* says why, when it cannot */
    free(f);
}

/* Settle how a conversation stands, from the key the server says someone
 * has (NULL for none). Someone with an account whose key was seen before
 * must still have it: a server that handed out its own key instead could
 * otherwise read everything. */
static void pm_set_key(PM *p, const uint8_t *key, int member)
{
    uint8_t none[32] = { 0 };
    int was = p->crypt, had = p->haskey && key && !memcmp(p->key, key, 32);
    if (had && p->crypt != PC_ASK)
        return;                                 /* nothing new */
    int seen = pm_known(p, key ? key : none);
    p->haskey = key != NULL;
    if (key)
        memcpy(p->key, key, 32);
    if (seen == 2)
        p->crypt = PC_CHANGED;
    else
        p->crypt = key && crypt_pubkey() ? PC_ON : PC_OFF;
    if (p->crypt == PC_ON && !seen && member)
        pm_remember(p, key);
    held_file_go(p);
    if (p->crypt == was)
        return;
    if (p->crypt == PC_CHANGED)
        text_note(p->text, key ? "WARNING: this person's key is not the one they had before. They may have a new computer, or someone may be in between. "
                                 "Compare the safety number (More) by some other way, then type /trust to go on."
                               : "WARNING: messages with this person used to be encrypted, and now they offer no key. Type /trust to write to them "
                                 "anyway; the server will be able to read it.");
    else if (p->crypt == PC_OFF)
        text_note(p->text, "Their program has no encryption: the server's administrator could read this conversation.");
    pm_title(p);
}

static void got_pm_key(const Msg *m, uint32_t uid)
{
    PM *p = find_pm(uid);
    size_t l, kl;
    const uint8_t *k = m ? msg_get(m, F_PUBKEY, &l) : NULL, *kind = m ? msg_get(m, F_KIND, &kl) : NULL;
    if (!p)
        return;
    char *login = m ? msg_dup_str(m, F_AUTHOR) : NULL;
    if (login && *login && !p->login[0]) {
        text_clean(login, 0);
        copy_str(p->login, sizeof p->login, login);
    }
    free(login);
    pm_set_key(p, k && l == 32 ? k : NULL, kind && kl == 1 && kind[0] == 1);
    if (p->held) {                              /* what was typed while we were asking */
        char *t = p->held;
        p->held = NULL;
        pm_say(p, t);
        free(t);
    }
}

static void pm_trust(PM *p)
{
    uint8_t none[32] = { 0 };
    if (p->crypt != PC_CHANGED)
        return;
    pm_remember(p, p->haskey ? p->key : none);
    p->crypt = p->haskey && crypt_pubkey() ? PC_ON : PC_OFF;
    text_note(p->text, p->crypt == PC_ON ? "Trusted. Messages are encrypted with their new key." : "Going on without encryption.");
    pm_title(p);
    held_file_go(p);
}

/* Send a line to someone, encrypted when that is possible. */
static void pm_say(PM *p, const char *text)
{
    static uint8_t sealed[SEAL_MAX + 200];
    if (p->crypt == PC_ASK) {                   /* never send something readable just because the key is not here yet */
        free(p->held);
        p->held = strdup(text);
        return;
    }
    if (p->crypt == PC_CHANGED) {
        text_note(p->text, "Not sent. Their key changed: see the warning above, and type /trust to go on.");
        return;
    }
    size_t n = p->crypt == PC_ON ? crypt_seal(p->key, text, strlen(text), sealed) : 0;
    if (p->crypt == PC_ON && !n) {
        text_note(p->text, "Not sent: it could not be encrypted.");
        return;
    }
    begin(T_PM_SEND);
    if (p->uid)
        msg_u32(&rq, F_USER_ID, p->uid);
    else {                                      /* away: the server keeps it for the account */
        msg_str(&rq, F_LOGIN, p->login);
        if (n)
            msg_put(&rq, F_PUBKEY, p->key, 32);
    }
    if (n)
        msg_put(&rq, F_SEALED, sealed, n);
    else
        msg_str(&rq, F_TEXT, text);
    submit(p->uid ? K_NONE : K_PMSENT, p->login, NULL, 0);
    chat_line(p->text, A.nick, text, 0, 1, 0);
}

/* The text of a private message that arrived: opened if it was sealed.
 * NULL when it cannot be read (the reason has been put in the window). */
static char *pm_text(const Msg *m, PM *p, uint64_t *when)
{
    size_t kl, sl;
    const uint8_t *k = msg_get(m, F_PUBKEY, &kl), *s = msg_get(m, F_SEALED, &sl);
    if (!s) {
        if (p->crypt == PC_ON)
            text_note(p->text, "The next message was NOT encrypted:");
        return msg_dup_str(m, F_TEXT);
    }
    if (k && kl == 32 && (p->crypt == PC_ASK || !p->haskey || memcmp(p->key, k, 32))) {
        int known = pm_known(p, k);
        if (known == 2 || p->haskey)
            pm_set_key(p, k, 0);                /* a different key from before: warns */
        else {
            p->haskey = 1;
            memcpy(p->key, k, 32);
        }
    }
    uint64_t wrote = 0;
    char *t = k && kl == 32 ? crypt_open(k, s, sl, &wrote) : NULL;
    if (!t) {
        text_note(p->text, "A message arrived that could not be read: it was altered, repeated, or meant for another key.");
        return NULL;
    }
    if (wrote && wrote < *when + 86400)
        *when = wrote;                          /* the time its writer gave it, which the server cannot change */
    return t;
}

static void pm_safety(PM *p)
{
    char num[80], text[300];
    if (!p->haskey || !crypt_pubkey()) {
        WMRunAlertPanel(A.scr, p->win, "Safety Number", "This conversation is not encrypted, so it has no safety number.", "OK", NULL, NULL);
        return;
    }
    crypt_safety(p->key, num);
    snprintf(text, sizeof text, "%.29s\n%.29s\nIf %.30s sees the same, nobody is in between.", num, num + 30, p->nick);
    WMRunAlertPanel(A.scr, p->win, "Safety Number", text, "OK", NULL, NULL);
}

/* The More menu of a message window. */
static void pm_more(WMWidget *w, void *d)
{
    PM *p = d;
    int i = WMGetPopUpButtonSelectedItem((WMPopUpButton *)w);
    if (i == 0)
        pm_safety(p);
    else if (i >= 1 && i <= 5)
        game_offer(p, i - 1);
    else if (i == 6 && need_conn())
        send_file_pick(p);
    else if (i == 7 && need_conn())
        get_files(p);
}

/* ------------------------------------------------------------ muting, and running a room */

static void mute_send(uint32_t uid, uint32_t room, int minutes)
{
    begin(T_MUTE);
    msg_u32(&rq, F_USER_ID, uid);
    msg_u32(&rq, F_COUNT, (uint32_t)minutes);
    if (room)
        msg_u32(&rq, F_ROOM_ID, room);
    submit(K_NONE, NULL, NULL, 0);
}

static void ask_mute(WMWindow *owner, uint32_t uid, const char *nick, uint32_t room)
{
    char q[200];
    snprintf(q, sizeof q, "Minutes %.60s may not speak %s (0 lets them speak again):", nick, room ? "in this room" : "on this server");
    char *t = WMRunInputPanel(A.scr, owner, "Mute", q, "10", "Mute", "Cancel");
    if (t && A.conn)
        mute_send(uid, room, atoi(t) < 0 ? 0 : atoi(t));
    if (t)
        wfree(t);
}

static void user_mute(void)
{
    int row = WMGetListSelectedItemRow(A.users);
    if (!need_conn())
        return;
    if (!(A.perms & P_KICK))
        WMRunAlertPanel(A.scr, A.win, "Mute", "Only moderators can mute people on the whole server.", "OK", NULL, NULL);
    else if (row < 0 || row >= A.nu)
        WMRunAlertPanel(A.scr, A.win, "Mute", "Select someone in the user list first.", "OK", NULL, NULL);
    else
        ask_mute(A.win, A.u[row].id, A.u[row].nick, 0);
}

static int runs_room(const Room *r)
{
    return A.conn && (r->owner == A.myid || (A.perms & P_KICK));
}

static void manage_close(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (A.rmwin) {
        WMDestroyWidget(A.rmwin);
        A.rmwin = NULL;
    }
}

static void manage_fill(void)
{
    Room *r = find_room(A.rmroom);
    char line[200];
    if (!A.rmwin)
        return;
    if (!r) {
        manage_close(NULL, NULL);
        return;
    }
    User *o = find_user(r->owner);
    snprintf(line, sizeof line, "Run by %s%s", o ? o->nick : "nobody who is here", r->owner == A.myid ? " (you)" : "");
    WMSetLabelText(A.rmowner, line);
    WMClearList(A.rmlist);
    for (int i = 0; i < r->nm; i++) {
        User *u = find_user(r->m[i]);
        WMAddListItem(A.rmlist, u ? u->nick : "?");
    }
}

static void manage_slow(const Room *r)
{
    char line[20];
    snprintf(line, sizeof line, "%u", r->slow);
    WMSetTextFieldText(A.rmslow, line);
    WMSetButtonSelected(A.rmkeep, r->keep);
}

static void manage_keep(WMWidget *w, void *d)
{
    (void)d;
    if (!find_room(A.rmroom) || !need_conn())
        return;
    begin(T_ROOM_SET);
    msg_u32(&rq, F_ROOM_ID, A.rmroom);
    msg_u32(&rq, F_FLAGS, WMGetButtonSelected((WMButton *)w) ? FL_KEEP : 0);
    submit(K_NONE, NULL, NULL, 0);
}

/* what: 0 mute, 1 put out, 2 hand over */
static void manage_do(WMWidget *w, void *d)
{
    (void)w;
    Room *r = find_room(A.rmroom);
    int row = WMGetListSelectedItemRow(A.rmlist);
    long what = (long)d;
    if (!r || !need_conn())
        return;
    User *u = row >= 0 && row < r->nm ? find_user(r->m[row]) : NULL;
    if (!u || u->id == A.myid) {
        WMRunAlertPanel(A.scr, A.rmwin, "Manage Room", "Select someone else in the list first.", "OK", NULL, NULL);
        return;
    }
    uint32_t uid = u->id;
    if (what == 0) {
        ask_mute(A.rmwin, uid, u->nick, r->id);
        return;
    }
    if (what == 2) {
        char q[200];
        snprintf(q, sizeof q, "Hand this room over to %.60s? They will run it instead of you.", u->nick);
        if (WMRunAlertPanel(A.scr, A.rmwin, "Hand Over", q, "Cancel", "Hand Over", NULL) != WAPRAlternate || !A.conn)
            return;
    }
    begin(what == 1 ? T_ROOM_KICK : T_ROOM_OWNER);
    msg_u32(&rq, F_ROOM_ID, A.rmroom);
    msg_u32(&rq, F_USER_ID, uid);
    submit(K_NONE, NULL, NULL, 0);
}

static void manage_set(WMWidget *w, void *d)
{
    (void)w;
    Room *r = find_room(A.rmroom);
    if (!r || !need_conn())
        return;
    begin(T_ROOM_SET);
    msg_u32(&rq, F_ROOM_ID, r->id);
    if (d) {
        char *pw = field(A.rmpass);
        msg_str(&rq, F_PASSWORD, pw);
        copy_str(r->password, sizeof r->password, pw);     /* so that we get back in after a dropped connection */
        submit(K_SAY, *pw ? "People need the new password to join this room from now on." : "The room is open to everyone now.", NULL, 0);
        wfree(pw);
    } else {
        char *s = field(A.rmslow);
        msg_u32(&rq, F_COUNT, (uint32_t)(atoi(s) < 0 ? 0 : atoi(s)));
        submit(K_NONE, NULL, NULL, 0);
        wfree(s);
    }
}

static void show_manage(WMWidget *w, void *d)
{
    (void)w;
    static const char *name[3] = { "Mute...", "Put Out", "Hand Over..." };
    Room *r = d;
    A.rmroom = r->id;
    if (!A.rmwin) {
        A.rmwin = WMCreateWindowWithStyle(A.scr, "manage", WMTitledWindowMask | WMClosableWindowMask | WMMiniaturizableWindowMask);
        WMResizeWidget(A.rmwin, 330, 362);
        WMSetWindowCloseAction(A.rmwin, manage_close, NULL);
        A.rmowner = label(A.rmwin, "", 12, 8, 306, A.bold);
        A.rmlist = WMCreateList(A.rmwin);
        place(A.rmlist, 12, 30, 190, 170);
        for (long i = 0; i < 3; i++) {
            WMButton *b = WMCreateCommandButton(A.rmwin);
            WMSetButtonText(b, name[i]);
            WMSetButtonAction(b, manage_do, (void *)i);
            place(b, 212, 30 + (int)i * 32, 106, 26);
        }
        label(A.rmwin, "Slow mode, seconds:", 12, 214, 150, NULL);
        A.rmslow = WMCreateTextField(A.rmwin);
        place(A.rmslow, 164, 211, 60, 24);
        place(button(A.rmwin, "Set", manage_set), 252, 210, 66, 26);
        label(A.rmwin, "New password:", 12, 246, 110, NULL);
        A.rmpass = WMCreateTextField(A.rmwin);
        place(A.rmpass, 124, 243, 120, 24);
        WMButton *b = WMCreateCommandButton(A.rmwin);
        WMSetButtonText(b, "Set");
        WMSetButtonAction(b, manage_set, r);    /* any non-NULL value means the password */
        place(b, 252, 242, 66, 26);
        A.rmkeep = WMCreateSwitchButton(A.rmwin);
        WMSetButtonText(A.rmkeep, "Keep this room when everyone has left");
        place(A.rmkeep, 12, 274, 306, 20);
        WMSetButtonAction(A.rmkeep, manage_keep, NULL);
        WMSetLabelTextColor(label(A.rmwin, "An empty password opens the room to everyone. Anyone put", 12, 302, 312, A.small), A.dim);
        WMSetLabelTextColor(label(A.rmwin, "out can come back in ten minutes. /topic TEXT sets the topic;", 12, 316, 312, A.small), A.dim);
        WMSetLabelTextColor(label(A.rmwin, "F2 lists messages, to delete any of them.", 12, 330, 312, A.small), A.dim);
        show_window(A.rmwin);
    } else
        XMapRaised(A.dpy, WMWidgetXID(A.rmwin));
    char title[100];
    snprintf(title, sizeof title, "Manage - %s", r->name);
    WMSetWindowTitle(A.rmwin, title);
    WMSetTextFieldText(A.rmpass, "");
    manage_fill();
    manage_slow(r);
}

static void got_room_info(const Msg *m, uint32_t owner)
{
    uint32_t rid = 0, slow = 0, keep = 0;
    char note[200];
    msg_get_u32(m, F_ROOM_ID, &rid);
    msg_get_u32(m, F_COUNT, &slow);
    msg_get_u32(m, F_FLAGS, &keep);
    Room *r = find_room(rid);
    if (!r)
        return;
    if (r->informed && owner && owner != r->owner) {
        User *u = find_user(owner);
        snprintf(note, sizeof note, owner == A.myid ? "You run this room now. Manage... has what you can do." : "%s runs this room now.", u ? u->nick : "Someone");
        text_note(r->text, note);
    }
    if (slow != r->slow) {
        snprintf(note, sizeof note, slow ? "Slow mode: one line every %u seconds." : "Slow mode is off.", slow);
        text_note(r->text, note);
    }
    r->owner = owner;
    if (r->informed && (int)(keep & FL_KEEP) != r->keep)
        text_note(r->text, keep & FL_KEEP ? "This room stays from now on, also when everyone has left." : "This room closes when the last one leaves.");
    r->keep = keep & FL_KEEP;
    r->slow = slow;
    r->informed = 1;
    WMSetButtonEnabled(r->bmanage, runs_room(r));
    WMRedisplayWidget(r->list);
    if (A.rmwin && A.rmroom == rid) {
        manage_fill();
        manage_slow(r);
    }
}

/* Our permissions were changed while we are connected. */
static void got_perms(const Msg *m)
{
    uint32_t p = 0;
    if (!msg_get_u32(m, F_PERMS, &p) || p == A.perms)
        return;
    A.perms = p;
    perms_buttons();
    chat_note("An administrator changed what you are allowed to do here.");
}

/* ------------------------------------------------------------ login keys */

static void keys_close(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (A.keywin) {
        WMDestroyWidget(A.keywin);
        A.keywin = NULL;
    }
}

static void keys_reload(void)
{
    if (!A.conn || !A.keywin)
        return;
    begin(T_KEY_LIST);
    submit(K_KEYS, NULL, NULL, 0);
}

static void got_keys(const Msg *m)
{
    size_t pos = 0, l;
    uint16_t id;
    const uint8_t *d;
    if (!A.keywin)
        return;
    WMClearList(A.keylist);
    A.nkeys = 0;
    while (msg_next(m, &pos, &id, &d, &l) && A.nkeys < 20)
        if (id == F_KEY && l >= 40) {
            char name[80], when[40], line[160];
            time_t t = (time_t)rd64(d + 32);
            snprintf(name, sizeof name, "%.*s", (int)(l - 40 < 60 ? l - 40 : 60), (const char *)d + 40);
            text_clean(name, 0);
            fmt_time(when, sizeof when, "%d %b %Y", t);
            snprintf(line, sizeof line, "%s   (added %s)%s", *name ? name : "unnamed", when,
                     crypt_signkey() && !memcmp(crypt_signkey(), d, 32) ? "   this computer" : "");
            WMAddListItem(A.keylist, line);
            memcpy(A.keys[A.nkeys++], d, 32);
        }
}

static void keys_add(WMWidget *w, void *d)
{
    (void)w; (void)d;
    char host[70];
    char *pw = field(A.keypass);
    if (gethostname(host, sizeof host))
        snprintf(host, sizeof host, "my computer");
    host[sizeof host - 1] = 0;
    if (!crypt_signkey())
        WMRunAlertPanel(A.scr, A.keywin, "Login Keys", "This computer has no key: its identity file could not be read.", "OK", NULL, NULL);
    else if (!*pw)
        WMRunAlertPanel(A.scr, A.keywin, "Login Keys", "Type your password first, to show that it is you.", "OK", NULL, NULL);
    else if (need_conn()) {
        begin(T_KEY_ADD);
        msg_put(&rq, F_SIGN_KEY, crypt_signkey(), 32);
        msg_str(&rq, F_NAME, host);
        msg_str(&rq, F_PASSWORD, pw);
        submit(K_KEYCHANGED, "This computer can log in with its key now. Tick \"Use this computer's key\" in the connect window.", NULL, 0);
    }
    memset(pw, 0, strlen(pw));
    wfree(pw);
    WMSetTextFieldText(A.keypass, "");
}

static void keys_remove(WMWidget *w, void *d)
{
    (void)w; (void)d;
    int row = WMGetListSelectedItemRow(A.keylist);
    if (row < 0 || row >= A.nkeys || !need_conn())
        return;
    begin(T_KEY_DEL);
    msg_put(&rq, F_SIGN_KEY, A.keys[row], 32);
    submit(K_KEYCHANGED, NULL, NULL, 0);
}

static void show_keys(void)
{
    if (!need_conn())
        return;
    if (!*A.rc_login) {
        WMRunAlertPanel(A.scr, A.win, "Login Keys", "Guests have no account to log in to, so they have no keys.", "OK", NULL, NULL);
        return;
    }
    if (A.keywin) {
        XMapRaised(A.dpy, WMWidgetXID(A.keywin));
        return;
    }
    A.keywin = WMCreateWindowWithStyle(A.scr, "keys", WMTitledWindowMask | WMClosableWindowMask | WMMiniaturizableWindowMask);
    WMSetWindowTitle(A.keywin, "Login Keys");
    WMResizeWidget(A.keywin, 400, 270);
    WMSetWindowCloseAction(A.keywin, keys_close, NULL);
    label(A.keywin, "Computers that can log in to your account without its password:", 12, 8, 380, A.small);
    A.keylist = WMCreateList(A.keywin);
    place(A.keylist, 12, 28, 376, 130);
    place(button(A.keywin, "Remove", keys_remove), 302, 166, 86, 26);
    label(A.keywin, "Your password:", 12, 204, 110, NULL);
    A.keypass = WMCreateTextField(A.keywin);
    WMSetTextFieldSecure(A.keypass, True);
    place(A.keypass, 124, 201, 120, 24);
    place(button(A.keywin, "Add This Computer", keys_add), 252, 200, 136, 26);
    WMSetLabelTextColor(label(A.keywin, crypt_path(), 12, 236, 376, A.small), A.dim);
    WMSetLabelTextColor(label(A.keywin, "holds this computer's key. Anyone who can read that file can use it.", 12, 250, 376, A.small), A.dim);
    show_window(A.keywin);
    keys_reload();
}

/* ------------------------------------------------------------ another server at the same time */

/* Every connection has a Kodiak of its own: its own windows, its own icon,
 * and trouble with one server never touches another. */
static void another_server(void)
{
    char exe[1024];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    pid_t pid = fork();
    if (pid == 0) {
        if (fork() == 0) {
            for (int i = 3; i < 1024; i++)
                close(i);
            setsid();
            if (n > 0) {
                exe[n] = 0;
                execl(exe, "kodiak", "-D", (char *)NULL);
            }
            execlp("kodiak", "kodiak", "-D", (char *)NULL);
            _exit(127);
        }
        _exit(0);
    }
    if (pid > 0)
        waitpid(pid, NULL, 0);
}

/* ------------------------------------------------------------ voice over UDP */

/* Someone's voice, in a room or a call, whichever way it came. */
static void voice_arrived(uint32_t room, uint32_t uid, const uint8_t *d, int len, int seq)
{
    if (!room) {
        call_heard(uid, d, (size_t)len, seq);
        return;
    }
    Room *r = find_room(room);
    User *u = find_user(uid);
    if (!r || ignored_id(uid))
        return;
    voice_play(uid, d, len, seq);
    if (u) {
        int started = now_s() - u->spoke > 0.6;
        u->spoke = A.last_voice = now_s();
        if (started) {                              /* show that they started talking */
            WMRedisplayWidget(r->list);
            WMRedisplayWidget(A.users);
        }
    }
}

static void udp_ready(int fd, int mask, void *data)
{
    (void)fd; (void)mask; (void)data;
    uvoice_read(voice_arrived);
}

static void udp_stop(void)
{
    if (A.udp_in)
        WMDeleteInputHandler(A.udp_in);
    A.udp_in = NULL;
    uvoice_close();
}

static void got_udp(const Msg *m)
{
    size_t il, kl, pl;
    const uint8_t *id = msg_get(m, F_TOKEN, &il), *key = msg_get(m, F_DATA, &kl), *port = msg_get(m, F_PORT, &pl);
    udp_stop();
    if (!id || !key || !port || il != 8 || kl != 32 || pl != 2)
        return;
    int fd = uvoice_open(A.conn, rd16(port), id, key);
    if (fd >= 0)
        A.udp_in = WMAddInputHandler(fd, WIReadMask, udp_ready, NULL);
}
