/* cxx_lower.c -- a function's C++ tree -> the C tree x64.c and opt_*.c compile.
 *
 * Everything is done with expressions: a temporary object is a local, building it a
 * comma expression in front of its use, and what a full expression has to destroy
 * comes after its value.  Loops over arrays are statement expressions.
 *
 *   val(n)       the value of a C++ expression
 *   glv(n, &p)   the C lvalue a glvalue names; p = what has to be done before it is used
 *   adr(n)       its address
 *   eff(n)       only what the expression does; 0 = nothing
 *   build(n, at) the object at `at' made from its initializer (a prvalue)
 *   stmt(n)      a statement, appended to L.out
 *
 * The C++ tree is shared (default arguments, constructors that are lowered twice), so
 * nothing here changes it, and every C node is new and used once.
 *
 * Order: the back ends evaluate the arguments of a call from right to left, and the
 * operands of an operator in different orders (-O0 the right one first, the optimizer
 * the left one).  Where C++17 wants an order, or two operands disturb each other
 * (fx()), the one that comes first goes into a local before the other.
 *
 * What has to be destroyed when control leaves is the list L.cl (CxClean, cxx.h).
 *
 * How classes are passed and returned (the Itanium C++ ABI and System V):
 *   not trivial to copy or destroy: by address, the caller destroys an argument
 *   empty: not at all;  1, 2, 4, 8 bytes in one general register: as an integer
 *   other small ones: C's struct values;  too big for registers: a hidden pointer
 *
 * Freestanding, and written in the C the compiler itself accepts. */
#include "cxx_lower.h"

/* ------------------------------------------------------------------ */
/* statements */
static int jumps(Node *s)
{
    while (s && s->kind == N_block) { Node *l = s->decls; if (!l) return 0; while (l->next) l = l->next; s = l; }
    return s && (s->kind == N_return || s->kind == N_break || s->kind == N_continue || s->kind == N_goto);
}
/* run what is newer than m; skip: a variable that is not destroyed (it is the result) */
static void leave(CxClean *m, int pop, CxSym *skip)
{
    CxClean *sv = L.cl;
    int dead = L.out->tail && jumps(L.out->tail);
    for (CxClean *c = L.cl; c && c != m; c = c->up) {
        L.cl = c->up;
        if (!c->ehonly && !dead && !(skip && c->var == skip)) put_e(cx_clean_code(c));
    }
    L.cl = pop ? m : sv;
}
static int to_run(CxClean *m, CxSym *skip)
{
    for (CxClean *c = L.cl; c && c != m; c = c->up) if (!c->ehonly && !(skip && c->var == skip)) return 1;
    return 0;
}
static Node *sub(Node *s)
{
    List l, *sv = L.out;
    l.head = l.tail = 0;
    L.out = &l;
    for (; s; s = s->next) stmt(s);
    L.out = sv;
    if (l.head && !l.head->next) return l.head;
    return block_of(&l);
}
static Node *stmt_node(int k, Node *a) { Node *s = nn(k, 0); s->a = a; return s; }

static void declare(Node *n, int term)      /* term: what makes it may not throw */
{
    CxSym *v = n->cs;
    CxPlace p;
    if (L.f && L.f->fn->nrvo == v && L.rk == R_MEM) { v->low = L.ret; v->ind = 1; p = at_ptr(L.ret); }
    else {
        v->low = local(v->name ? v->name : "", v->type, v->align);
        v->ind = 0;
        p = at_sym(v->low);
    }
    CxClean *old = L.cl;
    if (term) {
        push(CL_TERM, p, 0)->ehonly = 1;
        if (n->a) put_e(full_build(n->a, p));
        L.cl = old;
    } else if (n->a) put_e(full_build(n->a, p));
    /* temporaries that live as long as the variable have its place for jumps, too */
    for (CxClean *c = L.cl; c && c != old; c = c->up) if (!c->scope) { c->scope = (CxScope *)(void *)n->sval; c->idx = (int)n->ival; }
    if (n->b) {
        CxClean *c = push(CL_DTOR, p, v->type);
        c->var = v;
        c->scope = (CxScope *)(void *)n->sval;
        c->idx = (int)n->ival;
    }
}
/* register the destructor of an object with static storage */
typedef struct Tcf Tcf;
struct Tcf { CcSym *fn; Type *t; Tcf *next; };
static Tcf *tcfs;
static int ntcf;
Node *cx_atexit(CcSym *obj, Type *t, int thread)
{
    CxSym *d = dtor_of(t);
    CcSym *f;
    if (!d) return 0;
    if (t->kind == T_array) {
        /* one function that destroys the array */
        Tcf *k = (Tcf *)zalloc(sizeof(Tcf));
        char *nm = cx_fmt("__tcf_%d", ntcf++);
        k->fn = new_sym(nm, SK_FUNC, rt_fn("__cxa_guard_release", "vp")->type, 0);
        k->fn->is_static = 1;
        k->t = plain(t);
        k->next = tcfs;
        tcfs = k;
        add_global(k->fn);
        f = k->fn;
    } else f = cx_low_fn(d, NEED_FN);
    CcSym *h = cx_extern_sym("__dso_handle", SK_OBJ, ptr_to(ty_void));
    if (!h->type) h->type = ptr_to(ty_void);
    h->visibility = OBJ_VIS_HIDDEN;
    Node *a = ad(rd(f), ptr_to(ty_void));
    a->next = ad(rd(obj), ptr_to(ty_void));
    a->next->next = ad(rd(h), ptr_to(ty_void));
    return rcall(rt_fn(thread ? "__cxa_thread_atexit" : "__cxa_atexit", "ippp"), ty_int, a);
}
/* a variable with static storage gets its value now */
static void init_static_var(CxSym *v, Node *init)
{
    CxSym *sv = L.stat;
    CcSym *s = cx_low_var(v);
    L.stat = v;
    if (init) put_e(full_build(init, at_sym(s)));
    L.stat = sv;
    if (!cx_is_ref(v->type)) put_e(cx_atexit(s, v->type, (v->fl & SF_THREAD) != 0));
}
static void static_local(Node *n)
{
    CxSym *v = n->cs;
    int dyn = cx_static_init(v);                /* 1: something has to run */
    if (!dyn && !n->b) return;
    CcSym *g = cx_low_guard(v);
    List l, b, *sv = L.out;
    l.head = l.tail = 0; b.head = b.tail = 0;
    CxClean *m = L.cl;
    if (v->fl & SF_THREAD) {
        L.out = &b;
        init_static_var(v, dyn ? v->init : 0);
        put_e(set(dr(ad(rd(g), ptr_to(ty_uchar)), ty_uchar), lit(1, ty_uchar)));
    } else {
        L.out = &b;
        CxClean *c = push(CL_GUARD, at_sym(g), 0);
        c->ehonly = 1;
        c->end = g;
        init_static_var(v, dyn ? v->init : 0);
        L.cl = m;
        put_e(rcall(rt_fn("__cxa_guard_release", "vp"), ty_void, ad(rd(g), ptr_to(ty_void))));
        L.out = &l;
        Node *in = nn(N_if, 0);
        in->a = rcall(rt_fn("__cxa_guard_acquire", "ip"), ty_int, ad(rd(g), ptr_to(ty_void)));
        in->b = block_of(&b);
        put(in);
        b = l;
    }
    L.out = sv;
    L.cl = m;
    Node *i = nn(N_if, 0);
    i->a = bin(OP_EQ, to(dr(ad(rd(g), ptr_to(ty_uchar)), ty_uchar), ty_int), lit(0, ty_int), ty_int);
    i->b = block_of(&b);
    put(i);
}

