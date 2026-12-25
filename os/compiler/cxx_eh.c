/* cxx_eh.c -- exceptions and run-time type information: throw, try, catch, typeid and
 * dynamic_cast are parsed here.  cxx_lower.c makes C's tree of them
 * ("exceptions" there), ehframe.c writes the tables; docs/cxx.md, "Exceptions".
 *
 * The nodes:
 *   N_cxthrow   a = what builds the thrown object (a prvalue), 0 = throw it again; optype = its type;
 *               b = N_ident of its destructor or 0
 *   N_cxtry     b = the block, params = the handlers; CXF_FNTRY: the whole body of a function
 *   N_cxcatch   optype = the type it catches, 0 = '...'; cs = a hidden reference to the caught object;
 *               a = the N_cxdecl of the variable or 0; b = the block; sval = the scope of the variable
 *   N_cxtypeid  a = the object whose type is asked for at run time, or 0; optype = the type; an lvalue
 *   N_cxdyncast a = the pointer, or the object; op = 1: to void *; b = 1 for a reference
 *
 * Freestanding, and written in the C the compiler itself accepts. */
#include "cxx.h"

static int allowed(Token *t)
{
    if (!cc_cxx_noexc) return 1;
    cx_err(t, "exceptions are switched off (-fno-exceptions)");
    return 0;
}
static Type *thrown_type(Type *t)
{
    t = cx_noref(t);
    if (t->kind == T_array) return ptr_to(t->elem);
    if (t->kind == T_func) return ptr_to(t);
    return cx_cv(t) ? cx_setcv(t, 0) : t;
}
/* the automatic variable e names, declared in a block of this function inside the innermost try block; or 0 */
static CxSym *own_local(Node *e)
{
    if (e->kind != N_ident || !e->cs || e->cs->kind != CS_VAR) return 0;
    CxSym *v = e->cs;
    if ((v->fl & (SF_LOCAL | SF_STATIC | SF_PARAM)) != SF_LOCAL || cx_is_ref(v->type) || !cx_f || v->infn != cx_f->fn) return 0;
    for (CxScope *s = cx_scope; s && s->kind == SC_BLOCK; s = s->up) {
        if (v->scope == s) return v;
        if (s->is_try) return 0;
    }
    return 0;
}

/* throw e, throw: P stands at the keyword.  The value: an N_cxthrow of type void */
Node *cx_throw(void)
{
    Token *t = &T[P];
    Node *n = cx_mk(N_cxthrow, ty_void, CAT_PR, t);
    P++;
    if (!allowed(t)) return n;
    TokenKind k = T[P].kind;
    if (k == TOK_SEMI || k == TOK_RPAR || k == TOK_COMMA || k == TOK_COLON || k == TOK_RBRACK || k == TOK_RBRACE) return n;
    Node *e = cx_assign();
    if (perr) return n;
    if (NK(e) == N_cxlist) { cx_err(t, "a braced list cannot be thrown"); return n; }
    if (NK(e) == N_cxover) e = cx_rvalue(e);
    if (perr) return n;
    Type *ty = thrown_type(e->type);
    if (cx_is_void(ty)) { cx_err(t, "an expression of type 'void' cannot be thrown"); return n; }
    if (!cx_need_complete(ty, t)) return n;
    if (ty->kind == T_ptr && !cx_is_void(ty->ptr_to) && cx_is_class(ty->ptr_to) && !cx_complete(ty->ptr_to)) { cx_err(t, "a pointer to the incomplete type '%t' cannot be thrown", ty->ptr_to); return n; }
    if (perr) return n;
    if (cx_is_class(ty) && cx_class_of(ty)->is_abstract) { cx_err(t, "an object of the abstract type '%t' cannot be thrown", ty); return n; }
    n->optype = ty;
    if (cx_is_class(ty) && own_local(e)) {
        /* a local variable is moved, when that works */
        CxPos sv;
        cx_save(&sv);
        cx_trap++;
        n->a = cx_init(ty, IN_COPY, cx_xvalue(e), t);
        int bad = perr;
        cx_restore(&sv);
        if (bad) n->a = 0;
    }
    if (!n->a) n->a = cx_init(ty, IN_COPY, e, t);
    if (perr) return n;
    if (!n->a) n->a = cx_mk(N_cxzero, ty, CAT_PR, t);
    n->b = cx_dtor_ref(ty, t);
    return n;
}

