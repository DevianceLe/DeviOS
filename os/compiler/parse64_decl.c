/* parse64_decl.c -- C declarations: specifiers, declarators, structs, unions and enums with their layout, and
 * the note about it (.note.dvlayout). */
#include "parse64_int.h"

/* ------------------------------------------------------------------ */
/* declaration specifiers */

static int is_qual_ident(Token *t)
{
    return t->kind == TOK_IDENT && (p_streq(t->text, "restrict") || p_streq(t->text, "__restrict") ||
           p_streq(t->text, "__restrict__") || p_streq(t->text, "__extension__") ||
           p_streq(t->text, "_Noreturn") ||
           (p_streq(t->text, "_Atomic") && t[1].kind != TOK_LPAR));   /* (cc-hosted) the qualifier: taken, not atomic */
}

int is_type_start(Token *t)
{
    if (cc_cxx) return cx_c_is_type();
    switch (t->kind) {
    case TOK_VOID: case TOK_CHAR: case TOK_INT: case TOK_SIGNED: case TOK_UNSIGNED:
    case TOK_SHORT: case TOK_LONG: case TOK_STATIC: case TOK_INLINE: case TOK_CONST:
    case TOK_VOLATILE: case TOK_STRUCT: case TOK_UNION: case TOK_TYPEDEF: case TOK_ENUM:
    case TOK_EXTERN: case TOK_ATTRIBUTE:
        return 1;
    case TOK_IDENT:
        if (is_qual_ident(t)) return 1;
        if (p_streq(t->text, "_Bool") || p_streq(t->text, "float") || p_streq(t->text, "double") ||
            p_streq(t->text, "__int128") || p_streq(t->text, "_Complex") || p_streq(t->text, "__typeof__") ||
            p_streq(t->text, "typeof") || p_streq(t->text, "_Alignas") || p_streq(t->text, "_Atomic") ||
            p_streq(t->text, "auto") || p_streq(t->text, "register") || p_streq(t->text, "_Thread_local") ||
            p_streq(t->text, "__thread"))
            return 1;
        return typedef_sym(t) != 0;
    default:
        return 0;
    }
}

static Type *struct_spec(int is_union);
static Type *enum_spec(void);

/* _Static_assert ( constant-expression [, "message"] ) ;  -- 1 if one was parsed */
int static_assert_decl(void)
{
    Token *t = cur();
    if (t->kind != TOK_IDENT || !(p_streq(t->text, "_Static_assert") || p_streq(t->text, "static_assert"))) return 0;
    P++;
    expect(TOK_LPAR, "(");
    if (perr) return 1;
    long long v = const_expr();
    const char *msg = "static assertion failed";
    if (accept(TOK_COMMA)) {
        if (peek() != TOK_STRLIT) { err_tok(cur(), "expected a string in _Static_assert", 0, 0); return 1; }
        msg = p_dupn(cur()->sval, cur()->slen);
        P++;
    }
    expect(TOK_RPAR, ")");
    expect(TOK_SEMI, ";");
    if (!perr && !v) err_tok(t, "static assertion failed: \"", msg, "\"");
    return 1;
}

