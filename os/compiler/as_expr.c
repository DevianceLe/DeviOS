/* as_expr.c -- the assembler's line tokenizer, expressions and symbols.
 *
 * NASM expression syntax and precedence (lowest first):
 *   ?:   ||   ^^   &&   = == != <> < <= > >= <=>   |   ^   &
 *   << >> <<< >>>   + -   * / // % %%   unary - + ~ !
 * / and % are unsigned, // and %% signed; >> is a logical shift, >>> an
 * arithmetic one.  Numbers: 123, 123d, 0x1f, 1fh, $1f, 0h1f, 17q, 17o, 0o17,
 * 0q17, 101b, 0b101, 101y, 0y101, with _ separators; 'abc' is a character
 * constant (little-endian).  Values carry a section term, an external
 * symbol term and up to two register terms (memory operands), so a - b of
 * two labels in one section is a plain number. */
#include "as.h"

/* ------------------------------------------------------------------ */
/* registers */
const RegInfo as_regs[] = {
    { "al", RC_GPR8, 0, 1 }, { "cl", RC_GPR8, 1, 1 }, { "dl", RC_GPR8, 2, 1 }, { "bl", RC_GPR8, 3, 1 },
    { "spl", RC_GPR8, 4, 1 }, { "bpl", RC_GPR8, 5, 1 }, { "sil", RC_GPR8, 6, 1 }, { "dil", RC_GPR8, 7, 1 },
    { "r8b", RC_GPR8, 8, 1 }, { "r9b", RC_GPR8, 9, 1 }, { "r10b", RC_GPR8, 10, 1 }, { "r11b", RC_GPR8, 11, 1 },
    { "r12b", RC_GPR8, 12, 1 }, { "r13b", RC_GPR8, 13, 1 }, { "r14b", RC_GPR8, 14, 1 }, { "r15b", RC_GPR8, 15, 1 },
    { "ah", RC_GPR8H, 4, 1 }, { "ch", RC_GPR8H, 5, 1 }, { "dh", RC_GPR8H, 6, 1 }, { "bh", RC_GPR8H, 7, 1 },
    { "ax", RC_GPR16, 0, 2 }, { "cx", RC_GPR16, 1, 2 }, { "dx", RC_GPR16, 2, 2 }, { "bx", RC_GPR16, 3, 2 },
    { "sp", RC_GPR16, 4, 2 }, { "bp", RC_GPR16, 5, 2 }, { "si", RC_GPR16, 6, 2 }, { "di", RC_GPR16, 7, 2 },
    { "r8w", RC_GPR16, 8, 2 }, { "r9w", RC_GPR16, 9, 2 }, { "r10w", RC_GPR16, 10, 2 }, { "r11w", RC_GPR16, 11, 2 },
    { "r12w", RC_GPR16, 12, 2 }, { "r13w", RC_GPR16, 13, 2 }, { "r14w", RC_GPR16, 14, 2 }, { "r15w", RC_GPR16, 15, 2 },
    { "eax", RC_GPR32, 0, 4 }, { "ecx", RC_GPR32, 1, 4 }, { "edx", RC_GPR32, 2, 4 }, { "ebx", RC_GPR32, 3, 4 },
    { "esp", RC_GPR32, 4, 4 }, { "ebp", RC_GPR32, 5, 4 }, { "esi", RC_GPR32, 6, 4 }, { "edi", RC_GPR32, 7, 4 },
    { "r8d", RC_GPR32, 8, 4 }, { "r9d", RC_GPR32, 9, 4 }, { "r10d", RC_GPR32, 10, 4 }, { "r11d", RC_GPR32, 11, 4 },
    { "r12d", RC_GPR32, 12, 4 }, { "r13d", RC_GPR32, 13, 4 }, { "r14d", RC_GPR32, 14, 4 }, { "r15d", RC_GPR32, 15, 4 },
    { "rax", RC_GPR64, 0, 8 }, { "rcx", RC_GPR64, 1, 8 }, { "rdx", RC_GPR64, 2, 8 }, { "rbx", RC_GPR64, 3, 8 },
    { "rsp", RC_GPR64, 4, 8 }, { "rbp", RC_GPR64, 5, 8 }, { "rsi", RC_GPR64, 6, 8 }, { "rdi", RC_GPR64, 7, 8 },
    { "r8", RC_GPR64, 8, 8 }, { "r9", RC_GPR64, 9, 8 }, { "r10", RC_GPR64, 10, 8 }, { "r11", RC_GPR64, 11, 8 },
    { "r12", RC_GPR64, 12, 8 }, { "r13", RC_GPR64, 13, 8 }, { "r14", RC_GPR64, 14, 8 }, { "r15", RC_GPR64, 15, 8 },
    { "es", RC_SEG, 0, 2 }, { "cs", RC_SEG, 1, 2 }, { "ss", RC_SEG, 2, 2 }, { "ds", RC_SEG, 3, 2 },
    { "fs", RC_SEG, 4, 2 }, { "gs", RC_SEG, 5, 2 },
    { "cr0", RC_CR, 0, 0 }, { "cr1", RC_CR, 1, 0 }, { "cr2", RC_CR, 2, 0 }, { "cr3", RC_CR, 3, 0 },
    { "cr4", RC_CR, 4, 0 }, { "cr5", RC_CR, 5, 0 }, { "cr6", RC_CR, 6, 0 }, { "cr7", RC_CR, 7, 0 },
    { "cr8", RC_CR, 8, 0 },
    { "dr0", RC_DR, 0, 0 }, { "dr1", RC_DR, 1, 0 }, { "dr2", RC_DR, 2, 0 }, { "dr3", RC_DR, 3, 0 },
    { "dr4", RC_DR, 4, 0 }, { "dr5", RC_DR, 5, 0 }, { "dr6", RC_DR, 6, 0 }, { "dr7", RC_DR, 7, 0 },
    { "rip", RC_RIP, 0, 8 },
    { 0, 0, 0, 0 }
};

