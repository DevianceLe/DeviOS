/* cxx_eval_obj.c -- constant expressions: the objects they work on, their bytes and lifetimes, 128-bit and
 * floating arithmetic, pointers compared, virtual calls, calls of functions. */
#include "cxx_eval.h"


/* ------------------------------------------------------------------ */
/* objects */
CvObj *mkobj(Type *t, uint32_t size)
{
    CvObj *o;
    if (size <= 16 && freeo) {
        o = freeo;
        freeo = o->nfree;
        for (int i = 16; i < 32; i++) o->small[i] = 0;
        o->rel = 0; o->relend = 0; o->var = 0; o->str = 0; o->dead = 0; o->heap = 0; o->stat = 0; o->ref = 0; o->low = 0; o->nfree = 0;
    } else {
        o = (CvObj *)zalloc(sizeof(CvObj));
        if (size > 16) { o->b = (uint8_t *)zalloc(size); o->set = (uint8_t *)zalloc(size); }
        else { o->b = o->small; o->set = o->small + 16; }
    }
    o->type = t;
    o->size = size;
    o->id = ++ids;
    return o;
}
static void gone(CvObj *o)
{
    o->dead = 1;
    if (!o->ref && o->size <= 16 && o->b == o->small) { o->nfree = freeo; freeo = o; }
}
/* the object a variable or function is known as, whoever asks */
CvObj *sym_obj(CxSym *v)
{
    if (!v->cval) {
        CvObj *o = (CvObj *)zalloc(sizeof(CvObj));
        Type *t = v->type;
        o->type = t;
        o->var = v;
        o->ref = 1;
        o->size = v->kind == CS_FUNC ? 1 : cx_is_ref(t) ? 8 : t->kind == T_array && !t->arr_len ? 0 : cx_complete(t) ? cx_sizeof(t) : 0;
        v->cval = o;
    }
    return v->cval;
}
void need_bytes(CvObj *o)
{
    if (o->b || !o->size) return;
    if (o->size <= 16) { o->b = o->small; o->set = o->small + 16; }
    else { o->b = (uint8_t *)zalloc(o->size); o->set = (uint8_t *)zalloc(o->size); }
}
static CvObj **strobj;
static int nstrobj;
CvObj *str_obj(Node *n)
{
    if ((int)n->ival >= nstrobj) {
        int nc = cc_unit.nstrings + 64;
        CvObj **q = (CvObj **)zalloc((uint32_t)nc * (uint32_t)sizeof(CvObj *));
        for (int i = 0; i < nstrobj; i++) q[i] = strobj[i];
        strobj = q;
        nstrobj = nc;
    }
    CvObj *o = strobj[n->ival];
    if (o) return o;
    o = mkobj(n->type, cx_sizeof(n->type));
    o->str = n;
    o->id = 0;
    o->ref = 1;
    for (uint32_t i = 0; i < o->size; i++) { o->b[i] = i < n->slen ? (uint8_t)n->sval[i] : 0; o->set[i] = 1; }
    strobj[n->ival] = o;
    return o;
}

/* may its value be used in a constant expression?  A const double (without constexpr) may not; it is only read
 * where the initializer of a variable that need not be constant is tried */
int lax;
int usable(CxSym *v)
{
    if (v->fl & SF_CONSTEXPR) return 1;
    if (v->fl & SF_DEFINING) return 0;
    if (cx_is_ref(v->type)) return v->init != 0;
    if ((cx_cv(v->type) & 3) != 1) return 0;
    Type *t = v->type;
    if (cx_is_flt(t)) return lax;
    return cx_is_arith(t) || cx_is_enum(t) || (v->fl & SF_CONSTINIT);
}
int in_bounds(CvObj *o, long long off, uint32_t n)
{
    if (off < 0 || off + (long long)n > (long long)o->size) return bad("it reaches outside of an object");
    return 1;
}
static int can_read(CvObj *o)
{
    if (o->dead) return bad("it uses an object whose lifetime has ended");
    if (o->var && o->id < base) {
        CxSym *v = o->var;
        if (v->kind != CS_VAR) return bad("it reads a function");
        if (!usable(v)) return bad_s("it reads '%y', which is not a constant", v);
        if (v->cstate == CV_BUSY) return bad_s("the value of '%y' depends on itself", v);
        if (!cx_eval_var(v)) { whyf = 0; return bad_s("it reads '%y', whose value is not a constant", v); }
    }
    return 1;
}
static int can_write(CvObj *o)
{
    if (o->dead) return bad("it uses an object whose lifetime has ended");
    if (o->id < base || o->str) return bad("it changes something that is not its own");
    return 1;
}
static CvRel *rel_at(CvObj *o, long long off)
{
    for (CvRel *r = o->rel; r; r = r->next) if (r->off == off) return r;
    return 0;
}
static void rel_wipe(CvObj *o, uint32_t off, uint32_t n)
{
    if (!o->rel || off >= o->relend) return;
    CvRel **p = &o->rel;
    while (*p) { if ((*p)->off + 8 > off && (*p)->off < off + n) *p = (*p)->next; else p = &(*p)->next; }
}
static void rel_put(CvObj *o, uint32_t off, CvObj *to, long long add)
{
    CvRel *r = (CvRel *)heap_alloc(sizeof(CvRel));
    to->ref = 1;
    r->off = off; r->obj = to; r->add = add;
    r->next = o->rel;
    o->rel = r;
    if (off + 8 > o->relend) o->relend = off + 8;
}
static int bytes_in(CvObj *o, long long off, uint32_t n, unsigned long long *v)
{
    unsigned long long r = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (!o->set[off + i]) return bad("it reads a value that was never set");
        r |= (unsigned long long)o->b[off + i] << (8 * i);
    }
    if (o->rel && off < (long long)o->relend)
        for (CvRel *l = o->rel; l; l = l->next) if (l->off + 8 > off && l->off < off + (long long)n) return bad("it reads the bytes of an address");
    *v = r;
    return 1;
}
void bytes_out(CvObj *o, long long off, uint32_t n, unsigned long long v)
{
    rel_wipe(o, (uint32_t)off, n);
    for (uint32_t i = 0; i < n; i++) { o->b[off + i] = (uint8_t)(v >> (8 * i)); o->set[off + i] = 1; }
}

