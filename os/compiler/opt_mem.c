/* opt_mem.c -- passes about widths and memory: redundant extensions, bytes combined into one load or
 * store, address arithmetic folded into loads and stores, small structs split into their members. */
#include "opt_pass.h"

/* ------------------------------------------------------------------ */
/* redundant extensions.  kb[v] bounds the bit length of v's low 32 bits
 * (what every 8/16-bit extension looks at), from all of v's definitions
 * (a fixpoint, so loop variables count too).  A zero extension from 8/16
 * bits of a value that already fits is a copy, and so is a sign extension
 * when the sign bit is known clear.  An extension whose result is only
 * stored in as many bytes (or extended again from as few bits) is a copy
 * too, and an extension of a load used nowhere else becomes the load's own
 * width and signedness. */
static int *kb;
static int bitlen32(long long k)
{
    unsigned int u = (unsigned int)k;
    int n = 0;
    while (u) { n++; u >>= 1; }
    return n;
}
static int kbv(int v) { return v < 0 || v >= of.nv ? 32 : kb[v]; }
static int kmax(int a, int b) { return a > b ? a : b; }
static int kmin(int a, int b) { return a < b ? a : b; }

static int kb_def(OIns *x)
{
    int ka = x->a >= 0 ? kbv(x->a) : 32;
    int kbb = x->bimm ? bitlen32(x->imm) : kbv(x->b);
    switch (x->op) {
    case I_LI: return bitlen32(x->imm);
    case I_MOV: return ka;
    case I_SETCC: return 1;
    case I_LOAD:
        if (x->sg) return 32;
        return x->w == 1 ? 8 : x->w == 2 ? 16 : 32;
    case I_EXT:
        switch (x->sub) {
        case X_U8: return kmin(8, ka);
        case X_U16: return kmin(16, ka);
        case X_S8: return ka <= 7 ? ka : 32;
        case X_S16: return ka <= 15 ? ka : 32;
        default: return ka;          /* to 64 bits: the low 32 are a's */
        }
    case I_ALU:
        switch (x->sub) {
        case A_AND: return kmin(ka, kbb);
        case A_OR: case A_XOR: return kmax(ka, kbb);
        case A_ADD: return kmin(32, kmax(ka, kbb) + 1);
        case A_MUL: return kmin(32, ka + kbb);
        case A_SHL:
            if (!x->bimm) return 32;
            if (x->imm >= 32) return 0;
            return kmin(32, ka + (int)x->imm);
        case A_SHR:
            if (x->w != 4) return 32;
            if (!x->bimm) return ka;
            return kmax(0, ka - (int)(x->imm & 31));
        case A_SAR:
            if (x->w != 4 || ka >= 32) return 32;
            if (!x->bimm) return ka;
            return kmax(0, ka - (int)(x->imm & 31));
        default: return 32;
        }
    case I_DIV:
        if (x->w != 4) return 32;
        if (x->sub == D_UDIV) return ka;
        if (x->sub == D_UMOD) return kmin(ka, kbb);
        return 32;
    case I_CMOV: return kmax(kbv(x->c), kbv(x->d));
    default: return 32;
    }
}

static int ext_bits(OIns *x)        /* the source bits of an 8/16-bit extension, else 0 */
{
    if (x->op != I_EXT) return 0;
    if (x->sub == X_U8 || x->sub == X_S8) return 8;
    if (x->sub == X_U16 || x->sub == X_S16) return 16;
    return 0;
}