int reg_lookup(const char *s, u64 n)
{
    int i;
    if (n < 2 || n > 4) return -1;
    for (i = 0; as_regs[i].name; i++)
        if (xstrlen(as_regs[i].name) == n && !xstrncasecmp(as_regs[i].name, s, n)) return i;
    return -1;
}

/* ------------------------------------------------------------------ */
/* symbols */
static Map symmap;
Sym **as_symorder;
int   as_nsymorder;
static int capsymorder;
char *as_prevlabel;


Sym *sym_get(const char *name, u64 n)
{
    Sym *s = (Sym *)map_get(&symmap, name, n);
    if (s) return s;
    s = (Sym *)xalloc(sizeof(Sym));
    s->name = xstrndup(name, n);
    s->kind = SYM_UNDEF;
    s->seg = -1;
    s->order = -1;
    s->val.seg = -1;
    s->val.r1 = -1;
    s->val.r2 = -1;
    map_put(&symmap, name, n, s);
    return s;
}

void sym_note_order(Sym *s)
{
    if (s->order >= 0) return;
    if (as_nsymorder == capsymorder) {
        int nc = capsymorder ? capsymorder * 2 : 256;
        as_symorder = (Sym **)xgrow(as_symorder, sizeof(Sym *) * (u64)capsymorder, sizeof(Sym *) * (u64)nc);
        capsymorder = nc;
    }
    s->order = as_nsymorder;
    as_symorder[as_nsymorder++] = s;
}

/* an extern the file defines takes its place at the definition (nasm) */
void sym_move_order(Sym *s)
{
    int i;
    if (s->order < 0) { sym_note_order(s); return; }
    for (i = s->order; i + 1 < as_nsymorder; i++) {
        as_symorder[i] = as_symorder[i + 1];
        as_symorder[i]->order = i;
    }
    as_symorder[as_nsymorder - 1] = s;
    s->order = as_nsymorder - 1;
}

