/* opt_loop.c -- passes over loops: dominators, computations moved out of a loop, 32-bit counters as 64-bit
 * indices, one counter for a loop's pointers. */
#include "opt_pass.h"

/* ------------------------------------------------------------------ */
/* loop-invariant code motion: an address or arithmetic computation in a
 * loop whose operands do not change in it moves to the block before the
 * loop (when that block is the loop's only way in), if it runs on every
 * iteration (its block dominates the loop's back edge) */
static int *rpo, *rpoidx, *idom;
static int nrpo;

static int dom_intersect(int a, int b)
{
    while (a != b) {
        while (rpoidx[a] > rpoidx[b]) a = idom[a];
        while (rpoidx[b] > rpoidx[a]) b = idom[b];
    }
    return a;
}

static int dominates(int a, int b)
{
    for (int k = 0; k < of.nblk + 2; k++) {
        if (b == a) return 1;
        if (idom[b] == b) return 0;
        b = idom[b];
    }
    return 0;
}

static void compute_dominators(void)
{
    int nb = of.nblk;
    rpo = (int *)oalloc((uint32_t)(nb + 1) * 4);
    rpoidx = (int *)oalloc((uint32_t)(nb + 1) * 4);
    idom = (int *)oalloc((uint32_t)(nb + 1) * 4);
    int *state = (int *)oalloc((uint32_t)(nb + 1) * 4);
    int *stk = (int *)oalloc((uint32_t)(nb + 1) * 4);
    int *sidx = (int *)oalloc((uint32_t)(nb + 1) * 4);
    int maxs = 4;
    for (int i = 0; i < of.norder; i++) {
        OIns *l = of.blk[of.order[i]].last;
        if (l && l->op == I_SWITCH && l->nargs + 2 > maxs) maxs = l->nargs + 2;
    }
    int *sb = (int *)oalloc((uint32_t)maxs * 4);
    for (int b = 0; b < nb; b++) { state[b] = 0; rpoidx[b] = -1; idom[b] = -1; }
    /* post order by an explicit stack */
    int *post = (int *)oalloc((uint32_t)(nb + 1) * 4);
    int npost = 0, sp = 0;
    int entry = of.order[0];
    stk[sp] = entry; sidx[sp] = 0; sp++;
    state[entry] = 1;
    while (sp > 0) {
        int b = stk[sp - 1];
        OIns *t = of.blk[b].last;
        int ns = t ? ins_succ(t, sb) : 0;
        if (sidx[sp - 1] < ns) {
            int s2 = sb[sidx[sp - 1]++];
            if (!state[s2]) { state[s2] = 1; stk[sp] = s2; sidx[sp] = 0; sp++; }
        } else {
            post[npost++] = b;
            sp--;
        }
    }
    nrpo = npost;
    for (int i = 0; i < npost; i++) { rpo[i] = post[npost - 1 - i]; rpoidx[rpo[i]] = i; }
    idom[entry] = entry;
    for (int changed = 1; changed;) {
        changed = 0;
        for (int i = 1; i < nrpo; i++) {
            int b = rpo[i];
            OBlk *k = &of.blk[b];
            int nd = -1;
            for (int p = 0; p < k->npred; p++) {
                int q = k->preds[p];
                if (rpoidx[q] < 0 || idom[q] < 0) continue;
                nd = nd < 0 ? q : dom_intersect(q, nd);
            }
            if (nd >= 0 && idom[b] != nd) { idom[b] = nd; changed = 1; }
        }
    }
}

static int licm_all = 0;   /* 1: also from blocks some iterations skip (more registers live: slower) */

static int licm_op(OIns *x)
{
    switch (x->op) {
    case I_ALU: return x->w == 4 || x->w == 8;
    case I_LEA: return x->m.slot < 0 || 1;
    case I_EXT: case I_UN: return 1;
    default: return 0;
    }
}

