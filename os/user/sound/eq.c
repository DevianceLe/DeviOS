/* eq.c -- equalizer: the filters of dv-sound's equalizer, in integers.  eq.h says what is where; the
 * mixer calls eq_out_run on each piece it renders (dv_sound.c render()), ctl.c's eqctl.c decides what the filters are.
 * Nothing here calls the system. */
#include "eq.h"
#include "klib.h"

const uint32_t eq_freq_mhz[EQ_BANDS] = { 31250, 62500, 125000, 250000, 500000, 1000000, 2000000, 4000000, 8000000, 16000000 };
const char *const eq_band_label[EQ_BANDS] = { "31", "62", "125", "250", "500", "1k", "2k", "4k", "8k", "16k" };

int eq_setting_flat(const struct eq_setting *s)
{
    if (!s->on) return 1;
    if (s->preamp) return 0;
    for (int k = 0; k < EQ_BANDS; k++) if (s->gain[k]) return 0;
    return 1;
}

/* ================================================================ fixed point: Q30 in int64 */
#define ONE30    ((int64_t)1 << 30)
#define PI30     3373259426ll          /* pi */
#define TWOPI30  6746518852ll
#define LN10_30  2472381918ll          /* ln 10 */
#define INV2Q30  379625062ll           /* 1 / (2 Q), Q = sqrt(2): one octave */

static int64_t m30(int64_t a, int64_t b)
{
    __int128 p = (__int128)a * b + ((__int128)1 << 29);
    return (int64_t)(p >> 30);
}
/* a / b with |a| < 2^33 (8.0), b > 0, rounded */
static int64_t d30(int64_t a, int64_t b)
{
    int64_t n = a * ONE30;
    return (n >= 0 ? n + b / 2 : n - b / 2) / b;
}
/* e^x, |x| < 2 */
static int64_t exp30(int64_t x)
{
    int64_t sum = ONE30, term = ONE30;
    for (int k = 1; k < 40 && term; k++) {
        term = m30(term, x) / k;
        sum += term;
    }
    return sum;
}
/* sin and cos of w, 0 <= w <= pi */
static void sincos30(int64_t w, int64_t *sn, int64_t *cs)
{
    int flip = w > PI30 / 2;
    if (flip) w = PI30 - w;
    int64_t w2 = m30(w, w), s = w, c = ONE30, ts = w, tc = ONE30;
    for (int k = 1; k < 16; k++) {
        ts = -m30(ts, w2) / ((2 * k) * (2 * k + 1));
        tc = -m30(tc, w2) / ((2 * k - 1) * (2 * k));
        s += ts;
        c += tc;
    }
    *sn = s;
    *cs = flip ? -c : c;
}
static int32_t q28(int64_t v30) { return (int32_t)((v30 + 2) >> 2); }

int32_t eq_gain_q28(int tenths)
{
    if (!tenths) return EQ_ONE;
    return q28(exp30((int64_t)tenths * LN10_30 / 200));
}

/* RBJ's peakingEQ: A = 10^(dB/40), w0 = 2 pi f / rate, alpha = sin(w0) / (2 Q);
 * b = 1 + alpha A, -2 cos w0, 1 - alpha A;  a = 1 + alpha / A, -2 cos w0, 1 - alpha / A;  all over a0.
 * At 0 dB (A = 1) b = a exactly: y = x whatever the poles, so a band can start there and glide. */
