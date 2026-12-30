/* The rules of the games, checked against known answers. */
#include "../client/games.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static int fails;
#define CHECK(c, what) do { if (c) printf("ok    %s\n", what); else { printf("FAIL  %s\n", what); fails++; } } while (0)
static int sq(const char *s) { return (8 - (s[1] - '0')) * 8 + s[0] - 'a'; }
static int go(Chess *c, const char *m) { int ok = 1; for (char b[8]; sscanf(m, "%7s", b) == 1; m += strlen(b), m += *m == ' ') ok &= chess_play(c, sq(b), sq(b + 2), b[4]); return ok; }
static void fen(Chess *c, const char *f)
{
    memset(c, 0, sizeof *c); int i = 0;
    for (; *f != ' '; f++) if (isdigit((unsigned char)*f)) i += *f - '0'; else if (*f != '/') c->sq[i++] = *f;
    c->black = *++f == 'b'; f += 2;
    for (; *f != ' '; f++) c->castle |= *f == 'K' ? 1 : *f == 'Q' ? 2 : *f == 'k' ? 4 : *f == 'q' ? 8 : 0;
    c->ep = f[1] == '-' ? -1 : sq(f + 1);
}
int main(void)
{
    Chess c; Checkers k; const char *why; Move l[256]; char b[101];
    /* the published move counts for these positions */
    chess_new(&c); CHECK(chess_perft(&c, 4) == 197281, "chess: every game of four moves from the start (197281)");
    fen(&c, "r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R w KQkq -"); CHECK(chess_perft(&c, 3) == 97862, "chess: castling, pins, taking in passing (97862)");
    fen(&c, "8/2p5/3p4/KP5r/1R3p1k/8/4P1P1/8 w - -"); CHECK(chess_perft(&c, 5) == 674624, "chess: an endgame (674624)");
    fen(&c, "r3k2r/Pppp1ppp/1b3nbN/nP6/BBP1P3/q4N2/Pp1P2PP/R2Q1RK1 w kq -"); CHECK(chess_perft(&c, 4) == 422333, "chess: promotions (422333)");
    fen(&c, "rnbq1k1r/pp1Pbppp/2p5/8/2B5/8/PPP1NnPP/RNBQK2R w KQ -"); CHECK(chess_perft(&c, 3) == 62379, "chess: a tricky one (62379)");
    chess_new(&c); CHECK(go(&c, "f2f3 e7e5 g2g4 d8h4") && chess_state(&c, &why) == G_WON && !strcmp(why, "checkmate"), "chess: fool's mate");
    chess_new(&c); CHECK(!go(&c, "e2e5") && go(&c, "g1f3 g8f6 f3g1 f6g8 g1f3 g8f6 f3g1") && chess_state(&c, &why) == G_ON && go(&c, "f6g8") && chess_state(&c, &why) == G_DRAWN, "chess: the same position three times");
    fen(&c, "7k/5Q2/6K1/8/8/8/8/8 b - -"); CHECK(chess_state(&c, &why) == G_DRAWN && !strcmp(why, "stalemate"), "chess: stalemate");
    fen(&c, "7k/8/6K1/8/8/8/8/6N1 b - -"); CHECK(chess_state(&c, &why) == G_DRAWN, "chess: king and knight cannot win");

    checkers_new(&k); CHECK(checkers_moves(&k, l) == 7, "checkers: seven first moves");
    memset(&k, 0, sizeof k); k.chain = -1; k.black = 1; k.sq[1] = 'b'; k.sq[10] = 'r'; k.sq[28] = 'r'; k.sq[62] = 'r'; k.sq[5] = 'b';
    CHECK(checkers_moves(&k, l) == 1 && l[0].to == 19, "checkers: taking is compulsory");
    CHECK(!checkers_play(&k, 5, 12) && checkers_play(&k, 1, 19) && k.black && k.chain == 19 && checkers_play(&k, 19, 37) && !k.black && !k.sq[28], "checkers: and goes on with the same piece");
    memset(&k, 0, sizeof k); k.chain = -1; k.sq[10] = 'r'; k.sq[56] = 'b';
    CHECK(checkers_play(&k, 10, 1) && k.sq[1] == 'R' && checkers_state(&k, &why) == G_WON, "checkers: crowning, and a side with no moves loses");

    int good = 1; for (int i = 0; i < 2000; i++) { fleet_random(b); good &= fleet_valid(b); }
    CHECK(good, "battleship: random fleets are proper fleets");
    { char c2[101]; int same = 0; for (int i = 0; i < 50; i++) { fleet_random(b); fleet_random(c2); same += !strcmp(b, c2); } CHECK(!same, "battleship: and no two are alike"); }
    fleet_random(b); for (int i = 0; i < 100; i++) if (b[i] == 'e') { b[i] = '.'; break; }
    CHECK(!fleet_valid(b) && !fleet_valid("short"), "battleship: a fleet with a hole is not");
    memset(b, '.', 100); b[100] = 0; memcpy(b + 6, "aaaa", 4); b[10] = 'a'; memcpy(b + 20, "bbbb", 4); memcpy(b + 30, "ccc", 3); memcpy(b + 40, "ddd", 3); memcpy(b + 50, "ee", 2);
    CHECK(!fleet_valid(b), "battleship: nor one with a ship around the corner");
    { uint8_t s[100] = { 0 }; s[50] = 1; int one = fleet_sunk(b, s, 50); s[51] = 1; CHECK(!one && fleet_sunk(b, s, 51), "battleship: a ship sinks with its last square"); }
    {
        Go g;
        double b, w;
        go_new(&g, 9);
        CHECK(go_play(&g, 0) && !go_play(&g, 0) && go_play(&g, 1) && go_play(&g, 40) && go_play(&g, 9) && !g.at[0], "Go: a stone with no free point is taken");
        CHECK(!go_play(&g, 0), "Go: nobody may put a stone where it cannot live");
        /* a ko: Black .X.  White takes, Black may not take straight back */
        go_new(&g, 9);
        int ko[] = { 1, 2, 9, 12, 19, 20, 11, 10 };     /* b1 w2 b9 w12 b19 w20 b11, then white 10 takes 11 */
        int ok = 1;
        for (int i = 0; i < 8; i++) ok &= go_play(&g, ko[i]);
        CHECK(ok && !g.at[11] && g.at[10] == 'w', "Go: a ko is taken");
        CHECK(!go_play(&g, 11), "Go: and not taken straight back");
        CHECK(go_play(&g, 80) && go_play(&g, 70) && go_play(&g, 11) && !g.at[10], "Go: but after a move elsewhere it is");
        go_new(&g, 9);
        for (int i = 0; i < 9; i++) { go_play(&g, 27 + i); go_play(&g, 36 + i); }
        CHECK(!go_pass(&g) && go_pass(&g) && !go_play(&g, 0), "Go: two passes end it");
        go_score(&g, &b, &w);
        CHECK(b == 36 && w == 51.5, "Go: the count");
        go_new(&g, 13);
        unsigned r = 7;
        int played = 0;
        for (int i = 0; i < 20000; i++) { r = r * 1103515245u + 12345; played += go_play(&g, (int)(r >> 8) % 169); }
        CHECK(played > 150, "Go: a long random game keeps to the rules");
    }
    {
        Four f;
        int l[4], cols[] = { 0, 1, 0, 1, 0, 1 };
        four_new(&f);
        int ok = 1;
        for (int i = 0; i < 6; i++) ok &= four_play(&f, cols[i]);
        CHECK(ok && four_state(&f, l) == G_ON && four_play(&f, 0) && four_state(&f, l) == G_WON && l[0] == 14 && l[3] == 35, "Connect Four: four in a column");
        CHECK(!four_play(&f, 3), "Connect Four: nothing after that");
        four_new(&f);
        int diag[] = { 0, 1, 1, 2, 2, 3, 2, 3, 3, 6, 3 };
        for (int i = 0; i < 11; i++) four_play(&f, diag[i]);
        CHECK(four_state(&f, l) == G_WON, "Connect Four: four on a slant");
        four_new(&f);
        for (int i = 0; i < 6; i++) four_play(&f, 5);
        CHECK(!four_play(&f, 5) && !four_play(&f, 7) && !four_play(&f, -1), "Connect Four: a full column takes no more");
    }
    printf("\n%s\n", fails ? "FAILED" : "ALL PASSED"); return fails != 0;
}
