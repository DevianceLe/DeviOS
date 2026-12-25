/* parse64_init.c -- C initializers -> (offset, type, value) items. */
#include "parse64_int.h"

/* ------------------------------------------------------------------ */
/* initializers -> (offset, type, value) items.  Items come in source order;
 * an item that overlaps an earlier one (a designator naming a member again)
 * replaces it, so the list never holds two values for one byte. */
typedef struct { Node *head, *tail; uint32_t end; } Items;

/* an item's bits: [*lo, *hi) from the object's start */
static void item_bits(Node *n, unsigned long long *lo, unsigned long long *hi)
{
    if (n->field && n->field->is_bitfield) {
        *lo = (unsigned long long)n->ival * 8 + (unsigned long long)n->field->bit_off;
        *hi = *lo + (unsigned long long)n->field->bit_width;
        return;
    }
    *lo = (unsigned long long)n->ival * 8;
    *hi = *lo + (unsigned long long)cc64_size(n->type) * 8;
}
static uint32_t item_size(Node *n)
{
    unsigned long long lo, hi;
    item_bits(n, &lo, &hi);
    return (uint32_t)((hi + 7) / 8 - n->ival);
}

static void add_item_bf(Items *it, uint32_t off, Type *t, Node *v, Field *bf)
{
    Node *n = mk(N_assign, 0);
    n->line = v->line; n->file = v->file;
    n->ival = off;
    n->type = t;
    n->b = v;
    n->field = bf;
    uint32_t sz = item_size(n);
    if (off < it->end) {
        /* drop the earlier items this one overrides (bit-exact for bit-fields) */
        Node *prev = 0, *nx;
        unsigned long long nlo, nhi;
        item_bits(n, &nlo, &nhi);
        it->end = 0;
        for (Node *q = it->head; q; q = nx) {
            nx = q->next;
            uint32_t qs = item_size(q);
            unsigned long long qlo, qhi;
            item_bits(q, &qlo, &qhi);
            if (qlo < nhi && nlo < qhi) {
                if (prev) prev->next = nx; else it->head = nx;
                if (it->tail == q) it->tail = prev;
                continue;
            }
            if (q->ival + qs > it->end) it->end = q->ival + qs;
            prev = q;
        }
    }
    n->next = 0;
    if (it->tail) it->tail->next = n; else it->head = n;
    it->tail = n;
    if (off + sz > it->end) it->end = off + sz;
}
static void add_item(Items *it, uint32_t off, Type *t, Node *v)
{
    add_item_bf(it, off, t, v, 0);
}

/* a bit-field's initializer: an item at the field's unit (off = the struct's
 * offset) with field set, so the back end stores just its bits */
static void bitfield_item(Field *f, uint32_t off, Items *it)
{
    Token *t = cur();
    if (peek() == TOK_LBRACE) {
        P++;
        bitfield_item(f, off, it);
        accept(TOK_COMMA);
        expect(TOK_RBRACE, "}");
        return;
    }
    Node *e = assign();
    if (perr) return;
    e = rv(e);
    if (!cc64_is_scalar(e->type)) { err_tok(t, "invalid initializer", 0, 0); return; }
    add_item_bf(it, off + f->offset, f->type, conv(e, f->type), f);
}

static void struct_list(Type *ty, uint32_t off, Items *it, int braced, Field *f, int after);
static void init_elem(Type *ty, uint32_t off, Items *it);
static uint32_t array_list(Type *ty, uint32_t off, Items *it, int braced, uint32_t i, int after);
static uint32_t init_any(Type *ty, uint32_t off, Items *it);

static int is_designator(void)
{
    return peek() == TOK_DOT || peek() == TOK_LBRACK;
}
/* the token after a ',' starts another positional initializer of this list */
static int more_positional(void)
{
    TokenKind k = peek_at(1);
    return k != TOK_RBRACE && k != TOK_EOF && k != TOK_DOT && k != TOK_LBRACK;
}

