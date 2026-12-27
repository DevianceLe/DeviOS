/* solitaire.c -- dv-solitaire: Klondike patience on the toolkit (package app-solitaire, app id "solitaire").
 *
 * Made to be easy to see and to play: big cards with big plain suit symbols (original drawings, rasterised here at
 * the screen's real pixels so they stay sharp at every display size), red and black far apart, and one click per move.
 *   - a click on a card moves it where it can go: a single card home to its pile first (the four at the top right),
 *     else onto another column; a click on a card further up a column moves it with the cards on it;
 *   - a click on the pack turns over one card; a click on the empty pack puts the turned cards back;
 *   - a card can also be dragged and let go on a pile;
 *   - Undo goes back one step at a time, as far as the game goes; New game deals again;
 *   - when every card lies face up, "Put all cards home" finishes the game; then "You won!".
 * The game in progress is kept in HOME/.config/devios/solitaire.game after every move: a window closed by mistake
 * comes back with the same cards.
 * Markers: "solitaire: up", "solitaire: new game", "solitaire: go on", "solitaire: undo", "solitaire: won",
 * "solitaire: layout W H card CW CH pack X Y" (the table's size, a card's, the pack's place in the window); no names of anything are logged. */
#include "ui.h"
#include "ui_priv.h"
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "vfs.h"
#include "dvsys.h"

/* ------------------------------------------------------------ the cards
 * card 0..51: suit = c / 13 (0 spades, 1 hearts, 2 diamonds, 3 clubs), rank = c % 13 + 1 (1 ace .. 13 king) */
enum { S_SPADE, S_HEART, S_DIAMOND, S_CLUB };
enum { P_STOCK, P_WASTE, P_FOUND, P_TAB = 6, P_N = 13 };
struct pile { int n; uint8_t c[52], up[52]; };
struct game { uint32_t magic; int moves; struct pile p[P_N]; };
#define GAME_MAGIC 0x534F4C31u                  /* "SOL1" */

static int suit(int c) { return c / 13; }
static int rank(int c) { return c % 13 + 1; }
static int red(int c) { return suit(c) == S_HEART || suit(c) == S_DIAMOND; }
static const char *const rank_nm[14] = { "", "A", "2", "3", "4", "5", "6", "7", "8", "9", "10", "J", "Q", "K" };

static struct game G;
#define UNDO_MAX 400
static struct game hist[UNDO_MAX];
static int nhist;
static int won, finishing;

static ui_window *W;
static ui_widget *cv, *b_new, *b_undo, *b_home, *l_say;
static char save_path[160];

enum { C_NEW = 1, C_UNDO, C_HOME };
enum { T_FINISH = 1, T_SAY };
#define BAR 60                                   /* the row of buttons over the table */

/* ------------------------------------------------------------ the game */
static uint64_t rnd_s;
static uint32_t rnd(void)
{
    rnd_s ^= rnd_s << 13;
    rnd_s ^= rnd_s >> 7;
    rnd_s ^= rnd_s << 17;
    return (uint32_t)(rnd_s >> 11);
}

static int all_up_and_dealt(void)                 /* nothing hidden and nothing left to turn over */
{
    if (G.p[P_STOCK].n || G.p[P_WASTE].n) return 0;
    for (int t = 0; t < 7; t++)
        for (int i = 0; i < G.p[P_TAB + t].n; i++) if (!G.p[P_TAB + t].up[i]) return 0;
    return 1;
}

static int home_count(void)
{
    int n = 0;
    for (int f = 0; f < 4; f++) n += G.p[P_FOUND + f].n;
    return n;
}

static int game_ok(const struct game *g)          /* a kept game: every card exactly once */
{
    uint8_t seen[52];
    int n = 0;
    if (g->magic != GAME_MAGIC) return 0;
    memset(seen, 0, sizeof seen);
    for (int p = 0; p < P_N; p++) {
        if (g->p[p].n < 0 || g->p[p].n > 52) return 0;
        for (int i = 0; i < g->p[p].n; i++) {
            int c = g->p[p].c[i];
            if (c >= 52 || seen[c]) return 0;
            seen[c] = 1;
            n++;
        }
    }
    return n == 52;
}

static void keep(void)                            /* the game on the disk, for a window closed by mistake */
{
    if (save_path[0]) vfs_write_all(save_path, &G, sizeof G);
}