int ext_elim(void)
{
    int nv = of.nv;
    if (nv <= 0) return 0;
    {
        int any = 0;
        for (int i = 0; i < of.norder && !any; i++)
            for (OIns *x = of.blk[of.order[i]].first; x && !any; x = x->next) if (ext_bits(x)) any = 1;
        if (!any) return 0;
    }
    kb = (int *)oalloc((uint32_t)nv * 4);
    int *dem = (int *)oalloc((uint32_t)nv * 4);
    for (int v = 0; v < nv; v++) {
        kb[v] = (entry_live[v >> 5] >> (v & 31)) & 1 ? 32 : 0;
        if (ndef[v] == 0) kb[v] = 32;
        dem[v] = 0;
    }
    int buf[80];
    int done = 0;
    for (int it = 0; it < 64 && !done; it++) {
        done = 1;
        for (int i = 0; i < of.norder; i++)
            for (OIns *x = of.blk[of.order[i]].first; x; x = x->next) {
                int n = ins_defs(x, buf);
                if (n == 0) continue;
                int k = (n == 1 && x->op != I_ASM && x->op != I_PARAMS && x->op != I_EHPAD) ? kb_def(x) : 32;
                for (int j = 0; j < n; j++) {
                    int v = buf[j];
                    if (v < 0 || v >= nv) continue;
                    /* a value still growing after three rounds (a loop's
                     * counter gains a bit a round) goes straight to 32 */
                    if (k > kb[v]) { kb[v] = it >= 3 ? 32 : k; done = 0; }
                }
            }
    }
    if (!done) return 0;
    int changed = 0;
    /* first the extensions that change no value: kb stays true */
    for (int i = 0; i < of.norder; i++)
        for (OIns *x = of.blk[of.order[i]].first; x; x = x->next) {
            int sb = ext_bits(x);
            if (!sb || x->a < 0 || x->a >= nv || x->d < 0 || x->d >= nv) continue;
            int sgn = x->sub == X_S8 || x->sub == X_S16;
            int copy = 0;
            if (kb[x->a] <= (sgn ? sb - 1 : sb)) copy = 1;
            else if (vsingle(x->a) && nuse[x->a] == 1 && sdef[x->a]->op == I_LOAD && !sdef[x->a]->vol &&
                     sdef[x->a]->w * 8 >= sb && sdef[x->a]->d == x->a) {
                OIns *l = sdef[x->a];
                l->w = sb / 8;
                l->sg = sgn;
                copy = 1;
            }
            if (copy) {
                x->op = I_MOV;
                x->sub = 0;
                x->w = 4;
                changed = 1;
            }
        }
    /* then the ones whose high bits nothing reads (the uses as they are now:
     * a use that was an extension above is a copy, which reads them all) */
    for (int i = 0; i < of.norder; i++)
        for (OIns *x = of.blk[of.order[i]].first; x; x = x->next) {
            int n = ins_uses(x, buf);
            for (int j = 0; j < n; j++) {
                int v = buf[j];
                if (v < 0 || v >= nv) continue;
                int d = 64;
                if (x->op == I_STORE && !x->bimm && x->a == v && x->m.base != v && x->m.index != v) d = x->w * 8;
                else if (ext_bits(x) && x->a == v) d = ext_bits(x);
                if (d > dem[v]) dem[v] = d;
            }
        }
    for (int i = 0; i < of.norder; i++)
        for (OIns *x = of.blk[of.order[i]].first; x; x = x->next) {
            int sb = ext_bits(x);
            if (!sb || x->a < 0 || x->a >= nv || x->d < 0 || x->d >= nv || dem[x->d] > sb) continue;
            x->op = I_MOV;
            x->sub = 0;
            x->w = 4;
            changed = 1;
        }
    return changed;
}

/* ------------------------------------------------------------------ */
/* bytes of one value.  b[0] | b[1] << 8 | b[2] << 16 | b[3] << 24 (get_le32;
 * get_be32 the other way round) becomes one load, plus a bswap for
 * big-endian; b[0] = v >> 24, b[1] = v >> 16, ... (put_be32) one store of
 * the swapped value; and constant bytes stored side by side one store. */
#define CB_MAX 8
static OIns *cb_ld[CB_MAX];
static int cb_sh[CB_MAX], cb_n;
static int cb_nv;                   /* vregs before this pass (the def/use counts cover those) */

static int cb_ok(int v) { return v >= 0 && v < cb_nv && vsingle(v); }

static int cb_width(int v)          /* the bits v's definition computes (32 or 64) */
{
    if (!cb_ok(v)) return 0;
    OIns *x = sdef[v];
    switch (x->op) {
    case I_ALU: case I_MOV: case I_LI: case I_UN: return x->w == 8 ? 64 : 32;
    case I_EXT: return x->sub == X_U32 || x->sub == X_S32 ? 64 : 32;
    case I_LOAD: return x->w == 8 ? 64 : 32;
    default: return 0;
    }
}

