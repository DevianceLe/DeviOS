/* opt_pass.c -- IR operand queries, the control-flow graph and the
 * machine-independent optimizations; more passes are in opt_mem.c and
 * opt_loop.c.
 *
 *   ocfg_build      reachability, predecessors, the layout order
 *   opt_passes      jump threading and dead blocks, constant and copy
 *                   propagation, local common subexpressions (value
 *                   numbering, including loads until a store or call),
 *                   folding into immediates and addressing modes, dead
 *                   code, and register-to-register copies folded into the
 *                   instruction that computes the value
 *
 * Plain C (the round-start compiler's subset), freestanding. */
#include "opt_pass.h"


int ins_is_term(OIns *i)
{
    /* a call with a landing pad ends its block: t = where it returns to, f = the pad */
    return i->op == I_JMP || i->op == I_CBR || i->op == I_RET || i->op == I_SWITCH || (i->op == I_CALL && i->f >= 0);
}

static int put_mem(OMem *m, int *buf, int n)
{
    if (m->base >= 0) buf[n++] = m->base;
    if (m->index >= 0) buf[n++] = m->index;
    return n;
}

int ins_uses(OIns *i, int *buf)
{
    int n = 0;
    switch (i->op) {
    case I_MOV: case I_UN: case I_EXT: case I_SWITCH:
        buf[n++] = i->a;
        break;
    case I_LEA: case I_LOAD: case I_ZERO:
        n = put_mem(&i->m, buf, n);
        break;
    case I_STORE:
        n = put_mem(&i->m, buf, n);
        if (!i->bimm && i->a >= 0) buf[n++] = i->a;
        break;
    case I_COPY:
        n = put_mem(&i->m, buf, n);
        buf[n++] = i->b;
        break;
    case I_ALU: case I_SETCC: case I_CBR: case I_DIV: case I_XADD:
        buf[n++] = i->a;
        if (!i->bimm && i->b >= 0) buf[n++] = i->b;
        break;
    case I_CMOV:
        buf[n++] = i->a;
        if (!i->bimm && i->b >= 0) buf[n++] = i->b;
        buf[n++] = i->c;
        buf[n++] = i->d;
        break;
    case I_CALL:
        for (int k = 0; k < i->nargs; k++) buf[n++] = i->args[k];
        if (!i->callee && i->a >= 0) buf[n++] = i->a;
        break;
    case I_RET:
        if (i->a >= 0) buf[n++] = i->a;
        break;
    case I_ASM:
        for (int k = 0; k < i->nargs; k += 2) if (i->args[k] >= 0) buf[n++] = i->args[k];
        break;
    default:
        break;
    }
    return n;
}

int ins_defs(OIns *i, int *buf)
{
    int n = 0;
    if (i->op == I_ASM) {
        for (int k = 1; k < i->nargs; k += 2) if (i->args[k] >= 0) buf[n++] = i->args[k];
        return n;
    }
    if (i->op == I_PARAMS || i->op == I_EHPAD) {
        for (int k = 0; k < i->nargs; k++) buf[n++] = i->args[k];
        return n;
    }
    if (i->d >= 0) buf[n++] = i->d;
    return n;
}

int ins_has_side_effect(OIns *i)
{
    switch (i->op) {
    case I_STORE: case I_CALL: case I_ASM: case I_XADD: case I_CBR: case I_JMP: case I_SWITCH:
    case I_RET: case I_COPY: case I_ZERO: case I_PARAMS: case I_EHPAD:
        return 1;
    case I_LOAD:
        return i->vol;
    default:
        return 0;
    }
}

uint32_t ins_clobbers(OIns *i)
{
    switch (i->op) {
    case I_CALL: case I_EHPAD:
        return O_CLOBBER_CALL;
    case I_ASM: {
        OAsm *x = (OAsm *)(unsigned long)i->imm;
        return O_CLOBBER_CALL | x->clob;
    }
    case I_DIV:
        return (1u << O_RAX) | (1u << O_RDX);
    case I_ALU:
        if (!i->bimm && (i->sub == A_SHL || i->sub == A_SHR || i->sub == A_SAR || i->sub == A_ROL || i->sub == A_ROR))
            return 1u << O_RCX;
        return 0;
    case I_COPY:
        if (i->imm >= OPT_REP_MIN) return (1u << O_RDI) | (1u << O_RSI) | (1u << O_RCX);
        return 0;
    case I_ZERO:
        if (i->imm >= OPT_REP_MIN) return (1u << O_RDI) | (1u << O_RAX) | (1u << O_RCX);
        return 0;
    default:
        return 0;
    }
}

