// SPDX-License-Identifier: MIT
/* nvgxa_eng.c -- batches of fills and copies for an NVIDIA copy engine, written into a channel that
 * nvgxa.c made through NVIDIA's core; also run as it is by the tests on the PC against nvgxa_sim.c.
 * The method sequences follow NVIDIA's UVM (uvm_hopper_ce.c: memcopy, memset_4, semaphore_release) and nvidia-modeset's
 * DIFR channel (nvkms-difr.c), read, not copied.  See nvgxa_eng.h. */
#include "nvgxa_eng.h"
#include "nvgxa_ce.h"

#define PRE_BYTES   (5u * 4u)           /* SET_OBJECT (2), SET_SRC_PHYS_MODE + SET_DST_PHYS_MODE (3) */
#define END_BYTES   (6u * 4u)           /* SET_SEMAPHORE_A..PAYLOAD (4), LAUNCH_DMA (2) */
#define COPY_BYTES  (11u * 4u)          /* OFFSET_IN_UPPER..LINE_COUNT (9), LAUNCH_DMA (2) */
#define FILL_BYTES  (14u * 4u)          /* REMAP_CONST_B + COMPONENTS (3), OFFSET_OUT (3), PITCH_IN + PITCH_OUT (3), LINE_LENGTH_IN + LINE_COUNT (3), LAUNCH_DMA (2) */
#define FILL_LINE0  (5u * 4u)           /* one line a launch: REMAP (3), LINE_LENGTH_IN (2) */
#define FILL_LINE   (5u * 4u)           /*   then a line: OFFSET_OUT (3), LAUNCH_DMA (2) */

static void put(struct gxn *g, uint32_t v)
{
    g->pb[g->at / 4u] = v;
    g->at += 4u;
}

static void mth(struct gxn *g, uint32_t sub, uint32_t m, uint32_t n, const uint32_t *v)
{
    put(g, GXN_HDR(sub, m, n));
    for (uint32_t i = 0; i < n; i++) put(g, v[i]);
}

static void ce(struct gxn *g, uint32_t m, uint32_t n, const uint32_t *v) { mth(g, GXN_SUBCH, m, n, v); }

static int room(struct gxn *g, uint32_t need)
{
    uint64_t at = (uint64_t)g->at + (g->n ? 0u : PRE_BYTES) + need + END_BYTES;
    return at <= g->pb_bytes;
}

static int overlap(const struct gxn_span *x, const struct gxn_span *y) { return x->a < y->b && y->a < x->b; }

/* the launch type of an op with these spans (r may be 0: a fill reads nothing); the spans are noted for the next ops */
static uint32_t order(struct gxn *g, const struct gxn_span *r, const struct gxn_span *w)
{
    int dep = g->n == 0;
    for (int i = 0; i < g->nw && !dep; i++) dep = (r && overlap(r, &g->wr[i])) || overlap(w, &g->wr[i]);
    for (int i = 0; i < g->nr && !dep; i++) dep = overlap(w, &g->rd[i]);
    if (dep) {                          /* NON_PIPELINED: everything before it is finished, nothing earlier can collide any more */
        g->nr = g->nw = 0;
        if (g->n) g->nonpipe++;
    }
    if (r && g->nr < GXN_OPS_MAX) g->rd[g->nr++] = *r;
    if (g->nw < GXN_OPS_MAX) g->wr[g->nw++] = *w;
    return dep ? GXN_L_NON_PIPELINED : GXN_L_PIPELINED;
}

static void begin(struct gxn *g)
{
    if (g->n) return;
    g->at = 0;
    g->nr = g->nw = 0;
    mth(g, GXN_SUBCH, GXN_SET_OBJECT, 1, &g->set_obj);
    const uint32_t pm[2] = { GXN_PHYS_COHERENT_SYSMEM, GXN_PHYS_COHERENT_SYSMEM };
    ce(g, GXN_SET_SRC_PHYS_MODE, 2, pm);
}

