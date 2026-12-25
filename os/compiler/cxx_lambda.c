/* cxx_lambda.c -- lambda expressions.
 *
 * A lambda is a class without a name (the closure type) with an operator(), made
 * and parsed on the spot: the body tells which variables the [=] and [&] forms
 * capture.  Each capture is a member of the class; a name of the function around in
 * the body becomes (*this).member (cx_capture).  The scopes:
 *
 *      the block the lambda stands in
 *        a block with the init-captures ([x = e])
 *          the closure class (none of its members has a name that lookup finds)
 *            the parameters and the body
 *
 * In the body cx_f->thisv is 0: 'this' is the one of the function around, captured
 * like a variable; the closure's own is only in the trees made here.
 *
 * Generic lambdas (auto parameters, []<class T>) are templates: cx_lambda_generic()
 * in cxx_tmpl.c gets the closure class and the tokens; what the body captures is
 * found by its names (scan_captures), since it is not parsed here.
 *
 * Freestanding, and written in the C the compiler itself accepts. */
#include "cxx.h"

typedef struct CxCap CxCap;
typedef struct CxLambda CxLambda;
struct CxCap {
    CxSym  *v;                  /* the variable or structured binding; 0 = this */
    CxSym  *m;                  /* the closure's member */
    Node   *init;               /* its initializer, in the function around */
    int     star;               /* [*this] */
    CxCap  *next;
};
struct CxLambda {
    CxClass *c;
    CxSym   *outfn;             /* the function around, or 0 */
    CxLambda *out;              /* ... when that is a lambda, too */
    Type    *thist;             /* the type of 'this' around it (a pointer), 0 = none */
    CxCap   *cap, *tail;
    CxScope *names;             /* where the init-captures are declared */
    int      dflt;              /* 0, '=' or '&' */
    int      mut;               /* mutable: operator() is not const */
    int      closed;            /* the class is complete: nothing can be added */
    int      gen;               /* a generic one that captures nothing: 1 */
};

static CxLambda *lambda_of(CxSym *f) { return f && f->kind == CS_FUNC && f->fn->cls ? f->fn->cls->lam : 0; }
static CxLambda *current(void) { return cx_f ? lambda_of(cx_f->fn) : 0; }
int cx_in_lambda(void) { return current() != 0; }

/* ------------------------------------------------------------------ */
/* captures */
static CxCap *find(CxLambda *l, CxSym *v)
{
    for (CxCap *c = l->cap; c; c = c->next) if (c->v == v) return c;
    return 0;
}
static CxCap *add(CxLambda *l, CxSym *v, const char *name, Type *ty, Node *init, Token *t)
{
    CxCap *c = (CxCap *)zalloc(sizeof(CxCap));
    c->v = v;
    c->init = init;
    c->m = cx_add_field(l->c, name, ty, t);
    c->m->under = 0;
    c->m->infn = v;             /* the evaluator looks at the variable itself when the closure is not known */
    if (l->tail) l->tail->next = c; else l->cap = c;
    l->tail = c;
    return c;
}
/* (*this).member in the operator() of l */
static Node *member(CxLambda *l, CxCap *c, Token *t)
{
    Node *th = cx_mk(N_cxthis, ptr_to(cx_setcv(l->c->type, l->mut ? 0 : 1)), CAT_PR, t);
    return cx_member(cx_lref(th, CAT_LV), c->m, l->c, t);
}
/* what 'this' is in the body of l */
static Type *this_type(CxLambda *l)
{
    if (!l->thist) return 0;
    CxCap *c = find(l, 0);
    if (c && c->star) return ptr_to(l->mut ? c->m->type : cx_addcv(c->m->type, 1));
    return l->thist;
}
Type *cx_lambda_this(void) { CxLambda *l = current(); return l ? this_type(l) : 0; }
int cx_can_capture_this(void) { return cx_lambda_this() != 0; }

