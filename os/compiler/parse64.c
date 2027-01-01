/* parse64.c -- the LP64 front end of the x86-64 back end.
 *
 * parse() is the way in.  This file has the statements, the functions and the
 * file scope; types and scopes are in parse64_type.c, declarations in _decl.c,
 * expressions in _expr.c, _const.c and _builtin.c, initializers in _init.c.
 *
 * They read the Token[] stream once and do the semantic work on the way:
 * scopes, typedefs, struct / union / enum layout with packed and aligned(N),
 * the LP64 type of every expression, the usual arithmetic conversions (made
 * explicit as N_cast nodes), scaled pointer arithmetic, folded sizeof / enum
 * constants, initializers flattened into
 * (offset, type, value) items.  The AST conventions are in cc64.h; x64.c
 * turns the result into an ELF64 object.
 *
 * Errors go through cc_error(); the first one stops the parse (every later
 * token reads as end-of-file) and parse() returns NULL.
 *
 * Freestanding (heap_alloc only) and written in the subset this compiler
 * accepts, so the compiler can build itself. */
#include "parse64_int.h"

CcUnit cc_unit;

/* ------------------------------------------------------------------ */
/* statements */

typedef struct { const char *name; int id; int defined; Token *use; } Lbl;
static Lbl *lbls;
int nlbls;
static int lblcap;

int label_id(Token *t, int define)
{
    for (int i = 0; i < nlbls; i++)
        if (p_streq(lbls[i].name, t->text)) {
            if (define) {
                if (lbls[i].defined) err_tok(t, "duplicate label '", t->text, "'");
                lbls[i].defined = 1;
            }
            return lbls[i].id;
        }
    if (nlbls >= lblcap) {
        int nc = lblcap ? lblcap * 2 : 16;
        Lbl *nd = (Lbl *)heap_alloc((uint32_t)nc * (uint32_t)sizeof(Lbl));
        for (int i = 0; i < nlbls; i++) nd[i] = lbls[i];
        lbls = nd; lblcap = nc;
    }
    Lbl *l = &lbls[nlbls];
    l->name = t->text; l->id = nlbls; l->defined = define; l->use = t;
    return nlbls++;
}

#define MAXSW 64
static Node *sw_stack[MAXSW];
static int nsw;
static int loop_depth;

int32_t alloc_local(Type *t, uint32_t align_attr)
{
    uint32_t sz = cc64_size(t), al = cc64_align(t);
    if (t->kind == T_array && sz >= 16 && al < 16) al = 16;
    if (align_attr > al) al = align_attr;
    if (al > frame_maxal) frame_maxal = al;
    if (sz == 0) sz = 1;
    frame = align_up(frame + sz, al);
    return -(int32_t)frame;
}

static char *static_local_name(const char *name)
{
    /* gcc's spelling: name.N, numbered across the file */
    uint32_t n = p_slen(name);
    char *s = (char *)heap_alloc(n + 13);
    for (uint32_t i = 0; i < n; i++) s[i] = name[i];
    s[n] = '.';
    char d[12];
    int k = 0;
    uint32_t v = (uint32_t)nstatics++;
    do { d[k++] = (char)('0' + v % 10); v /= 10; } while (v);
    uint32_t at = n + 1;
    while (k) s[at++] = d[--k];
    s[at] = 0;
    return s;
}

static int struct_check(Type *ty, Token *t, const char *name)
{
    (void)ty; (void)t; (void)name;
    return 0;
}

static CcSym *declare_global(Token *nm, Type *ty, DeclSpec *ds, Attr *at);

/* a declarator's asm label, __asm__("name"): the symbol's name in
 * the object, or a register variable's register; 0 if there is none */
const char *asm_label(void)
{
    if (peek() != TOK_ASM) return 0;
    P++;
    expect(TOK_LPAR, "(");
    if (perr) return 0;
    if (peek() != TOK_STRLIT) { err_tok(cur(), "expected an asm string", 0, 0); return 0; }
    Node *t = primary();
    expect(TOK_RPAR, ")");
    if (perr) return 0;
    char *nm = (char *)zalloc(t->slen + 1);
    for (uint32_t i = 0; i < t->slen; i++) nm[i] = t->sval[i];
    if (!nm[0]) { err_tok(cur(), "empty asm label", 0, 0); return 0; }
    return nm;
}

