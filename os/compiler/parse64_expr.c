/* parse64_expr.c -- C expressions as they are read, variable length arrays and alloca, calls, members. */
#include "parse64_int.h"

static Node *cast_expr(void);

/* ------------------------------------------------------------------ */
/* expressions */

static int is_lvalue(Node *n)
{
    switch (n->kind) {
    case N_ident: return n->sym && (n->sym->kind == SK_LOCAL || n->sym->kind == SK_OBJ);
    case N_deref: case N_member: case N_strlit: case N_cliteral: return 1;
    default: return 0;
    }
}
void need_lvalue(Node *n, Token *t)
{
    if (!is_lvalue(n) || n->type->kind == T_array || n->type->kind == T_func)
        err_tok(t, "expression is not assignable", 0, 0);
}

/* a string literal: len bytes of units of elem (wide ones: little-endian), the
 * terminating zero unit not included */
Node *new_strlit_of(const char *s, uint32_t len, Type *elem, Token *t)
{
    Node *n = mk(N_strlit, t);
    n->sval = s;
    n->slen = len;
    n->type = array_of(elem, len / cc64_size(elem) + 1);
    if (cc_unit.nstrings % 64 == 0) {
        Node **nd = (Node **)heap_alloc((uint32_t)(cc_unit.nstrings + 64) * (uint32_t)sizeof(Node *));
        for (int i = 0; i < cc_unit.nstrings; i++) nd[i] = cc_unit.strings[i];
        cc_unit.strings = nd;
    }
    n->ival = (uint32_t)cc_unit.nstrings;
    cc_unit.strings[cc_unit.nstrings++] = n;
    return n;
}

static Node *new_strlit(const char *s, uint32_t len, Token *t) { return new_strlit_of(s, len, ty_char, t); }

/* the element type of a string literal of encoding enc (CC_ENC_*) */
Type *str_elem(int enc)
{
    return enc == CC_ENC_W ? ty_int : enc == CC_ENC_16 ? ty_ushort : enc == CC_ENC_32 ? ty_uint : ty_char;
}

CcSym *cur_fn;
int cur_va_gp, cur_va_stack, cur_va_save;   /* a variadic definition's va_start facts */
int cur_va_sse;                              /* xmm registers the named ones use */
int cur_variadic;
uint32_t frame_maxal;          /* the largest alignment of a local (or stack argument) */
Type *ty_va_tag;               /* struct __va_list_tag */

/* a hidden local of type t (inside a function only) */
Node *new_temp(Type *t, Token *tk)
{
    if (cc_cxx) {                          /* its place in the frame comes when the function is lowered */
        Node *x = mk(N_ident, tk);
        x->sym = new_sym("__tmp", SK_LOCAL, t, tk);
        x->name = x->sym->name;
        x->type = t;
        return x;
    }
    if (!cur_fn) { err_tok(tk, "this builtin is only allowed inside a function", 0, 0); return new_intlit(0, ty_int, tk); }
    CcSym *s = new_sym("__tmp", SK_LOCAL, t, tk);
    s->frame_off = alloc_local(t, 0);
    Node *n = mk(N_ident, tk);
    n->sym = s;
    n->name = s->name;
    n->type = t;
    return n;
}
Node *temp_use(Node *tmp, Token *tk)
{
    Node *n = mk(N_ident, tk);
    n->sym = tmp->sym; n->name = tmp->name; n->type = tmp->type;
    return n;
}
/* lhs = rhs, a plain assignment (scalar or struct) */
Node *set_node(Node *lhs, Node *rhs, Token *t)
{
    Node *n = mk(N_assign, t);
    n->op = OP_ASSIGN;
    n->a = lhs;
    n->type = unqual(lhs->type);
    n->b = is_struct(lhs->type) ? rhs : conv(rhs, n->type);
    n->optype = n->type;
    return n;
}
Node *comma_node(Node *a, Node *b, Token *t)
{
    Node *c = mk(N_comma, t);
    c->a = a;
    c->b = rv(b);
    c->type = c->b->type;
    return c;
}

/* ------------------------------------------------------------------ */
/* variable length arrays and alloca.  A VLA type's size is computed
 * into a hidden local where the type is declared (vla_pend until placed); a VLA
 * object is a hidden pointer to storage from INTR_ALLOCA.  The stack pointer is
 * saved before a block's first VLA object and restored at the block's end and by
 * break / continue out of it (as gcc does), so a VLA in a loop does not grow the
 * stack; goto out of such a block keeps the storage until the function returns. */
#define VLA_MAX 1024
static Node *vla_pend, *vla_pend_tail;
static Node *vla_saves[VLA_MAX];       /* the saved stack pointers of the open blocks with VLAs */
int nvla_saves;
int vla_blk_mark;               /* nvla_saves when the current block began */
static int vla_brk[VLA_MAX], vla_cont[VLA_MAX], nvla_brk, nvla_cont;
int vla_keep;                   /* the next block is a statement expression's: no restore */

int vla_block_scope(void) { return cur_fn != 0 && !in_params; }

void vla_reset(void)
{
    vla_pend = vla_pend_tail = 0;
    nvla_saves = vla_blk_mark = nvla_brk = nvla_cont = vla_keep = 0;
}

