/* cxx_low_base.c -- the tools of the lowering (cxx_lower.c): C types for C++ ones, makers of C nodes, what an
 * expression does to others, copying and clearing bytes, calls of the runtime, destruction and clean-ups. */
#include "cxx_lower.h"

LFn L;
void no_value(Node *n)
{
    cx_err_at(n, NK(n) == N_cxpmcall ? "the member function of a member pointer can only be called" : "internal error: this expression has no translation (%d)", NK(n));
}

/* ------------------------------------------------------------------ */
/* types */
static Type *vuchar;
/* the C type of a scalar: bool is an unsigned char that is 0 or 1 */
Type *lty(Type *t)
{
    if (!t || !t->is_bool) return t;
    if (!t->is_volatile) return ty_uchar;
    if (!vuchar) vuchar = qualify(ty_uchar, 0, 1);
    return vuchar;
}
Type *plain(Type *t) { return cx_cv(t) ? cx_setcv(t, 0) : t; }
Type *cptr(void) { return ptr_to(ty_char); }

int cx_by_ref(Type *t)
{
    CxClass *c = cx_is_ref(t) ? 0 : cx_class_of(t);
    return c && c->nontriv_call;
}
int cx_ret_mem(Type *t)
{
    CxClass *c = cx_is_ref(t) ? 0 : cx_class_of(t);
    if (!c) return 0;
    return c->nontriv_call || (!cx_abi_empty(t) && !cc64_arg_regs(t));
}
/* a class that goes in one general register: the integer type that carries it */
static Type *small_int(Type *t)
{
    int cls[2], ni, ns;
    uint32_t s = cc64_size(t);
    if (s != 1 && s != 2 && s != 4 && s != 8) return 0;
    if (cc64_classify(t, cls, &ni, &ns) != 1 || cls[0] != CC64_INT) return 0;
    return s == 1 ? ty_uchar : s == 2 ? ty_ushort : s == 4 ? ty_uint : ty_ulong;
}
int ret_kind(Type *t, Type **c)
{
    if (t->kind == T_void) { *c = ty_void; return R_VOID; }
    if (cx_is_ref(t) || t->kind != T_struct) { *c = lty(plain(t)); return R_SCALAR; }
    if (cx_ret_mem(t)) { *c = ptr_to(plain(t)); return R_MEM; }
    if (cx_abi_empty(t)) { *c = ty_void; return R_EMPTY; }
    *c = small_int(t);
    if (*c) return R_INT;
    *c = plain(t);
    return R_STRUCT;
}
/* the C type a parameter arrives in; 0 = it is not passed */
Type *param_ty(Type *t)
{
    if (cx_is_ref(t) || t->kind != T_struct) return lty(plain(t));
    if (cx_by_ref(t)) return ptr_to(plain(t));
    if (cx_abi_empty(t)) return 0;
    Type *s = small_int(t);
    return s ? s : plain(t);
}
static void add_param(Type *ft, Node **tail, Type *t)
{
    Node *p = (Node *)zalloc(sizeof(Node));
    p->kind = N_param;
    p->type = t;
    if (*tail) (*tail)->next = p; else ft->fparams = p;
    *tail = p;
}
Type *low_type(Type *ft, CxClass *self, int vtt, int noret)
{
    Type *r = mktype(T_func, 0, 1, 0), *rt;
    Node *tail = 0;
    r->fproto = 1;
    r->fvariadic = ft->fvariadic;
    if (noret) r->fret = ty_void;
    else {
        int k = ret_kind(ft->fret, &rt);
        r->fret = rt;
        if (k == R_MEM) add_param(r, &tail, rt);
    }
    if (self) add_param(r, &tail, ptr_to(self->type));
    if (vtt) add_param(r, &tail, ptr_to(ptr_to(ty_void)));
    for (Node *p = ft->fparams; p; p = p->next) { Type *t = param_ty(p->type); if (t) add_param(r, &tail, t); }
    return r;
}
Type *cx_low_fntype(Type *ret) { return low_type(cx_func_type(ret, 0, 0, 0), 0, 0, 0); }
Type *cx_low_ftype(CxSym *f, int variant)
{
    CxFunc *fn = f->fn;
    CxClass *c = fn->cls && !(f->fl & SF_STATIC) ? fn->cls : 0;
    int cd = fn->what == FN_CTOR || fn->what == FN_DTOR;
    return low_type(f->type, c, cd && variant == NEED_BASE && c->nvb, cd);
}

