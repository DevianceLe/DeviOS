/* opt_low_expr.c -- expressions as IR: which locals live in registers, addresses, loads and stores,
 * comparisons, operators, inline asm. */
#include "opt_lower.h"

/* ------------------------------------------------------------------ */
/* locals: which live in registers */
OMap locals;       /* (sym, instance) -> vreg (>= 0) or -(slot + 2) */
OMap addrtaken;    /* sym -> 1 */
OMap scanned;      /* function node -> 1 (its body was scanned) */
int inst;          /* the current inline instance (0 = the function itself) */
int ninst;

static void mark_base(Node *e)
{
    while (e && e->kind == N_member) e = e->a;
    if (e && e->kind == N_ident && e->sym && e->sym->kind == SK_LOCAL) map_put(&addrtaken, e->sym, 0, 1);
}

static void scan_tree(Node *n);

static void scan_chain(Node *n)
{
    for (; n; n = n->next) scan_tree(n);
}

static void scan_tree(Node *n)
{
    if (!n) return;
    if (n->kind == N_addr) mark_base(n->a);
    if (n->kind == N_asm) {
        for (Node *o = n->params; o; o = o->next) {
            const char *c = o->name ? o->name : "";
            while (*c == '=' || *c == '+' || *c == '&') c++;
            if (c[0] == 'm') mark_base(o->a);
        }
    }
    scan_tree(n->a);
    scan_tree(n->b);
    scan_tree(n->c);
    if (n->kind == N_block || n->kind == N_for || n->kind == N_prog) scan_chain(n->decls);
    if (n->kind == N_call || n->kind == N_asm) scan_chain(n->params);
    if (n->kind == N_vardecl && n->sym && n->sym->kind == SK_LOCAL) scan_chain(n->a);
}

void scan_func(Node *fn)
{
    int x;
    if (map_get(&scanned, fn, 0, &x)) return;
    map_put(&scanned, fn, 0, 1);
    scan_tree(fn->a);
}

int reg_candidate(CcSym *s)
{
    int x;
    Type *t = s->type;
    if (!is_scalar_t(t)) return 0;
    if (t->is_volatile) return 0;
    if (map_get(&addrtaken, s, 0, &x)) return 0;
    return 1;
}

int local_get(CcSym *s)
{
    int v;
    if (map_get(&locals, s, inst, &v)) return v;
    if (reg_candidate(s)) {
        v = onew_vreg(wid(s->type));
        of.vmulti[v] = 1;
    } else {
        uint32_t al = cc64_align(s->type);
        uint32_t sz = cc64_size(s->type);
        if (s->type->kind == T_array && sz >= 16 && al < 16) al = 16;
        if (s->align_attr > al) al = s->align_attr;
        v = -(onew_slot(sz, al) + 2);
    }
    map_put(&locals, s, inst, v);
    return v;
}

static void la(Node *n, OMem *m);

/* ------------------------------------------------------------------ */
/* lowering state */
int brk_st[MAXNEST], cont_st[MAXNEST];
int nbrk, ncont;
OFrame frames[MAXINL];
int nframes;
int inl_budget;   /* instructions the inlined bodies may still add */
OSw sws[MAXNEST];
int nsws;
OMap statics;     /* static locals referenced: emit them */
CcSym *stat_list[1024];
int nstat;

void note_sym(CcSym *s)
{
    int x;
    if (s && s->is_local_static && !map_get(&statics, s, 0, &x)) {
        map_put(&statics, s, 0, 1);
        if (nstat < 1024) stat_list[nstat++] = s;
        else ofail(0, "too many static locals");
    }
}

/* ------------------------------------------------------------------ */
/* addresses */
int lea_of(OMem *m)
{
    if (m->base >= 0 && m->index < 0 && m->slot < 0 && !m->sym && m->str < 0 && m->disp == 0) return m->base;
    OIns *i = def_temp(I_LEA, 8);
    i->m = *m;
    return i->d;
}

static int mem_fixed(OMem *m) { return m->slot >= 0 || m->sym || m->str >= 0; }