Type *declspec(DeclSpec *ds)
{
    int nvoid = 0, nchar = 0, nshort = 0, nint = 0, nlong = 0, nsigned = 0, nunsigned = 0, n128 = 0;
    int c = 0, v = 0;
    Token *fp_tok = 0;
    Type *other = 0;
    Token *start = cur();
    ds->is_typedef = 0; ds->is_static = 0; ds->is_extern = 0; ds->is_inline = 0;
    ds->is_thread = 0;
    attr_clear(&ds->attr);
    for (;;) {
        Token *t = cur();
        TokenKind k = peek();
        if (k == TOK_TYPEDEF) { ds->is_typedef = 1; P++; }
        else if (k == TOK_STATIC) { ds->is_static = 1; P++; }
        else if (k == TOK_EXTERN) { ds->is_extern = 1; P++; }
        else if (k == TOK_INLINE) { ds->is_inline = 1; P++; }
        else if (k == TOK_CONST) { c = 1; P++; }
        else if (k == TOK_VOLATILE) { v = 1; P++; }
        else if (k == TOK_ATTRIBUTE) attributes(&ds->attr);
        else if (k == TOK_VOID) { nvoid++; P++; }
        else if (k == TOK_CHAR) { nchar++; P++; }
        else if (k == TOK_SHORT) { nshort++; P++; }
        else if (k == TOK_INT) { nint++; P++; }
        else if (k == TOK_LONG) { nlong++; P++; }
        else if (k == TOK_SIGNED) { nsigned++; P++; }
        else if (k == TOK_UNSIGNED) { nunsigned++; P++; }
        else if (k == TOK_STRUCT || k == TOK_UNION) {
            if (other) { err_tok(t, "two types in one declaration", 0, 0); return ty_int; }
            other = struct_spec(k == TOK_UNION);
        } else if (k == TOK_ENUM) {
            if (other) { err_tok(t, "two types in one declaration", 0, 0); return ty_int; }
            other = enum_spec();
        } else if (k == TOK_IDENT && is_qual_ident(t)) {
            P++;
        } else if (k == TOK_IDENT && p_streq(t->text, "_Atomic")) {
            /* (cc-hosted) _Atomic(TYPE): TYPE (<stdatomic.h>'s functions are what makes it atomic) */
            if (other) { err_tok(t, "two types in one declaration", 0, 0); return ty_int; }
            P++;
            expect(TOK_LPAR, "(");
            if (perr) return ty_int;
            other = type_name();
            expect(TOK_RPAR, ")");
            if (perr) return ty_int;
        } else if (k == TOK_IDENT && (p_streq(t->text, "auto") || p_streq(t->text, "register"))) {
            P++;
        } else if (k == TOK_IDENT && (p_streq(t->text, "_Thread_local") || p_streq(t->text, "__thread"))) {
            ds->is_thread = 1;                    /* local-exec TLS */
            P++;
        } else if (k == TOK_IDENT && p_streq(t->text, "_Bool")) {
            if (other) { err_tok(t, "two types in one declaration", 0, 0); return ty_int; }
            other = ty_bool;
            P++;
        } else if (k == TOK_IDENT && p_streq(t->text, "__int128")) {
            n128++;
            P++;
        } else if (k == TOK_IDENT && (p_streq(t->text, "typeof") || p_streq(t->text, "__typeof__") ||
                                      p_streq(t->text, "__typeof"))) {
            if (other) { err_tok(t, "two types in one declaration", 0, 0); return ty_int; }
            P++;
            expect(TOK_LPAR, "(");
            if (perr) return ty_int;
            if (is_type_start(cur())) other = type_name();
            else {
                Node *e = expr();
                if (perr) return ty_int;
                other = e->type;
            }
            expect(TOK_RPAR, ")");
        } else if (k == TOK_IDENT && p_streq(t->text, "_Alignas")) {
            P++;
            expect(TOK_LPAR, "(");
            if (perr) return ty_int;
            long long al;
            if (is_type_start(cur())) al = cc64_align(type_name());
            else al = const_expr();
            expect(TOK_RPAR, ")");
            if (al > (long long)ds->attr.aligned) ds->attr.aligned = (uint32_t)al;
        } else if (k == TOK_IDENT && (p_streq(t->text, "float") || p_streq(t->text, "double"))) {
            /* declarations only (glibc's headers on the PC); values are errors */
            if (other) { err_tok(t, "two types in one declaration", 0, 0); return ty_int; }
            other = t->text[0] == 'f' ? ty_float : ty_double;
            fp_tok = t;
            P++;
        } else if (k == TOK_IDENT && p_streq(t->text, "_Complex")) {
            err_tok(t, "floating point is not supported ('", t->text, "')");
            return ty_int;
        } else if (k == TOK_IDENT && !other && !nvoid && !nchar && !nshort && !nint && !nlong &&
                   !nsigned && !nunsigned && typedef_sym(t)) {
            other = typedef_sym(t)->type;
            if (cc_debug >= 2) dw_typedef(typedef_sym(t));        /* (cc-dwarf) gdb knows the name */
            P++;
        } else if (k == TOK_IDENT && is_type_start(t) && !typedef_sym(t)) {
            err_tok(t, "unsupported type '", t->text, "'");
            return ty_int;
        } else break;
        if (perr) return ty_int;
    }
    Type *ty;
    if (fp_tok && other == ty_double && nlong == 1 && !nvoid && !nchar && !nshort && !nint && !nsigned && !nunsigned && !n128) {
        other = ty_ldouble;
        nlong = 0;
    }
    if (other) {
        if (nvoid || nchar || nshort || nint || nlong || nsigned || nunsigned || n128)
            { err_tok(start, "invalid combination of type specifiers", 0, 0); return ty_int; }
        ty = other;
    } else if (n128) {
        if (nvoid || nchar || nshort || nint || nlong || n128 > 1)
            { err_tok(start, "invalid combination of type specifiers", 0, 0); return ty_int; }
        ty = nunsigned ? ty_u128 : ty_i128;
    } else if (nvoid) {
        ty = ty_void;
    } else if (nchar) {
        ty = nunsigned ? ty_uchar : nsigned ? ty_schar : ty_char;
    } else if (nshort) {
        ty = nunsigned ? ty_ushort : ty_short;
    } else if (nlong) {
        ty = nunsigned ? ty_ulong : ty_long;
    } else if (nint || nsigned || nunsigned) {
        ty = nunsigned ? ty_uint : ty_int;
    } else {
        err_tok(start, "expected a type", 0, 0);
        return ty_int;
    }
    return qualify(ty, c, v);
}

/* ------------------------------------------------------------------ */
/* declarators */

static int is_nested_declarator(void)
{
    if (peek() != TOK_LPAR) return 0;
    Token *n = &T[P + 1 < NT ? P + 1 : NT - 1];
    if (n->kind == TOK_STAR || n->kind == TOK_LPAR || n->kind == TOK_LBRACK || n->kind == TOK_ATTRIBUTE) return 1;
    if (n->kind == TOK_IDENT && !typedef_sym(n) && !is_qual_ident(n)) return 1;
    return 0;
}

/* variable length arrays: the size of a block-scope array need not be
 * constant; in a parameter list a size that is not constant is skipped (the array
 * becomes a pointer).  The VLA helpers are below, after the expression parser. */