/* the size of t in bytes: a constant, or a VLA type's hidden size local */
Node *rt_size(Type *t, Token *tk)
{
    if (!t->vla) return new_intlit(cc64_size(t), ty_ulong, tk);
    Node *n = mk(N_ident, tk);
    n->sym = t->vla; n->name = t->vla->name; n->type = ty_ulong;
    return n;
}

Node *stack_intrin(int op, Node *a, Type *t, Token *tk)
{
    Node *n = mk(N_intrin, tk);
    n->op = op; n->a = a; n->type = t;
    return n;
}

Node *expr_stmt(Node *e, Token *tk)
{
    Node *s = mk(N_exprstmt, tk);
    s->a = e;
    return s;
}

void stmt_append(Node **head, Node **tail, Node *s)
{
    if (*tail) (*tail)->next = s; else *head = s;
    *tail = s;
}

/* inner[len], its size computed at run time */
Type *vla_of(Type *inner, Node *len, Token *tk)
{
    if (inner->kind == T_func || inner->kind == T_void) { err_tok(tk, "invalid array element type", 0, 0); return inner; }
    Type *a = array_of(inner, 0);
    Node *tmp = new_temp(ty_ulong, tk);
    if (perr) return a;
    a->vla = tmp->sym;
    Node *sz = binop_node(OP_MUL, conv(rv(len), ty_ulong), rt_size(inner, tk), ty_ulong, tk);
    Node *st = expr_stmt(set_node(tmp, sz, tk), tk);
    if (vla_pend_tail) vla_pend_tail->next = st; else vla_pend = st;
    vla_pend_tail = st;
    return a;
}

/* the pending size computations as statements, appended to a chain */
void vla_flush(Node **head, Node **tail)
{
    while (vla_pend) {
        Node *s = vla_pend;
        vla_pend = s->next;
        s->next = 0;
        stmt_append(head, tail, s);
    }
    vla_pend_tail = 0;
}

/* e after the pending size computations (a VLA type in a cast or sizeof) */
static Node *vla_wrap(Node *e, Token *tk)
{
    if (!vla_pend) return e;
    Node *h = 0, *tl = 0;
    vla_flush(&h, &tl);
    Node *c = h->a;
    for (Node *s = h->next; s; s = s->next) c = comma_node(c, s->a, tk);
    return comma_node(c, e, tk);
}

Node *vla_restore(int i, Token *tk)
{
    return expr_stmt(stack_intrin(INTR_STACKRESTORE, temp_use(vla_saves[i], tk), ty_void, tk), tk);
}

/* a VLA object s (a hidden pointer): the block's stack pointer saved before its
 * first one, then the storage */
void vla_object(CcSym *s, Token *nm, Node **head, Node **tail)
{
    if (nvla_saves == vla_blk_mark) {
        if (nvla_saves >= VLA_MAX) { err_tok(nm, "too many nested blocks with variable length arrays", 0, 0); return; }
        Node *sv = new_temp(ptr_to(ty_void), nm);
        stmt_append(head, tail, expr_stmt(set_node(sv, stack_intrin(INTR_STACKSAVE, 0, ptr_to(ty_void), nm), nm), nm));
        vla_saves[nvla_saves++] = sv;
    }
    Node *p = mk(N_ident, nm);
    p->sym = s; p->name = s->name; p->type = s->type;
    Node *mem = stack_intrin(INTR_ALLOCA, rt_size(s->vla_type, nm), ptr_to(ty_void), nm);
    stmt_append(head, tail, expr_stmt(set_node(p, mem, nm), nm));
}

/* entering (enter = 1) or leaving the body of a loop (loop = 1) or switch */
void vla_loop(int loop, int enter)
{
    if (!enter) { nvla_brk--; if (loop) nvla_cont--; return; }
    if (nvla_brk >= VLA_MAX || nvla_cont >= VLA_MAX) { err_tok(cur(), "loops nested too deeply", 0, 0); return; }
    vla_brk[nvla_brk++] = nvla_saves;
    if (loop) vla_cont[nvla_cont++] = nvla_saves;
}

/* break / continue j: the VLA storage of the blocks it leaves is released first */
Node *vla_jump(Node *j, int cont, Token *tk)
{
    int n = cont ? nvla_cont : nvla_brk;
    if (n <= 0) return j;
    int mark = cont ? vla_cont[n - 1] : vla_brk[n - 1];
    if (mark >= nvla_saves) return j;
    Node *b = mk(N_block, tk);
    b->decls = vla_restore(mark, tk);
    b->decls->next = j;
    return b;
}
Node *ternary_node(Node *c, Node *a, Node *b, Type *rt, Token *t)
{
    Node *n = mk(N_ternary, t);
    n->a = c; n->b = a; n->c = b; n->type = rt;
    return n;
}
Node *frame_char(Token *t)
{
    Node *f = mk(N_frameaddr, t);
    f->type = ptr_to(ty_void);
    return mkcast(f, ptr_to(ty_char));
}
/* tmp->name, tmp a pointer temp */
Node *tfield(Node *tmp, const char *name, Token *t)
{
    return member_named(deref(temp_use(tmp, t), t), name, t);
}

