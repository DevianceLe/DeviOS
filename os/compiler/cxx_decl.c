/* cxx_decl.c -- C++ declarations: names, functions, variables, `auto', bindings, using, namespaces.  Their
 * specifiers and declarators are read in cxx_spec.c.  See cxx.h. */
#include "cxx_decl.h"

int   *cx_match;
int    cx_access;
Type  *cx_this_type;
Token *cx_loc_tok;
int    cx_loc_used;
CxSym *cx_loc_fn;
static int one_extern;          /* extern "C" without braces: a variable is only declared */

Token *cx_tok_of(CxSym *s)
{
    Node n;
    n.line = s->line; n.file = s->file;
    return cx_tok(&n);
}

/* ------------------------------------------------------------------ */
/* declaring names */
int is_tag(CxSym *s) { return s && (s->kind == CS_CLASS || s->kind == CS_ENUM); }
void cx_add(CxScope *in, CxSym *s, Token *t)
{
    CxBind *b = cx_bind(in, s->name);
    CxSym *r = cx_strip_using(s), *o = cx_strip_using(b->sym);
    if (!s->scope) s->scope = in;
    /* what belongs to a namespace (a function, 'extern', a using-declaration) may have the name of a parameter, as g++ has it */
    if (in->kind == SC_BLOCK)
        for (CxScope *u = in->up; u && (u->kind == SC_FUNC || u->head); u = u->up) {
            if (s->kind == CS_USING && u->head != 2) continue;
            CxBind *h = s->name ? cx_find_here(u, s->name) : 0;
            if (h && h->sym) { cx_err(t, u->kind == SC_FUNC ? "'%s' redeclares a parameter" : "redeclaration of '%s', a name of the condition or of the loop", s->name); return; }
            if (u->kind == SC_FUNC) break;
        }
    if (!b->sym) { b->sym = s; return; }
    if (r->kind == CS_FUNC || (r->kind == CS_TMPL && r->type)) {
        if (o->kind == CS_FUNC || (o->kind == CS_TMPL && o->type)) {
            /* in a class a member hides what a using-declaration brings in with the same parameters */
            int u = s->kind == CS_USING, cls = in->kind == SC_CLASS && r->kind == CS_FUNC;
            CxSym **pp = &b->sym;
            for (CxSym *e = *pp; e; e = *pp) {
                CxSym *x = cx_strip_using(e);
                if (cls && (e->kind == CS_USING) != u && x->kind == CS_FUNC && cx_same_fn(x->type, r->type) &&
                    (s->name != cx_n_conv || cx_same(x->type->fret, r->type->fret))) {
                    if (u) return;
                    *pp = e->next;
                } else pp = &e->next;
            }
            *pp = s;
            return;
        }
        if (is_tag(o) && !b->tag) { b->tag = b->sym; b->sym = s; return; }
    } else if (is_tag(r)) {
        if (o == r) return;
        if (!is_tag(o) && o->kind != CS_TYPEDEF && o->kind != CS_NS && !b->tag) { b->tag = s; return; }
        if (o->kind == CS_TYPEDEF && cx_same(o->type, r->type)) return;
    } else {
        /* typedef struct T { } T; : tag = sym, and nothing else can have the name */
        if (r->kind == CS_TYPEDEF && cx_sym_type(o) && cx_same(cx_sym_type(o), r->type)) { if (is_tag(o)) b->tag = b->sym; return; }
        if (o == r) return;
        if (is_tag(o) && !b->tag && r->kind != CS_TYPEDEF && r->kind != CS_NS) { b->tag = b->sym; b->sym = s; return; }
    }
    if (o->kind == r->kind) cx_err(t, "redeclaration of '%s'", s->name);
    else cx_err(t, "'%s' redeclared as a different kind of entity", s->name);
}

int cx_internal(CxScope *s)
{
    for (; s; s = s->up) if (s->kind == SC_NS && s->sym && s->sym->name == cx_n_anon) return 1;
    return 0;
}

/* a function of this name and these parameters in this scope */
CxSym *cx_find_fn(CxScope *in, const char *name, Type *t)
{
    CxBind *b = cx_find_here(in, name);
    for (CxSym *x = b ? b->sym : 0; x; x = x->next) {
        if (x->kind != CS_FUNC) continue;
        if (x->fn->what == FN_CONV && !cx_same(x->type->fret, t->fret)) continue;
        if (cx_same_fn(x->type, t)) return x;
    }
    return 0;
}

CxSym *cx_new_func(const char *name, Type *t, CxScope *in, Token *tok, int what)
{
    CxSym *f = cx_new_sym(CS_FUNC, name, t, tok);
    f->scope = in;
    f->fn = (CxFunc *)zalloc(sizeof(CxFunc));
    f->fn->what = what;
    f->fn->vslot = -1;
    f->fn->scope = in;
    if (in && in->kind == SC_CLASS) f->fn->cls = in->sym->cls;
    return f;
}

/* the default argument p of f, parsed as the initializer of the parameter */
void cx_parse_default(CxSym *f, CxParam *p)
{
    CxPos sv;
    if (p->defbusy) { cx_err(p->tok, "the default argument of a parameter uses itself"); return; }
    cx_save(&sv);
    p->defbusy = 1;
    P = p->deftok;
    cx_scope = p->defscope;
    cx_f = 0;
    cx_cls = f && f->fn->cls ? f->fn->cls : p->defscope->kind == SC_CLASS ? p->defscope->sym->cls : 0;
    cx_uneval = 0; cx_nogt = 0; cx_constctx = 0;
    if (f && f->fn->limit) cx_limit = f->fn->limit;
    int used = cx_loc_used;
    Token *t = cur();
    Node *n = cx_init_clause();
    if (!perr) n = n && NK(n) == N_cxlist ? cx_init(p->type, IN_COPYLIST, n, t) : cx_init(p->type, IN_COPY, n, t);
    if (!perr && peek() != TOK_COMMA && peek() != TOK_RPAR && peek() != TOK_GT) cx_err(cur(), "expected ',' or ')', got '%k'", cur());
    p->def = cx_loc_used == used ? n : 0;       /* __builtin_LINE() & co: parsed again for every call */
    p->defloc = n;
    p->defbusy = 0;
    int e = perr;
    cx_restore(&sv);
    if (e) perr = 1;
}

static void take_params(CxFunc *fn, CxDecl *d, Type *t, Token *tok)
{
    fn->params = d->params;
    fn->packs = d->packs;
    fn->nparams = d->nparams;
    if (d->params || d->is_func) return;
    /* declared with a typedef for the function type: only the types are known */
    CxParam *tail = 0;
    for (Node *a = t->fparams; a; a = a->next) {
        CxParam *p = (CxParam *)zalloc(sizeof(CxParam));
        p->type = a->type; p->tok = tok;
        if (tail) tail->next = p; else fn->params = p;
        tail = p;
        fn->nparams++;
    }
}
static void count_req(CxFunc *fn, Token *tok)
{
    int i = 0, seen = 0;
    fn->nreq = 0;
    for (CxParam *p = fn->params; p; p = p->next) {
        i++;
        if (!p->deftok && !p->def) {
            if (seen) { cx_err(tok, "a default argument is missing for parameter %d", i); return; }
            fn->nreq = i;
        } else seen = 1;
    }
}

void cx_take_params(CxFunc *fn, CxDecl *d, Type *t, Token *tok) { take_params(fn, d, t, tok); count_req(fn, tok); }

/* an operator function has as many operands as the operator */
static int op_args(int op, CxDecl *d, Type *t, int member, int isstatic, Token *tok)
{
    int n = d->nparams + (member != 0), lo = 2, hi = 2;
    if (op == TOK_NEW || op == TOK_DELETE || op == TOK_TYPEID || op == TOK_THROW) return 1;
    if (isstatic && (op != TOK_LPAR && op != TOK_LBRACK)) { cx_err(tok, "'%s' cannot be static", cx_opname(op)); return 0; }
    if (op == TOK_LPAR) return 1;
    for (CxParam *p = d->params; p; p = p->next) if (p->deftok) { cx_err(tok, "'%s' cannot have default arguments", cx_opname(op)); return 0; }
    if (op == TOK_BANG || op == TOK_TILDE || op == TOK_ARROW) lo = hi = 1;
    if (op == TOK_PLUS || op == TOK_MINUS || op == TOK_STAR || op == TOK_AMP || op == TOK_INC || op == TOK_DEC) lo = 1;
    if (n < lo || n > hi || t->fvariadic) { cx_err(tok, "'%s' takes %d operand%s, not %d", cx_opname(op), n < lo ? lo : hi, (n < lo ? lo : hi) == 1 ? "" : "s", n); return 0; }
    if ((op == TOK_INC || op == TOK_DEC) && n == 2) {
        CxParam *p = member ? d->params : d->params->next;
        if (!cx_same_uq(p->type, ty_int)) { cx_err(tok, "the second operand of the postfix '%s' is an 'int'", cx_opname(op)); return 0; }
    }
    return 1;
}

