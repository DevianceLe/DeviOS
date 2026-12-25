/* cxx_class.c -- classes: the class specifier and its members, the layout,
 * questions about classes.  The members the compiler declares and defines itself and the constructors'
 * initializers are in cxx_special.c, the virtual tables in cxx_vtab.c.
 *
 * Layout and everything two object files must agree on: the Itanium C++ ABI.
 *
 * Freestanding, and written in the C the compiler itself accepts. */
#include "cxx_class.h"

Type *elem_of(Type *t) { while (t->kind == T_array) t = t->elem; return t; }

/* ------------------------------------------------------------------ */
CxClass *cx_new_class(const char *name, int is_union, CxScope *in, Token *t)
{
    StructDef *sd = (StructDef *)zalloc(sizeof(StructDef));
    Type *ty = mktype(T_struct, 0, 1, 0);
    CxSym *s = cx_new_sym(CS_CLASS, name, ty, t);
    CxClass *c = (CxClass *)zalloc(sizeof(CxClass));
    sd->tag = name; sd->is_union = is_union; sd->align = 1; sd->cls = c;
    ty->strct = sd; ty->cs = s;
    c->sym = s; c->sd = sd; c->type = ty; c->is_union = is_union != 0; c->unnamed = !name;
    c->scope = cx_new_scope(SC_CLASS, in, s);
    s->cls = c; s->scope = in;
    if (in->kind == SC_CLASS && in->sym && in->sym->cls) {
        CxClass *e = in->sym->cls;
        c->enclosing = e;
        s->access = (uint8_t)cx_access;
        c->is_local = e->is_local;
        s->infn = e->sym->infn;
        if (!name) s->disc = e->nunnamed++;
    } else if (in->kind == SC_BLOCK || in->kind == SC_FUNC) {
        c->is_local = 1;
        s->infn = cx_f ? cx_f->fn : 0;
        if (!name) { if (s->infn) s->disc = s->infn->fn->nunnamed++; }
        else s->disc = cx_local_number(s->infn, name);
    } else if (!name) s->disc = in->nunnamed++;
    if (name) {
        /* the class's name is a member of it, too */
        CxSym *u = cx_new_sym(CS_USING, name, 0, t);
        u->under = s;
        u->scope = c->scope;
        u->fl = SF_INJECTED;
        cx_bind(c->scope, name)->sym = u;
    }
    return c;
}

void add_member(CxClass *c, CxSym *m)
{
    if (m->mnext || c->mtail == m) return;
    if (c->mtail) c->mtail->mnext = m; else c->members = m;
    c->mtail = m;
}

/* ------------------------------------------------------------------ */
/* what waits for the end of the outermost class: default arguments, noexcept
 * expressions, default member initializers, bodies */
typedef struct { CxSym *s; CxClass *c; } Pend;
static Pend *pend;
static int npend, cappend;
static void pend_add(CxSym *s, CxClass *c)
{
    pend = (Pend *)cc_grow(pend, npend, &cappend, (uint32_t)sizeof(Pend));
    pend[npend].s = s;
    pend[npend++].c = c;
}

static int main_file(const char *file)
{
    const char *m = T[NT - 1].file;
    return file == m || (file && m && p_streq(file, m));
}
void cx_noexcept_parse(CxSym *f)
{
    CxFunc *fn = f->fn;
    CxPos sv;
    int at = fn->toknoex;
    Type *st = cx_this_type;
    if (!at || perr) return;
    fn->toknoex = 0;
    cx_save(&sv);
    P = at;
    cx_scope = cx_new_scope(SC_FUNC, fn->cls && !(fn->scope && fn->scope->kind == SC_TMPL) ? fn->cls->scope : fn->scope, 0);
    if (fn->limit) cx_limit = fn->limit;
    cx_cls = fn->cls;
    cx_f = 0;
    cx_uneval = 0; cx_nogt = 0; cx_constctx = 0;
    /* the body may have been read already: its variables stay in the list */
    CxSym **was = 0;
    int nw = 0, capw = 0;
    for (CxParam *p = fn->params; p; p = p->next) {
        if (!p->name && !p->pack) continue;
        CxSym *v = cx_new_sym(CS_VAR, p->name ? p->name : "?", p->type, p->tok);
        v->fl = SF_PARAM | SF_LOCAL;
        if (p->pack) { was = (CxSym **)cc_grow(was, nw, &capw, (uint32_t)sizeof(CxSym *)); was[nw++] = p->var; p->var = v; }
        else cx_add(cx_scope, v, p->tok);
    }
    if (fn->packs) cx_bind_packs(cx_scope, fn->params, fn->packs);
    nw = 0;
    for (CxParam *p = fn->params; p; p = p->next) if (p->pack) p->var = was[nw++];
    if (fn->cls) cx_this_type = cx_addcv(fn->cls->type, (f->type->fq & FQ_CONST ? 1 : 0) | (f->type->fq & FQ_VOLATILE ? 2 : 0));
    int v = cx_const_int(cur(), 0) != 0;
    cx_this_type = st;
    int e = perr;
    cx_restore(&sv);
    if (e) { perr = 1; return; }
    if (v) f->type->fq |= FQ_NOEXCEPT;
    else f->type->fq &= (uint8_t)~FQ_NOEXCEPT;
}

/* c or a class around it is made from a template: its members' bodies, default arguments,
 * noexcept expressions and default initializers are made when something needs them, not before */
static int from_tmpl(CxClass *c)
{
    for (; c; c = c->enclosing) if (c->sym && c->sym->tmpl) return 1;
    return 0;
}
/* the entries from `from` on: their class is complete now */
static void finish_pending(int from)
{
    int n = npend, lim = cx_limit ? cx_limit : cx_seq;
    for (int i = from; i < n && !perr; i++) {
        CxSym *f = pend[i].s;
        if (f->kind != CS_FUNC || from_tmpl(pend[i].c)) continue;
        if (f->fn->toknoex) cx_noexcept_parse(f);
        for (CxParam *p = f->fn->params; p && !perr; p = p->next)
            if (p->deftok && !p->def && !p->defloc) cx_parse_default(f, p);
    }
    for (int i = from; i < n && !perr; i++) {
        CxSym *m = pend[i].s;
        if (m->kind == CS_FIELD && main_file(m->file) && !from_tmpl(pend[i].c)) cx_nsdmi(m, cx_tok_of(m));
    }
    for (int i = from; i < n && !perr; i++) {
        CxSym *f = pend[i].s;
        if (f->kind != CS_FUNC || f->fn->body != BODY_TOKENS) continue;
        if (!f->fn->limit) f->fn->limit = lim;
        if ((main_file(f->file) || (pend[i].c && pend[i].c->is_local)) && !from_tmpl(pend[i].c)) {
            CxPos sv;
            cx_save(&sv);
            cx_uneval = 0;
            cx_need_body(f);
            int e = perr;
            cx_restore(&sv);
            if (e) { perr = 1; return; }
        }
        cx_note_fn(f);
    }
    npend = from;
}