static void add_reg(OMem *m, int v, int scale)
{
    if (scale == 1 && !mem_fixed(m) && m->base < 0) { m->base = v; return; }
    if (m->index < 0) { m->index = v; m->scale = scale; return; }
    if (scale == 1 && m->scale == 1 && !mem_fixed(m) && m->base < 0) { m->base = v; return; }
    int t = lea_of(m);
    omem_clear(m);
    m->base = t;
    m->index = v;
    m->scale = scale;
}

static void add_disp(OMem *m, long long d)
{
    long long nd = m->disp + d;
    if (!fits32(nd)) {
        int t = lea_of(m);
        omem_clear(m);
        m->base = t;
        if (!fits32(d)) { add_reg(m, li(d, 8), 1); return; }
        m->disp = d;
        return;
    }
    m->disp = nd;
}

/* m += sub (both addresses: at most one may hold a slot / symbol / string) */
static void merge(OMem *m, OMem *sub)
{
    if (mem_fixed(sub)) {
        if (mem_fixed(m) || (m->index >= 0 && m->base >= 0)) {
            int t = lea_of(sub);
            add_reg(m, t, 1);
            return;
        }
        /* move m's registers next to sub's fixed part */
        OMem r = *sub;
        long long d = m->disp;
        if (m->base >= 0 && m->index >= 0) { int t = lea_of(m); omem_clear(m); m->base = t; d = 0; }
        if (m->base >= 0) add_reg(&r, m->base, 1);
        if (m->index >= 0) add_reg(&r, m->index, m->scale);
        add_disp(&r, d);
        *m = r;
        return;
    }
    if (sub->base >= 0) add_reg(m, sub->base, 1);
    if (sub->index >= 0) add_reg(m, sub->index, sub->scale);
    add_disp(m, sub->disp);
}

static int const_node(Node *n, long long *v)
{
    if (n->kind == N_intlit || n->kind == N_charlit) { *v = (long long)n->val64; return 1; }
    if ((n->kind == N_binop || n->kind == N_unop || n->kind == N_cast) && n->type && cc64_is_int(n->type))
        return cc64_ceval(n, v);
    return 0;
}

/* m += the value of e (a pointer or 8-byte integer expression) */
static void addr_term(Node *e, OMem *m)
{
    long long c;
    if (const_node(e, &c)) { add_disp(m, c); return; }
    if (e->kind == N_binop && e->type && tsize(e->type) == 8) {
        if (e->op == OP_ADD) {
            addr_term(e->a, m);
            addr_term(e->b, m);
            return;
        }
        if (e->op == OP_SUB && const_node(e->b, &c) && c != (-9223372036854775807LL - 1)) {
            addr_term(e->a, m);
            add_disp(m, -c);
            return;
        }
        if (e->op == OP_MUL && const_node(e->b, &c) && (c == 1 || c == 2 || c == 4 || c == 8)) {
            int v = ll(e->a);
            long long k;
            if (vconst(v, &k)) { add_disp(m, k * c); return; }
            add_reg(m, v, (int)c);
            return;
        }
        if (e->op == OP_SHL && const_node(e->b, &c) && c >= 0 && c <= 3) {
            int v = ll(e->a);
            add_reg(m, v, 1 << (int)c);
            return;
        }
    }
    if (e->kind == N_cast && e->a->type && is_aggr(e->a->type) && e->a->type->kind != T_func) {
        OMem s;
        la(e->a, &s);
        merge(m, &s);
        return;
    }
    if (e->kind == N_cast && e->a->type && e->a->type->kind == T_func && e->a->kind == N_ident) {
        OMem s;
        omem_clear(&s);
        s.sym = e->a->sym;
        merge(m, &s);
        return;
    }
    if (e->kind == N_cast && e->type && e->a->type && tsize(e->type) == 8 && tsize(e->a->type) == 8 &&
        is_scalar_t(e->a->type)) {
        addr_term(e->a, m);
        return;
    }
    if (e->kind == N_addr) {
        OMem s;
        la(e->a, &s);
        merge(m, &s);
        return;
    }
    int v = ll(e);
    long long k;
    if (vconst(v, &k)) { add_disp(m, k); return; }
    add_reg(m, v, 1);
}

