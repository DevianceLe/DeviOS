/* opt_ra.c -- liveness and register allocation.
 *
 *   1. Number the instructions in layout order (2 apart: an instruction at p
 *      reads its operands at p and writes its results at p + 1).
 *   2. Liveness: per-block use/def bit sets, then live-in / live-out by the
 *      usual backward iteration.  Dead definitions are removed (dead stores
 *      to locals, dead temporaries), and liveness is recomputed.
 *   3. Live intervals with holes: a list of position ranges and the use
 *      positions of every vreg.
 *   4. Linear scan with interval splitting (after Wimmer & Franz): intervals
 *      in start order; a register free for the whole interval is taken
 *      (hints first: the previous piece's register, a copy partner's, the
 *      argument / result registers); else one free for a while, splitting the
 *      interval there; else the register whose next use is furthest away is
 *      taken from its holders, which continue in memory until their next use
 *      and then compete again.  Splits go to block starts with the lowest
 *      loop depth, so moves stay out of loops.  An instruction that destroys
 *      registers (call, asm, division, variable shift, rep movs) blocks them
 *      for every interval live across it.
 *   5. Resolution: moves where a piece ends inside a block, and on CFG edges
 *      where the two ends disagree (on critical edges in a new block).
 *
 * Every operand works in a register or in the vreg's frame slot, so a vreg
 * in memory is simply used from memory; r11 is the emitter's scratch and is
 * never allocated.
 *
 * Plain C (the round-start compiler's subset), freestanding. */
#include "opt.h"

static int nwords;

static void bs_set(uint32_t *s, int v) { s[v >> 5] |= 1u << (v & 31); }
static int bs_has(uint32_t *s, int v) { return (s[v >> 5] >> (v & 31)) & 1; }

void onumber(void);
static void number(void) { onumber(); }
void onumber(void)
{
    int pos = 0;
    for (int i = 0; i < of.norder; i++) {
        OBlk *k = &of.blk[of.order[i]];
        k->start = pos;
        for (OIns *x = k->first; x; x = x->next) {
            x->pos = pos;
            pos += 2;
        }
        k->end = pos - 2;
        if (!k->first) k->end = k->start;
    }
    of.nins = pos / 2;
}

void oliveness(void);
static void liveness(void) { oliveness(); }
void oliveness(void)
{
    nwords = (of.nv + 31) / 32;
    if (nwords == 0) nwords = 1;
    int buf[80];
    for (int i = 0; i < of.norder; i++) {
        OBlk *k = &of.blk[of.order[i]];
        if (k->lcap < nwords) {
            /* the passes run liveness often: the sets are reused while they fit */
            int cap = nwords + 4;
            k->use = (uint32_t *)oalloc((uint32_t)cap * 4);
            k->def = (uint32_t *)oalloc((uint32_t)cap * 4);
            k->live_in = (uint32_t *)oalloc((uint32_t)cap * 4);
            k->live_out = (uint32_t *)oalloc((uint32_t)cap * 4);
            k->lcap = cap;
        } else {
            for (int w = 0; w < nwords; w++) { k->use[w] = 0; k->def[w] = 0; k->live_in[w] = 0; k->live_out[w] = 0; }
        }
        for (OIns *x = k->first; x; x = x->next) {
            int n = ins_uses(x, buf);
            for (int j = 0; j < n; j++) if (!bs_has(k->def, buf[j])) bs_set(k->use, buf[j]);
            n = ins_defs(x, buf);
            for (int j = 0; j < n; j++) bs_set(k->def, buf[j]);
        }
    }
    int maxs = 4;
    for (int i = 0; i < of.norder; i++) {
        OIns *l = of.blk[of.order[i]].last;
        if (l && l->op == I_SWITCH && l->nargs + 2 > maxs) maxs = l->nargs + 2;
    }
    int *sb = (int *)oalloc((uint32_t)maxs * 4);
    int changed = 1;
    while (changed) {
        changed = 0;
        for (int i = of.norder - 1; i >= 0; i--) {
            OBlk *k = &of.blk[of.order[i]];
            OIns *l = k->last;
            int *ss = sb;
            int n = ins_succ(l, ss);
            for (int w = 0; w < nwords; w++) {
                uint32_t out = 0;
                for (int j = 0; j < n; j++) out |= of.blk[ss[j]].live_in[w];
                uint32_t in = k->use[w] | (out & ~k->def[w]);
                if (out != k->live_out[w] || in != k->live_in[w]) {
                    k->live_out[w] = out;
                    k->live_in[w] = in;
                    changed = 1;
                }
            }
        }
    }
}

/* remove definitions nobody reads (dead stores to locals and dead temps) */
static int dead_defs(void)
{
    int removed = 0;
    int buf[80];
    uint32_t *live = (uint32_t *)oalloc((uint32_t)nwords * 4);
    for (int i = 0; i < of.norder; i++) {
        OBlk *k = &of.blk[of.order[i]];
        for (int w = 0; w < nwords; w++) live[w] = k->live_out[w];
        OIns *x = k->last;
        while (x) {
            OIns *pv = x->prev;
            int nd = ins_defs(x, buf);
            int any = 0;
            for (int j = 0; j < nd; j++) if (bs_has(live, buf[j])) any = 1;
            if (nd > 0 && !any && !ins_has_side_effect(x)) {
                oins_remove(k, x);
                removed = 1;
            } else {
                for (int j = 0; j < nd; j++) live[buf[j] >> 5] &= ~(1u << (buf[j] & 31));
                int nu = ins_uses(x, buf);
                for (int j = 0; j < nu; j++) bs_set(live, buf[j]);
            }
            x = pv;
        }
    }
    return removed;
}


/* ------------------------------------------------------------------ */
/* live intervals */
typedef struct OIv {
    int  v;
    int  reg;            /* the register, -1 = memory */
    int *rf, *rt;        /* ranges [rf, rt), ascending */
    int  nr, rcap;
    int *up;             /* use positions, ascending */
    int *uk;             /* 1: a real use or definition, 0: a loop's end (the value lives around it) */
    int  nu, ucap;
    int  next;           /* the next piece of the same vreg, -1 */
    int  prev;           /* the previous piece, -1 */
} OIv;

