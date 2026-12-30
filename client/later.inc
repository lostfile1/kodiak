/* later.inc - part of main.c (included there, not compiled by itself).
 *
 * Writing to people who are away, files for one person, where you left
 * off, which rooms may call you, folders kept as a copy, the connection
 * window, the soundboard, invites and Window Maker's colours. */

/* ------------------------------------------------------------ people by their account name */

/* The conversation with someone's account on this server, whether they are here or not. */
static PM *pm_of_login(const char *login)
{
    for (PM *p = A.pms; p; p = p->next)
        if (*login && !strcmp(p->login, login) && !strcmp(p->server, server_key()))
            return p;
    return NULL;
}

/* Their key as we last saw it, by account name first: a nickname can be anyone's. */
static int pm_known(PM *p, const uint8_t *key)
{
    char who[80];
    int seen = 0;
    if (p->login[0]) {
        snprintf(who, sizeof who, "@%s", p->login);
        seen = crypt_peer_check(server_key(), who, key);
    }
    return seen ? seen : crypt_peer_check(server_key(), p->nick, key);
}

static void pm_remember(PM *p, const uint8_t *key)
{
    char who[80];
    if (p->login[0]) {
        snprintf(who, sizeof who, "@%s", p->login);
        crypt_peer_trust(server_key(), who, key);
    }
    crypt_peer_trust(server_key(), p->nick, key);
}

static void ask_member(const char *login)
{
    begin(T_MEMBER_KEY);
    msg_str(&rq, F_LOGIN, login);
    submit(K_MEMBER, login, NULL, 0);
}

/* Is a member here, under which name, and with which key? NULL: the server would not say. */
static void got_member(const Msg *m, const char *login)
{
    PM *p = pm_of_login(login);
    uint32_t uid = 0;
    char note[200];
    if (!p)
        return;
    if (!m) {
        text_note(p->text, "This server cannot keep private messages for people who are away.");
        free(p->held);
        p->held = NULL;
        return;
    }
    size_t l;
    const uint8_t *k = msg_get(m, F_PUBKEY, &l);
    char *nick = msg_dup_str(m, F_NICK);
    text_clean(nick, 0);
    msg_get_u32(m, F_USER_ID, &uid);
    int was_away = !p->uid;
    p->uid = uid;
    if (*nick)
        copy_str(p->nick, sizeof p->nick, nick);
    free(nick);
    if (!uid && p->leaving && !p->told_away) {
        snprintf(note, sizeof note, "%.60s left. What you write now waits for them.", p->nick);
        text_note(p->text, note);
        p->told_away = 1;
    }
    p->leaving = 0;
    if (uid && was_away && p->told_away) {
        snprintf(note, sizeof note, "%.60s is here.", p->nick);
        text_note(p->text, note);
        p->told_away = 0;
    }
    if (!k && p->crypt == PC_ASK)
        text_note(p->text, "They have not used a program with encryption here yet: the server's administrator could read what you write.");
    pm_set_key(p, k && l == 32 ? k : NULL, 1);
    pm_title(p);
    if (p->held) {
        char *t = p->held;
        p->held = NULL;
        pm_say(p, t);
        free(t);
    }
}

/* A message for an account. The answer tells whether it has to wait. */
static void got_sent(const Msg *m, const char *login)
{
    PM *p = pm_of_login(login);
    uint32_t late = 0;
    char note[200];
    msg_get_u32(m, F_FLAGS, &late);
    if (!p || !(late & FL_LATE) || p->told_away)
        return;
    p->told_away = 1;
    snprintf(note, sizeof note, "%.60s is away. What you write waits on the server until they are back.", p->nick);
    text_note(p->text, note);
}

/* Someone left: with an account they can still be written to. */
static void pm_gone(uint32_t uid)
{
    char note[200];
    PM *p = find_pm(uid);
    if (!p)
        return;
    if (A.call_uid == uid)
        call_end();
    p->uid = 0;
    if (p->login[0] && A.conn) {                /* they may be here from another computer as well */
        p->leaving = 1;
        ask_member(p->login);
        return;
    }
    snprintf(note, sizeof note, "%.60s left.", p->nick);
    text_note(p->text, note);
}

/* Someone arrived, or we are back: are any of the people we were writing to here? */
static void pm_look_again(void)
{
    for (PM *p = A.pms; p; p = p->next)
        if (!p->uid && p->login[0] && !strcmp(p->server, server_key()))
            ask_member(p->login);
}

static void members_write(WMWidget *w, void *d)
{
    (void)w; (void)d;
    int row = WMGetListSelectedItemRow(A.memlist);
    if (row < 0 || row >= A.nmem || !need_conn())
        return;
    if (!(A.perms & P_PM)) {
        WMRunAlertPanel(A.scr, A.memwin, "Kodiak", "You are not allowed to send private messages on this server.", "OK", NULL, NULL);
        return;
    }
    PM *p = pm_of_login(A.mem[row].name);
    if (p)
        XMapRaised(A.dpy, WMWidgetXID(p->win));
    else
        pm_make(0, A.mem[row].name, A.mem[row].name, 1);
}

/* ------------------------------------------------------------ files for one person */

typedef struct Offer { char name[256]; uint64_t size; uint8_t drop[16], key[32]; int busy; } Offer;

static void hexed(const uint8_t *b, int n, char *out)
{
    for (int i = 0; i < n; i++)
        sprintf(out + i * 2, "%02x", b[i]);
}

static int unhexed(const char *s, uint8_t *out, int n)
{
    for (int i = 0; i < n; i++) {
        unsigned v;
        if (!isxdigit((unsigned char)s[i * 2]) || !isxdigit((unsigned char)s[i * 2 + 1]) || sscanf(s + i * 2, "%2x", &v) != 1)
            return 0;
        out[i] = (uint8_t)v;
    }
    return 1;
}

static Xfer *sealed_xfer(int upload, const char *local, const char *name, uint64_t plain, PM *p)
{
    Xfer *x = calloc(1, sizeof *x);
    x->id = ++A.next_xid;
    x->upload = upload;
    x->state = XF_WAIT;
    x->sealed = 1;
    x->size = sealed_size(plain);
    x->to = p->uid;
    copy_str(x->to_login, sizeof x->to_login, p->login);
    copy_str(x->local, sizeof x->local, local);
    copy_str(x->name, sizeof x->name, name);
    x->notify_fd = A.xpipe[1];
    A.x = realloc(A.x, sizeof(Xfer *) * (size_t)(A.nx + 1));
    A.x[A.nx++] = x;
    return x;
}

/* Encrypt a file here and hand it to the server for one person. */
static void send_file(PM *p, const char *path)
{
    struct stat sb;
    char note[400], sz[32];
    const char *name = strrchr(path, '/');
    name = name ? name + 1 : path;
    if (!A.conn || (!p->uid && !p->login[0]))
        return;
    if (p->crypt != PC_ON) {
        text_note(p->text, p->crypt == PC_CHANGED ? "Not sent. Their key changed: see the warning above, and type /trust to go on."
                                                  : "Files go straight to one person only when the conversation is encrypted, and this one is not (yet).");
        return;
    }
    if (stat(path, &sb) || !S_ISREG(sb.st_mode) || strlen(name) > 200) {
        snprintf(note, sizeof note, "%.200s is not a file that can be sent. For a folder, use the Files tab.", name);
        text_note(p->text, note);
        return;
    }
    Xfer *x = sealed_xfer(1, path, name, (uint64_t)sb.st_size, p);
    if (RAND_bytes(x->key, 32) != 1) {
        x->state = XF_FAIL;
        snprintf(x->err, sizeof x->err, "no randomness for a key");
    }
    human((uint64_t)sb.st_size, sz, sizeof sz);
    snprintf(note, sizeof note, "Sending %.200s (%s)...", name, sz);
    text_note(p->text, note);
    queue_changed();
}

