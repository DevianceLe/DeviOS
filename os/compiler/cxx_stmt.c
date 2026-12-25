/* cxx_stmt.c -- statements and function bodies.
 *
 * The tree uses C's statement nodes (cc64.h) with C++ expressions in them, plus
 * N_cxdecl / N_cxstatic for local variables.  Conditions that declare something and
 * range-for become blocks and plain loops here, so lowering and the evaluator only
 * know the simple forms.
 *
 * Freestanding, and written in the C the compiler itself accepts. */
#include "cxx.h"

static Node *snode(int k, Token *t) { return cx_mk(k, 0, 0, t); }
static Node *block_of(Node *stmts, Token *t)
{
    Node *b = snode(N_block, t);
    b->decls = stmts;
    return b;
}

CxScope *cx_push(int kind, CxSym *sym) { cx_scope = cx_new_scope(kind, cx_scope, sym); return cx_scope; }
void cx_pop(void) { if (cx_scope && cx_scope->up) cx_scope = cx_scope->up; }        /* (after an error the scope may be another one) */

/* ------------------------------------------------------------------ */
/* local variables */
typedef struct CxLocal CxLocal;
struct CxLocal { const char *name; int n; CxLocal *next; };
int cx_local_number(CxSym *fn, const char *name)
{
    if (!fn) return 0;
    for (CxLocal *l = fn->fn->locals; l; l = l->next) if (l->name == name) return l->n++;
    CxLocal *l = (CxLocal *)zalloc(sizeof(CxLocal));
    l->name = name; l->n = 1;
    l->next = fn->fn->locals;
    fn->fn->locals = l;
    return 0;
}

Node *cx_dtor_ref(Type *t, Token *tok)
{
    while (t->kind == T_array) t = t->elem;
    CxClass *c = cx_class_of(t);
    if (!c || !c->dtor || perr) return 0;
    if (c->dtor->fl & SF_DELETED) { cx_err(tok, "use of the deleted function '%y'", c->dtor); return 0; }
    cx_check_access(c->dtor, c, t, tok);
    if (perr || !cx_dtor(c)) return 0;
    return cx_fn_ref(c->dtor, tok);
}

Node *cx_local_var(CxSym *v, Token *t)
{
    if (perr) return snode(N_nullstmt, t);
    cx_extend(v->init);
    Node *n = snode(v->fl & SF_STATIC ? N_cxstatic : N_cxdecl, t);
    n->type = v->type;
    n->cs = v;
    n->a = v->init;
    n->b = cx_dtor_ref(v->type, t);
    if (v->fl & SF_STATIC) {
        v->infn = cx_f ? cx_f->fn : 0;
        v->disc = cx_local_number(v->infn, v->name);
    } else {
        if (!v->infn && cx_f) v->infn = cx_f->fn;
        if (n->a || n->b) cx_scope->ndecl++;
        if (cx_f) cx_f->nlocals++;
    }
    n->sval = (const char *)(void *)cx_scope;
    n->ival = (uint32_t)cx_scope->ndecl;
    return n;
}
static CxSym *hidden(const char *name, Type *ty, Token *t)
{
    CxSym *v = cx_new_sym(CS_VAR, cx_intern(name), ty, t);
    v->fl = SF_LOCAL | SF_DEFINED;
    v->scope = cx_scope;
    v->infn = cx_f ? cx_f->fn : 0;
    return v;
}

/* ------------------------------------------------------------------ */
/* the value is thrown away */
static Node *discard(Node *e)
{
    if (perr) return e;
    if (NK(e) == N_cxlist) { cx_err_at(e, "a braced list is no expression"); return e; }
    if (NK(e) == N_cxover) return cx_rvalue(e);
    if (e->cat == CAT_PR && cx_is_class(e->type)) return cx_materialize(e);
    if (e->cat != CAT_PR && (cx_cv(e->type) & 2) && !cx_is_class(e->type) && e->type->kind != T_array) return cx_rvalue(e);
    return e;
}
static Node *expr_statement(Token *t)
{
    Node *n = snode(N_exprstmt, t);
    n->a = discard(cx_expr());
    return n;
}

