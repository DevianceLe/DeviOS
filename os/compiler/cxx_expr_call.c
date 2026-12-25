/* cxx_expr_call.c -- calls, . and ->, builtin functions and the type traits. */
#include "cxx_expr.h"

/* ------------------------------------------------------------------ */
/* calls */
/* a call through a pointer to a function f (a prvalue) */
static Node *ptr_call(Node *f, Node *args, Token *t)
{
    Type *ft = f->type->ptr_to;
    Node *head = 0, *tail = 0, *nx;
    Node *p = ft->fparams;
    for (Node *a = args; a && !perr; a = nx) {
        nx = a->next;
        Node *x = nx ? cx_copy(a) : a, *r;
        if (p) { r = cx_convert(x, p->type, 0, t); p = p->next; }
        else if (!ft->fvariadic) { cx_err(t, "too many arguments for a function of type '%t'", ft); return f; }
        else {
            if (cx_is_ilist(x)) { cx_err(t, "a braced list as an argument for '...'"); return f; }
            if (cx_is_class(x->type)) { if (cx_class_of(x->type)->nontriv_call) { cx_err(t, "an object of the type '%t' goes through '...'", x->type); return f; } r = x->cat == CAT_PR ? x : cx_class_copy(x, cx_setcv(x->type, 0), t); }
            else { r = cx_rvalue(x); if (!perr) r = cx_is_flt(r->type) ? (r->type->size == 4 ? cx_cast(r, ty_double) : r) : cx_is_nullptr(r->type) ? cx_cast(r, ptr_to(ty_void)) : prom(r); }
        }
        if (perr) return f;
        if (r->next || r == a) r = cx_copy(r);
        if (tail) tail->next = r; else head = r;
        tail = r;
    }
    if (perr) return f;
    if (p) { cx_err(t, "too few arguments for a function of type '%t'", ft); return f; }
    Type *ret = ft->fret, *rt = cx_noref(ret);
    int cat = !cx_is_ref(ret) ? CAT_PR : ret->cx == CX_LREF || rt->kind == T_func ? CAT_LV : CAT_XV;
    if (cat == CAT_PR && cx_is_class(rt)) { if (!cx_uneval && !cx_need_complete(rt, t)) return f; }
    else if (cat == CAT_PR) rt = cx_setcv(rt, 0);
    Node *n = cx_mk(N_call, rt, cat, t);
    n->a = f;
    n->params = head;
    n->ival = (uint32_t)cx_nargs(head);
    return n;
}
static Node *call_over(Node *f, Node *args, Token *t)
{
    CxSet set = *NSET(f);
    CxIcs *ics = 0;
    if (!(f->cxf & (CXF_QUAL | CXF_NOADL | CXF_PAREN)) && !f->a) cx_adl(f->name, args, &set);
    if (perr) return cx_zero(t);
    if (!set.n) { cx_err(t, "'%s' was not declared in this scope", f->name); return cx_zero(t); }
    CxSym *g = cx_resolve(&set, f->a, args, 0, &ics, t, f->name);
    if (!g) return cx_zero(t);
    if (f->optype) {
        CxSym *orig = g;
        for (int i = 0; i < set.n; i++) if (cx_strip_using(set.v[i]) == g) orig = set.v[i];
        cx_check_access(orig, cx_class_of(f->optype), f->a && !(f->cxf & CXF_IMPLICIT) ? f->a->type : f->a ? f->a->type : 0, t);
        if (perr) return cx_zero(t);
    }
    Node *obj = f->a;
    if (obj && (g->fl & SF_STATIC)) {
        Node *r = cx_call_fn(g, 0, args, ics, 0, t);
        return !perr && cx_has_effects(obj) ? comma(obj, r, t) : r;
    }
    return cx_call_fn(g, obj, args, ics, f->cxf & CXF_QUAL, t);
}
Node *cx_call(Node *f, Node *args, Token *t)
{
    if (NK(f) == N_cxover) return call_over(f, args, t);
    if (NK(f) == N_cxpmcall) {
        /* (o.*p)(args) */
        Node pf = *f;
        pf.type = ptr_to(f->type);
        Node *n = ptr_call(&pf, args, t);
        if (!perr) n->a = f;
        return n;
    }
    if (cx_is_class(f->type)) return cx_call_object(f, args, t);
    f = cx_rvalue(f);
    if (perr) return cx_zero(t);
    if (!cx_is_ptr(f->type) || f->type->ptr_to->kind != T_func) { cx_err(t, "'%t' cannot be called: it is no function", f->type); return cx_zero(t); }
    if (f->kind == N_cast && f->a->kind == N_ident && f->a->cs && f->a->cs->kind == CS_FUNC && f->a->type->kind == T_func) return cx_call_fn(f->a->cs, 0, args, 0, 0, t);
    return ptr_call(f, args, t);
}
Node *call(Node *f, Token *t)
{
    P++;
    Node *args = cx_args(TOK_RPAR);
    return perr ? cx_zero(t) : cx_call(f, args, t);
}

