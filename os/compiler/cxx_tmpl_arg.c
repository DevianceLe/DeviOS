/* cxx_tmpl_arg.c -- template arguments: read where they are written, put in the place of parameters,
 * X<...> as a type, an argument's text in messages and in mangled names. */
#include "cxx_tmpl.h"

/* ------------------------------------------------------------------ */
/* patterns: the parameters as types */
void pat_bind(TParms *ps, int i, CxScope *s)
{
    TParm *p = &ps->v[i];
    CxSym *y = p->psym, *b;
    if (!y) {
        if (p->kind == TP_TMPL) {
            Tmpl *t = (Tmpl *)zalloc(sizeof(Tmpl));
            y = cx_new_sym(CS_TMPL, p->name ? p->name : "?", 0, p->tok);
            t->sym = y; t->kind = TK_PARM; t->idx = i; t->of = ps;
            y->tinfo = t;
        } else {
            y = cx_new_sym(CS_TPARAM, p->name ? p->name : "?", 0, p->tok);
            if (p->kind == TP_VAL) y->init = cx_int(0, ty_int, 0);
            else { Type *ty = mktype(T_int, 4, 4, 1); ty->cx = CX_TPARM; ty->cs = y; y->type = ty; }
        }
        y->val = i;
        y->targs = ps;
        p->psym = y;
    }
    b = y;
    if (p->kind == TP_TYPE) b = cx_new_sym(CS_TYPEDEF, y->name, y->type, p->tok);
    if (p->name) cx_bind(s, p->name)->sym = b;
}
CxScope *pat_scope(TParms *ps, CxScope *up)
{
    if (ps->pscope && ps->pscope->up == up) return ps->pscope;
    CxScope *s = cx_new_scope(SC_TMPL, up, 0);
    for (int i = 0; i < ps->n; i++) pat_bind(ps, i, s);
    ps->pscope = s;
    return s;
}
/* a name at p that stands for a parameter or depends on one */
static int dep_name(int p)
{
    CxLook lk;
    TokenKind b = p > 0 ? T[p - 1].kind : TOK_EOF;
    if (b == TOK_DOT || b == TOK_ARROW || b == TOK_COLCOL) return 0;
    if (!cx_lookup(T[p].text, &lk, 0)) return 0;
    CxSym *s = cx_strip_using(lk.sym);
    if (s->kind == CS_TPARAM) return 1;
    if (s->kind == CS_TYPEDEF || s->kind == CS_VAR) return cx_dep_type(s->type);
    if (s->kind == CS_TMPL) return TM(s) && TM(s)->kind == TK_PARM;
    return 0;
}
int dep_tokens(int from, int to)
{
    for (int p = from; p < to; p++) if (T[p].kind == TOK_IDENT && dep_name(p)) return 1;
    return 0;
}
int cx_dep_tokens(int from, int to) { return dep_tokens(from, to); }
static CxSym *value_parm(int p)
{
    CxLook lk;
    if (T[p].kind != TOK_IDENT || !cx_lookup(T[p].text, &lk, 0)) return 0;
    CxSym *s = cx_strip_using(lk.sym);
    return s->kind == CS_TPARAM && s->init && s->val >= 0 ? s : 0;
}
/* T::x::y in a pattern, P at the first '::' (or behind the first name) */
int cx_pat_name(CxName *n, int start)
{
    n->tok = &T[start];
    while (peek() == TOK_COLCOL && peek_at(1) != TOK_STAR) {
        P++;
        accept(TOK_TEMPLATE);
        if (peek() == TOK_TILDE) P++;
        if (peek() != TOK_IDENT) { cx_err(cur(), "expected a name, got '%k'", cur()); return 0; }
        n->name = cur()->text;
        P++;
        if (peek() == TOK_LT && tmpl_at(P - 1)) { int e = angles_end(P); if (e) P = e; }
    }
    n->kind = NM_ID;
    if (!n->name) n->name = "?";
    n->tmpl = 1;
    n->scope = 0; n->cls = 0;
    n->type = cx_pat_opaque(start, P);
    return 1;
}
/* [ ... ] in a declarator of a pattern, P behind the '[' */
int cx_pat_bound(Type **el, long long *n)
{
    int end = cx_match[P - 1];
    if (!cx_pat || !dep_tokens(P, end)) return 0;
    CxSym *s = end == P + 1 ? value_parm(P) : 0;
    if (!s) { s = cx_new_sym(CS_TPARAM, "?", 0, &T[P]); s->val = -1; s->init = cx_int(0, ty_int, 0); }
    P = end;
    *n = 0;
    *el = (Type *)(void *)s;
    return 1;
}

static int has_pack(Type *t);