int is_p(Type *t) { return t->kind == T_ptr; }
int load(Ref *r, Type *t, Val *v)
{
    CvObj *o = r->o;
    v->o = 0; v->v = 0; v->hi = 0;
    if (!can_read(o)) return 0;
    if (r->bf) {
        unsigned long long x = 0;
        int w = r->bf->bit_width;
        long long bit = r->off * 8 + r->bf->bit_off;
        if (!in_bounds(o, r->off, (uint32_t)(r->bf->bit_off + w + 7) / 8)) return 0;
        for (int i = 0; i < w; i++) {
            if (!o->set[(bit + i) / 8]) return bad("it reads a value that was never set");
            x |= (unsigned long long)((o->b[(bit + i) / 8] >> ((bit + i) % 8)) & 1) << i;
        }
        Type *ft = r->bf->type;                         /* as it was declared (its value's type is int for a short unsigned one) */
        if (cx_is_enum(ft)) ft = cx_enum_under(ft);
        if (!ft->is_bool && !cx_unsigned(ft) && w < 64 && ((x >> (w - 1)) & 1)) x |= ~0ULL << w;
        v->v = (unsigned long long)trunc_to((long long)x, t);
        return 1;
    }
    uint32_t s = cx_is_ref(t) ? 8 : cx_sizeof(t);
    if (!in_bounds(o, r->off, s)) return 0;
    if (cx_is_nullptr(t)) return 1;
    if (is_p(t) || cx_is_memfn(t)) {
        CvRel *l = o->rel ? rel_at(o, r->off) : 0;
        if (l) { v->o = l->obj; v->v = (unsigned long long)l->add; }
        else if (!bytes_in(o, r->off, 8, &v->v)) return 0;
        if (cx_is_memfn(t)) return bytes_in(o, r->off + 8, 8, &v->v);
        return 1;
    }
    if (s > 16 || t->kind == T_struct || t->kind == T_array) return bad("it reads an object that is not a scalar");
    if (!bytes_in(o, r->off, s > 8 ? 8 : s, &v->v)) return 0;
    if (s > 8) return bytes_in(o, r->off + 8, 8, &v->hi);
    if (!cx_is_flt(t)) v->v = (unsigned long long)trunc_to((long long)v->v, t);
    return 1;
}
int store(Ref *r, Type *t, Val *v)
{
    CvObj *o = r->o;
    if (!can_write(o)) return 0;
    if (r->bf) {
        int w = r->bf->bit_width;
        long long bit = r->off * 8 + r->bf->bit_off;
        if (!in_bounds(o, r->off, (uint32_t)(r->bf->bit_off + w + 7) / 8)) return 0;
        for (int i = 0; i < w; i++) {
            uint8_t *b = &o->b[(bit + i) / 8], m = (uint8_t)(1u << ((bit + i) % 8));
            if (i < 64 && ((v->v >> i) & 1)) *b |= m; else *b &= (uint8_t)~m;
            o->set[(bit + i) / 8] = 1;
        }
        return 1;
    }
    uint32_t s = cx_is_ref(t) ? 8 : cx_sizeof(t);
    if (!in_bounds(o, r->off, s)) return 0;
    if (is_p(t) || cx_is_memfn(t)) {
        bytes_out(o, r->off, 8, v->o || cx_is_memfn(t) ? 0 : v->v);
        if (v->o) rel_put(o, (uint32_t)r->off, v->o, cx_is_memfn(t) ? 0 : (long long)v->v);
        if (cx_is_memfn(t)) bytes_out(o, r->off + 8, 8, v->v);
        return 1;
    }
    if (s > 16 || t->kind == T_struct || t->kind == T_array) return bad("it changes an object that is not a scalar");
    bytes_out(o, r->off, s > 8 ? 8 : s, v->v);
    if (s > 8) bytes_out(o, r->off + 8, 8, v->hi);
    return 1;
}
/* the bytes that are an object's own (what follows may be a derived class's) */
uint32_t own_size(Type *t)
{
    CxClass *c = cx_is_ref(t) ? 0 : cx_class_of(t);
    if (!c) return cx_sizeof(t);
    return c->is_empty ? 0 : c->nvsize < c->sd->size ? c->nvsize : c->sd->size;
}
int copy(CvObj *d, long long doff, CvObj *s, long long soff, uint32_t n)
{
    if (!n) return 1;
    if (!can_read(s) || !can_write(d) || !in_bounds(s, soff, n) || !in_bounds(d, doff, n)) return 0;
    if (d == s && doff == soff) return 1;
    CvRel *l = s->rel, *keep = 0;
    for (; l; l = l->next)
        if (l->off >= soff && l->off + 8 <= soff + (long long)n) {
            CvRel *k = (CvRel *)heap_alloc(sizeof(CvRel));
            *k = *l;
            k->off = (uint32_t)(l->off - soff);
            k->next = keep;
            keep = k;
        }
    rel_wipe(d, (uint32_t)doff, n);
    if (d == s && doff > soff) for (uint32_t i = n; i-- > 0; ) { d->b[doff + i] = s->b[soff + i]; d->set[doff + i] = s->set[soff + i]; }
    else for (uint32_t i = 0; i < n; i++) { d->b[doff + i] = s->b[soff + i]; d->set[doff + i] = s->set[soff + i]; }
    for (l = keep; l; l = l->next) rel_put(d, (uint32_t)(doff + l->off), l->obj, l->add);
    return 1;
}
/* null pointers to data members are -1 */
void minus_ones(CvObj *o, long long off, Type *t, int base)
{
    if (cx_is_ref(t)) return;
    if (cx_is_memptr(t)) { bytes_out(o, off, 8, ~0ULL); return; }
    if (t->kind == T_array) {
        Type *e = t;
        while (e->kind == T_array) e = e->elem;
        if (!cx_is_memptr(e) && !cx_class_of(e)) return;
        uint32_t s = cx_sizeof(t->elem);
        for (uint32_t i = 0; i < t->arr_len; i++) minus_ones(o, off + i * s, t->elem, 0);
        return;
    }
    CxClass *c = cx_class_of(t);
    if (!c) return;
    for (int i = 0; i < c->nbases; i++) if (!c->bases[i].virt) minus_ones(o, off + c->bases[i].off, c->bases[i].cls->type, 1);
    for (int i = 0; i < c->nvb && !base; i++) minus_ones(o, off + c->vb[i].off, c->vb[i].cls->type, 1);
    for (CxSym *m = c->members; m; m = m->mnext) if (m->kind == CS_FIELD && !(c->is_union && m != c->members)) minus_ones(o, off + m->field->offset, m->type, 0);
}
int zero(CvObj *o, long long off, Type *t)
{
    uint32_t n = own_size(t);
    if (!n) return 1;
    if (!can_write(o) || !in_bounds(o, off, n)) return 0;
    rel_wipe(o, (uint32_t)off, n);
    for (uint32_t i = 0; i < n; i++) { o->b[off + i] = 0; o->set[off + i] = 1; }
    minus_ones(o, off, t, 1);
    return 1;
}