/* ------------------------------------------------------------------ */
/* . and -> */
static Node *pseudo_dtor(Node *obj, Type *ty, Token *t)
{
    expect(TOK_LPAR, "(");
    expect(TOK_RPAR, ")");
    if (perr) return obj;
    CxClass *c = cx_class_of(obj->type);
    Type *whole = obj->type;
    if (!c) {
        if (ty && !cx_same_uq(cx_setcv(ty, 0), cx_setcv(obj->type, 0))) { cx_err(t, "'~%t' for an object of type '%t'", ty, obj->type); return obj; }
        Node *n = cx_mk(N_cast, ty_void, CAT_PR, t);
        n->a = obj;
        return n;
    }
    if (ty && cx_class_of(ty) && cx_class_of(ty) != c) { obj = cx_to_base(obj, cx_class_of(ty), t, 0); if (perr) return obj; c = cx_class_of(ty); }
    if (!cx_need_complete(c->type, t)) return obj;
    if (c->dtor) {
        cx_check_access(c->dtor, c, whole, t);
        if (c->dtor->fl & SF_DELETED) { cx_err(t, "use of the deleted function '%y'", c->dtor); return obj; }
    }
    if (obj->cat == CAT_PR) obj = cx_materialize(obj);
    if (!cx_dtor(c)) {
        Node *n = cx_mk(N_cast, ty_void, CAT_PR, t);
        n->a = obj;
        return n;
    }
    Node *n = cx_mk(N_cxdtor, ty_void, CAT_PR, t);
    n->a = cx_addr_of(obj);
    n->cs = c->dtor;
    if (c->dtor->fl & SF_VIRTUAL) n->cxf |= CXF_VIRT;
    return n;
}
Node *member_access(Node *obj, int arrow, Token *t)
{
    if (perr) return obj;
    P++;
    if (cx_is_ilist(obj)) { cx_err(t, "a braced list has no members"); return obj; }
    if (arrow) {
        /* operator-> until a pointer comes out */
        for (int i = 0; obj->type && cx_is_class(obj->type) && !perr; i++) {
            if (i > 64) { cx_err(t, "'operator->' never ends"); return obj; }
            if (!cx_need_complete(obj->type, t)) return obj;
            CxLook lk;
            if (!cx_lookup_class(cx_class_of(obj->type), cx_opname(TOK_ARROW), &lk, 0)) {
                cx_err(t, "'->' on the type '%t', which has no 'operator->'", obj->type);
                return obj;
            }
            obj = cx_call_member(obj, cx_opname(TOK_ARROW), 0, t);
        }
        obj = cx_rvalue(obj);
        if (perr) return obj;
        if (!cx_is_ptr(obj->type)) { cx_err(t, "'->' on the type '%t', which is no pointer", obj->type); return obj; }
        if (cx_is_void(obj->type->ptr_to)) { cx_err(t, "'->' on a pointer to 'void'"); return obj; }
        obj = cx_lref(obj, CAT_LV);
    }
    if (NK(obj) == N_cxover) { obj = cx_rvalue(obj); if (perr) return obj; }
    accept(TOK_TEMPLATE);
    /* p->~T() */
    CxClass *c = cx_class_of(obj->type);
    if (!c) {
        CxName n;
        if (peek() == TOK_TILDE || ((peek() == TOK_IDENT || peek() == TOK_COLCOL) && cx_is_scalar(obj->type))) {
            if (peek() == TOK_TILDE && peek_at(1) != TOK_IDENT && peek_at(1) != TOK_DECLTYPE) { cx_err(cur(), "expected a type name after '~'"); return obj; }
            if (peek() == TOK_IDENT && peek_at(1) == TOK_COLCOL && peek_at(2) == TOK_TILDE) P += 2;         /* p->T::~T() */
            if (peek() == TOK_TILDE) { if (!cx_parse_name(&n, 0)) return obj; return pseudo_dtor(obj, n.type, t); }
        }
        cx_err(t, "a request for the member '%k' of the type '%t', which is no class", cur(), obj->type);
        return obj;
    }
    if (!cx_need_complete(obj->type, t)) return obj;
    CxName n;
    CxLook lk;
    if (peek() == TOK_TILDE && peek_at(1) == TOK_IDENT && c->sym && c->sym->name == T[P + 1].text) { P += 2; return pseudo_dtor(obj, c->type, t); }
    cx_first_in = c;
    int ok = cx_parse_name(&n, 0);
    if (!ok || !cx_qual_access(n.tok)) return obj;
    if (n.kind == NM_DTOR) {
        Node *d = pseudo_dtor(obj, n.type, t);
        if (n.scope && !perr) d->cxf &= ~CXF_VIRT;         /* p->A::~A() */
        return d;
    }
    if (n.kind == NM_CTOR) { n.kind = NM_ID; if (n.cls) { cx_err(n.tok, "a constructor cannot be called by name"); return obj; } }
    CxClass *in = c;
    if (n.scope) {
        if (!n.cls) { cx_err(n.tok, "'%y' is not a class", n.scope->sym); return obj; }
        in = n.cls;
        if (in != c && !cx_derives(c, in)) { cx_err(n.tok, "'%y' is not a base of '%t'", in->sym, obj->type); return obj; }
    }
    if (n.kind == NM_CONV) {
        /* x.operator T() */
        for (int i = 0; i < in->convs.n; i++) {
            CxSym *f = cx_strip_using(in->convs.v[i]);
            if (f->kind == CS_TMPL) f = cx_tmpl_conv(f, n.type, obj, 0);
            if (perr) return obj;
            if (f && f->kind == CS_FUNC && cx_same(f->type->fret, n.type)) {
                CxSet s;
                s.v = 0; s.n = 0; s.cap = 0; s.adl = 0; s.targs = 0;
                cx_set_add(&s, f);
                Node *o = over_node(&s, n.name, t);
                o->a = obj; o->optype = in->type; o->cxf |= CXF_NOADL;
                return o;
            }
        }
        cx_err(n.tok, "'%t' has no conversion function to '%t'", obj->type, n.type);
        return obj;
    }
    if (n.tmpl) { cx_err(n.tok, "'%s' is a type", n.name); return obj; }
    if (!cx_lookup_class(in, n.name, &lk, 0)) {
        cx_err(n.tok, "'%t' has no member named '%s'", in->type, n.name);
        return obj;
    }
    if (lk.ambiguous) { cx_err(n.tok, "the member '%s' is ambiguous: '%y' and '%y'", n.name, cx_strip_using(lk.sym), lk.amb ? cx_strip_using(lk.amb) : 0); return obj; }
    CxSym *m = cx_strip_using(lk.sym);
    if (m->kind == CS_FUNC || (m->kind == CS_TMPL && lk.set.n)) {
        CxSet s = lk.set;
        if (!s.n) cx_set_add(&s, lk.sym);
        s.targs = n.targs;
        if (peek() == TOK_LT && m->kind == CS_TMPL) { s.targs = cx_tmpl_explicit(&s, t); if (perr) return obj; }
        Node *o = over_node(&s, n.name, t);
        o->a = obj;
        o->optype = in->type;
        o->cxf |= CXF_NOADL | (n.scope ? CXF_QUAL : 0);
        return o;
    }
    if (m->kind == CS_TYPEDEF || m->kind == CS_CLASS || m->kind == CS_ENUM) { cx_err(n.tok, "'%s' is a type", n.name); return obj; }
    cx_check_access(lk.sym, in, obj->type, n.tok);
    if (perr) return obj;
    if (in != c && (m->kind == CS_FIELD)) obj = cx_to_base(obj, in, t, 0);
    return cx_member(obj, lk.sym, lk.cls ? lk.cls : in, n.tok);
}