static void geo_of(struct eq_geo *g, uint32_t f_mhz, uint32_t rate)
{
    memset(g, 0, sizeof *g);
    if (!rate || (uint64_t)f_mhz * 2 >= (uint64_t)rate * 1000) return;                 /* at or past half the rate */
    int64_t w0 = (TWOPI30 * (int64_t)f_mhz + (int64_t)rate * 500) / ((int64_t)rate * 1000);     /* < 2^57: no overflow */
    sincos30(w0, &g->sn, &g->cs);
    g->alpha = m30(g->sn, INV2Q30);
    g->ok = 1;
}
/* the band at tq (tenths of a dB << EQ_GQ) */
static void design_q(struct eq_coef *c, const struct eq_geo *g, int64_t tq)
{
    if (!g->ok) { *c = (struct eq_coef){ EQ_ONE, 0, 0, 0, 0 }; return; }
    int64_t A = tq ? exp30(tq * LN10_30 / ((int64_t)400 << EQ_GQ)) : ONE30;
    int64_t aA = m30(g->alpha, A), adA = d30(g->alpha, A), a0 = ONE30 + adA;
    c->b0 = q28(d30(ONE30 + aA, a0));
    c->b1 = q28(d30(-2 * g->cs, a0));
    c->b2 = q28(d30(ONE30 - aA, a0));
    c->a1 = c->b1;
    c->a2 = q28(d30(ONE30 - adA, a0));
}
static int32_t gain_q(int64_t tq) { return tq ? q28(exp30(tq * LN10_30 / ((int64_t)200 << EQ_GQ))) : EQ_ONE; }

void eq_band_design(struct eq_coef *c, uint32_t f_mhz, int tenths, uint32_t rate)
{
    struct eq_geo g;
    geo_of(&g, f_mhz, rate);
    design_q(c, &g, (int64_t)KCLAMP(tenths, EQ_DB_MIN, EQ_DB_MAX) << EQ_GQ);
}

/* ================================================================ one output's filters over time */
uint64_t eq_align(uint64_t t) { return (t + EQ_BLK - 1) & ~(uint64_t)(EQ_BLK - 1); }
static uint64_t blk_start(uint64_t t) { return t & ~(uint64_t)(EQ_BLK - 1); }
size_t eq_pre_bytes(uint32_t ringf) { return (size_t)ringf * EQ_CH * sizeof(int32_t); }
static uint32_t nsnap_of(uint32_t ringf) { return ringf / EQ_BLK + 2; }
size_t eq_snap_bytes(uint32_t ringf) { return (size_t)nsnap_of(ringf) * sizeof(struct eq_snap); }

static void fresh(struct eq_state *s)
{
    memset(s, 0, sizeof *s);
    s->lim = EQ_LIM_ONE;
    s->idle = 1;
    s->blk = ~0ull;
}

void eq_out_forget(struct eq_out *o)
{
    o->epoch++;
    o->end = o->tail = 0;
    fresh(&o->cur);
}

void eq_out_init(struct eq_out *o, int32_t *pre, void *snap, uint32_t ringf, uint32_t rate)
{
    uint32_t epoch = o->epoch;
    memset(o, 0, sizeof *o);
    o->epoch = epoch;
    o->pre = pre;
    o->snap = snap;
    o->ringf = ringf;
    o->nsnap = nsnap_of(ringf);
    o->rate = rate;
    for (int k = 0; k < EQ_BANDS; k++) {
        geo_of(&o->geo[k], eq_freq_mhz[k], rate);
        design_q(&o->zero[k], &o->geo[k], 0);
    }
    if (pre) memset(pre, 0, eq_pre_bytes(ringf));
    if (snap) memset(snap, 0, eq_snap_bytes(ringf));
    eq_out_forget(o);
}

