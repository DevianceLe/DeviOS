/* cxx_tmpl.c -- templates: instances of class, alias, variable and function templates,
 * packs and folds, partial specializations, members defined outside.  The other cxx_tmpl_*.c: _decl reads the
 * declarations, _arg the arguments, _ded deduces them, _ctad for a class template's name alone, _con concepts.
 *
 * A template is a CS_TMPL whose tinfo (Tmpl) keeps where its tokens stand; nothing in it is
 * read before it is used.  An instantiation reads the tokens again in a scope SC_TMPL that
 * binds the parameters' names to the arguments: types as CS_TYPEDEF, integers as CS_ENUMC,
 * other values as CS_BIND, templates as themselves, packs as a CS_TPARAM with a list.
 *
 * To deduce, a declaration is read once as a pattern (cx_pat): its parameters are types with
 * cx = CX_TPARM then, X<T> is a class that is never complete, and whatever else depends on a
 * parameter (T::x, decltype(...)) is an opaque CX_TPARM that matches everything.
 *
 * Freestanding, and written in the C the compiler itself accepts. */
#include "cxx_tmpl.h"

int cx_pat;
int cx_expl;
CxScope *cx_out_names;
int pat_alias;           /* an alias stood in the pattern: what it says besides the type is lost */
int depth;               /* instantiations inside each other */

void *more(void *v, int n, int *cap, uint32_t sz)
{
    if (n < *cap) return v;
    int nc = *cap ? *cap * 2 : 4;
    char *q = (char *)zalloc((uint32_t)nc * sz);
    for (uint32_t i = 0; i < (uint32_t)n * sz; i++) q[i] = ((char *)v)[i];
    *cap = nc;
    return q;
}
TArg *arg_new(TArgs *a)
{
    a->v = (TArg *)more(a->v, a->n, &a->cap, (uint32_t)sizeof(TArg));
    return &a->v[a->n++];
}
/* lists that nobody kept are used again: a deduction that fails is the usual case */
static TArgs *spare[9];
TArgs *args_new(int n)
{
    TArgs *a;
    if (n > 0 && n <= 8 && spare[n]) {
        a = spare[n];
        spare[n] = (TArgs *)(void *)a->v[0].sym;
        for (uint32_t i = 0; i < (uint32_t)n * (uint32_t)sizeof(TArg); i++) ((char *)a->v)[i] = 0;
        a->n = n;
        return a;
    }
    a = (TArgs *)zalloc(sizeof(TArgs));
    a->n = a->cap = n;
    a->v = n ? (TArg *)zalloc((uint32_t)n * (uint32_t)sizeof(TArg)) : 0;
    return a;
}
void args_free(TArgs *a)
{
    if (!a || a->cap < 1 || a->cap > 8) return;
    a->v[0].sym = (CxSym *)(void *)spare[a->cap];
    spare[a->cap] = a;
}
TArgs *args_copy(TArgs *a)
{
    TArgs *r = args_new(a->n);
    for (int i = 0; i < a->n; i++) { r->v[i] = a->v[i]; if (a->v[i].el) r->v[i].el = args_copy(a->v[i].el); }
    return r;
}