/* ------------------------------------------------------------------ */
/* lifetimes */
void push_env(CxSym *v, CvObj *o, Type *dt)
{
    env = (Env *)cc_grow(env, nenv, &capenv, sizeof(Env));
    env[nenv].v = v;
    env[nenv].old = v ? v->ev : 0;
    env[nenv].o = o;
    env[nenv++].dt = dt;
    if (v) v->ev = o;
}
int pop_env(int m, int run)
{
    int ok = 1;
    while (nenv > m) {
        Env e = env[nenv - 1];
        if (run && ok && e.dt) ok = destroy(e.o, 0, e.dt);
        nenv--;
        if (e.v) e.v->ev = e.old;
        if (run) gone(e.o);
    }
    return ok;
}
int has_dtor(Type *t)
{
    if (cx_is_ref(t)) return 0;
    while (t->kind == T_array) t = t->elem;
    CxClass *c = cx_class_of(t);
    return c && cx_dtor(c);
}
int flush(int m)
{
    int ok = 1;
    while (ntmp > m) {
        Tmp t = tmps[--ntmp];
        if (ok && t.t && has_dtor(t.t)) ok = destroy(t.o, 0, t.t);
        gone(t.o);
    }
    return ok;
}
void push_tmp(CvObj *o, Type *t)
{
    tmps = (Tmp *)cc_grow(tmps, ntmp, &captmp, sizeof(Tmp));
    tmps[ntmp].o = o;
    tmps[ntmp++].t = t;
}
int fullx(Node *n, Val *r) { int m = ntmp; return ex(n, r) && flush(m); }
int fullb(Node *n, CvObj *o, long long off) { int m = ntmp; return bld(n, o, off) && flush(m); }
int fulld(Node *n) { int m = ntmp; return dis(n) && flush(m); }

int step(void)
{
    if (perr) return 0;
    if (++steps > limit) return bad("it takes too many steps");
    return 1;
}

/* ------------------------------------------------------------------ */
/* 128-bit integers */
void neg128(unsigned long long *lo, unsigned long long *hi) { *lo = ~*lo + 1; *hi = ~*hi + (*lo == 0); }
static int op128(int op, Val *a, Val *b, int uns, Val *r)
{
    unsigned long long lo, hi;
    r->o = 0;
    switch (op) {
    case OP_ADD: lo = a->v + b->v; hi = a->hi + b->hi + (lo < a->v); break;
    case OP_SUB: lo = a->v - b->v; hi = a->hi - b->hi - (a->v < b->v); break;
    case OP_MUL: cc64_mul(a->v, b->v, &lo, &hi); hi += a->v * b->hi + a->hi * b->v; break;
    case OP_BAND: lo = a->v & b->v; hi = a->hi & b->hi; break;
    case OP_BOR: lo = a->v | b->v; hi = a->hi | b->hi; break;
    case OP_XOR: lo = a->v ^ b->v; hi = a->hi ^ b->hi; break;
    case OP_SHL: case OP_SHR: {
        unsigned long long c = b->v;
        if (c > 127) return bad("it shifts too far");
        lo = a->v; hi = a->hi;
        if (!c) break;
        if (op == OP_SHL) {
            if (c >= 64) { hi = lo << (c - 64); lo = 0; } else { hi = (hi << c) | (lo >> (64 - c)); lo <<= c; }
        } else {
            unsigned long long f = !uns && (hi >> 63) ? ~0ULL : 0;
            if (c >= 64) { lo = c == 64 ? hi : (hi >> (c - 64)) | (f << (128 - c)); hi = f; }
            else { lo = (lo >> c) | (hi << (64 - c)); hi = (hi >> c) | (f << (64 - c)); }
        }
        break;
    }
    default: return bad("this 128-bit operation is not evaluated by the compiler");
    }
    r->v = lo; r->hi = hi;
    return 1;
}
static int cmp128(Val *a, Val *b, int uns)      /* -1, 0, 1 */
{
    if (a->hi != b->hi) return (uns ? a->hi < b->hi : (long long)a->hi < (long long)b->hi) ? -1 : 1;
    return a->v < b->v ? -1 : a->v > b->v;
}