static void deal(void)
{
    uint8_t d[52];
    rnd_s ^= clock_us() * 0x9E3779B97F4A7C15ull + (uint64_t)clock_ms();
    if (!rnd_s) rnd_s = 0x2545F4914F6CDD1Dull;
    for (int i = 0; i < 52; i++) d[i] = (uint8_t)i;
    for (int i = 51; i > 0; i--) {
        int j = (int)(rnd() % (uint32_t)(i + 1));
        uint8_t t = d[i]; d[i] = d[j]; d[j] = t;
    }
    memset(&G, 0, sizeof G);
    G.magic = GAME_MAGIC;
    int k = 0;
    for (int t = 0; t < 7; t++)
        for (int i = 0; i <= t; i++) {
            struct pile *p = &G.p[P_TAB + t];
            p->c[p->n] = d[k++];
            p->up[p->n] = i == t;
            p->n++;
        }
    while (k < 52) { struct pile *s = &G.p[P_STOCK]; s->c[s->n] = d[k++]; s->up[s->n] = 0; s->n++; }
    nhist = 0;
    won = finishing = 0;
}

static void push(void)                            /* before every change: Undo comes back here */
{
    if (nhist == UNDO_MAX) { memmove(&hist[0], &hist[1], sizeof hist[0] * (UNDO_MAX - 1)); nhist--; }
    hist[nhist++] = G;
}

static void flip_tops(void)                       /* a column's new top card turns over by itself */
{
    for (int t = 0; t < 7; t++) {
        struct pile *p = &G.p[P_TAB + t];
        if (p->n && !p->up[p->n - 1]) p->up[p->n - 1] = 1;
    }
}

static int can_home(int c, int f)
{
    const struct pile *p = &G.p[P_FOUND + f];
    if (!p->n) return rank(c) == 1;
    int top = p->c[p->n - 1];
    return suit(top) == suit(c) && rank(c) == rank(top) + 1;
}

static int can_column(int c, int t)
{
    const struct pile *p = &G.p[P_TAB + t];
    if (!p->n) return rank(c) == 13;
    int top = p->c[p->n - 1];
    return p->up[p->n - 1] && red(top) != red(c) && rank(c) == rank(top) - 1;
}

static int home_for(int c)                        /* the home pile this card goes on, -1 none */
{
    for (int f = 0; f < 4; f++) if (G.p[P_FOUND + f].n && can_home(c, f)) return f;
    for (int f = 0; f < 4; f++) if (can_home(c, f)) return f;
    return -1;
}

/* the cards of pile `from` from index i up go onto pile `to` */
static void move_cards(int from, int i, int to)
{
    struct pile *a = &G.p[from], *b = &G.p[to];
    push();
    for (int k = i; k < a->n; k++) { b->c[b->n] = a->c[k]; b->up[b->n] = 1; b->n++; }
    a->n = i;
    G.moves++;
    flip_tops();
}

/* where the cards from index i of pile `from` can go: a pile, or -1 (home piles first for a single card) */
static int target_for(int from, int i, int home_first)
{
    const struct pile *a = &G.p[from];
    int c = a->c[i], single = i == a->n - 1;
    if (single && home_first && from != P_FOUND && from != P_FOUND + 1 && from != P_FOUND + 2 && from != P_FOUND + 3) {
        int f = home_for(c);
        if (f >= 0) return P_FOUND + f;
    }
    int empty = -1;
    for (int t = 0; t < 7; t++) {
        if (P_TAB + t == from || !can_column(c, t)) continue;
        if (G.p[P_TAB + t].n) return P_TAB + t;
        if (empty < 0) empty = P_TAB + t;
    }
    if (empty >= 0 && !(from >= P_TAB && i == 0)) return empty;      /* a king alone in its column stays */
    return -1;
}

static int movable(int pile, int i)               /* a card the player may pick up */
{
    if (pile < 0 || i < 0 || i >= G.p[pile].n || !G.p[pile].up[i]) return 0;
    if (pile == P_WASTE || (pile >= P_FOUND && pile < P_TAB)) return i == G.p[pile].n - 1;
    return pile >= P_TAB;
}

/* ------------------------------------------------------------ the table's layout (logical pixels of the canvas) */
static int tw, th;                                /* the canvas */
static int cw, ch, gap, x0, y1, y2, rad;          /* card size, gap, left edge, the top row, the columns */
static int off_dn[7], off_up[7], compact[7];      /* each column's steps: face down, face up; compact: its corners in a smaller face */
#define SD_MIN 5                                  /* the least step of a face-down card */
#define SU_FULL 28                                /* the least step that shows a corner's big figure whole */
#define SU_SMALL 20                               /* ... its smaller one */