static int args_pack(TArgs *a)
{
    for (int i = 0; i < a->n; i++) {
        TArg *x = &a->v[i];
        if (x->exp) continue;
        if (x->pack) { if (args_pack(x->el)) return 1; continue; }
        if (x->kind == TP_TYPE && has_pack(x->type)) return 1;
        if (x->dep == 1 && ((TParms *)x->sym->targs)->v[x->sym->val].pack) return 1;
        if (x->kind == TP_TMPL && x->sym && TM(x->sym)->kind == TK_PARM && TM(x->sym)->of->v[TM(x->sym)->idx].pack) return 1;
    }
    return 0;
}
static int has_pack(Type *t)
{
    for (;;) {
        if (!t || t->cx == CX_TEXP) return 0;
        if (t->cx == CX_TPARM) {
            if (t->cs->val >= 0) return ((TParms *)t->cs->targs)->v[t->cs->val].pack;
            Opaque *o = (Opaque *)t->cs->tinfo;
            for (int p = o->from; p < o->to; p++) {
                CxLook lk;
                if (T[p].kind != TOK_IDENT || !cx_lookup(T[p].text, &lk, 0)) continue;
                CxSym *s = cx_strip_using(lk.sym);
                if (s->kind == CS_TYPEDEF && s->type && s->type->cx == CX_TPARM) s = s->type->cs;
                if (s->kind == CS_TPARAM && s->val >= 0 && s->targs && ((TParms *)s->targs)->v[s->val].pack) return 1;
            }
            return 0;
        }
        if (t->mcls && has_pack(t->mcls)) return 1;
        if (t->cx == CX_MEMPTR || t->cx == CX_MEMFN || t->kind == T_ptr) { t = t->ptr_to; continue; }
        if (t->kind == T_array) { if (t->cs && t->cs->val >= 0 && ((TParms *)t->cs->targs)->v[t->cs->val].pack) return 1; t = t->elem; continue; }
        if (t->kind == T_func) { for (Node *p = t->fparams; p; p = p->next) if (has_pack(p->type)) return 1; t = t->fret; continue; }
        CxClass *c = dep_class(t);
        return c && args_pack(TI(c)->a);
    }
}
Type *expansion(Type *t)
{
    Type *r = mktype(T_int, 4, 4, 1);
    r->cx = CX_TEXP;
    r->ptr_to = t;
    return r;
}
/* a parameter in a pattern: T ... name (said) or T ... */
int cx_pat_texp(Type **t, int said)
{
    if (!cx_pat || !(said || (peek() == TOK_ELLIPSIS && has_pack(*t)))) return 0;
    if (!said) P++;
    *t = expansion(*t);
    return 1;
}