static void send_file_pick(PM *p)
{
    WMOpenPanel *panel = WMGetOpenPanel(A.scr);
    WMSetFilePanelCanChooseDirectories(panel, False);
    WMSetFilePanelCanChooseFiles(panel, True);
    if (!WMRunModalFilePanelForDirectory(panel, p->win, getenv("HOME"), "Send a file", NULL))
        return;
    char *path = WMGetFilePanelFileName(panel);
    for (PM *q = A.pms; path && q; q = q->next)      /* the window may have been closed meanwhile */
        if (q == p)
            send_file(p, path);
    if (path)
        wfree(path);
}

/* A file dropped on a name in the list of people. */
static void send_file_to(uint32_t uid, const char *nick, const char *path)
{
    if (uid == A.myid)
        return;
    if (!(A.perms & P_PM)) {
        alert("Guests cannot send files to people on this server.");
        return;
    }
    PM *p = pm_open(uid, nick, 1);
    if (p->crypt == PC_ASK) {                   /* the key is on its way: it goes once that is here */
        free(p->held_file);
        p->held_file = strdup(path);
    } else
        send_file(p, path);
}

/* A file for one person has arrived somewhere: at the server, or here. */
static void sealed_done(Xfer *x)
{
    static uint8_t sealed[2000];
    char text[900], a[33], k[65], sz[32], note[700];
    PM *p = x->to_login[0] ? pm_of_login(x->to_login) : NULL;
    if (!p)
        p = find_pm(x->to);
    x->told = 1;
    if (x->state != XF_DONE) {
        if (p && x->state == XF_FAIL) {
            snprintf(note, sizeof note, "%.200s was not %s: %.200s", x->name, x->upload ? "sent" : "fetched", x->err);
            text_note(p->text, note);
        }
        for (int i = 0; p && !x->upload && i < p->noffers; i++)
            if (!memcmp(p->offers[i].drop, x->drop, 16))
                p->offers[i].busy = 0;          /* /get tries again */
        return;
    }
    if (!x->upload) {
        if (p) {
            snprintf(note, sizeof note, "Saved as %.600s", x->local);
            text_note(p->text, note);
            for (int i = 0; i < p->noffers; i++)
                if (!memcmp(p->offers[i].drop, x->drop, 16)) {
                    memmove(p->offers + i, p->offers + i + 1, sizeof(Offer) * (size_t)(p->noffers - i - 1));
                    p->noffers--;
                    break;
                }
        }
        if (A.conn) {                           /* the server need not keep it any longer */
            begin(T_DROP_GET);
            msg_put(&rq, F_DROP, x->drop, 16);
            msg_u32(&rq, F_FLAGS, 1);
            submit(K_QUIET, NULL, NULL, 0);
        }
        return;
    }
    if (!p || !A.conn || p->crypt != PC_ON) {
        chat_note("%s reached the server, but its receiver could not be told about it. Send it again.", x->name);
        return;
    }
    uint64_t plain = x->size - SEAL_TAG * ((x->size + SEAL_PIECE + SEAL_TAG - 1) / (SEAL_PIECE + SEAL_TAG));
    hexed(x->drop, 16, a);
    hexed(x->key, 32, k);
    human(plain, sz, sizeof sz);
    snprintf(text, sizeof text, "sent you a file: %s (%s). Kodiak 0.8 or later can fetch it.\nKF1 %s %s %llu\n%s", x->name, sz, a, k, (unsigned long long)plain, x->name);
    size_t n = crypt_seal(p->key, text, strlen(text), sealed);
    if (!n)
        return;
    begin(T_PM_SEND);
    if (p->uid)
        msg_u32(&rq, F_USER_ID, p->uid);
    else {
        msg_str(&rq, F_LOGIN, p->login);
        msg_put(&rq, F_PUBKEY, p->key, 32);
    }
    msg_put(&rq, F_SEALED, sealed, n);
    msg_u8(&rq, F_KIND, 1);
    submit(p->uid ? K_NONE : K_PMSENT, p->login, NULL, 0);
    snprintf(note, sizeof note, "%.200s is there. %.60s can fetch it for two days.", x->name, p->nick);
    text_note(p->text, note);
}

/* The message that announces a file. Returns 0 if it is an ordinary one. */
static int file_offered(PM *p, char *text)
{
    char *at = strstr(text, "\nKF1 "), a[33], k[65], note[400], sz[32];
    unsigned long long size;
    int used = 0;
    Offer o = { 0 };
    if (!at || sscanf(at + 5, "%32s %64s %llu%n", a, k, &size, &used) != 3 || at[5 + used] != '\n')
        return 0;
    const char *name = at + 5 + used + 1;
    *at = 0;                                    /* what is left is fit to be read */
    if (strlen(a) != 32 || strlen(k) != 64 || !unhexed(a, o.drop, 16) || !unhexed(k, o.key, 32) || !safe_name(name, strlen(name)) || size > 1ull << 50)
        return 0;
    copy_str(o.name, sizeof o.name, name);
    o.size = size;
    if (p->noffers == 8) {
        memmove(p->offers, p->offers + 1, sizeof(Offer) * 7);
        p->noffers--;
    }
    p->offers = realloc(p->offers, sizeof(Offer) * 8);
    p->offers[p->noffers++] = o;
    human(size, sz, sizeof sz);
    snprintf(note, sizeof note, "%.60s sends you %.200s (%s). Type /get to fetch it, or choose Get File under More.", p->nick, o.name, sz);
    text_note(p->text, note);
    return 1;
}

static void get_files(PM *p)
{
    int n = 0;
    if (!A.conn)
        return;
    for (int i = 0; i < p->noffers; i++) {
        Offer *o = &p->offers[i];
        char local[2048], stem[256];
        struct stat sb;
        if (o->busy)
            continue;
        copy_str(stem, sizeof stem, o->name);   /* never over a file that is there: "name (2).ext" */
        char *dot = strrchr(stem, '.');
        if (dot && dot != stem)
            *dot = 0;
        else
            dot = NULL;
        snprintf(local, sizeof local, "%s/%s", download_dir(), o->name);
        for (int k = 2; k < 1000 && !lstat(local, &sb); k++)
            snprintf(local, sizeof local, "%s/%s (%d)%s%s", download_dir(), stem, k, dot ? "." : "", dot ? dot + 1 : "");
        if (!lstat(local, &sb))
            continue;
        Xfer *x = sealed_xfer(0, local, o->name, o->size, p);
        memcpy(x->key, o->key, 32);
        memcpy(x->drop, o->drop, 16);
        o->busy = 1;
        n++;
    }
    if (!n)
        text_note(p->text, "There is no file waiting here.");
    queue_changed();
}

/* ------------------------------------------------------------ where you left off */

/* The number of the last message that was here before, for each room of
 * each server: ~/.config/kodiak/seen, a line each. */
static struct { char *where; uint64_t id; int dirty; } *seen;
static int nseen;

static void seen_path(char *out, size_t n)
{
    const char *c = getenv("XDG_CONFIG_HOME"), *h = getenv("HOME");
    if (c && *c)
        snprintf(out, n, "%s/kodiak/seen", c);
    else
        snprintf(out, n, "%s/.config/kodiak/seen", h ? h : ".");
}

