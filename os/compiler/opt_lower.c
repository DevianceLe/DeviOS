/* opt_lower.c -- the optimizer's front half: typed AST -> IR.
 *
 * opt_func() is the entry point x64.c calls at -O1/-O2.  This file has the
 * statements, calls and inlining; expressions are in opt_low_expr.c, the
 * per-function arena and the IR building blocks in opt_ir.c (cc64.h documents
 * the AST).  A node the optimizer does not know calls ofail(), and the function is compiled by x64.c's -O0 code instead.
 *
 * Lowering choices:
 *   - Locals whose address is never taken (and not volatile, not aggregates)
 *     become vregs; the rest get frame slots.
 *   - Expressions use x86 addressing modes directly (base + index*scale +
 *     disp, symbol, slot), immediates, and fold constants as they go.
 *   - Conditions lower to compare-and-branch; loops are rotated (the test
 *     sits at the bottom, guarded once at the top).
 *   - switch: a jump table when the cases are dense, else a binary search.
 *   - Calls to static inline functions, and to small functions of the same
 *     file (not weak, no asm), are inlined by lowering the callee's body in
 *     place.  The size limit (AST nodes, counting the inline functions the
 *     body calls) is larger in loops, and 160 for a function without loops
 *     that gets a local's address (scalar replacement).
 *
 * Plain C (the round-start compiler's subset), freestanding. */
#include "opt_lower.h"

int cc_opt_level;
int cc_opt_size;
#ifndef SIZE_INL
#define SIZE_INL 6
#endif
#ifndef SIZE_LOC
#define SIZE_LOC 160
#endif         /* -Os: -O1 that inlines only what is smaller than a call */
OFunc of;
int ofailed;
const char *ofail_why;
int opt_debug;
int opt_stat_done, opt_stat_fallback;     /* functions compiled by the optimizer / left to -O0 */
const char *opt_stat_last_why;
const char *opt_stat_last_fn;

/* ------------------------------------------------------------------ */
/* calls and inlining */

static int ast_cost_bad;
static int ast_cost_asm;
static int ast_cost_loop;     /* a loop in the body */
static int ast_cost_call;     /* a call that stays a call */
static int ast_cost_depth;

static int ast_cost(Node *n, int limit);

static int ast_cost_chain(Node *n, int limit)
{
    int c = 0;
    for (; n && c <= limit; n = n->next) c += ast_cost(n, limit - c);
    return c;
}

static int ast_cost(Node *n, int limit)
{
    if (!n || limit < 0) return 0;
    int c = 1;
    switch (n->kind) {
    case N_frameaddr: ast_cost_bad = 1; break;
    case N_asm: c += 4; ast_cost_asm = 1; break;
    case N_call: {
        /* a call to a static inline function costs what it will expand to */
        Node *f = n->a;
        c += 3;
        if (ast_cost_depth < 3 && f && f->kind == N_ident && f->sym && f->sym->kind == SK_FUNC &&
            f->sym->is_inline && f->sym->func && f->sym->func->a) {
            ast_cost_depth++;
            c += ast_cost(f->sym->func->a, limit - c);
            ast_cost_depth--;
        } else ast_cost_call = 1;
        break;
    }
    case N_for: case N_while: case N_do: ast_cost_loop = 1; break;
    case N_switch: c += 4; break;
    case N_intlit: case N_charlit: case N_ident: case N_cast: case N_member: c = 0; break;
    default: break;
    }
    c += ast_cost(n->a, limit - c);
    c += ast_cost(n->b, limit - c);
    c += ast_cost(n->c, limit - c);
    if (n->kind == N_block || n->kind == N_for) c += ast_cost_chain(n->decls, limit - c);
    if (n->kind == N_call || n->kind == N_asm) c += ast_cost_chain(n->params, limit - c);
    if (n->kind == N_vardecl && n->sym && n->sym->kind == SK_LOCAL) c += ast_cost_chain(n->a, limit - c);
    return c;
}