/* ------------------------------------------------------------------ */
/* template arguments as they are written */
static CxSym *tmpl_name_at(int *end)
{
    CxName n;
    CxLook lk;
    int p = P;
    CxSym *r = 0;
    if (peek() != TOK_IDENT && peek() != TOK_COLCOL) return 0;
    if (peek() == TOK_IDENT && (peek_at(1) == TOK_COMMA || peek_at(1) == TOK_GT || peek_at(1) == TOK_ELLIPSIS)) {
        if (!cx_lookup(cur()->text, &lk, 0)) return 0;
        r = cx_tmpl_of(lk.sym);
        *end = P + 1;
    } else {
        /* A::B::name, no arguments in it at the end */
        int q = P;
        if (T[q].kind == TOK_COLCOL) q++;
        while (T[q].kind == TOK_IDENT) {
            q++;
            if (T[q].kind == TOK_LT && tmpl_at(q - 1)) { q = angles_end(q); if (!q) return 0; if (T[q].kind != TOK_COLCOL) return 0; }
            if (T[q].kind != TOK_COLCOL) break;
            q++;
            if (T[q].kind == TOK_TEMPLATE) q++;
        }
        if (T[q].kind != TOK_COMMA && T[q].kind != TOK_GT && T[q].kind != TOK_ELLIPSIS) return 0;
        if (!cx_parse_name(&n, PN_QUIET)) { P = p; return 0; }
        *end = P;
        P = p;
        if (n.tmpl || !n.scope || (n.kind != NM_ID && n.kind != NM_CTOR) || !cx_lookup_in(n.scope, n.name, &lk, 0)) return 0;
        r = cx_tmpl_of(lk.sym);
    }
    return r && r->kind == CS_TMPL && !r->type && TM(r)->kind != TK_CONCEPT ? r : 0;
}
static void parse_arg(TArg *a)
{
    int end, p = P;
    Token *t = cur();
    a->kind = 0; a->tok = P; a->idx = -1;
    CxSym *tn = tmpl_name_at(&end);
    if (tn) {
        /* a template; X inside X<T> can be the class, too */
        CxSym *c = 0;
        int e2;
        if (perr) return;
        a->sym = tn;
        a->kind = TP_TMPL;
        c = cx_class_at(&e2);
        if (c && cx_sym_type(c)) a->type = cx_sym_type(c);
        P = end;
        return;
    }
    if (perr) return;
    if (cx_is_type_id()) {
        CxPos sv;
        cx_save(&sv);
        int st = cx_trap;
        cx_trap++;
        Type *ty = cx_type_id();
        cx_trap = st;
        if (!perr && (peek() == TOK_COMMA || peek() == TOK_GT || peek() == TOK_ELLIPSIS)) { a->kind = TP_TYPE; a->type = ty; return; }
        int e = perr;
        cx_restore(&sv);
        if (perr) return;
        if (e) {
            int q = elem_end(P, 1);
            if (T[q].kind == TOK_COMMA || T[q].kind == TOK_GT || T[q].kind == TOK_ELLIPSIS) { cx_type_id(); if (perr) return; cx_restore(&sv); }
        }
    }
    if (perr) return;
    a->kind = TP_VAL;
    if (cx_pat) {
        int e = elem_end(P, 1);
        if (dep_tokens(P, e)) {
            CxSym *s = e == P + 1 ? value_parm(P) : 0;
            a->dep = s ? 1 : 2;
            a->sym = s;
            if (s) a->idx = (int)s->val;
            P = e;
            return;
        }
    }
    int sc = cx_constctx, sp = cx_pat;
    cx_constctx = 1;
    cx_pat = 0;
    a->n = cx_cond();
    cx_constctx = sc;
    cx_pat = sp;
    a->tok = p;
    (void)t;
}
/* < ... >, P at the '<' */
int parse_args(TArgs *a)
{
    int sg = cx_nogt;
    Token *t = cur();
    expect(TOK_LT, "<");
    cx_nogt = 1;
    while (!perr && peek() != TOK_GT) {
        CxExpand e;
        int x = cx_exp_begin(&e, 1), n = x ? e.n : 1;
        for (int i = 0; i < n && !perr; i++) {
            TArg v;
            for (uint32_t k = 0; k < sizeof v; k++) ((char *)&v)[k] = 0;
            if (x) cx_exp_at(&e, i);
            parse_arg(&v);
            if (perr) break;
            if (cx_pat && !x && accept(TOK_ELLIPSIS)) v.exp = 1;
            if (v.kind == TP_TYPE && v.type->cx == CX_TEXP) { v.type = v.type->ptr_to; v.exp = 1; }
            if (x && e.dep && (v.kind == TP_TMPL || v.dep)) v.exp = 1;
            *arg_new(a) = v;
        }
        if (x) cx_exp_end(&e);
        if (!accept(TOK_COMMA)) break;
    }
    cx_nogt = sg;
    if (perr) return 0;
    if (peek() != TOK_GT) { cx_err(cur(), "expected ',' or '>' in the template arguments, got '%k'", cur()); return 0; }
    (void)t;
    P++;
    return 1;
}