static void layout(void)
{
    int m = KMAX(10, KMIN(24, tw / 60));
    gap = KMAX(10, KMIN(26, tw / 55));
    int cw_w = (tw - 2 * m - 6 * gap) / 7;
    int ch_w = cw_w * 7 / 5;
    int avail = th - 2 * m;
    int ch_h = (avail - gap) * 10 / 33;            /* the top row, a column's card and 1.3 cards of steps */
    ch = KMAX(60, KMIN(ch_w, ch_h));
    for (int t = 0; t < 7; t++) {                  /* a very long column: the cards get a little smaller rather than the corners go */
        const struct pile *p = &G.p[P_TAB + t];
        int dn = 0, up = 0;
        for (int i = 0; i + 1 < p->n; i++) { if (p->up[i]) up++; else dn++; }
        int fit = (avail - gap - dn * SD_MIN - up * SU_SMALL) / 2;
        if (fit < ch) ch = KMAX(60, fit);
    }
    cw = ch * 5 / 7;
    rad = KMAX(6, cw / 11);
    x0 = (tw - (7 * cw + 6 * gap)) / 2;
    y1 = m;
    y2 = y1 + ch + gap;
    int room = th - m - y2 - ch;                   /* below a column's first card */
    for (int t = 0; t < 7; t++) {
        const struct pile *p = &G.p[P_TAB + t];
        int dn = 0, up = 0;
        for (int i = 0; i + 1 < p->n; i++) { if (p->up[i]) up++; else dn++; }
        int sd = KMAX(8, ch / 9), su = KMAX(SU_FULL + 4, ch * 27 / 100), sm = 0;
        if (dn * sd + up * su > room) {            /* the face-down cards close up first, then the face-up ones */
            sd = SD_MIN;
            if (up) su = KMIN(su, (room - dn * sd) / up);
            if (su < SU_FULL) { sm = 1; su = KMAX(su, SU_SMALL); }
            if (up && dn * sd + up * su > room) su = KMAX(12, (room - dn * sd) / up);
            if (!up) sd = KMAX(3, KMIN(KMAX(8, ch / 9), dn ? room / dn : sd));
        }
        off_dn[t] = sd;
        off_up[t] = su;
        compact[t] = sm;
    }
}

static int pile_x(int p)
{
    if (p == P_STOCK) return x0;
    if (p == P_WASTE) return x0 + cw + gap;
    if (p < P_TAB) return x0 + (3 + p - P_FOUND) * (cw + gap);
    return x0 + (p - P_TAB) * (cw + gap);
}

static int card_y(int p, int i)                   /* the top of card i of pile p */
{
    if (p < P_TAB) return y1;
    int y = y2, t = p - P_TAB;
    for (int k = 0; k < i; k++) y += G.p[p].up[k] ? off_up[t] : off_dn[t];
    return y;
}

/* the card under (x, y): its pile and index (index -1: the pile's empty place), or pile -1 */
static int hit(int x, int y, int *pi)
{
    for (int p = 0; p < P_N; p++) {
        int px = pile_x(p);
        if (x < px || x >= px + cw) continue;
        const struct pile *s = &G.p[p];
        if (p < P_TAB) {
            if (y < y1 || y >= y1 + ch) continue;
            *pi = s->n - 1;
            return p;
        }
        for (int i = s->n - 1; i >= 0; i--) {
            int cy = card_y(p, i);
            if (y >= cy && y < cy + ch) { *pi = i; return p; }
        }
        if (!s->n && y >= y2 && y < y2 + ch) { *pi = -1; return p; }
    }
    return -1;
}

/* the pile a dragged card was let go on: the column's whole height counts */
static int drop_at(int x, int y)
{
    for (int p = P_FOUND; p < P_N; p++) {
        int px = pile_x(p);
        if (x < px - gap / 2 || x >= px + cw + gap / 2) continue;
        if (p < P_TAB) { if (y >= y1 - gap / 2 && y < y1 + ch + gap / 2) return p; continue; }
        if (y >= y2 - gap / 2) return p;
    }
    return -1;
}

/* ------------------------------------------------------------ drawing */
/* A suit symbol in a box of s logical pixels at (x, y), drawn at the screen's real pixels (3 x 3 samples a pixel)
 * from plain shapes in a 1024-unit square: circles and convex polygons. */
struct shape { int kind, n; int v[10]; };           /* kind 0 circle (cx, cy, r), 1 polygon (n points) */
static const struct shape heart[] = {
    { 0, 0, { 300, 330, 262 } }, { 0, 0, { 724, 330, 262 } },
    { 1, 3, { 60, 430, 964, 430, 512, 960 } },
};
static const struct shape diamond[] = { { 1, 4, { 512, 20, 880, 512, 512, 1004, 144, 512 } } };
static const struct shape spade[] = {
    { 0, 0, { 300, 600, 245 } }, { 0, 0, { 724, 600, 245 } },
    { 1, 3, { 72, 505, 952, 505, 512, 20 } },
    { 1, 4, { 462, 640, 562, 640, 690, 1000, 334, 1000 } },
};
static const struct shape club[] = {
    { 0, 0, { 512, 270, 225 } }, { 0, 0, { 265, 590, 225 } }, { 0, 0, { 759, 590, 225 } },
    { 0, 0, { 512, 540, 150 } },
    { 1, 4, { 462, 560, 562, 560, 700, 1000, 324, 1000 } },
};
static const struct shape arrowhead[] = { { 1, 3, { 560, 80, 1000, 80, 780, 400 } } };