/* (cc-hosted) C11's _Generic(expr, TYPE: e, ..., default: e): the association whose type is the controlling
 * expression's (after arrays and functions become pointers, without qualifiers), else default; the controlling
 * expression is not evaluated.  long and long long are one type here, so the first of the two matches both. */
static int gen_compat(Type *a, Type *b)
{
    if (a == b) return 1;
    if (!a || !b || a->kind != b->kind) return 0;
    if (a->is_float != b->is_float || a->is_ldbl != b->is_ldbl || a->is_bool != b->is_bool || a->is_i128 != b->is_i128)
        return 0;
    switch (a->kind) {
    case T_ptr:
        return a->ptr_to->is_const == b->ptr_to->is_const && a->ptr_to->is_volatile == b->ptr_to->is_volatile &&
               (a->ptr_to->kind == T_void || b->ptr_to->kind == T_void ? a->ptr_to->kind == b->ptr_to->kind :
                gen_compat(a->ptr_to, b->ptr_to));
    case T_array: return gen_compat(a->elem, b->elem) && (!a->arr_len || !b->arr_len || a->arr_len == b->arr_len);
    case T_struct: return a->strct == b->strct;
    case T_func: return gen_compat(a->fret, b->fret);
    default: return a->size == b->size && a->is_signed == b->is_signed;
    }
}
static Node *generic_sel(Token *t)
{
    expect(TOK_LPAR, "(");
    if (perr) return new_intlit(0, ty_int, t);
    Node *c = assign();
    if (perr) return new_intlit(0, ty_int, t);
    Type *ct = c->type;
    if (ct->kind == T_array) ct = ptr_to(ct->elem);
    else if (ct->kind == T_func) ct = ptr_to(ct);
    ct = unqual(ct);
    Node *pick = 0, *dflt = 0;
    while (accept(TOK_COMMA)) {
        Type *at = 0;
        int isdef = accept(TOK_DEFAULT);
        if (!isdef) at = type_name();
        expect(TOK_COLON, ":");
        if (perr) return new_intlit(0, ty_int, t);
        Node *e = assign();
        if (perr) return new_intlit(0, ty_int, t);
        if (isdef) { if (!dflt) dflt = e; }
        else if (!pick && gen_compat(ct, unqual(at))) pick = e;
    }
    expect(TOK_RPAR, ")");
    if (perr) return new_intlit(0, ty_int, t);
    if (!pick) pick = dflt;
    if (!pick) { err_tok(t, "no association of _Generic matches the type of its expression", 0, 0); return new_intlit(0, ty_int, t); }
    return pick;
}

Node *primary(void)
{
    Token *t = cur();
    switch (peek()) {
    case TOK_LPAR: {
        P++;
        if (peek() == TOK_LBRACE) {
            /* GNU ({ stmts; expr; }): the value of the last expression statement */
            if (!cur_fn) { err_tok(t, "a statement expression is only allowed inside a function", 0, 0); return new_intlit(0, ty_int, t); }
            vla_keep = 1;                   /* its VLAs live until the function returns */
            Node *blk = compound();
            expect(TOK_RPAR, ")");
            if (perr) return new_intlit(0, ty_int, t);
            Node *se = mk(N_stmtexpr, t);
            Node *last = blk->decls, *prev = 0;
            while (last && last->next) { prev = last; last = last->next; }
            se->a = blk;
            se->type = ty_void;
            if (last && last->kind == N_exprstmt && last->a) {
                Node *v = rv(last->a);
                if (v->type && v->type->kind != T_void) {
                    if (prev) prev->next = 0; else blk->decls = 0;
                    se->b = v;
                    se->type = v->type;
                }
            }
            return se;
        }
        Node *e = expr();
        expect(TOK_RPAR, ")");
        return e;
    }
    case TOK_INTLIT: {
        P++;
        unsigned long long v = t->ival64;
        int fl = t->lflags;
        int u = fl & CC_LIT_U, l = fl & (CC_LIT_L | CC_LIT_LL), nd = fl & CC_LIT_NONDEC;
        Type *ty;
        if (!l && !u && v <= 0x7FFFFFFFULL) ty = ty_int;
        else if (!l && (u || nd) && v <= 0xFFFFFFFFULL) ty = ty_uint;
        else if (!u && v <= 0x7FFFFFFFFFFFFFFFULL) ty = ty_long;
        else ty = ty_ulong;
        return new_intlit((long long)v, ty, t);
    }
    case TOK_CHARLIT:
        /* u'x' is a char16_t, U'x' a char32_t, L'x' a wchar_t (int) */
        P++;
        return new_intlit((long long)t->ival64, t->lflags == CC_ENC_16 ? ty_ushort : t->lflags == CC_ENC_32 ? ty_uint : ty_int, t);
    case TOK_FLTLIT: {
        /* a floating constant, correctly rounded (fpconst.c) */
        P++;
        Type *ty = (t->lflags & CC_LIT_F) ? ty_float : (t->lflags & CC_LIT_L) ? ty_ldouble : ty_double;
        uint64_t bits = 0;
        if (!cc64_is_flt(ty)) { err_tok(t, "long double constants need -mlong-double-64", 0, 0); return new_intlit(0, ty_int, t); }
        if (fp_parse(t->text, t->slen, fpk(ty), &bits)) { err_tok(t, "invalid floating constant '", t->text, "'"); return new_intlit(0, ty_int, t); }
        Node *n = new_intlit(0, ty, t);
        n->val64 = bits;
        n->ival = (uint32_t)bits;
        return n;
    }
    case TOK_STRLIT: {
        uint32_t total = 0;
        int k = P;
        while (k < NT && T[k].kind == TOK_STRLIT) { total += T[k].slen; k++; }
        char *buf = (char *)heap_alloc(total + 1);
        uint32_t at = 0;
        while (P < k) {
            for (uint32_t i = 0; i < T[P].slen; i++) buf[at++] = T[P].sval[i];
            P++;
        }
        buf[at] = 0;
        return new_strlit_of(buf, total, str_elem(t->lflags), t);
    }
    case TOK_IDENT: {
        P++;
        Ent *e = lookup(t->text, 0);
        if (!e) {
            if (p_prefix(t->text, "__builtin_") || p_prefix(t->text, "__atomic_") || p_prefix(t->text, "__sync_")) {
                Node *b = builtin_call(t);
                return b ? b : new_intlit(0, ty_int, t);
            }
            if ((p_streq(t->text, "__func__") || p_streq(t->text, "__FUNCTION__")) && cur_fn)
                return new_strlit(cur_fn->name, p_slen(cur_fn->name), t);
            if (p_streq(t->text, "_Generic") && peek() == TOK_LPAR) return generic_sel(t);
            err_tok(t, "undeclared identifier '", t->text, "'");
            return new_intlit(0, ty_int, t);
        }
        CcSym *s = e->sym;
        if (s->kind == SK_ENUMC) return new_intlit(s->enumval, s->type, t);
        if (s->kind == SK_TYPEDEF) { err_tok(t, "unexpected type name '", t->text, "'"); return new_intlit(0, ty_int, t); }
        Node *n = mk(N_ident, t);
        n->sym = s;
        n->name = s->name;
        n->type = s->type;
        if (s->vla_type) {                  /* a VLA object: *hidden pointer */
            Node *d = mk(N_deref, t);
            d->a = n;
            d->type = s->vla_type;
            return d;
        }
        return n;
    }
    default:
        err_tok(t, "expected an expression, got '", tok_spell(t), "'");
        return new_intlit(0, ty_int, t);
    }
}