static int seen_at(const char *where)
{
    for (int i = 0; i < nseen; i++)
        if (!strcmp(seen[i].where, where))
            return i;
    seen = realloc(seen, sizeof *seen * (size_t)(nseen + 1));
    seen[nseen].where = strdup(where);
    seen[nseen].id = 0;
    seen[nseen].dirty = 0;
    return nseen++;
}

/* Read what is there; what has changed here since wins. */
static void seen_load(void)
{
    char path[1100], line[600];
    seen_path(path, sizeof path);
    FILE *f = fopen(path, "r");
    while (f && nseen < 5000 && fgets(line, sizeof line, f)) {
        char *tab = strchr(line, '\t');
        line[strcspn(line, "\n")] = 0;
        if (!tab)
            continue;
        *tab = 0;
        int i = seen_at(tab + 1);
        uint64_t id = strtoull(line, NULL, 10);
        if (!seen[i].dirty && id > seen[i].id)
            seen[i].id = id;
    }
    if (f)
        fclose(f);
}

static void seen_save(void)
{
    char path[1100], tmp[1120];
    int any = 0;
    for (int i = 0; i < nseen; i++)
        any |= seen[i].dirty;
    if (!any)
        return;
    seen_load();                                /* another Kodiak may have written in the meantime */
    seen_path(path, sizeof path);
    snprintf(tmp, sizeof tmp, "%s.%d", path, (int)getpid());
    FILE *f = fopen(tmp, "w");
    if (!f)
        return;
    for (int i = 0; i < nseen; i++) {
        fprintf(f, "%llu\t%s\n", (unsigned long long)seen[i].id, seen[i].where);
        seen[i].dirty = 0;
    }
    if (fclose(f) || rename(tmp, path))
        unlink(tmp);
}

static void place_name(uint32_t room, char *out, size_t n)
{
    Room *r = room ? find_room(room) : NULL;
    snprintf(out, n, "%s/%s", server_key(), r ? r->name : "");
}

static void seen_note(uint32_t room, uint64_t id)
{
    char where[420];
    if (!id || (room && !find_room(room)))
        return;
    place_name(room, where, sizeof where);
    int i = seen_at(where);
    if (id > seen[i].id) {
        seen[i].id = id;
        seen[i].dirty = 1;
    }
}

static uint64_t seen_last(uint32_t room)
{
    char where[420];
    place_name(room, where, sizeof where);
    int i = seen_at(where);                     /* first: it may move the table */
    return seen[i].id;
}

/* ------------------------------------------------------------ what may call for attention */

static WMPropList *notify_dict(void)
{
    WMPropList *d = WMGetUDObjectForKey(A.ud, "NotifyRules");
    return d && WMIsPLDictionary(d) ? d : NULL;
}

static int notify_rule(uint32_t room)
{
    char where[420];
    WMPropList *d = notify_dict();
    if (!d)
        return NT_ALL;
    place_name(room, where, sizeof where);
    WMPropList *k = WMCreatePLString(where), *v = WMGetFromPLDictionary(d, k);
    int r = v && WMIsPLString(v) ? atoi(WMGetFromPLString(v)) : NT_ALL;
    WMReleasePropList(k);
    return r < 0 || r > 2 ? NT_ALL : r;
}

static void notify_set(uint32_t room, int rule)
{
    char where[420], n[8];
    ud_fresh();
    WMPropList *d = notify_dict();
    d = d ? WMRetainPropList(d) : WMCreatePLDictionary(NULL, NULL);
    place_name(room, where, sizeof where);
    snprintf(n, sizeof n, "%d", rule);
    WMPropList *k = WMCreatePLString(where), *v = WMCreatePLString(n);
    if (rule == NT_ALL)
        WMRemoveFromPLDictionary(d, k);
    else
        WMPutInPLDictionary(d, k, v);
    WMSetUDObjectForKey(A.ud, d, "NotifyRules");
    WMSynchronizeUserDefaults(A.ud);
    WMReleasePropList(k);
    WMReleasePropList(v);
    WMReleasePropList(d);
}

/* Is a line meant for us: our name in it, or an answer to something we said? */
static int about_me(const char *text, const char *quote)
{
    size_t n = strlen(A.nick);
    return n && (strcasestr(text, A.nick) || (quote && !strncmp(quote, A.nick, n) && quote[n] == ':'));
}

static const char *const NOTIFY_SAID[3] = { "Everything said here calls for your attention.", "Only lines with your name in them call for your attention.", "Nothing said here calls for your attention." };

static int notify_command(const char *s, uint32_t room, WMText *t)
{
    if (strncmp(s, "/notify", 7) || (s[7] && s[7] != ' '))
        return 0;
    const char *what = s[7] ? s + 8 : "";
    int r = !strcmp(what, "all") ? NT_ALL : !strcmp(what, "name") ? NT_NAME : !strcmp(what, "none") ? NT_NONE : -1;
    if (!A.conn)
        return 1;
    if (r >= 0)
        notify_set(room, r);
    text_note(t, NOTIFY_SAID[notify_rule(room)]);
    if (r < 0)
        text_note(t, "Change it with /notify all, /notify name or /notify none.");
    return 1;
}

static struct { WMWindow *win; uint32_t room[16]; WMPopUpButton *b[16]; int n; } NW;

static void notify_close(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (NW.win)
        WMDestroyWidget(NW.win);
    NW.win = NULL;
}

static void notify_pick(WMWidget *w, void *d)
{
    long i = (long)d;
    if (A.conn && (!NW.room[i] || find_room(NW.room[i])))
        notify_set(NW.room[i], WMGetPopUpButtonSelectedItem((WMPopUpButton *)w));
}

static void show_notify(void)
{
    if (!need_conn())
        return;
    notify_close(NULL, NULL);
    NW.n = 0;
    NW.room[NW.n++] = 0;
    for (Room *r = A.rooms; r && NW.n < 16; r = r->next)
        NW.room[NW.n++] = r->id;
    NW.win = WMCreateWindowWithStyle(A.scr, "notify", WMTitledWindowMask | WMClosableWindowMask);
    WMSetWindowTitle(NW.win, "Notifications");
    WMResizeWidget(NW.win, 370, (unsigned)(84 + NW.n * 28));
    WMSetWindowCloseAction(NW.win, notify_close, NULL);
    WMSetLabelTextColor(label(NW.win, "What may play a sound, count as unread or mark a window:", 12, 10, 350, A.small), A.dim);
    for (long i = 0; i < NW.n; i++) {
        Room *r = NW.room[i] ? find_room(NW.room[i]) : NULL;
        label(NW.win, r ? r->name : "Main chat", 14, 36 + (int)i * 28, 170, NULL);
        NW.b[i] = WMCreatePopUpButton(NW.win);
        place(NW.b[i], 190, 33 + (int)i * 28, 166, 22);
        WMAddPopUpButtonItem(NW.b[i], "Everything");
        WMAddPopUpButtonItem(NW.b[i], "Only my name");
        WMAddPopUpButtonItem(NW.b[i], "Nothing");
        WMSetPopUpButtonSelectedItem(NW.b[i], notify_rule(NW.room[i]));
        WMSetPopUpButtonAction(NW.b[i], notify_pick, (void *)i);
    }
    place(button(NW.win, "Close", notify_close), 270, 46 + NW.n * 28, 86, 26);
    show_window(NW.win);
}

/* ------------------------------------------------------------ folders kept as a copy */

