/* comp_ptr.c -- a larger mouse pointer, drawn by dv-compositor itself (docs/accounts.md "Simple desktop").  The kernel's
 * pointer (kcursor.c) has one size, 24 px.  An account whose desktop.conf asks for a bigger one (pointer=PCT, or the
 * Simple desktop's 200 %) gets this one instead: the kernel's is hidden (FBIO_CURSOR -1) and the same six shapes, made
 * the same way at the larger size, are drawn over every composed rectangle they touch (wm.c's compose_from).  A move
 * damages the old and the new place.  The sign-in screen and the lock keep the kernel's pointer; at 100 % nothing
 * here runs.  A screenshot (comp_shot.c) holds it out of the frame it is taken from.
 * Markers: "comp: pointer PCT% (account N)", "comp: pointer the kernel's". */
#include "ui.h"
#include "ui_priv.h"
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "comp.h"
#include "lock.h"
#include "../login/accounts.h"
#include "../login/simple.h"

#define PMAX 72                          /* 300 % of 24 */
static uint32_t spr[6][PMAX * PMAX];
static int hx[6], hy[6], N, pct_now = 100;
static int on, px_, py_, shape = -1;     /* drawn: where, which (-1 none) */
static int held;                         /* comp_ptr_hold: not drawn for now */
static uint32_t (*dst)[PMAX * PMAX] = spr;   /* where make() puts the shapes: ours, or the capture's (comp_ptr_shape) */
static int *dhx = hx, *dhy = hy;
static uint64_t conf_t;
int comp_ptr_force;                      /* multimon: a desktop over several outputs: ours at every size (comp_sys.c) */

/* ------------------------------------------------------------------ the shapes (kcursor.c's, at N pixels) */
static int inside(const int *p, int n, int x, int y)    /* 1/16 px of the 24 px grid */
{
    int in = 0;
    for (int i = 0, j = n - 1; i < n; j = i++) {
        int xi = p[2 * i], yi = p[2 * i + 1], xj = p[2 * j], yj = p[2 * j + 1];
        if ((yi > y) != (yj > y) && x < (int)((int64_t)(xj - xi) * (y - yi) / (yj - yi)) + xi) in = !in;
    }
    return in;
}

static void poly(uint8_t *m, const int *pts, int n, int ox, int oy)     /* pts in half pixels of the 24 px grid */
{
    int p[32];
    for (int i = 0; i < 2 * n; i++) p[i] = pts[i] * 8 + (i & 1 ? oy : ox) * 16;
    for (int y = 0; y < N; y++)
        for (int x = 0; x < N; x++) {
            int c = 0;
            for (int sy = 0; sy < 4; sy++)
                for (int sx = 0; sx < 4; sx++) c += inside(p, n, (8 * x + 2 * sx + 1) * 48 / N, (8 * y + 2 * sy + 1) * 48 / N);
            int v = m[y * N + x] + c * 255 / 16;
            m[y * N + x] = (uint8_t)(v > 255 ? 255 : v);
        }
}

static void rect(uint8_t *m, int x0, int y0, int w, int h)              /* in pixels of the 24 px grid */
{
    for (int y = 0; y < N; y++)
        for (int x = 0; x < N; x++) {
            int gx = (2 * x + 1) * 24, gy = (2 * y + 1) * 24;               /* the centre, in 1/(2N) of a grid pixel */
            if (gx >= 2 * N * x0 && gx < 2 * N * (x0 + w) && gy >= 2 * N * y0 && gy < 2 * N * (y0 + h)) m[y * N + x] = 255;
        }
}

