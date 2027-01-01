/* opt_ir.c -- building the optimizer's IR: its memory, instructions, blocks, values known while
 * lowering, multiplication and division by constants. */
#include "opt_lower.h"

/* ------------------------------------------------------------------ */
/* the arena: chunks reused by every function */
typedef struct OChunk OChunk;
struct OChunk {
    OChunk  *next;
    uint8_t *data;
    uint32_t size, used;
};
static OChunk *ochunks, *ocur;

void *oalloc(uint32_t n)
{
    n = (n + 15u) & ~15u;
    for (;;) {
        if (ocur && ocur->size - ocur->used >= n) {
            uint8_t *p = ocur->data + ocur->used;
            ocur->used += n;
            uint64_t *q = (uint64_t *)p;
            for (uint32_t i = 0; i < n / 8; i++) q[i] = 0;
            return p;
        }
        if (ocur && ocur->next) { ocur = ocur->next; ocur->used = 0; continue; }
        uint32_t sz = 1u << 20;
        while (sz < n + 16) sz *= 2;
        OChunk *c = (OChunk *)heap_alloc((uint32_t)sizeof(OChunk));
        uint8_t *raw = (uint8_t *)heap_alloc(sz + 16);
        if (!c || !raw) return 0;
        c->data = (uint8_t *)(((unsigned long)raw + 15ul) & ~15ul);
        c->size = sz;
        c->used = 0;
        c->next = 0;
        if (ocur) ocur->next = c; else ochunks = c;
        ocur = c;
    }
}

void oarena_reset(void)
{
    ocur = ochunks;
    if (ocur) ocur->used = 0;
}

void ofail(Node *n, const char *why)
{
    if (!ofailed) {
        ofailed = 1;
        ofail_why = why;
    }
    (void)n;
}

/* ------------------------------------------------------------------ */
/* IR building blocks */
void omem_clear(OMem *m)
{
    m->base = -1;
    m->index = -1;
    m->scale = 1;
    m->slot = -1;
    m->sym = 0;
    m->str = -1;
    m->disp = 0;
}

static int *grow_ints(int *old, int n, int cap)
{
    int *nd = (int *)oalloc((uint32_t)cap * 4);
    for (int i = 0; i < n; i++) nd[i] = old[i];
    return nd;
}

OIns **ovdef;     /* lowering: the single definition of a temporary, else 0 */

int onew_vreg(int size)
{
    if (of.nv >= of.vcap) {
        int nc = of.vcap ? of.vcap * 2 : 256;
        of.vmulti = grow_ints(of.vmulti, of.nv, nc);
        of.vloc = grow_ints(of.vloc, of.nv, nc);
        of.vslot = grow_ints(of.vslot, of.nv, nc);
        of.vhint = grow_ints(of.vhint, of.nv, nc);
        of.vpartner = grow_ints(of.vpartner, of.nv, nc);
        of.vsize = grow_ints(of.vsize, of.nv, nc);
        OIns **nd = (OIns **)oalloc((uint32_t)nc * (uint32_t)sizeof(OIns *));
        for (int i = 0; i < of.nv; i++) nd[i] = ovdef[i];
        ovdef = nd;
        of.vcap = nc;
    }
    int v = of.nv++;
    of.vmulti[v] = 0;
    of.vloc[v] = -1;
    of.vslot[v] = -1;
    of.vhint[v] = -1;
    of.vpartner[v] = -1;
    of.vsize[v] = size;
    ovdef[v] = 0;
    return v;
}

int cur_loop;      /* loop depth of the code being lowered */

int onew_block(void)
{
    if (of.nblk >= of.blkcap) {
        int nc = of.blkcap ? of.blkcap * 2 : 64;
        OBlk *nd = (OBlk *)oalloc((uint32_t)nc * (uint32_t)sizeof(OBlk));
        for (int i = 0; i < of.nblk; i++) nd[i] = of.blk[i];
        of.blk = nd;
        of.blkcap = nc;
    }
    int b = of.nblk++;
    OBlk *k = &of.blk[b];
    k->first = 0;
    k->last = 0;
    k->loop = cur_loop;
    k->placed = -1;
    k->reach = 0;
    k->preds = 0;
    k->npred = 0;
    k->predcap = 0;
    return b;
}