static int refuse(struct gxn *g) { g->refused++; return -1; }

int gxn_copy(struct gxn *g, uint64_t dst, uint32_t dpitch, uint64_t src, uint32_t spitch, uint32_t wbytes, uint32_t h)
{
    if (g->down || !wbytes || !h || h > 16384 || wbytes > 65536 || dpitch > 0x7fffffffu || spitch > 0x7fffffffu) return refuse(g);
    if (h > 1 && (dpitch < wbytes || spitch < wbytes)) return refuse(g);
    if (g->n >= GXN_OPS_MAX || !room(g, COPY_BYTES)) return refuse(g);
    struct gxn_span r = { src, src + (uint64_t)(h - 1) * spitch + wbytes }, w = { dst, dst + (uint64_t)(h - 1) * dpitch + wbytes };
    if (overlap(&r, &w)) return refuse(g);         /* gfxaccel.c refuses these already; a copy onto itself is the CPU's */
    begin(g);
    uint32_t l = order(g, &r, &w) | GXN_L_SRC_PITCH | GXN_L_DST_PITCH | GXN_L_MULTI_LINE | GXN_L_SRC_PHYS | GXN_L_DST_PHYS | g->plc;
    const uint32_t v[8] = { (uint32_t)(src >> 32), (uint32_t)src, (uint32_t)(dst >> 32), (uint32_t)dst, spitch, dpitch, wbytes, h };
    ce(g, GXN_OFFSET_IN_UPPER, 8, v);
    ce(g, GXN_LAUNCH_DMA, 1, &l);
    g->n++;
    g->ops++;
    g->copies++;
    g->bytes += (uint64_t)wbytes * h;
    return 0;
}

int gxn_fill(struct gxn *g, uint64_t dst, uint32_t dpitch, uint32_t w, uint32_t h, uint32_t color)
{
    if (g->down || !w || !h || h > 16384 || w > 16384 || (dst & 3) || dpitch > 0x7fffffffu || (h > 1 && dpitch < w * 4u)) return refuse(g);
    uint32_t need = g->fill_lines ? FILL_LINE0 + h * FILL_LINE : FILL_BYTES;
    if (g->n >= GXN_OPS_MAX || !room(g, need)) return refuse(g);
    struct gxn_span s = { dst, dst + (uint64_t)(h - 1) * dpitch + (uint64_t)w * 4u };
    begin(g);
    uint32_t type = order(g, 0, &s);
    const uint32_t rc[2] = { color, GXN_REMAP_FILL32 };
    ce(g, GXN_SET_REMAP_CONST_B, 2, rc);           /* SET_REMAP_CONST_B, SET_REMAP_COMPONENTS */
    const uint32_t l0 = GXN_L_SRC_PITCH | GXN_L_DST_PITCH | GXN_L_REMAP | GXN_L_DST_PHYS | g->plc;
    if (!g->fill_lines) {
        const uint32_t o[2] = { (uint32_t)(dst >> 32), (uint32_t)dst }, lc[2] = { w, h };
        ce(g, GXN_OFFSET_OUT_UPPER, 2, o);
        /* PITCH_IN too: a 500-pixel fill after a copy whose source pitch was 320 bytes, Xid 71); UVM and RM fill one line a launch */
        const uint32_t pp[2] = { dpitch, dpitch };
        ce(g, GXN_PITCH_IN, 2, pp);
        ce(g, GXN_LINE_LENGTH_IN, 2, lc);              /* in pixels while remap is on */
        const uint32_t l = type | l0 | GXN_L_MULTI_LINE;
        ce(g, GXN_LAUNCH_DMA, 1, &l);
    } else {
        ce(g, GXN_LINE_LENGTH_IN, 1, &w);
        for (uint32_t y = 0; y < h; y++) {             /* the lines of one fill never overlap: the first waits if it must, the rest go on */
            uint64_t a = dst + (uint64_t)y * dpitch;
            const uint32_t o[2] = { (uint32_t)(a >> 32), (uint32_t)a };
            const uint32_t l = (y ? GXN_L_PIPELINED : type) | l0;
            ce(g, GXN_OFFSET_OUT_UPPER, 2, o);
            ce(g, GXN_LAUNCH_DMA, 1, &l);
        }
    }
    g->n++;
    g->ops++;
    g->fills++;
    g->bytes += (uint64_t)w * h * 4u;
    return 0;
}