/* One way: from the server to this computer. What has been fetched is
 * written down in a hidden file in the copy, so that a file changed here is
 * noticed and kept aside, and nothing is ever deleted here. */
typedef struct { char *path; uint64_t size, mtime; } Kept;       /* path within the folder; as it was on the server */
typedef struct { char host[256], remote[1024], local[2048]; int port; } Copy;
static struct {
    WMWindow *win;
    WMList *list;
    WMLabel *say;
    Copy *c; int n;
    int at;                                     /* the one being looked through, or -1 */
    Walk *walk; int nwalk;
    Kept *kept; int nkept;
    int fetched, set_aside;
    double next;
    char last[200];
} SY = { .at = -1 };

static void sync_free_kept(void)
{
    for (int i = 0; i < SY.nkept; i++)
        free(SY.kept[i].path);
    free(SY.kept);
    SY.kept = NULL;
    SY.nkept = 0;
}

static void sync_put(const char *path, uint64_t size, uint64_t mtime)
{
    int i = 0;
    while (i < SY.nkept && strcmp(SY.kept[i].path, path))
        i++;
    if (i == SY.nkept) {
        SY.kept = realloc(SY.kept, sizeof(Kept) * (size_t)(SY.nkept + 1));
        SY.kept[SY.nkept++].path = strdup(path);
    }
    SY.kept[i].size = size;
    SY.kept[i].mtime = mtime;
}

static void sync_read(const char *local)
{
    char path[2200], line[1500];
    sync_free_kept();
    snprintf(path, sizeof path, "%s/.kodiak-copy", local);
    FILE *f = fopen(path, "r");
    while (f && fgets(line, sizeof line, f)) {
        unsigned long long s, t;
        int n = 0;
        line[strcspn(line, "\n")] = 0;
        if (sscanf(line, "%llu %llu %n", &s, &t, &n) == 2 && n && line[n])
            sync_put(line + n, s, t);
    }
    if (f)
        fclose(f);
}

static void sync_write(const char *local, const char *path, uint64_t size, uint64_t mtime)
{
    char file[2200];
    snprintf(file, sizeof file, "%s/.kodiak-copy", local);
    FILE *f = fopen(file, "a");                 /* the last line about a file counts; tidied at each round */
    if (f) {
        fprintf(f, "%llu %llu %s\n", (unsigned long long)size, (unsigned long long)mtime, path);
        fclose(f);
    }
}

static void sync_tidy(const char *local)
{
    char file[2200], tmp[2210];
    snprintf(file, sizeof file, "%s/.kodiak-copy", local);
    snprintf(tmp, sizeof tmp, "%s.new", file);
    FILE *f = fopen(tmp, "w");
    if (!f)
        return;
    for (int i = 0; i < SY.nkept; i++)
        fprintf(f, "%llu %llu %s\n", (unsigned long long)SY.kept[i].size, (unsigned long long)SY.kept[i].mtime, SY.kept[i].path);
    if (fclose(f) || rename(tmp, file))
        unlink(tmp);
}

static void sync_load(void)
{
    WMPropList *a = WMGetUDObjectForKey(A.ud, "FolderCopies");
    free(SY.c);
    SY.c = NULL;
    SY.n = 0;
    for (int i = 0; a && WMIsPLArray(a) && i < WMGetPropListItemCount(a); i++) {
        WMPropList *d = WMGetFromPLArray(a, i);
        if (!WMIsPLDictionary(d))
            continue;
        const char *h = bm_get(d, "Host"), *r = bm_get(d, "Remote"), *l = bm_get(d, "Local"), *p = bm_get(d, "Port");
        if (!h || !l || *l != '/')
            continue;
        SY.c = realloc(SY.c, sizeof(Copy) * (size_t)(SY.n + 1));
        Copy *c = &SY.c[SY.n++];
        copy_str(c->host, sizeof c->host, h);
        copy_str(c->remote, sizeof c->remote, r ? r : "");
        copy_str(c->local, sizeof c->local, l);
        c->port = p ? atoi(p) : K_DEFAULT_PORT;
    }
}

static void sync_store(void)
{
    ud_fresh();
    WMPropList *a = WMCreatePLArray(NULL);
    for (int i = 0; i < SY.n; i++) {
        char port[16];
        const char *kv[4][2] = { { "Host", SY.c[i].host }, { "Port", port }, { "Remote", SY.c[i].remote }, { "Local", SY.c[i].local } };
        snprintf(port, sizeof port, "%d", SY.c[i].port);
        WMPropList *d = WMCreatePLDictionary(NULL, NULL);
        for (int j = 0; j < 4; j++) {
            WMPropList *k = WMCreatePLString(kv[j][0]), *v = WMCreatePLString(kv[j][1]);
            WMPutInPLDictionary(d, k, v);
            WMReleasePropList(k);
            WMReleasePropList(v);
        }
        WMAddToPLArray(a, d);
        WMReleasePropList(d);
    }
    WMSetUDObjectForKey(A.ud, a, "FolderCopies");
    WMSynchronizeUserDefaults(A.ud);
    WMReleasePropList(a);
}

static void sync_say(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(SY.last, sizeof SY.last, fmt, ap);
    va_end(ap);
    if (SY.win)
        WMSetLabelText(SY.say, SY.last);
}

static void sync_push(const char *remote, const char *local, int depth)
{
    if (depth > 24 || SY.nwalk > 20000)
        return;
    SY.walk = realloc(SY.walk, sizeof(Walk) * (size_t)(SY.nwalk + 1));
    Walk *w = &SY.walk[SY.nwalk++];
    copy_str(w->remote, sizeof w->remote, remote);
    copy_str(w->local, sizeof w->local, local);
    w->depth = depth;
}

/* Ask for the next folder; when all have been seen, go on to the next copy. */
static void sync_next(void)
{
    while (A.conn && !SY.nwalk) {
        if (SY.at >= 0 && SY.at < SY.n) {
            char when[16];
            sync_tidy(SY.c[SY.at].local);
            fmt_time(when, sizeof when, "%H:%M", time(NULL));
            if (SY.set_aside)
                sync_say("%s: %d file(s) to fetch; %d changed here and kept aside.", when, SY.fetched, SY.set_aside);
            else
                sync_say(SY.fetched ? "%s: %d new or changed file(s) to fetch." : "%s: up to date.", when, SY.fetched);
        }
        do
            SY.at++;
        while (SY.at < SY.n && (strcmp(SY.c[SY.at].host, A.host) || SY.c[SY.at].port != A.port));
        if (SY.at >= SY.n) {
            SY.at = -1;
            SY.next = now_s() + 300;
            queue_changed();
            return;
        }
        if (mkdirs(SY.c[SY.at].local)) {
            sync_say("Cannot make the folder %.120s", SY.c[SY.at].local);
            continue;
        }
        sync_read(SY.c[SY.at].local);
        sync_push(SY.c[SY.at].remote, SY.c[SY.at].local, 0);
    }
    if (!A.conn)
        return;
    Walk w = SY.walk[--SY.nwalk];
    begin(T_FILE_LIST);
    msg_str(&rq, F_PATH, w.remote);
    submit(K_SYNC, w.remote, w.local, (uint64_t)w.depth);
}