static void finish(int k, const uint8_t *m, int gx, int gy)
{
    int rd = (N + 12) / 24;                                              /* the dark edge grows with the size */
    for (int y = 0; y < N; y++)
        for (int x = 0; x < N; x++) {
            int o = 0;
            for (int dy = -rd; dy <= rd; dy++)
                for (int dx = -rd; dx <= rd; dx++) {
                    int xx = x + dx, yy = y + dy;
                    if (xx < 0 || yy < 0 || xx >= N || yy >= N || dx * dx + dy * dy > rd * rd + rd) continue;
                    int v = m[yy * N + xx];
                    if (dx * dx + dy * dy > rd * rd) v = v * 3 / 4;
                    if (v > o) o = v;
                }
            int in = m[y * N + x], a = o > in ? o : in;
            if (!a) { dst[k][y * PMAX + x] = 0; continue; }
            uint32_t c = gfx_mix(0x1A0E2A, 0xFFFFFF, in * 256 / a);
            dst[k][y * PMAX + x] = (uint32_t)a << 24 | c;
        }
    dhx[k] = gx * N / 24;
    dhy[k] = gy * N / 24;
}

static void make(int pct)
{
    static uint8_t m[PMAX * PMAX];
    N = 24 * pct / 100;
    if (N > PMAX) N = PMAX;
    static const int arrow[] = { 0, 0, 0, 32, 8, 25, 14, 38, 19, 36, 13, 23, 23, 23 };
    memset(m, 0, sizeof m); poly(m, arrow, 7, 1, 1); finish(0, m, 1, 1);
    memset(m, 0, sizeof m);                                              /* I-beam */
    rect(m, 10, 3, 2, 16); rect(m, 7, 2, 3, 1); rect(m, 12, 2, 3, 1); rect(m, 7, 19, 3, 1); rect(m, 12, 19, 3, 1);
    finish(1, m, 11, 11);
    memset(m, 0, sizeof m); rect(m, 11, 2, 2, 20); rect(m, 2, 11, 20, 2); finish(2, m, 12, 12);   /* cross */
    static const int al[] = { 4, 24, 14, 14, 14, 34 }, ar[] = { 44, 24, 34, 14, 34, 34 };
    memset(m, 0, sizeof m); rect(m, 6, 11, 12, 2); poly(m, al, 3, 0, 0); poly(m, ar, 3, 0, 0); finish(3, m, 12, 12);
    static const int au[] = { 24, 4, 14, 14, 34, 14 }, ad[] = { 24, 44, 14, 34, 34, 34 };
    memset(m, 0, sizeof m); rect(m, 11, 6, 2, 12); poly(m, au, 3, 0, 0); poly(m, ad, 3, 0, 0); finish(4, m, 12, 12);
    static const int hu[] = { 14, 8, 34, 8, 24, 24 }, hd[] = { 24, 24, 34, 40, 14, 40 };
    memset(m, 0, sizeof m); rect(m, 6, 2, 12, 2); rect(m, 6, 20, 12, 2); poly(m, hu, 3, 0, 0); poly(m, hd, 3, 0, 0);
    finish(5, m, 12, 12);                                                /* busy */
}

/* ------------------------------------------------------------------ which size */
static int account_no(void)
{
    struct acct me, all[ACCT_MAX];
    if (acct_current(&me)) return 1;
    int n = acct_load(all, ACCT_MAX), i = acct_find_uid(all, n, me.uid);
    return i >= 0 ? i + 1 : 1;
}

static void where(struct ui_rect *r)
{
    r->x = px_ - hx[shape < 0 ? 0 : shape];
    r->y = py_ - hy[shape < 0 ? 0 : shape];
    r->w = r->h = N;
}

static void damage_now(void)
{
    if (!on || shape < 0) return;
    struct ui_rect r;
    where(&r);
    wm_lock_damage(r.x, r.y, r.w, r.h);
}