/* ------------------------------------------------------------------ */
/* arithmetic */
static int weak_sym(CvObj *o) { return o->var && (o->var->fl & SF_WEAK); }
int truth(Val *v, Type *t, int *r)
{
    if (cx_is_flt(t)) { *r = !fp_iszero(fpk(t), v->v); return 1; }
    if (v->o) { if (weak_sym(v->o)) return bad("it compares the address of a weak symbol"); *r = 1; return 1; }
    if (cx_is_memptr(t)) { *r = v->v != ~0ULL; return 1; }
    *r = cx_is_memfn(t) ? 0 : v->v != 0 || v->hi != 0;
    return 1;
}
int vconv(Val *v, Type *f, Type *t)
{
    int k;
    if (cx_is_void(t)) return 1;
    if (t->is_bool) { if (!truth(v, f, &k)) return 0; v->o = 0; v->hi = 0; v->v = (unsigned long long)k; return 1; }
    if (cx_is_nullptr(f)) { v->o = 0; v->v = 0; v->hi = 0; return 1; }
    if (is_p(t)) { if (!is_p(f)) v->hi = 0; return 1; }
    if (cx_is_flt(t)) {
        if (cx_is_flt(f)) { v->v = fp_convert(fpk(t), fpk(f), v->v); return 1; }
        if (f->is_i128 || v->o) return bad("this conversion is not evaluated by the compiler");
        v->v = fp_from_int(fpk(t), v->v, !cx_unsigned(f));
        return 1;
    }
    if (cx_is_flt(f)) {
        int ok = 1;
        if (t->is_i128) return bad("this conversion is not evaluated by the compiler");
        v->v = fp_to_int(fpk(f), v->v, (int)cx_sizeof(t), !cx_unsigned(t), &ok);
        if (!ok) return bad("a floating point value does not fit into an integer");
        v->v = (unsigned long long)trunc_to((long long)v->v, t);
        return 1;
    }
    if (v->o) return bad("it converts an address to an integer");
    if (t->is_i128) { if (!f->is_i128) v->hi = !cx_unsigned(f) && (long long)v->v < 0 ? ~0ULL : 0; return 1; }
    v->hi = 0;
    v->v = (unsigned long long)trunc_to((long long)v->v, t);
    return 1;
}
static int past_end(Val *v) { return (long long)v->v == (long long)v->o->size; }
/* pointers: -1, 0, 1 in *r; order: < > are asked for */
/* two string literals of the same text and type are one */
static int same_str(CvObj *a, CvObj *b)
{
    if (!a || !b || !a->str || !b->str || a->size != b->size || !cx_same(a->str->type, b->str->type)) return 0;
    for (uint32_t i = 0; i < a->size; i++) if (a->b[i] != b->b[i]) return 0;
    return 1;
}
static int cmp_ptr(Val *a, Val *b, int order, int *r)
{
    if (a->o == b->o || same_str(a->o, b->o)) { *r = (long long)a->v < (long long)b->v ? -1 : (long long)a->v > (long long)b->v; return 1; }
    if ((a->o && weak_sym(a->o)) || (b->o && weak_sym(b->o))) return bad("it compares the address of a weak symbol");
    if (order) return bad("it orders the addresses of different objects");
    if (a->o && b->o) {
        if ((a->o->str && b->o->str) || (past_end(a) && !b->v) || (past_end(b) && !a->v)) return bad("it compares addresses the program only knows when it runs");
        if (!a->o->size || !b->o->size) return bad("it compares addresses the program only knows when it runs");
    }
    *r = 1;
    return 1;
}
int binop(int op, Val *a, Val *b, Type *t, Val *r)
{
    int uns = cx_unsigned(t), w = (int)cx_sizeof(t) * 8;
    long long x = (long long)a->v, y = (long long)b->v, z;
    r->o = 0; r->hi = 0;
    if (cx_is_flt(t)) {
        int k = fpk(t);
        uint64_t f = op == OP_ADD ? fp_add(k, a->v, b->v) : op == OP_SUB ? fp_sub(k, a->v, b->v) : op == OP_MUL ? fp_mul(k, a->v, b->v) : fp_div(k, a->v, b->v);
        if (op == OP_DIV && fp_iszero(k, b->v)) return bad("it divides by zero");
        r->v = f;
        return 1;
    }
    if (a->o || (b->o && op != OP_SHL && op != OP_SHR)) return bad("it computes with an address");
    if (t->is_i128) return op128(op, a, b, uns, r);
    switch (op) {
    case OP_ADD: z = (long long)(a->v + b->v); if (!uns && w == 64 && ((x ^ z) & (y ^ z)) < 0) return bad("an integer overflows"); break;
    case OP_SUB: z = (long long)(a->v - b->v); if (!uns && w == 64 && ((x ^ y) & (x ^ z)) < 0) return bad("an integer overflows"); break;
    case OP_MUL:
        z = (long long)(a->v * b->v);
        if (!uns && w == 64) {
            unsigned long long lo, hi, p = x < 0 ? 0 - a->v : a->v, q = y < 0 ? 0 - b->v : b->v;
            cc64_mul(p, q, &lo, &hi);
            if (hi || (lo >> 63 && !((x < 0) != (y < 0) && lo == 1ULL << 63))) return bad("an integer overflows");
        }
        break;
    case OP_DIV: case OP_MOD:
        if (!y) return bad("it divides by zero");
        if (uns) { z = (long long)(op == OP_DIV ? a->v / b->v : a->v % b->v); break; }
        if (y == -1) { if (x == (long long)(1ULL << 63) || (w == 32 && x == -2147483648LL)) return bad("an integer overflows"); z = op == OP_DIV ? -x : 0; break; }
        z = op == OP_DIV ? x / y : x % y;
        break;
    case OP_BAND: z = x & y; break;
    case OP_BOR: z = x | y; break;
    case OP_XOR: z = x ^ y; break;
    case OP_SHL: case OP_SHR:
        if (y < 0 || y >= w) return bad("it shifts too far");
        if (op == OP_SHL) z = (long long)(a->v << y);
        else z = uns ? (long long)(a->v >> y) : x >> y;
        break;
    default: return bad("this operation is not evaluated by the compiler");
    }
    r->v = (unsigned long long)trunc_to(z, t);
    if (!uns && w < 64 && op != OP_SHL && (long long)r->v != z) return bad("an integer overflows");
    return 1;
}
/* a op b compared: *r = 0 or 1, or for <=> -1, 0, 1, 2 */
int compare(int op, Val *a, Val *b, Type *t, long long *r)
{
    int c = 0;
    if (cx_is_flt(t)) {
        int k = fp_cmp(fpk(t), a->v, b->v);
        if (k == FP_UN) { *r = op == OP_NE ? 1 : op == OP_CMP3 ? 2 : 0; return 1; }
        c = k == FP_LT ? -1 : k == FP_GT;
    } else if (cx_is_memfn(t)) {
        c = !(a->o == b->o && (!a->o || a->v == b->v));
        if (a->o && b->o && (((a->o->var->fl | b->o->var->fl) & SF_VIRTUAL) || weak_sym(a->o) || weak_sym(b->o))) return bad("it compares member functions");
    } else if (is_p(t) || a->o || b->o) { if (!cmp_ptr(a, b, op != OP_EQ && op != OP_NE, &c)) return 0; }
    else if (t->is_i128) c = cmp128(a, b, cx_unsigned(t));
    else if (cx_unsigned(t)) c = a->v < b->v ? -1 : a->v > b->v;
    else c = (long long)a->v < (long long)b->v ? -1 : (long long)a->v > (long long)b->v;
    switch (op) {
    case OP_LT: *r = c < 0; break;
    case OP_GT: *r = c > 0; break;
    case OP_LE: *r = c <= 0; break;
    case OP_GE: *r = c >= 0; break;
    case OP_EQ: *r = c == 0; break;
    case OP_NE: *r = c != 0; break;
    default: *r = c;
    }
    return 1;
}
int advance(Val *p, long long d, Type *el)
{
    long long s = (long long)cx_sizeof(el), o;
    if (!p->o) {
        if (!d) return 1;
        return bad("it computes with a null pointer");
    }
    o = (long long)p->v + d * s;
    if (d > (1LL << 40) || d < -(1LL << 40)) return bad("it reaches outside of an object");
    if (p->o->size && (o < 0 || o > (long long)p->o->size)) return bad("it reaches outside of an object");
    p->v = (unsigned long long)o;
    return 1;
}

