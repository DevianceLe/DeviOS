/* A mangled name is written front to back into one buffer; what can come again is
 * remembered in the order it was completed (the substitutions S_, S0_, ...).
 *
 * Templates: a symbol made from a template has CxSym.tmpl; its
 * arguments are written by cx_mg_targs() and the signature of a function template
 * comes from cx_tmpl_signature(), both in cxx_tmpl_arg.c.
 *
 * Freestanding, and written in the C the compiler itself accepts. */
#include "cxx.h"

void cx_mg_c(CxMangle *m, char c)
{
    if (m->n + 1 >= m->cap) {
        uint32_t nc = m->cap ? m->cap * 2 : 128;
        char *d = (char *)heap_alloc(nc);
        for (uint32_t i = 0; i < m->n; i++) d[i] = m->d[i];
        m->d = d; m->cap = nc;
    }
    m->d[m->n++] = c;
    m->d[m->n] = 0;
}
void cx_mg_s(CxMangle *m, const char *s) { while (*s) cx_mg_c(m, *s++); }
void cx_mg_num(CxMangle *m, long long v)                /* n for a minus */
{
    char t[24];
    int n = 0;
    unsigned long long u = v < 0 ? 0 - (unsigned long long)v : (unsigned long long)v;
    if (v < 0) cx_mg_c(m, 'n');
    do { unsigned long long q = u / 10; t[n++] = (char)('0' + (int)(u - q * 10)); u = q; } while (u);
    while (n) cx_mg_c(m, t[--n]);
}
static void start(CxMangle *m) { m->d = 0; m->n = 0; m->cap = 0; m->ns = 0; m->caps = 0; m->s = 0; }
static void source_name(CxMangle *m, const char *s) { cx_mg_num(m, p_slen(s)); cx_mg_s(m, s); }

/* ------------------------------------------------------------------ */
/* substitutions: symbols (namespaces, classes, enums, templates) and other types */
/* how many pointers: a quick look before two long types are compared */
static int deep(Type *t)
{
    int n = 0;
    for (; t && t->kind == T_ptr && t->cx != CX_NULLPTR; t = t->ptr_to) n++;
    return n;
}
static int try_sub(CxMangle *m, CxSym *s, Type *t)
{
    int n_ptr = s ? 0 : deep(t);
    for (int i = 0; i < m->ns; i++) {
        if (s ? m->s[i].s != s : !(m->s[i].t && m->s[i].deep == n_ptr && cx_same(m->s[i].t, t))) continue;
        cx_mg_c(m, 'S');
        if (i) {
            char b[8];
            int n = 0, v = i - 1;
            do { int d = v % 36; b[n++] = (char)(d < 10 ? '0' + d : 'A' + d - 10); v /= 36; } while (v);
            while (n) cx_mg_c(m, b[--n]);
        }
        cx_mg_c(m, '_');
        return 1;
    }
    return 0;
}
int cx_mg_sub(CxMangle *m, CxSym *s, Type *t) { return try_sub(m, s, t); }
void cx_mg_add(CxMangle *m, CxSym *s, Type *t)
{
    if (m->ns >= m->caps) {
        int nc = m->caps ? m->caps * 2 : 16;
        CxMgSub *n = (CxMgSub *)heap_alloc((uint32_t)nc * (uint32_t)sizeof(CxMgSub));
        for (int i = 0; i < m->ns; i++) n[i] = m->s[i];
        m->s = n; m->caps = nc;
    }
    m->s[m->ns].s = s;
    m->s[m->ns].deep = s ? 0 : deep(t);
    m->s[m->ns++].t = s ? 0 : t;
}