/* a string literal at token P + k, perhaps in parentheses as gcc allows
 * (CPython: `._data = ("...")`): the number of parentheses around it, else -1 */
static int str_parens(int k)
{
    int n = 0;
    while (P + k + n < NT && T[P + k + n].kind == TOK_LPAR) n++;
    if (P + k + n >= NT || T[P + k + n].kind != TOK_STRLIT) return -1;
    for (int i = 1; i <= n; i++)
        if (P + k + n + i >= NT || T[P + k + n + i].kind != TOK_RPAR) return -1;
    return n;
}

static uint32_t string_item(Type *ty, uint32_t off, Items *it)
{
    Token *t = cur();
    int np = str_parens(0);
    if (np > 0) P += np;
    Node *s = primary();
    if (np > 0) P += np;
    if (perr) return 0;
    uint32_t cnt = s->slen / cc64_size(s->type->elem);
    if (ty->arr_len && cnt > ty->arr_len) { err_tok(t, "initializer string is too long", 0, 0); return 0; }
    if (!ty->arr_len) ty = array_of(ty->elem, cnt + 1);   /* char a[] = "..." */
    add_item(it, off, ty, s);
    return cnt + 1;
}

/* token tk is a string literal that can initialize an array of elem: narrow
 * and u8 ones a char array, L / u / U ones an array of integers of their unit's size */
static int str_inits(Type *elem, int k)
{
    int np = str_parens(k);
    if (np < 0 || perr) return 0;
    Token *tk = &T[P + k + np];
    if (!tk->lflags) return is_charlike(elem);
    return cc64_is_int(elem) && !is_charlike(elem) &&
           cc64_size(elem) == cc64_size(str_elem(tk->lflags));
}

/* the next member a positional initializer goes to after f (unions: none) */
static Field *next_field(Type *ty, Field *f)
{
    if (ty->strct->is_union) return 0;
    return f ? f->next : 0;
}

static void desig_value(Type *sub, uint32_t soff, Items *it);

/* one designator for the aggregate ty at off, then the rest of the
 * designation; *nf / *ni get the position in ty after the designated member */
static void designator(Type *ty, uint32_t off, Items *it, Field **nf, uint32_t *ni)
{
    Token *t = cur();
    if (accept(TOK_DOT)) {
        Token *nm = cur();
        expect(TOK_IDENT, "member name");
        if (perr) return;
        if (ty->kind != T_struct) { err_tok(t, "member designator in a non-struct initializer", 0, 0); return; }
        Field *path[16];
        int d = field_chain(ty, nm->text, path, 16);
        if (!d) { err_tok(nm, "no member named '", nm->text, "' to initialize"); return; }
        uint32_t offs[16];
        uint32_t o = off;
        for (int k = 0; k < d; k++) { o += path[k]->offset; offs[k] = o; }
        if (path[d - 1]->is_bitfield) {
            if (!accept(TOK_ASSIGN)) { err_tok(cur(), "expected '=' after a designator", 0, 0); return; }
            bitfield_item(path[d - 1], offs[d - 1] - path[d - 1]->offset, it);
        } else desig_value(path[d - 1]->type, offs[d - 1], it);
        if (perr) return;
        /* positional initializers continue inside the anonymous members the
         * name went through, innermost first */
        for (int k = d - 1; k >= 1; k--) {
            Type *ct = path[k - 1]->type;
            struct_list(ct, offs[k - 1], it, 0, next_field(ct, path[k]), 1);
            if (perr) return;
        }
        *nf = next_field(ty, path[0]);
        return;
    }
    if (accept(TOK_LBRACK)) {
        long long lo = const_expr(), hi = lo;
        if (accept(TOK_ELLIPSIS)) hi = const_expr();
        expect(TOK_RBRACK, "]");
        if (perr) return;
        if (ty->kind != T_array) { err_tok(t, "array designator in a non-array initializer", 0, 0); return; }
        if (lo < 0 || hi < lo || (ty->arr_len && (unsigned long long)hi >= ty->arr_len)) {
            err_tok(t, "array designator index out of range", 0, 0);
            return;
        }
        uint32_t es = cc64_size(ty->elem);
        int save = P;
        for (long long i = lo; i <= hi; i++) {
            P = save;                            /* a GNU range: the same initializer again */
            desig_value(ty->elem, off + (uint32_t)i * es, it);
            if (perr) return;
        }
        *ni = (uint32_t)hi + 1;
        return;
    }
    err_tok(t, "expected a designator", 0, 0);
}