int in_params;                  /* parsing a parameter list */
static int vla_nskip;                  /* parameter array sizes skipped so far */
static Type *vla_skipped;              /* the array type of the last one */

static Node *param_list(Type *fty)
{
    /* after '(' */
    Node *head = 0, *tail = 0;
    if (accept(TOK_RPAR)) { fty->fproto = 0; return 0; }
    fty->fproto = 1;
    if (peek() == TOK_VOID && peek_at(1) == TOK_RPAR) { P += 2; return 0; }
    for (;;) {
        if (accept(TOK_ELLIPSIS)) { fty->fvariadic = 1; break; }
        Token *t = cur();
        if (!is_type_start(t)) { err_tok(t, "expected a parameter type, got '", tok_spell(t), "'"); return head; }
        DeclSpec ds;
        Type *bt = declspec(&ds);
        Token *nm = 0;
        int nskip = vla_nskip;
        in_params++;
        Type *pt = declarator(bt, &nm);
        in_params--;
        /* a skipped (not constant) size may only be the one the array decays from */
        if (vla_nskip != nskip && (vla_nskip - nskip > 1 || pt != vla_skipped))
            { err_tok(t, "variably modified parameter types other than a[n] are not supported", 0, 0); return head; }
        attributes(&ds.attr);
        if (pt->kind == T_array) pt = ptr_to(pt->elem);
        else if (pt->kind == T_func) pt = ptr_to(pt);
        Node *pn = mk(N_param, nm ? nm : t);
        pn->name = nm ? nm->text : 0;
        pn->type = pt;
        if (tail) tail->next = pn; else head = pn;
        tail = pn;
        if (perr || !accept(TOK_COMMA)) break;
    }
    expect(TOK_RPAR, ")");
    return head;
}

/* in a parameter list: does the array size up to the matching ']' look constant (no
 * object or parameter names in it)? */
static int brack_const(void)
{
    int d = 0;
    for (int i = P; i < NT; i++) {
        TokenKind k = T[i].kind;
        if (k == TOK_LBRACK || k == TOK_LPAR || k == TOK_LBRACE) d++;
        else if (k == TOK_RBRACK || k == TOK_RPAR || k == TOK_RBRACE) { if (!d) return 1; d--; }
        else if (k == TOK_EOF) return 1;
        else if (k == TOK_IDENT && i > 0) {
            TokenKind pk = T[i - 1].kind;
            if (pk == TOK_DOT || pk == TOK_ARROW || pk == TOK_STRUCT || pk == TOK_UNION || pk == TOK_ENUM) continue;
            if (p_prefix(T[i].text, "__builtin_")) continue;
            Ent *e = lookup(T[i].text, 0);
            if (!e || !e->sym || (e->sym->kind != SK_ENUMC && e->sym->kind != SK_TYPEDEF)) return 0;
        }
    }
    return 1;
}

/* skip to the ']' that closes the array size */
static void skip_brack(void)
{
    int d = 0;
    while (peek() != TOK_EOF) {
        TokenKind k = peek();
        if (k == TOK_LBRACK || k == TOK_LPAR || k == TOK_LBRACE) d++;
        else if (k == TOK_RBRACK || k == TOK_RPAR || k == TOK_RBRACE) { if (!d) return; d--; }
        P++;
    }
}

static Type *type_suffix(Type *ty)
{
    if (accept(TOK_LPAR)) {
        Type *f = mktype(T_func, 1, 1, 0);
        f->fret = ty;
        f->fparams = param_list(f);
        if (ty->kind == T_func || ty->kind == T_array)
            err_tok(cur(), "a function cannot return a function or an array", 0, 0);
        return f;
    }
    if (accept(TOK_LBRACK)) {
        Token *bt = cur();
        uint32_t n = 0;
        Node *vlen = 0;
        int skipped = 0;
        /* a[static 10], a[const], argv[restrict] (parameters) */
        while (peek() == TOK_STATIC || peek() == TOK_CONST || peek() == TOK_VOLATILE ||
               (peek() == TOK_IDENT && is_qual_ident(cur()))) P++;
        if (peek() != TOK_RBRACK) {
            if (in_params && ((peek() == TOK_STAR && peek_at(1) == TOK_RBRACK) || !brack_const())) {
                skip_brack();                    /* a[n], a[*]: the pointer a decays to */
                skipped = 1;
            } else if (vla_block_scope()) {
                Node *e = conditional();
                long long v = 0;
                if (perr) return ty;
                if (!cc64_is_int(e->type)) { err_tok(bt, "size of array has non-integer type", 0, 0); return ty; }
                if (ceval(e, &v)) {
                    if (v < 0) err_tok(bt, "negative array size", 0, 0);
                    n = (uint32_t)v;
                } else vlen = e;
            } else {
                long long v = const_expr();
                if (v < 0) err_tok(cur(), "negative array size", 0, 0);
                n = (uint32_t)v;
            }
        }
        expect(TOK_RBRACK, "]");
        Type *inner = type_suffix(ty);
        if (perr) return ty;
        if (vlen || inner->vla) return vla_of(inner, vlen ? vlen : new_intlit(n, ty_ulong, bt), bt);
        Type *at = array_of(inner, n);
        if (skipped) { vla_nskip++; vla_skipped = at; }
        return at;
    }
    return ty;
}