/* ------------------------------------------------------------------ */
static const char *op_code(CxSym *f)
{
    int n = f->fn->nparams + (f->fn->cls && !(f->fl & SF_STATIC) ? 1 : 0), un = n == 1;
    switch (f->fn->op) {
    case TOK_NEW: return "nw";
    case TOK_TYPEID: return "na";
    case TOK_DELETE: return "dl";
    case TOK_THROW: return "da";
    case TOK_PLUS: return un ? "ps" : "pl";
    case TOK_MINUS: return un ? "ng" : "mi";
    case TOK_AMP: return un ? "ad" : "an";
    case TOK_STAR: return un ? "de" : "ml";
    case TOK_TILDE: return "co";
    case TOK_SLASH: return "dv";
    case TOK_PCT: return "rm";
    case TOK_OR: return "or";
    case TOK_XOR: return "eo";
    case TOK_ASSIGN: return "aS";
    case TOK_PLUSASSIGN: return "pL";
    case TOK_MINUSASSIGN: return "mI";
    case TOK_STARASSIGN: return "mL";
    case TOK_SLASHASSIGN: return "dV";
    case TOK_PCTASSIGN: return "rM";
    case TOK_AMPASSIGN: return "aN";
    case TOK_ORASSIGN: return "oR";
    case TOK_XORASSIGN: return "eO";
    case TOK_SHL: return "ls";
    case TOK_SHR: return "rs";
    case TOK_SHLASSIGN: return "lS";
    case TOK_SHRASSIGN: return "rS";
    case TOK_EQ: return "eq";
    case TOK_NE: return "ne";
    case TOK_LT: return "lt";
    case TOK_GT: return "gt";
    case TOK_LE: return "le";
    case TOK_GE: return "ge";
    case TOK_SPACESHIP: return "ss";
    case TOK_BANG: return "nt";
    case TOK_LAND: return "aa";
    case TOK_LOR: return "oo";
    case TOK_INC: return "pp";
    case TOK_DEC: return "mm";
    case TOK_COMMA: return "cm";
    case TOK_ARROWSTAR: return "pm";
    case TOK_ARROW: return "pt";
    case TOK_LPAR: return "cl";
    case TOK_LBRACK: return "ix";
    default: return "?";
    }
}
/* a name with internal linkage at namespace scope gets an L */
static int internal(CxSym *s)
{
    return (s->kind == CS_VAR || s->kind == CS_FUNC) && s->scope && s->scope->kind == SC_NS && ((s->fl & SF_STATIC) || cx_internal(s->scope)) && !s->infn;
}
static void params(CxMangle *m, Type *f);
static void unqualified(CxMangle *m, CxSym *s, int variant)
{
    static const char *const cd[] = { "C4", "C1", "C2", "C5", "D0", "D1", "D2", "D5" };
    if (s->kind == CS_FUNC && s->fn->what == FN_CTOR) {
        if (s->fn->inherited) {
            cx_mg_s(m, variant == MV_C2 ? "CI2" : variant == MV_C5 ? "CI5" : "CI1");
            cx_mg_type(m, s->fn->inherited->fn->cls->type);
            CxSym *o = s->fn->inherited;
            while (o->fn->inherited) o = o->fn->inherited;
            if (o->tmpl) cx_mg_targs(m, o);
            return;
        }
        cx_mg_s(m, variant ? cd[variant] : "C4");
        return;
    }
    if (s->kind == CS_FUNC && s->fn->what == FN_DTOR) { cx_mg_s(m, variant ? cd[variant] : "D4"); return; }
    if (s->kind == CS_FUNC && s->fn->what == FN_CONV) { cx_mg_s(m, "cv"); cx_mg_type(m, s->type->fret); return; }
    if (s->kind == CS_FUNC && s->fn->op) { cx_mg_s(m, op_code(s)); return; }
    if (s->kind == CS_FUNC && s->name && p_prefix(s->name, "operator\"\"")) { cx_mg_s(m, "li"); source_name(m, s->name + 10); return; }
    if (internal(s)) cx_mg_c(m, 'L');
    if (s->kind == CS_CLASS && s->cls->lam) {
        cx_mg_s(m, "Ul");
        CxBind *b = cx_find_here(s->cls->scope, cx_opname(TOK_LPAR));
        Type *ft = !b || !b->sym ? 0 : b->sym->kind == CS_FUNC ? b->sym->type : cx_tmpl_signature(b->sym);
        if (ft) params(m, ft); else cx_mg_c(m, 'v');
        cx_mg_c(m, 'E');
        if (s->disc) cx_mg_num(m, s->disc - 1);
        cx_mg_c(m, '_');
        return;
    }
    if ((s->kind == CS_CLASS && s->cls->unnamed && !s->cls->tdname) || (s->kind == CS_ENUM && !s->name)) {
        cx_mg_s(m, "Ut");
        if (s->disc) cx_mg_num(m, s->disc - 1);
        cx_mg_c(m, '_');
        return;
    }
    if (s->name == cx_n_anon) { cx_mg_s(m, "12_GLOBAL__N_1"); return; }
    source_name(m, s->name ? s->name : "?");
}
static int is_std(CxScope *s) { return s == cx_std; }