static Node *use(CxLambda *l, CxSym *v, Token *t);
/* v (0 = this) as the function around l sees it */
static Node *around(CxLambda *l, CxSym *v, Token *t)
{
    if (!v) {
        if (l->out) return use(l->out, 0, t);
        return cx_mk(N_cxthis, l->thist, CAT_PR, t);
    }
    CxSym *in = v->kind == CS_BIND ? v->under->infn : v->infn;
    if (l->outfn == in) {
        if (v->kind == CS_BIND) return cx_copy(v->init);
        if (cx_is_auto(v->type)) { cx_err(t, "'%s' is used before its type is deduced", v->name); return 0; }
        Node *n = cx_mk(N_ident, cx_noref(v->type), CAT_LV, t);
        n->cs = v;
        n->name = v->name;
        return n;
    }
    return l->out ? use(l->out, v, t) : 0;
}
static CxCap *capture(CxLambda *l, CxSym *v, int ref, Token *t)
{
    Node *n = around(l, v, t), *i;
    if (perr || !n) return 0;
    if (!v) return add(l, 0, cx_n_this, l->thist, n, t);
    Type *ty = n->type;
    if (ref || ty->kind == T_func) { ty = cx_ref(ty, 0); i = cx_init(ty, IN_COPY, n, t); }
    else {
        if (!cx_need_complete(ty, t)) return 0;
        i = ty->kind == T_array ? cx_array_copy(n, ty, t) : cx_init(ty, IN_DIRECT, n, t);
    }
    if (perr) return 0;
    return add(l, v, v->name, ty, i, t);
}
/* v (0 = this) in the body of l: its member; 0 without an error: it is not captured */
static Node *use(CxLambda *l, CxSym *v, Token *t)
{
    CxCap *c = find(l, v);
    if (!c) {
        if (!v && !l->thist) return 0;
        if (!l->dflt || l->closed) {
            if (!v) cx_err(t, "'this' is not captured by the lambda");
            return 0;
        }
        c = capture(l, v, l->dflt == '&', t);
        if (!c) return 0;
    }
    Node *m = member(l, c, t);
    if (perr || v) return m;
    return c->star ? cx_addr_of(m) : cx_rvalue(m);
}
/* the variable v of a function around, or this (v = 0), where the body of a lambda is parsed */
Node *cx_capture(CxSym *v, Token *t)
{
    CxLambda *l = current();
    return l ? use(l, v, t) : 0;
}

/* an automatic variable (or binding) of a function around that a lambda standing here could capture */
static CxSym *local_named(const char *name)
{
    CxLook lk;
    if (!cx_lookup(name, &lk, 0) || !lk.sym) return 0;
    CxSym *s = cx_strip_using(lk.sym);
    if (s->kind == CS_VAR && (s->fl & SF_LOCAL) && s->infn) return s;
    if (s->kind == CS_BIND && s->under && (s->under->fl & SF_LOCAL) && s->under->infn) return s;
    return 0;
}