static void ptr_quals(Type **ty)
{
    int c = 0, v = 0;
    for (;;) {
        if (accept(TOK_CONST)) c = 1;
        else if (accept(TOK_VOLATILE)) v = 1;
        else if (peek() == TOK_IDENT && is_qual_ident(cur())) P++;
        else if (peek() == TOK_ATTRIBUTE) { Attr a; attr_clear(&a); attributes(&a); }
        else break;
    }
    *ty = qualify(*ty, c, v);
}

Type *declarator(Type *ty, Token **name)
{
    while (accept(TOK_STAR)) {
        ty = ptr_to(ty);
        ptr_quals(&ty);
    }
    if (is_nested_declarator()) {
        P++;
        int start = P;
        Token *dn = 0;
        Type *dummy = mktype(T_int, 4, 4, 1);
        declarator(dummy, &dn);
        expect(TOK_RPAR, ")");
        ty = type_suffix(ty);
        int end = P;
        P = start;
        ty = declarator(ty, name);
        expect(TOK_RPAR, ")");
        P = end;
        return ty;
    }
    if (peek() == TOK_IDENT) { *name = cur(); P++; }
    return type_suffix(ty);
}

Type *type_name(void)
{
    if (cc_cxx) return cx_type_id();
    DeclSpec ds;
    Type *bt = declspec(&ds);
    Token *nm = 0;
    Type *t = declarator(bt, &nm);
    if (nm) err_tok(nm, "unexpected name '", nm->text, "' in a type name");
    return t;
}

/* ------------------------------------------------------------------ */
/* .note.dvlayout: every complete struct, union and
 * enum type the unit defines is recorded here as it is parsed (struct_spec,
 * enum_spec), with the first typedef name an untagged one gets
 * (dvl_typedef); cc64_layout_note() at the end of this file writes the text.
 * An enum's entry hangs off its Type (Type.dvl, copied by qualify), a
 * struct's or union's off its StructDef (StructDef.dvl). */
DvlEnt *dvl_head, *dvl_tail;

static DvlEnt *dvl_new(int kind, const char *tag)
{
    DvlEnt *e = (DvlEnt *)zalloc(sizeof(DvlEnt));
    e->kind = kind;
    e->tag = tag;
    return e;
}
static void dvl_link(DvlEnt *e)
{
    e->complete = 1;
    if (dvl_tail) dvl_tail->next = e; else dvl_head = e;
    dvl_tail = e;
}
/* a struct / union body was laid out */
static void dvl_struct(StructDef *sd)
{
    DvlEnt *e = dvl_new(sd->is_union ? 2 : 1, sd->tag);
    e->sd = sd;
    sd->dvl = e;
    dvl_link(e);
}
static void dvl_enumerator(DvlEnt *e, const char *name, long long v)
{
    if (e->nen >= e->encap) {
        int nc = e->encap ? e->encap * 2 : 16;
        const char **nn = (const char **)heap_alloc((uint32_t)nc * (uint32_t)sizeof(const char *));
        long long *nv = (long long *)heap_alloc((uint32_t)nc * (uint32_t)sizeof(long long));
        for (int i = 0; i < e->nen; i++) { nn[i] = e->en_name[i]; nv[i] = e->en_val[i]; }
        e->en_name = nn; e->en_val = nv; e->encap = nc;
    }
    e->en_name[e->nen] = name;
    e->en_val[e->nen] = v;
    e->nen++;
}
/* typedef NAME for type t: an untagged struct, union or enum is known by the
 * first such name (`struct @NAME`) */
void dvl_typedef(Type *t, const char *name)
{
    DvlEnt *e = 0;
    if (!t) return;
    if (t->kind == T_struct && t->strct) e = (DvlEnt *)t->strct->dvl;
    else if (t->is_enum) e = (DvlEnt *)t->dvl;
    if (e && !e->tag && !e->tdname) e->tdname = name;
}