static void do_return(Node *n)
{
    CxSym *nr = 0;
    int what = L.f ? L.f->fn->what : FN_PLAIN;
    Node *e, *r = nn(N_return, 0);
    if (what == FN_CTOR || what == FN_DTOR || L.rk == R_VOID) {
        if (n->a) put_e(full_eff(n->a));
        if (what == FN_DTOR) {
            leave(L.body, 0, 0);
            r->kind = N_goto;
            r->ival = (uint32_t)L.epi;
            L.epi_used = 1;
        } else leave(0, 0, 0);
        put(r);
        return;
    }
    if (!n->a) { cx_err_at(n, "internal error: 'return' without a value"); return; }
    if (L.rk == R_SCALAR) {
        e = to(full_val(n->a), L.rt);
        if (to_run(0, 0)) {
            CcSym *t = tmp(L.rt);
            put_e(set(rd(t), e));
            leave(0, 0, 0);
            e = rd(t);
        }
        r->a = e;
        put(r);
        return;
    }
    if (L.rk == R_MEM) {
        if (n->cs && n->cs == L.f->fn->nrvo) nr = n->cs;
        else put_e(full_build(n->a, at_ptr(L.ret)));
        leave(0, 0, nr);
        r->a = rd(L.ret);
        put(r);
        return;
    }
    Type *t = plain(n->a->type);
    if (NK(n->a) == N_cxload && !to_run(0, 0) && L.rk != R_EMPTY) {
        /* the object's bytes, straight from where it is */
        Full f;
        Node *pre = 0, *p0, *post;
        full_begin(&f);
        Node *lv = glv(n->a->a, &pre);
        CxClean *now = L.cl;
        if (now == f.cl) {
            full_end(&f, &p0, &post);
            if (L.rk == R_INT) lv = dr(ad(lv, ptr_to(L.rt)), L.rt);
            r->a = cm(p0, cm(pre, lv));
            put(r);
            return;
        }
        CcSym *s = tmp(t);
        e = cm(pre, copy_obj(ad(rd(s), ptr_to(t)), ad(lv, ptr_to(t)), t));
        full_end(&f, &p0, &post);
        put_e(cm(p0, cm(e, post)));
        r->a = L.rk == R_INT ? dr(ad(rd(s), ptr_to(L.rt)), L.rt) : rd(s);
        put(r);
        return;
    }
    CcSym *s = tmp(t);
    put_e(full_build(n->a, at_sym(s)));
    leave(0, 0, 0);
    if (L.rk == R_INT) r->a = dr(ad(rd(s), ptr_to(L.rt)), L.rt);
    else if (L.rk == R_STRUCT) r->a = rd(s);
    put(r);
}
static void jump_to(Node *n)
{
    CxJump *j = (CxJump *)(void *)n->sval;
    CxMark *k = &j->to->at;
    CxClean *m = L.cl;
    for (; m && m != L.body; m = m->up) {
        /* still alive there? */
        int alive = 0;
        if (!m->scope) {
            if (m->ehonly) continue;
            cx_err_at(n, "'goto' in a statement expression while temporaries of the expression around it live is not supported");
            return;
        }
        for (int i = 0; i < k->n; i++) if (k->s[i] == m->scope && m->idx <= k->nd[i]) alive = 1;
        if (alive) break;
    }
    leave(m, 0, 0);
    Node *g = nn(N_goto, 0);
    g->ival = n->ival;
    put(g);
}
static void asm_code(Node *n)
{
    Node *r = nn(N_asm, 0), *tail = 0, *pre = 0;
    Full f;
    Node *p0, *post;
    r->sval = n->sval; r->slen = n->slen; r->op = n->op;
    r->asm_clobbers = n->asm_clobbers;
    full_begin(&f);
    for (Node *o = n->params; o; o = o->next) {
        Node *k = nn(N_asmop, 0);
        const char *c = o->name;
        k->name = o->name; k->slen = o->slen; k->op = o->op;
        while (*c == '=' || *c == '+' || *c == '&') c++;
        if (o->op == 1 || *c == 'm') k->a = glv(o->a, &pre);
        else {
            Node *v = val(o->a);
            if (fx(v) & 2) v = into(&pre, v);
            k->a = v;
        }
        if (tail) tail->next = k; else r->params = k;
        tail = k;
    }
    full_end(&f, &p0, &post);
    put_e(cm(p0, pre));
    put(r);
    put_e(post);
}