/* ------------------------------------------------------------------ */
/* C nodes */
Node *nn(int k, Type *t)
{
    Node *n = (Node *)zalloc(sizeof(Node));
    n->kind = (NodeKind)k;
    n->type = t;
    if (L.at) { n->line = L.at->line; n->file = L.at->file; }
    return n;
}
Node *lit(long long v, Type *t)
{
    Node *n = nn(N_intlit, t);
    n->val64 = (unsigned long long)v;
    n->ival = (uint32_t)v;
    return n;
}
Node *bin(int op, Node *a, Node *b, Type *t)
{
    Node *n = nn(N_binop, t);
    n->op = op; n->a = a; n->b = b;
    return n;
}
Node *rd(CcSym *s)
{
    Node *n = nn(N_ident, s->type);
    n->sym = s;
    n->name = s->name;
    return n;
}
/* a, then b; either may be 0 */
Node *cm(Node *a, Node *b)
{
    if (!a) return b;
    if (!b) return a;
    Node *n = nn(N_comma, b->type);
    n->a = a; n->b = b;
    return n;
}
Node *set(Node *lv, Node *v)
{
    Node *n = nn(N_assign, lv->type);
    n->op = OP_ASSIGN;
    n->a = lv; n->b = v;
    n->optype = lv->type;
    return n;
}
Node *tern(Node *c, Node *a, Node *b, Type *t)
{
    Node *n = nn(N_ternary, t);
    n->a = c; n->b = a; n->c = b;
    return n;
}
Node *vo(Node *e)                /* as an expression of type void */
{
    if (!e) e = lit(0, ty_int);
    if (e->type->kind == T_void) return e;
    Node *n = nn(N_cast, ty_void);
    n->a = e;
    return n;
}
Node *when(Node *c, Node *e) { return tern(c, vo(e), vo(0), ty_void); }
/* a scalar converted to the C type t */
Node *to(Node *v, Type *t)
{
    Type *f = v->type;
    t = lty(t);
    if (f->kind == t->kind && f->size == t->size && f->is_float == t->is_float && f->is_i128 == t->is_i128) return v;
    Node *n = mkcast(v, t);
    if (n != v && !n->line && L.at) { n->line = L.at->line; n->file = L.at->file; }
    return n;
}
/* a pointer (a new node) as another pointer */
Node *pt(Node *p, Type *t)
{
    if (p->type->kind == T_ptr && t->kind == T_ptr && !p->type->is_volatile) { p->type = t; return p; }
    return to(p, t);
}
/* p + o bytes */
Node *off(Node *p, long long o, Type *t)
{
    if (o) {
        if (p->kind == N_binop && p->op == OP_ADD && p->b->kind == N_intlit && p->type->kind == T_ptr) {
            p->b = lit((long long)p->b->val64 + o, ty_long);
            if (!p->b->val64) p = p->a;
        } else p = bin(OP_ADD, p, lit(o, ty_long), p->type);
    }
    return pt(p, t);
}
static int same_rep(Type *a, Type *b)
{
    if (a->kind != b->kind || a->is_volatile != b->is_volatile || a->is_float != b->is_float) return 0;
    if (a->kind == T_struct) return a->strct == b->strct;
    if (a->kind == T_func) return 1;
    return cc64_size(a) == cc64_size(b);
}
Node *dr(Node *p, Type *t)       /* *p as a t */
{
    t = lty(t);
    if (p->kind == N_addr && same_rep(p->a->type, t)) return p->a;
    Node *n = nn(N_deref, t);
    n->a = p;
    return n;
}
Node *ad(Node *lv, Type *t)      /* &lv as a t */
{
    if (lv->kind == N_deref) return pt(lv->a, t);
    if (lv->type->kind == T_func) { Node *n = nn(N_cast, t); n->a = lv; return n; }
    Node *n = nn(N_addr, t);
    n->a = lv;
    return n;
}

CcSym *local(const char *name, Type *t, uint32_t align)
{
    CcSym *s = new_sym(name, SK_LOCAL, lty(t), 0);
    if (L.at) { s->file = L.at->file; s->line = L.at->line; }
    s->align_attr = align;
    s->frame_off = alloc_local(s->type, align);
    return s;
}
/* a local for lowering itself: nobody else knows it */
CcSym *tmp(Type *t)
{
    CcSym *s = local("__t", plain(t), 0);
    s->cxtmp = 1;
    return s;
}