/* a function declared here cannot have the parameters of one that a using-declaration brings, and the other way round */
static int clash(CxScope *in, const char *name, CxSym *f, Type *t, int by_using, Token *tok)
{
    CxBind *b = cx_find_here(in, name);
    for (CxSym *x = b ? b->sym : 0; x; x = x->next) {
        CxSym *y = cx_strip_using(x);
        if ((x->kind == CS_USING && !(x->fl & (SF_LOCAL | SF_EXTC))) == by_using || y == f || y->kind != CS_FUNC || (x->fl & SF_HIDDEN) || !cx_same_fn(y->type, t)) continue;
        cx_err(tok, "'%s' conflicts with '%y', which was declared with the same parameters", name, y);
        return 1;
    }
    return 0;
}
/* what has C linkage is one thing, whichever namespaces declare it */
static CxSym *c_twin(const char *name, int kind)
{
    CxBind *b = cx_find_here(cx_cnames, name);
    return b && b->sym && b->sym->kind == kind ? b->sym : 0;
}
static void c_note(CxSym *s)
{
    if ((s->fl & (SF_EXTC | SF_STATIC)) != SF_EXTC) return;
    CxBind *b = cx_bind(cx_cnames, s->name);
    if (!b->sym) b->sym = s;
}
static void c_also(CxScope *in, CxSym *s, Token *tok)
{
    CxBind *b = cx_find_here(in, s->name);
    for (CxSym *x = b ? b->sym : 0; x; x = x->next) if (cx_strip_using(x) == s) return;
    CxSym *u = cx_new_sym(CS_USING, s->name, 0, tok);
    u->under = s;
    u->fl = SF_EXTC;
    cx_add(in, u, tok);
}

/* friendly: 1 a friend, 2 declared in a block: the namespace has it, but nobody else sees it there,
 * 3 made from a template: not looked for and not added to the scope */
CxSym *cx_declare_func(CxSpec *s, CxDecl *d, Type *t, CxScope *in, int friendly)
{
    Token *tok = d->nm.tok;
    CxClass *cls = in->kind == SC_CLASS ? in->sym->cls : 0;
    const char *name = d->nm.name;
    int what = FN_PLAIN;
    uint32_t fl = 0;
    if (d->nm.kind == NM_CTOR) { what = FN_CTOR; name = cx_n_ctor; }
    else if (d->nm.kind == NM_DTOR) { what = FN_DTOR; name = cx_n_dtor; }
    else if (d->nm.kind == NM_CONV) { what = FN_CONV; name = cx_n_conv; }
    if (what && !cls) { cx_err(tok, "'%k' outside its class", tok); return 0; }
    if (s->sp & (SP_MUTABLE | SP_THREAD | SP_REGISTER | SP_CONSTINIT)) { cx_err(tok, "a storage class that a function cannot have"); return 0; }
    if (s->sp & SP_INLINE) fl |= SF_INLINE;
    if (s->sp & SP_CONSTEXPR) fl |= SF_INLINE | SF_CONSTEXPR;
    if (s->sp & SP_CONSTEVAL) fl |= SF_INLINE | SF_CONSTEXPR | SF_CONSTEVAL;
    if (s->sp & SP_EXPLICIT) fl |= SF_EXPLICIT;
    if (s->sp & SP_VIRTUAL) fl |= SF_VIRTUAL;
    if (s->sp & SP_STATIC) fl |= SF_STATIC;
    if (s->attr.weak || d->at.weak) fl |= SF_WEAK;
    if (s->attr.used || d->at.used) fl |= SF_USED;
    if (s->nodiscard) fl |= SF_NODISCARD;
    if (s->noreturn || d->noreturn) fl |= SF_NORETURN;
    fl |= d->virt;
    if (cx_langc && !cls) fl |= SF_EXTC;
    if (cls && (d->nm.op == TOK_NEW || d->nm.op == TOK_DELETE || d->nm.op == TOK_TYPEID || d->nm.op == TOK_THROW) && d->nm.kind == NM_OPER) fl |= SF_STATIC;
    if (t->fret->kind == T_func || t->fret->kind == T_array) { cx_err(tok, "a function cannot return a function or an array"); return 0; }
    if ((t->fq & (FQ_CONST | FQ_VOLATILE | FQ_LREF | FQ_RREF)) && (!cls || (fl & SF_STATIC) || what == FN_CTOR || what == FN_DTOR))
        { cx_err(tok, "'%s' cannot have a cv- or ref-qualifier", tok->text ? tok->text : "the function"); return 0; }
    if (what == FN_DTOR && d->nparams) { cx_err(tok, "a destructor has no parameters"); return 0; }
    if (what == FN_CONV && d->nparams) { cx_err(tok, "a conversion function has no parameters"); return 0; }
    if (!cls && d->nm.kind == NM_OPER) {
        /* an operator function needs a class or enum among its parameters */
        int op = d->nm.op, ok = op == TOK_NEW || op == TOK_DELETE || op == TOK_TYPEID || op == TOK_THROW;
        for (CxParam *p = d->params; p; p = p->next) { Type *q = cx_noref(p->type); if (cx_is_class(q) || cx_is_enum(q)) ok = 1; }
        if (!ok) { cx_err(tok, "an overloaded operator needs a parameter of class or enumeration type"); return 0; }
        if (op == TOK_ASSIGN || op == TOK_LPAR || op == TOK_LBRACK || op == TOK_ARROW) { cx_err(tok, "'%s' must be a member function", cx_opname(op)); return 0; }
    }
    if (d->nm.kind == NM_OPER && d->nm.op && !op_args(d->nm.op, d, t, cls != 0, cls != 0 && (s->sp & SP_STATIC) != 0, tok)) return 0;
    if (what == FN_DTOR && !d->noex && !d->toknoex) t->fq |= FQ_NOEXCEPT;      /* unless a member's or base's throws: cx_class_special() */
    if (d->nm.kind == NM_OPER && (d->nm.op == TOK_DELETE || d->nm.op == TOK_THROW)) t->fq |= FQ_NOEXCEPT;
    CxSym *prev = 0;
    if ((cx_expl || (friendly == 1 && d->nm.targs)) && friendly != 3) {
        /* template<> void f<int>(int); friend void f<>(int); */
        CxSym *g = cx_find_fn(in, name, t);
        if (g && cls && cls->sym->tmpl && !d->nm.targs) { if (g->fn->body == BODY_DONE) { cx_err(tok, "'%y' was used before this specialization", g); return 0; } cx_mark_expl(g); }
        else {
            prev = cx_tmpl_spec_func(d, t, in, friendly);
            if (perr || !prev) { cx_err(tok, "no template '%s' matches this declaration", name); return 0; }
            if (friendly) return prev;
            prev->fl |= fl & ~(uint32_t)(SF_STATIC | SF_EXTC);
            if (d->is_func) { prev->fn->params = d->params; prev->fn->packs = d->packs; }
            prev->type = t;
            prev->fn->autoret = cx_is_auto(t->fret);
            cx_expl = 0;
            return prev;
        }
        cx_expl = 0;
    }
    if (friendly != 3) for (CxBind *b = cx_find_here(in, name); b; b = 0)
        for (CxSym *y = b->sym; y; y = y->next) {
            CxSym *x = y->kind == CS_USING && (y->fl & SF_EXTC) ? y->under : y;
            if (x->kind != CS_FUNC) continue;
            if (what == FN_CONV && !cx_same(x->type->fret, t->fret)) continue;
            if ((d->tokreq || x->fn->tokreq) && !cx_req_same(x->fn->tokreq, d->tokreq, d->reqend)) continue;
            if (cx_same_fn(x->type, t)) { prev = x; break; }
            if ((fl & SF_EXTC) && (x->fl & SF_EXTC)) { cx_err(tok, "'%s' with C linkage was declared with other parameters", name); return 0; }
        }
    int twin = 0;
    if (!prev && friendly != 1 && friendly != 3 && !cls && (fl & (SF_EXTC | SF_STATIC)) == SF_EXTC && (prev = c_twin(name, CS_FUNC)) != 0) {
        if (!cx_same_fn(prev->type, t)) { cx_err(tok, "'%s' with C linkage was declared with other parameters", name); return 0; }
        twin = 1;
    }
    if (!cls && friendly != 3 && clash(in, name, prev, t, 0, tok)) return 0;
    if (prev && (fl & SF_EXTC) && !(prev->fl & (SF_EXTC | SF_STATIC)) && !(fl & SF_STATIC)) { cx_err(tok, "'%s' was declared without 'extern \"C\"'", name); return 0; }
    if (cls && !cls->defining && !prev && friendly != 3) {
        if (cx_find_here(in, name)) cx_err(tok, "no declaration in '%y' matches '%s' with these parameters", cls->sym, tok->text ? tok->text : name);
        else cx_err(tok, "'%y' has no member function '%s'", cls->sym, what == FN_CTOR || what == FN_DTOR ? cls->sym->name : name);
        return 0;
    }
    if (prev) {
        if (cls && cls->defining && !friendly && !(prev->fl & SF_IMPLICIT)) { cx_err(tok, "'%y' cannot be overloaded with itself", prev); return 0; }
        if (!cx_same(prev->type->fret, t->fret)) {
            if (!cx_is_auto(prev->type->fret) && !(cx_is_auto(t->fret) && prev->fn->autoret)) { cx_err(tok, "'%y' was declared with another return type", prev); return 0; }
            if (!cx_is_auto(t->fret)) { cx_err(tok, "'%y' was declared with a deduced return type", prev); return 0; }
        }
        /* none now is right behind a 'noexcept', as g++ has it; C's headers do not agree with each other */
        int isne = (t->fq & FQ_NOEXCEPT) != 0, wasne = (prev->type->fq & FQ_NOEXCEPT) != 0, says = d->noex != 0 || d->toknoex != 0;
        if (what == FN_DTOR && !says && prev->fn->noexspec && !wasne && cx_dtor_implicit_nothrow(cls)) says = 1;
        if (isne != wasne && !prev->fn->toknoex && !d->toknoex && !((prev->fl | fl) & SF_EXTC) && (says || (isne && what != FN_DTOR))) {
            cx_err(tok, "'%y' was declared with a different exception specifier", prev);
            return 0;
        }
        CxParam *p = prev->fn->params, *q = d->params;
        for (; p && q; p = p->next, q = q->next) {
            if (q->deftok) {
                if (p->deftok) { cx_err(q->tok, "the default argument of a parameter was given before"); return 0; }
                p->deftok = q->deftok; p->defscope = q->defscope;
            }
        }
        if (cls && !cls->defining && (s->sp & (SP_STATIC | SP_VIRTUAL | SP_EXPLICIT))) { cx_err(tok, "'static', 'virtual' and 'explicit' belong in the class only"); return 0; }
        if ((fl & SF_STATIC) && !cls && !(prev->fl & SF_STATIC)) { cx_err(tok, "'%y' was declared 'extern' and later 'static'", prev); return 0; }
        prev->fl |= fl & ~(uint32_t)(SF_STATIC | SF_EXTC);
        if (!friendly) { if (twin) c_also(in, prev, tok); else prev->fl &= ~(uint32_t)SF_HIDDEN; }
        count_req(prev->fn, tok);
    } else {
        CxSym *f = cx_new_func(name, t, in, tok, what);
        f->fl = fl | (friendly && friendly != 3 ? SF_HIDDEN : 0);
        f->fn->autoret = cx_is_auto(t->fret);
        f->access = cls ? (uint8_t)cx_access : 0;
        take_params(f->fn, d, t, tok);
        f->fn->toknoex = d->toknoex;
        if (d->tokreq) { f->fn->tokreq = d->tokreq; f->fn->reqscope = cx_param_scope(d); }
        f->fn->noexspec = d->noex != 0 || d->toknoex != 0;
        if (d->nm.kind == NM_OPER) f->fn->op = d->nm.op;
        count_req(f->fn, tok);
        if (friendly == 3) return perr ? 0 : f;
        cx_add(in, f, tok);
        if (!cls) c_note(f);
        prev = f;
    }
    if (perr) return 0;
    if (s->attr.section || d->at.section) prev->section = s->attr.section ? s->attr.section : d->at.section;
    if (s->attr.alias || d->at.alias) prev->alias = s->attr.alias ? s->attr.alias : d->at.alias;
    if (s->attr.vis || d->at.vis) prev->vis = s->attr.vis ? s->attr.vis : d->at.vis;
    if (s->attr.aligned > prev->align) prev->align = s->attr.aligned;
    if (!(cls && cls->defining) && !(friendly && cx_cls && cx_cls->defining))
        for (CxParam *p = prev->fn->params; p; p = p->next)
            if (p->deftok && !p->def && !p->defloc) { cx_parse_default(prev, p); if (perr) return 0; }
    return prev;
}