static void sync_file(const char *remote, const char *local, const char *name, uint64_t size, uint64_t mtime)
{
    const Copy *c = &SY.c[SY.at];
    const char *within = local + strlen(c->local) + 1;
    struct stat sb;
    int i = 0, have = !lstat(local, &sb);
    while (i < SY.nkept && strcmp(SY.kept[i].path, within))
        i++;
    if (have && i < SY.nkept && SY.kept[i].size == size && SY.kept[i].mtime == mtime)
        return;                                 /* fetched as it is now; what was done to it here since is our own business */
    if (have && !S_ISREG(sb.st_mode))
        return;
    if (have && i == SY.nkept && (uint64_t)sb.st_size == size && (uint64_t)sb.st_mtime == mtime) {
        sync_put(within, size, mtime);
        return;
    }
    for (int k = 0; k < A.nx; k++)
        if ((A.x[k]->state == XF_RUN || A.x[k]->state == XF_WAIT) && !strcmp(A.x[k]->local, local))
            return;                             /* on its way already */
    if (have && (i == SY.nkept || (uint64_t)sb.st_size != SY.kept[i].size || (uint64_t)sb.st_mtime != SY.kept[i].mtime)) {
        char aside[2300], day[32];              /* changed here as well as there: keep ours under another name */
        fmt_time(day, sizeof day, "%Y-%m-%d %H%M%S", time(NULL));
        snprintf(aside, sizeof aside, "%s (mine, %s)", local, day);
        if (rename(local, aside))
            return;
        SY.set_aside++;
    }
    char part[2300];
    snprintf(part, sizeof part, "%s.part", local);
    unlink(part);                               /* half of an older version is no start */
    queue_xfer(0, remote, local, name, size);
    A.x[A.nx - 1]->mtime = mtime;
    copy_str(A.x[A.nx - 1]->copy_root, sizeof A.x[0]->copy_root, c->local);
    SY.fetched++;
}

static void got_sync(const Msg *m, const char *remote, const char *local, int depth)
{
    size_t pos = 0, l;
    uint16_t id;
    const uint8_t *d;
    if (SY.at < 0 || SY.at >= SY.n)
        return;
    if (!m) {
        if (!depth)
            sync_say("The server does not show the folder /%.100s", remote);
        sync_next();
        return;
    }
    while (msg_next(m, &pos, &id, &d, &l)) {
        char name[256], rp[1300], lp[2048];
        if (id != F_ENTRY || l < 18 || l - 17 > 255 || !safe_name((const char *)d + 17, l - 17))
            continue;
        memcpy(name, d + 17, l - 17);
        name[l - 17] = 0;
        join_path(rp, sizeof rp, remote, name);
        if (snprintf(lp, sizeof lp, "%s/%s", local, name) >= (int)sizeof lp)
            continue;
        if (d[0] == 1) {
            struct stat sb;
            if ((!mkdir(lp, 0755) || errno == EEXIST) && !lstat(lp, &sb) && S_ISDIR(sb.st_mode))
                sync_push(rp, lp, depth + 1);
        } else if (d[0] == 0)
            sync_file(rp, lp, name, rd64(d + 1), rd64(d + 9));
    }
    sync_next();
}

/* A file of a copy has arrived: give it the server's date and write it down. */
static void sync_done(Xfer *x)
{
    struct timespec ts[2] = { { (time_t)x->mtime, 0 }, { (time_t)x->mtime, 0 } };
    x->told = 1;
    if (x->state != XF_DONE)
        return;
    utimensat(AT_FDCWD, x->local, ts, 0);
    sync_write(x->copy_root, x->local + strlen(x->copy_root) + 1, x->size, x->mtime);
    if (SY.at >= 0 && SY.at < SY.n && !strcmp(SY.c[SY.at].local, x->copy_root))
        sync_put(x->local + strlen(x->copy_root) + 1, x->size, x->mtime);
}

static void sync_start(void)
{
    if (SY.at >= 0 || !A.conn)
        return;
    SY.nwalk = SY.fetched = SY.set_aside = 0;
    sync_next();
}

static void sync_stop(void)
{
    SY.at = -1;
    SY.nwalk = 0;
    SY.next = 0;
}

static void sync_fill(void)
{
    if (!SY.win)
        return;
    WMClearList(SY.list);
    for (int i = 0; i < SY.n; i++) {
        char line[1500];
        snprintf(line, sizeof line, "%.60s: /%.300s   to   %.500s", SY.c[i].host, SY.c[i].remote, SY.c[i].local);
        WMAddListItem(SY.list, line);
    }
}

static void sync_close(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (SY.win)
        WMDestroyWidget(SY.win);
    SY.win = NULL;
}

static void sync_add(WMWidget *w, void *d)
{
    (void)w; (void)d;
    char q[1200], dflt[2048];
    if (!need_conn() || SY.at >= 0)
        return;
    if (!(A.perms & P_DOWNLOAD)) {
        WMRunAlertPanel(A.scr, SY.win, "Folder Copies", "You are not allowed to download from this server.", "OK", NULL, NULL);
        return;
    }
    const char *last = strrchr(A.cwd, '/');
    last = last ? last + 1 : *A.cwd ? A.cwd : A.server;
    char clean[128];
    copy_str(clean, sizeof clean, last);
    for (char *c = clean; *c; c++)
        if (*c == '/')
            *c = '-';
    snprintf(dflt, sizeof dflt, "%s/%s", download_dir(), *clean && *clean != '.' ? clean : "copy");
    snprintf(q, sizeof q, "Keep a copy of the folder open in the Files tab, /%.200s, in this folder on your computer:", A.cwd);
    char *local = WMRunInputPanel(A.scr, SY.win, "Folder Copies", q, dflt, "Keep a Copy", "Cancel");
    if (!local)
        return;
    char *path = wexpandpath(local);
    wfree(local);
    size_t n = path ? strlen(path) : 0;
    while (n > 1 && path[n - 1] == '/')
        path[--n] = 0;
    int clash = 0;
    for (int i = 0; path && i < SY.n; i++) {    /* two copies in one place would fight */
        size_t k = strlen(SY.c[i].local);
        clash |= (!strncmp(SY.c[i].local, path, k) && (!path[k] || path[k] == '/')) || (!strncmp(SY.c[i].local, path, n) && (!SY.c[i].local[n] || SY.c[i].local[n] == '/'));
    }
    if (!path || *path != '/' || n < 2 || n > 1500 || clash)
        WMRunAlertPanel(A.scr, SY.win, "Folder Copies", clash ? "Another copy is kept there already. Choose a folder of its own." : "Give the whole path of a folder, starting with / or ~/.", "OK", NULL, NULL);
    else if (A.conn) {
        SY.c = realloc(SY.c, sizeof(Copy) * (size_t)(SY.n + 1));
        Copy *c = &SY.c[SY.n++];
        copy_str(c->host, sizeof c->host, A.host);
        c->port = A.port;
        copy_str(c->remote, sizeof c->remote, A.cwd);
        copy_str(c->local, sizeof c->local, path);
        sync_store();
        sync_fill();
        sync_start();
    }
    if (path)
        wfree(path);
}

static void sync_remove(WMWidget *w, void *d)
{
    (void)w; (void)d;
    int row = WMGetListSelectedItemRow(SY.list);
    if (row < 0 || row >= SY.n)
        return;
    sync_stop();
    memmove(SY.c + row, SY.c + row + 1, sizeof(Copy) * (size_t)(SY.n - row - 1));
    SY.n--;
    SY.next = now_s() + 300;
    sync_store();
    sync_fill();
    sync_say("No longer kept up to date. The files that are there stay.");
}

static void sync_now(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (need_conn())
        sync_start();
}