/* ------------------------------------------------------------------ */
/* struct / union / enum */
void struct_layout(StructDef *sd)
{
    uint32_t off = 0, size = 0, al = 1;
    unsigned long long bit = 0;         /* the next free bit (structs) */
    for (Field *f = sd->fields; f; f = f->next) {
        uint32_t fs = cc64_size(f->type);
        uint32_t fa = (sd->packed || f->packed) ? 1 : cc64_align(f->type);
        if (f->align_attr > fa) fa = f->align_attr;
        if (sd->pack && fa > sd->pack) fa = sd->pack;  /* #pragma pack(N) */
        if (f->is_bitfield) {
            /* System V / gcc: a bit-field goes at the next free bit unless it
             * would cross a boundary of its type's alignment (not when
             * packed); width 0 skips to the next such boundary.  Unnamed
             * bit-fields do not align the struct. */
            unsigned long long ub = (unsigned long long)fa * 8;
            uint32_t w = (uint32_t)f->bit_width;
            if (sd->is_union) {
                f->offset = 0; f->bit_off = 0;
                if ((w + 7) / 8 > size) size = (w + 7) / 8;
            } else if (w == 0) {
                uint32_t za = cc64_align(f->type);         /* (gcc: not capped by #pragma pack) */
                bit = (bit + za * 8ULL - 1) / (za * 8ULL) * (za * 8ULL);
                f->offset = (uint32_t)(bit / 8); f->bit_off = 0;
            } else {
                /* char / _Bool ones too (alignment 1 but not packed) */
                /* under #pragma pack a bit-field goes at the next free bit (gcc) */
                int pk = ((sd->packed || f->packed) && fa == 1) || sd->pack;
                if (!pk && (bit % ub) + w > (unsigned long long)fs * 8) bit = (bit + ub - 1) / ub * ub;
                if (fa > 1 && !pk) {
                    f->offset = (uint32_t)(bit / ub * fa);
                    f->bit_off = (int)(bit - (unsigned long long)f->offset * 8);
                    f->bit_unit = (int)fs;
                } else {
                    f->offset = (uint32_t)(bit / 8);
                    f->bit_off = (int)(bit % 8);
                }
                bit += w;
            }
            if (sd->is_union || fa == 1 || sd->pack) {
                /* the smallest 1/2/4/8-byte unit holding the field's bits */
                int need = f->bit_off + (int)w;
                f->bit_unit = need <= 8 ? 1 : need <= 16 ? 2 : need <= 32 ? 4 : need <= 64 ? 8 : 9;
            }
            if (!sd->is_union) {
                off = (uint32_t)((bit + 7) / 8);
                size = off;
            }
            if (f->name && fa > al) al = fa;
            continue;
        }
        if (!sd->is_union) {
            off = (uint32_t)((bit + 7) / 8);
        }
        if (sd->is_union) {
            f->offset = 0;
            if (fs > size) size = fs;
        } else {
            off = align_up(off, fa);
            f->offset = off;
            off += fs;
            size = off;
            bit = (unsigned long long)off * 8;
        }
        if (fa > al) al = fa;
    }
    if (sd->align_attr > al) al = sd->align_attr;
    sd->align = al;
    sd->size = align_up(size, al);
}

static Type *struct_spec(int is_union)
{
    Token *kw = cur();
    P++;
    Attr a;
    attr_clear(&a);
    attributes(&a);
    Token *tag = 0;
    if (peek() == TOK_IDENT) { tag = cur(); P++; }
    if (peek() == TOK_LBRACE) {
        Type *t = 0;
        StructDef *sd = 0;
        if (tag) {
            Ent *e = lookup_here(tag->text, 1);
            if (e && e->tag->kind == T_struct && e->tag->strct && !e->tag->strct->complete) {
                t = e->tag; sd = t->strct;
            } else if (e && e->tag->kind == T_struct && e->tag->strct && e->tag->strct->complete) {
                err_tok(tag, "redefinition of '", tag->text, "'");
                return ty_int;
            }
        }
        if (!sd) {
            sd = (StructDef *)zalloc(sizeof(StructDef));
            sd->tag = tag ? tag->text : 0;
            sd->is_union = is_union;
            t = mktype(T_struct, 0, 1, 0);
            t->strct = sd;
            if (tag) declare(tag->text, 1, 0, t);
        }
        sd->pack = (uint32_t)cur()->pack;          /* #pragma pack */
        P++;
        Field *ftail = 0;
        while (peek() != TOK_RBRACE && peek() != TOK_EOF) {
            Token *ft = cur();
            if (static_assert_decl()) { if (perr) return ty_int; continue; }
            if (!is_type_start(ft)) { err_tok(ft, "expected a member declaration, got '", tok_spell(ft), "'"); return ty_int; }
            DeclSpec ds;
            Type *bt = declspec(&ds);
            if (peek() == TOK_SEMI) {
                /* C11 anonymous struct / union member: its members are the
                 * enclosing type's (field_chain looks into it) */
                P++;
                if (!is_struct(bt)) continue;            /* declares nothing (gcc warns) */
                Field *f = (Field *)zalloc(sizeof(Field));
                f->name = 0;
                f->type = bt;
                f->packed = ds.attr.packed;
                f->align_attr = ds.attr.aligned;
                if (ftail) ftail->next = f; else sd->fields = f;
                ftail = f;
                sd->nfields++;
                continue;
            }
            for (;;) {
                Token *nm = 0;
                Attr fa;
                fa = ds.attr;
                Type *fty = (peek() == TOK_COLON) ? bt : declarator(bt, &nm);
                attributes(&fa);
                if (accept(TOK_COLON)) {
                    Token *wt = cur();
                    long long w = const_expr();
                    attributes(&fa);
                    if (perr) return ty_int;
                    if (!cc64_is_int(fty) || fty->is_i128) { err_tok(wt, "a bit-field needs an integer type", 0, 0); return ty_int; }
                    if (w < 0 || w > (long long)cc64_size(fty) * 8 || (fty->is_bool && w > 1)) { err_tok(wt, "invalid bit-field width", 0, 0); return ty_int; }
                    if (w == 0 && nm) { err_tok(wt, "zero-width bit-field with a name", 0, 0); return ty_int; }
                    Field *f = (Field *)zalloc(sizeof(Field));
                    f->name = nm ? nm->text : 0;
                    f->type = fty;
                    f->packed = fa.packed;
                    f->align_attr = fa.aligned;
                    f->is_bitfield = 1;
                    f->bit_width = (int)w;
                    if (ftail) ftail->next = f; else sd->fields = f;
                    ftail = f;
                    sd->nfields++;
                    if (!accept(TOK_COMMA)) break;
                    continue;
                }
                if (!nm) { err_tok(cur(), "member without a name", 0, 0); return ty_int; }
                if (fty->kind == T_func) { err_tok(nm, "member '", nm->text, "' has function type"); return ty_int; }
                Field *f = (Field *)zalloc(sizeof(Field));
                f->name = nm->text;
                f->type = fty;
                f->packed = fa.packed;
                f->align_attr = fa.aligned;
                if (ftail) ftail->next = f; else sd->fields = f;
                ftail = f;
                sd->nfields++;
                if (!accept(TOK_COMMA)) break;
            }
            expect(TOK_SEMI, ";");
            if (perr) return ty_int;
        }
        expect(TOK_RBRACE, "}");
        attributes(&a);
        sd->packed = a.packed;
        sd->align_attr = a.aligned;
        struct_layout(sd);
        sd->complete = 1;
        dvl_struct(sd);
        return t;
    }
    if (!tag) { err_tok(kw, "expected a struct tag or '{'", 0, 0); return ty_int; }
    Ent *e = lookup(tag->text, 1);
    if (e) {
        if (e->tag->kind != T_struct || !e->tag->strct || e->tag->strct->is_union != is_union)
            { err_tok(tag, "'", tag->text, "' defined as a different kind of tag"); return ty_int; }
        return e->tag;
    }
    StructDef *sd = (StructDef *)zalloc(sizeof(StructDef));
    sd->tag = tag->text;
    sd->is_union = is_union;
    sd->align = 1;
    Type *t = mktype(T_struct, 0, 1, 0);
    t->strct = sd;
    declare(tag->text, 1, 0, t);
    return t;
}