/* at a function's body, '=' or the ';' (nothing to do).  later: in a class, the
 * body is parsed when the class is complete.  1 = the declaration ends here */
int cx_define_func(CxSym *f, CxDecl *d, int later)
{
    CxFunc *fn = f->fn;
    Token *t = cur();
    TokenKind k = peek();
    if (k == TOK_ASSIGN) {
        TokenKind k1 = peek_at(1);
        if (k1 == TOK_DEFAULT || k1 == TOK_DELETE) {
            P += 2;
            if (fn->body != BODY_NONE || (f->fl & (SF_DEFINED | SF_DELETED))) { cx_err(t, "redefinition of '%y'", f); return 1; }
            if (k1 == TOK_DELETE) f->fl |= SF_DELETED | SF_INLINE | SF_DEFINED;
            else {
                f->fl |= SF_DEFAULTED | SF_DEFINED;
                if (later) f->fl |= SF_INLINE; else f->fl |= SF_USERPROV;
                fn->body = BODY_SYNTH;
                if (!later && fn->cls) { cx_check_defaulted(f, t); if (!perr) cx_note_fn(f); }
            }
            expect(TOK_SEMI, ";");
            return 1;
        }
        if (k1 == TOK_INTLIT && T[P + 1].ival64 == 0 && peek_at(2) == TOK_SEMI) {
            P += 3;
            if (!later) { cx_err(t, "a pure specifier outside the class"); return 1; }
            f->fl |= SF_PURE;
            return 1;
        }
        cx_err(t, "expected 'default', 'delete' or 0 after '='");
        return 1;
    }
    if (k != TOK_LBRACE && k != TOK_COLON && k != TOK_TRY) return 0;
    if (fn->body != BODY_NONE || (f->fl & SF_DEFINED)) { cx_err(t, "redefinition of '%y'", f); return 1; }
    if (k == TOK_COLON && fn->what != FN_CTOR) { cx_err(t, "only constructors have member initializers"); return 1; }
    /* the names the parameters have here */
    CxParam *p = fn->params, *q = d->params;
    for (; p && q; p = p->next, q = q->next) { p->name = q->name; p->type = q->type; p->tok = q->tok; }
    fn->packs = d->packs;
    f->line = d->nm.tok->line; f->file = d->nm.tok->file;
    f->fl |= SF_DEFINED | SF_USERPROV;
    fn->scope = cx_scope;
    fn->tokbody = P;
    fn->body = BODY_TOKENS;
    if (later) { f->fl |= SF_INLINE; cx_skip_body(); return 1; }
    CxPos sv;
    cx_save(&sv);
    cx_parse_body(f);
    int e = P;
    if (perr) return 1;
    cx_restore(&sv);
    P = e;
    cx_note_fn(f);
    return 1;
}

/* ------------------------------------------------------------------ */
/* auto */
Type *cx_subst_auto(Type *t, Type *u)
{
    if (!cx_is_auto(t)) return t;
    if (t->cx == CX_AUTO || t->cx == CX_DAUTO) return cx_addcv(u, cx_cv(t));
    if (cx_is_ref(t)) return cx_ref(cx_subst_auto(t->ptr_to, u), t->cx == CX_RREF);
    Type *n = (Type *)heap_alloc(sizeof(Type));
    *n = *t;
    if (t->kind == T_ptr || t->cx == CX_MEMPTR || t->cx == CX_MEMFN) n->ptr_to = cx_subst_auto(t->ptr_to, u);
    else if (t->kind == T_array) n->elem = cx_subst_auto(t->elem, u);
    else if (t->kind == T_func) n->fret = cx_subst_auto(t->fret, u);
    return n;
}
/* what auto stands for in p so that it matches a; 0 = nothing */
static Type *match_auto(Type *p, Type *a)
{
    if (p->cx == CX_AUTO) {
        int cv = cx_cv(a) & ~cx_cv(p);
        return cx_setcv(a, cv);
    }
    if (p->kind != a->kind || p->cx != a->cx) return 0;
    if (p->kind == T_ptr || p->cx == CX_MEMPTR || p->cx == CX_MEMFN) return match_auto(p->ptr_to, a->ptr_to);
    if (p->kind == T_array) return match_auto(p->elem, a->elem);
    if (p->kind == T_func) return match_auto(p->fret, a->fret);
    return 0;
}
/* the type the placeholder type pat gets from an initializer; list: 1 = T x{e}, 2 = T x = {...} */
static Type *auto_from(Type *pat, Node *n, Token *t, int list)
{
    if (NK(n) == N_cxlist) {
        if (list == 1 && n->ival == 1 && NK(n->params) != N_cxlist) n = n->params;
        else if (list == 1) { cx_err(t, "deducing 'auto' from a list needs exactly one element"); return ty_int; }
        else return cx_auto_list(pat, n, t);
    }
    if (pat->cx == CX_DAUTO) {
        if (n->kind == N_ident || n->kind == N_member || n->kind == N_deref) {
            if (n->cs && !(n->cxf & CXF_PAREN) && (n->cs->kind == CS_VAR || n->cs->kind == CS_FIELD)) return n->cs->type;
        }
        if (n->cat == CAT_LV) return cx_ref(n->type, 0);
        if (n->cat == CAT_XV) return cx_ref(n->type, 1);
        return n->type;
    }
    Type *p = pat, *a, *u;
    if (NK(n) == N_cxover) {
        n = cx_only_fn(n);
        CxSet *s = NSET(n);
        if (s->n != 1 || cx_strip_using(s->v[0])->kind != CS_FUNC) { cx_err(t, "cannot deduce 'auto' from an overloaded function"); return ty_int; }
        n = n->op ? cx_rvalue(n) : cx_fn_ref(cx_strip_using(s->v[0]), t);
        if (perr) return ty_int;
    }
    if (cx_is_ref(p)) {
        a = n->type;
        if (p->cx == CX_RREF && p->ptr_to->cx == CX_AUTO && !cx_cv(p->ptr_to) && n->cat == CAT_LV) return cx_ref(a, 0);
        if (a->kind == T_void) { cx_err(t, "a reference to 'void'"); return ty_int; }
        p = p->ptr_to;
        u = match_auto(p, a);
        if (!u) { cx_err(t, "cannot deduce '%t' from '%t'", pat, a); return ty_int; }
        return cx_subst_auto(pat, u);
    }
    a = decay(cx_setcv(n->type, n->type->kind == T_array ? cx_cv(n->type) : 0));
    if (n->type->kind == T_void) { cx_err(t, "a variable cannot have type 'void'"); return ty_int; }
    u = match_auto(p, a);
    if (!u) { cx_err(t, "cannot deduce '%t' from '%t'", pat, a); return ty_int; }
    return cx_subst_auto(pat, u);
}
Type *cx_auto_from(Type *pat, Node *n, Token *t, int list)
{
    Type *r = auto_from(pat, n, t, list), *p = pat, *u = r;
    if (cc_cxx < 20 || perr) return r;
    /* C auto x = ... */
    while (p && u && p->cx != CX_AUTO && p->cx != CX_DAUTO) {
        if (p->kind == T_array) { p = p->elem; u = u->elem; }
        else if (p->kind == T_func) { p = p->fret; u = u->fret; }
        else { p = p->ptr_to; u = u->ptr_to; }
    }
    if (p && u && !cx_auto_fits(p, p->cx == CX_AUTO ? cx_setcv(u, cx_cv(u) & ~cx_cv(p)) : u) && !perr) cx_err(t, "'%t' does not satisfy the constraint of 'auto'", u);
    return r;
}