Node *call(Node *fn, Token *t)
{
    /* after '(' */
    Type *ft = 0;
    Node *callee = fn;
    if (fn->type->kind == T_func) ft = fn->type;
    else if (is_ptr(fn->type) && fn->type->ptr_to->kind == T_func) ft = fn->type->ptr_to;
    if (!ft) { err_tok(t, "called object is not a function", 0, 0); return fn; }
    const char *fname = (fn->kind == N_ident && fn->sym) ? fn->sym->name : "(function pointer)";
    Node *n = mk(N_call, t);
    n->type = ft->fret;
    if (ft->fret->is_float && !cc64_is_flt(ft->fret)) { err_tok(t, "calling '", fname, "', which returns long double, needs -mlong-double-64"); return fn; }
    if (is_struct(ft->fret)) {
        if (!ft->fret->strct->complete) { err_tok(t, "calling '", fname, "' with an incomplete return type"); return fn; }
        uint32_t sz = cc64_size(ft->fret);
        n->frame_aux = alloc_local(array_of(ty_long, (sz + 7) / 8), cc64_align(ft->fret));
    }
    Node *head = 0, *tail = 0;
    Node *pp = ft->fparams;
    int nargs = 0;
    if (peek() != TOK_RPAR) {
        for (;;) {
            Node *arg = assign();
            /* an argument aligned to more than 16 goes on the stack at an
             * address aligned so: x64.c realigns this function's frame */
            if (cur_fn && arg->type && cc64_align(arg->type) > 16 && cc64_align(arg->type) > frame_maxal) frame_maxal = cc64_align(arg->type);
            if (perr) return n;
            if (is_struct(arg->type)) {
                if (pp && (!is_struct(pp->type) || pp->type->strct != arg->type->strct))
                    { err_tok(t, "incompatible struct argument in a call to '", fname, "'"); return n; }
                if (!arg->type->strct->complete) { err_tok(t, "incomplete struct argument", 0, 0); return n; }
            } else if (pp && is_struct(pp->type)) {
                err_tok(t, "a struct argument is needed in a call to '", fname, "'");
                return n;
            }
            if (is_struct(arg->type)) { if (pp) pp = pp->next; }
            else if (pp) { arg = conv(arg, pp->type); pp = pp->next; }
            else {
                if (ft->fproto && !ft->fvariadic) { err_tok(t, "too many arguments to function '", fname, "'"); return n; }
                arg = promote(arg);
                if (cc64_is_flt(arg->type) && arg->type->size == 4) arg = conv(arg, ty_double);   /* float -> double */
            }
            if (tail) tail->next = arg; else head = arg;
            tail = arg;
            nargs++;
            if (!accept(TOK_COMMA)) break;
        }
    }
    expect(TOK_RPAR, ")");
    if (pp && ft->fproto) { err_tok(t, "too few arguments to function '", fname, "'"); return n; }
    n->a = (fn->kind == N_ident && fn->type->kind == T_func) ? fn : rv(callee);
    n->params = head;
    n->op = (!ft->fproto || ft->fvariadic) ? 1 : 0;
    n->ival = (uint32_t)nargs;
    return n;
}