#define INF 0x3FFFFFFF

static OIv *iv;
static int niv, ivcap;
static int *vfirst;
static int *vndef;        /* definitions of each vreg */
static int *mhead;        /* by position / 2 of a loop's last jump: the loop header's start */
static int *vdefpos;      /* the (last seen) definition's position */

static int new_iv(int v)
{
    if (niv >= ivcap) {
        int nc = ivcap ? ivcap * 2 : 256;
        OIv *nd = (OIv *)oalloc((uint32_t)nc * (uint32_t)sizeof(OIv));
        for (int i = 0; i < niv; i++) nd[i] = iv[i];
        iv = nd;
        ivcap = nc;
    }
    OIv *it = &iv[niv];
    it->v = v;
    it->reg = -1;
    it->rf = 0; it->rt = 0; it->nr = 0; it->rcap = 0;
    it->up = 0; it->uk = 0; it->nu = 0; it->ucap = 0;
    it->next = -1;
    it->prev = -1;
    return niv++;
}

static void grow_ranges(OIv *it, int need)
{
    if (need <= it->rcap) return;
    int nc = it->rcap ? it->rcap * 2 : 4;
    while (nc < need) nc *= 2;
    int *f = (int *)oalloc((uint32_t)nc * 4), *t = (int *)oalloc((uint32_t)nc * 4);
    for (int i = 0; i < it->nr; i++) { f[i] = it->rf[i]; t[i] = it->rt[i]; }
    it->rf = f; it->rt = t; it->rcap = nc;
}

static void grow_uses(OIv *it, int need)
{
    if (need <= it->ucap) return;
    int nc = it->ucap ? it->ucap * 2 : 4;
    while (nc < need) nc *= 2;
    int *u = (int *)oalloc((uint32_t)nc * 4), *k = (int *)oalloc((uint32_t)nc * 4);
    for (int i = 0; i < it->nu; i++) { u[i] = it->up[i]; k[i] = it->uk[i]; }
    it->up = u; it->uk = k; it->ucap = nc;
}

/* building backward: ranges arrive in descending order */
static void radd(OIv *it, int from, int to)
{
    if (it->nr > 0) {
        int k = it->nr - 1;
        if (it->rf[k] <= to) {
            if (from < it->rf[k]) it->rf[k] = from;
            if (to > it->rt[k]) it->rt[k] = to;
            return;
        }
    }
    grow_ranges(it, it->nr + 1);
    it->rf[it->nr] = from;
    it->rt[it->nr] = to;
    it->nr++;
}

static void uadd(OIv *it, int p, int kind)
{
    if (it->nu > 0 && it->up[it->nu - 1] == p) {
        if (kind) it->uk[it->nu - 1] = 1;
        return;
    }
    grow_uses(it, it->nu + 1);
    it->up[it->nu] = p;
    it->uk[it->nu] = kind;
    it->nu++;
}

static int iv_of(int v)
{
    if (vfirst[v] < 0) vfirst[v] = new_iv(v);
    return vfirst[v];
}

static int istart(int i) { return iv[i].rf[0]; }
static int iend(int i) { return iv[i].rt[iv[i].nr - 1]; }

static int covers(int i, int p)
{
    OIv *it = &iv[i];
    int lo = 0, hi = it->nr;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (it->rt[mid] <= p) lo = mid + 1; else hi = mid;
    }
    return lo < it->nr && it->rf[lo] <= p;
}

/* the first position >= p that both cover, or INF */
static int intersect_from(int a, int b, int p)
{
    OIv *x = &iv[a], *y = &iv[b];
    int i = 0, j = 0;
    while (i < x->nr && x->rt[i] <= p) i++;
    while (j < y->nr && y->rt[j] <= p) j++;
    while (i < x->nr && j < y->nr) {
        int lo = x->rf[i] > y->rf[j] ? x->rf[i] : y->rf[j];
        if (lo < p) lo = p;
        int hi = x->rt[i] < y->rt[j] ? x->rt[i] : y->rt[j];
        if (lo < hi) return lo;
        if (x->rt[i] < y->rt[j]) i++; else j++;
    }
    return INF;
}

static int next_use(int i, int p)
{
    OIv *it = &iv[i];
    int lo = 0, hi = it->nu;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (it->up[mid] < p) lo = mid + 1; else hi = mid;
    }
    return lo < it->nu ? it->up[lo] : INF;
}

/* the next real use (not a loop's end) at or after p */
static int next_real(int i, int p)
{
    OIv *it = &iv[i];
    int lo = 0, hi = it->nu;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (it->up[mid] < p) lo = mid + 1; else hi = mid;
    }
    while (lo < it->nu && !it->uk[lo]) lo++;
    return lo < it->nu ? it->up[lo] : INF;
}

/* split interval i at p (start < p < end): the part from p on becomes a new piece */
static int split_at(int i, int p)
{
    int c = new_iv(iv[i].v);
    OIv *it = &iv[i], *ch = &iv[c];
    int k = 0;
    while (k < it->nr && it->rt[k] <= p) k++;
    /* ranges k.. go to the child; range k is cut when it straddles p */
    int n = it->nr - k;
    grow_ranges(ch, n + 1);
    for (int j = 0; j < n; j++) { ch->rf[j] = it->rf[k + j]; ch->rt[j] = it->rt[k + j]; }
    ch->nr = n;
    if (n > 0 && ch->rf[0] < p) {
        ch->rf[0] = p;
        it->rt[k] = p;
        it->nr = k + 1;
    } else it->nr = k;
    int u = 0;
    while (u < it->nu && it->up[u] < p) u++;
    grow_uses(ch, it->nu - u + 1);
    for (int j = u; j < it->nu; j++) { ch->up[ch->nu] = it->up[j]; ch->uk[ch->nu] = it->uk[j]; ch->nu++; }
    it->nu = u;
    ch->next = it->next;
    ch->prev = i;
    if (it->next >= 0) iv[it->next].prev = c;
    it->next = c;
    return c;
}

/* registers destroyed by instructions, in position order */
static int *clp;
static uint32_t *clm;
static OIns **clins;
static int ncl;
static uint32_t clall;

