/* The window client, driven at random against tests/hostile.py (a server
 * that answers with nonsense). Built from the client's own source with its
 * modal panels answered by chance. Meant to run under a sanitizer in a
 * throwaway X display and home folder, from client/:
 *
 *   P="WINGs wmlib openssl opus alsa speexdsp"
 *   gcc -g -fsanitize=address,undefined -DHAVE_VOICE -DHAVE_SPEEXDSP -I. $(pkg-config --cflags $P) \
 *       ../tests/clientfuzz.c knet.c voice.c crypt.c uvoice.c games.c textwidth.c \
 *       -o clientfuzz $(pkg-config --libs $P) -lXext -lpthread -ldl -lm
 *   ../tests/hostile.py 10700 cert.pem key.pem 1 &  ./clientfuzz 1
 *
 * The number picks what happens; it ends with "finished". The server's
 * fingerprint has to be known in that home folder already. */
#include <WINGs/WINGs.h>
#include <stdlib.h>
#include <string.h>
static char *fz_input(const char *def)
{
    static const char *s[] = { "", "a", "10", "Tea? | yes | no", "a rather long line of text to put in a small space, again and again and again" };
    int r = rand() % 7;
    return r == 6 ? NULL : wstrdup(r == 5 ? (def ? def : "") : s[r]);
}
#define WMRunAlertPanel(...) (rand() % 3 - 1)
#define WMRunInputPanel(s, w, t, m, def, a, b) fz_input(def)
#define main kodiak_main
#include "../client/main.c"
#undef main