CxPlace at_sym(CcSym *s) { CxPlace p; p.s = s; p.ind = 0; p.off = 0; p.base = 0; p.vtt = -1; return p; }
CxPlace at_ptr(CcSym *s) { CxPlace p = at_sym(s); p.ind = 1; return p; }
CxPlace moved(CxPlace p, long long o) { p.off += o; p.base = 0; p.vtt = -1; return p; }
Node *pl_adr(CxPlace p, Type *t)
{
    Node *n;
    if (p.ind) n = rd(p.s);
    else { n = nn(N_addr, ptr_to(p.s->type)); n->a = rd(p.s); }
    return off(n, p.off, ptr_to(t));
}
Node *pl_lv(CxPlace p, Type *t) { return dr(pl_adr(p, t), t); }

/* the value is there again when it is computed again, and nothing in between changes it */
static int stable(Node *n)
{
    switch (n->kind) {
    case N_intlit: case N_strlit: return 1;
    case N_ident: return n->sym->cxtmp || n->sym->kind == SK_FUNC;
    case N_addr: {
        Node *a = n->a;
        while (a->kind == N_member) a = a->a;
        return a->kind == N_ident || a->kind == N_strlit || (a->kind == N_deref && stable(a->a));
    }
    case N_cast: return n->a->type->kind == T_func ? n->a->kind == N_ident : stable(n->a);
    case N_binop: return (n->op == OP_ADD || n->op == OP_SUB) && stable(n->a) && stable(n->b);
    default: return 0;
    }
}
int stable_lv(Node *n)
{
    while (n->kind == N_member) n = n->a;
    return n->kind == N_ident || n->kind == N_strlit || (n->kind == N_deref && stable(n->a));
}
Node *dup(Node *n)
{
    if (!n) return 0;
    Node *c = cx_copy(n);
    c->a = dup(n->a);
    c->b = dup(n->b);
    return c;
}
Node *set_any(Node *lv, Node *v)         /* a struct value, too */
{
    return set(lv, v);
}
/* v in front, a local instead; after it dup() gives as many copies as are wanted */
Node *into(Node **pre, Node *v)
{
    CcSym *t = tmp(v->type);
    *pre = cm(*pre, set_any(rd(t), v));
    return rd(t);
}
Node *hold(Node **pre, Node *v)
{
    while (v->kind == N_comma) { *pre = cm(*pre, v->a); v = v->b; }
    return stable(v) ? v : into(pre, v);
}

/* ------------------------------------------------------------------ */
/* what an expression does to others: 1 = it reads something that may change, 2 = it changes something */
static int own_place(Node *lv)          /* a part of one of lowering's own locals */
{
    while (lv->kind == N_member) lv = lv->a;
    if (lv->kind == N_ident) return lv->sym->cxtmp;
    if (lv->kind != N_deref) return 0;
    Node *p = lv->a;
    while (p->kind == N_cast || (p->kind == N_binop && p->op == OP_ADD && p->b->kind == N_intlit)) p = p->a;
    return p->kind == N_addr && own_place(p->a);
}
int fx_adr(Node *lv)
{
    while (lv->kind == N_member) lv = lv->a;
    return lv->kind == N_deref ? fx(lv->a) : lv->kind == N_ident || lv->kind == N_strlit ? 0 : fx(lv);
}
int fx(Node *n)
{
    int r;
    if (!n) return 0;
    switch (n->kind) {
    case N_intlit: case N_charlit: case N_strlit: case N_frameaddr: return 0;
    case N_ident:
        if (n->sym->kind == SK_FUNC || n->sym->cxtmp || n->type->kind == T_array || n->type->kind == T_func) return 0;
        return n->sym->type->is_volatile ? 3 : 1;
    case N_member: case N_deref:
        r = fx_adr(n);
        if (n->type->is_volatile) return 3;
        return own_place(n) ? r : r | 1;
    case N_addr: return fx_adr(n->a);
    case N_cast: case N_unop: return fx(n->a);
    case N_binop: case N_comma: return fx(n->a) | fx(n->b);
    case N_ternary: return fx(n->a) | fx(n->b) | fx(n->c);
    case N_assign:
        r = fx_adr(n->a) | fx(n->b);
        if (n->op != OP_ASSIGN && !own_place(n->a)) r |= 1;
        return own_place(n->a) ? r : r | 2;
    default: return 3;
    }
}
int disturb(int a, int b) { return ((a & 2) && b) || ((b & 2) && a); }
/* *a has to be evaluated before something with the effects b: what to put in front, or 0 */
Node *first(Node **a, int b)
{
    Node *pre = 0;
    if (!disturb(fx(*a), b)) return 0;
    *a = into(&pre, *a);
    return pre;
}
/* the value is read from a user's variable at the end: the optimizer keeps the register itself, and an
 * operand evaluated later would still change it */