int ins_succ(OIns *i, int *buf)
{
    int n = 0;
    if (!i) return 0;
    if (i->op == I_JMP) buf[n++] = i->t;
    else if (i->op == I_CBR || (i->op == I_CALL && i->f >= 0)) { buf[n++] = i->f; if (i->t != i->f) buf[n++] = i->t; }
    else if (i->op == I_SWITCH) {
        for (int k = 0; k < i->nargs; k++) {
            int dup = 0;
            for (int j = 0; j < n; j++) if (buf[j] == i->args[k]) dup = 1;
            if (!dup) buf[n++] = i->args[k];
        }
    }
    return n;
}

/* ------------------------------------------------------------------ */
/* the CFG */
static int *succbuf;
static int succcap;

static int succ_of(int b, int **out)
{
    OIns *l = of.blk[b].last;
    int need = 2;
    if (l && l->op == I_SWITCH) need = l->nargs + 2;
    if (need > succcap) {
        succcap = need * 2;
        succbuf = (int *)oalloc((uint32_t)succcap * 4);
    }
    *out = succbuf;
    return ins_succ(l, succbuf);
}

static void add_pred(int b, int p)
{
    OBlk *k = &of.blk[b];
    for (int i = 0; i < k->npred; i++) if (k->preds[i] == p) return;
    if (k->npred >= k->predcap) {
        int nc = k->predcap ? k->predcap * 2 : 4;
        int *nd = (int *)oalloc((uint32_t)nc * 4);
        for (int i = 0; i < k->npred; i++) nd[i] = k->preds[i];
        k->preds = nd;
        k->predcap = nc;
    }
    k->preds[k->npred++] = p;
}

void ocfg_build(void)
{
    succbuf = 0;
    succcap = 0;
    for (int b = 0; b < of.nblk; b++) {
        of.blk[b].reach = 0;
        of.blk[b].npred = 0;
    }
    /* every placed block ends in a terminator: fall-through blocks got a JMP */
    for (int b = 0; b < of.nblk; b++) {
        OBlk *k = &of.blk[b];
        if (k->placed >= 0 && (!k->last || !ins_is_term(k->last))) {
            /* a block left open: only the last one placed can be (the lowering closes others) */
            int nx = -1;
            if (k->placed + 1 < of.norder) nx = of.order[k->placed + 1];
            OIns *j = onew_ins(nx >= 0 ? I_JMP : I_RET);
            j->t = nx;
            oins_before(k, 0, j);
        }
    }
    int *stack = (int *)oalloc((uint32_t)(of.nblk + 1) * 4);
    int sp = 0;
    if (of.nblk == 0) return;
    stack[sp++] = 0;
    of.blk[0].reach = 1;
    while (sp) {
        int b = stack[--sp];
        int *s;
        int n = succ_of(b, &s);
        for (int i = 0; i < n; i++) {
            int t = s[i];
            if (t < 0 || t >= of.nblk) { ofail(0, "bad branch target"); return; }
            if (of.blk[t].placed < 0) { ofail(0, "branch to an unplaced block"); return; }
            if (!of.blk[t].reach) { of.blk[t].reach = 1; stack[sp++] = t; }
        }
    }
    for (int b = 0; b < of.nblk; b++) {
        if (!of.blk[b].reach) continue;
        int *s;
        int n = succ_of(b, &s);
        for (int i = 0; i < n; i++) add_pred(s[i], b);
    }
    /* the layout order: placed and reachable */
    int k = 0;
    for (int i = 0; i < of.norder; i++) {
        int b = of.order[i];
        if (of.blk[b].reach) of.order[k++] = b;
        else of.blk[b].placed = -1;
    }
    of.norder = k;
    for (int i = 0; i < of.norder; i++) of.blk[of.order[i]].placed = i;
}

/* ------------------------------------------------------------------ */
/* jump threading and branch folding */
static int final_target(int b)
{
    int steps = 0;
    while (steps++ < 64) {
        OIns *f = of.blk[b].first;
        if (!f || f != of.blk[b].last || f->op != I_JMP || f->t == b) return b;
        b = f->t;
    }
    return b;
}

static int thread_jumps(void)
{
    int changed = 0;
    for (int i = 0; i < of.norder; i++) {
        int b = of.order[i];
        OIns *l = of.blk[b].last;
        if (!l) continue;
        if (l->op == I_JMP) {
            int t = final_target(l->t);
            if (t != l->t) { l->t = t; changed = 1; }
        } else if (l->op == I_CBR) {
            int t = final_target(l->t), f = final_target(l->f);
            if (t != l->t || f != l->f) { l->t = t; l->f = f; changed = 1; }
            if (l->t == l->f) {
                l->op = I_JMP;
                l->a = -1;
                l->b = -1;
                l->bimm = 0;
                changed = 1;
            }
        } else if (l->op == I_SWITCH) {
            for (int k = 0; k < l->nargs; k++) {
                int t = final_target(l->args[k]);
                if (t != l->args[k]) { l->args[k] = t; changed = 1; }
            }
        }
    }
    return changed;
}