/* ------------------------------------------------------------------ */
/* variables */
void cx_check_var_type(Type *t, Token *tok, const char *name)
{
    Type *e = t;
    while (e->kind == T_array) e = e->elem;
    if (e->kind == T_void) cx_err(tok, "'%s' is declared 'void'", name);
    else if (cx_is_class(e) && e->strct->complete && cx_class_of(e)->is_abstract) cx_err(tok, "'%s' cannot have the abstract type '%t'", name, e);
}

CxSym *cx_declare_var(CxSpec *s, CxDecl *d, Type *t, CxScope *in)
{
    Token *tok = d->nm.tok;
    CxClass *cls = in->kind == SC_CLASS ? in->sym->cls : 0;
    const char *name = d->nm.name;
    int block = in->kind == SC_BLOCK || in->kind == SC_FUNC;
    uint32_t fl = 0;
    if (d->nm.kind != NM_ID) { cx_err(tok, "'%k' must be a function", tok); return 0; }
    if (s->sp & (SP_VIRTUAL | SP_EXPLICIT)) { cx_err(tok, "'%s' is not a function", name); return 0; }
    if ((s->sp & SP_MUTABLE) && !cls) { cx_err(tok, "'mutable' outside a class"); return 0; }
    if (s->sp & SP_CONSTEVAL) { cx_err(tok, "a variable cannot be 'consteval'"); return 0; }
    if (s->sp & SP_CONSTEXPR) { fl |= SF_CONSTEXPR; t = cx_addcv(t, 1); }
    if (s->sp & SP_CONSTINIT) fl |= SF_CONSTINIT;
    if (s->sp & SP_INLINE) fl |= SF_INLINE;
    if (s->sp & SP_THREAD) fl |= SF_THREAD;
    if (s->sp & SP_STATIC) fl |= SF_STATIC;
    if (cls && (s->sp & SP_CONSTEXPR) && cls->defining) fl |= SF_INLINE;
    int ext = (s->sp & SP_EXTERN) || (one_extern && !block && !cls);
    if (ext) fl |= SF_EXTERN;
    if (cx_langc && !cls && !block) fl |= SF_EXTC;
    if (block && (fl & SF_INLINE)) { cx_err(tok, "a variable in a block cannot be 'inline'"); return 0; }
    cx_check_var_type(t, tok, name);
    if (perr) return 0;
    CxSym *v = 0;
    CxScope *home = in;
    int twin = 0;
    if (block) {
        if (ext) { home = cx_ns_of(in); if (cx_langc) fl |= SF_EXTC; }
        else if (s->sp & (SP_STATIC | SP_THREAD)) fl |= SF_STATIC;
        else fl = (fl & ~(uint32_t)SF_STATIC) | SF_LOCAL;
    }
    if (!block || ext) {
        CxBind *b = cx_find_here(home, name);
        if (b && b->sym && b->sym->kind == CS_VAR) v = b->sym;
        if (b && b->sym && b->sym->kind == CS_USING && (b->sym->fl & SF_EXTC) && b->sym->under->kind == CS_VAR) v = b->sym->under;
        if (b && b->sym && !v && (!is_tag(cx_strip_using(b->sym)) || b->tag)) { cx_err(tok, "'%s' redeclared as a different kind of entity", name); return 0; }
        if (cls && !cls->defining && !v) { cx_err(tok, "'%y' has no static member '%s'", cls->sym, name); return 0; }
        if (cls && cls->defining && v) { cx_err(tok, "redeclaration of '%s'", name); return 0; }
        if (!v && (fl & (SF_EXTC | SF_STATIC)) == SF_EXTC && (ext || !(cx_cv(t) & 1)) && (v = c_twin(name, CS_VAR)) != 0) twin = 1;
        if (v && (fl & SF_EXTC) && !(v->fl & (SF_EXTC | SF_STATIC)) && !(fl & SF_STATIC)) { cx_err(tok, "'%s' was declared without 'extern \"C\"'", name); return 0; }
    }
    if (v) {
        if (!cx_same(v->type, t)) {
            if (v->type->kind == T_array && t->kind == T_array && cx_same(v->type->elem, t->elem) && (!v->type->arr_len || !t->arr_len)) {
                if (t->arr_len) v->type = t;
            } else if (!cx_is_auto(t)) { cx_err(tok, "'%s' was declared with the type '%t'", name, v->type); return 0; }
        }
        if ((fl & SF_STATIC) && !cls && !(v->fl & SF_STATIC)) { cx_err(tok, "'%s' was declared 'extern' and later 'static'", name); return 0; }
        if (!ext && (v->fl & SF_DEFINED) && !((v->fl & SF_INLINE) && cls)) { cx_err(tok, "redefinition of '%s'", name); return 0; }
        if (!(v->fl & SF_THREAD) != !(fl & SF_THREAD) && !cls) { cx_err(tok, "'%s' was declared %s", name, v->fl & SF_THREAD ? "'thread_local'" : "without 'thread_local'"); return 0; }
        if (ext) fl |= v->fl & SF_EXTERN;
        v->fl = (v->fl & ~(uint32_t)SF_EXTERN) | (fl & (SF_INLINE | SF_CONSTINIT | SF_CONSTEXPR)) | (ext && !(v->fl & SF_DEFINED) ? SF_EXTERN : 0);
        if (!block) { if (twin) { c_also(home, v, tok); if (perr) return 0; } else v->fl &= ~(uint32_t)SF_HIDDEN; }
        v->line = tok->line; v->file = tok->file;
    } else {
        v = cx_new_sym(CS_VAR, name, t, tok);
        v->scope = home;
        if (!block && !cls && !ext && !(fl & SF_INLINE) && (cx_cv(t) & 1) && !(cx_cv(t) & 2) && !cx_is_ref(t)) fl |= SF_STATIC;
        v->fl = fl;
        v->access = cls ? (uint8_t)cx_access : 0;
        if (block && ext) {
            v->fl |= SF_HIDDEN;
            cx_add(home, v, tok);
        } else cx_add(in, v, tok);
        if (perr) return 0;
        if (!cls && (!block || ext)) c_note(v);
        if (block && !ext) {
            v->infn = cx_f ? cx_f->fn : 0;
        }
    }
    if (block && ext) {
        CxSym *u = cx_new_sym(CS_USING, name, 0, tok);
        u->under = v;
        u->scope = in;
        u->fl = SF_LOCAL;
        cx_add(in, u, tok);
        if (perr) return 0;
        if (!(v->fl & SF_DEFINED)) v->fl |= SF_EXTERN;
    }
    uint32_t al = s->attr.aligned > d->at.aligned ? s->attr.aligned : d->at.aligned;
    if (al > v->align) v->align = al;
    if (s->attr.section || d->at.section) v->section = s->attr.section ? s->attr.section : d->at.section;
    if (s->attr.alias || d->at.alias) v->alias = s->attr.alias ? s->attr.alias : d->at.alias;
    if (s->attr.vis || d->at.vis) v->vis = s->attr.vis ? s->attr.vis : d->at.vis;
    if (s->attr.weak || d->at.weak) v->fl |= SF_WEAK;
    if (s->attr.used || d->at.used) v->fl |= SF_USED;
    return v;
}