/* x = e, &x = e: P behind the name */
CxSym *cx_lambda_init(CxLambda *l, const char *name, int ref, Token *nt)
{
    CxSym *v = cx_new_sym(CS_VAR, name, ref ? cx_ref(ty_auto, 0) : ty_auto, nt);
    v->fl = SF_LOCAL | SF_DEFINED;
    v->infn = l->c->sym;                    /* no function: always found among the captures */
    v->scope = l->names;
    Node *i = cx_var_init(v);
    if (perr) return 0;
    add(l, v, name, v->type, i, nt);
    return v;
}
/* one capture at P */
static void one(CxLambda *l, CxScope *names)
{
    Token *t = cur();
    int ref = 0;
    if (peek() == TOK_THIS || (peek() == TOK_STAR && peek_at(1) == TOK_THIS)) {
        int star = peek() == TOK_STAR;
        P += 1 + star;
        if (!l->thist) { cx_err(t, "'this' is captured outside a non-static member function"); return; }
        if (find(l, 0)) { cx_err(t, "'this' is captured twice"); return; }
        Node *n = around(l, 0, t);
        if (perr || !n) return;
        if (star) {
            Type *ty = l->thist->ptr_to;
            Node *i = cx_init(ty, IN_DIRECT, cx_lref(n, CAT_LV), t);
            if (perr) return;
            add(l, 0, cx_n_this, ty, i, t)->star = 1;
        } else add(l, 0, cx_n_this, l->thist, n, t);
    } else {
        if (accept(TOK_AMP)) ref = 1;
        if (accept(TOK_ELLIPSIS)) { cx_nyi(t, "a pack as an init-capture"); return; }
        if (peek() != TOK_IDENT) { cx_err(cur(), "expected a capture, got '%k'", cur()); return; }
        const char *name = cur()->text;
        Token *nt = cur();
        P++;
        if (peek() == TOK_ASSIGN || peek() == TOK_LPAR || peek() == TOK_LBRACE) {
            CxSym *v = cx_lambda_init(l, name, ref, nt);
            if (v) cx_add(names, v, nt);
        } else {
            CxSym *v = local_named(name);
            if (!v) { cx_err(nt, "'%s' cannot be captured: it is no automatic variable of a function around", name); return; }
            if (find(l, v)) { cx_err(nt, "'%s' is captured twice", name); return; }
            if (!capture(l, v, ref, nt) && !perr) cx_err(nt, "'%s' is not captured by the lambda around", name);
        }
    }
}
CxScope *cx_lambda_names(CxLambda *l) { return l->names; }
void cx_lambda_one(CxLambda *l) { one(l, l->names); }

/* [ ... ]: P behind the '[' */
static void captures(CxLambda *l, CxScope *names)
{
    if (peek() == TOK_ASSIGN) { l->dflt = '='; P++; }
    else if (peek() == TOK_AMP && (peek_at(1) == TOK_COMMA || peek_at(1) == TOK_RBRACK)) { l->dflt = '&'; P++; }
    if (l->dflt && peek() != TOK_RBRACK) expect(TOK_COMMA, ",");
    while (!perr && peek() != TOK_RBRACK) {
        if (!cx_capture_pack(l)) one(l, names);
        if (perr) return;
        if (peek() != TOK_RBRACK) expect(TOK_COMMA, ",");
    }
    P++;
}
/* a generic lambda's body is not parsed here: every name in it that is a variable around
 * is captured, and 'this' for 'this' and the members of the class around */
static void scan_captures(CxLambda *l, int from, int to)
{
    CxClass *k = l->thist ? cx_class_of(l->thist->ptr_to) : 0;
    if (!l->dflt) return;
    for (int i = from; i < to && !perr; i++) {
        TokenKind b = T[i - 1].kind;
        if (T[i].kind == TOK_THIS) { if (l->thist && !find(l, 0)) capture(l, 0, 0, &T[i]); continue; }
        if (T[i].kind != TOK_IDENT || b == TOK_DOT || b == TOK_ARROW || b == TOK_COLCOL) continue;
        CxLook lk;
        CxSym *v = local_named(T[i].text);
        if (v) { if (!find(l, v) && !cx_is_auto(v->type)) capture(l, v, l->dflt == '&', &T[i]); continue; }
        for (int e = 0; (v = cx_pack_var(T[i].text, e)) != 0; e++) if ((v->fl & SF_LOCAL) && v->infn && !find(l, v) && !cx_is_auto(v->type)) capture(l, v, l->dflt == '&', &T[i]);
        if (k && !find(l, 0) && cx_lookup(T[i].text, &lk, 0) && lk.cls && cx_derives(k, lk.cls)) {
            CxSym *s = lk.sym ? cx_strip_using(lk.sym) : 0;
            if (lk.set.n || (s && s->kind == CS_FIELD) || (s && s->kind == CS_TMPL && s->type)) capture(l, 0, 0, &T[i]);
        }
    }
}

/* ------------------------------------------------------------------ */
/* the conversion to a pointer to a function: a static member that calls operator()
 * on a closure of its own, and the conversion function that gives its address */