static void la(Node *n, OMem *m)
{
    omem_clear(m);
    switch (n->kind) {
    case N_ident: {
        CcSym *s = n->sym;
        if (s->kind == SK_LOCAL) {
            int b = local_get(s);
            if (b >= 0) { ofail(n, "address of a register local"); return; }
            m->slot = -(b + 2);
            return;
        }
        if (s->kind == SK_OBJ || s->kind == SK_FUNC) { note_sym(s); m->sym = s; return; }
        ofail(n, "address of an unknown symbol kind");
        return;
    }
    case N_deref:
        addr_term(n->a, m);
        return;
    case N_member:
        la(n->a, m);
        add_disp(m, (long long)n->field->offset);
        return;
    case N_strlit:
        m->str = (int)n->ival;
        return;
    case N_assign: case N_call: case N_ternary: case N_comma: case N_stmtexpr:
        if (n->type && n->type->kind == T_struct) { m->base = ll(n); return; }
        break;
    default:
        break;
    }
    ofail(n, "address of an unsupported expression");
}

/* ------------------------------------------------------------------ */
/* loads and stores */
static int is_reg_local(Node *n)
{
    if (n->kind != N_ident || !n->sym || n->sym->kind != SK_LOCAL) return 0;
    return local_get(n->sym) >= 0;
}

static int load(Type *t, OMem *m, int vol)
{
    uint32_t sz = tsize(t);
    OIns *i = def_temp(I_LOAD, sz == 8 ? 8 : 4);
    i->m = *m;
    i->w = (int)sz;
    i->sg = cc64_is_signed(t);
    i->vol = vol || t->is_volatile;
    return i->d;
}

void store(uint32_t sz, OMem *m, int v, int vol)
{
    long long c;
    OIns *i = emit(I_STORE);
    i->m = *m;
    i->w = (int)sz;
    i->vol = vol;
    if (vconst(v, &c) && (sz < 8 || fits32(c))) {
        i->bimm = 1;
        i->imm = c;
    } else i->a = v;
}

void copy_mem(OMem *dst, int src, uint32_t n)
{
    OIns *i = emit(I_COPY);
    i->m = *dst;
    i->b = src;
    i->imm = n;
}

/* ------------------------------------------------------------------ */
/* comparisons */
static int cc_of(int op, int sg)
{
    switch (op) {
    case OP_EQ: return OC_E;
    case OP_NE: return OC_NE;
    case OP_LT: return sg ? OC_L : OC_B;
    case OP_LE: return sg ? OC_LE : OC_BE;
    case OP_GT: return sg ? OC_G : OC_A;
    case OP_GE: return sg ? OC_GE : OC_AE;
    }
    return OC_E;
}

static int cc_swap(int cc)
{
    switch (cc) {
    case OC_L: return OC_G;
    case OC_G: return OC_L;
    case OC_LE: return OC_GE;
    case OC_GE: return OC_LE;
    case OC_B: return OC_A;
    case OC_A: return OC_B;
    case OC_BE: return OC_AE;
    case OC_AE: return OC_BE;
    }
    return cc;
}

static int cc_eval(int cc, int w, long long x, long long y)
{
    unsigned long long ux = (unsigned long long)x, uy = (unsigned long long)y;
    if (w == 4) {
        x = (long long)(int)x; y = (long long)(int)y;
        ux &= 0xFFFFFFFFull; uy &= 0xFFFFFFFFull;
    }
    switch (cc) {
    case OC_E: return x == y;
    case OC_NE: return x != y;
    case OC_L: return x < y;
    case OC_LE: return x <= y;
    case OC_G: return x > y;
    case OC_GE: return x >= y;
    case OC_B: return ux < uy;
    case OC_BE: return ux <= uy;
    case OC_A: return ux > uy;
    case OC_AE: return ux >= uy;
    }
    return 0;
}

/* if (a cc b) goto t else goto f */
void cbr(int cc, int w, int a, int b, int test, int t, int f)
{
    long long ca, cb;
    int ka = vconst(a, &ca), kb = vconst(b, &cb);
    if (ka && kb) {
        int r = test ? ((fold_alu(A_AND, w, ca, cb)) != 0) == (cc == OC_NE) : cc_eval(cc, w, ca, cb);
        jmp(r ? t : f);
        return;
    }
    if (ka) {
        int x = a; a = b; b = x;
        long long xc = ca; ca = cb; cb = xc;
        kb = 1;
        if (!test) cc = cc_swap(cc);
    }
    OIns *i = emit(I_CBR);
    i->sub = cc;
    i->w = w;
    i->a = a;
    i->test = test;
    if (kb && fits32(norm(cb, w))) { i->bimm = 1; i->imm = norm(cb, w); }
    else i->b = b;
    i->t = t;
    i->f = f;
}

