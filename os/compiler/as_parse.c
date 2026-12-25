/* as_parse.c -- one preprocessed line -> a statement.
 *
 *   [label[:]] [times expr] [prefixes] mnemonic operands
 *   [label[:]] db|dw|dd|dq|dt|do items     [label[:]] resb|resw|... count
 *   label equ expr          incbin "file"[,skip[,len]]
 *   bits 16|32|64, use16/32/64, section NAME attrs, segment, org, default
 *   rel|abs, global/extern names, align/alignb N[,fill], sectalign, cpu,
 *   and the [bits 16] / [section x] bracket forms. */
#include "as.h"

extern int as_section_get(const char *name, Stmt *st, int have_attrs, int progbits, int alloc, int exec,
                          int write, int tls, u64 align);

static int kw(Tok *t, const char *w)
{
    return t->kind == TK_ID && xstrlen(w) == t->n && !xstrncasecmp(t->s, w, t->n);
}

static int size_kw(Tok *t)
{
    if (t->kind != TK_ID) return 0;
    if (kw(t, "byte")) return 1;
    if (kw(t, "word")) return 2;
    if (kw(t, "dword")) return 4;
    if (kw(t, "qword")) return 8;
    if (kw(t, "tword")) return 10;
    if (kw(t, "oword")) return 16;
    if (kw(t, "yword")) return 32;
    if (kw(t, "zword")) return 64;
    return 0;
}

static int prefix_kw(Tok *t)
{
    if (t->kind != TK_ID) return 0;
    if (kw(t, "lock")) return PF_LOCK;
    if (kw(t, "rep")) return PF_REP;
    if (kw(t, "repe") || kw(t, "repz")) return PF_REPE;
    if (kw(t, "repne") || kw(t, "repnz")) return PF_REPNE;
    if (kw(t, "o16")) return PF_O16;
    if (kw(t, "o32")) return PF_O32;
    if (kw(t, "o64")) return PF_O64;
    if (kw(t, "a16")) return PF_A16;
    if (kw(t, "a32")) return PF_A32;
    if (kw(t, "a64")) return PF_A64;
    if (kw(t, "es")) return PF_ES;
    if (kw(t, "cs")) return PF_CS;
    if (kw(t, "ss")) return PF_SS;
    if (kw(t, "ds")) return PF_DS;
    if (kw(t, "fs")) return PF_FS;
    if (kw(t, "gs")) return PF_GS;
    return 0;
}

static int data_unit(Tok *t)
{
    if (t->kind != TK_ID || t->n != 2 || xtolower((u8)t->s[0]) != 'd') return 0;
    switch (xtolower((u8)t->s[1])) {
    case 'b': return 1;
    case 'w': return 2;
    case 'd': return 4;
    case 'q': return 8;
    case 't': return 10;
    case 'o': return 16;
    case 'y': return 32;
    case 'z': return 64;
    }
    return 0;
}

static int res_unit(Tok *t)
{
    if (t->kind != TK_ID || t->n != 4 || xstrncasecmp(t->s, "res", 3)) return 0;
    switch (xtolower((u8)t->s[3])) {
    case 'b': return 1;
    case 'w': return 2;
    case 'd': return 4;
    case 'q': return 8;
    case 't': return 10;
    case 'o': return 16;
    case 'y': return 32;
    case 'z': return 64;
    }
    return 0;
}

static const char *dir_words[] = {
    "times", "equ", "incbin", "bits", "use16", "use32", "use64", "section", "segment", "org", "default",
    "global", "extern", "common", "static", "align", "alignb", "sectalign", "cpu", "absolute", 0
};

static int is_keyword(Tok *t)
{
    int i;
    if (t->kind != TK_ID) return 0;
    if (data_unit(t) || res_unit(t) || prefix_kw(t)) return 1;
    for (i = 0; dir_words[i]; i++) if (kw(t, dir_words[i])) return 1;
    if (mnem_lookup(t->s, t->n) >= 0) return 1;
    return 0;
}

static Tok *cur(TokList *tl)
{
    return &tl->t[tl->pos];
}