/* a declaration inside a function; returns the statements it needs */
static Node *local_decl(void)
{
    Token *start = cur();
    DeclSpec ds;
    Type *base = declspec(&ds);
    Node *head = 0, *tail = 0;
    if (accept(TOK_SEMI)) return 0;
    for (;;) {
        Token *nm = 0;
        Attr at;
        at = ds.attr;
        Type *ty = declarator(base, &nm);
        const char *alabel = asm_label();
        attributes(&at);
        if (perr) return head;
        vla_flush(&head, &tail);            /* the sizes of VLA types declared here */
        if (!nm) { err_tok(start, "declaration without a name", 0, 0); return head; }
        if (peek() == TOK_ASM) { err_tok(cur(), "asm label after the attributes", 0, 0); return head; }
        if (alabel && ds.is_typedef) { err_tok(nm, "asm label on a typedef", 0, 0); return head; }
        if (ds.is_typedef) {
            CcSym *s = new_sym(nm->text, SK_TYPEDEF, typedef_aligned(ty, at.aligned), nm);
            declare(nm->text, 0, s, 0);
            dvl_typedef(ty, nm->text);
        } else if (ty->kind == T_func || ds.is_extern) {
            if (struct_check(ty, nm, nm->text)) return head;
            CcSym *s = declare_global(nm, ty, &ds, &at);
            if (alabel) s->elfname = alabel;
            declare(nm->text, 0, s, 0);
            if (peek() == TOK_ASSIGN) { err_tok(cur(), "block-scope extern with an initializer", 0, 0); return head; }
        } else if (ds.is_static && ty->vla) {
            err_tok(nm, "a static variable length array", 0, 0);
            return head;
        } else if (ty->vla) {
            /* a VLA object: nm is a hidden pointer to the storage */
            if (ds.is_thread) { err_tok(nm, "a thread-local variable length array", 0, 0); return head; }
            if (peek() == TOK_ASSIGN) { err_tok(nm, "a variable length array cannot be initialized", 0, 0); return head; }
            CcSym *s = new_sym(nm->text, SK_LOCAL, ptr_to(ty), nm);
            s->vla_type = ty;
            s->frame_off = alloc_local(s->type, 0);
            declare(nm->text, 0, s, 0);
            if (cc_debug) dw_local(s);                /* (cc-dwarf) */
            vla_object(s, nm, &head, &tail);
            if (perr) return head;
        } else if (ds.is_static) {
            CcSym *s = new_sym(nm->text, SK_OBJ, ty, nm);
            s->is_static = 1;
            s->is_local_static = 1;
            s->elfname = alabel ? alabel : static_local_name(nm->text);
            s->align_attr = at.aligned;
            s->section = at.section;
            s->is_used = at.used;
            s->is_tls = ds.is_thread;
            s->defined = 1;
            declare(nm->text, 0, s, 0);
            if (cc_debug) dw_local(s);                /* (cc-dwarf) */
            add_global(s);
            if (accept(TOK_ASSIGN)) {
                init_static = 1;
                s->init = initializer(&s->type);
                s->flex_size = init_flex;
                init_static = 0;
            }
            if (s->type->kind == T_array && s->type->arr_len == 0) { err_tok(nm, "array size missing in '", nm->text, "'"); return head; }
            Node *v = mk(N_vardecl, nm);
            v->sym = s;
            if (fn_statics_tail) fn_statics_tail->next = v; else fn_statics = v;
            fn_statics_tail = v;
        } else {
            if (ty->kind == T_void) { err_tok(nm, "variable '", nm->text, "' declared void"); return head; }
            if (ds.is_thread) { err_tok(nm, "function-scope '", nm->text, "' implicitly auto and declared thread-local"); return head; }
            CcSym *s = new_sym(nm->text, SK_LOCAL, ty, nm);
            s->align_attr = at.aligned;
            if (alabel) {
                /* a register variable: asm operands naming it use that register */
                int r = cc_asm_clobber_reg(alabel);
                if (r < 0 || r == 4 || r == 5) { err_tok(nm, "bad register '", alabel, "' for a register variable"); return head; }
                s->asmreg = r + 1;
            }
            declare(nm->text, 0, s, 0);
            Node *items = 0;
            if (accept(TOK_ASSIGN)) items = initializer(&s->type);
            if (perr) return head;
            if (s->type->kind == T_array && s->type->arr_len == 0) { err_tok(nm, "array size missing in '", nm->text, "'"); return head; }
            if (s->type->kind == T_struct && !s->type->strct->complete) { err_tok(nm, "variable '", nm->text, "' has incomplete type"); return head; }
            s->frame_off = alloc_local(s->type, s->align_attr);
            if (cc_debug) dw_local(s);                /* (cc-dwarf) */
            if (items) {
                Node *v = mk(N_vardecl, nm);
                v->sym = s;
                v->a = items;
                v->op = (s->type->kind == T_array || s->type->kind == T_struct) ? 1 : 0;
                if (tail) tail->next = v; else head = v;
                tail = v;
            }
        }
        if (!accept(TOK_COMMA)) break;
    }
    expect(TOK_SEMI, ";");
    return head;
}