/* ".x" -> "<prevlabel>.x"; other names unchanged */
const char *local_name(const char *s, u64 n)
{
    if (n >= 2 && s[0] == '.' && s[1] != '.' && as_prevlabel) {
        u64 pl = xstrlen(as_prevlabel);
        char *d = (char *)xalloc(pl + n + 1);
        xmemcpy(d, as_prevlabel, pl);
        xmemcpy(d + pl, s, n);
        d[pl + n] = 0;
        return d;
    }
    return xstrndup(s, n);
}

/* ------------------------------------------------------------------ */
/* the tokenizer */

static int digval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'z') return c - 'a' + 10;
    if (c >= 'A' && c <= 'Z') return c - 'A' + 10;
    return 99;
}

/* s[0..n) (underscores removed) in base b; 1 on success */
static int conv_num(const char *s, u64 n, int b, u64 *out)
{
    u64 v = 0, i;
    int any = 0;
    for (i = 0; i < n; i++) {
        int d;
        if (s[i] == '_') continue;
        d = digval((u8)s[i]);
        if (d >= b) return 0;
        v = v * (u64)b + (u64)d;
        any = 1;
    }
    if (!any) return 0;
    *out = v;
    return 1;
}

static int parse_number(const char *s, u64 n, u64 *out)
{
    int last;
    if (n >= 1 && s[0] == '$') return conv_num(s + 1, n - 1, 16, out);
    if (n > 2 && s[0] == '0') {
        int p = xtolower((u8)s[1]);
        if ((p == 'x' || p == 'h') && conv_num(s + 2, n - 2, 16, out)) return 1;
        if ((p == 'b' || p == 'y') && conv_num(s + 2, n - 2, 2, out)) return 1;
        if ((p == 'o' || p == 'q') && conv_num(s + 2, n - 2, 8, out)) return 1;
        if ((p == 'd' || p == 't') && conv_num(s + 2, n - 2, 10, out)) return 1;
    }
    last = xtolower((u8)s[n - 1]);
    if (last == 'h') return conv_num(s, n - 1, 16, out);
    if (last == 'q' || last == 'o') return conv_num(s, n - 1, 8, out);
    if (last == 'b' || last == 'y') return conv_num(s, n - 1, 2, out);
    if (last == 'd' || last == 't') return conv_num(s, n - 1, 10, out);
    return conv_num(s, n, 10, out);
}

static void tl_push(TokList *tl, int *cap, int kind, const char *s, u64 n, u64 num)
{
    if (tl->n + 1 >= *cap) {
        int nc = *cap ? *cap * 2 : 32;
        tl->t = (Tok *)xgrow(tl->t, sizeof(Tok) * (u64)*cap, sizeof(Tok) * (u64)nc);
        *cap = nc;
    }
    tl->t[tl->n].kind = kind;
    tl->t[tl->n].s = s;
    tl->t[tl->n].n = n;
    tl->t[tl->n].num = num;
    tl->n++;
}

/* a quoted string at p (', " or `): the bytes into *out, *outn; returns the
 * length of the source text, or 0 if it is not closed */
static u64 scan_string(const char *p, const char **out, u64 *outn)
{
    char q = p[0];
    u64 i = 1;
    if (q != '`') {
        while (p[i] && p[i] != q) i++;
        if (!p[i]) return 0;
        *out = p + 1;
        *outn = i - 1;
        return i + 1;
    } else {
        Buf b;
        xmemset(&b, 0, sizeof(b));
        while (p[i] && p[i] != '`') {
            if (p[i] == '\\' && p[i + 1]) {
                int c = (u8)p[i + 1];
                i += 2;
                if (c == 'n') buf_byte(&b, 10);
                else if (c == 't') buf_byte(&b, 9);
                else if (c == 'r') buf_byte(&b, 13);
                else if (c == '0') buf_byte(&b, 0);
                else if (c == 'a') buf_byte(&b, 7);
                else if (c == 'b') buf_byte(&b, 8);
                else if (c == 'e') buf_byte(&b, 27);
                else if (c == 'f') buf_byte(&b, 12);
                else if (c == 'v') buf_byte(&b, 11);
                else if (c == 'x') {
                    int v = 0, k = 0;
                    while (k < 2 && digval((u8)p[i]) < 16) { v = v * 16 + digval((u8)p[i]); i++; k++; }
                    buf_byte(&b, v);
                } else buf_byte(&b, c);
            } else {
                buf_byte(&b, (u8)p[i]);
                i++;
            }
        }
        if (!p[i]) return 0;
        buf_byte(&b, 0);
        *out = (const char *)b.p;
        *outn = b.len - 1;
        return i + 1;
    }
}