static Node *stmt(int k, Node *a, Token *t) { Node *n = cx_mk(k, 0, 0, t); n->a = a; return n; }
static Node *block(Node *s, Token *t) { Node *b = cx_mk(N_block, 0, 0, t); b->decls = s; return b; }
static CxSym *closure_fn(CxClass *c, const char *name, Type *ft, int what, Token *t)
{
    CxSym *f = cx_new_func(name, ft, c->scope, t, what);
    f->fl = SF_INLINE | SF_DEFINED | SF_USERPROV | SF_CONSTEXPR;
    if (c->complete) return f;          /* a generic lambda's: only cx_lambda_conv() finds it */
    cx_add(c->scope, f, t);
    cx_add_member(c, f);
    return f;
}
/* c is about to be converted to the type to: a generic lambda gets the function for it */
void cx_lambda_conv(CxClass *c, Type *to)
{
    CxLambda *l = c->lam;
    CxBind *b = cx_find_here(c->scope, cx_opname(TOK_LPAR));
    if (!l || !l->gen || perr || !b || !b->sym || b->sym->kind != CS_TMPL || !cx_is_ptr(to) || to->ptr_to->kind != T_func) return;
    Type *ft = to->ptr_to;
    for (int i = 0; i < c->convs.n; i++) if (cx_same_fn(c->convs.v[i]->type->fret->ptr_to, ft)) return;
    CxSym *f = cx_tmpl_target(b->sym, 0, cx_func_type(ft->fret, ft->fparams, ft->fvariadic, l->mut ? 0 : FQ_CONST));
    if (!f || perr) return;
    if (cx_is_auto(f->type->fret)) cx_need_body(f);
    if (perr || cx_is_auto(f->type->fret)) return;
    cx_lambda_pointer(c, f, cx_tok_of(b->sym));
}
void cx_lambda_pointer(CxClass *c, CxSym *op, Token *t)
{
    Type *ft = op->type, *pt = cx_func_type(ft->fret, ft->fparams, 0, ft->fq & FQ_NOEXCEPT);
    if (ft->fvariadic || perr) return;
    CxSym *inv = closure_fn(c, cx_intern("_FUN"), pt, FN_PLAIN, t);
    CxSym *cv = closure_fn(c, cx_n_conv, cx_func_type(ptr_to(pt), 0, 0, FQ_CONST | FQ_NOEXCEPT), FN_CONV, t);
    inv->fl |= SF_STATIC;
    CxParam *tail = 0;
    for (CxParam *p = op->fn->params; p; p = p->next) {
        CxParam *q = (CxParam *)zalloc(sizeof(CxParam));
        q->type = p->type; q->tok = p->tok;
        if (tail) tail->next = q; else inv->fn->params = q;
        tail = q;
        inv->fn->nparams++;
    }
    inv->fn->nreq = inv->fn->nparams;
    cv->fn->body = inv->fn->body = BODY_SYNTH;
    cv->tinfo = inv;
    inv->tinfo = op;
    if (c->complete) cx_set_add(&c->convs, cv);
}
/* the bodies of the two (cx_synth_body): cx_f and the parameters are there */
void cx_lambda_synth(CxSym *f, Token *t)
{
    CxClass *c = f->fn->cls;
    CxSym *g = (CxSym *)f->tinfo;
    Node *r = stmt(N_return, 0, t);
    if (!g) { cx_err(t, "internal error: a closure without its function"); return; }
    if (f->fn->what == FN_CONV) {
        r->a = cx_cast(cx_fn_ref(g, t), f->type->fret);
        if (r->a->type->kind != T_ptr) r->a = cx_rvalue(cx_fn_ref(g, t));
    } else {
        Node *args = 0, *tail = 0;
        for (CxParam *p = f->fn->params; p; p = p->next) {
            Node *v = cx_copy(cx_var_ref(p->var, t));
            if (!cx_is_ref(p->type) || p->type->cx == CX_RREF) v = cx_xvalue(v);
            if (tail) tail->next = v; else args = v;
            tail = v;
        }
        Node *o = cx_mk(N_cxtemp, c->type, CAT_XV, t);
        o->a = cx_mk(N_cxagg, c->type, CAT_PR, t);
        Node *n = cx_call_fn(g, o, args, 0, 0, t);
        if (perr) return;
        if (f->type->fret->kind == T_void) { f->fn->tree = block(stmt(N_exprstmt, n, t), t); return; }
        r->a = cx_init(f->type->fret, IN_COPY, n, t);
        if (!r->a && !perr) r->a = cx_mk(N_cxzero, cx_setcv(f->type->fret, 0), CAT_PR, t);
    }
    f->fn->tree = block(r, t);
}