int licm(void)
{
    int changed = 0;
    compute_dominators();
    int nb = of.nblk;
    char *inl = (char *)oalloc((uint32_t)(nb + 1));
    char *dl = (char *)oalloc((uint32_t)(of.nv + 1));
    int *wl = (int *)oalloc((uint32_t)(nb + 1) * 4);
    int maxs = 4;
    for (int i = 0; i < of.norder; i++) {
        OIns *l = of.blk[of.order[i]].last;
        if (l && l->op == I_SWITCH && l->nargs + 2 > maxs) maxs = l->nargs + 2;
    }
    int *sb = (int *)oalloc((uint32_t)maxs * 4);
    int buf[80];
    for (int i = 0; i < nrpo; i++) {
        int latch = rpo[i];
        OIns *t = of.blk[latch].last;
        if (!t) continue;
        int ns = ins_succ(t, sb);
        for (int j = 0; j < ns; j++) {
            int h = sb[j];
            if (rpoidx[h] < 0 || rpoidx[h] > rpoidx[latch] || !dominates(h, latch)) continue;
            /* the natural loop of latch -> h */
            for (int b = 0; b < nb; b++) inl[b] = 0;
            int nw = 0;
            inl[h] = 1;
            if (!inl[latch]) { inl[latch] = 1; wl[nw++] = latch; }
            while (nw > 0) {
                int b = wl[--nw];
                OBlk *k = &of.blk[b];
                for (int p = 0; p < k->npred; p++) {
                    int q = k->preds[p];
                    if (rpoidx[q] < 0 || inl[q]) continue;
                    inl[q] = 1;
                    wl[nw++] = q;
                }
            }
            /* the way in */
            OBlk *H = &of.blk[h];
            int pre = -1, npre = 0;
            for (int p = 0; p < H->npred; p++) {
                int q = H->preds[p];
                if (rpoidx[q] < 0 || inl[q]) continue;
                if (q != pre) { pre = q; npre++; }
            }
            if (npre != 1 || !of.blk[pre].last || of.blk[pre].last->op == I_CALL) continue;
            OBlk *P = &of.blk[pre];
            /* what the loop defines */
            for (int v = 0; v < of.nv; v++) dl[v] = 0;
            for (int b = 0; b < nb; b++) {
                if (!inl[b]) continue;
                for (OIns *x = of.blk[b].first; x; x = x->next) {
                    int n = ins_defs(x, buf);
                    for (int k = 0; k < n; k++) dl[buf[k]] = 1;
                }
            }
            /* hoist, in dominance order, from blocks that run every iteration */
            for (int r = 0; r < nrpo; r++) {
                int b = rpo[r];
                if (!inl[b] || (licm_all == 0 && !dominates(b, latch))) continue;
                OIns *nx;
                for (OIns *x = of.blk[b].first; x; x = nx) {
                    nx = x->next;
                    if (!licm_op(x) || x->d < 0 || !vsingle(x->d)) continue;
                    int n = ins_uses(x, buf), ok = 1;
                    for (int k = 0; k < n; k++) if (dl[buf[k]]) ok = 0;
                    if (!ok) continue;
                    oins_remove(&of.blk[b], x);
                    oins_before(P, P->last, x);
                    dl[x->d] = 0;
                    changed = 1;
                }
            }
        }
    }
    return changed;
}

/* ------------------------------------------------------------------ */
/* int loop counters as 64-bit indices.  A 32-bit i that the loop only
 * increments by 1, once an iteration, and that is below some X (a signed
 * i < X, or a constant below INT_MAX) on every way into the loop header,
 * never wraps: sext(i) can live in a 64-bit I beside it (I = sext(i) on the
 * way in, I += 1 next to i += 1).  Every use of i in the loop reads I
 * instead (its low 32 bits are i, and sext(i) is I itself: no movslq per
 * index), and when nothing after the loop reads i its increment goes. */