static int left = 2000;
static void drive(void *d)
{
    (void)d;
    int n = 0, k = rand() % 60;
    PM *p = NULL;
    Room *r = NULL;
    Game *g = NULL;
    for (PM *q = A.pms; q; q = q->next) if (rand() % ++n == 0) p = q;
    n = 0;
    for (Room *q = A.rooms; q; q = q->next) if (rand() % ++n == 0) r = q;
    n = 0;
    for (Game *q = games; q; q = q->next) if (rand() % ++n == 0) g = q;
    if (left % 250 == 0)
        fprintf(stderr, "clientfuzz: %d to go\n", left);
    if (--left <= 0) {
        fprintf(stderr, "clientfuzz: finished\n");
        _exit(0);
    }
    if (A.users && A.nu) WMSelectListItem(A.users, rand() % A.nu);
    if (A.files && A.nf) WMSelectListItem(A.files, rand() % A.nf);
    if (A.posts && A.np) WMSelectListItem(A.posts, rand() % A.np);
    if (A.msgwin && A.nmsgs) WMSelectListItem(A.msglist, rand() % A.nmsgs);
    if (!A.conn) {
        if (rand() % 4 == 0)
            do_connect("127.0.0.1", 10700, rand() & 1 ? "" : "x", rand() & 1 ? NULL : "y", "Fuzz", 1);
        return;
    }
    switch (k) {
    case 0: case 1: case 2: room_join((uint32_t)(1 + rand() % 3), "x"); break;
    case 3: if (r) show_board(r); break;
    case 4: if (r) show_manage(NULL, r); break;
    case 5: if (r && rand() % 4 == 0) room_close(NULL, r); break;
    case 6: case 7: pm_open((uint32_t)(1 + rand() % 5), "Someone", rand() & 1); break;
    case 8: if (p) game_offer(p, rand() % GAMES); break;
    case 9: case 10: if (p) game_answer(p, rand() & 1); break;
    case 11: if (p) pm_say(p, "hello :grin: there"); break;
    case 12: if (p) pm_trust(p); break;
    case 13: if (p) pm_safety(p); break;
    case 14: if (p && rand() % 3 == 0) pm_close(NULL, p); break;
    case 15: show_msgs(); break;
    case 16: if (A.msgwin) msgs_do(NULL, (void *)(long)(rand() % 3)); break;
    case 17: msg_command(rand() & 1 ? "/edit new" : rand() & 1 ? "/delete" : "/reply hm", r ? r->id : 0, r ? r->text : A.chat, A.win); break;
    case 18: case 19: case 20: if (g) game_mouse(g, 0, rand() % 460, rand() % 330); break;
    case 21: if (g) game_b1(NULL, g); break;
    case 22: if (g) game_b2(NULL, g); break;
    case 23: if (g && rand() % 3 == 0) game_close(NULL, g); break;
    case 24: show_keys(); snprintf(A.rc_login, sizeof A.rc_login, "x"); break;
    case 25: if (A.keywin) { if (A.nkeys) WMSelectListItem(A.keylist, rand() % A.nkeys); keys_remove(NULL, NULL); } break;
    case 26: show_rooms(NULL, NULL); break;
    case 27: show_accounts(NULL, NULL); break;
    case 28: show_members(NULL, NULL); break;
    case 29: show_bans(NULL, NULL); break;
    case 30: show_log(NULL, NULL); break;
    case 31: show_settings(NULL, NULL); break;
    case 32: show_assets(NULL, NULL); break;
    case 33: show_poll(r ? r->id : 0); break;
    case 34: poll_vote_n(r ? r->id : 0, rand() % 9); break;
    case 35: show_user_info(NULL, NULL); break;
    case 36: files_reload(NULL, NULL); break;
    case 37: files_open(NULL, NULL); break;
    case 38: news_select(NULL, NULL); break;
    case 39: files_info(NULL, NULL); break;
    case 40: if (BD.win) { board_mouse(NULL, 0, rand() % 700, rand() % 500); board_mouse(NULL, 1, rand() % 700, rand() % 500); board_mouse(NULL, 2, 5, 5); } break;
    case 41: if (A.rmwin) { if (WMGetListNumberOfRows(A.rmlist)) WMSelectListItem(A.rmlist, rand() % WMGetListNumberOfRows(A.rmlist)); manage_do(NULL, (void *)(long)(rand() % 3)); } break;
    case 42: WMSetTextFieldText(A.input, ":gr"); complete(A.input, r); break;
    case 43: next_waiting(); break;
    case 44: if (rand() % 12 == 0) disconnect("clientfuzz"); break;
    case 46: if (p) get_files(p); break;
    case 47: if (p) send_file(p, "/etc/hostname"); break;
    case 48: if (A.memwin && A.nmem) { WMSelectListItem(A.memlist, rand() % A.nmem); members_write(NULL, NULL); } break;
    case 49: show_invites(); break;
    case 50: if (IV.win && IV.n) { WMSelectListItem(IV.list, rand() % IV.n); invites_select(NULL, NULL); if (rand() & 1) invites_del(NULL, NULL); } break;
    case 51: if (IV.win) invites_new(NULL, NULL); break;
    case 52: show_soundboard(); break;
    case 53: if (SB.win) { soundboard_play(NULL, (void *)(long)(rand() % (SB_COLS * SB_ROWS))); soundboard_more(NULL, NULL); } break;
    case 54: show_details(); break;
    case 55: show_sync(); if (!SY.n) {
            SY.c = calloc(1, sizeof(Copy));
            snprintf(SY.c->host, sizeof SY.c->host, "127.0.0.1"); SY.c->port = 10700;
            snprintf(SY.c->local, sizeof SY.c->local, "%s/copy", getenv("HOME")); SY.n = 1;
        } sync_start(); break;
    case 56: show_notify(); break;
    case 57: notify_set(r ? r->id : 0, rand() % 3); break;
    case 58: if (BD.win) guess_tick(); if (g && g->kind == GAME_GO) game_b1(NULL, g); break;
    case 59: invites_close(NULL, NULL); soundboard_close(NULL, NULL); details_close(NULL, NULL); sync_close(NULL, NULL); notify_close(NULL, NULL); if (rand() % 4 == 0) sync_stop(); break;
    case 45: rooms_close(NULL, NULL); accounts_close(NULL, NULL); members_close(NULL, NULL); bans_close(NULL, NULL); log_close(NULL, NULL); manage_close(NULL, NULL); board_close(NULL, NULL); break;
    }
}

int main(int argc, char **argv)
{
    char *none[] = { argv[0], (char *)"-D", NULL };
    srand(argc > 1 ? (unsigned)atoi(argv[1]) : 1);
    WMInitializeApplication("Kodiak", &(int){ 1 }, none);
    WMAddPersistentTimerHandler(12, drive, NULL);
    return kodiak_main(2, none);
}
