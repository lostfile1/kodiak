/* Kodiak client: rules of chess, checkers and Battleship (see games.h). */
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include "games.h"

/* ------------------------------------------------------------ chess */

static const int KNIGHT[8][2] = { { 1, 2 }, { 2, 1 }, { -1, 2 }, { -2, 1 }, { 1, -2 }, { 2, -1 }, { -1, -2 }, { -2, -1 } };
static const int KING[8][2] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 }, { 1, 1 }, { 1, -1 }, { -1, 1 }, { -1, -1 } };

static int is_black(char p) { return p >= 'a'; }

static int at(const Chess *c, int x, int y) { return x < 0 || y < 0 || x > 7 || y > 7 ? -1 : (unsigned char)c->sq[y * 8 + x]; }

/* Is this square attacked by that side? */
static int attacked(const Chess *c, int s, int by_black)
{
    int x = s % 8, y = s / 8;
    int dy = by_black ? -1 : 1;              /* black pawns move down, so they attack from above */
    char pawn = by_black ? 'p' : 'P';
    if (at(c, x - 1, y + dy) == pawn || at(c, x + 1, y + dy) == pawn)
        return 1;
    for (int i = 0; i < 8; i++) {
        if (at(c, x + KNIGHT[i][0], y + KNIGHT[i][1]) == (by_black ? 'n' : 'N') || at(c, x + KING[i][0], y + KING[i][1]) == (by_black ? 'k' : 'K'))
            return 1;
        for (int k = 1; k < 8; k++) {
            int p = at(c, x + KING[i][0] * k, y + KING[i][1] * k);
            if (p < 0)
                break;
            if (!p)
                continue;
            char want = i < 4 ? 'r' : 'b';
            if (is_black((char)p) == by_black && (tolower(p) == want || tolower(p) == 'q'))
                return 1;
            break;
        }
    }
    return 0;
}

static int king_of(const Chess *c, int black)
{
    for (int i = 0; i < 64; i++)
        if (c->sq[i] == (black ? 'k' : 'K'))
            return i;
    return -1;
}

int chess_check(const Chess *c)
{
    int k = king_of(c, c->black);
    return k >= 0 && attacked(c, k, !c->black);
}

/* Make a move that is known to follow the pieces' ways of moving. */
static void force(Chess *c, Move m)
{
    char p = c->sq[m.from], took = c->sq[m.to];
    int dx = m.to % 8 - m.from % 8;
    c->quiet++;
    if (took || tolower(p) == 'p')
        c->quiet = 0;
    if (tolower(p) == 'p' && dx && !took)                    /* taking in passing */
        c->sq[m.from / 8 * 8 + m.to % 8] = 0;
    c->ep = tolower(p) == 'p' && abs(m.to - m.from) == 16 ? (m.from + m.to) / 2 : -1;
    c->sq[m.to] = m.promo ? (char)(c->black ? m.promo : toupper(m.promo)) : p;
    c->sq[m.from] = 0;
    if (tolower(p) == 'k' && abs(dx) == 2) {                 /* the rook's part of castling */
        int row = m.from / 8 * 8;
        int rf = dx > 0 ? row + 7 : row, rt = dx > 0 ? row + 5 : row + 3;
        c->sq[rt] = c->sq[rf];
        c->sq[rf] = 0;
    }
    static const struct { int s, lost; } corner[] = { { 60, 3 }, { 63, 1 }, { 56, 2 }, { 4, 12 }, { 7, 4 }, { 0, 8 } };
    for (int i = 0; i < 6; i++)
        if (m.from == corner[i].s || m.to == corner[i].s)
            c->castle &= ~corner[i].lost;
    c->black = !c->black;
}

typedef struct { const Chess *c; Move *out; int n; } List;

static void add(List *l, int from, int to, char promo)
{
    Move m = { (uint8_t)from, (uint8_t)to, promo };
    Chess t = *l->c;
    force(&t, m);
    if (!attacked(&t, king_of(&t, l->c->black), !l->c->black))
        l->out[l->n++] = m;
}