int tokenize(const char *line, TokList *tl)
{
    const char *p = line;
    int cap = 0;
    tl->t = 0;
    tl->n = 0;
    tl->pos = 0;
    while (*p) {
        int c = (u8)*p;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v') { p++; continue; }
        if (c == ';') break;
        if ((c >= '0' && c <= '9') || (c == '$' && p[1] >= '0' && p[1] <= '9')) {
            const char *s = p;
            u64 v;
            p++;
            while (is_idchar((u8)*p) && *p != '$') p++;
            if (!parse_number(s, (u64)(p - s), &v)) {
                as_error("invalid number '", xstrndup(s, (u64)(p - s)), "'");
                return -1;
            }
            tl_push(tl, &cap, TK_NUM, s, (u64)(p - s), v);
            continue;
        }
        if (c == '$' && p[1] == '$') { tl_push(tl, &cap, TK_DOLLAR2, p, 2, 0); p += 2; continue; }
        if (c == '$' && is_idstart((u8)p[1])) {
            const char *s = ++p;
            while (is_idchar((u8)*p)) p++;
            tl_push(tl, &cap, TK_ID, s, (u64)(p - s), 0);
            continue;
        }
        if (c == '$') { tl_push(tl, &cap, TK_DOLLAR, p, 1, 0); p++; continue; }
        if (is_idstart(c)) {
            const char *s = p;
            while (is_idchar((u8)*p)) p++;
            tl_push(tl, &cap, TK_ID, s, (u64)(p - s), 0);
            continue;
        }
        if (c == '\'' || c == '"' || c == '`') {
            const char *s;
            u64 n, len = scan_string(p, &s, &n);
            if (!len) { as_error("unterminated string", "", ""); return -1; }
            tl_push(tl, &cap, TK_STR, s, n, 0);
            p += len;
            continue;
        }
        /* operators */
        {
            int k = TK_OTHER, len = 1;
            int c1 = (u8)p[1], c2 = c1 ? (u8)p[2] : 0;
            switch (c) {
            case '+': k = TK_PLUS; break;
            case '-': k = TK_MINUS; break;
            case '*': k = TK_STAR; break;
            case '/': if (c1 == '/') { k = TK_SLASH2; len = 2; } else k = TK_SLASH; break;
            case '%': if (c1 == '%') { k = TK_PERCENT2; len = 2; } else k = TK_PERCENT; break;
            case '<':
                if (c1 == '<' && c2 == '<') { k = TK_SHL; len = 3; }
                else if (c1 == '<') { k = TK_SHL; len = 2; }
                else if (c1 == '=' && c2 == '>') { k = TK_CMP3; len = 3; }
                else if (c1 == '=') { k = TK_LE; len = 2; }
                else if (c1 == '>') { k = TK_NE; len = 2; }
                else k = TK_LT;
                break;
            case '>':
                if (c1 == '>' && c2 == '>') { k = TK_SAR; len = 3; }
                else if (c1 == '>') { k = TK_SHR; len = 2; }
                else if (c1 == '=') { k = TK_GE; len = 2; }
                else k = TK_GT;
                break;
            case '=': if (c1 == '=') { k = TK_EQ; len = 2; } else k = TK_EQ; break;
            case '!': if (c1 == '=') { k = TK_NE; len = 2; } else k = TK_NOT; break;
            case '&': if (c1 == '&') { k = TK_LAND; len = 2; } else k = TK_AND; break;
            case '|': if (c1 == '|') { k = TK_LOR; len = 2; } else k = TK_OR; break;
            case '^': if (c1 == '^') { k = TK_LXOR; len = 2; } else k = TK_XOR; break;
            case '~': k = TK_TILDE; break;
            case '(': k = TK_LPAREN; break;
            case ')': k = TK_RPAREN; break;
            case '[': k = TK_LBRACK; break;
            case ']': k = TK_RBRACK; break;
            case ',': k = TK_COMMA; break;
            case ':': k = TK_COLON; break;
            case '?': k = TK_QUEST; break;
            default: k = TK_OTHER; break;
            }
            tl_push(tl, &cap, k, p, (u64)len, 0);
            p += len;
        }
    }
    tl_push(tl, &cap, TK_EOL, p, 0, 0);
    tl->n--;          /* the EOL token stays readable past the end */
    return 0;
}