/* a member's default initializer, for its type; it can be asked for only when the class is complete */
Node *cx_nsdmi(CxSym *m, Token *t)
{
    CxClass *c = m->scope && m->scope->sym ? m->scope->sym->cls : 0;
    CxPos sv;
    Type *st = cx_this_type;
    if (!m->tokinit || perr) return 0;
    if (m->fl & SF_DEFINED) return m->init;
    if (m->fl & SF_BUSY) { cx_err(t, "the default member initializer of '%s' needs itself", m->name ? m->name : "?"); return 0; }
    for (CxClass *k = c; k; k = k->enclosing)
        if (!k->complete) { cx_err(t, "the default member initializer of '%s' is needed before the end of its class", m->name ? m->name : "?"); return 0; }
    cx_save(&sv);
    m->fl |= SF_BUSY;
    P = m->tokinit;
    cx_scope = c->scope;
    cx_cls = c;
    cx_f = 0;
    cx_uneval = 0; cx_nogt = 0; cx_constctx = 0; cx_trap = 0; cx_access_off = 0;
    cx_limit = c->limit;
    cx_this_type = c->type;
    Token *it = cur();
    Node *n = 0;
    if (accept(TOK_ASSIGN)) {
        Node *e = cx_init_clause();
        if (!perr) n = NK(e) == N_cxlist ? cx_init(m->type, IN_COPYLIST, e, it) : cx_init(m->type, IN_COPY, e, it);
    } else {
        Node *e = cx_braced();
        if (!perr) n = cx_init(m->type, IN_LIST, e, it);
    }
    if (!perr && peek() != TOK_COMMA && peek() != TOK_SEMI) cx_err(cur(), "expected ',' or ';', got '%k'", cur());
    cx_this_type = st;
    int e = perr;
    cx_restore(&sv);
    m->fl &= ~(uint32_t)SF_BUSY;
    if (e) { perr = 1; return 0; }
    m->init = n;
    m->fl |= SF_DEFINED;
    return n;
}

/* ------------------------------------------------------------------ */
/* the bases */
static void add_vb(CxClass *c, CxClass *v)
{
    for (int i = 0; i < c->nvb; i++) if (c->vb[i].cls == v) return;
    CxVBase *n = (CxVBase *)zalloc((uint32_t)(c->nvb + 1) * (uint32_t)sizeof(CxVBase));
    for (int i = 0; i < c->nvb; i++) n[i] = c->vb[i];
    n[c->nvb++].cls = v;
    c->vb = n;
}
static void vpre_walk(CxClass *top, CxClass *c, int *n)
{
    for (int i = 0; i < c->nbases; i++) {
        CxClass *b = c->bases[i].cls;
        if (c->bases[i].virt) {
            int have = 0;
            for (int k = 0; k < *n; k++) if (top->vpre[k] == b) have = 1;
            if (have) continue;
            top->vpre[(*n)++] = b;
        }
        vpre_walk(top, b, n);
    }
}
static void parse_bases(CxClass *c, int dflt)
{
    CxExpand ex;
    int x = 0, xi = 0;
    do {
        if (!x) { x = cx_exp_begin(&ex, 0); xi = 0; }
        if (x) { if (xi == ex.n) goto next; cx_exp_at(&ex, xi++); }
        int acc = dflt, virt = 0, end;
        CxSpec at;
        cx_clear_spec(&at);
        cx_attrs(&at);
        for (;;) {
            if (accept(TOK_VIRTUAL)) virt = 1;
            else if (accept(TOK_PUBLIC)) acc = AC_PUBLIC;
            else if (accept(TOK_PROTECTED)) acc = AC_PROTECTED;
            else if (accept(TOK_PRIVATE)) acc = AC_PRIVATE;
            else break;
        }
        accept(TOK_TYPENAME);
        Token *t = cur();
        Type *ty = 0;
        if (peek() == TOK_DECLTYPE) { P++; expect(TOK_LPAR, "("); ty = cx_decltype(); }
        else {
            CxSym *s = cx_class_at(&end);
            if (perr) return;
            if (s) { ty = cx_sym_type(s); P = end; cx_type_access(s, t); }
        }
        if (perr) return;
        if (!ty) { cx_err(t, "expected the name of a base class, got '%k'", t); return; }
        ty = cx_setcv(ty, 0);
        CxClass *b = cx_class_of(ty);
        if (!b) { cx_err(t, "the base '%t' is not a class", ty); return; }
        if (!cx_need_complete(ty, t)) return;
        if (b->is_union) { cx_err(t, "the union '%t' cannot be a base class", ty); return; }
        if (c->is_union) { cx_err(t, "a union cannot have base classes"); return; }
        if (b->is_final) { cx_err(t, "the class '%t' is 'final' and cannot be a base class", ty); return; }
        for (int i = 0; i < c->nbases; i++) if (c->bases[i].cls == b) { cx_err(t, "the base class '%t' is given twice", ty); return; }
        c->bases = (CxBase *)cc_grow(c->bases, c->nbases, &c->capbases, (uint32_t)sizeof(CxBase));
        CxBase *n = &c->bases[c->nbases++];
        n->cls = b; n->access = (uint8_t)acc; n->virt = (uint8_t)virt;
        for (int i = 0; i < b->nvb; i++) add_vb(c, b->vb[i].cls);
        if (virt) add_vb(c, b);
        if (b->is_poly) c->is_poly = 1;
next:
        if (perr) return;
        if (x && xi == ex.n) { cx_exp_end(&ex); x = 0; }
    } while (x || accept(TOK_COMMA));
    if (c->nvb) {
        int n = 0;
        c->vpre = (CxClass **)zalloc((uint32_t)c->nvb * (uint32_t)sizeof(CxClass *));
        vpre_walk(c, c, &n);
    }
}

/* ------------------------------------------------------------------ */
/* the members */
static CxSym *add_field(CxClass *c, const char *name, Type *ty, Token *t, CxSpec *sp, CxDecl *d)
{
    CxSym *m = cx_new_sym(CS_FIELD, name, ty, t);
    Field *f = (Field *)zalloc(sizeof(Field));
    f->name = name; f->type = ty; f->cs = m;
    f->packed = sp->attr.packed || (d && d->at.packed);
    f->align_attr = sp->attr.aligned;
    if (d && d->at.aligned > f->align_attr) f->align_attr = d->at.aligned;
    m->field = f;
    m->scope = c->scope;
    m->access = (uint8_t)cx_access;
    if (sp->sp & SP_MUTABLE) m->fl |= SF_MUTABLE;
    if (sp->nua) m->val = 1;
    add_member(c, m);
    if (name) cx_add(c->scope, m, t);
    return m;
}
CxSym *anon_alias(CxClass *c, CxSym *under, CxSym *m, Token *t)
{
    CxSym *a = cx_new_sym(CS_FIELD, m->name, m->type, t);
    a->field = m->field;
    a->under = under;
    a->enext = m;
    a->scope = c->scope;
    a->access = under->access;
    a->fl = m->fl & SF_MUTABLE;
    return a;
}
/* struct { ... }; and union { ... }; : a member without a name whose members are the class's */
static void anon_member(CxClass *c, CxClass *k, CxSpec *sp, Token *t)
{
    CxSym *u = add_field(c, 0, cx_setcv(k->type, cx_cv(sp->type)), t, sp, 0);
    k->anon = 1;
    for (uint32_t i = 0; i < k->scope->cap && !perr; i++) {
        if (!k->scope->tab[i].name) continue;
        for (CxSym *m = k->scope->tab[i].sym; m; m = m->next)
            if (m->kind == CS_FIELD) cx_add(c->scope, anon_alias(c, u, m, t), t);
            else if (m->kind == CS_FUNC && !(m->fl & SF_IMPLICIT)) { cx_err(t, "an anonymous %s cannot have member functions", k->is_union ? "union" : "struct"); return; }
    }
}
CxSym *cx_anon_member(CxClass *c, const char *name)
{
    CxBind *b = cx_find_here(c->scope, name);
    return b && b->sym && b->sym->kind == CS_FIELD ? b->sym : 0;
}