/* ------------------------------------------------------------------ */
/* the parameters hold a placeholder: a generic lambda */
static int generic_params(void)
{
    int close = cx_match[P];
    for (int i = P + 1; i < close; i++) {
        if ((T[i].kind == TOK_LBRACE || T[i].kind == TOK_LBRACK) && cx_match[i] > i) { i = cx_match[i]; continue; }
        if (T[i].kind == TOK_AUTO) return 1;
    }
    return 0;
}

/* what stands between the captures (or the template parameters) and the body: P at the '(' or
 * behind it; the parameters go into d; the type of operator() comes back, P is at the '{'.
 * An instance of a generic lambda is read with it, too, its scope with the arguments in cx_scope */
Type *cx_lambda_head(CxDecl *d, int *mut, int *consteval)
{
    Node *chain = 0;
    int variadic = 0, noex = 0;
    CxScope *sv = cx_scope;
    Type *ret = ty_auto;
    d->params = 0; d->packs = 0; d->nparams = 0; d->is_func = 1; d->tokreq = 0;            /* its name is the caller's */
    *consteval = 0;
    *mut = 0;
    if (accept(TOK_LPAR)) {
        cx_parse_params(d, &chain, &variadic);
        if (perr) return ty_int;
    }
    for (;;) {
        if (accept(TOK_MUTABLE)) { *mut = 1; continue; }
        if (accept(TOK_CONSTEXPR)) continue;
        if (accept(TOK_CONSTEVAL)) { *consteval = 1; continue; }
        if (peek() == TOK_ATTRIBUTE || (peek() == TOK_LBRACK && peek_at(1) == TOK_LBRACK)) { CxSpec at; cx_clear_spec(&at); cx_attrs(&at); if (perr) return ty_int; continue; }
        if (peek() == TOK_NOEXCEPT) {
            P++;
            noex = 1;
            if (accept(TOK_LPAR)) {
                cx_scope = cx_param_scope(d);
                noex = cx_const_int(cur(), 0) != 0;
                cx_scope = sv;
                expect(TOK_RPAR, ")");
                if (perr) return ty_int;
            }
            continue;
        }
        break;
    }
    if (accept(TOK_ARROW)) {
        cx_scope = cx_param_scope(d);
        ret = cx_type_id();
        cx_scope = sv;
        if (perr) return ty_int;
    }
    if (peek() == TOK_REQUIRES) { P++; d->tokreq = P; P = cx_skip_requires(P); d->reqend = P; }
    if (peek() != TOK_LBRACE) { cx_err(cur(), "expected '{' for the body of the lambda, got '%k'", cur()); return ty_int; }
    return cx_func_type(ret, chain, variadic, (*mut ? 0 : FQ_CONST) | (noex ? FQ_NOEXCEPT : 0));
}