/* ( T x ) or ( ... ), then the block */
static Node *handler(Type **caught, int *all)
{
    Token *t = &T[P];
    Node *n = cx_mk(N_cxcatch, 0, 0, t);
    P++;
    if (T[P].kind != TOK_LPAR) { cx_err(&T[P], "expected '(' after 'catch'"); return n; }
    P++;
    CxScope *s = cx_push(SC_BLOCK, 0);
    s->head = 2;
    s->ndecl = 1;               /* a jump into the handler skips this */
    s->is_try = 1;
    n->sval = (const char *)(void *)s;
    *all = 0;
    if (T[P].kind == TOK_ELLIPSIS) { P++; *all = 1; }
    else {
        CxSpec sp;
        CxDecl d;
        Token *dt = &T[P];
        if (!cx_specs(&sp, SPW_COND) || !sp.type) { if (!perr) cx_err(dt, "expected the type a handler catches"); return n; }
        if (sp.sp) { cx_err(dt, "a storage class in the declaration of a handler"); return n; }
        Type *ty = cx_declarator(sp.type, &d, 2);
        if (perr) return n;
        if (ty->kind == T_array) ty = ptr_to(ty->elem);
        else if (ty->kind == T_func) ty = ptr_to(ty);
        if (ty->cx == CX_RREF && cx_is_ref(ty)) { cx_err(dt, "a handler cannot catch an rvalue reference"); return n; }
        Type *u = cx_noref(ty);
        if (cx_is_void(u) || !cx_need_complete(u, dt)) { if (!perr) cx_err(dt, "a handler cannot catch 'void'"); return n; }
        if (u->kind == T_ptr && cx_is_class(u->ptr_to) && !cx_need_complete(u->ptr_to, dt)) return n;
        if (!cx_is_ref(ty) && cx_is_class(ty) && cx_class_of(ty)->is_abstract) { cx_err(dt, "a handler cannot catch the abstract type '%t' by value", ty); return n; }
        n->optype = thrown_type(u);
        *caught = n->optype;
        /* the caught object, as an lvalue */
        CxSym *o = cx_new_sym(CS_VAR, cx_intern("__caught"), cx_ref(u, 0), dt);
        o->fl = SF_LOCAL | SF_DEFINED;
        o->scope = cx_scope;
        o->infn = cx_f ? cx_f->fn : 0;
        n->cs = o;
        if (d.nm.name || (!cx_is_ref(ty) && cx_is_class(ty))) {
            Token *nt = d.nm.name && d.nm.tok ? d.nm.tok : dt;
            CxSym *v = cx_new_sym(CS_VAR, d.nm.name ? d.nm.name : cx_intern(""), ty, nt);
            v->fl = SF_LOCAL | SF_DEFINED;
            v->scope = cx_scope;
            v->infn = o->infn;
            if (d.nm.name) cx_add(cx_scope, v, nt);
            Node *e = cx_var_ref(o, dt);
            if (perr) return n;
            v->init = cx_init(ty, IN_COPY, cx_copy(e), nt);
            if (perr) return n;
            n->a = cx_local_var(v, nt);
        }
    }
    if (T[P].kind != TOK_RPAR) { cx_err(&T[P], "expected ')', got '%k'", &T[P]); return n; }
    P++;
    if (T[P].kind != TOK_LBRACE) { cx_err(&T[P], "expected '{' after the declaration of a handler"); return n; }
    n->b = cx_block();
    cx_pop();
    return n;
}
static void handlers(Node *n)
{
    Node *tail = 0;
    int all = 0;
    if (perr) return;
    if (T[P].kind != TOK_CATCH) { cx_err(&T[P], "expected 'catch' after the block of 'try'"); return; }
    while (!perr && T[P].kind == TOK_CATCH) {
        Type *ty = 0;
        if (all) { cx_err(&T[P], "a handler behind 'catch (...)' is never reached"); return; }
        Node *h = handler(&ty, &all);
        if (tail) tail->next = h; else n->params = h;
        tail = h;
    }
}

/* try { } catch (...) { } as a statement: an N_cxtry */
Node *cx_try_stmt(void)
{
    Token *t = &T[P];
    Node *n = cx_mk(N_cxtry, 0, 0, t);
    P++;
    if (!allowed(t)) return n;
    if (T[P].kind != TOK_LBRACE) { cx_err(&T[P], "expected '{' after 'try'"); return n; }
    CxScope *s = cx_push(SC_BLOCK, 0);
    s->ndecl = 1;               /* nothing jumps into the block */
    s->is_try = 1;
    n->sval = (const char *)(void *)s;
    n->b = cx_block();
    if (perr) return n;
    cx_pop();
    handlers(n);
    return n;
}

/* f() try : inits { } catch (...) { }: P stands at the keyword try */
CxFn *cx_ctor_handler;   /* the function, in a handler of a constructor's function try block: no return */
void cx_fn_try(CxSym *f)
{
    Token *t = &T[P];
    CxFunc *fn = f->fn;
    Node *n = cx_mk(N_cxtry, 0, 0, t);
    n->cxf |= CXF_FNTRY;
    P++;
    if (!allowed(t)) return;
    if (fn->what == FN_CTOR) cx_ctor_inits(f, T[P].kind == TOK_COLON);
    if (perr) return;
    if (T[P].kind != TOK_LBRACE) { cx_err(&T[P], "expected '{', got '%k'", &T[P]); return; }
    CxScope *s = cx_push(SC_BLOCK, 0);
    s->ndecl = 1;
    s->is_try = 1;
    n->sval = (const char *)(void *)s;
    n->b = cx_block();
    if (perr) return;
    cx_pop();
    cx_ctor_handler = fn->what == FN_CTOR ? cx_f : 0;
    handlers(n);
    cx_ctor_handler = 0;
    if (perr) return;
    fn->tree = cx_mk(N_block, 0, 0, t);
    fn->tree->decls = n;
}