/* block starts in layout order, with loop depths (split positions) */
static int *bpos, *bdep, *bterm;
static int nbpos;

static void build_intervals(void)
{
    int nv = of.nv;
    niv = 0; ivcap = 0; iv = 0;
    vfirst = (int *)oalloc((uint32_t)(nv + 1) * 4);
    vndef = (int *)oalloc((uint32_t)(nv + 1) * 4);
    vdefpos = (int *)oalloc((uint32_t)(nv + 1) * 4);
    for (int v = 0; v < nv; v++) { vfirst[v] = -1; vndef[v] = 0; vdefpos[v] = -1; }
    int buf[80];
    int maxs = 4;
    for (int i = 0; i < of.norder; i++) {
        OIns *l = of.blk[of.order[i]].last;
        if (l && l->op == I_SWITCH && l->nargs + 2 > maxs) maxs = l->nargs + 2;
    }
    int *sb = (int *)oalloc((uint32_t)maxs * 4);
    for (int i = of.norder - 1; i >= 0; i--) {
        OBlk *k = &of.blk[of.order[i]];
        int bfrom = k->start, bto = k->end + 2;

        for (int w = 0; w < nwords; w++) {
            uint32_t b = k->live_out[w];
            while (b) {
                int bit = 0;
                while (!((b >> bit) & 1)) bit++;
                b &= ~(1u << bit);
                int ix = iv_of(w * 32 + bit);
                radd(&iv[ix], bfrom, bto);
            }
        }
        for (OIns *x = k->last; x; x = x->prev) {
            int p = x->pos;
            int n = ins_defs(x, buf);
            for (int j = 0; j < n; j++) {
                int ix = iv_of(buf[j]);
                OIv *it = &iv[ix];
                vndef[buf[j]]++;
                vdefpos[buf[j]] = p + 1;
                int l = it->nr - 1;
                if (l >= 0 && it->rf[l] <= p + 1 && p + 1 < it->rt[l]) it->rf[l] = p + 1;
                else radd(it, p + 1, p + 2);
                uadd(it, p + 1, 1);
            }
            n = ins_uses(x, buf);
            for (int j = 0; j < n; j++) {
                int ix = iv_of(buf[j]);
                OIv *it = &iv[ix];
                radd(it, bfrom, p + 1);
                uadd(it, p, 1);
            }
        }
    }
    /* reverse to ascending order */
    for (int i = 0; i < niv; i++) {
        OIv *it = &iv[i];
        for (int a = 0, b = it->nr - 1; a < b; a++, b--) {
            int t = it->rf[a]; it->rf[a] = it->rf[b]; it->rf[b] = t;
            t = it->rt[a]; it->rt[a] = it->rt[b]; it->rt[b] = t;
        }
        for (int a = 0, b = it->nu - 1; a < b; a++, b--) {
            int t = it->up[a]; it->up[a] = it->up[b]; it->up[b] = t;
            t = it->uk[a]; it->uk[a] = it->uk[b]; it->uk[b] = t;
        }
    }
    mhead = (int *)oalloc((uint32_t)(of.nins + 4) * 4);
    for (int i = 0; i < of.nins + 4; i++) mhead[i] = -1;
    /* a loop's back edge: a value used in the loop and living around it
     * counts as used at the loop's end, so it is the last to leave its
     * register there, and comes back into one before the next iteration */
    for (int i = 0; i < of.norder; i++) {
        OBlk *k = &of.blk[of.order[i]];
        if (!k->last) continue;
        int ns = ins_succ(k->last, sb);
        for (int j = 0; j < ns; j++) {
            OBlk *h = &of.blk[sb[j]];
            if (h->placed < 0 || h->placed > i) continue;
            int lo = h->start, hi = k->end + 1, mp = k->last->pos;
            if (h->start > mhead[mp / 2]) mhead[mp / 2] = h->start;
            for (int w = 0; w < nwords; w++) {
                uint32_t b = h->live_in[w];
                while (b) {
                    int bit = 0;
                    while (!((b >> bit) & 1)) bit++;
                    b &= ~(1u << bit);
                    int v = w * 32 + bit;
                    if (vfirst[v] < 0) continue;
                    OIv *it = &iv[vfirst[v]];
                    int u = 0;
                    while (u < it->nu && it->up[u] < lo) u++;
                    int used = 0;
                    for (int q = u; q < it->nu && it->up[q] <= hi; q++) if (it->uk[q]) { used = 1; break; }
                    if (!used) continue;
                    /* insert mp in order */
                    int at = 0;
                    while (at < it->nu && it->up[at] < mp) at++;
                    if (at < it->nu && it->up[at] == mp) continue;
                    grow_uses(it, it->nu + 1);
                    for (int q = it->nu; q > at; q--) { it->up[q] = it->up[q - 1]; it->uk[q] = it->uk[q - 1]; }
                    it->up[at] = mp;
                    it->uk[at] = 0;
                    it->nu++;
                }
            }
        }
    }
    /* clobber points */
    ncl = 0;
    clall = 0;
    for (int i = 0; i < of.norder; i++)
        for (OIns *x = of.blk[of.order[i]].first; x; x = x->next) if (ins_clobbers(x)) ncl++;
    clp = (int *)oalloc((uint32_t)(ncl + 1) * 4);
    clm = (uint32_t *)oalloc((uint32_t)(ncl + 1) * 4);
    clins = (OIns **)oalloc((uint32_t)(ncl + 1) * (uint32_t)sizeof(OIns *));
    ncl = 0;
    for (int i = 0; i < of.norder; i++)
        for (OIns *x = of.blk[of.order[i]].first; x; x = x->next) {
            uint32_t c = ins_clobbers(x);
            if (c) { clp[ncl] = x->pos; clm[ncl] = c; clins[ncl] = x; clall |= c; ncl++; }
        }
    nbpos = of.norder;
    bpos = (int *)oalloc((uint32_t)(nbpos + 1) * 4);
    bdep = (int *)oalloc((uint32_t)(nbpos + 1) * 4);
    bterm = (int *)oalloc((uint32_t)(nbpos + 1) * 4);
    for (int i = 0; i < of.norder; i++) {
        bpos[i] = of.blk[of.order[i]].start;
        bdep[i] = of.blk[of.order[i]].loop;
        bterm[i] = of.blk[of.order[i]].end;
    }
}