/* a.*p and a->*p */
Node *ptr_member(Node *a, Node *p, int arrow, Token *t)
{
    if (perr) return a;
    if (arrow) {
        if (cx_udt(a) || cx_udt(p)) { Node *r = cx_oper(TOK_ARROWSTAR, &a, &p, CXF_ORDER, t); if (r || perr) return r ? r : a; }
        a = cx_deref(a, t);
        if (perr) return a;
    }
    p = cx_rvalue(p);
    if (perr) return a;
    if (!cx_is_memptr(p->type) && !cx_is_memfn(p->type)) { cx_err(t, "'%s' needs a pointer to a member, not '%t'", arrow ? "->*" : ".*", p->type); return a; }
    CxClass *c = cx_class_of(p->type->mcls), *d = cx_class_of(a->type);
    if (!d || !c || (c != d && !(cx_complete(a->type) && cx_derives(d, c)))) { cx_err(t, "the member pointer '%t' does not fit an object of type '%t'", p->type, a->type); return a; }
    if (a->cat == CAT_PR) a = cx_materialize(a);
    a = cx_to_base(a, c, t, 0);
    if (perr) return a;
    if (cx_is_memptr(p->type)) {
        Type *ty = cx_addcv(p->type->ptr_to, cx_cv(a->type));
        Node *b = cx_mk(N_cast, ptr_to(cx_setcv(ty_char, cx_cv(a->type))), CAT_PR, t);
        b->a = cx_addr_of(a);
        Node *s = mkbin(OP_ADD, b, cx_cast(p, ty_long), b->type, t);
        s->cxf2 = 1;
        Node *q = cx_mk(N_cast, ptr_to(ty), CAT_PR, t);
        q->a = s;
        return cx_lref(q, a->cat == CAT_LV ? CAT_LV : CAT_XV);
    }
    Type *ft = p->type->ptr_to;
    if ((cx_cv(a->type) & 1) && !(ft->fq & FQ_CONST)) { cx_err(t, "a member function that is not 'const' is called for '%t'", a->type); return a; }
    if ((ft->fq & FQ_LREF) && a->cat != CAT_LV) { cx_err(t, "the member function '%t' needs an lvalue", p->type); return a; }
    if ((ft->fq & FQ_RREF) && a->cat == CAT_LV) { cx_err(t, "the member function '%t' needs an rvalue", p->type); return a; }
    Node *n = cx_mk(N_cxpmcall, ft, CAT_LV, t);
    n->a = cx_addr_of(a);
    n->b = p;
    if (peek() != TOK_RPAR && peek() != TOK_LPAR) cx_err(t, "the member function of '%s' can only be called", arrow ? "->*" : ".*");
    return n;
}