/* ------------------------------------------------------------------ */
/* exceptions
 *
 * The block of a try has a CL_TRY in the list.  Its handlers are plain code behind it, each with a label;
 * only landing pads go there.  They are made when the function is finished: lpads() below. */
static Node *label_at(int l)
{
    Node *n = nn(N_label, 0);
    n->ival = (uint32_t)l;
    n->a = nn(N_nullstmt, 0);
    return n;
}
static Node *goto_(int l) { Node *n = nn(N_goto, 0); n->ival = (uint32_t)l; return n; }
static void eh_locals(void)
{
    if (L.exc) return;
    L.exc = tmp(ptr_to(ty_void));
    L.sel = tmp(ty_int);
}
Node *lthrow(Node *n)
{
    Type *t = n->optype, *vp = ptr_to(ty_void);
    if (!t) return rcall(rt_fn("__cxa_rethrow", "v"), ty_void, 0);
    CcSym *m = tmp(vp);
    Node *e = set(rd(m), rcall(rt_fn("__cxa_allocate_exception", "pl"), vp, lit(cx_sizeof(t), ty_ulong)));
    CxClean *c = push(CL_FREEEXC, at_ptr(m), 0);
    c->ehonly = 1;
    c->mem = m;
    e = cm(e, build(n->a, at_ptr(m)));
    drop(c);
    Node *a = rd(m);
    a->next = ad(rd(cx_low_typeinfo(t)), vp);
    a->next->next = n->b ? ad(rd(cx_low_fn(n->b->cs, NEED_FN)), vp) : lit(0, vp);
    return cm(e, rcall(rt_fn("__cxa_throw", "vppp"), ty_void, a));
}
Node *ltypeid(Node *n, Node **pre)
{
    Type *t = ptr_to(n->type), *cp = cptr();
    if (!n->a) return dr(ad(rd(cx_low_typeinfo(n->optype)), t), n->type);
    /* the entry in front of the virtual table's first function */
    Node *p = ad(glv(n->a, pre), cp);
    if (n->a->kind == N_deref) {
        p = hold(pre, p);
        *pre = cm(*pre, when(bin(OP_EQ, dup(p), lit(0, p->type), ty_int), rcall(rt_fn("__cxa_bad_typeid", "v"), ty_void, 0)));
    }
    return dr(dr(off(dr(pt(p, ptr_to(cp)), cp), -8, ptr_to(t)), t), n->type);
}
/* the pointer; to a reference: the address */
Node *ldyncast(Node *n, Node **pre)
{
    Type *t = n->ival ? ptr_to(n->type) : n->type, *cp = cptr(), *vp = ptr_to(ty_void);
    Node *p = hold(pre, n->ival ? ad(glv(n->a, pre), cp) : val(n->a)), *x;
    if (n->op) x = bin(OP_ADD, pt(dup(p), cp), dr(off(dr(pt(dup(p), ptr_to(cp)), cp), -16, ptr_to(ty_long)), ty_long), cp);
    else {
        Node *a = pt(dup(p), vp);
        a->next = ad(rd(cx_low_typeinfo(n->optype)), vp);
        a->next->next = ad(rd(cx_low_typeinfo(n->ival ? plain(n->type) : plain(t->ptr_to))), vp);
        a->next->next->next = lit(-1, ty_long);
        x = rcall(rt_fn("__dynamic_cast", "ppppl"), vp, a);
    }
    if (!n->ival) return tern(bin(OP_NE, dup(p), lit(0, p->type), ty_int), pt(x, t), lit(0, t), t);
    Node *r = into(pre, x);
    *pre = cm(*pre, when(bin(OP_EQ, dup(r), lit(0, r->type), ty_int), rcall(rt_fn("__cxa_bad_cast", "v"), ty_void, 0)));
    return pt(r, t);
}

static int nhandlers(Node *n) { int k = 0; for (Node *h = n->params; h; h = h->next) k++; return k; }
/* the labels of the handlers, one after the other, and the one behind them: the first */
static int try_begin(Node *n)
{
    CxPlace p = { 0 };
    int l = L.nlab;
    L.nlab += nhandlers(n) + 1;
    CxClean *c = push(CL_TRY, p, 0);
    c->ehonly = 1;
    c->call = n;
    c->idx = l;
    return l;
}
static void handler(Node *h, int l, int after, int again)
{
    CxClean *m = L.cl;
    CxPlace none = { 0 };
    Type *vp = ptr_to(ty_void);
    put(label_at(l));
    eh_locals();
    CxClean *c = push(CL_ENDCATCH, none, 0);
    c->scope = (CxScope *)(void *)h->sval;
    c->idx = 1;
    int byctor = 0;
    if (h->optype) {
        CxSym *o = h->cs;
        Type *t = h->optype;
        byctor = h->a && h->a->a && NK(h->a->a) == N_cxctor;
        Node *e = rcall(rt_fn(byctor ? "__cxa_get_exception_ptr" : "__cxa_begin_catch", "pp"), vp, rd(L.exc));
        o->low = tmp(ptr_to(t));
        o->ind = 0;
        if (t->kind == T_ptr) {
            /* the pointer itself comes back */
            CcSym *k = local("__caught", t, 0);
            put_e(set(rd(k), pt(e, t)));
            put_e(set(rd(o->low), ad(rd(k), ptr_to(t))));
        } else put_e(set(rd(o->low), pt(e, ptr_to(t))));
        if (h->a) declare(h->a, byctor);
    }
    if (byctor || !h->optype) put_e(rcall(rt_fn("__cxa_begin_catch", "pp"), vp, rd(L.exc)));
    stmt(h->b);
    if (again) put_e(rcall(rt_fn("__cxa_rethrow", "v"), ty_void, 0));
    leave(m, 1, 0);
    put(goto_(after));
}
static void try_end(Node *n, int l, int again)
{
    int after = l + nhandlers(n);
    put(goto_(after));
    for (Node *h = n->params; h && !perr; h = h->next) handler(h, l++, after, again);
    put(label_at(after));
}
static void try_stmt(Node *n)
{
    CxClean *m = L.cl;
    int l = try_begin(n);
    stmt(n->b);
    L.cl = m;
    try_end(n, l, 0);
}