/* the outcome of a compare-and-branch on known values: 1 taken, 0 not, -1 unknown */
static int cbr_eval(OIns *c, long long av, long long bv)
{
    unsigned long long ua = (unsigned long long)av, ub = (unsigned long long)bv;
    long long sa = av, sb = bv;
    if (c->w == 4) {
        ua &= 0xFFFFFFFFull; ub &= 0xFFFFFFFFull;
        sa = (long long)(int)(uint32_t)ua; sb = (long long)(int)(uint32_t)ub;
    }
    if (c->test) {
        unsigned long long r = ua & ub;
        int zf = r == 0;
        int sf = c->w == 4 ? (int)((r >> 31) & 1) : (int)((r >> 63) & 1);
        switch (c->sub) {
        case OC_E: return zf;
        case OC_NE: return !zf;
        case OC_S: case OC_L: return sf;
        case OC_NS: case OC_GE: return !sf;
        case OC_LE: return zf || sf;
        case OC_G: return !zf && !sf;
        case OC_B: return 0;
        case OC_AE: return 1;
        case OC_A: return !zf;
        case OC_BE: return zf;
        default: return -1;
        }
    }
    switch (c->sub) {
    case OC_E: return ua == ub;
    case OC_NE: return ua != ub;
    case OC_B: return ua < ub;
    case OC_AE: return ua >= ub;
    case OC_BE: return ua <= ub;
    case OC_A: return ua > ub;
    case OC_L: return sa < sb;
    case OC_GE: return sa >= sb;
    case OC_LE: return sa <= sb;
    case OC_G: return sa > sb;
    default: return -1;
    }
}

/* the constant v holds at the end of block k (before instruction `before`),
 * when k itself sets it (li, or a copy of something k sets) */
int const_at_end(OBlk *k, OIns *before, int v, long long *out)
{
    int narrow = 0;
    for (int hops = 0; hops < 4; hops++) {
        OIns *x = before ? before->prev : k->last;
        for (; x; x = x->prev) if (defs_vreg(x, v)) break;
        if (!x) return 0;
        if (x->op == I_LI) {
            long long c = x->imm;
            if (x->w == 4 || narrow) c = (long long)(uint32_t)c;
            *out = c;
            return 1;
        }
        if (x->op != I_MOV || x->a < 0) return 0;
        if (x->w == 4) narrow = 1;
        v = x->a;
        before = x;
    }
    return 0;
}

/* a jump to a block that only branches on values the jumping block has just
 * set (a ternary or && / || result, an inlined function's constant return
 * value) goes straight to where that branch would go */
static int thread_consts(void)
{
    int changed = 0;
    for (int i = 0; i < of.norder; i++) {
        OBlk *P = &of.blk[of.order[i]];
        for (int rounds = 0; rounds < 4; rounds++) {
            OIns *l = P->last;
            if (!l || l->op != I_JMP) break;
            OBlk *J = &of.blk[l->t];
            OIns *c = J->first;
            if (!c || c != J->last || c->op != I_CBR || c->a < 0) break;
            long long av, bv;
            if (!const_at_end(P, l, c->a, &av)) break;
            if (c->bimm) bv = c->imm;
            else if (c->b < 0 || !const_at_end(P, l, c->b, &bv)) break;
            int r = cbr_eval(c, av, bv);
            if (r < 0) break;
            int to = r ? c->t : c->f;
            if (to == l->t) break;
            l->t = to;
            changed = 1;
        }
    }
    return changed;
}

/* merge a block into its only predecessor when that one jumps straight to it */
static int merge_blocks(void)
{
    int changed = 0;
    for (int i = 0; i < of.norder; i++) {
        int b = of.order[i];
        OBlk *k = &of.blk[b];
        OIns *l = k->last;
        while (l && l->op == I_JMP) {
            int t = l->t;
            if (t == b || t == 0) break;
            OBlk *s = &of.blk[t];
            if (s->npred != 1 || s->preds[0] != b) break;
            if (s->first && s->first->op == I_EHPAD) break;
            /* move s's instructions to the end of k */
            oins_remove(k, l);
            OIns *x = s->first;
            while (x) {
                OIns *nx = x->next;
                oins_remove(s, x);
                oins_before(k, 0, x);
                x = nx;
            }
            /* s becomes unreachable: its successors now have k as predecessor */
            int *sb;
            OIns *nl = k->last;
            int n = ins_succ(nl, (sb = (int *)oalloc(4 * (uint32_t)((nl && nl->op == I_SWITCH) ? nl->nargs + 2 : 2))));
            for (int j = 0; j < n; j++) {
                OBlk *ss = &of.blk[sb[j]];
                for (int p = 0; p < ss->npred; p++) if (ss->preds[p] == t) ss->preds[p] = b;
            }
            s->npred = 0;
            s->reach = 0;
            changed = 1;
            l = k->last;
        }
    }
    return changed;
}

/* ------------------------------------------------------------------ */
/* def/use counts */

int *ndef, *nuse;
OIns **sdef;       /* the single definition of a vreg (ndef == 1) */
int *sdefblk;
uint32_t *entry_live;   /* vregs live into the entry block (read before any definition) */