int chess_moves(const Chess *c, Move out[256])
{
    List l = { c, out, 0 };
    for (int s = 0; s < 64; s++) {
        char p = c->sq[s];
        if (!p || is_black(p) != c->black)
            continue;
        int x = s % 8, y = s / 8;
        switch (tolower(p)) {
        case 'p': {
            int dy = c->black ? 1 : -1, last = c->black ? 7 : 0, home = c->black ? 1 : 6;
            for (int dx = -1; dx <= 1; dx++) {
                int q = at(c, x + dx, y + dy), to = (y + dy) * 8 + x + dx;
                if (q < 0 || (dx ? !(q ? is_black((char)q) != c->black : to == c->ep) : q != 0))
                    continue;
                if (y + dy == last)
                    for (const char *t = "qrbn"; *t; t++)
                        add(&l, s, to, *t);
                else
                    add(&l, s, to, 0);
                if (!dx && y == home && !at(c, x, y + 2 * dy))
                    add(&l, s, s + 16 * dy, 0);
            }
            break;
        }
        case 'n':
            for (int i = 0; i < 8; i++) {
                int q = at(c, x + KNIGHT[i][0], y + KNIGHT[i][1]);
                if (q >= 0 && (!q || is_black((char)q) != c->black))
                    add(&l, s, (y + KNIGHT[i][1]) * 8 + x + KNIGHT[i][0], 0);
            }
            break;
        default:
            for (int i = tolower(p) == 'b' ? 4 : 0; i < (tolower(p) == 'r' ? 4 : 8); i++)
                for (int k = 1; k < 8; k++) {
                    int q = at(c, x + KING[i][0] * k, y + KING[i][1] * k);
                    if (q < 0 || (q && is_black((char)q) == c->black))
                        break;
                    add(&l, s, (y + KING[i][1] * k) * 8 + x + KING[i][0] * k, 0);
                    if (q || tolower(p) == 'k')
                        break;
                }
            if (tolower(p) == 'k' && !attacked(c, s, !c->black)) {
                int kside = c->castle & (c->black ? 4 : 1), qside = c->castle & (c->black ? 8 : 2);
                if (kside && !c->sq[s + 1] && !c->sq[s + 2] && !attacked(c, s + 1, !c->black))
                    add(&l, s, s + 2, 0);
                if (qside && !c->sq[s - 1] && !c->sq[s - 2] && !c->sq[s - 3] && !attacked(c, s - 1, !c->black))
                    add(&l, s, s - 2, 0);
            }
        }
    }
    return l.n;
}

static uint64_t position(const Chess *c)
{
    uint64_t h = 1469598103934665603ull;
    for (int i = 0; i < 64; i++)
        h = (h ^ (unsigned char)c->sq[i]) * 1099511628211ull;
    h = (h ^ (uint64_t)(c->black | c->castle << 1)) * 1099511628211ull;
    return (h ^ (uint64_t)(c->ep + 1)) * 1099511628211ull;
}

void chess_new(Chess *c)
{
    static const char rows[] = "rnbqkbnrpppppppp................................PPPPPPPPRNBQKBNR";
    memset(c, 0, sizeof *c);
    for (int i = 0; i < 64; i++)
        c->sq[i] = rows[i] == '.' ? 0 : rows[i];
    c->castle = 15;
    c->ep = -1;
    c->seen[c->nseen++] = position(c);
}

int chess_play(Chess *c, int from, int to, char promo)
{
    Move l[256];
    int n = chess_moves(c, l);
    for (int i = 0; i < n; i++)
        if (l[i].from == from && l[i].to == to && l[i].promo == promo) {
            force(c, l[i]);
            if (!c->quiet)
                c->nseen = 0;                    /* nothing from before can come back */
            if (c->nseen < 512)
                c->seen[c->nseen++] = position(c);
            return 1;
        }
    return 0;
}