int late_read(Node *n)
{
    while (n->kind == N_comma || n->kind == N_cast) n = n->kind == N_comma ? n->b : n->a;
    return n->kind == N_ident && n->sym->kind == SK_LOCAL && !n->sym->cxtmp;
}

/* ------------------------------------------------------------------ */
/* bytes */

/* the scalars t is made of; -1 = more than max, or something that cannot be split (unions, bit-fields) */
int leaves(Type *t, uint32_t at, Leaf *v, int n, int max)
{
    if (n < 0) return -1;
    if (cx_is_memfn(t)) {
        if (n + 2 > max) return -1;
        v[n].off = at; v[n++].t = ty_long;
        v[n].off = at + 8; v[n++].t = ty_long;
        return n;
    }
    if (t->kind == T_array) {
        uint32_t s = cc64_size(t->elem);
        if (!t->arr_len || t->arr_len > (uint32_t)max) return -1;
        for (uint32_t i = 0; i < t->arr_len && n >= 0; i++) n = leaves(t->elem, at + i * s, v, n, max);
        return n;
    }
    if (t->kind == T_struct) {
        CxClass *c = t->strct->cls;
        if (!c) {
            if (t->strct->is_union) return -1;
            for (Field *f = t->strct->fields; f && n >= 0; f = f->next) n = f->is_bitfield ? -1 : leaves(f->type, at + f->offset, v, n, max);
            return n;
        }
        if (c->is_union || c->dyn) return -1;
        for (int i = 0; i < c->nbases && n >= 0; i++) if (!c->bases[i].cls->is_empty) n = leaves(c->bases[i].cls->type, at + c->bases[i].off, v, n, max);
        for (CxSym *m = c->members; m && n >= 0; m = m->mnext) {
            if (m->kind != CS_FIELD) continue;
            if (m->field->is_bitfield) { if (m->field->bit_width) return -1; continue; }
            CxClass *k = cx_is_ref(m->type) ? 0 : cx_class_of(m->type);
            if (k && k->is_empty) continue;
            n = leaves(m->type, at + m->field->offset, v, n, max);
        }
        return n;
    }
    if (t->kind == T_void || t->kind == T_func || n >= max) return -1;
    v[n].off = at;
    v[n].t = lty(plain(t));
    return n + 1;
}
/* how many bytes of an object of type t are its own (what follows may be a derived class's) */
uint32_t body_size(Type *t)
{
    CxClass *c = cx_is_ref(t) ? 0 : cx_class_of(t);
    if (!c) return cc64_size(t);
    if (c->is_empty) return 0;
    return c->nvsize < c->sd->size ? c->nvsize : c->sd->size;
}
typedef struct RawTy RawTy;
struct RawTy { uint32_t n; Type *t; RawTy *next; };
static RawTy *raws;
Type *raw(uint32_t n)            /* n bytes without a meaning */
{
    for (RawTy *r = raws; r; r = r->next) if (r->n == n) return r->t;
    RawTy *r = (RawTy *)zalloc(sizeof(RawTy));
    StructDef *sd = (StructDef *)zalloc(sizeof(StructDef));
    sd->size = n; sd->align = 1; sd->complete = 1;
    r->n = n;
    r->t = mktype(T_struct, n, 1, 0);
    r->t->strct = sd;
    r->next = raws;
    raws = r;
    return r->t;
}
Type *unit_of(uint32_t n) { return n >= 8 ? ty_ulong : n >= 4 ? ty_uint : n >= 2 ? ty_ushort : ty_uchar; }
/* the object at the address d = the one at s */
Node *copy_obj(Node *d, Node *s, Type *t)
{
    uint32_t n = body_size(t);
    Node *pre = 0, *e = 0;
    Leaf v[4];
    if (!n) { if (fx(s) & 2) e = s; if (fx(d) & 2) e = cm(e, d); return e; }
    int k = leaves(t, 0, v, 0, 4);
    if (k > 0) {
        s = hold(&pre, s);
        d = hold(&pre, d);
        for (int i = 0; i < k; i++)
            e = cm(e, set(dr(off(dup(d), v[i].off, ptr_to(v[i].t)), v[i].t), dr(off(dup(s), v[i].off, ptr_to(v[i].t)), v[i].t)));
        return cm(pre, e);
    }
    Type *r = n == 1 || n == 2 || n == 4 || n == 8 ? unit_of(n) : raw(n);
    pre = first(&s, fx(d));
    return cm(pre, set(dr(pt(d, ptr_to(r)), r), dr(pt(s, ptr_to(r)), r)));
}
int cx_has_memptr(Type *t)
{
    if (cx_is_ref(t)) return 0;
    while (t->kind == T_array) t = t->elem;
    if (cx_is_memptr(t)) return 1;
    CxClass *c = cx_class_of(t);
    if (!c) return 0;
    for (int i = 0; i < c->nbases; i++) if (cx_has_memptr(c->bases[i].cls->type)) return 1;
    for (CxSym *m = c->members; m; m = m->mnext) if (m->kind == CS_FIELD && cx_has_memptr(m->type)) return 1;
    return 0;
}
Node *fill_zero(Node *p, Node *bytes)
{
    Node *q = 0, *tail = 0;
    static const int kinds[3] = { 0, 1, 2 };
    for (int i = 0; i < 3; i++) {
        Node *a = cx_param_node(kinds[i] == 0 ? ptr_to(ty_void) : kinds[i] == 1 ? ty_int : ty_ulong);
        if (tail) tail->next = a; else q = a;
        tail = a;
    }
    CcSym *f = cx_raw_fn("memset", cx_func_type(ptr_to(ty_void), q, 0, 0));
    p = pt(p, ptr_to(ty_void));
    p->next = lit(0, ty_int);
    p->next->next = bytes;
    return rcall(f, ptr_to(ty_void), p);
}
/* the null pointers to data members (-1) of a t at p + off, behind the zeros; n counts them */
static Node *minus_ones(Node *e, CxPlace p, uint32_t at, Type *t, int base, int *n)
{
    if (cx_is_ref(t) || !cx_has_memptr(t)) return e;
    if (cx_is_memptr(t)) {
        if (++*n > 200) return e;
        return cm(e, set(pl_lv(moved(p, at), t), lit(-1, t)));
    }
    if (t->kind == T_array) {
        uint32_t s = cc64_size(t->elem);
        for (uint32_t i = 0; i < t->arr_len && *n <= 200; i++) e = minus_ones(e, p, at + i * s, t->elem, 0, n);
        return e;
    }
    CxClass *c = cx_class_of(t);
    if (!c) return e;
    for (int i = 0; i < c->nbases; i++) if (!c->bases[i].virt) e = minus_ones(e, p, at + c->bases[i].off, c->bases[i].cls->type, 1, n);
    for (int i = 0; i < c->nvb && !base; i++) e = minus_ones(e, p, at + c->vb[i].off, c->vb[i].cls->type, 1, n);
    for (CxSym *m = c->members; m; m = m->mnext) if (m->kind == CS_FIELD && !(c->is_union && m != c->members)) e = minus_ones(e, p, at + m->field->offset, m->type, 0, n);
    return e;
}
/* zero-initialization (a null pointer to a data member is -1) */
Node *zero_at(CxPlace p, Type *t)
{
    uint32_t n = body_size(t);
    Node *e = 0;
    Leaf v[16];
    CxClass *vc = cx_is_ref(t) ? 0 : cx_class_of(t);
    if (vc && (!vc->nvb || p.base)) vc = 0;
    if (vc) n = vc->dsize > vc->nvsize ? vc->dsize : vc->nvsize;         /* a complete object: its virtual bases, too */
    if (!n) return 0;
    int k = leaves(t, 0, v, 0, 16);
    if (k > 0 && (k <= 8 || cx_has_memptr(t))) {
        for (int i = 0; i < k; i++) e = cm(e, set(pl_lv(moved(p, v[i].off), v[i].t), lit(cx_is_memptr(v[i].t) ? -1 : 0, v[i].t)));
        return e;
    }
    if (n > 64) e = fill_zero(pl_adr(p, t), lit(n, ty_ulong));
    else for (uint32_t i = 0; i < n; ) {
        Type *u = unit_of(n - i);
        e = cm(e, set(pl_lv(moved(p, i), u), lit(0, u)));
        i += u->size;
    }
    if (cx_has_memptr(t)) {
        int m = 0;
        e = minus_ones(e, p, 0, t, p.base, &m);
        if (m > 200) { cx_err_at(L.at, "zero-initializing the type '%t', which holds more than 200 pointers to data members, is not supported", t); return 0; }
    }
    return e;
}