static void gains_of(const struct eq_out *o, const struct eq_setting *s, struct eq_gains *g)
{
    memset(g, 0, sizeof *g);
    if (!s->on) return;
    g->pre = KCLAMP(s->preamp, EQ_DB_MIN, EQ_DB_MAX) << EQ_GQ;
    for (int k = 0; k < EQ_BANDS; k++) if (o->geo[k].ok) g->g[k] = KCLAMP(s->gain[k], EQ_DB_MIN, EQ_DB_MAX) << EQ_GQ;
}
static int gains_flat(const struct eq_gains *g)
{
    if (g->pre) return 0;
    for (int k = 0; k < EQ_BANDS; k++) if (g->g[k]) return 0;
    return 1;
}
static void hold_of(const struct eq_out *o, const struct eq_gains *g, struct eq_set *h)
{
    h->pre = gain_q(g->pre);
    for (int k = 0; k < EQ_BANDS; k++) {
        if (g->g[k]) design_q(&h->c[k], &o->geo[k], g->g[k]);
        else h->c[k] = o->zero[k];
    }
}
/* a gain on its way, i EQ_SUB steps into the change (i <= EQ_RAMP / EQ_SUB) */
static int32_t g_sub(int32_t from, int32_t to, uint32_t i)
{
    return from + (int32_t)(((int64_t)(to - from) * ((int64_t)i << EQ_SUB_SH)) >> EQ_RAMP_SH);
}

/* the change that holds at frame x (-1: none yet, y = x) */
static int seg_at(const struct eq_out *o, uint64_t x)
{
    int j = o->nseg - 1;
    while (j >= 0 && o->seg[j].t > x) j--;
    return j;
}
/* the gains at frame x (the first frame of a EQ_SUB step) */
static void gains_at(const struct eq_out *o, uint64_t x, struct eq_gains *d)
{
    int j = seg_at(o, x);
    if (j < 0) { memset(d, 0, sizeof *d); return; }
    const struct eq_seg *g = &o->seg[j];
    if (x - g->t >= EQ_RAMP) { *d = g->to; return; }
    uint32_t i = (uint32_t)((x - g->t) >> EQ_SUB_SH);
    d->pre = g_sub(g->from.pre, g->to.pre, i);
    for (int k = 0; k < EQ_BANDS; k++) d->g[k] = g_sub(g->from.g[k], g->to.g[k], i);
}

/* a block's plan */
#define PRE_BIT (1u << EQ_BANDS)
struct plan {
    const struct eq_seg *g;            /* the change that holds (0: none, y = x) */
    uint64_t t0;                       /* gliding: the change's first frame */
    uint32_t need;                     /* bit k: band k is not at 0 dB in this block; PRE_BIT: the preamp is not */
    uint32_t glide;                    /* the same bits: moving in this block */
};
static void plan_of(const struct eq_out *o, uint64_t bs, struct plan *p)
{
    int j = seg_at(o, bs);
    p->g = 0;
    p->t0 = 0;
    p->need = p->glide = 0;
    if (j < 0) return;
    const struct eq_seg *g = p->g = &o->seg[j];
    int moving = bs - g->t < EQ_RAMP;
    if (moving) p->t0 = g->t;
    for (int k = 0; k < EQ_BANDS; k++) {
        if (g->to.g[k] || (moving && g->from.g[k])) p->need |= 1u << k;
        if (moving && g->to.g[k] != g->from.g[k]) p->glide |= 1u << k;
    }
    if (g->to.pre || (moving && g->from.pre)) p->need |= PRE_BIT;
    if (moving && g->to.pre != g->from.pre) p->glide |= PRE_BIT;
}

static int32_t iabs(int32_t v) { return v < 0 ? -v : v; }
static int settled(const struct eq_state *s, int k)
{
    for (int c = 0; c < EQ_CH; c++)
        if (iabs(s->y1[c][k] - s->x1[c][k]) > EQ_SETTLE || iabs(s->y2[c][k] - s->x2[c][k]) > EQ_SETTLE) return 0;
    return 1;
}