static int iv_edge_ok(int p, int h, int v)
{
    OIns *t = of.blk[p].last;
    if (!t || (t->op != I_CBR && t->op != I_JMP)) return 0;
    if (t->op == I_CBR && t->w == 4 && !t->test && t->t != t->f) {
        int cc = t->t == h ? t->sub : t->f == h ? (t->sub ^ 1) : -1;
        if (cc == OC_L && t->a == v) return 1;
        if (cc == OC_G && !t->bimm && t->b == v) return 1;
    }
    long long k;
    if (const_at_end(&of.blk[p], 0, v, &k) && (long long)(int)k < 0x7FFFFFFFLL) return 1;
    return 0;
}

/* may v (a 32-bit value) be read as the low half of a 64-bit I here? */
static int iv_use_ok(OIns *y, int v)
{
    switch (y->op) {
    case I_ALU: case I_SETCC: case I_CBR: case I_DIV:
        return y->w == 4;
    case I_CMOV:
        return y->w == 4 && y->d != v;
    case I_MOV:
        return y->w == 4;
    case I_EXT:
        return 1;
    case I_STORE:
        return y->m.base != v && y->m.index != v && y->w <= 4;
    case I_CALL:
        if (!y->callee && y->a == v) return 0;
        return 1;
    case I_RET:
        return 1;
    default:
        return 0;
    }
}

static char *iv_inl, *iv_seen;
static int *iv_wl;

/* can B run twice without passing the header h (an inner cycle)? */
static int iv_in_cycle(int B, int h)
{
    int nb = of.nblk, nw = 0, sb[4];
    for (int b = 0; b < nb; b++) iv_seen[b] = 0;
    OIns *t = of.blk[B].last;
    int ns = t && t->op != I_SWITCH ? ins_succ(t, sb) : 0;
    if (t && t->op == I_SWITCH) return 1;
    for (int j = 0; j < ns; j++)
        if (sb[j] != h && iv_inl[sb[j]] && !iv_seen[sb[j]]) { iv_seen[sb[j]] = 1; iv_wl[nw++] = sb[j]; }
    while (nw > 0) {
        int b = iv_wl[--nw];
        if (b == B) return 1;
        OIns *u = of.blk[b].last;
        if (!u) continue;
        if (u->op == I_SWITCH) {
            for (int k = 0; k < u->nargs; k++) {
                int q = u->args[k];
                if (q != h && iv_inl[q] && !iv_seen[q]) { iv_seen[q] = 1; iv_wl[nw++] = q; }
            }
            continue;
        }
        int n2 = ins_succ(u, sb);
        for (int j = 0; j < n2; j++)
            if (sb[j] != h && iv_inl[sb[j]] && !iv_seen[sb[j]]) { iv_seen[sb[j]] = 1; iv_wl[nw++] = sb[j]; }
    }
    return 0;
}