/* ------------------------------------------------------------------ */
/* expression trees */
static Tok *peek(TokList *tl)
{
    return &tl->t[tl->pos];
}

static Expr *mk(int kind)
{
    Expr *e = (Expr *)xalloc(sizeof(Expr));
    e->kind = kind;
    e->reg = -1;
    return e;
}

static Expr *mkbin(int op, Expr *a, Expr *b)
{
    Expr *e = mk(EX_BIN);
    e->op = op;
    e->a = a;
    e->b = b;
    return e;
}

static int allow_regs_g;
static Expr *p_cond(TokList *tl);

static Expr *p_primary(TokList *tl)
{
    Tok *t = peek(tl);
    Expr *e;
    if (t->kind == TK_NUM) { tl->pos++; e = mk(EX_NUM); e->num = (i64)t->num; return e; }
    if (t->kind == TK_STR) {
        u64 v = 0, i;
        if (t->n > 8) as_warn("character constant too long", "", "");
        for (i = 0; i < t->n && i < 8; i++) v |= (u64)(u8)t->s[i] << (8 * i);
        tl->pos++;
        e = mk(EX_NUM);
        e->num = (i64)v;
        return e;
    }
    if (t->kind == TK_DOLLAR) { tl->pos++; return mk(EX_HERE); }
    if (t->kind == TK_DOLLAR2) { tl->pos++; return mk(EX_BASE); }
    if (t->kind == TK_LPAREN) {
        tl->pos++;
        e = p_cond(tl);
        if (!e) return 0;
        if (peek(tl)->kind != TK_RPAREN) { as_error("expecting ')'", "", ""); return 0; }
        tl->pos++;
        return e;
    }
    if (t->kind == TK_ID) {
        int r = reg_lookup(t->s, t->n);
        if (r >= 0) {
            if (!allow_regs_g) { as_error("register '", xstrndup(t->s, t->n), "' in an expression"); return 0; }
            tl->pos++;
            e = mk(EX_REG);
            e->reg = r;
            return e;
        }
        tl->pos++;
        e = mk(EX_SYM);
        {
            const char *nm = local_name(t->s, t->n);
            e->sym = sym_get(nm, xstrlen(nm));
        }
        return e;
    }
    if (t->kind == TK_EOL) as_error("expression expected", "", "");
    else as_error("unexpected '", xstrndup(t->s, t->n ? t->n : 1), "' in an expression");
    return 0;
}

static Expr *p_unary(TokList *tl)
{
    Tok *t = peek(tl);
    if (t->kind == TK_MINUS || t->kind == TK_PLUS || t->kind == TK_TILDE || t->kind == TK_NOT) {
        Expr *e, *a;
        tl->pos++;
        a = p_unary(tl);
        if (!a) return 0;
        if (t->kind == TK_PLUS) return a;
        e = mk(EX_UN);
        e->op = t->kind;
        e->a = a;
        return e;
    }
    return p_primary(tl);
}

static Expr *p_mul(TokList *tl)
{
    Expr *a = p_unary(tl);
    while (a) {
        int k = peek(tl)->kind;
        Expr *b;
        if (k != TK_STAR && k != TK_SLASH && k != TK_SLASH2 && k != TK_PERCENT && k != TK_PERCENT2) break;
        tl->pos++;
        b = p_unary(tl);
        if (!b) return 0;
        a = mkbin(k, a, b);
    }
    return a;
}