/* after a designator: more designators for the subobject, or '=' value */
static void desig_value(Type *sub, uint32_t soff, Items *it)
{
    if (is_designator()) {
        if (sub->kind != T_struct && sub->kind != T_array) { err_tok(cur(), "designator into a non-aggregate", 0, 0); return; }
        if (sub->kind == T_struct && !sub->strct->complete) { err_tok(cur(), "initializing an incomplete struct", 0, 0); return; }
        Field *nf = 0;
        uint32_t ni = 0;
        designator(sub, soff, it, &nf, &ni);
        if (perr) return;
        if (sub->kind == T_struct) struct_list(sub, soff, it, 0, nf, 1);
        else array_list(sub, soff, it, 0, ni, 1);
        return;
    }
    if (!accept(TOK_ASSIGN)) { err_tok(cur(), "expected '=' after a designator", 0, 0); return; }
    init_elem(sub, soff, it);
}

/* the elements of an array from index i on: braced (the array's own { }) or
 * not (brace elision, or continuing after a designation: stops at the end of
 * the array or at a designator).  after: an element was just initialized,
 * so a ',' comes first.  Returns one past the highest index initialized. */
static uint32_t array_list(Type *ty, uint32_t off, Items *it, int braced, uint32_t i, int after)
{
    uint32_t es = cc64_size(ty->elem), lim = ty->arr_len, top = after ? i : 0;
    for (;;) {
        if (after) {
            if (braced) { if (!accept(TOK_COMMA)) break; }
            else {
                if (lim && i >= lim) break;
                if (peek() == TOK_COMMA && more_positional()) P++;
                else break;
            }
        }
        after = 1;
        if (peek() == TOK_RBRACE || peek() == TOK_EOF) break;
        if (is_designator()) {
            if (!braced) break;
            Field *nf = 0;
            designator(ty, off, it, &nf, &i);
            if (perr) return top;
            if (i > top) top = i;
            continue;
        }
        if (lim && i >= lim) {
            if (braced) err_tok(cur(), "excess elements in array initializer", 0, 0);
            break;
        }
        init_elem(ty->elem, off + i * es, it);
        i++;
        if (i > top) top = i;
        if (perr) return top;
    }
    return top;
}

static void struct_list(Type *ty, uint32_t off, Items *it, int braced, Field *f, int after)
{
    for (;;) {
        if (after) {
            if (braced) { if (!accept(TOK_COMMA)) return; }
            else {
                if (!f) return;
                if (peek() == TOK_COMMA && more_positional()) P++;
                else return;
            }
        }
        after = 1;
        if (peek() == TOK_RBRACE || peek() == TOK_EOF) return;
        if (is_designator()) {
            if (!braced) return;
            uint32_t ni = 0;
            designator(ty, off, it, &f, &ni);
            if (perr) return;
            continue;
        }
        while (f && !f->name && (f->is_bitfield || !is_struct(f->type))) f = f->next;   /* unnamed bit-fields */
        if (!f) {
            if (braced) err_tok(cur(), "excess elements in struct initializer", 0, 0);
            return;
        }
        if (f->is_bitfield) bitfield_item(f, off, it);
        else init_elem(f->type, off + f->offset, it);
        if (perr) return;
        f = next_field(ty, f);
    }
}