/* ------------------------------------------------------------------ */
/* the dynamic type: the class whose part at off belongs to the object virtual calls see */
int find_dyn(Type *t, long long at, long long off, CxClass *want, CxClass **c, long long *where)
{
    while (t->kind == T_array) {
        long long s = cx_sizeof(t->elem);
        if (!s || off < at) return 0;
        at += (off - at) / s * s;
        t = t->elem;
    }
    CxClass *k = cx_class_of(t);
    if (!k || off < at || off >= at + (long long)(k->sd->size ? k->sd->size : 1)) return 0;
    CxPath p;
    if (cx_base_path(k, want, &p) == 1 && !p.vb && at + p.off == off) { *c = k; *where = at; return 1; }
    for (CxSym *m = k->members; m; m = m->mnext)
        if (m->kind == CS_FIELD && !cx_is_ref(m->type) && find_dyn(m->type, at + m->field->offset, off, want, c, where)) return 1;
    for (int i = 0; i < k->nbases; i++)
        if (!k->bases[i].virt && find_dyn(k->bases[i].cls->type, at + k->bases[i].off, off, want, c, where)) return 1;
    return 0;
}
static int virtual_target(CxSym **pf, Val *self)
{
    CxSym *f = *pf;
    CxClass *c = 0, *want = f->fn->cls;
    long long at = 0;
    CxPath p;
    if (!self->o) return bad("it calls a member function of a null pointer");
    if (self->o->dead) return bad("it uses an object whose lifetime has ended");
    /* an object being made or destroyed is what its constructor's class says */
    for (Fr *k = fr; k; k = k->up)
        if (k->making && k->self.o == self->o && cx_base_path(k->making, want, &p) == 1 && !p.vb && (long long)k->self.v + p.off == (long long)self->v) { c = k->making; at = (long long)k->self.v; break; }
    if (!c) {
        if (!self->o->type || self->o->type->kind == T_func) return bad("a virtual call it cannot follow");
        if (self->o->var && self->o->id < base && !cx_automatic(self->o->var) && !can_read(self->o)) return 0;
        if (!find_dyn(self->o->type, 0, (long long)self->v, want, &c, &at)) return bad("a virtual call it cannot follow");
    }
    CxSym *g = cx_final_overrider(c, f);
    if (!g) return bad("a virtual call it cannot follow");
    if (g->fl & SF_PURE) return bad("it calls a pure virtual function");
    if (cx_base_path(c, g->fn->cls, &p) != 1 || p.vb) return bad("a virtual call it cannot follow");
    self->v = (unsigned long long)(at + p.off);
    *pf = g;
    return 1;
}