static void name(CxMangle *m, CxSym *s, int variant);
static void encoding(CxMangle *m, CxSym *f, int variant);
/* the function a local entity is in: 0 = it is not local */
static CxSym *local_in(CxSym *s)
{
    for (CxScope *sc = s->scope; sc; sc = sc->up) {
        if (sc->kind == SC_NS) return 0;
        if (sc->kind == SC_CLASS && sc->sym) {
            if (!sc->sym->cls->is_local) return 0;
            continue;
        }
        if (sc->kind == SC_BLOCK || sc->kind == SC_FUNC) return s->infn ? s->infn : 0;
    }
    return 0;
}
static void discriminator(CxMangle *m, int d)
{
    if (!d) return;
    if (d <= 10) { cx_mg_c(m, '_'); cx_mg_num(m, d - 1); }
    else { cx_mg_s(m, "__"); cx_mg_num(m, d - 1); cx_mg_c(m, '_'); }
}
/* a class or namespace as the prefix of a nested name */
static void prefix(CxMangle *m, CxScope *sc)
{
    while (sc && sc->kind != SC_NS && sc->kind != SC_CLASS) sc = sc->up;
    if (!sc || !sc->sym) return;
    CxSym *s = sc->sym;
    if (is_std(sc)) { cx_mg_s(m, "St"); return; }
    if (s->tmpl && cx_mg_std_full(m, s)) return;
    if (try_sub(m, s, 0)) return;
    if (s->tmpl) {
        /* the template, then its arguments */
        if (!cx_mg_std_abbrev(m, s) && !try_sub(m, s->tmpl, 0)) { prefix(m, s->scope); unqualified(m, s, 0); cx_mg_add(m, s->tmpl, 0); }
        cx_mg_targs(m, s);
    } else {
        CxSym *f = s->infn && s->scope->kind != SC_CLASS && s->scope->kind != SC_NS ? s->infn : 0;
        if (f) { /* a local class: what stands before it is the function, written by name() */ }
        else prefix(m, s->scope);
        unqualified(m, s, 0);
        if (f && !(s->cls && s->cls->unnamed)) discriminator(m, s->disc);
    }
    cx_mg_add(m, s, 0);
}
static void name(CxMangle *m, CxSym *s, int variant)
{
    CxScope *sc = s->scope;
    CxSym *f = s->infn && (s->kind == CS_CLASS || s->kind == CS_ENUM || s->kind == CS_VAR) ? s->infn : local_in(s);
    if (!f && s->kind == CS_FUNC && s->fn->cls && s->fn->cls->is_local) f = s->fn->cls->sym->infn;
    while (sc && (sc->kind == SC_TMPL || sc->kind == SC_ENUM)) sc = sc->up;
    int fcv = s->kind == CS_FUNC ? s->type->fq : 0;
    if (f) {
        /* Z <the function> E <the name in it> */
        cx_mg_c(m, 'Z');
        if (f->fn->what == FN_PLAIN && !f->fn->op && !f->fn->cls && ((f->fl & SF_EXTC) || (p_streq(f->name, "main") && f->scope == cx_global))) source_name(m, f->name);
        else encoding(m, f, 0);
        cx_mg_c(m, 'E');
        if (sc && sc->kind == SC_CLASS) {
            cx_mg_c(m, 'N');
            if (fcv & FQ_VOLATILE) cx_mg_c(m, 'V');
            if (fcv & FQ_CONST) cx_mg_c(m, 'K');
            if (fcv & FQ_LREF) cx_mg_c(m, 'R');
            if (fcv & FQ_RREF) cx_mg_c(m, 'O');
            prefix(m, sc);
            unqualified(m, s, variant);
            if (s->kind == CS_FUNC && s->tmpl) cx_mg_targs(m, s);
            cx_mg_c(m, 'E');
        } else {
            unqualified(m, s, variant);
            if (!((s->kind == CS_CLASS && s->cls->unnamed) || (s->kind == CS_ENUM && !s->name))) discriminator(m, s->disc);
        }
        return;
    }
    while (sc && sc->kind != SC_NS && sc->kind != SC_CLASS) sc = sc->up;
    if (!sc || (!sc->sym && sc->kind == SC_NS)) {
        if (s->tmpl) {
            if (!try_sub(m, s->tmpl, 0)) { unqualified(m, s, variant); cx_mg_add(m, s->tmpl, 0); }
            cx_mg_targs(m, s);
        } else unqualified(m, s, variant);
        return;
    }
    if (is_std(sc)) {
        if (s->tmpl) {
            if (cx_mg_std_full(m, s)) return;
            if (!cx_mg_std_abbrev(m, s) && !try_sub(m, s->tmpl, 0)) { cx_mg_s(m, "St"); unqualified(m, s, variant); cx_mg_add(m, s->tmpl, 0); }
            cx_mg_targs(m, s);
            return;
        }
        cx_mg_s(m, "St");
        unqualified(m, s, variant);
        return;
    }
    cx_mg_c(m, 'N');
    if (fcv & FQ_VOLATILE) cx_mg_c(m, 'V');
    if (fcv & FQ_CONST) cx_mg_c(m, 'K');
    if (fcv & FQ_LREF) cx_mg_c(m, 'R');
    if (fcv & FQ_RREF) cx_mg_c(m, 'O');
    if (s->tmpl) {
        if (!try_sub(m, s->tmpl, 0)) { prefix(m, sc); unqualified(m, s, variant); cx_mg_add(m, s->tmpl, 0); }
        cx_mg_targs(m, s);
    } else {
        prefix(m, sc);
        unqualified(m, s, variant);
    }
    cx_mg_c(m, 'E');
}