int gxn_kick(struct gxn *g)
{
    if (g->down) return -1;
    if (!g->n) return 0;
    g->payload++;
    const uint32_t sm[3] = { (uint32_t)(g->sem_va >> 32), (uint32_t)g->sem_va, g->payload };
    ce(g, GXN_SET_SEMAPHORE_A, 3, sm);
    const uint32_t l = GXN_L_NONE | GXN_L_FLUSH | GXN_L_SEM_RELEASE | g->plc;       /* (UVM's semaphore release has it too) */
    ce(g, GXN_LAUNCH_DMA, 1, &l);
    if (g->ext_base && !g->ext_sent) {                 /* bits 56:40 of the push buffer's address, once for the channel */
        g->gpfifo[2u * g->gp] = GXN_GP0_EXT_BASE(g->pb_va >> 40);
        g->gpfifo[2u * g->gp + 1u] = GXN_GP1_OP_EXT_BASE;
        g->gp = (g->gp + 1u) % g->gp_entries;
        g->ext_sent = 1;
    }
    g->gpfifo[2u * g->gp] = GXN_GP0(g->pb_va);
    g->gpfifo[2u * g->gp + 1u] = GXN_GP1(g->pb_va, g->at / 4u);
    g->gp = (g->gp + 1u) % g->gp_entries;
    g->wmb();
    g->userd[GXN_USERD_GPPUT] = g->gp;                 /* GP_PUT in USERD, then the doorbell (nvidia-push's DoorbellKickoff) */
    g->wmb();
    /* a read through the same window first: the GPFIFO entry, the methods and GP_PUT were written to the card's memory through BAR1,
     * and the doorbell must not reach the host before they are there (NVIDIA's kfifoUpdateUsermodeDoorbell: "flush using a BAR1 read
     * before the doorbell") */
    g->put_read = g->userd[GXN_USERD_GPPUT];
    *g->doorbell = g->token;
    g->kicks++;
    g->n = 0;
    return 0;
}

int gxn_ping(struct gxn *g)
{
    if (g->down || g->n || !room(g, 0)) return -1;
    begin(g);
    g->n = 1;                                          /* (no op: kick sends what begin wrote and the release) */
    return gxn_kick(g);
}

int gxn_wait(struct gxn *g, uint32_t us)
{
    if (g->down) return -1;
    uint64_t t0 = g->now_us(), until = t0 + us;
    int rung = 0;
    while ((int32_t)(*g->sem - g->payload) < 0) {
        if (!rung && g->now_us() > t0 + GXN_REKICK_US) {   /* nothing yet: the doorbell again (harmless when the host has it) */
            rung = 1;
            g->wmb();
            *g->doorbell = g->token;
            g->rerung++;
        }
        if (g->now_us() > until) {
            g->down = 1;
            uint32_t s = *g->sem;
            /* the numbers for the log: what the semaphore says, what the host fetched (GPGet), what was given it */
            char *p = g->why, *e = g->why + sizeof g->why - 1;
            const char *t = "batch did not finish in time: semaphore ";
            while (*t && p < e) *p++ = *t++;
            uint32_t vals[4] = { s, g->payload, g->userd[GXN_USERD_GPGET], g->userd[GXN_USERD_GPPUT] };
            static const char *const lab[4] = { "", ", wanted ", ", GPGet ", ", GPPut " };
            for (int i = 0; i < 4; i++) {
                for (t = lab[i]; *t && p < e; ) *p++ = *t++;
                char d[12];
                int k = 0;
                uint32_t v = vals[i];
                do { d[k++] = (char)('0' + v % 10u); v /= 10u; } while (v && k < 11);
                while (k && p < e) *p++ = d[--k];
            }
            *p = 0;
            return -1;
        }
        g->poll();
    }
    uint64_t w = g->now_us() - t0;
    g->wait_sum_us += w;
    if (w > g->wait_max_us) g->wait_max_us = w;
    return 0;
}