static int setcc(int cc, int w, int a, int b, int test)
{
    long long ca, cb;
    int ka = vconst(a, &ca), kb = vconst(b, &cb);
    if (ka && kb) {
        int r = test ? ((fold_alu(A_AND, w, ca, cb) != 0) == (cc == OC_NE)) : cc_eval(cc, w, ca, cb);
        return li(r, 4);
    }
    if (ka) {
        int x = a; a = b; b = x;
        long long xc = ca; ca = cb; cb = xc;
        kb = 1;
        if (!test) cc = cc_swap(cc);
    }
    OIns *i = def_temp(I_SETCC, 4);
    i->sub = cc;
    i->w = w;
    i->a = a;
    i->test = test;
    if (kb && fits32(norm(cb, w))) { i->bimm = 1; i->imm = norm(cb, w); }
    else i->b = b;
    return i->d;
}

static int is_cmp(int op) { return op == OP_EQ || op == OP_NE || op == OP_LT || op == OP_LE || op == OP_GT || op == OP_GE; }

/* the operands of a comparison: a type, and whether b is better as an immediate */
static void cmp_operands(Node *n, int *pa, int *pb, int *w, int *sg)
{
    Type *t = n->a->type;
    *w = tsize(t) == 8 ? 8 : 4;
    *sg = cc64_is_signed(t);
    *pa = ll(n->a);
    *pb = ll(n->b);
}

void lc(Node *n, int t, int f)
{
    if (ofailed) return;
    long long c;
    if (const_node(n, &c)) { jmp(c ? t : f); return; }
    if (n->kind == N_binop && is_cmp(n->op)) {
        int a, b, w, sg;
        cmp_operands(n, &a, &b, &w, &sg);
        cbr(cc_of(n->op, sg), w, a, b, 0, t, f);
        return;
    }
    if (n->kind == N_binop && n->op == OP_LAND) {
        int mid = onew_block();
        lc(n->a, mid, f);
        start(mid);
        lc(n->b, t, f);
        return;
    }
    if (n->kind == N_binop && n->op == OP_LOR) {
        int mid = onew_block();
        lc(n->a, t, mid);
        start(mid);
        lc(n->b, t, f);
        return;
    }
    if (n->kind == N_unop && n->op == U_LNOT) { lc(n->a, f, t); return; }
    if (n->kind == N_comma) { ll(n->a); lc(n->b, t, f); return; }
    if (n->kind == N_cast && n->a->type && is_scalar_t(n->a->type) && is_scalar_t(n->type) &&
        tsize(n->type) >= tsize(n->a->type)) { lc(n->a, t, f); return; }
    if (n->kind == N_binop && n->op == OP_BAND && n->type && is_scalar_t(n->type)) {
        int w = wid(n->type);
        int a = ll(n->a), b = ll(n->b);
        cbr(OC_NE, w, a, b, 1, t, f);
        return;
    }
    int v = ll(n);
    if (ofailed) return;
    int w = n->type ? wid(n->type) : 4;
    cbr(OC_NE, w, v, li(0, w), 0, t, f);
}

/* the value of a condition as 0/1 through branches */
static int cond_value(Node *n)
{
    int r = onew_vreg(4);
    of.vmulti[r] = 1;
    int lt = onew_block(), lf = onew_block(), lx = onew_block();
    lc(n, lt, lf);
    start(lt);
    mov_to(r, li(1, 4), 4);
    jmp(lx);
    start(lf);
    mov_to(r, li(0, 4), 4);
    start(lx);
    return r;
}

/* ------------------------------------------------------------------ */
/* expressions */

static int alu_sub(int op, Type *t)
{
    int sg = cc64_is_signed(t);
    switch (op) {
    case OP_ADD: return A_ADD;
    case OP_SUB: return A_SUB;
    case OP_MUL: return A_MUL;
    case OP_BAND: return A_AND;
    case OP_BOR: return A_OR;
    case OP_XOR: return A_XOR;
    case OP_SHL: return A_SHL;
    case OP_SHR: return sg ? A_SAR : A_SHR;
    }
    return 0;
}