/* an initializer, at = ( { or nothing: how (IN_*) and its expression, list or arguments */
int cx_parse_init(Node **n, Token **t)
{
    CxClass *sc = cx_cls;
    int how = IN_DEFAULT;
    *n = 0;
    *t = cur();
    switch (peek()) {
    case TOK_ASSIGN:
        P++;
        *t = cur();
        *n = cx_init_clause();
        how = *n && NK(*n) == N_cxlist ? IN_COPYLIST : IN_COPY;
        break;
    case TOK_LBRACE: *n = cx_braced(); how = IN_LIST; break;
    case TOK_LPAR:
        P++;
        *n = cx_args(TOK_RPAR);
        how = IN_DIRECT;
        if (!perr && !*n) {
            if (T[P - 2].kind == TOK_ELLIPSIS && cx_in_instance()) how = IN_VALUE;         /* an empty pack */
            else cx_err(*t, "expected an expression");
        }
        break;
    default: break;
    }
    cx_cls = sc;
    return how;
}
/* what initializes v: a prvalue of its type, the address for a reference, 0 for nothing to do */
Node *cx_init_var(CxSym *v, int how, Node *n, Token *t)
{
    if (perr) return 0;
    if (v->type->cx == CX_AUTO && v->type->cs) {
        v->type = cx_ctad(v->type, how, n, t);
        if (perr) return 0;
        cx_check_var_type(v->type, t, v->name);
        if (perr) return 0;
    }
    if (cx_is_auto(v->type)) {
        if (how == IN_DEFAULT) { cx_err(t, "the declaration of '%s' with 'auto' has no initializer", v->name); return 0; }
        if (how == IN_VALUE || (how == IN_DIRECT && n->next)) { cx_err(t, "'auto' needs one initializer"); return 0; }
        Type *ty = cx_auto_from(v->type, n, t, how == IN_LIST ? 1 : how == IN_COPYLIST ? 2 : 0);
        if (perr) return 0;
        v->type = ty;
        cx_check_var_type(ty, t, v->name);
        if (perr) return 0;
        if (how == IN_LIST) { how = IN_DIRECT; n = n->params; }
    }
    v->fl &= ~(uint32_t)SF_DEFINING;
    if (how == IN_DEFAULT) {
        if (cx_is_ref(v->type)) { cx_err(t, "'%s' is a reference without an initializer", v->name); return 0; }
        Type *e = v->type;
        while (e->kind == T_array) e = e->elem;
        if (v->type->kind == T_array && !v->type->arr_len && !v->type->align) { cx_err(t, "the size of the array '%s' is not known", v->name); return 0; }
        if (!cx_need_complete(e, t)) return 0;
        if (((cx_cv(e) & 1) || (v->fl & SF_CONSTEXPR)) && !cx_is_class(e)) { cx_err(t, "'%s' is 'const' but has no initializer", v->name); return 0; }
    } else if (v->type->kind != T_array && !cx_is_ref(v->type) && !cx_need_complete(v->type, t)) return 0;
    Node *r = cx_init(v->type, how, n, t);
    if (perr) return 0;
    if (r && v->type->kind == T_array && !v->type->arr_len && r->type->kind == T_array) v->type = r->type;
    return r;
}
Node *cx_var_init(CxSym *v)
{
    Node *n;
    Token *t;
    v->fl |= SF_DEFINING;
    int how = cx_parse_init(&n, &t);
    if (how == IN_DEFAULT) t = cx_tok_of(v);
    return cx_init_var(v, how, n, t);
}

/* after its initializer: what has to be constant is */
void cx_finish_var(CxSym *v, Token *t)
{
    if (perr) return;
    if (v->fl & (SF_CONSTEXPR | SF_CONSTINIT)) {
        if ((v->fl & SF_CONSTEXPR) && !cx_literal_type(v->type)) { cx_err(t, "the type '%t' of the constexpr variable '%s' is not literal", v->type, v->name); return; }
        if (!cx_eval_var(v)) {
            const char *why = cx_eval_why();
            if (why) cx_err(t, "the initializer of '%s' is not a constant expression: %s", v->name, why);
            else cx_err(t, "the initializer of '%s' is not a constant expression", v->name);
        }
    }
}

/* ------------------------------------------------------------------ */
/* auto [a, b, c] = e.  range: for (auto [a, b] : r), the element */
Node *cx_bindings(CxSpec *sp, Type *ty, Node *range)
{
    Token *t = cur(), *names[128];
    int n = 0;
    if (accept(TOK_AMP)) ty = cx_ref(ty, 0);
    else if (accept(TOK_LAND)) ty = cx_ref(ty, 1);
    expect(TOK_LBRACK, "[");
    while (!perr && peek() == TOK_IDENT) {
        if (n >= 128) { cx_err(cur(), "too many structured bindings"); return 0; }
        names[n++] = cur();
        P++;
        cx_attrs(0);
        if (!accept(TOK_COMMA)) break;
    }
    expect(TOK_RBRACK, "]");
    if (perr) return 0;
    if (cx_bare(ty)->cx != CX_AUTO) { cx_err(t, "a structured binding needs the type 'auto'"); return 0; }
    if (sp->sp & SP_CONSTEXPR) { cx_err(t, "a structured binding cannot be 'constexpr'"); return 0; }
    /* the hidden variable */
    CxSym *e = cx_new_sym(CS_VAR, 0, ty, t);
    int block = cx_scope->kind != SC_NS;
    e->fl = block ? (sp->sp & (SP_STATIC | SP_THREAD) ? SF_STATIC : SF_LOCAL) : sp->sp & SP_STATIC ? SF_STATIC : 0;
    if (sp->sp & SP_THREAD) e->fl |= SF_THREAD;
    e->scope = cx_scope;
    e->infn = block && cx_f ? cx_f->fn : 0;
    if (n == 0) { cx_err(t, "an empty structured binding"); return 0; }
    {
        /* its name says which bindings it stands for: "[a,b]" (cxx_mangle.c) */
        char b[1200];
        uint32_t bn = 0;
        b[bn++] = '[';
        for (int i = 0; i < n; i++) {
            if (i) b[bn++] = ',';
            for (const char *c = names[i]->text; *c && bn < sizeof b - 3; c++) b[bn++] = *c;
        }
        b[bn++] = ']';
        b[bn] = 0;
        e->name = cx_intern(b);
    }
    Node *in, *src = range;
    Token *it = t;
    int how = IN_COPY;
    if (!range) {
        how = cx_parse_init(&src, &it);
        if (perr) return 0;
        if (how == IN_DEFAULT) { cx_err(t, "a structured binding needs an initializer"); return 0; }
        if (how == IN_LIST && src->ival == 1 && NK(src->params) != N_cxlist && src->params->type && src->params->type->kind == T_array) src = src->params;
    }
    if (!cx_is_ref(ty) && NK(src) != N_cxlist && !src->next && src->type && src->type->kind == T_array) {
        /* the elements of an array are copied */
        e->type = cx_addcv(cx_setcv(src->type, 0), cx_cv(ty));
        in = cx_array_copy(src, e->type, it);
    } else in = cx_init_var(e, how, src, it);
    if (perr) return 0;
    e->init = in;
    e->fl |= SF_DEFINED;
    Node *out = 0, *tail = 0;
    if (block) out = tail = cx_local_var(e, t);
    else cx_note_var(e);
    if (perr) return 0;
    Type *et = cx_noref(e->type);
    Node *ref = cx_var_ref(e, t);
    CxClass *c = cx_class_of(et);
    if (c && !cx_need_complete(et, t)) return 0;
    if (et->kind == T_array) {
        if ((int)et->arr_len != n) { cx_err(t, "%d names for an array of %d elements", n, (int)et->arr_len); return 0; }
        for (int i = 0; i < n; i++) {
            CxSym *b = cx_new_sym(CS_BIND, names[i]->text, et->elem, names[i]);
            b->init = cx_subscript(ref, cx_int(i, ty_long, t), t);
            b->under = e;
            cx_add(cx_scope, b, names[i]);
            if (perr) return 0;
        }
        return out;
    }
    if (!c) { cx_err(t, "a structured binding of the type '%t'", et); return 0; }
    long long tn = 0;
    int tup = cx_tuple_size(et, &tn, t);
    if (perr) return 0;
    if (tup) {
        if (tn != n) { cx_err(t, "%d names for a tuple of %d elements", n, (int)tn); return 0; }
        for (int i = 0; i < n; i++) {
            /* T_i &&name = get<i>(e) */
            Node *from = e->type->cx == CX_LREF ? ref : cx_xvalue(ref);
            Type *el = 0;
            Node *g = cx_tuple_get(et, from, i, &el, t);
            if (perr) return 0;
            CxSym *v = cx_new_sym(CS_VAR, names[i]->text, cx_ref(el, g->cat != CAT_LV), names[i]);
            v->fl = (e->fl & (SF_LOCAL | SF_STATIC | SF_THREAD)) | SF_DEFINED;
            v->infn = e->infn;
            v->scope = cx_scope;
            v->init = cx_init(v->type, IN_COPY, g, t);
            if (perr) return 0;
            v->disc = 0;
            CxSym *b = cx_new_sym(CS_BIND, names[i]->text, el, names[i]);
            b->init = cx_var_ref(v, t);
            b->under = v;
            cx_add(cx_scope, b, names[i]);
            if (perr) return 0;
            if (block) { tail->next = cx_local_var(v, t); tail = tail->next; } else cx_note_var(v);
        }
        return out;
    }
    /* the data members, all of one class */
    CxClass *h = c;
    for (;;) {
        int own = 0;
        for (CxSym *m = h->members; m; m = m->mnext) if (m->kind == CS_FIELD) own = 1;
        if (own) break;
        CxClass *b = 0;
        for (int i = 0; i < h->nbases; i++) {
            int fields = 0;
            for (CxClass *k = h->bases[i].cls; k && !fields; k = k->nbases ? k->bases[0].cls : 0)
                for (CxSym *m = k->members; m; m = m->mnext) if (m->kind == CS_FIELD) fields = 1;
            if (fields) { if (b) { cx_err(t, "'%t' has data members in more than one class", et); return 0; } b = h->bases[i].cls; }
        }
        if (!b) break;
        h = b;
    }
    int i = 0;
    Node *obj = h == c ? ref : cx_to_base(ref, h, t, 0);
    if (perr) return 0;
    for (CxSym *m = h->members; m; m = m->mnext) {
        if (m->kind != CS_FIELD || !m->name) { if (m->kind == CS_FIELD && !m->field->is_bitfield) { cx_err(t, "a structured binding of '%t', which has an anonymous union", et); return 0; } continue; }
        if (i < n) {
            CxSym *b = cx_new_sym(CS_BIND, names[i]->text, cx_noref(m->type), names[i]);
            cx_check_access(m, h, obj->type, t);
            if (!perr) b->init = cx_member(obj, m, h, t);
            if (perr) return 0;
            b->type = b->init->type;
            if (cx_is_ref(m->type)) b->type = m->type;
            b->under = e;
            cx_add(cx_scope, b, names[i]);
            if (perr) return 0;
        }
        i++;
    }
    if (i != n) { cx_err(t, "%d names for the %d data members of '%t'", n, i, et); return 0; }
    return out;
}