/* the best even split position in (lo, hi]: a block start of the lowest loop
 * depth (the latest of those), else hi itself; -1 if there is none */
static int split_pos(int lo, int hi)
{
    int a = 0, b = nbpos;
    while (a < b) { int m = (a + b) / 2; if (bpos[m] <= lo) a = m + 1; else b = m; }
    int k0 = a > 0 ? a - 1 : 0;
    int best = -1, bd = 0x7FFFFFFF, hb = -1;
    /* block starts, and the ends of blocks (before their jump: leaving a
     * loop's preheader for memory keeps the whole loop free of moves) */
    for (int k = k0; k < nbpos && bpos[k] <= hi; k++) {
        hb = k;
        if (bpos[k] > lo && bdep[k] <= bd) { bd = bdep[k]; best = bpos[k]; }
        int t = bterm[k];
        if (t > lo && t <= hi && bdep[k] <= bd) { bd = bdep[k]; best = t; }
    }
    int h = hi & ~1;
    if (best < 0) return h > lo ? h : -1;
    /* the block holding hi is no deeper: split as late as possible */
    if (hb >= 0 && bdep[hb] <= bd && h > lo) return h;
    return best;
}

/* a reload position in (lo, hi]: the latest block start of the lowest loop
 * depth, so the load sits on the edges that come from memory; else hi */
static int split_block(int lo, int hi)
{
    int best = -1, bd = 0x7FFFFFFF;
    int a = 0, b = nbpos;
    while (a < b) { int m = (a + b) / 2; if (bpos[m] <= lo) a = m + 1; else b = m; }
    for (int k = a; k < nbpos && bpos[k] <= hi; k++)
        if (bdep[k] <= bd) { bd = bdep[k]; best = bpos[k]; }
    if (best >= 0) return best;
    int h = hi & ~1;
    return h > lo ? h : -1;
}

static int last_use_before(int i, int p)
{
    OIv *it = &iv[i];
    int lo = 0, hi = it->nu;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (it->up[mid] < p) lo = mid + 1; else hi = mid;
    }
    lo--;
    while (lo >= 0 && !it->uk[lo]) lo--;
    return lo >= 0 ? it->up[lo] : -1;
}

/* ------------------------------------------------------------------ */
/* the scan */
static int *heap;
static int nheap;

static int heap_less(int a, int b)
{
    int sa = istart(a), sb = istart(b);
    return sa < sb || (sa == sb && a < b);
}

static void heap_push(int i)
{
    int k = nheap++;
    heap[k] = i;
    while (k > 0) {
        int p = (k - 1) / 2;
        if (!heap_less(heap[k], heap[p])) break;
        int t = heap[k]; heap[k] = heap[p]; heap[p] = t;
        k = p;
    }
}

static int heap_pop(void)
{
    int r = heap[0];
    heap[0] = heap[--nheap];
    int k = 0;
    for (;;) {
        int c = 2 * k + 1;
        if (c >= nheap) break;
        if (c + 1 < nheap && heap_less(heap[c + 1], heap[c])) c++;
        if (!heap_less(heap[c], heap[k])) break;
        int t = heap[k]; heap[k] = heap[c]; heap[c] = t;
        k = c;
    }
    return r;
}

static int *active, *inactive;
static int nact, ninact;
static uint32_t used_callee;

static const int ord_caller[13] = { O_RAX, O_RCX, O_RDX, O_RSI, O_RDI, O_R8, O_R9, O_R10,
                                     O_RBX, O_R12, O_R13, O_R14, O_R15 };
static const int ord_callee[13] = { O_RBX, O_R12, O_R13, O_R14, O_R15,
                                     O_R10, O_R9, O_R8, O_RDI, O_RSI, O_RDX, O_RCX, O_RAX };

/* registers an interval may not hold across the instructions that destroy
 * them: lim[r] = min(lim[r], the first such position) */
static int clobber_limits(int c, int *lim)
{
    int s = istart(c), e = iend(c);
    int lo = 0, hi = ncl;
    while (lo < hi) { int m = (lo + hi) / 2; if (clp[m] < s) lo = m + 1; else hi = m; }
    uint32_t need = clall;
    int any = 0;
    for (int k = lo; k < ncl && clp[k] < e && need; k++) {
        int q = clp[k];
        uint32_t m = clm[k] & need;
        /* a variable shift leaves rcx alone when its count is already there */
        OIns *x = clins[k];
        if (x->op == I_ALU && !x->bimm && x->b == iv[c].v) m &= ~(1u << O_RCX);
        if (!m) continue;
        if (!covers(c, q) || !covers(c, q + 1)) continue;
        for (int r = 0; r < 16; r++) if ((m >> r) & 1) { if (q < lim[r]) lim[r] = q; }
        need &= ~m;
        any = 1;
    }
    return any;
}

/* the register held just before p by the piece of vreg v covering p - 1 */
static int reg_before(int v, int p)
{
    if (v < 0 || vfirst[v] < 0) return -1;
    for (int i = vfirst[v]; i >= 0; i = iv[i].next)
        if (covers(i, p - 1) || (istart(i) < p && iend(i) >= p - 1 && iv[i].next < 0)) return iv[i].reg;
    return -1;
}

static void requeue_after(int c, int from)
{
    /* c is in memory from its start; it competes again before its next use >= from */
    int u = next_use(c, from);
    if (u >= INF || u >= iend(c)) return;
    int lo = from - 1 > istart(c) ? from - 1 : istart(c);
    int sp = split_block(lo, u);
    if (sp < 0 || sp <= istart(c) || sp < from) {
        /* the use is right at the start: try the one after */
        u = next_use(c, (u | 1) + 1);
        if (u >= INF || u >= iend(c)) return;
        sp = split_block(lo, u);
        if (sp < 0 || sp <= istart(c) || sp < from) return;
    }
    if (sp >= iend(c)) return;
    heap_push(split_at(c, sp));
}