/* set the state up for block blk: which bands are computed (a band that wakes takes its input's past as its own), idle */
static void enter(struct eq_state *s, const struct plan *p, uint64_t blk)
{
    s->blk = blk;
    uint32_t want = p->need & (PRE_BIT - 1);
    if (!s->idle)
        for (int k = 0; k < EQ_BANDS; k++)
            if ((s->awake & (1u << k)) && !(want & (1u << k)) && !settled(s, k)) want |= 1u << k;
    if (!want && !(p->need & PRE_BIT) && s->lim == EQ_LIM_ONE) { s->idle = 1; s->awake = 0; return; }
    int prev = -1;
    for (int k = 0; k < EQ_BANDS; k++) {
        if (!(want & (1u << k))) continue;
        if (s->idle || !(s->awake & (1u << k)))
            for (int c = 0; c < EQ_CH; c++) {
                s->x1[c][k] = s->y1[c][k] = prev >= 0 ? s->y1[c][prev] : s->in1[c];
                s->x2[c][k] = s->y2[c][k] = prev >= 0 ? s->y2[c][prev] : s->in2[c];
                s->e[c][k] = 0;
            }
        prev = k;
    }
    s->awake = (uint16_t)want;
    s->idle = 0;
}

static int32_t clip(int64_t v) { return v > EQ_CLIP ? EQ_CLIP : v < -EQ_CLIP ? -EQ_CLIP : (int32_t)v; }
static int32_t lerp(int32_t a, int32_t b, uint32_t r) { return a + (int32_t)(((int64_t)(b - a) * r) >> EQ_SUB_SH); }

/* a gliding band's coefficients at each of the n frames from x0 (all in one block of a change) */
static void glide_coefs(const struct eq_out *o, const struct plan *p, int k, uint64_t x0, uint32_t n, struct eq_coef *cg)
{
    const struct eq_seg *g = p->g;
    struct eq_coef ca, cb;
    uint32_t si = ~0u;
    for (uint32_t j = 0; j < n; j++) {
        uint32_t f = (uint32_t)(x0 + j - p->t0), i = f >> EQ_SUB_SH, r = f & (EQ_SUB - 1);
        if (i != si) {
            if (si != ~0u && i == si + 1) ca = cb;                  /* the step after the last one: its start is cb */
            else design_q(&ca, &o->geo[k], g_sub(g->from.g[k], g->to.g[k], i));
            design_q(&cb, &o->geo[k], g_sub(g->from.g[k], g->to.g[k], i + 1));
            si = i;
        }
        cg[j] = (struct eq_coef){ lerp(ca.b0, cb.b0, r), lerp(ca.b1, cb.b1, r), lerp(ca.b2, cb.b2, r),
                                  lerp(ca.a1, cb.a1, r), lerp(ca.a2, cb.a2, r) };
    }
}
/* the preamp's gain at each of the n frames from x0 */
static void glide_pre(const struct plan *p, uint64_t x0, uint32_t n, int32_t *pg)
{
    const struct eq_seg *g = p->g;
    int32_t pa = 0, pb = 0;
    uint32_t si = ~0u;
    for (uint32_t j = 0; j < n; j++) {
        uint32_t f = (uint32_t)(x0 + j - p->t0), i = f >> EQ_SUB_SH, r = f & (EQ_SUB - 1);
        if (i != si) {
            pa = si != ~0u && i == si + 1 ? pb : gain_q(g_sub(g->from.pre, g->to.pre, i));
            pb = gain_q(g_sub(g->from.pre, g->to.pre, i + 1));
            si = i;
        }
        pg[j] = lerp(pa, pb, r);
    }
}

/* one biquad over n samples of one channel, in place; its state in and out.  cg: a coefficient for each frame, else c */
static void biquad(int32_t *buf, uint32_t n, const struct eq_coef *c, const struct eq_coef *cg,
                   int32_t *sx1, int32_t *sx2, int32_t *sy1, int32_t *sy2, int32_t *se)
{
    int64_t x1 = *sx1, x2 = *sx2, y1 = *sy1, y2 = *sy2, e = *se;
    int64_t b0 = c->b0, b1 = c->b1, b2 = c->b2, a1 = c->a1, a2 = c->a2;
    for (uint32_t j = 0; j < n; j++) {
        if (cg) { b0 = cg[j].b0; b1 = cg[j].b1; b2 = cg[j].b2; a1 = cg[j].a1; a2 = cg[j].a2; }
        int64_t v = buf[j];
        int64_t t = b0 * v + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2 + e;
        int64_t r = t >> EQ_Q;                                  /* floor; what is cut goes into the next frame */
        e = t - r * EQ_ONE;
        if (r > EQ_CLIP || r < -EQ_CLIP) { r = clip(r); e = 0; }
        x2 = x1;
        x1 = v;
        y2 = y1;
        y1 = r;
        buf[j] = (int32_t)r;
    }
    *sx1 = (int32_t)x1; *sx2 = (int32_t)x2; *sy1 = (int32_t)y1; *sy2 = (int32_t)y2; *se = (int32_t)e;
}