/* ------------------------------------------------------------------ */
/* arguments for parameters */
/* the type of the value parameter p; sc: the parameters before it */
Type *value_type(TParm *p, CxScope *sc)
{
    CxSpec s;
    CxDecl d;
    if (p->vtype) return p->vtype;
    Env e;
    env_save(&e);
    e.pat = cx_pat;
    int trap = cx_trap;
    enter(sc, sc->up, p->vtok, cx_limit);
    cx_trap = trap;
    cx_nogt = 1;
    Type *r = 0;
    CxSym *cs = 0;
    int e2;
    if (cc_cxx >= 20 && (peek() == TOK_IDENT || peek() == TOK_COLCOL) && !cx_type_at(&e2) && !perr && (cs = bare_at(&e2)) != 0) { cx_clear_spec(&s); s.type = cx_ctad_type(cs); P = e2; }
    if (!cs && (!cx_specs(&s, SPW_PARAM) || !s.type)) cx_err(p->tok, "expected the type of a template parameter");
    else {
        r = cx_declarator(s.type, &d, 2);
        if (!perr && r->kind == T_func) r = ptr_to(r);
        if (!perr && r->kind == T_array) r = ptr_to(r->elem);
    }
    env_back(&e, 0);
    return perr ? 0 : cx_setcv(r, 0);
}
static CxSym *points_to(Node *n)
{
    while (n && (n->kind == N_cast || n->kind == N_addr || NK(n) == N_cxbase || n->kind == N_deref)) n = n->a;
    return n && n->kind == N_ident ? n->cs : 0;
}
/* the value of a for a parameter of type ty */
/* a value of class type (C++20): one constant object for each value, all of them different */
typedef struct Pobj { Type *ty; const char *name; CxSym *v; struct Pobj *next; } Pobj;
static Pobj *pobjs[64];
static int class_arg(TArg *a, Type *ty, Token *t)
{
    ty = cx_setcv(ty, 0);
    if (!cx_need_complete(ty, t)) return 0;
    Node *in = cx_init(ty, IN_COPY, a->n, t);
    if (perr) return 0;
    CvObj *o = in ? cx_eval_obj(in, ty, 0, 1, t) : 0;
    if (!o) { const char *why = cx_eval_why(); cx_err(t, why ? "a template argument is not a constant expression: %s" : "a template argument is not a constant expression", why); return 0; }
    const char *nm = cx_mangle_value(o, ty);
    if (!nm) { cx_nyi(t, "template arguments of a class type with pointers, references, bit-fields or unions in it"); return 0; }
    nm = cx_intern(nm);
    Pobj *p = pobjs[cx_hash_str(nm) & 63];
    while (p && p->name != nm) p = p->next;
    if (!p) {
        p = (Pobj *)zalloc(sizeof(Pobj));
        p->ty = ty; p->name = nm; p->next = pobjs[cx_hash_str(nm) & 63];
        pobjs[cx_hash_str(nm) & 63] = p;
        CxSym *v = cx_new_sym(CS_VAR, cx_intern(cx_fmt("%s{...}", cx_tname(ty))), cx_addcv(ty, 1), t);
        v->scope = cx_global;
        v->fl = SF_INLINE | SF_CONSTEXPR | SF_DEFINED;
        v->asmname = cx_intern(cx_fmt("_ZTA%s", nm));
        v->seq = 1;
        Node *k = cx_mk(N_cxconst, ty, CAT_PR, t);
        k->sval = (const char *)(void *)o;
        v->init = k;
        cx_finish_var(v, t);
        if (perr) return 0;
        cx_note_var(v);
        p->v = v;
    }
    a->type = ty; a->sym = p->v; a->val = 0;
    a->n = cx_var_ref(p->v, t);
    return !perr;
}
int value_arg(TArg *a, Type *ty, Token *t)
{
    long long v = 0;
    if (a->dep) { a->type = ty; return 1; }
    if (!a->n) { if (ty && !cx_is_auto(ty)) a->type = ty; return 1; }          /* deduced */
    Node *n = a->n;
    if (ty->cx == CX_AUTO && ty->cs) { ty = cx_ctad(ty, IN_COPY, n, t); if (perr) return 0; }
    if (cx_is_auto(ty)) { ty = cx_auto_from(ty, n, t, 0); if (perr) return 0; ty = cx_setcv(ty, 0); }
    if (cx_dep_type(ty)) { a->dep = 2; a->n = 0; return 1; }
    if (cx_is_class(ty) && cc_cxx >= 20) return class_arg(a, ty, t);
    int narrow = NK(n) != N_cxover && NK(n) != N_cxlist && n->type && (cx_is_int(ty) || cx_is_enum(ty));
    Node *c = cx_convert(n, ty, 0, t);
    if (perr) return 0;
    a->type = ty;
    a->sym = 0;
    if (cx_is_int(ty) || cx_is_enum(ty)) {
        long long w = 0;
        if (!cx_eval_int(c, &v)) {
            const char *why = cx_eval_why();
            cx_err(t, why ? "a template argument is not a constant expression: %s" : "a template argument is not a constant expression", why);
            return 0;
        }
        if (narrow && !ty->is_bool && cx_is_int(n->type) && cx_eval_int(cx_rvalue(n), &w) && (w != v || (w < 0 && cx_unsigned(ty) != cx_unsigned(n->type)))) { cx_err(t, "the template argument does not fit the type '%t'", ty); return 0; }
        a->val = v;
        a->n = 0;
        return 1;
    }
    if (cx_is_nullptr(ty)) { a->val = 0; a->n = cx_int(0, ty_nullptr, t); return 1; }
    if (c->kind == N_intlit) { a->val = (long long)c->val64; a->n = c; return 1; }
    if (cx_is_flt(ty)) { cx_nyi(t, "template parameters of floating-point type"); return 0; }
    if (cx_is_class(ty)) { cx_nyi(t, "template parameters of class type"); return 0; }
    CxSym *s = points_to(c);
    if (!s) {
        /* a constexpr pointer */
        Node *f = cx_fold(c);
        s = points_to(f);
        if (!s) { if (f->kind == N_intlit) { a->val = (long long)f->val64; a->n = f; return 1; } cx_err(t, "a template argument is not a constant expression"); return 0; }
        c = f;
    }
    a->sym = s;
    a->n = cx_is_ref(ty) ? cx_lref(c, CAT_LV) : c;
    return 1;
}
static Token *arg_tok(TArg *a, Token *t) { return a->tok > 0 && a->tok < NT ? &T[a->tok] : t; }
/* the bare name of a class template as the type of a parameter */
CxSym *bare_at(int *end)
{
    int sp = cx_pat;
    cx_pat = 0;
    CxSym *s = cx_ctad_at(end);
    cx_pat = sp;
    return s;
}
/* the argument a for the parameter p */
static int one_arg(TParm *p, TArg *a, CxScope *sc, Token *t)
{
    t = arg_tok(a, t);
    switch (p->kind) {
    case TP_TYPE:
        if (a->kind == TP_TMPL && a->type) { a->kind = TP_TYPE; a->sym = 0; }
        if (a->kind != TP_TYPE) { cx_err(t, "expected a type as the template argument for '%s'", p->name ? p->name : "the parameter"); return 0; }
        if (p->ctok && !cx_pat && !concept_ok(p, a, sc)) { if (!perr) cx_err(t, "the constraint of the template parameter '%s' is not satisfied", p->name ? p->name : "?"); return 0; }
        return 1;
    case TP_TMPL:
        if (a->kind != TP_TMPL) { cx_err(t, "expected a class template as the template argument for '%s'", p->name ? p->name : "the parameter"); return 0; }
        a->type = 0;
        return 1;
    default:
        if (a->kind == TP_TYPE && cx_pat && cx_dep_type(a->type)) { a->kind = TP_VAL; a->type = 0; a->dep = 2; a->sym = 0; }
        if (a->kind != TP_VAL) { cx_err(t, "expected a value as the template argument for '%s'", p->name ? p->name : "the parameter"); return 0; }
        if (a->dep) return 1;
        Type *ty = value_type(p, sc);
        return ty && value_arg(a, ty, t);
    }
}
/* the default argument of parameter i; the ones before it are in a */
int default_arg(TParms *ps, int i, TArgs *a, CxScope *home, int limit, TArg *out, Token *t)
{
    TParm *p = &ps->v[i];
    TParms *dp = p->dps ? p->dps : ps;
    CxScope *sc = cx_new_scope(SC_TMPL, home, 0);
    bind_names(sc, dp, a, i);
    bind_self(sc, ps, a, i);
    Env e;
    int pat = cx_pat && args_dep(a), trap = cx_trap;
    env_save(&e);
    enter(sc, home, p->deftok, limit);
    cx_trap = trap;
    cx_pat = pat;
    cx_nogt = 1;
    parse_arg(out);
    if (!perr) {
        if (dp != ps) { cx_scope = sc = cx_new_scope(SC_TMPL, home, 0); bind_names(sc, ps, a, i); bind_self(sc, ps, a, i); }
        one_arg(p, out, sc, t);
    }
    env_back(&e, 0);
    return !perr;
}
/* a parameter whose argument is looked at in the scope of the ones before it: only then there is one */
int wants_scope(TParm *p) { return p->ctok || (p->kind == TP_VAL && !p->vtype); }
CxScope *scope_so_far(CxScope *sc, int *nb, TParms *ps, TArgs *a, int i, CxScope *home)
{
    if (!sc) sc = cx_new_scope(SC_TMPL, home, 0);
    for (; *nb < i; ++*nb) {
        TParm *p = &ps->v[*nb];
        if (!p->name) continue;
        cx_bind(sc, p->name)->sym = arg_sym(p->name, &a->v[*nb]);
        if (a->v[*nb].pack) sc->packs = 1;
    }
    return sc;
}
/* the arguments given as the user wrote them -> one for each parameter; 0 = an error, or (in a
 * pattern) they cannot be told apart.  part: those left out stay unknown */