/* after a '(': a ';' stands before the ')' that closes it: how many */
static int semis(void)
{
    int close = cx_match[P - 1], n = 0;
    for (int i = P; i < close; i++) {
        if (cx_match[i] > i) { i = cx_match[i]; continue; }
        if (T[i].kind == TOK_SEMI) n++;
    }
    return n;
}
/* the init-statement of if, switch and for, the ';' included */
static void init_stmt(Node **head, Node **tail)
{
    Token *t = cur();
    if (accept(TOK_SEMI)) return;
    if (peek() == TOK_USING || cx_is_decl()) { cx_append(head, tail, cx_block_decl()); return; }
    cx_append(head, tail, expr_statement(t));
    expect(TOK_SEMI, ";");
}
/* a condition: an expression, or a declaration (then *d = its statements) */
static Node *condition(Node **d, int sw)
{
    Token *t = cur();
    Node *n;
    *d = 0;
    if (cx_cond_is_decl() == 1) {
        CxSpec sp;
        CxDecl dl;
        if (!cx_specs(&sp, SPW_COND) || !sp.type) { cx_err(t, "expected a declaration"); return 0; }
        if (perr) return 0;
        if (sp.sp & ~(uint32_t)SP_CONSTEXPR) { cx_err(t, "a storage class in a condition"); return 0; }
        if (peek() == TOK_LBRACK || ((peek() == TOK_AMP || peek() == TOK_LAND) && peek_at(1) == TOK_LBRACK)) { cx_err(cur(), "a structured binding as a condition"); return 0; }
        Type *ty = cx_declarator(sp.type, &dl, 0);
        if (perr) return 0;
        cx_attrs_decl(&dl);
        if (ty->kind == T_array || ty->kind == T_func) { cx_err(t, "a condition declares a variable of type '%t'", ty); return 0; }
        CxSym *v = cx_declare_var(&sp, &dl, ty, cx_scope);
        if (perr || !v) return 0;
        v->init = cx_var_init(v);
        v->fl |= SF_DEFINED;
        cx_finish_var(v, dl.nm.tok);
        if (perr) return 0;
        *d = cx_local_var(v, dl.nm.tok);
        n = cx_var_ref(v, t);
    } else n = cx_expr();
    if (perr || !n) return 0;
    if (!sw) return cx_to_bool(n, t);
    /* switch: an integer, or one conversion to one */
    if (NK(n) == N_cxover) { cx_err(t, "the value of a 'switch' is a function"); return 0; }
    if (cx_is_class(n->type)) {
        Node *v = cx_ctx_conv(n, 1, t);
        if (perr) return 0;
        if (!v) { cx_err(t, "the value of a 'switch' has the type '%t'", n->type); return 0; }
        n = v;
    }
    return cx_rvalue(n);
}

/* ------------------------------------------------------------------ */
/* over a statement without reading it (the branch an if constexpr drops in a template) */
static void skip_stmt(void)
{
    for (;;) {
        if (perr) return;
        switch (peek()) {
        case TOK_EOF: cx_err(cur(), "expected a statement at the end of the file"); return;
        case TOK_LBRACE: cx_skip_balanced(); return;
        case TOK_IF:
            P++;
            accept(TOK_BANG);
            if (accept(TOK_CONSTEXPR) || accept(TOK_CONSTEVAL)) { }
            if (peek() == TOK_LPAR) cx_skip_balanced();
            skip_stmt();
            if (peek() != TOK_ELSE) return;
            P++;
            continue;
        case TOK_FOR: case TOK_WHILE: case TOK_SWITCH:
            P++;
            if (peek() == TOK_LPAR) cx_skip_balanced();
            continue;
        case TOK_DO:
            P++;
            skip_stmt();
            if (accept(TOK_WHILE) && peek() == TOK_LPAR) cx_skip_balanced();
            accept(TOK_SEMI);
            return;
        case TOK_TRY:
            P++;
            if (peek() == TOK_LBRACE) cx_skip_balanced();
            while (accept(TOK_CATCH)) { if (peek() == TOK_LPAR) cx_skip_balanced(); if (peek() == TOK_LBRACE) cx_skip_balanced(); if (perr) return; }
            return;
        case TOK_CASE:
            P++;
            while (peek() != TOK_COLON && peek() != TOK_EOF) { if (cx_match[P] > P) cx_skip_balanced(); else P++; if (perr) return; }
            accept(TOK_COLON);
            continue;
        case TOK_DEFAULT: P++; accept(TOK_COLON); continue;
        case TOK_IDENT:
            if (peek_at(1) == TOK_COLON) { P += 2; continue; }
            /* fallthrough */
        default:
            while (peek() != TOK_SEMI && peek() != TOK_EOF) { if (cx_match[P] > P) cx_skip_balanced(); else P++; if (perr) return; }
            accept(TOK_SEMI);
            return;
        }
    }
}

/* a statement that is the body of another: a scope of its own */
static Node *sub_stmt(void)
{
    Token *t = cur();
    if (peek() == TOK_LBRACE) return cx_block();
    cx_push(SC_BLOCK, 0);
    Node *n = cx_stmt();
    cx_pop();
    return block_of(n, t);
}

static Node *if_stmt(void)
{
    Token *t = cur();
    int cx = 0, ce = 0;
    P++;
    if (accept(TOK_CONSTEXPR)) cx = 1;
    else if (peek() == TOK_CONSTEVAL) { P++; ce = 1; }
    else if (peek() == TOK_BANG && peek_at(1) == TOK_CONSTEVAL) { P += 2; ce = 2; }
    Node *n = snode(N_if, t), *d = 0, *head = 0, *tail = 0;
    if (ce) {
        n->a = cx_mk(N_cxisconst, ty_bool, CAT_PR, t);
        if (peek() != TOK_LBRACE) { cx_err(cur(), "'if consteval' needs a block"); return n; }
        Node *x = cx_block(), *y = 0;
        if (accept(TOK_ELSE)) y = sub_stmt();
        n->b = ce == 1 ? x : y ? y : snode(N_nullstmt, t);
        n->c = ce == 1 ? y : x;
        return n;
    }
    expect(TOK_LPAR, "(");
    if (perr) return n;
    cx_push(SC_BLOCK, 0)->head = 1;
    int close = cx_match[P - 1];
    if (semis()) init_stmt(&head, &tail);
    n->a = condition(&d, 0);
    if (perr) return n;
    if (P != close) { cx_err(cur(), "expected ')', got '%k'", cur()); return n; }
    P++;
    cx_append(&head, &tail, d);
    if (cx) {
        long long v = 0;
        if (!cx_eval_int(n->a, &v)) {
            const char *why = cx_eval_why();
            cx_err(t, why ? "the condition of 'if constexpr' is not a constant expression: %s" : "the condition of 'if constexpr' is not a constant expression", why);
            return n;
        }
        /* the branch not taken is read, but nothing in it counts */
        int inst = cx_in_instance();
        Node *x = 0, *y = 0;
        if (v) x = sub_stmt();
        else if (inst) skip_stmt();
        else { cx_f->discard++; sub_stmt(); cx_f->discard--; }
        if (!perr && accept(TOK_ELSE)) {
            if (!v) y = sub_stmt();
            else if (inst) skip_stmt();
            else { cx_f->discard++; sub_stmt(); cx_f->discard--; }
        }
        cx_append(&head, &tail, v ? x : y);
        cx_pop();
        return block_of(head, t);
    }
    n->b = sub_stmt();
    if (!perr && accept(TOK_ELSE)) n->c = sub_stmt();
    cx_pop();
    if (!head) return n;
    cx_append(&head, &tail, n);
    return block_of(head, t);
}