static int try_free(int c)
{
    int fu[16];
    uint32_t allowed = O_ALLOC_MASK;
    for (int r = 0; r < 16; r++) fu[r] = ((allowed >> r) & 1) ? INF : 0;
    for (int k = 0; k < nact; k++) fu[iv[active[k]].reg] = 0;
    int s = istart(c), e = iend(c);
    for (int k = 0; k < ninact; k++) {
        int a = inactive[k], r = iv[a].reg;
        if (fu[r] == 0) continue;
        int q = intersect_from(a, c, s);
        if (q < fu[r]) fu[r] = q;
    }
    int crosses = clobber_limits(c, fu);
    int v = iv[c].v;
    int pref[3];
    pref[0] = -1;
    for (int q = iv[c].prev; q >= 0 && pref[0] < 0; q = iv[q].prev) pref[0] = iv[q].reg;
    pref[1] = reg_before(of.vpartner[v], s);
    pref[2] = of.vhint[v];
    int reg = -1;
    for (int k = 0; k < 3 && reg < 0; k++)
        if (pref[k] >= 0 && ((allowed >> pref[k]) & 1) && fu[pref[k]] >= e) reg = pref[k];
    if (reg < 0) {
        const int *ord = crosses ? ord_callee : ord_caller;
        /* callee-saved registers already saved come before new ones */
        for (int k = 0; k < 13 && reg < 0; k++) {
            int r = ord[k];
            if (fu[r] >= e && (!((O_CALLEE_MASK >> r) & 1) || ((used_callee >> r) & 1))) reg = r;
        }
        for (int k = 0; k < 13 && reg < 0; k++) if (fu[ord[k]] >= e) reg = ord[k];
    }
    if (reg >= 0) {
        iv[c].reg = reg;
        return 1;
    }
    /* free only for a while: the longest, split there */
    int best = -1;
    for (int k = 0; k < 13; k++) {
        int r = ord_caller[k];
        if (best < 0 || fu[r] > fu[best]) best = r;
    }
    for (int k = 0; k < 3; k++)
        if (pref[k] >= 0 && ((allowed >> pref[k]) & 1) && fu[pref[k]] >= fu[best]) best = pref[k];
    if (best < 0 || fu[best] <= s + 1) return 0;
    int sp = split_pos(s, fu[best]);
    if (sp < 0 || sp <= s) return 0;
    if (next_real(c, s) >= sp) return 0;      /* no use while it would hold the register */
    heap_push(split_at(c, sp));
    iv[c].reg = best;
    return 1;
}

/* interval a gives up its register at position s (it is not needed there):
 * it goes to memory after its last use before s, at the shallowest block
 * start, and competes again before its next use */
static void evict(int a, int s)
{
    int lu = last_use_before(a, s);
    /* used again in the loop around s (a loop's end comes first): stay in
     * that loop, or every iteration would pay for the trip to memory */
    {
        OIv *it = &iv[a];
        int lo2 = 0, hi2 = it->nu;
        while (lo2 < hi2) { int m = (lo2 + hi2) / 2; if (it->up[m] < s) lo2 = m + 1; else hi2 = m; }
        for (int q = lo2; q < it->nu; q++) {
            if (it->uk[q]) continue;
            int h = mhead[it->up[q] / 2];
            if (h >= 0 && h <= s) { if (h - 1 > lu) lu = h - 1; break; }
        }
    }
    int m;
    if (lu < istart(a)) m = a;
    else {
        int sp = split_pos(lu, s);
        if (sp < 0 || sp <= lu) sp = s & ~1;
        if (sp <= istart(a)) m = a;
        else if (sp >= iend(a)) return;
        else m = split_at(a, sp);
    }
    iv[m].reg = -1;
    requeue_after(m, s + 1);
}

static void blocked(int c)
{
    int nu[16], bp[16];
    uint32_t allowed = O_ALLOC_MASK;
    int s = istart(c), e = iend(c);
    for (int r = 0; r < 16; r++) { nu[r] = ((allowed >> r) & 1) ? INF : -1; bp[r] = INF; }
    for (int k = 0; k < nact; k++) {
        int a = active[k], r = iv[a].reg;
        int u = next_use(a, s);
        if (u < nu[r]) nu[r] = u;
    }
    for (int k = 0; k < ninact; k++) {
        int a = inactive[k], r = iv[a].reg;
        if (intersect_from(a, c, s) >= INF) continue;
        int u = next_use(a, s);
        if (u < nu[r]) nu[r] = u;
    }
    clobber_limits(c, bp);
    for (int r = 0; r < 16; r++) if (nu[r] >= 0 && bp[r] < nu[r]) nu[r] = bp[r];
    int reg = -1;
    for (int k = 0; k < 13; k++) {
        int r = ord_caller[k];
        if (reg < 0 || nu[r] > nu[reg]) reg = r;
    }
    int hv = of.vhint[iv[c].v];
    if (hv >= 0 && ((allowed >> hv) & 1) && nu[hv] >= nu[reg]) reg = hv;
    int first = next_real(c, s);
    if (reg < 0 || nu[reg] <= s || nu[reg] <= first) {
        /* everyone else needs a register sooner: c waits in memory */
        iv[c].reg = -1;
        requeue_after(c, s + 1);
        return;
    }
    iv[c].reg = reg;
    if (bp[reg] < e) {
        int sp = split_pos(s, bp[reg]);
        if (sp > s) heap_push(split_at(c, sp));
        else { iv[c].reg = -1; requeue_after(c, s + 1); return; }
    }
    /* the holders of reg give it up */
    int k2 = 0;
    for (int k = 0; k < nact; k++) {
        int a = active[k];
        if (iv[a].reg == reg) evict(a, s);
        else active[k2++] = a;
    }
    nact = k2;
    k2 = 0;
    for (int k = 0; k < ninact; k++) {
        int a = inactive[k];
        if (iv[a].reg == reg) {
            int q = intersect_from(a, c, s);
            if (q < INF) {
                int lu = last_use_before(a, q);
                int sp = -1;
                if (lu >= istart(a)) {
                    if (lu < s) lu = s;
                    sp = split_pos(lu, q);
                    if (sp < 0 || sp <= lu) sp = q & ~1;
                }
                int m;
                if (sp > istart(a) && sp > s) m = split_at(a, sp);
                else m = a;
                iv[m].reg = -1;
                requeue_after(m, q + 1 > s + 1 ? q + 1 : s + 1);
                if (m == a) continue;          /* all of it is in memory now */
            }
        }
        inactive[k2++] = a;
    }
    ninact = k2;
}