/* ------------------------------------------------------------ the self-test
 * Every dword of the scratch starts as pat(i).  One batch of fills and copies, several of them depending on the ones before
 * (so that NON_PIPELINED is used), different pitches, a one-pixel column, one row, a colour with its high byte set.  What each
 * dword must be afterwards follows from the ops alone (expect), so no second buffer is needed. */
enum { A0 = 0, AP = 80, B0 = 8192, BP = 72, C0 = 16384, CP = 520 };     /* dword offsets and pitches (pixels) of three regions */
struct top { int fill; uint32_t color; uint32_t d, dp, s, sp, w, h; };  /* dword offsets, pitches in pixels */

static const struct top tops[] = {
    { 1, 0x00c0ffeeu, A0 + 3 * AP + 5, AP, 0, 0, 37, 21 },               /* a fill in A */
    { 0, 0, B0 + 2 * BP + 3, BP, A0, AP, 64, 40 },                       /* A (with the fill) to B: reads what the fill wrote */
    { 0, 0, B0 + 60 * BP + 70, BP, A0 + 50 * AP + 10, AP, 1, 10 },       /* a column */
    { 0, 0, B0 + 70 * BP + 4, BP, A0 + 63 * AP, AP, 64, 1 },             /* a row */
    { 1, 0x80123456u, C0 + 1 * CP + 1, CP, 0, 0, 500, 60 },              /* a wide fill in C, the high byte set */
    { 0, 0, C0 + 2 * CP + 450, CP, B0 + 2 * BP + 3, BP, 64, 40 },        /* B (written above) over part of C's fill */
    { 0, 0, A0 + 45 * AP + 66, AP, C0 + 30 * CP + 200, CP, 9, 12 },      /* C back into A, beside the first fill */
};
#define NTOPS ((int)(sizeof tops / sizeof tops[0]))
#define TEST_DWORDS (C0 + 64 * CP)

static uint32_t pat(uint32_t i) { return (i * 0x9e3779b1u) ^ 0x5a5a0f0fu ^ (i >> 7); }

/* the dword at i writes op k: 1, with *src the dword it was copied from */
static int writes(const struct top *o, uint32_t i, uint32_t *src)
{
    if (i < o->d) return 0;
    uint32_t r = (i - o->d) / o->dp, c = (i - o->d) % o->dp;
    if (r >= o->h || c >= o->w) return 0;
    if (!o->fill) *src = o->s + r * o->sp + c;
    return 1;
}

static uint32_t expect(int k, uint32_t i)
{
    uint32_t s = 0;
    for (int j = k - 1; j >= 0; j--)
        if (writes(&tops[j], i, &s)) return tops[j].fill ? tops[j].color : expect(j, s);
    return pat(i);
}