void cx_add_friend(CxClass *c, CxSym *f)
{
    f = cx_strip_using(f);
    for (int i = 0; i < c->nfriends; i++) if (c->friends[i] == f) return;
    c->friends = (CxSym **)cc_grow(c->friends, c->nfriends, &c->capfriends, (uint32_t)sizeof(CxSym *));
    c->friends[c->nfriends++] = f;
    cx_note_friend(f, c);
}
static void friend_decl(CxClass *c, CxSpec *sp, Token *start)
{
    if (accept(TOK_SEMI)) {
        CxClass *k = sp->type ? cx_class_of(sp->type) : 0;
        if (sp->defines) { cx_err(start, "a class cannot be defined in a friend declaration"); return; }
        if (k) cx_add_friend(c, k->sym);
        else if (!sp->type) cx_err(start, "expected a class or a function after 'friend'");
        return;
    }
    for (;;) {
        CxDecl d;
        CxScope *sv = cx_scope;
        CxClass *svc = cx_cls;
        CxSpec fs = *sp;
        Token *t = cur();
        fs.sp &= ~(uint32_t)SP_FRIEND;
        Type *ty = cx_declarator(sp->type, &d, 0);
        if (perr) return;
        cx_scope = sv; cx_cls = svc;
        cx_attrs_decl(&d);
        if (perr) return;
        if (ty->kind != T_func) { cx_err(t, "a friend must be a class or a function"); return; }
        if (!sp->type && d.nm.kind != NM_CONV && d.nm.kind != NM_CTOR && d.nm.kind != NM_DTOR) { cx_err(t, "the friend function '%s' has no return type", d.nm.name ? d.nm.name : "?"); return; }
        if (d.nm.kind == NM_CONV && !sp->type) ty = cx_with_ret(ty, d.nm.type);
        if ((d.nm.kind == NM_CTOR || d.nm.kind == NM_DTOR) && !sp->type) ty = cx_with_ret(ty, ty_void);
        CxScope *in = d.nm.scope ? d.nm.scope : cx_ns_of(cx_scope);
        CxSym *f = cx_declare_func(&fs, &d, ty, in, 1);
        if (perr || !f) return;
        cx_add_friend(c, f);
        int wait = f->fn->toknoex != 0;
        for (CxParam *p = f->fn->params; p; p = p->next) if (p->deftok && !p->def && !p->defloc) wait = 1;
        if (cx_define_func(f, &d, 1)) {
            if (perr) return;
            if (d.nm.scope) { cx_err(t, "a friend with a qualified name cannot be defined here"); return; }
            if (f->fl & SF_DEFAULTED) { f->fn->cls = 0; f->fn->scope = c->scope; f->tinfo = c; }     /* friend bool operator==(...) = default */
            pend_add(f, c);
            return;
        }
        if (wait) pend_add(f, c);
        if (!accept(TOK_COMMA)) break;
    }
    if (peek() != TOK_SEMI) { cx_err(cur(), "expected ';', got '%k'", cur()); return; }
    P++;
}

static void bit_field(CxClass *c, CxSpec *sp, CxDecl *d, Type *ty, Token *nt)
{
    Token *wt = cur();
    long long w = cx_const_int(wt, 0);
    if (perr) return;
    Type *u = cx_is_enum(ty) ? cx_enum_under(ty) : ty;
    if (!cx_is_int(u)) { cx_err(wt, "a bit-field needs an integer or enumeration type, not '%t'", ty); return; }
    if (u->is_i128) { cx_err(wt, "bit-fields of 128-bit integers are not supported"); return; }
    if (w < 0) { cx_err(wt, "the width of a bit-field is negative"); return; }
    if (w == 0 && d) { cx_err(wt, "a bit-field of width 0 with a name"); return; }
    if (w > (long long)cc64_size(u) * 8 || (u->is_bool && w > 1)) { cx_err(wt, "bit-fields wider than their type are not supported"); return; }
    if (d) cx_attrs_decl(d);
    CxSym *m = add_field(c, d ? d->nm.name : 0, ty, nt, sp, d);
    m->field->is_bitfield = 1;
    m->field->bit_width = (int)w;
}

