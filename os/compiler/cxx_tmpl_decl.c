/* cxx_tmpl_decl.c -- reading `template <...> ...': the head, what is declared, primary templates, partial
 * and full specializations, explicit instantiations; templates without a head (auto parameters, generic lambdas). */
#include "cxx_tmpl.h"

/* < parameters >, P at the '<'; the scope for what follows is in ->pscope */
TParms *parse_head(void)
{
    TParms *ps = (TParms *)zalloc(sizeof(TParms));
    CxScope *sv = cx_scope, *sc = cx_new_scope(SC_TMPL, cx_scope, 0);
    int sp = cx_pat, sg = cx_nogt;
    expect(TOK_LT, "<");
    cx_scope = sc;
    cx_pat = 1;
    cx_nogt = 1;
    while (!perr && peek() != TOK_GT) {
        ps->v = (TParm *)more(ps->v, ps->n, &ps->cap, (uint32_t)sizeof(TParm));
        int i = ps->n;
        TParm *p = &ps->v[i];
        int ce;
        p->tok = cur();
        TokenKind k = peek(), k1 = peek_at(1), k2 = peek_at(1 + (k1 == TOK_ELLIPSIS)), k3 = peek_at(2 + (k1 == TOK_ELLIPSIS));
        if (k == TOK_TEMPLATE) {
            P++;
            parse_head();
            if (perr) break;
            if (!accept(TOK_CLASS) && !accept(TOK_TYPENAME)) { cx_err(cur(), "expected 'class' or 'typename', got '%k'", cur()); break; }
            p = &ps->v[i];
            p->kind = TP_TMPL;
            if (accept(TOK_ELLIPSIS)) p->pack = 1;
            if (peek() == TOK_IDENT) { p->name = cur()->text; p->tok = cur(); P++; }
        } else if ((k == TOK_CLASS || k == TOK_TYPENAME) && (k2 == TOK_COMMA || k2 == TOK_GT || k2 == TOK_ASSIGN || (k2 == TOK_IDENT && (k3 == TOK_COMMA || k3 == TOK_GT || k3 == TOK_ASSIGN)))) {
            P++;
            p->kind = TP_TYPE;
            if (accept(TOK_ELLIPSIS)) p->pack = 1;
            if (peek() == TOK_IDENT) { p->name = cur()->text; p->tok = cur(); P++; }
        } else if (cc_cxx >= 20 && (k == TOK_IDENT || k == TOK_COLCOL) && concept_at(P, &ce) && !cx_concept_auto(P)) {
            p->kind = TP_TYPE;
            p->ctok = P;
            P = ce;
            if (peek() == TOK_LT) { int e = angles_end(P); if (e) P = e; }
            p->cend = P;
            if (accept(TOK_ELLIPSIS)) p->pack = 1;
            if (peek() == TOK_IDENT) { p->name = cur()->text; p->tok = cur(); P++; }
        } else {
            CxSpec s;
            CxDecl d;
            int at = P;
            CxSym *cs = 0;
            int e2;
            if (cc_cxx >= 20 && (k == TOK_IDENT || k == TOK_COLCOL) && !cx_type_at(&e2) && !perr && (cs = bare_at(&e2)) != 0) { cx_clear_spec(&s); s.type = cx_ctad_type(cs); P = e2; }
            else if (!cx_specs(&s, SPW_PARAM) || !s.type) { if (!perr) cx_err(cur(), "expected a template parameter, got '%k'", cur()); break; }
            Type *ty = cx_declarator(s.type, &d, 2);
            if (perr) break;
            p = &ps->v[i];
            p->kind = TP_VAL;
            p->bare = cs != 0;
            p->vtok = at;
            p->vend = P;
            if (d.nm.kind == NM_ID) { p->name = d.nm.name; p->tok = d.nm.tok; p->vend = (int)(d.nm.tok - T); }
            if (d.pack) p->pack = 1;
            else if (accept(TOK_ELLIPSIS)) p->pack = 1;
            if (ty->cx == CX_TEXP) { p->pack = 1; ty = ty->ptr_to; }
            if (ty->kind == T_func) ty = ptr_to(ty);
            if (ty->kind == T_array) ty = ptr_to(ty->elem);
            if (!dep_tokens(at, P) && !cx_dep_type(ty) && !cx_is_auto(ty)) p->vtype = cx_setcv(ty, 0);
        }
        if (accept(TOK_ASSIGN)) {
            p->deftok = P;
            p->dps = ps;
            P = elem_end(P, 1);
        }
        if (p->pack) ps->packs = 1;
        ps->n++;
        pat_bind(ps, i, sc);
        if (!accept(TOK_COMMA)) break;
    }
    cx_nogt = sg;
    if (!perr) expect(TOK_GT, ">");
    if (!perr && peek() == TOK_REQUIRES) { P++; ps->req = P; P = skip_req(P); ps->reqend = P; }
    cx_scope = sv;
    cx_pat = sp;
    ps->pscope = sc;
    return ps;
}