static Expr *p_add(TokList *tl)
{
    Expr *a = p_mul(tl);
    while (a) {
        int k = peek(tl)->kind;
        Expr *b;
        if (k != TK_PLUS && k != TK_MINUS) break;
        tl->pos++;
        b = p_mul(tl);
        if (!b) return 0;
        a = mkbin(k, a, b);
    }
    return a;
}

static Expr *p_shift(TokList *tl)
{
    Expr *a = p_add(tl);
    while (a) {
        int k = peek(tl)->kind;
        Expr *b;
        if (k != TK_SHL && k != TK_SHR && k != TK_SAR) break;
        tl->pos++;
        b = p_add(tl);
        if (!b) return 0;
        a = mkbin(k, a, b);
    }
    return a;
}

static Expr *p_band(TokList *tl)
{
    Expr *a = p_shift(tl);
    while (a && peek(tl)->kind == TK_AND) {
        Expr *b;
        tl->pos++;
        b = p_shift(tl);
        if (!b) return 0;
        a = mkbin(TK_AND, a, b);
    }
    return a;
}

static Expr *p_bxor(TokList *tl)
{
    Expr *a = p_band(tl);
    while (a && peek(tl)->kind == TK_XOR) {
        Expr *b;
        tl->pos++;
        b = p_band(tl);
        if (!b) return 0;
        a = mkbin(TK_XOR, a, b);
    }
    return a;
}

static Expr *p_bor(TokList *tl)
{
    Expr *a = p_bxor(tl);
    while (a && peek(tl)->kind == TK_OR) {
        Expr *b;
        tl->pos++;
        b = p_bxor(tl);
        if (!b) return 0;
        a = mkbin(TK_OR, a, b);
    }
    return a;
}

static Expr *p_cmp(TokList *tl)
{
    Expr *a = p_bor(tl);
    while (a) {
        int k = peek(tl)->kind;
        Expr *b;
        if (k != TK_EQ && k != TK_NE && k != TK_LT && k != TK_LE && k != TK_GT && k != TK_GE && k != TK_CMP3) break;
        tl->pos++;
        b = p_bor(tl);
        if (!b) return 0;
        a = mkbin(k, a, b);
    }
    return a;
}

static Expr *p_land(TokList *tl)
{
    Expr *a = p_cmp(tl);
    while (a && peek(tl)->kind == TK_LAND) {
        Expr *b;
        tl->pos++;
        b = p_cmp(tl);
        if (!b) return 0;
        a = mkbin(TK_LAND, a, b);
    }
    return a;
}

static Expr *p_lxor(TokList *tl)
{
    Expr *a = p_land(tl);
    while (a && peek(tl)->kind == TK_LXOR) {
        Expr *b;
        tl->pos++;
        b = p_land(tl);
        if (!b) return 0;
        a = mkbin(TK_LXOR, a, b);
    }
    return a;
}

static Expr *p_lor(TokList *tl)
{
    Expr *a = p_lxor(tl);
    while (a && peek(tl)->kind == TK_LOR) {
        Expr *b;
        tl->pos++;
        b = p_lxor(tl);
        if (!b) return 0;
        a = mkbin(TK_LOR, a, b);
    }
    return a;
}

static Expr *p_cond(TokList *tl)
{
    Expr *a = p_lor(tl);
    if (a && peek(tl)->kind == TK_QUEST) {
        Expr *e = mk(EX_COND), *b, *c;
        tl->pos++;
        b = p_cond(tl);
        if (!b) return 0;
        if (peek(tl)->kind != TK_COLON) { as_error("expecting ':' in ?:", "", ""); return 0; }
        tl->pos++;
        c = p_cond(tl);
        if (!c) return 0;
        e->a = a;
        e->b = b;
        e->c = c;
        return e;
    }
    return a;
}

Expr *parse_expr(TokList *tl, int allow_regs)
{
    Expr *e;
    int save = allow_regs_g;
    allow_regs_g = allow_regs;
    e = p_cond(tl);
    allow_regs_g = save;
    return e;
}