int iv_widen(void)
{
    int changed = 0;
    {
        int any = 0;
        for (int i = 0; i < of.norder && !any; i++)
            for (OIns *x = of.blk[of.order[i]].first; x && !any; x = x->next)
                if (x->op == I_ALU && x->sub == A_ADD && x->w == 4 && x->bimm && x->imm == 1 && x->a == x->d) any = 1;
        if (!any) return 0;
    }
    compute_dominators();
    onumber();
    oliveness();
    int nb = of.nblk, nv0 = of.nv;
    iv_inl = (char *)oalloc((uint32_t)(nb + 1));
    iv_seen = (char *)oalloc((uint32_t)(nb + 1));
    iv_wl = (int *)oalloc((uint32_t)(nb + 1) * 4);
    int *ndl = (int *)oalloc((uint32_t)(nv0 + 1) * 4);
    OIns **inc = (OIns **)oalloc((uint32_t)(nv0 + 1) * (uint32_t)sizeof(OIns *));
    int *incb = (int *)oalloc((uint32_t)(nv0 + 1) * 4);
    int buf[80], sb[4];
    for (int i = 0; i < nrpo; i++) {
        int latch = rpo[i];
        OIns *t = of.blk[latch].last;
        if (!t || t->op == I_SWITCH) continue;
        int ns = ins_succ(t, sb);
        for (int j = 0; j < ns; j++) {
            int h = sb[j];
            if (h == 0 || rpoidx[h] < 0 || rpoidx[h] > rpoidx[latch] || !dominates(h, latch)) continue;
            /* the natural loop latch -> h */
            for (int b = 0; b < nb; b++) iv_inl[b] = 0;
            int nw = 0;
            iv_inl[h] = 1;
            if (!iv_inl[latch]) { iv_inl[latch] = 1; iv_wl[nw++] = latch; }
            while (nw > 0) {
                int b = iv_wl[--nw];
                OBlk *k = &of.blk[b];
                for (int p = 0; p < k->npred; p++) {
                    int q = k->preds[p];
                    if (rpoidx[q] < 0 || iv_inl[q]) continue;
                    iv_inl[q] = 1;
                    iv_wl[nw++] = q;
                }
            }
            /* the loop's definitions: candidates are defined once, by v = v + 1 */
            for (int v = 0; v < nv0; v++) { ndl[v] = 0; inc[v] = 0; }
            for (int b = 0; b < nb; b++) {
                if (!iv_inl[b]) continue;
                for (OIns *x = of.blk[b].first; x; x = x->next) {
                    int n = ins_defs(x, buf);
                    for (int k = 0; k < n; k++) {
                        int v = buf[k];
                        if (v < 0 || v >= nv0) continue;
                        ndl[v]++;
                        if (x->op == I_ALU && x->sub == A_ADD && x->w == 4 && x->bimm && x->imm == 1 && x->a == v) {
                            inc[v] = x;
                            incb[v] = b;
                        }
                    }
                }
            }
            for (int v = 0; v < nv0; v++) {
                if (ndl[v] != 1 || !inc[v]) continue;
                int B = incb[v];
                /* the increment's block goes back to h under the test, once an iteration */
                if (!iv_edge_ok(B, h, v)) continue;
                {
                    int toh = 0, sb2[4];
                    int n2 = ins_succ(of.blk[B].last, sb2);
                    for (int q = 0; q < n2; q++) if (sb2[q] == h) toh = 1;
                    if (!toh) continue;
                }
                /* nothing after the increment in B but the test */
                if (inc[v]->next != of.blk[B].last) continue;
                if (iv_in_cycle(B, h)) continue;
                OBlk *H = &of.blk[h];
                int ok = 1;
                for (int p = 0; p < H->npred && ok; p++) {
                    int q = H->preds[p];
                    if (rpoidx[q] < 0) continue;
                    if (!iv_edge_ok(q, h, v)) ok = 0;
                }
                if (!ok) continue;
                /* every use in the loop can read I */
                int inside = 0;
                for (int b = 0; b < nb && ok; b++) {
                    if (rpoidx[b] < 0 || !iv_inl[b]) continue;
                    for (OIns *x = of.blk[b].first; x && ok; x = x->next) {
                        if (x == inc[v] || !uses_vreg(x, v)) continue;
                        inside++;
                        if (!iv_use_ok(x, v)) ok = 0;
                    }
                }
                if (!ok || !inside) continue;
                /* is i read after the loop (live into a block it exits to)? */
                int outside = 0;
                for (int b = 0; b < nb && !outside; b++) {
                    if (rpoidx[b] < 0 || !iv_inl[b] || !of.blk[b].last) continue;
                    OIns *u = of.blk[b].last;
                    if (u->op == I_SWITCH) {
                        for (int k = 0; k < u->nargs; k++) {
                            int q = u->args[k];
                            if (!iv_inl[q] && ((of.blk[q].live_in[v >> 5] >> (v & 31)) & 1)) outside = 1;
                        }
                        continue;
                    }
                    int n3 = ins_succ(u, sb);
                    for (int k = 0; k < n3; k++) {
                        int q = sb[k];
                        if (!iv_inl[q] && ((of.blk[q].live_in[v >> 5] >> (v & 31)) & 1)) outside = 1;
                    }
                }
                /* rewrite */
                int V = onew_vreg(8);
                of.vmulti[V] = 1;
                for (int p = 0; p < H->npred; p++) {
                    int q = H->preds[p];
                    if (rpoidx[q] < 0 || iv_inl[q]) continue;
                    OBlk *P = &of.blk[q];
                    int dup = 0;
                    for (OIns *x = P->first; x; x = x->next)
                        if (x->d == V) dup = 1;
                    if (dup) continue;
                    long long k0;
                    OIns *e;
                    if (const_at_end(P, P->last, v, &k0)) {
                        e = onew_ins(I_LI);
                        e->imm = (long long)(int)k0;
                    } else {
                        e = onew_ins(I_EXT);
                        e->sub = X_S32;
                        e->a = v;
                    }
                    e->w = 8;
                    e->d = V;
                    oins_before(P, P->last, e);
                }
                OIns *ai = onew_ins(I_ALU);
                ai->sub = A_ADD;
                ai->w = 8;
                ai->a = V;
                ai->d = V;
                ai->bimm = 1;
                ai->imm = 1;
                oins_after(&of.blk[B], inc[v], ai);
                for (int b = 0; b < nb; b++) {
                    if (!iv_inl[b]) continue;
                    for (OIns *x = of.blk[b].first; x; x = x->next) {
                        if (x == inc[v] || x == ai || !uses_vreg(x, v)) continue;
                        if (x->op == I_EXT && x->sub == X_S32 && x->a == v) {
                            x->op = I_MOV;
                            x->sub = 0;
                            x->w = 8;
                            x->a = V;
                            continue;
                        }
                        subst_use(x, v, V);
                    }
                }
                if (!outside) ins_reset(inc[v], I_NOP);
                changed = 1;
            }
        }
    }
    return changed;
}

