/* cxx_tmpl_ctad.c -- deduction of a class template's arguments (X x(1, 2)): the constructors and the
 * deduction guides as candidates. */
#include "cxx_tmpl.h"

/* ------------------------------------------------------------------ */
/* deduction of a class template's arguments: X x(1, 2) */
Type *cx_ctad_type(CxSym *s)
{
    Type *t = mktype(T_int, 4, 4, 1);
    t->cx = CX_AUTO;
    t->cs = s;
    return t;
}
CxSym *cx_ctad_at(int *end)
{
    CxLook lk;
    int p = P;
    CxScope *in = 0;
    if (cx_pat) return 0;
    if (T[p].kind == TOK_COLCOL) { in = cx_global; p++; }
    for (;; p += 2) {
        if (T[p].kind != TOK_IDENT || T[p + 1].kind == TOK_LT) return 0;
        if (!(in ? cx_lookup_in(in, T[p].text, &lk, 0) : cx_lookup(T[p].text, &lk, 0))) return 0;
        CxSym *s = cx_strip_using(lk.sym);
        if (T[p + 1].kind == TOK_COLCOL) {
            if (s->kind != CS_NS && s->kind != CS_CLASS) return 0;
            in = cx_name_scope(s);
            if (!in) return 0;
            continue;
        }
        if (s->kind != CS_TMPL || s->type || TM(s)->kind != TK_CLASS) return 0;
        *end = p + 1;
        return s;
    }
}
/* the class template with its own parameters (or with the arguments a) */
static Type *self_type(Tmpl *ct, TParms *ps, TArgs *a)
{
    TArgs *r = args_new(ct->ps->n);
    for (int i = 0; i < ct->ps->n; i++) {
        TArg *o = &r->v[i];
        if (a) { *o = a->v[i]; continue; }
        CxSym *y = ps->v[i].psym;
        TArg x;
        for (uint32_t k = 0; k < sizeof x; k++) ((char *)&x)[k] = 0;
        x.kind = ps->v[i].kind;
        x.idx = -1;
        if (x.kind == TP_TYPE) x.type = y->type;
        else x.sym = y;
        if (x.kind == TP_VAL) { x.dep = 1; x.idx = i; }
        if (ps->v[i].pack) {
            o->pack = 1; o->kind = x.kind;
            o->el = args_new(0);
            x.exp = 1;
            *arg_new(o->el) = x;
        } else *o = x;
    }
    return type_of(ct, r, ct->sym->name ? cx_tok_of(ct->sym) : cur(), P);
}
void bind_self(CxScope *s, TParms *ps, TArgs *a, int n)
{
    if (!ps->self || n < ps->self->ps->n) return;
    for (int i = 0; i < ps->self->ps->n; i++) if (!a->v[i].kind && !a->v[i].pack) return;
    int sv = P;
    CxClass *c = cx_class_of(self_type(ps->self, ps, a));
    P = sv;
    if (c) cx_bind(s, ps->self->sym->name)->sym = c->sym;
}
/* the types the class names itself that stand in from..to */
static void member_types(Tmpl *ct, CxScope *sc, int from, int to, int lev)
{
    for (int p = from; p < to && !perr; p++) {
        TokenKind b = T[p - 1].kind;
        if (T[p].kind != TOK_IDENT || b == TOK_DOT || b == TOK_ARROW || b == TOK_COLCOL) continue;
        int at = 0, have = 0;
        for (CxScope *s = sc; s && s->kind == SC_TMPL && !have; s = s->up) have = cx_find_here(s, T[p].text) != 0;
        if (have || lev > 20) continue;
        for (int i = 0; i < ct->nmt; i++) if (ct->mt[i].name == T[p].text) at = ct->mt[i].at;
        if (!at) continue;
        member_types(ct, sc, at, to_semi(at), lev + 1);
        int sv = P;
        P = at;
        Type *ty = cx_type_id();
        P = sv;
        if (!perr) cx_bind(sc, T[p].text)->sym = cx_new_sym(CS_TYPEDEF, T[p].text, ty, &T[p]);
    }
}
/* a guide's parameters and what it gives, as a function type.  a: its arguments; 0 = the pattern */
/* an aggregate (C++20): its bases and members, in their order, are what a constructor would take */
static void agg_add(CxDecl *d, Node **chain, Type *ty, Token *t, int pack)
{
    if (ty->kind == T_array) ty = cx_ref(ty, 1);
    CxParam *p = (CxParam *)zalloc(sizeof(CxParam)), **q = &d->params;
    p->type = ty; p->tok = t; p->pack = pack; p->deftok = 1; p->defscope = cx_scope;
    while (*q) q = &(*q)->next;
    *q = p;
    d->nparams++;
    Node *n = cx_param_node(cx_setcv(ty, 0));
    n->line = t->line; n->file = t->file;
    while (*chain) chain = &(*chain)->next;
    *chain = n;
}
static void agg_params(Tmpl *ct, CxDecl *d, Node **chain)
{
    CxSpec sp;
    int p = ct->body;
    if (T[p].kind == TOK_IDENT) p++;            /* final */
    if (T[p].kind == TOK_COLON) {
        P = p + 1;
        do {
            CxExpand e;
            int x = cx_exp_begin(&e, 0), n = x ? e.n : 1;
            for (int i = 0; i < n && !perr; i++) {
                if (x) cx_exp_at(&e, i);
                while (peek() == TOK_PUBLIC || peek() == TOK_PRIVATE || peek() == TOK_PROTECTED || peek() == TOK_VIRTUAL) P++;
                Token *t = cur();
                if (!cx_specs(&sp, SPW_PARAM) || !sp.type) { perr = 1; return; }
                Type *ty = sp.type;
                if (!x && accept(TOK_ELLIPSIS)) cx_pat_texp(&ty, 1);
                agg_add(d, chain, ty, t, x);
            }
            if (x) cx_exp_end(&e);
            if (perr) return;
        } while (accept(TOK_COMMA));
        p = P;
    }
    int end = cx_match[p];
    for (p++; p < end && !perr; ) {
        TokenKind k = T[p].kind;
        Dn dn;
        if ((k == TOK_PUBLIC || k == TOK_PRIVATE || k == TOK_PROTECTED) && T[p + 1].kind == TOK_COLON) { p += 2; continue; }
        if (k == TOK_TEMPLATE || k == TOK_USING || k == TOK_TYPEDEF || k == TOK_STATIC || k == TOK_FRIEND || k == TOK_STATIC_ASSERT || k == TOK_CLASS || k == TOK_STRUCT || k == TOK_UNION || k == TOK_ENUM ||
            (find_name(p, &dn) && dn.func)) {
            for (; p < end; p++) {
                TokenKind j = T[p].kind;
                if (j == TOK_SEMI) { p++; break; }
                if (j == TOK_OPERATOR && op_end(p)) { p = op_end(p) - 1; continue; }
                if ((j == TOK_LPAR || j == TOK_LBRACK || j == TOK_LBRACE) && cx_match[p]) { p = cx_match[p]; if (T[p].kind == TOK_RBRACE && T[p + 1].kind != TOK_SEMI) { p++; break; } }
            }
            continue;
        }
        member_types(ct, cx_scope, p, to_semi(p), 0);
        P = p;
        p = to_semi(p) + 1;
        if (peek() == TOK_SEMI) continue;
        Token *t = cur();
        if (!cx_specs(&sp, SPW_CLASS) || !sp.type) { perr = 1; return; }
        do {
            CxDecl x;
            Type *ty = cx_declarator(sp.type, &x, 0);
            if (perr) return;
            agg_add(d, chain, ty, t, 0);
            while (peek() != TOK_COMMA && peek() != TOK_SEMI) { if (cx_match[P] > P) P = cx_match[P]; P++; }
        } while (accept(TOK_COMMA));
    }
}
Type *guide_head(Tmpl *t, CxDecl *d, TArgs *a)
{
    Node *chain = 0;
    int va = 0;
    Type *r = 0;
    CxScope *sv = cx_scope;
    d->params = 0; d->packs = 0; d->nparams = 0; d->is_func = 1;
    if (t->arrow <= 0) {
        r = self_type(t->gof, t->ps, a);
        if (perr) return ty_int;
        cx_scope = cx_new_scope(SC_TMPL, sv, 0);
        if (cx_class_of(r)) cx_bind(cx_scope, t->gof->sym->name)->sym = cx_class_of(r)->sym;
    }
    if (t->arrow == 0) member_types(t->gof, cx_scope, t->decl, cx_match[t->decl], 0);
    if (t->arrow == -2 && !perr) agg_params(t->gof, d, &chain);
    if (t->arrow >= 0 && !perr) {
        P = t->decl + 1;
        cx_parse_params(d, &chain, &va);
        if (t->arrow == 0 && peek() == TOK_NOEXCEPT) P += 1 + (peek_at(1) == TOK_LPAR ? cx_match[P + 1] - P : 0);
        if (t->arrow == 0 && peek() == TOK_REQUIRES) { P++; d->tokreq = P; P = skip_req(P); d->reqend = P; }
    }
    if (t->arrow > 0 && !perr) {
        P = t->arrow + 1;
        r = cx_type_id();
        if (!perr && !(cx_class_of(r) && cx_class_of(r)->sym->tmpl == t->gof->sym)) { cx_err(&T[t->arrow], "a deduction guide for '%s' gives '%t'", t->gof->sym->name, r); }
    }
    cx_scope = sv;
    return perr ? ty_int : cx_func_type(r, chain, va, 0);
}
/* the constructors in the class as guides, and the types it names */
static void find_ctors(Tmpl *ct)
{
    Guide **q = &ct->guides;
    int p = ct->body, n = 0;
    if (ct->ctors) return;
    ct->ctors = 1;
    while (*q) q = &(*q)->next;
    CxScope *sv = cx_scope;
    int svp = P, svl = cx_limit;
    cx_scope = ct->home;
    cx_limit = ct->limit;
    while (p && T[p].kind != TOK_LBRACE) p = (T[p].kind == TOK_LPAR && cx_match[p]) ? cx_match[p] + 1 : T[p].kind == TOK_LT && angles_end(p) ? angles_end(p) : T[p].kind == TOK_EOF ? 0 : p + 1;
    int end = p ? cx_match[p] : 0;
    for (p++; p < end; ) {
        TokenKind k = T[p].kind;
        if ((k == TOK_PUBLIC || k == TOK_PRIVATE || k == TOK_PROTECTED) && T[p + 1].kind == TOK_COLON) { p += 2; continue; }
        int m = p, head = 0, ex = 0;
        if (k == TOK_TEMPLATE && T[p + 1].kind == TOK_LT) { head = p + 1; m = angles_end(p + 1); if (!m) m = end; if (T[m].kind == TOK_REQUIRES) m = skip_req(m + 1); }
        else if (k == TOK_USING && T[p + 1].kind == TOK_IDENT && T[p + 2].kind == TOK_ASSIGN) {
            ct->mt = (Mtype *)more(ct->mt, ct->nmt, &ct->cmt, (uint32_t)sizeof(Mtype));
            ct->mt[ct->nmt].name = T[p + 1].text; ct->mt[ct->nmt++].at = p + 3;
        } else if (k == TOK_TYPEDEF && T[to_semi(p) - 1].kind == TOK_IDENT) {
            ct->mt = (Mtype *)more(ct->mt, ct->nmt, &ct->cmt, (uint32_t)sizeof(Mtype));
            ct->mt[ct->nmt].name = T[to_semi(p) - 1].text; ct->mt[ct->nmt++].at = p + 1;
        }
        for (;; m++) {
            TokenKind j = T[m].kind;
            if (j == TOK_EXPLICIT) { ex = 1; if (T[m + 1].kind == TOK_LPAR && cx_match[m + 1]) { ex = 0; m = cx_match[m + 1]; } }
            else if (j == TOK_ATTRIBUTE && cx_match[m + 1]) m = cx_match[m + 1];
            else if (j == TOK_LBRACK && cx_match[m]) m = cx_match[m];
            else if (j != TOK_CONSTEXPR && j != TOK_INLINE && j != TOK_CONSTEVAL) break;
        }
        if (T[m].kind == TOK_IDENT && T[m].text == ct->sym->name && T[m + 1].kind == TOK_LPAR && cx_match[m + 1]) {
            TParms *ps = (TParms *)zalloc(sizeof(TParms)), *own = 0;
            if (head) {
                CxPos hp;
                Type *me = self_type(ct, ct->ps, 0);
                cx_save(&hp);
                cx_trap++;
                cx_scope = cx_new_scope(SC_TMPL, pat_scope(ct->ps, ct->home), 0);
                if (cx_class_of(me)) cx_bind(cx_scope, ct->sym->name)->sym = cx_class_of(me)->sym;
                member_types(ct, cx_scope, head, angles_end(head), 0);
                P = head;
                own = perr ? 0 : parse_head();
                if (perr) own = 0;
                cx_restore(&hp);
                if (perr) break;
                if (!own) goto over;
            }
            for (int i = 0; i < ct->ps->n + (own ? own->n : 0); i++) {
                ps->v = (TParm *)more(ps->v, ps->n, &ps->cap, (uint32_t)sizeof(TParm));
                TParm *x = &ps->v[ps->n++];
                *x = i < ct->ps->n ? ct->ps->v[i] : own->v[i - ct->ps->n];
                x->psym = 0;
                if (i < ct->ps->n) { if (!x->dps) x->dps = ct->ps; }
                else x->dps = ps;
                if (x->pack) ps->packs = 1;
            }
            if (own) ps->req = own->req;
            ps->self = ct;
            Tmpl *t = guide_new(ct, ps, m + 1, ct->home, ct->limit);
            t->expl = ex;
            Guide *g = (Guide *)zalloc(sizeof(Guide));
            g->t = t;
            *q = g; q = &g->next;
            n++;
        }
over:;  /* the next member */
        TokenKind f = T[m].kind;
        int only = f == TOK_CLASS || f == TOK_STRUCT || f == TOK_UNION || f == TOK_ENUM || f == TOK_TYPEDEF || f == TOK_USING || f == TOK_FRIEND;
        if (f == TOK_FRIEND) only = 0;
        for (p = m; p < end; p++) {
            TokenKind j = T[p].kind;
            if (j == TOK_SEMI) { p++; break; }
            if (j == TOK_OPERATOR && op_end(p)) { p = op_end(p) - 1; continue; }
            if (j == TOK_ASSIGN) only = 1;
            if ((j == TOK_LPAR || j == TOK_LBRACK || j == TOK_LBRACE) && cx_match[p]) {
                p = cx_match[p];
                if (j == TOK_LBRACE && !only && T[p + 1].kind != TOK_SEMI && T[p + 1].kind != TOK_COMMA && T[p + 1].kind != TOK_LBRACE) { p++; break; }
                if (j == TOK_LBRACE && !only && T[p + 1].kind == TOK_SEMI) { p += 2; break; }
            }
        }
    }
    P = svp; cx_scope = sv; cx_limit = svl;
    if (!n) {
        Tmpl *t = guide_new(ct, ct->ps, ct->body, ct->home, ct->limit);
        t->arrow = -1;
        Guide *g = (Guide *)zalloc(sizeof(Guide));
        g->t = t;
        *q = g;
        if (cc_cxx >= 20) {
            t = guide_new(ct, ct->ps, ct->body, ct->home, ct->limit);
            t->arrow = -2;
            g->next = (Guide *)zalloc(sizeof(Guide));
            g->next->t = t;
        }
    }
}
/* its first parameter is an initializer_list and the others can be left out */
static int guide_il(Tmpl *t)
{
    if (!pattern(t) || t->nreq > 1 || !t->pat->fparams) return 0;
    CxClass *c = cx_class_of(cx_noref(t->pat->fparams->type));
    return c && c->sym->tmpl && c->sym->tmpl->scope == cx_std && p_streq(c->sym->tmpl->name, "initializer_list");
}
Type *cx_ctad(Type *pat, int how, Node *args, Token *t)
{
    CxSym *s = pat->cs;
    Tmpl *ct = TM(s);
    int list = how == IN_LIST || how == IN_COPYLIST, amb = 0;
    if (perr) return pat;
    Node *a = list ? args->params : args;
    if (a && !a->next && NK(a) != N_cxlist && NK(a) != N_cxover && a->type) {
        CxClass *c = cx_class_of(a->type);
        if (c && c->sym->tmpl == s) return cx_addcv(cx_setcv(a->type, 0), cx_cv(pat));
    }
    if (ct->body) find_ctors(ct);
    if (perr) return pat;
    /* a list goes to a constructor from initializer_list first.  When two are as good: the user's guides before the constructors */
    for (int pass = list && a ? 0 : 2; pass < (a ? 5 : 4); pass++) {
        CxSet set;
        set.v = 0; set.n = 0; set.cap = 0; set.adl = 0; set.targs = 0;
        for (Guide *g = ct->guides; g; g = g->next) {
            if (pass < 2 && !guide_il(g->t)) continue;
            if ((pass & 1) && g->t->arrow <= 0) continue;
            if ((pass == 4) != (g->t->arrow == -2)) continue;        /* an aggregate: when nothing else fits */
            if (g->t->expl && (how == IN_COPY || how == IN_COPYLIST)) continue;
            cx_set_add(&set, g->t->sym);
        }
        if (!set.n) continue;
        Node one;
        if (pass < 2) { one = *args; one.next = 0; }
        CxSym *f = cx_resolve(&set, 0, pass < 2 ? &one : a, 0, 0, 0, s->name);
        if (perr) return pat;
        if (f) return cx_addcv(f->type->fret, cx_cv(pat));
        if (set.adl == -1) amb = 1;
        else if (!(pass & 1)) pass++;
    }
    cx_err(t, amb ? "the template arguments of '%s' cannot be deduced: more than one way fits" : "the template arguments of '%s' cannot be deduced from the initializer", s->name);
    return pat;
}