static Type *info_type(Token *t)
{
    CxLook lk;
    CxClass *c = cx_std && cx_lookup_in(cx_std, cx_intern("type_info"), &lk, 1) ? cx_class_of(cx_sym_type(lk.sym)) : 0;
    if (!c || !cx_complete(c->type)) { cx_err(t, "'typeid' needs '#include <typeinfo>'"); return 0; }
    return cx_setcv(c->type, 1);
}
/* typeid(x), typeid(T): an lvalue of type const std::type_info */
Node *cx_typeid(void)
{
    Token *t = &T[P];
    Type *ti = info_type(t);
    Node *n = cx_mk(N_cxtypeid, ti, CAT_LV, t);
    P++;
    if (perr) return n;
    if (cc_cxx_nortti) { cx_err(t, "'typeid' is switched off (-fno-rtti)"); return n; }
    if (T[P].kind != TOK_LPAR) { cx_err(&T[P], "expected '(' after 'typeid'"); return n; }
    P++;
    int sg = cx_nogt, at = P;
    cx_nogt = 0;
    Type *ty;
    if (cx_is_type_id()) ty = cx_type_id();
    else {
        cx_uneval++;
        Node *e = cx_expr();
        cx_uneval--;
        if (perr) return n;
        if (NK(e) == N_cxover) e = cx_rvalue(e);
        if (perr) return n;
        ty = e->type;
        if (e->cat != CAT_PR && cx_is_class(ty) && cx_need_complete(ty, t) && cx_class_of(ty)->is_poly) {
            /* the object decides, so the expression runs */
            P = at;
            e = cx_expr();
            if (perr) return n;
            n->a = e;
        }
    }
    cx_nogt = sg;
    if (perr) return n;
    if (T[P].kind != TOK_RPAR) { cx_err(&T[P], "expected ')', got '%k'", &T[P]); return n; }
    P++;
    ty = cx_noref(ty);
    if (cx_is_class(ty) && !cx_need_complete(ty, t)) return n;
    n->optype = cx_cv(ty) ? cx_setcv(ty, 0) : ty;
    return n;
}

/* dynamic_cast<to>(e) */
Node *cx_dyncast(Node *e, Type *to, Token *t)
{
    int ref = cx_is_ref(to);
    Type *tt = ref ? cx_noref(to) : to->kind == T_ptr ? to->ptr_to : 0, *ft;
    if (perr) return e;
    if (!tt || (!cx_is_class(tt) && (ref || !cx_is_void(tt)))) { cx_err(t, "'dynamic_cast' to '%t', which is no pointer or reference to a class", to); return e; }
    if (cx_is_class(tt) && !cx_need_complete(tt, t)) return e;
    if (ref) {
        ft = e->type;
        if (to->cx == CX_RREF && e->cat == CAT_PR && cx_is_class(ft)) e = cx_materialize(e);
        if (e->cat == CAT_PR || (e->cat == CAT_XV && to->cx != CX_RREF)) { cx_err(t, "'dynamic_cast' to '%t' from a value", to); return e; }
    } else {
        e = cx_rvalue(e);
        if (perr) return e;
        if (e->type->kind != T_ptr) { cx_err(t, "'dynamic_cast' from '%t', which is no pointer to a class", e->type); return e; }
        ft = e->type->ptr_to;
    }
    if (!cx_is_class(ft)) { cx_err(t, "'dynamic_cast' from '%t', which is no %s a class", e->type, ref ? "object of" : "pointer to"); return e; }
    if (!cx_need_complete(ft, t)) return e;
    if (cx_cv(ft) & ~cx_cv(tt)) { cx_err(t, "'dynamic_cast' from '%t' to '%t' casts away qualifiers", e->type, to); return e; }
    CxClass *fc = cx_class_of(ft), *tc = cx_class_of(tt);
    if (tc && (fc == tc || cx_derives(fc, tc))) return cx_static_cast(e, to, t, 0);      /* up: no question for run time */
    if (!fc->is_poly) { cx_err(t, "'dynamic_cast' from '%t', which has no virtual functions", ft); return e; }
    if (cc_cxx_nortti && tc) { cx_err(t, "'dynamic_cast' is switched off (-fno-rtti)"); return e; }
    Node *n = cx_mk(N_cxdyncast, ref ? tt : cx_setcv(to, 0), ref ? to->cx == CX_RREF ? CAT_XV : CAT_LV : CAT_PR, t);
    n->a = e;
    n->op = !tc;
    n->optype = cx_cv(ft) ? cx_setcv(ft, 0) : ft;
    n->ival = (uint32_t)ref;
    return n;
}