/* rax-style binary arithmetic in type t (x64_expr.c arith_op) */
static int arith(int op, Type *t, int a, int b)
{
    int w = tsize(t) == 8 ? 8 : 4;
    int sg = cc64_is_signed(t);
    if (op == OP_DIV) return div_op(sg ? D_SDIV : D_UDIV, w, a, b);
    if (op == OP_MOD) return div_op(sg ? D_SMOD : D_UMOD, w, a, b);
    if (is_cmp(op)) return setcc(cc_of(op, sg), w, a, b, 0);
    int sub = alu_sub(op, t);
    if (!sub) { ofail(0, "bad binary operator"); return a; }
    return alu(sub, w, a, b);
}

/* two expressions that compute the same value with no side effects */
static int same_pure(Node *x, Node *y, int depth)
{
    if (!x || !y || depth > 8) return 0;
    if (x->kind != y->kind || x->type != y->type) {
        if (!(x->kind == y->kind && x->type && y->type && x->type->kind == y->type->kind)) return 0;
    }
    switch (x->kind) {
    case N_intlit: case N_charlit: return x->val64 == y->val64;
    case N_ident: return x->sym == y->sym && !x->type->is_volatile;
    case N_cast: return same_pure(x->a, y->a, depth + 1);
    case N_member: return x->field == y->field && same_pure(x->a, y->a, depth + 1);
    case N_deref: return !x->type->is_volatile && same_pure(x->a, y->a, depth + 1);
    case N_unop: return x->op == y->op && same_pure(x->a, y->a, depth + 1);
    case N_binop:
        if (x->op == OP_LAND || x->op == OP_LOR) return 0;
        return x->op == y->op && same_pure(x->a, y->a, depth + 1) && same_pure(x->b, y->b, depth + 1);
    default: return 0;
    }
}

/* (x << k) | (x >> (w - k)) -> rotate */
static int try_rotate(Node *n, int *out)
{
    if (n->op != OP_BOR && n->op != OP_XOR && n->op != OP_ADD) return 0;
    Node *l = n->a, *r = n->b;
    if (l->kind != N_binop || r->kind != N_binop) return 0;
    if (l->op == OP_SHR && r->op == OP_SHL) { Node *x = l; l = r; r = x; }
    if (l->op != OP_SHL || r->op != OP_SHR) return 0;
    Type *t = n->type;
    if (!t || cc64_is_signed(t) || !cc64_is_int(t)) return 0;
    int bits = tsize(t) == 8 ? 64 : (tsize(t) == 4 ? 32 : 0);
    if (!bits) return 0;
    if (!same_pure(l->a, r->a, 0)) return 0;
    long long kl, kr;
    if (!const_node(l->b, &kl) || !const_node(r->b, &kr)) return 0;
    if (kl <= 0 || kr <= 0 || kl + kr != bits) return 0;
    int x = ll(l->a);
    *out = alu(A_ROL, bits / 8, x, li(kl, 4));
    return 1;
}

static int lbinop(Node *n)
{
    if (n->op == OP_LAND || n->op == OP_LOR) return cond_value(n);
    int rot;
    if (try_rotate(n, &rot)) return rot;
    Type *t = n->a->type;
    if (is_cmp(n->op)) {
        int a, b, w, sg;
        cmp_operands(n, &a, &b, &w, &sg);
        return setcc(cc_of(n->op, sg), w, a, b, 0);
    }
    int a = ll(n->a);
    int b = ll(n->b);
    return arith(n->op, t, a, b);
}