static void show_sync(void)
{
    if (SY.win) {
        XMapRaised(A.dpy, WMWidgetXID(SY.win));
        return;
    }
    SY.win = WMCreateWindowWithStyle(A.scr, "copies", WMTitledWindowMask | WMClosableWindowMask | WMMiniaturizableWindowMask);
    WMSetWindowTitle(SY.win, "Folder Copies");
    WMResizeWidget(SY.win, 500, 262);
    WMSetWindowCloseAction(SY.win, sync_close, NULL);
    label(SY.win, "Folders of a server kept up to date on this computer:", 12, 10, 470, NULL);
    SY.list = WMCreateList(SY.win);
    place(SY.list, 12, 32, 476, 110);
    SY.say = label(SY.win, SY.last, 12, 148, 476, A.small);
    WMSetLabelTextColor(label(SY.win, "Looked at when you connect and every five minutes. Nothing is deleted here, and a file you", 12, 168, 480, A.small), A.dim);
    WMSetLabelTextColor(label(SY.win, "changed yourself is kept aside when a new one comes. What you change is not sent to the server.", 12, 183, 480, A.small), A.dim);
    place(button(SY.win, "Add This Folder...", sync_add), 12, 222, 140, 26);
    place(button(SY.win, "Remove", sync_remove), 160, 222, 80, 26);
    place(button(SY.win, "Look Now", sync_now), 248, 222, 90, 26);
    place(button(SY.win, "Close", sync_close), 402, 222, 86, 26);
    show_window(SY.win);
    sync_fill();
}

/* ------------------------------------------------------------ the connection */

static struct { WMWindow *win; WMLabel *v[7]; double pinged; int ms, best, n; } CW = { .ms = -1 };

static void details_close(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (CW.win)
        WMDestroyWidget(CW.win);
    CW.win = NULL;
}

static void ping(void)
{
    CW.pinged = now_s();
    begin(T_PING);
    submit(K_PING, NULL, NULL, (uint64_t)(CW.pinged * 1000));
}

static void got_ping(uint64_t sent)
{
    double ms = now_s() * 1000 - (double)sent;
    CW.ms = ms < 0 ? 0 : (int)(ms + 0.5);
}

static void details_fill(void)
{
    char s[300], t[64], fp[96];
    if (!CW.win)
        return;
    if (A.conn) {
        snprintf(s, sizeof s, "%.120s  (%.150s:%d)", A.server, A.host, A.port);
        WMSetLabelText(CW.v[0], s);
        long up = (long)(time(NULL) - A.since);
        fmt_time(t, sizeof t, "%H:%M, %d %b", A.since);
        snprintf(s, sizeof s, "%s  (%ld h %02ld min)", t, up / 3600, up / 60 % 60);
        WMSetLabelText(CW.v[1], s);
        if (CW.ms < 0)
            snprintf(s, sizeof s, "measuring...");
        else
            snprintf(s, sizeof s, "%d ms  (%s)", CW.ms, CW.ms < 60 ? "very good" : CW.ms < 150 ? "good" : CW.ms < 300 ? "you will notice it in voice" : "slow");
        WMSetLabelText(CW.v[2], s);
        WMSetLabelText(CW.v[3], !A.udp_in ? "over the main connection: this server offers no UDP" : uvoice_live() ? "over UDP, the quick way"
                                          : "over the main connection: UDP does not get through");
        fp_text(conn_fingerprint(A.conn), fp);
        snprintf(s, sizeof s, "TLS 1.3, server %.23s...", fp);
        WMSetLabelText(CW.v[4], s);
    } else {
        WMSetLabelText(CW.v[0], A.rc_timer ? "not connected; trying again by itself" : "not connected");
        for (int i = 1; i < 5; i++)
            WMSetLabelText(CW.v[i], "-");
    }
    if (A.drop_at) {
        fmt_time(t, sizeof t, "%H:%M, %d %b", A.drop_at);
        snprintf(s, sizeof s, "%s: %.200s", t, A.drop_why);
    } else
        snprintf(s, sizeof s, "not since Kodiak was started");
    WMSetLabelText(CW.v[5], s);
    snprintf(s, sizeof s, "%d", A.drops);
    WMSetLabelText(CW.v[6], s);
}

static void details_tick(void)
{
    if (!CW.win)
        return;
    if (A.conn && now_s() - CW.pinged > 3)
        ping();
    details_fill();
}

static void show_details(void)
{
    static const char *name[7] = { "Server:", "Connected since:", "Ping:", "Voice goes:", "Encryption:", "Last cut off:", "Times cut off:" };
    if (CW.win) {
        XMapRaised(A.dpy, WMWidgetXID(CW.win));
        return;
    }
    CW.win = WMCreateWindowWithStyle(A.scr, "connection", WMTitledWindowMask | WMClosableWindowMask | WMMiniaturizableWindowMask);
    WMSetWindowTitle(CW.win, "Connection");
    WMResizeWidget(CW.win, 460, 228);
    WMSetWindowCloseAction(CW.win, details_close, NULL);
    for (int i = 0; i < 7; i++) {
        WMSetLabelTextAlignment(label(CW.win, name[i], 8, 12 + i * 24, 112, A.bold), WARight);
        CW.v[i] = label(CW.win, "", 128, 12 + i * 24, 322, i == 5 ? A.small : NULL);
    }
    place(button(CW.win, "Close", details_close), 362, 190, 86, 26);
    show_window(CW.win);
    if (A.conn)
        ping();
    details_fill();
}

/* ------------------------------------------------------------ soundboard */

enum { SB_COLS = 4, SB_ROWS = 6 };
static struct { WMWindow *win; WMPopUpButton *to; WMButton *b[SB_COLS * SB_ROWS], *more; uint32_t room[32]; int nroom, first; } SB;

static void soundboard_close(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (SB.win)
        WMDestroyWidget(SB.win);
    SB.win = NULL;
}

static void soundboard_fill(void)
{
    if (!SB.win)
        return;
    if (SB.first >= A.nsnd)
        SB.first = 0;
    for (int i = 0; i < SB_COLS * SB_ROWS; i++) {
        int at = SB.first + i;
        WMSetButtonText(SB.b[i], at < A.nsnd ? A.snd[at].name : "");
        WMSetButtonEnabled(SB.b[i], at < A.nsnd);
    }
    WMSetButtonEnabled(SB.more, A.nsnd > SB_COLS * SB_ROWS);
}

/* Which room it plays into; kept on the one chosen while that is open. */
static void soundboard_rooms(uint32_t want)
{
    if (!SB.win)
        return;
    int sel = 0;
    while (WMGetPopUpButtonNumberOfItems(SB.to))
        WMRemovePopUpButtonItem(SB.to, 0);
    SB.nroom = 0;
    WMAddPopUpButtonItem(SB.to, "Main chat");
    SB.room[SB.nroom++] = 0;
    for (Room *r = A.rooms; r && SB.nroom < 32; r = r->next) {
        if (r->id == want)
            sel = SB.nroom;
        WMAddPopUpButtonItem(SB.to, r->name);
        SB.room[SB.nroom++] = r->id;
    }
    WMSetPopUpButtonSelectedItem(SB.to, sel);
}

static uint32_t soundboard_room(void)
{
    int i = SB.win ? WMGetPopUpButtonSelectedItem(SB.to) : 0;
    return i > 0 && i < SB.nroom ? SB.room[i] : 0;
}

static void soundboard_play(WMWidget *w, void *d)
{
    (void)w;
    int at = SB.first + (int)(long)d;
    if (at < A.nsnd)
        send_sound(A.snd[at].name, soundboard_room());
}

static void soundboard_more(WMWidget *w, void *d)
{
    (void)w; (void)d;
    SB.first += SB_COLS * SB_ROWS;
    soundboard_fill();
}

