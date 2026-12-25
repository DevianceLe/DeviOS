/* cxx_init.c -- initialization: narrowing, initializer lists, aggregates, arrays, constructors, and
 * temporaries that live as long as a reference to them. */
#include "cxx_conv.h"

/* ------------------------------------------------------------------ */
/* narrowing ([dcl.init.list]) */
static int int_fits(long long v, int from_uns, Type *to)
{
    uint32_t s = cc64_size(to);
    int uns = cx_unsigned(to);
    if (to->is_i128) return !(uns && !from_uns && v < 0);
    if (to->is_bool) return v == 0 || v == 1;
    if (s == 8) return uns == from_uns || v >= 0;
    if (from_uns && v < 0) return 0;                    /* 2^63 or more */
    if (uns) return v >= 0 && v <= (long long)((1ull << (8 * s)) - 1);
    return v >= -(1ll << (8 * s - 1)) && v <= (1ll << (8 * s - 1)) - 1;
}
int cx_narrows(Node *n, Type *to)
{
    Type *t = cx_bare(to);
    if (cx_is_ilist(n) || (!n->type && NK(n) != N_cxover)) return 0;
    if (cx_is_enum(t)) t = cx_enum_under(t);
    Type *f = NK(n) == N_cxover ? 0 : cx_setcv(cx_noref(n->type), 0);
    if (cx_is_class(t) && (!f || !cx_is_class(f)) && !no_narrow) {
        /* what the converting constructor takes */
        CxIcs ic = cx_ics(n, to, 0);
        if (ic.kind != IC_USER || !ic.conv || ic.conv->fn->what != FN_CTOR || !ic.conv->fn->nparams) return 0;
        t = cx_bare(ic.conv->fn->params->type);
        return cx_is_class(t) ? 0 : cx_narrows(n, t);
    }
    if (!cx_is_arith(t)) return 0;
    if (!f) return t->is_bool;              /* &C::m */
    if (cx_is_class(f)) {
        /* what the conversion function gives */
        CxIcs ic = cx_ics(n, to, 0);
        if (ic.kind != IC_USER || !ic.conv || ic.conv->fn->what != FN_CONV) return 0;
        f = cx_bare(ic.conv->type->fret);
        if (!cx_is_arith(f)) return 0;
        n = 0;
    }
    if (cx_is_ptr(f) || cx_is_memptr(f) || cx_is_memfn(f) || f->kind == T_array || f->kind == T_func) return t->is_bool;
    if (cx_same_uq(f, t)) return 0;
    if (cx_is_enum(f)) f = cx_enum_under(f);
    if (cx_is_flt(f) && cx_is_int(t)) return 1;
    Node *v = 0;
    if (n) {
        Node *r = cx_rvalue(n);
        if (perr) return 0;
        v = cx_fold(r);
        if (v->kind != N_intlit) v = 0;
    }
    if (cx_is_flt(f) && cx_is_flt(t)) {
        if (t->size > f->size || (t->size == f->size && (t->is_ldbl || !f->is_ldbl))) return 0;
        if (!v) return 1;
        /* a constant: in range is enough */
        uint64_t r = fp_convert(fpk(t), fpk(f), v->val64);
        return fp_isinf(fpk(t), r) && !fp_isinf(fpk(f), v->val64);
    }
    if (cx_is_int(f) && cx_is_flt(t)) {
        if (!v) return 1;
        int ok;
        uint64_t r = fp_from_int(fpk(t), v->val64, cc64_is_signed(f));
        return fp_to_int(fpk(t), r, 8, cc64_is_signed(f), &ok) != v->val64 || !ok;
    }
    if (cx_is_int(f) && cx_is_int(t)) {
        uint32_t sf = f->is_i128 ? 16 : cc64_size(f), st = t->is_i128 ? 16 : cc64_size(t);
        int uf = cx_unsigned(f), ut = cx_unsigned(t);
        if (f->is_bool) return 0;
        if (!t->is_bool && ((uf == ut && st >= sf) || (uf && !ut && st > sf))) return 0;
        Field *bf = n ? bf_of(n) : 0;
        if (bf && !t->is_bool) { uint32_t w = (uint32_t)bf->bit_width; if (uf ? (ut ? w <= 8 * st : w < 8 * st) : (!ut && w <= 8 * st)) return 0; }
        if (!v) return 1;
        return !int_fits((long long)v->val64, uf, t);
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* initialization */
Node *cx_list_node(Node *items, Token *t)
{
    Node *l = cx_mk(N_cxlist, ty_void, CAT_PR, t);
    l->params = items;
    l->ival = (uint32_t)cx_nargs(items);
    return l;
}
static Node *empty_list(Token *t) { return cx_list_node(0, t); }

Type *cx_initlist_elem(Type *t)
{
    CxClass *c = cx_class_of(t);
    if (!c || !c->sym || c->sym->name != cx_n_init_list || !c->sym->scope || cx_ns_of(c->sym->scope) != cx_std || !c->sym->tmpl) return 0;
    return cx_tmpl_arg_type(c->sym, 0);
}

void ctor_set(CxClass *c, CxSet *s)
{
    s->v = 0; s->n = 0; s->cap = 0; s->adl = 0; s->targs = 0;
    CxBind *b = cx_find_here(c->scope, cx_n_ctor);
    for (CxSym *x = b ? b->sym : 0; x; x = x->next) if (!(x->fl & SF_HIDDEN)) cx_set_add(s, x);        /* hidden: a defaulted move that is deleted */
}
CxSym *cx_ctor_for(CxClass *c, Node *args, int flags, Token *t)
{
    CxSet s;
    ctor_set(c, &s);
    return cx_resolve(&s, 0, args, flags, 0, t, c->sym->name);
}

/* the constructor list-initialization of class c picks; phase 1 the ones that take
 * std::initializer_list, then all of them.  0 = none; *amb = ambiguous */
CxSym *list_ctor(CxClass *c, Node *l, int flags, int *isil, int *amb, CxIcs **ics)
{
    CxSet s, il;
    *isil = 0; *amb = 0;
    ctor_set(c, &s);
    il.v = 0; il.n = 0; il.cap = 0; il.adl = 0; il.targs = 0;
    if (l->ival == 0) {
        /* T{}: the default constructor when there is one */
        CxSym *d = cx_find_ctor(c, CT_DEFAULT);
        if (d) return d;
    }
    for (int i = 0; i < s.n; i++) {
        CxSym *f = cx_strip_using(s.v[i]);
        if (f->kind == CS_TMPL) { if (cx_tmpl_takes_initlist(f)) cx_set_add(&il, s.v[i]); continue; }
        if (f->kind != CS_FUNC || !f->fn->nparams) continue;
        if (f->fn->nreq <= 1 && cx_initlist_elem(cx_bare(f->fn->params->type))) cx_set_add(&il, s.v[i]);
    }
    if (il.n) {
        Node *a = cx_copy(l);
        CxSym *f = cx_resolve(&il, 0, a, flags | CF_COPYLIST, ics, 0, "");
        if (f) { *isil = 1; return f; }
        if (il.adl < 0) { *amb = 1; return 0; }
    }
    s.adl = 0;
    /* { {...} }: the inner list is not made into another X first for X(const X &) ([over.best.ics]/4) */
    if (l->ival == 1 && cx_is_ilist(l->params)) {
        int n = 0;
        for (int i = 0; i < s.n; i++) {
            CxSym *f = cx_strip_using(s.v[i]);
            if (f->kind == CS_FUNC && f->fn->nparams && f->fn->nreq <= 1 && cx_class_of(cx_noref(f->fn->params->type)) == c && !cx_ics(l->params, f->fn->params->type, flags | CF_NOUSER).kind) continue;
            s.v[n++] = s.v[i];
        }
        s.n = n;
    }
    CxSym *f = cx_resolve(&s, 0, l->params, flags | CF_COPYLIST, ics, 0, "");
    if (!f && s.adl < 0) *amb = 1;
    return f;
}

/* a string literal for an array of characters */
static int str_fits(Node *s, Type *el)
{
    Type *e = s->type->elem;
    if (cx_same_uq(e, el)) return 1;
    /* "..." also for signed and unsigned char; u8"..." for char and unsigned char */
    if (cx_same_uq(e, ty_char)) return el->kind == T_schar || (el->kind == T_uchar && !el->cx && !el->is_bool);
    if (e->cx == CX_CHAR8) return el->kind == T_char || (el->kind == T_uchar && !el->cx && !el->is_bool);
    return 0;
}
static Node *str_init(Type *to, Node *s, Token *t)
{
    uint32_t have = s->type->arr_len;
    if (cx_arr_of_unknown(to)) to = cx_setcv(array_of(cx_setcv(to->elem, 0), have), cx_cv(to));
    else if (have > to->arr_len) { cx_err(t, "the string is too long for '%t'", to); return 0; }
    Node *n = cx_mk(N_cxagg, cx_setcv(to, 0), CAT_PR, t), *i = cx_mk(N_cxitem, s->type, CAT_PR, t);
    i->b = s;
    n->params = i;
    n->op = to->arr_len > have;
    return n;
}

/* the members an aggregate is initialized by, in order: the direct bases, then the
 * data members (unnamed bit-fields left out) */
static CxSym *next_field(CxSym *m)
{
    while (m && (m->kind != CS_FIELD || (!m->name && m->field->is_bitfield))) m = m->mnext;
    return m;
}
typedef struct { Node *e; int paren; } Clause;          /* the next initializer clause; paren: from (a, b): one for each element, narrowing allowed */

static Node *agg_from(Type *to, Clause *c, int braced, Token *t);

static Node *item_of(uint32_t off, Type *t, Node *b, Field *f, Token *tok)
{
    Node *i = cx_mk(N_cxitem, t, CAT_PR, tok);
    i->val64 = off;
    i->b = b;
    i->field = f && f->is_bitfield ? f : 0;
    return i;
}
/* one element or member from the next clause; 0 = nothing to do */
static Node *elem_init(Type *ty, Clause *c, Token *t)
{
    Node *e = c->e;
    if (cx_is_ilist(e)) { c->e = e->next; return cx_list_init(ty, e, 1, cx_tok(e)); }
    if (c->paren) { c->e = e->next; e = cx_copy(e); return cx_init(ty, IN_COPY, e, cx_tok(e)); }
    Type *u = cx_setcv(ty, 0);
    if (!cx_is_ref(ty) && u->kind == T_array) {
        if (e->kind == N_strlit && str_fits(e, u->elem)) { c->e = e->next; return str_init(u, e, t); }
        return agg_from(u, c, 0, t);
    }
    CxClass *k = cx_is_ref(ty) ? 0 : cx_class_of(ty);
    if (k && cx_complete(ty) && k->is_agg && !cx_can_convert(e, ty, 0)) return agg_from(u, c, 0, t);
    Node *x = cx_copy(e);
    c->e = e->next;
    return cx_convert(x, ty, CF_NARROW, cx_tok(e));
}
/* the member m of class c without a clause: its default member initializer, else {} */
static Node *member_default(CxSym *m, Token *t, int *self)
{
    *self = 0;
    if (m->tokinit) {
        *self = 1;
        Node *n = cx_nsdmi(m, t);
        return n;
    }
    if (cx_is_ref(m->type)) { cx_err(t, "the reference member '%s' is not initialized", m->name ? m->name : "?"); return 0; }
    return cx_list_init(m->type, empty_list(t), 1, t);
}
static int is_zero_init(Node *n)
{
    if (!n) return 1;
    if (NK(n) == N_cxzero) return 1;
    if (n->kind == N_intlit && !cx_is_memptr(n->type)) return n->val64 == 0;
    if (NK(n) == N_cxagg) { for (Node *i = n->params; i; i = i->next) if (!is_zero_init(i->b) || i->ival > 1) return 0; return 1; }
    return 0;
}
static Node *agg_from(Type *to, Clause *c, int braced, Token *t)
{
    Node *n = cx_mk(N_cxagg, cx_setcv(to, 0), CAT_PR, t), *tail = 0;
    if (perr) return n;
    if (to->kind == T_array) {
        Type *el = to->elem;
        uint32_t es, i = 0, max = to->arr_len;
        int unk = cx_arr_of_unknown(to);
        if (!cx_need_complete(el, t)) return n;
        es = cx_sizeof(el);
        while (c->e && !perr) {
            if (NK(c->e) == N_cxdesig) {
                cx_err_at(c->e, "designators for arrays are not supported");
                return n;
            }
            if (!unk && i >= max) {
                if (braced) cx_err_at(c->e, "too many initializers for '%t'", to);
                break;
            }
            Node *v = elem_init(el, c, t);
            if (perr) return n;
            if (v) {
                Node *it = item_of(i * es, el, v, 0, t);
                if (tail) tail->next = it; else n->params = it;
                tail = it;
            }
            i++;
        }
        if (unk) { if (!braced) { cx_err(t, "an array of unknown size inside a braced list"); return n; } to = array_of(el, i); n->type = cx_setcv(to, 0); max = i; }
        if (i < max && !perr) {
            Node *v = cx_list_init(el, empty_list(t), 1, t);
            if (perr) return n;
            if (is_zero_init(v)) n->op = 1;
            else {
                Node *it = item_of(i * es, el, v, 0, t);
                it->ival = max - i;
                if (tail) tail->next = it; else n->params = it;
            }
        }
        return n;
    }
    CxClass *k = cx_class_of(to);
    if (c->e && NK(c->e) == N_cxdesig) {
        /* { .a = 1, .b = 2 } */
        CxSym *m = next_field(k->members);
        int any = 0;
        for (Node *d = c->e; d && !perr; d = d->next) {
            if (NK(d) != N_cxdesig) { cx_err_at(d, "designated and other initializers in one list"); return n; }
            CxSym *f = m, *in = 0;
            for (; f; f = next_field(f->mnext)) {
                if (f->name == d->name) break;
                if (!f->name && cx_is_class(f->type) && (in = cx_anon_member(cx_class_of(f->type), d->name)) != 0) break;
            }
            if (!f) {
                for (f = next_field(k->members); f && f->name != d->name; f = next_field(f->mnext)) { }
                cx_err_at(d, f ? "the designator '%s' is out of order" : "'%s' is not a member of the class", d->name);
                return n;
            }
            for (; m != f && !k->is_union; m = next_field(m->mnext)) {
                int self;
                Node *v = member_default(m, t, &self);
                if (perr) return n;
                if (v) { Node *it = item_of(m->field->offset, m->type, v, m->field, t); it->op = self; if (tail) tail->next = it; else n->params = it; tail = it; }
            }
            Node *v;
            if (in) {
                /* a member of an anonymous union: a list for that one */
                Node *one = cx_copy(d);
                v = cx_list_init(f->type, cx_list_node(one, t), 1, t);
            } else if (cx_is_ilist(d->a)) v = cx_list_init(f->type, d->a, 1, cx_tok(d));
            else {
                Clause one;
                one.e = cx_copy(d->a); one.paren = 0;
                v = elem_init(f->type, &one, cx_tok(d));
            }
            if (perr) return n;
            if (k->is_union && any) { cx_err_at(d, "more than one member of a union is initialized"); return n; }
            any = 1;
            if (v) { Node *it = item_of(f->field->offset, f->type, v, f->field, t); if (tail) tail->next = it; else n->params = it; tail = it; }
            m = next_field(f->mnext);
        }
        for (; m && !k->is_union && !perr; m = next_field(m->mnext)) {
            int self;
            Node *v = member_default(m, t, &self);
            if (perr) return n;
            if (v) { Node *it = item_of(m->field->offset, m->type, v, m->field, t); it->op = self; if (tail) tail->next = it; else n->params = it; tail = it; }
        }
        c->e = 0;
        return n;
    }
    for (int i = 0; i < k->nbases && !perr; i++) {
        CxBase *b = &k->bases[i];
        Node *v = c->e ? elem_init(b->cls->type, c, t) : cx_list_init(b->cls->type, empty_list(t), 1, t);
        if (perr) return n;
        if (v && !b->cls->is_empty) { Node *it = item_of(b->off, b->cls->type, v, 0, t); if (tail) tail->next = it; else n->params = it; tail = it; }
        else if (v && cx_has_effects(v)) { Node *it = item_of(b->off, b->cls->type, v, 0, t); it->cxf |= CXF_IMPLICIT; if (tail) tail->next = it; else n->params = it; tail = it; }
    }
    int first = 1, uninit = 0;
    for (CxSym *m = next_field(k->members); m && !perr; m = next_field(m->mnext)) {
        int self = 0;
        Node *v;
        if (k->is_union) {
            if (!first) break;
            if (!c->e) {
                /* the member with a default member initializer, else the first */
                CxSym *d = m;
                while (d && !d->tokinit) d = next_field(d->mnext);
                if (d) m = d;
            }
        }
        first = 0;
        int none = !c->e;
        v = c->e ? elem_init(m->type, c, t) : member_default(m, t, &self);
        if (perr) return n;
        if (k->is_union && none && is_zero_init(v)) return cx_mk(N_cxzero, cx_setcv(to, 0), CAT_PR, t);         /* {}: the whole of it, not only the first member's bytes (programs count on it) */
        if (v) { Node *it = item_of(m->field->offset, m->type, v, m->field, t); it->op = self; if (tail) tail->next = it; else n->params = it; tail = it; }
        else uninit = 1;
    }
    (void)uninit;
    if (c->e && braced && !perr) cx_err_at(c->e, "too many initializers for '%t'", to);
    if (!n->params) return cx_mk(N_cxzero, cx_setcv(to, 0), CAT_PR, t);
    return n;
}

/* the constructor f was chosen for e.  Does it only move what a conversion function of e's gives?  Then that is the object,
 * nothing moves (core issue 2327; g++ does so from C++17 on, and programs make objects that cannot be moved this way) */
static Node *elided(CxSym *f, CxIcs *ic, Node *e, Token *t)
{
    if (cx_is_ilist(e) || NK(e) == N_cxover || !copies(f)) return 0;
    CxSym *v = ic->kind == IC_USER && !ic->ambig ? ic->conv : 0;
    if (!v || v->fn->what != FN_CONV || cx_is_ref(v->type->fret) || cx_class_of(v->type->fret) != f->fn->cls) return 0;
    if (cc_cxx < 17 && (f->fl & SF_DELETED)) { cx_err(t, "use of the deleted function '%y'", f); return 0; }
    return cx_call_fn(v, e->cat == CAT_PR ? cx_materialize(e) : e, 0, 0, 0, t);
}
/* value-initialization of a class whose default constructor was found */
static Node *value_init(CxClass *c, CxSym *d, Token *t)
{
    Node *n;
    if (d->fl & SF_DELETED) { cx_err(t, "use of the deleted function '%y'", d); return 0; }
    if (d->fl & SF_USERPROV) return cx_call_fn(d, 0, 0, 0, 0, t);
    cx_check_access(d, c, cx_whole ? cx_whole : c->type, t);
    if (c->triv_ctor || (d->fl & SF_TRIVIAL)) return cx_mk(N_cxzero, c->type, CAT_PR, t);
    n = cx_call_fn(d, 0, 0, 0, 0, t);
    if (perr) return 0;
    n->op = 1;
    return n;
}

Node *cx_list_init(Type *to, Node *l, int copy, Token *t)
{
    if (perr) return 0;
    if (NK(l) != N_cxlist) return cx_init(to, copy ? IN_COPY : IN_DIRECT, l, t);
    Node *e = l->ival == 1 ? l->params : 0;
    if (cx_is_ref(to)) {
        Type *x = to->ptr_to;
        if (e && !cx_is_ilist(e) && NK(e) != N_cxdesig && (NK(e) == N_cxover || (e->type && ref_related(x, e->type)))) return cx_convert(cx_copy(e), to, 0, t);
        if (e && !cx_is_ilist(e) && NK(e) != N_cxdesig) {
            CxIcs u = list_ref_ics(e, to, copy ? 0 : CF_EXPLICIT);
            if (u.kind) return cx_apply(cx_copy(e), to, &u, 0, t);
        }
        if (to->cx == CX_LREF && (cx_cv(x) & 3) != 1) { cx_err(t, "cannot bind a reference of type '%t' to a braced list", to); return 0; }
        Node *v = cx_list_init(cx_setcv(x, 0), l, 1, t);                /* a copy also for const T &r{...} */
        if (perr) return 0;
        if (!v) v = cx_mk(N_cxzero, cx_setcv(x, 0), CAT_PR, t);
        Node *m = cx_mk(N_cxtemp, v->type->kind == T_array ? cx_addcv(v->type, cx_cv(x)) : x, CAT_XV, t);
        m->a = v;
        return cx_addr_of(m);
    }
    Type *u = cx_setcv(to, 0);
    if (u->kind == T_array) {
        if (e && e->kind == N_strlit && !(cx_is_class(u->elem)) && str_fits(e, u->elem)) return str_init(u, e, t);
        if (e && cx_is_ilist(e) && e->ival == 1 && e->params->kind == N_strlit && str_fits(e->params, u->elem)) return str_init(u, e->params, t);
        Clause c;
        c.e = l->params; c.paren = 0;
        if (cx_arr_of_unknown(u) && !l->params) { cx_err(t, "an array of size zero"); return 0; }
        return agg_from(u, &c, 1, t);
    }
    if (cx_is_class(u)) {
        CxClass *c = cx_class_of(u);
        if (!cx_need_complete(u, t)) return 0;
        if (c->is_abstract) { cx_err(t, "'%t' is an abstract class", u); return 0; }
        if (e && !cx_is_ilist(e) && NK(e) != N_cxdesig && NK(e) != N_cxover && cx_class_of(e->type) && (cx_class_of(e->type) == c || (cx_complete(e->type) && cx_derives(cx_class_of(e->type), c)))) {
            /* {x} with an x of the class itself (or one derived): x, unless a list constructor takes it */
            int il = 0, amb = 0;
            if (c->is_agg || !list_ctor(c, l, copy ? 0 : CF_EXPLICIT, &il, &amb, 0) || !il) return cx_init(u, copy ? IN_COPY : IN_DIRECT, cx_copy(e), t);
        }
        if (c->is_agg) {
            Clause k;
            k.e = l->params; k.paren = 0;
            return agg_from(u, &k, 1, t);
        }
        Type *el = cx_initlist_elem(u);
        if (el) {
            Type *at = array_of(cx_addcv(el, 1), l->ival);
            Node *n = cx_mk(N_cxinitlist, u, CAT_PR, t);
            n->ival = l->ival;
            if (l->ival) {
                Clause k;
                k.e = l->params; k.paren = 0;
                n->a = agg_from(at, &k, 1, t);
            }
            return n;
        }
        CxSym *d = l->ival == 0 ? cx_find_ctor(c, CT_DEFAULT) : 0;
        if (d) return value_init(c, d, t);
        int il = 0, amb = 0;
        CxIcs *ics = 0;
        CxSym *f = list_ctor(c, l, copy ? 0 : CF_EXPLICIT, &il, &amb, &ics);
        if (perr) return 0;
        if (!f) {
            if (amb) cx_err(t, "the initialization of '%t' from the braced list is ambiguous", u);
            else {
                CxSet s;
                ctor_set(c, &s);
                cx_resolve(&s, 0, l->params, CF_EXPLICIT, 0, t, c->sym->name);
                if (!perr) cx_err(t, "no matching constructor for '%t'", u);
            }
            return 0;
        }
        if (copy && (f->fl & SF_EXPLICIT)) { cx_err(t, "the explicit constructor '%y' in a copy from a braced list", f); return 0; }
        if (il) {
            Node *n = cx_call_fn(f, 0, cx_copy(l), ics, 0, t);
            if (!perr) n->cxf |= CXF_LISTINIT;
            return n;
        }
        Node *made = e ? elided(f, &ics[1], cx_copy(e), t) : 0;
        if (made || perr) return made;
        CxParam *p = f->fn->params;
        for (Node *a = l->params; a && p; a = a->next, p = p->next)
            if (!cx_is_ilist(a) && NK(a) != N_cxdesig && bad_narrow(a, p->type)) { cx_err_at(a, "a narrowing conversion from '%t' to '%t' in a braced list", a->type, cx_noref(p->type)); return 0; }
        Node *n = cx_call_fn(f, 0, l->params, ics, 0, t);
        if (!perr) n->cxf |= CXF_LISTINIT;
        return n;
    }
    if (l->ival == 0) return cx_init(u, IN_VALUE, 0, t);
    if (l->ival > 1) { cx_err(t, "too many initializers for '%t'", u); return 0; }
    if (NK(e) == N_cxdesig) { cx_err(t, "a designator for '%t'", u); return 0; }
    if (cx_is_ilist(e)) { cx_err(t, "braces around the initializer of '%t'", u); return 0; }
    if (cx_is_enum(u) && !copy && (u->cs->val & 2) && (cx_is_int(e->type) || (cx_is_enum(e->type) && !cx_is_scoped(e->type))) && !cx_same_uq(e->type, u)) {
        /* E{5}: an enumeration with a fixed underlying type */
        if (bad_narrow(e, cx_enum_under(u))) { cx_err(t, "a narrowing conversion from '%t' to '%t' in a braced list", e->type, u); return 0; }
        return cx_conv_scalar(cx_copy(e), u);
    }
    return cx_convert(cx_copy(e), u, CF_NARROW | (copy ? 0 : CF_EXPLICIT), t);
}

/* an array's elements default-initialized: 0 = nothing to do */
static Node *fill(Type *to, Node *el, Token *t)
{
    if (!el) return 0;
    Node *n = cx_mk(N_cxfill, cx_setcv(to, 0), CAT_PR, t);
    n->a = el;
    return n;
}

Node *cx_array_copy(Node *a, Type *to, Token *t)
{
    Type *u = cx_setcv(to, 0), *el = to->elem;
    if (perr) return 0;
    if (a->cat == CAT_PR && cx_same_uq(a->type, u)) return a;
    if (cx_is_trivially_copyable(u)) {
        Node *n = cx_mk(N_cxload, u, CAT_PR, t);
        n->a = a;
        return n;
    }
    /* element by element: b initializes one from the element sym stands for */
    CxSym *s = cx_new_sym(CS_VAR, cx_intern("(element)"), cx_ref(a->type->elem, 0), t);
    s->fl = SF_LOCAL | SF_DEFINED;
    Node *e = cx_mk(N_ident, a->type->elem, a->cat == CAT_LV ? CAT_LV : CAT_XV, t);
    e->cs = s; e->name = s->name;
    Node *n = cx_mk(N_cxacopy, u, CAT_PR, t);
    n->a = a;
    n->cs = s;
    n->b = el->kind == T_array ? cx_array_copy(e, el, t) : cx_init(el, IN_COPY, e, t);
    return n;
}

int cx_init_base;
Node *cx_init(Type *to, int how, Node *args, Token *t)
{
    int isbase = cx_init_base;
    cx_init_base = 0;
    cx_whole = isbase && cx_cls ? cx_cls->type : 0;
    if (perr) return 0;
    if (how == IN_LIST || how == IN_COPYLIST) return cx_list_init(to, args, how == IN_COPYLIST, t);
    if (cx_is_ref(to)) {
        if (how == IN_DEFAULT || how == IN_VALUE || !args) { cx_err(t, "a reference of type '%t' is not initialized", to); return 0; }
        if (args->next) { cx_err(t, "too many initializers for '%t'", to); return 0; }
        return cx_convert(args, to, how == IN_DIRECT ? CF_EXPLICIT : 0, t);
    }
    Type *u = cx_setcv(to, 0);
    if (u->kind == T_array) {
        if (how == IN_DEFAULT || how == IN_VALUE) {
            Node *e = cx_init(cx_setcv(u->elem, cx_cv(to)), how, 0, t);
            if (perr || !e) return 0;
            if (is_zero_init(e)) return cx_mk(N_cxzero, u, CAT_PR, t);
            return fill(u, e, t);
        }
        if (args && !args->next && args->kind == N_strlit && str_fits(args, u->elem)) return str_init(u, args, t);
        if (args && !args->next && args->cat == CAT_PR && cx_same_uq(args->type, u)) return args;
        if (how == IN_DIRECT && args && cc_cxx >= 20) {
            /* T a[n](x, y): like a braced list, narrowing allowed */
            Clause c;
            c.e = args; c.paren = 1;
            return agg_from(u, &c, 1, t);
        }
        cx_err(t, "an array is initialized by a braced list");
        return 0;
    }
    if (cx_is_class(u)) {
        CxClass *c = cx_class_of(u);
        if (!cx_need_complete(u, t)) return 0;
        if (c->is_abstract && !isbase) {
            CxSym *pf = 0;
            for (int i = 0; i < c->nslot && !pf; i++) if (c->slot[i].fn && (c->slot[i].fn->fl & SF_PURE)) pf = c->slot[i].fn;
            if (pf) cx_err(t, "'%t' is an abstract class: '%y' is pure", u, pf); else cx_err(t, "'%t' is an abstract class", u);
            return 0;
        }
        if (how == IN_DEFAULT || how == IN_VALUE || !args) {
            CxSym *d = cx_find_ctor(c, CT_DEFAULT);
            if (!d) {
                CxSet s;
                ctor_set(c, &s);
                CxSym *f = cx_resolve(&s, 0, 0, CF_EXPLICIT, 0, t, c->sym->name);
                if (perr || !f) return 0;
                d = f;
            }
            if (how != IN_DEFAULT) return value_init(c, d, t);
            if ((cx_cv(to) & 1) && !(d->fl & SF_USERPROV) && !cx_const_default(c)) { cx_err(t, "a const object of type '%t' without an initializer", u); return 0; }
            if (d->fl & SF_DELETED) { cx_err(t, "use of the deleted function '%y'", d); return 0; }
            cx_check_access(d, c, cx_whole ? cx_whole : c->type, t);
            if (d->fl & SF_TRIVIAL) return 0;
            return cx_call_fn(d, 0, 0, 0, 0, t);
        }
        CxClass *ac = !args->next && args->type && !cx_is_ilist(args) && NK(args) != N_cxover ? cx_class_of(args->type) : 0;
        if (ac == c && args->cat == CAT_PR) return args;                /* C++17: no copy */
        if (how == IN_COPY) {
            if (cx_is_ilist(args)) return cx_list_init(to, args, 1, t);
            if (ac && (ac == c || (cx_complete(args->type), cx_derives(ac, c)))) return cx_class_copy(args, u, t);
            return cx_convert(args, u, 0, t);
        }
        CxSet s;
        CxIcs *ics = 0;
        ctor_set(c, &s);
        CxSym *f = cx_resolve(&s, 0, args, CF_EXPLICIT, &ics, c->is_agg && cc_cxx >= 20 ? 0 : t, c->sym->name);
        if (perr) return 0;
        if (!f && c->is_agg && cc_cxx >= 20 && s.adl >= 0) {
            /* C++20: an aggregate from (a, b) */
            Clause k;
            k.e = args; k.paren = 1;
            return agg_from(u, &k, 1, t);
        }
        if (!f) { cx_resolve(&s, 0, args, CF_EXPLICIT, &ics, t, c->sym->name); if (!perr) cx_err(t, "no matching constructor for '%t'", u); return 0; }
        Node *made = args->next ? 0 : elided(f, &ics[1], args, t);
        return made || perr ? made : cx_call_fn(f, 0, args, ics, 0, t);
    }
    if (u->kind == T_void || u->kind == T_func) { cx_err(t, "an object of type '%t'", u); return 0; }
    if (how == IN_DEFAULT) {
        if (cx_cv(to) & 1) cx_err(t, "an object of the type '%t' without an initializer", to);
        return 0;
    }
    if (how == IN_VALUE || !args) {
        if (cx_is_memptr(u)) return cx_int(-1, u, t);
        if (cx_is_memfn(u)) return cx_mk(N_cxzero, u, CAT_PR, t);
        if (cx_is_flt(u)) return new_fltlit(0, u, cx_int(0, ty_int, t));
        return cx_int(0, u, t);
    }
    if (args->next) { cx_err(t, "too many initializers for '%t'", u); return 0; }
    return cx_convert(args, u, how == IN_DIRECT ? CF_EXPLICIT : 0, t);
}

/* auto x = {a, b}: std::initializer_list of their type */
Type *cx_auto_list(Type *pat, Node *l, Token *t)
{
    Type *e = 0;
    if (pat->cx == CX_DAUTO || (cx_bare(pat)->cx != CX_AUTO)) { cx_err(t, "cannot deduce '%t' from a braced list", pat); return ty_int; }
    if (!l->ival) { cx_err(t, "cannot deduce 'auto' from an empty list"); return ty_int; }
    for (Node *a = l->params; a; a = a->next) {
        if (NK(a) == N_cxdesig) { cx_err(t, "cannot deduce 'auto' from nested lists"); return ty_int; }
        if (cx_is_ilist(a)) continue;               /* the others say what it is */
        Node *r = cx_is_class(a->type) ? a : cx_rvalue(a);
        if (perr) return ty_int;
        Type *y = cx_setcv(r->type, 0);
        if (e && !cx_same(e, y)) { cx_err(t, "deduced '%t' and '%t' for the elements of the list", e, y); return ty_int; }
        e = y;
    }
    if (!e) { cx_err(t, "cannot deduce 'auto' from nested lists"); return ty_int; }
    return cx_subst_auto(pat, cx_initlist_of(e, t));
}

/* ------------------------------------------------------------------ */
/* [class.temporary]: temporaries bound to a reference live as long as it does.  init =
 * what initializes a variable (a reference: an address; a class: members that are references) */
static void extend_glvalue(Node *n)
{
    for (;;) {
        if (!n) return;
        if (NK(n) == N_cxtemp) { n->cxf |= CXF_EXTEND; cx_extend(n->a); return; }
        if (n->kind == N_member || NK(n) == N_cxbase) { n = n->a; continue; }
        if (n->kind == N_comma) { n = n->b; continue; }
        if (n->kind == N_ternary) { extend_glvalue(n->b); n = n->c; continue; }
        if (n->kind == N_deref && n->a->kind == N_binop && n->a->a->kind == N_cast && n->a->a->a->type && n->a->a->a->type->kind == T_array) { n = n->a->a->a; continue; }       /* T{...}.arr[i] */
        if (n->kind == N_deref) {
            Node *p = n->a;
            while (p && p->kind == N_cast && cx_is_ptr(p->type) && p->a->type && cx_is_ptr(p->a->type)) p = p->a;
            if (p && p->kind == N_addr) { n = p->a; continue; }
        }
        return;
    }
}
void cx_extend(Node *n)
{
    for (;;) {
        if (!n) return;
        if (n->kind == N_addr && n->a && NK(n->a) != N_cxover) { extend_glvalue(n->a); return; }
        if (n->kind == N_cast && n->a && n->type && n->type->kind == T_ptr && n->a->type && n->a->type->kind == T_ptr) { n = n->a; continue; }
        if (NK(n) == N_cxbase && cx_is_ptr(n->type)) { n = n->a; continue; }
        if (NK(n) == N_cxagg) {
            for (Node *i = n->params; i; i = i->next) if (i->type && (cx_is_ref(i->type) || cx_is_class(i->type) || i->type->kind == T_array)) cx_extend(i->b);
            return;
        }
        if (NK(n) == N_cxinitlist) { n->cxf |= CXF_EXTEND; cx_extend(n->a); return; }
        if (n->kind == N_comma) { n = n->b; continue; }
        if (n->kind == N_ternary && cx_is_class(n->type)) { cx_extend(n->b); n = n->c; continue; }
        return;
    }
}