static Node *jump_out(Token *t)
{
    return snode(N_break, t);
}
/* for (;; step) { d; if (cond) body else break; }: a loop whose condition declares a variable */
static Node *decl_loop(Node *d, Node *cond, Node *step, Node *body, Token *t)
{
    Node *f = snode(N_for, t), *i = snode(N_if, t);
    i->a = cond; i->b = body; i->c = jump_out(t);
    d->next = i;
    f->b = step;
    f->c = block_of(d, t);
    return f;
}

static Node *while_stmt(void)
{
    Token *t = cur();
    Node *n = snode(N_while, t), *d = 0;
    P++;
    expect(TOK_LPAR, "(");
    if (perr) return n;
    cx_push(SC_BLOCK, 0)->head = 2;
    n->a = condition(&d, 0);
    expect(TOK_RPAR, ")");
    if (perr) return n;
    cx_f->loops++;
    n->b = sub_stmt();
    cx_f->loops--;
    cx_pop();
    if (d && !perr) return decl_loop(d, n->a, 0, n->b, t);
    return n;
}
static Node *do_stmt(void)
{
    Token *t = cur();
    Node *n = snode(N_do, t);
    P++;
    cx_f->loops++;
    n->b = sub_stmt();
    cx_f->loops--;
    if (perr) return n;
    if (!accept(TOK_WHILE)) { cx_err(cur(), "expected 'while' after the body of 'do'"); return n; }
    expect(TOK_LPAR, "(");
    Token *ct = cur();
    if (perr) return n;
    n->a = cx_to_bool(cx_expr(), ct);
    expect(TOK_RPAR, ")");
    expect(TOK_SEMI, ";");
    return n;
}