static Type *enum_spec(void)
{
    Token *kw = cur();
    P++;
    Attr a;
    attr_clear(&a);
    attributes(&a);
    Token *tag = 0;
    if (peek() == TOK_IDENT) { tag = cur(); P++; }
    if (accept(TOK_LBRACE)) {
        long long v = 0, lo = 0, hi = 0;
        Type *et = mktype(T_uint, 4, 4, 0);
        et->is_enum = 1;
        DvlEnt *de = dvl_new(0, tag ? tag->text : 0);
        de->et = et;
        et->dvl = de;
        if (tag) declare(tag->text, 1, 0, et);
        CcSym *big[64];
        int nbig = 0;
        while (peek() == TOK_IDENT) {
            Token *nm = cur();
            P++;
            if (accept(TOK_ASSIGN)) v = const_expr();
            /* GNU: a value outside int's range has a long type in the list
             * and the enum's type after it (gcc's finish_enum) */
            int fits = v >= -2147483647LL - 1 && v <= 2147483647LL;
            CcSym *s = new_sym(nm->text, SK_ENUMC, fits ? ty_int : ty_long, nm);
            s->enumval = v;
            if (!fits && nbig < 64) big[nbig++] = s;
            if (v < lo) lo = v;
            if (v > hi) hi = v;
            declare(nm->text, 0, s, 0);
            dvl_enumerator(de, nm->text, v);
            v++;
            if (!accept(TOK_COMMA)) break;
        }
        expect(TOK_RBRACE, "}");
        attributes(&a);
        /* the type: unsigned int if no value is negative, else int; long / unsigned
         * long (GNU) when the values need more than 32 bits */
        if (lo < 0) { et->kind = T_int; et->is_signed = 1; }
        if (lo < -2147483647LL - 1 || hi > (lo < 0 ? 2147483647LL : 4294967295LL)) {
            et->kind = lo < 0 ? T_long : T_ulong;
            et->size = 8; et->align = 8;
        }
        for (int i = 0; i < nbig; i++) big[i]->type = et;
        dvl_link(de);
        return et;
    }
    if (!tag) { err_tok(kw, "expected an enum tag or '{'", 0, 0); return ty_int; }
    Ent *e = lookup(tag->text, 1);
    if (e) return e->tag;
    Type *et = mktype(T_uint, 4, 4, 0);
    et->is_enum = 1;
    et->dvl = dvl_new(0, tag->text);           /* not defined here: names it, never listed */
    declare(tag->text, 1, 0, et);
    return et;
}