/* what the optimizer does not handle, anywhere in a function's body */
static const char *opt_ast_why;
static int opt_ast_pad;   /* it has landing pads: not inlined, its lists of types are its own */
static int opt_ast_walk(Node *n, int depth)
{
    for (; n; n = n->next) {
        if (depth > 2000) { opt_ast_why = "nesting"; return 0; }
        if (cc_cxx && n->kind == N_ehpad) opt_ast_pad = 1;
        else if ((int)n->kind > (int)N_frameaddr && !(cc_cxx && (n->kind == N_ehsel || n->kind == N_stmtexpr))) { opt_ast_why = "new node"; return 0; }
        /* __int128: a scalar over 8 bytes */
        if (n->type && n->type->kind != T_struct && n->type->kind != T_array && n->type->kind != T_func &&
            n->type->kind != T_void && n->type->size > 8) { opt_ast_why = "128-bit value"; return 0; }
        if (n->kind == N_case && n->b) { opt_ast_why = "case range"; return 0; }
        /* thread-local objects and floating point: the -O0 path */
        if (n->kind == N_ident && n->sym && n->sym->is_tls) { opt_ast_why = "thread-local object"; return 0; }
        if (n->kind == N_atomic && n->ival) { opt_ast_why = "atomic fetch-op"; return 0; }
        /* a floating value, or a struct holding one (its eightbytes may go in xmm registers) */
        if (n->type && cc64_has_float(n->type)) { opt_ast_why = "floating point"; return 0; }
        if (n->kind == N_ident && n->sym && n->sym->type && cc64_has_float(n->sym->type)) { opt_ast_why = "floating point"; return 0; }
#ifdef OPT_R4CC_AST
        if (n->kind == N_member && n->field && (n->field->is_bitfield || n->field->bit_width)) {
            opt_ast_why = "bit-field";
            return 0;
        }
        if (n->type && n->type->is_bool && n->kind != N_ident && n->kind != N_member && n->kind != N_deref &&
            n->kind != N_index) {
            opt_ast_why = "_Bool conversion";
            return 0;
        }
        if (n->frame_aux) { opt_ast_why = "struct value in a register pair"; return 0; }
        if (n->kind == N_func && n->op) { opt_ast_why = "variadic definition"; return 0; }
#endif
        if (!opt_ast_walk(n->a, depth + 1) || !opt_ast_walk(n->b, depth + 1) || !opt_ast_walk(n->c, depth + 1))
            return 0;
        if (!opt_ast_walk(n->decls, depth + 1) || !opt_ast_walk(n->params, depth + 1)) return 0;
    }
    return 1;
}

int opt_ast_check(Node *fn)
{
    opt_ast_why = 0;
    opt_ast_pad = 0;
    for (Node *p = fn->params; p; p = p->next)
        if (p->sym && p->sym->type && tsize(p->sym->type) > 8) { opt_ast_why = "parameter over 8 bytes"; return 0; }
    /* floating point: the -O0 path */
    for (Node *p = fn->params; p; p = p->next)
        if (p->type && cc64_has_float(p->type)) { opt_ast_why = "floating parameter"; return 0; }
    if (fn->type && fn->type->fret && cc64_has_float(fn->type->fret)) { opt_ast_why = "floating return value"; return 0; }
    if (fn->align_attr) { opt_ast_why = "a local aligned to more than 16"; return 0; }   /* x64.c realigns */
    if (!opt_ast_walk(fn->a, 0)) return 0;
#ifdef OPT_R4CC_AST
    if (fn->frame_aux || fn->op) { opt_ast_why = "struct return or variadic"; return 0; }
    for (Node *p = fn->params; p; p = p->next)
        if (p->op > 1) { opt_ast_why = "parameter in two registers"; return 0; }
#endif
    return 1;
}

static OMap costs;        /* callee fn -> cost + 1 (0: not inlinable) */

