/* cxx_spec.c -- what a declaration is made of: moving over tokens, attributes, is it a declaration at all,
 * the specifiers, the declarators, parameters, constant expressions, enumerations. */
#include "cxx_decl.h"

/* ------------------------------------------------------------------ */
/* moving over tokens */
void cx_skip_balanced(void)
{
    int m = P < NT ? cx_match[P] : 0;
    if (m) P = m + 1;
    else cx_err(cur(), "'%k' is not closed", cur());
}
/* at '<': over the template arguments; 0 (and P unchanged) if it is no such list */
int cx_skip_angles(void)
{
    int d = 0, start = P;
    for (;;) {
        TokenKind k = peek();
        if (k == TOK_LT) d++;
        else if (k == TOK_GT) { if (--d == 0) { P++; return 1; } }
        else if (k == TOK_LPAR || k == TOK_LBRACK || k == TOK_LBRACE) { cx_skip_balanced(); if (perr) return 0; continue; }
        else if (k == TOK_EOF || k == TOK_SEMI || k == TOK_RPAR || k == TOK_RBRACE || k == TOK_RBRACK) { P = start; return 0; }
        P++;
    }
}
/* over an initializer: up to the , ; ) or } that ends it.  a < b, c > d: template
 * arguments only when a names a template */
void cx_skip_init(void)
{
    for (;;) {
        TokenKind k = peek();
        if (k == TOK_EOF || k == TOK_COMMA || k == TOK_SEMI || k == TOK_RPAR || k == TOK_RBRACE || k == TOK_RBRACK) return;
        if (k == TOK_LPAR || k == TOK_LBRACK || k == TOK_LBRACE) { cx_skip_balanced(); if (perr) return; continue; }
        if (k == TOK_IDENT && peek_at(1) == TOK_LT) {
            CxLook lk;
            int tm = 0;
            TokenKind before = P > 0 ? T[P - 1].kind : TOK_EOF;
            if (before == TOK_COLCOL || before == TOK_DOT || before == TOK_ARROW || before == TOK_TEMPLATE) {
                int p = P;
                P++;
                if (cx_skip_angles()) {
                    k = peek();
                    tm = k == TOK_LPAR || k == TOK_RPAR || k == TOK_LBRACE || k == TOK_COMMA || k == TOK_SEMI || k == TOK_COLCOL || k == TOK_GT;
                }
                P = p;
            } else tm = cx_lookup(cur()->text, &lk, 0) && cx_strip_using(lk.sym)->kind == CS_TMPL;
            P++;
            if (tm) cx_skip_angles();
            continue;
        }
        P++;
    }
}
/* over a function's body, at ':' (member initializers), try, or '{' */
void cx_skip_body(void)
{
    int tr = accept(TOK_TRY);
    if (accept(TOK_COLON)) {
        for (;;) {
            while (peek() != TOK_LPAR && peek() != TOK_LBRACE && peek() != TOK_EOF) {
                if (peek() == TOK_LT) { if (!cx_skip_angles()) { cx_err(cur(), "expected '(' or '{' in a member initializer"); return; } }
                else P++;
            }
            if (peek() == TOK_EOF) { cx_err(cur(), "expected '{'"); return; }
            cx_skip_balanced();
            accept(TOK_ELLIPSIS);
            if (!accept(TOK_COMMA)) break;
        }
    }
    if (peek() != TOK_LBRACE) { cx_err(cur(), "expected '{', got '%k'", cur()); return; }
    cx_skip_balanced();
    while (tr && peek() == TOK_CATCH) { P++; if (peek() == TOK_LPAR) cx_skip_balanced(); if (peek() == TOK_LBRACE) cx_skip_balanced(); else break; }
}

/* ------------------------------------------------------------------ */
/* attributes: __attribute__((...)), [[...]], alignas(...) */
void cx_clear_spec(CxSpec *s)
{
    s->type = 0; s->sp = 0; attr_clear(&s->attr); s->nodiscard = 0; s->noreturn = 0; s->nua = 0; s->start = cur();
    s->defines = 0; s->elab = 0;
}
static void std_attrs(CxSpec *s)
{
    int end = cx_match[P];
    const char *ns = 0;
    P += 2;
    if (accept(TOK_USING)) { ns = cur()->text; P++; expect(TOK_COLON, ":"); }
    while (peek() != TOK_RBRACK && peek() != TOK_EOF) {
        if (accept(TOK_COMMA)) continue;
        Token *t = cur();
        const char *nm = t->text, *pre = ns;
        P++;
        if (peek() == TOK_COLCOL) { P++; pre = nm; nm = cur()->text; P++; }
        if (!nm) { cx_err(t, "bad attribute"); return; }
        if (attr_is(nm, "noreturn")) s->noreturn = 1;
        else if (attr_is(nm, "nodiscard")) s->nodiscard = 1;
        else if (attr_is(nm, "no_unique_address")) s->nua = 1;
        else if (pre && attr_is(pre, "gnu")) {
            if (attr_is(nm, "packed")) s->attr.packed = 1;
            else if (attr_is(nm, "weak")) s->attr.weak = 1;
            else if (attr_is(nm, "used")) s->attr.used = 1;
            else if (attr_is(nm, "aligned")) {
                uint32_t v = 16;
                if (accept(TOK_LPAR)) { v = (uint32_t)cx_const_int(cur(), 0); expect(TOK_RPAR, ")"); }
                if (v > s->attr.aligned) s->attr.aligned = v;
            } else if (attr_is(nm, "section") && peek() == TOK_LPAR && peek_at(1) == TOK_STRLIT) {
                s->attr.section = p_dupn(T[P + 1].sval, T[P + 1].slen);
            } else if (attr_is(nm, "alias") && peek() == TOK_LPAR && peek_at(1) == TOK_STRLIT) {
                s->attr.alias = p_dupn(T[P + 1].sval, T[P + 1].slen);
            } else if (attr_is(nm, "vector_size") || attr_is(nm, "mode") || attr_is(nm, "cleanup") || attr_is(nm, "naked") ||
                       attr_is(nm, "ifunc") || attr_is(nm, "init_priority")) {
                cx_err(t, "unsupported attribute '%s'", nm);
                return;
            }
        }
        if (peek() == TOK_LPAR) cx_skip_balanced();
        accept(TOK_ELLIPSIS);
        if (perr) return;
    }
    P = end + 1;
}
int at_std_attr(void) { return peek() == TOK_LBRACK && peek_at(1) == TOK_LBRACK && cx_match[P] == cx_match[P + 1] + 1; }
void cx_attrs(CxSpec *s)
{
    CxSpec tmp;
    if (!s) { s = &tmp; cx_clear_spec(s); }
    for (;;) {
        if (perr) return;
        if (peek() == TOK_ATTRIBUTE) {
            /* constructor and destructor functions run before / after main */
            for (int i = P; i < cx_match[P + 1]; i++)
                if (T[i].kind == TOK_IDENT && T[i + 1].kind != TOK_COLCOL && (attr_is(T[i].text, "constructor") || attr_is(T[i].text, "destructor") || attr_is(T[i].text, "init_priority")))
                    { cx_err(&T[i], "unsupported attribute '%s'", T[i].text); return; }
            for (int i = P; i < cx_match[P + 1]; i++) if (T[i].kind == TOK_IDENT && attr_is(T[i].text, "noreturn")) s->noreturn = 1;
            attributes(&s->attr);
            continue;
        }
        if (at_std_attr()) { std_attrs(s); continue; }
        if (peek() == TOK_ALIGNAS) {
            Token *t = cur();
            uint32_t v;
            P++;
            expect(TOK_LPAR, "(");
            if (cx_is_type_id()) { Type *ty = cx_type_id(); if (perr || !cx_need_complete(ty, t)) return; v = cc64_align(ty); }
            else v = (uint32_t)cx_const_int(cur(), 0);
            expect(TOK_RPAR, ")");
            if (v & (v - 1)) { cx_err(t, "the alignment is not a power of 2"); return; }
            if (v > s->attr.aligned) s->attr.aligned = v;
            continue;
        }
        return;
    }
}