void stmt(Node *n)
{
    Node *s;
    CxClean *m = L.cl;
    if (!n || perr) return;
    if (n->line) L.at = n;
    switch (NK(n)) {
    case N_block:
        for (Node *k = n->decls; k; k = k->next) stmt(k);
        leave(m, 1, 0);
        return;
    case N_exprstmt: put_e(full_eff(n->a)); return;
    case N_nullstmt: return;
    case N_if:
        s = nn(N_if, 0);
        s->a = full_val(n->a);
        s->b = sub(n->b);
        if (n->c) s->c = sub(n->c);
        put(s);
        return;
    case N_while: case N_do: case N_for: {
        CxClean *sb = L.brk, *sc = L.cont;
        for (Node *k = n->kind == N_for ? n->decls : 0; k; k = k->next) stmt(k);
        s = nn(n->kind, 0);
        L.brk = L.cont = L.cl;
        if (n->kind == N_do) { s->b = sub(n->b); s->a = full_val(n->a); }
        else {
            if (n->a) s->a = full_val(n->a);
            if (n->kind == N_while) s->b = sub(n->b);
            else {
                if (n->b) s->b = full_eff(n->b);
                s->c = sub(n->c);
            }
        }
        L.brk = sb; L.cont = sc;
        put(s);
        leave(m, 1, 0);
        return;
    }
    case N_switch: {
        CxClean *sb = L.brk;
        Node *sw = L.sw;
        s = nn(N_switch, 0);
        s->a = full_val(n->a);
        s->optype = s->a->type;
        L.brk = L.cl;
        L.sw = s;
        s->b = sub(n->b);
        L.sw = sw;
        L.brk = sb;
        put(s);
        return;
    }
    case N_case: case N_default:
        s = nn(n->kind, 0);
        s->val64 = n->val64;
        s->ival = (uint32_t)n->val64;
        if (n->b) s->b = lit((long long)n->b->val64, L.sw->a->type);
        if (n->kind == N_case) { s->case_next = L.sw->case_next; L.sw->case_next = s; }
        else L.sw->default_case = s;
        s->a = sub(n->a);
        put(s);
        return;
    case N_label:
        s = nn(N_label, 0);
        s->ival = n->ival;
        s->a = sub(n->a);
        put(s);
        return;
    case N_break: leave(L.brk, 0, 0); put(nn(N_break, 0)); return;
    case N_continue: leave(L.cont, 0, 0); put(nn(N_continue, 0)); return;
    case N_goto: jump_to(n); return;
    case N_return: do_return(n); return;
    case N_cxdecl: declare(n, 0); return;
    case N_cxtry: try_stmt(n); return;
    case N_cxstatic: static_local(n); return;
    case N_asm: asm_code(n); return;
    default: cx_err_at(n, "internal error: this statement has no translation (%d)", NK(n));
    }
}