static int inline_ok(Node *call)
{
    Node *f = call->a;
    if (f->kind != N_ident || !f->sym || f->sym->kind != SK_FUNC || f->type->kind != T_func) return 0;
    CcSym *s = f->sym;
    Node *fn = s->func;
    if (!fn || !fn->a) return 0;
    if (s->type->fvariadic || !s->type->fproto) return 0;
    if (call->op) return 0;
    int limit;
    /* static inline functions; and small functions of this file (not weak:
     * the linker may replace those); in a loop a bigger body pays, outside
     * one the code size counts */
    int inloop = cur_loop > 0;
    if (s->is_inline) limit = cc_opt_level >= 2 ? (inloop ? 400 : 60) : (inloop ? 200 : 40);
    else if (s->is_weak) return 0;
    else limit = cc_opt_level >= 2 ? (inloop ? 40 : 16) : (inloop ? 30 : 12);
    if (cc_opt_size) limit = SIZE_INL;
    int cost, flags;
    if (!map_get(&costs, fn, 0, &cost)) {
        ast_cost_bad = 0;
        ast_cost_asm = 0;
        ast_cost_loop = 0;
        ast_cost_call = 0;
        ast_cost_depth = 0;
        int c = ast_cost(fn->a, 100000);
        cost = ast_cost_bad ? 0 : c + 1;
        if (!opt_ast_check(fn) || opt_ast_pad) cost = 0;
        /* asm in a function not declared inline may depend on its own frame */
        if (ast_cost_asm && !s->is_inline) cost = 0;
        map_put(&costs, fn, 0, cost);
        map_put(&costs, fn, 1, ast_cost_loop | ast_cost_call << 1);
    }
    if (!map_get(&costs, fn, 1, &flags)) flags = 3;
    /* a local's address as an argument to a function without loops:
     * inlined, the local can live in registers (scalar replacement), so a
     * bigger body pays */
    for (Node *a = call->params; a && !(flags & 1); a = a->next) {
        Node *e = a;
        while (e && e->kind == N_cast) e = e->a;
        if (e && e->kind == N_addr) {
            Node *t = e->a;
            while (t && t->kind == N_member) t = t->a;
            if (t && t->kind == N_ident && t->sym && t->sym->kind == SK_LOCAL) { if (limit < SIZE_LOC) limit = SIZE_LOC; break; }
        }
    }
    if (s->section) return 0;
    for (int i = 0; i < nframes; i++) if (frames[i].fn == fn) return 0;
    if (nframes >= MAXINL - 1) return 0;
    if (p_streq(s->name, "main")) return 0;
    int np = 0, na = 0;
    for (Node *p = fn->params; p; p = p->next) np++;
    for (Node *a = call->params; a; a = a->next) na++;
    if (np != na) return 0;
    if (fn->type->fret && fn->type->fret->kind == T_struct) return 0;
    if (!cost || cost - 1 > limit) return 0;
    if (inl_budget < cost * 4) return 0;
    inl_budget -= cost * 4;
    return 1;
}

static int label_block(int id);

/* where an exception out of the call n goes on */
static void eh_way(Node *n, OIns *i)
{
    OFrame *fr = &frames[nframes - 1];
    i->how = CALL_PASS;
    i->pad = 0;
    i->cpad = 0;
    if (!cc_cxx) return;
    if (n->sval) {
        i->cpad = (CcPad *)(void *)n->sval;
        i->pad = label_block(i->cpad->label) + 1;
    } else if (n->slen != CALL_PASS) i->how = (int)n->slen;
    else { i->how = fr->how; i->pad = fr->pad; i->cpad = fr->cpad; }
}

static int linline(Node *n)
{
    Node *fn = n->a->sym->func;
    Node *args[64];
    int av[64];
    int na = 0;
    for (Node *a = n->params; a; a = a->next) {
        if (na >= 64) { ofail(n, "too many arguments"); return -1; }
        args[na++] = a;
    }
    for (int i = na - 1; i >= 0; i--) av[i] = ll(args[i]);
    if (ofailed) return -1;
    scan_func(fn);
    int my = ++ninst;
    int saved_inst = inst;
    inst = my;
    /* bind the parameters */
    int k = 0;
    for (Node *p = fn->params; p; p = p->next, k++) {
        CcSym *ps = p->sym;
        int b = local_get(ps);
        Type *pt = ps->type;
        if (b >= 0) mov_to(b, av[k], wid(pt));
        else {
            OMem m;
            omem_clear(&m);
            m.slot = -(b + 2);
            if (pt->kind == T_struct) { ofail(n, "struct parameter"); inst = saved_inst; return -1; }
            store(tsize(pt), &m, av[k], 0);
        }
    }
    OIns way;
    eh_way(n, &way);
    OFrame *fr = &frames[nframes++];
    fr->fn = fn;
    fr->inst = my;
    fr->how = way.how;
    fr->pad = way.pad;
    fr->cpad = way.cpad;
    fr->retblk = onew_block();
    Type *rt = fn->type->fret;
    if (rt && rt->kind != T_void) {
        fr->retw = wid(rt);
        fr->retv = onew_vreg(fr->retw);
        of.vmulti[fr->retv] = 1;
    } else {
        fr->retv = -1;
        fr->retw = 4;
    }
    fr->labels = (int *)oalloc((fn->slen + 1) * 4);
    for (uint32_t i = 0; i < fn->slen; i++) fr->labels[i] = -1;
    int saved_nbrk = nbrk, saved_ncont = ncont, saved_nsws = nsws;
    nbrk = 0;
    ncont = 0;
    nsws = 0;
    /* break / continue / case of the caller never cross into the callee */
    int bstack[MAXNEST], cstack[MAXNEST];
    for (int i = 0; i < saved_nbrk; i++) bstack[i] = brk_st[i];
    for (int i = 0; i < saved_ncont; i++) cstack[i] = cont_st[i];
    OSw *swsave = (OSw *)oalloc((uint32_t)(saved_nsws + 1) * (uint32_t)sizeof(OSw));
    for (int i = 0; i < saved_nsws; i++) swsave[i] = sws[i];
    ls(fn->a);
    jmp(fr->retblk);
    start(fr->retblk);
    for (int i = 0; i < saved_nbrk; i++) brk_st[i] = bstack[i];
    for (int i = 0; i < saved_ncont; i++) cont_st[i] = cstack[i];
    for (int i = 0; i < saved_nsws; i++) sws[i] = swsave[i];
    nbrk = saved_nbrk;
    ncont = saved_ncont;
    nsws = saved_nsws;
    nframes--;
    inst = saved_inst;
    for (Node *v = fn->decls; v; v = v->next) note_sym(v->sym);
    if (fr->retv < 0) return -1;
    return fr->retv;
}