int chess_state(const Chess *c, const char **why)
{
    Move l[256];
    int minor = 0, big = 0, same = 0;
    *why = "";
    if (!chess_moves(c, l)) {
        *why = chess_check(c) ? "checkmate" : "stalemate";
        return chess_check(c) ? G_WON : G_DRAWN;
    }
    for (int i = 0; i < 64; i++) {
        int p = tolower((unsigned char)c->sq[i]);
        minor += p == 'b' || p == 'n';
        big += p == 'q' || p == 'r' || p == 'p';
    }
    for (int i = 0; i < c->nseen; i++)
        same += c->seen[i] == c->seen[c->nseen - 1];
    *why = !big && minor < 2 ? "not enough pieces left to win" : c->quiet >= 100 ? "fifty moves without a capture" : same >= 3 ? "the same position three times" : "";
    return **why ? G_DRAWN : G_ON;
}

long chess_perft(const Chess *c, int depth)
{
    Move l[256];
    int n = chess_moves(c, l);
    long sum = 0;
    if (depth <= 1)
        return depth ? n : 1;
    for (int i = 0; i < n; i++) {
        Chess t = *c;
        force(&t, l[i]);
        sum += chess_perft(&t, depth - 1);
    }
    return sum;
}

/* ------------------------------------------------------------ checkers */

void checkers_new(Checkers *c)
{
    memset(c, 0, sizeof *c);
    for (int i = 0; i < 64; i++)
        if ((i % 8 + i / 8) & 1)
            c->sq[i] = i < 24 ? 'b' : i >= 40 ? 'r' : 0;
    c->black = 1;
    c->chain = -1;
}

/* Moves of one kind (steps or jumps) for the side to move. */
static int ck_list(const Checkers *c, int jump, Move *out)
{
    int n = 0;
    for (int s = 0; s < 64; s++) {
        char p = c->sq[s];
        if (!p || (tolower(p) == 'b') != c->black || (c->chain >= 0 && s != c->chain))
            continue;
        for (int i = 0; i < 4; i++) {
            int dx = i & 1 ? 1 : -1, dy = i & 2 ? 1 : -1;
            if (islower((unsigned char)p) && dy != (c->black ? 1 : -1))
                continue;                        /* only kings go backwards */
            int k = jump ? 2 : 1, x = s % 8 + dx * k, y = s / 8 + dy * k;
            if (x < 0 || y < 0 || x > 7 || y > 7 || c->sq[y * 8 + x])
                continue;
            if (jump) {
                char mid = c->sq[(s / 8 + dy) * 8 + s % 8 + dx];
                if (!mid || (tolower(mid) == 'b') == c->black)
                    continue;
            }
            out[n++] = (Move){ (uint8_t)s, (uint8_t)(y * 8 + x), 0 };
        }
    }
    return n;
}

int checkers_moves(const Checkers *c, Move out[128])
{
    int n = ck_list(c, 1, out);
    return n || c->chain >= 0 ? n : ck_list(c, 0, out);
}

int checkers_play(Checkers *c, int from, int to)
{
    Move l[128];
    int n = checkers_moves(c, l);
    for (int i = 0; i < n; i++) {
        if (l[i].from != from || l[i].to != to)
            continue;
        int jump = abs(to / 8 - from / 8) == 2, crowned = 0;
        char p = c->sq[from];
        c->quiet = jump || islower((unsigned char)p) ? 0 : c->quiet + 1;
        c->sq[from] = 0;
        if (jump)
            c->sq[(from + to) / 2] = 0;
        if (islower((unsigned char)p) && to / 8 == (c->black ? 7 : 0)) {
            p = (char)toupper((unsigned char)p);
            crowned = 1;
        }
        c->sq[to] = p;
        c->chain = -1;
        if (jump && !crowned) {
            c->chain = to;
            if (ck_list(c, 1, l))
                return 1;                        /* the same piece goes on taking */
            c->chain = -1;
        }
        c->black = !c->black;
        return 1;
    }
    return 0;
}