static void compute_entry_live(void)
{
    onumber();
    oliveness();
    int nw = (of.nv + 31) / 32;
    if (nw == 0) nw = 1;
    entry_live = (uint32_t *)oalloc((uint32_t)nw * 4);
    for (int i = 0; i < nw; i++) entry_live[i] = of.blk[0].live_in[i];
}

int vsingle(int v)
{
    if (v < 0 || ndef[v] != 1) return 0;
    if (!of.vmulti[v]) return 1;
    if (v >= of.nv) return 0;
    return !((entry_live[v >> 5] >> (v & 31)) & 1);
}

static void count_defs_uses(void)
{
    ndef = (int *)oalloc((uint32_t)(of.nv + 1) * 4);
    nuse = (int *)oalloc((uint32_t)(of.nv + 1) * 4);
    sdef = (OIns **)oalloc((uint32_t)(of.nv + 1) * (uint32_t)sizeof(OIns *));
    sdefblk = (int *)oalloc((uint32_t)(of.nv + 1) * 4);
    int buf[80];
    for (int i = 0; i < of.norder; i++) {
        int b = of.order[i];
        for (OIns *x = of.blk[b].first; x; x = x->next) {
            int n = ins_uses(x, buf);
            for (int k = 0; k < n; k++) nuse[buf[k]]++;
            n = ins_defs(x, buf);
            for (int k = 0; k < n; k++) { ndef[buf[k]]++; sdef[buf[k]] = x; sdefblk[buf[k]] = b; }
        }
    }
    compute_entry_live();
}

static int single_const(int v, long long *c)
{
    if (!vsingle(v)) return 0;
    OIns *d = sdef[v];
    if (d->op != I_LI) return 0;
    *c = d->imm;
    return 1;
}


/* replace uses of vreg `from` by `to` in instruction x */
int subst_use(OIns *x, int from, int to)
{
    int n = 0;
    switch (x->op) {
    case I_MOV: case I_UN: case I_EXT: case I_SWITCH: case I_RET:
        if (x->a == from) { x->a = to; n++; }
        break;
    case I_LEA: case I_LOAD: case I_ZERO: case I_STORE: case I_COPY:
        if (x->m.base == from) { x->m.base = to; n++; }
        if (x->m.index == from) { x->m.index = to; n++; }
        if ((x->op == I_STORE) && !x->bimm && x->a == from) { x->a = to; n++; }
        if (x->op == I_COPY && x->b == from) { x->b = to; n++; }
        break;
    case I_ALU: case I_SETCC: case I_CBR: case I_DIV: case I_XADD:
        if (x->a == from) { x->a = to; n++; }
        if (!x->bimm && x->b == from) { x->b = to; n++; }
        break;
    case I_CMOV:
        if (x->a == from) { x->a = to; n++; }
        if (!x->bimm && x->b == from) { x->b = to; n++; }
        if (x->c == from) { x->c = to; n++; }
        break;
    case I_CALL:
        for (int k = 0; k < x->nargs; k++) if (x->args[k] == from) { x->args[k] = to; n++; }
        if (!x->callee && x->a == from) { x->a = to; n++; }
        break;
    case I_ASM:
        for (int k = 0; k < x->nargs; k += 2) if (x->args[k] == from) { x->args[k] = to; n++; }
        break;
    default:
        break;
    }
    return n;
}

int uses_vreg(OIns *x, int v)
{
    int buf[80];
    int n = ins_uses(x, buf);
    for (int k = 0; k < n; k++) if (buf[k] == v) return 1;
    return 0;
}