/* ------------------------------------------------------------------ */
/* what a declaration declares, without reading it */
int find_name(int p, Dn *d)
{
    d->start = 0; d->last = 0; d->after = 0; d->args = 0; d->func = 0; d->conv = 0; d->dtor = 0; d->op = 0;
    for (;;) {
        TokenKind k = T[p].kind;
        if (k == TOK_EOF || k == TOK_SEMI || k == TOK_LBRACE || k == TOK_RBRACE) return 0;
        if (k == TOK_IDENT || k == TOK_COLCOL || k == TOK_OPERATOR || k == TOK_TILDE) {
            int b = p, id = 0, args = 0;
            if (k == TOK_COLCOL) p++;
            for (;;) {
                if (T[p].kind == TOK_TEMPLATE) p++;
                if (T[p].kind == TOK_OPERATOR) {
                    int e = op_end(p);
                    d->start = b; d->last = p; d->func = 1; d->op = 1;
                    if (!e) {
                        d->conv = 1;
                        e = p + 1;
                        while (T[e].kind != TOK_LPAR && T[e].kind != TOK_EOF) {
                            if (T[e].kind == TOK_IDENT && T[e + 1].kind == TOK_LT && angles_end(e + 1)) { e = angles_end(e + 1); continue; }
                            if (T[e].kind == TOK_DECLTYPE && cx_match[e + 1]) { e = cx_match[e + 1] + 1; continue; }
                            e++;
                        }
                    }
                    if (T[e].kind == TOK_LT && !d->conv) { d->args = e; e = angles_end(e); if (!e) return 0; }
                    d->after = e;
                    return T[e].kind == TOK_LPAR;
                }
                if (T[p].kind == TOK_TILDE) { d->start = b; d->last = p; d->func = 1; d->dtor = 1; d->after = p + 2; return T[p + 2].kind == TOK_LPAR; }
                if (T[p].kind != TOK_IDENT) break;
                id = p++;
                args = 0;
                if (T[p].kind == TOK_LT && tmpl_at(id)) { int e = angles_end(p); if (!e) return 0; args = p; p = e; }
                else if (T[p].kind == TOK_LT) { int e = angles_end(p); if (e && T[e].kind != TOK_EOF) { args = p; p = e; } }
                if (T[p].kind != TOK_COLCOL) break;
                p++;
                if (T[p].kind == TOK_STAR) { id = 0; break; }
            }
            if (!id) continue;
            k = T[p].kind;
            if (k == TOK_LPAR) {
                TokenKind k1 = T[p + 1].kind;
                if (T[p - 1].kind != TOK_COLCOL && (k1 == TOK_STAR || k1 == TOK_AMP || k1 == TOK_LAND) && !(cx_scope->kind == SC_CLASS && T[id].text == cx_scope->sym->name)) { p++; continue; }
                if (id > 0 && (T[id - 1].kind == TOK_ATTRIBUTE)) { p = cx_match[p] + 1; continue; }
                d->start = b; d->last = id; d->after = p; d->args = args; d->func = 1;
                return 1;
            }
            if (k == TOK_ASSIGN || k == TOK_SEMI || k == TOK_LBRACE || (k == TOK_LBRACK && T[p + 1].kind != TOK_LBRACK) || k == TOK_RPAR) {
                d->start = b; d->last = id; d->after = p; d->args = args;
                if (k == TOK_RPAR) { p++; d->func = T[p].kind == TOK_LPAR && T[d->start - 1].kind == TOK_LPAR; d->after = p; }
                return 1;
            }
            continue;
        }
        if (k == TOK_LPAR || k == TOK_LBRACK) {
            TokenKind b = T[p - 1].kind;
            if (k == TOK_LBRACK || b == TOK_DECLTYPE || b == TOK_ALIGNAS || b == TOK_EXPLICIT || b == TOK_ATTRIBUTE || b == TOK_TYPEOF || b == TOK_NOEXCEPT) { if (!cx_match[p]) return 0; p = cx_match[p] + 1; continue; }
        }
        p++;
    }
}
/* the end of a declaration: at its body or initializer or the ';'.  p: at the parameters' '(' of a function */
static int decl_tail(int p)
{
    for (;;) {
        TokenKind k = T[p].kind;
        switch (k) {
        case TOK_EOF: case TOK_SEMI: case TOK_LBRACE: case TOK_COLON: case TOK_TRY: case TOK_ASSIGN: case TOK_RBRACE: return p;
        case TOK_LPAR: case TOK_LBRACK: if (!cx_match[p]) return p; p = cx_match[p] + 1; break;
        case TOK_REQUIRES: p = skip_req(p + 1); break;
        default:
            if (k == TOK_IDENT && T[p + 1].kind == TOK_LT) { int e = angles_end(p + 1); if (e) { p = e; break; } }
            p++;
        }
    }
}
int to_semi(int p)
{
    while (T[p].kind != TOK_SEMI && T[p].kind != TOK_EOF && T[p].kind != TOK_RBRACE) {
        if ((T[p].kind == TOK_LPAR || T[p].kind == TOK_LBRACK || T[p].kind == TOK_LBRACE) && cx_match[p]) p = cx_match[p];
        p++;
    }
    return p;
}

static int pat_same_args(TArgs *a, TParms *p1, TArgs *b, TParms *p2);