int lcall(Node *n)
{
    if (n->type && n->type->kind == T_struct) { ofail(n, "struct return"); return -1; }
    if (cc_opt_level >= 1 && inline_ok(n)) return linline(n);
    Node *args[64];
    int na = 0;
    for (Node *a = n->params; a; a = a->next) {
        if (na >= 64) { ofail(n, "too many call arguments"); return -1; }
        if (a->type && is_aggr(a->type) && a->type->kind == T_struct) { ofail(n, "struct argument"); return -1; }
        args[na++] = a;
    }
    int *av = (int *)oalloc((uint32_t)(na + 1) * 4);
    for (int i = na - 1; i >= 0; i--) {
        av[i] = ll(args[i]);
        if (av[i] < 0) { ofail(n, "void argument"); return -1; }
    }
    Node *f = n->a;
    int direct = f->kind == N_ident && f->sym && f->sym->kind == SK_FUNC && f->type->kind == T_func;
    int fv = -1;
    if (!direct) fv = ll(f);
    OIns *i = emit(I_CALL);
    i->args = av;
    i->nargs = na;
    i->variadic = n->op ? 1 : 0;
    eh_way(n, i);
    if (direct) i->callee = f->sym;
    else i->a = fv;
    Type *rt = n->type;
    if (rt && rt->kind != T_void) {
        uint32_t rs = tsize(rt);
        i->d = onew_vreg(rs == 8 ? 8 : 4);
        ovdef[i->d] = i;
        i->rsz = (int)rs;
        i->sg = cc64_is_signed(rt);
    }
    of.has_call = 1;
    if (i->pad) {
        /* it ends its block: an exception goes to the pad */
        int nx = onew_block();
        i->f = i->pad - 1;
        i->t = nx;
        start(nx);
    }
    return i->d;
}

/* ------------------------------------------------------------------ */
/* statements */
static int label_block(int id)
{
    OFrame *fr = &frames[nframes - 1];
    if (id < 0 || (uint32_t)id >= fr->fn->slen) { ofail(0, "bad label"); return onew_block(); }
    if (fr->labels[id] < 0) fr->labels[id] = onew_block();
    return fr->labels[id];
}

static void local_init(Node *n)
{
    CcSym *s = n->sym;
    int b = local_get(s);
    if (b >= 0) {
        Node *it = n->a;
        if (!it || it->next || it->ival != 0 || !is_scalar_t(it->type)) { ofail(n, "register local initializer"); return; }
        int v = ll(it->b);
        mov_to(b, v, wid(s->type));
        return;
    }
    int slot = -(b + 2);
    uint32_t size = cc64_size(s->type);
    if (n->op) {
        OIns *z = emit(I_ZERO);
        omem_clear(&z->m);
        z->m.slot = slot;
        z->imm = size;
    }
    for (Node *it = n->a; it; it = it->next) {
        Type *lt = it->type;
        OMem m;
        omem_clear(&m);
        m.slot = slot;
        m.disp = (long long)it->ival;
        if (lt->kind == T_array) {
            if (!it->b || it->b->kind != N_strlit) { ofail(n, "array initializer"); return; }
            uint32_t len = cc64_size(it->b->type);      /* the string and its zero unit */
            if (len > cc64_size(lt)) len = cc64_size(lt);
            OMem sm;
            omem_clear(&sm);
            sm.str = (int)it->b->ival;
            copy_mem(&m, lea_of(&sm), len);
        } else if (lt->kind == T_struct) {
            int src = ll(it->b);
            copy_mem(&m, src, cc64_size(lt));
        } else {
            int v = ll(it->b);
            store(tsize(lt), &m, v, 0);
        }
    }
}