TArgs *all_args(TParms *ps, TArgs *raw, CxScope *home, int limit, int part, Token *t)
{
    TArgs *a = args_new(ps->n);
    CxScope *sc = 0;
    int k = 0, nb = 0;
    for (int i = 0; i < ps->n; i++) {
        TParm *p = &ps->v[i];
        TArg *o = &a->v[i];
        if (wants_scope(p)) sc = scope_so_far(sc, &nb, ps, a, i, home);
        if (p->pack) {
            o->pack = 1; o->kind = p->kind;
            o->el = args_new(0);
            for (; k < raw->n; k++) {
                TArg v = raw->v[k];
                if (!one_arg(p, &v, sc, t)) return 0;
                v.fixed = (uint8_t)part;
                *arg_new(o->el) = v;
            }
            if (part) o->fixed = 1;
        } else if (k < raw->n) {
            if (raw->v[k].exp) return 0;
            *o = raw->v[k++];
            if (!one_arg(p, o, sc, t)) return 0;
            o->fixed = (uint8_t)part;
        } else if (part) break;
        else if (p->deftok) { if (!default_arg(ps, i, a, home, limit, o, t)) return 0; }
        else { cx_err(t, "too few template arguments: there is none for '%s'", p->name ? p->name : "a parameter"); return 0; }
    }
    if (k < raw->n) { cx_err(t, "too many template arguments: %d for %d parameters", raw->n, ps->n); return 0; }
    return a;
}