/* the patterns a (of p1) and b (of p2) are the same but for the names of the parameters */
static int pat_same(Type *a, TParms *p1, Type *b, TParms *p2)
{
    if (!a || !b) return a == b;
    if (a->cx != b->cx || a->kind != b->kind) return 0;
    if (a->cx == CX_TPARM) {
        if (cx_cv(a) != cx_cv(b)) return 0;
        if (a->cs->val < 0 || b->cs->val < 0) {
            if (a->cs->val >= 0 || b->cs->val >= 0) return 0;
            Opaque *x = (Opaque *)a->cs->tinfo, *y = (Opaque *)b->cs->tinfo;
            return toks_same(x->from, x->to, p1, 0, y->from, y->to, p2, 0);
        }
        if (a->cs->targs == p1 && b->cs->targs == p2) return a->cs->val == b->cs->val;
        return a->cs == b->cs;
    }
    if (a->cx == CX_TEXP) return pat_same(a->ptr_to, p1, b->ptr_to, p2);
    if (!cx_dep_type(a) || !cx_dep_type(b)) return cx_same(a, b);
    if (a->kind == T_array) {
        if (a->arr_len != b->arr_len || !a->cs != !b->cs) return 0;
        if (a->cs && a->cs->val != b->cs->val) return 0;
        return pat_same(a->elem, p1, b->elem, p2);
    }
    if (a->mcls) return pat_same(a->mcls, p1, b->mcls, p2) && pat_same(a->ptr_to, p1, b->ptr_to, p2);
    if (a->kind != T_func && cx_cv(a) != cx_cv(b)) return 0;
    if (a->kind == T_ptr) return pat_same(a->ptr_to, p1, b->ptr_to, p2);
    if (a->kind == T_func) {
        if (a->fq != b->fq || !a->fvariadic != !b->fvariadic || !pat_same(a->fret, p1, b->fret, p2)) return 0;
        Node *x = a->fparams, *y = b->fparams;
        for (; x && y; x = x->next, y = y->next) if (!pat_same(x->type, p1, y->type, p2)) return 0;
        return !x && !y;
    }
    CxClass *c = dep_class(a), *d = dep_class(b);
    if (!c || !d) return 0;
    Tmpl *t = TI(c)->t, *u = TI(d)->t;
    if (t != u && !(t->kind == TK_PARM && u->kind == TK_PARM && t->of == p1 && u->of == p2 && t->idx == u->idx)) return 0;
    return pat_same_args(TI(c)->a, p1, TI(d)->a, p2);
}
static int pat_same_args(TArgs *a, TParms *p1, TArgs *b, TParms *p2)
{
    if (a->n != b->n) return 0;
    for (int i = 0; i < a->n; i++) {
        TArg *x = &a->v[i], *y = &b->v[i];
        if (x->pack != y->pack || x->exp != y->exp || (!x->pack && x->kind != y->kind)) return 0;
        if (x->pack) { if (!pat_same_args(x->el, p1, y->el, p2)) return 0; }
        else if (x->kind == TP_TYPE) { if (!pat_same(x->type, p1, y->type, p2)) return 0; }
        else if (x->kind == TP_VAL) {
            if (x->dep != y->dep) return 0;
            if (x->dep == 1) { if (x->sym->val != y->sym->val) return 0; }
            else if (x->dep == 2) { if (!toks_same(x->tok, elem_end(x->tok, 1), p1, 0, y->tok, elem_end(y->tok, 1), p2, 0)) return 0; }
            else if (!arg_same(x, y)) return 0;
        } else if (x->sym != y->sym && !(x->sym && y->sym && TM(x->sym)->kind == TK_PARM && TM(y->sym)->kind == TK_PARM && TM(x->sym)->idx == TM(y->sym)->idx)) return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* declarations */
static Tmpl *new_tmpl(int kind, const char *name, TParms *ps, Token *tk, int access)
{
    Tmpl *t = (Tmpl *)zalloc(sizeof(Tmpl));
    CxSym *s = cx_new_sym(CS_TMPL, name, 0, tk);
    s->access = (uint8_t)access;
    s->tinfo = t;
    s->scope = cx_scope;
    if (kind != TK_CLASS && kind != TK_ALIAS) s->type = kind == TK_FUNC ? cx_func_type(ty_void, 0, 0, 0) : ty_bool;
    t->sym = s; t->kind = kind; t->ps = ps; t->home = cx_scope;
    t->limit = cx_limit ? cx_limit : cx_seq;
    return t;
}
static CxSym *here_tmpl(CxScope *in, const char *name)
{
    CxBind *b = cx_find_here(in, name);
    CxSym *s = b ? b->sym : 0;
    if (s && (s->fl & SF_INJECTED)) return 0;
    s = s ? cx_strip_using(s) : 0;
    return s && s->kind == CS_TMPL ? s : 0;
}
void merge_defaults(TParms *to, TParms *from)
{
    for (int i = 0; i < to->n && i < from->n; i++)
        if (!to->v[i].deftok && from->v[i].deftok) { to->v[i].deftok = from->v[i].deftok; to->v[i].dps = from->v[i].dps; }
}

static int args_opaque(TArgs *a);

static int type_opaque(Type *t)
{
    for (;;) {
        if (!t) return 0;
        if (t->cx == CX_TPARM) return t->cs->val < 0;
        if (t->mcls && type_opaque(t->mcls)) return 1;
        if (t->cx == CX_TEXP || t->cx == CX_MEMPTR || t->cx == CX_MEMFN || t->kind == T_ptr) { t = t->ptr_to; continue; }
        if (t->kind == T_array) { if (t->cs && t->cs->val < 0) return 1; t = t->elem; continue; }
        if (t->kind == T_func) { for (Node *p = t->fparams; p; p = p->next) if (type_opaque(p->type)) return 1; t = t->fret; continue; }
        CxClass *c = dep_class(t);
        return c && args_opaque(TI(c)->a);
    }
}
static int args_opaque(TArgs *a)
{
    for (int i = 0; i < a->n; i++) {
        TArg *x = &a->v[i];
        if (x->pack ? args_opaque(x->el) : x->dep == 2 || (x->kind == TP_TYPE && type_opaque(x->type))) return 1;
    }
    return 0;
}
/* the arguments at '<' (token p) as a pattern of ps */
static TArgs *pat_args(Tmpl *t, TParms *ps, int p, int *recheck, int *end)
{
    Env e;
    TArgs raw, *a = 0;
    raw.n = 0; raw.cap = 0; raw.v = 0;
    CxScope *here = cx_scope;
    CxClass *cls = cx_cls;
    int lim = cx_limit;
    env_save(&e);
    enter(pat_scope(ps, here), here, p, lim);
    cx_cls = cls;
    cx_pat = 1;
    pat_alias = 0;
    if (parse_args(&raw)) {
        *end = P;
        a = all_args(t->ps, &raw, t->home, t->limit, 0, &T[p]);
        if (!a && !perr) cx_err(&T[p], "the arguments of this partial specialization of '%s' are not supported", t->sym->name);
        if (a) *recheck = pat_alias || args_opaque(a);
    }
    env_back(&e, 0);
    return perr ? 0 : a;
}
static Spec *find_spec(Tmpl *t, TParms *ps, TArgs *a)
{
    for (Spec *s = t->specs; s; s = s->next) if (s->ps->n == ps->n && heads_same(s->ps, 0, ps, 0) && pat_same_args(s->args, s->ps, a, ps)) return s;
    return 0;
}
static Spec *add_spec(Tmpl *t, TParms *ps, int p, int *end)
{
    int re = 0;
    TArgs *a = pat_args(t, ps, p, &re, end);
    if (!a) return 0;
    Spec *s = find_spec(t, ps, a), **q = &t->specs;
    if (s && (s->body || s->decl) && !re) { if (T[*end].kind != TOK_SEMI && s->body) { cx_err(&T[p], "redefinition of a partial specialization of '%s'", t->sym->name); return 0; } }
    else if (s && re) s = 0;
    if (!s) {
        s = (Spec *)zalloc(sizeof(Spec));
        while (*q) q = &(*q)->next;
        *q = s;
    }
    s->ps = ps; s->args = a; s->argtok = p; s->recheck = re; s->home = cx_scope;
    s->limit = cx_limit ? cx_limit : cx_seq;
    return s;
}

/* struct NAME, behind the head(s); 0 = this is no declaration of a class */
static int class_decl(TParms *ps, TParms *ps2, int in_class, int access, int friendly)
{
    int start = P, un = peek() == TOK_UNION, dflt = peek() == TOK_CLASS ? AC_PRIVATE : AC_PUBLIC;
    CxSpec at;
    CxLook lk;
    P++;
    cx_clear_spec(&at);
    cx_attrs(&at);
    if (perr) return 1;
    int p = P, id = 0, args = 0, q;
    CxScope *in = cx_scope;
    Tmpl *outer = 0;
    int oargs = 0, npath = 0;
    const char *path[8];
    if (T[p].kind == TOK_COLCOL) { in = cx_global; p++; }
    for (q = p; T[q].kind == TOK_IDENT; ) {
        id = q++;
        args = 0;
        if (T[q].kind == TOK_LT) { args = q; q = angles_end(q); if (!q) { P = start; return 0; } }
        if (T[q].kind != TOK_COLCOL) break;
        /* a scope */
        if (outer) { if (npath < 8) path[npath++] = T[id].text; }
        else {
            CxSym *s = id == P ? (cx_lookup(T[id].text, &lk, 0) ? cx_tmpl_of(lk.sym) : 0) : cx_lookup_in(in, T[id].text, &lk, 0) ? cx_tmpl_of(lk.sym) : 0;
            if (s && s->kind == CS_TMPL && args) { outer = TM(s); oargs = args; }
            else { in = s ? cx_name_scope(s) : 0; if (!in) { cx_err(&T[id], "'%s' is not a class or namespace", T[id].text); return 1; } }
        }
        q++;
    }
    if (!id || T[id].kind != TOK_IDENT) { P = start; return 0; }
    TokenKind k = T[q].kind;
    int fin = k == TOK_IDENT && T[q].text == cx_n_final && (T[q + 1].kind == TOK_LBRACE || T[q + 1].kind == TOK_COLON);
    if (k != TOK_SEMI && k != TOK_LBRACE && k != TOK_COLON && !fin) { P = start; return 0; }
    int body = k == TOK_SEMI ? 0 : q;
    if (body) {
        p = q;
        while (T[p].kind != TOK_LBRACE && T[p].kind != TOK_EOF) {
            if (T[p].kind == TOK_LPAR && cx_match[p]) p = cx_match[p];
            p++;
        }
        if (!cx_match[p]) { cx_err(&T[id], "expected '}' at the end of the class"); return 1; }
        p = cx_match[p] + 1;
    } else p = q;
    P = p;
    if (peek() == TOK_ATTRIBUTE) cx_attrs(&at);
    if (perr) return 1;
    if (peek() != TOK_SEMI) { cx_err(cur(), "expected ';' after the class template, got '%k'", cur()); return 1; }
    P++;
    int end;
    Token *tk = &T[id];
    const char *name = tk->text;
    if (outer) {
        /* a member class of a class template */
        Out *o = (Out *)zalloc(sizeof(Out)), **oq = &outer->outs;
        int re;
        if (args) { cx_nyi(tk, "partial specializations of member class templates defined outside"); return 1; }
        o->ps = ps; o->ps2 = ps2; o->name = name; o->body = body; o->un = un; o->dflt = dflt; o->cls = 1;
        o->limit = cx_limit ? cx_limit : cx_seq;
        o->home = cx_scope; o->npath = npath;
        for (int i = 0; i < npath; i++) o->path[i] = path[i];
        if (outer->specs) { TArgs *a = pat_args(outer, ps, oargs, &re, &end); if (!a) return 1; o->spec = find_spec(outer, ps, a); }
        while (*oq) oq = &(*oq)->next;
        *oq = o;
        return 1;
    }
    if (friendly) {
        /* template<class U> friend class X; */
        CxSym *s = here_tmpl(cx_ns_of(cx_scope), name);
        if (!s) s = cx_lookup(name, &lk, 0) ? cx_tmpl_of(lk.sym) : 0;
        if (!s || s->kind != CS_TMPL) {
            CxScope *sv = cx_scope, *ns = cx_ns_of(cx_scope);
            cx_scope = ns;
            Tmpl *t = new_tmpl(TK_CLASS, name, ps, tk, 0);
            t->un = un; t->dflt = dflt;
            t->sym->fl |= SF_HIDDEN;
            cx_add(ns, t->sym, tk);
            cx_scope = sv;
            s = t->sym;
        }
        if (!perr) cx_add_friend(cx_cls, s);
        return 1;
    }
    CxSym *s = here_tmpl(in, name);
    if (!s && args && cx_lookup(name, &lk, 0)) { s = cx_tmpl_of(lk.sym); if (s && s->kind != CS_TMPL) s = 0; }
    if (args) {
        if (!s) { cx_err(tk, "'%s' is not a class template", name); return 1; }
        Spec *sp = add_spec(TM(s), ps, args, &end);
        if (!sp) return 1;
        if (body) sp->body = body;
        sp->un = un; sp->dflt = dflt;
        return 1;
    }
    if (s) {
        Tmpl *t = TM(s);
        if (t->kind != TK_CLASS) { cx_err(tk, "'%s' redeclared as a different kind of entity", name); return 1; }
        if (t->ps->n != ps->n) { cx_err(tk, "'%s' was declared with %d template parameters", name, t->ps->n); return 1; }
        if (body && t->body) { cx_err(tk, "redefinition of '%s'", name); return 1; }
        s->fl &= ~(uint32_t)SF_HIDDEN;
        if (body) {
            merge_defaults(ps, t->ps);
            t->ps = ps; t->body = body; t->home = cx_scope; t->un = un; t->dflt = dflt;
            t->limit = cx_limit ? cx_limit : cx_seq;
            s->line = tk->line; s->file = tk->file;
        } else merge_defaults(t->ps, ps);
        return 1;
    }
    if (in != cx_scope) { cx_err(tk, "'%s' is not a class template declared there", name); return 1; }
    Tmpl *t = new_tmpl(TK_CLASS, name, ps, tk, in_class ? access : 0);
    t->body = body; t->un = un; t->dflt = dflt;
    cx_add(in, t->sym, tk);
    return 1;
}

/* the name a declaration is found under */
static const char *name_atom(Dn *d, CxScope *cls, int *is_ctor)
{
    *is_ctor = 0;
    if (d->dtor) return cx_n_dtor;
    if (d->conv) return cx_n_conv;
    if (d->op) {
        CxName n;
        int sv = P;
        P = d->last;
        int ok = cx_parse_name(&n, 0);
        P = sv;
        return ok ? n.name : 0;
    }
    const char *s = T[d->last].text;
    if (cls && cls->kind == SC_CLASS && cls->sym && cls->sym->name == s) { *is_ctor = 1; return cx_n_ctor; }
    return s;
}
Tmpl *guide_new(Tmpl *ct, TParms *ps, int at, CxScope *home, int limit)
{
    Tmpl *t = (Tmpl *)zalloc(sizeof(Tmpl));
    CxSym *s = cx_new_sym(CS_TMPL, ct->sym->name, 0, &T[at]);
    s->tinfo = t;
    s->type = cx_func_type(ty_void, 0, 0, 0);
    s->scope = cx_global;
    t->sym = s; t->kind = TK_FUNC; t->ps = ps; t->home = home; t->limit = limit; t->decl = at; t->gof = ct;
    return t;
}
static void add_guide(Tmpl *ct, TParms *ps, Dn *dn)
{
    Guide *g = (Guide *)zalloc(sizeof(Guide));
    Tmpl *t = guide_new(ct, ps, dn->after, cx_scope, cx_limit ? cx_limit : cx_seq);
    t->arrow = cx_match[dn->after] + 1;
    t->expl = dn->start > 0 && T[dn->start - 1].kind == TOK_EXPLICIT;
    g->t = t;
    g->next = ct->guides;
    ct->guides = g;
}
static Type *may_throw(Type *f)
{
    if (!(f->fq & FQ_NOEXCEPT)) return f;
    return cx_func_type(f->fret, f->fparams, f->fvariadic, f->fq & ~FQ_NOEXCEPT);
}

static int autos_at(int open);
static int add_autos(TParms *ps, Autos *a, int open);

/* <U, V>: the parameters themselves */
static int plain_args(int p, TParms *ps)
{
    for (int i = 0; i < ps->n; i++) {
        p++;
        if (T[p].kind != TOK_IDENT || T[p].text != ps->v[i].name) return 0;
        p++;
        if (ps->v[i].pack && T[p].kind == TOK_ELLIPSIS) p++;
        if (T[p].kind != (i + 1 < ps->n ? TOK_COMMA : TOK_GT)) return 0;
    }
    return ps->n > 0;
}
/* a function, variable or guide */
static void other_decl(TParms *ps, TParms *ps2, int in_class, int access, int friendly)
{
    int decl = P, end, ctor;
    Dn dn;
    CxLook lk;
    Token *t0 = cur();
    if (!find_name(P, &dn)) { cx_err(t0, "expected a declaration behind 'template<...>'"); return; }
    Token *tk = &T[dn.last];
    int tail = dn.func ? decl_tail(dn.after) : to_semi(dn.after);
    TokenKind k = T[tail].kind;
    int hasbody = k == TOK_LBRACE || k == TOK_COLON || k == TOK_TRY || k == TOK_ASSIGN;
    Autos *au = 0;
    /* a deduction guide */
    if (dn.func && !dn.op && !dn.dtor && dn.start == dn.last && T[cx_match[dn.after] + 1].kind == TOK_ARROW && (dn.start == decl || T[dn.start - 1].kind == TOK_EXPLICIT || T[dn.start - 1].kind == TOK_RPAR)) {
        CxSym *s = cx_lookup(tk->text, &lk, 0) ? cx_tmpl_of(lk.sym) : 0;
        if (s && s->kind == CS_TMPL && !s->type) { add_guide(TM(s), ps, &dn); P = tail; expect(TOK_SEMI, ";"); return; }
    }
    /* behind it */
    P = tail;
    if (!dn.func || k == TOK_SEMI) expect(TOK_SEMI, ";");
    else if (k == TOK_ASSIGN) { P = to_semi(tail); expect(TOK_SEMI, ";"); }
    else cx_skip_body();
    if (perr) return;
    end = P;
    CxScope *in = cx_scope;
    Tmpl *outer = 0;
    int oargs = 0, npath = 0, mid = 0;
    const char *path[8];
    for (int p = dn.start, first = 1; p < dn.last; first = 0) {
        if (T[p].kind == TOK_COLCOL) { if (first) in = cx_global; p++; continue; }
        if (T[p].kind == TOK_TEMPLATE) { p++; continue; }
        if (T[p].kind != TOK_IDENT) break;
        int id = p++, args = 0;
        if (T[p].kind == TOK_LT) { args = p; p = angles_end(p); if (!p) return; }
        if (T[p].kind == TOK_COLCOL) p++;
        if (outer) { if (args) { if (mid || !ps2 || !plain_args(args, ps2)) { cx_nyi(&T[id], "members of partial specializations of member class templates defined outside"); return; } mid = npath + 1; } if (npath < 8) path[npath++] = T[id].text; continue; }
        CxSym *s = first ? (cx_lookup(T[id].text, &lk, 0) ? cx_tmpl_of(lk.sym) : 0) : cx_lookup_in(in, T[id].text, &lk, 0) ? cx_tmpl_of(lk.sym) : 0;
        if (s && s->kind == CS_TMPL && args) { outer = TM(s); oargs = args; }
        else {
            in = s ? cx_name_scope(s) : 0;
            if (!in) { cx_err(&T[id], "'%s' is not a class or namespace", T[id].text); return; }
            if (in->kind == SC_CLASS && in->sym && in->sym->cls && !in->sym->cls->complete) cx_complete(in->sym->type);
        }
    }
    if (dn.func && cc_cxx >= 20 && autos_at(dn.after)) {
        TParms *q = outer ? ps2 : ps;
        if (mid) { cx_nyi(t0, "members with 'auto' parameters of member class templates defined outside"); return; }
        if (!q) { q = ps2 = (TParms *)zalloc(sizeof(TParms)); q->pscope = cx_new_scope(SC_TMPL, ps->pscope ? ps->pscope : cx_scope, 0); }
        au = (Autos *)zalloc(sizeof(Autos));
        CxScope *sc = cx_scope;
        if (q->pscope) cx_scope = q->pscope;
        int ok = add_autos(q, au, dn.after);
        cx_scope = sc;
        if (!ok) return;
    }
    if (outer) {
        Out *o = (Out *)zalloc(sizeof(Out)), **q = &outer->outs;
        int re, e2;
        const char *last = npath ? path[npath - 1] : outer->sym->name;
        o->ps = ps; o->ps2 = ps2; o->au = au;
        if (dn.op || dn.dtor) o->name = name_atom(&dn, 0, &ctor);
        else o->name = tk->text == last ? cx_n_ctor : tk->text;
        o->decl = decl;
        o->limit = cx_limit ? cx_limit : cx_seq;
        o->home = cx_scope; o->npath = npath; o->mid = mid;
        for (int i = 0; i < npath; i++) o->path[i] = path[i];
        if (outer->specs) { TArgs *a = pat_args(outer, ps, oargs, &re, &e2); if (!a) return; o->spec = find_spec(outer, ps, a); }
        while (*q) q = &(*q)->next;
        *q = o;
        P = end;
        return;
    }
    if (ps2) { cx_err(t0, "too many template heads"); return; }
    const char *name = name_atom(&dn, in, &ctor);
    if (!name) return;
    if (!dn.func) {
        CxSym *s = here_tmpl(in, name);
        if (dn.args) {
            if (!s && cx_lookup(name, &lk, 0)) { s = cx_strip_using(lk.sym); if (s->kind != CS_TMPL) s = 0; }
            if (!s || TM(s)->kind != TK_VAR) { cx_err(tk, "'%s' is not a variable template", name); return; }
            Spec *sp = add_spec(TM(s), ps, dn.args, &end);
            if (sp) sp->decl = decl;
            return;
        }
        if (s && TM(s)->kind == TK_VAR) { if (T[dn.after].kind != TOK_SEMI) { merge_defaults(ps, TM(s)->ps); TM(s)->ps = ps; TM(s)->decl = decl; TM(s)->limit = cx_limit ? cx_limit : cx_seq; } return; }
        Tmpl *t = new_tmpl(TK_VAR, name, ps, tk, in_class ? access : 0);
        t->decl = decl;
        cx_add(in, t->sym, tk);
        return;
    }
    Tmpl *t = new_tmpl(TK_FUNC, name, ps, tk, in_class && !friendly ? access : 0);
    t->decl = decl;
    t->autos = au;
    t->hasbody = hasbody;
    if (friendly && dn.start == dn.last) in = cx_ns_of(cx_scope);
    t->sym->scope = in;
    if (in_class && !friendly && ctor) cx_cls->tmplctor = 1;
    if (!in_class || friendly) {
        /* the same as one before? */
        CxBind *b = cx_find_here(in, name);
        for (CxSym *x = b ? b->sym : 0; x; x = x->next) {
            if (x->kind != CS_TMPL || !TM(x) || TM(x)->kind != TK_FUNC || (TM(x)->hasbody && hasbody) || TM(x)->ps->n != ps->n) continue;
            Tmpl *u = TM(x);
            if (!heads_same(u->ps, 0, ps, 0) || !pattern(u) || !pattern(t) || !u->tokreq != !t->tokreq || (t->tokreq && !toks_same(u->tokreq, u->reqend, u->ps, 0, t->tokreq, t->reqend, ps, 0)) || !pat_same(may_throw(u->pat), u->ps, may_throw(t->pat), ps)) continue;
            if (!friendly) x->fl &= ~(uint32_t)SF_HIDDEN;
            if (hasbody && au && u->autos) for (int i = 0; i < au->n && u->autos->n < 32; i++) { u->autos->tok[u->autos->n] = au->tok[i]; u->autos->idx[u->autos->n++] = au->idx[i]; }
            if (hasbody) { u->fps = ps; u->fdef = decl; u->fhome = cx_scope; u->flimit = t->limit; u->hasbody = 1; }
            merge_defaults(u->ps, ps);
            if (friendly) cx_add_friend(cx_cls, x);
            return;
        }
        if (in != cx_scope && !friendly) { cx_err(tk, "no declaration of the template '%s' matches this one", name); return; }
    }
    if (friendly) t->sym->fl |= SF_HIDDEN;
    cx_add(in, t->sym, tk);
    if (friendly && !perr) cx_add_friend(cx_cls, t->sym);
}

/* template<> ... */
static void full_spec(int in_class)
{
    int sv = P;
    if (peek() == TOK_CLASS || peek() == TOK_STRUCT || peek() == TOK_UNION) {
        CxName n;
        P++;
        cx_attrs(0);
        if (!perr && (peek() == TOK_IDENT || peek() == TOK_COLCOL) && cx_parse_name(&n, 0) && n.tmpl) {
            CxClass *c = cx_class_of(n.type);
            TokenKind k = peek();
            if (c && c->tinfo2 && (k == TOK_SEMI || k == TOK_LBRACE || k == TOK_COLON || k == TOK_IDENT)) {
                if (c->complete && k != TOK_SEMI) { cx_err(n.tok, "'%y' was used or defined before this specialization", c->sym); return; }
                TI(c)->expl = 1;
                c->scope->up = TI(c)->t->home;
            }
        }
        if (perr) return;
        P = sv;
    }
    Dn dn;
    CxLook lk;
    if (!in_class && find_name(P, &dn) && !dn.func && dn.args) {
        /* template<> constexpr bool v<int> = true; */
        CxSym *s = cx_lookup(T[dn.last].text, &lk, 0) ? cx_strip_using(lk.sym) : 0;
        if (s && s->kind == CS_TMPL && TM(s)->kind == TK_VAR) {
            TParms *ps = (TParms *)zalloc(sizeof(TParms));
            int end;
            Spec *sp = add_spec(TM(s), ps, dn.args, &end);
            if (!sp) return;
            sp->decl = P;
            P = to_semi(dn.after);
            expect(TOK_SEMI, ";");
            return;
        }
    }
    cx_expl = 1;
    if (in_class) {
        CxSpec sp;
        CxDecl d;
        CxScope *sv = cx_scope;
        CxClass *svc = cx_cls;
        cx_specs(&sp, SPW_CLASS);
        cx_expl = 1;
        if (!perr && peek() != TOK_SEMI) {
            Type *ty = cx_declarator(sp.type, &d, 0);
            CxSym *f = 0;
            if (!perr && ty->kind != T_func) { cx_nyi(cur(), "explicit specializations of variables in a class"); return; }
            cx_scope = sv; cx_cls = svc;
            cx_attrs_decl(&d);
            if (!perr) f = cx_declare_func(&sp, &d, ty, sv, 0);
            cx_expl = 0;
            if (f && !perr && cx_define_func(f, &d, 1)) return;
        }
        cx_expl = 0;
        if (!perr) expect(TOK_SEMI, ";");
        return;
    }
    cx_simple_decl(SPW_NS);
    cx_expl = 0;
}
/* its requires clause holds, and no other member with the same parameters is more constrained */
static int best_fit(CxClass *c, CxSym *f)
{
    if (f->fn->tokreq && !cx_fn_fits(f)) return 0;
    for (CxSym *m = c->members; m; m = m->mnext)
        if (m != f && m->kind == CS_FUNC && m->name == f->name && m->fn->tokreq && cx_same_fn(m->type, f->type) && cx_fn_fits(m) && cx_con_order(m, f) < 0) return 0;
    return 1;
}
static void inst_members(CxClass *c)
{
    for (CxSym *m = c->members; m && !perr; m = m->mnext) {
        if (m->kind != CS_FUNC || (m->fl & (SF_DELETED | SF_PURE)) || (cc_cxx >= 20 && !best_fit(c, m))) continue;
        cx_need_body(m);
        if (perr || m->fn->body != BODY_DONE) continue;
        cx_need_fn(m, NEED_FN);
        if (m->fn->what == FN_CTOR || m->fn->what == FN_DTOR) cx_need_fn(m, NEED_BASE);
    }
}
/* template class X<int>;  template void f<int>(int); */
static void explicit_inst(void)
{
    if (peek() == TOK_CLASS || peek() == TOK_STRUCT || peek() == TOK_UNION) {
        CxName n;
        P++;
        if (!cx_parse_name(&n, 0)) return;
        CxClass *c = n.tmpl ? cx_class_of(n.type) : 0;
        if (!c) { cx_err(n.tok, "expected a class template with its arguments"); return; }
        if (!cx_need_complete(c->type, n.tok)) return;
        inst_members(c);
        expect(TOK_SEMI, ";");
        return;
    }
    CxSpec sp;
    CxDecl d;
    CxScope *sv = cx_scope;
    CxClass *svc = cx_cls;
    cx_specs(&sp, SPW_NS);
    if (perr) return;
    Type *ty = cx_declarator(sp.type, &d, 0);
    if (perr) return;
    CxScope *in = d.nm.scope ? d.nm.scope : cx_ns_of(sv);
    cx_scope = sv; cx_cls = svc;
    CxSym *f = 0;
    if (ty->kind == T_func) {
        f = cx_tmpl_spec_func(&d, ty, in, 1);
        if (!f && !perr && d.nm.name) f = cx_find_fn(in, d.nm.name, ty);
    }
    if (perr) return;
    if (!f) { cx_err(d.nm.tok, "no template matches this explicit instantiation"); return; }
    cx_need_body(f);
    if (!perr) cx_need_fn(f, NEED_FN);
    expect(TOK_SEMI, ";");
}
void cx_template(int in_class, int access)
{
    Token *t = cur();
    if (peek() == TOK_EXTERN) { P = to_semi(P); expect(TOK_SEMI, ";"); return; }
    if (peek() == TOK_CONCEPT) { cx_err(t, "a concept needs a template head"); return; }
    P++;
    if (peek() != TOK_LT) { explicit_inst(); return; }
    TParms *ps = 0, *ps2 = 0;
    CxScope *sv = cx_scope;
    int empty = 0;
    while (peek() == TOK_LT || (peek() == TOK_TEMPLATE && peek_at(1) == TOK_LT)) {
        accept(TOK_TEMPLATE);
        if (peek() == TOK_LT && peek_at(1) == TOK_GT) { P += 2; empty++; continue; }
        TParms *q = parse_head();
        if (perr) return;
        if (!ps) ps = q;
        else if (!ps2) ps2 = q;
        else { cx_nyi(t, "more than two template heads"); return; }
        cx_scope = q->pscope;
    }
    cx_scope = sv;
    if (perr) return;
    if (!ps) { full_spec(in_class); return; }
    if (empty) { cx_nyi(t, "templates as members of explicit specializations"); return; }
    if (accept(TOK_CONCEPT)) {
        Token *nt = cur();
        if (peek() != TOK_IDENT) { cx_err(nt, "expected the name of the concept"); return; }
        P++;
        expect(TOK_ASSIGN, "=");
        Tmpl *c = new_tmpl(TK_CONCEPT, nt->text, ps, nt, 0);
        c->decl = P;
        cx_add(cx_scope, c->sym, nt);
        P = to_semi(P);
        expect(TOK_SEMI, ";");
        return;
    }
    if (peek() == TOK_USING) {
        P++;
        Token *nt = cur();
        if (peek() != TOK_IDENT) { cx_err(nt, "expected the name of an alias template"); return; }
        P++;
        cx_attrs(0);
        expect(TOK_ASSIGN, "=");
        if (perr) return;
        Tmpl *a = new_tmpl(TK_ALIAS, nt->text, ps, nt, in_class ? access : 0);
        a->decl = P;
        cx_add(cx_scope, a->sym, nt);
        P = to_semi(P);
        expect(TOK_SEMI, ";");
        return;
    }
    int friendly = accept(TOK_FRIEND);
    if (friendly && !in_class) { cx_err(t, "'friend' outside a class"); return; }
    if ((peek() == TOK_CLASS || peek() == TOK_STRUCT || peek() == TOK_UNION) && class_decl(ps, ps2, in_class, access, friendly)) return;
    if (perr) return;
    other_decl(ps, ps2, in_class, access, friendly);
}

/* the name of a function in a declaration with a '<' behind it: f<int>(...) */
void cx_decl_targs(CxName *n)
{
    CxLook lk;
    int ok = n->scope ? cx_lookup_in(n->scope, n->name, &lk, 0) : cx_lookup(n->name, &lk, 0);
    if (!ok || !lk.set.n) return;
    n->targs = cx_tmpl_explicit(&lk.set, n->tok);
}
static int expl_mark;
int cx_is_expl(CxSym *s)
{
    if (s->kind == CS_CLASS) return s->cls && s->cls->tinfo2 && s->tmpl && TI(s->cls)->expl;
    return s->tinfo == (void *)&expl_mark;
}
/* a member of a class made from a template gets its own definition */
void cx_mark_expl(CxSym *f)
{
    f->tinfo = (void *)&expl_mark;
    f->fn->body = BODY_NONE;
    f->fn->tokbody = 0;
    f->fl &= ~(uint32_t)(SF_DEFINED | SF_INLINE | SF_DELETED | SF_CONSTEXPR);
}
/* template<> void f<int>(int); friend void f<>(int): the function made of the template that fits */
CxSym *cx_tmpl_spec_func(CxDecl *d, Type *t, CxScope *in, int friendly)
{
    CxSym *best = 0;
    CxLook lk;
    const char *name = d->nm.kind == NM_CTOR ? cx_n_ctor : d->nm.kind == NM_CONV ? cx_n_conv : d->nm.name;
    if (!name) return 0;
    int ok = cx_lookup_in(in, name, &lk, 0);
    for (int i = 0; ok && i < lk.set.n; i++) {
        CxSym *s = cx_strip_using(lk.set.v[i]);
        if (s->kind != CS_TMPL) continue;
        CxSym *f = cx_tmpl_target(s, d->nm.targs, t);
        if (perr) return 0;
        if (f && (!best || cx_tmpl_order(f, best) < 0)) best = f;
    }
    if (!best) { if (!friendly) cx_err(d->nm.tok, "no template '%s' matches this specialization", name); return 0; }
    if (friendly) return best;
    if (best->fn->body == BODY_DONE || best->fn->body == BODY_BUSY) { cx_err(d->nm.tok, "'%y' was used before this specialization", best); return 0; }
    cx_mark_expl(best);
    best->line = d->nm.tok->line; best->file = d->nm.tok->file;
    return best;
}

/* ------------------------------------------------------------------ */
/* generic lambdas (cxx_lambda.c): operator() is a member template.  c: the closure class (its
 * scope is cx_scope), not complete yet; targs: the '<' behind the captures, 0 = none; P: there or
 * at the '('; body: the '{' of the body; nocap: it captures nothing.  Every 'auto' parameter is
 * one more template parameter: autos has their places */
static int add_autos(TParms *ps, Autos *a, int open)
{
    int close = cx_match[open], from = open + 1;
    a->n = 0; a->base = ps->n;
    for (int i = open + 1; i < close; i++) {
        TokenKind k = T[i].kind;
        if ((k == TOK_LBRACE || k == TOK_LBRACK) && cx_match[i] > i) { i = cx_match[i]; continue; }
        if (k == TOK_DECLTYPE && cx_match[i + 1] > i) { i = cx_match[i + 1]; continue; }
        if (k == TOK_COMMA && elem_end(from, 0) == i) from = i + 1;
        if (k == TOK_ASSIGN) { i = elem_end(i, 0) - 1; continue; }
        if (k != TOK_AUTO) continue;
        if (a->n >= 32) { cx_err(&T[i], "too many 'auto' parameters"); return 0; }
        a->tok[a->n] = i;
        ps->v = (TParm *)more(ps->v, ps->n, &ps->cap, (uint32_t)sizeof(TParm));
        TParm *p = &ps->v[ps->n++];
        p->kind = TP_TYPE;
        a->idx[a->n] = a->n + 1;
        p->name = cx_intern(cx_fmt("auto:%d", ++a->n));
        p->tok = &T[i];
        int e = elem_end(i, 0), ce;
        if (T[e].kind == TOK_ELLIPSIS) { p->pack = 1; ps->packs = 1; }
        if (T[i - 1].kind == TOK_IDENT || T[i - 1].kind == TOK_GT) {
            int q = from;
            while (T[q].kind == TOK_CONST || T[q].kind == TOK_VOLATILE) q++;
            if (!concept_at(q, &ce) || (T[ce].kind == TOK_LT ? angles_end(ce) : ce) != i) { cx_err(&T[q], "'%k' is no concept", &T[q]); return 0; }
            p->ctok = q; p->cend = i;
        }
    }
    ps->pscope = 0;
    return 1;
}
/* a function with 'auto' parameters is a template (C++20): is that what stands at P? */
static int autos_at(int open)
{
    for (int i = open + 1; i < cx_match[open]; i++) {
        if (T[i].kind == TOK_AUTO) return 1;
        if (T[i].kind == TOK_DECLTYPE) { i = cx_match[i + 1]; continue; }
        if (T[i].kind == TOK_ASSIGN) { i = elem_end(i, 0) - 1; continue; }
        if (cx_match[i] > i) i = cx_match[i];
    }
    return 0;
}
int cx_abbrev(int in_class, int access)
{
    Dn dn;
    if (cc_cxx < 20) return 0;
    int p = P, any = 0;
    for (; T[p].kind != TOK_SEMI && T[p].kind != TOK_LBRACE && T[p].kind != TOK_RBRACE && T[p].kind != TOK_EOF && T[p].kind != TOK_ASSIGN; p++) {
        if (T[p].kind == TOK_LPAR) { if (T[p - 1].kind != TOK_DECLTYPE && autos_at(p)) { any = 1; break; } p = cx_match[p] > p ? cx_match[p] : p; }
    }
    if (!any || !find_name(P, &dn) || !dn.func || !autos_at(dn.after)) return 0;
    int fr = accept(TOK_FRIEND);
    other_decl((TParms *)zalloc(sizeof(TParms)), 0, in_class, access, fr);
    return 1;
}
void cx_lambda_generic(CxClass *c, int targs, int body, int nocap)
{
    TParms *ps;
    Token *t = cur();
    if (targs) { P = targs; ps = parse_head(); }
    else ps = (TParms *)zalloc(sizeof(TParms));
    if (perr) return;
    Tmpl *tp = new_tmpl(TK_FUNC, cx_opname(TOK_LPAR), ps, t, 0);
    Autos *a = (Autos *)zalloc(sizeof(Autos));
    if (peek() == TOK_LPAR && !add_autos(ps, a, P)) return;
    tp->decl = P;
    tp->lambda = 1;
    tp->autos = a;
    tp->hasbody = 1;
    tp->body = body;
    tp->sym->line = t->line; tp->sym->file = t->file;
    cx_add(c->scope, tp->sym, t);
    c->sym->disc = cx_lambda_number(c->sym, pattern(tp) ? tp->pat : cx_func_type(ty_auto, 0, 0, 0));
    (void)nocap;
}
/* [name...] at P: one capture for each element */
int cx_capture_pack(struct CxLambda *l)
{
    CxExpand e;
    int p = P + (peek() == TOK_AMP), x;
    if (T[p].kind == TOK_ELLIPSIS && T[p + 1].kind == TOK_IDENT && (T[p + 2].kind == TOK_ASSIGN || T[p + 2].kind == TOK_LPAR || T[p + 2].kind == TOK_LBRACE)) {
        /* ...x = e, with packs in e */
        Token *nt = &T[p + 1];
        int ref = p != P, end = elem_end(p + 2 + (T[p + 2].kind == TOK_ASSIGN), 0);
        P = p + 2;
        if (!have_packs() || !exp_over(&e, 0, end - 1)) { if (!perr) cx_err(nt, "there is no parameter pack in what '...%s' stands for", nt->text); return 1; }
        CxSym *y = pack_sym(nt->text, e.n);
        for (int i = 0; i < e.n && !perr; i++) { cx_exp_at(&e, i); pack_of(y)->v[i] = cx_lambda_init(l, nt->text, ref, nt); }
        cx_exp_end(&e);
        cx_bind(cx_lambda_names(l), nt->text)->sym = y;
        cx_lambda_names(l)->packs = 1;
        return 1;
    }
    if (T[p].kind == TOK_ELLIPSIS || !(x = cx_exp_begin(&e, 0))) return 0;
    for (int i = 0; i < e.n && !perr; i++) { cx_exp_at(&e, i); cx_lambda_one(l); }
    cx_exp_end(&e);
    return 1;
}