int onew_slot(uint32_t size, uint32_t align)
{
    if (of.nslot >= of.slotcap) {
        int nc = of.slotcap ? of.slotcap * 2 : 32;
        OSlot *nd = (OSlot *)oalloc((uint32_t)nc * (uint32_t)sizeof(OSlot));
        for (int i = 0; i < of.nslot; i++) nd[i] = of.slot[i];
        of.slot = nd;
        of.slotcap = nc;
    }
    int s = of.nslot++;
    if (size == 0) size = 1;
    if (align == 0) align = 1;
    of.slot[s].size = size;
    of.slot[s].align = align;
    of.slot[s].fixed = 0;
    of.slot[s].off = 0;
    return s;
}

int opt_dline;
const char *opt_dfile;

OIns *onew_ins(int op)
{
    OIns *i = (OIns *)oalloc((uint32_t)sizeof(OIns));
    i->op = op;
    i->dline = opt_dline;
    i->dfile = opt_dfile;
    i->d = -1;
    i->a = -1;
    i->b = -1;
    i->c = -1;
    i->t = -1;
    i->f = -1;
    omem_clear(&i->m);
    return i;
}

void oins_after(OBlk *b, OIns *after, OIns *ins)
{
    if (!after) {
        ins->prev = 0;
        ins->next = b->first;
        if (b->first) b->first->prev = ins; else b->last = ins;
        b->first = ins;
        return;
    }
    ins->prev = after;
    ins->next = after->next;
    if (after->next) after->next->prev = ins; else b->last = ins;
    after->next = ins;
}

void oins_before(OBlk *b, OIns *before, OIns *ins)
{
    if (!before) {
        ins->next = 0;
        ins->prev = b->last;
        if (b->last) b->last->next = ins; else b->first = ins;
        b->last = ins;
        return;
    }
    oins_after(b, before->prev, ins);
}

void oins_remove(OBlk *b, OIns *ins)
{
    if (ins->prev) ins->prev->next = ins->next; else b->first = ins->next;
    if (ins->next) ins->next->prev = ins->prev; else b->last = ins->prev;
    ins->next = 0;
    ins->prev = 0;
}

/* ------------------------------------------------------------------ */
/* the current block */
int cur = -1;

int is_terminated(int b)
{
    OIns *l = of.blk[b].last;
    return l && ins_is_term(l);
}

static void place_block(int b)
{
    if (of.blk[b].placed >= 0) return;
    of.blk[b].placed = of.norder;
    of.order[of.norder++] = b;
}

static void ensure_order_cap(void)
{
    static int ordcap;
    if (!of.order || of.norder + 2 >= ordcap) {
        int nc = ordcap > 0 && of.order ? ordcap * 2 : 256;
        int *nd = (int *)oalloc((uint32_t)nc * 4);
        for (int i = 0; i < of.norder; i++) nd[i] = of.order[i];
        of.order = nd;
        ordcap = nc;
    }
}

OIns *emit(int op)
{
    if (cur < 0 || is_terminated(cur)) {
        cur = onew_block();
        ensure_order_cap();
        place_block(cur);
    }
    OIns *i = onew_ins(op);
    oins_before(&of.blk[cur], 0, i);
    return i;
}

void jmp(int b)
{
    if (cur >= 0 && !is_terminated(cur)) {
        OIns *i = emit(I_JMP);
        i->t = b;
    }
}

/* continue lowering in block b (falling through from the current one) */
void start(int b)
{
    jmp(b);
    cur = b;
    ensure_order_cap();
    place_block(b);
}

/* ------------------------------------------------------------------ */
/* types */
int wid(Type *t) { return tsize(t) == 8 ? 8 : 4; }
int is_scalar_t(Type *t) { return t && (cc64_is_int(t) || t->kind == T_ptr); }

long long norm(long long v, int w)
{
    if (w == 4) return (long long)(int)v;
    return v;
}