static int at_end(TokList *tl)
{
    return cur(tl)->kind == TK_EOL;
}

/* one operand */
static int parse_operand(TokList *tl, Opnd *op)
{
    Tok *t;
    op->segovr = -1;
    op->rel = -1;
    op->reg = -1;
    for (;;) {
        int sz;
        t = cur(tl);
        sz = size_kw(t);
        if (sz) { op->size = sz; tl->pos++; continue; }
        if (kw(t, "short")) { op->jk = JK_SHORT; tl->pos++; continue; }
        if (kw(t, "near")) { op->jk = JK_NEAR; tl->pos++; continue; }
        if (kw(t, "far")) { op->jk = JK_FAR; tl->pos++; continue; }
        if (kw(t, "strict")) { op->strict = 1; tl->pos++; continue; }
        if (kw(t, "to")) { tl->pos++; continue; }
        break;
    }
    t = cur(tl);
    /* es:[bx] */
    if (t->kind == TK_ID && tl->t[tl->pos + 1].kind == TK_COLON && tl->t[tl->pos + 2].kind == TK_LBRACK) {
        int r = reg_lookup(t->s, t->n);
        if (r >= 0 && as_regs[r].cls == RC_SEG) {
            op->segovr = r;
            tl->pos += 2;
            t = cur(tl);
        }
    }
    if (t->kind == TK_LBRACK) {
        tl->pos++;
        op->type = OP_MEM;
        for (;;) {
            int sz;
            t = cur(tl);
            sz = size_kw(t);
            if (sz) { op->dispsize = sz; tl->pos++; continue; }
            if (kw(t, "rel")) { op->rel = 1; tl->pos++; continue; }
            if (kw(t, "abs")) { op->rel = 0; tl->pos++; continue; }
            if (kw(t, "nosplit")) { op->nosplit = 1; tl->pos++; continue; }
            if (t->kind == TK_ID && tl->t[tl->pos + 1].kind == TK_COLON) {
                int r = reg_lookup(t->s, t->n);
                if (r >= 0 && as_regs[r].cls == RC_SEG) {
                    op->segovr = r;
                    tl->pos += 2;
                    continue;
                }
            }
            break;
        }
        op->e = parse_expr(tl, 1);
        if (!op->e) return -1;
        if (cur(tl)->kind != TK_RBRACK) { as_error("expecting `]'", "", ""); return -1; }
        tl->pos++;
        return 0;
    }
    if (t->kind == TK_ID) {
        int r = reg_lookup(t->s, t->n);
        int nk = tl->t[tl->pos + 1].kind;
        if (r >= 0 && (nk == TK_COMMA || nk == TK_EOL)) {
            op->type = OP_REG;
            op->reg = r;
            tl->pos++;
            return 0;
        }
    }
    op->e = parse_expr(tl, 0);
    if (!op->e) return -1;
    if (cur(tl)->kind == TK_COLON) {
        tl->pos++;
        op->seg = op->e;
        op->e = parse_expr(tl, 0);
        if (!op->e) return -1;
        op->type = OP_FAR;
        return 0;
    }
    op->type = OP_IMM;
    return 0;
}

static int parse_data(TokList *tl, Stmt *st)
{
    int cap = 0;
    for (;;) {
        DItem *it;
        Tok *t = cur(tl);
        if (st->nitems == cap) {
            int nc = cap ? cap * 2 : 8;
            st->items = (DItem *)xgrow(st->items, sizeof(DItem) * (u64)cap, sizeof(DItem) * (u64)nc);
            cap = nc;
        }
        it = &st->items[st->nitems];
        xmemset(it, 0, sizeof(DItem));
        if (t->kind == TK_STR && (tl->t[tl->pos + 1].kind == TK_COMMA || tl->t[tl->pos + 1].kind == TK_EOL)) {
            it->isstr = 1;
            it->s = (const u8 *)t->s;
            it->n = t->n;
            tl->pos++;
        } else {
            it->e = parse_expr(tl, 0);
            if (!it->e) return -1;
        }
        st->nitems++;
        if (cur(tl)->kind == TK_COMMA) { tl->pos++; continue; }
        break;
    }
    return 0;
}