static int is_decl_start(void)
{
    Token *t = cur();
    if (t->kind == TOK_IDENT && peek_at(1) == TOK_COLON) return 0;
    if (t->kind == TOK_IDENT && p_streq(t->text, "__extension__")) return 1;
    if (t->kind == TOK_ATTRIBUTE) {
        /* __attribute__((fallthrough)); is a statement */
        int save = P;
        Attr a;
        attr_clear(&a);
        attributes(&a);
        int st = peek() == TOK_SEMI;
        P = save;
        if (st) return 0;
    }
    return is_type_start(t);
}

static Node *cond_expr(Token *t)
{
    Node *c = rv(expr());
    if (!perr && !cc64_is_scalar(c->type)) err_tok(t, "condition is not a scalar", 0, 0);
    return c;
}

Node *asm_stmt(void)
{
    Token *t = cur();
    P++;
    for (;;) {
        if (accept(TOK_VOLATILE) || accept(TOK_INLINE)) continue;
        if (peek() == TOK_GOTO) { err_tok(cur(), "asm goto is not supported", 0, 0); return 0; }
        break;
    }
    expect(TOK_LPAR, "(");
    Node *n = mk(N_asm, t);
    if (peek() != TOK_STRLIT) { err_tok(cur(), "expected an asm template string", 0, 0); return n; }
    Node *tpl = primary();
    n->sval = tpl->sval;
    n->slen = tpl->slen;
    Node *otail = 0;
    if (peek() == TOK_COLON) n->op = 1;               /* extended asm */
    for (int part = 0; part < 2; part++) {
        if (!accept(TOK_COLON)) break;
        if (peek() == TOK_COLON || peek() == TOK_RPAR) continue;
        for (;;) {
            if (peek() == TOK_LBRACK) { err_tok(cur(), "named asm operands are not supported", 0, 0); return n; }
            if (peek() != TOK_STRLIT) { err_tok(cur(), "expected an asm constraint string", 0, 0); return n; }
            Node *o = mk(N_asmop, cur());
            o->name = p_dupn(cur()->sval, cur()->slen);
            o->slen = cur()->slen;
            P++;
            expect(TOK_LPAR, "(");
            Node *e = expr();
            expect(TOK_RPAR, ")");
            if (perr) return n;
            /* an "m" operand may be an array: the array's own memory, not decayed to a pointer */
            const char *cs = o->name;
            while (*cs == '=' || *cs == '+' || *cs == '&') cs++;
            int mem_array = cs[0] == 'm' && !cs[1] && e->type && e->type->kind == T_array;
            if (part == 0) {
                o->op = 1;
                if (!mem_array) need_lvalue(e, t);
                if (o->name[0] != '=' && o->name[0] != '+') { err_tok(t, "asm output constraint must start with '=' or '+'", 0, 0); return n; }
                o->a = e;
            } else {
                if (!mem_array) e = rv(e);
                long long v;
                if (cc64_is_int(e->type) && e->kind != N_intlit && ceval(e, &v)) e = new_intlit(v, e->type, t);
                o->a = e;
            }
            if (o->a && is_struct(o->a->type) && o->name[0] != 'm' && !(o->name[0] == '=' && o->name[1] == 'm')) {
                err_tok(t, "struct asm operand needs an \"m\" constraint", 0, 0);
                return n;
            }
            if (otail) otail->next = o; else n->params = o;
            otail = o;
            if (!accept(TOK_COMMA)) break;
        }
    }
    if (accept(TOK_COLON)) {
        Node *ct = 0;
        while (peek() == TOK_STRLIT) {
            Node *c = mk(N_asmop, cur());
            c->name = p_dupn(cur()->sval, cur()->slen);
            c->slen = cur()->slen;
            P++;
            if (ct) ct->next = c; else n->asm_clobbers = c;
            ct = c;
            if (!accept(TOK_COMMA)) break;
        }
        if (peek() == TOK_COLON) { err_tok(cur(), "asm goto is not supported", 0, 0); return n; }
    }
    expect(TOK_RPAR, ")");
    expect(TOK_SEMI, ";");
    return n;
}