/* append v's byte-load terms (shifts within v); 0: v is no such tree */
static int cb_collect(int v, int depth)
{
    if (depth > 24 || !cb_ok(v)) return 0;
    OIns *x = sdef[v];
    int from = cb_n, lim;
    switch (x->op) {
    case I_LOAD:
        if (x->w != 1 || x->sg || x->vol || cb_n >= CB_MAX) return 0;
        cb_ld[cb_n] = x;
        cb_sh[cb_n] = 0;
        cb_n++;
        return 1;
    case I_MOV:
        if (x->w == 8 && cb_width(x->a) != 64) return 0;
        if (!cb_collect(x->a, depth + 1)) return 0;
        lim = x->w * 8;
        break;
    case I_EXT:
        if (x->sub != X_U8 && x->sub != X_U16 && x->sub != X_U32) return 0;
        if (!cb_collect(x->a, depth + 1)) return 0;
        lim = x->sub == X_U8 ? 8 : x->sub == X_U16 ? 16 : 32;
        break;
    case I_ALU:
        if (x->sub == A_OR && !x->bimm) {
            if (x->w == 8 && (cb_width(x->a) != 64 || cb_width(x->b) != 64)) return 0;
            if (!cb_collect(x->a, depth + 1) || !cb_collect(x->b, depth + 1)) return 0;
        } else if (x->sub == A_SHL && x->bimm && x->imm > 0 && x->imm < 64 && (x->imm & 7) == 0) {
            if (x->w == 8 && cb_width(x->a) != 64) return 0;
            if (!cb_collect(x->a, depth + 1)) return 0;
            for (int i = from; i < cb_n; i++) cb_sh[i] += (int)x->imm;
        } else return 0;
        lim = x->w * 8;
        break;
    default:
        return 0;
    }
    for (int i = from; i < cb_n; i++) if (cb_sh[i] + 8 > lim) return 0;
    return 1;
}

static int same_addr(OMem *a, OMem *b)
{
    return a->base == b->base && a->index == b->index && a->scale == b->scale && a->slot == b->slot &&
           a->sym == b->sym && a->str == b->str;
}

static int mem_barrier(OIns *y)     /* reads or writes memory, or more */
{
    switch (y->op) {
    case I_LOAD: case I_STORE: case I_CALL: case I_ASM: case I_COPY: case I_ZERO: case I_XADD: case I_PARAMS: case I_EHPAD:
        return 1;
    default:
        return 0;
    }
}

static int cb_loads(OBlk *k, OIns *x)
{
    if (x->op != I_ALU || x->sub != A_OR || x->bimm || x->d < 0) return 0;
    cb_n = 0;
    int W = x->w * 8;
    if (!cb_ok(x->d)) return 0;
    if (!cb_collect(x->d, 0)) return 0;
    int n = cb_n;
    if (!((W == 32 && (n == 2 || n == 4)) || (W == 64 && n == 8))) return 0;
    long long d0 = cb_ld[0]->m.disp;
    for (int i = 0; i < n; i++) {
        if (!same_addr(&cb_ld[i]->m, &cb_ld[0]->m)) return 0;
        if (cb_ld[i]->m.disp < d0) d0 = cb_ld[i]->m.disp;
    }
    int le = 1, be = 1;
    unsigned int seen = 0;
    for (int i = 0; i < n; i++) {
        long long o = cb_ld[i]->m.disp - d0;
        if (o >= n || (seen >> o) & 1) return 0;
        seen |= 1u << o;
        if (cb_sh[i] != 8 * o) le = 0;
        if (cb_sh[i] != 8 * (n - 1 - o)) be = 0;
    }
    if (!le && !be) return 0;
    /* every load in this block before x; nothing in between writes memory or
     * changes the address */
    int left = n;
    OIns *y;
    for (y = k->first; y && y != x; y = y->next) {
        if (left < n) {
            if (y->op != I_LOAD && mem_barrier(y)) return 0;
            if (y->op == I_LOAD && y->vol) return 0;
            if (defs_vreg(y, cb_ld[0]->m.base) || defs_vreg(y, cb_ld[0]->m.index)) return 0;
        }
        for (int i = 0; i < n; i++) if (cb_ld[i] == y) left--;
    }
    if (!y || left) return 0;
    OMem m = cb_ld[0]->m;
    m.disp = d0;
    int dv = x->d;
    if (le) {
        ins_reset(x, I_LOAD);
        x->d = dv;
        x->w = n;
        x->m = m;
        return 1;
    }
    OIns *l = onew_ins(I_LOAD);
    l->d = onew_vreg(n == 8 ? 8 : 4);
    l->w = n;
    l->m = m;
    oins_before(k, x, l);
    if (n == 2) {
        OIns *sw = onew_ins(I_UN);
        sw->sub = U_BSWAP;
        sw->w = 4;
        sw->a = l->d;
        sw->d = onew_vreg(4);
        oins_before(k, x, sw);
        ins_reset(x, I_ALU);
        x->sub = A_SHR;
        x->w = 4;
        x->a = sw->d;
        x->bimm = 1;
        x->imm = 16;
        x->d = dv;
        return 1;
    }
    ins_reset(x, I_UN);
    x->sub = U_BSWAP;
    x->w = n == 8 ? 8 : 4;
    x->a = l->d;
    x->d = dv;
    return 1;
}