/* the member `name` of struct / union type t, looking into anonymous struct /
 * union members: path[] gets the fields from the outermost in; returns the
 * depth, 0 if there is no such member */
int field_chain(Type *t, const char *name, Field **path, int max)
{
    if (!t || t->kind != T_struct || !t->strct || max < 1) return 0;
    for (Field *f = t->strct->fields; f; f = f->next) {
        if (f->name && p_streq(f->name, name)) { path[0] = f; return 1; }
        if (!f->name && !f->is_bitfield) {
            int d = field_chain(f->type, name, path + 1, max - 1);
            if (d) { path[0] = f; return d + 1; }
        }
    }
    return 0;
}
Field *find_field_path(Type *t, const char *name, long long *off)
{
    Field *path[16];
    int d = field_chain(t, name, path, 16);
    if (!d) return 0;
    *off = 0;
    for (int i = 0; i < d; i++) *off += path[i]->offset;
    return path[d - 1];
}

/* the type a bit-field's value has (gcc): int when int holds every value */
Type *bitfield_type(Field *f)
{
    if (f->type->is_bool) return ty_bool;      /* a value stored in it is converted to 0 / 1 */
    if (f->bit_width < 32) return ty_int;
    if (f->bit_width == 32 && cc64_size(f->type) == 4) return f->type->kind == T_int ? ty_int : ty_uint;
    return f->type->kind == T_long || f->type->kind == T_int ? ty_long : ty_ulong;
}

Node *member_field(Node *base, Field *f, Token *t)
{
    Node *n = mk(N_member, t);
    n->a = base;
    n->field = f;
    n->name = f->name;
    Type *ft = f->is_bitfield ? bitfield_type(f) : f->type;
    if (base->type->is_const || base->type->is_volatile)
        ft = qualify(ft, base->type->is_const, base->type->is_volatile);
    n->type = ft;
    return n;
}

Node *member_named(Node *base, const char *name, Token *t)
{
    if (!is_struct(base->type)) { err_tok(t, "member access into a non-struct value", 0, 0); return base; }
    if (!base->type->strct->complete) { err_tok(t, "member access into an incomplete struct", 0, 0); return base; }
    Field *path[16];
    int d = field_chain(base->type, name, path, 16);
    if (!d) { err_tok(t, "no member named '", name, "'"); return base; }
    for (int i = 0; i < d; i++) base = member_field(base, path[i], t);
    return base;
}

static Node *member(Node *base, Token *nm, Token *t)
{
    return member_named(base, nm->text, nm);
}

Node *deref(Node *p, Token *t)
{
    p = rv(p);
    if (!is_ptr(p->type)) { err_tok(t, "indirection requires a pointer", 0, 0); return p; }
    Node *n = mk(N_deref, t);
    n->a = p;
    n->type = p->type->ptr_to;
    return n;
}

static Node *incdec(NodeKind k, int op, Node *a, Token *t)
{
    need_lvalue(a, t);
    if (!cc64_is_scalar(a->type)) { err_tok(t, "invalid operand to ++ / --", 0, 0); return a; }
    Node *n = mk(k, t);
    n->op = op;
    n->a = a;
    n->type = a->type;
    n->ival = is_ptr(a->type) ? cc64_size(a->type->ptr_to) : 1;
    if (is_ptr(a->type) && a->type->ptr_to->vla) err_tok(t, "++ / -- of a pointer to a variable length array is not supported", 0, 0);
    return n;
}

static Node *postfix_from(Node *n);

static Node *postfix(void)
{
    return postfix_from(primary());
}
static Node *postfix_from(Node *n)
{
    for (;;) {
        Token *t = cur();
        if (perr) return n;
        if (accept(TOK_LBRACK)) {
            Node *i = expr();
            expect(TOK_RBRACK, "]");
            n = deref(make_binop(OP_ADD, n, i, t), t);
        } else if (accept(TOK_LPAR)) {
            n = call(n, t);
        } else if (accept(TOK_DOT)) {
            Token *nm = cur();
            expect(TOK_IDENT, "member name");
            if (perr) return n;
            n = member(n, nm, t);
        } else if (accept(TOK_ARROW)) {
            Token *nm = cur();
            expect(TOK_IDENT, "member name");
            if (perr) return n;
            n = member(deref(n, t), nm, t);
        } else if (accept(TOK_INC)) {
            n = incdec(N_postinc, OP_ADD, n, t);
        } else if (accept(TOK_DEC)) {
            n = incdec(N_postinc, OP_SUB, n, t);
        } else return n;
    }
}

Node *unop(int op, Node *a, Type *t, Token *tk)
{
    Node *n = mk(N_unop, tk);
    n->op = op; n->a = a; n->type = t;
    return n;
}