static Expr *parse_number_expr(TokList *tl)
{
    return parse_expr(tl, 0);
}

static int parse_section(TokList *tl, Stmt *st)
{
    Tok *t = cur(tl);
    char *name;
    int have = 0, progbits = 1, alloc = 1, exec = 0, write = 0, tls = 0;
    u64 align = 0;
    if (t->kind != TK_ID && t->kind != TK_STR) { as_error("section name expected", "", ""); return -1; }
    name = xstrndup(t->s, t->n);
    tl->pos++;
    if (t->kind == TK_ID) {
        /* the name is the whole first word (".note.GNU-stack") */
        const char *start = t->s;
        u64 n = t->n;
        while (!at_end(tl) && cur(tl)->kind != TK_STR && cur(tl)->s == start + n) {
            n += cur(tl)->n;
            tl->pos++;
        }
        name = xstrndup(start, n);
    }
    while (!at_end(tl)) {
        t = cur(tl);
        have = 1;
        if (kw(t, "progbits")) progbits = 1;
        else if (kw(t, "nobits")) progbits = 0;
        else if (kw(t, "alloc")) alloc = 1;
        else if (kw(t, "noalloc")) alloc = 0;
        else if (kw(t, "exec")) exec = 1;
        else if (kw(t, "noexec")) exec = 0;
        else if (kw(t, "write")) write = 1;
        else if (kw(t, "nowrite")) write = 0;
        else if (kw(t, "tls")) tls = 1;
        else if (kw(t, "notls")) tls = 0;
        else if (kw(t, "align") && tl->t[tl->pos + 1].kind == TK_EQ && tl->t[tl->pos + 2].kind == TK_NUM) {
            align = tl->t[tl->pos + 2].num;
            tl->pos += 2;
        } else {
            as_error("unknown section attribute `", xstrndup(t->s, t->n), "'");
            return -1;
        }
        tl->pos++;
    }
    st->kind = ST_SECTION;
    st->secidx = as_section_get(name, st, have, progbits, alloc, exec, write, tls, align);
    return st->secidx < 0 ? -1 : 0;
}

static Stmt *parse_tokens(TokList *tl, const char *file, int lineno, const char *line);

Stmt *parse_line(const char *line, const char *file, int lineno)
{
    TokList tl;
    const char *p = line;
    as_file = file;
    as_line = lineno;
    while (*p == ' ' || *p == '\t') p++;
    /* [bits 16], [section .text], [org x] ... */
    if (*p == '[') {
        u64 n = xstrlen(p);
        while (n && (p[n - 1] == ' ' || p[n - 1] == '\t' || p[n - 1] == '\r')) n--;
        if (n >= 2 && p[n - 1] == ']') {
            char *inner = xstrndup(p + 1, n - 2);
            TokList t2;
            if (tokenize(inner, &t2) == 0 && t2.n > 0 && t2.t[0].kind == TK_ID && is_keyword(&t2.t[0]) &&
                mnem_lookup(t2.t[0].s, t2.t[0].n) < 0)
                return parse_tokens(&t2, file, lineno, inner);
        }
    }
    if (tokenize(line, &tl) != 0) return 0;
    if (tl.n == 0) return 0;
    return parse_tokens(&tl, file, lineno, line);
}