int checkers_state(const Checkers *c, const char **why)
{
    Move l[128];
    *why = "";
    if (!checkers_moves(c, l)) {
        *why = "no moves left";
        return G_WON;
    }
    if (c->quiet >= 80) {
        *why = "forty moves each without progress";
        return G_DRAWN;
    }
    return G_ON;
}

/* ------------------------------------------------------------ Battleship */

static const int SHIP[5] = { 5, 4, 3, 3, 2 };

/* From the system's random numbers: were it rand(), everyone who had not
 * seeded it would start with the same fleet. */
static int pick(int n)
{
    uint32_t r = 0;
    if (getrandom(&r, sizeof r, 0) != sizeof r)
        r = (uint32_t)rand();
    return (int)(r % (uint32_t)n);
}

void fleet_random(char b[101])
{
    memset(b, '.', 100);
    b[100] = 0;
    for (int s = 0; s < 5; s++)
        for (;;) {
            int down = pick(2), x = pick(down ? 10 : 11 - SHIP[s]), y = pick(down ? 11 - SHIP[s] : 10), free_ = 1;
            for (int i = 0; i < SHIP[s]; i++)
                free_ &= b[(y + (down ? i : 0)) * 10 + x + (down ? 0 : i)] == '.';
            if (!free_)
                continue;
            for (int i = 0; i < SHIP[s]; i++)
                b[(y + (down ? i : 0)) * 10 + x + (down ? 0 : i)] = (char)('a' + s);
            break;
        }
}

int fleet_valid(const char *b)
{
    int count[5] = { 0 }, first[5], last[5];
    if (strlen(b) != 100)
        return 0;
    for (int i = 0; i < 100; i++) {
        if (b[i] == '.')
            continue;
        int s = b[i] - 'a';
        if (s < 0 || s > 4)
            return 0;
        if (!count[s]++)
            first[s] = i;
        last[s] = i;
    }
    for (int s = 0; s < 5; s++) {
        if (count[s] != SHIP[s])
            return 0;
        int step = last[s] - first[s] == (SHIP[s] - 1) * 10 ? 10 : 1;
        if (last[s] - first[s] != (SHIP[s] - 1) * step || (step == 1 && first[s] / 10 != last[s] / 10))
            return 0;
        for (int i = 0; i < SHIP[s]; i++)
            if (b[first[s] + i * step] != 'a' + s)
                return 0;
    }
    return 1;
}

int fleet_sunk(const char *b, const uint8_t *shot, int hit)
{
    for (int i = 0; i < 100; i++)
        if (b[i] == b[hit] && !shot[i])
            return 0;
    return b[hit] != '.';
}

/* ------------------------------------------------------------ Go */

void go_new(Go *g, int size)
{
    memset(g, 0, sizeof *g);
    g->size = size < 5 ? 5 : size > 19 ? 19 : size;
    g->black = 1;
}

static int go_near(const Go *g, int p, int k)
{
    int n = g->size, x = p % n, y = p / n;
    if (k == 0) return x > 0 ? p - 1 : -1;
    if (k == 1) return x < n - 1 ? p + 1 : -1;
    if (k == 2) return y > 0 ? p - n : -1;
    return y < n - 1 ? p + n : -1;
}

/* The group at p: how many stones (listed in out), and whether it has a free point next to it. */
static int go_group(const Go *g, int p, int out[361], int *breathes)
{
    char in[361] = { 0 }, c = g->at[p];
    int n = 0;
    *breathes = 0;
    out[n++] = p;
    in[p] = 1;
    for (int i = 0; i < n; i++)
        for (int k = 0; k < 4; k++) {
            int q = go_near(g, out[i], k);
            if (q < 0)
                continue;
            if (!g->at[q])
                *breathes = 1;
            else if (g->at[q] == c && !in[q]) {
                in[q] = 1;
                out[n++] = q;
            }
        }
    return n;
}

static uint64_t go_hash(const Go *g)
{
    uint64_t h = 1469598103934665603ull;
    for (int i = 0; i < g->size * g->size; i++)
        h = (h ^ (uint8_t)g->at[i]) * 1099511628211ull;
    return h;
}