/* the account's size, looked at every 2 s: 1 when the compositor draws the pointer */
int comp_ptr_wanted(void)
{
    uint64_t now = clock_ms();
    if (now - conf_t < 2000 && conf_t) return pct_now > 100 || comp_ptr_force;
    conf_t = now;
    struct sd_conf c;
    sd_load_current(&c, 0, 0);
    int p = sd_pointer_pct(&c);
    if (p != pct_now || (comp_ptr_force && !N)) {
        damage_now();
        pct_now = p;
        if (p > 100) { make(p); klog(KLOG_INFO, "comp: pointer %d%% (account %d)", p, account_no()); }
        else if (comp_ptr_force) { make(100); klog(KLOG_INFO, "comp: pointer ours (several outputs)"); }
        else klog(KLOG_INFO, "comp: pointer the kernel's");
        damage_now();
    }
    return pct_now > 100 || comp_ptr_force;
}

/* where it is and which shape (-1 hidden): the old place and the new one are composed again */
void comp_ptr_set(int x, int y, int s)
{
    if (s > 5) s = 0;
    if (on && x == px_ && y == py_ && s == shape) return;
    damage_now();
    on = 1;
    px_ = x; py_ = y; shape = s;
    damage_now();
}

/* back to the kernel's (the lock, a smaller size): its last place once more without it */
void comp_ptr_off(void)
{
    if (!on) return;
    damage_now();
    on = 0;
    shape = -1;
}

/* screenshots (comp_shot.c): 1, out of the frames from now on (its place composed again without it); 0, back */
void comp_ptr_hold(int h)
{
    if (!h == !held) return;
    held = h;
    damage_now();
}

/* wm.c's compose_from: over everything composed in r */
void comp_ptr_paint(uint32_t *bb, int stride, const struct ui_rect *r)
{
    if (!on || shape < 0 || held || (lock_is_on && !comp_ptr_force)) return;
    struct ui_rect p, c;
    where(&p);
    if (!ui_rect_isect(&c, &p, r)) return;
    const uint32_t *s = spr[shape];
    for (int y = c.y; y < c.y + c.h; y++) {
        uint32_t *d = bb + (size_t)y * (size_t)stride;
        const uint32_t *row = s + (size_t)(y - p.y) * PMAX;
        for (int x = c.x; x < c.x + c.w; x++) {
            uint32_t v = row[x - p.x];
            int a = (int)(v >> 24);
            if (a) d[x] = gfx_mix(d[x], v, a + (a >> 7));
        }
    }
}

/* a rectangle the graphics engine copied plainly; the part under the pointer, if any, in *t */
int comp_ptr_hits(const struct ui_rect *r, struct ui_rect *t)
{
    if (!on || shape < 0 || held || (lock_is_on && !comp_ptr_force)) return 0;
    struct ui_rect p;
    where(&p);
    return ui_rect_isect(t, &p, r);
}

/* 1 while this file draws the pointer into the frames (it is in the picture) */
int comp_ptr_drawn(void) { return on && shape >= 0 && !held && (!lock_is_on || comp_ptr_force); }

/* shape k as the screen shows it now (the account's size where this file draws it, else the kernel's 24 px),
 * size x size ARGB rows of size * 4 bytes into out (PMAX squared at most); its size, or 0 */
static uint32_t cap_spr[6][PMAX * PMAX];
static int cap_hx[6], cap_hy[6], cap_n, cap_pct;
int comp_ptr_shape(int k, uint32_t *out, int *hot_x, int *hot_y)
{
    if (k < 0 || k > 5) return 0;
    int pct = comp_ptr_drawn() || (pct_now > 100 && !lock_is_on) ? pct_now : 100;
    if (comp_ptr_force && pct < 100) pct = 100;
    if (pct != cap_pct) {
        int n0 = N;
        dst = cap_spr; dhx = cap_hx; dhy = cap_hy;
        make(pct);
        cap_n = N;
        dst = spr; dhx = hx; dhy = hy;
        N = n0;
        cap_pct = pct;
    }
    for (int y = 0; y < cap_n; y++) memcpy(out + (size_t)y * (size_t)cap_n, cap_spr[k] + (size_t)y * PMAX, (size_t)cap_n * 4);
    *hot_x = cap_hx[k];
    *hot_y = cap_hy[k];
    return cap_n;
}