static int run_test(struct gxn *g, uint32_t *x, uint64_t phys, uint32_t *bad, uint32_t *first, uint32_t *got, uint32_t *want)
{
    for (uint32_t i = 0; i < TEST_DWORDS; i++) x[i] = pat(i);
    g->wmb();
    for (int k = 0; k < NTOPS; k++) {
        const struct top *o = &tops[k];
        int r = o->fill ? gxn_fill(g, phys + 4ull * o->d, o->dp * 4u, o->w, o->h, o->color)
                        : gxn_copy(g, phys + 4ull * o->d, o->dp * 4u, phys + 4ull * o->s, o->sp * 4u, o->w * 4u, o->h);
        if (r) return -2;
    }
    if (gxn_kick(g) || gxn_wait(g, GXN_WAIT_US)) return -1;
    *bad = 0;
    for (uint32_t i = 0; i < TEST_DWORDS; i++) {
        uint32_t e = expect(NTOPS, i);
        if (x[i] != e) {
            if (!*bad) { *first = i; *got = x[i]; *want = e; }
            (*bad)++;
        }
    }
    return 0;
}

static void say(char *why, size_t n, const char *t, const uint32_t *v, int nv)
{
    /* t with %u for each of v (no printf here: this file runs in the kernel and on the PC alike) */
    size_t k = 0;
    int j = 0;
    while (*t && k + 1 < n) {
        if (t[0] == '%' && t[1] == 'u' && j < nv) {
            char d[12];
            int m = 0;
            uint32_t x = v[j++];
            do { d[m++] = (char)('0' + x % 10u); x /= 10u; } while (x && m < 11);
            while (m && k + 1 < n) why[k++] = d[--m];
            t += 2;
        } else why[k++] = *t++;
    }
    why[k] = 0;
}

int gxn_selftest(struct gxn *g, uint32_t *scratch, uint64_t phys, size_t bytes, char *why, size_t whylen)
{
    if (bytes < (size_t)TEST_DWORDS * 4u || bytes < GXN_TEST_BYTES) { say(why, whylen, "the scratch is too small", 0, 0); return -1; }
    /* steps 1-3, each its own batch: a channel the engine stops at its first fault, so the first step that fails says what it refused */
    for (int step = 1; step <= 3; step++) {
        int r = step == 1 ? gxn_ping(g)
              : step == 2 ? gxn_copy(g, phys + 4ull * B0, BP * 4u, phys + 4ull * A0, AP * 4u, 16u * 4u, 4u)
                          : gxn_fill(g, phys + 4ull * C0, CP * 4u, 16u, 4u, 0x00abcdefu);
        if (step > 1 && !r) r = gxn_kick(g);
        if (!r) r = gxn_wait(g, GXN_WAIT_US);
        if (r) {
            static const char *const what[4] = { "", "step 1 (a semaphore release alone): ", "step 2 (one copy): ", "step 3 (one fill): " };
            size_t k = 0;
            for (const char *t = what[step]; *t && k + 1 < whylen; ) why[k++] = *t++;
            for (const char *t = g->down ? g->why : "the push buffer took no batch"; *t && k + 1 < whylen; ) why[k++] = *t++;
            why[k] = 0;
            return -1;
        }
    }
    for (int pass = 0; pass < 2; pass++) {
        uint32_t bad = 0, first = 0, got = 0, want = 0;
        int r = run_test(g, scratch, phys, &bad, &first, &got, &want);
        if (r == -2) { say(why, whylen, "the push buffer took no test batch", 0, 0); return -1; }
        if (r < 0) { say(why, whylen, g->why, 0, 0); return -1; }
        if (!bad) return 0;
        uint32_t v[5] = { bad, first, got, want, (uint32_t)pass };
        if (pass || g->fill_lines) {
            say(why, whylen, "%u dwords read back wrong, the first at dword %u: %u, wanted %u (pass %u)", v, 5);
            return -1;
        }
        /* only the fills may be at fault (a multi-line fill with remap): one line a launch, and the whole test once more */
        int in_fill = 0;
        uint32_t s;
        for (int k = 0; k < NTOPS; k++) if (tops[k].fill && writes(&tops[k], first, &s)) in_fill = 1;
        if (!in_fill) {
            say(why, whylen, "%u dwords read back wrong, the first at dword %u: %u, wanted %u (pass %u)", v, 5);
            return -1;
        }
        g->fill_lines = 1;
    }
    return 0;
}