/* ------------------------------------------------------------------ */
/* one induction variable for a loop's pointers and counters.  In a loop of
 * one block, a 64-bit Q stepping with P (Q = Q + c and P = P + c, once an
 * iteration each) is P + (Q0 - P0): its addresses become [P + D + disp], D =
 * Q - P computed before the loop.  A Q whose only other use is the exit test
 * Q ==/!= K (K a constant or a value the loop leaves alone) and that steps by
 * +-1 (or with P) becomes a test of P against the value P has then.  Q's
 * increment goes, so Q must be dead after the loop.  (while (n--) *d++ = *s++
 * keeps one register stepping instead of three.) */
static int ivm_mem_ok(OIns *y, int q)
{
    if (y->op != I_LOAD && y->op != I_STORE && y->op != I_LEA) return 0;
    if (y->op == I_STORE && !y->bimm && y->a == q) return 0;
    if (y->m.slot >= 0 || y->m.sym || y->m.str >= 0) return 0;
    if (y->m.base == q && y->m.index < 0) return 1;
    if (y->m.index == q && y->m.scale == 1 && y->m.base < 0) return 1;
    return 0;
}

static int ivm_defs_in(OBlk *H, int v)
{
    int n = 0;
    for (OIns *x = H->first; x; x = x->next) if (defs_vreg(x, v)) n++;
    return n;
}

static OIns *ivm_ins(int op, int sub, int d, int a, int b, long long imm)
{
    OIns *x = onew_ins(op);
    x->sub = sub;
    x->w = 8;
    x->d = d;
    x->a = a;
    if (op == I_MOV) return x;
    if (b < 0) { x->bimm = 1; x->imm = imm; } else x->b = b;
    return x;
}