/* for (T x : r) body, after the init-statement (its statements in *head) */
static Node *range_for(Token *t, Node *head, Node *tail)
{
    int dp = P, colon = P, close, end;
    while (T[colon].kind != TOK_COLON && T[colon].kind != TOK_EOF) colon = cx_match[colon] > colon ? cx_match[colon] + 1 : colon + 1;
    P = colon + 1;
    Token *rt = cur();
    Node *r = peek() == TOK_LBRACE ? cx_braced() : cx_expr();
    if (perr) return 0;
    if (peek() != TOK_RPAR) { cx_err(cur(), "expected ')', got '%k'", cur()); return 0; }
    close = P;
    CxSym *rv = hidden("__range", cx_ref(ty_auto, 1), t);
    rv->init = cx_init_var(rv, NK(r) == N_cxlist ? IN_COPYLIST : IN_COPY, r, rt);
    if (perr) return 0;
    cx_append(&head, &tail, cx_local_var(rv, t));
    Node *ref = cx_var_ref(rv, rt), *b = 0, *e = 0;
    Type *ty = ref->type;
    if (perr) return 0;
    if (ty->kind == T_array) {
        if (cx_arr_of_unknown(ty)) { cx_err(rt, "a range-based 'for' over an array of unknown size"); return 0; }
        b = cx_rvalue(ref);
        e = cx_binop(OP_ADD, cx_rvalue(ref), cx_int(ty->arr_len, ty_long, rt), rt);
    } else if (cx_is_class(ty)) {
        CxLook l1, l2;
        CxClass *c = cx_class_of(ty);
        if (!cx_need_complete(ty, rt)) return 0;
        if (cx_lookup_class(c, cx_n_begin, &l1, 0) && cx_lookup_class(c, cx_n_end, &l2, 0)) {
            b = cx_call_member(ref, cx_n_begin, 0, rt);
            e = cx_call_member(ref, cx_n_end, 0, rt);
        } else {
            for (int i = 0; i < 2 && !perr; i++) {
                const char *nm = i ? cx_n_end : cx_n_begin;
                CxSet s;
                s.v = 0; s.n = 0; s.cap = 0; s.adl = 0; s.targs = 0;
                Node *a = cx_copy(ref);
                cx_adl(nm, a, &s);
                if (!s.n) { cx_err(rt, "a range-based 'for' over the type '%t', which has no '%s'", ty, nm); return 0; }
                Node *x = cx_call_set(&s, 0, a, 0, rt);
                if (i) e = x; else b = x;
            }
        }
    } else { cx_err(rt, "a range-based 'for' over the type '%t'", ty); return 0; }
    if (perr) return 0;
    CxSym *bv = hidden("__begin", ty_auto, t), *ev = hidden("__end", ty_auto, t);
    bv->init = cx_init_var(bv, IN_COPY, b, rt);
    if (perr) return 0;
    cx_append(&head, &tail, cx_local_var(bv, t));
    ev->init = cx_init_var(ev, IN_COPY, e, rt);
    if (perr) return 0;
    cx_append(&head, &tail, cx_local_var(ev, t));
    Node *f = snode(N_for, t);
    f->a = cx_to_bool(cx_binop(OP_NE, cx_var_ref(bv, rt), cx_var_ref(ev, rt), rt), rt);
    f->b = discard(cx_unop(TOK_INC, cx_var_ref(bv, rt), rt, 0));
    Node *el = cx_unop(TOK_STAR, cx_var_ref(bv, rt), rt, 0);
    if (perr) return 0;
    /* the variable, now that its initializer is known */
    cx_push(SC_BLOCK, 0)->head = 1;
    P = dp;
    CxSpec sp;
    Node *h2 = 0, *t2 = 0;
    if (!cx_specs(&sp, SPW_COND) || !sp.type) { cx_err(cur(), "expected a declaration"); return 0; }
    if (perr) return 0;
    if (sp.sp & ~(uint32_t)SP_CONSTEXPR) { cx_err(cur(), "a storage class in a range-based 'for'"); return 0; }
    if (peek() == TOK_LBRACK || ((peek() == TOK_AMP || peek() == TOK_LAND) && peek_at(1) == TOK_LBRACK)) cx_append(&h2, &t2, cx_bindings(&sp, sp.type, el));
    else {
        CxDecl dl;
        Type *vt = cx_declarator(sp.type, &dl, 0);
        if (perr) return 0;
        cx_attrs_decl(&dl);
        CxSym *v = cx_declare_var(&sp, &dl, vt, cx_scope);
        if (perr || !v) return 0;
        v->init = cx_init_var(v, IN_COPY, el, dl.nm.tok);
        v->fl |= SF_DEFINED;
        cx_finish_var(v, dl.nm.tok);
        if (perr) return 0;
        cx_append(&h2, &t2, cx_local_var(v, dl.nm.tok));
    }
    if (perr) return 0;
    if (P != colon) { cx_err(cur(), "expected ':', got '%k'", cur()); return 0; }
    P = close + 1;
    cx_f->loops++;
    cx_append(&h2, &t2, sub_stmt());
    cx_f->loops--;
    end = P;
    cx_pop();
    P = end;
    f->c = block_of(h2, t);
    cx_append(&head, &tail, f);
    return block_of(head, t);
}
static Node *for_stmt(void)
{
    Token *t = cur();
    Node *n = snode(N_for, t), *head = 0, *tail = 0, *d = 0;
    P++;
    expect(TOK_LPAR, "(");
    if (perr) return n;
    cx_push(SC_BLOCK, 0)->head = 1;
    int k = semis();
    if (k == 0 || k == 1) {
        if (k) init_stmt(&head, &tail);
        if (perr) return n;
        if (cx_cond_is_decl() != 2) { cx_err(cur(), k ? "expected ';' in the head of 'for'" : "expected a declaration and ':' or two ';' in the head of 'for'"); return n; }
        Node *r = range_for(t, head, tail);
        cx_pop();
        return perr ? n : r;
    }
    init_stmt(&head, &tail);
    if (perr) return n;
    cx_push(SC_BLOCK, 0)->head = 2;
    if (peek() != TOK_SEMI) n->a = condition(&d, 0);
    expect(TOK_SEMI, ";");
    if (perr) return n;
    if (peek() != TOK_RPAR) n->b = discard(cx_expr());
    expect(TOK_RPAR, ")");
    if (perr) return n;
    cx_f->loops++;
    n->c = sub_stmt();
    cx_f->loops--;
    cx_pop();
    cx_pop();
    if (perr) return n;
    if (d) n = decl_loop(d, n->a, n->b, n->c, t);
    if (!head) return n;
    cx_append(&head, &tail, n);
    return block_of(head, t);
}