static void member_decl(CxClass *c)
{
    CxSpec sp;
    Token *start = cur();
    int any = cx_specs(&sp, SPW_CLASS);
    if (perr) return;
    if (!any && start->kind == TOK_IDENT && peek_at(1) != TOK_LPAR && peek_at(1) != TOK_COLCOL && peek_at(1) != TOK_LT) { cx_err(start, "'%k' does not name a type", start); return; }
    if (sp.sp & SP_FRIEND) { friend_decl(c, &sp, start); return; }
    if (accept(TOK_SEMI)) {
        CxClass *k = sp.type ? cx_class_of(sp.type) : 0;
        if (k && sp.defines && k->unnamed && !(sp.sp & SP_TYPEDEF)) {
            if (sp.sp & (SP_STATIC | SP_EXTERN | SP_REGISTER | SP_THREAD)) { cx_err(start, "a storage class for an anonymous member"); return; }
            anon_member(c, k, &sp, start);
        } else cx_empty_decl(&sp, start);
        return;
    }
    for (;;) {
        CxDecl d;
        CxScope *sv = cx_scope;
        CxClass *svc = cx_cls;
        const char *asmname = 0;
        Token *nt = cur();
        if (peek() == TOK_COLON && sp.type) {
            P++;
            bit_field(c, &sp, 0, sp.type, nt);
            if (perr) return;
            goto next;
        }
        Type *ty = cx_declarator(sp.type, &d, 0);
        if (perr) return;
        cx_scope = sv; cx_cls = svc;
        nt = d.nm.tok;
        if (peek() == TOK_ASM) asmname = asm_label();
        cx_attrs_decl(&d);
        if (perr) return;
        if (d.nm.kind == NM_NONE || !d.nm.name) { cx_err(nt, "expected a member's name, got '%k'", nt); return; }
        if (d.nm.scope && d.nm.scope != c->scope) { cx_err(nt, "a qualified name in the declaration of a member"); return; }
        if ((d.nm.kind == NM_CTOR || d.nm.kind == NM_DTOR || d.nm.kind == NM_CONV) && (!ty || ty->kind != T_func)) { cx_err(cur(), "expected '(', got '%k'", cur()); return; }
        if (!sp.type && d.nm.kind != NM_CTOR && d.nm.kind != NM_DTOR && d.nm.kind != NM_CONV) { cx_err(nt, "'%s' has no type", d.nm.name); return; }
        if (sp.type && (d.nm.kind == NM_CTOR || d.nm.kind == NM_DTOR || d.nm.kind == NM_CONV)) { cx_err(nt, "a %s has no return type", d.nm.kind == NM_CTOR ? "constructor" : d.nm.kind == NM_DTOR ? "destructor" : "conversion function"); return; }
        if (d.nm.kind == NM_ID && c->sym && d.nm.name == c->sym->name && !c->unnamed && (ty->kind == T_func || (sp.sp & (SP_STATIC | SP_TYPEDEF))))
            { cx_err(nt, ty->kind == T_func ? "a constructor has no return type" : "'%s' is the name of the class, too", d.nm.name); return; }
        if (sp.sp & SP_TYPEDEF) {
            if (cx_is_auto(ty)) { cx_err(nt, "'auto' in a typedef"); return; }
            uint32_t al = sp.attr.aligned > d.at.aligned ? sp.attr.aligned : d.at.aligned;
            if (al) { Type *a = (Type *)heap_alloc(sizeof(Type)); *a = *ty; a->talign = al; ty = a; }
            else cx_name_unnamed(ty, d.nm.name, sp.type);
            CxSym *s = cx_new_sym(CS_TYPEDEF, d.nm.name, ty, nt);
            s->access = (uint8_t)cx_access;
            cx_add(cx_scope, s, nt);
        } else if (ty->kind == T_func) {
            if (d.nm.kind == NM_CONV) ty = cx_with_ret(ty, d.nm.type);
            if (d.nm.kind == NM_CTOR && (sp.sp & (SP_VIRTUAL | SP_STATIC))) { cx_err(nt, "a constructor cannot be '%s'", sp.sp & SP_STATIC ? "static" : "virtual"); return; }
            if (d.nm.kind == NM_DTOR && (sp.sp & SP_STATIC)) { cx_err(nt, "a destructor cannot be 'static'"); return; }
            CxSym *f = cx_declare_func(&sp, &d, ty, cx_scope, 0);
            if (perr || !f) return;
            if (asmname) f->asmname = asmname;
            if ((f->fl & SF_STATIC) && (f->fl & SF_VIRTUAL)) { cx_err(nt, "'%y' is static and virtual", f); return; }
            add_member(c, f);
            if (f->fn->what == FN_DTOR) c->dtor = f;
            int end = cx_define_func(f, &d, 1);
            if (perr) return;
            if (f->fn->toknoex || f->fn->body == BODY_TOKENS || f->fn->params) pend_add(f, c);
            if (end) return;
        } else if (sp.sp & SP_STATIC) {
            if (c->is_local) { cx_err(nt, "the local class '%y' cannot have the static data member '%s'", c->sym, d.nm.name ? d.nm.name : "?"); return; }
            CxSym *v = cx_declare_var(&sp, &d, ty, cx_scope);
            if (perr || !v) return;
            if (asmname) v->asmname = asmname;
            v->fl |= SF_STATIC;
            TokenKind k = peek();
            if (k == TOK_ASSIGN || k == TOK_LBRACE) {
                /* its value is there at once: static const int n = 3; int a[n]; */
                if (!(v->fl & SF_INLINE) && (!(cx_cv(v->type) & 1) || !(cx_is_int(v->type) || cx_is_enum(v->type)))) { cx_err(nt, "the static member '%s' needs 'inline' or 'constexpr' to be initialized here", v->name); return; }
                v->init = cx_var_init(v);
                if (perr) return;
                if (v->fl & SF_INLINE) v->fl |= SF_DEFINED;
                cx_finish_var(v, nt);
                if (perr) return;
                if (v->fl & SF_INLINE) cx_note_var(v);
            } else if (v->fl & SF_INLINE) {
                if (v->fl & SF_CONSTEXPR) { cx_err(nt, "the constexpr member '%s' has no initializer", v->name); return; }
                v->init = cx_var_init(v);
                v->fl |= SF_DEFINED;
                if (perr) return;
                cx_note_var(v);
            } else if (cx_is_auto(v->type)) { cx_err(nt, "'%s' has the type 'auto' but no initializer", v->name); return; }
        } else {
            if (sp.sp & (SP_EXTERN | SP_THREAD | SP_REGISTER | SP_CONSTEXPR | SP_CONSTEVAL | SP_CONSTINIT | SP_INLINE | SP_VIRTUAL | SP_EXPLICIT))
                { cx_err(nt, sp.sp & SP_CONSTEXPR ? "the non-static member '%s' cannot be 'constexpr'" : "the member '%s' has a storage class it cannot have", d.nm.name); return; }
            if (d.nm.kind != NM_ID) { cx_err(nt, "'%k' must be a function", nt); return; }
            if (accept(TOK_COLON)) { bit_field(c, &sp, &d, ty, nt); if (perr) return; }
            else {
                if (cx_is_auto(ty)) { cx_err(nt, "the non-static member '%s' has the type 'auto'", d.nm.name); return; }
                if (ty->kind == T_void) { cx_err(nt, "the member '%s' has the type 'void'", d.nm.name); return; }
                Type *e = elem_of(ty);
                if (!cx_is_ref(ty)) {
                    if (!(ty->kind == T_array && cx_arr_of_unknown(ty)) && !cx_need_complete(e, nt)) return;
                    if (cx_class_of(e) && cx_class_of(e)->is_abstract) { cx_err(nt, "the member '%s' has the abstract type '%t'", d.nm.name, e); return; }
                    if ((sp.sp & SP_MUTABLE) && (cx_cv(ty) & 1)) { cx_err(nt, "the member '%s' is 'const' and 'mutable'", d.nm.name); return; }
                } else if (sp.sp & SP_MUTABLE) { cx_err(nt, "the reference '%s' cannot be 'mutable'", d.nm.name); return; }
                add_field(c, d.nm.name, ty, nt, &sp, &d);
                if (perr) return;
            }
            CxSym *m = c->mtail;
            if (peek() == TOK_ASSIGN || peek() == TOK_LBRACE) {
                m->tokinit = P;
                c->has_nsdmi = 1;
                cx_skip_init();
                pend_add(m, c);
            }
        }
next:
        if (perr) return;
        if (!accept(TOK_COMMA)) break;
    }
    if (peek() != TOK_SEMI) { cx_err(cur(), "expected ';', got '%k'", cur()); return; }
    P++;
}

static void class_end(CxClass *c);

/* P at `final`, ':' or '{' */
void cx_class_define(CxClass *c, int dflt)
{
    CxScope *sv = cx_scope;
    CxClass *svc = cx_cls;
    int sa = cx_access, su = cx_uneval, sg = cx_nogt, from = npend, lc = cx_langc, sl = cx_limit;
    Type *st = cx_this_type;
    cx_expl = 0;
    int nested = c->scope->up->kind == SC_CLASS && c->enclosing && c->enclosing->defining;
    c->defining = 1;
    cx_indef++;
    cx_scope = c->scope->up;
    cx_uneval = 0; cx_nogt = 0;
    cx_this_type = 0;
    if (peek() == TOK_IDENT && cur()->text == cx_n_final) { c->is_final = 1; P++; }
    if (accept(TOK_COLON)) parse_bases(c, dflt);
    c->sd->pack = (uint32_t)cur()->pack;
    expect(TOK_LBRACE, "{");
    cx_scope = c->scope;
    cx_cls = c;
    cx_access = dflt;
    cx_langc = 0;
    while (!perr && peek() != TOK_RBRACE) {
        switch (peek()) {
        case TOK_EOF: cx_err(cur(), "expected '}' at the end of the class"); break;
        case TOK_SEMI: P++; break;
        case TOK_PUBLIC: case TOK_PROTECTED: case TOK_PRIVATE:
            cx_access = peek() == TOK_PUBLIC ? AC_PUBLIC : peek() == TOK_PROTECTED ? AC_PROTECTED : AC_PRIVATE;
            P++;
            expect(TOK_COLON, ":");
            break;
        case TOK_USING: cx_using(1, cx_access); break;
        case TOK_STATIC_ASSERT: cx_static_assert(); break;
        case TOK_TEMPLATE: case TOK_CONCEPT: cx_template(1, cx_access); break;
        case TOK_EXTENSION: P++; break;
        default: if (!cx_abbrev(1, cx_access)) member_decl(c); break;
        }
    }
    expect(TOK_RBRACE, "}");
    if (!perr && peek() == TOK_ATTRIBUTE) {
        CxSpec at;
        cx_clear_spec(&at);
        cx_attrs(&at);
        if (at.attr.aligned > c->sd->align_attr) c->sd->align_attr = at.attr.aligned;
        if (at.attr.packed) c->sd->packed = 1;
    }
    if (!perr) class_end(c);
    cx_access = sa;
    if (!perr && !nested) finish_pending(from);
    cx_scope = sv;
    cx_cls = svc;
    cx_uneval = su; cx_nogt = sg; cx_langc = lc; cx_limit = sl;
    cx_this_type = st;
}