static int case_cmp_less(Node *x, Node *y, int sg)
{
    if (sg) return (long long)x->val64 < (long long)y->val64;
    return x->val64 < y->val64;
}

/* binary search over sorted cases [lo, hi) */
static void switch_tree(int v, int w, int sg, Node **cv, int *cb, int lo, int hi, int def)
{
    while (hi - lo > 0 && !ofailed) {
        if (hi - lo <= 4) {
            for (int i = lo; i < hi; i++) {
                int nx = onew_block();
                long long c = norm((long long)cv[i]->val64, w);
                cbr(OC_E, w, v, li(c, w), 0, cb[i], nx);
                start(nx);
            }
            jmp(def);
            return;
        }
        int mid = (lo + hi) / 2;
        long long c = norm((long long)cv[mid]->val64, w);
        int nx = onew_block(), right = onew_block();
        cbr(OC_E, w, v, li(c, w), 0, cb[mid], nx);
        start(nx);
        int left = onew_block();
        cbr(sg ? OC_L : OC_B, w, v, li(c, w), 0, left, right);
        start(right);
        switch_tree(v, w, sg, cv, cb, mid + 1, hi, def);
        start(left);
        hi = mid;
    }
    jmp(def);
}

static void lswitch(Node *n)
{
    int v = ll(n->a);
    Type *t = n->a->type;
    int w = wid(t);
    int sg = cc64_is_signed(t);
    int ncase = 0;
    for (Node *c = n->case_next; c; c = c->case_next) ncase++;
    Node **cv = (Node **)oalloc((uint32_t)(ncase + 1) * (uint32_t)sizeof(Node *));
    int *cb = (int *)oalloc((uint32_t)(ncase + 1) * 4);
    int k = ncase;
    for (Node *c = n->case_next; c; c = c->case_next) cv[--k] = c;
    for (int i = 0; i < ncase; i++) cb[i] = onew_block();
    int lb = onew_block();
    int def = n->default_case ? onew_block() : lb;
    if (nsws >= MAXNEST) { ofail(n, "switch nesting"); return; }
    OSw *sw = &sws[nsws++];
    sw->sw = n;
    sw->cases = cv;
    sw->blks = cb;
    sw->ncase = ncase;
    sw->defblk = def;
    /* sorted copy for the dispatch */
    Node **sv = (Node **)oalloc((uint32_t)(ncase + 1) * (uint32_t)sizeof(Node *));
    int *sb = (int *)oalloc((uint32_t)(ncase + 1) * 4);
    for (int i = 0; i < ncase; i++) { sv[i] = cv[i]; sb[i] = cb[i]; }
    for (int i = 1; i < ncase; i++) {
        Node *x = sv[i];
        int xb = sb[i];
        int j = i - 1;
        while (j >= 0 && case_cmp_less(x, sv[j], sg)) { sv[j + 1] = sv[j]; sb[j + 1] = sb[j]; j--; }
        sv[j + 1] = x;
        sb[j + 1] = xb;
    }
    long long c;
    if (vconst(v, &c)) {
        int to = def;
        for (int i = 0; i < ncase; i++) if (norm((long long)sv[i]->val64, w) == norm(c, w)) to = sb[i];
        jmp(to);
    } else if (ncase >= 4) {
        long long lo = norm((long long)sv[0]->val64, w), hi = norm((long long)sv[ncase - 1]->val64, w);
        unsigned long long range = (unsigned long long)hi - (unsigned long long)lo;
        if (w == 4) range &= 0xFFFFFFFFull;
        if (range < 4096 && range <= (unsigned long long)ncase * 3 + 8) {
            int x = alu(A_SUB, w, v, li(lo, w));
            if (w == 4) x = ext(X_U32, x);
            int inr = onew_block();
            cbr(OC_A, 8, x, li((long long)range, 8), 0, def, inr);
            start(inr);
            int n_ent = (int)range + 1;
            int *tab = (int *)oalloc((uint32_t)(n_ent + 1) * 4);
            for (int i = 0; i < n_ent; i++) tab[i] = def;
            for (int i = 0; i < ncase; i++) {
                long long d = norm((long long)sv[i]->val64, w) - lo;
                if (w == 4) d = (long long)((unsigned long long)d & 0xFFFFFFFFull);
                tab[d] = sb[i];
            }
            OIns *s = emit(I_SWITCH);
            s->a = x;
            s->d = onew_vreg(8);
            s->args = tab;
            s->nargs = n_ent;
        } else switch_tree(v, w, sg, sv, sb, 0, ncase, def);
    } else switch_tree(v, w, sg, sv, sb, 0, ncase, def);
    if (nbrk >= MAXNEST) { ofail(n, "nesting"); return; }
    brk_st[nbrk++] = lb;
    cur = -1;
    ls(n->b);
    nbrk--;
    nsws--;
    if (n->default_case && of.blk[def].placed < 0) { start(def); }
    start(lb);
}