static Node *switch_stmt(void)
{
    Token *t = cur();
    Node *n = snode(N_switch, t), *head = 0, *tail = 0, *d = 0;
    P++;
    expect(TOK_LPAR, "(");
    if (perr) return n;
    cx_push(SC_BLOCK, 0)->head = 1;
    if (semis()) init_stmt(&head, &tail);
    Node *c = condition(&d, 1);
    expect(TOK_RPAR, ")");
    if (perr) return n;
    if (!cx_is_int(c->type) && !cx_is_enum(c->type)) { cx_err(t, "the value of a 'switch' has the type '%t'", c->type); return n; }
    if (c->type->is_i128) { cx_err(t, "a 'switch' on a 128-bit integer is not supported"); return n; }
    /* case labels are converted to the promoted type; a scoped enumeration stays */
    n->optype = cx_is_scoped(c->type) ? cx_setcv(c->type, 0) : cx_promoted(c->type);
    n->a = cx_cast(c, cx_is_scoped(c->type) ? cx_promoted(cx_enum_under(c->type)) : n->optype);
    cx_append(&head, &tail, d);
    Node *sv = cx_f->sw;
    CxScope *ss = cx_f->sw_scope;
    int sn = cx_f->sw_ndecl;
    cx_f->sw = n; cx_f->sw_scope = cx_scope; cx_f->sw_ndecl = cx_scope->ndecl;
    cx_f->switches++;
    n->b = sub_stmt();
    cx_f->switches--;
    cx_f->sw = sv; cx_f->sw_scope = ss; cx_f->sw_ndecl = sn;
    cx_pop();
    if (!head) return n;
    cx_append(&head, &tail, n);
    return block_of(head, t);
}
static Node *case_label(int dflt)
{
    Token *t = cur();
    Node *sw = cx_f->sw, *n = snode(dflt ? N_default : N_case, t);
    P++;
    if (!sw) { cx_err(t, "'%s' outside a 'switch'", dflt ? "default" : "case"); return n; }
    for (CxScope *s = cx_scope; s && s != cx_f->sw_scope; s = s->up) {
        if (s->is_try) { cx_err(t, "a jump into a try block or a handler"); return n; }
        if (s->ndecl) { cx_err(t, "the jump to this label skips the initialization of a variable"); return n; }
    }
    if (!dflt) {
        for (int i = 0; i < 2; i++) {
            Token *vt = cur();
            long long v = 0;
            int sc = cx_constctx;
            cx_constctx = 1;
            Node *e = cx_cond();
            cx_constctx = sc;
            if (perr) return n;
            if (!cx_is_class(e->type) && NK(e) != N_cxover && cx_narrows(e, sw->optype)) { cx_err(vt, "a case label of type '%t' that '%t' cannot hold", e->type, sw->optype); return n; }
            e = cx_convert(e, sw->optype, 0, vt);
            if (perr) return n;
            if (!cx_eval_int(e, &v)) {
                const char *why = cx_eval_why();
                cx_err(vt, why ? "the case label is not a constant expression: %s" : "the case label is not a constant expression", why);
                return n;
            }
            v = trunc_to(v, sw->a->type);
            if (i == 0) n->val64 = (unsigned long long)v;
            else { n->b = cx_int(v, sw->a->type, vt); if (v < (long long)n->val64) { cx_err(vt, "an empty range of case labels"); return n; } }
            if (!accept(TOK_ELLIPSIS)) break;
        }
        for (Node *o = sw->case_next; o; o = o->case_next) {
            if (o->kind != N_case) continue;
            long long lo = (long long)o->val64, hi = o->b ? (long long)o->b->val64 : lo, a = (long long)n->val64, b = n->b ? (long long)n->b->val64 : a;
            if (a <= hi && b >= lo) { cx_err(t, "a duplicate case value"); return n; }
        }
    } else {
        if (sw->default_case) { cx_err(t, "two 'default' labels in one 'switch'"); return n; }
        sw->default_case = n;
    }
    expect(TOK_COLON, ":");
    if (perr) return n;
    n->case_next = sw->case_next;
    sw->case_next = n;
    n->a = peek() == TOK_RBRACE ? snode(N_nullstmt, t) : cx_stmt();
    return n;
}

/* ------------------------------------------------------------------ */
/* labels and goto */
static CxMark mark(void)
{
    CxMark m;
    m.n = 0;
    for (CxScope *s = cx_scope; s && s->kind == SC_BLOCK; s = s->up) m.n++;
    m.s = (CxScope **)heap_alloc((uint32_t)(m.n + 1) * (uint32_t)sizeof(CxScope *));
    m.nd = (int *)heap_alloc((uint32_t)(m.n + 1) * (uint32_t)sizeof(int));
    int i = 0;
    for (CxScope *s = cx_scope; s && s->kind == SC_BLOCK; s = s->up, i++) { m.s[i] = s; m.nd[i] = s->ndecl; }
    return m;
}
static CxLabel *label(const char *name, Token *t)
{
    CxFn *f = cx_f;
    for (int i = 0; i < f->nlbl; i++) if (f->lbl[i]->name == name) return f->lbl[i];
    if (f->nlbl >= f->caplbl) {
        int nc = f->caplbl ? f->caplbl * 2 : 8;
        CxLabel **n = (CxLabel **)heap_alloc((uint32_t)nc * (uint32_t)sizeof(CxLabel *));
        for (int i = 0; i < f->nlbl; i++) n[i] = f->lbl[i];
        f->lbl = n; f->caplbl = nc;
    }
    CxLabel *l = (CxLabel *)zalloc(sizeof(CxLabel));
    l->name = name;
    l->id = f->nlbl;
    l->use = t;
    f->lbl[f->nlbl++] = l;
    return l;
}
static Node *goto_stmt(void)
{
    Token *t = cur();
    Node *n = snode(N_goto, t);
    P++;
    if (peek() != TOK_IDENT) { cx_err(cur(), "expected a label after 'goto'"); return n; }
    CxJump *j = (CxJump *)zalloc(sizeof(CxJump));
    j->to = label(cur()->text, t);
    j->at = mark();
    j->tok = t;
    P++;
    expect(TOK_SEMI, ";");
    if (cx_f->njmp >= cx_f->capjmp) {
        int nc = cx_f->capjmp ? cx_f->capjmp * 2 : 8;
        CxJump **a = (CxJump **)heap_alloc((uint32_t)nc * (uint32_t)sizeof(CxJump *));
        for (int i = 0; i < cx_f->njmp; i++) a[i] = cx_f->jmp[i];
        cx_f->jmp = a; cx_f->capjmp = nc;
    }
    cx_f->jmp[cx_f->njmp++] = j;
    n->ival = (uint32_t)j->to->id;
    n->sval = (const char *)(void *)j;
    return n;
}
static Node *label_stmt(void)
{
    Token *t = cur();
    Node *n = snode(N_label, t);
    CxLabel *l = label(t->text, t);
    P += 2;
    if (l->defined) { cx_err(t, "the label '%s' is defined twice", t->text); return n; }
    l->defined = 1;
    l->at = mark();
    n->ival = (uint32_t)l->id;
    n->sval = (const char *)(void *)l;
    cx_attrs(0);
    n->a = peek() == TOK_RBRACE ? snode(N_nullstmt, t) : cx_stmt();
    return n;
}
/* every goto has its label and skips no initialization */
static void check_jumps(CxFn *f)
{
    for (int i = 0; i < f->njmp && !perr; i++) {
        CxJump *j = f->jmp[i];
        if (!j->to->defined) { cx_err(j->tok, "the label '%s' is not defined", j->to->name); return; }
        CxMark *a = &j->at, *b = &j->to->at;
        for (int k = 0; k < b->n; k++) {
            int have = 0;
            for (int m = 0; m < a->n; m++) if (a->s[m] == b->s[k]) have = a->nd[m];
            if (b->nd[k] > have) { cx_err(j->tok, "the jump to '%s' skips the initialization of a variable", j->to->name); return; }
        }
    }
}