/* ------------------------------------------------------------------ */
/* functions */
typedef struct { Node *fn, *tail; int gp, sse, stk; List body; } FnOut;
static void fn_start(FnOut *o, CcSym *s)
{
    LFn z = { 0 };
    L = z;
    L.epi = -1;
    o->tail = 0; o->gp = 0; o->sse = 0; o->stk = 0;
    o->body.head = o->body.tail = 0;
    L.out = &o->body;
    o->fn = nn(N_func, s->type);
    o->fn->sym = s;
    o->fn->name = s->name;
    o->fn->line = s->line;
    o->fn->file = s->file;
    cur_fn = s;
    frame = 0;
    frame_maxal = 16;
}
/* the next parameter of the C function (func_def() in parse64.c does the same) */
static CcSym *param(FnOut *o, const char *nm, Type *t)
{
    CcSym *s = new_sym(nm ? nm : "", SK_LOCAL, t, 0);
    Node *pn = nn(N_param, t);
    int cls[2], ni, ns, nr = cc64_classify(t, cls, &ni, &ns);
    if (nr && o->gp + ni <= 6 && o->sse + ns <= 8) {
        pn->op = nr;
        pn->ival = (uint32_t)o->gp;
        pn->val64 = (unsigned long long)o->sse | (unsigned long long)((cls[0] == CC64_SSE ? 1 : 0) | (nr > 1 && cls[1] == CC64_SSE ? 2 : 0) | (cls[0] ? 0 : 4) | (nr > 1 && !cls[1] ? 8 : 0)) << 8;
        o->gp += ni;
        o->sse += ns;
        s->frame_off = t->kind == T_struct ? alloc_local(array_of(ty_long, (uint32_t)nr), cc64_align(t)) : alloc_local(t, 0);
    } else {
        int pa = (int)(cc64_align(t) / 8);
        if (pa > 1) o->stk = (o->stk + pa - 1) / pa * pa;
        s->frame_off = 16 + 8 * o->stk;
        o->stk += (int)((cc64_size(t) + 7) / 8);
    }
    pn->sym = s;
    pn->name = s->name;
    if (o->tail) o->tail->next = pn; else o->fn->params = pn;
    o->tail = pn;
    return s;
}
/* where an exception goes on that comes out of a call with the list c: CALL_PASS, CALL_TERM or a landing pad */
static int pad_for(CxClean *c, CcPad **out)
{
    int tr = 0, n = 0, all = 0;
    CxClean *k = c;
    *out = 0;
    for (; k && k->kind != CL_TERM; k = k->up) if (k->kind == CL_TRY) { tr = 1; n += nhandlers(k->call); }
    if (k || L.noex) { if (!tr) return CALL_TERM; }
    else if (!c) return CALL_PASS;
    if (!c->pad) {
        CcPad *p = (CcPad *)zalloc(sizeof(CcPad));
        p->act = (CcSym **)zalloc((uint32_t)(n + 1) * (uint32_t)sizeof(CcSym *));
        p->cleanup = k || L.noex;
        for (k = c; k && k->kind != CL_TERM && !all; k = k->up) {
            if (k->kind != CL_TRY) { p->cleanup = 1; continue; }
            for (Node *h = k->call->params; h; h = h->next) {
                if (h->optype) p->act[p->nact++] = cx_low_typeinfo(h->optype);
                else { p->act[p->nact++] = 0; all = 1; }
            }
        }
        p->label = L.nlab++;
        c->pad = p;
        p->from = c;
        if (L.padtail) L.padtail->next = p; else L.pads = p;
        L.padtail = p;
        eh_locals();
        /* the pad: from here on the list is worked off */
        Node *s = nn(N_ehpad, 0);
        s->ival = (uint32_t)p->label;
        s->a = rd(L.exc);
        s->b = rd(L.sel);
        put(s);
        if (!c->lab) c->lab = L.nlab++;
        put(goto_(c->lab));
    }
    *out = c->pad;
    return CALL_PASS;
}
static void pads_in(Node *n)
{
    for (; n; n = n->next) {
        if (n->kind == N_call) {
            CxClean *c = (CxClean *)(void *)n->sval;
            CcPad *p = 0;
            n->sval = 0;
            if (cc_cxx_noexc) n->slen = CALL_PASS;
            else if (n->slen != CALL_NOTHROW) { n->slen = (uint32_t)pad_for(c, &p); n->sval = (const char *)(void *)p; }
        }
        if (n->a) pads_in(n->a);
        if (n->b) pads_in(n->b);
        if (n->c) pads_in(n->c);
        if (n->decls) pads_in(n->decls);
        if (n->params) pads_in(n->params);
    }
}
/* what the landing pads do: every entry of the lists has its code once, and goes on to the next */
static void run_list(CxClean *c, CxClean *term, int *end)
{
    for (;;) {
        if (!c || c->kind == CL_TERM) {
            int t = c || L.noex;
            if (end[t]) { put(goto_(end[t])); return; }
            end[t] = L.nlab++;
            put(label_at(end[t]));
            L.cl = 0;
            put_e(rcall(rt_fn(t ? "__cxa_call_terminate" : "_Unwind_Resume", "vp"), ty_void, rd(L.exc)));
            put(nn(N_return, 0));
            return;
        }
        if (c->run) { put(goto_(c->lab)); return; }
        c->run = 1;
        if (!c->lab) c->lab = L.nlab++;
        put(label_at(c->lab));
        if (c->kind == CL_TRY) {
            int l = c->idx, all = 0;
            for (Node *h = c->call->params; h; h = h->next, l++) {
                if (!h->optype) { put(goto_(l)); all = 1; break; }
                Node *i = nn(N_if, 0), *s = nn(N_ehsel, ty_int);
                s->sym = cx_low_typeinfo(h->optype);
                i->a = bin(OP_EQ, rd(L.sel), s, ty_int);
                i->b = goto_(l);
                put(i);
            }
            if (all) return;
        } else {
            L.cl = term;
            put_e(cx_clean_code(c));
            L.cl = 0;
        }
        c = c->up;
    }
}
static void lpads(FnOut *o)
{
    List pads, code;
    CxClean *term = (CxClean *)zalloc(sizeof(CxClean));
    int end[2] = { 0, 0 };
    term->kind = CL_TERM;
    pads.head = pads.tail = 0; code.head = code.tail = 0;
    L.out = &pads;
    pads_in(o->body.head);
    if (!pads.head) return;
    L.out = &code;
    for (CcPad *p = L.pads; p; p = p->next) run_list((CxClean *)p->from, term, end);
    pads_in(code.head);                         /* nothing here has a pad of its own */
    if (!(o->body.tail && jumps(o->body.tail))) { L.out = &o->body; put(nn(N_return, 0)); }
    o->body.tail->next = pads.head;
    pads.tail->next = code.head;
    o->body.tail = code.tail;
}
static void fn_end(FnOut *o, int nlabels)
{
    CcSym *s = o->fn->sym;
    if (L.nlab < nlabels) L.nlab = nlabels;
    if (!perr) lpads(o);
    nlabels = L.nlab;
    o->fn->a = block_of(&o->body);
    o->fn->ival = align_up(frame, frame_maxal > 16 ? frame_maxal : 16);
    o->fn->align_attr = frame_maxal > 16 ? frame_maxal : 0;
    o->fn->slen = (uint32_t)nlabels;
    cur_fn = 0;
    if (perr) return;
    s->func = o->fn;
    s->defined = 1;
    for (CcSym *a = s->also; a; a = a->also) { a->func = o->fn; a->defined = 1; }
    cx_add_fn(o->fn);
}
static void param_in(FnOut *o, CxParam *p)
{
    Type *t = p->type, *c;
    CxSym *v = p->var;
    v->ind = 0;
    if (cx_is_ref(t) || t->kind != T_struct) { v->low = param(o, p->name, lty(t)); return; }
    if (cx_by_ref(t)) {
        v->low = param(o, p->name, ptr_to(plain(t)));
        v->low->cxtmp = 1;
        v->ind = 1;
        return;
    }
    c = param_ty(t);
    if (!c) { v->low = local(p->name ? p->name : "", plain(t), 0); return; }
    if (c->kind == T_struct) { v->low = param(o, p->name, plain(t)); return; }
    CcSym *r = param(o, p->name, c);
    v->low = local(p->name ? p->name : "", plain(t), 0);
    put_e(set(dr(ad(rd(v->low), ptr_to(c)), c), rd(r)));
}
/* the object's virtual table pointers: they point into this class's tables from here on */
static void set_vptrs(void)
{
    CxVptr *v;
    CxClass *c = L.cls;
    if (!c->dyn) return;
    int n = cx_vptrs(c, &v);
    Type *vp = ptr_to(ty_void), *cp = cptr();
    for (int i = 0; i < n; i++) {
        Node *x, *where;
        if (L.base && c->nvb) {
            /* a part of something bigger: the values come from the VTT, and the virtual bases are
             * where the table says that is in place by now */
            if (v[i].vtt < 0) {
                if (v[i].vb || v[i].idx < 0) continue;
                x = off(ad(rd(cx_low_vtable(c)), vp), 8LL * v[i].idx, vp);
            } else x = dr(vtt_at(v[i].vtt), vp);
            if (v[i].vb) {
                Node *vo_ = dr(off(dr(pt(rd(L.self), ptr_to(cp)), cp), cx_vbase_slot(c, v[i].vb), ptr_to(ty_long)), ty_long);
                where = off(bin(OP_ADD, pt(rd(L.self), cp), vo_, cp), v[i].in, ptr_to(vp));
            } else where = off(rd(L.self), v[i].in, ptr_to(vp));
        } else {
            if (v[i].idx < 0) continue;
            x = off(ad(rd(cx_low_vtable(c)), vp), 8LL * v[i].idx, vp);
            where = off(rd(L.self), v[i].off, ptr_to(vp));
        }
        put_e(set(dr(where, vp), x));
    }
}
static long long member_off(CxSym *m)
{
    long long o = 0;
    while (m->under) { o += member_off(m->under); m = m->enext; }
    return o + m->field->offset;
}
static void eh_part(CxPlace p, Type *t, int base)
{
    if (!dtor_of(t)) return;
    CxClean *c = push(CL_DTOR, p, t);
    c->ehonly = 1;
    c->base = (uint8_t)base;
    c->vtt = p.vtt;
}
static void ctor_body(CxSym *f)
{
    CxClass *c = L.cls;
    CxPlace self = at_ptr(L.self);
    int vset = 0;
    if (f->fn->deleg) {
        CxMemInit *i = f->fn->inits;
        self.base = L.base;
        self.vtt = 0;
        if (i && i->init) put_e(full_build(i->init, self));
        eh_part(self, c->type, L.base);
        return;
    }
    for (CxMemInit *i = f->fn->inits; i && !perr; i = i->next) {
        CxPlace p = self;
        if (i->base) {
            if (i->virt) {
                if (L.base) continue;
                for (int k = 0; k < c->nvb; k++) if (c->vb[k].cls == i->base) p.off = c->vb[k].off;
            } else for (int k = 0; k < c->nbases; k++) if (c->bases[k].cls == i->base && !c->bases[k].virt) p.off = c->bases[k].off;
            p.base = 1;
            p.vtt = i->base->nvb ? cx_vtt_sub(c, i->base, i->virt) : -1;
            put_e(full_build(i->init, p));
            eh_part(p, i->base->type, 1);
            continue;
        }
        if (!vset) { set_vptrs(); vset = 1; }
        CxSym *m = i->member, *own = m;
        while (own->under) own = own->enext;
        p.off = member_off(m);
        if (own->field->is_bitfield) {
            Full fe;
            Node *pre, *post, *lv = nn(N_member, lty(bitfield_type(own->field)));
            CxPlace w = self;
            w.off = p.off - own->field->offset;
            full_begin(&fe);
            Node *v = val(i->init);
            lv->a = dr(pl_adr(w, own->field->cs && own->field->cs->scope && own->field->cs->scope->sym ? own->field->cs->scope->sym->cls->type : c->type), c->type);
            lv->field = own->field;
            lv->name = own->field->name;
            Node *e = set(lv, to(v, lv->type));
            full_end(&fe, &pre, &post);
            put_e(cm(pre, cm(e, post)));
            continue;
        }
        put_e(full_build(i->init, p));
        eh_part(p, m->type, 0);
    }
    if (!vset) set_vptrs();
}
/* what a destructor destroys after its body: entered in the order it was made */
static void dtor_parts(void)
{
    CxClass *c = L.cls;
    CxPlace self = at_ptr(L.self);
    if (!L.base)
        for (int i = 0; i < c->nvb; i++) {
            CxPlace p = self;
            if (!cx_dtor(c->vb[i].cls)) continue;
            p.off = c->vb[i].off;
            CxClean *k = push(CL_DTOR, p, c->vb[i].cls->type);
            k->base = 1;
            k->vtt = c->vb[i].cls->nvb ? cx_vtt_sub(c, c->vb[i].cls, 1) : -1;
        }
    for (int i = 0; i < c->nbases; i++) {
        CxPlace p = self;
        if (c->bases[i].virt || !cx_dtor(c->bases[i].cls)) continue;
        p.off = c->bases[i].off;
        CxClean *k = push(CL_DTOR, p, c->bases[i].cls->type);
        k->base = 1;
        k->vtt = c->bases[i].cls->nvb ? cx_vtt_sub(c, c->bases[i].cls, 0) : -1;
    }
    if (c->is_union) return;
    for (CxSym *m = c->members; m; m = m->mnext) {
        if (m->kind != CS_FIELD || !dtor_of(m->type) || cx_in_anon_union(m->type)) continue;
        push(CL_DTOR, moved(self, m->field->offset), m->type);
    }
}