/* ------------------------------------------------------------------ */
/* evaluation */
void val_abs(Val *v, i64 n)
{
    xmemset(v, 0, sizeof(Val));
    v->off = n;
    v->seg = -1;
    v->r1 = -1;
    v->r2 = -1;
}

int val_is_simple(Val *v)
{
    return !v->bad && (v->scoef == 0 || v->seg < 0) && v->ecoef == 0 && v->r1 < 0 && v->r2 < 0;
}

int val_is_abs(Val *v)
{
    return val_is_simple(v) && !v->unknown;
}

static void add_reg(Val *v, int r, int s)
{
    if (s == 0) return;
    if (v->r1 == r) { v->s1 += s; if (!v->s1) { v->r1 = v->r2; v->s1 = v->s2; v->r2 = -1; v->s2 = 0; } return; }
    if (v->r2 == r) { v->s2 += s; if (!v->s2) { v->r2 = -1; } return; }
    if (v->r1 < 0) { v->r1 = r; v->s1 = s; return; }
    if (v->r2 < 0) { v->r2 = r; v->s2 = s; return; }
    v->bad = 1;
}

/* a += k * b */
static void val_addmul(Val *a, Val *b, i64 k)
{
    a->off += k * b->off;
    a->unknown |= b->unknown;
    a->bad |= b->bad;
    if (b->scoef && b->seg >= 0) {
        if (a->scoef == 0 || a->seg < 0) { a->seg = b->seg; a->scoef = (int)(k * b->scoef); }
        else if (a->seg == b->seg) a->scoef += (int)(k * b->scoef);
        else a->bad = 1;
        if (a->scoef == 0) a->seg = -1;
    }
    if (b->ecoef && b->ext) {
        if (a->ecoef == 0 || !a->ext) { a->ext = b->ext; a->ecoef = (int)(k * b->ecoef); }
        else if (a->ext == b->ext) a->ecoef += (int)(k * b->ecoef);
        else a->bad = 1;
        if (a->ecoef == 0) a->ext = 0;
    }
    if (b->r1 >= 0) add_reg(a, b->r1, (int)(k * b->s1));
    if (b->r2 >= 0) add_reg(a, b->r2, (int)(k * b->s2));
}

static void val_scale(Val *v, i64 k)
{
    v->off *= k;
    v->scoef = (int)(v->scoef * k);
    if (!v->scoef) v->seg = -1;
    v->ecoef = (int)(v->ecoef * k);
    if (!v->ecoef) v->ext = 0;
    if (v->r1 >= 0) v->s1 = (int)(v->s1 * k);
    if (v->r2 >= 0) v->s2 = (int)(v->s2 * k);
}

int as_cur_sec = -1;
u64 as_cur_off;
u64 as_here;
int as_pass;
int as_final;
int as_bits = 16;
int as_fmt_elf;

static void eval_sym(Sym *s, Val *out)
{
    val_abs(out, 0);
    s->referenced = 1;
    if (s->kind == SYM_LABEL && s->defpass) {
        out->off = s->off;
        out->seg = s->seg;
        out->scoef = 1;
        return;
    }
    if (s->kind == SYM_EQU && s->defpass) {
        *out = s->val;
        return;
    }
    if (s->kind == SYM_EXTERN) {
        out->ext = s;
        out->ecoef = 1;
        return;
    }
    out->unknown = 1;
    if (as_final) as_error("symbol `", s->name, "' not defined");
}