static Node *stmt(void)
{
    Token *t = cur();
    switch (peek()) {
    case TOK_ATTRIBUTE: {
        Attr a;
        attr_clear(&a);
        attributes(&a);
        expect(TOK_SEMI, ";");
        return mk(N_nullstmt, t);
    }
    case TOK_LBRACE:
        return compound();
    case TOK_SEMI:
        P++;
        return mk(N_nullstmt, t);
    case TOK_IF: {
        P++;
        Node *n = mk(N_if, t);
        expect(TOK_LPAR, "(");
        n->a = cond_expr(t);
        expect(TOK_RPAR, ")");
        n->b = stmt();
        if (accept(TOK_ELSE)) n->c = stmt();
        return n;
    }
    case TOK_WHILE: {
        P++;
        Node *n = mk(N_while, t);
        expect(TOK_LPAR, "(");
        n->a = cond_expr(t);
        expect(TOK_RPAR, ")");
        loop_depth++;
        vla_loop(1, 1);
        n->b = stmt();
        vla_loop(1, 0);
        loop_depth--;
        return n;
    }
    case TOK_DO: {
        P++;
        Node *n = mk(N_do, t);
        loop_depth++;
        vla_loop(1, 1);
        n->b = stmt();
        vla_loop(1, 0);
        loop_depth--;
        expect(TOK_WHILE, "while");
        expect(TOK_LPAR, "(");
        n->a = cond_expr(t);
        expect(TOK_RPAR, ")");
        expect(TOK_SEMI, ";");
        return n;
    }
    case TOK_FOR: {
        P++;
        Node *n = mk(N_for, t);
        expect(TOK_LPAR, "(");
        scope_push();
        if (cc_debug) dw_blk_open(n);                 /* (cc-dwarf) for (int i ...): i's scope */
        if (is_decl_start()) n->decls = local_decl();
        else if (!accept(TOK_SEMI)) {
            Node *e = mk(N_exprstmt, cur());
            e->a = expr();
            n->decls = e;
            expect(TOK_SEMI, ";");
        }
        if (peek() != TOK_SEMI) n->a = cond_expr(t);
        expect(TOK_SEMI, ";");
        if (peek() != TOK_RPAR) n->b = expr();
        expect(TOK_RPAR, ")");
        loop_depth++;
        vla_loop(1, 1);
        n->c = stmt();
        vla_loop(1, 0);
        loop_depth--;
        if (cc_debug) dw_blk_close(0);
        scope_pop();
        return n;
    }
    case TOK_SWITCH: {
        P++;
        Node *n = mk(N_switch, t);
        expect(TOK_LPAR, "(");
        Node *c = promote(expr());
        if (!perr && !cc64_is_int(c->type)) { err_tok(t, "switch quantity is not an integer", 0, 0); return n; }
        n->a = c;
        n->type = c->type;
        expect(TOK_RPAR, ")");
        if (nsw >= MAXSW) { err_tok(t, "switch statements nested too deeply", 0, 0); return n; }
        sw_stack[nsw++] = n;
        vla_loop(0, 1);
        n->b = stmt();
        vla_loop(0, 0);
        nsw--;
        return n;
    }
    case TOK_CASE: {
        P++;
        if (!nsw) { err_tok(t, "case label not within a switch statement", 0, 0); return 0; }
        long long v = const_expr(), hi = v;
        int range = 0;
        if (accept(TOK_ELLIPSIS)) { hi = const_expr(); range = 1; }        /* GNU case range lo ... hi */
        expect(TOK_COLON, ":");
        Node *sw = sw_stack[nsw - 1];
        Node *n = mk(N_case, t);
        n->val64 = (unsigned long long)trunc_to(v, sw->type);
        n->ival = (uint32_t)n->val64;
        if (range) {
            hi = trunc_to(hi, sw->type);
            int sg = cc64_is_signed(sw->type);
            int empty = sg ? hi < (long long)n->val64 : (unsigned long long)hi < n->val64;
            if (empty) { err_tok(t, "empty case range", 0, 0); return n; }
            n->b = new_intlit(hi, sw->type, t);      /* the range's top */
        }
        {
            int sg = cc64_is_signed(sw->type);
            long long lo1 = (long long)n->val64, hi1 = n->b ? (long long)n->b->val64 : lo1;
            for (Node *c = sw->case_next; c; c = c->case_next) {
                long long lo2 = (long long)c->val64, hi2 = c->b ? (long long)c->b->val64 : lo2;
                int overlap = sg ? (lo1 <= hi2 && lo2 <= hi1)
                                 : ((unsigned long long)lo1 <= (unsigned long long)hi2 && (unsigned long long)lo2 <= (unsigned long long)hi1);
                if (overlap) { err_tok(t, "duplicate case value", 0, 0); return n; }
            }
        }
        n->case_next = sw->case_next;
        sw->case_next = n;
        if (peek() == TOK_RBRACE) n->a = mk(N_nullstmt, t);
        else n->a = stmt();
        return n;
    }
    case TOK_DEFAULT: {
        P++;
        if (!nsw) { err_tok(t, "default label not within a switch statement", 0, 0); return 0; }
        expect(TOK_COLON, ":");
        Node *sw = sw_stack[nsw - 1];
        if (sw->default_case) { err_tok(t, "multiple default labels in one switch", 0, 0); return 0; }
        Node *n = mk(N_default, t);
        sw->default_case = n;
        if (peek() == TOK_RBRACE) n->a = mk(N_nullstmt, t);
        else n->a = stmt();
        return n;
    }
    case TOK_BREAK:
        P++;
        if (!loop_depth && !nsw) err_tok(t, "break statement not within a loop or switch", 0, 0);
        expect(TOK_SEMI, ";");
        return vla_jump(mk(N_break, t), 0, t);
    case TOK_CONTINUE:
        P++;
        if (!loop_depth) err_tok(t, "continue statement not within a loop", 0, 0);
        expect(TOK_SEMI, ";");
        return vla_jump(mk(N_continue, t), 1, t);
    case TOK_RETURN: {
        P++;
        Node *n = mk(N_return, t);
        Type *rt = cur_fn->type->fret;
        if (peek() != TOK_SEMI) {
            Node *e = expr();
            if (perr) return n;
            if (rt->kind == T_void) n->a = conv(e, ty_void);
            else if (is_struct(rt)) {
                if (!is_struct(e->type) || e->type->strct != rt->strct) { err_tok(t, "incompatible return value", 0, 0); return n; }
                n->a = e;
            } else {
                e = rv(e);
                if (!cc64_is_scalar(e->type)) { err_tok(t, "incompatible return value", 0, 0); return n; }
                n->a = conv(e, rt);
            }
        }
        expect(TOK_SEMI, ";");
        return n;
    }
    case TOK_GOTO: {
        P++;
        Token *nm = cur();
        if (peek() == TOK_STAR) { err_tok(nm, "computed goto is not supported", 0, 0); return 0; }
        expect(TOK_IDENT, "label name");
        if (perr) return 0;
        Node *n = mk(N_goto, t);
        n->ival = (uint32_t)label_id(nm, 0);
        n->name = nm->text;
        expect(TOK_SEMI, ";");
        return n;
    }
    case TOK_ASM:
        return asm_stmt();
    case TOK_IDENT:
        if (peek_at(1) == TOK_COLON) {
            P += 2;
            Node *n = mk(N_label, t);
            n->ival = (uint32_t)label_id(t, 1);
            n->name = t->text;
            if (peek() == TOK_RBRACE) n->a = mk(N_nullstmt, t);
            else n->a = stmt();
            return n;
        }
        break;
    default:
        break;
    }
    Node *n = mk(N_exprstmt, t);
    n->a = expr();
    expect(TOK_SEMI, ";");
    return n;
}