/* ------------------------------------------------------------------ */
/* a ';' right behind the specifiers: only a class or an enumeration declares something then */
void cx_empty_decl(CxSpec *sp, Token *t)
{
    CxClass *c = sp->type ? cx_class_of(sp->type) : 0;
    const char *w = 0;
    if (!sp->type || (!sp->defines && !sp->elab)) { cx_err(t, "the declaration declares nothing"); return; }
    if (c && c->unnamed && sp->defines) { cx_err(t, "an unnamed class without an object of it"); return; }
    if (sp->elab && sp->elab->kind == CS_ENUM && sp->elab->scope != cx_scope) { cx_err(t, "'enum %s;' needs its definition in this scope", sp->elab->name); return; }
    if (sp->sp & SP_VIRTUAL) w = "virtual";
    else if (sp->sp & SP_EXPLICIT) w = "explicit";
    else if (sp->sp & SP_INLINE) w = "inline";
    else if (sp->sp & SP_CONSTEXPR) w = "constexpr";
    else if (sp->sp & (SP_STATIC | SP_EXTERN | SP_REGISTER | SP_MUTABLE | SP_THREAD)) w = "a storage class";
    else if (cx_cv(sp->type) && !(sp->sp & SP_TYPEDEF)) w = "'const' or 'volatile'";
    if (w) cx_err(t, "%s without a variable or function to belong to", w);
}

/* ------------------------------------------------------------------ */
/* using */
/* the namespace a using directive or an alias names: nothing but namespaces counts */
static CxSym *ns_name(void)
{
    CxScope *in = accept(TOK_COLCOL) ? cx_global : 0;
    for (;;) {
        CxLook lk;
        Token *t = cur();
        if (peek() != TOK_IDENT) { cx_err(t, "expected the name of a namespace, got '%k'", t); return 0; }
        P++;
        int ok = in ? cx_lookup_in(in, t->text, &lk, 2) : cx_lookup(t->text, &lk, 2);
        CxSym *s = ok ? cx_strip_using(lk.sym) : 0;
        if (!s) { cx_err(t, "'%s' is not a namespace", t->text); return 0; }
        if (cx_look_amb(&lk, t->text, t)) return 0;
        if (!accept(TOK_COLCOL)) return s;
        in = s->ns;
    }
}
/* one name of a using-declaration */
static void using_one(int in_class, int access, CxScope *to)
{
    CxName n;
    CxLook lk;
    accept(TOK_TYPENAME);
    Token *nt = cur();
    if (!cx_parse_name(&n, 0)) return;
    if (!n.scope) { cx_err(nt, "a using-declaration needs a qualified name"); return; }
    if (!cx_qual_access(nt)) return;
    /* using Base = X<T>; using Base::Base; */
    if (n.kind == NM_ID && in_class && n.cls && n.name == cx_last_comp) n.kind = NM_CTOR;
    if (n.kind == NM_CTOR) {
        /* the constructors of a base class */
        if (!in_class || !cx_cls || !n.cls) { cx_err(nt, "'%k' names a constructor", nt); return; }
        CxSym *u = cx_new_sym(CS_USING, cx_n_ctor, 0, nt);
        u->access = (uint8_t)access;
        u->tinfo = n.cls;
        cx_inherit_ctors(u);
        return;
    }
    if (n.kind == NM_CTOR || n.kind == NM_DTOR) { cx_err(nt, "'%k' in a using-declaration", nt); return; }
    if (!cx_lookup_in(n.scope, n.name, &lk, 0)) { cx_err(n.tok, "'%s' is not a member of '%y'", n.name, n.scope->sym); return; }
    if (cx_look_amb(&lk, n.name, n.tok)) return;
    if (in_class) {
        CxClass *b = n.cls;
        if (b && (b == cx_cls || !cx_derives(cx_cls, b)) && (cc_cxx < 20 || cx_strip_using(lk.sym)->kind != CS_ENUMC)) { cx_err(nt, "'%y' is not a base of '%y'", b->sym, cx_cls->sym); return; }
        if (!b && (cc_cxx < 20 || cx_strip_using(lk.sym)->kind != CS_ENUMC)) { cx_err(nt, "a using-declaration in a class needs a member of a base class"); return; }
    } else if (n.cls && (cc_cxx < 20 || cx_strip_using(lk.sym)->kind != CS_ENUMC)) { cx_err(nt, "a using-declaration of a class member outside a class"); return; }
    CxBind *hb = cx_find_here(n.scope, n.name);
    int cnt = lk.set.n ? lk.set.n : 1;
    for (int i = 0; i < cnt; i++) {
        CxSym *what = lk.set.n ? lk.set.v[i] : lk.sym;
        if (n.cls) cx_check_access(what, n.cls, cx_cls ? cx_cls->type : 0, nt);
        if (perr) return;
        CxSym *u = cx_new_sym(CS_USING, n.name, 0, nt);
        u->under = cx_strip_using(what);
        u->access = (uint8_t)access;
        u->scope = to;
        /* the same thing declared twice is no error in a namespace */
        CxBind *b = cx_find_here(to, n.name);
        int dup = 0;
        for (CxSym *x = b ? b->sym : 0; x; x = x->next) if (cx_strip_using(x) == u->under) dup = 1;
        if (dup && in_class) { cx_err(nt, "redeclaration of '%s'", n.name); return; }
        if (dup) continue;
        if (!in_class && u->under->kind == CS_FUNC && clash(to, n.name, u->under, u->under->type, 1, nt)) return;
        cx_add(to, u, nt);
        if (perr) return;
    }
    if (hb && hb->tag && hb->tag == hb->sym) {
        CxBind *b = cx_bind(to, n.name);
        if (cx_strip_using(b->sym) != cx_strip_using(hb->sym)) { cx_err(nt, "'%s' conflicts with '%y'", n.name, cx_strip_using(b->sym)); return; }
        b->tag = b->sym;
    } else if (hb && hb->tag && lk.sym != hb->tag) {
        CxBind *b = cx_bind(to, n.name);
        if (!b->tag) b->tag = hb->tag;
        else if (cx_strip_using(b->tag) != cx_strip_using(hb->tag)) { cx_err(nt, "'%s' conflicts with '%y'", n.name, cx_strip_using(b->tag)); return; }
    }
}
void cx_using(int in_class, int access)
{
    Token *t = cur();
    P++;
    if (accept(TOK_NAMESPACE)) {
        if (in_class) { cx_err(t, "'using namespace' in a class"); return; }
        CxSym *s = ns_name();
        if (!s) return;
        cx_attrs(0);
        cx_add_use(cx_scope, s->ns);
        expect(TOK_SEMI, ";");
        return;
    }
    if (accept(TOK_ENUM)) {
        /* using enum E */
        int end;
        CxSym *s = cx_type_at(&end);
        Type *ty = s ? cx_sym_type(s) : 0;
        if (!ty || !cx_is_enum(ty) || !(ty->cs->val & 4)) { cx_err(cur(), "'%k' is not an enumeration", cur()); return; }
        P = end;
        CxScope *m = ty->cs->members;
        for (uint32_t i = 0; i < m->cap; i++) {
            if (!m->tab[i].name || !m->tab[i].sym) continue;
            CxSym *u = cx_new_sym(CS_USING, m->tab[i].name, 0, t);
            u->under = m->tab[i].sym;
            u->access = (uint8_t)access;
            cx_add(cx_scope, u, t);
        }
        expect(TOK_SEMI, ";");
        return;
    }
    if (peek() == TOK_IDENT && (peek_at(1) == TOK_ASSIGN || peek_at(1) == TOK_ATTRIBUTE || (peek_at(1) == TOK_LBRACK && peek_at(2) == TOK_LBRACK))) {
        Token *nt = cur();
        P++;
        cx_attrs(0);
        expect(TOK_ASSIGN, "=");
        CxSpec sp;
        CxDecl d;
        if (perr) return;
        /* the type may define a class: using X = struct { ... }; */
        Token *tt = cur();
        if (!cx_specs(&sp, SPW_TYPE) || !sp.type) { cx_err(tt, tt->kind == TOK_IDENT ? "'%k' does not name a type" : "expected a type, got '%k'", tt); return; }
        Type *ty = cx_declarator(sp.type, &d, 1);
        if (perr) return;
        cx_attrs(&sp);
        if (cx_is_auto(ty)) { cx_err(tt, "'auto' in an alias declaration"); return; }
        CxSym *s = cx_new_sym(CS_TYPEDEF, nt->text, ty, nt);
        s->access = (uint8_t)access;
        if (sp.attr.aligned) { Type *a = (Type *)heap_alloc(sizeof(Type)); *a = *ty; a->talign = sp.attr.aligned; s->type = a; }
        cx_name_unnamed(ty, nt->text, sp.type);
        cx_add(cx_scope, s, nt);
        expect(TOK_SEMI, ";");
        return;
    }
    do {
        CxExpand e;
        if (!cx_exp_begin(&e, 0)) { using_one(in_class, access, cx_scope); continue; }
        for (int i = 0; i < e.n && !perr; i++) { cx_exp_at(&e, i); using_one(in_class, access, e.sv); }
        cx_exp_end(&e);
    } while (!perr && accept(TOK_COMMA));
    if (perr) return;
    expect(TOK_SEMI, ";");
}

