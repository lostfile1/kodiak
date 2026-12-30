/* Kodiak client: the rules of the games people can play in a private
 * message. No drawing and no network here, so they can be tested alone. */
#ifndef GAMES_H
#define GAMES_H
#include <stdint.h>
#include <stddef.h>

enum { G_ON, G_WON, G_DRAWN };               /* how a position stands; G_WON: the side to move has lost */

/* ---- chess. Squares are 0..63, a8 first, h1 last. Pieces are the usual
 * letters, capitals for White, 0 for an empty square. */
typedef struct {
    char sq[64];
    int black;                               /* whose move it is */
    int castle;                              /* 1 K, 2 Q, 4 k, 8 q */
    int ep;                                  /* square a pawn just jumped over, or -1 */
    int quiet;                               /* moves since a capture or a pawn move */
    uint64_t seen[512]; int nseen;           /* positions so far, for repetition */
} Chess;
typedef struct { uint8_t from, to; char promo; } Move;   /* promo: q r b n, or 0 */

void chess_new(Chess *c);
int chess_moves(const Chess *c, Move out[256]);          /* every legal move */
int chess_play(Chess *c, int from, int to, char promo);  /* 1 if it was legal and has been made */
int chess_check(const Chess *c);                         /* the side to move is in check */
int chess_state(const Chess *c, const char **why);
long chess_perft(const Chess *c, int depth);

/* ---- checkers (American rules: men move and take forwards, taking is
 * compulsory, a man that reaches the far row stops there). Pieces: r R b B. */
typedef struct {
    char sq[64];
    int black;                               /* Black moves first and starts at the top */
    int chain;                               /* the piece that must go on taking, or -1 */
    int quiet;
} Checkers;
void checkers_new(Checkers *c);
int checkers_moves(const Checkers *c, Move out[128]);
int checkers_play(Checkers *c, int from, int to);        /* one step or one jump; the turn may go on */
int checkers_state(const Checkers *c, const char **why);

/* ---- Battleship: 10 by 10, ships of 5, 4, 3, 3 and 2. A board is 100
 * characters: '.' or the ship's letter a..e. */
void fleet_random(char board[101]);
int fleet_valid(const char *board);
int fleet_sunk(const char *board, const uint8_t *shot, int at);   /* the ship hit at `at` has no squares left */

/* ---- Go, on 9 by 9 or 13 by 13 (anything up to 19). Points count from the
 * top left. A move that would bring back an earlier position is not
 * allowed. Two passes end the game, and the board is counted as it stands:
 * stones and the points only one side can reach, 6.5 more for White. */
typedef struct {
    char at[361];                            /* 0, 'b' or 'w' */
    int size, black, passes;                 /* black: Black is to move, and begins */
    uint64_t seen[1024]; int nseen;
} Go;
void go_new(Go *g, int size);
int go_play(Go *g, int at);                  /* 1 if it was legal and has been made */
int go_pass(Go *g);                          /* 1 when that ended the game */
void go_score(const Go *g, double *black, double *white);

/* ---- Connect Four: seven columns, six rows, row 0 at the top. */
typedef struct { char at[42]; int black, last; } Four;   /* black: whose move, and Black begins; last: the newest disc */
void four_new(Four *f);
int four_play(Four *f, int column);          /* 1 if there was room */
int four_state(const Four *f, int line[4]);  /* G_WON: whoever moved last has four (their squares in line) */
#endif