Node *compound(void)
{
    Token *t = cur();
    expect(TOK_LBRACE, "{");
    Node *blk = mk(N_block, t);
    Node *tail = 0;
    if (cc_debug) dw_blk_open(blk);                 /* (cc-dwarf) */
    int vmark = vla_blk_mark, keep = vla_keep;
    vla_keep = 0;
    vla_blk_mark = nvla_saves;
    scope_push();
    while (peek() != TOK_RBRACE && peek() != TOK_EOF) {
        if (static_assert_decl()) { if (perr) break; continue; }
        Node *s = is_decl_start() ? local_decl() : stmt();
        if (perr) break;
        while (s) {
            Node *nx = s->next;
            s->next = 0;
            if (tail) tail->next = s; else blk->decls = s;
            tail = s;
            s = nx;
        }
        vla_flush(&blk->decls, &tail);
    }
    /* the block's VLA storage is released at its end */
    if (nvla_saves > vla_blk_mark) {
        if (!keep && !perr) stmt_append(&blk->decls, &tail, vla_restore(vla_blk_mark, t));
        nvla_saves = vla_blk_mark;
    }
    vla_blk_mark = vmark;
    scope_pop();
    if (cc_debug) dw_blk_close(cur()->line);
    expect(TOK_RBRACE, "}");
    return blk;
}