/* ------------------------------------------------------------------ */
/* calls of functions known here */
/* the functions of the C++ runtime and the C library that lowering calls and that throw nothing */
static int cx_nothrow_rt(const char *name)
{
    static const char *const names[] = { "memset", "memcpy", "memmove", "__cxa_guard_acquire", "__cxa_guard_release", "__cxa_guard_abort", "__cxa_atexit",
        "__cxa_thread_atexit", "__cxa_allocate_exception", "__cxa_free_exception", "__cxa_begin_catch", "__cxa_get_exception_ptr", "__cxa_call_terminate",
        "__dynamic_cast", 0 };
    for (int i = 0; names[i]; i++) {
        const char *a = names[i], *b = name;
        while (*a && *a == *b) { a++; b++; }
        if (*a == *b) return 1;
    }
    return 0;
}
Node *rcall(CcSym *fn, Type *ret, Node *args)
{
    Node *c = nn(N_call, ret), *f = nn(N_ident, fn->type);
    f->sym = fn;
    f->name = fn->name;
    c->a = f;
    c->params = args;
    for (Node *a = args; a; a = a->next) c->ival++;
    c->op = fn->type->fvariadic || !fn->type->fproto;
    c->sval = (const char *)(void *)L.cl;
    c->slen = fn->nothrow ? CALL_NOTHROW : CALL_PASS;
    return c;
}
CcSym *cx_raw_fn(const char *name, Type *t)
{
    CcSym *s = cx_extern_sym(name, SK_FUNC, 0);
    if (!s->type) { s->type = low_type(t, 0, 0, 0); s->nothrow = cx_nothrow_rt(name); }
    return s;
}
/* a runtime function: sig = the result, then the parameters: v void, p void *, i int, l unsigned long */
CcSym *rt_fn(const char *name, const char *sig)
{
    CcSym *s = cx_extern_sym(name, SK_FUNC, 0);
    if (s->type) return s;
    Type *ty[8];
    int n = 0;
    s->nothrow = cx_nothrow_rt(name);
    for (const char *c = sig; *c; c++) ty[n++] = *c == 'v' ? ty_void : *c == 'p' ? ptr_to(ty_void) : *c == 'i' ? ty_int : ty_ulong;
    Node *q = 0, *tail = 0;
    for (int i = 1; i < n; i++) { Node *a = cx_param_node(ty[i]); if (tail) tail->next = a; else q = a; tail = a; }
    s->type = low_type(cx_func_type(ty[0], q, 0, 0), 0, 0, 0);
    return s;
}
/* the VTT from entry i on, in a constructor or destructor */
Node *vtt_at(int i)
{
    Type *t = ptr_to(ptr_to(ty_void));
    if (i < 0) i = 0;
    if (L.vtt) return off(rd(L.vtt), 8LL * i, t);
    return off(ad(rd(cx_low_vtt(L.cls)), t), 8LL * i, t);
}
/* the function in slot `slot' of the object at the (stable) address obj */
Node *vslot(Node *obj, int slot, Type *ft)
{
    Type *cp = cptr(), *fp = ptr_to(ft);
    return dr(off(dr(pt(dup(obj), ptr_to(cp)), cp), 8LL * slot, ptr_to(fp)), fp);
}
Node *icall(Node *f, Type *ret, Node *args)      /* through a pointer */
{
    Node *c = nn(N_call, ret);
    c->a = f;
    c->params = args;
    for (Node *a = args; a; a = a->next) c->ival++;
    c->sval = (const char *)(void *)L.cl;
    return c;
}