static void scan(void)
{
    heap = (int *)oalloc((uint32_t)(niv * 4 + 64) * 4);
    nheap = 0;
    for (int i = 0; i < niv; i++) if (iv[i].nr > 0) heap_push(i);
    /* every interval may be split at most once per use position: bounded */
    int cap = niv * 8 + 64;
    active = (int *)oalloc((uint32_t)cap * 4);
    inactive = (int *)oalloc((uint32_t)cap * 4);
    nact = 0;
    ninact = 0;
    used_callee = 0;
    int heapcap = niv * 4 + 64;
    while (nheap > 0) {
        if (niv * 4 + 64 > heapcap) {
            /* the heap grows with the splits */
            int nc = niv * 8 + 64;
            int *nh = (int *)oalloc((uint32_t)nc * 4);
            for (int i = 0; i < nheap; i++) nh[i] = heap[i];
            heap = nh;
            heapcap = nc;
        }
        int c = heap_pop();
        int pos = istart(c);
        int k2 = 0;
        for (int k = 0; k < nact; k++) {
            int a = active[k];
            if (iend(a) <= pos) continue;
            if (!covers(a, pos)) inactive[ninact++] = a;
            else active[k2++] = a;
        }
        nact = k2;
        k2 = 0;
        for (int k = 0; k < ninact; k++) {
            int a = inactive[k];
            if (iend(a) <= pos) continue;
            if (covers(a, pos)) active[nact++] = a;
            else inactive[k2++] = a;
        }
        ninact = k2;
        if (!try_free(c)) blocked(c);
        if (iv[c].reg >= 0) {
            if ((O_CALLEE_MASK >> iv[c].reg) & 1) used_callee |= 1u << iv[c].reg;
            active[nact++] = c;
        }
        if (nact + ninact + 4 >= cap) {
            int nc = cap * 2;
            int *na = (int *)oalloc((uint32_t)nc * 4), *ni = (int *)oalloc((uint32_t)nc * 4);
            for (int i = 0; i < nact; i++) na[i] = active[i];
            for (int i = 0; i < ninact; i++) ni[i] = inactive[i];
            active = na;
            inactive = ni;
            cap = nc;
        }
    }
}

/* ------------------------------------------------------------------ */
/* resolution */
static int piece_at(int v, int p)
{
    int r = -1;
    for (int i = vfirst[v]; i >= 0; i = iv[i].next) {
        if (istart(i) <= p) r = i;
        else break;
    }
    return r;
}

typedef struct { int dk, dv, sk, sv; } PM;

static OIns *make_pmov(PM *m, int n)
{
    OIns *x = onew_ins(I_PMOV);
    x->d = -1; x->a = -1; x->b = -1;
    x->pos = -1;
    x->args = (int *)oalloc((uint32_t)(4 * n + 1) * 4);
    for (int i = 0; i < n; i++) {
        x->args[4 * i] = m[i].dk; x->args[4 * i + 1] = m[i].dv;
        x->args[4 * i + 2] = m[i].sk; x->args[4 * i + 3] = m[i].sv;
    }
    x->nargs = n;
    return x;
}

static void loc_of(int piece, int *k, int *val)
{
    if (iv[piece].reg >= 0) { *k = 0; *val = iv[piece].reg; }
    else { *k = 1; *val = of.vslot[iv[piece].v]; }
}

static OIns **ins_at;
static int *blk_at;       /* the block holding each instruction (by position / 2) */
static int *isbstart;
static int *sdef;         /* the vreg is stored to its slot right at its definition */
static int *mdepth;       /* the shallowest loop depth of its register-to-memory moves */

static int is_store_move(PM *m) { return m->dk == 1 && m->sk == 0; }