/* a template as an argument */
void cx_mg_tmpl_name(CxMangle *m, CxSym *s)
{
    if (cx_mg_std_abbrev(m, s) || try_sub(m, s, 0)) return;
    CxScope *sc = s->scope;
    while (sc && sc->kind != SC_NS && sc->kind != SC_CLASS) sc = sc->up;
    if (sc && is_std(sc)) { cx_mg_s(m, "St"); source_name(m, s->name); }
    else if (sc && sc->sym) { cx_mg_c(m, 'N'); prefix(m, sc); source_name(m, s->name); cx_mg_c(m, 'E'); }
    else source_name(m, s->name);
    cx_mg_add(m, s, 0);
}

/* ------------------------------------------------------------------ */
static void params(CxMangle *m, Type *f)
{
    for (Node *p = f->fparams; p; p = p->next) cx_mg_type(m, cx_setcv(p->type, p->type->kind == T_array ? cx_cv(p->type) : 0));
    if (f->fvariadic) cx_mg_c(m, 'z');
    else if (!f->fparams) cx_mg_c(m, 'v');
}
void cx_mg_type(CxMangle *m, Type *t)
{
    if (t->kind != T_array && t->kind != T_func && !cx_is_ref(t) && (t->is_const || t->is_volatile)) {
        if (try_sub(m, 0, t)) return;
        if (t->is_volatile) cx_mg_c(m, 'V');
        if (t->is_const) cx_mg_c(m, 'K');
        cx_mg_type(m, cx_setcv(t, 0));
        cx_mg_add(m, 0, t);
        return;
    }
    if ((cx_is_class(t) || cx_is_enum(t)) && t->cs) {
        CxSym *s = t->cs;
        if (s->tmpl && cx_mg_std_full(m, s)) return;
        if (try_sub(m, s, 0)) return;
        name(m, s, 0);
        cx_mg_add(m, s, 0);
        return;
    }
    switch (t->cx) {
    case CX_LLONG: cx_mg_c(m, t->kind == T_long ? 'x' : 'y'); return;
    case CX_WCHAR: cx_mg_c(m, 'w'); return;
    case CX_CHAR8: cx_mg_s(m, "Du"); return;
    case CX_CHAR16: cx_mg_s(m, "Ds"); return;
    case CX_CHAR32: cx_mg_s(m, "Di"); return;
    case CX_NULLPTR: cx_mg_s(m, "Dn"); return;
    case CX_AUTO: cx_mg_s(m, "Da"); return;
    case CX_DAUTO: cx_mg_s(m, "Dc"); return;
    case CX_TPARM: case CX_TEXP: cx_mg_tparm(m, t); return;
    case CX_MEMPTR: case CX_MEMFN:
        if (try_sub(m, 0, t)) return;
        cx_mg_c(m, 'M');
        cx_mg_type(m, t->mcls);
        cx_mg_type(m, t->ptr_to);
        cx_mg_add(m, 0, t);
        return;
    default: break;
    }
    if (t->is_float) { cx_mg_c(m, t->is_ldbl ? 'e' : t->size == 4 ? 'f' : 'd'); return; }
    if (t->is_bool) { cx_mg_c(m, 'b'); return; }
    if (t->is_i128) { cx_mg_c(m, t->kind == T_ulong ? 'o' : 'n'); return; }
    switch (t->kind) {
    case T_void: cx_mg_c(m, 'v'); return;
    case T_char: cx_mg_c(m, 'c'); return;
    case T_schar: cx_mg_c(m, 'a'); return;
    case T_uchar: cx_mg_c(m, 'h'); return;
    case T_short: cx_mg_c(m, 's'); return;
    case T_ushort: cx_mg_c(m, 't'); return;
    case T_int: cx_mg_c(m, 'i'); return;
    case T_uint: cx_mg_c(m, 'j'); return;
    case T_long: cx_mg_c(m, 'l'); return;
    case T_ulong: cx_mg_c(m, 'm'); return;
    case T_ptr:
        if (try_sub(m, 0, t)) return;
        cx_mg_c(m, t->cx == CX_LREF ? 'R' : t->cx == CX_RREF ? 'O' : 'P');
        cx_mg_type(m, t->ptr_to);
        cx_mg_add(m, 0, t);
        return;
    case T_array:
        if (try_sub(m, 0, t)) return;
        cx_mg_c(m, 'A');
        if (!cx_arr_of_unknown(t)) cx_mg_num(m, t->arr_len);
        cx_mg_c(m, '_');
        cx_mg_type(m, t->elem);
        cx_mg_add(m, 0, t);
        return;
    case T_func:
        if (try_sub(m, 0, t)) return;
        if (t->fq & FQ_VOLATILE) cx_mg_c(m, 'V');
        if (t->fq & FQ_CONST) cx_mg_c(m, 'K');
        if (t->fq & FQ_NOEXCEPT) cx_mg_s(m, "Do");
        cx_mg_c(m, 'F');
        cx_mg_type(m, t->fret);
        params(m, t);
        if (t->fq & FQ_LREF) cx_mg_c(m, 'R');
        if (t->fq & FQ_RREF) cx_mg_c(m, 'O');
        cx_mg_c(m, 'E');
        cx_mg_add(m, 0, t);
        return;
    default: cx_mg_c(m, '?'); return;
    }
}
uint32_t cx_toks_hash(uint32_t h, int p, int e)
{
    for (; p < e; p++) {
        const char *x = T[p].kind == TOK_IDENT ? T[p].text : cx_fmt("%d:%d", (int)T[p].kind, (int)T[p].ival64);
        for (; *x; x++) h = h * 33 + (uint8_t)*x;
        h = h * 33 + 1;
    }
    return h;
}
static void encoding(CxMangle *m, CxSym *f, int variant)
{
    if (f->fl & SF_EXTC || (f->name == cx_n_main && f->scope == cx_global)) { source_name(m, f->name); if (f->name == cx_n_main) params(m, f->type); return; }
    name(m, f, variant);
    if (f->kind != CS_FUNC) return;
    Type *t = f->tmpl ? cx_tmpl_signature(f) : 0;
    if (t) {
        /* a function template's own signature, with its result */
        if (f->fn->what == FN_PLAIN) cx_mg_type(m, t->fret);
        params(m, t);
    } else params(m, f->type);
    /* f() requires A<T> next to f() requires B<T>: a name of the clause's own.  Not the one g++ makes of it (Q and the
     * expression): nobody but this compiler's own objects asks for it */
    uint32_t h = f->tmpl ? cx_req_hash(f) : f->fn->tokreq ? cx_toks_hash(5381, f->fn->tokreq, cx_skip_requires(f->fn->tokreq)) : 0;
    if (h) {
        cx_mg_s(m, cx_fmt("Q17requires_%d%d", (int)(1000 + h % 9000), (int)(1000 + h / 9000 % 9000)));
    }
}