/* ------------------------------------------------------------------ */
/* destruction */
CxSym *dtor_of(Type *t)
{
    if (cx_is_ref(t)) return 0;
    while (t->kind == T_array) t = t->elem;
    CxClass *c = cx_class_of(t);
    return c ? cx_dtor(c) : 0;
}
Node *dtor_one(CxSym *d, Node *obj, int base, int vtt)
{
    CxClass *c = d->fn->cls;
    CcSym *s = cx_low_fn(d, base ? NEED_BASE : NEED_FN);
    obj = pt(obj, ptr_to(c->type));
    obj->next = 0;
    if (base && c->nvb) obj->next = vtt_at(vtt);
    return rcall(s, ty_void, obj);
}
Node *block_of(List *l) { Node *b = nn(N_block, 0); b->decls = l->head; return b; }
void put(Node *s)
{
    s->next = 0;
    if (L.out->tail) L.out->tail->next = s; else L.out->head = s;
    L.out->tail = s;
}
void put_e(Node *e)
{
    if (!e) return;
    Node *s = nn(N_exprstmt, 0);
    s->a = e;
    put(s);
}
Node *sexpr(List *l, Node *v, Type *t)
{
    Node *n = nn(N_stmtexpr, t);
    n->a = block_of(l);
    n->b = v;
    return n;
}
/* the elements from the address `from' (stable) up to the pointer q, the last one first */
Node *destroy_down(CxSym *d, Type *el, Node *from, CcSym *q)
{
    List l, b, *sv = L.out;
    l.head = l.tail = 0; b.head = b.tail = 0;
    Node *w = nn(N_while, 0);
    w->a = bin(OP_NE, rd(q), pt(from, q->type), ty_int);
    L.out = &b;
    put_e(set(rd(q), off(rd(q), -(long long)cx_sizeof(el), q->type)));
    put_e(dtor_one(d, rd(q), 0, -1));
    w->b = block_of(&b);
    L.out = &l;
    put(w);
    L.out = sv;
    return sexpr(&l, 0, ty_void);
}
Node *destroy(CxPlace p, Type *t, int base, int vtt)
{
    CxSym *d = dtor_of(t);
    unsigned long long n = 1;
    Type *el = t;
    if (!d) return 0;
    for (; el->kind == T_array; el = el->elem) n *= el->arr_len;
    if (!n) return 0;
    if (n == 1) return dtor_one(d, pl_adr(p, el), base, vtt);
    CcSym *q = tmp(ptr_to(plain(el)));
    Node *e = set(rd(q), off(pl_adr(p, el), (long long)(n * cx_sizeof(el)), q->type));
    return cm(e, destroy_down(d, plain(el), pl_adr(p, el), q));
}