/* one pass over the moves: dry = 1 only measures (mdepth), dry = 0 inserts */
static void resolve_pass(int dry)
{
    /* inside blocks: grouped by position */
    int *mpos = (int *)oalloc((uint32_t)(niv + 1) * 4);
    PM *mv = (PM *)oalloc((uint32_t)(niv + 1) * (uint32_t)sizeof(PM));
    int nm = 0;
    for (int i = 0; i < niv; i++) {
        OIv *it = &iv[i];
        if (it->prev < 0 || it->nr == 0) continue;
        int p = istart(i);
        if (p & 1) continue;
        if (isbstart[p / 2]) continue;
        int q = it->prev;
        if (!covers(q, p - 1)) continue;
        PM m;
        loc_of(i, &m.dk, &m.dv);
        loc_of(q, &m.sk, &m.sv);
        if (m.dk == m.sk && m.dv == m.sv) continue;
        int v = it->v;
        if (is_store_move(&m)) {
            if (dry) {
                int d = of.blk[blk_at[p / 2]].loop;
                if (d < mdepth[v]) mdepth[v] = d;
                continue;
            }
            if (sdef[v]) continue;
        }
        if (dry) continue;
        mpos[nm] = p;
        mv[nm] = m;
        nm++;
    }
    if (!dry) {
        for (int gap = nm / 2; gap > 0; gap /= 2)
            for (int i = gap; i < nm; i++) {
                int p = mpos[i];
                PM m = mv[i];
                int j = i;
                while (j >= gap && mpos[j - gap] > p) { mpos[j] = mpos[j - gap]; mv[j] = mv[j - gap]; j -= gap; }
                mpos[j] = p;
                mv[j] = m;
            }
        for (int i = 0; i < nm;) {
            int j = i;
            while (j < nm && mpos[j] == mpos[i]) j++;
            OIns *at = ins_at[mpos[i] / 2];
            OBlk *k = &of.blk[blk_at[mpos[i] / 2]];
            if (at) oins_before(k, at, make_pmov(mv + i, j - i));
            i = j;
        }
    }
    /* CFG edges */
    int norig = of.norder;
    int *ord2 = 0;
    int no2 = 0;
    if (!dry) ord2 = (int *)oalloc((uint32_t)(norig * 3 + 4) * 4);
    PM *em = (PM *)oalloc((uint32_t)(of.nv + 1) * (uint32_t)sizeof(PM));
    int *emv = (int *)oalloc((uint32_t)(of.nv + 1) * 4);
    int maxs = 4;
    for (int i = 0; i < norig; i++) {
        OIns *l = of.blk[of.order[i]].last;
        if (l && l->op == I_SWITCH && l->nargs + 2 > maxs) maxs = l->nargs + 2;
    }
    int *ss = (int *)oalloc((uint32_t)maxs * 4);
    for (int i = 0; i < norig; i++) {
        int pb = of.order[i];
        OBlk *P = &of.blk[pb];
        if (!dry) ord2[no2++] = pb;
        OIns *term = P->last;
        if (!term) continue;
        int ns = ins_succ(term, ss);
        int nd = 0;
        for (int a = 0; a < ns; a++) {
            int dup = 0;
            for (int b2 = 0; b2 < a; b2++) if (ss[b2] == ss[a]) dup = 1;
            if (!dup) ss[nd++] = ss[a];
        }
        for (int a = 0; a < nd; a++) {
            int sb = ss[a];
            OBlk *S = &of.blk[sb];
            int place;    /* 0: before P's jump, 1: at S's start, 2: a new block on the edge */
            if (nd == 1 && term->op == I_JMP) place = 0;
            else if (S->npred == 1) place = 1;
            else place = 2;
            int depth = place == 0 ? P->loop : place == 1 ? S->loop : (S->loop < P->loop ? S->loop : P->loop);
            int ne = 0;
            for (int w = 0; w < nwords; w++) {
                uint32_t bits = S->live_in[w];
                while (bits) {
                    int bit = 0;
                    while (!((bits >> bit) & 1)) bit++;
                    bits &= ~(1u << bit);
                    int v = w * 32 + bit;
                    if (vfirst[v] < 0) continue;
                    int pf = piece_at(v, term->pos + 1), pt = piece_at(v, S->start);
                    if (pf < 0 || pt < 0 || pf == pt) continue;
                    PM m;
                    loc_of(pt, &m.dk, &m.dv);
                    loc_of(pf, &m.sk, &m.sv);
                    if (m.dk == m.sk && m.dv == m.sv) continue;
                    if (is_store_move(&m)) {
                        if (dry) { if (depth < mdepth[v]) mdepth[v] = depth; continue; }
                        if (sdef[v]) continue;
                    }
                    if (dry) continue;
                    emv[ne] = v;
                    em[ne] = m;
                    ne++;
                }
            }
            if (!ne) continue;
            if (place == 0) {
                oins_before(P, term, make_pmov(em, ne));
            } else if (place == 1) {
                OIns *f = S->first;
                if (f) oins_before(S, f, make_pmov(em, ne));
                else oins_after(S, 0, make_pmov(em, ne));
            } else {
                int e = onew_block();
                P = &of.blk[pb];
                S = &of.blk[sb];
                OBlk *E = &of.blk[e];
                E->loop = depth;
                E->placed = no2;
                E->reach = 1;
                oins_after(E, 0, make_pmov(em, ne));
                OIns *j = onew_ins(I_JMP);
                j->d = -1; j->a = -1; j->b = -1;
                j->pos = -1;
                j->t = sb;
                oins_after(E, E->last, j);
                if (term->op == I_CBR || term->op == I_CALL) {
                    if (term->t == sb) term->t = e;
                    if (term->f == sb) term->f = e;
                } else if (term->op == I_SWITCH) {
                    for (int q = 0; q < term->nargs; q++) if (term->args[q] == sb) term->args[q] = e;
                } else if (term->op == I_JMP) {
                    term->t = e;
                }
                ord2[no2++] = e;
            }
        }
    }
    if (!dry) {
        of.order = ord2;
        of.norder = no2;
    }
}

static void resolve(void)
{
    /* spill slots */
    for (int v = 0; v < of.nv; v++) of.vslot[v] = -1;
    for (int i = 0; i < niv; i++)
        if (iv[i].reg < 0 && iv[i].nr > 0 && of.vslot[iv[i].v] < 0) of.vslot[iv[i].v] = onew_slot(8, 8);
    int npos = of.nins + 2;
    ins_at = (OIns **)oalloc((uint32_t)(npos + 1) * (uint32_t)sizeof(OIns *));
    blk_at = (int *)oalloc((uint32_t)(npos + 1) * 4);
    isbstart = (int *)oalloc((uint32_t)(npos + 1) * 4);
    for (int i = 0; i < npos + 1; i++) { ins_at[i] = 0; blk_at[i] = 0; isbstart[i] = 0; }
    for (int i = 0; i < of.norder; i++) {
        OBlk *k = &of.blk[of.order[i]];
        isbstart[k->start / 2] = 1;
        for (OIns *x = k->first; x; x = x->next)
            if (x->pos >= 0) { ins_at[x->pos / 2] = x; blk_at[x->pos / 2] = of.order[i]; }
    }
    sdef = (int *)oalloc((uint32_t)(of.nv + 1) * 4);
    mdepth = (int *)oalloc((uint32_t)(of.nv + 1) * 4);
    for (int v = 0; v < of.nv; v++) { sdef[v] = 0; mdepth[v] = 0x7FFFFFFF; }
    resolve_pass(1);
    /* a value defined once is stored once, at its definition, when that is
     * no deeper in loops than the stores the splits would need: the slot then
     * always holds it and leaving a register costs nothing */
    for (int v = 0; v < of.nv; v++) {
        if (vndef[v] != 1 || of.vslot[v] < 0 || mdepth[v] == 0x7FFFFFFF) continue;
        int pd = vdefpos[v];
        if (pd < 1) continue;
        OIns *x = ins_at[(pd - 1) / 2];
        if (!x || ins_is_term(x)) continue;
        OBlk *k = &of.blk[blk_at[(pd - 1) / 2]];
        if (k->loop > mdepth[v]) continue;
        sdef[v] = 1;
        int pc = piece_at(v, pd);
        if (pc < 0 || iv[pc].reg < 0) continue;     /* defined straight into the slot */
        PM m;
        m.dk = 1; m.dv = of.vslot[v]; m.sk = 0; m.sv = iv[pc].reg;
        oins_after(k, x, make_pmov(&m, 1));
    }
    resolve_pass(0);
}