/* ------------------------------------------------------------------ */
static const char *done(CxMangle *m) { return m->d ? m->d : ""; }

/* the name in the object file */
const char *cx_mangle(CxSym *s, int variant)
{
    CxMangle m;
    if (s->asmname) return s->asmname;
    if (s->fl & SF_EXTC && !(s->kind == CS_VAR && s->infn)) return s->name;
    if (s->kind == CS_FUNC && s->name == cx_n_main && s->scope == cx_global) return s->name;
    if (s->kind == CS_VAR && (!s->scope || (s->scope == cx_global && !internal(s))) && !s->infn && !s->tmpl) return s->name;
    if (!variant && s->mangled) return s->mangled;
    start(&m);
    cx_mg_s(&m, "_Z");
    if (s->kind == CS_FUNC) encoding(&m, s, variant); else name(&m, s, variant);
    if (!variant) s->mangled = done(&m);
    return done(&m);
}
const char *cx_mangle_special(const char *pre, Type *t)
{
    CxMangle m;
    start(&m);
    cx_mg_s(&m, "_Z");
    cx_mg_s(&m, pre);
    cx_mg_type(&m, cx_setcv(t, 0));
    return done(&m);
}
/* GV, GR, TH, TW: of a variable */
const char *cx_mangle_guard(CxSym *v, const char *pre)
{
    CxMangle m;
    start(&m);
    cx_mg_s(&m, "_Z");
    cx_mg_s(&m, pre);
    if (v->scope == cx_global && !v->infn && !internal(v)) source_name(&m, v->name);
    else name(&m, v, 0);
    return done(&m);
}
static void call_offset(CxMangle *m, long long adj, long long v)
{
    if (v) { cx_mg_c(m, 'v'); cx_mg_num(m, adj); cx_mg_c(m, '_'); cx_mg_num(m, v); cx_mg_c(m, '_'); }
    else { cx_mg_c(m, 'h'); cx_mg_num(m, adj); cx_mg_c(m, '_'); }
}
const char *cx_mangle_thunk(CxVComp *c, int variant)
{
    CxMangle m;
    start(&m);
    cx_mg_s(&m, "_ZT");
    if (c->rcov) { cx_mg_c(&m, 'c'); call_offset(&m, c->adj, c->vcall); call_offset(&m, c->radj, c->rvb); }
    else call_offset(&m, c->adj, c->vcall);
    encoding(&m, c->fn, variant);
    return done(&m);
}
const char *cx_mangle_ctorvt(CxClass *most, long long off, CxClass *base)
{
    CxMangle m;
    start(&m);
    cx_mg_s(&m, "_ZTC");
    cx_mg_type(&m, most->type);
    cx_mg_num(&m, off);
    cx_mg_c(&m, '_');
    cx_mg_type(&m, base->type);
    return done(&m);
}
/* a lambda's number among those with the same parameters in the same function (or
 * namespace or class, where nobody outside this file sees it) */