/* the byte a STORE w=1 writes: byte *idx of vreg *src (or a constant) */
static int cb_byte(OIns *s, int *src, int *idx, long long *cv)
{
    if (s->bimm) { *src = -1; *cv = s->imm & 0xFF; return 1; }
    int v = s->a, j = 0;
    for (int depth = 0; depth < 24; depth++) {
        if (!cb_ok(v)) break;
        OIns *x = sdef[v];
        int w;
        if (x->op == I_MOV) w = x->w;
        else if (x->op == I_EXT) w = x->sub == X_U8 || x->sub == X_S8 ? 1 : x->sub == X_U16 || x->sub == X_S16 ? 2 : 4;
        else if (x->op == I_ALU && (x->sub == A_SHR || x->sub == A_SAR) && x->bimm && (x->imm & 7) == 0 && x->imm < 64) {
            if (j + (int)(x->imm / 8) >= x->w) return 0;
            j += (int)(x->imm / 8);
            w = x->w;
        } else break;
        if (j >= w) return 0;
        v = x->a;
    }
    if (v < 0) return 0;
    *src = v;
    *idx = j;
    return 1;
}

static int cb_stores(OBlk *k, OIns *f)
{
    if (f->op != I_STORE || f->w != 1 || f->vol) return 0;
    OIns *st[8];
    int src[8], idx[8];
    long long cv[8];
    for (int i = 0; i < 8; i++) st[i] = 0;
    st[0] = f;
    if (!cb_byte(f, &src[0], &idx[0], &cv[0])) return 0;
    for (OIns *y = f->next; y; y = y->next) {
        if (y->op == I_STORE && y->w == 1 && !y->vol && same_addr(&y->m, &f->m) &&
            y->m.disp > f->m.disp && y->m.disp < f->m.disp + 8 && !st[y->m.disp - f->m.disp]) {
            int o = (int)(y->m.disp - f->m.disp);
            if (!cb_byte(y, &src[o], &idx[o], &cv[o])) break;
            st[o] = y;
            continue;
        }
        if (mem_barrier(y) || ins_is_term(y)) break;
        if (defs_vreg(y, f->m.base) || defs_vreg(y, f->m.index)) break;
    }
    int len = 0;
    while (len < 8 && st[len]) len++;
    int use = len >= 8 ? 8 : len >= 4 ? 4 : len >= 2 ? 2 : 0;
    for (; use >= 2; use /= 2) {
        int allc = 1, le = 1, be = 1;
        for (int i = 0; i < use; i++) {
            if (src[i] >= 0) allc = 0;
            if (src[i] != src[0]) { le = 0; be = 0; }
            if (idx[i] != i) le = 0;
            if (idx[i] != use - 1 - i) be = 0;
        }
        if (allc) {
            long long v = 0;
            for (int i = use - 1; i >= 0; i--) v = v << 8 | cv[i];
            if (use == 8 && !fits32(v)) continue;
            if (use == 4 && v > 0x7FFFFFFF) v -= 0x100000000LL;
            if (use == 2 && v > 0x7FFF) v -= 0x10000;
            le = 1; be = 0;
        } else if (src[0] < 0) continue;
        if (!le && !be) continue;
        if (be && !allc && use == 2) continue;
        /* the combined store goes where the last of these is: the source
         * must not change between its byte computations and there */
        OIns *at = st[0];
        for (int i = 1; i < use; i++) {
            int after = 0;
            for (OIns *y = at; y; y = y->next) if (y == st[i]) { after = 1; break; }
            if (after) at = st[i];
        }
        if (!allc && !cb_ok(src[0])) {
            /* a source with several definitions: every byte computation in
             * this block, and no definition of the source from the first of
             * them to the combined store */
            int bad = 0;
            OIns *first = 0;
            for (int i = 0; i < use && !bad; i++) {
                OIns *rd = st[i];
                int v = st[i]->a;
                for (int depth = 0; depth < 24 && v != src[0]; depth++) {
                    if (!cb_ok(v) || sdefblk[v] != (int)(k - of.blk)) { bad = 1; break; }
                    rd = sdef[v];
                    v = rd->a;
                }
                if (v != src[0]) bad = 1;
                /* the earliest reader in block order */
                if (!bad && (!first || first == rd)) { if (!first) first = rd; }
                else if (!bad) {
                    for (OIns *y = k->first; y && y != first; y = y->next) if (y == rd) { first = rd; break; }
                }
            }
            if (bad || !first) continue;
            for (OIns *y = first->next; y && y != at; y = y->next) if (defs_vreg(y, src[0])) bad = 1;
            if (bad) continue;
        }
        OMem m = f->m;
        int a = allc ? -1 : src[0];
        if (be) {
            OIns *sw = onew_ins(I_UN);
            sw->sub = U_BSWAP;
            sw->w = use == 8 ? 8 : 4;
            sw->a = a;
            sw->d = onew_vreg(use == 8 ? 8 : 4);
            oins_before(k, at, sw);
            a = sw->d;
        }
        long long v = 0;
        if (allc) for (int i = use - 1; i >= 0; i--) v = v << 8 | cv[i];
        if (allc && use == 4 && v > 0x7FFFFFFF) v -= 0x100000000LL;
        if (allc && use == 2 && v > 0x7FFF) v -= 0x10000;
        for (int i = 0; i < use; i++) if (st[i] != at) ins_reset(st[i], I_NOP);
        ins_reset(at, I_STORE);
        at->w = use;
        at->m = m;
        if (allc) { at->bimm = 1; at->imm = v; }
        else at->a = a;
        return 1;
    }
    return 0;
}