void cx_lower_fn(CxSym *f, int variant)
{
    CxFunc *fn = f->fn;
    CxClass *c = fn->cls && !(f->fl & SF_STATIC) ? fn->cls : 0;
    CcSym *s = cx_low_fn(f, variant);
    FnOut o;
    if (perr || s->defined) return;
    fn_start(&o, s);
    L.f = f;
    L.cls = c;
    if (variant == NEED_DEL) {
        /* D0: the destructor, then operator delete */
        L.self = param(&o, "this", ptr_to(c->type));
        L.self->cxtmp = 1;
        CxSym *od = cx_op_delete(c, c->type, 0, 0, cx_tok_of(f));
        if (perr || !od) return;
        put_e(dtor_one(f, rd(L.self), 0, -1));
        put_e(del_call(od, rd(L.self), lit(c->sd->size, ty_ulong), cc64_align(c->type)));
        fn_end(&o, 0);
        return;
    }
    int cd = fn->what == FN_CTOR || fn->what == FN_DTOR, ltry = 0;
    Node *ft = cd && fn->tree && fn->tree->decls && NK(fn->tree->decls) == N_cxtry && (fn->tree->decls->cxf & CXF_FNTRY) ? fn->tree->decls : 0;
    L.nlab = fn->nlabels + 1;
    if (fn->toknoex) cx_noexcept_parse(f);
    L.noex = (f->type->fq & FQ_NOEXCEPT) != 0;
    L.base = variant == NEED_BASE;
    L.rk = R_VOID;
    L.rt = ty_void;
    if (!cd) L.rk = ret_kind(f->type->fret, &L.rt);
    if (L.rk == R_MEM) { L.ret = param(&o, "", L.rt); L.ret->cxtmp = 1; }
    if (c) { L.self = param(&o, "this", ptr_to(c->type)); L.self->cxtmp = 1; }
    if (cd && L.base && c->nvb) { L.vtt = param(&o, "__vtt", ptr_to(ptr_to(ty_void))); L.vtt->cxtmp = 1; }
    for (CxParam *p = fn->params; p; p = p->next) {
        if (!p->var) { cx_err(p->tok, "internal error: a parameter of '%y' has no variable", f); return; }
        param_in(&o, p);
    }
    cur_variadic = f->type->fvariadic;
    if (cur_variadic) {
        cur_va_gp = o.gp;
        cur_va_sse = o.sse;
        cur_va_stack = o.stk;
        cur_va_save = alloc_local(array_of(ty_long, cc_no_sse ? 6 : 22), 16);
        o.fn->op = 1;
        o.fn->val64 = (unsigned long long)(long long)cur_va_save;
    }
    if (ft) ltry = try_begin(ft);               /* bases and members are inside */
    if (fn->what == FN_CTOR) ctor_body(f);
    else if (fn->what == FN_DTOR) {
        L.epi = fn->nlabels;
        set_vptrs();
        dtor_parts();
        L.body = L.cl;
    }
    CxClean *m = L.cl;
    if (ft) stmt(ft->b);
    else if (fn->tree) for (Node *k = fn->tree->decls; k; k = k->next) stmt(k);
    if (fn->what == FN_DTOR) {
        leave(m, 1, 0);
        if (L.epi_used) {
            Node *lb = nn(N_label, 0);
            lb->ival = (uint32_t)L.epi;
            lb->a = nn(N_nullstmt, 0);
            put(lb);
        }
        /* the label stands between: the parts are destroyed on every way */
        CxClean *k = L.cl;
        for (; k; k = k->up) { L.cl = k->up; if (!k->ehonly) put_e(cx_clean_code(k)); }
        L.cl = 0;
    } else {
        leave(0, 1, 0);
        /* the end of main is `return 0' (written out: C's optimizer leaves the value undefined there) */
        if (f->name == cx_n_main && f->scope == cx_global && fn->what == FN_PLAIN && !jumps(o.body.tail)) put(stmt_node(N_return, lit(0, ty_int)));
    }
    if (ft && !perr) {
        /* its handlers throw the exception again at their end */
        L.body = 0;
        L.epi = ltry + nhandlers(ft);           /* a return in one: behind them */
        try_end(ft, ltry, 1);
    }
    cur_variadic = 0;
    fn_end(&o, fn->nlabels + 1);
}