/* ------------------------------------------------------------------ */
/* return */
static CxSym *local_named(Node *e)
{
    if (!e || e->kind != N_ident || e->cat != CAT_LV || !e->cs || e->cs->kind != CS_VAR) return 0;
    CxSym *v = e->cs;
    if (!(v->fl & SF_LOCAL) || v->infn != cx_f->fn || (cx_cv(e->type) & 2)) return 0;
    if (cx_is_ref(v->type) && v->type->cx != CX_RREF) return 0;
    return v;
}
static Node *return_stmt(void)
{
    Token *t = cur();
    CxFn *f = cx_f;
    Node *n = snode(N_return, t), *e = 0;
    if (cx_ctor_handler && cx_ctor_handler == f) { cx_err(t, "'return' in a handler of the function try block of a constructor"); return n; }
    P++;
    if (peek() == TOK_LBRACE) e = cx_braced();
    else if (peek() != TOK_SEMI) e = cx_expr();
    expect(TOK_SEMI, ";");
    if (perr) return n;
    int list = e && NK(e) == N_cxlist;
    if (f->discard) return n;
    f->nret++;
    if (f->ret_auto) {
        Type *pat = f->fn->fn->autopat, *r;
        if (!e || (!list && e->type && e->type->kind == T_void)) {
            if (cx_is_ref(pat) || pat->kind == T_ptr) { cx_err(t, "the return type '%t' cannot be deduced from a 'return' without a value", pat); return n; }
            r = ty_void;
        } else if (list) { cx_err(t, "the return type cannot be deduced from a braced list"); return n; }
        else r = cx_auto_from(pat, e, t, 0);
        if (perr) return n;
        if (f->nret > 1 && !cx_same(r, f->ret)) { cx_err(t, "the return type was deduced as '%t' and now as '%t'", f->ret, r); return n; }
        f->ret = r;
        f->fn->type = cx_with_ret(f->fn->type, r);
    }
    Type *ret = f->ret;
    if (f->is_ctor || f->is_dtor) {
        if (e && (list || e->type->kind != T_void)) { cx_err(t, "a %s cannot return a value", f->is_ctor ? "constructor" : "destructor"); return n; }
        if (e) n->a = e;
        return n;
    }
    if (ret->kind == T_void) {
        if (!e) return n;
        if (list || e->type->kind != T_void) { cx_err(t, "a 'return' with a value in a function that returns 'void'"); return n; }
        n->a = e;
        return n;
    }
    if (!e) { cx_err(t, "a 'return' without a value in a function that returns '%t'", ret); return n; }
    CxSym *v = list ? 0 : local_named(e);
    int cand = v && !(v->fl & SF_PARAM) && !cx_is_ref(v->type) && cx_is_class(ret) && cx_same_uq(v->type, ret) && !v->align;
    if (cand && f->nret == 1) f->nrvo = v;
    else if (!cand || f->nrvo != v) f->nrvo_bad = 1;
    if (v && cx_is_class(cx_noref(v->type)) && !cx_is_ref(ret)) {
        /* a local variable is moved, when that works */
        CxPos sv;
        cx_save(&sv);
        cx_trap++;
        n->a = cx_init(ret, IN_COPY, cx_xvalue(e), t);
        int bad = perr;
        cx_restore(&sv);
        if (bad) n->a = 0;
    }
    if (!n->a) n->a = list ? cx_list_init(ret, e, 1, t) : cx_init(ret, IN_COPY, e, t);
    if (perr) return n;
    if (cand) n->cs = v;
    if (!n->a) n->a = cx_mk(N_cxzero, cx_setcv(ret, 0), CAT_PR, t);
    if (cx_is_ref(ret)) {
        /* a reference to a temporary dies with the function; it stays an error in the program, not here */
    }
    return n;
}