static int lassign(Node *n)
{
    Node *a = n->a;
    Type *t = a->type;
    OMem m;
    if (n->op == OP_ASSIGN) {
        if (t->kind == T_struct) {
            la(a, &m);
            int src = ll(n->b);
            copy_mem(&m, src, tsize(t));
            return lea_of(&m);
        }
        if (!is_scalar_t(t)) { ofail(n, "assignment of an unsupported type"); return -1; }
        if (is_reg_local(a)) {
            int dst = local_get(a->sym);
            int v = ll(n->b);
            mov_to(dst, v, wid(t));
            return dst;
        }
        la(a, &m);
        int v = ll(n->b);
        store(tsize(t), &m, v, t->is_volatile);
        return v;
    }
    if (!is_scalar_t(t) || !n->optype) { ofail(n, "compound assignment of an unsupported type"); return -1; }
    if (is_reg_local(a)) {
        int dst = local_get(a->sym);
        int b = ll(n->b);
        int x = lcast(dst, t, n->optype);
        int r = arith(n->op, n->optype, x, b);
        r = lcast(r, n->optype, t);
        mov_to(dst, r, wid(t));
        return dst;
    }
    la(a, &m);
    int b = ll(n->b);
    int x = load(t, &m, 0);
    x = lcast(x, t, n->optype);
    int r = arith(n->op, n->optype, x, b);
    r = lcast(r, n->optype, t);
    store(tsize(t), &m, r, t->is_volatile);
    return r;
}

static int lincdec(Node *n, int post)
{
    Type *t = n->a->type;
    int w = wid(t);
    long long step = (long long)n->ival;
    if (n->op == OP_SUB) step = -step;
    uint32_t sz = tsize(t);
    if (is_reg_local(n->a)) {
        int v = local_get(n->a->sym);
        int old = post ? mov(v, w) : -1;
        int r = alu(A_ADD, w, v, li(step, w));
        if (sz == 1 || sz == 2) r = lcast(r, t, t);
        mov_to(v, r, w);
        return post ? old : v;
    }
    OMem m;
    la(n->a, &m);
    int x = load(t, &m, 0);
    int r = alu(A_ADD, w, x, li(step, w));
    if (sz == 1 || sz == 2) r = lcast(r, t, t);
    store(sz, &m, r, t->is_volatile);
    return post ? x : r;
}

static int lternary(Node *n)
{
    if (n->type->kind == T_void) {
        int lt = onew_block(), lf = onew_block(), lx = onew_block();
        lc(n->a, lt, lf);
        start(lt);
        ll(n->b);
        jmp(lx);
        start(lf);
        ll(n->c);
        start(lx);
        return -1;
    }
    int w = is_aggr(n->type) ? 8 : wid(n->type);
    int r = onew_vreg(w);
    of.vmulti[r] = 1;
    int lt = onew_block(), lf = onew_block(), lx = onew_block();
    lc(n->a, lt, lf);
    start(lt);
    mov_to(r, ll(n->b), w);
    jmp(lx);
    start(lf);
    mov_to(r, ll(n->c), w);
    start(lx);
    return r;
}