/* ------------------------------------------------------------------ */
/* X<...> as a type */
static CxClass *class_around(CxScope *s) { return s && s->kind == SC_CLASS && s->sym ? s->sym->cls : 0; }
static Type *alias_type(Tmpl *t, TArgs *a, int pat)
{
    Env e;
    int trap = cx_trap;
    env_save(&e);
    enter(bind_scope(t->ps, a, t->home), t->home, t->decl, t->limit);
    cx_trap = trap + (pat != 0);
    cx_pat = pat;
    Type *r = 0;
    if (++depth > MAXDEPTH) cx_err(cur(), "templates are instantiated more than %d deep", MAXDEPTH);
    else r = cx_type_id();
    depth--;
    if (perr) r = 0;
    env_back(&e, pat);
    return r;
}
Type *type_of(Tmpl *t, TArgs *a, Token *tk, int from)
{
    int dep = t->kind == TK_PARM || args_dep(a);
    if (t->kind == TK_ALIAS) {
        if (dep) {
            pat_alias = 1;
            Type *r = alias_type(t, a, 1);
            return !r || is_opaque(r) ? cx_pat_opaque(from, P) : r;
        }
        TInst *in = inst_get(t, a);
        if (!in->ty) in->ty = alias_type(t, a, 0);
        return in->ty ? in->ty : ty_int;
    }
    TInst *in = inst_get(t, a);
    if (in->ty) return in->ty;
    CxScope *sc = dep ? cx_new_scope(SC_TMPL, cx_global, 0) : bind_scope(t->ps, a, t->home);
    CxClass *c = cx_new_class(t->sym->name, t->un, sc, tk);
    CxSym *s = c->sym;
    s->scope = t->sym->scope ? t->sym->scope : cx_global;
    s->tmpl = t->sym;
    s->targs = a;
    s->access = t->sym->access;
    s->line = t->sym->line; s->file = t->sym->file;
    c->tinfo2 = in;
    CxClass *e = class_around(s->scope);
    if (e) { c->enclosing = e; c->is_local = e->is_local; s->infn = e->sym->infn; }
    in->s = s;
    in->dep = (uint8_t)dep;
    in->ty = c->type;
    return in->ty;
}
/* what the last few X<...> were: a declaration's tokens are looked at more than once */
typedef struct { int p, end, pat; CxScope *sc; CxSym *t; Type *ty; } IdCache;
static IdCache idc[1024];
Type *cx_template_id(CxSym *tmpl, Token *t)
{
    Tmpl *tp = TM(tmpl);
    int p0 = P;
    IdCache *c = &idc[((uint32_t)p0 * 7 + ptr_hash(cx_scope)) & 1023];
    if (c->p == p0 && c->sc == cx_scope && c->t == tmpl && c->pat == cx_pat && c->ty) { P = c->end; if (cx_pat) pat_alias |= tp->kind == TK_ALIAS; return c->ty; }
    TArgs raw;
    raw.n = 0; raw.cap = 0; raw.v = 0;
    if (tp->kind == TK_CONCEPT) { cx_err(t, "the concept '%s' is no type", tmpl->name); return ty_int; }
    if (!parse_args(&raw)) return ty_int;
    Type *r;
    if (tp->kind == TK_PARM) {
        /* TT<...> : its parameters are not looked at */
        TArgs *a = args_new(0);
        for (int i = 0; i < raw.n; i++) { if (raw.v[i].kind == TP_TMPL && raw.v[i].type) { raw.v[i].kind = TP_TYPE; raw.v[i].sym = 0; } *arg_new(a) = raw.v[i]; }
        r = type_of(tp, a, t, p0 - 1);
    } else {
        TArgs *a = all_args(tp->ps, &raw, tp->home, tp->limit, 0, t);
        if (!a) { if (perr) return ty_int; if (!cx_pat) { cx_err(t, "the arguments of '%s' do not fit", tmpl->name); return ty_int; } r = cx_pat_opaque(p0 - 1, P); }
        else r = type_of(tp, a, t, p0 - 1);
    }
    if (perr) return ty_int;
    IdCache n;
    n.p = p0; n.end = P; n.pat = cx_pat; n.sc = cx_scope; n.t = tmpl; n.ty = r;
    *c = n;
    return r;
}