/* ------------------------------------------------------------------ */
/* asm volatile("..." : out : in : clobbers); '::' is one token here */
static Node *asm_statement(void)
{
    Token *t = cur();
    Node *n = snode(N_asm, t), *otail = 0, *ct = 0;
    int part = 0;               /* 1 outputs, 2 inputs, 3 clobbers */
    P++;
    for (;;) {
        if (accept(TOK_VOLATILE) || accept(TOK_INLINE)) continue;
        if (peek() == TOK_GOTO) { cx_err(cur(), "asm goto is not supported"); return n; }
        break;
    }
    expect(TOK_LPAR, "(");
    if (perr) return n;
    if (peek() != TOK_STRLIT) { cx_err(cur(), "expected an asm template string"); return n; }
    uint32_t len = 0;
    for (int i = P; T[i].kind == TOK_STRLIT; i++) len += T[i].slen;
    char *buf = (char *)heap_alloc(len + 1);
    uint32_t at = 0;
    for (; peek() == TOK_STRLIT; P++) for (uint32_t i = 0; i < cur()->slen; i++) buf[at++] = cur()->sval[i];
    buf[at] = 0;
    n->sval = buf;
    n->slen = at;
    while (!perr) {
        if (accept(TOK_COLON)) part++;
        else if (accept(TOK_COLCOL)) part += 2;
        else break;
        n->op = 1;
        if (part > 3) { cx_err(cur(), "asm goto is not supported"); return n; }
        while (!perr && peek() == TOK_STRLIT) {
            Node *o = snode(N_asmop, cur());
            o->name = p_dupn(cur()->sval, cur()->slen);
            o->slen = cur()->slen;
            P++;
            if (part == 3) { if (ct) ct->next = o; else n->asm_clobbers = o; ct = o; if (!accept(TOK_COMMA)) break; continue; }
            Token *et = cur();
            expect(TOK_LPAR, "(");
            if (perr) return n;
            Node *e = cx_expr();
            expect(TOK_RPAR, ")");
            if (perr) return n;
            if (part == 1) {
                o->op = 1;
                if (o->name[0] != '=' && o->name[0] != '+') { cx_err(et, "an asm output constraint must start with '=' or '+'"); return n; }
                if (e->cat != CAT_LV || (cx_cv(e->type) & 1)) { cx_err(et, "an asm output needs an lvalue that can be written"); return n; }
                if (cx_bitfield_of(e)) { cx_err(et, "an asm output to a bit-field"); return n; }
            } else {
                int mem = o->name[0] == 'm';
                if (mem && e->cat == CAT_PR) { cx_err(et, "the asm constraint \"m\" needs an lvalue"); return n; }
                if (!mem) {
                    e = cx_rvalue(e);
                    if (perr) return n;
                    if ((cx_is_int(e->type) || cx_is_enum(e->type)) && e->kind != N_intlit) e = cx_fold(e);
                }
            }
            if (cx_is_class(e->type) && o->name[0] != 'm' && !(o->name[0] == '=' && o->name[1] == 'm')) { cx_err(et, "an asm operand of class type needs an \"m\" constraint"); return n; }
            o->a = e;
            if (otail) otail->next = o; else n->params = o;
            otail = o;
            if (!accept(TOK_COMMA)) break;
        }
        if (peek() == TOK_LBRACK) { cx_err(cur(), "named asm operands are not supported"); return n; }
    }
    expect(TOK_RPAR, ")");
    expect(TOK_SEMI, ";");
    return n;
}

/* ------------------------------------------------------------------ */
Node *cx_block(void)
{
    Token *t = cur();
    Node *head = 0, *tail = 0;
    expect(TOK_LBRACE, "{");
    cx_push(SC_BLOCK, 0);
    while (!perr && peek() != TOK_RBRACE) {
        if (peek() == TOK_EOF) { cx_err(cur(), "expected '}' at the end of the file"); break; }
        cx_append(&head, &tail, cx_stmt());
    }
    cx_pop();
    expect(TOK_RBRACE, "}");
    return block_of(head, t);
}

/* a statement; a declaration can give more than one (chained by next), or 0 */
Node *cx_stmt(void)
{
    Token *t = cur();
    if (perr) return 0;
    if (!cx_f) { cx_err(t, "a statement outside a function"); return 0; }
    switch (peek()) {
    case TOK_LBRACE: return cx_block();
    case TOK_SEMI: P++; return snode(N_nullstmt, t);
    case TOK_IF: return if_stmt();
    case TOK_WHILE: return while_stmt();
    case TOK_DO: return do_stmt();
    case TOK_FOR: return for_stmt();
    case TOK_SWITCH: return switch_stmt();
    case TOK_CASE: return case_label(0);
    case TOK_DEFAULT: return case_label(1);
    case TOK_BREAK: case TOK_CONTINUE: {
        int br = peek() == TOK_BREAK;
        P++;
        expect(TOK_SEMI, ";");
        if (!cx_f->loops && !(br && cx_f->switches)) { cx_err(t, br ? "'break' outside a loop or 'switch'" : "'continue' outside a loop"); return 0; }
        return snode(br ? N_break : N_continue, t);
    }
    case TOK_RETURN: return return_stmt();
    case TOK_GOTO: return goto_stmt();
    case TOK_ASM: return asm_statement();
    case TOK_TRY: return cx_try_stmt();
    case TOK_CO_RETURN: cx_nyi(t, "coroutines"); return 0;
    case TOK_TEMPLATE: cx_err(t, "a template cannot be declared in a block"); return 0;
    case TOK_USING: case TOK_NAMESPACE: case TOK_STATIC_ASSERT: return cx_block_decl();
    case TOK_IDENT:
        if (peek_at(1) == TOK_COLON) return label_stmt();
        break;
    case TOK_EXTENSION:
        P++;
        return cx_stmt();
    case TOK_LBRACK:
        /* [[fallthrough]]; [[likely]] stmt */
        if (peek_at(1) == TOK_LBRACK) {
            int p = P;
            cx_attrs(0);
            if (perr || P == p) break;
            if (!cx_is_decl() || peek() == TOK_IDENT) return cx_stmt();
            P = p;
        }
        break;
    case TOK_ATTRIBUTE: {
        int p = P;
        cx_attrs(0);
        if (accept(TOK_SEMI)) return snode(N_nullstmt, t);
        P = p;
        break;
    }
    default: break;
    }
    if (cx_is_decl()) return cx_block_decl();
    Node *n = expr_statement(t);
    if (perr) return 0;
    if (peek() != TOK_SEMI) { cx_err(cur(), "expected ';', got '%k'", cur()); return 0; }
    P++;
    return n;
}