/* the pieces for the emitter */
static void publish(void)
{
    of.npiece = niv;
    of.vpiece = vfirst;
    of.pstart = (int *)oalloc((uint32_t)(niv + 1) * 4);
    of.preg = (int *)oalloc((uint32_t)(niv + 1) * 4);
    of.pnext = (int *)oalloc((uint32_t)(niv + 1) * 4);
    for (int i = 0; i < niv; i++) {
        of.pstart[i] = iv[i].nr > 0 ? istart(i) : INF;
        of.preg[i] = iv[i].reg;
        of.pnext[i] = iv[i].next;
    }
}

/* hints from the instructions */
static const int argreg[6] = { O_RDI, O_RSI, O_RDX, O_RCX, O_R8, O_R9 };

static void hints(void)
{
    for (int i = 0; i < of.norder; i++) {
        OBlk *k = &of.blk[of.order[i]];
        for (OIns *x = k->first; x; x = x->next) {
            switch (x->op) {
            case I_PARAMS:
                for (int j = 0; j < x->nargs && j < 6; j++) of.vhint[x->args[j]] = argreg[j];
                break;
            case I_EHPAD:
                of.vhint[x->args[0]] = O_RAX;
                of.vhint[x->args[1]] = O_RDX;
                break;
            case I_CALL:
                for (int j = 0; j < x->nargs && j < 6; j++)
                    if (of.vhint[x->args[j]] < 0) of.vhint[x->args[j]] = argreg[j];
                if (x->d >= 0 && of.vhint[x->d] < 0) of.vhint[x->d] = O_RAX;
                break;
            case I_RET:
                if (x->a >= 0 && of.vhint[x->a] < 0) of.vhint[x->a] = O_RAX;
                break;
            case I_DIV:
                if (of.vhint[x->d] < 0) of.vhint[x->d] = (x->sub == D_SMOD || x->sub == D_UMOD) ? O_RDX : O_RAX;
                if (of.vhint[x->a] < 0) of.vhint[x->a] = O_RAX;
                break;
            case I_ALU:
                if (!x->bimm && x->b >= 0 && (x->sub == A_SHL || x->sub == A_SHR || x->sub == A_SAR ||
                    x->sub == A_ROL || x->sub == A_ROR) && of.vhint[x->b] < 0) of.vhint[x->b] = O_RCX;
                if (x->d >= 0 && x->a >= 0 && of.vpartner[x->d] < 0) of.vpartner[x->d] = x->a;
                break;
            case I_MOV: case I_EXT: case I_UN:
                if (x->d >= 0 && x->a >= 0 && of.vpartner[x->d] < 0) of.vpartner[x->d] = x->a;
                if (x->op == I_MOV && x->a >= 0 && x->d >= 0 && of.vpartner[x->a] < 0) of.vpartner[x->a] = x->d;
                break;
            default:
                break;
            }
        }
    }
}

static uint32_t asm_callee;

uint32_t oused_callee(void)
{
    uint32_t m = asm_callee;
    for (int i = 0; i < of.npiece; i++)
        if (of.preg[i] >= 0 && ((O_CALLEE_MASK >> of.preg[i]) & 1)) m |= 1u << of.preg[i];
    return m & O_CALLEE_MASK;
}

/* the emitter's view before instruction x: vloc of its operands at x */
static int *vcur;

void oloc_reset(void)
{
    vcur = (int *)oalloc((uint32_t)(of.nv + 1) * 4);
    for (int v = 0; v < of.nv; v++) { vcur[v] = of.vpiece[v]; of.vloc[v] = -1; }
}

static void loc_set(int v, int p)
{
    int c = vcur[v];
    if (c < 0) { of.vloc[v] = -1; return; }
    while (of.pnext[c] >= 0 && of.pstart[of.pnext[c]] <= p) c = of.pnext[c];
    vcur[v] = c;
    of.vloc[v] = of.preg[c];
}

void oloc_at(OIns *x)
{
    if (x->pos < 0) return;
    int buf[80];
    int n = ins_uses(x, buf);
    for (int k = 0; k < n; k++) loc_set(buf[k], x->pos);
    n = ins_defs(x, buf);
    for (int k = 0; k < n; k++) loc_set(buf[k], x->pos + 1);
}

int oregalloc(void)
{
    asm_callee = 0;
    for (int round = 0; round < 3; round++) {
        number();
        liveness();
        if (!dead_defs()) break;
    }
    number();
    liveness();
    for (int v = 0; v < of.nv; v++) { of.vloc[v] = -1; of.vslot[v] = -1; }
    hints();
    build_intervals();
    scan();
    resolve();
    publish();
    for (int i = 0; i < of.norder; i++) {
        OBlk *k = &of.blk[of.order[i]];
        for (OIns *x = k->first; x; x = x->next)
            if (x->op == I_ASM) asm_callee |= ins_clobbers(x) & O_CALLEE_MASK;
    }
    return 1;
}

/* the pieces, for the dump (opt_debug) */
static void rpr_n(long long v)
{
    char b[24];
    int k = 23;
    int neg = v < 0;
    unsigned long long u = neg ? 0 - (unsigned long long)v : (unsigned long long)v;
    b[k] = 0;
    do { b[--k] = (char)('0' + (int)(u % 10)); u /= 10; } while (u && k > 1);
    if (neg) b[--k] = '-';
    syscall_print(b + k);
}

void odump_ra(void)
{
    for (int v = 0; v < of.nv; v++) {
        if (vfirst[v] < 0) continue;
        syscall_print("  v"); rpr_n(v);
        if (sdef[v]) syscall_print(" (stored at def)");
        syscall_print(":");
        for (int i = vfirst[v]; i >= 0; i = iv[i].next) {
            syscall_print(" [");
            if (iv[i].nr > 0) { rpr_n(istart(i)); syscall_print(","); rpr_n(iend(i)); }
            syscall_print(") ");
            if (iv[i].reg >= 0) { syscall_print("r"); rpr_n(iv[i].reg); } else syscall_print("mem");
        }
        syscall_print("\n");
    }
}