static Node *unary(void)
{
    if (cc_cxx) return cx_c_expr(0);
    Token *t = cur();
    switch (peek()) {
    case TOK_INC: P++; return incdec(N_preinc, OP_ADD, unary(), t);
    case TOK_DEC: P++; return incdec(N_preinc, OP_SUB, unary(), t);
    case TOK_AMP: {
        P++;
        Node *a = cast_expr();
        if (perr) return a;
        if (!(is_lvalue(a) || a->type->kind == T_func)) { err_tok(t, "cannot take the address of an rvalue", 0, 0); return a; }
        if (a->kind == N_member && a->field->is_bitfield) { err_tok(t, "cannot take the address of a bit-field", 0, 0); return a; }
        Node *n = mk(N_addr, t);
        n->a = a;
        n->type = ptr_to(a->type);
        return n;
    }
    case TOK_STAR: {
        P++;
        Node *a = cast_expr();
        if (perr) return a;
        if (a->type->kind == T_func) return a;          /* *f == f */
        return deref(a, t);
    }
    case TOK_PLUS: {
        P++;
        Node *a = promote(cast_expr());
        if (!is_arith(a->type)) err_tok(t, "invalid operand to unary +", 0, 0);
        return a;
    }
    case TOK_MINUS: {
        P++;
        Node *a = promote(cast_expr());
        if (perr) return a;
        if (cc64_is_flt(a->type)) {
            /* the sign flips (not 0 - a: -0.0, NaN) */
            int k;
            uint64_t b;
            if (fconst(a, &k, &b)) return new_fltlit(fp_neg(k, b), a->type, a);
            return unop(U_NEG, a, a->type, t);
        }
        if (!cc64_is_int(a->type)) { err_tok(t, "invalid operand to unary -", 0, 0); return a; }
        if (a->kind == N_intlit) return new_intlit(trunc_to(0 - (long long)a->val64, a->type), a->type, t);
        return unop(U_NEG, a, a->type, t);
    }
    case TOK_TILDE: {
        P++;
        Node *a = promote(cast_expr());
        if (perr) return a;
        if (!cc64_is_int(a->type)) { err_tok(t, "invalid operand to ~", 0, 0); return a; }
        if (a->kind == N_intlit) return new_intlit(trunc_to(~(long long)a->val64, a->type), a->type, t);
        return unop(U_BNOT, a, a->type, t);
    }
    case TOK_BANG: {
        P++;
        Node *a = rv(cast_expr());
        if (perr) return a;
        if (!cc64_is_scalar(a->type)) { err_tok(t, "invalid operand to !", 0, 0); return a; }
        {
            int k;
            uint64_t b;
            if (fconst(a, &k, &b)) return new_intlit(fp_iszero(k, b), ty_int, t);
        }
        return unop(U_LNOT, a, ty_int, t);
    }
    case TOK_SIZEOF: {
        P++;
        Type *ty;
        if (peek() == TOK_LPAR && is_type_start(&T[P + 1 < NT ? P + 1 : NT - 1])) {
            P++;
            ty = type_name();
            expect(TOK_RPAR, ")");
        } else {
            Node *a = unary();
            ty = a->type;
        }
        if (perr) return new_intlit(0, ty_ulong, t);
        if (ty->kind == T_struct && !ty->strct->complete) { err_tok(t, "sizeof an incomplete type", 0, 0); return new_intlit(0, ty_ulong, t); }
        if (ty->vla) return vla_wrap(rt_size(ty, t), t);       /* computed at run time */
        return new_intlit(cc64_size(ty), ty_ulong, t);
    }
    case TOK_IDENT:
        if (p_streq(t->text, "__alignof__") || p_streq(t->text, "_Alignof") || p_streq(t->text, "__alignof")) {
            P++;
            expect(TOK_LPAR, "(");
            Type *ty;
            if (is_type_start(cur())) ty = type_name();
            else ty = expr()->type;
            expect(TOK_RPAR, ")");
            return new_intlit(cc64_align(ty), ty_ulong, t);
        }
        if (p_streq(t->text, "__extension__")) { P++; return cast_expr(); }
        return postfix();
    default:
        return postfix();
    }
}
uint32_t init_flex;              /* see initializer() */
int init_static;               /* parsing a static object's initializer */
uint32_t frame;
int nstatics;
Node *fn_statics, *fn_statics_tail;
int ncliterals;                /* file-scope compound literals so far */

/* (T){ ... }: an unnamed object; automatic inside a function body, static
 * at file scope (gcc's name: __compound_literal.N) */