static int in_shape(const struct shape *sh, int n, int u, int v)
{
    for (int k = 0; k < n; k++) {
        const struct shape *s = &sh[k];
        if (s->kind == 0) {
            int dx = u - s->v[0], dy = v - s->v[1];
            if (dx * dx + dy * dy <= s->v[2] * s->v[2]) return 1;
            continue;
        }
        int pos = 0, neg = 0;                        /* inside a convex polygon: on one side of every edge, either way round */
        for (int i = 0; i < s->n; i++) {
            int ax = s->v[2 * i], ay = s->v[2 * i + 1], bx = s->v[2 * ((i + 1) % s->n)], by = s->v[2 * ((i + 1) % s->n) + 1];
            int64_t cr = (int64_t)(bx - ax) * (v - ay) - (int64_t)(by - ay) * (u - ax);
            pos |= cr > 0;
            neg |= cr < 0;
        }
        if (!(pos && neg)) return 1;
    }
    return 0;
}

static void shape_draw(ui_gc *g, const struct shape *sh, int n, int x, int y, int s, ui_color c)
{
    int stride, ox, oy;
    struct ui_rect clip;
    uint32_t *px = ui_gc_pixels(g, &stride, &ox, &oy, &clip);
    int X = ox + gfx_px(x), Y = oy + gfx_px(y), S = gfx_px(x + s) - gfx_px(x);
    if (S < 2) return;
    int a0 = (int)(c >> 24);
    a0 += a0 >> 7;
    int jy0 = KMAX(Y, clip.y), jy1 = KMIN(Y + S, clip.y + clip.h), ix0 = KMAX(X, clip.x), ix1 = KMIN(X + S, clip.x + clip.w);
    for (int py = jy0; py < jy1; py++) {
        uint32_t *row = px + (size_t)py * (size_t)stride;
        for (int qx = ix0; qx < ix1; qx++) {
            int cnt = 0;
            for (int sy = 0; sy < 3; sy++) {
                int v = (int)((int64_t)(6 * (py - Y) + 2 * sy + 1) * 1024 / (6 * S));
                for (int sx = 0; sx < 3; sx++) {
                    int u = (int)((int64_t)(6 * (qx - X) + 2 * sx + 1) * 1024 / (6 * S));
                    cnt += in_shape(sh, n, u, v);
                }
            }
            if (!cnt) continue;
            int a = a0 * cnt / 9;
            uint32_t o = gfx_mix(row[qx], c, a);
            row[qx] = g->argb ? (0xFF000000u | o) : o;
        }
    }
}

static void suit_draw(ui_gc *g, int st, int x, int y, int s, ui_color c)
{
    if (st == S_HEART) shape_draw(g, heart, 3, x, y, s, c);
    else if (st == S_DIAMOND) shape_draw(g, diamond, 1, x, y, s, c);
    else if (st == S_SPADE) shape_draw(g, spade, 4, x, y, s, c);
    else shape_draw(g, club, 5, x, y, s, c);
}

#define INK_RED   0xC8102E
#define INK_BLACK 0x101014
static ui_color ink(int c) { return UI_HEX(red(c) ? INK_RED : INK_BLACK); }

static ui_color table_col(void)                   /* a dark table in the accent's hue, whatever the theme */
{
    return gfx_lerp(UI_HEX(0x101018), UI_HEX(ui_color_of(UI_C_ACCENT) & 0xFFFFFF), 70) | 0xFF000000u;
}