/* ------------------------------------------------------------------ */
/* small questions */
void cx_assoc_targs(void *assoc, CxSym *s, void (*add)(void *, Type *))
{
    TArgs *a = TA(s);
    if (!a || !s->tmpl) return;
    for (int i = 0; i < a->n; i++) {
        if (a->v[i].pack) { for (int k = 0; k < a->v[i].el->n; k++) if (a->v[i].el->v[k].kind == TP_TYPE) add(assoc, a->v[i].el->v[k].type); }
        else if (a->v[i].kind == TP_TYPE) add(assoc, a->v[i].type);
    }
}
Type *cx_tmpl_arg_type(CxSym *s, int i)
{
    TArgs *a = s->tmpl ? TA(s) : 0;
    if (!a) return 0;
    for (int k = 0; k < a->n; k++) {
        if (a->v[k].pack) {
            if (i < a->v[k].el->n) return a->v[k].el->v[i].kind == TP_TYPE ? a->v[k].el->v[i].type : 0;
            i -= a->v[k].el->n;
        } else if (!i--) return a->v[k].kind == TP_TYPE ? a->v[k].type : 0;
    }
    return 0;
}
int cx_tmpl_takes_initlist(CxSym *tmpl)
{
    Tmpl *t = TM(tmpl);
    if (!t || t->kind != TK_FUNC || !pattern(t) || !t->pat->fparams || t->nreq > 1) return 0;
    Type *p = t->pat->fparams->type;
    if (p->cx == CX_TEXP) return 0;
    return std_class(cx_setcv(cx_noref(p), 0), cx_n_init_list) != 0;
}
Node *cx_tmpl_literal(CxSet *s, const char *raw, Node *str, Token *t)
{
    for (int i = 0; i < s->n && !perr; i++) {
        CxSym *g = cx_tmpl_of(cx_strip_using(s->v[i]));
        if (!g || g->kind != CS_TMPL || TM(g)->kind != TK_FUNC || TM(g)->ps->n != 1) continue;
        TParm *p = &TM(g)->ps->v[0];
        TArgs *a = args_new(0);
        if (p->kind != TP_VAL || (raw ? !p->pack : !str || p->pack)) continue;
        for (const char *c = raw ? raw : "s"; *c; c++) {
            TArg v;
            for (uint32_t k = 0; k < sizeof v; k++) ((char *)&v)[k] = 0;
            v.kind = TP_VAL;
            v.n = raw ? cx_int(*c, ty_char, t) : cx_copy(str);
            *arg_new(a) = v;
        }
        CxSym *f = cx_tmpl_candidate(g, a, 0, 0, 0);
        if (f) return cx_call_fn(f, 0, 0, 0, 0, t);
    }
    return 0;
}

static void arg_str(TArg *a, char *b, int *n, int cap);

static void put_str(const char *s, char *b, int *n, int cap) { while (*s && *n < cap - 1) b[(*n)++] = *s++; }
static void args_str(TArgs *a, char *b, int *n, int cap, int first)
{
    for (int i = 0; i < a->n; i++) {
        if (a->v[i].pack) { args_str(a->v[i].el, b, n, cap, first); if (a->v[i].el->n) first = 0; continue; }
        if (!first) put_str(", ", b, n, cap);
        first = 0;
        arg_str(&a->v[i], b, n, cap);
    }
}
static void arg_str(TArg *a, char *b, int *n, int cap)
{
    if (a->kind == TP_TYPE) put_str(cx_tname(a->type), b, n, cap);
    else if (a->kind == TP_TMPL) put_str(a->sym ? a->sym->name : "?", b, n, cap);
    else if (a->dep) put_str(a->sym ? a->sym->name : "...", b, n, cap);
    else if (a->sym) { put_str("&", b, n, cap); put_str(a->sym->name ? a->sym->name : "?", b, n, cap); }
    else if (a->type && a->type->is_bool) put_str(a->val ? "true" : "false", b, n, cap);
    else put_str(cx_fmt("%d", (int)a->val), b, n, cap);
}
const char *cx_targs_str(CxSym *s)
{
    int n = 0;
    char *b;
    if (!s->tmpl || !s->targs) return "";
    b = (char *)zalloc(600);
    b[n++] = '<';
    args_str(TA(s), b, &n, 590, 1);
    b[n++] = '>';
    return b;
}

static void mg_args(CxMangle *m, TArgs *a);