/* ------------------------------------------------------------------ */
/* is it a declaration? */
int cx_is_specifier(int p)
{
    int sv = P, end, r;
    switch (T[p < NT ? p : NT - 1].kind) {
    case TOK_VOID: case TOK_CHAR: case TOK_INT: case TOK_SIGNED: case TOK_UNSIGNED: case TOK_SHORT: case TOK_LONG:
    case TOK_STATIC: case TOK_INLINE: case TOK_CONST: case TOK_VOLATILE: case TOK_STRUCT: case TOK_UNION: case TOK_TYPEDEF:
    case TOK_ENUM: case TOK_EXTERN: case TOK_BOOL: case TOK_WCHAR_T: case TOK_CHAR8_T: case TOK_CHAR16_T: case TOK_CHAR32_T:
    case TOK_FLOAT: case TOK_DOUBLE: case TOK_INT128: case TOK_AUTO: case TOK_TYPEOF: case TOK_CLASS: case TOK_VIRTUAL:
    case TOK_FRIEND: case TOK_EXPLICIT: case TOK_MUTABLE: case TOK_TYPENAME: case TOK_CONSTEXPR: case TOK_CONSTEVAL:
    case TOK_CONSTINIT: case TOK_ALIGNAS: case TOK_THREAD_LOCAL: case TOK_REGISTER: case TOK_RESTRICT: case TOK_ATTRIBUTE:
        return 1;
    case TOK_DECLTYPE: {
        /* decltype(x)::value is no type */
        int m = cx_match[p + 1];
        if (!m || T[m + 1].kind != TOK_COLCOL) return 1;
        P = p;
        r = cx_type_at(&end) != 0;
        P = sv;
        return r;
    }
    case TOK_LBRACK:
        P = p; r = at_std_attr(); P = sv;
        return r;
    case TOK_EXTENSION: return cx_is_specifier(p + 1);
    case TOK_IDENT: case TOK_COLCOL:
        P = p;
        r = cx_type_at(&end) != 0 || cx_concept_auto(P) || (cc_cxx >= 17 && !perr && cx_ctad_at(&end) != 0);
        P = sv;
        return r;
    default: return 0;
    }
}
/* over decl-specifiers without doing anything; 1 = there was a type among them */
int cx_scan_specs(void)
{
    int type = 0, own = 0, end;
    for (;;) {
        switch (peek()) {
        case TOK_CONST: case TOK_VOLATILE: case TOK_STATIC: case TOK_INLINE: case TOK_TYPEDEF: case TOK_EXTERN: case TOK_VIRTUAL:
        case TOK_FRIEND: case TOK_MUTABLE: case TOK_CONSTEXPR: case TOK_CONSTEVAL: case TOK_CONSTINIT:
        case TOK_THREAD_LOCAL: case TOK_REGISTER: case TOK_RESTRICT: case TOK_EXTENSION:
            P++;
            continue;
        case TOK_EXPLICIT:
            P++;
            if (peek() == TOK_LPAR) cx_skip_balanced();
            continue;
        case TOK_VOID: case TOK_CHAR: case TOK_INT: case TOK_SIGNED: case TOK_UNSIGNED: case TOK_SHORT: case TOK_LONG: case TOK_BOOL:
        case TOK_WCHAR_T: case TOK_CHAR8_T: case TOK_CHAR16_T: case TOK_CHAR32_T: case TOK_FLOAT: case TOK_DOUBLE: case TOK_INT128: case TOK_AUTO:
            type = 1;
            P++;
            continue;
        case TOK_TYPEOF:
            P++;
            if (peek() != TOK_LPAR) return 0;
            cx_skip_balanced();
            type = 1;
            continue;
        case TOK_ATTRIBUTE: case TOK_ALIGNAS:
            P++;
            if (peek() != TOK_LPAR) return 0;
            cx_skip_balanced();
            continue;
        case TOK_LBRACK:
            if (!at_std_attr()) return type;
            cx_skip_balanced();
            continue;
        case TOK_STRUCT: case TOK_UNION: case TOK_CLASS: case TOK_ENUM: {
            int en = peek() == TOK_ENUM;
            if (type) return type;
            P++;
            if (en && (peek() == TOK_CLASS || peek() == TOK_STRUCT)) P++;
            while (peek() == TOK_ATTRIBUTE || peek() == TOK_ALIGNAS || at_std_attr()) { if (peek() != TOK_LBRACK) P++; cx_skip_balanced(); if (perr) return 0; }
            for (;;) {
                if (accept(TOK_COLCOL)) continue;
                if (peek() == TOK_IDENT) { P++; if (peek() == TOK_LT) { if (!cx_skip_angles()) return 0; } if (peek() == TOK_COLCOL) continue; }
                break;
            }
            if (peek() == TOK_LBRACE) cx_skip_balanced();
            type = 1;
            continue;
        }
        case TOK_TYPENAME:
            P++;
            own = 1;
            continue;
        case TOK_DECLTYPE: case TOK_IDENT: case TOK_COLCOL:
            if (type) return type;
            if (peek() == TOK_DECLTYPE && cx_match[P + 1] && T[cx_match[P + 1] + 1].kind != TOK_COLCOL) { P = cx_match[P + 1] + 1; type = 1; continue; }
            if (!(own ? cx_class_at(&end) : cx_type_at(&end)) && !(cc_cxx >= 17 && !perr && cx_ctad_at(&end)) && !(end = cx_concept_auto(P))) return 0;
            P = end;
            type = 1;
            continue;
        default:
            return type;
        }
    }
}
/* at A::* */
static int at_memptr(void)
{
    int p = P;
    TokenKind k = peek();
    if (k != TOK_IDENT && k != TOK_COLCOL) return 0;
    if (k == TOK_IDENT && peek_at(1) != TOK_COLCOL && peek_at(1) != TOK_LT) return 0;
    accept(TOK_COLCOL);
    while (peek() == TOK_IDENT) {
        P++;
        if (peek() == TOK_LT && !cx_skip_angles()) break;
        if (peek() != TOK_COLCOL) break;
        P++;
        if (peek() == TOK_STAR) { P = p; return 1; }
    }
    P = p;
    return 0;
}
static Type *memptr_op(void)
{
    CxName n;
    CxLook lk;
    if (!at_memptr() || !cx_parse_name(&n, 0)) return 0;
    Type *t = n.tmpl ? n.type : 0;
    if (!t) {
        int ok = n.scope ? cx_lookup_in(n.scope, n.name, &lk, 1) : cx_lookup(n.name, &lk, 1);
        if (ok && cx_look_amb(&lk, n.name, n.tok)) return 0;
        t = ok ? cx_sym_type(lk.sym) : 0;
    }
    if (!t || (!cx_is_class(t) && !(cx_pat && cx_dep_type(t)))) { cx_err(n.tok, "'%s' is not a class", n.name); return 0; }
    expect(TOK_COLCOL, "::");
    expect(TOK_STAR, "*");
    return t;
}