int go_play(Go *g, int at)
{
    int list[361], breathes;
    Go was;
    if (g->passes >= 2 || at < 0 || at >= g->size * g->size || g->at[at])
        return 0;
    was = *g;
    char me = g->black ? 'b' : 'w';
    if (!g->nseen)
        g->seen[g->nseen++] = go_hash(g);
    g->at[at] = me;
    for (int k = 0; k < 4; k++) {
        int q = go_near(g, at, k);
        if (q < 0 || !g->at[q] || g->at[q] == me)
            continue;
        int n = go_group(g, q, list, &breathes);
        for (int i = 0; !breathes && i < n; i++)
            g->at[list[i]] = 0;
    }
    go_group(g, at, list, &breathes);
    uint64_t h = go_hash(g);
    int ok = breathes;                          /* no suicide */
    for (int i = 0; i < g->nseen; i++)
        ok &= g->seen[i] != h;
    if (!ok) {
        *g = was;
        return 0;
    }
    if (g->nseen == 1024)
        memmove(g->seen, g->seen + 1, sizeof(uint64_t) * (size_t)--g->nseen);
    g->seen[g->nseen++] = h;
    g->black = !g->black;
    g->passes = 0;
    return 1;
}

int go_pass(Go *g)
{
    if (g->passes < 2)
        g->passes++;
    g->black = !g->black;
    return g->passes >= 2;
}

void go_score(const Go *g, double *black, double *white)
{
    char done[361] = { 0 };
    int n = g->size * g->size, b = 0, w = 0, list[361];
    for (int i = 0; i < n; i++) {
        if (g->at[i]) {
            b += g->at[i] == 'b';
            w += g->at[i] == 'w';
            continue;
        }
        if (done[i])
            continue;
        int c = 0, sees = 0;                    /* an empty area belongs to whoever alone borders on it */
        list[c++] = i;
        done[i] = 1;
        for (int j = 0; j < c; j++)
            for (int k = 0; k < 4; k++) {
                int q = go_near(g, list[j], k);
                if (q < 0)
                    continue;
                if (g->at[q])
                    sees |= g->at[q] == 'b' ? 1 : 2;
                else if (!done[q]) {
                    done[q] = 1;
                    list[c++] = q;
                }
            }
        b += sees == 1 ? c : 0;
        w += sees == 2 ? c : 0;
    }
    *black = b;
    *white = w + 6.5;
}

/* ------------------------------------------------------------ Connect Four */

void four_new(Four *f)
{
    memset(f, 0, sizeof *f);
    f->black = 1;
    f->last = -1;
}

int four_play(Four *f, int column)
{
    if (column < 0 || column > 6 || four_state(f, NULL) != G_ON)
        return 0;
    for (int y = 5; y >= 0; y--)
        if (!f->at[y * 7 + column]) {
            f->at[f->last = y * 7 + column] = f->black ? 'b' : 'w';
            f->black = !f->black;
            return 1;
        }
    return 0;
}

int four_state(const Four *f, int line[4])
{
    static const int dx[4] = { 1, 0, 1, 1 }, dy[4] = { 0, 1, 1, -1 };
    int full = 1;
    for (int i = 0; i < 42; i++) {
        full &= f->at[i] != 0;
        for (int k = 0; k < 4 && f->at[i]; k++) {
            int x = i % 7, y = i / 7, n = 1;
            while (n < 4 && x + dx[k] * n < 7 && y + dy[k] * n >= 0 && y + dy[k] * n < 6 && f->at[(y + dy[k] * n) * 7 + x + dx[k] * n] == f->at[i])
                n++;
            if (n == 4) {
                for (int j = 0; line && j < 4; j++)
                    line[j] = (y + dy[k] * j) * 7 + x + dx[k] * j;
                return G_WON;
            }
        }
    }
    return full ? G_DRAWN : G_ON;
}