static void card_face(ui_gc *g, int c, int x, int y, int hot, int small)
{
    ui_fill_round(g, x, y, cw, ch, rad, UI_HEX(0xFFFFFF));
    ui_frame_round(g, x, y, cw, ch, rad, 1, UI_HEX(0x55555F));
    if (hot) ui_frame_round(g, x - 2, y - 2, cw + 4, ch + 4, rad + 2, 3, UI_HEX(ui_color_of(UI_C_ACCENT) & 0xFFFFFF));
    const struct font *fr = ui_font(small ? UI_FONT_BOLD : UI_FONT_HEADING), *ft = ui_font(UI_FONT_TITLE);
    ui_color k = ink(c);
    int r = rank(c), lh = fr->line_h;
    int tx = x + KMAX(6, cw / 14), ty = y + (small ? 1 : 3);
    int ex = ui_text(g, fr, tx, ty, rank_nm[r], -1, k);
    ui_text(g, fr, tx + 1, ty, rank_nm[r], -1, k);                   /* a little heavier: easier to read */
    int ss = lh * 4 / 5;
    suit_draw(g, suit(c), ex + 5, ty + (lh - ss) / 2 + 1, ss, k);
    int top = ty + lh + 2, bh = y + ch - top - KMAX(6, ch / 14);
    if (r >= 11) {                                /* J, Q, K: the big letter over a suit */
        int lw = ui_text_width(ft, rank_nm[r], -1);
        int s2 = KMIN(cw * 2 / 5, bh - ft->line_h);
        int by = top + (bh - ft->line_h - s2) / 2;
        ui_frame_round(g, x + 6, top - 1, cw - 12, y + ch - top - 6, KMAX(4, rad - 3), 1, gfx_alpha(k, 90));
        ui_text(g, ft, x + (cw - lw) / 2, by, rank_nm[r], -1, k);
        ui_text(g, ft, x + (cw - lw) / 2 + 1, by, rank_nm[r], -1, k);
        if (s2 > 8) suit_draw(g, suit(c), x + (cw - s2) / 2, by + ft->line_h, s2, k);
    } else {
        int s1 = KMIN(cw * (r == 1 ? 70 : 58) / 100, bh);
        suit_draw(g, suit(c), x + (cw - s1) / 2, top + (bh - s1) / 2, s1, k);
    }
}

static void card_back(ui_gc *g, int x, int y)
{
    ui_color a = UI_HEX(ui_color_of(UI_C_ACCENT) & 0xFFFFFF);
    ui_color dk = gfx_lerp(a, UI_HEX(0x000000), 70) | 0xFF000000u;
    ui_fill_round(g, x, y, cw, ch, rad, UI_HEX(0xF4F0F8));
    ui_fill_round(g, x + 4, y + 4, cw - 8, ch - 8, KMAX(3, rad - 3), dk);
    ui_frame_round(g, x + 9, y + 9, cw - 18, ch - 18, KMAX(3, rad - 5), 2, gfx_alpha(UI_HEX(0xFFFFFF), 150));
    int step = KMAX(10, cw / 6);
    for (int j = y + 18; j + 6 <= y + ch - 16; j += step)
        for (int i = x + 18 + ((j - y) / step % 2) * step / 2; i + 6 <= x + cw - 16; i += step)
            ui_fill_round(g, i, j, 6, 6, 3, gfx_alpha(UI_HEX(0xFFFFFF), 70));
    ui_frame_round(g, x, y, cw, ch, rad, 1, UI_HEX(0x55555F));
}

static void slot(ui_gc *g, int x, int y, const char *letter)
{
    ui_fill_round(g, x, y, cw, ch, rad, UI_ARGB(40, 255, 255, 255));
    ui_frame_round(g, x, y, cw, ch, rad, 2, UI_ARGB(110, 255, 255, 255));
    if (letter) {
        const struct font *ft = ui_font(UI_FONT_TITLE);
        int lw = ui_text_width(ft, letter, -1);
        ui_text(g, ft, x + (cw - lw) / 2, y + (ch - ft->line_h) / 2, letter, -1, UI_ARGB(120, 255, 255, 255));
    }
}

static void again_mark(ui_gc *g, int x, int y)    /* the empty pack: turn the cards over again */
{
    int s = cw * 3 / 5, cx = x + cw / 2, cy = y + ch / 2;
    gfx_ring(g, cx * 2, cy * 2, s, KMAX(4, s / 6), UI_ARGB(170, 255, 255, 255));
    shape_draw(g, arrowhead, 1, cx - s / 2 + s / 10, cy - s / 2 - s / 6, s / 2, UI_ARGB(170, 255, 255, 255));
}

/* what the pointer is over and what is held */
static int hov_p = -1, hov_i = -1;
static int prs_p = -1, prs_i = -1, prs_x, prs_y, dragging, drag_x, drag_y;

static void draw_pile(ui_gc *g, int p)
{
    const struct pile *s = &G.p[p];
    int x = pile_x(p);
    int lim = s->n;
    if (dragging && p == prs_p) lim = prs_i;      /* what is held is drawn at the pointer */
    if (p == P_STOCK) {
        if (!s->n) { slot(g, x, y1, 0); if (G.p[P_WASTE].n) again_mark(g, x, y1); return; }
        if (s->n > 2) card_back(g, x + 4, y1 + 4);
        if (s->n > 1) card_back(g, x + 2, y1 + 2);
        card_back(g, x, y1);
        return;
    }
    if (p == P_WASTE) {
        if (lim <= 0) { slot(g, x, y1, 0); return; }
        card_face(g, s->c[lim - 1], x, y1, hov_p == p && hov_i == lim - 1, 0);
        return;
    }
    if (p < P_TAB) {
        if (lim <= 0) { slot(g, x, y1, "A"); return; }
        card_face(g, s->c[lim - 1], x, y1, 0, 0);
        return;
    }
    if (lim <= 0) { slot(g, x, y2, s->n ? 0 : "K"); if (!s->n) return; }
    for (int i = 0; i < lim; i++) {
        int y = card_y(p, i);
        if (s->up[i]) card_face(g, s->c[i], x, y, hov_p == p && hov_i >= 0 && i >= hov_i && i == lim - 1, compact[p - P_TAB] && i < lim - 1);
        else card_back(g, x, y);
    }
    if (hov_p == p && hov_i >= 0 && hov_i < lim - 1 && !dragging) {      /* a run under the pointer: marked as one */
        int yt = card_y(p, hov_i), yb = card_y(p, lim - 1) + ch;
        ui_frame_round(g, x - 2, yt - 2, cw + 4, yb - yt + 4, rad + 2, 3, UI_HEX(ui_color_of(UI_C_ACCENT) & 0xFFFFFF));
    }
}