/* frames [x0, x1) of one block (s set up for it).  in: EQ_CH samples a frame (0: from the premix ring, a replay); out: where
 * the result goes (0: only the state moves); keep: the premix ring gets what came in.  1: computed, 0: bypass */
static int frames(struct eq_out *o, struct eq_state *s, const struct plan *p, uint64_t x0, uint64_t x1,
                  const int32_t *in, int32_t *out, int keep)
{
    uint32_t n = (uint32_t)(x1 - x0), slot = (uint32_t)(x0 % o->ringf);
    int32_t buf[EQ_CH][EQ_BLK];
    for (uint32_t j = 0; j < n; j++) {                          /* in: kept, and into buf (clipped) */
        int32_t *pr = o->pre + (size_t)slot * EQ_CH;
        const int32_t *xi = in ? in + (size_t)j * EQ_CH : pr;
        for (int c = 0; c < EQ_CH; c++) {
            if (keep) pr[c] = xi[c];
            buf[c][j] = clip(xi[c]);
        }
        if (++slot == o->ringf) slot = 0;
    }
    if (s->idle) {                     /* untouched; only the last two frames are kept */
        for (int c = 0; c < EQ_CH; c++) {
            s->in2[c] = n >= 2 ? buf[c][n - 2] : s->in1[c];
            s->in1[c] = buf[c][n - 1];
        }
        return 0;
    }
    static struct eq_coef cg[EQ_BLK];
    static int32_t pg[EQ_BLK];
    if (p->need & PRE_BIT) {                                    /* the preamp */
        int32_t pf = p->g ? p->g->hold.pre : EQ_ONE;
        if (p->glide & PRE_BIT) glide_pre(p, x0, n, pg);
        for (int c = 0; c < EQ_CH; c++)
            for (uint32_t j = 0; j < n; j++)
                buf[c][j] = clip(((int64_t)buf[c][j] * (p->glide & PRE_BIT ? pg[j] : pf) + (1 << (EQ_Q - 1))) >> EQ_Q);
    }
    for (int c = 0; c < EQ_CH; c++) {
        s->in2[c] = n >= 2 ? buf[c][n - 2] : s->in1[c];
        s->in1[c] = buf[c][n - 1];
    }
    for (int k = 0; k < EQ_BANDS; k++) {                        /* the bands, one after the other over the whole piece */
        if (!(s->awake & (1u << k))) continue;
        const struct eq_coef *cf = p->g ? &p->g->hold.c[k] : &o->zero[k];
        int gl = (p->glide & (1u << k)) != 0;
        if (gl) glide_coefs(o, p, k, x0, n, cg);
        for (int c = 0; c < EQ_CH; c++)
            biquad(buf[c], n, cf, gl ? cg : 0, &s->x1[c][k], &s->x2[c][k], &s->y1[c][k], &s->y2[c][k], &s->e[c][k]);
    }
    /* the limiter: never above -1 dBFS; down at once, back up with a time constant of 8192 frames (1024 once the setting
     * is flat again: it lets go).  It comes down only while the setting boosts or cuts */
    int engage = p->need != 0;
    int32_t g = s->lim;
    for (uint32_t j = 0; j < n; j++) {
        int32_t y[EQ_CH];
        for (int c = 0; c < EQ_CH; c++) y[c] = buf[c][j];
        if (g < EQ_LIM_ONE) {
            g += ((EQ_LIM_ONE - g) >> (engage ? 13 : 10)) + 1;
            if (EQ_LIM_ONE - g < (1 << 14)) g = EQ_LIM_ONE;            /* within 2^-16: at rest */
        }
        if (engage) {
            int64_t pk = 0;
            for (int c = 0; c < EQ_CH; c++) { int64_t m = y[c] < 0 ? -(int64_t)y[c] : y[c]; if (m > pk) pk = m; }
            if (pk > EQ_LIMIT && ((pk * g) >> 30) > EQ_LIMIT) g = (int32_t)(((int64_t)EQ_LIMIT << 30) / pk);
        }
        if (g < EQ_LIM_ONE) for (int c = 0; c < EQ_CH; c++) y[c] = (int32_t)(((int64_t)y[c] * g) >> 30);
        if (out) for (int c = 0; c < EQ_CH; c++) out[(size_t)j * EQ_CH + (size_t)c] = y[c];
    }
    s->lim = g;
    return 1;
}