CxClean *push(int kind, CxPlace at, Type *t)
{
    CxClean *c = (CxClean *)zalloc(sizeof(CxClean));
    c->up = L.cl;
    c->kind = (uint8_t)kind;
    c->at = at;
    c->type = t;
    L.cl = c;
    return c;
}
/* a copy of c in the list */
static void again(CxClean *c)
{
    CxClean *x = (CxClean *)zalloc(sizeof(CxClean));
    *x = *c;
    x->up = L.cl;
    x->gone = 0;
    L.cl = x;
}
/* take the entries with `gone' out that are newer than m: what else is newer is entered once more (calls keep the lists they saw) */
void drop_gone(CxClean *m)
{
    CxClean *k = L.cl, *last = 0;
    int n = 0;
    for (; k && k != m; k = k->up) if (k->gone) last = k;
    if (!last) return;
    for (k = L.cl; k != last; k = k->up) if (!k->gone) n++;
    CxClean **v = (CxClean **)zalloc((uint32_t)(n + 1) * (uint32_t)sizeof(CxClean *));
    n = 0;
    for (k = L.cl; k != last; k = k->up) if (!k->gone) v[n++] = k;
    L.cl = last->up;
    while (n > 0) again(v[--n]);
}
void drop(CxClean *c) { c->gone = 1; drop_gone(c->up); }
/* an object of type t at `at' is there, but what it is a part of is not finished: until drop_gone() */
void partly(CxPlace at, Type *t)
{
    if (!dtor_of(t)) return;
    CxClean *c = push(CL_DTOR, at, t);
    c->ehonly = 1;
    c->gone = 1;
}
Node *del_call(CxSym *od, Node *p, Node *size, uint32_t al)
{
    p = pt(p, ptr_to(ty_void));
    p->next = 0;
    Node *tail = p;
    for (CxParam *q = od->fn->params->next; q; q = q->next) {
        Node *a = cx_same_uq(q->type, ty_ulong) ? size : lit(al, lty(plain(q->type)));
        a->next = 0;
        tail->next = a;
        tail = a;
    }
    return rcall(cx_low_fn(od, NEED_FN), ty_void, p);
}
Node *cx_clean_code(CxClean *c)
{
    Node *e = 0;
    if (c->kind == CL_DTOR) e = destroy(c->at, c->type, c->base, c->vtt);
    else if (c->kind == CL_ARR) e = destroy_down(dtor_of(c->type), plain(c->type), pl_adr(c->at, c->type), c->end);
    else if (c->kind == CL_DELETE) e = free_new(c);
    else if (c->kind == CL_GUARD) e = rcall(rt_fn("__cxa_guard_abort", "vp"), ty_void, ad(rd(c->end), ptr_to(ty_void)));
    else if (c->kind == CL_FREEEXC) e = rcall(rt_fn("__cxa_free_exception", "vp"), ty_void, rd(c->mem));
    else if (c->kind == CL_ENDCATCH) e = rcall(rt_fn("__cxa_end_catch", "v"), ty_void, 0);
    if (e && c->flag) e = when(rd(c->flag), e);
    return e;
}
/* the temporary at `at' is destroyed at the end of the full expression (ext: of the block) */
void owned(CxPlace at, Type *t, Node **pre, int ext)
{
    if (!dtor_of(t)) return;
    CxClean *c = push(CL_DTOR, at, t);
    c->ext = (uint8_t)ext;
    if (L.cond) {
        FlagList *f = (FlagList *)zalloc(sizeof(FlagList));
        f->s = tmp(ty_int);
        f->next = L.flags;
        L.flags = f;
        c->flag = f->s;
        *pre = cm(*pre, set(rd(f->s), lit(1, ty_int)));
    }
}
void full_begin(Full *f)
{
    f->cl = L.cl; f->flags = L.flags; f->cond = L.cond;
    L.flags = 0; L.cond = 0;
}
/* *pre goes before the expression, *post after it */
void full_end(Full *f, Node **pre, Node **post)
{
    CxClean *keep[64];
    int nk = 0;
    *pre = 0; *post = 0;
    for (CxClean *c = L.cl; c != f->cl; c = c->up) {
        if (c->ext) { if (nk < 64) keep[nk] = c; nk++; continue; }
        if (c->ehonly) continue;
        L.cl = c->up;
        *post = cm(*post, cx_clean_code(c));
    }
    if (nk > 64) { cx_err_at(L.at, "too many temporaries in one expression"); nk = 0; }
    L.cl = f->cl;
    while (nk > 0) {
        CxClean *x = (CxClean *)zalloc(sizeof(CxClean));
        *x = *keep[--nk];
        x->up = L.cl;
        x->ext = 0;
        L.cl = x;
    }
    for (FlagList *l = L.flags; l; l = l->next) *pre = cm(*pre, set(rd(l->s), lit(0, ty_int)));
    L.flags = f->flags;
    L.cond = f->cond;
}
Node *full_eff(Node *n)
{
    Full f;
    Node *pre, *post, *sv = L.at;
    if (n->line) L.at = n;
    full_begin(&f);
    Node *e = eff(n);
    full_end(&f, &pre, &post);
    e = cm(pre, cm(e, post));
    L.at = sv;
    return e;
}
Node *full_val(Node *n)
{
    Full f;
    Node *pre, *post, *sv = L.at;
    if (n->line) L.at = n;
    full_begin(&f);
    Node *e = val(n);
    full_end(&f, &pre, &post);
    if (post) {
        CcSym *t = tmp(e->type);
        e = cm(set_any(rd(t), e), cm(post, rd(t)));
    }
    e = cm(pre, e);
    L.at = sv;
    return e;
}
Node *full_build(Node *n, CxPlace p)
{
    Full f;
    Node *pre, *post, *sv = L.at;
    if (n->line) L.at = n;
    full_begin(&f);
    Node *e = build(n, p);
    full_end(&f, &pre, &post);
    e = cm(pre, cm(e, post));
    L.at = sv;
    return e;
}