/* ------------------------------------------------------------------ */
/* calls */
static int may_run(CxSym *f)
{
    if (!(f->fl & (SF_CONSTEXPR | SF_CONSTEVAL | SF_IMPLICIT | SF_DEFAULTED)) || (f->fl & SF_DELETED)) return bad_s("it calls '%y', which is not constexpr", f);
    if (f->fn->body == BODY_BUSY) return bad_s("it calls '%y' before its end", f);
    if (f->fn->body != BODY_DONE) {
        cx_need_body(f);
        if (perr) return 0;
        if (f->fn->body != BODY_DONE) return bad_s("it calls '%y', which is not defined yet", f);
    }
    if (++depth > 512) return bad("its calls nest too deep");
    return 1;
}
/* the arguments as objects, made in the caller's surroundings */
static int bind_args(CxSym *f, Node *args, CvObj **v, int max, int *n)
{
    CxParam *p = f->fn->params;
    *n = 0;
    for (Node *a = args; a; a = a->next) {
        if (!p) return bad("a call with '...'");
        if (*n >= max) return bad("a call with too many arguments");
        CvObj *o = mkobj(p->type, cx_is_ref(p->type) ? 8 : cx_sizeof(p->type));
        if (!bld(a, o, 0)) return 0;
        v[(*n)++] = o;
        p = p->next;
    }
    return !p || bad("a call with too few arguments");
}
static void enter_args(CxSym *f, CvObj **v)
{
    int i = 0;
    for (CxParam *p = f->fn->params; p; p = p->next, i++) push_env(p->var, v[i], has_dtor(p->type) ? p->type : 0);
}
static void drop_ctmp(Fr *f) { while (nctmp && ctmp[nctmp - 1].fr == f) nctmp--; }
static int run_body(CxSym *f)
{
    int r = X_OK;
    if (!f->fn->tree) return 1;
    for (Node *s = f->fn->tree->decls; s && r == X_OK; s = s->next) r = xs(s);
    if (r == X_FAIL) return 0;
    if (r == X_OK && f->fn->what != FN_CTOR && f->fn->what != FN_DTOR && !cx_is_void(f->type->fret)) return bad_s("'%y' ends without a return", f);
    return 1;
}
/* calls that were computed before: a function that gets only numbers and gives one has the same answer every time (fib(30)
 * would take a million calls without it) */