/* ------------------------------------------------------------------ */
/* mangling: _Z1fIiEvT_ */
static uint32_t toks_hash(int from, int to)
{
    uint32_t h = 2166136261u;
    for (int p = from; p < to; p++) {
        h = (h ^ (uint32_t)T[p].kind) * 16777619u;
        if (T[p].kind == TOK_IDENT) h = (h ^ cx_hash_str(T[p].text)) * 16777619u;
        if (T[p].kind == TOK_INTLIT) h = (h ^ (uint32_t)T[p].ival64) * 16777619u;
    }
    return h;
}
static void mg_opaque(CxMangle *m, int from, int to)
{
    static const char hx[] = "0123456789abcdef";
    uint32_t h = toks_hash(from, to), g = h * 2654435761u ^ (uint32_t)(to - from);
    cx_mg_s(m, "u17d");
    for (int i = 0; i < 8; i++) cx_mg_c(m, hx[(h >> (i * 4)) & 15]);
    for (int i = 0; i < 8; i++) cx_mg_c(m, hx[(g >> (i * 4)) & 15]);
}
static void mg_idx(CxMangle *m, int i)
{
    cx_mg_c(m, 'T');
    if (i > 0) cx_mg_num(m, i - 1);
    cx_mg_c(m, '_');
}
static void mg_arg(CxMangle *m, TArg *a)
{
    if (a->pack) { cx_mg_c(m, 'J'); mg_args(m, a->el); cx_mg_c(m, 'E'); return; }
    if (a->exp && a->kind == TP_VAL) {
        cx_mg_s(m, "Xsp");
        if (a->dep == 1) mg_idx(m, (int)a->sym->val); else mg_opaque(m, a->tok, elem_end(a->tok, 1));
        cx_mg_c(m, 'E');
        return;
    }
    if (a->exp) cx_mg_s(m, "Dp");
    if (a->kind == TP_TYPE) { cx_mg_type(m, a->type); return; }
    if (a->kind == TP_TMPL) {
        if (TM(a->sym)->kind == TK_PARM) { mg_idx(m, TM(a->sym)->idx); return; }
        cx_mg_tmpl_name(m, a->sym);
        return;
    }
    if (a->dep == 1) { cx_mg_c(m, 'X'); mg_idx(m, (int)a->sym->val); cx_mg_c(m, 'E'); return; }
    if (a->dep) { cx_mg_c(m, 'X'); mg_opaque(m, a->tok, elem_end(a->tok, 1)); cx_mg_c(m, 'E'); return; }
    if (a->sym && a->type && cx_is_class(a->type) && a->sym->asmname) { cx_mg_s(m, a->sym->asmname + 4); return; }
    if (a->sym) {
        const char *s = cx_mangle(a->sym, MV_NONE);
        cx_mg_s(m, a->type && cx_is_ref(a->type) ? "L" : "XadL");
        if (s[0] != '_' || s[1] != 'Z') cx_mg_s(m, "_Z");
        cx_mg_s(m, s);
        cx_mg_s(m, a->type && cx_is_ref(a->type) ? "E" : "EE");
        return;
    }
    cx_mg_c(m, 'L');
    cx_mg_type(m, a->type ? a->type : ty_ulong);
    if (a->type && cx_is_flt(a->type)) { for (int i = (int)cx_sizeof(a->type) * 2 - 1; i >= 0; i--) cx_mg_c(m, "0123456789abcdef"[((unsigned long long)a->val >> (4 * i)) & 15]); }
    else if (a->val < 0 && !(a->type && cx_unsigned(a->type))) { cx_mg_c(m, 'n'); cx_mg_num(m, -a->val); }
    else cx_mg_num(m, a->val);
    cx_mg_c(m, 'E');
}
static void mg_args(CxMangle *m, TArgs *a) { for (int i = 0; i < a->n; i++) mg_arg(m, &a->v[i]); }
void cx_mg_targs(CxMangle *m, CxSym *s)
{
    cx_mg_c(m, 'I');
    if (s->targs) mg_args(m, TA(s));
    cx_mg_c(m, 'E');
}
void cx_mg_tparm(CxMangle *m, Type *t)
{
    if (t->cx == CX_TEXP) {
        if (cx_mg_sub(m, 0, t)) return;
        cx_mg_s(m, "Dp");
        cx_mg_type(m, t->ptr_to);
        cx_mg_add(m, 0, t);
        return;
    }
    if (cx_mg_sub(m, 0, t)) return;
    if (t->cs->val >= 0) mg_idx(m, (int)t->cs->val);
    else { Opaque *o = (Opaque *)t->cs->tinfo; mg_opaque(m, o->from, o->to); }
    cx_mg_add(m, 0, t);
}
static int arg_std_char(TArgs *a, int i, const char *of)
{
    if (i >= a->n || a->v[i].kind != TP_TYPE || !a->v[i].type || cx_cv(a->v[i].type)) return 0;
    if (!of) return cx_same(a->v[i].type, ty_char);
    CxClass *c = cx_class_of(a->v[i].type);
    return c && !cx_is_ref(a->v[i].type) && c->sym->scope == cx_std && c->sym->tmpl && p_streq(c->sym->name, of) && TA(c->sym)->n == 1 && arg_std_char(TA(c->sym), 0, 0);
}
int cx_mg_std_full(CxMangle *m, CxSym *s)
{
    static const char *const nm[] = { "basic_string", "basic_istream", "basic_ostream", "basic_iostream" };
    static const char *const ab[] = { "Ss", "Si", "So", "Sd" };
    if (!s->tmpl || s->kind != CS_CLASS || s->scope != cx_std) return 0;
    for (int i = 0; i < 4; i++) {
        if (!p_streq(s->name, nm[i])) continue;
        TArgs *a = TA(s);
        if (a->n != 2 + (i == 0) || !arg_std_char(a, 0, 0) || !arg_std_char(a, 1, "char_traits") || (i == 0 && !arg_std_char(a, 2, "allocator"))) return 0;
        cx_mg_s(m, ab[i]);
        return 1;
    }
    return 0;
}
int cx_mg_std_abbrev(CxMangle *m, CxSym *s)
{
    if (!s->scope || s->scope != cx_std) return 0;
    if (p_streq(s->name, "allocator")) { cx_mg_s(m, "Sa"); return 1; }
    if (p_streq(s->name, "basic_string")) { cx_mg_s(m, "Sb"); return 1; }
    return 0;
}
/* the type a function made from a template is known by: that of the template */
Type *cx_tmpl_signature(CxSym *f)
{
    Tmpl *t = f->kind == CS_TMPL ? TM(f) : f->tmpl ? TM(f->tmpl) : 0;
    return t && t->kind == TK_FUNC && pattern(t) ? t->pat : 0;
}