int combine_bytes(void)
{
    int changed = 0;
    cb_nv = of.nv;
    for (int i = 0; i < of.norder; i++) {
        OBlk *k = &of.blk[of.order[i]];
        for (OIns *x = k->first; x; x = x->next) {
            if (cb_loads(k, x)) changed = 1;
            else if (cb_stores(k, x)) changed = 1;
        }
    }
    return changed;
}

/* ------------------------------------------------------------------ */
/* fold address arithmetic into loads and stores: t = LEA m; LOAD [t + d] */
int fold_addr(void)
{
    int changed = 0;
    for (int i = 0; i < of.norder; i++) {
        int b = of.order[i];
        for (OIns *x = of.blk[b].first; x; x = x->next) {
            if (!(x->op == I_LOAD || x->op == I_STORE || x->op == I_LEA || x->op == I_COPY || x->op == I_ZERO)) continue;
            /* [b + (i << k)] -> [b + i * 2^k] */
            if (x->m.index >= 0 && x->m.scale == 1 && vsingle(x->m.index)) {
                OIns *d = sdef[x->m.index];
                if (d->op == I_ALU && d->sub == A_SHL && d->w == 8 && d->bimm && d->imm >= 1 && d->imm <= 3 &&
                    d->a >= 0 && d->a != x->m.base) {
                    int ok = vsingle(d->a);
                    if (!ok && sdefblk[x->m.index] == b) {
                        for (OIns *y = d->next; y; y = y->next) {
                            if (y == x) { ok = 1; break; }
                            if (defs_vreg(y, d->a)) break;
                        }
                    }
                    if (ok) {
                        nuse[x->m.index]--;
                        x->m.index = d->a;
                        x->m.scale = 1 << (int)d->imm;
                        nuse[d->a]++;
                        changed = 1;
                    }
                }
            }
            int v = x->m.base;
            if (v < 0 || !vsingle(v)) continue;
            OIns *d = sdef[v];
            if (d->op == I_LEA) {
                OMem *s = &d->m;
                OMem *m = &x->m;
                /* LEA's operands must still hold their values at x: only in the same block,
                 * with no redefinition between (temps are single-def anyway) */
                int okv = 1;
                if (s->base >= 0 && !vsingle(s->base)) okv = 0;
                if (s->index >= 0 && !vsingle(s->index)) okv = 0;
                if (!okv) {
                    if (sdefblk[v] != b) continue;
                    int ok = 0;
                    for (OIns *y = d->next; y; y = y->next) {
                        if (y == x) { ok = 1; break; }
                        if ((s->base >= 0 && defs_vreg(y, s->base)) || (s->index >= 0 && defs_vreg(y, s->index))) break;
                    }
                    if (!ok) continue;
                }
                long long nd = m->disp + s->disp;
                if (!fits32(nd)) continue;
                int fixed_s = s->slot >= 0 || s->sym || s->str >= 0;
                if (m->index >= 0) {
                    /* [t + i*k]: t = LEA [b + d] (no index) */
                    if (s->index >= 0) continue;
                    if (fixed_s && s->base >= 0) continue;
                    OMem r = *s;
                    r.index = m->index;
                    r.scale = m->scale;
                    r.disp = nd;
                    *m = r;
                } else {
                    OMem r = *s;
                    r.disp = nd;
                    *m = r;
                }
                nuse[v]--;
                if (s->base >= 0) nuse[s->base]++;
                if (s->index >= 0) nuse[s->index]++;
                changed = 1;
                continue;
            }
            if (d->op == I_ALU && d->sub == A_ADD && d->w == 8) {
                OMem *m = &x->m;
                if (d->bimm) {
                    long long nd = m->disp + d->imm;
                    if (!fits32(nd)) continue;
                    int a = d->a;
                    if (!vsingle(a)) {
                        if (sdefblk[v] != b) continue;
                        int ok = 0;
                        for (OIns *y = d->next; y; y = y->next) {
                            if (y == x) { ok = 1; break; }
                            if (defs_vreg(y, a)) break;
                        }
                        if (!ok) continue;
                    }
                    m->base = a;
                    m->disp = nd;
                    nuse[v]--;
                    nuse[a]++;
                    changed = 1;
                } else if (m->index < 0 && d->b >= 0) {
                    int a = d->a, bb = d->b;
                    int okv = vsingle(a) && vsingle(bb);
                    if (!okv) {
                        if (sdefblk[v] != b) continue;
                        int ok = 0;
                        for (OIns *y = d->next; y; y = y->next) {
                            if (y == x) { ok = 1; break; }
                            if (defs_vreg(y, a) || defs_vreg(y, bb)) break;
                        }
                        if (!ok) continue;
                    }
                    if (x->m.slot >= 0 || x->m.sym || x->m.str >= 0) continue;
                    m->base = a;
                    m->index = bb;
                    m->scale = 1;
                    nuse[v]--;
                    nuse[a]++;
                    nuse[bb]++;
                    changed = 1;
                }
            }
        }
    }
    return changed;
}