/* struct X, struct X { ... } and so on as a decl-specifier */
Type *cx_class_spec(CxSpec *s)
{
    Token *t = cur();
    TokenKind k = peek();
    int un = k == TOK_UNION, dflt = k == TOK_CLASS ? AC_PRIVATE : AC_PUBLIC;
    CxSpec at;
    CxName n;
    CxClass *c = 0;
    P++;
    cx_clear_spec(&at);
    cx_attrs(&at);
    if (perr) return ty_int;
    n.kind = NM_NONE; n.scope = 0; n.tmpl = 0; n.type = 0; n.name = 0; n.cls = 0;
    Token *nt = cur();
    if (peek() == TOK_IDENT || peek() == TOK_COLCOL) { if (!cx_parse_name(&n, 0)) return ty_int; }
    nt = n.kind != NM_NONE ? n.tok : nt;
    if (n.kind != NM_NONE && n.kind != NM_ID && n.kind != NM_CTOR) { cx_err(nt, "expected the name of a class"); return ty_int; }
    int def = peek() == TOK_LBRACE || peek() == TOK_COLON ||
              (peek() == TOK_IDENT && cur()->text == cx_n_final && (peek_at(1) == TOK_LBRACE || peek_at(1) == TOK_COLON));
    if (!def) {
        CxLook lk;
        CxSym *r = 0;
        if (n.kind == NM_NONE) { cx_err(nt, "expected the name of a class or '{', got '%k'", nt); return ty_int; }
        if (n.tmpl) {
            c = cx_class_of(n.type);
            if (!c) { cx_err(nt, "'%t' is not a class", n.type); return ty_int; }
            s->elab = c->sym;
            return n.type;
        }
        if (n.scope) {
            if (!cx_qual_access(nt)) return ty_int;
            if (!cx_lookup_in(n.scope, n.name, &lk, 1)) { cx_err(nt, "'%s' is not a member of '%y'", n.name, n.scope->sym); return ty_int; }
            if (cx_look_amb(&lk, n.name, nt)) return ty_int;
            r = lk.sym;
        } else if (peek() == TOK_SEMI && !(s->sp & SP_FRIEND)) {
            /* struct X; declares it here */
            CxBind *b = cx_find_here(cx_scope, n.name);
            if (b) r = b->tag ? b->tag : b->sym;
            if (r && (r->fl & SF_INJECTED)) r = 0;
            if (r) { r = cx_strip_using(r); if (r->kind != CS_CLASS && r->kind != CS_ENUM && r->kind != CS_TYPEDEF) r = 0; }
        } else if (s->sp & SP_FRIEND) {
            /* a friend is looked for up to the namespace around */
            for (CxScope *sc = cx_scope; sc && !r; sc = sc->up) {
                CxBind *b = cx_find_here(sc, n.name);
                if (b) { r = b->tag ? b->tag : b->sym; r = cx_strip_using(r); if (r && r->kind != CS_CLASS && r->kind != CS_TYPEDEF && r->kind != CS_TMPL) r = 0; }
                if (sc->kind == SC_NS) break;
            }
        } else if (cx_lookup(n.name, &lk, 1)) { if (cx_look_amb(&lk, n.name, nt)) return ty_int; r = lk.sym; }
        r = cx_strip_using(r);
        if (r) {
            if (r->kind == CS_TMPL && (s->sp & SP_FRIEND)) { cx_err(nt, "the template '%s' without its arguments", n.name); return ty_int; }
            if (r->kind != CS_CLASS) { cx_err(nt, r->kind == CS_TYPEDEF ? "'%s' is a typedef, not the name of a class" : "'%s' was declared as something else than a class", n.name); return ty_int; }
            if (lk.in) cx_check_access(r, lk.in, 0, nt);
            if (perr) return ty_int;
            if ((r->cls->is_union != 0) != (un != 0)) { cx_err(nt, "'%s' was declared as a %s", n.name, r->cls->is_union ? "union" : "class or struct"); return ty_int; }
            if (!(s->sp & SP_FRIEND) && peek() == TOK_SEMI) r->fl &= ~(uint32_t)SF_HIDDEN;
            s->elab = r;
            return r->type;
        }
        CxScope *in = cx_scope;
        if (s->sp & SP_FRIEND) in = cx_ns_of(in);
        else if (peek() != TOK_SEMI) while (in->kind != SC_NS && in->kind != SC_BLOCK) in = in->up;
        c = cx_new_class(n.name, un, in, nt);
        if (s->sp & SP_FRIEND) c->sym->fl |= SF_HIDDEN;
        cx_add(in, c->sym, nt);
        s->elab = c->sym;
        return c->type;
    }
    CxScope *in = n.scope && !n.tmpl ? cx_qual_home(n.scope, n.name, 0, cx_scope, nt) : n.scope ? n.scope : cx_scope;
    if (!in) return ty_int;
    if (n.tmpl) {
        c = cx_class_of(n.type);
        if (!c) { cx_err(nt, "'%t' is not a class", n.type); return ty_int; }
        if (c->complete || c->defining) { cx_err(nt, "redefinition of '%y'", c->sym); return ty_int; }
    } else if (n.kind != NM_NONE) {
        CxBind *b = cx_find_here(in, n.name);
        CxSym *r = b ? (b->tag ? b->tag : b->sym) : 0;
        if (r && (r->fl & SF_INJECTED)) r = 0;
        if (r && r->kind == CS_CLASS) {
            c = r->cls;
            if (c->complete || c->defining) { cx_err(nt, "redefinition of '%y'", r); return ty_int; }
            if ((c->is_union != 0) != (un != 0)) { cx_err(nt, "'%s' was declared as a %s", n.name, c->is_union ? "union" : "class or struct"); return ty_int; }
            r->fl &= ~(uint32_t)SF_HIDDEN;
            r->line = nt->line; r->file = nt->file;
        } else if (n.scope) { cx_err(nt, "'%s' is not a class declared in '%y'", n.name, n.scope->sym); return ty_int; }
        else {
            c = cx_new_class(n.name, un, in, nt);
            cx_add(in, c->sym, nt);
            if (perr) return ty_int;
        }
    } else c = cx_new_class(0, un, in, t);
    c->sd->align_attr = at.attr.aligned;
    if (at.attr.packed) c->sd->packed = 1;
    s->defines = 1;
    cx_class_define(c, dflt);
    return c->type;
}

/* ------------------------------------------------------------------ */
/* the layout */
typedef struct LSub LSub;
struct LSub { CxClass *c; LSub *up, *claim, *next; int virt; uint32_t rel, off; int done; };
static LSub *ls_head, *ls_tail;
static LSub *ls_virt(CxClass *c)
{
    for (LSub *s = ls_head; s; s = s->next) if (s->virt && s->c == c) return s;
    return 0;
}
typedef struct { CxClass *c; uint32_t off; } Emp;
static Emp *emp;                /* the empty classes placed so far: two of one type never share an address */
static int nemp, capemp;
/* as g++ has it: what is in a member or base that is not empty itself is only noted up to the size of the
 * biggest empty class of the file so far: nothing else could come there (nearly true: the layout shows it) */
static uint32_t emp_big, emp_max;

static int emp_type(Type *t, uint32_t off, int add);

/* s's direct base k, not virtual */
static LSub *ls_kid(LSub *s, CxClass *k)
{
    for (LSub *x = s ? s->next : 0; x; x = x->next) if (x->up == s && !x->virt && x->c == k) return x;
    return 0;
}
/* the empty classes inside a k at off: add = 0: is one of them there already?  vb: k is a complete object;
 * s: which base it is of the class that is laid out (a virtual base it shares its table with is at its place) */