static void show_soundboard(void)
{
    Room *here = current_room();
    if (!need_conn())
        return;
    uint32_t want = here ? here->id : A.talk_room ? A.talk_room : A.rooms ? A.rooms->id : 0;
    if (SB.win) {
        XMapRaised(A.dpy, WMWidgetXID(SB.win));
        soundboard_rooms(want);
        return;
    }
    SB.win = WMCreateWindowWithStyle(A.scr, "soundboard", WMTitledWindowMask | WMClosableWindowMask | WMMiniaturizableWindowMask);
    WMSetWindowTitle(SB.win, "Soundboard");
    WMResizeWidget(SB.win, 16 + SB_COLS * 106, 76 + SB_ROWS * 32);
    WMSetWindowCloseAction(SB.win, soundboard_close, NULL);
    label(SB.win, "Play to:", 10, 12, 60, NULL);
    SB.to = WMCreatePopUpButton(SB.win);
    place(SB.to, 72, 9, 200, 22);
    for (long i = 0; i < SB_COLS * SB_ROWS; i++) {
        SB.b[i] = WMCreateCommandButton(SB.win);
        WMSetButtonAction(SB.b[i], soundboard_play, (void *)i);
        place(SB.b[i], 10 + (int)(i % SB_COLS) * 106, 40 + (int)(i / SB_COLS) * 32, 100, 28);
    }
    WMSetLabelTextColor(label(SB.win, "Everyone there hears it. New ones: Emoji and Sounds.", 10, 48 + SB_ROWS * 32, 320, A.small), A.dim);
    SB.more = button(SB.win, "More", soundboard_more);
    place(SB.more, 10 + 3 * 106, 42 + SB_ROWS * 32, 100, 26);
    show_window(SB.win);
    soundboard_rooms(want);
    soundboard_fill();
}

/* ------------------------------------------------------------ invites */

typedef struct { char code[40], by[64]; uint32_t left; uint64_t until; } Inv;
static struct { WMWindow *win; WMList *list; WMTextField *link, *uses, *days; Inv *v; int n; uint32_t web; char fresh[40]; } IV;

static void invites_close(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (IV.win)
        WMDestroyWidget(IV.win);
    IV.win = NULL;
}

static void invites_reload(void)
{
    begin(T_INVITE_LIST);
    submit(K_INVITES, NULL, NULL, 0);
}

static void invites_select(WMWidget *w, void *d)
{
    (void)w; (void)d;
    int row = WMGetListSelectedItemRow(IV.list);
    char s[500];
    if (row < 0 || row >= IV.n)
        return;
    if (IV.web)
        snprintf(s, sizeof s, "https://%s:%u/#invite=%s", A.host, IV.web, IV.v[row].code);
    else
        snprintf(s, sizeof s, "%s:%d  invite %s", A.host, A.port, IV.v[row].code);
    WMSetTextFieldText(IV.link, s);
    WMSetFocusToWidget(IV.link);
    WMSelectTextFieldRange(IV.link, wmkrange(0, (int)strlen(s)));
}

static void got_invites(const Msg *m)
{
    size_t pos = 0, l;
    uint16_t id;
    const uint8_t *d;
    int sel = -1;
    IV.n = 0;
    IV.web = 0;
    msg_get_u32(m, F_PORT, &IV.web);
    while (msg_next(m, &pos, &id, &d, &l)) {
        if (id != F_INVITE || l < 13 || l > 140)
            continue;
        char text[140], *nl;
        memcpy(text, d + 12, l - 12);
        text[l - 12] = 0;
        if (!(nl = strchr(text, '\n')))
            continue;
        *nl = 0;
        IV.v = realloc(IV.v, sizeof(Inv) * (size_t)(IV.n + 1));
        Inv *v = &IV.v[IV.n++];
        v->left = rd32(d);
        v->until = rd64(d + 4);
        copy_str(v->code, sizeof v->code, text);
        copy_str(v->by, sizeof v->by, nl + 1);
        text_clean(v->code, 0);
        text_clean(v->by, 0);
        if (!strcmp(v->code, IV.fresh))
            sel = IV.n - 1;
    }
    if (!IV.win)
        return;
    WMClearList(IV.list);
    for (int i = 0; i < IV.n; i++) {
        char line[240], day[40];
        fmt_time(day, sizeof day, "%d %b %H:%M", (time_t)IV.v[i].until);
        snprintf(line, sizeof line, "%s    for %u more, until %s, by %s", IV.v[i].code, IV.v[i].left, day, IV.v[i].by);
        WMAddListItem(IV.list, line);
    }
    if (sel >= 0) {
        WMSelectListItem(IV.list, sel);
        invites_select(NULL, NULL);
    } else
        WMSetTextFieldText(IV.link, "");
}

static void got_invite(const Msg *m)
{
    char *code = msg_dup_str(m, F_INVITE);
    copy_str(IV.fresh, sizeof IV.fresh, code);
    free(code);
    invites_reload();
}

static void invites_new(WMWidget *w, void *d)
{
    (void)w; (void)d;
    if (!need_conn())
        return;
    char *u = field(IV.uses), *y = field(IV.days);
    begin(T_INVITE_ADD);
    msg_u32(&rq, F_COUNT, (uint32_t)(atoi(u) < 1 ? 1 : atoi(u)));
    msg_u64(&rq, F_TIME, (uint64_t)(atoi(y) < 1 ? 1 : atoi(y)));
    submit(K_INVITE, NULL, NULL, 0);
    wfree(u);
    wfree(y);
}

static void invites_del(WMWidget *w, void *d)
{
    (void)w; (void)d;
    int row = WMGetListSelectedItemRow(IV.list);
    if (row < 0 || row >= IV.n || !need_conn())
        return;
    begin(T_INVITE_DEL);
    msg_str(&rq, F_INVITE, IV.v[row].code);
    submit(K_INVITEGONE, NULL, NULL, 0);
}

static void show_invites(void)
{
    if (!need_conn())
        return;
    if (!(A.perms & P_ACCOUNTS)) {
        WMRunAlertPanel(A.scr, A.win, "Invites", "Only administrators can invite people.", "OK", NULL, NULL);
        return;
    }
    if (IV.win) {
        XMapRaised(A.dpy, WMWidgetXID(IV.win));
        invites_reload();
        return;
    }
    IV.fresh[0] = 0;
    IV.win = WMCreateWindowWithStyle(A.scr, "invites", WMTitledWindowMask | WMClosableWindowMask | WMMiniaturizableWindowMask);
    WMSetWindowTitle(IV.win, "Invites");
    WMResizeWidget(IV.win, 470, 280);
    WMSetWindowCloseAction(IV.win, invites_close, NULL);
    label(IV.win, "Whoever has one of these can make an account here:", 12, 10, 440, NULL);
    IV.list = WMCreateList(IV.win);
    place(IV.list, 12, 32, 446, 110);
    WMSetListAction(IV.list, invites_select, NULL);
    label(IV.win, "Give them:", 12, 154, 76, NULL);
    IV.link = WMCreateTextField(IV.win);
    place(IV.link, 90, 151, 368, 24);
    WMSetLabelTextColor(label(IV.win, "Copied when selected. In Kodiak, Register asks for the code.", 90, 178, 368, A.small), A.dim);
    label(IV.win, "New one for", 12, 206, 82, NULL);
    IV.uses = WMCreateTextField(IV.win);
    place(IV.uses, 96, 203, 40, 24);
    WMSetTextFieldText(IV.uses, "1");
    label(IV.win, "people, good for", 142, 206, 110, NULL);
    IV.days = WMCreateTextField(IV.win);
    place(IV.days, 254, 203, 40, 24);
    WMSetTextFieldText(IV.days, "7");
    label(IV.win, "days", 300, 206, 40, NULL);
    place(button(IV.win, "Make", invites_new), 372, 202, 86, 26);
    place(button(IV.win, "Withdraw", invites_del), 12, 242, 96, 26);
    place(button(IV.win, "Close", invites_close), 372, 242, 86, 26);
    show_window(IV.win);
    invites_reload();
}