/* ------------------------------------------------------------------ */
/* ------------------------------------------------------------------ */
/* scalar replacement: a frame slot (a local struct or array, or a local
 * whose address was taken by an inlined callee) whose every access is a
 * plain load or store at a constant offset becomes one vreg per field */
#define SRA_MAXF 16

void ins_reset(OIns *x, int op)
{
    x->op = op;
    x->d = -1; x->a = -1; x->b = -1;
    x->bimm = 0; x->imm = 0;
    x->sub = 0;
    x->vol = 0;
    omem_clear(&x->m);
}

int sra(void)
{
    int ns = of.nslot;
    if (ns <= 0) return 0;
    int *bad = (int *)oalloc((uint32_t)ns * 4);
    int *nf = (int *)oalloc((uint32_t)ns * 4);
    int *fo = (int *)oalloc((uint32_t)ns * SRA_MAXF * 4);   /* field offset */
    int *fw = (int *)oalloc((uint32_t)ns * SRA_MAXF * 4);   /* field width */
    int *fv = (int *)oalloc((uint32_t)ns * SRA_MAXF * 4);   /* field vreg */
    int *used = (int *)oalloc((uint32_t)ns * 4);
    int any = 0;
    for (int k = 0; k < ns; k++) { bad[k] = of.slot[k].fixed || of.slot[k].size > 256; nf[k] = 0; used[k] = 0; }
    for (int i = 0; i < of.norder; i++)
        for (OIns *x = of.blk[of.order[i]].first; x; x = x->next) {
            int k = x->m.slot;
            if (k < 0 || k >= ns || bad[k]) continue;
            used[k] = 1;
            OMem *m = &x->m;
            if (m->base >= 0 || m->index >= 0 || m->sym || m->str >= 0 || x->vol) { bad[k] = 1; continue; }
            if (x->op == I_ZERO) continue;
            if (x->op != I_LOAD && x->op != I_STORE) { bad[k] = 1; continue; }
            int w = x->w;
            long long o = m->disp;
            if (o < 0 || o + w > (long long)of.slot[k].size) { bad[k] = 1; continue; }
            int j, found = 0;
            for (j = 0; j < nf[k]; j++) {
                int fo2 = fo[k * SRA_MAXF + j], fw2 = fw[k * SRA_MAXF + j];
                if (fo2 == (int)o && fw2 == w) { found = 1; break; }
                if ((int)o < fo2 + fw2 && fo2 < (int)o + w) { bad[k] = 1; break; }
            }
            if (bad[k] || found) continue;
            if (nf[k] >= SRA_MAXF) { bad[k] = 1; continue; }
            fo[k * SRA_MAXF + nf[k]] = (int)o;
            fw[k * SRA_MAXF + nf[k]] = w;
            nf[k]++;
        }
    /* a zeroing must cover whole fields */
    for (int i = 0; i < of.norder; i++)
        for (OIns *x = of.blk[of.order[i]].first; x; x = x->next) {
            int k = x->m.slot;
            if (x->op != I_ZERO || k < 0 || k >= ns || bad[k]) continue;
            long long lo = x->m.disp, hi = x->m.disp + x->imm;
            for (int j = 0; j < nf[k]; j++) {
                int o = fo[k * SRA_MAXF + j], w = fw[k * SRA_MAXF + j];
                int inside = o >= lo && o + w <= hi, outside = o + w <= lo || o >= hi;
                if (!inside && !outside) bad[k] = 1;
            }
        }
    for (int k = 0; k < ns; k++) {
        if (bad[k] || !used[k]) { bad[k] = 1; continue; }
        for (int j = 0; j < nf[k]; j++) {
            int v = onew_vreg(fw[k * SRA_MAXF + j] == 8 ? 8 : 4);
            of.vmulti[v] = 1;
            fv[k * SRA_MAXF + j] = v;
        }
        any = 1;
    }
    if (!any) return 0;
    for (int i = 0; i < of.norder; i++) {
        OBlk *bk = &of.blk[of.order[i]];
        for (OIns *x = bk->first; x; x = x->next) {
            int k = x->m.slot;
            if (k < 0 || k >= ns || bad[k]) continue;
            if (x->op == I_ZERO) {
                long long lo = x->m.disp, hi = x->m.disp + x->imm;
                OIns *at = x;
                for (int j = 0; j < nf[k]; j++) {
                    int o = fo[k * SRA_MAXF + j];
                    if (o < lo || o >= hi) continue;
                    int v = fv[k * SRA_MAXF + j];
                    OIns *z = onew_ins(I_LI);
                    z->d = v;
                    z->w = of.vsize[v];
                    z->imm = 0;
                    oins_after(bk, at, z);
                    at = z;
                }
                ins_reset(x, I_NOP);
                continue;
            }
            int j = 0;
            while (j < nf[k] && !(fo[k * SRA_MAXF + j] == (int)x->m.disp && fw[k * SRA_MAXF + j] == x->w)) j++;
            if (j >= nf[k]) { ofail(0, "scalar replacement"); return 0; }
            int v = fv[k * SRA_MAXF + j];
            int w = x->w;
            if (x->op == I_STORE) {
                int a = x->a, bimm = x->bimm;
                long long imm = x->imm;
                if (bimm) {
                    ins_reset(x, I_LI);
                    x->d = v;
                    x->w = of.vsize[v];
                    if (w == 1) imm &= 0xFF;
                    else if (w == 2) imm &= 0xFFFF;
                    else if (w == 4) imm &= 0xFFFFFFFFll;
                    x->imm = imm;
                } else {
                    ins_reset(x, I_MOV);
                    x->d = v;
                    x->a = a;
                    x->w = of.vsize[v];
                }
            } else {
                int d = x->d, sg = x->sg;
                if (w == 1 || w == 2) {
                    ins_reset(x, I_EXT);
                    x->sub = w == 1 ? (sg ? X_S8 : X_U8) : (sg ? X_S16 : X_U16);
                    x->d = d;
                    x->a = v;
                    x->w = 4;
                } else {
                    ins_reset(x, I_MOV);
                    x->d = d;
                    x->a = v;
                    x->w = w;
                }
            }
        }
    }
    return 1;
}