static int emp_walk(CxClass *k, uint32_t off, int vb, int add, LSub *s)
{
    if (!k->has_empty || (add && off > emp_max)) return 0;
    if (k->is_empty) {
        int have = 0;
        for (int i = 0; i < nemp && !have; i++) if (emp[i].c == k && emp[i].off == off) have = 1;
        if (have && !add) return 1;
        if (!have && add) { emp = (Emp *)cc_grow(emp, nemp, &capemp, (uint32_t)sizeof(Emp)); emp[nemp].c = k; emp[nemp++].off = off; }
    }
    for (int i = 0; i < k->nbases; i++) if (!k->bases[i].virt && emp_walk(k->bases[i].cls, off + k->bases[i].off, 0, add, ls_kid(s, k->bases[i].cls))) return 1;
    for (CxSym *m = k->members; m; m = m->mnext) if (m->kind == CS_FIELD && emp_type(m->type, off + m->field->offset, add)) return 1;
    if (vb) for (int i = 0; i < k->nvb; i++) if (emp_walk(k->vb[i].cls, off + k->vb[i].off, 0, add, 0)) return 1;
    if (s && k->primary_virt) {
        LSub *v = ls_virt(k->primary);
        if (v && v->claim == s && emp_walk(k->primary, off, 0, add, v)) return 1;
    }
    return 0;
}
static int emp_type(Type *t, uint32_t off, int add)
{
    uint32_t n = 1;
    if (cx_is_ref(t)) return 0;
    for (; t->kind == T_array; t = t->elem) n *= t->arr_len;
    CxClass *k = cx_class_of(t);
    if (!k || !k->has_empty) return 0;
    uint32_t sz = k->sd->size;
    for (uint32_t i = 0; i < n && i < 65536; i++) if (emp_walk(k, off + i * sz, 1, add, 0)) return 1;
    return 0;
}

typedef struct { uint32_t dsize, size, al; unsigned long long bit; } Lay;
static uint32_t put_base(Lay *l, CxClass *b, LSub *s)
{
    uint32_t al = b->nvalign ? b->nvalign : 1, o;
    if (b->is_empty) {
        o = 0;
        if (emp_walk(b, 0, 0, 0, s)) {
            o = align_up(l->dsize, al);
            while (emp_walk(b, o, 0, 0, s)) o += al;
        }
        if (o + b->sd->size > l->size) l->size = o + b->sd->size;
    } else {
        o = align_up(l->dsize, al);
        while (emp_walk(b, o, 0, 0, s)) o += al;
        l->dsize = o + b->nvsize;
        if (l->dsize > l->size) l->size = l->dsize;
        l->bit = (unsigned long long)l->dsize * 8;
    }
    emp_max = b->is_empty ? ~0u : emp_big;
    emp_walk(b, o, 0, 1, s);
    if (al > l->al) l->al = al;
    return o;
}
static void put_field(CxClass *c, Lay *l, CxSym *m)
{
    StructDef *sd = c->sd;
    Field *f = m->field;
    int ref = cx_is_ref(f->type);
    CxClass *k = ref ? 0 : cx_class_of(elem_of(f->type));
    uint32_t fs = ref ? 8 : cc64_size(f->type), ta = ref ? 8 : cc64_align(f->type), fa = ta;
    if ((sd->packed || f->packed) && !(k && !k->is_pod)) fa = 1;
    if (f->align_attr > fa) fa = f->align_attr;
    if (sd->pack && fa > sd->pack) fa = sd->pack;
    if (f->is_bitfield) {
        /* as in C (struct_layout() in parse64_decl.c) */
        unsigned long long ub = (unsigned long long)fa * 8;
        uint32_t w = (uint32_t)f->bit_width;
        if (sd->is_union) {
            f->offset = 0; f->bit_off = 0;
            if ((w + 7) / 8 > l->size) l->size = (w + 7) / 8;
        } else if (w == 0) {
            l->bit = (l->bit + ta * 8ULL - 1) / (ta * 8ULL) * (ta * 8ULL);
            f->offset = (uint32_t)(l->bit / 8); f->bit_off = 0;
        } else {
            int pk = ((sd->packed || f->packed) && fa == 1) || sd->pack;
            if (!pk && (l->bit % ub) + w > (unsigned long long)fs * 8) l->bit = (l->bit + ub - 1) / ub * ub;
            if (fa > 1 && !pk) {
                f->offset = (uint32_t)(l->bit / ub * fa);
                f->bit_off = (int)(l->bit - (unsigned long long)f->offset * 8);
                f->bit_unit = (int)fs;
            } else {
                f->offset = (uint32_t)(l->bit / 8);
                f->bit_off = (int)(l->bit % 8);
            }
            l->bit += w;
        }
        if (w && (sd->is_union || fa == 1 || sd->pack || !f->bit_unit)) {
            int need = f->bit_off + (int)w;
            f->bit_unit = need <= 8 ? 1 : need <= 16 ? 2 : need <= 32 ? 4 : need <= 64 ? 8 : 9;
        } else if (w && !sd->is_union && f->offset + (uint32_t)f->bit_unit > 0) {
            /* the unit must not reach over what follows in a class laid out more tightly than in C: the
             * smallest one that holds the bits */
            int need = f->bit_off + (int)w;
            while (need > 8 && f->bit_off >= 8) { f->offset++; f->bit_off -= 8; need -= 8; }
            f->bit_unit = need <= 8 ? 1 : need <= 16 ? 2 : need <= 32 ? 4 : need <= 64 ? 8 : 9;
        }
        if (!sd->is_union) {
            l->dsize = (uint32_t)((l->bit + 7) / 8);
            if (l->dsize > l->size) l->size = l->dsize;
        }
        if (f->name && fa > l->al) l->al = fa;
        return;
    }
    int nua = (m->val & 1) && k && f->type->kind != T_array;
    uint32_t used = nua && !k->is_pod ? (k->nvsize > k->dsize ? k->nvsize : k->dsize) : fs;
    if (sd->is_union) {
        f->offset = 0;
        if (nua && k->is_empty) used = fs;
        if (used > l->size) l->size = used;
        if (used > l->dsize) l->dsize = used;
    } else if (nua && k->is_empty) {
        uint32_t o = 0;
        if (emp_type(f->type, 0, 0)) {
            o = align_up((uint32_t)(l->bit / 8), fa);     /* behind a bit-field: in its last byte, as g++ has it */
            while (emp_type(f->type, o, 0)) o += fa;
        }
        f->offset = o;
        if (o + fs > l->size) l->size = o + fs;
        emp_max = ~0u;
        emp_type(f->type, o, 1);
    } else {
        uint32_t o = align_up((uint32_t)((l->bit + 7) / 8), fa);
        while (emp_type(f->type, o, 0)) o += fa;
        f->offset = o;
        l->dsize = o + used;
        l->bit = (unsigned long long)l->dsize * 8;
        if (l->dsize > l->size) l->size = l->dsize;
        emp_max = emp_big;
        emp_type(f->type, o, 1);
    }
    if (fa > l->al) l->al = fa;
}

/* the subobjects, for virtual bases: which class claims a nearly empty virtual base as its primary one */
static LSub *ls_grow(CxClass *c, LSub *up, int virt, uint32_t rel)
{
    LSub *s = (LSub *)zalloc(sizeof(LSub));
    s->c = c; s->up = up; s->virt = virt; s->rel = rel;
    if (ls_tail) ls_tail->next = s; else ls_head = s;
    ls_tail = s;
    for (int i = 0; i < c->nbases; i++) {
        CxBase *b = &c->bases[i];
        if (b->virt && ls_virt(b->cls)) continue;
        ls_grow(b->cls, s, b->virt, b->virt ? 0 : b->off);
    }
    return s;
}
static uint32_t ls_abs(LSub *s)
{
    if (s->virt) return s->claim ? ls_abs(s->claim) : s->off;
    return s->up ? ls_abs(s->up) + s->rel : 0;
}

/* an empty base, not in a virtual one, that is not at the start; or an empty member of a base there */
static int far_empty(CxClass *k, uint32_t off, int own)
{
    for (int i = 0; i < k->nbases; i++) {
        CxBase *b = &k->bases[i];
        if (!b->virt && ((b->cls->is_empty && off + b->off) || far_empty(b->cls, off + b->off, 0))) return 1;
    }
    for (CxSym *m = own ? 0 : k->members; m; m = m->mnext) {
        CxClass *e = m->kind == CS_FIELD && !cx_is_ref(m->type) ? cx_class_of(elem_of(m->type)) : 0;
        if (e && ((e->is_empty && (off + m->field->offset || m->type->kind == T_array)) || far_empty(e, off + m->field->offset, 0))) return 1;
    }
    return 0;
}

