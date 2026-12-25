/* cxx_tmpl_con.c -- concepts, requires clauses and requires expressions: are they satisfied, and which of two
 * constrained declarations is more constrained. */
#include "cxx_tmpl.h"

/* constraints (C++20).  They are looked at in the tokens: a || b, a && b and ( a ) are taken apart, each part is
 * tried on its own (what cannot be made is false), and C<...> is what the concept C says */
CxSym *concept_at(int p, int *end)
{
    CxLook lk;
    CxScope *s = 0;
    int first = 1;
    if (T[p].kind == TOK_COLCOL) { s = cx_global; p++; first = 0; }
    for (;;) {
        if (T[p].kind != TOK_IDENT) return 0;
        if (!(first ? cx_lookup(T[p].text, &lk, 0) : cx_lookup_in(s, T[p].text, &lk, 0))) return 0;
        CxSym *y = cx_strip_using(lk.sym);
        if (!y) return 0;
        if (T[p + 1].kind == TOK_COLCOL && y->kind == CS_NS) { s = y->ns; first = 0; p += 2; continue; }
        if (y->kind != CS_TMPL || TM(y)->kind != TK_CONCEPT) return 0;
        *end = p + 1;
        return y;
    }
}
/* C or C<...> with auto or decltype(auto) behind it at p: where that is, 0 = something else */
int cx_concept_auto(int p)
{
    int e;
    if (cc_cxx < 20 || (T[p].kind != TOK_IDENT && T[p].kind != TOK_COLCOL)) return 0;
    TokenKind k = T[p + 1].kind;
    if (k != TOK_AUTO && k != TOK_LT && k != TOK_COLCOL && k != TOK_DECLTYPE && T[p].kind != TOK_COLCOL) return 0;
    if (!concept_at(p, &e)) return 0;
    if (T[e].kind == TOK_LT) e = angles_end(e);
    if (!e) return 0;
    if (T[e].kind == TOK_AUTO) return e;
    return T[e].kind == TOK_DECLTYPE && T[e + 1].kind == TOK_LPAR && T[e + 2].kind == TOK_AUTO ? e : 0;
}
/* the operator op between p and end that stands in no brackets, 0 = none */
static int con_op(int p, int end, TokenKind op)
{
    while (p < end) {
        TokenKind k = T[p].kind;
        if (k == op) return p;
        if (k == TOK_QUESTION) return 0;
        if (cx_match[p] > p) { p = cx_match[p] + 1; continue; }
        if (k == TOK_OPERATOR) { int e = op_end(p); if (e) { p = e; continue; } }
        if ((cast_tok(k) || (k == TOK_IDENT && T[p + 1].kind == TOK_LT && tmpl_at(p))) && T[p + 1].kind == TOK_LT) { int e = angles_end(p + 1); if (e) { p = e; continue; } }
        p++;
    }
    return 0;
}
static int con_paren(int p, int end)            /* ( a ), no fold */
{
    if (T[p].kind != TOK_LPAR || cx_match[p] + 1 != end) return 0;
    for (int q = p + 1; q < end - 1; q++) {
        if (T[q].kind == TOK_ELLIPSIS) return 0;
        if (cx_match[q] > q) q = cx_match[q];
    }
    return 1;
}
/* C<...> from p to end: the concept and its arguments; -1 = they do not fit */
static int con_id(int p, int end, CxSym **c, TArgs **a)
{
    int e;
    if ((T[p].kind != TOK_IDENT && T[p].kind != TOK_COLCOL) || !(*c = concept_at(p, &e)) || T[e].kind != TOK_LT || angles_end(e) != end) return 0;
    TArgs raw;
    CxPos sv;
    raw.n = 0; raw.cap = 0; raw.v = 0;
    cx_save(&sv);
    cx_trap++;
    P = e;
    *a = parse_args(&raw) ? all_args(TM(*c)->ps, &raw, TM(*c)->home, TM(*c)->limit, 0, &T[p]) : 0;
    e = perr;
    cx_restore(&sv);
    return e || !*a ? -1 : 1;
}
static int con_sat(int p, int end)
{
    CxSym *c;
    TArgs *a;
    int q;
    if (perr) return 0;
    if ((q = con_op(p, end, TOK_LOR)) != 0) return con_sat(p, q) || con_sat(q + 1, end);
    if ((q = con_op(p, end, TOK_LAND)) != 0) return con_sat(p, q) && con_sat(q + 1, end);
    if (con_paren(p, end)) return con_sat(p + 1, end - 1);
    q = con_id(p, end, &c, &a);
    if (q) return q > 0 && concept_true(TM(c), a);
    CxPos sv;
    long long v = 0;
    cx_save(&sv);
    cx_trap++;
    P = p;
    cx_uneval = 0; cx_nogt = 0; cx_constctx = 1;
    Node *n = cx_cond_part();
    if (!perr) n = cx_to_bool(n, &T[p]);
    if (perr || !cx_eval_int(n, &v)) v = 0;
    if (perr) v = 0;
    cx_restore(&sv);
    return v != 0;
}
int req_ok(int tok, CxScope *sc, CxScope *home, int limit)
{
    Env e;
    int trap = cx_trap, r;
    env_save(&e);
    enter(sc, home, tok, limit);
    cx_trap = trap + 1;
    r = con_sat(tok, skip_req(tok));
    env_back(&e, 1);
    return r && !perr;
}
int concept_true(Tmpl *t, TArgs *a)
{
    TInst *in = inst_get(t, a);
    if (in->state == 3) return 0;               /* it asks for itself */
    if (!in->state) {
        Env e;
        int r = 0;
        in->state = 3;
        env_save(&e);
        enter(bind_scope(t->ps, a, t->home), t->home, t->decl, t->limit);
        cx_trap = 1;
        if (++depth > MAXDEPTH) { cx_trap = 0; cx_err(cur(), "templates are instantiated more than %d deep", MAXDEPTH); }
        else r = con_sat(t->decl, to_semi(t->decl));
        depth--;
        env_back(&e, 1);
        in->state = r ? 1 : 2;
    }
    return in->state == 1;
}
/* C T, C<X> T: C<T, X>; the constraint stands at token ct, here */
static TArgs *type_con(int ct, TArg *a, CxSym **c)
{
    int end;
    TArgs raw, *b = 0;
    CxPos sv;
    raw.n = 0; raw.cap = 0; raw.v = 0;
    *c = concept_at(ct, &end);
    if (!*c) return 0;
    cx_save(&sv);
    cx_trap++;
    *arg_new(&raw) = *a;
    P = end;
    if (peek() != TOK_LT || parse_args(&raw)) b = all_args(TM(*c)->ps, &raw, TM(*c)->home, TM(*c)->limit, 0, &T[ct]);
    if (perr) b = 0;
    cx_restore(&sv);
    return b;
}
int concept_ok(TParm *p, TArg *a, CxScope *sc)
{
    Env e;
    int trap = cx_trap;
    CxSym *c;
    env_save(&e);
    enter(sc, sc->up, p->ctok, 0);
    cx_trap = trap + 1;
    TArgs *b = type_con(p->ctok, a, &c);
    env_back(&e, 1);
    return b && !perr && concept_true(TM(c), b);
}
/* a type where a constraint stands: C auto x = ..., { e } -> C */
typedef struct { int tok; CxScope *sc; } ConAuto;
Type *cx_con_auto(Type *t, int con)
{
    ConAuto *c = (ConAuto *)zalloc(sizeof(ConAuto));
    Type *n = (Type *)heap_alloc(sizeof(Type));
    *n = *t;
    c->tok = con; c->sc = cx_scope;
    n->fparams = (Node *)(void *)c;
    return n;
}
int cx_auto_fits(Type *pat, Type *u)
{
    ConAuto *c = (ConAuto *)(void *)pat->fparams;
    CxScope *sv = cx_scope;
    if (!c || cx_pat || pat->cs) return 1;
    cx_scope = c->sc;
    int r = cx_type_fits(c->tok, u);
    cx_scope = sv;
    return r;
}
int cx_type_fits(int ct, Type *ty)
{
    TArg a;
    CxSym *c;
    for (uint32_t k = 0; k < sizeof a; k++) ((char *)&a)[k] = 0;
    a.kind = TP_TYPE; a.type = ty; a.idx = -1;
    TArgs *b = type_con(ct, &a, &c);
    return b && !perr && concept_true(TM(c), b);
}
/* the constraint behind a function that is no template itself */
int cx_fn_fits(CxSym *f)
{
    CxFunc *fn = f->fn;
    if (!fn->tokreq) return 1;
    if (!fn->reqst) fn->reqst = req_ok(fn->tokreq, fn->reqscope, f->scope, 0) ? 1 : 2;
    return fn->reqst == 1;
}
static CNorm *cn_new(TokenKind op, CNorm *a, CNorm *b)
{
    if (op == TOK_LAND && (!a || !b)) return a ? a : b;
    CNorm *n = (CNorm *)zalloc(sizeof(CNorm));
    n->op = op; n->a = a; n->b = b;
    return n;
}