/* over a declarator without doing anything.  mode 0: it has a name, 1: abstract, 2: either */
int cx_scan_declarator(int mode)
{
    TokenKind k;
    int name = 0;
    for (;;) {
        k = peek();
        if (k == TOK_STAR || k == TOK_AMP || k == TOK_LAND) P++;
        else if (at_memptr()) { while (peek() != TOK_STAR) { if (peek() == TOK_LT) cx_skip_angles(); else P++; } P++; }
        else break;
        while (peek() == TOK_CONST || peek() == TOK_VOLATILE || peek() == TOK_RESTRICT) P++;
        while (peek() == TOK_ATTRIBUTE) { P++; cx_skip_balanced(); if (perr) return 0; }
    }
    accept(TOK_ELLIPSIS);
    k = peek();
    if (k == TOK_LPAR) {
        int in = 0, end = cx_match[P], p = P;
        TokenKind k1 = peek_at(1);
        if (!end) return 0;
        if (mode == 0) in = 1;
        else if (k1 == TOK_STAR || k1 == TOK_AMP || k1 == TOK_LAND || k1 == TOK_LPAR || k1 == TOK_LBRACK) in = 1;
        else if (k1 == TOK_IDENT || k1 == TOK_COLCOL) { P++; in = at_memptr() || (mode == 2 && !cx_is_specifier(P)); P = p; }
        if (in) {
            P++;
            if (!cx_scan_declarator(mode) || P != end) { P = p; return 0; }
            P++;
            name = 1;
        }
    } else if (mode != 1 && (k == TOK_IDENT || k == TOK_COLCOL || k == TOK_OPERATOR || k == TOK_TILDE)) {
        CxName n;
        if (!cx_parse_name(&n, PN_QUIET)) return 0;
        name = 1;
    }
    if (mode == 0 && !name) return 0;
    for (;;) {
        k = peek();
        if (k == TOK_LBRACK) { cx_skip_balanced(); if (perr) return 0; continue; }
        if (k == TOK_LPAR) {
            if (!cx_scan_params()) return 1;
            cx_skip_balanced();
            while (peek() == TOK_CONST || peek() == TOK_VOLATILE || peek() == TOK_AMP || peek() == TOK_LAND) P++;
            if (accept(TOK_NOEXCEPT) && peek() == TOK_LPAR) cx_skip_balanced();
            if (peek() == TOK_THROW && peek_at(1) == TOK_LPAR) { P++; cx_skip_balanced(); }
            if (accept(TOK_ARROW)) { if (!cx_scan_specs()) return 0; if (!cx_scan_declarator(1)) return 0; }
            continue;
        }
        return 1;
    }
}
/* at '(': a parameter list (and not an initializer) */
int cx_scan_params(void)
{
    int p = P, r = 0;
    TokenKind k = peek_at(1);
    if (k == TOK_RPAR || k == TOK_ELLIPSIS) return 1;
    if (!cx_match[P]) return 0;
    P++;
    if (cx_pack_type_at()) { P = p; return 1; }
    while (cx_is_specifier(P)) {
        if (!cx_scan_specs() || !cx_scan_declarator(2)) break;
        while (peek() == TOK_ATTRIBUTE) { P++; cx_skip_balanced(); }
        k = peek();
        if (k == TOK_ASSIGN || k == TOK_ELLIPSIS || k == TOK_RPAR) { r = 1; break; }
        if (k != TOK_COMMA) break;
        P++;
        if (peek() == TOK_ELLIPSIS || cx_pack_type_at()) { r = 1; break; }
    }
    P = p;
    return r;
}
/* a type-id at P, up to the , ) > that ends it */
int cx_is_type_id(void)
{
    int p = P, r = 0;
    if (!cx_is_specifier(P)) return 0;
    if (cx_scan_specs() && cx_scan_declarator(1)) {
        TokenKind k = peek();
        r = k == TOK_RPAR || k == TOK_COMMA || k == TOK_GT || k == TOK_ELLIPSIS || k == TOK_SEMI || k == TOK_LBRACE || k == TOK_ASSIGN || k == TOK_EOF;
    }
    P = p;
    return r;
}
/* the statement at P is a declaration ([stmt.ambig]: when it can be one, it is) */
int cx_is_decl(void)
{
    int p = P, r = 0;
    TokenKind k = peek();
    switch (k) {
    case TOK_TYPEDEF: case TOK_STATIC: case TOK_EXTERN: case TOK_CONSTEXPR: case TOK_CONST: case TOK_VOLATILE: case TOK_INLINE:
    case TOK_REGISTER: case TOK_THREAD_LOCAL: case TOK_CONSTINIT: case TOK_ALIGNAS: case TOK_CLASS: case TOK_STRUCT: case TOK_UNION:
    case TOK_ENUM: case TOK_ATTRIBUTE: case TOK_EXTENSION:
        return 1;
    default: break;
    }
    if (!cx_is_specifier(P)) return 0;
    if (!cx_scan_specs()) { P = p; return 0; }
    k = peek();
    if (k == TOK_LPAR) {
        /* T(N::x); is no declaration of N::x: that cannot be in a block */
        int q = P + 1, n = 0;
        if (T[q].kind == TOK_COLCOL) { q++; n = 1; }
        while (T[q].kind == TOK_IDENT && T[q + 1].kind == TOK_COLCOL) { q += 2; n = 1; }
        if (n && T[q].kind == TOK_IDENT && T[q + 1].kind == TOK_RPAR) { P = p; return 0; }
    }
    if (k == TOK_IDENT || k == TOK_SEMI) r = 1;
    else if (k == TOK_LBRACK && !at_std_attr()) r = 1;                              /* auto [a, b] */
    else if ((k == TOK_AMP || k == TOK_LAND) && peek_at(1) == TOK_LBRACK) r = 1;     /* auto &[a, b] */
    else if (cx_scan_declarator(0)) {
        k = peek();
        if (k == TOK_LPAR) { cx_skip_balanced(); k = perr ? TOK_EOF : peek(); }
        r = k == TOK_SEMI || k == TOK_COMMA || k == TOK_ASSIGN || k == TOK_LBRACE || k == TOK_ASM || k == TOK_ATTRIBUTE || k == TOK_COLON;
    }
    P = p;
    return r;
}
/* in ( of if, while, switch, for: a declaration with an initializer, or a for-range */
int cx_cond_is_decl(void)
{
    int p = P, r = 0;
    if (!cx_is_specifier(P)) return 0;
    if (cx_scan_specs()) {
        TokenKind k = peek();
        if (k == TOK_LBRACK || ((k == TOK_AMP || k == TOK_LAND) && peek_at(1) == TOK_LBRACK)) {
            if (k != TOK_LBRACK) P++;
            cx_skip_balanced();
            k = peek();
            r = k == TOK_COLON ? 2 : k == TOK_ASSIGN || k == TOK_LBRACE || k == TOK_LPAR;
        } else if (cx_scan_declarator(0)) {
            while (peek() == TOK_ATTRIBUTE) { P++; cx_skip_balanced(); }
            k = peek();
            r = k == TOK_COLON ? 2 : k == TOK_ASSIGN || k == TOK_LBRACE;
        }
    }
    P = p;
    return r;
}