static Stmt *parse_tokens(TokList *tl, const char *file, int lineno, const char *line)
{
    Stmt *st = (Stmt *)xalloc(sizeof(Stmt));
    Tok *t;
    int unit;
    (void)line;
    st->file = file;
    st->line = lineno;
    st->mnem = -1;

    /* the label */
    t = cur(tl);
    if (t->kind == TK_ID && (tl->t[1].kind == TK_COLON || !is_keyword(t))) {
        const char *nm = local_name(t->s, t->n);
        int is_equ;
        st->label = sym_get(nm, xstrlen(nm));
        tl->pos++;
        if (cur(tl)->kind == TK_COLON) tl->pos++;
        is_equ = kw(cur(tl), "equ");
        if (!is_equ && !(t->n >= 1 && t->s[0] == '.' && !(t->n >= 2 && t->s[1] == '.')) &&
            !(t->n >= 3 && t->s[0] == '.' && t->s[1] == '.' && t->s[2] == '@'))
            as_prevlabel = st->label->name;
    }
    t = cur(tl);
    if (t->kind == TK_EOL) {
        /* nasm: a word alone on a line is a label, with this warning (an
         * instruction this assembler does not know would end up here too) */
        if (st->label && tl->pos == 1)
            as_warn("label `", xstrndup(tl->t[0].s, tl->t[0].n),
                    "' alone on a line without a colon might be in error [-w+label-orphan]");
        return st;
    }

    if (kw(t, "equ")) {
        tl->pos++;
        if (!st->label) { as_error("equ without a label", "", ""); return 0; }
        st->kind = ST_EQU;
        st->count = parse_expr(tl, 0);
        if (!st->count) return 0;
        if (!at_end(tl)) { as_error("junk after equ", "", ""); return 0; }
        return st;
    }
    if (kw(t, "times")) {
        tl->pos++;
        st->times = parse_expr(tl, 0);
        if (!st->times) return 0;
        t = cur(tl);
    }
    /* prefixes */
    for (;;) {
        int pf = prefix_kw(t);
        if (!pf) break;
        /* a lone segment register name is not a prefix line */
        if (st->nprefix < 6) st->prefix[st->nprefix++] = pf;
        tl->pos++;
        t = cur(tl);
    }
    if (t->kind == TK_EOL) {
        if (st->nprefix) { as_error("prefix without an instruction", "", ""); return 0; }
        return st;
    }
    if (t->kind != TK_ID) { as_error("instruction expected", "", ""); return 0; }

    unit = data_unit(t);
    if (unit) {
        tl->pos++;
        st->kind = ST_DATA;
        st->unit = unit;
        if (at_end(tl)) { as_warn("no operand for data declaration", "", ""); return st; }
        if (parse_data(tl, st) != 0) return 0;
        if (!at_end(tl)) { as_error("comma expected after operand", "", ""); return 0; }
        return st;
    }
    unit = res_unit(t);
    if (unit) {
        tl->pos++;
        st->kind = ST_RES;
        st->unit = unit;
        st->count = parse_number_expr(tl);
        if (!st->count) return 0;
        return st;
    }
    if (kw(t, "incbin")) {
        tl->pos++;
        t = cur(tl);
        if (t->kind != TK_STR) { as_error("incbin needs a file name", "", ""); return 0; }
        st->kind = ST_INCBIN;
        st->path = xstrndup(t->s, t->n);
        tl->pos++;
        if (cur(tl)->kind == TK_COMMA) {
            tl->pos++;
            st->incskip = parse_expr(tl, 0);
            if (!st->incskip) return 0;
            if (cur(tl)->kind == TK_COMMA) {
                tl->pos++;
                st->inclen_e = parse_expr(tl, 0);
                if (!st->inclen_e) return 0;
            }
        }
        {
            char *path = pp_find_include(st->path);
            st->incdata = path ? (u8 *)read_file(path, &st->inclen) : 0;
            if (!st->incdata) { as_error("`incbin': unable to open file `", st->path, "'"); return 0; }
        }
        return st;
    }
    if (kw(t, "bits")) {
        tl->pos++;
        st->kind = ST_BITS;
        st->count = parse_expr(tl, 0);
        if (!st->count) return 0;
        return st;
    }
    if (kw(t, "use16") || kw(t, "use32") || kw(t, "use64")) {
        Expr *e = (Expr *)xalloc(sizeof(Expr));
        e->kind = EX_NUM;
        e->num = t->s[3] == '1' ? 16 : (t->s[3] == '3' ? 32 : 64);
        st->kind = ST_BITS;
        st->count = e;
        return st;
    }
    if (kw(t, "section") || kw(t, "segment")) {
        tl->pos++;
        if (parse_section(tl, st) != 0) return 0;
        return st;
    }
    if (kw(t, "org")) {
        tl->pos++;
        st->kind = ST_ORG;
        st->count = parse_expr(tl, 0);
        if (!st->count) return 0;
        return st;
    }
    if (kw(t, "default")) {
        tl->pos++;
        st->kind = ST_DEFAULT;
        t = cur(tl);
        if (kw(t, "rel")) st->ival = 1;
        else if (kw(t, "abs")) st->ival = 0;
        else if (kw(t, "bnd") || kw(t, "nobnd")) { st->kind = ST_NONE; return st; }
        else { as_error("unknown `default' setting", "", ""); return 0; }
        return st;
    }
    if (kw(t, "cpu")) {
        st->kind = ST_NONE;
        return st;
    }
    if (kw(t, "global") || kw(t, "extern") || kw(t, "static") || kw(t, "common")) {
        int isext = kw(t, "extern");
        int cap = 0;
        if (kw(t, "common")) { as_error("`common' is not supported", "", ""); return 0; }
        tl->pos++;
        st->kind = kw(t, "global") ? ST_GLOBAL : (isext ? ST_EXTERN : ST_NONE);
        for (;;) {
            Sym *s;
            t = cur(tl);
            if (t->kind != TK_ID) { as_error("symbol name expected", "", ""); return 0; }
            s = sym_get(t->s, t->n);
            tl->pos++;
            if (cur(tl)->kind == TK_COLON) {
                tl->pos++;
                t = cur(tl);
                if (kw(t, "function")) { s->elftype = 2; tl->pos++; }
                else if (kw(t, "data") || kw(t, "object")) { s->elftype = 1; tl->pos++; }
                else if (kw(t, "notype")) { s->elftype = 0; tl->pos++; }
                while (!at_end(tl) && cur(tl)->kind != TK_COMMA) {
                    if (cur(tl)->kind == TK_NUM) s->elfsize = cur(tl)->num;
                    tl->pos++;
                }
            }
            if (st->nsyms == cap) {
                int nc = cap ? cap * 2 : 4;
                st->syms = (Sym **)xgrow(st->syms, sizeof(Sym *) * (u64)cap, sizeof(Sym *) * (u64)nc);
                cap = nc;
            }
            st->syms[st->nsyms++] = s;
            if (cur(tl)->kind == TK_COMMA) { tl->pos++; continue; }
            break;
        }
        return st;
    }
    if (kw(t, "align") || kw(t, "alignb") || kw(t, "sectalign")) {
        int isb = kw(t, "alignb"), issa = kw(t, "sectalign");
        tl->pos++;
        st->kind = issa ? ST_SECTALIGN : ST_ALIGN;
        st->alignb = isb;
        if (issa && (kw(cur(tl), "on") || kw(cur(tl), "off"))) { st->kind = ST_NONE; return st; }
        st->count = parse_expr(tl, 0);
        if (!st->count) return 0;
        if (cur(tl)->kind == TK_COMMA) {
            tl->pos++;
            t = cur(tl);
            if (kw(t, "nop")) { tl->pos++; }
            else if (kw(t, "db")) {
                tl->pos++;
                st->fill = parse_expr(tl, 0);
                if (!st->fill) return 0;
            } else if (kw(t, "resb")) {
                tl->pos++;
                st->alignb = 1;
            } else { as_error("unsupported `align' fill", "", ""); return 0; }
        }
        return st;
    }
    if (kw(t, "absolute")) { as_error("`absolute' is not supported", "", ""); return 0; }

    /* an instruction */
    st->mnem = mnem_lookup(t->s, t->n);
    if (st->mnem < 0) {
        as_error("parser: instruction expected (`", xstrndup(t->s, t->n), "')");
        return 0;
    }
    st->kind = ST_INSN;
    tl->pos++;
    while (!at_end(tl)) {
        if (st->nop == 4) { as_error("too many operands", "", ""); return 0; }
        if (parse_operand(tl, &st->op[st->nop]) != 0) return 0;
        st->nop++;
        if (cur(tl)->kind == TK_COMMA) {
            tl->pos++;
            if (at_end(tl)) { as_error("operand expected after `,'", "", ""); return 0; }
            continue;
        }
        if (!at_end(tl)) { as_error("comma, colon, decorator or end of line expected after operand", "", ""); return 0; }
    }
    return st;
}