static CNorm *cn_at(int p, int end, TArgs *map, int lvl);

static CNorm *cn_concept(CxSym *c, TArgs *a, int lvl)
{
    Tmpl *t = TM(c);
    Env e;
    env_save(&e);
    enter(bind_scope(t->ps, a, t->home), t->home, t->decl, t->limit);
    cx_trap = 1;
    CNorm *n = cn_at(t->decl, to_semi(t->decl), a, lvl + 1);
    env_back(&e, 1);
    return n;
}
static CNorm *cn_at(int p, int end, TArgs *map, int lvl)
{
    int q;
    CxSym *c;
    TArgs *a;
    if ((q = con_op(p, end, TOK_LOR)) != 0) return cn_new(TOK_LOR, cn_at(p, q, map, lvl), cn_at(q + 1, end, map, lvl));
    if ((q = con_op(p, end, TOK_LAND)) != 0) return cn_new(TOK_LAND, cn_at(p, q, map, lvl), cn_at(q + 1, end, map, lvl));
    if (con_paren(p, end)) return cn_at(p + 1, end - 1, map, lvl);
    if (lvl < 100 && con_id(p, end, &c, &a) > 0) return cn_concept(c, a, lvl);
    CNorm *n = cn_new(TOK_EOF, 0, 0);
    n->tok = p; n->map = map;
    return n;
}
/* of a template's head with the arguments a */
CNorm *cn_head(TParms *ps, TArgs *a, CxScope *home, int limit)
{
    Env e;
    CNorm *n = 0;
    env_save(&e);
    enter(bind_scope(ps, a, home), home, 0, limit);
    cx_trap = 1;
    for (int i = 0; i < ps->n; i++) {
        if (!ps->v[i].ctok) continue;
        TArgs *el = a->v[i].pack ? a->v[i].el : 0;
        for (int k = 0; k < (el ? el->n : a->v[i].pack ? 0 : 1); k++) {
            CxSym *c;
            TArgs *b = type_con(ps->v[i].ctok, el ? &el->v[k] : &a->v[i], &c);
            if (b) n = cn_new(TOK_LAND, n, cn_concept(c, b, 0));
        }
    }
    if (ps->req) n = cn_new(TOK_LAND, n, cn_at(ps->req, skip_req(ps->req), a, 0));
    env_back(&e, 1);
    return n;
}
static CNorm *cn_func(CxSym *f)
{
    CNorm *n = 0;
    if (f->tmpl && TM(f->tmpl)->kind == TK_FUNC && TA(f)) n = cn_head(TM(f->tmpl)->ps, TA(f), TM(f->tmpl)->home, TM(f->tmpl)->limit);
    if (f->fn->tokreq) {
        Env e;
        env_save(&e);
        enter(f->fn->reqscope, f->scope, 0, 0);
        cx_trap = 1;
        n = cn_new(TOK_LAND, n, cn_at(f->fn->tokreq, skip_req(f->fn->tokreq), f->tmpl ? TA(f) : 0, 0));
        env_back(&e, 1);
    }
    return n;
}
/* the facts f[0..n) (all true) make q true */
static int cn_implies(CNorm **f, int n, CNorm *q, int *work)
{
    if (!q) return 1;
    if (++*work > 20000) return 0;
    for (int i = 0; i < n; i++) {
        if (f[i]->op == TOK_LAND || f[i]->op == TOK_LOR) {
            CNorm **g = (CNorm **)heap_alloc((uint32_t)(n + 1) * (uint32_t)sizeof(CNorm *));
            for (int k = 0; k < n; k++) g[k] = f[k];
            g[i] = f[i]->a;
            if (f[i]->op == TOK_LAND) { g[n] = f[i]->b; return cn_implies(g, n + 1, q, work); }
            if (!cn_implies(g, n, q, work)) return 0;
            for (int k = 0; k < n; k++) g[k] = f[k];
            g[i] = f[i]->b;
            return cn_implies(g, n, q, work);
        }
    }
    if (q->op == TOK_LAND) return cn_implies(f, n, q->a, work) && cn_implies(f, n, q->b, work);
    if (q->op == TOK_LOR) return cn_implies(f, n, q->a, work) || cn_implies(f, n, q->b, work);
    for (int i = 0; i < n; i++) if (f[i]->tok == q->tok && args_same(f[i]->map, q->map)) return 1;
    return 0;
}
int cn_order(CNorm *a, CNorm *b)         /* < 0: a is more constrained */
{
    int w = 0;
    if (!a || !b) return a ? -1 : b ? 1 : 0;
    int x = cn_implies(&a, 1, b, &w), y = cn_implies(&b, 1, a, &w);
    return x == y ? 0 : x ? -1 : 1;
}
uint32_t cx_req_hash(CxSym *f)
{
    Tmpl *t = TM(f->tmpl);
    uint32_t h = 5381;
    if (!t || t->kind != TK_FUNC) return 0;
    for (int i = 0; i < t->ps->n; i++) {
        TParm *p = &t->ps->v[i];
        if (p->ctok) h = cx_toks_hash(h + (uint32_t)i, p->ctok, p->cend);
        else if (p->bare) h = cx_toks_hash(h + (uint32_t)i, p->vtok, p->vend);
    }
    if (t->ps->req) h = cx_toks_hash(h, t->ps->req, t->ps->reqend);
    if (t->tokreq) h = cx_toks_hash(h, t->tokreq, t->reqend);
    return h == 5381 ? 0 : h;
}
int cx_con_order(CxSym *a, CxSym *b)
{
    if (cc_cxx < 20 || a->kind != CS_FUNC || b->kind != CS_FUNC) return 0;
    return cn_order(cn_func(a), cn_func(b));
}