/* ------------------------------------------------------------------ */
/* decl-specifier-seq */
int cx_specs(CxSpec *s, int where)
{
    int nlong = 0, sign = 0, nshort = 0, cv = 0, base = 0, any = 0, own = 0, con = 0, end;
    Type *ty = 0;
    cx_clear_spec(s);
    for (;;) {
        Token *t = cur();
        TokenKind k = peek();
        uint32_t sp = 0;
        if (k == TOK_IDENT && t->text[0] == '_' && (p_streq(t->text, "_Complex") || p_streq(t->text, "__complex__"))) { cx_nyi(t, "C's complex numbers"); return 0; }
        switch (k) {
        case TOK_TYPEDEF: sp = SP_TYPEDEF; break;
        case TOK_STATIC: sp = SP_STATIC; break;
        case TOK_EXTERN: sp = SP_EXTERN; break;
        case TOK_INLINE: sp = SP_INLINE; break;
        case TOK_CONSTEXPR: sp = SP_CONSTEXPR; break;
        case TOK_CONSTEVAL: sp = SP_CONSTEVAL; break;
        case TOK_CONSTINIT: sp = SP_CONSTINIT; break;
        case TOK_VIRTUAL: sp = SP_VIRTUAL; break;
        case TOK_FRIEND: sp = SP_FRIEND; break;
        case TOK_MUTABLE: sp = SP_MUTABLE; break;
        case TOK_THREAD_LOCAL: sp = SP_THREAD; break;
        case TOK_REGISTER: sp = SP_REGISTER; break;
        case TOK_EXPLICIT:
            P++;
            any = 1;
            s->sp |= SP_EXPLICIT;
            if (peek() == TOK_LPAR) {
                if (cx_pat) { cx_skip_balanced(); continue; }
                P++;
                if (!cx_const_int(cur(), 0)) s->sp &= ~(uint32_t)SP_EXPLICIT;
                expect(TOK_RPAR, ")");
            }
            continue;
        case TOK_CONST: P++; cv |= 1; any = 1; continue;
        case TOK_VOLATILE: P++; cv |= 2; any = 1; continue;
        case TOK_RESTRICT: case TOK_EXTENSION: P++; any = 1; continue;
        case TOK_ATTRIBUTE: case TOK_ALIGNAS: cx_attrs(s); any = 1; if (perr) return 0; continue;
        case TOK_LBRACK:
            if (!at_std_attr()) goto done;
            if (ty || base || nlong || sign || nshort) { CxSpec no; cx_clear_spec(&no); cx_attrs(&no); }        /* int [[...]] x: about the type, and nothing there means anything (g++ ignores them, too) */
            else cx_attrs(s);
            any = 1;
            if (perr) return 0;
            continue;
        case TOK_LONG: P++; nlong++; any = 1; if (ty) goto bad; continue;
        case TOK_SHORT: P++; nshort++; any = 1; if (ty) goto bad; continue;
        case TOK_SIGNED: P++; any = 1; if (ty || sign) goto bad; sign = 1; continue;
        case TOK_UNSIGNED: P++; any = 1; if (ty || sign) goto bad; sign = 2; continue;
        case TOK_VOID: case TOK_CHAR: case TOK_INT: case TOK_BOOL: case TOK_WCHAR_T: case TOK_CHAR8_T: case TOK_CHAR16_T:
        case TOK_CHAR32_T: case TOK_FLOAT: case TOK_DOUBLE: case TOK_INT128:
            P++;
            any = 1;
            if (ty || base) goto bad;
            base = k;
            continue;
        case TOK_AUTO:
            P++;
            any = 1;
            if (ty || base) goto bad;
            ty = cx_auto_parm(P - 1);
            if (!ty) ty = con ? cx_con_auto(ty_auto, con) : ty_auto;
            continue;
        case TOK_TYPEOF:
            P++;
            any = 1;
            if (ty || base) goto bad;
            expect(TOK_LPAR, "(");
            if (cx_is_type_id()) ty = cx_noref(cx_type_id());
            else {
                cx_uneval++;
                Node *n = cx_expr();
                cx_uneval--;
                if (perr) return 0;
                ty = cx_noref(n->type);
            }
            expect(TOK_RPAR, ")");
            continue;
        case TOK_STRUCT: case TOK_CLASS: case TOK_UNION: case TOK_ENUM:
            if (ty || base || nlong || sign || nshort) goto bad;
            ty = k == TOK_ENUM ? cx_enum_spec(s) : cx_class_spec(s);
            any = 1;
            if (perr) return 0;
            continue;
        case TOK_TYPENAME:
            P++;
            if (!cx_class_at(&end)) { cx_err(cur(), "'%k' does not name a type", cur()); return 0; }
            own = 1;
            continue;
        case TOK_DECLTYPE:
            if (ty || base || nlong || sign || nshort) goto done;
            if (cx_match[P + 1] && T[cx_match[P + 1] + 1].kind != TOK_COLCOL) {
                P++;
                expect(TOK_LPAR, "(");
                if (peek() == TOK_AUTO && peek_at(1) == TOK_RPAR) { P += 2; ty = ty_dauto; }
                else if (cx_pat && cx_dep_tokens(P, cx_match[P - 1])) { P = cx_match[P - 1] + 1; ty = cx_pat_opaque((int)(t - T), P); }
                else ty = cx_decltype();
                any = 1;
                if (perr) return 0;
                continue;
            }
            /* fallthrough */
        case TOK_IDENT: case TOK_COLCOL: {
            if (ty || base || nlong || sign || nshort) goto done;
            if (cc_cxx >= 20 && (end = cx_concept_auto(P)) != 0) { con = P; P = end; continue; }
            /* in its class, A( starts a constructor */
            if (k == TOK_IDENT && where == SPW_CLASS && peek_at(1) == TOK_LPAR && cx_cls && cx_cls->sym && t->text == cx_cls->sym->name) {
                P++;
                int ct = cx_scan_params();
                P--;
                if (ct) goto done;
            }
            /* 'A<X::T> X::f()': as if in the member; not looked at */
            int ao = cx_access_off;
            if (where == SPW_NS) cx_access_off = 1;
            CxSym *ts = own ? cx_class_at(&end) : cx_type_at(&end);
            cx_access_off = ao;
            if (perr) return 0;
            if (!ts && (where == SPW_NS || where == SPW_CLASS || where == SPW_BLOCK || where == SPW_COND) && (ts = cx_ctad_at(&end)) != 0) { ty = cx_ctad_type(ts); P = end; any = 1; continue; }
            if (!ts) goto done;
            own = 0;
            CxSym *r = cx_strip_using(ts);
            if (where != SPW_NS) cx_type_access(ts, t);        /* 'A::T A::f()': as if in the member; not looked at */
            ty = cx_sym_type(r);
            P = end;
            any = 1;
            continue;
        }
        default:
            goto done;
        }
        if (where == SPW_TYPE) { cx_err(t, "'%k' is not allowed here", t); return 0; }
        if (where == SPW_PARAM && sp != SP_REGISTER) { cx_err(t, "'%k' is not allowed in a parameter declaration", t); return 0; }
        if ((s->sp & sp) && !(sp & (SP_CONSTEXPR | SP_INLINE))) { cx_err(t, "duplicate '%k'", t); return 0; }
        s->sp |= sp;
        any = 1;
        P++;
        continue;
bad:
        cx_err(t, "two or more data types in a declaration");
        return 0;
    }
done:
    if (perr) return 0;
    if (base || nlong || sign || nshort) {
        Token *t = s->start;
        if (nlong > 2 || nshort > 1 || (nlong && nshort)) { cx_err(t, "'long' and 'short' do not fit together"); return 0; }
        if ((nlong || nshort) && base && base != TOK_INT && !(base == TOK_DOUBLE && nlong == 1 && !sign)) { cx_err(t, "'long' or 'short' with a type it does not go with"); return 0; }
        if (sign && base && base != TOK_INT && base != TOK_CHAR && base != TOK_INT128) { cx_err(t, "'signed' or 'unsigned' with a type it does not go with"); return 0; }
        switch (base) {
        case TOK_VOID: ty = ty_void; break;
        case TOK_BOOL: ty = ty_bool; break;
        case TOK_CHAR: ty = sign == 1 ? ty_schar : sign == 2 ? ty_uchar : ty_char; break;
        case TOK_WCHAR_T: ty = ty_wchar; break;
        case TOK_CHAR8_T: ty = ty_char8; break;
        case TOK_CHAR16_T: ty = ty_char16; break;
        case TOK_CHAR32_T: ty = ty_char32; break;
        case TOK_FLOAT: ty = ty_float; break;
        case TOK_DOUBLE: ty = nlong ? ty_ldouble : ty_double; break;
        case TOK_INT128: ty = sign == 2 ? ty_u128 : ty_i128; break;
        default:
            if (nshort) ty = sign == 2 ? ty_ushort : ty_short;
            else if (nlong == 2) ty = sign == 2 ? ty_ullong : ty_llong;
            else if (nlong == 1) ty = sign == 2 ? ty_ulong : ty_long;
            else ty = sign == 2 ? ty_uint : ty_int;
        }
    }
    if (ty && cv) ty = cx_addcv(ty, cv);
    s->type = ty;
    return any;
}

/* ------------------------------------------------------------------ */
/* declarators */
Node *cx_param_node(Type *t)
{
    Node *n = mk(N_param, 0);
    n->type = t;
    return n;
}
Type *cx_with_ret(Type *f, Type *ret)
{
    Type *n = cx_func_type(ret, f->fparams, f->fvariadic, f->fq);
    n->is_const = f->is_const;
    return n;
}
Type *decay(Type *t)
{
    if (t->kind == T_array) return ptr_to(t->elem);
    if (t->kind == T_func) return ptr_to(t);
    return t;
}