/* ------------------------------------------------------------------ */
/* .note.dvlayout: the type
 * layouts a live patch (dvpatch) compares between two builds.
 *
 * The section's contents are text lines, one per complete struct, union and
 * enum type defined in the translation unit (headers included, block-scope
 * types too), sorted bytewise (= by kind, then tag), identical lines once:
 *
 *     <kind> <tag> <size> <hash>\n
 *
 *   kind  "struct", "union" or "enum"
 *   tag   the tag; an untagged type is "@<name>" after the first typedef name
 *         that names it, and an untagged type without one has no line (where
 *         it is used, its description is spelled out in full, below)
 *   size  decimal bytes (sizeof)
 *   hash  16 lowercase hex digits: FNV-1a 64 (offset basis
 *         0xcbf29ce484222325, prime 0x100000001b3) of the description
 *
 * The description of a struct or union: per member, in declaration order,
 *     <name>:<offset>:<size>:<type>;
 * with a bit-field adding ":<bitoffset>:<width>" before the ';' (offset is its
 * storage unit's byte offset, bitoffset its first bit in that unit, size its
 * declared type's size; an unnamed bit-field has an empty name).  The members
 * of an anonymous struct / union member are spelled inline, in place of it,
 * with offsets from the start of the outer type.  Of an enum:
 *     <NAME>=<value>;
 * per enumerator, in order, value in signed decimal.
 *
 * <type>:
 *   i1 u1 i2 u2 i4 u4 i8 u8   integers by size and signedness (char is i1),
 *   i16 u16                   __int128,
 *   b                         _Bool,
 *   fl4 fl8 fl16              float, double, long double,
 *   v                         void (only as a pointee),
 *   f                         a function (only as a pointee: p(f)),
 *   p(<ref>)                  a pointer; <ref> names a struct / union / enum
 *                             pointee by kind and tag only (p(struct task)),
 *                             any other pointee is its <type> (p(p(i1))),
 *   a<N>(<type>)              an array of N (a0 for a flexible / unsized one),
 *   s(<ref>)                  a struct or union member, not expanded:
 *                             s(struct list), s(union u),
 *   e(<ref>)                  an enum: e(enum color).
 * <ref> is "struct T", "union T" or "enum T" for tag T, "struct @N" (etc.)
 * for an untagged type with typedef name N, and for an untagged type without
 * one its description in braces: "struct {a:0:4:i4;}", "enum {A=0;B=1;}".
 * Qualifiers (const, volatile) and alignment attributes are not spelled; they
 * change a layout only through the offsets and sizes, which are.  A compiler
 * built with -DCC_DVLAYOUT_DEBUG (tests only) appends " <description>" to each
 * line before the newline.  Example:
 *     struct list_head 16 <hash of "next:0:8:p(struct list_head);prev:8:8:p(struct list_head);"> */
typedef struct { char *d; uint32_t n, cap; } DvlBuf;

static void db_put(DvlBuf *b, const char *s, uint32_t n)
{
    if (b->n + n + 1 > b->cap) {
        uint32_t nc = b->cap ? b->cap * 2 : 256;
        while (nc < b->n + n + 1) nc *= 2;
        char *nd = (char *)heap_alloc(nc);
        for (uint32_t i = 0; i < b->n; i++) nd[i] = b->d[i];
        b->d = nd; b->cap = nc;
    }
    for (uint32_t i = 0; i < n; i++) b->d[b->n + i] = s[i];
    b->n += n;
    b->d[b->n] = 0;
}
static void db_str(DvlBuf *b, const char *s) { db_put(b, s, p_slen(s)); }
static void db_num(DvlBuf *b, unsigned long long v)
{
    char t[24];
    int k = 0;
    do { unsigned long long r; v = cc64_udiv(v, 10, &r); t[k++] = (char)('0' + (int)r); } while (v);
    char o[24];
    for (int i = 0; i < k; i++) o[i] = t[k - 1 - i];
    db_put(b, o, (uint32_t)k);
}
static void db_snum(DvlBuf *b, long long v)
{
    if (v < 0) { db_put(b, "-", 1); db_num(b, (unsigned long long)0 - (unsigned long long)v); }
    else db_num(b, (unsigned long long)v);
}

static void dvl_members(DvlBuf *b, StructDef *sd, uint32_t base, int lvl);

static void dvl_enumerators(DvlBuf *b, DvlEnt *e)
{
    for (int i = 0; i < e->nen; i++) {
        db_str(b, e->en_name[i]);
        db_put(b, "=", 1);
        db_snum(b, e->en_val[i]);
        db_put(b, ";", 1);
    }
}

/* <ref>: a struct, union or enum by kind and tag */
static void dvl_ref(DvlBuf *b, Type *t, int lvl)
{
    if (t->kind == T_struct) {
        StructDef *sd = t->strct;
        DvlEnt *e = sd ? (DvlEnt *)sd->dvl : 0;
        db_str(b, sd && sd->is_union ? "union " : "struct ");
        if (sd && sd->tag) db_str(b, sd->tag);
        else if (e && e->tdname) { db_put(b, "@", 1); db_str(b, e->tdname); }
        else if (sd) { db_put(b, "{", 1); dvl_members(b, sd, 0, lvl + 1); db_put(b, "}", 1); }
        else db_put(b, "?", 1);
        return;
    }
    DvlEnt *e = (DvlEnt *)t->dvl;
    db_str(b, "enum ");
    if (e && e->tag) db_str(b, e->tag);
    else if (e && e->tdname) { db_put(b, "@", 1); db_str(b, e->tdname); }
    else if (e) { db_put(b, "{", 1); dvl_enumerators(b, e); db_put(b, "}", 1); }
    else db_put(b, "?", 1);
}