static void init_elem(Type *ty, uint32_t off, Items *it)
{
    if (peek() == TOK_LBRACE) { init_any(ty, off, it); return; }
    if (ty->kind == T_array) {
        if (str_inits(ty->elem, 0)) { string_item(ty, off, it); return; }
        array_list(ty, off, it, 0, 0, 0);
        return;
    }
    if (ty->kind == T_struct) {
        int save = P;
        Node *e = assign();
        if (perr) return;
        if (is_struct(e->type)) {
            if (e->type->strct != ty->strct) { err_tok(cur(), "incompatible struct initializer", 0, 0); return; }
            add_item(it, off, ty, e);
            return;
        }
        P = save;
        struct_list(ty, off, it, 0, ty->strct->fields, 0);
        return;
    }
    Token *t = cur();
    Node *e = assign();
    if (perr) return;
    e = rv(e);
    if (!cc64_is_scalar(e->type)) { err_tok(t, "invalid initializer", 0, 0); return; }
    add_item(it, off, ty, conv(e, ty));
}

/* a whole initializer for an object of type ty; returns the element count
 * for arrays (to complete `T a[] = ...`) */
static uint32_t init_any(Type *ty, uint32_t off, Items *it)
{
    Token *t = cur();
    if (ty->kind == T_array) {
        {
            if (str_inits(ty->elem, 0)) return string_item(ty, off, it);
            if (peek() == TOK_LBRACE && str_inits(ty->elem, 1)) {
                P++;
                uint32_t n = string_item(ty, off, it);
                accept(TOK_COMMA);
                expect(TOK_RBRACE, "}");
                return n;
            }
        }
        if (!accept(TOK_LBRACE)) { err_tok(t, "array initializer must be a list", 0, 0); return 0; }
        uint32_t n = array_list(ty, off, it, 1, 0, 0);
        expect(TOK_RBRACE, "}");
        return n;
    }
    if (ty->kind == T_struct) {
        if (!ty->strct->complete) { err_tok(t, "initializing an incomplete struct", 0, 0); return 0; }
        if (accept(TOK_LBRACE)) {
            struct_list(ty, off, it, 1, ty->strct->fields, 0);
            expect(TOK_RBRACE, "}");
            return 1;
        }
        Node *e = assign();
        if (perr) return 0;
        if (!is_struct(e->type) || e->type->strct != ty->strct) { err_tok(t, "incompatible struct initializer", 0, 0); return 0; }
        add_item(it, off, ty, e);
        return 1;
    }
    if (accept(TOK_LBRACE)) {
        if (peek() == TOK_RBRACE) { P++; add_item(it, off, ty, conv(new_intlit(0, ty_int, t), ty)); return 1; }   /* = {} */
        init_elem(ty, off, it);
        accept(TOK_COMMA);
        expect(TOK_RBRACE, "}");
        return 1;
    }
    init_elem(ty, off, it);
    return 1;
}

/* the initializer of a declared object; completes an incomplete array type */
/* the items of an initializer for an object of type *typ (`T a[] = ...` completes
 * it).  A static struct may initialize its flexible array member (GNU): init_flex
 * is then the object's size with that data (gcc's), else 0 */
Node *initializer(Type **typ)
{
    Items it;
    it.head = 0; it.tail = 0; it.end = 0;
    Type *ty = *typ;
    uint32_t n = init_any(ty, 0, &it);
    if (ty->kind == T_array && ty->arr_len == 0) {
        Type *nt = array_of(ty->elem, n);
        nt->is_const = ty->is_const; nt->is_volatile = ty->is_volatile;
        *typ = nt;
    }
    init_flex = 0;
    if (ty->kind == T_struct && !perr) {
        uint32_t top = 0;
        for (Node *q = it.head; q; q = q->next) {
            uint32_t e = q->ival + item_size(q);
            if (e > top) top = e;
        }
        if (top > cc64_size(ty)) {
            if (cur_fn && !init_static) err_tok(cur(), "non-static initialization of a flexible array member", 0, 0);
            init_flex = top;
        }
    }
    return it.head;
}