/* the parameters, after '(' */
static int exp_stop;            /* the "..." of the known pack whose elements are being declared */
void cx_parse_params(CxDecl *d, Node **chain, int *variadic)
{
    CxParam *tail = 0;
    Node *ct = 0;
    *chain = 0; *variadic = 0;
    d->params = 0; d->nparams = 0; d->packs = 0;
    if (peek() == TOK_VOID && peek_at(1) == TOK_RPAR) { P += 2; return; }
    while (!perr && peek() != TOK_RPAR) {
        if (accept(TOK_ELLIPSIS)) { *variadic = 1; break; }
        CxSpec sp;
        CxDecl pd;
        Token *t = cur();
        int sg = cx_nogt;
        CxExpand e;
        if (cx_exp_begin(&e, 0)) {
            /* a parameter pack: its elements have no names of their own */
            CxPackP *k = (CxPackP *)zalloc(sizeof(CxPackP));
            k->at = d->nparams; k->n = e.n;
            for (int i = 0; i < e.n && !perr; i++) {
                cx_exp_at(&e, i);
                cx_nogt = 0;
                if (!cx_specs(&sp, SPW_PARAM) || !sp.type) { cx_err(t, "expected a parameter declaration, got '%k'", t); return; }
                int es = exp_stop;
                exp_stop = e.stop;
                Type *ty = cx_declarator(sp.type, &pd, 2);
                exp_stop = es;
                cx_nogt = sg;
                if (perr) return;
                if (P != e.stop && !pd.pack) { cx_err(cur(), "expected '...', got '%k'", cur()); return; }
                ty = decay(ty);
                if (ty->kind == T_void) { cx_err(t, "a parameter has type 'void'"); return; }
                CxParam *p = (CxParam *)zalloc(sizeof(CxParam));
                p->type = ty; p->tok = t; p->pack = 1;
                if (tail) tail->next = p; else d->params = p;
                tail = p;
                d->nparams++;
                Node *n = cx_param_node(cx_setcv(ty, 0));
                n->line = t->line; n->file = t->file;
                if (ct) ct->next = n; else *chain = n;
                ct = n;
            }
            cx_exp_end(&e);
            if (perr) return;
            if (peek() == TOK_IDENT) { k->name = cur()->text; P++; }
            k->next = d->packs;
            d->packs = k;
            cx_attrs(&sp);
            if (!accept(TOK_COMMA)) break;
            continue;
        }
        cx_nogt = 0;
        if (!cx_specs(&sp, SPW_PARAM) || !sp.type) {
            if (perr) return;
            if (t->kind == TOK_IDENT) cx_err(t, "'%s' has not been declared", t->text);
            else cx_err(t, "expected a parameter declaration, got '%k'", t);
            return;
        }
        Type *ty = cx_declarator(sp.type, &pd, 2);
        cx_attrs(&sp);
        cx_nogt = sg;
        if (perr) return;
        if (pd.nm.scope) { cx_err(t, "a qualified name in a parameter declaration"); return; }
        ty = decay(ty);
        cx_pat_texp(&ty, pd.pack);
        if (pd.pack && ty->cx != CX_TEXP) { cx_err(t, "'...' without a parameter pack"); return; }
        /* (V) with V the same as void: no parameters */
        if (ty->kind == T_void && !tail && pd.nm.kind == NM_NONE && !cx_cv(ty) && peek() == TOK_RPAR) { P++; return; }
        if (ty->kind == T_void) { cx_err(t, "a parameter has type 'void'"); return; }
        if (cx_is_auto(ty)) { cx_nyi(t, "functions with 'auto' parameters (templates)"); return; }
        if (cx_is_class(ty) && ty->strct->complete && cx_class_of(ty)->is_abstract) { cx_err(t, "a parameter cannot have the abstract type '%t'", ty); return; }
        CxParam *p = (CxParam *)zalloc(sizeof(CxParam));
        p->name = pd.nm.kind == NM_ID ? pd.nm.name : 0;
        p->type = ty; p->tok = pd.nm.kind == NM_ID ? pd.nm.tok : t;
        if (accept(TOK_ASSIGN)) {
            p->deftok = P;
            p->defscope = cx_scope;
            cx_skip_init();
        }
        if (tail) tail->next = p; else d->params = p;
        tail = p;
        d->nparams++;
        Node *n = cx_param_node(cx_setcv(ty, 0));
        n->line = t->line; n->file = t->file;
        if (ct) ct->next = n; else *chain = n;
        ct = n;
        if (accept(TOK_ELLIPSIS)) { *variadic = 1; break; }
        if (!accept(TOK_COMMA)) break;
    }
    expect(TOK_RPAR, ")");
}

/* a scope with the parameters, for what follows them in a declarator */
CxScope *cx_param_scope(CxDecl *d)
{
    CxScope *s = cx_new_scope(SC_BLOCK, cx_scope, 0);
    for (CxParam *p = d->params; p; p = p->next) {
        if (!p->name) continue;
        CxSym *v = cx_new_sym(CS_VAR, p->name, p->type, p->tok);
        v->fl = SF_PARAM | SF_LOCAL;
        cx_bind(s, p->name)->sym = v;
    }
    if (d->packs) {
        /* the body may be read already (a noexcept is looked at late): its variables stay */
        CxSym **old = (CxSym **)zalloc((uint32_t)(d->nparams + 1) * (uint32_t)sizeof(CxSym *));
        int i = 0;
        for (CxParam *p = d->params; p; p = p->next) {
            if (!p->pack) continue;
            old[i++] = p->var;
            p->var = cx_new_sym(CS_VAR, "?", p->type, p->tok);
            p->var->fl = SF_PARAM | SF_LOCAL;
        }
        cx_bind_packs(s, d->params, d->packs);
        i = 0;
        for (CxParam *p = d->params; p; p = p->next) if (p->pack) p->var = old[i++];
    }
    return s;
}