static int case_block(Node *c)
{
    if (!nsws) { ofail(c, "case outside switch"); return onew_block(); }
    OSw *sw = &sws[nsws - 1];
    if (c->kind == N_default) {
        if (sw->sw->default_case != c) { ofail(c, "stray default"); return onew_block(); }
        return sw->defblk;
    }
    for (int i = 0; i < sw->ncase; i++) if (sw->cases[i] == c) return sw->blks[i];
    ofail(c, "stray case");
    return onew_block();
}

static void lloop_body(Node *body, int lb, int lc_)
{
    if (nbrk >= MAXNEST || ncont >= MAXNEST) { ofail(body, "nesting"); return; }
    brk_st[nbrk++] = lb;
    cont_st[ncont++] = lc_;
    cur_loop++;
    ls(body);
    cur_loop--;
    nbrk--;
    ncont--;
}

/* (cc-dwarf) -g: the instructions made from here on come from n's line (in the function itself; an inlined
 * function's code counts as the line of its call) */
static void dline(Node *n)
{
    if (cc_debug && n && n->line > 0 && nframes == 1) { opt_dline = n->line; opt_dfile = n->file; }
}

void ls(Node *n)
{
    if (!n || ofailed) return;
    if (n->kind != N_block) dline(n);
    switch (n->kind) {
    case N_block:
        for (Node *s = n->decls; s && !ofailed; s = s->next) ls(s);
        return;
    case N_vardecl:
        if (n->sym && n->sym->kind == SK_LOCAL) local_init(n);
        else if (n->sym) note_sym(n->sym);
        return;
    case N_exprstmt:
        if (n->a) ll(n->a);
        return;
    case N_nullstmt:
        return;
    case N_return: {
        OFrame *fr = &frames[nframes - 1];
        int v = -1;
        if (n->a) v = ll(n->a);
        if (nframes > 1) {
            if (fr->retv >= 0 && v >= 0) mov_to(fr->retv, v, fr->retw);
            jmp(fr->retblk);
        } else {
            OIns *i = emit(I_RET);
            Type *rt = fr->fn->type->fret;
            i->a = (rt && rt->kind != T_void) ? v : -1;
        }
        cur = -1;
        return;
    }
    case N_if: {
        int lt = onew_block(), lf = onew_block();
        lc(n->a, lt, lf);
        start(lt);
        ls(n->b);
        if (n->c) {
            int lx = onew_block();
            jmp(lx);
            start(lf);
            ls(n->c);
            start(lx);
        } else start(lf);
        return;
    }
    case N_while: {
        /* the body and the bottom test are one loop level deeper (spill weights) */
        int lb = onew_block();
        cur_loop++;
        int body = onew_block(), lcn = onew_block();
        cur_loop--;
        lc(n->a, body, lb);
        start(body);
        lloop_body(n->b, lb, lcn);
        start(lcn);
        cur_loop++;
        dline(n->a);
        lc(n->a, body, lb);
        cur_loop--;
        start(lb);
        return;
    }
    case N_do: {
        int lb = onew_block();
        cur_loop++;
        int body = onew_block(), lcn = onew_block();
        cur_loop--;
        start(body);
        lloop_body(n->b, lb, lcn);
        start(lcn);
        cur_loop++;
        dline(n->a);
        lc(n->a, body, lb);
        cur_loop--;
        start(lb);
        return;
    }
    case N_for: {
        for (Node *s = n->decls; s && !ofailed; s = s->next) ls(s);
        int lb = onew_block();
        cur_loop++;
        int body = onew_block(), lcn = onew_block();
        cur_loop--;
        dline(n->a);
        if (n->a) lc(n->a, body, lb);
        start(body);
        lloop_body(n->c, lb, lcn);
        start(lcn);
        cur_loop++;
        dline(n->b);
        if (n->b) ll(n->b);
        dline(n->a);
        if (n->a) lc(n->a, body, lb);
        else jmp(body);
        cur_loop--;
        start(lb);
        return;
    }
    case N_switch:
        lswitch(n);
        return;
    case N_case: case N_default: {
        int b = case_block(n);
        start(b);
        ls(n->a);
        return;
    }
    case N_label: {
        int b = label_block((int)n->ival);
        start(b);
        ls(n->a);
        return;
    }
    case N_ehpad: {
        start(label_block((int)n->ival));
        OIns *p = emit(I_EHPAD);
        p->args = (int *)oalloc(8);
        p->nargs = 2;
        p->args[0] = onew_vreg(8);
        p->args[1] = onew_vreg(4);
        int a = local_get(n->a->sym), b = local_get(n->b->sym);
        if (a < 0 || b < 0) { ofail(n, "a landing pad's locals"); return; }
        mov_to(a, p->args[0], 8);
        mov_to(b, p->args[1], 4);
        return;
    }
    case N_goto:
        jmp(label_block((int)n->ival));
        cur = -1;
        return;
    case N_break:
        if (!nbrk) { ofail(n, "break outside a loop"); return; }
        jmp(brk_st[nbrk - 1]);
        cur = -1;
        return;
    case N_continue:
        if (!ncont) { ofail(n, "continue outside a loop"); return; }
        jmp(cont_st[ncont - 1]);
        cur = -1;
        return;
    case N_asm:
        lasm(n);
        return;
    default:
        break;
    }
    ofail(n, "unsupported statement node");
}