#define MEMA 6
typedef struct Memo Memo;
struct Memo { Memo *next; CxSym *f; int n, how; unsigned long long a[MEMA], r; };
static Memo *memos[1024];
static int number(Type *t) { return (cx_is_arith(t) || cx_is_enum(t)) && !cx_is_ref(t) && !t->is_i128 && !(cx_cv(t) & 2) && cx_sizeof(t) <= 8; }
static Memo **memo_at(CxSym *f, CvObj **v, int n, Memo *k)
{
    int i = 0;
    if (n > MEMA || !number(f->type->fret) || (f->fn->cls && !(f->fl & SF_STATIC))) return 0;
    unsigned long long h = (unsigned long long)(uintptr_t)f >> 4;
    for (CxParam *p = f->fn->params; p; p = p->next, i++) {
        if (!number(p->type) || i >= n) return 0;
        k->a[i] = 0;
        for (uint32_t j = 0; j < v[i]->size; j++) { if (!v[i]->set[j]) return 0; k->a[i] |= (unsigned long long)v[i]->b[j] << (8 * j); }
        h = h * 0x9E3779B97F4A7C15ULL + k->a[i];
    }
    k->f = f; k->n = n; k->how = manifest * 2 + lax;
    Memo **q = &memos[(h ^ (h >> 29)) & 1023];
    for (Memo *e = *q; e; e = e->next) {
        if (e->f != f || e->n != n || e->how != k->how) continue;
        for (i = 0; i < n && e->a[i] == k->a[i]; i++) { }
        if (i == n) { k->next = e; return q; }
    }
    k->next = 0;
    return q;
}
#define MAXA 64
static int run_fn(CxSym *f, Val *self, Node *args, CvObj *ro, long long roff, Val *rv)
{
    CvObj *v[MAXA];
    Fr me;
    Memo key, **memo;
    int n, m;
    if (!step() || !may_run(f)) return 0;
    if (!bind_args(f, args, v, MAXA, &n)) return 0;
    memo = self || ro || !rv ? 0 : memo_at(f, v, n, &key);
    if (memo && key.next) {
        for (int i = 0; i < n; i++) gone(v[i]);
        rv->o = 0; rv->hi = 0; rv->v = key.next->r;
        depth--;
        return 1;
    }
    m = nenv;
    enter_args(f, v);
    me.fn = f; me.making = 0; me.ro = ro; me.roff = roff; me.up = fr;
    me.rv.o = 0; me.rv.v = 0; me.rv.hi = 0;
    me.self.o = 0; me.self.v = 0; me.self.hi = 0;
    if (self) { me.self = *self; if (!self->o) return bad("it calls a member function of a null pointer"); }
    fr = &me;
    if (!run_body(f)) return 0;
    drop_ctmp(&me);
    fr = me.up;
    if (rv) *rv = me.rv;
    depth--;
    if (!pop_env(m, 1)) return 0;
    if (memo && !me.rv.o && !me.rv.hi) {
        Memo *e = (Memo *)heap_alloc(sizeof(Memo));
        *e = key;
        e->r = me.rv.v;
        e->next = *memo;
        *memo = e;
    }
    return 1;
}
static long long member_at(CxSym *m)
{
    long long o = 0;
    while (m->under) { o += member_at(m->under); m = m->enext; }
    return o + m->field->offset;
}
int run_ctor(CxSym *f, CvObj *o, long long off, Node *args)
{
    CxClass *c = f->fn->cls;
    CvObj *v[MAXA];
    Fr me;
    int n, m;
    if (!step() || !may_run(f)) return 0;
    if (c->nvb) return bad("it makes an object with virtual bases");
    if (!bind_args(f, args, v, MAXA, &n)) return 0;
    m = nenv;
    enter_args(f, v);
    me.fn = f; me.making = c; me.ro = 0; me.roff = 0; me.up = fr;
    me.self.o = o; me.self.v = (unsigned long long)off; me.self.hi = 0;
    o->ref = 1;
    fr = &me;
    for (CxMemInit *i = f->fn->inits; i; i = i->next) {
        if (!i->init) continue;
        if (f->fn->deleg) { if (!fullb(i->init, o, off)) return 0; continue; }
        if (i->base) {
            for (int k = 0; k < c->nbases; k++) if (c->bases[k].cls == i->base) { if (!fullb(i->init, o, off + c->bases[k].off)) return 0; break; }
            continue;
        }
        CxSym *own = i->member;
        while (own->under) own = own->enext;
        long long at = off + member_at(i->member);
        if (own->field->is_bitfield) {
            Val x;
            Ref r;
            r.o = o; r.off = at; r.bf = own->field;
            if (!fullx(i->init, &x) || !store(&r, i->init->type, &x)) return 0;
        } else if (!fullb(i->init, o, at)) return 0;
    }
    if (!run_body(f)) return 0;
    drop_ctmp(&me);
    fr = me.up;
    depth--;
    return pop_env(m, 1);
}
int destroy(CvObj *o, long long off, Type *t)
{
    if (t->kind == T_array) {
        if (!has_dtor(t)) return 1;
        for (uint32_t i = t->arr_len; i-- > 0; ) if (!destroy(o, off + (long long)i * cx_sizeof(t->elem), t->elem)) return 0;
        return 1;
    }
    CxClass *c = cx_class_of(t);
    CxSym *d = c ? cx_dtor(c) : 0;
    if (!d) return 1;
    if (c->nvb) return bad("it destroys an object with virtual bases");
    if (!step() || !may_run(d)) return 0;
    Fr me;
    me.fn = d; me.making = c; me.ro = 0; me.roff = 0; me.up = fr;
    me.self.o = o; me.self.v = (unsigned long long)off; me.self.hi = 0;
    o->ref = 1;
    fr = &me;
    if (!run_body(d)) return 0;
    if (!c->is_union) {
        CxSym *ms[256];
        int n = 0;
        for (CxSym *m = c->members; m; m = m->mnext) if (m->kind == CS_FIELD && has_dtor(m->type) && !cx_in_anon_union(m->type)) { if (n >= 256) return bad("a class with too many members"); ms[n++] = m; }
        while (n > 0) { n--; if (!destroy(o, off + ms[n]->field->offset, ms[n]->type)) return 0; }
    }
    for (int i = c->nbases - 1; i >= 0; i--) if (!destroy(o, off + c->bases[i].off, c->bases[i].cls->type)) return 0;
    drop_ctmp(&me);
    fr = me.up;
    depth--;
    return 1;
}