/* [n] and (parameters) after a name */
static Type *suffix(Type *t, CxDecl *d, int abstract, int first)
{
    if (perr) return t;
    Token *tk = cur();
    if (peek() == TOK_LBRACK && !at_std_attr()) {
        long long n = 0;
        int sized = 0;
        Type *dep = 0;
        P++;
        if (cx_pat_bound(&dep, &n)) sized = 1;
        else if (peek() != TOK_RBRACK) {
            int sg = cx_nogt;
            cx_nogt = 0;
            n = cx_const_int(cur(), 0);
            cx_nogt = sg;
            sized = 1;
            if (perr) return t;
            if (n < 0) { cx_err(tk, "the size of an array is negative"); return t; }
            if (n > 0x7FFFFFFF) { cx_err(tk, "the size of an array is too large"); return t; }
        }
        expect(TOK_RBRACK, "]");
        t = suffix(t, d, abstract, 0);
        if (perr) return t;
        if (t->kind == T_func || t->kind == T_void || cx_is_ref(t)) { cx_err(tk, "an array of elements of type '%t'", t); return t; }
        if (t->cx == CX_AUTO || t->cx == CX_DAUTO) { cx_err(tk, "an array of 'auto'"); return t; }
        if (t->kind == T_array && !t->arr_len) { cx_err(tk, "an array of elements of unknown size"); return t; }
        if (cx_is_class(t) && cx_class_of(t)->is_abstract) { cx_err(tk, "an array of the abstract type '%t'", t); return t; }
        if (n && cx_complete(t) && (unsigned long long)n * cx_sizeof(t) > 0x7FFFFFFFULL) { cx_err(tk, "the array is too large"); return t; }
        Type *a = array_of(t, (uint32_t)n);
        if (dep) { a->cs = (CxSym *)(void *)dep; return a; }
        if (sized && !n) a->align = 1;          /* int a[0]: complete, unlike int a[] */
        return a;
    }
    if (peek() == TOK_LPAR && (abstract || d->nm.kind == NM_CTOR || d->nm.kind == NM_DTOR || d->nm.kind == NM_CONV || d->nm.kind == NM_OPER ||
                               (cx_real_scope()->kind == SC_CLASS && !d->nm.scope) || cx_scan_params())) {
        CxDecl pd, *q = first ? d : &pd;
        Node *chain;
        int variadic, fq = 0, noex = 0, toknoex = 0, tr = 0;        /* noex: 1 noexcept, -1 noexcept(false), 0 not said */
        CxScope *sv = cx_scope;
        Type *stt = cx_this_type;
        P++;
        cx_parse_params(q, &chain, &variadic);
        if (perr) return t;
        for (;;) {
            if (accept(TOK_CONST)) fq |= FQ_CONST;
            else if (accept(TOK_VOLATILE)) fq |= FQ_VOLATILE;
            else break;
        }
        if (accept(TOK_AMP)) fq |= FQ_LREF;
        else if (accept(TOK_LAND)) fq |= FQ_RREF;
        if (first && cx_cls && (cx_real_scope()->kind == SC_CLASS || d->nm.cls)) cx_this_type = cx_addcv(cx_cls->type, (fq & FQ_CONST ? 1 : 0) | (fq & FQ_VOLATILE ? 2 : 0));
        if (peek() == TOK_NOEXCEPT) {
            P++;
            noex = 1;
            if (peek() == TOK_LPAR) {
                if (peek_at(1) == TOK_TRUE && peek_at(2) == TOK_RPAR) P += 3;
                else if (peek_at(1) == TOK_FALSE && peek_at(2) == TOK_RPAR) { P += 3; noex = -1; }
                else if (cx_pat) { cx_skip_balanced(); noex = 0; }
                else if (first && ((cx_scope->kind == SC_CLASS && cx_cls && cx_cls->defining) || (cx_scope->kind == SC_TMPL && !cx_expl))) { noex = 0; toknoex = P + 1; cx_skip_balanced(); }
                else {
                    P++;
                    cx_scope = cx_param_scope(q);
                    noex = cx_const_int(cur(), 0) != 0 ? 1 : -1;
                    cx_scope = sv;
                    expect(TOK_RPAR, ")");
                }
            }
        } else if (peek() == TOK_THROW && peek_at(1) == TOK_LPAR) {
            if (peek_at(2) != TOK_RPAR) { cx_err(cur(), "ISO C++17 does not allow dynamic exception specifications"); return t; }
            P += 3;
            noex = 1;
        }
        if (perr) return t;
        while (peek() == TOK_ATTRIBUTE || at_std_attr()) { CxSpec at; cx_clear_spec(&at); cx_attrs(&at); if (perr) return t; if (at.noreturn) d->noreturn = 1; if (at.attr.weak || at.attr.section || at.attr.alias || at.attr.used || at.attr.vis) d->at = at.attr; }
        if (peek() == TOK_ARROW) {
            Token *at = cur();
            P++;
            if (t->cx != CX_AUTO || t->is_const) { cx_err(at, "a trailing return type needs the return type 'auto'"); return t; }
            cx_scope = cx_param_scope(q);
            t = cx_type_id();
            cx_scope = sv;
            tr = 1;
        }
        cx_this_type = stt;
        if (perr) return t;
        if (first) {
            d->is_func = 1; d->noex = noex; d->toknoex = toknoex; d->trailing = tr;
            while (cx_real_scope()->kind == SC_CLASS && peek() == TOK_IDENT && (cur()->text == cx_n_override || cur()->text == cx_n_final)) {
                if (d->nm.scope) { cx_err(cur(), "'%s' outside the class", cur()->text); return t; }
                d->virt |= cur()->text == cx_n_final ? SF_FINAL : SF_OVERRIDE;
                P++;
            }
        }
        if (first && peek() == TOK_REQUIRES) { P++; d->tokreq = P; P = cx_skip_requires(P); d->reqend = P; }
        if (peek() == TOK_LPAR || peek() == TOK_LBRACK) { cx_err(cur(), "a function cannot return a function or an array"); return t; }
        if (t->kind == T_func || t->kind == T_array) { cx_err(tk, "a function cannot return a function or an array"); return t; }
        return cx_func_type(t, chain, variadic, fq | (noex > 0 ? FQ_NOEXCEPT : 0));
    }
    return t;
}

/* at '(' in a declarator: the parentheses only group */
static int nested(int abstract)
{
    int p = P, r = 0;
    TokenKind k = peek_at(1);
    if (abstract == 0) return 1;
    if (k == TOK_STAR || k == TOK_AMP || k == TOK_LAND || (k == TOK_LBRACK && peek_at(2) != TOK_LBRACK)) return 1;
    P++;
    if (k == TOK_LPAR) r = nested(abstract);
    else if (k == TOK_IDENT || k == TOK_COLCOL) r = at_memptr() || (abstract == 2 && !cx_is_specifier(P));
    P = p;
    return r;
}

/* the pointer operators at P: * & && C::*, each with its const and volatile */
Type *cx_ptr_ops(Type *t)
{
    for (;;) {
        Token *tk = cur();
        TokenKind k = peek();
        if (perr) return t;
        if (k == TOK_STAR || k == TOK_AMP || k == TOK_LAND) {
            P++;
            if (!t) { cx_err(tk, "a declaration needs a type"); return ty_int; }
            if (t->kind == T_func && (t->fq & (FQ_CONST | FQ_VOLATILE | FQ_LREF | FQ_RREF))) { cx_err(tk, "a pointer or reference to a function type with a cv- or ref-qualifier"); return t; }
            if (k == TOK_STAR) {
                if (cx_is_ref(t)) { cx_err(tk, "a pointer to a reference"); return t; }
                t = ptr_to(t);
            } else {
                if (t->kind == T_void) { cx_err(tk, "a reference to 'void'"); return t; }
                if (cx_is_ref(t) && P > 1 && (T[P - 2].kind == TOK_AMP || T[P - 2].kind == TOK_LAND)) { cx_err(tk, "a reference to a reference"); return t; }
                t = cx_ref(t, k == TOK_LAND);
            }
        } else if (at_memptr()) {
            Type *c = memptr_op();
            if (perr) return t;
            if (!t) { cx_err(tk, "a declaration needs a type"); return ty_int; }
            if (cx_is_ref(t) || t->kind == T_void) { cx_err(tk, "a pointer to a member of type '%t'", t); return t; }
            t = cx_memptr(c, t);
        } else break;
        for (;;) {
            if (accept(TOK_CONST)) t = cx_addcv(t, 1);
            else if (accept(TOK_VOLATILE)) t = cx_addcv(t, 2);
            else if (accept(TOK_RESTRICT)) continue;
            else if (peek() == TOK_ATTRIBUTE || at_std_attr()) { cx_attrs(0); if (perr) return t; }
            else break;
        }
    }
    return t;
}