static struct ui_rect again_r;                    /* "Play again" on the "You won!" panel */
static int again_hot;
static void win_panel(ui_gc *g)
{
    const struct font *ft = ui_font(UI_FONT_TITLE), *fb = ui_font(UI_FONT_HEADING), *f = ui_font(UI_FONT_BODY);
    int bh = fb->line_h + 22, pw = KMIN(tw - 40, 560), ph = ft->line_h + f->line_h + bh + 70;
    int px = (tw - pw) / 2, py = (th - ph) / 2;
    ui_color acc = UI_HEX(ui_color_of(UI_C_ACCENT) & 0xFFFFFF);
    ui_fill_round(g, px, py, pw, ph, 18, ui_color_of(UI_C_WINDOW));
    ui_frame_round(g, px, py, pw, ph, 18, 3, acc);
    const char *t1 = "You won!", *t2 = "Every card is home.  Well done!", *t3 = "Play again";
    ui_text(g, ft, px + (pw - ui_text_width(ft, t1, -1)) / 2, py + 18, t1, -1, ui_color_of(UI_C_TEXT));
    ui_text(g, f, px + (pw - ui_text_width(f, t2, -1)) / 2, py + 24 + ft->line_h, t2, -1, ui_color_of(UI_C_TEXT));
    int bw = ui_text_width(fb, t3, -1) + 64;
    again_r = (struct ui_rect){ px + (pw - bw) / 2, py + ph - bh - 20, bw, bh };
    ui_fill_round(g, again_r.x, again_r.y, bw, bh, 12, again_hot ? gfx_lerp(acc, UI_HEX(0xFFFFFF), 40) | 0xFF000000u : acc);
    ui_text(g, fb, again_r.x + 32, again_r.y + 11, t3, -1, ui_color_of(UI_C_ACCENT_TEXT));
}

static void place(void);
static void redraw(void) { if (cv) ui_canvas_invalidate(cv, 0, 0, -1, -1); }

static void say(const char *t)
{
    ui_widget_set_text(l_say, t);
    if (W) ui_timer_start(W, T_SAY, 5000, 0);
}
#define HELP "Click a card to move it.  Click the pack to turn over a card."

static void update_bar(void)
{
    ui_widget_enable(b_undo, nhist > 0 && !finishing);
    int fin = all_up_and_dealt() && !won;
    ui_widget_show(b_home, fin);
    ui_widget_enable(b_home, fin && !finishing);
}

static void changed(void)
{
    if (!won && home_count() == 52) {
        won = 1;
        finishing = 0;
        if (W) ui_timer_stop(W, T_FINISH);
        klog(KLOG_INFO, "solitaire: won");
        say("You won!  Press New game to play again.");
    }
    keep();
    layout();
    update_bar();
    redraw();
}

static void new_game(void)
{
    if (W) ui_timer_stop(W, T_FINISH);
    deal();
    klog(KLOG_INFO, "solitaire: new game");
    say(HELP);
    changed();
}

static void undo(void)
{
    if (!nhist || finishing) return;
    G = hist[--nhist];
    won = home_count() == 52;
    klog(KLOG_INFO, "solitaire: undo");
    changed();
}

static void stock_click(void)
{
    struct pile *s = &G.p[P_STOCK], *w = &G.p[P_WASTE];
    if (s->n) {
        push();
        w->c[w->n] = s->c[--s->n];
        w->up[w->n++] = 1;
    } else if (w->n) {
        push();
        while (w->n) { s->c[s->n] = w->c[--w->n]; s->up[s->n++] = 0; }
        say("The cards are back in the pack.");
    } else return;
    changed();
}