/* ------------------------------------------------------------------ */
/* somewhere else and back */
void env_save(Env *e)
{
    cx_save(&e->p);
    e->tt = cx_this_type; e->acc = cx_access; e->langc = cx_langc; e->pat = cx_pat; e->loc = cx_loc_tok; e->expl = cx_expl; e->on = cx_out_names;
    cx_pat = 0; cx_expl = 0; cx_out_names = 0;
}
/* quiet: an error there was only an attempt that failed */
void env_back(Env *e, int quiet)
{
    int er = perr;
    cx_restore(&e->p);
    cx_this_type = e->tt; cx_access = e->acc; cx_langc = e->langc; cx_pat = e->pat; cx_loc_tok = e->loc; cx_expl = e->expl; cx_out_names = e->on;
    if (er && !quiet) perr = 1;
}
void enter(CxScope *s, CxScope *home, int at, int limit)
{
    P = at;
    cx_scope = s;
    cx_f = 0;
    cx_cls = home && home->kind == SC_CLASS ? home->sym->cls : 0;
    cx_uneval = 0; cx_nogt = 0; cx_constctx = 0; cx_access_off = 0;
    cx_limit = limit;
    cx_this_type = 0;
    cx_langc = 0;
}
CxScope *cx_real_scope(void)
{
    CxScope *s = cx_scope;
    while (s && s->kind == SC_TMPL && s->up) s = s->up;
    return s;
}
/* the body being parsed belongs to an instantiation */
int cx_in_instance(void)
{
    for (CxScope *s = cx_scope; s; s = s->up) if (s->kind == SC_TMPL) return 1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* types that depend on parameters */
CxClass *dep_class(Type *t) { CxClass *c = cx_class_of(t); return c && c->tinfo2 && TI(c)->dep ? c : 0; }
int cx_dep_type(Type *t)
{
    for (;;) {
        if (!t) return 0;
        if (t->cx == CX_TPARM || t->cx == CX_TEXP) return 1;
        if (t->cx == CX_MEMPTR || t->cx == CX_MEMFN) { if (cx_dep_type(t->mcls)) return 1; t = t->ptr_to; continue; }
        if (t->kind == T_ptr) { t = t->ptr_to; continue; }
        if (t->kind == T_array) { if (t->cs) return 1; t = t->elem; continue; }
        if (t->kind == T_func) {
            for (Node *p = t->fparams; p; p = p->next) if (cx_dep_type(p->type)) return 1;
            t = t->fret;
            continue;
        }
        return dep_class(t) != 0;
    }
}
static int arg_dep(TArg *a)
{
    if (a->pack) return args_dep(a->el);
    if (a->exp || a->dep) return 1;
    if (a->kind == TP_TYPE) return cx_dep_type(a->type);
    if (a->kind == TP_TMPL) return a->sym && TM(a->sym)->kind == TK_PARM;
    return 0;
}
int args_dep(TArgs *a)
{
    if (a) for (int i = 0; i < a->n; i++) if (arg_dep(&a->v[i])) return 1;
    return 0;
}
/* any type that depends on a parameter: the tokens from ... to - 1 */
Type *cx_pat_opaque(int from, int to)
{
    Type *t = mktype(T_int, 4, 4, 1);
    CxSym *s = cx_new_sym(CS_TPARAM, "?", t, &T[from]);
    Opaque *o = (Opaque *)zalloc(sizeof(Opaque));
    o->from = from; o->to = to;
    s->val = -1;
    s->tinfo = o;
    t->cx = CX_TPARM;
    t->cs = s;
    return t;
}
int is_opaque(Type *t) { return t && t->cx == CX_TPARM && t->cs->val < 0; }

/* ------------------------------------------------------------------ */
/* arguments: the same, a hash */
uint32_t ptr_hash(void *p) { unsigned long x = (unsigned long)p; return (uint32_t)(x >> 4) * 2654435761u; }
static uint32_t type_hash(Type *t)
{
    uint32_t h = 17;
    for (int i = 0; t && i < 12; i++) {
        h = h * 33 + (uint32_t)t->kind * 5 + t->cx * 131u + (t->kind == T_array ? 0 : (t->is_const ? 7u : 0) + (t->is_volatile ? 9u : 0));
        if (t->cx == CX_TPARM) return h * 31 + ptr_hash(t->cs);
        if (t->cx == CX_MEMPTR || t->cx == CX_MEMFN || t->cx == CX_TEXP || (t->kind == T_ptr && t->cx != CX_NULLPTR)) { t = t->ptr_to; continue; }
        if (t->kind == T_array) { h = h * 31 + t->arr_len; t = t->elem; continue; }
        if (t->kind == T_func) { for (Node *p = t->fparams; p; p = p->next) h = h * 31 + type_hash(p->type); t = t->fret; continue; }
        if (t->kind == T_struct) return h * 31 + ptr_hash(t->strct);
        if (t->is_enum) return h * 31 + ptr_hash(t->cs);
        return h * 31 + t->is_float * 3u + t->is_bool * 5u + t->is_i128 * 7u + t->is_ldbl * 11u;
    }
    return h;
}
uint32_t args_hash(TArgs *a)
{
    uint32_t h = 5;
    for (int i = 0; i < a->n; i++) {
        TArg *x = &a->v[i];
        if (x->pack) h = h * 37 + args_hash(x->el) + 1;
        else if (x->kind == TP_TYPE) h = h * 37 + type_hash(x->type);
        else if (x->kind == TP_VAL) h = h * 37 + (uint32_t)x->val * 77u + ptr_hash(x->sym) + x->dep;
        else h = h * 37 + ptr_hash(x->sym);
    }
    return h;
}
int arg_same(TArg *a, TArg *b)
{
    if (!a->pack != !b->pack || (a->kind != b->kind && !a->pack) || a->exp != b->exp) return 0;
    if (a->pack) return args_same(a->el, b->el);
    if (a->kind == TP_TYPE) return cx_same(a->type, b->type);
    if (a->kind == TP_VAL) {
        if (a->dep || b->dep) return a->dep == b->dep && a->sym == b->sym && (a->dep == 1 || a->tok == b->tok);
        return a->val == b->val && a->sym == b->sym && (!a->type || !b->type || cx_is_auto(a->type) || cx_is_auto(b->type) || cx_same_uq(a->type, b->type));
    }
    return a->sym == b->sym;
}
int args_same(TArgs *a, TArgs *b)
{
    int n = a ? a->n : 0;
    if (n != (b ? b->n : 0)) return 0;
    for (int i = 0; i < n; i++) if (!arg_same(&a->v[i], &b->v[i])) return 0;
    return 1;
}
#define NBUCKET 8192
static TInst *insts[NBUCKET];
TInst *inst_get(Tmpl *t, TArgs *a)
{
    uint32_t h = (args_hash(a) ^ ptr_hash(t)) & (NBUCKET - 1);
    for (TInst *i = insts[h]; i; i = i->next) if (i->t == t && args_same(i->a, a)) return i;
    TInst *n = (TInst *)zalloc(sizeof(TInst));
    n->t = t; n->a = a; n->next = insts[h];
    insts[h] = n;
    return n;
}

/* ------------------------------------------------------------------ */
/* the names of the parameters in an instantiation */
static int is_pack(CxSym *s) { return s && s->kind == CS_TPARAM && s->tinfo && s->val == -2; }
Pack *pack_of(CxSym *s) { return (Pack *)s->tinfo; }
CxSym *pack_sym(const char *name, int n)
{
    static Node *no;
    if (!no) no = cx_int(0, ty_int, 0);
    CxSym *s = cx_new_sym(CS_TPARAM, name, 0, 0);
    Pack *p = (Pack *)zalloc(sizeof(Pack));
    p->n = n;
    p->v = (CxSym **)zalloc((uint32_t)(n + 1) * (uint32_t)sizeof(CxSym *));
    p->exp = (char *)zalloc((uint32_t)n + 1);
    s->init = no;               /* no type */
    s->val = -2;
    s->tinfo = p;
    return s;
}
CxSym *arg_sym(const char *name, TArg *a)
{
    CxSym *s;
    if (a->pack) {
        int n = a->el ? a->el->n : 0;
        s = pack_sym(name, n);
        pack_of(s)->type = a->kind != TP_VAL;
        for (int i = 0; i < n; i++) { pack_of(s)->v[i] = arg_sym(name, &a->el->v[i]); pack_of(s)->exp[i] = a->el->v[i].exp != 0; }
        return s;
    }
    if (a->kind == TP_TYPE) {
        /* the same name for the same type again and again: one symbol */
        static struct { const char *name; Type *t; CxSym *s; } had[4096];
        if (a->exp) return cx_new_sym(CS_TYPEDEF, name, expansion(a->type), 0);
        uint32_t h = (uint32_t)(((uintptr_t)name >> 3) * 31 + ((uintptr_t)a->type >> 4)) & 4095;
        if (had[h].s && had[h].name == name && had[h].t == a->type) return had[h].s;
        had[h].name = name; had[h].t = a->type;
        return had[h].s = cx_new_sym(CS_TYPEDEF, name, a->type, 0);
    }
    if (a->kind == TP_TMPL) {
        /* a name of its own: the template may be younger than what the limit lets see */
        if (!a->sym || TM(a->sym)->kind == TK_PARM) return a->sym;
        s = cx_new_sym(CS_USING, name, 0, 0);
        s->under = a->sym;
        return s;
    }
    if (a->dep) {
        if (a->dep == 1) return a->sym;
        s = cx_new_sym(CS_TPARAM, name, 0, 0);
        s->init = cx_int(0, ty_int, 0);
        s->val = -1;
        return s;
    }
    if (a->n) { s = cx_new_sym(CS_BIND, name, a->n->type, 0); s->init = a->n; return s; }
    s = cx_new_sym(CS_ENUMC, name, a->type ? cx_setcv(a->type, 0) : ty_int, 0);
    s->val = a->val;
    return s;
}
void bind_names(CxScope *s, TParms *ps, TArgs *a, int n)
{
    for (int i = 0; i < n && i < a->n; i++) {
        if (!ps->v[i].name || (!a->v[i].kind && !a->v[i].pack)) continue;
        cx_bind(s, ps->v[i].name)->sym = arg_sym(ps->v[i].name, &a->v[i]);
        if (a->v[i].pack) s->packs = 1;
    }
}
CxScope *bind_scope(TParms *ps, TArgs *a, CxScope *up)
{
    CxScope *s = cx_new_scope(SC_TMPL, up, 0);
    bind_names(s, ps, a, ps->n);
    bind_self(s, ps, a, ps->n);
    return s;
}
/* function parameters that are packs; their variables are in CxParam.var */
void cx_bind_packs(CxScope *s, CxParam *ps, CxPackP *pk)
{
    for (; pk; pk = pk->next) {
        if (!pk->name) continue;
        CxSym *y = pack_sym(pk->name, pk->n);
        CxParam *p = ps;
        for (int i = 0; p && i < pk->at; i++) p = p->next;
        for (int i = 0; p && i < pk->n; i++, p = p->next) pack_of(y)->v[i] = p->var;
        cx_bind(s, pk->name)->sym = y;
        s->packs = 1;
    }
}

CxSym *cx_pack_var(const char *name, int i)
{
    CxLook lk;
    if (!cx_lookup(name, &lk, 0) || !is_pack(lk.sym) || i >= pack_of(lk.sym)->n) return 0;
    CxSym *v = pack_of(lk.sym)->v[i];
    return v && v->kind == CS_VAR ? v : 0;
}

/* ------------------------------------------------------------------ */
/* over tokens */
static TParms *head_now;        /* the template head being read: its names are not bound yet */
/* the identifier at p with a '<' behind it names a template */
int tmpl_at(int p)
{
    TokenKind b = p > 0 ? T[p - 1].kind : TOK_EOF;
    CxLook lk;
    if (b == TOK_TEMPLATE) return 1;
    if (b == TOK_COLCOL) {
        /* A::B::x< when A and B are plain names */
        int q = p - 1;
        while (q > 0 && T[q].kind == TOK_COLCOL && T[q - 1].kind == TOK_IDENT && T[q - 2].kind == TOK_COLCOL) q -= 2;
        if (T[q].kind == TOK_COLCOL) {
            int first = T[q - 1].kind == TOK_IDENT ? q - 1 : q, ok = 1;
            CxScope *s = cx_global;
            if (T[first].kind == TOK_IDENT) {
                s = cx_lookup(T[first].text, &lk, 1) ? (cx_strip_using(lk.sym)->kind == CS_NS ? cx_strip_using(lk.sym)->ns : 0) : 0;
                first++;
            }
            for (int i = first + 1; s && i < p; i += 2) { ok = cx_lookup_in(s, T[i].text, &lk, 2); s = ok ? cx_strip_using(lk.sym)->ns : 0; }
            if (s) { ok = cx_lookup_in(s, T[p].text, &lk, 0); return ok && cx_tmpl_of(lk.sym)->kind == CS_TMPL; }
        }
    } else if (b != TOK_DOT && b != TOK_ARROW) {
        if (cx_lookup(T[p].text, &lk, 0)) { CxSym *s = cx_tmpl_of(lk.sym); return s && s->kind == CS_TMPL; }
        if (head_now) for (int i = 0; i < head_now->n; i++) if (head_now->v[i].name == T[p].text) return head_now->v[i].kind == TP_TMPL;
    }
    int e = angles_end(p + 1);
    switch (e ? T[e].kind : TOK_EOF) {
    case TOK_LPAR: case TOK_RPAR: case TOK_LBRACE: case TOK_RBRACE: case TOK_COMMA: case TOK_SEMI: case TOK_COLCOL: case TOK_GT: case TOK_ELLIPSIS:
    case TOK_LAND: case TOK_LOR: case TOK_QUESTION: case TOK_COLON: case TOK_EQ: case TOK_NE: case TOK_RBRACK: return 1;
    default: return 0;
    }
}
int cast_tok(TokenKind k) { return k == TOK_STATIC_CAST || k == TOK_CONST_CAST || k == TOK_REINTERPRET_CAST || k == TOK_DYNAMIC_CAST; }
/* behind the operator's name that follows the token `operator' at p; a conversion function: 0 */
int op_end(int p)
{
    TokenKind k = T[p + 1].kind;
    if (k == TOK_NEW || k == TOK_DELETE) return T[p + 2].kind == TOK_LBRACK && T[p + 3].kind == TOK_RBRACK ? p + 4 : p + 2;
    if ((k == TOK_LPAR && T[p + 2].kind == TOK_RPAR) || (k == TOK_LBRACK && T[p + 2].kind == TOK_RBRACK)) return p + 3;
    if (k == TOK_GT && T[p + 1].lflags == 1 && T[p + 2].kind == TOK_GT) return p + 3;
    if (k == TOK_STRLIT) return T[p + 1].udl ? p + 2 : p + 3;
    switch (k) {
    case TOK_PLUS: case TOK_MINUS: case TOK_STAR: case TOK_SLASH: case TOK_PCT: case TOK_XOR: case TOK_AMP: case TOK_OR:
    case TOK_TILDE: case TOK_BANG: case TOK_ASSIGN: case TOK_LT: case TOK_GT: case TOK_PLUSASSIGN: case TOK_MINUSASSIGN:
    case TOK_STARASSIGN: case TOK_SLASHASSIGN: case TOK_PCTASSIGN: case TOK_XORASSIGN: case TOK_AMPASSIGN: case TOK_ORASSIGN:
    case TOK_SHL: case TOK_SHR: case TOK_SHLASSIGN: case TOK_SHRASSIGN: case TOK_EQ: case TOK_NE: case TOK_LE: case TOK_GE:
    case TOK_SPACESHIP: case TOK_LAND: case TOK_LOR: case TOK_INC: case TOK_DEC: case TOK_COMMA: case TOK_ARROWSTAR: case TOK_ARROW:
        return p + 2;
    default: return 0;
    }
}
/* over one element of a list: the token behind it, one of , ; ) ] } ... , with gt also > */
int elem_end(int p, int gt)
{
    for (;;) {
        TokenKind k = T[p].kind;
        switch (k) {
        case TOK_EOF: case TOK_COMMA: case TOK_SEMI: case TOK_RPAR: case TOK_RBRACK: case TOK_RBRACE: case TOK_ELLIPSIS: return p;
        case TOK_GT: if (gt) return p; break;
        case TOK_LPAR: case TOK_LBRACK: case TOK_LBRACE: if (!cx_match[p]) return p; p = cx_match[p] + 1; continue;
        case TOK_SIZEOF: if (T[p + 1].kind == TOK_ELLIPSIS) p++; break;
        case TOK_OPERATOR: { int e = op_end(p); if (e) { p = e; continue; } break; }
        default:
            if ((cast_tok(k) || (k == TOK_IDENT && T[p + 1].kind == TOK_LT && tmpl_at(p))) && T[p + 1].kind == TOK_LT) { int e = angles_end(p + 1); if (e) { p = e; continue; } }
            break;
        }
        p++;
    }
}
/* at the '<' of a list of template arguments: behind its '>', 0 = it is none */
int angles_end(int p)
{
    p++;
    for (;;) {
        p = elem_end(p, 1);
        if (T[p].kind == TOK_ELLIPSIS || T[p].kind == TOK_COMMA) { p++; continue; }
        return T[p].kind == TOK_GT ? p + 1 : 0;
    }
}

/* ------------------------------------------------------------------ */
/* pack expansions */
int have_packs(void)
{
    for (CxScope *s = cx_scope; s; s = s->up) if (s->packs) return 1;
    return 0;
}
static CxSym *pack_named(int p)
{
    TokenKind b = p > 0 ? T[p - 1].kind : TOK_EOF;
    if (b == TOK_DOT || b == TOK_ARROW || b == TOK_COLCOL) return 0;
    const char *nm = T[p].kind == TOK_AUTO ? auto_name(p) : T[p].text;
    for (CxScope *s = cx_scope; s && nm; s = s->up) {
        if (s->kind == SC_NS) break;
        CxBind *f = cx_find_here(s, nm);
        if (f && is_pack(f->sym)) return f->sym;
        if (f && !(s->packs & 2)) return 0;              /* 2: one element of it, in an expansion around this one */
    }
    return 0;
}

static int collect_group(int p, int gt, CxExpand *e);

/* as elem_end(), and the packs named there that nothing inside expands */
static int collect(int p, int gt, CxExpand *e)
{
    for (;;) {
        TokenKind k = T[p].kind;
        switch (k) {
        case TOK_EOF: case TOK_COMMA: case TOK_SEMI: case TOK_RPAR: case TOK_RBRACK: case TOK_RBRACE: case TOK_ELLIPSIS: return p;
        case TOK_GT: if (gt) return p; break;
        case TOK_LPAR: case TOK_LBRACK: case TOK_LBRACE: if (!cx_match[p]) return p; p = collect_group(p, 0, e); continue;
        case TOK_SIZEOF: if (T[p + 1].kind == TOK_ELLIPSIS) { p += 2; if (cx_match[p]) p = cx_match[p]; } break;
        case TOK_OPERATOR: { int o = op_end(p); if (o) { p = o; continue; } break; }
        default:
            if (k == TOK_IDENT || k == TOK_AUTO) {
                CxSym *s = pack_named(p);
                if (s) {
                    int have = 0;
                    for (int i = 0; i < e->k; i++) if (e->pk[i] == s) have = 1;
                    if (!have && e->k < 16) { e->pk[e->k] = s; e->nm[e->k++] = k == TOK_AUTO ? auto_name(p) : T[p].text; }
                }
            }
            if (T[p + 1].kind == TOK_LT && (cast_tok(k) || (k == TOK_IDENT && tmpl_at(p))) && angles_end(p + 1)) { p = collect_group(p + 1, 1, e); continue; }
            break;
        }
        p++;
    }
}
static int collect_group(int p, int gt, CxExpand *e)
{
    int base = e->k, end = gt ? 0 : cx_match[p];
    p++;
    for (;;) {
        int m = e->k;
        p = collect(p, gt, e);
        TokenKind k = T[p].kind;
        if (k == TOK_ELLIPSIS) {
            e->k = m;
            p++;
            k = T[p].kind;
            if (!gt && k != TOK_COMMA && k != TOK_SEMI && k != TOK_RPAR && k != TOK_RBRACK && k != TOK_RBRACE) { e->k = base; return end + 1; }     /* a fold expression */
            continue;
        }
        if (k == TOK_COMMA || k == TOK_SEMI) { p++; continue; }
        if (k == TOK_RBRACE && !gt && p < end) { p++; continue; }
        return k == TOK_EOF ? p : p + 1;
    }
}
int cx_exp_begin(CxExpand *e, int gt)
{
    if (perr || !have_packs()) return 0;
    int end = elem_end(P, gt);
    if (T[end].kind != TOK_ELLIPSIS) return 0;
    return exp_over(e, gt, end);
}
int exp_over(CxExpand *e, int gt, int end)
{
    e->k = 0; e->n = 0; e->start = P; e->stop = end; e->sv = cx_scope;
    collect(P, gt, e);
    if (!e->k) return 0;
    e->n = pack_of(e->pk[0])->n;
    for (int i = 1; i < e->k; i++)
        if (pack_of(e->pk[i])->n != e->n) { cx_err(&T[end], "the packs '%s' and '%s' have different lengths: %d and %d", e->nm[0], e->nm[i], e->n, pack_of(e->pk[i])->n); return 0; }
    return 1;
}
void cx_exp_at(CxExpand *e, int i)
{
    cx_scope = cx_new_scope(SC_TMPL, e->sv, 0);
    e->dep = 0;
    for (int k = 0; k < e->k; k++) {
        e->dep |= pack_of(e->pk[k])->exp[i];
        CxSym *s = pack_of(e->pk[k])->v[i];
        cx_bind(cx_scope, e->nm[k])->sym = s;
        if (is_pack(s)) cx_scope->packs = 1;
    }
    cx_scope->packs |= 2;
    P = e->start;
}
void cx_exp_end(CxExpand *e)
{
    cx_scope = e->sv;
    if (!perr) P = e->stop + 1;
}
int cx_pack_type_at(void)
{
    CxExpand e;
    int p = P, r = 0;
    if (!cx_exp_begin(&e, 0)) return 0;
    if (e.n) {
        cx_exp_at(&e, 0);
        r = cx_is_specifier(P) && cx_scan_specs() && cx_scan_declarator(2) && P >= e.stop;
        cx_scope = e.sv;
    } else {
        r = 1;
        for (int i = 0; i < e.k; i++) if (!pack_of(e.pk[i])->type) r = 0;
    }
    P = p;
    return r;
}
/* sizeof...(X), at the '...' */
long long cx_sizeof_pack(Token *t)
{
    P++;
    expect(TOK_LPAR, "(");
    if (perr) return 0;
    CxSym *s = peek() == TOK_IDENT ? pack_named(P) : 0;
    if (!s) { cx_err(t, "'sizeof...' of '%k', which is no parameter pack", cur()); return 0; }
    P++;
    expect(TOK_RPAR, ")");
    return pack_of(s)->n;
}

/* behind a '(': an operator and a '...' stand in it */
static int fold_at(void)
{
    int end = P > 0 ? cx_match[P - 1] : 0;
    for (int p = P; p < end; p++) {
        TokenKind k = T[p].kind;
        if (k == TOK_LPAR || k == TOK_LBRACK || k == TOK_LBRACE) { if (!cx_match[p]) return 0; p = cx_match[p]; continue; }
        if (k == TOK_SIZEOF && T[p + 1].kind == TOK_ELLIPSIS) { p++; continue; }
        if (k == TOK_IDENT && T[p + 1].kind == TOK_LT && tmpl_at(p)) { int e = angles_end(p + 1); if (e) { p = e - 1; continue; } }
        if (cast_tok(k) && T[p + 1].kind == TOK_LT) { int e = angles_end(p + 1); if (e) { p = e - 1; continue; } }
        if (k == TOK_ELLIPSIS) return p;
    }
    return 0;
}
int cx_is_fold(void) { return fold_at() != 0; }
static Node *fold_operand(int at)
{
    P = at;
    return cx_cast_expr();
}
Node *cx_fold_expr(Token *t)
{
    int dots = fold_at(), start = P, end = cx_match[P - 1], op, left = 0, pat = start, init = 0;
    CxExpand e;
    CxScope *sv = cx_scope;
    if (dots == start) { left = 1; op = dots + 1; pat = dots + 2; }
    else {
        op = dots - 1;
        if (T[op].kind == TOK_GT && T[op - 1].kind == TOK_GT) op--;
        if (dots + 1 != end) {
            int r = dots + 2 + (T[dots + 1].kind == TOK_GT && T[dots + 2].kind == TOK_GT);
            e.k = 0;
            for (int p = start; p < op; ) { p = collect(p, 0, &e); if (p < op) p++; }
            if (e.k) init = r;                      /* (pack op ... op init) */
            else { left = 1; init = start; pat = r; }
        }
    }
    e.k = 0; e.n = 0; e.sv = sv; e.start = pat;
    for (int p = pat, z = left ? end : op; p < z; ) { p = collect(p, 0, &e); if (p < z) p++; }
    if (!e.k) { cx_err(t, "a fold expression without a parameter pack"); return cx_int(0, ty_int, t); }
    e.n = pack_of(e.pk[0])->n;
    for (int i = 1; i < e.k; i++) if (pack_of(e.pk[i])->n != e.n) { cx_err(t, "the packs '%s' and '%s' have different lengths", e.nm[0], e.nm[i]); return cx_int(0, ty_int, t); }
    Node *r = 0;
    if (init) { r = fold_operand(init); if (perr) return cx_int(0, ty_int, t); }
    for (int i = 0; i < e.n; i++) {
        cx_exp_at(&e, left ? i : e.n - 1 - i);
        Node *x = cx_cast_expr();
        cx_scope = sv;
        if (perr) return cx_int(0, ty_int, t);
        r = !r ? x : left ? cx_fold_op(op, r, x) : cx_fold_op(op, x, r);
        if (perr) return cx_int(0, ty_int, t);
    }
    P = end + 1;
    if (!r) {
        TokenKind k = T[op].kind;
        if (k == TOK_LAND) r = cx_int(1, ty_bool, t);
        else if (k == TOK_LOR) r = cx_int(0, ty_bool, t);
        else if (k == TOK_COMMA) r = cx_static_cast(cx_int(0, ty_int, t), ty_void, t, 0);
        else { cx_err(t, "a fold over an empty pack with the operator '%k' has no value", &T[op]); return cx_int(0, ty_int, t); }
    }
    r = cx_copy(r);
    r->cxf |= CXF_PAREN;
    return r;
}

/* ------------------------------------------------------------------ */
/* classes: which definition, and its members */
/* the partial specialization s fits the arguments a: its own arguments, else 0 */
static TArgs *spec_fits(Tmpl *t, Spec *s, TArgs *a)
{
    Ded d;
    CxPos sv;
    d.ps = s->ps; d.pk = -1; d.d = args_new(s->ps->n);
    if (!match_args(&d, s->args, a)) return 0;
    TArgs *r = 0;
    cx_save(&sv);
    cx_trap++;
    if (ded_rest(&d, s->home, s->limit, cx_tok_of(t->sym))) {
        r = d.d;
        if (s->ps->req && !req_ok(s->ps->req, bind_scope(s->ps, r, s->home), s->home, s->limit)) r = 0;
        if (r && s->recheck) {
            Env e;
            TArgs raw, *b = 0;
            raw.n = 0; raw.cap = 0; raw.v = 0;
            env_save(&e);
            enter(bind_scope(s->ps, r, s->home), s->home, s->argtok, s->limit);
            cx_trap = 1;
            if (parse_args(&raw)) b = all_args(t->ps, &raw, t->home, t->limit, 0, cur());
            if (perr || !b || !args_same(a, b)) r = 0;
            env_back(&e, 1);
        }
    }
    cx_restore(&sv);
    return perr ? 0 : r;
}
static int spec_covers(Spec *b, Spec *a)        /* a's arguments fit b */
{
    Ded d;
    d.ps = b->ps; d.pk = -1; d.d = args_new(b->ps->n);
    return match_args(&d, b->args, a->args);
}
static int head_cons(TParms *p)
{
    if (p->req) return 1;
    for (int i = 0; i < p->n; i++) if (p->v[i].ctok) return 1;
    return 0;
}
static int spec_better(Spec *a, TArgs *aa, Spec *b, TArgs *ba)
{
    int x = spec_covers(b, a), y = spec_covers(a, b);
    if (x != y) return x ? 1 : -1;
    if (!head_cons(a->ps) && !head_cons(b->ps)) return 0;
    return -cn_order(cn_head(a->ps, aa, a->home, a->limit), cn_head(b->ps, ba, b->home, b->limit));
}
/* the partial specialization for in; 0 = the template itself */
static int pick_spec(TInst *in, Token *tk)
{
    Spec *best = 0, *amb = 0;
    TArgs *bb = 0, *ab = 0;
    for (Spec *s = in->t->specs; s && !perr; s = s->next) {
        TArgs *b = spec_fits(in->t, s, in->a);
        if (!b) continue;
        if (!best) { best = s; bb = b; continue; }
        int c = spec_better(s, b, best, bb);
        if (c > 0) { best = s; bb = b; if (amb && spec_better(best, bb, amb, ab) > 0) amb = 0; }
        else if (!c) { amb = s; ab = b; }
        else if (amb && spec_better(best, bb, amb, ab) > 0) amb = 0;
    }
    if (amb && best && spec_better(best, bb, amb, ab) <= 0) { cx_trap = 0; cx_err(tk, "the partial specializations of '%s' that fit are ambiguous", in->t->sym->name); return 0; }
    in->spec = best;
    in->bind = bb;
    return !perr;
}
static CxClass *tmpl_class(CxClass *c, int *n, const char **path)
{
    *n = 0;
    for (; c; c = c->enclosing) {
        if (c->sym->tmpl) return c->tinfo2 ? c : 0;
        if (*n < 8) path[*n] = c->sym->name;
        (*n)++;
    }
    return 0;
}
static int path_same(Out *o, int n, const char **path)
{
    if (o->npath != n || o->mid) return 0;
    for (int i = 0; i < n; i++) if (o->path[n - 1 - i] != path[i]) return 0;
    return 1;
}
/* k is made from a member class template: the next definition of a member of it that stands outside all classes */
static Out *mid_next(CxClass *k, int n, const char **path, const char *name, Out *o, CxClass **ko)
{
    int m;
    const char *up[8];
    CxClass *q = k->enclosing ? tmpl_class(k->enclosing, &m, up) : 0;
    if (!q || m > 8 || TI(q)->expl || TI(k)->spec) return 0;
    *ko = q;
    for (o = o ? o->next : TI(q)->t->outs; o; o = o->next) {
        if (o->mid != m + 1 || o->cls || o->spec != TI(q)->spec || o->name != name || o->npath != m + 1 + n || o->path[m] != k->sym->name) continue;
        int ok = 1;
        for (int i = 0; i < n; i++) if (o->path[o->npath - 1 - i] != path[i]) ok = 0;
        for (int i = 0; i < m; i++) if (o->path[m - 1 - i] != up[i]) ok = 0;
        if (ok) return o;
    }
    return 0;
}
/* a member class template whose body stands outside: t gets it */
static void mid_class(CxClass *c, Tmpl *t)
{
    int n;
    const char *path[8];
    CxClass *k = c->enclosing ? tmpl_class(c->enclosing, &n, path) : 0;
    if (!k || n > 8 || TI(k)->expl) return;
    for (Out *o = TI(k)->t->outs; o; o = o->next) {
        if (!o->cls || !o->ps2 || o->spec != TI(k)->spec || o->name != t->sym->name || !path_same(o, n, path) || o->ps2->n != t->ps->n) continue;
        merge_defaults(o->ps2, t->ps);
        t->home = bind_scope(o->ps, TI(k)->spec ? TI(k)->bind : TI(k)->a, t->home);
        t->ps = o->ps2; t->body = o->body; t->limit = o->limit; t->un = o->un; t->dflt = o->dflt;
        return;
    }
}
int cx_tmpl_complete(CxClass *c)
{
    TInst *in = TI(c);
    if (c->complete) return 1;
    if (c->defining || perr) return 0;
    Env e;
    if (!c->sym->tmpl) {
        /* a member class defined outside */
        int n;
        const char *path[8];
        CxClass *k = tmpl_class(c, &n, path);
        if (!k || n > 8 || !n || TI(k)->expl || !cx_complete(k->type)) return 0;
        for (Out *o = TI(k)->t->outs; o; o = o->next) {
            if (!o->cls || o->ps2 || o->spec != TI(k)->spec || o->name != path[0] || o->npath != n - 1) continue;
            int ok = 1;
            for (int i = 1; i < n; i++) if (o->path[n - 1 - i] != path[i]) ok = 0;
            if (!ok) continue;
            CxScope *sc = bind_scope(o->ps, TI(k)->spec ? TI(k)->bind : TI(k)->a, c->scope->up);
            env_save(&e);
            enter(sc, 0, o->body, o->limit);
            c->scope->up = sc;
            cx_trap = 0;
            cx_cls = c->enclosing;
            cx_class_define(c, o->dflt);
            env_back(&e, 0);
            return c->complete;
        }
        return 0;
    }
    if (!in || in->dep || in->expl) return 0;
    Tmpl *t = in->t;
    Token *tk = cx_tok_of(c->sym);
    if (!pick_spec(in, tk)) return 0;
    Spec *s = in->spec;
    if (!s && !t->body) mid_class(c, t);
    int body = s ? s->body : t->body;
    if (!body) return 0;
    TParms *ps = s ? s->ps : t->ps;
    CxScope *home = s ? s->home : t->home;
    env_save(&e);
    if (t->ps->req && !s && !req_ok(t->ps->req, bind_scope(ps, in->a, home), home, t->limit)) { if (!perr) cx_err(tk, "the constraints of '%s' are not satisfied", t->sym->name); env_back(&e, 0); return 0; }
    CxScope *sc = bind_scope(ps, s ? in->bind : in->a, home);
    c->scope->up = sc;
    enter(sc, home, body, s ? s->limit : t->limit);
    cx_trap = 0;
    if (c->is_union != (s ? s->un : t->un)) c->is_union = (uint8_t)(s ? s->un : t->un);
    if (++depth > MAXDEPTH) cx_err(cur(), "templates are instantiated more than %d deep", MAXDEPTH);
    else cx_class_define(c, s ? s->dflt : t->dflt);
    depth--;
    env_back(&e, 0);
    return c->complete;
}

/* ------------------------------------------------------------------ */
/* definitions outside */
int toks_same(int a, int ae, TParms *p1, TParms *q1, int b, int be, TParms *p2, TParms *q2)
{
    if (ae - a != be - b) return 0;
    for (; a < ae; a++, b++) {
        Token *x = &T[a], *y = &T[b];
        if (x->kind != y->kind) return 0;
        if (x->kind == TOK_INTLIT && x->ival64 != y->ival64) return 0;
        if (x->kind != TOK_IDENT || x->text == y->text) {
            if (x->kind != TOK_IDENT) continue;
        }
        int i1 = -1, i2 = -1;
        for (int i = 0; p1 && i < p1->n; i++) if (p1->v[i].name == x->text) i1 = i;
        for (int i = 0; q1 && i < q1->n; i++) if (q1->v[i].name == x->text) i1 = i + 1000;
        for (int i = 0; p2 && i < p2->n; i++) if (p2->v[i].name == y->text) i2 = i;
        for (int i = 0; q2 && i < q2->n; i++) if (q2->v[i].name == y->text) i2 = i + 1000;
        if (i1 != i2 || (i1 < 0 && x->text != y->text)) return 0;
    }
    return 1;
}
/* the same template heads; o1, o2: the heads around them */
int heads_same(TParms *a, TParms *o1, TParms *b, TParms *o2)
{
    if (a->n != b->n || !a->req != !b->req) return 0;
    if (a->req && !toks_same(a->req, a->reqend, a, o1, b->req, b->reqend, b, o2)) return 0;
    for (int i = 0; i < a->n; i++) {
        TParm *x = &a->v[i], *y = &b->v[i];
        if (x->kind != y->kind || x->pack != y->pack || !x->ctok != !y->ctok) return 0;
        if (x->ctok && !toks_same(x->ctok, x->cend, a, o1, y->ctok, y->cend, b, o2)) return 0;
        if (x->kind == TP_VAL) {
            if (x->vtype && y->vtype) { if (!cx_same(x->vtype, y->vtype)) return 0; }
            else if (!toks_same(x->vtok, x->vend, a, o1, y->vtok, y->vend, b, o2)) return 0;
        }
    }
    return 1;
}
/* the definition at decl is the one of f: take its body */
static int take_def(CxSym *f, TParms *ps, TArgs *a, TParms *ps2, TArgs *a2, CxScope *home, int decl, int limit, int trap)
{
    CxSpec sp;
    CxDecl d;
    Env e;
    int ok = 0;
    CxFunc *fn = f->fn;
    env_save(&e);
    CxScope *sc = cx_new_scope(SC_TMPL, home, 0);
    if (ps) bind_names(sc, ps, a, ps->n);
    if (ps2) bind_names(sc, ps2, a2, ps2->n);
    enter(sc, home, decl, limit);
    cx_out_names = sc;
    cx_trap = trap;
    cx_specs(&sp, SPW_NS);
    if (!perr) {
        Type *ty = cx_declarator(sp.type, &d, 0);
        cx_out_names = 0;
        if (!perr && d.nm.kind == NM_CONV) ty = cx_with_ret(ty, d.nm.type);
        if (!perr && ty->kind == T_func && cx_same_fn(ty, f->type) && (cx_is_auto(ty->fret) || cx_is_auto(f->type->fret) || fn->autoret || cx_same(ty->fret, f->type->fret))) {
            cx_attrs_decl(&d);
            TokenKind k = peek();
            CxParam *p = fn->params, *q = d.params;
            for (; p && q; p = p->next, q = q->next) { p->name = q->name; p->type = q->type; p->tok = q->tok; }
            fn->packs = d.packs;
            fn->scope = cx_scope;
            fn->limit = limit;
            if (sp.sp & (SP_CONSTEXPR | SP_CONSTEVAL)) f->fl |= SF_CONSTEXPR | SF_INLINE;
            if (sp.sp & SP_INLINE) f->fl |= SF_INLINE;
            if (k == TOK_LBRACE || k == TOK_COLON || k == TOK_TRY) {
                fn->tokbody = P;
                fn->body = BODY_TOKENS;
                f->fl |= SF_DEFINED | SF_USERPROV;
                f->line = d.nm.tok->line; f->file = d.nm.tok->file;
                ok = 1;
            } else if (k == TOK_ASSIGN && peek_at(1) == TOK_DEFAULT) {
                f->fl |= SF_DEFAULTED | SF_DEFINED | SF_USERPROV;
                fn->body = BODY_SYNTH;
                cx_check_defaulted(f, cur());
                ok = !perr;
            }
        }
    }
    env_back(&e, trap != 0);
    return ok && !perr;
}
/* a function without a body so far: is there one?  1 = it is parsed */
int cx_tmpl_body(CxSym *f)
{
    CxFunc *fn = f->fn;
    int n, found = 0;
    const char *path[8];
    if (perr || (f->fl & (SF_DELETED | SF_PURE | SF_DEFINED))) return 0;
    if (cx_is_expl(f)) return 0;
    Tmpl *t = f->tmpl ? TM(f->tmpl) : 0;
    if (t && t->fdef) {
        Autos *sa = autos_now;
        autos_now = t->autos;
        found = take_def(f, t->fps, TA(f), 0, 0, t->fhome, t->fdef, t->flimit, 0);
        autos_now = sa;
    } else {
        CxClass *k = tmpl_class(fn->cls, &n, path);
        if (!k || n > 8 || TI(k)->expl) return 0;
        Out *one = 0;
        int cnt = 0;
        for (int pass = 0; pass < 2 && !found && !perr; pass++)
            for (Out *o = TI(k)->t->outs; o && !found && !perr; o = o->next) {
                if (o->cls || o->spec != TI(k)->spec || o->name != f->name || !path_same(o, n, path) || !o->ps2 != !t) continue;
                if (t && !heads_same(t->ps, TI(k)->spec ? TI(k)->spec->ps : TI(k)->t->ps, o->ps2, o->ps)) continue;
                if (pass && (cnt != 1 || o != one)) continue;
                one = o;
                if (!pass) cnt++;
                Autos *sa = autos_now;
                autos_now = o->au;
                found = take_def(f, o->ps, TI(k)->spec ? TI(k)->bind : TI(k)->a, o->ps2, t ? TA(f) : 0, o->home, o->decl, o->limit, !pass);
                autos_now = sa;
            }
        CxClass *q;
        for (int pass = 0; pass < 2 && !found && !perr && !t; pass++)
            for (Out *o = mid_next(k, n, path, f->name, 0, &q); o && !found && !perr; o = mid_next(k, n, path, f->name, o, &q)) {
                if (!pass) { cnt = one && one->mid ? cnt + 1 : 1; one = o; } else if (cnt != 1 || o != one) continue;
                found = take_def(f, o->ps, TI(q)->spec ? TI(q)->bind : TI(q)->a, o->ps2, TI(k)->a, o->home, o->decl, o->limit, !pass);
            }
    }
    if (!found || perr) return 0;
    if (fn->body == BODY_TOKENS) cx_parse_body(f);
    else if (fn->body == BODY_SYNTH) cx_synth_body(f);
    return !perr;
}
/* a static data member that is only declared in its class */
void cx_tmpl_var(CxSym *v)
{
    int n;
    const char *path[8];
    CxClass *c = v->scope && v->scope->kind == SC_CLASS && v->scope->sym ? v->scope->sym->cls : 0;
    if (!c || perr || (v->fl & (SF_DEFINED | SF_DEFINING)) || v->tmpl) return;
    CxClass *k = tmpl_class(c, &n, path);
    if (!k || n > 8 || TI(k)->expl) return;
    CxClass *kq = 0;
    Out *mo = mid_next(k, n, path, v->name, 0, &kq);
    for (Out *o = mo ? mo : TI(k)->t->outs; o; o = o->next) {
        if (o != mo && (o->cls || o->spec != TI(k)->spec || o->name != v->name || !path_same(o, n, path) || o->ps2)) continue;
        CxSpec sp;
        CxDecl d;
        Env e;
        env_save(&e);
        TArgs *ka = TI(k)->a;
        if (o == mo) k = kq;
        CxScope *sc = bind_scope(o->ps, TI(k)->spec ? TI(k)->bind : TI(k)->a, o->home);
        if (o == mo) bind_names(sc, o->ps2, ka, o->ps2->n);
        enter(sc, o->home, o->decl, o->limit);
        cx_out_names = sc;
        cx_trap = 0;
        cx_specs(&sp, SPW_NS);
        Type *ty = 0;
        if (!perr) ty = cx_declarator(sp.type, &d, 0);
        cx_out_names = 0;
        if (!perr && v->type->kind == T_array && !v->type->arr_len) v->type = ty;
        if (!perr && !v->init) { v->init = cx_var_init(v); }
        if (!perr) {
            v->fl |= SF_DEFINED;
            v->fl &= ~(uint32_t)SF_EXTERN;
            cx_finish_var(v, cx_tok_of(v));
        }
        env_back(&e, 0);
        if (!perr) cx_note_var(v);
        return;
    }
}

/* ------------------------------------------------------------------ */
/* variable templates, concepts */
static CxSym *inst_var(Tmpl *t, TArgs *a, Token *tk)
{
    TInst *in = inst_get(t, a);
    if (in->s) return in->s;
    if (!pick_spec(in, tk)) return 0;
    Spec *s = in->spec;
    CxSpec sp;
    CxDecl d;
    Env e;
    CxSym *v = 0;
    TParms *ps = s ? s->ps : t->ps;
    CxScope *home = s ? s->home : t->home;
    env_save(&e);
    enter(bind_scope(ps, s ? in->bind : a, home), home, s ? s->decl : t->decl, s ? s->limit : t->limit);
    cx_trap = 0;
    if (++depth > MAXDEPTH) cx_err(cur(), "templates are instantiated more than %d deep", MAXDEPTH);
    if (!perr && !cx_specs(&sp, cx_cls ? SPW_CLASS : SPW_NS) && !perr) cx_err(cur(), "expected a declaration, got '%k'", cur());
    if (!perr) {
        Type *ty = cx_declarator(sp.type, &d, 0);
        if (!perr) {
            if (sp.sp & SP_CONSTEXPR) ty = cx_addcv(ty, 1);
            cx_check_var_type(ty, d.nm.tok, t->sym->name);
        }
        if (!perr) {
            v = cx_new_sym(CS_VAR, t->sym->name, ty, d.nm.tok);
            v->scope = t->sym->scope;
            v->access = t->sym->access;
            v->tmpl = t->sym;
            v->targs = a;
            v->fl = SF_INLINE;
            if (sp.sp & SP_CONSTEXPR) v->fl |= SF_CONSTEXPR;
            if (sp.sp & SP_CONSTINIT) v->fl |= SF_CONSTINIT;
            if (sp.sp & SP_THREAD) v->fl |= SF_THREAD;
            if (home && home->kind == SC_CLASS) v->fl |= SF_STATIC;
            in->s = v;
            cx_attrs_decl(&d);
            if (!perr) v->init = cx_var_init(v);
            if (!perr) { v->fl |= SF_DEFINED; cx_finish_var(v, d.nm.tok); }
        }
    }
    depth--;
    env_back(&e, 0);
    if (perr) return 0;
    if (v) cx_note_var(v);
    return v;
}
/* the name of a variable template or concept with its arguments */
Node *cx_var_tmpl(CxSym *s, void *targs, CxName *n, Token *t)
{
    (void)n;
    s = cx_strip_using(s);
    if (!s || s->kind != CS_TMPL || !TM(s) || (TM(s)->kind != TK_VAR && TM(s)->kind != TK_CONCEPT)) return 0;
    Tmpl *tp = TM(s);
    if (!targs) { cx_err(t, "the template '%s' without its arguments", s->name); return cx_int(0, ty_int, t); }
    TArgs *a = all_args(tp->ps, (TArgs *)targs, tp->home, tp->limit, 0, t);
    if (!a) { if (!perr) cx_err(t, "the arguments of '%s' do not fit", s->name); return cx_int(0, ty_int, t); }
    if (tp->kind == TK_CONCEPT) return cx_int(concept_true(tp, a), ty_bool, t);
    CxSym *v = inst_var(tp, a, t);
    return v && !perr ? cx_var_ref(v, t) : cx_int(0, ty_int, t);
}
/* f<...>, v<...>: the arguments; P at '<' */
void *cx_tmpl_explicit(CxSet *s, Token *t)
{
    int any = 0;
    (void)t;
    for (int i = 0; i < s->n; i++) if (cx_strip_using(s->v[i])->kind == CS_TMPL) any = 1;
    if (!any) return 0;
    TArgs *a = args_new(0);
    int u = cx_uneval;
    if (!parse_args(a)) return 0;
    cx_uneval = u;
    return a;
}