static Type *decl_rec(Type *t, CxDecl *d, int abstract)
{
    t = cx_ptr_ops(t);
    if (perr) return t;
    if (peek() == TOK_ELLIPSIS && peek_at(1) == TOK_IDENT && cx_pat && P != exp_stop) { P++; d->pack = 1; }
    TokenKind k = peek();
    if (k == TOK_LPAR && nested(abstract)) {
        int open = P, close = cx_match[P];
        CxDecl o;
        if (!close) { cx_err(cur(), "expected ')'"); return t; }
        o = *d;
        P = close + 1;
        o.nm.kind = NM_ID;
        if (t) t = suffix(t, &o, abstract, 1);
        else if (peek() == TOK_LPAR || peek() == TOK_LBRACK) { cx_err(cur(), "a declaration needs a type"); return ty_int; }
        if (perr) return t;
        int after = P;
        P = open + 1;
        Type *in = t;
        t = decl_rec(in, d, abstract);
        if (perr) return t;
        if (P != close) { cx_err(cur(), "expected ')', got '%k'", cur()); return t; }
        P = after;
        if (t == in) {
            d->params = o.params; d->packs = o.packs; d->nparams = o.nparams; d->is_func = o.is_func; d->toknoex = o.toknoex; d->noex = o.noex; d->trailing = o.trailing;
            d->parens = 1;
        }
        return t;
    }
    if (abstract != 1 && (k == TOK_IDENT || k == TOK_COLCOL || k == TOK_OPERATOR || k == TOK_TILDE)) {
        if (!cx_parse_name(&d->nm, PN_DECL)) return t;
        CxName *n = &d->nm;
        if (!t && n->kind == NM_ID && !n->scope && cx_cls && cx_real_scope() == cx_cls->scope && n->name == cx_cls->sym->name) n->kind = NM_CTOR;
        if (n->kind == NM_DTOR && !n->scope && cx_cls && cx_scope == cx_cls->scope && (!cx_class_of(n->type) || cx_class_of(n->type) != cx_cls))
            { cx_err(n->tok, "the destructor of another class"); return t; }
        if (peek() == TOK_LT && !n->tmpl && (n->kind == NM_ID || n->kind == NM_OPER || n->kind == NM_CTOR)) { cx_decl_targs(n); if (perr) return t; }
        if (n->scope) {
            /* what follows is looked up in the scope named */
            if (cx_out_names) {
                CxScope *o = cx_new_scope(SC_TMPL, n->scope, 0);
                o->tab = cx_out_names->tab; o->cap = cx_out_names->cap; o->n = cx_out_names->n; o->packs = cx_out_names->packs;
                cx_scope = o;
            } else cx_scope = n->scope;
            if (n->cls) cx_cls = n->cls;
        }
        if (n->kind == NM_CTOR || n->kind == NM_DTOR) { if (t) { cx_err(n->tok, "a return type on a %s", n->kind == NM_CTOR ? "constructor" : "destructor"); return t; } t = ty_void; }
        else if (n->kind == NM_CONV) { if (t) { cx_err(n->tok, "a return type on a conversion function"); return t; } t = n->type; }
        else if (!t) {
            if (n->kind == NM_ID && peek() != TOK_LPAR) cx_err(n->tok, "'%s' does not name a type", n->name);
            else cx_err(n->tok, "'%s' is declared without a type", n->name);
            return ty_int;
        }
        if (peek() == TOK_ATTRIBUTE || at_std_attr()) {
            CxSpec at;
            cx_clear_spec(&at);
            if (at_std_attr()) cx_attrs(&at);
            if (at.attr.aligned) d->at.aligned = at.attr.aligned;
        }
    } else if (!t) { cx_err(cur(), "expected a declaration, got '%k'", cur()); return ty_int; }
    else if (abstract == 0) { cx_err(cur(), "expected a name, got '%k'", cur()); return t; }
    return suffix(t, d, abstract, 1);
}

Type *cx_declarator(Type *t, CxDecl *d, int abstract)
{
    d->nm.kind = NM_NONE; d->nm.name = 0; d->nm.tok = cur(); d->nm.op = 0; d->nm.type = 0; d->nm.scope = 0; d->nm.global = 0;
    d->nm.cls = 0; d->nm.tmpl = 0; d->nm.targs = 0; d->nm.spec = 0;
    d->params = 0; d->packs = 0; d->nparams = 0; d->is_func = 0; d->toknoex = 0; d->noex = 0; d->virt = 0; d->trailing = 0; d->tokreq = 0;
    d->parens = 0; d->pack = 0; d->noreturn = 0;
    attr_clear(&d->at);
    if (t && t->cx == CX_AUTO && t->cs) {
        /* X x(1): only as it is */
        Type *r = decl_rec(t, d, abstract);
        if (!perr && !(r->cx == CX_AUTO && r->cs)) { cx_err(d->nm.tok, "the template '%s' without its arguments", t->cs->name); return ty_int; }
        return r;
    }
    return decl_rec(t, d, abstract);
}

Type *cx_type_id(void)
{
    CxSpec s;
    CxDecl d;
    Token *t = cur();
    if (!cx_specs(&s, SPW_TYPE) || !s.type) { cx_err(t, t->kind == TOK_IDENT ? "'%k' does not name a type" : "expected a type, got '%k'", t); return ty_int; }
    return cx_declarator(s.type, &d, 1);
}

/* ------------------------------------------------------------------ */
/* constant expressions */
long long cx_const_int(Token *t, Type **ty)
{
    long long v = 0;
    int sc = cx_constctx;
    cx_constctx = 1;
    Node *n = cx_cond();
    cx_constctx = sc;
    if (perr) return 0;
    n = cx_rvalue(n);
    if (perr) return 0;
    if (cx_is_class(n->type)) {
        /* a class with one conversion to an integral type */
        CxClass *c = cx_class_of(n->type);
        Type *to = 0;
        for (int i = 0; i < c->convs.n; i++) {
            CxSym *f = cx_strip_using(c->convs.v[i]);
            Type *r = cx_bare(f->type->fret);
            if (!(f->fl & SF_EXPLICIT) && (cx_is_int(r) || cx_is_enum(r))) to = r;
        }
        if (to) n = cx_convert(n, to, 0, t);
        if (perr) return 0;
    }
    if (!cx_is_int(n->type) && (!cx_is_enum(n->type) || cx_is_scoped(n->type))) { cx_err(t, "an integral constant expression is needed, not one of type '%t'", n->type); return 0; }
    if (!cx_eval_int(n, &v)) {
        const char *why = cx_eval_why();
        if (why) cx_err(t, "the expression is not a constant expression: %s", why);
        else cx_err(t, "the expression is not a constant expression");
        return 0;
    }
    if (ty) *ty = n->type;
    return v;
}

int cx_static_assert(void)
{
    Token *t = cur();
    if (!accept(TOK_STATIC_ASSERT)) return 0;
    expect(TOK_LPAR, "(");
    if (perr) return 1;
    long long v = 0;
    int sc = cx_constctx;
    cx_constctx = 1;
    Node *n = cx_cond();
    if (!perr) n = cx_to_bool(n, t);
    cx_constctx = sc;
    if (perr) return 1;
    if (!cx_eval_int(n, &v)) {
        const char *why = cx_eval_why();
        cx_err(t, why ? "the condition of static_assert is not a constant expression: %s" : "the condition of static_assert is not a constant expression", why);
        return 1;
    }
    const char *msg = 0;
    if (accept(TOK_COMMA)) {
        char b[1024];
        uint32_t bn = 0;
        while (peek() == TOK_STRLIT) {
            Token *s = cur();
            for (uint32_t i = 0; i < s->slen && bn < sizeof b; i++) b[bn++] = s->sval[i];
            P++;
        }
        msg = p_dupn(b, bn);
        if (peek() != TOK_RPAR) { cx_err(cur(), "expected a string literal"); return 1; }
    }
    expect(TOK_RPAR, ")");
    expect(TOK_SEMI, ";");
    if (!perr && !v) cx_err(t, msg ? "static assertion failed: %s" : "static assertion failed", msg);
    return 1;
}