static void card_click(int p, int i)
{
    if (p == P_STOCK) { stock_click(); return; }
    if (p >= P_TAB && i >= 0 && !G.p[p].up[i]) {     /* cannot happen with flip_tops, but a face-down top turns over */
        if (i == G.p[p].n - 1) { push(); G.p[p].up[i] = 1; changed(); }
        return;
    }
    if (!movable(p, i)) return;
    int to = target_for(p, i, 1);
    if (to < 0) { say("That card cannot move just now."); return; }
    move_cards(p, i, to);
    changed();
}

static void finish_step(void)                     /* "Put all cards home": one card a tick */
{
    int best = -1, bf = -1, br = 99;
    for (int t = 0; t < 7; t++) {
        const struct pile *p = &G.p[P_TAB + t];
        if (!p->n) continue;
        int c = p->c[p->n - 1], f = home_for(c);
        if (f >= 0 && rank(c) < br) { br = rank(c); best = P_TAB + t; bf = f; }
    }
    if (best < 0) { finishing = 0; ui_timer_stop(W, T_FINISH); changed(); return; }
    move_cards(best, G.p[best].n - 1, P_FOUND + bf);
    changed();
}

/* ------------------------------------------------------------ events */
static int on_canvas(const struct ui_event *ev)
{
    switch (ev->type) {
    case UI_EV_PAINT: {
        ui_gc *g = ev->paint.gc;
        ui_fill(g, 0, 0, tw, th, table_col());
        for (int p = 0; p < P_N; p++) draw_pile(g, p);
        if (dragging && prs_p >= 0) {
            const struct pile *s = &G.p[prs_p];
            int t = prs_p >= P_TAB ? prs_p - P_TAB : 0;
            for (int i = prs_i, y = drag_y; i < s->n; i++) {
                card_face(g, s->c[i], drag_x, y, 0, prs_p >= P_TAB && compact[t] && i < s->n - 1);
                y += prs_p >= P_TAB ? off_up[t] : 0;
            }
        }
        if (won) win_panel(g);
        return 1; }
    case UI_EV_MOUSE_MOVE: {
        int x = ev->mouse.x, y = ev->mouse.y, i = -1, p;
        if (won) {
            int h = ui_rect_hit(&again_r, x, y);
            if (h != again_hot) { again_hot = h; redraw(); }
            ui_window_set_cursor(W, h ? UI_CURSOR_HAND : UI_CURSOR_ARROW);
            return 1;
        }
        if (prs_p >= 0 && (ev->mouse.buttons & 1)) {
            if (!dragging && (x - prs_x) * (x - prs_x) + (y - prs_y) * (y - prs_y) > 64 && prs_i >= 0 && movable(prs_p, prs_i)) dragging = 1;
            if (dragging) {
                drag_x = pile_x(prs_p) + x - prs_x;
                drag_y = card_y(prs_p, prs_i) + y - prs_y;
                redraw();
            }
            return 1;
        }
        p = hit(x, y, &i);
        if (p >= 0 && !(p == P_STOCK || movable(p, i))) p = -1;
        if (p < 0) i = -1;
        if (p != hov_p || i != hov_i) { hov_p = p; hov_i = i; redraw(); }
        ui_window_set_cursor(W, p >= 0 ? UI_CURSOR_HAND : UI_CURSOR_ARROW);
        return 1; }
    case UI_EV_MOUSE_LEAVE:
        if (hov_p >= 0) { hov_p = hov_i = -1; redraw(); }
        return 1;
    case UI_EV_MOUSE_DOWN: {
        if (ev->mouse.button != 1) return 1;
        if (won) { if (ui_rect_hit(&again_r, ev->mouse.x, ev->mouse.y)) { new_game(); place(); } return 1; }
        if (finishing) return 1;
        int i = -1, p = hit(ev->mouse.x, ev->mouse.y, &i);
        prs_p = p; prs_i = i; prs_x = ev->mouse.x; prs_y = ev->mouse.y; dragging = 0;
        return 1; }
    case UI_EV_MOUSE_UP: {
        if (ev->mouse.button != 1 || prs_p < 0) return 1;
        int p = prs_p, i = prs_i;
        prs_p = -1;
        if (dragging) {
            dragging = 0;
            int to = drop_at(ev->mouse.x, ev->mouse.y), ok = 0;
            if (to >= 0 && to != p) {
                const struct pile *s = &G.p[p];
                int c = s->c[i];
                if (to < P_TAB) ok = i == s->n - 1 && can_home(c, to - P_FOUND);
                else ok = can_column(c, to - P_TAB) && !(p >= P_TAB && i == 0 && !G.p[to].n);
            }
            if (ok) { move_cards(p, i, to); changed(); }
            else redraw();
            return 1;
        }
        int i2 = -1, p2 = hit(ev->mouse.x, ev->mouse.y, &i2);
        if (p2 == p && i2 == i) card_click(p, i);
        return 1; }
    }
    return 0;
}