int iv_merge(void)
{
    int changed = 0;
    {
        /* any loop of one block stepping two 64-bit values? */
        int any = 0;
        for (int i = 1; i < of.norder && !any; i++) {
            int h = of.order[i];
            OIns *t = of.blk[h].last;
            if (!t || t->op != I_CBR || t->t == t->f || (t->t != h && t->f != h)) continue;
            int n = 0;
            for (OIns *x = of.blk[h].first; x; x = x->next)
                if (x->op == I_ALU && x->w == 8 && x->bimm && x->a == x->d && (x->sub == A_ADD || x->sub == A_SUB)) n++;
            if (n >= 2) any = 1;
        }
        if (!any) return 0;
    }
    onumber();
    oliveness();
    int sb[4];
    for (int i = 1; i < of.norder; i++) {
        int h = of.order[i];
        OBlk *H = &of.blk[h];
        OIns *t = H->last;
        if (!t || t->op != I_CBR || t->t == t->f || (t->t != h && t->f != h)) continue;
        int ex = t->t == h ? t->f : t->t;
        int ok = 1, npre = 0;
        for (int p = 0; p < H->npred && ok; p++) {
            int q = H->preds[p];
            if (q == h || !of.blk[q].reach) continue;
            OIns *l = of.blk[q].last;
            /* the code before the loop goes at the end of each block entering
             * it: not into another loop's body */
            if (!l || (l->op != I_CBR && l->op != I_JMP) || l->t == q || (l->op == I_CBR && l->f == q)) { ok = 0; break; }
            npre++;
        }
        if (!ok || !npre) continue;
        /* the induction variables: one definition in the loop, v = v +- c */
        int iv[16], score[16];
        OIns *ivi[16];
        long long ivc[16];
        int niv = 0;
        for (OIns *x = H->first; x && niv < 16; x = x->next) {
            if (x->op != I_ALU || x->w != 8 || !x->bimm || x->a != x->d || x->d < 0) continue;
            if (x->sub != A_ADD && x->sub != A_SUB) continue;
            long long c = x->sub == A_ADD ? x->imm : -x->imm;
            if (c == 0 || c < -0x10000 || c > 0x10000) continue;
            if (ivm_defs_in(H, x->d) != 1) continue;
            iv[niv] = x->d;
            ivi[niv] = x;
            ivc[niv] = c;
            score[niv] = 0;
            for (OIns *y = H->first; y; y = y->next) {
                if ((y->op == I_LOAD || y->op == I_STORE || y->op == I_LEA) && y->m.base == x->d)
                    score[niv] += y->op == I_STORE ? 2 : 1;
            }
            niv++;
        }
        if (niv < 2) continue;
        int P = 0;
        for (int k = 1; k < niv; k++) if (score[k] > score[P]) P = k;
        int pv = iv[P];
        long long cp = ivc[P];
        OIns *incp = ivi[P];
        for (int k = 0; k < niv; k++) {
            if (k == P) continue;
            int qv = iv[k];
            long long cq = ivc[k];
            OIns *incq = ivi[k];
            int same = cq == cp;
            int unit = cq == 1 || cq == -1;
            if (!same && !unit) continue;
            if ((of.blk[ex].live_in[qv >> 5] >> (qv & 31)) & 1) continue;
            int nmem = 0, ncbr = 0;
            ok = 1;
            for (OIns *y = H->first; y && ok; y = y->next) {
                if (y == incq || !uses_vreg(y, qv)) continue;
                if (y == t && !t->test && t->w == 8 && (t->sub == OC_E || t->sub == OC_NE)) {
                    if (t->a == qv && (t->bimm || (t->b != qv && ivm_defs_in(H, t->b) == 0))) { ncbr++; continue; }
                    if (!t->bimm && t->b == qv && t->a != qv && ivm_defs_in(H, t->a) == 0) { ncbr++; continue; }
                }
                if (same && ivm_mem_ok(y, qv)) { nmem++; continue; }
                ok = 0;
            }
            if (!ok || (nmem && !same)) continue;
            int D = -1, E = -1;
            long long m = same ? 1 : cp * cq;
            long long aq = incq->pos < t->pos ? cq : 0, ap = incp->pos < t->pos ? cp : 0;
            int kreg = -1;
            long long kimm = 0;
            if (ncbr) {
                if (t->a == qv) { if (t->bimm) kimm = t->imm; else kreg = t->b; }
                else kreg = t->a;
            }
            if (nmem) { D = onew_vreg(8); of.vmulti[D] = 1; }
            if (ncbr) { E = onew_vreg(8); of.vmulti[E] = 1; }
            for (int p = 0; p < H->npred; p++) {
                int q = H->preds[p];
                if (q == h || !of.blk[q].reach) continue;
                OBlk *Q = &of.blk[q];
                int n = ins_succ(Q->last, sb), toh = 0;
                for (int j = 0; j < n; j++) if (sb[j] == h) toh = 1;
                if (!toh) continue;
                if (D >= 0) oins_before(Q, Q->last, ivm_ins(I_ALU, A_SUB, D, qv, pv, 0));
                if (E >= 0 && (m == 1 || m == -1)) {
                    /* E = P0 + m * (K - aq - Q0) + ap:
                     *   m = 1:  (P0 - Q0) + K + (ap - aq)
                     *   m = -1: (P0 + Q0) - K + (ap + aq) */
                    long long c0 = m == 1 ? ap - aq : ap + aq;
                    oins_before(Q, Q->last, ivm_ins(I_ALU, m == 1 ? A_SUB : A_ADD, E, pv, qv, 0));
                    if (kreg >= 0) oins_before(Q, Q->last, ivm_ins(I_ALU, m == 1 ? A_ADD : A_SUB, E, E, kreg, 0));
                    else c0 += m == 1 ? kimm : -kimm;
                    if (c0 && c0 >= -0x7FFFFFFFLL && c0 <= 0x7FFFFFFFLL)
                        oins_before(Q, Q->last, ivm_ins(I_ALU, A_ADD, E, E, -1, c0));
                    else if (c0) {
                        int c = onew_vreg(8);
                        OIns *li = onew_ins(I_LI);
                        li->w = 8;
                        li->d = c;
                        li->imm = c0;
                        oins_before(Q, Q->last, li);
                        oins_before(Q, Q->last, ivm_ins(I_ALU, A_ADD, E, E, c, 0));
                    }
                } else if (E >= 0) {
                    /* E = P0 + m * (K - aq - Q0) + ap */
                    if (kreg < 0) {
                        OIns *li = onew_ins(I_LI);
                        li->w = 8;
                        li->d = E;
                        li->imm = kimm - aq;
                        oins_before(Q, Q->last, li);
                    } else if (aq) oins_before(Q, Q->last, ivm_ins(I_ALU, A_ADD, E, kreg, -1, -aq));
                    else oins_before(Q, Q->last, ivm_ins(I_MOV, 0, E, kreg, -1, 0));
                    oins_before(Q, Q->last, ivm_ins(I_ALU, A_SUB, E, E, qv, 0));
                    if (m != 1) oins_before(Q, Q->last, ivm_ins(I_ALU, A_MUL, E, E, -1, m));
                    oins_before(Q, Q->last, ivm_ins(I_ALU, A_ADD, E, E, pv, 0));
                    if (ap) oins_before(Q, Q->last, ivm_ins(I_ALU, A_ADD, E, E, -1, ap));
                }
            }
            for (OIns *y = H->first; y; y = y->next) {
                if (y == incq || !uses_vreg(y, qv)) continue;
                if (y == t) {
                    t->a = pv;
                    t->b = E;
                    t->bimm = 0;
                    t->imm = 0;
                    continue;
                }
                long long adj = (incq->pos < y->pos ? cq : 0) - (incp->pos < y->pos ? cp : 0);
                y->m.base = pv;
                y->m.index = D;
                y->m.scale = 1;
                y->m.disp += adj;
            }
            ins_reset(incq, I_NOP);
            changed = 1;
        }
    }
    return changed;
}