/* a lambda expression: P stands at the '[' */
Node *cx_lambda(void)
{
    Token *t = cur(), *it;
    CxScope *up = cx_scope;
    Type *stt = cx_this_type;
    CxDecl d;
    CxLambda *l = (CxLambda *)zalloc(sizeof(CxLambda));
    Node *n = cx_mk(N_cxagg, ty_int, CAT_PR, t), *tail = 0;
    int gen = 0, sg = cx_nogt;
    if (cc_cxx < 11) { cx_err(t, "lambda expressions need C++11"); return n; }
    cx_nogt = 0;
    P++;
    CxScope *names = cx_new_scope(SC_BLOCK, up, 0);
    CxClass *c = cx_new_class(0, 0, names, t);
    if (c->sym->infn) c->sym->infn->fn->nunnamed--;
    c->lam = l;
    c->defining = 1;
    cx_indef++;
    c->is_local = 1;
    c->lk = 0;
    n->type = c->type;
    l->c = c;
    l->outfn = cx_f ? cx_f->fn : 0;
    l->out = current();
    if (l->out) l->thist = this_type(l->out);
    else if (cx_f && cx_f->thisv) l->thist = cx_setcv(cx_f->thisv->type, 0);
    else if (!cx_f && cx_this_type) l->thist = ptr_to(cx_this_type);
    l->names = names;
    captures(l, names);
    if (perr) return n;
    cx_scope = names;
    int targs = 0, from = P;
    if (peek() == TOK_LT) { targs = P; gen = 1; if (!cx_skip_angles()) { cx_err(cur(), "expected '>'"); return n; } if (peek() == TOK_REQUIRES) { while (peek() != TOK_LPAR && peek() != TOK_LBRACE && peek() != TOK_EOF) P++; } }
    if (peek() == TOK_LPAR && generic_params()) gen = 1;
    if (gen) {
        /* the template's builder takes it from here: P behind the captures */
        int q = P;
        l->mut = 0;
        while (T[q].kind != TOK_LBRACE && T[q].kind != TOK_EOF) {
            if (cx_match[q] > q) { q = cx_match[q] + 1; continue; }
            if (T[q].kind == TOK_MUTABLE) l->mut = 1;
            q++;
        }
        if (T[q].kind != TOK_LBRACE) { cx_err(t, "expected '{' for the body of the lambda"); return n; }
        scan_captures(l, q + 1, cx_match[q]);
        P = from;
        cx_scope = c->scope;
        if (!perr) cx_lambda_generic(c, targs, q, l->cap == 0 && !l->dflt);
        if (perr) return n;
        P = cx_match[q] + 1;
    } else {
        int consteval;
        Type *ft = cx_lambda_head(&d, &l->mut, &consteval);
        if (perr) return n;
        CxSym *f = closure_fn(c, cx_opname(TOK_LPAR), ft, FN_PLAIN, t);
        f->fn->op = TOK_LPAR;
        f->fn->noexspec = (ft->fq & FQ_NOEXCEPT) != 0;
        f->fn->autoret = cx_is_auto(ft->fret);
        if (consteval) f->fl |= SF_CONSTEVAL;
        cx_take_params(f->fn, &d, f->type, t);
        if (perr) return n;
        for (CxParam *p = f->fn->params; p; p = p->next) if (p->deftok && !p->def && !p->defloc) { cx_parse_default(f, p); if (perr) return n; }
        c->sym->disc = cx_lambda_number(c->sym, f->type);
        f->fn->scope = c->scope;
        f->fn->tokbody = P;
        f->fn->limit = cx_limit;
        f->fn->body = BODY_TOKENS;
        CxPos sv;
        cx_scope = up;
        cx_save(&sv);
        cx_this_type = 0;
        cx_parse_body(f);
        int e = P;
        if (perr) return n;
        cx_restore(&sv);
        P = e;
        cx_note_fn(f);
        if (!l->cap && !l->dflt) cx_lambda_pointer(c, f, t);
    }
    if (perr) return n;
    cx_scope = up;
    cx_this_type = stt;
    cx_nogt = sg;
    l->closed = 1;
    l->gen = gen && !l->cap && !l->dflt;
    /* no default constructor and no assignment, but C++20 has them when nothing can be captured */
    c->nocreate = l->cap || l->dflt || cc_cxx < 20;
    cx_lambda_end(c);
    if (perr) return n;
    it = t;
    for (CxCap *k = l->cap; k; k = k->next) {
        if (!k->init) continue;
        Node *i = cx_mk(N_cxitem, k->m->type, CAT_PR, it);
        i->val64 = k->m->field->offset;
        i->b = k->init;
        if (tail) tail->next = i; else n->params = i;
        tail = i;
    }
    return n;
}