/* ------------------------------------------------------------------ */
/* builtin functions */
static int bi(const char *s, const char *w) { return p_streq(s, w); }
/* a call of a C library function by its plain name */
static Node *lib_call(const char *name, Type *ret, Node *args, int noex, Token *t)
{
    Node *ph = 0, *pt = 0;
    for (Node *a = args; a; a = a->next) { Node *q = cx_param_node(a->type); if (pt) pt->next = q; else ph = q; pt = q; }
    Type *ft = cx_func_type(ret, ph, 0, noex ? FQ_NOEXCEPT : 0);
    Node *f = cx_mk(N_ident, ft, CAT_LV, t), *n = cx_mk(N_call, ret, CAT_PR, t);
    f->name = name;
    f->cxf2 = 2;                        /* the function of that name (cx_raw_fn()) */
    n->a = f;
    n->params = args;
    n->ival = (uint32_t)cx_nargs(args);
    return n;
}
static Node *conv_args(Node *args, Type **ty, int n, Token *t, const char *name)
{
    Node *head = 0, *tail = 0, *nx;
    int i = 0;
    if (cx_nargs(args) != n) { cx_err(t, "'%s' takes %d arguments", name, n); return 0; }
    for (Node *a = args; a && !perr; a = nx, i++) {
        nx = a->next;
        Node *r = cx_convert(cx_copy(a), ty[i], 0, t);
        if (perr) return 0;
        if (r->next) r = cx_copy(r);
        if (tail) tail->next = r; else head = r;
        tail = r;
    }
    return head;
}
/* parse64_expr.c's assign() and the others, in C++ mode */
Node *cx_c_expr(int what)
{
    Node *n = what == 0 ? cx_unary() : what == 1 ? cx_cond() : what == 2 ? cx_assign() : cx_expr();
    if (perr || (NK(n) != N_cxover && cx_is_class(n->type))) return n;
    n = cx_rvalue(n);
    return perr ? n : cx_fold(n);
}
int cx_c_is_type(void) { return cx_is_type_id(); }
Node *builtin(Token *t)
{
    const char *nm = t->text;
    Type *vp = ptr_to(ty_void), *cvp = ptr_to(cx_addcv(ty_void, 1)), *cp = ptr_to(ty_char), *ccp = ptr_to(cx_addcv(ty_char, 1));
    static const struct { const char *name, *sig; } plain[] = {
        { "memcpy", "vvcn" }, { "memmove", "vvcn" }, { "memset", "vvin" }, { "memcmp", "iccn" }, { "memchr", "vcin" },
        { "strlen", "ns" }, { "strcmp", "iss" }, { "strncmp", "issn" }, { "strcpy", "pps" }, { "strncpy", "ppsn" },
        { "strchr", "psi" }, { "strrchr", "psi" }, { "strcat", "pps" }, { "abort", "0" },
    };
    if (p_prefix(nm, "__builtin_"))
        for (uint32_t i = 0; i < sizeof plain / sizeof plain[0]; i++)
            if (p_streq(nm + 10, plain[i].name)) {
                Type *ty[8];
                int n = 0;
                for (const char *s = plain[i].sig; *s; s++) ty[n++] = *s == 'v' ? vp : *s == 'c' ? cvp : *s == 'n' ? ty_ulong : *s == 'i' ? ty_int : *s == 's' ? ccp : *s == 'p' ? cp : ty_void;
                expect(TOK_LPAR, "(");
                Node *a = cx_args(TOK_RPAR);
                if (perr) return cx_zero(t);
                a = conv_args(a, ty + 1, n - 1, t, nm);
                if (perr) return cx_zero(t);
                return lib_call(plain[i].name, ty[0], a, 1, t);
            }
    if (bi(nm, "__builtin_is_constant_evaluated")) {
        expect(TOK_LPAR, "("); expect(TOK_RPAR, ")");
        return cx_mk(N_cxisconst, ty_bool, CAT_PR, t);
    }
    if (bi(nm, "__builtin_addressof")) {
        expect(TOK_LPAR, "(");
        Node *a = cx_assign();
        expect(TOK_RPAR, ")");
        if (perr) return cx_zero(t);
        if (NK(a) == N_cxover || a->type->kind == T_func) return cx_rvalue(a);
        if (a->cat == CAT_PR || bitf(a)) { cx_err(t, "'__builtin_addressof' needs an lvalue"); return a; }
        return cx_addr_of(a);
    }
    if (bi(nm, "__builtin_launder")) {
        expect(TOK_LPAR, "(");
        Node *a = cx_rvalue(cx_assign());
        expect(TOK_RPAR, ")");
        if (!perr && !cx_is_ptr(a->type)) cx_err(t, "'__builtin_launder' needs a pointer");
        return a;
    }
    if (bi(nm, "__builtin_LINE") || bi(nm, "__builtin_COLUMN")) {
        expect(TOK_LPAR, "("); expect(TOK_RPAR, ")");
        cx_loc_used++;
        Token *l = cx_loc_tok ? cx_loc_tok : t;
        return cx_int(bi(nm, "__builtin_LINE") ? l->line : 0, ty_uint, t);
    }
    if (bi(nm, "__builtin_FILE") || bi(nm, "__builtin_FUNCTION")) {
        expect(TOK_LPAR, "("); expect(TOK_RPAR, ")");
        cx_loc_used++;
        Token *l = cx_loc_tok ? cx_loc_tok : t;
        const char *s = bi(nm, "__builtin_FILE") ? (l->file ? l->file : "") : cx_loc_fn ? cx_loc_fn->name : cx_f && cx_f->fn ? cx_f->fn->name : "";
        Node *n = new_strlit_of(s, p_slen(s), cx_addcv(ty_char, 1), t);
        n->cat = CAT_LV;
        return cx_rvalue(n);
    }
    if (bi(nm, "__builtin_bit_cast")) {
        expect(TOK_LPAR, "(");
        Type *ty = cx_type_id();
        expect(TOK_COMMA, ",");
        Node *a = cx_assign();
        expect(TOK_RPAR, ")");
        if (perr) return cx_zero(t);
        if (!cx_need_complete(ty, t) || !cx_need_complete(a->type, t)) return cx_zero(t);
        if (cx_sizeof(ty) != cx_sizeof(a->type)) { cx_err(t, "'__builtin_bit_cast' between types of different sizes"); return cx_zero(t); }
        if (!cx_is_trivially_copyable(ty) || !cx_is_trivially_copyable(a->type)) { cx_err(t, "'__builtin_bit_cast' of a type that cannot be copied bytewise"); return cx_zero(t); }
        Node *n = cx_mk(N_cxbitcast, cx_setcv(ty, 0), CAT_PR, t);
        n->a = a->cat == CAT_PR ? cx_materialize(a) : a;
        return n;
    }
    if (bi(nm, "__builtin_constant_p")) {
        expect(TOK_LPAR, "(");
        Node *a = cx_assign();
        expect(TOK_RPAR, ")");
        if (perr) return cx_zero(t);
        if (cx_is_class(a->type)) return cx_int(0, ty_int, t);
        a = cx_rvalue(a);
        if (perr) return cx_zero(t);
        int k = a->kind == N_intlit || ((cx_is_int(a->type) || cx_is_enum(a->type)) && cx_fold(a)->kind == N_intlit);
        return cx_int(k, ty_int, t);
    }
    if (bi(nm, "__builtin_add_overflow") || bi(nm, "__builtin_sub_overflow") || bi(nm, "__builtin_mul_overflow")) {
        expect(TOK_LPAR, "(");
        Node *a = cx_args(TOK_RPAR), *p[3];
        if (perr) return cx_zero(t);
        if (cx_nargs(a) != 3) { cx_err(t, "'%s' takes 3 arguments", nm); return cx_zero(t); }
        p[0] = cx_copy(a); p[1] = cx_copy(a->next); p[2] = cx_copy(a->next->next);
        for (int i = 0; i < 3; i++) { p[i]->next = 0; p[i] = cx_rvalue(p[i]); if (perr) return cx_zero(t); }
        Type *q = cx_is_ptr(p[2]->type) ? p[2]->type->ptr_to : 0;
        for (int i = 0; i < 2; i++) if (cx_is_enum(p[i]->type) && !cx_is_scoped(p[i]->type)) p[i] = prom(p[i]);
        if (!cx_is_int(p[0]->type) || !cx_is_int(p[1]->type) || !q || !cx_is_int(q) || q->is_bool || (cx_cv(q) & 1) || q->is_i128 || p[0]->type->is_i128 || p[1]->type->is_i128)
            { cx_err(t, "'%s' needs two integers and a pointer to one", nm); return cx_zero(t); }
        Node *n = cx_mk(N_cxovf, ty_bool, CAT_PR, t);
        n->op = nm[10] == 'a' ? OP_ADD : nm[10] == 's' ? OP_SUB : OP_MUL;
        n->a = p[0]; n->b = p[1]; n->c = p[2];
        return n;
    }
    if (bi(nm, "__builtin_expect")) {
        expect(TOK_LPAR, "(");
        Node *a = cx_args(TOK_RPAR);
        if (perr) return cx_zero(t);
        if (cx_nargs(a) != 2) { cx_err(t, "'%s' takes 2 arguments", nm); return cx_zero(t); }
        return cx_convert(cx_copy(a), ty_long, 0, t);
    }
    if (bi(nm, "__builtin_va_start")) {
        expect(TOK_LPAR, "(");
        Node *a = cx_args(TOK_RPAR);
        if (perr) return cx_zero(t);
        if (!a || !cx_f || !cx_f->variadic) { cx_err(t, "va_start used in a function without '...'"); return cx_zero(t); }
        Node *p = cx_rvalue(cx_copy(a));
        if (perr) return cx_zero(t);
        if (!cx_is_ptr(p->type) || p->type->ptr_to->strct != ty_va_tag->strct || p->type->ptr_to->kind != T_struct) { cx_err(t, "va_start needs a va_list"); return cx_zero(t); }
        Node *n = cx_mk(N_cxvastart, ty_void, CAT_PR, t);
        n->a = p;
        return n;
    }
    if (bi(nm, "__builtin_operator_new") || bi(nm, "__builtin_operator_delete")) {
        CxLook lk;
        const char *on = cx_opname(bi(nm, "__builtin_operator_new") ? TOK_NEW : TOK_DELETE);
        expect(TOK_LPAR, "(");
        Node *a = cx_args(TOK_RPAR);
        if (perr) return cx_zero(t);
        if (!cx_lookup_in(cx_global, on, &lk, 0)) { cx_err(t, "no '%s'", on); return cx_zero(t); }
        CxSet s = lk.set;
        if (!s.n) cx_set_add(&s, lk.sym);
        return cx_call_set(&s, 0, a, 0, t);
    }
    if (bi(nm, "__builtin_abs") || bi(nm, "__builtin_labs") || bi(nm, "__builtin_llabs")) {
        Type *ty[1];
        ty[0] = bi(nm, "__builtin_abs") ? ty_int : bi(nm, "__builtin_labs") ? ty_long : ty_llong;
        expect(TOK_LPAR, "(");
        Node *a = cx_args(TOK_RPAR);
        if (!perr) a = conv_args(a, ty, 1, t, nm);
        return perr ? cx_zero(t) : lib_call(nm + 10, ty[0], a, 1, t);
    }
    Node *n = builtin_call(t);
    if (!n || perr) return cx_zero(t);
    n->cat = CAT_PR;
    return n;
}