static void snap_put(struct eq_out *o, uint64_t t, const struct eq_state *s)
{
    struct eq_snap *n = &o->snap[(t / EQ_BLK) % o->nsnap];
    n->t = t;
    n->epoch = o->epoch;
    n->s = *s;
}
static const struct eq_snap *snap_get(const struct eq_out *o, uint64_t bs)
{
    const struct eq_snap *n = &o->snap[(bs / EQ_BLK) % o->nsnap];
    return n->epoch == o->epoch && n->t >= bs && n->t < bs + EQ_BLK ? n : 0;
}

/* the state moves over the premix from frame a (s: the state before it) to b, block after block */
static void replay(struct eq_out *o, struct eq_state *s, uint64_t a, uint64_t b)
{
    while (a < b) {
        uint64_t bs = blk_start(a), stop = bs + EQ_BLK < b ? bs + EQ_BLK : b;
        struct plan p;
        plan_of(o, bs, &p);
        if (s->blk != bs / EQ_BLK) enter(s, &p, bs / EQ_BLK);
        frames(o, s, &p, a, stop, 0, 0, 0);
        a = stop;
    }
}

/* the state before frame a, set up for a's block.  1: it follows what is mixed before a now; 0: it goes on from the end of
 * the last render, which does not (tail: something before was rendered again since) */
static int seek(struct eq_out *o, uint64_t a, struct eq_state *s)
{
    if (o->end && a == o->end) { *s = o->cur; return !o->tail; }
    if (o->end && a < o->end) {
        if (o->tail && a >= o->tail) { *s = o->tail_s; replay(o, s, o->tail, a); return 1; }
        uint64_t bs = blk_start(a);
        const struct eq_snap *n = snap_get(o, bs);
        if (n && n->t <= a) {
            *s = n->s;
            if (n->t < a) replay(o, s, n->t, a);
            return 1;
        }
    }
    fresh(s);                          /* nothing was rendered just before a (silence), or it is gone */
    o->fresh++;
    o->tail = 0;
    struct plan p;
    plan_of(o, blk_start(a), &p);
    enter(s, &p, a / EQ_BLK);
    snap_put(o, a, s);
    return 1;
}