/* ------------------------------------------------------------------ */
/* file scope */
static CcSym *declare_global(Token *nm, Type *ty, DeclSpec *ds, Attr *at)
{
    /* the file-scope symbol for nm (the existing one if redeclared) */
    CcSym *s = 0;
    for (int i = 0; i < nents && ents[i].depth == 0; i++)
        if (ents[i].ns == 0 && p_streq(ents[i].name, nm->text)) s = ents[i].sym;
    int is_fn = ty->kind == T_func;
    if (s && s->kind == SK_TYPEDEF) { err_tok(nm, "'", nm->text, "' redeclared as a different kind of symbol"); return s; }
    if (s && s->kind == SK_ENUMC) { err_tok(nm, "'", nm->text, "' redeclared as a different kind of symbol"); return s; }
    if (s && (s->kind == SK_FUNC) != is_fn) { err_tok(nm, "'", nm->text, "' redeclared as a different kind of symbol"); return s; }
    if (!s) {
        s = new_sym(nm->text, is_fn ? SK_FUNC : SK_OBJ, ty, nm);
        s->is_static = ds->is_static;
        add_global(s);
        if (depth == 0) declare(nm->text, 0, s, 0);
        else {
            /* also enter it at file scope (below every block scope), so a
             * later file-scope declaration finds the same symbol */
            declare(nm->text, 0, s, 0);
            int k = nents - 1;
            while (k > 0 && ents[k - 1].depth > 0) { ents[k] = ents[k - 1]; k--; }
            ents[k].name = nm->text; ents[k].ns = 0; ents[k].depth = 0; ents[k].sym = s; ents[k].tag = 0;
        }
    } else {
        if (ds->is_static && depth == 0 && !s->is_static && s->defined) { err_tok(nm, "static declaration of '", nm->text, "' follows a non-static one"); return s; }
        if (ds->is_static) s->is_static = 1;
        /* complete an incomplete array type */
        if (ty->kind == T_array && s->type->kind == T_array && s->type->arr_len == 0) s->type = ty;
        if (is_fn && !s->type->fproto && ty->fproto) s->type = ty;
    }
    if (is_fn) {
        if (ds->is_inline) s->is_inline = 1;
        if (!ds->is_inline || ds->is_extern) s->ext_decl = 1;
    } else {
        if (ds->is_extern) s->is_extern = 1;
        else if (depth == 0) s->tentative = 1;
    }
    if (at->weak) s->is_weak = 1;
    if (at->used) s->is_used = 1;
    if (at->aligned > s->align_attr) s->align_attr = at->aligned;
    if (at->section) s->section = at->section;
    if (at->vis) s->visibility = at->vis - 1;
    if (at->alias) {
        if (s->defined) { err_tok(nm, "'", nm->text, "' defined both normally and as an alias"); return s; }
        s->alias = at->alias;
    }
    if (ds->is_thread) {
        if (is_fn) { err_tok(nm, "function '", nm->text, "' declared thread-local"); return s; }
        s->is_tls = 1;
    }
    return s;
}

static Node *func_def(CcSym *s, Token *nm)
{
    Type *ft = s->type;
    if (s->defined) { err_tok(nm, "redefinition of '", nm->text, "'"); return 0; }
    if (s->alias) { err_tok(nm, "'", nm->text, "' defined both normally and as an alias"); return 0; }
    s->defined = 1;
    Node *fn = mk(N_func, nm);
    fn->sym = s;
    fn->name = s->name;
    fn->type = ft;
    cur_fn = s;
    frame = 0;
    frame_maxal = 16;
    vla_reset();
    nlbls = 0;
    nsw = 0;
    loop_depth = 0;
    fn_statics = 0;
    fn_statics_tail = 0;
    scope_push();
    int gp = 0, stk = 0, sse = 0;
    Node *ptail = 0;
    if (is_struct(ft->fret)) {
        if (!ft->fret->strct->complete) { err_tok(nm, "'", nm->text, "' returns an incomplete type"); scope_pop(); return 0; }
        if (!cc64_arg_regs(ft->fret)) { fn->frame_aux = alloc_local(ty_long, 0); gp = 1; }   /* hidden pointer in rdi */
    }
    for (Node *p = ft->fparams; p; p = p->next) {
        if (!p->name) { err_tok(nm, "parameter name omitted in the definition of '", nm->text, "'"); scope_pop(); return 0; }
        CcSym *ps = new_sym(p->name, SK_LOCAL, p->type, nm);
        Node *pn = mk(N_param, nm);
        /* System V: INTEGER eightbytes in rdi..r9, SSE ones in xmm0..7,
         * while they all fit, else the stack.  N_param: op = the eightbytes in
         * registers, ival = the first general register, val64 = the first xmm
         * register | the SSE eightbytes (bit k: eightbyte k) << 8 */
        int pcls[2], pint, psse;
        if (is_struct(p->type) && !p->type->strct->complete) { err_tok(nm, "parameter '", p->name, "' has an incomplete type"); scope_pop(); return 0; }
        int nr = cc64_classify(p->type, pcls, &pint, &psse);
        if (nr && gp + pint <= 6 && sse + psse <= 8) {
            pn->op = nr;
            pn->ival = (uint32_t)gp;
            pn->val64 = (unsigned long long)sse | (unsigned long long)((pcls[0] == CC64_SSE ? 1 : 0) | (nr > 1 && pcls[1] == CC64_SSE ? 2 : 0)) << 8;
            gp += pint;
            sse += psse;
            if (is_struct(p->type)) ps->frame_off = alloc_local(array_of(ty_long, (uint32_t)nr), cc64_align(p->type));
            else ps->frame_off = alloc_local(p->type, 0);
        } else {
            uint32_t sz = cc64_size(p->type), pa = cc64_align(p->type);
            if (pa > 8) stk = (stk + (int)(pa / 8) - 1) / (int)(pa / 8) * (int)(pa / 8);   /* a 16- / 32-aligned one */
            ps->frame_off = 16 + 8 * stk;
            stk += (int)((sz + 7) / 8);
        }
        declare(p->name, 0, ps, 0);
        pn->sym = ps;
        pn->name = p->name;
        pn->type = p->type;
        if (ptail) ptail->next = pn; else fn->params = pn;
        ptail = pn;
    }
    cur_variadic = ft->fvariadic;
    if (cur_variadic) {
        /* the register save area va_start points at (rdi..r9 in order, then xmm0..7, 16 bytes
         * each) */
        cur_va_gp = gp;
        cur_va_sse = sse;
        cur_va_stack = stk;
        cur_va_save = alloc_local(array_of(ty_long, cc_no_sse ? 6 : 22), 16);
        fn->op = 1;
        fn->val64 = (unsigned long long)(long long)cur_va_save;
    }
    if (cc_debug) dw_fn_open();                     /* (cc-dwarf) */
    fn->a = compound();
    if (cc_debug) dw_fn_close(fn);
    cur_variadic = 0;
    scope_pop();
    if (perr) return 0;
    for (int k = 0; k < nlbls; k++)
        if (!lbls[k].defined) { err_tok(lbls[k].use, "label '", lbls[k].name, "' used but not defined"); return 0; }
    fn->ival = align_up(frame, frame_maxal > 16 ? frame_maxal : 16);
    /* a local aligned to more than 16: the -O0 back end realigns the frame */
    fn->align_attr = frame_maxal > 16 ? frame_maxal : 0;
    fn->slen = (uint32_t)nlbls;
    fn->decls = fn_statics;
    s->func = fn;
    cur_fn = 0;
    return fn;
}