/* ------------------------------------------------------------ Window Maker's colours */

typedef struct { int r, g, b, ok; } Rgb;

static int light_of(Rgb c) { return (c.r * 299 + c.g * 587 + c.b * 114) / 1000; }

static Rgb mix(Rgb a, Rgb b, int pct)
{
    return (Rgb){ a.r + (b.r - a.r) * pct / 100, a.g + (b.g - a.g) * pct / 100, a.b + (b.b - a.b) * pct / 100, 1 };
}

/* A colour or texture of the current theme. Of a gradient, the middle. */
static Rgb wm_color(WMPropList *dict, const char *key)
{
    Rgb out = { 0, 0, 0, 0 };
    WMPropList *k = WMCreatePLString(key), *v = WMGetFromPLDictionary(dict, k);
    WMReleasePropList(k);
    int n = v && WMIsPLArray(v) ? WMGetPropListItemCount(v) : 0, found = 0;
    if (!v)
        return out;
    for (int i = n ? 1 : 0; i < (n ? n : 1); i++) {
        WMPropList *e = n ? WMGetFromPLArray(v, i) : v;
        XColor c;
        if (e && WMIsPLString(e) && XParseColor(A.dpy, DefaultColormap(A.dpy, DefaultScreen(A.dpy)), WMGetFromPLString(e), &c)) {
            out.r += c.red >> 8;
            out.g += c.green >> 8;
            out.b += c.blue >> 8;
            found++;
        }
    }
    if (found) {
        out.r /= found;
        out.g /= found;
        out.b /= found;
        out.ok = 1;
    }
    return out;
}

static WMColor *rgb_color(Rgb c)
{
    return WMCreateRGBColor(A.scr, (unsigned short)(c.r * 257), (unsigned short)(c.g * 257), (unsigned short)(c.b * 257), False);
}

/* WINGs has no call to change the colours it paints its own widgets with,
 * so this writes into them. How they are laid out is private to WINGs;
 * colors_known() compares with what its public calls say first, and with a
 * WINGs that does it differently only the chat takes the theme's colours. */
typedef struct { WMScreen *scr; XColor color; unsigned short alpha; short refs; GC gc; } WingsColor;

static int colors_known(void)
{
    WMColor *c[4] = { A.gray, A.black, A.dark, A.white };
    for (int i = 0; i < 4; i++) {
        GC gc = WMColorGC(c[i]);
        WingsColor *in = (WingsColor *)(void *)c[i];
        if (in->scr != A.scr || in->color.pixel != WMColorPixel(c[i]) || in->color.red != WMRedComponentOfColor(c[i]) || in->color.blue != WMBlueComponentOfColor(c[i]) || in->gc != gc)
            return 0;
    }
    return 1;
}

static void recolor(WMColor *c, Rgb v)
{
    XColor x = { .red = (unsigned short)(v.r * 257), .green = (unsigned short)(v.g * 257), .blue = (unsigned short)(v.b * 257), .flags = DoRed | DoGreen | DoBlue };
    if (XAllocColor(A.dpy, DefaultColormap(A.dpy, DefaultScreen(A.dpy)), &x)) {
        ((WingsColor *)(void *)c)->color = x;
        XSetForeground(A.dpy, WMColorGC(c), x.pixel);
    }
}

/* Text on this background that can be read: `want`, moved towards black or white as far as needed. */
static Rgb readable(Rgb want, Rgb on, int apart)
{
    Rgb end = light_of(on) < 128 ? (Rgb){ 255, 255, 255, 1 } : (Rgb){ 0, 0, 0, 1 };
    for (int i = 0; i <= 100; i += 10) {
        Rgb c = mix(want, end, i);
        if (abs(light_of(c) - light_of(on)) >= apart)
            return c;
    }
    return end;
}

/* Fills in the chat colours from the theme. 0 when there is none to be found. */
static int wm_theme(void)
{
    char *path = wdefaultspathfordomain("WindowMaker");
    WMPropList *d = path ? WMReadPropListFromFile(path) : NULL;
    int ok = 0;
    if (path)
        wfree(path);
    if (d && WMIsPLDictionary(d)) {
        Rgb bg = wm_color(d, "MenuTextBack"), fg = wm_color(d, "MenuTextColor"), title = wm_color(d, "FTitleBack"), high = wm_color(d, "HighlightColor");
        if (bg.ok) {
            Rgb white = { 255, 255, 255, 1 }, black = { 0, 0, 0, 1 };
            int dark = light_of(bg) < 110;
            Rgb page = dark ? mix(bg, black, 25) : mix(bg, white, 70);      /* chat is read for hours: calmer than a menu */
            Rgb text = readable(fg.ok ? fg : dark ? white : black, page, 130);
            Rgb accent = title.ok && abs(light_of(title) - light_of(page)) > 20 ? title : high.ok ? high : text;
            int grey = abs(accent.r - accent.g) < 14 && abs(accent.g - accent.b) < 14;
            Rgb nick = readable(grey ? (Rgb){ 0x3a, 0x6a, 0xc0, 1 } : accent, page, 95);
            A.c_bg = rgb_color(page);
            A.c_text = rgb_color(text);
            A.c_dim = rgb_color(mix(text, page, 38));
            A.c_nick = rgb_color(nick);
            A.c_me = rgb_color(mix(text, page, 25));
            A.c_emote = rgb_color(readable((Rgb){ (nick.r + 160) / 2, nick.g / 2 + 30, (nick.b + 190) / 2, 1 }, page, 75));
            A.c_link = rgb_color(readable((Rgb){ 0x1a, 0x8a, 0xa0, 1 }, page, 75));
            A.c_alert = rgb_color(readable((Rgb){ 0xc0, 0x28, 0x28, 1 }, page, 60));
            A.bg_rgb[0] = (uint8_t)page.r;
            A.bg_rgb[1] = (uint8_t)page.g;
            A.bg_rgb[2] = (uint8_t)page.b;
            ok = 1;
            if (!colors_known()) {
                WMReleasePropList(d);
                return ok;
            }
            /* The rest of the windows: WINGs paints everything with these four. */
            recolor(A.gray, bg);
            recolor(A.black, readable(fg.ok ? fg : dark ? white : black, bg, 110));
            recolor(A.dark, mix(bg, black, dark ? 45 : 50));
            recolor(A.white, dark ? mix(bg, white, 16) : mix(bg, white, 92));
            A.dim = rgb_color(readable(mix(text, bg, 40), bg, 60));
            A.blue = rgb_color(readable(nick, bg, 60));
            A.navy = rgb_color(readable((Rgb){ 0x40, 0x30, 0x80, 1 }, bg, 60));
            A.red = rgb_color(readable((Rgb){ 0xc0, 0x30, 0x30, 1 }, bg, dark ? 75 : 50));
            A.green = rgb_color(readable((Rgb){ 0x20, 0x8a, 0x4a, 1 }, bg, 45));
        }
    }
    if (d)
        WMReleasePropList(d);
    return ok;
}