/* ------------------------------------------------------------------ */
/* typedef struct { ... } X: the class gets X as its name for linkage */
void cx_name_unnamed(Type *ty, const char *name, Type *spec)
{
    if (ty != spec) return;
    if (cx_is_class(ty)) {
        CxClass *c = cx_class_of(ty);
        if (c && c->unnamed && !c->tdname && !cx_cv(ty)) { c->tdname = name; c->sym->name = name; c->sd->tag = name; }
    } else if (cx_is_enum(ty) && ty->cs && !ty->cs->name) ty->cs->name = name;
}

/* ------------------------------------------------------------------ */
/* a declaration in a namespace or a block */
/* attributes after a declarator */
void cx_attrs_decl(CxDecl *d)
{
    CxSpec s;
    if (peek() != TOK_ATTRIBUTE && !at_std_attr()) return;
    cx_clear_spec(&s);
    cx_attrs(&s);
    if (s.attr.aligned > d->at.aligned) d->at.aligned = s.attr.aligned;
    if (s.attr.packed) d->at.packed = 1;
    if (s.attr.weak) d->at.weak = 1;
    if (s.attr.used) d->at.used = 1;
    if (s.attr.section) d->at.section = s.attr.section;
    if (s.attr.alias) d->at.alias = s.attr.alias;
    if (s.attr.vis) d->at.vis = s.attr.vis;
    if (s.noreturn) d->noreturn = 1;
}
/* union { int a; float b; }; its members are names of the scope around it */
static void anon_names(CxClass *c, Node *obj, Token *t)
{
    for (CxSym *m = c->members; m && !perr; m = m->mnext) {
        if (m->kind != CS_FIELD) continue;
        Node *x = cx_member(obj, m, c, t);
        if (!m->name) { if (cx_class_of(m->type)) anon_names(cx_class_of(m->type), x, t); continue; }
        CxSym *b = cx_new_sym(CS_BIND, m->name, m->type, t);
        b->init = x;
        cx_add(cx_scope, b, t);
    }
}
Node *cx_anon_union(CxSpec *sp, CxClass *c, Token *t)
{
    int block = cx_scope->kind != SC_NS;
    CxSym *v = cx_new_sym(CS_VAR, 0, c->type, t);
    if (!block && !(sp->sp & SP_STATIC) && !cx_internal(cx_scope)) { cx_err(t, "an anonymous union at namespace scope must be 'static'"); return 0; }
    v->name = cx_intern("(union)");
    v->scope = cx_scope;
    v->fl = SF_DEFINED | (block && !(sp->sp & SP_STATIC) ? SF_LOCAL : SF_STATIC);
    v->infn = block && cx_f ? cx_f->fn : 0;
    v->init = cx_init(v->type, IN_DEFAULT, 0, t);
    anon_names(c, cx_var_ref(v, t), t);
    if (perr) return 0;
    if (block) return cx_local_var(v, t);
    cx_note_var(v);
    return 0;
}

/* N::name in a declaration: N, or the one of its inline namespaces, that has it already */
static CxScope *decl_home(CxScope *in, const char *name, Type *fn)
{
    CxBind *b = cx_find_here(in, name);
    if (b && b->sym && (!fn || cx_find_fn(in, name, fn))) return in;
    for (int i = 0; i < in->ninl; i++) { CxScope *r = decl_home(in->inl[i], name, fn); if (r) return r; }
    return 0;
}
/* the same as it stands in a declaration in the scope 'here', or an error and 0 */
CxScope *cx_qual_home(CxScope *in, const char *name, Type *fn, CxScope *here, Token *t)
{
    if (in->kind == SC_NS) {
        CxScope *h = decl_home(in, name, fn);
        if (!h && !in->sym) { cx_err(t, fn ? "'::%s' was not declared before with these parameters" : "'::%s' was not declared before", name); return 0; }
        if (!h) { cx_err(t, fn ? "'%s' was not declared in '%y' with these parameters" : "'%s' was not declared in '%y'", name, in->sym); return 0; }
        in = h;
    }
    CxScope *u = in->up;
    while (u && u != here) u = u->up;
    if (u) return in;
    if (in == here && !in->sym) cx_err(t, "'::%s' in the declaration of a name of the global namespace", name);
    else if (in == here) cx_err(t, "'%y::%s' in the declaration of a name of '%y'", in->sym, name, in->sym);
    else cx_err(t, "'%s' is a member of '%y' and cannot be declared here, where that is not in", name, in->sym);
    return 0;
}

Node *cx_simple_decl(int where)
{
    CxSpec sp;
    Token *start = cur();
    Node *head = 0, *tail = 0;
    CxScope *sv = cx_scope;
    CxClass *svc = cx_cls;
    int block = where == SPW_BLOCK;
    if (!cx_specs(&sp, where)) {
        if (perr) return 0;
        if (start->kind == TOK_IDENT && peek_at(1) == TOK_LT) {
            /* X<int>::~X() */
            int p = P++, e = cx_skip_angles() && peek() == TOK_COLCOL;
            P = p;
            if (!e) { cx_err(start, "'%k' does not name a type", start); return 0; }
        }
        else if (start->kind == TOK_IDENT && peek_at(1) != TOK_LPAR && peek_at(1) != TOK_COLCOL) { cx_err(start, "'%k' does not name a type", start); return 0; }
        if (start->kind != TOK_IDENT && start->kind != TOK_COLCOL && start->kind != TOK_OPERATOR && start->kind != TOK_TILDE)
            { cx_err(start, "expected a declaration, got '%k'", start); return 0; }
    }
    if (perr) return 0;
    if (sp.sp & SP_FRIEND) { cx_err(start, "'friend' outside a class"); return 0; }
    if (accept(TOK_SEMI)) {
        CxClass *c = cx_class_of(sp.type);
        if (c && sp.defines && c->is_union && c->unnamed && !(sp.sp & SP_TYPEDEF)) { return cx_anon_union(&sp, c, start); }
        cx_empty_decl(&sp, start);
        return 0;
    }
    if (sp.type && (peek() == TOK_LBRACK || ((peek() == TOK_AMP || peek() == TOK_LAND) && peek_at(1) == TOK_LBRACK)) && !at_std_attr()) {
        Node *n = cx_bindings(&sp, sp.type, 0);
        expect(TOK_SEMI, ";");
        return n;
    }
    Type *deduced = 0;
    for (int first = 1;; first = 0) {
        CxDecl d;
        Type *ty = cx_declarator(sp.type, &d, 0);
        const char *asmname = 0;
        if (perr) return 0;
        Token *nt = d.nm.tok;
        if (peek() == TOK_ASM) asmname = asm_label();
        cx_attrs_decl(&d);
        if (perr) return 0;
        if (sp.sp & SP_TYPEDEF) {
            if (d.nm.kind != NM_ID || d.nm.scope) { cx_err(nt, "expected the name of the type"); return 0; }
            if (cx_is_auto(ty)) { cx_err(nt, "'auto' in a typedef"); return 0; }
            uint32_t al = sp.attr.aligned > d.at.aligned ? sp.attr.aligned : d.at.aligned;
            if (al) { Type *a = (Type *)heap_alloc(sizeof(Type)); *a = *ty; a->talign = al; ty = a; }
            else cx_name_unnamed(ty, d.nm.name, sp.type);
            CxSym *s = cx_new_sym(CS_TYPEDEF, d.nm.name, ty, nt);
            cx_add(cx_scope, s, nt);
        } else if (d.nm.scope && block) { cx_err(nt, "a qualified name in the declaration of a block"); return 0; }
        else if (d.nm.scope && !(d.nm.scope = cx_qual_home(d.nm.scope, d.nm.name, ty->kind == T_func ? ty : 0, sv, nt))) return 0;
        else if (ty->kind == T_func) {
            CxScope *in = d.nm.scope ? d.nm.scope : cx_ns_of(sv);
            if (block && !d.nm.scope && (sp.sp & SP_STATIC)) { cx_err(nt, "a function declared in a block cannot be 'static'"); return 0; }
            if (block) for (CxParam *p = d.params; p; p = p->next) if (p->deftok) { cx_nyi(p->tok, "default arguments of a function declared in a block"); return 0; }
            CxSym *f = cx_declare_func(&sp, &d, ty, in, block && !d.nm.scope ? 2 : 0);
            if (perr || !f) return 0;
            if (asmname) f->asmname = asmname;
            if (block) {
                CxSym *u = cx_new_sym(CS_USING, d.nm.name, 0, nt);
                u->under = f;
                u->scope = sv;
                u->fl = SF_LOCAL;
                if (clash(sv, u->name, f, f->type, 0, nt)) return 0;
                cx_add(sv, u, nt);
                if (perr) return 0;
                if (peek() == TOK_LBRACE) { cx_err(cur(), "a function cannot be defined in a block"); return 0; }
            } else {
                if (first && cx_define_func(f, &d, 0)) { cx_scope = sv; cx_cls = svc; return 0; }
                if (!perr && d.nm.cls && !(f->fl & SF_DEFINED)) { cx_err(nt, "a declaration of '%y' outside its class must be a definition", f); return 0; }
            }
        } else {
            CxScope *in = d.nm.scope ? d.nm.scope : sv;
            CxSym *v = cx_declare_var(&sp, &d, ty, in);
            if (perr || !v) return 0;
            if (asmname) v->asmname = asmname;
            TokenKind k = peek();
            int has = k == TOK_ASSIGN || k == TOK_LBRACE || k == TOK_LPAR;
            if (d.nm.cls && (sp.sp & (SP_EXTERN | SP_STATIC))) { cx_err(nt, "'static' or 'extern' in the definition of the static member '%y'", v); return 0; }
            int says = (sp.sp & SP_EXTERN) || (one_extern && !block), ext = (v->fl & SF_EXTERN) != 0 || (says && !has);        /* also behind the definition */
            if (says && has && !block && (v->fl & SF_DEFINED)) { cx_err(nt, "redefinition of '%s'", v->name); return 0; }
            if (ext && !has) { if (cx_is_auto(v->type)) { cx_err(nt, "'%s' has the type 'auto' but no initializer", v->name); return 0; } }
            else if (d.nm.cls && !has && (v->fl & SF_DEFINED)) { }         /* the definition of an inline static member, repeated */
            else {
                if (block && ext) { cx_err(nt, "'%s' is 'extern' and has an initializer", v->name); return 0; }
                if (d.nm.cls && has && v->init) { cx_err(nt, "'%s' was initialized in its class", v->name); return 0; }
                v->fl &= ~(uint32_t)SF_EXTERN;
                Node *n = d.nm.cls && !has && v->init ? v->init : cx_var_init(v);
                if (perr) return 0;
                if (sp.type && cx_is_auto(sp.type)) {
                    /* auto a = 1, b = 2: one type for all */
                    Type *u = match_auto(ty, v->type);
                    if (deduced && u && !cx_same(deduced, u)) { cx_err(nt, "'auto' was deduced as '%t' and then as '%t'", deduced, u); return 0; }
                    deduced = u;
                }
                v->init = n;
                v->fl |= SF_DEFINED;
                if (!(v->fl & SF_LOCAL) && !((v->fl & SF_STATIC) && v->infn)) { cx_finish_var(v, nt); if (perr) return 0; cx_note_var(v); }
                else {
                    if (v->type->kind == T_array ? !v->type->arr_len && !v->type->align : 0) { cx_err(nt, "the size of the array '%s' is not known", v->name); return 0; }
                    cx_finish_var(v, nt);
                    if (perr) return 0;
                    cx_append(&head, &tail, cx_local_var(v, nt));
                }
            }
        }
        cx_scope = sv; cx_cls = svc;
        if (perr) return 0;
        if (!accept(TOK_COMMA)) break;
    }
    if (peek() != TOK_SEMI) { cx_err(cur(), "expected ';', got '%k'", cur()); return 0; }
    P++;
    return head;
}