/* ------------------------------------------------------------------ */
/* constants known at lowering time */
int vconst(int v, long long *out)
{
    if (v < 0 || !ovdef[v] || ovdef[v]->op != I_LI) return 0;
    *out = ovdef[v]->imm;
    return 1;
}

OIns *def_temp(int op, int size)
{
    OIns *i = emit(op);
    i->d = onew_vreg(size);
    ovdef[i->d] = i;
    return i;
}

int li(long long v, int w)
{
    OIns *i = def_temp(I_LI, w);
    i->w = w;
    i->imm = norm(v, w);
    return i->d;
}

static long long fold_ext(int sub, long long v)
{
    switch (sub) {
    case X_S8: return (long long)(signed char)v;
    case X_U8: return (long long)(unsigned char)v;
    case X_S16: return (long long)(short)v;
    case X_U16: return (long long)(unsigned short)v;
    case X_S32: return (long long)(int)v;
    case X_U32: return (long long)(unsigned int)v;
    }
    return v;
}

int ext(int sub, int v)
{
    long long c;
    if (vconst(v, &c)) return li(fold_ext(sub, c), (sub == X_S32 || sub == X_U32) ? 8 : 4);
    OIns *d = v >= 0 ? ovdef[v] : 0;
    if (d) {
        if (d->op == I_EXT && d->sub == sub) return v;
        if (d->op == I_LOAD) {
            if ((sub == X_S8 && d->w == 1 && d->sg) || (sub == X_U8 && d->w == 1 && !d->sg)) return v;
            if ((sub == X_S16 && d->w == 2 && d->sg) || (sub == X_U16 && d->w == 2 && !d->sg)) return v;
            if (sub == X_S16 && d->w == 1) return v;                 /* a char already fits */
            if (sub == X_U16 && d->w == 1 && !d->sg) return v;
        }
        if (d->op == I_EXT && (sub == X_S16 && (d->sub == X_S8 || d->sub == X_U8))) return v;
        if (d->op == I_EXT && (sub == X_U16 && d->sub == X_U8)) return v;
    }
    OIns *i = def_temp(I_EXT, (sub == X_S32 || sub == X_U32) ? 8 : 4);
    i->sub = sub;
    i->a = v;
    i->w = (sub == X_S32 || sub == X_U32) ? 8 : 4;
    return i->d;
}

/* the -O0 conversion rules (x64_enc.c cast()) */
int lcast(int v, Type *from, Type *to)
{
    if (!from || !to || to->kind == T_void) return v;
    if (is_aggr(from) || to->kind == T_struct) return v;
    uint32_t fs = tsize(from), ts = tsize(to);
    int sg = cc64_is_signed(to);
    if (ts == 1) return ext(sg ? X_S8 : X_U8, v);
    if (ts == 2) return ext(sg ? X_S16 : X_U16, v);
    if (ts == 8 && fs < 8) return ext(cc64_is_signed(from) ? X_S32 : X_U32, v);
    return v;
}

static int is_pow2(long long v) { return v > 0 && (v & (v - 1)) == 0; }
static int log2i(long long v) { int k = 0; while (v > 1) { v >>= 1; k++; } return k; }

long long fold_alu(int sub, int w, long long x, long long y)
{
    unsigned long long ux = (unsigned long long)x, uy = (unsigned long long)y, r = 0;
    int cnt = (int)(uy & (unsigned long long)(w == 8 ? 63 : 31));
    if (w == 4) { ux &= 0xFFFFFFFFull; uy &= 0xFFFFFFFFull; }
    switch (sub) {
    case A_ADD: r = ux + uy; break;
    case A_SUB: r = ux - uy; break;
    case A_AND: r = ux & uy; break;
    case A_OR: r = ux | uy; break;
    case A_XOR: r = ux ^ uy; break;
    case A_MUL: r = ux * uy; break;
    case A_SHL: r = ux << cnt; break;
    case A_SHR: r = ux >> cnt; break;
    case A_SAR:
        if (w == 4) r = (unsigned long long)(long long)((int)(unsigned int)ux >> cnt);
        else r = (unsigned long long)((long long)ux >> cnt);
        break;
    case A_ROL:
        if (w == 4) r = cnt ? ((ux << cnt) | (ux >> (32 - cnt))) : ux;
        else r = cnt ? ((ux << cnt) | (ux >> (64 - cnt))) : ux;
        break;
    case A_ROR:
        if (w == 4) r = cnt ? ((ux >> cnt) | (ux << (32 - cnt))) : ux;
        else r = cnt ? ((ux >> cnt) | (ux << (64 - cnt))) : ux;
        break;
    }
    return norm((long long)r, w);
}