/* __func__ and its kin */
Node *func_name(Token *t)
{
    if (!cx_f || !cx_f->fn) { cx_err(t, "'%s' outside a function", t->text); return cx_zero(t); }
    CxSym *f = cx_f->fn;
    const char *s = f->fn->what == FN_CTOR || f->fn->what == FN_DTOR ? cx_fmt("%s%s", f->fn->what == FN_DTOR ? "~" : "", f->fn->cls->sym->name) : f->fn->what == FN_CONV ? cx_fmt("operator %t", f->type->fret) : f->name;
    if (p_streq(t->text, "__PRETTY_FUNCTION__")) s = f->fn->what == FN_PLAIN ? cx_fmt("%t %y", f->type->fret, f) : cx_fmt("%y", f);
    Node *n = new_strlit_of(s, p_slen(s), cx_addcv(ty_char, 1), t);
    n->cat = CAT_LV;
    return n;
}

/* ------------------------------------------------------------------ */
/* type traits */
static Node *dummy(Type *ty, Token *t)
{
    Node *p = cx_mk(N_deref, cx_noref(ty), ty->cx == CX_LREF || cx_noref(ty)->kind == T_func ? CAT_LV : CAT_XV, t);
    p->a = cx_int(0, ptr_to(cx_noref(ty)), t);
    return p;
}
/* T(args) well-formed?  2 = nothing is thrown, 4 = trivial */
static int constructible(Type **ty, int n, Token *t)
{
    CxPos sv;
    Type *to = ty[0];
    int r = 0;
    if (cx_is_void(to) || to->kind == T_func || cx_arr_of_unknown(to)) return 0;
    cx_save(&sv);
    cx_trap++; cx_uneval++;
    Node *head = 0, *tail = 0;
    for (int i = 1; i < n; i++) { if (cx_is_void(ty[i])) { cx_restore(&sv); return 0; } Node *d = dummy(ty[i], t); if (tail) tail->next = d; else head = d; tail = d; }
    Type *e = to;
    while (e->kind == T_array) e = e->elem;
    if (cx_is_class(e) && !cx_complete(e)) { cx_restore(&sv); return 0; }
    Node *in = 0;
    if (cx_is_ref(to) && n != 2) perr = 1;
    else if (n == 1 && to->kind == T_array) in = cx_init(e, IN_VALUE, 0, t);
    else in = cx_init(to, n == 1 ? IN_VALUE : IN_DIRECT, head, t);
    if (!perr) {
        CxClass *c = cx_class_of(e);
        r = 1;
        if (c && !cx_is_ref(to)) {
            if (c->dtor && ((c->dtor->fl & SF_DELETED) || !cx_accessible(c->dtor, c, 0))) r = 0;
        }
        if (r && (!in || cx_noexcept_of(in)) && !(c && !cx_is_ref(to) && cx_dtor(c) && !cx_dtor_nothrow(c))) r |= 2;
        if (r) {
            int triv = !in || NK(in) != N_cxctor;
            if (in && NK(in) == N_cxagg && c) triv = 0;
            if (in && in->kind == N_call) triv = 0;
            if (c && !cx_is_ref(to) && !cx_is_trivial_dtor(to)) triv = 0;
            if (n == 1 && c && !c->triv_ctor) triv = 0;
            if (triv) r |= 4;
        }
    }
    cx_restore(&sv);
    return r;
}
static int assignable(Type *to, Type *from, Token *t)
{
    CxPos sv;
    int r = 0;
    if (cx_is_void(to) || cx_is_void(from)) return 0;
    cx_save(&sv);
    cx_trap++; cx_uneval++;
    Node *a = dummy(to, t), *b = dummy(from, t);
    if (!cx_is_class(a->type) && a->cat != CAT_LV) perr = 1;
    Node *n = perr ? 0 : cx_assign_op(OP_ASSIGN, a, b, t);
    if (!perr) {
        r = 1;
        if (cx_noexcept_of(n)) r |= 2;
        if (n->kind == N_assign && n->b->kind != N_call) r |= 4;
    }
    cx_restore(&sv);
    return r;
}
static int unique_repr(Type *t)
{
    while (t->kind == T_array) t = t->elem;
    if (cx_is_flt(t)) return 0;
    if (cx_is_class(t)) {
        CxClass *c = cx_class_of(t);
        uint32_t at = 0;
        if (!cx_is_trivially_copyable(t) || c->dyn) return 0;
        if (c->is_empty) return 0;
        for (int i = 0; i < c->nbases; i++) { if (c->bases[i].cls->is_empty) return 0; if (c->bases[i].off != at || !unique_repr(c->bases[i].cls->type)) return 0; at += cx_sizeof(c->bases[i].cls->type); }
        for (CxSym *m = c->members; m; m = m->mnext) {
            if (m->kind != CS_FIELD) continue;
            if (m->field->is_bitfield) return 0;
            if (c->is_union) { if (cx_sizeof(m->type) != cx_sizeof(t) || !unique_repr(m->type)) return 0; continue; }
            if (m->field->offset != at || (!cx_is_ref(m->type) && !unique_repr(m->type))) return 0;
            at += cx_is_ref(m->type) ? 8 : cx_sizeof(m->type);
        }
        return c->is_union || at == cx_sizeof(t);
    }
    return 1;
}
static int trivial_type(Type *t)
{
    while (t->kind == T_array) t = t->elem;
    if (cx_is_scalar(t)) return 1;
    CxClass *c = cx_class_of(t);
    return c && c->complete && cx_is_trivially_copyable(t) && c->triv_ctor;
}
/* __is_xxx(T, ...); 1 = it was one, *out = the result */
int cx_trait(Token *t, Node **out)
{
    static const char *const names[] = {
        "__is_same", "__is_class", "__is_union", "__is_enum", "__is_empty", "__is_polymorphic", "__is_abstract", "__is_final",
        "__is_aggregate", "__is_base_of", "__is_standard_layout", "__is_trivial", "__is_trivially_copyable", "__is_literal_type",
        "__has_virtual_destructor", "__has_trivial_destructor", "__is_constructible", "__is_nothrow_constructible",
        "__is_trivially_constructible", "__is_assignable", "__is_nothrow_assignable", "__is_trivially_assignable",
        "__has_unique_object_representations", "__is_pod", "__is_convertible", "__is_scoped_enum", "__is_convertible_to",
        "__is_trivially_destructible", "__is_destructible", "__is_nothrow_destructible", "__is_same_as" };
    int k = -1;
    if (t->text[0] != '_' || peek_at(1) != TOK_LPAR) return 0;
    for (int i = 0; i < (int)(sizeof names / sizeof names[0]); i++) if (p_streq(t->text, names[i])) { k = i; break; }
    if (k < 0) return 0;
    P += 2;
    Type *ty[64];
    int n = 0;
    while (!perr && peek() != TOK_RPAR) {
        if (n >= 64) { cx_err(t, "too many types"); break; }
        CxExpand e;
        int x = cx_exp_begin(&e, 0), cnt = x ? e.n : 1;
        for (int i = 0; i < cnt && !perr; i++) {
            if (n >= 64) { cx_err(t, "too many types"); break; }
            if (x) cx_exp_at(&e, i);
            ty[n++] = cx_type_id();
        }
        if (x) cx_exp_end(&e);
        if (!accept(TOK_COMMA)) break;
    }
    expect(TOK_RPAR, ")");
    *out = cx_zero(t);
    if (perr) return 1;
    int need = k == 0 || k == 9 || k == 19 || k == 20 || k == 21 || k == 24 || k == 26 || k == 30 ? 2 : 1;
    if (n < need || (n > need && !(k >= 16 && k <= 18))) { cx_err(t, "'%s' takes %d types", t->text, need); return 1; }
    Type *a = ty[0];
    CxClass *c = cx_class_of(a);
    int r = 0;
    Type *e = a;
    while (e->kind == T_array) e = e->elem;
    if (c && k != 0 && k != 30 && k != 1 && k != 2 && k != 9 && !(c->is_union && 0)) { if (!cx_need_complete(a, t)) return 1; }
    else if (cx_is_class(e) && k >= 8 && k != 9 && k != 30 && !cx_complete(e)) { cx_need_complete(e, t); return 1; }
    switch (k) {
    case 0: case 30: r = cx_same(a, ty[1]); break;
    case 1: r = c && !c->is_union; break;
    case 2: r = c && c->is_union; break;
    case 3: r = cx_is_enum(a); break;
    case 4: r = c && c->is_empty && !c->is_union; break;
    case 5: r = c && c->is_poly; break;
    case 6: r = c && c->is_abstract; break;
    case 7: r = c && c->is_final; break;
    case 8: r = a->kind == T_array || (c && c->is_agg); break;
    case 9: {
        CxClass *d = cx_class_of(ty[1]);
        if (c && d && c == d) r = !c->is_union;
        else if (c && d) { if (!cx_need_complete(ty[1], t)) return 1; r = cx_derives(d, c); }
        break;
    }
    case 10: r = cx_is_scalar(e) || (cx_class_of(e) && cx_class_of(e)->is_stdlayout); break;
    case 11: r = trivial_type(a); break;
    case 12: r = !cx_is_ref(a) && !cx_is_void(a) && a->kind != T_func && cx_is_trivially_copyable(a); break;
    case 13: r = cx_is_void(a) || cx_literal_type(a); break;
    case 14: r = c && c->dtor && (c->dtor->fl & SF_VIRTUAL); break;
    case 15: case 27: r = !cx_is_void(a) && a->kind != T_func && !(k == 27 && cx_arr_of_unknown(a)) && cx_is_trivial_dtor(a); break;
    case 16: r = constructible(ty, n, t) != 0; break;
    case 17: r = (constructible(ty, n, t) & 2) != 0; break;
    case 18: r = (constructible(ty, n, t) & 4) != 0; break;
    case 19: r = assignable(a, ty[1], t) != 0; break;
    case 20: r = (assignable(a, ty[1], t) & 2) != 0; break;
    case 21: r = (assignable(a, ty[1], t) & 4) != 0; break;
    case 22: r = !cx_is_ref(a) && !cx_is_void(a) && a->kind != T_func && unique_repr(a); break;
    case 23: r = trivial_type(a) && (!cx_class_of(e) || cx_class_of(e)->is_stdlayout); break;
    case 24: case 26:
        if (cx_is_void(ty[1])) { r = cx_is_void(a); break; }
        if (cx_is_void(a) || ty[1]->kind == T_array || ty[1]->kind == T_func) break;
        {
            CxPos sv;
            cx_save(&sv);
            cx_trap++; cx_uneval++;
            Node *d = dummy(a, t);
            cx_convert(d, ty[1], 0, t);
            r = !perr;
            cx_restore(&sv);
        }
        break;
    case 25: r = cx_is_scoped(a); break;
    case 28: case 29: {
        if (cx_is_ref(a)) { r = 1; break; }
        if (cx_is_void(a) || a->kind == T_func || cx_arr_of_unknown(a)) break;
        CxClass *q = cx_class_of(e);
        r = !q || !q->dtor || (!(q->dtor->fl & SF_DELETED) && cx_accessible(q->dtor, q, 0));
        if (k == 29 && r && q && q->dtor && !(q->dtor->type->fq & FQ_NOEXCEPT)) r = 0;
        break;
    }
    }
    *out = cx_int(r != 0, ty_bool, t);
    return 1;
}