int is_op_new(CxSym *f) { return f && !f->fn->cls && f->scope == cx_global && (f->fn->op == TOK_NEW || f->fn->op == TOK_TYPEID); }
int is_op_del(CxSym *f) { return f && !f->fn->cls && f->scope == cx_global && (f->fn->op == TOK_DELETE || f->fn->op == TOK_THROW); }
int is_place(CxSym *f) { return f->fn->nparams == 2 && cx_is_ptr(f->fn->params->next->type); }
int allocate(unsigned long long n, Type *t, Val *r)
{
    if (n > 0x4000000) return bad("it takes too much memory");
    CvObj *o = mkobj(t, (uint32_t)n);
    o->heap = 1;
    o->ref = 1;
    nheap++;
    r->o = o; r->v = 0; r->hi = 0;
    return 1;
}
int release(Val *p)
{
    if (!p->o) return 1;
    if (!p->o->heap || p->o->dead || p->v || p->o->id < base) return bad("it frees memory that did not come from new");
    p->o->dead = 1;
    nheap--;
    return 1;
}
/* functions of the C library the compiler knows */
static int byte_at(Val *p, unsigned long long i, unsigned long long *b)
{
    if (!p->o) return bad("it reads through a null pointer");
    return can_read(p->o) && in_bounds(p->o, (long long)(p->v + i), 1) && bytes_in(p->o, (long long)(p->v + i), 1, b);
}
static int lib(Node *n, Val *r)
{
    const char *s = n->a->name;
    Val a[3];
    int k = 0;
    unsigned long long x, y;
    for (Node *p = n->params; p; p = p->next) { if (k >= 3) return bad("it calls a function of the C library"); if (!ex(p, &a[k++])) return 0; }
    r->o = 0; r->v = 0; r->hi = 0;
    if (p_streq(s, "strlen")) {
        for (;; r->v++) { if (!step() || !byte_at(&a[0], r->v, &x)) return 0; if (!x) return 1; }
    }
    if (p_streq(s, "strcmp") || p_streq(s, "strncmp") || p_streq(s, "memcmp")) {
        int str = s[0] == 's', lim = k == 3;
        for (unsigned long long i = 0; !lim || i < a[2].v; i++) {
            if (!step() || !byte_at(&a[0], i, &x) || !byte_at(&a[1], i, &y)) return 0;
            if (x != y) { r->v = (unsigned long long)(x < y ? -1LL : 1LL); return 1; }
            if (str && !x) return 1;
        }
        return 1;
    }
    if (p_streq(s, "memchr") || p_streq(s, "strchr")) {
        for (unsigned long long i = 0; k == 2 || i < a[2].v; i++) {
            if (!step() || !byte_at(&a[0], i, &x)) return 0;
            if (x == (a[1].v & 0xFF)) { *r = a[0]; r->v += i; return 1; }
            if (k == 2 && !x) return 1;
        }
        return 1;
    }
    if (p_streq(s, "memcpy") || p_streq(s, "memmove")) {
        if (!a[2].v) { *r = a[0]; return 1; }
        if (!a[0].o || !a[1].o || a[2].v > 0x7FFFFFFF) return bad("it reads through a null pointer");
        if (!copy(a[0].o, (long long)a[0].v, a[1].o, (long long)a[1].v, (uint32_t)a[2].v)) return 0;
        *r = a[0];
        return 1;
    }
    if (p_streq(s, "memset")) {
        if (a[2].v && (!a[0].o || !can_write(a[0].o) || a[2].v > 0x7FFFFFFF || !in_bounds(a[0].o, (long long)a[0].v, (uint32_t)a[2].v))) return bad("it writes through a null pointer");
        for (unsigned long long i = 0; i < a[2].v; i++) bytes_out(a[0].o, (long long)(a[0].v + i), 1, a[1].v & 0xFF);
        *r = a[0];
        return 1;
    }
    if (p_streq(s, "abs") || p_streq(s, "labs") || p_streq(s, "llabs")) {
        long long v = (long long)a[0].v;
        if (v == trunc_to(1LL << (s[0] == 'a' ? 31 : 63), n->type)) return bad("an integer overflows");
        r->v = (unsigned long long)(v < 0 ? -v : v);
        return 1;
    }
    return bad("it calls a function of the C library");
}
/* a call; a class result is made in ro at roff */
int call(Node *n, CvObj *ro, long long roff, Val *rv)
{
    CxSym *f = n->cs;
    Node *args = n->params;
    Val self, *sp = 0;
    if (!step()) return 0;
    if (!f) {
        if (n->a->kind == N_ident && n->a->cxf2 == 2 && !n->a->cs) return ro ? bad("it calls a function of the C library") : lib(n, rv);
        if (NK(n->a) == N_cxpmcall) {
            Val m;
            if (!ex(n->a->a, &self) || !ex(n->a->b, &m)) return 0;
            if (!m.o) return bad("it calls through a null member pointer");
            f = m.o->var;
            self.v += m.v;
            sp = &self;
            if ((f->fl & SF_VIRTUAL) && !virtual_target(&f, &self)) return 0;
        } else {
            Val p;
            Ref r;
            if (n->a->type->kind == T_func) { if (!lv(n->a, &r)) return 0; p.o = r.o; p.v = 0; }
            else if (!ex(n->a, &p)) return 0;
            if (!p.o || !p.o->var || p.o->var->kind != CS_FUNC) return bad("it calls through a pointer to no function");
            f = p.o->var;
        }
        if (!cx_same_fn(f->type, NK(n->a) == N_cxpmcall || n->a->type->kind == T_func ? n->a->type : n->a->type->ptr_to)) return bad("it calls a function as another type");
    } else {
        if (is_op_new(f) && f->fn->nparams <= 2 && !is_place(f)) {
            Val s;
            if (!ex(args, &s)) return 0;
            return allocate(s.v, 0, rv);
        }
        if (is_op_del(f)) { Val p; return ex(args, &p) && release(&p); }
        if (f->fn->cls && !(f->fl & SF_STATIC)) {
            if (!ex(args, &self)) return 0;
            args = args->next;
            sp = &self;
            if (n->cxf & CXF_VIRT) {
                CxSym *g = f;
                if (!virtual_target(&g, &self)) return 0;
                if (g != f && rv && !ro && cx_is_ref(f->type->fret) + (f->type->fret->kind == T_ptr) > 0 && !cx_same(f->type->fret, g->type->fret)) {
                    /* a covariant result */
                    CxClass *d = cx_class_of(g->type->fret->ptr_to), *b = cx_class_of(f->type->fret->ptr_to);
                    CxPath p;
                    if (!run_fn(g, &self, args, 0, 0, rv)) return 0;
                    if (!rv->o || d == b) return 1;
                    if (cx_base_path(d, b, &p) != 1 || p.vb) return bad("a virtual call it cannot follow");
                    rv->v += p.off;
                    return 1;
                }
                f = g;
            }
        }
    }
    return run_fn(f, sp, args, ro, roff, rv);
}