static int commutative(int sub)
{
    return sub == A_ADD || sub == A_AND || sub == A_OR || sub == A_XOR || sub == A_MUL;
}

/* d = a sub b, folding and simplifying */
int alu(int sub, int w, int a, int b)
{
    long long ca, cb;
    int ka = vconst(a, &ca), kb = vconst(b, &cb);
    if (ka && kb) return li(fold_alu(sub, w, ca, cb), w);
    if (ka && !kb && commutative(sub)) {
        int t = a; a = b; b = t;
        long long tc = ca; ca = cb; cb = tc;
        ka = 0; kb = 1;
    }
    if (kb) {
        cb = norm(cb, w);
        if (sub == A_SHL || sub == A_SHR || sub == A_SAR || sub == A_ROL || sub == A_ROR)
            cb &= (w == 8 ? 63 : 31);
        if (cb == 0 && (sub == A_ADD || sub == A_SUB || sub == A_OR || sub == A_XOR || sub == A_SHL ||
                        sub == A_SHR || sub == A_SAR || sub == A_ROL || sub == A_ROR)) return a;
        if (cb == 0 && (sub == A_AND || sub == A_MUL)) return li(0, w);
        if (cb == 1 && sub == A_MUL) return a;
        if (cb == -1 && sub == A_AND) return a;
        if (sub == A_MUL && is_pow2(cb)) { sub = A_SHL; cb = log2i(cb); }
        if (sub == A_SUB && cb != (-2147483647LL - 1)) { sub = A_ADD; cb = -cb; }
        if (fits32(cb)) {
            OIns *i = def_temp(I_ALU, w);
            i->sub = sub;
            i->w = w;
            i->a = a;
            i->bimm = 1;
            i->imm = cb;
            return i->d;
        }
        b = li(cb, w);
    }
    OIns *i = def_temp(I_ALU, w);
    i->sub = sub;
    i->w = w;
    i->a = a;
    i->b = b;
    return i->d;
}

/* ---- division by a constant (Hacker's Delight, chapter 10) ----
 * 32-bit operands only: the 64-bit registers hold the exact product. */
static int magic_s32(uint32_t d, uint32_t *mag, int *shift)
{
    /* 2 <= d < 2^31 */
    uint32_t two31 = 0x80000000u;
    uint32_t ad = d, t = two31, anc = t - 1 - t % ad;
    int p = 31;
    uint32_t q1 = two31 / anc, r1 = two31 - q1 * anc;
    uint32_t q2 = two31 / ad, r2 = two31 - q2 * ad;
    uint32_t delta;
    do {
        p = p + 1;
        q1 = 2 * q1; r1 = 2 * r1;
        if (r1 >= anc) { q1 = q1 + 1; r1 = r1 - anc; }
        q2 = 2 * q2; r2 = 2 * r2;
        if (r2 >= ad) { q2 = q2 + 1; r2 = r2 - ad; }
        delta = ad - r2;
    } while (q1 < delta || (q1 == delta && r1 == 0));
    *mag = q2 + 1;
    *shift = p - 32;
    return 1;
}

static int magic_u32(uint32_t d, uint32_t *mag, int *shift, int *add)
{
    /* 1 < d, not a power of two */
    int p = 31;
    uint32_t p32 = 0, q = 0x7FFFFFFFu / d, r = 0x7FFFFFFFu - q * d, delta;
    *add = 0;
    do {
        p = p + 1;
        if (p == 32) p32 = 1; else p32 = 2 * p32;
        if (r + 1 >= d - r) {
            if (q >= 0x7FFFFFFFu) *add = 1;
            q = 2 * q + 1;
            r = 2 * r + 1 - d;
        } else {
            if (q >= 0x80000000u) *add = 1;
            q = 2 * q;
            r = 2 * r + 1;
        }
        delta = d - 1 - r;
    } while (p < 64 && p32 < delta);
    *mag = q + 1;
    *shift = p - 32;
    return 1;
}