int defs_vreg(OIns *x, int v)
{
    int buf[80];
    int n = ins_defs(x, buf);
    for (int k = 0; k < n; k++) if (buf[k] == v) return 1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* constant propagation into immediates, and copy propagation of temps */
static int fold_imm(OIns *x)
{
    long long c;
    int changed = 0;
    switch (x->op) {
    case I_ALU: case I_CBR: case I_SETCC:
        if (!x->bimm && x->b >= 0 && single_const(x->b, &c)) {
            if (x->w == 4) c = (long long)(int)c;
            if (fits32(c)) {
                x->bimm = 1;
                x->imm = c;
                x->b = -1;
                changed = 1;
            }
        }
        break;
    case I_STORE:
        if (!x->bimm && x->a >= 0 && single_const(x->a, &c) && (x->w < 8 || fits32(c))) {
            x->bimm = 1;
            x->imm = c;
            x->a = -1;
            changed = 1;
        }
        break;
    default:
        break;
    }
    /* a constant base or index becomes part of the displacement */
    if (x->op == I_LOAD || x->op == I_STORE || x->op == I_LEA || x->op == I_COPY || x->op == I_ZERO) {
        if (x->m.index >= 0 && single_const(x->m.index, &c) && fits32(x->m.disp + c * x->m.scale) &&
            c > -0x10000000LL && c < 0x10000000LL) {
            x->m.disp += c * x->m.scale;
            x->m.index = -1;
            x->m.scale = 1;
            changed = 1;
        }
        if (x->m.base >= 0 && single_const(x->m.base, &c) && x->m.slot < 0 && !x->m.sym && x->m.str < 0 &&
            fits32(x->m.disp + c) && c >= 0 && c < 0x7FFFFFFFLL) {
            /* an absolute address (low 2 GiB) */
            x->m.disp += c;
            x->m.base = -1;
            changed = 1;
        }
    }
    return changed;
}

/* copies of single-definition vregs: use the source directly */
static int copy_prop(void)
{
    int changed = 0;
    for (int i = 0; i < of.norder; i++) {
        int b = of.order[i];
        for (OIns *x = of.blk[b].first; x; x = x->next) {
            int buf[80];
            int n = ins_uses(x, buf);
            for (int k = 0; k < n; k++) {
                int v = buf[k];
                if (!vsingle(v)) continue;
                OIns *d = sdef[v];
                if (d->op != I_MOV || d == x) continue;
                int s = d->a;
                if (s < 0 || s == v) continue;
                if (vsingle(s)) {
                    if (subst_use(x, v, s)) { nuse[v]--; nuse[s]++; changed = 1; }
                    continue;
                }
                /* a multi-def source: only when the copy is in the same block and s is not
                 * redefined between it and x */
                if (sdefblk[v] != b) continue;
                int ok = 0;
                for (OIns *y = d->next; y; y = y->next) {
                    if (y == x) { ok = 1; break; }
                    if (defs_vreg(y, s)) break;
                }
                if (ok && subst_use(x, v, s)) { nuse[v]--; nuse[s]++; changed = 1; }
            }
            if (fold_imm(x)) changed = 1;
        }
    }
    return changed;
}

/* post-increment:  t = d; d = d + k; ... [t + e] ... t ==/!= c
 *   ->  d = d + k; ... [d + e - k] ... d ==/!= c + k
 * so the old value needs no register of its own (p++ / n-- in loops).  Every
 * use of t must be in the same block, after the add, before d changes again,
 * and be an address or an equality test. */
static int use_rewritable(OIns *y, int t, int w8)
{
    int buf[80];
    int n = ins_uses(y, buf);
    int cnt = 0;
    for (int k = 0; k < n; k++) if (buf[k] == t) cnt++;
    if (!cnt) return 1;
    int ok = 0;
    if ((y->op == I_LOAD || y->op == I_STORE || y->op == I_LEA) && w8) {
        if (y->m.base == t) ok++;
        if (y->m.index == t) ok++;
        if (y->op == I_STORE && !y->bimm && y->a == t) return 0;
    }
    if ((y->op == I_CBR || y->op == I_SETCC) && !y->test && y->bimm && y->a == t &&
        (y->sub == OC_E || y->sub == OC_NE)) ok++;
    return ok == cnt;
}

static void use_rewrite(OIns *y, int t, int d, long long k)
{
    if (y->op == I_LOAD || y->op == I_STORE || y->op == I_LEA) {
        if (y->m.base == t) { y->m.base = d; y->m.disp -= k; }
        if (y->m.index == t) { y->m.index = d; y->m.disp -= k * y->m.scale; }
        return;
    }
    if (y->op == I_CBR || y->op == I_SETCC) {
        long long c = y->imm + k;
        if (y->w == 4) c = (long long)(int)(uint32_t)c;
        y->a = d;
        y->imm = c;
    }
}

static int postinc(void)
{
    int changed = 0;
    for (int i = 0; i < of.norder; i++) {
        int b = of.order[i];
        for (OIns *x = of.blk[b].first; x; x = x->next) {
            if (x->op != I_MOV || x->a < 0 || x->d < 0 || x->d == x->a) continue;
            int t = x->d, d = x->a;
            if (!vsingle(t) || sdefblk[t] != b) continue;
            OIns *y = x->next;
            if (!y || y->op != I_ALU || !y->bimm || y->d != d || y->a != d || y->w != x->w) continue;
            if (y->sub != A_ADD && y->sub != A_SUB) continue;
            long long k = y->sub == A_ADD ? y->imm : -y->imm;
            if (k < -0x10000 || k > 0x10000) continue;
            /* t's uses: all after y in this block, before d is redefined */
            int seen = 0, ok = 1;
            for (OIns *z = y->next; z; z = z->next) {
                if (uses_vreg(z, t)) {
                    if (!use_rewritable(z, t, x->w == 8)) { ok = 0; break; }
                    seen++;
                }
                if (defs_vreg(z, d)) break;
            }
            if (!ok || seen != nuse[t]) continue;
            for (OIns *z = y->next; z && seen > 0; z = z->next) {
                if (uses_vreg(z, t)) { use_rewrite(z, t, d, k); seen--; }
            }
            nuse[d] += nuse[t];
            nuse[t] = 0;
            x->op = I_NOP;
            x->d = -1;
            x->a = -1;
            changed = 1;
        }
    }
    return changed;
}

/* t = f(...); x = t  ->  x = f(...)   (t used once, x not touched in between) */
static int coalesce_copies(void)
{
    int changed = 0;
    for (int i = 0; i < of.norder; i++) {
        int b = of.order[i];
        for (OIns *x = of.blk[b].first; x; x = x->next) {
            if (x->op != I_MOV) continue;
            int t = x->a, dst = x->d;
            if (t < 0 || dst < 0 || t == dst) continue;
            if (!vsingle(t) || nuse[t] != 1 || of.vmulti[t]) continue;
            OIns *d = sdef[t];
            if (sdefblk[t] != b) continue;
            if (d->op == I_ASM || d->op == I_PARAMS || d->op == I_EHPAD || d->d != t) continue;
            /* nothing between d and x may read or write dst */
            int ok = 0;
            for (OIns *y = d->next; y; y = y->next) {
                if (y == x) { ok = 1; break; }
                if (uses_vreg(y, dst) || defs_vreg(y, dst)) break;
            }
            if (!ok) continue;
            d->d = dst;
            if (d->op == I_LI && x->w == 4) d->imm = (long long)(int)d->imm;
            OIns *nx = x->prev;
            oins_remove(&of.blk[b], x);
            ndef[t] = 0;
            nuse[t] = 0;
            changed = 1;
            x = nx ? nx : of.blk[b].first;
            if (!x) break;
        }
    }
    return changed;
}

/* ------------------------------------------------------------------ */
/* local value numbering: identical pure computations in a block */
static int same_mem(OMem *a, OMem *b)
{
    return a->base == b->base && a->index == b->index && a->scale == b->scale && a->slot == b->slot &&
           a->sym == b->sym && a->str == b->str && a->disp == b->disp;
}

static int same_expr(OIns *x, OIns *y)
{
    if (x->op != y->op || x->sub != y->sub || x->w != y->w) return 0;
    switch (x->op) {
    case I_LI: return x->imm == y->imm;
    case I_ALU: case I_SETCC:
        if (x->test != y->test || x->bimm != y->bimm) return 0;
        if (x->bimm) return x->a == y->a && x->imm == y->imm;
        if (x->a == y->a && x->b == y->b) return 1;
        if (x->op == I_ALU && (x->sub == A_ADD || x->sub == A_MUL || x->sub == A_AND || x->sub == A_OR || x->sub == A_XOR))
            return x->a == y->b && x->b == y->a;
        return 0;
    case I_EXT: case I_UN: return x->a == y->a;
    case I_LEA: return same_mem(&x->m, &y->m);
    case I_LOAD: return x->sg == y->sg && same_mem(&x->m, &y->m) && !x->vol && !y->vol;
    default: return 0;
    }
}

static int cse_block(int b)
{
    int changed = 0;
    OIns *cand[64];
    int nc = 0;
    for (OIns *x = of.blk[b].first; x; x = x->next) {
        /* a store, call or asm ends what we know about memory */
        if (x->op == I_STORE || x->op == I_CALL || x->op == I_ASM || x->op == I_XADD || x->op == I_COPY ||
            x->op == I_ZERO) {
            int k = 0;
            for (int j = 0; j < nc; j++) if (cand[j]->op != I_LOAD) cand[k++] = cand[j];
            nc = k;
        }
        /* a redefinition of an operand ends a candidate */
        int dbuf[80];
        int nd = ins_defs(x, dbuf);
        if (nd) {
            int k = 0;
            for (int j = 0; j < nc; j++) {
                int dead = 0;
                for (int q = 0; q < nd; q++)
                    if (uses_vreg(cand[j], dbuf[q]) || cand[j]->d == dbuf[q]) dead = 1;
                if (!dead) cand[k++] = cand[j];
            }
            nc = k;
        }
        if (x->d < 0 || !vsingle(x->d)) continue;
        if (!(x->op == I_LI || x->op == I_ALU || x->op == I_SETCC || x->op == I_EXT || x->op == I_UN ||
              x->op == I_LEA || (x->op == I_LOAD && !x->vol))) continue;
        int found = -1;
        for (int j = 0; j < nc; j++) if (same_expr(cand[j], x)) { found = j; break; }
        if (found >= 0) {
            OIns *y = cand[found];
            if (y->d >= 0 && vsingle(y->d)) {
                x->op = I_MOV;
                x->a = y->d;
                x->b = -1;
                x->bimm = 0;
                x->w = (y->op == I_LOAD) ? (y->w == 8 ? 8 : 4) : (y->op == I_LEA ? 8 : y->w);
                if (y->op == I_EXT) x->w = (y->sub == X_S32 || y->sub == X_U32) ? 8 : 4;
                changed = 1;
                continue;
            }
        }
        if (nc < 64) cand[nc++] = x;
        else { for (int j = 1; j < nc; j++) cand[j - 1] = cand[j]; cand[nc - 1] = x; }
    }
    return changed;
}

/* ------------------------------------------------------------------ */
/* dead code: liveness-free version on use counts (temps), then dead stores to
 * locals via liveness in opt_ra.c's pass */
static int dce(void)
{
    int changed = 0;
    for (int i = 0; i < of.norder; i++) {
        int b = of.order[i];
        OIns *x = of.blk[b].last;
        while (x) {
            OIns *pv = x->prev;
            if (!ins_has_side_effect(x)) {
                int buf[80];
                int n = ins_defs(x, buf);
                int live = 0;
                for (int k = 0; k < n; k++) if (nuse[buf[k]] > 0) live = 1;
                if (x->op == I_NOP || (n > 0 && !live)) {
                    int ub[80];
                    int nu = ins_uses(x, ub);
                    for (int k = 0; k < nu; k++) nuse[ub[k]]--;
                    for (int k = 0; k < n; k++) ndef[buf[k]]--;
                    oins_remove(&of.blk[b], x);
                    changed = 1;
                }
            }
            x = pv;
        }
    }
    return changed;
}

/* ------------------------------------------------------------------ */
/* peephole simplifications on single instructions */
static int simplify(void)
{
    int changed = 0;
    for (int i = 0; i < of.norder; i++) {
        int b = of.order[i];
        for (OIns *x = of.blk[b].first; x; x = x->next) {
            /* EXT of a value already extended the same way */
            if (x->op == I_EXT && x->a >= 0 && vsingle(x->a)) {
                OIns *d = sdef[x->a];
                int same = 0;
                if (d->op == I_EXT && d->sub == x->sub) same = 1;
                if (d->op == I_LOAD && d->w == 1 && ((x->sub == X_S8 && d->sg) || (x->sub == X_U8 && !d->sg))) same = 1;
                if (d->op == I_LOAD && d->w == 2 && ((x->sub == X_S16 && d->sg) || (x->sub == X_U16 && !d->sg))) same = 1;
                if (d->op == I_LOAD && d->w == 1 && (x->sub == X_S16 || (x->sub == X_U16 && !d->sg))) same = 1;
                if (x->sub == X_U32 && d->op == I_LOAD && d->w <= 4) same = 1;
                if (x->sub == X_U32 && d->op == I_EXT && (d->sub == X_U8 || d->sub == X_U16)) same = 1;
                if (x->sub == X_U32 && d->op == I_SETCC) same = 1;
                if (x->sub == X_S32 && d->op == I_SETCC) same = 1;
                if (x->sub == X_S32 && d->op == I_LOAD && d->w < 4 && !d->sg) same = 1;
                if (x->sub == X_S32 && d->op == I_EXT && (d->sub == X_U8 || d->sub == X_U16)) same = 1;
                if (x->sub == X_U32 && d->op == I_ALU && d->w == 4 && d->sub == A_AND && d->bimm && d->imm >= 0) same = 1;
                if (x->sub == X_S32 && d->op == I_ALU && d->w == 4 && d->sub == A_AND && d->bimm && d->imm >= 0) same = 1;
                if (x->sub == X_U32 && d->op == I_ALU && d->w == 4 && d->sub == A_SHR && d->bimm && d->imm > 0) same = 1;
                if (x->sub == X_S32 && d->op == I_ALU && d->w == 4 && d->sub == A_SHR && d->bimm && d->imm > 0) same = 1;
                if (x->sub == X_U8 && d->op == I_SETCC) same = 1;
                if (x->sub == X_S8 && d->op == I_SETCC) same = 1;
                if (same) {
                    int w = (x->sub == X_S32 || x->sub == X_U32) ? 8 : 4;
                    x->op = I_MOV;
                    x->w = w;
                    changed = 1;
                }
            }
            /* x & 0xFF / 0xFFFF -> zero extension */
            if (x->op == I_ALU && x->sub == A_AND && x->bimm && (x->imm == 0xFF || x->imm == 0xFFFF) && x->w == 4) {
                x->op = I_EXT;
                x->sub = x->imm == 0xFF ? X_U8 : X_U16;
                x->bimm = 0;
                x->imm = 0;
                changed = 1;
            }
        }
    }
    return changed;
}

void opt_passes(void)
{
    ocfg_build();
    if (ofailed) return;
    for (int round = 0; round < 6; round++) {
        int ch = 0;
        if (thread_jumps()) ch = 1;
        if (thread_consts()) ch = 1;
        ocfg_build();
        if (ofailed) return;
        if (merge_blocks()) { ch = 1; ocfg_build(); if (ofailed) return; }
        count_defs_uses();
        if (copy_prop()) ch = 1;
        if (simplify()) ch = 1;
        for (int i = 0; i < of.norder; i++) if (cse_block(of.order[i])) ch = 1;
        count_defs_uses();
        if (copy_prop()) ch = 1;
        if (fold_addr()) ch = 1;
        count_defs_uses();
        if (dce()) ch = 1;
        count_defs_uses();
        if (ext_elim()) ch = 1;
        if (combine_bytes()) { ch = 1; count_defs_uses(); }
        if (cc_opt_level >= 1 && sra()) ch = 1;
        count_defs_uses();
        if (licm()) ch = 1;
        if (cc_opt_level >= 1 && iv_widen()) ch = 1;
        count_defs_uses();
        if (coalesce_copies()) ch = 1;
        count_defs_uses();
        if (postinc()) ch = 1;
        if (cc_opt_level >= 1 && iv_merge()) ch = 1;
        if (!ch) break;
    }
    ocfg_build();
}

/* ------------------------------------------------------------------ */
/* a readable dump (opt_debug), through syscall_print (the OS has no printf) */
static void pr(const char *s) { syscall_print(s); }
static void prn(long long v)
{
    char b[24];
    int k = 23;
    int neg = v < 0;
    unsigned long long u = neg ? 0 - (unsigned long long)v : (unsigned long long)v;
    b[k] = 0;
    do { b[--k] = (char)('0' + (int)(u % 10)); u /= 10; } while (u && k > 1);
    if (neg) b[--k] = '-';
    pr(b + k);
}
static void prv(const char *pre, int v) { pr(pre); pr("v"); prn(v); }

static const char *opname(int op)
{
    switch (op) {
    case I_NOP: return "nop"; case I_MOV: return "mov"; case I_LI: return "li"; case I_LEA: return "lea";
    case I_LOAD: return "load"; case I_STORE: return "store"; case I_ALU: return "alu"; case I_DIV: return "div";
    case I_UN: return "un"; case I_EXT: return "ext"; case I_SETCC: return "setcc"; case I_CBR: return "cbr";
    case I_JMP: return "jmp"; case I_SWITCH: return "switch"; case I_CALL: return "call"; case I_RET: return "ret";
    case I_ASM: return "asm"; case I_XADD: return "xadd"; case I_FRAMEADDR: return "frameaddr";
    case I_COPY: return "copy"; case I_ZERO: return "zero"; case I_PARAMS: return "params"; case I_EHPAD: return "ehpad"; case I_CMOV: return "cmov";
    }
    return "?";
}

static void dump_mem(OMem *m)
{
    pr(" [");
    if (m->slot >= 0) { pr("slot"); prn(m->slot); pr(" "); }
    if (m->sym) { pr(m->sym->elfname ? m->sym->elfname : m->sym->name); pr(" "); }
    if (m->str >= 0) { pr("str"); prn(m->str); pr(" "); }
    if (m->base >= 0) prv("", m->base);
    if (m->index >= 0) { prv(" + ", m->index); pr("*"); prn(m->scale); }
    pr(" + ");
    prn(m->disp);
    pr("]");
}

void odump(const char *title)
{
    pr("== "); pr(title); pr(": "); pr(of.fn->sym->name); pr("\n");
    for (int i = 0; i < of.norder; i++) {
        int b = of.order[i];
        pr("B"); prn(b); pr(" loop "); prn(of.blk[b].loop); pr(" preds "); prn(of.blk[b].npred); pr(":\n");
        for (OIns *x = of.blk[b].first; x; x = x->next) {
            pr("    ");
            if (x->pos >= 0) { pr("@"); prn(x->pos); pr(" "); }
            pr(opname(x->op));
            if (x->op == I_PMOV)
                for (int k = 0; k < x->nargs; k++) {
                    pr(x->args[4 * k] ? " s" : " r"); prn(x->args[4 * k + 1]);
                    pr(x->args[4 * k + 2] ? "<-s" : "<-r"); prn(x->args[4 * k + 3]);
                }
            if (x->d >= 0) prv(" ", x->d);
            pr(" s"); prn(x->sub); pr(" w"); prn(x->w);
            if (x->a >= 0) prv(" a=", x->a);
            if (x->bimm) { pr(" #"); prn(x->imm); }
            else if (x->b >= 0) prv(" b=", x->b);
            if (x->op == I_LI) { pr(" #"); prn(x->imm); }
            if (x->op == I_LOAD || x->op == I_STORE || x->op == I_LEA || x->op == I_COPY || x->op == I_ZERO) dump_mem(&x->m);
            if (x->op == I_CBR) { pr(" -> B"); prn(x->t); pr(" / B"); prn(x->f); }
            if (x->op == I_JMP) { pr(" -> B"); prn(x->t); }
            if (x->op == I_CALL || x->op == I_PARAMS || x->op == I_EHPAD) {
                pr(" (");
                for (int k = 0; k < x->nargs; k++) prv(" ", x->args[k]);
                pr(" )");
                if (x->callee) { pr(" "); pr(x->callee->name); }
            }
            pr("\n");
        }
    }
}