/* the whole function */
int olower(Node *fn)
{
    CcSym *s = fn->sym;
    map_init(&locals, 256);
    map_init(&addrtaken, 64);
    map_init(&scanned, 16);
    map_init(&statics, 16);
    map_init(&costs, 16);
    nstat = 0;
    inst = 0;
    ninst = 0;
    nbrk = 0;
    ncont = 0;
    nsws = 0;
    nframes = 0;
    cur_loop = 0;
    cur = -1;
    inl_budget = 6000;
    scan_func(fn);
    OFrame *fr = &frames[nframes++];
    fr->fn = fn;
    fr->inst = 0;
    fr->how = CALL_PASS;
    fr->pad = 0;
    fr->cpad = 0;
    fr->retv = -1;
    fr->retblk = -1;
    fr->retw = 4;
    fr->labels = (int *)oalloc((fn->slen + 1) * 4);
    for (uint32_t i = 0; i < fn->slen; i++) fr->labels[i] = -1;

    int entry = onew_block();
    start(entry);
    dline(fn);
    /* the parameters */
    int np = 0;
    for (Node *p = fn->params; p; p = p->next) np++;
    int *pv = (int *)oalloc((uint32_t)(np + 1) * 4);
    int nreg = np > 6 ? 6 : np;
    int k = 0;
    for (Node *p = fn->params; p; p = p->next, k++) {
        Type *pt = p->sym->type;
        if (!is_scalar_t(pt)) { ofail(fn, "parameter type"); return 0; }
        if (k < 6) {
            int b = local_get(p->sym);
            if (b >= 0) pv[k] = b;
            else pv[k] = onew_vreg(8);
        } else {
            /* stack argument: a fixed slot */
            int b;
            if (map_get(&locals, p->sym, 0, &b)) { ofail(fn, "param twice"); return 0; }
            int sl = onew_slot(8, 8);
            of.slot[sl].fixed = 1;
            of.slot[sl].off = 16 + 8 * (k - 6);
            if (reg_candidate(p->sym)) {
                b = onew_vreg(wid(pt));
                of.vmulti[b] = 1;
                map_put(&locals, p->sym, 0, b);
                pv[k] = b;
            } else {
                map_put(&locals, p->sym, 0, -(sl + 2));
                pv[k] = -(sl + 2);
            }
        }
    }
    if (nreg) {
        OIns *pi = emit(I_PARAMS);
        pi->args = pv;
        pi->nargs = nreg;
    }
    k = 0;
    for (Node *p = fn->params; p; p = p->next, k++) {
        Type *pt = p->sym->type;
        uint32_t sz = tsize(pt);
        int b = local_get(p->sym);
        if (k < 6) {
            if (b < 0) {
                OMem m;
                omem_clear(&m);
                m.slot = -(b + 2);
                store(sz, &m, pv[k], 0);
            } else if (sz == 1 || sz == 2) {
                OIns *e = emit(I_EXT);
                e->sub = sz == 1 ? (cc64_is_signed(pt) ? X_S8 : X_U8) : (cc64_is_signed(pt) ? X_S16 : X_U16);
                e->d = b;
                e->a = b;
                e->w = 4;
            }
        } else if (b >= 0) {
            /* load the stack argument into its register */
            int sl = -1;
            for (int i = 0; i < of.nslot; i++)
                if (of.slot[i].fixed && of.slot[i].off == 16 + 8 * (k - 6)) sl = i;
            OMem m;
            omem_clear(&m);
            m.slot = sl;
            OIns *ld = emit(I_LOAD);
            ld->d = b;
            ld->m = m;
            ld->w = (int)sz;
            ld->sg = cc64_is_signed(pt);
        }
    }
    ls(fn->a);
    if (ofailed) return 0;
    if (cur >= 0 && !is_terminated(cur)) {
        if (cc_debug && fn->a && dw_blk_eline(fn->a) > 0) { opt_dline = dw_blk_eline(fn->a); opt_dfile = fn->a->file; }
        OIns *r = emit(I_RET);
        if (p_is_main(s)) r->a = li(0, 4);
    }
    for (int i = 0; i < nstat; i++) x64_emit_object(stat_list[i]);
    return !ofailed;
}