/* x / d for a constant d (32-bit), or -1 when it does not apply */
static int div_const32(int sg, int x, long long cd)
{
    if (sg) {
        if (cd < 2 || cd > 0x7FFFFFFFLL) return -1;
        uint32_t m;
        int s;
        magic_s32((uint32_t)cd, &m, &s);
        /* q = (sext(x) * m) >> (32 + s), plus one when x < 0 (rounding toward zero) */
        int x64 = ext(X_S32, x);
        int pr = alu(A_MUL, 8, x64, li((long long)m, 8));
        int q = alu(A_SAR, 8, pr, li(32 + s, 4));
        int sb = alu(A_SHR, 4, x, li(31, 4));
        return alu(A_ADD, 4, q, sb);
    }
    if (cd < 2 || cd > 0xFFFFFFFFLL) return -1;
    uint32_t m;
    int s, add;
    magic_u32((uint32_t)cd, &m, &s, &add);
    int x64 = ext(X_U32, x);
    int pr = alu(A_MUL, 8, x64, li((long long)m, 8));
    if (!add) return alu(A_SHR, 8, pr, li(32 + s, 4));
    /* the multiplier has 33 bits: t = mulhi; q = (((x - t) >> 1) + t) >> (s - 1) */
    int t = alu(A_SHR, 8, pr, li(32, 4));
    int u = alu(A_SUB, 4, x, t);
    u = alu(A_SHR, 4, u, li(1, 4));
    u = alu(A_ADD, 4, u, t);
    return s > 1 ? alu(A_SHR, 4, u, li(s - 1, 4)) : u;
}

int div_op(int sub, int w, int a, int b)
{
    long long ca, cb;
    if (vconst(a, &ca) && vconst(b, &cb) && cb != 0) {
        unsigned long long r;
        if (sub == D_UDIV || sub == D_UMOD) {
            unsigned long long ua = (unsigned long long)ca, ub = (unsigned long long)cb, rem = 0;
            if (w == 4) { ua &= 0xFFFFFFFFull; ub &= 0xFFFFFFFFull; }
            unsigned long long q = cc64_udiv(ua, ub, &rem);
            r = sub == D_UDIV ? q : rem;
            return li(norm((long long)r, w), w);
        }
        long long sa = w == 4 ? (long long)(int)ca : ca, sb = w == 4 ? (long long)(int)cb : cb;
        long long minv = w == 4 ? -2147483647LL - 1 : -9223372036854775807LL - 1;
        if (!(sa == minv && sb == -1)) {
            int neg = (sa < 0) != (sb < 0);
            unsigned long long ua = sa < 0 ? 0 - (unsigned long long)sa : (unsigned long long)sa;
            unsigned long long ub = sb < 0 ? 0 - (unsigned long long)sb : (unsigned long long)sb;
            unsigned long long rem = 0;
            unsigned long long q = cc64_udiv(ua, ub, &rem);
            long long res;
            if (sub == D_SDIV) res = neg ? (long long)(0 - q) : (long long)q;
            else res = sa < 0 ? (long long)(0 - rem) : (long long)rem;
            return li(norm(res, w), w);
        }
    }
    if (vconst(b, &cb)) {
        cb = norm(cb, w);
        if (cb == 1 && (sub == D_UDIV || sub == D_SDIV)) return a;
        if ((sub == D_UDIV || sub == D_UMOD) && (w == 8 ? (cb != 0) : ((unsigned long long)cb & 0xFFFFFFFFull) != 0)) {
            unsigned long long ub = w == 4 ? ((unsigned long long)cb & 0xFFFFFFFFull) : (unsigned long long)cb;
            if (ub && (ub & (ub - 1)) == 0) {
                int k = 0;
                while ((1ull << k) != ub) k++;
                if (sub == D_UDIV) return alu(A_SHR, w, a, li(k, 4));
                return alu(A_AND, w, a, li((long long)(ub - 1), w));
            }
        }
        if ((sub == D_SDIV || sub == D_SMOD) && cb > 1 && (cb & (cb - 1)) == 0) {
            /* signed x / 2^k rounds toward zero: add 2^k - 1 to negative x first */
            int k = 0;
            while ((1LL << k) != cb) k++;
            int bits = w * 8;
            int sgn = alu(A_SAR, w, a, li(bits - 1, 4));
            int bias = alu(A_SHR, w, sgn, li(bits - k, 4));
            if (k == 1) bias = alu(A_SHR, w, a, li(bits - 1, 4));
            int t = alu(A_ADD, w, a, bias);
            if (sub == D_SDIV) return alu(A_SAR, w, t, li(k, 4));
            int r = alu(A_AND, w, t, li(-cb, w));
            return alu(A_SUB, w, a, r);
        }
        if (w == 4 && cb > 1 && (cb & (cb - 1)) != 0) {
            int sg = sub == D_SDIV || sub == D_SMOD;
            long long d = sg ? (long long)(int)cb : (long long)(uint32_t)cb;
            int q = div_const32(sg, a, d);
            if (q >= 0) {
                if (sub == D_SDIV || sub == D_UDIV) return q;
                int pq = alu(A_MUL, 4, q, li(d, 4));
                return alu(A_SUB, 4, a, pq);
            }
        }
    }
    OIns *i = def_temp(I_DIV, w);
    i->sub = sub;
    i->w = w;
    i->a = a;
    i->b = b;
    return i->d;
}