/* a thunk whose result has to be moved, too: a call of the function, not a jump */
void cx_lower_thunk(CxSym *f, int variant, CxVComp *k, CcSym *s)
{
    CxClass *c = f->fn->cls;
    CcSym *to_ = cx_low_fn(f, variant), *ps[MAXARG + 2];
    FnOut o;
    int n = 0, i = 0;
    if (perr) return;
    if (f->type->fvariadic) { cx_err_at(0, "a virtual function with '...' and a covariant result is not supported ('%y')", f); return; }
    fn_start(&o, s);
    L.cls = c;
    for (Node *p = s->type->fparams; p; p = p->next) {
        if (n > MAXARG) { cx_err_at(0, "too many parameters"); return; }
        ps[n++] = param(&o, "", p->type);
    }
    Type *cp = cptr(), *rt = s->type->fret;
    CcSym *self = tmp(cp), *res = tmp(rt);
    put_e(set(rd(self), off(rd(ps[0]), k->adj, cp)));
    if (k->vcall) put_e(set(rd(self), bin(OP_ADD, rd(self), dr(off(dr(pt(rd(self), ptr_to(cp)), cp), k->vcall, ptr_to(ty_long)), ty_long), cp)));
    Node *args = pt(rd(self), ptr_to(c->type)), *tail = args;
    for (i = 1; i < n; i++) { tail->next = rd(ps[i]); tail = tail->next; }
    put_e(set(rd(res), rcall(to_, rt, args)));
    Node *x = rd(res);
    if (k->rvb) x = bin(OP_ADD, pt(x, cp), dr(off(dr(pt(rd(res), ptr_to(cp)), cp), k->rvb, ptr_to(ty_long)), ty_long), cp);
    x = off(x, k->radj, rt);
    if (!cx_is_ref(f->type->fret)) x = tern(bin(OP_NE, rd(res), lit(0, rt), ty_int), x, lit(0, rt), rt);
    put(stmt_node(N_return, x));
    fn_end(&o, 0);
}