/* ------------------------------------------------------------------ */
/* enum */
Type *cx_enum_spec(CxSpec *s)
{
    Token *t = cur(), *nt = 0;
    int scoped = 0;
    CxSym *e = 0;
    P++;
    if (accept(TOK_CLASS) || accept(TOK_STRUCT)) scoped = 1;
    cx_attrs(0);
    CxName n;
    n.scope = 0; n.name = 0;
    if (peek() == TOK_IDENT || peek() == TOK_COLCOL) {
        nt = cur();
        if (!cx_parse_name(&n, 0)) return ty_int;
        if (n.kind != NM_ID) { cx_err(nt, "expected the name of an enumeration"); return ty_int; }
    }
    if (scoped && !nt) { cx_err(t, "a scoped enumeration needs a name"); return ty_int; }
    Type *under = 0;
    int colon = 0;
    if (peek() == TOK_COLON && !(cx_scope->kind == SC_CLASS && nt && peek_at(1) != TOK_IDENT && !cx_is_specifier(P + 1))) {
        CxSpec us;
        P++;
        Token *ut = cur();
        if (!cx_specs(&us, SPW_TYPE) || !us.type) { cx_err(ut, "expected the underlying type"); return ty_int; }
        under = cx_setcv(us.type, 0);
        if (cx_is_enum(under)) under = cx_enum_under(under);
        if (!cx_is_int(under)) { cx_err(ut, "the underlying type must be an integral type"); return ty_int; }
        colon = 1;
    }
    if (peek() == TOK_LBRACE || (peek() == TOK_SEMI && (colon || scoped))) {
        /* a definition, or an opaque declaration */
        CxScope *in = n.scope ? cx_qual_home(n.scope, n.name, 0, cx_scope, nt) : cx_scope;
        if (!in) return ty_int;
        int def = peek() == TOK_LBRACE;
        CxBind *b = n.name ? cx_find_here(in, n.name) : 0;
        CxSym *o = b ? (b->tag ? b->tag : b->sym) : 0;
        if (o && o->kind == CS_ENUM) {
            e = o;
            if (def && (e->val & 4)) { cx_err(nt, "redefinition of 'enum %s'", n.name); return ty_int; }
            if ((e->val & 1) != scoped) { cx_err(nt, "'%s' was declared as %s enumeration", n.name, scoped ? "an unscoped" : "a scoped"); return ty_int; }
            Type *was = e->val & 2 ? e->type->ptr_to : 0;
            if (!under && scoped) under = ty_int;
            if (!was != !under || (was && !cx_same(was, under))) { cx_err(nt, "'%s' was declared with another underlying type", n.name); return ty_int; }
        } else {
            if (n.scope) { cx_err(nt, "'%s' was not declared in this scope", n.name); return ty_int; }
            e = cx_new_sym(CS_ENUM, n.name, 0, nt ? nt : t);
            e->scope = in;
            e->access = in->kind == SC_CLASS ? (uint8_t)cx_access : 0;
            e->infn = cx_f ? cx_f->fn : 0;
            if (!under && scoped) under = ty_int;
            Type *ty = mktype(under ? under->kind : T_uint, under ? cc64_size(under) : 4, under ? cc64_size(under) : 4, under ? !cx_unsigned(under) : 0);
            ty->is_enum = 1;
            ty->cs = e;
            ty->ptr_to = under ? under : ty_uint;
            if (under && under->is_bool) ty->is_bool = 1;
            e->type = ty;
            e->val = (scoped ? 1 : 0) | (under ? 2 : 0);
            e->members = cx_new_scope(SC_ENUM, in, e);
            if (n.name) cx_add(in, e, nt);
            else e->disc = in->nunnamed++;
            if (perr) return ty_int;
        }
        s->defines = 1;
        if (!def) return e->type;
        P++;
        /* the enumerators: until the '}' their type is that of their value */
        long long v = -1;
        Type *vt = under ? under : ty_int;
        CxSym *all = 0, *tail = 0;
        int first = 1, neg = 0;
        unsigned long long mx = 0;
        CxScope *sv = cx_scope;
        cx_scope = e->members;
        while (!perr && peek() == TOK_IDENT) {
            Token *et = cur();
            P++;
            cx_attrs(0);
            if (accept(TOK_ASSIGN)) {
                Type *it = 0;
                v = cx_const_int(cur(), &it);
                if (perr) return ty_int;
                if (cx_is_enum(it)) it = cx_enum_under(it);
                if (!under) vt = it->is_bool ? ty_int : cx_setcv(it, 0);
                else {
                    if (trunc_to(v, under) != v || (cx_unsigned(under) != cx_unsigned(it) && v < 0)) { cx_err(et, "the value of '%s' does not fit the underlying type", et->text); return ty_int; }
                }
            } else if (!first) {
                unsigned long long u = (unsigned long long)v + 1;
                if (under) { if (trunc_to((long long)u, under) != (long long)u || (!cx_unsigned(under) && v == 0x7FFFFFFFFFFFFFFFLL)) { cx_err(et, "the value of '%s' does not fit the underlying type", et->text); return ty_int; } }
                else if (cx_unsigned(vt)) {
                    if (cc64_size(vt) < 8 && u > (cc64_size(vt) == 4 ? 0xFFFFFFFFULL : cc64_size(vt) == 2 ? 0xFFFFULL : 0xFFULL)) vt = cc64_size(vt) == 4 ? ty_ulong : ty_int;
                    else if (u == 0) { cx_err(et, "the value of '%s' is too large", et->text); return ty_int; }
                } else {
                    long long lim = cc64_size(vt) == 1 ? 127 : cc64_size(vt) == 2 ? 32767 : cc64_size(vt) == 4 ? 0x7FFFFFFFLL : 0x7FFFFFFFFFFFFFFFLL;
                    if (v == lim) vt = cc64_size(vt) < 4 ? ty_int : cc64_size(vt) == 4 ? ty_uint : ty_ulong;
                    if (v == lim && lim == 0x7FFFFFFFLL) vt = ty_uint;
                }
                v = (long long)u;
            } else v = 0;
            first = 0;
            CxSym *c = cx_new_sym(CS_ENUMC, et->text, vt, et);
            c->val = v;
            c->access = e->access;
            c->under = e;
            cx_add(e->members, c, et);
            if (!scoped) {
                CxBind *sb = cx_find_here(e->scope, et->text);
                if (sb && sb->sym && !is_tag(sb->sym)) { cx_err(et, "redeclaration of '%s'", et->text); return ty_int; }
                c->scope = e->scope;
                cx_add(e->scope, c, et);
            }
            if (perr) return ty_int;
            if (v < 0 && !cx_unsigned(vt)) { unsigned long long m = ~(unsigned long long)v; neg = 1; if (m > mx) mx = m; if (m > 0x7FFFFFFFULL) neg = 2; }
            else if ((unsigned long long)v > mx) mx = (unsigned long long)v;
            c->mnext = 0;
            if (tail) tail->mnext = c; else all = c;
            tail = c;
            if (!accept(TOK_COMMA)) break;
        }
        cx_scope = sv;
        expect(TOK_RBRACE, "}");
        if (perr) return ty_int;
        Type *ty = e->type;
        if (!(e->val & 2)) {
            /* the smallest of unsigned int, int, unsigned long, long that holds them all (as g++) */
            Type *u = neg ? (neg == 2 || mx > 0x7FFFFFFFULL ? ty_long : ty_int) : mx > 0xFFFFFFFFULL ? ty_ulong : ty_uint;
            ty->kind = u->kind; ty->size = u->size; ty->align = u->align; ty->is_signed = u->is_signed;
            ty->ptr_to = u;
            e->prom = mx <= 0x7FFFFFFFULL && neg != 2 ? ty_int : !neg && mx <= 0xFFFFFFFFULL ? ty_uint : mx <= 0x7FFFFFFFFFFFFFFFULL ? ty_long : ty_ulong;
        }
        e->val |= 4;
        for (CxSym *c = all; c; c = c->mnext) c->type = ty;
        return ty;
    }
    /* enum E: a name for one declared before */
    if (!nt) { cx_err(cur(), "expected '{', got '%k'", cur()); return ty_int; }
    CxLook lk;
    int ok = n.scope ? cx_lookup_in(n.scope, n.name, &lk, 1) : cx_lookup(n.name, &lk, 1);
    if (ok && cx_look_amb(&lk, n.name, nt)) return ty_int;
    Type *ty = ok ? cx_sym_type(lk.sym) : 0;
    if (!ty || !cx_is_enum(ty)) { cx_err(nt, "'%s' is not an enumeration declared here", n.name); return ty_int; }
    if (lk.in) cx_check_access(lk.sym, lk.in, 0, nt);
    s->elab = cx_strip_using(lk.sym);
    return ty;
}