int eq_out_run(struct eq_out *o, uint64_t a, uint32_t n, int32_t *acc)
{
    if (!o->nseg || !o->pre || !o->snap || !n) return 0;
    struct eq_state s;
    int follows = seek(o, a, &s), changed = 0;
    uint64_t x = a, e = a + n;
    while (x < e) {
        uint64_t bs = blk_start(x), stop = bs + EQ_BLK < e ? bs + EQ_BLK : e;
        struct plan p;
        plan_of(o, bs, &p);
        if (s.blk != bs / EQ_BLK) {    /* (x == bs) */
            enter(&s, &p, bs / EQ_BLK);
            snap_put(o, bs, &s);
        }
        int32_t *q = acc + (size_t)(x - a) * EQ_CH;
        changed |= frames(o, &s, &p, x, stop, q, q, 1);
        x = stop;
    }
    if (!follows) { o->end = e; o->cur = s; }                   /* on after the last render (the tail stays where it was) */
    else if (e >= o->end) { o->end = e; o->cur = s; o->tail = 0; }   /* everything up to the end follows */
    else if (!o->tail || a <= o->tail) { o->tail = e; o->tail_s = s; } /* rendered again up to e: what comes after does not follow */
    return changed;
}

uint64_t eq_out_stale(const struct eq_out *o) { return o->nseg ? o->tail : 0; }

static void drop_first(struct eq_out *o)
{
    memmove(&o->seg[0], &o->seg[1], (size_t)(o->nseg - 1) * sizeof o->seg[0]);
    o->nseg--;
}
static void drop_old(struct eq_out *o, uint64_t oldest)
{
    uint64_t ob = blk_start(oldest);
    while (o->nseg >= 2 && o->seg[1].t <= ob) drop_first(o);
}

void eq_out_change(struct eq_out *o, uint64_t t, const struct eq_setting *s, int ramp, uint64_t oldest)
{
    struct eq_gains to, now;
    gains_of(o, s, &to);
    if (!ramp) {                       /* at once and at every frame: an output that starts now */
        o->nseg = 0;
        eq_out_forget(o);
        if (!gains_flat(&to)) {
            o->seg[0].t = 0;
            o->seg[0].from = o->seg[0].to = to;
            hold_of(o, &to, &o->seg[0].hold);
            o->nseg = 1;
        }
        return;
    }
    t = eq_align(t);
    drop_old(o, oldest);
    gains_at(o, t, &now);
    while (o->nseg && o->seg[o->nseg - 1].t > t) o->nseg--;      /* (a change made further on: times only grow) */
    if (!o->nseg) {
        if (gains_flat(&now) && gains_flat(&to)) return;        /* y = x, and it stays so */
        eq_out_forget(o);              /* every render so far was a bypass: nothing they kept counts */
    } else if (o->seg[o->nseg - 1].t == t) {                     /* a second change in the same block: the glide goes there */
        struct eq_seg *g = &o->seg[o->nseg - 1];
        g->to = to;
        hold_of(o, &to, &g->hold);
        return;
    }
    if (o->nseg == EQ_NSEG) drop_first(o);
    struct eq_seg *g = &o->seg[o->nseg++];
    g->t = t;
    g->from = now;
    g->to = to;
    hold_of(o, &to, &g->hold);
}

int eq_out_tidy(struct eq_out *o, uint64_t oldest)
{
    drop_old(o, oldest);
    if (!o->nseg) return 0;
    if (o->tail && o->tail < oldest) {  /* what is before oldest plays as it was: the state goes on to there */
        uint64_t to = oldest < o->end ? oldest : o->end;
        replay(o, &o->tail_s, o->tail, to);
        if (to == o->end) { o->cur = o->tail_s; o->tail = 0; }
        else { o->tail = to; snap_put(o, to, &o->tail_s); }    /* a's block's state for renders from oldest on */
    }
    if (o->tail) return 1;
    const struct eq_seg *g = &o->seg[o->nseg - 1];
    uint64_t ob = blk_start(oldest);
    if (!gains_flat(&g->to) || ob < g->t + EQ_RAMP) return 1;
    /* flat for good from ob on: y = x once the filters have settled.  Renders start at oldest or later: nothing rendered
     * there yet (they start fresh, idle), or the state set up for ob's block was idle (and stays so) */
    const struct eq_snap *n = snap_get(o, ob);
    if (o->end < oldest || (n && n->t == ob && n->s.idle)) { o->nseg = 0; return 0; }
    return 1;
}