/* the functions that destroy arrays at exit */
int cx_lower_more(void)
{
    int any = 0;
    while (tcfs && !perr) {
        Tcf *k = tcfs;
        FnOut o;
        tcfs = k->next;
        fn_start(&o, k->fn);
        CcSym *p = param(&o, "", ptr_to(ty_void));
        p->cxtmp = 1;
        put_e(destroy(at_ptr(p), k->t, 0, -1));
        fn_end(&o, 0);
        any = 1;
    }
    return any;
}

/* ------------------------------------------------------------------ */
/* the initialization of this file's variables: [0] before main, [1] in each thread, when it asks for one of them */
typedef struct { LFn state; FnOut out; uint32_t frame, maxal; int any; CcSym *sym, *guard; } GInit;
static GInit gi[2];
void cx_ginit_start(void)
{
    for (int k = 0; k < 2; k++) {
        GInit *g = &gi[k];
        CcSym *s = new_sym("", SK_FUNC, 0, 0);
        s->type = low_type(cx_func_type(ty_void, 0, 0, 0), 0, 0, 0);
        s->is_static = 1;
        s->is_used = 1;
        g->sym = s;
        fn_start(&g->out, s);
        if (k) {
            /* if (guard) return; guard = 1; */
            s->name = s->elfname = "__tls_init";
            g->guard = new_sym("__tls_guard", SK_OBJ, ty_uchar, 0);
            g->guard->elfname = g->guard->name;
            g->guard->is_static = g->guard->is_tls = g->guard->defined = 1;
            Node *i = nn(N_if, 0), *r = nn(N_return, 0);
            i->a = bin(OP_NE, to(rd(g->guard), ty_int), lit(0, ty_int), ty_int);
            i->b = r;
            put(i);
            put_e(set(rd(g->guard), lit(1, ty_uchar)));
        }
        g->state = L;
        g->frame = frame;
        g->maxal = frame_maxal;
        g->any = 0;
        cur_fn = 0;
    }
}
/* v's initializer runs before main; other functions may be lowered between two variables */
void cx_ginit_var(CxSym *v)
{
    int dyn = cx_static_init(v), dt = !cx_is_ref(v->type) && dtor_of(v->type) != 0;
    if (perr || (!dyn && !dt)) return;
    GInit *q = &gi[(v->fl & SF_THREAD) != 0];
    L = q->state;
    L.out = &q->out.body;
    frame = q->frame;
    frame_maxal = q->maxal;
    cur_fn = q->sym;
    L.at = v->init && v->init->line ? v->init : 0;
    int inl = (v->fl & SF_INLINE) != 0 || v->tmpl;
    List b, *sv = L.out;
    b.head = b.tail = 0;
    if (inl) L.out = &b;
    if (inl) { CcSym *g = cx_low_guard(v); put_e(set(dr(ad(rd(g), ptr_to(ty_uchar)), ty_uchar), lit(1, ty_uchar))); }
    init_static_var(v, dyn ? v->init : 0);
    if (inl) {
        /* another file may have done it */
        CcSym *g = cx_low_guard(v);
        Node *i = nn(N_if, 0);
        L.out = sv;
        i->a = bin(OP_EQ, to(dr(ad(rd(g), ptr_to(ty_uchar)), ty_uchar), ty_int), lit(0, ty_int), ty_int);
        i->b = block_of(&b);
        put(i);
    }
    q->frame = frame;
    q->maxal = frame_maxal;
    q->state.nlab = L.nlab;
    q->state.exc = L.exc;
    q->state.sel = L.sel;
    q->any = 1;
    cur_fn = 0;
}
CcSym *cx_ginit_sym(int tls) { return gi[tls].sym; }
int cx_ginit_end(int tls, const char *nm)
{
    GInit *q = &gi[tls];
    if (!q->any || perr) return 0;
    L = q->state;
    frame = q->frame;
    frame_maxal = q->maxal;
    if (nm) q->sym->name = q->sym->elfname = nm;
    q->out.fn->name = q->sym->name;
    if (tls) add_global(q->guard);
    add_global(q->sym);
    fn_end(&q->out, 0);
    return 1;
}
/* T *wrapper() { (init && init()); return &v; } */
void cx_lower_tlswrap(CxSym *v, CcSym *w, CcSym *init, int maybe)
{
    FnOut o;
    fn_start(&o, w);
    Node *c = rcall(init, ty_void, 0);
    if (maybe) {
        Node *i = nn(N_if, 0);
        i->a = bin(OP_NE, ad(rd(init), ptr_to(ty_void)), lit(0, ptr_to(ty_void)), ty_int);
        i->b = nn(N_exprstmt, 0);
        i->b->a = c;
        put(i);
    } else put_e(c);
    CcSym *s = cx_low_var(v);
    Node *r = nn(N_return, 0);
    r->a = cx_is_ref(v->type) ? pt(rd(s), w->type->fret) : ad(rd(s), w->type->fret);
    put(r);
    fn_end(&o, 0);
}