/* <type> */
static void dvl_type(DvlBuf *b, Type *t, int lvl)
{
    if (!t || lvl > 64) { db_put(b, "?", 1); return; }
    if (t->is_bool) { db_put(b, "b", 1); return; }
    if (t->is_float) { db_put(b, "fl", 2); db_num(b, cc64_size(t)); return; }
    if (t->is_enum) { db_put(b, "e(", 2); dvl_ref(b, t, lvl); db_put(b, ")", 1); return; }
    switch (t->kind) {
    case T_void: db_put(b, "v", 1); return;
    case T_char: case T_schar: db_put(b, "i1", 2); return;
    case T_uchar: db_put(b, "u1", 2); return;
    case T_short: db_put(b, "i2", 2); return;
    case T_ushort: db_put(b, "u2", 2); return;
    case T_int: db_put(b, "i4", 2); return;
    case T_uint: db_put(b, "u4", 2); return;
    case T_long: if (t->is_i128) db_put(b, "i16", 3); else db_put(b, "i8", 2); return;
    case T_ulong: if (t->is_i128) db_put(b, "u16", 3); else db_put(b, "u8", 2); return;
    case T_ptr:
        db_put(b, "p(", 2);
        if (t->ptr_to && (t->ptr_to->kind == T_struct || t->ptr_to->is_enum)) dvl_ref(b, t->ptr_to, lvl);
        else dvl_type(b, t->ptr_to, lvl + 1);
        db_put(b, ")", 1);
        return;
    case T_array:
        db_put(b, "a", 1);
        db_num(b, t->arr_len);
        db_put(b, "(", 1);
        dvl_type(b, t->elem, lvl + 1);
        db_put(b, ")", 1);
        return;
    case T_struct: db_put(b, "s(", 2); dvl_ref(b, t, lvl); db_put(b, ")", 1); return;
    case T_func: db_put(b, "f", 1); return;
    }
    db_put(b, "?", 1);
}

static void dvl_members(DvlBuf *b, StructDef *sd, uint32_t base, int lvl)
{
    if (lvl > 64) { db_put(b, "?", 1); return; }
    for (Field *f = sd->fields; f; f = f->next) {
        if (!f->name && !f->is_bitfield && f->type && f->type->kind == T_struct && f->type->strct) {
            dvl_members(b, f->type->strct, base + f->offset, lvl + 1);     /* anonymous member: inline */
            continue;
        }
        if (f->name) db_str(b, f->name);
        db_put(b, ":", 1);
        db_num(b, base + f->offset);
        db_put(b, ":", 1);
        db_num(b, cc64_size(f->type));
        db_put(b, ":", 1);
        dvl_type(b, f->type, lvl + 1);
        if (f->is_bitfield) {
            db_put(b, ":", 1);
            db_num(b, (unsigned long long)f->bit_off);
            db_put(b, ":", 1);
            db_num(b, (unsigned long long)f->bit_width);
        }
        db_put(b, ";", 1);
    }
}

static int dvl_cmp(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

char *cc64_layout_note(uint32_t *len)
{
    int n = 0;
    for (DvlEnt *e = dvl_head; e; e = e->next) n++;
    char **lines = (char **)heap_alloc((uint32_t)(n + 1) * (uint32_t)sizeof(char *));
    int nl = 0;
    DvlBuf desc;
    desc.d = 0; desc.n = 0; desc.cap = 0;
    for (DvlEnt *e = dvl_head; e; e = e->next) {
        if (!e->complete || (!e->tag && !e->tdname)) continue;
        desc.n = 0;
        uint32_t size;
        if (e->kind == 0) { dvl_enumerators(&desc, e); size = cc64_size(e->et); }
        else { dvl_members(&desc, e->sd, 0, 0); size = e->sd->size; }
        unsigned long long h = 0xcbf29ce484222325ULL;
        for (uint32_t i = 0; i < desc.n; i++) {
            h ^= (unsigned long long)(unsigned char)desc.d[i];
            h *= 0x100000001b3ULL;
        }
        DvlBuf ln;
        ln.d = 0; ln.n = 0; ln.cap = 0;
        db_str(&ln, e->kind == 0 ? "enum " : e->kind == 1 ? "struct " : "union ");
        if (e->tag) db_str(&ln, e->tag);
        else { db_put(&ln, "@", 1); db_str(&ln, e->tdname); }
        db_put(&ln, " ", 1);
        db_num(&ln, size);
        db_put(&ln, " ", 1);
        char hx[16];
        for (int k = 0; k < 16; k++) hx[k] = "0123456789abcdef"[(int)((h >> (60 - 4 * k)) & 15)];
        db_put(&ln, hx, 16);
#ifdef CC_DVLAYOUT_DEBUG
        db_put(&ln, " ", 1);                    /* a test build only: the description itself */
        db_put(&ln, desc.d, desc.n);
#endif
        db_put(&ln, "\n", 1);
        /* insertion into the sorted list; an identical line is kept once */
        int at = nl, dup = 0;
        while (at > 0) {
            int c = dvl_cmp(lines[at - 1], ln.d);
            if (c == 0) { dup = 1; break; }
            if (c < 0) break;
            at--;
        }
        if (dup) continue;
        for (int k = nl; k > at; k--) lines[k] = lines[k - 1];
        lines[at] = ln.d;
        nl++;
    }
    DvlBuf out;
    out.d = 0; out.n = 0; out.cap = 0;
    db_put(&out, "", 0);
    for (int i = 0; i < nl; i++) db_str(&out, lines[i]);
    if (len) *len = out.n;
    return out.d;
}