int ll(Node *n)
{
    if (ofailed || !n) return li(0, 4);
    Type *ty = n->type;
    if (!ty) { ofail(n, "untyped expression"); return li(0, 4); }
    if (is_aggr(ty) && (n->kind == N_ident || n->kind == N_deref || n->kind == N_member || n->kind == N_strlit)) {
        OMem m;
        la(n, &m);
        return lea_of(&m);
    }
    switch (n->kind) {
    case N_intlit: case N_charlit:
        return li((long long)n->val64, tsize(ty) == 8 ? 8 : 4);
    case N_ident: {
        CcSym *s = n->sym;
        if (s->kind == SK_LOCAL) {
            int b = local_get(s);
            if (b >= 0) return b;
            OMem m;
            omem_clear(&m);
            m.slot = -(b + 2);
            return load(ty, &m, s->type->is_volatile);
        }
        OMem m;
        la(n, &m);
        return load(ty, &m, ty->is_volatile);
    }
    case N_deref: case N_member: {
        if (ty->kind == T_void) { ofail(n, "load of void"); return li(0, 4); }
        OMem m;
        la(n, &m);
        return load(ty, &m, ty->is_volatile);
    }
    case N_addr: {
        OMem m;
        la(n->a, &m);
        return lea_of(&m);
    }
    case N_cast: {
        if (ty->kind == T_void) { ll(n->a); return -1; }
        int v = ll(n->a);
        if (ty->kind == T_struct) return v;
        return lcast(v, n->a->type, ty);
    }
    case N_ehsel:
        return li(eh_type(n->sym), 4);
    case N_stmtexpr:
        for (Node *s = n->a->decls; s; s = s->next) ls(s);
        return n->b ? ll(n->b) : -1;
    case N_unop: {
        if (n->op == U_LNOT) {
            Node *a = n->a;
            int w = wid(a->type);
            if (a->kind == N_binop && is_cmp(a->op)) {
                int x, y, cw, sg;
                cmp_operands(a, &x, &y, &cw, &sg);
                return setcc(cc_of(a->op, sg) ^ 1, cw, x, y, 0);
            }
            return setcc(OC_E, w, ll(a), li(0, w), 0);
        }
        int v = ll(n->a);
        int w = wid(ty);
        long long c;
        if (vconst(v, &c)) return li(n->op == U_NEG ? 0 - c : ~c, w);
        OIns *i = def_temp(I_UN, w);
        i->sub = n->op;
        i->w = w;
        i->a = v;
        return i->d;
    }
    case N_binop:
        return lbinop(n);
    case N_assign:
        return lassign(n);
    case N_preinc:
        return lincdec(n, 0);
    case N_postinc:
        return lincdec(n, 1);
    case N_ternary:
        return lternary(n);
    case N_comma:
        ll(n->a);
        return ll(n->b);
    case N_call:
        return lcall(n);
    case N_atomic: {
        /* fetch-and-add / -sub; forms go to -O0 for now */
        if (n->op != OP_ADD && n->op != OP_SUB) break;
        if (!n->a || !n->b) break;
        int b = ll(n->b);
        int a = ll(n->a);
        uint32_t s = tsize(ty);
        OIns *i = def_temp(I_XADD, s == 8 ? 8 : 4);
        i->sub = n->op;
        i->w = (int)s;
        i->a = a;
        i->b = b;
        int r = i->d;
        if (s == 1 || s == 2) r = lcast(r, ty, ty);
        return r;
    }
    case N_frameaddr: {
        OIns *i = def_temp(I_FRAMEADDR, 8);
        return i->d;
    }
    case N_strlit: {
        OMem m;
        omem_clear(&m);
        m.str = (int)n->ival;
        return lea_of(&m);
    }
    default:
        break;
    }
    ofail(n, "unsupported expression node");
    return li(0, 4);
}

/* ------------------------------------------------------------------ */
/* inline asm (the same rules as x64_expr.c gen_asm) */