/* ------------------------------------------------------------------ */
/* namespaces */
/* the namespaces of this name in the inline namespaces of in, at any depth */
static int inline_ns(CxScope *in, const char *name, CxScope **r)
{
    int n = 0;
    for (int i = 0; i < in->ninl; i++) {
        CxBind *b = cx_find_here(in->inl[i], name);
        if (b && b->sym && b->sym->kind == CS_NS) { *r = b->sym->ns; n++; }
        n += inline_ns(in->inl[i], name, r);
    }
    return n;
}
static CxScope *enter_ns(CxScope *in, const char *name, int inl, Token *t)
{
    CxBind *b = cx_find_here(in, name);
    CxSym *s = b ? cx_strip_using(b->sym) : 0;
    CxScope *deep = 0;
    int ndeep = name == cx_n_anon ? 0 : inline_ns(in, name, &deep);
    if (ndeep == 1 && s && s == deep->sym) s = 0;       /* an alias of just that one */
    if (s && b->sym->kind == CS_USING && s->kind == CS_NS) { cx_err(t, "'%s' is an alias: the namespace cannot be opened with it", name); return in; }
    if (ndeep + (s != 0) > 1) { cx_err(t, "reference to '%s' is ambiguous", name); return in; }
    if (ndeep) s = deep->sym;
    if (s && s->kind == CS_NS && inl && !s->ns->is_inline) { cx_err(t, "'%y' was not 'inline' at its first definition", s); return in; }
    if (s && s->kind != CS_NS) { cx_err(t, "'%s' is not a namespace", name); return in; }
    if (!s) {
        s = cx_new_sym(CS_NS, name, 0, t);
        s->scope = in;
        s->ns = cx_new_scope(SC_NS, in, s);
        cx_add(in, s, t);
        if (name == cx_n_anon) cx_add_use(in, s->ns);
    }
    if (inl && !s->ns->is_inline) {
        CxScope **n = (CxScope **)heap_alloc((uint32_t)(in->ninl + 1) * (uint32_t)sizeof(CxScope *));
        for (int i = 0; i < in->ninl; i++) n[i] = in->inl[i];
        n[in->ninl++] = s->ns;
        in->inl = n;
        s->ns->is_inline = 1;
    }
    return s->ns;
}
static void namespace_decl(int inl)
{
    Token *t = cur();
    CxScope *sv = cx_scope;
    P++;
    cx_attrs(0);
    if (peek() == TOK_IDENT && peek_at(1) == TOK_ASSIGN) {
        Token *nt = cur();
        P += 2;
        CxSym *s = ns_name();
        if (!s) return;
        CxBind *b = cx_bind(cx_scope, nt->text);
        if (b->sym && cx_strip_using(b->sym) != s) { cx_err(nt, "'%s' redeclared as a different kind of entity", nt->text); return; }
        if (!b->sym) { CxSym *u = cx_new_sym(CS_USING, nt->text, 0, nt); u->under = s; u->scope = cx_scope; cx_add(cx_scope, u, nt); if (perr) return; }
        expect(TOK_SEMI, ";");
        return;
    }
    if (peek() == TOK_IDENT || peek() == TOK_INLINE) {
        for (;;) {
            if (inl && peek() == TOK_IDENT && peek_at(1) == TOK_COLCOL) { cx_err(cur(), "'inline' before a nested namespace: write 'namespace %k::inline ...'", cur()); return; }
            if (accept(TOK_INLINE)) inl = 1;
            Token *nt = cur();
            if (peek() != TOK_IDENT) { cx_err(nt, "expected the name of a namespace"); return; }
            P++;
            cx_scope = enter_ns(cx_scope, nt->text, inl, nt);
            inl = 0;
            if (perr || !accept(TOK_COLCOL)) break;
        }
        cx_attrs(0);
    } else cx_scope = enter_ns(cx_scope, cx_n_anon, inl, t);
    expect(TOK_LBRACE, "{");
    while (!perr && peek() != TOK_RBRACE) {
        if (peek() == TOK_EOF) { cx_err(cur(), "expected '}' at the end of the namespace"); return; }
        cx_top();
    }
    expect(TOK_RBRACE, "}");
    cx_scope = sv;
}

void cx_top(void)
{
    Token *t = cur();
    switch (peek()) {
    case TOK_SEMI: P++; return;
    case TOK_NAMESPACE: namespace_decl(0); return;
    case TOK_INLINE: if (peek_at(1) == TOK_NAMESPACE) { P++; namespace_decl(1); return; } break;
    case TOK_USING: cx_using(0, 0); return;
    case TOK_STATIC_ASSERT: cx_static_assert(); return;
    case TOK_TEMPLATE: cx_template(0, 0); return;
    case TOK_CONCEPT: cx_template(0, 0); return;
    case TOK_EXPORT: cx_nyi(t, "C++ modules"); return;
    case TOK_EXTENSION: if (peek_at(1) != TOK_EOF) { P++; cx_top(); return; } break;
    case TOK_ASM: cx_file_asm(); return;
    case TOK_IDENT:
        if ((p_streq(t->text, "module") || p_streq(t->text, "import")) && (peek_at(1) == TOK_IDENT || peek_at(1) == TOK_LT || peek_at(1) == TOK_SEMI || peek_at(1) == TOK_STRLIT)) {
            CxLook lk;
            if (!cx_lookup(t->text, &lk, 0)) { cx_nyi(t, "C++ modules"); return; }
        }
        break;
    case TOK_EXTERN:
        if (peek_at(1) == TOK_TEMPLATE) { cx_template(0, 0); return; }
        if (peek_at(1) == TOK_STRLIT) {
            Token *s = &T[P + 1];
            int lc = cx_langc, oe = one_extern, c;
            if (s->slen == 1 && s->sval[0] == 'C') c = 1;
            else if (s->slen == 3 && s->sval[0] == 'C' && s->sval[1] == '+') c = 0;
            else { cx_err(s, "unknown language in a linkage specification"); return; }
            P += 2;
            cx_langc = c;
            if (accept(TOK_LBRACE)) {
                one_extern = 0;
                while (!perr && peek() != TOK_RBRACE) {
                    if (peek() == TOK_EOF) { cx_err(cur(), "expected '}'"); return; }
                    cx_top();
                }
                expect(TOK_RBRACE, "}");
            } else { one_extern = 1; cx_top(); }
            cx_langc = lc;
            one_extern = oe;
            return;
        }
        break;
    default: break;
    }
    if (cx_abbrev(0, 0)) return;
    if (at_std_attr()) {
        /* [[...]]; */
        int p = P;
        cx_attrs(0);
        if (accept(TOK_SEMI)) return;
        P = p;
    }
    cx_simple_decl(SPW_NS);
}

Node *cx_block_decl(void)
{
    Token *t = cur();
    (void)t;
    if (peek() == TOK_USING) { cx_using(0, 0); return 0; }
    if (peek() == TOK_NAMESPACE) { namespace_decl(0); return 0; }
    if (cx_static_assert()) return 0;
    return cx_simple_decl(SPW_BLOCK);
}