static void place(void)
{
    int w, h;
    ui_window_size(W, &w, &h);
    ui_widget_move(b_new, 16, 10, 160, 42);
    ui_widget_move(b_undo, 188, 10, 120, 42);
    ui_widget_move(b_home, 320, 10, 250, 42);
    int lx = all_up_and_dealt() && !won ? 586 : 324;
    ui_widget_move(l_say, lx, 10, KMAX(40, w - lx - 16), 42);
    ui_widget_move(cv, 0, BAR, w, KMAX(40, h - BAR));
    tw = w;
    th = KMAX(40, h - BAR);
    layout();
    static int said_w, said_h;
    if (said_w != tw || said_h != th) {
        said_w = tw; said_h = th;
        klog(KLOG_INFO, "solitaire: layout %d %d card %d %d pack %d %d", tw, th, cw, ch, x0, BAR + y1);
    }
}

static int on_event(const struct ui_event *ev)
{
    switch (ev->type) {
    case UI_EV_RESIZE: place(); redraw(); return 1;
    case UI_EV_PAINT: {
        int w, h;
        ui_window_size(W, &w, &h);
        ui_fill(ev->paint.gc, 0, 0, w, BAR, ui_color_of(UI_C_WINDOW));
        return 1; }
    case UI_EV_THEME: redraw(); return 0;
    case UI_EV_COMMAND:
        if (ev->command.id == C_NEW) new_game();
        else if (ev->command.id == C_UNDO) undo();
        else if (ev->command.id == C_HOME && !finishing && all_up_and_dealt()) {
            finishing = 1;
            update_bar();
            ui_timer_start(W, T_FINISH, 90, 1);
        } else return 0;
        place();
        return 1;
    case UI_EV_TIMER:
        if (ev->timer.id == T_FINISH) { finish_step(); place(); }
        else if (ev->timer.id == T_SAY && !won) ui_widget_set_text(l_say, HELP);
        return 1;
    case UI_EV_KEY:
        if (!ev->key.down) return 0;
        if (ev->key.code == KEY_F2 || (ev->key.code == KEY_N && (ev->key.mods & MOD_CTRL))) { new_game(); place(); return 1; }
        if ((ev->key.code == KEY_Z && (ev->key.mods & MOD_CTRL)) || ev->key.code == KEY_BACKSPACE) { undo(); place(); return 1; }
        if (ev->key.code == KEY_SPACE) { if (!won && !finishing) stock_click(); return 1; }
        return 0;
    case UI_EV_DESTROY: W = 0; return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (ui_init(argc, argv, "solitaire")) return 1;
    const char *home = dv_getenv("HOME");
    if (home && home[0] == '/' && strcmp(home, "/")) {
        char dir[140];
        ksnprintf(dir, sizeof dir, "%s/.config/devios", home);
        if (!vfs_mkdir_p(dir, 0755)) ksnprintf(save_path, sizeof save_path, "%s/solitaire.game", dir);
    }
    void *d = 0;
    size_t n = 0;
    rnd_s = clock_us() ^ ((uint64_t)clock_ms() << 21) ^ 0x9E3779B97F4A7C15ull;
    if (save_path[0] && !vfs_read_all(save_path, &d, &n, sizeof G + 16) && d && n == sizeof G && game_ok((const struct game *)d)) {
        memcpy(&G, d, sizeof G);
        won = home_count() == 52;
        klog(KLOG_INFO, "solitaire: go on");
    } else deal();
    if (d) kmfree(d);
    if (won) deal();
    int sw = 0, sh = 0;
    ui_screen_size(&sw, &sh);
    int w = sw > 200 ? KMIN(1040, sw - 40) : 1040, h = sh > 200 ? KMIN(720, sh - 110) : 720;
    int icon = ui_app_icon_id("solitaire");
    struct ui_window_desc dd = { "Solitaire", UI_POS_CENTER, 0, w, h, 560, 400, UI_WIN_RESIZABLE,
                                 icon ? icon : UI_ICON_PROGRAM, 0, on_event, 0, 0 };
    W = ui_window_open(&dd);
    if (!W) return 1;
    b_new = ui_button(W, 16, 10, 160, 42, "New game", C_NEW);
    b_undo = ui_button(W, 188, 10, 120, 42, "Undo", C_UNDO);
    b_home = ui_button(W, 320, 10, 250, 42, "Put all cards home", C_HOME);
    ui_button_set_style(b_home, UI_BUTTON_DEFAULT);
    l_say = ui_label(W, 324, 10, 600, 42, HELP, UI_VALIGN_MIDDLE);
    cv = ui_canvas(W, 0, BAR, w, h - BAR, 0, on_canvas, 0);
    place();
    update_bar();
    klog(KLOG_INFO, "solitaire: up");
    return ui_run();
}