void lasm(Node *n)
{
    OAsm *x = (OAsm *)oalloc((uint32_t)sizeof(OAsm));
    Node *ex[MAXASMOPS];
    int fixed_out = 0, fixed_in = 0;
    for (Node *c = n->asm_clobbers; c; c = c->next) {
        int r = cc_asm_clobber_reg(c->name);
        if (r == -2 || r == O_RSP || r == O_RBP) { ofail(n, "asm clobber"); return; }
        if (r >= 0) x->clob |= 1u << r;
    }
    int nops = 0;
    for (Node *o = n->params; o; o = o->next) {
        if (nops >= MAXASMOPS) { ofail(n, "asm operands"); return; }
        int k = nops++;
        const char *c = o->name ? o->name : "";
        x->is_out[k] = (o->op == 1);
        x->inout[k] = 0;
        x->match[k] = -1;
        x->isconst[k] = 0;
        x->kind[k] = 0;
        x->fixed[k] = -1;
        x->imm[k] = 0;
        ex[k] = o->a;
        if (!o->a || !o->a->type) { ofail(n, "asm operand"); return; }
        /* a register variable's register: left to the -O0 code generator */
        if (o->a->kind == N_ident && o->a->sym && o->a->sym->asmreg) { ofail(n, "asm register variable"); return; }
        x->size[k] = (int)tsize(o->a->type);
        while (*c == '=' || *c == '+' || *c == '&') { if (*c == '+') x->inout[k] = 1; c++; }
        if (o->a->kind == N_intlit) { x->isconst[k] = 1; x->imm[k] = (long long)o->a->val64; }
        int fixed = -1;
        if (c[0] >= '0' && c[0] <= '9' && !c[1]) {
            if (x->is_out[k] || c[0] - '0' >= k) { ofail(n, "asm match"); return; }
            x->match[k] = c[0] - '0';
            x->kind[k] = 1;
        } else if (c[0] == 'N') {
            if (x->isconst[k] && x->imm[k] >= 0 && x->imm[k] <= 255 && !x->is_out[k]) x->kind[k] = 2;
            else if (c[1] == 'd' && !c[2]) { x->kind[k] = 1; fixed = O_RDX; }
            else { ofail(n, "asm N"); return; }
        } else if ((c[0] == 'i' || c[0] == 'n') && !c[1]) {
            if (!x->isconst[k] || x->is_out[k]) { ofail(n, "asm i"); return; }
            x->kind[k] = 2;
        } else if (c[0] == 'm' && !c[1]) {
            x->kind[k] = 3;
            if (!(o->a->kind == N_ident || o->a->kind == N_deref || o->a->kind == N_member)) { ofail(n, "asm m"); return; }
        } else if ((c[0] == 'r' || c[0] == 'q') && !c[1]) {
            x->kind[k] = 1;
        } else if (!c[1] && (c[0] == 'a' || c[0] == 'b' || c[0] == 'c' || c[0] == 'd' || c[0] == 'S' || c[0] == 'D')) {
            x->kind[k] = 1;
            fixed = (c[0] == 'a') ? O_RAX : (c[0] == 'b') ? O_RBX : (c[0] == 'c') ? O_RCX :
                    (c[0] == 'd') ? O_RDX : (c[0] == 'S') ? O_RSI : O_RDI;
        } else { ofail(n, "asm constraint"); return; }
        if (x->kind[k] == 1 && is_aggr(o->a->type)) { ofail(n, "asm aggregate"); return; }
        if (x->kind[k] == 1 && !is_scalar_t(o->a->type)) { ofail(n, "asm operand type"); return; }
        if (fixed >= 0) {
            int *side = x->is_out[k] ? &fixed_out : &fixed_in;
            if (*side & (1 << fixed)) { ofail(n, "asm reg twice"); return; }
            *side |= 1 << fixed;
            x->fixed[k] = fixed;
            x->clob |= 1u << fixed;
        }
    }
    for (int k = 0; k < nops; k++)
        if (x->match[k] >= 0 && x->kind[x->match[k]] != 1) { ofail(n, "asm match kind"); return; }
    x->nops = nops;
    int *args = (int *)oalloc((uint32_t)(2 * nops + 2) * 4);
    OMem outm[MAXASMOPS];
    int outmem[MAXASMOPS];
    for (int k = 0; k < 2 * nops; k++) args[k] = -1;
    /* output addresses first (as -O0 does), then the inputs in order */
    for (int k = 0; k < nops; k++) {
        outmem[k] = 0;
        if (x->is_out[k] && x->kind[k] == 1) {
            if (is_reg_local(ex[k])) continue;
            la(ex[k], &outm[k]);
            outmem[k] = 1;
        }
    }
    for (int k = 0; k < nops; k++) {
        if (x->kind[k] == 3) {
            OMem m;
            la(ex[k], &m);
            args[2 * k] = lea_of(&m);
        } else if (x->kind[k] == 1 && !x->is_out[k] && !x->isconst[k]) {
            args[2 * k] = ll(ex[k]);
        } else if (x->kind[k] == 1 && x->is_out[k] && x->inout[k]) {
            if (outmem[k]) args[2 * k] = load(ex[k]->type, &outm[k], 0);
            else args[2 * k] = local_get(ex[k]->sym);
        }
    }
    for (int k = 0; k < nops; k++)
        if (x->is_out[k] && x->kind[k] == 1) {
            if (outmem[k]) args[2 * k + 1] = onew_vreg(8);
            else args[2 * k + 1] = local_get(ex[k]->sym);
        }
    OIns *i = emit(I_ASM);
    i->node = n;
    i->args = args;
    i->nargs = 2 * nops;
    i->imm = (long long)(unsigned long)x;
    of.has_call = 1;
    for (int k = 0; k < nops; k++) {
        if (!(x->is_out[k] && x->kind[k] == 1)) continue;
        Type *t = ex[k]->type;
        if (outmem[k]) store(tsize(t), &outm[k], args[2 * k + 1], t->is_volatile);
        else {
            uint32_t sz = tsize(t);
            if (sz == 1 || sz == 2) {
                int v = args[2 * k + 1];
                OIns *e = emit(I_EXT);
                e->sub = sz == 1 ? (cc64_is_signed(t) ? X_S8 : X_U8) : (cc64_is_signed(t) ? X_S16 : X_U16);
                e->d = v;
                e->a = v;
                e->w = 4;
            }
        }
    }
}