static Node *prog_tail;

static void top_decl(Node *prog)
{
    Token *start = cur();
    if (peek() == TOK_ASM) {
        /* file-scope asm("..."): an N_asm with op = 2 in the program's list */
        P++;
        while (accept(TOK_VOLATILE)) { }
        expect(TOK_LPAR, "(");
        if (perr) return;
        if (peek() != TOK_STRLIT) { err_tok(cur(), "expected an asm string", 0, 0); return; }
        Node *tpl = primary();
        expect(TOK_RPAR, ")");
        expect(TOK_SEMI, ";");
        if (perr) return;
        Node *n = mk(N_asm, start);
        n->op = 2;
        n->sval = tpl->sval;
        n->slen = tpl->slen;
        if (prog_tail) prog_tail->next = n; else prog->decls = n;
        prog_tail = n;
        return;
    }
    if (accept(TOK_SEMI)) return;
    if (static_assert_decl()) return;
    if (!is_type_start(start)) { err_tok(start, "expected a declaration, got '", tok_spell(start), "'"); return; }
    DeclSpec ds;
    Type *base = declspec(&ds);
    if (accept(TOK_SEMI)) return;
    int first = 1;
    for (;;) {
        Token *nm = 0;
        Attr at;
        at = ds.attr;
        Type *ty = declarator(base, &nm);
        const char *alabel = asm_label();
        attributes(&at);
        if (perr) return;
        if (!nm) { err_tok(start, "declaration without a name", 0, 0); return; }
        if (peek() == TOK_ASM) { err_tok(cur(), "asm label after the attributes", 0, 0); return; }
        if (alabel && ds.is_typedef) { err_tok(nm, "asm label on a typedef", 0, 0); return; }
        if (ds.is_typedef) {
            CcSym *s = new_sym(nm->text, SK_TYPEDEF, typedef_aligned(ty, at.aligned), nm);
            declare(nm->text, 0, s, 0);
            dvl_typedef(ty, nm->text);
        } else {
            if (struct_check(ty, nm, nm->text)) return;
            if (ty->kind == T_void) { err_tok(nm, "variable '", nm->text, "' declared void"); return; }
            CcSym *s = declare_global(nm, ty, &ds, &at);
            if (perr) return;
            if (alabel) s->elfname = alabel;
            if (ty->kind == T_func) {
                if (first && peek() == TOK_LBRACE) {
                    s->type = ty;
                    Node *fn = func_def(s, nm);
                    if (fn) {
                        if (prog_tail) prog_tail->next = fn; else prog->decls = fn;
                        prog_tail = fn;
                    }
                    return;
                }
            } else if (accept(TOK_ASSIGN)) {
                if (s->defined) { err_tok(nm, "redefinition of '", nm->text, "'"); return; }
                if (s->alias) { err_tok(nm, "'", nm->text, "' defined both normally and as an alias"); return; }
                Type *it = ty;
                s->init = initializer(&it);
                s->flex_size = init_flex;
                s->type = it;
                s->defined = 1;
                s->is_extern = 0;
            }
        }
        first = 0;
        if (!accept(TOK_COMMA)) break;
    }
    expect(TOK_SEMI, ";");
}