int cx_lambda_number(CxSym *s, Type *ft)
{
    static struct LamNo { CxScope *sc; const char *sig; int n; struct LamNo *next; } *all;
    CxMangle m;
    start(&m);
    params(&m, ft);
    const char *sig = cx_intern(done(&m));
    if (s->infn) return cx_local_number(s->infn, sig);
    CxScope *sc = s->scope;
    while (sc && sc->kind != SC_NS && sc->kind != SC_CLASS) sc = sc->up;
    for (struct LamNo *l = all; l; l = l->next) if (l->sc == sc && l->sig == sig) return l->n++;
    struct LamNo *l = (struct LamNo *)zalloc(sizeof(struct LamNo));
    l->sc = sc; l->sig = sig; l->n = 1; l->next = all;
    all = l;
    return 0;
}

/* ------------------------------------------------------------------ */
/* objects as template arguments: tl type values E, zeros at the end left out */
static int mg_value(CxMangle *m, CvObj *o, uint32_t off, Type *t);
static int zero_at(CvObj *o, uint32_t off, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) if (off + i < o->size && o->b[off + i]) return 0;
    return 1;
}
static int mg_value(CxMangle *m, CvObj *o, uint32_t off, Type *t)
{
    CxClass *c = cx_class_of(t);
    if (t->kind == T_array) {
        uint32_t n = t->arr_len, w = cx_sizeof(t->elem);
        while (n && zero_at(o, off + (n - 1) * w, w)) n--;
        cx_mg_s(m, "tl");
        cx_mg_type(m, t);
        for (uint32_t i = 0; i < n; i++) if (!mg_value(m, o, off + i * w, t->elem)) return 0;
        cx_mg_c(m, 'E');
        return 1;
    }
    if (c) {
        if (c->nvb || c->is_union) return 0;
        cx_mg_s(m, "tl");
        cx_mg_type(m, cx_setcv(t, 0));
        for (int i = 0; i < c->nbases; i++) if (!mg_value(m, o, off + c->bases[i].off, c->bases[i].cls->type)) return 0;
        for (CxSym *f = c->members; f; f = f->mnext) {
            if (f->kind != CS_FIELD) continue;
            if (f->field->is_bitfield || cx_is_ref(f->type)) return 0;
            if (!mg_value(m, o, off + f->field->offset, f->type)) return 0;
        }
        cx_mg_c(m, 'E');
        return 1;
    }
    uint32_t w = cx_sizeof(t);
    if (w > 8 || (!cx_is_int(t) && !cx_is_enum(t) && !cx_is_flt(t))) return 0;
    unsigned long long v = 0;
    for (uint32_t i = 0; i < w; i++) v |= (unsigned long long)o->b[off + i] << (8 * i);
    cx_mg_c(m, 'L');
    cx_mg_type(m, cx_setcv(t, 0));
    if (cx_is_flt(t)) for (int i = (int)w * 2 - 1; i >= 0; i--) cx_mg_c(m, "0123456789abcdef"[(v >> (4 * i)) & 15]);
    else {
        if (!cx_unsigned(t) && w < 8 && ((v >> (8 * w - 1)) & 1)) v |= ~0ULL << (8 * w);
        if (!cx_unsigned(t) && (long long)v < 0) { cx_mg_c(m, 'n'); cx_mg_num(m, -(long long)v); } else cx_mg_num(m, (long long)v);
    }
    cx_mg_c(m, 'E');
    return 1;
}
const char *cx_mangle_value(CvObj *o, Type *t)
{
    CxMangle m;
    start(&m);
    if (o->rel) return 0;
    cx_mg_c(&m, 'X');
    if (!mg_value(&m, o, 0, t)) return 0;
    cx_mg_c(&m, 'E');
    return done(&m);
}