/* ------------------------------------------------------------------ */
/* function bodies */
void cx_bind_params(CxSym *f)
{
    CxFunc *fn = f->fn;
    for (CxParam *p = fn->params; p && !perr; p = p->next) {
        Token *t = p->tok ? p->tok : cx_tok_of(f);
        if (!cx_is_ref(p->type)) {
            if (!cx_need_complete(p->type, t)) return;
            if (cx_is_class(p->type)) { if (cx_class_of(p->type)->is_abstract) { cx_err(t, "a parameter of the abstract type '%t'", p->type); return; } cx_dtor_ref(p->type, t); }
        }
        CxSym *v = cx_new_sym(CS_VAR, p->name, p->type, t);
        v->fl = SF_PARAM | SF_LOCAL | SF_DEFINED;
        v->infn = f;
        v->scope = cx_scope;
        p->var = v;
        if (p->name) cx_add(cx_scope, v, t);
    }
    if (fn->packs) cx_bind_packs(cx_scope, fn->params, fn->packs);
    if (fn->cls && !(f->fl & SF_STATIC)) {
        int cv = ((f->type->fq & FQ_CONST) ? 1 : 0) | ((f->type->fq & FQ_VOLATILE) ? 2 : 0);
        CxSym *th = cx_new_sym(CS_VAR, cx_n_this, ptr_to(cx_setcv(fn->cls->type, cv)), cx_tok_of(f));
        th->fl = SF_PARAM | SF_LOCAL | SF_DEFINED;
        th->infn = f;
        th->scope = cx_scope;
        fn->thisv = th;
    }
}

/* parse the body of f at its tokens.  P is left after it, the rest is the caller's to restore */
void cx_parse_body(CxSym *f)
{
    CxFunc *fn = f->fn;
    CxFn *me = (CxFn *)zalloc(sizeof(CxFn));
    Token *t = &T[fn->tokbody];
    fn->body = BODY_BUSY;
    P = fn->tokbody;
    cx_scope = fn->scope;
    cx_cls = fn->cls;
    cx_uneval = 0; cx_nogt = 0; cx_constctx = 0;
    cx_limit = fn->limit;
    if (fn->autoret && !fn->autopat) fn->autopat = f->type->fret;
    me->fn = f;
    me->ret = f->type->fret;
    me->ret_auto = fn->autoret;
    me->variadic = f->type->fvariadic;
    me->is_ctor = fn->what == FN_CTOR;
    me->is_dtor = fn->what == FN_DTOR;
    cx_f = me;
    if (!me->ret_auto && !cx_is_ref(me->ret) && me->ret->kind != T_void) {
        if (!cx_need_complete(me->ret, t)) return;
        if (cx_is_class(me->ret) && cx_class_of(me->ret)->is_abstract) { cx_err(t, "'%y' returns the abstract type '%t'", f, me->ret); return; }
    }
    cx_push(SC_FUNC, f);
    cx_bind_params(f);
    if (perr) return;
    me->thisv = fn->cls && fn->cls->lam ? 0 : fn->thisv;        /* in a lambda: the one of the function around */
    if (peek() == TOK_TRY) { cx_fn_try(f); if (perr) return; }
    else {
        if (fn->what == FN_CTOR) cx_ctor_inits(f, peek() == TOK_COLON);
        if (perr) return;
        if (peek() != TOK_LBRACE) { cx_err(cur(), "expected '{', got '%k'", cur()); return; }
        fn->tree = cx_block();
    }
    if (perr) return;
    check_jumps(me);
    if (perr) return;
    if (me->ret_auto && !me->nret) {
        Type *pat = fn->autopat;
        if (cx_is_ref(pat) || pat->kind == T_ptr) { cx_err(t, "the return type '%t' of '%y' cannot be deduced: there is no 'return'", pat, f); return; }
        f->type = cx_with_ret(f->type, ty_void);
    }
    fn->nlabels = me->nlbl;
    fn->nrvo = me->nrvo_bad ? 0 : me->nrvo;
    fn->body = BODY_DONE;
}
void cx_need_body(CxSym *f)
{
    CxFunc *fn = f->fn;
    CxPos sv;
    static int nest;
    if (perr || fn->body == BODY_DONE || fn->body == BODY_BUSY) return;
    if (nest >= 500) { cx_trap = 0; cx_err(cur(), "functions with deduced results are made more than 500 deep"); return; }
    nest++;
    cx_save(&sv);
    cx_access_off = 0;
    cx_trap = 0;                /* an error in a body is an error, also when something is only tried */
    if (fn->body == BODY_TOKENS) cx_parse_body(f);
    else if (fn->body == BODY_SYNTH) cx_synth_body(f);
    else if (f->tmpl || fn->cls) cx_tmpl_body(f);
    int e = perr;
    nest--;
    cx_restore(&sv);
    if (e) perr = 1;
}