void cx_class_layout(CxClass *c)
{
    Lay l;
    StructDef *sd = c->sd;
    Field *tail = 0;
    l.dsize = 0; l.size = 0; l.bit = 0;
    l.al = sd->align_attr > 1 ? sd->align_attr : 1;
    nemp = 0;
    sd->fields = 0;
    sd->nfields = 0;
    /* the primary base: the first direct non-virtual base with a virtual table, else a nearly empty
     * virtual one that no other class claims, else the first nearly empty virtual one */
    c->primary = 0;
    c->primary_virt = 0;
    LSub *root = 0;
    if (c->dyn) {
        for (int i = 0; i < c->nbases && !c->primary; i++) if (!c->bases[i].virt && c->bases[i].cls->dyn) c->primary = c->bases[i].cls;
        if (c->nvb) {
            ls_head = ls_tail = 0;
            root = ls_grow(c, 0, 0, 0);
            for (LSub *s = root->next; s; s = s->next)
                if (s->c->primary && s->c->primary_virt) { LSub *v = ls_virt(s->c->primary); if (v && !v->claim) v->claim = s; }
            if (!c->primary) {
                LSub *first = 0, *free = 0;
                for (LSub *s = root->next; s; s = s->next) {
                    if (!s->virt || !s->c->nearly) continue;
                    if (!first) first = s;
                    if (!s->claim && !free) free = s;
                }
                LSub *v = free ? free : first;
                if (v) { c->primary = v->c; c->primary_virt = 1; v->claim = root; }
            }
        }
        if (!c->primary) {
            Field *f = (Field *)zalloc(sizeof(Field));
            f->name = "_vptr"; f->type = ptr_to(ty_void);
            sd->fields = tail = f;
            sd->nfields++;
            l.dsize = l.size = 8; l.bit = 64;
            if (l.al < 8) l.al = 8;
        } else put_base(&l, c->primary, c->primary_virt ? ls_virt(c->primary) : ls_kid(root, c->primary));
    }
    for (int i = 0; i < c->nbases; i++) {
        CxBase *b = &c->bases[i];
        if (b->virt) continue;
        b->off = c->primary == b->cls && !c->primary_virt ? 0 : put_base(&l, b->cls, ls_kid(root, b->cls));
        if (!b->cls->is_empty) {
            /* the base as a member of the C struct: how the class is passed depends on what is where */
            Field *f = (Field *)zalloc(sizeof(Field));
            f->type = b->cls->type;
            f->offset = b->off;
            b->fld = f;
            if (tail) tail->next = f; else sd->fields = f;
            tail = f;
            sd->nfields++;
        }
    }
    if (c->nearly && far_empty(c, 0, 1)) c->nearly = 0;
    for (CxSym *m = c->members; m; m = m->mnext) {
        if (m->kind != CS_FIELD) continue;
        put_field(c, &l, m);
        if (tail) tail->next = m->field; else sd->fields = m->field;
        tail = m->field;
        sd->nfields++;
    }
    if (l.dsize > l.size) l.size = l.dsize;
    c->nvsize = c->esize = l.size;
    c->nvalign = l.al;
    uint32_t vend = 0;
    if (c->nvb) {
        for (LSub *s = root->next; s; s = s->next)      /* the direct bases have their places by now */
            if (s->up == root && !s->virt) for (int i = 0; i < c->nbases; i++) if (c->bases[i].cls == s->c && !c->bases[i].virt) s->rel = c->bases[i].off;
        for (LSub *s = root->next; s; s = s->next) if (s->virt && !s->claim) {
            s->off = put_base(&l, s->c, s);
            if (s->c->is_empty && s->off + s->c->esize > vend) vend = s->off + s->c->esize;
        }
        for (int i = 0; i < c->nvb; i++) { LSub *s = ls_virt(c->vb[i].cls); c->vb[i].off = ls_abs(s); }
    }
    c->dsize = l.dsize > vend ? l.dsize : vend;     /* an empty virtual base with something in it (it is not nothing then) counts, too */
    sd->align = l.al;
    sd->size = align_up(l.size ? l.size : 1, l.al);
    if (sd->size < l.size) { cx_err(cx_tok_of(c->sym), "the class '%y' is too large", c->sym); return; }
    if (c->is_pod) { c->nvsize = sd->size; c->dsize = sd->size; }
    if (c->is_empty && sd->size > emp_big) emp_big = sd->size;
    sd->complete = 1;
}

/* at the '}' */
/* a defaulted operator<=> brings a defaulted operator== along when the class names none */
static void add_eq(CxClass *c, CxSym *f)
{
    CxFunc *o = f->fn;
    CxSym *g = cx_new_func(cx_opname(TOK_EQ), cx_with_ret(f->type, ty_bool), f->scope, cx_tok_of(f), FN_PLAIN);
    g->fl = f->fl;
    g->access = f->access;
    g->fn->cls = o->cls;
    g->fn->scope = o->scope;
    g->tinfo = f->tinfo;
    g->fn->op = TOK_EQ;
    g->fn->body = BODY_SYNTH;
    g->fn->nparams = o->nparams;
    g->fn->nreq = o->nreq;
    CxParam *tail = 0;
    for (CxParam *p = o->params; p; p = p->next) {
        CxParam *q = (CxParam *)zalloc(sizeof(CxParam));
        q->type = p->type; q->tok = p->tok; q->name = p->name;
        if (tail) tail->next = q; else g->fn->params = q;
        tail = q;
    }
    cx_add(f->scope, g, cx_tok_of(f));
    if (o->cls) add_member(c, g); else cx_add_friend(c, g);
}
static void implicit_eq(CxClass *c)
{
    CxBind *b = cx_find_here(c->scope, cx_opname(TOK_SPACESHIP));
    int nf = c->nfriends;
    if (cx_find_here(c->scope, cx_opname(TOK_EQ))) return;
    for (int i = 0; i < nf; i++) if (c->friends[i]->kind == CS_FUNC && c->friends[i]->fn->op == TOK_EQ) return;
    for (CxSym *f = b ? b->sym : 0; f; f = f->next) if (f->kind == CS_FUNC && (f->fl & SF_DEFAULTED)) add_eq(c, f);
    for (int i = 0; i < nf; i++) {
        CxSym *f = c->friends[i];
        if (f->kind == CS_FUNC && f->fn->op == TOK_SPACESHIP && (f->fl & SF_DEFAULTED) && f->tinfo == c) add_eq(c, f);
    }
}
static void class_end(CxClass *c)
{
    Token *t = cx_tok_of(c->sym);
    CxSym *last = 0;
    for (CxSym *m = c->members; m; m = m->mnext) if (m->kind == CS_FIELD) {
        if (last && last->type->kind == T_array && cx_arr_of_unknown(last->type)) { cx_err(cx_tok_of(last), "the array '%s' of unknown size is not the last member", last->name); return; }
        last = m;
    }
    implicit_eq(c);
    if (perr) return;
    cx_class_special(c);
    if (perr) return;
    cx_class_layout(c);
    if (perr) return;
    c->limit = cx_limit ? cx_limit : cx_seq;
    c->complete = 1;
    c->defining = 0;
    cx_indef--;
    if (c->dyn) cx_class_virtuals(c, t);
    if (perr) return;
    cx_note_class(c);
}