static int opt_func1(Node *fn, int sec);

/* (cc-dwarf) -g: where a local of the function just written lives.  1 (and *off, from rbp) when it is in a
 * frame slot the code still uses: then the slot is its home for the whole function (stores to memory stay).
 * 0 when it lives in registers, was split into them (sra) or is never used: no location, gdb says so. */
int opt_local_home(CcSym *s, int32_t *off)
{
    int v;
    if (!s || !map_get(&locals, s, 0, &v) || v >= -1) return 0;
    int k = -(v + 2);
    if (k < 0 || k >= of.nslot) return 0;
    int used = 0;
    for (int i = 0; i < of.norder && !used; i++)
        for (OIns *x = of.blk[of.order[i]].first; x; x = x->next)
            if (x->op != I_PMOV && x->m.slot == k) { used = 1; break; }
    if (!used) return 0;
    *off = of.slot[k].off;
    return 1;
}

/* ------------------------------------------------------------------ */
/* the entry point */

int opt_func(Node *fn, int sec)
{
    int r = opt_func1(fn, sec);
    if (r) opt_stat_done++;
    else {
        opt_stat_fallback++;
        opt_stat_last_why = ofail_why ? ofail_why : "emit";
        opt_stat_last_fn = fn && fn->sym ? fn->sym->name : "?";
        if (opt_debug) {
            syscall_print("opt: fallback ");
            syscall_print(opt_stat_last_fn);
            syscall_print(": ");
            syscall_print(opt_stat_last_why);
            syscall_print("\n");
        }
    }
    return r;
}

static int opt_func1(Node *fn, int sec)
{
    if (!fn || !fn->sym || !fn->a) return 0;
    ofail_why = 0;
    if (fn->sym->type->fvariadic) { ofail_why = "variadic definition"; return 0; }
    if (fn->sym->type->fret && fn->sym->type->fret->kind == T_struct) { ofail_why = "struct return"; return 0; }
    if (!opt_ast_check(fn)) { ofail_why = opt_ast_why; return 0; }
    oarena_reset();
    OFunc z;
    uint8_t *zp = (uint8_t *)&z;
    for (uint32_t i = 0; i < (uint32_t)sizeof(OFunc); i++) zp[i] = 0;
    of = z;
    of.fn = fn;
    ovdef = 0;
    ofailed = 0;
    ofail_why = 0;
    int nerr0 = cc_nerrors;
    int lowered = olower(fn);
    opt_dline = 0;                         /* (cc-dwarf) what the passes make has no line of its own */
    opt_dfile = 0;
    if (!lowered || ofailed) return 0;
    if (opt_debug) odump("lowered");
    opt_passes();
    if (ofailed) return 0;
    if (opt_debug) odump("optimized");
    if (!oregalloc() || ofailed) return 0;
    if (opt_debug) { odump("allocated"); odump_ra(); }
    if (!oemit(sec) || ofailed || cc_nerrors != nerr0) return 0;
    return 1;
}