int mov(int src, int w)
{
    OIns *i = def_temp(I_MOV, w);
    i->a = src;
    i->w = w;
    return i->d;
}

void mov_to(int dst, int src, int w)
{
    if (dst == src) return;
    long long c;
    if (vconst(src, &c)) {
        OIns *i = emit(I_LI);
        i->d = dst;
        i->w = w;
        i->imm = norm(c, w);
        return;
    }
    OIns *i = emit(I_MOV);
    i->d = dst;
    i->a = src;
    i->w = w;
}

/* ------------------------------------------------------------------ */
/* a pointer-keyed map: (key, instance) -> int */

static uint32_t mhash(void *k, int inst)
{
    unsigned long x = (unsigned long)k;
    x ^= x >> 17;
    x *= 0x9E3779B97F4A7C15ul;
    x ^= (unsigned long)(uint32_t)inst * 0x85EBCA6Bul;
    return (uint32_t)(x >> 32);
}

void map_init(OMap *m, int cap)
{
    m->cap = cap;
    m->n = 0;
    m->e = (OMapEnt *)oalloc((uint32_t)cap * (uint32_t)sizeof(OMapEnt));
}

int map_get(OMap *m, void *k, int inst, int *out)
{
    uint32_t h = mhash(k, inst) & (uint32_t)(m->cap - 1);
    for (;;) {
        OMapEnt *e = &m->e[h];
        if (!e->key) return 0;
        if (e->key == k && e->inst == inst) { *out = e->val; return 1; }
        h = (h + 1) & (uint32_t)(m->cap - 1);
    }
}

void map_put(OMap *m, void *k, int inst, int val)
{
    if ((m->n + 1) * 2 > m->cap) {
        OMap nm;
        map_init(&nm, m->cap * 2);
        for (int i = 0; i < m->cap; i++)
            if (m->e[i].key) map_put(&nm, m->e[i].key, m->e[i].inst, m->e[i].val);
        *m = nm;
    }
    uint32_t h = mhash(k, inst) & (uint32_t)(m->cap - 1);
    for (;;) {
        OMapEnt *e = &m->e[h];
        if (!e->key) { e->key = k; e->inst = inst; e->val = val; m->n++; return; }
        if (e->key == k && e->inst == inst) { e->val = val; return; }
        h = (h + 1) & (uint32_t)(m->cap - 1);
    }
}