static Node *compound_literal(Type *ty, Token *t)
{
    if (ty->kind == T_void || ty->kind == T_func) { err_tok(t, "invalid compound literal type", 0, 0); return new_intlit(0, ty_int, t); }
    if (cur_fn && !init_static) {
        CcSym *s = new_sym("__cliteral", SK_LOCAL, ty, t);
        Node *items = initializer(&s->type);
        if (perr) return new_intlit(0, ty_int, t);
        if (s->type->kind == T_struct && !s->type->strct->complete) { err_tok(t, "compound literal of an incomplete type", 0, 0); return new_intlit(0, ty_int, t); }
        s->frame_off = alloc_local(s->type, 0);
        Node *v = mk(N_vardecl, t);
        v->sym = s;
        v->a = items;
        v->op = (s->type->kind == T_array || s->type->kind == T_struct) ? 1 : 0;
        Node *n = mk(N_cliteral, t);
        n->a = v;
        n->sym = s;
        n->name = s->name;
        n->type = s->type;
        return n;
    }
    char *nm = (char *)heap_alloc(32);
    const char *pfx = "__compound_literal.";
    uint32_t k = 0;
    while (pfx[k]) { nm[k] = pfx[k]; k++; }
    char d[12];
    int nd = 0;
    uint32_t v = (uint32_t)ncliterals++;
    do { d[nd++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (nd) nm[k++] = d[--nd];
    nm[k] = 0;
    CcSym *s = new_sym(nm, SK_OBJ, ty, t);
    s->is_static = 1;
    s->defined = 1;
    if (cur_fn) s->is_local_static = 1;
    int save = init_static;
    init_static = 1;
    s->init = initializer(&s->type);
    s->flex_size = init_flex;
    init_static = save;
    if (perr) return new_intlit(0, ty_int, t);
    add_global(s);
    if (cur_fn) {
        Node *vd = mk(N_vardecl, t);
        vd->sym = s;
        if (fn_statics_tail) fn_statics_tail->next = vd; else fn_statics = vd;
        fn_statics_tail = vd;
    }
    Node *n = mk(N_ident, t);
    n->sym = s;
    n->name = s->name;
    n->type = s->type;
    return n;
}

static Node *cast_expr(void)
{
    Token *t = cur();
    if (peek() == TOK_LPAR && is_type_start(&T[P + 1 < NT ? P + 1 : NT - 1])) {
        P++;
        Type *ty = type_name();
        expect(TOK_RPAR, ")");
        if (peek() == TOK_LBRACE) {
            if (ty->vla) { err_tok(t, "a compound literal of variable length array type", 0, 0); return new_intlit(0, ty_int, t); }
            return postfix_from(compound_literal(ty, t));
        }
        Node *a = rv(cast_expr());
        if (perr) return a;
        if (ty->kind == T_void) return vla_wrap(mkcast(a, ty), t);
        if (!cc64_is_scalar(ty) || !cc64_is_scalar(a->type)) { err_tok(t, "invalid cast", 0, 0); return a; }
        return vla_wrap(mkcast(a, ty), t);
    }
    return unary();
}

static int binprec(TokenKind k, int *op)
{
    switch (k) {
    case TOK_LOR: *op = OP_LOR; return 1;
    case TOK_LAND: *op = OP_LAND; return 2;
    case TOK_OR: *op = OP_BOR; return 3;
    case TOK_XOR: *op = OP_XOR; return 4;
    case TOK_AMP: *op = OP_BAND; return 5;
    case TOK_EQ: *op = OP_EQ; return 6;
    case TOK_NE: *op = OP_NE; return 6;
    case TOK_LT: *op = OP_LT; return 7;
    case TOK_LE: *op = OP_LE; return 7;
    case TOK_GT: *op = OP_GT; return 7;
    case TOK_GE: *op = OP_GE; return 7;
    case TOK_SHL: *op = OP_SHL; return 8;
    case TOK_SHR: *op = OP_SHR; return 8;
    case TOK_PLUS: *op = OP_ADD; return 9;
    case TOK_MINUS: *op = OP_SUB; return 9;
    case TOK_STAR: *op = OP_MUL; return 10;
    case TOK_SLASH: *op = OP_DIV; return 10;
    case TOK_PCT: *op = OP_MOD; return 10;
    default: return 0;
    }
}

static Node *binary(int minprec)
{
    Node *lhs = cast_expr();
    for (;;) {
        int op = 0;
        int pr = binprec(peek(), &op);
        if (!pr || pr < minprec) return lhs;
        Token *t = cur();
        P++;
        Node *rhs = binary(pr + 1);
        if (perr) return lhs;
        lhs = make_binop(op, lhs, rhs, t);
    }
}

Node *conditional(void)
{
    if (cc_cxx) return cx_c_expr(1);
    Node *c = binary(1);
    Token *t = cur();
    if (!accept(TOK_QUESTION)) return c;
    int elvis = peek() == TOK_COLON;                /* GNU a ?: b */
    Node *a = elvis ? 0 : expr();
    expect(TOK_COLON, ":");
    Node *b = conditional();
    if (perr) return c;
    c = rv(c);
    if (!cc64_is_scalar(c->type)) { err_tok(t, "condition is not a scalar", 0, 0); return c; }
    if (elvis) {
        /* a ?: b is a ? a : b with a evaluated once: (tmp = a) ? tmp : b */
        long long cv;
        if (cc64_is_int(c->type) && ceval(c, &cv)) a = c;
        else {
            Node *tmp = new_temp(unqual(c->type), t);
            a = temp_use(tmp, t);
            c = set_node(tmp, c, t);
        }
    }
    a = rv(a); b = rv(b);
    Type *rt;
    if (is_arith(a->type) && is_arith(b->type) && (cc64_is_flt(a->type) || cc64_is_flt(b->type)))
        rt = flt_common(a->type, b->type);
    else if (cc64_is_int(a->type) && cc64_is_int(b->type)) rt = common_type(promote(a)->type, promote(b)->type);
    else if (a->type->kind == T_void || b->type->kind == T_void) rt = ty_void;
    else if (is_ptr(a->type) && is_ptr(b->type)) rt = a->type->ptr_to->kind == T_void ? a->type : b->type->ptr_to->kind == T_void ? b->type : a->type;
    else if (is_ptr(a->type) && is_null_const(b)) rt = a->type;
    else if (is_ptr(b->type) && is_null_const(a)) rt = b->type;
    else if (is_struct(a->type) && is_struct(b->type) && a->type->strct == b->type->strct) rt = a->type;
    else { err_tok(t, "type mismatch in conditional expression", 0, 0); return c; }
    Node *n = mk(N_ternary, t);
    n->a = c;
    n->b = rt->kind == T_void ? a : conv(a, rt);
    n->c = rt->kind == T_void ? b : conv(b, rt);
    n->type = rt;
    return n;
}

int assign_op(TokenKind k)
{
    switch (k) {
    case TOK_ASSIGN: return OP_ASSIGN;
    case TOK_PLUSASSIGN: return OP_ADD;
    case TOK_MINUSASSIGN: return OP_SUB;
    case TOK_STARASSIGN: return OP_MUL;
    case TOK_SLASHASSIGN: return OP_DIV;
    case TOK_PCTASSIGN: return OP_MOD;
    case TOK_AMPASSIGN: return OP_BAND;
    case TOK_ORASSIGN: return OP_BOR;
    case TOK_XORASSIGN: return OP_XOR;
    case TOK_SHLASSIGN: return OP_SHL;
    case TOK_SHRASSIGN: return OP_SHR;
    default: return 0;
    }
}

Type *unqual(Type *t)
{
    if (!t->is_const && !t->is_volatile) return t;
    Type *u = (Type *)zalloc(sizeof(Type));
    *u = *t;
    u->is_const = 0; u->is_volatile = 0;
    return u;
}

Node *assign(void)
{
    if (cc_cxx) return cx_c_expr(2);
    Node *lhs = conditional();
    int op = assign_op(peek());
    if (!op) return lhs;
    Token *t = cur();
    P++;
    Node *rhs = assign();
    if (perr) return lhs;
    need_lvalue(lhs, t);
    if (perr) return lhs;
    Node *n = mk(N_assign, t);
    n->op = op;
    n->a = lhs;
    n->type = unqual(lhs->type);
    if (op == OP_ASSIGN) {
        if (is_struct(lhs->type)) {
            if (!is_struct(rhs->type) || rhs->type->strct != lhs->type->strct) { err_tok(t, "incompatible struct assignment", 0, 0); return lhs; }
            n->b = rhs;
        } else {
            rhs = rv(rhs);
            if (!cc64_is_scalar(rhs->type)) { err_tok(t, "incompatible types in assignment", 0, 0); return lhs; }
            n->b = conv(rhs, n->type);
        }
        n->optype = n->type;
        return n;
    }
    if (!cc64_is_scalar(lhs->type)) { err_tok(t, "invalid compound assignment", 0, 0); return lhs; }
    if (is_ptr(lhs->type)) {
        if (op != OP_ADD && op != OP_SUB) { err_tok(t, "invalid compound assignment to a pointer", 0, 0); return lhs; }
        Node *idx = promote(rhs);
        if (!cc64_is_int(idx->type)) { err_tok(t, "invalid compound assignment to a pointer", 0, 0); return lhs; }
        idx = mkcast(idx, ty_long);
        uint32_t es = cc64_size(lhs->type->ptr_to);
        if (lhs->type->ptr_to->vla) idx = binop_node(OP_MUL, idx, mkcast(rt_size(lhs->type->ptr_to, t), ty_long), ty_long, t);
        else if (es != 1) idx = binop_node(OP_MUL, idx, new_intlit(es, ty_long, t), ty_long, t);
        n->b = idx;
        n->optype = n->type;
        return n;
    }
    rhs = promote(rhs);
    if (perr) return lhs;
    if (cc64_is_flt(rhs->type) || cc64_is_flt(lhs->type)) {
        /* i += 1.5, f *= 3: done in the common floating type */
        if (!is_arith(rhs->type) || !is_arith(lhs->type) || !(op == OP_ADD || op == OP_SUB || op == OP_MUL || op == OP_DIV))
            { err_tok(t, "invalid compound assignment", 0, 0); return lhs; }
        n->optype = flt_common(lhs->type, rhs->type);
        n->b = conv(rhs, n->optype);
        return n;
    }
    if (!cc64_is_int(rhs->type)) { err_tok(t, "invalid compound assignment", 0, 0); return lhs; }
    Type *lt = promote(lhs)->type;
    if (op == OP_SHL || op == OP_SHR) {
        n->optype = lt;
        n->b = conv(rhs, ty_int);
    } else {
        n->optype = common_type(lt, rhs->type);
        n->b = conv(rhs, n->optype);
    }
    return n;
}

Node *expr(void)
{
    if (cc_cxx) return cx_c_expr(3);
    Node *n = assign();
    while (peek() == TOK_COMMA) {
        Token *t = cur();
        P++;
        Node *b = assign();
        if (perr) return n;
        Node *c = mk(N_comma, t);
        c->a = n;
        c->b = rv(b);
        c->type = c->b->type;
        n = c;
    }
    return n;
}