Node *parse(Token *tokens, int count)
{
    T = tokens;
    NT = count;
    P = 0;
    perr = 0;
    ents = 0; nents = 0; entcap = 0; depth = 0;
    glob_tail = 0;
    cc_unit.globals = 0;
    cc_unit.strings = 0;
    cc_unit.nstrings = 0;
    nstatics = 0;
    ncliterals = 0;
    init_static = 0;
    dvl_head = 0; dvl_tail = 0;
    lbls = 0; nlbls = 0; lblcap = 0;
    nsw = 0;
    cur_fn = 0;
    prog_tail = 0;
    ty_void = mktype(T_void, 1, 1, 0);
    ty_char = mktype(T_char, 1, 1, 1);
    ty_schar = mktype(T_schar, 1, 1, 1);
    ty_uchar = mktype(T_uchar, 1, 1, 0);
    ty_short = mktype(T_short, 2, 2, 1);
    ty_ushort = mktype(T_ushort, 2, 2, 0);
    ty_int = mktype(T_int, 4, 4, 1);
    ty_uint = mktype(T_uint, 4, 4, 0);
    ty_long = mktype(T_long, 8, 8, 1);
    ty_ulong = mktype(T_ulong, 8, 8, 0);
    ty_bool = mktype(T_uchar, 1, 1, 0);
    ty_bool->is_bool = 1;
    ty_i128 = mktype(T_long, 16, 16, 1);
    ty_i128->is_i128 = 1;
    ty_u128 = mktype(T_ulong, 16, 16, 0);
    ty_u128->is_i128 = 1;
    ty_float = mktype(T_uint, 4, 4, 0);
    ty_float->is_float = 1;
    ty_double = mktype(T_ulong, 8, 8, 0);
    ty_double->is_float = 1;
    ty_ldouble = cc_ldbl64 ? mktype(T_ulong, 8, 8, 0) : mktype(T_ulong, 16, 16, 0);
    ty_ldouble->is_float = 1;
    ty_ldouble->is_ldbl = 1;
    {
        CcSym *ts = new_sym("__int128_t", SK_TYPEDEF, ty_i128, 0);
        declare(ts->name, 0, ts, 0);
        ts = new_sym("__uint128_t", SK_TYPEDEF, ty_u128, 0);
        declare(ts->name, 0, ts, 0);
    }
    cur_variadic = 0;
    {
        /* __builtin_va_list: the System V struct __va_list_tag[1] */
        static const char *const vf[4] = { "gp_offset", "fp_offset", "overflow_arg_area", "reg_save_area" };
        StructDef *sd = (StructDef *)zalloc(sizeof(StructDef));
        sd->tag = "__va_list_tag";
        Field *ftail = 0;
        for (int k = 0; k < 4; k++) {
            Field *f = (Field *)zalloc(sizeof(Field));
            f->name = vf[k];
            f->type = k < 2 ? ty_uint : ptr_to(ty_void);
            if (ftail) ftail->next = f; else sd->fields = f;
            ftail = f;
            sd->nfields++;
        }
        struct_layout(sd);
        sd->complete = 1;
        ty_va_tag = mktype(T_struct, 0, 1, 0);
        ty_va_tag->strct = sd;
        CcSym *vs = new_sym("__builtin_va_list", SK_TYPEDEF, array_of(ty_va_tag, 1), 0);
        declare(vs->name, 0, vs, 0);
    }
    if (count <= 0) return 0;
    if (cc_cxx) return cx_unit();
    Node *prog = mk(N_prog, &T[0]);
    while (peek() != TOK_EOF) {
        top_decl(prog);
        if (perr) return 0;
    }
    if (perr || cc_nerrors) return 0;
    /* tentative definitions of incomplete arrays become one element (gcc) */
    for (CcSym *s = cc_unit.globals; s; s = s->next_global)
        if (s->kind == SK_OBJ && !s->defined && s->tentative && s->type->kind == T_array && s->type->arr_len == 0)
            s->type = array_of(s->type->elem, 1);
    return prog;
}