/* for lambdas: members without a declaration, and the end of a closure class */
void cx_add_member(CxClass *c, CxSym *m) { add_member(c, m); }
CxSym *cx_add_field(CxClass *c, const char *name, Type *ty, Token *t)
{
    CxSym *m = cx_new_sym(CS_FIELD, name, ty, t);
    Field *f = (Field *)zalloc(sizeof(Field));
    f->name = name; f->type = ty; f->cs = m;
    m->field = f;
    m->scope = c->scope;
    add_member(c, m);
    return m;
}
void cx_lambda_end(CxClass *c)
{
    CxScope *sv = cx_scope;
    CxClass *svc = cx_cls;
    cx_scope = c->scope;
    class_end(c);
    cx_scope = sv;
    cx_cls = svc;
    if (perr) return;
    c->is_agg = 0;
    if (!c->nocreate) return;
    CxBind *b = cx_find_here(c->scope, cx_opname(TOK_ASSIGN));
    for (CxSym *f = b ? b->sym : 0; f; f = f->next) f->fl |= SF_DELETED;
    c->triv_cassign = c->triv_massign = 0;
}

/* ------------------------------------------------------------------ */
/* questions about classes */
CxSym *cx_dtor(CxClass *c) { return c->dtor && !(c->dtor->fl & SF_TRIVIAL) ? c->dtor : 0; }
int cx_dtor_nothrow(CxClass *c)
{
    if (!c->dtor) return 1;
    if (c->dtor->fn->toknoex) cx_noexcept_parse(c->dtor);
    return (c->dtor->type->fq & FQ_NOEXCEPT) != 0;
}
int cx_is_trivial_dtor(Type *t)
{
    CxClass *c = cx_is_ref(t) ? 0 : cx_class_of(elem_of(t));
    if (!c) return 1;
    return c->complete && c->triv_dtor && !(c->dtor->fl & SF_DELETED);
}
int cx_is_trivially_copyable(Type *t)
{
    if (cx_is_ref(t)) return 0;
    CxClass *c = cx_class_of(elem_of(t));
    if (!c) return 1;
    if (!c->complete || !c->triv_dtor || (c->dtor->fl & SF_DELETED)) return 0;
    int some = 0;
    CxBind *b = cx_find_here(c->scope, cx_n_ctor);
    for (int k = 0; k < 2; k++) {
        for (CxSym *x = b ? b->sym : 0; x; x = x->next) {
            if (x->kind != CS_FUNC || (x->fl & (SF_DELETED | SF_HIDDEN))) continue;
            int s = k ? assign_kind(c, x) != 0 : ctor_kind(c, x) == CT_COPY || ctor_kind(c, x) == CT_MOVE;
            if (!s) continue;
            if (!(x->fl & SF_TRIVIAL)) return 0;
            some = 1;
        }
        b = cx_find_here(c->scope, cx_opname(TOK_ASSIGN));
    }
    return some;
}
int cx_literal_type(Type *t)
{
    if (cx_is_ref(t) || cx_is_void(t) || cx_is_scalar(t)) return 1;
    CxClass *c = cx_class_of(elem_of(t));
    if (!c) return cx_is_scalar(elem_of(t));
    if (!cx_complete(c->type)) return 0;
    if (c->literal) return c->literal == 1;
    c->literal = 1;                     /* a pointer to itself inside asks again */
    int ok = c->triv_dtor || (cc_cxx >= 20 && (c->dtor->fl & SF_CONSTEXPR));
    if (ok && !c->is_agg && !c->lam) {
        CxBind *b = cx_find_here(c->scope, cx_n_ctor);
        int any = 0;
        for (CxSym *x = b ? b->sym : 0; x; x = x->next) {
            if (x->kind == CS_TMPL) { any = 1; continue; }
            int k = x->kind == CS_FUNC ? ctor_kind(c, x) : -1;
            /* "= default" makes it constexpr, too, when it can be: the evaluator says so when it cannot */
            if (x->kind == CS_FUNC && (x->fl & (SF_CONSTEXPR | SF_DEFAULTED)) && !(x->fl & SF_DELETED) && k != CT_COPY && k != CT_MOVE) any = 1;
        }
        if (!any) ok = 0;
    }
    for (int i = 0; i < c->nbases && ok; i++) ok = cx_literal_type(c->bases[i].cls->type);
    for (CxSym *m = c->members; m && ok; m = m->mnext) if (m->kind == CS_FIELD) ok = !(cx_cv(m->type) & 2) && cx_literal_type(m->type);
    if (c->nvb) ok = 0;
    c->literal = ok ? 1 : 2;
    return ok;
}
/* passed and returned as nothing: a class with nothing but empty classes in it */
int cx_abi_empty(Type *t)
{
    if (cx_is_ref(t)) return 0;
    if (t->kind == T_array) return !t->arr_len || cx_abi_empty(t->elem);
    CxClass *c = cx_class_of(t);
    if (!c || c->dyn) return 0;
    if (c->is_empty) return 1;
    for (int i = 0; i < c->nbases; i++) if (!cx_abi_empty(c->bases[i].cls->type)) return 0;
    for (CxSym *m = c->members; m; m = m->mnext) {
        if (m->kind != CS_FIELD) continue;
        if (m->field->is_bitfield) { if (m->name || m->field->bit_width) return 0; continue; }
        if (!cx_abi_empty(m->type)) return 0;
    }
    return 1;
}
int cx_const_default(CxClass *c)
{
    CxSym *d = cx_find_ctor(c, CT_DEFAULT);
    if (d && (d->fl & SF_USERPROV)) return 1;
    int fields = 0, init = 0;
    for (int i = 0; i < c->nbases; i++) if (!cx_const_default(c->bases[i].cls)) return 0;
    for (CxSym *m = c->members; m; m = m->mnext) {
        if (m->kind != CS_FIELD || (!m->name && m->field->is_bitfield)) continue;
        fields++;
        if (m->tokinit) { init++; continue; }
        CxClass *k = cx_is_ref(m->type) ? 0 : cx_class_of(elem_of(m->type));
        if (k && cx_const_default(k)) { init++; continue; }
        if (!c->is_union) return 0;
    }
    return !c->is_union || !fields || init > 0;
}
/* a defaulted function without noexcept: none of what it calls throws */
int cx_nothrow_special(CxSym *f)
{
    CxClass *c = f->fn->cls;
    if (f->fn->toknoex) cx_noexcept_parse(f);
    if (f->type->fq & FQ_NOEXCEPT) return 1;
    if (!c || !(f->fl & (SF_IMPLICIT | SF_DEFAULTED)) || f->fn->toknoex) return 0;
    if (f->fn->inherited) return 0;
    if (!c->complete) return 0;
    if (f->fl & SF_TRIVIAL) return 1;
    int k = defaultable(c, f);
    if (k < 0 || k == 100) return 0;
    for (int i = 0; i < c->nbases + c->nvb; i++) {
        CxClass *b = i < c->nbases ? c->bases[i].cls : c->vb[i - c->nbases].cls;
        CxSym *g = sub_special(b, k);
        if (!g || !cx_nothrow_special(g)) return 0;
        if (k <= SM_MOVE && !cx_dtor_nothrow(b)) return 0;
    }
    for (CxSym *m = c->members; m; m = m->mnext) {
        if (m->kind != CS_FIELD || (!m->name && m->field->is_bitfield)) continue;
        CxClass *b = cx_is_ref(m->type) ? 0 : cx_class_of(elem_of(m->type));
        if (k == SM_DEF && m->tokinit) { Node *n = cx_nsdmi(m, cx_tok_of(m)); if (perr) return 0; if (n && !cx_noexcept_of(n)) return 0; continue; }
        if (!b) continue;
        /* a const member is copied where the others are moved */
        CxSym *g = sub_special(b, k == SM_MOVE && (cx_cv(elem_of(m->type)) & 1) ? SM_COPY : k);
        if (!g || !cx_nothrow_special(g)) return 0;
        if (k <= SM_MOVE && !cx_dtor_nothrow(b)) return 0;
    }
    return 1;
}