/* ------------------------------------------------------------------ */
/* template heads */
int skip_req(int p)
{
    for (;;) {
        while (T[p].kind == TOK_BANG) p++;
        if (T[p].kind == TOK_LPAR) p = cx_match[p] + 1;
        else if (T[p].kind == TOK_REQUIRES) {
            p++;
            if (T[p].kind == TOK_LPAR) p = cx_match[p] + 1;
            if (T[p].kind == TOK_LBRACE) p = cx_match[p] + 1;
        } else if (T[p].kind == TOK_TRUE || T[p].kind == TOK_FALSE) p++;
        else {
            if (T[p].kind == TOK_COLCOL) p++;
            while (T[p].kind == TOK_IDENT) {
                p++;
                if (T[p].kind == TOK_LT) { int e = angles_end(p); if (e) p = e; }
                if (T[p].kind != TOK_COLCOL) break;
                p++;
                if (T[p].kind == TOK_TEMPLATE) p++;
            }
        }
        if (T[p].kind != TOK_LAND && T[p].kind != TOK_LOR) return p;
        p++;
    }
}
int cx_skip_requires(int p) { return skip_req(p); }
int cx_req_same(int a, int b, int be) { return a && b && skip_req(a) - a == be - b && toks_same(a, a + be - b, 0, 0, b, be, 0, 0); }
/* one requirement up to its ';' at end */
static int one_req(int end)
{
    if (accept(TOK_REQUIRES)) return con_sat(P, end) && !perr;
    if (peek() == TOK_TYPENAME) {
        CxPos sv;
        cx_save(&sv);
        Type *ty = cx_type_id();
        if (!perr && P == end) return ty != 0;
        cx_restore(&sv);                        /* typename T::x(...) */
        cx_trap = sv.trap;
    }
    if (peek() != TOK_LBRACE) {
        Node *n = cx_expr();
        return !perr && P == end && n->type && NK(n) != N_cxover;
    }
    int close = cx_match[P];
    P++;
    Node *n = cx_expr();
    if (perr || P != close || !n->type || NK(n) == N_cxover) return 0;
    P = close + 1;
    if (accept(TOK_NOEXCEPT) && !cx_noexcept_of(n)) return 0;
    if (perr) return 0;
    if (accept(TOK_ARROW)) return cx_type_fits(P, n->cat == CAT_PR ? n->type : cx_ref(n->type, n->cat != CAT_LV)) && !perr;
    return P == end;
}
Node *cx_requires_expr(void)
{
    Token *t = cur();
    int body = P + 1, r = 1, close;
    CxPos sv;
    if (T[body].kind == TOK_LPAR) body = cx_match[body] + 1;
    if (T[body].kind != TOK_LBRACE || !cx_match[body]) { cx_err(t, "expected '{' for the requirements"); return cx_int(0, ty_bool, t); }
    close = cx_match[body];
    if (cx_pat) { P = close + 1; return cx_int(1, ty_bool, t); }
    cx_save(&sv);
    cx_trap++;
    cx_uneval++;
    cx_nogt = 0;
    P++;
    if (accept(TOK_LPAR)) {
        CxDecl d;
        Node *chain;
        int va;
        cx_parse_params(&d, &chain, &va);
        if (perr) r = 0; else cx_scope = cx_param_scope(&d);
    }
    for (int p = body + 1; r && p < close; ) {
        int e = to_semi(p);
        P = p;
        if (T[p].kind != TOK_SEMI && !one_req(e)) r = 0;
        if (perr) r = 0;
        p = e + 1;
    }
    cx_restore(&sv);
    P = close + 1;
    return cx_int(r, ty_bool, t);
}