void eval_expr(Expr *e, Val *out)
{
    Val a, b;
    val_abs(out, 0);
    switch (e->kind) {
    case EX_NUM:
        out->off = e->num;
        return;
    case EX_SYM:
        eval_sym(e->sym, out);
        return;
    case EX_HERE:
        out->seg = as_cur_section();
        out->scoef = 1;
        out->off = (i64)as_here;
        return;
    case EX_BASE:
        out->seg = as_cur_section();
        out->scoef = 1;
        out->off = 0;
        return;
    case EX_REG:
        out->r1 = e->reg;
        out->s1 = 1;
        return;
    case EX_COND:
        eval_expr(e->a, &a);
        if (!val_is_simple(&a)) { as_error("?: condition is not a number", "", ""); out->bad = 1; return; }
        if (a.off) eval_expr(e->b, out);
        else eval_expr(e->c, out);
        out->unknown |= a.unknown;
        return;
    case EX_UN:
        eval_expr(e->a, &a);
        if (e->op == TK_MINUS) { *out = a; val_scale(out, -1); return; }
        if (!val_is_simple(&a)) { out->bad = 1; out->unknown = a.unknown; return; }
        out->unknown = a.unknown;
        if (e->op == TK_TILDE) out->off = ~a.off;
        else out->off = a.off ? 0 : 1;
        return;
    case EX_BIN:
        break;
    default:
        out->bad = 1;
        return;
    }
    eval_expr(e->a, &a);
    eval_expr(e->b, &b);
    if (e->op == TK_PLUS) { *out = a; val_addmul(out, &b, 1); return; }
    if (e->op == TK_MINUS) { *out = a; val_addmul(out, &b, -1); return; }
    if (e->op == TK_STAR) {
        if (val_is_simple(&b)) { *out = a; val_scale(out, b.off); out->unknown |= b.unknown; return; }
        if (val_is_simple(&a)) { *out = b; val_scale(out, a.off); out->unknown |= a.unknown; return; }
        out->bad = 1;
        return;
    }
    if (!val_is_simple(&a) || !val_is_simple(&b)) {
        out->unknown = a.unknown | b.unknown;
        if (!out->unknown) out->bad = 1;
        return;
    }
    out->unknown = a.unknown | b.unknown;
    switch (e->op) {
    case TK_SLASH:
    case TK_SLASH2:
    case TK_PERCENT:
    case TK_PERCENT2:
        if (b.off == 0) {
            if (!out->unknown) as_error("division by zero", "", "");
            return;
        }
        if (e->op == TK_SLASH) out->off = (i64)((u64)a.off / (u64)b.off);
        else if (e->op == TK_PERCENT) out->off = (i64)((u64)a.off % (u64)b.off);
        else {
            u64 ua = a.off < 0 ? (u64)0 - (u64)a.off : (u64)a.off;
            u64 ub = b.off < 0 ? (u64)0 - (u64)b.off : (u64)b.off;
            u64 r;
            int neg;
            if (e->op == TK_SLASH2) { r = ua / ub; neg = (a.off < 0) != (b.off < 0); }
            else { r = ua % ub; neg = a.off < 0; }
            out->off = neg ? (i64)((u64)0 - r) : (i64)r;
        }
        return;
    case TK_SHL: out->off = (b.off >= 64 || b.off < 0) ? 0 : (i64)((u64)a.off << b.off); return;
    case TK_SHR: out->off = (b.off >= 64 || b.off < 0) ? 0 : (i64)((u64)a.off >> b.off); return;
    case TK_SAR: out->off = (b.off >= 64 || b.off < 0) ? (a.off < 0 ? -1 : 0) : (a.off >> b.off); return;
    case TK_AND: out->off = a.off & b.off; return;
    case TK_OR: out->off = a.off | b.off; return;
    case TK_XOR: out->off = a.off ^ b.off; return;
    case TK_EQ: out->off = a.off == b.off; return;
    case TK_NE: out->off = a.off != b.off; return;
    case TK_LT: out->off = a.off < b.off; return;
    case TK_LE: out->off = a.off <= b.off; return;
    case TK_GT: out->off = a.off > b.off; return;
    case TK_GE: out->off = a.off >= b.off; return;
    case TK_CMP3: out->off = a.off < b.off ? -1 : (a.off > b.off ? 1 : 0); return;
    case TK_LAND: out->off = (a.off != 0) && (b.off != 0); return;
    case TK_LOR: out->off = (a.off != 0) || (b.off != 0); return;
    case TK_LXOR: out->off = (a.off != 0) != (b.off != 0); return;
    default: out->bad = 1; return;
    }
}
