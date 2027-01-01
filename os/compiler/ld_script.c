/* ld_script.c -- the linker script subset kernel/linker.ld and
 * compiler/linker.ld use, with GNU ld's meaning:
 *
 *   ENTRY(sym)  OUTPUT_FORMAT(..)  OUTPUT_ARCH(..)  (the last two ignored)
 *   SECTIONS {
 *     . = expr;   sym = expr;   . += expr;   PROVIDE(sym = expr);
 *     NAME [addr] [(NOLOAD)] : [AT(lma)] [ALIGN(n)] { items } [=fill]
 *     /DISCARD/ : { items }
 *   }
 *   items: [KEEP(] filepat(secpat ...) [)]   *(COMMON)   sym = .;
 *          . = ALIGN(n);   BYTE/SHORT/LONG/QUAD(expr)   SORT(..) of a pattern
 *          SORT_BY_NAME(..)  SORT_BY_INIT_PRIORITY(..)  SORT_NONE(..)
 *          PROVIDE(sym = e)  PROVIDE_HIDDEN(sym = e)  HIDDEN(sym = e)
 *   expressions: numbers (0x.., ..K, ..M), ., symbols, + - * / % << >> & |
 *          ~ ! == != < > <= >= && || ?:, ALIGN(a) ALIGN(e,a) ADDR(s)
 *          SIZEOF(s) LOADADDR(s) MAX MIN ABSOLUTE DEFINED SIZEOF_HEADERS
 *          CONSTANT(MAXPAGESIZE|COMMONPAGESIZE) SEGMENT_START("..", e)
 *
 * Input sections go to the first statement (in script order) whose
 * pattern matches them, files in command-line order, sections in file
 * order; the layout walk then places them at their alignment. */
#include "ld.h"

extern int ld_program;

enum { SE_NUM = 1, SE_DOT, SE_SYM, SE_UN, SE_BIN, SE_COND, SE_CALL };

typedef struct SExpr SExpr;
struct SExpr {
    int    kind;
    int    op;            /* operator char or code */
    u64    num;
    char  *name;          /* SE_SYM, SE_CALL */
    SExpr *a, *b, *c;
};

enum { SS_ASSIGN = 1, SS_OSEC, SS_INPUT, SS_DATA, SS_ASSERT };

typedef struct SStmt SStmt;
struct SStmt {
    int     kind;
    /* SS_ASSIGN */
    char   *sym;          /* "." for dot */
    int     op;           /* '=' or the operator of op= */
    SExpr  *e;
    int     provide;
    int     hidden;       /* PROVIDE_HIDDEN, HIDDEN: STV_HIDDEN */
    /* SS_OSEC */
    char   *name;
    SExpr  *addr, *at, *alignx;
    int     noload, discard;
    SStmt **body;
    int     nbody;
    OSec   *os;
    int     kept;
    /* SS_INPUT */
    char   *filepat;
    char  **secpats;
    int     nsecpats;
    char  **exclude;
    int     nexclude;
    int     common;
    int     sort;         /* 1 by name, 2 by init priority */
    ISec  **in;
    int     nin, capin;
    /* SS_DATA */
    int     dsize;
};

static SStmt **top;
static int     ntop;
static int     topcap;
static int     have_sections;

/* ------------------------------------------------------------------ */
/* the lexer */
static const char *src;
static const char *sp;
static const char *spath;
static int lineno = 1;

static void serr(const char *a, const char *b)
{
    char num[24];
    fmt_i64(num, lineno);
    ld_error(spath, xstrcat3(":", num, ": "), xstrcat3(a, b, ""));
}

static void skip_ws(void)
{
    for (;;) {
        while (*sp == ' ' || *sp == '\t' || *sp == '\r' || *sp == '\n') {
            if (*sp == '\n') lineno++;
            sp++;
        }
        if (sp[0] == '/' && sp[1] == '*') {
            sp += 2;
            while (*sp && !(sp[0] == '*' && sp[1] == '/')) {
                if (*sp == '\n') lineno++;
                sp++;
            }
            if (*sp) sp += 2;
            continue;
        }
        if (sp[0] == '#') {
            while (*sp && *sp != '\n') sp++;
            continue;
        }
        break;
    }
}

static int peekc(void)
{
    skip_ws();
    return (u8)*sp;
}

static int accept(const char *s)
{
    u64 n = xstrlen(s);
    skip_ws();
    if (!xstrncmp(sp, s, n)) {
        sp += n;
        return 1;
    }
    return 0;
}

static int expect(const char *s)
{
    if (accept(s)) return 1;
    serr("expected ", s);
    return 0;
}

static int is_namec(int c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '.' ||
           c == '$';
}

/* a name in a pattern or section-name position: anything up to a delimiter */
static char *word(void)
{
    const char *s;
    skip_ws();
    s = sp;
    while (*sp && !(*sp == ' ' || *sp == '\t' || *sp == '\r' || *sp == '\n' || *sp == '(' || *sp == ')' ||
                    *sp == '{' || *sp == '}' || *sp == ';' || *sp == ',' || *sp == '=' || *sp == ':' ||
                    *sp == '"')) {
        if (sp[0] == '/' && sp[1] == '*') break;
        sp++;
    }
    if (*sp == '"' && sp == s) {
        sp++;
        s = sp;
        while (*sp && *sp != '"') sp++;
        {
            char *r = xstrndup(s, (u64)(sp - s));
            if (*sp) sp++;
            return r;
        }
    }
    if (sp == s) return 0;
    return xstrndup(s, (u64)(sp - s));
}

/* an identifier in an expression */
static char *ident(void)
{
    const char *s;
    skip_ws();
    s = sp;
    if (*sp == '"') {
        sp++;
        s = sp;
        while (*sp && *sp != '"') sp++;
        {
            char *r = xstrndup(s, (u64)(sp - s));
            if (*sp) sp++;
            return r;
        }
    }
    while (is_namec((u8)*sp)) sp++;
    if (sp == s) return 0;
    return xstrndup(s, (u64)(sp - s));
}

/* ------------------------------------------------------------------ */
/* expressions */
static SExpr *mk(int kind)
{
    SExpr *e = (SExpr *)xalloc(sizeof(SExpr));
    e->kind = kind;
    return e;
}

static SExpr *p_cond(void);

static SExpr *p_primary(void)
{
    SExpr *e;
    int c = peekc();
    if (c == '(') {
        sp++;
        e = p_cond();
        expect(")");
        return e;
    }
    if (c >= '0' && c <= '9') {
        u64 v = 0;
        int base = 10;
        if (sp[0] == '0' && (sp[1] == 'x' || sp[1] == 'X')) { base = 16; sp += 2; }
        else if (sp[0] == '0' && sp[1] >= '0' && sp[1] <= '7') { base = 8; sp++; }
        for (;;) {
            int ch = (u8)*sp, d;
            if (ch >= '0' && ch <= '9') d = ch - '0';
            else if (base == 16 && ch >= 'a' && ch <= 'f') d = ch - 'a' + 10;
            else if (base == 16 && ch >= 'A' && ch <= 'F') d = ch - 'A' + 10;
            else break;
            if (d >= base) break;
            v = v * (u64)base + (u64)d;
            sp++;
        }
        if (*sp == 'K' || *sp == 'k') { v *= 1024; sp++; }
        else if (*sp == 'M' || *sp == 'm') { v *= 1024 * 1024; sp++; }
        e = mk(SE_NUM);
        e->num = v;
        return e;
    }
    if (c == '.' && !is_namec((u8)sp[1])) {
        sp++;
        return mk(SE_DOT);
    }
    {
        char *n = ident();
        if (!n) { serr("expression expected", ""); return mk(SE_NUM); }
        if (peekc() == '(') {
            sp++;
            e = mk(SE_CALL);
            e->name = n;
            if (!xstrcmp(n, "ADDR") || !xstrcmp(n, "SIZEOF") || !xstrcmp(n, "LOADADDR") || !xstrcmp(n, "DEFINED") ||
                !xstrcmp(n, "CONSTANT") || !xstrcmp(n, "ALIGNOF")) {
                SExpr *a = mk(SE_SYM);
                a->name = word();
                e->a = a;
            } else if (!xstrcmp(n, "SEGMENT_START")) {
                SExpr *a = mk(SE_SYM);
                a->name = word();
                e->a = a;
                expect(",");
                e->b = p_cond();
            } else {
                e->a = p_cond();
                if (accept(",")) e->b = p_cond();
            }
            expect(")");
            return e;
        }
        if (!xstrcmp(n, "SIZEOF_HEADERS")) {
            e = mk(SE_CALL);
            e->name = n;
            return e;
        }
        e = mk(SE_SYM);
        e->name = n;
        return e;
    }
}

static SExpr *p_unary(void)
{
    int c = peekc();
    if (c == '-' || c == '~' || c == '!' || c == '+') {
        SExpr *e;
        sp++;
        if (c == '+') return p_unary();
        e = mk(SE_UN);
        e->op = c;
        e->a = p_unary();
        return e;
    }
    return p_primary();
}

static SExpr *bin(int op, SExpr *a, SExpr *b)
{
    SExpr *e = mk(SE_BIN);
    e->op = op;
    e->a = a;
    e->b = b;
    return e;
}

/* binary operator codes for the two-character ones */
enum { OP_SHL = 256, OP_SHR, OP_EQ, OP_NE, OP_LE, OP_GE, OP_LAND, OP_LOR };

static SExpr *p_mul(void)
{
    SExpr *e = p_unary();
    for (;;) {
        int c = peekc();
        if ((c == '*' || c == '/' || c == '%') && sp[1] != '=') { sp++; e = bin(c, e, p_unary()); }
        else return e;
    }
}

static SExpr *p_add(void)
{
    SExpr *e = p_mul();
    for (;;) {
        int c = peekc();
        if ((c == '+' || c == '-') && sp[1] != '=') { sp++; e = bin(c, e, p_mul()); }
        else return e;
    }
}

static SExpr *p_shift(void)
{
    SExpr *e = p_add();
    for (;;) {
        skip_ws();
        if (sp[0] == '<' && sp[1] == '<' && sp[2] != '=') { sp += 2; e = bin(OP_SHL, e, p_add()); }
        else if (sp[0] == '>' && sp[1] == '>' && sp[2] != '=') { sp += 2; e = bin(OP_SHR, e, p_add()); }
        else return e;
    }
}

static SExpr *p_rel(void)
{
    SExpr *e = p_shift();
    for (;;) {
        skip_ws();
        if (sp[0] == '<' && sp[1] == '=') { sp += 2; e = bin(OP_LE, e, p_shift()); }
        else if (sp[0] == '>' && sp[1] == '=') { sp += 2; e = bin(OP_GE, e, p_shift()); }
        else if (sp[0] == '<' && sp[1] != '<') { sp++; e = bin('<', e, p_shift()); }
        else if (sp[0] == '>' && sp[1] != '>') { sp++; e = bin('>', e, p_shift()); }
        else return e;
    }
}

static SExpr *p_eq(void)
{
    SExpr *e = p_rel();
    for (;;) {
        skip_ws();
        if (sp[0] == '=' && sp[1] == '=') { sp += 2; e = bin(OP_EQ, e, p_rel()); }
        else if (sp[0] == '!' && sp[1] == '=') { sp += 2; e = bin(OP_NE, e, p_rel()); }
        else return e;
    }
}

static SExpr *p_band(void)
{
    SExpr *e = p_eq();
    for (;;) {
        skip_ws();
        if (sp[0] == '&' && sp[1] != '&' && sp[1] != '=') { sp++; e = bin('&', e, p_eq()); }
        else return e;
    }
}

static SExpr *p_bor(void)
{
    SExpr *e = p_band();
    for (;;) {
        skip_ws();
        if (sp[0] == '|' && sp[1] != '|' && sp[1] != '=') { sp++; e = bin('|', e, p_band()); }
        else return e;
    }
}

static SExpr *p_land(void)
{
    SExpr *e = p_bor();
    for (;;) {
        skip_ws();
        if (sp[0] == '&' && sp[1] == '&') { sp += 2; e = bin(OP_LAND, e, p_bor()); }
        else return e;
    }
}

static SExpr *p_lor(void)
{
    SExpr *e = p_land();
    for (;;) {
        skip_ws();
        if (sp[0] == '|' && sp[1] == '|') { sp += 2; e = bin(OP_LOR, e, p_land()); }
        else return e;
    }
}

static SExpr *p_cond(void)
{
    SExpr *e = p_lor();
    if (peekc() == '?') {
        SExpr *c = mk(SE_COND);
        sp++;
        c->a = e;
        c->b = p_cond();
        expect(":");
        c->c = p_cond();
        return c;
    }
    return e;
}

/* ------------------------------------------------------------------ */
/* statements */
static SStmt *stmt_new(int kind)
{
    SStmt *s = (SStmt *)xalloc(sizeof(SStmt));
    s->kind = kind;
    return s;
}

static void push(SStmt ***list, int *n, int *cap, SStmt *s)
{
    if (*n == *cap) {
        int nc = *cap ? *cap * 2 : 16;
        *list = (SStmt **)xgrow(*list, sizeof(SStmt *) * (u64)*cap, sizeof(SStmt *) * (u64)nc);
        *cap = nc;
    }
    (*list)[(*n)++] = s;
}

/* after a name: = += -= *= /= <<= >>= &= |= */
static SStmt *parse_assign_rest(char *name)
{
    SStmt *s = stmt_new(SS_ASSIGN);
    skip_ws();
    s->sym = name;
    if (sp[0] == '=' && sp[1] != '=') { sp++; s->op = '='; }
    else if ((sp[0] == '+' || sp[0] == '-' || sp[0] == '*' || sp[0] == '/' || sp[0] == '&' || sp[0] == '|') && sp[1] == '=') {
        s->op = sp[0];
        sp += 2;
    } else if (sp[0] == '<' && sp[1] == '<' && sp[2] == '=') { s->op = OP_SHL; sp += 3; }
    else if (sp[0] == '>' && sp[1] == '>' && sp[2] == '=') { s->op = OP_SHR; sp += 3; }
    else { serr("assignment expected after ", name); return 0; }
    s->e = p_cond();
    return s;
}

/* w is PROVIDE, PROVIDE_HIDDEN or HIDDEN */
static SStmt *parse_provide(const char *w)
{
    SStmt *s;
    char *n;
    expect("(");
    n = ident();
    if (!n) { serr("symbol expected in PROVIDE", ""); return 0; }
    s = parse_assign_rest(n);
    if (!s) return 0;
    s->provide = w[0] == 'P';
    s->hidden = w[0] == 'H' || !xstrcmp(w, "PROVIDE_HIDDEN");
    expect(")");
    accept(";");
    return s;
}

static int sort_kind(const char *w)
{
    if (!xstrcmp(w, "SORT") || !xstrcmp(w, "SORT_BY_NAME")) return 1;
    if (!xstrcmp(w, "SORT_BY_INIT_PRIORITY")) return 2;
    if (!xstrcmp(w, "SORT_NONE") || !xstrcmp(w, "SORT_BY_ALIGNMENT")) return 3;
    return 0;
}

static int parse_input(SStmt *s, int keep)
{
    char *w;
    (void)keep;
    int depth = 0;
    w = word();
    if (!w) { serr("input section description expected", ""); return -1; }
    if (sort_kind(w)) {
        /* SORT(file pattern): sections sorted by name (or kept in order) */
        expect("(");
        if (sort_kind(w) != 3) s->sort = 1;
        if (parse_input(s, keep) != 0) return -1;
        expect(")");
        return 0;
    }
    s->filepat = w;
    if (!accept("(")) {
        /* a bare file name: all of its sections */
        s->secpats = (char **)xalloc(sizeof(char *));
        s->secpats[0] = xstrdup("*");
        s->nsecpats = 1;
        return 0;
    }
    for (;;) {
        int c = peekc();
        if (c == ')') {
            sp++;
            if (depth) { depth--; continue; }
            break;
        }
        if (!c) { serr("unterminated input section list", ""); return -1; }
        w = word();
        if (!w) { serr("section pattern expected", ""); return -1; }
        if (!xstrcmp(w, "EXCLUDE_FILE")) {
            expect("(");
            while (peekc() != ')' && peekc()) {
                char *x = word();
                s->exclude = (char **)xgrow(s->exclude, sizeof(char *) * (u64)s->nexclude,
                                            sizeof(char *) * (u64)(s->nexclude + 1));
                s->exclude[s->nexclude++] = x;
            }
            expect(")");
            continue;
        }
        if (sort_kind(w)) {
            /* SORT..(patterns): the statement's sections are sorted */
            int k = sort_kind(w);
            expect("(");
            depth++;
            if (k != 3) s->sort = k;
            continue;
        }
        if (!xstrcmp(w, "COMMON")) s->common = 1;
        s->secpats = (char **)xgrow(s->secpats, sizeof(char *) * (u64)s->nsecpats,
                                    sizeof(char *) * (u64)(s->nsecpats + 1));
        s->secpats[s->nsecpats++] = w;
        accept(",");
    }
    return 0;
}

static SStmt *parse_osec(char *name)
{
    SStmt *s = stmt_new(SS_OSEC);
    int cap = 0;
    s->name = name;
    s->discard = !xstrcmp(name, "/DISCARD/");
    /* [addr] [(NOLOAD)] : */
    if (peekc() != ':') {
        if (peekc() == '(' ) {
            const char *save = sp;
            sp++;
            if (accept("NOLOAD")) { expect(")"); s->noload = 1; }
            else { sp = save; s->addr = p_cond(); }
        } else s->addr = p_cond();
        if (peekc() == '(') {
            sp++;
            if (accept("NOLOAD")) s->noload = 1;
            else if (accept("COPY") || accept("INFO") || accept("DSECT") || accept("OVERLAY")) s->noload = 1;
            expect(")");
        }
    }
    expect(":");
    for (;;) {
        if (accept("AT(")) { s->at = p_cond(); expect(")"); continue; }
        if (accept("ALIGN(")) { s->alignx = p_cond(); expect(")"); continue; }
        if (accept("SUBALIGN(")) { p_cond(); expect(")"); serr("SUBALIGN is not supported", ""); continue; }
        break;
    }
    expect("{");
    for (;;) {
        int c = peekc();
        char *w;
        SStmt *it = 0;
        if (c == '}') { sp++; break; }
        if (!c) { serr("unterminated output section", ""); return 0; }
        if (c == ';') { sp++; continue; }
        if (c == '.' && !is_namec((u8)sp[1])) {
            sp++;
            it = parse_assign_rest(xstrdup("."));
            accept(";");
        } else {
            const char *save = sp;
            w = ident();
            if (w && (!xstrcmp(w, "PROVIDE") || !xstrcmp(w, "PROVIDE_HIDDEN") || !xstrcmp(w, "HIDDEN"))) {
                it = parse_provide(w);
            } else if (w && (!xstrcmp(w, "BYTE") || !xstrcmp(w, "SHORT") || !xstrcmp(w, "LONG") ||
                             !xstrcmp(w, "QUAD") || !xstrcmp(w, "SQUAD"))) {
                it = stmt_new(SS_DATA);
                it->dsize = w[0] == 'B' ? 1 : (w[0] == 'S' && w[1] == 'H' ? 2 : (w[0] == 'L' ? 4 : 8));
                expect("(");
                it->e = p_cond();
                expect(")");
                accept(";");
            } else if (w && (!xstrcmp(w, "FILL") || !xstrcmp(w, "ASSERT"))) {
                expect("(");
                p_cond();
                if (accept(",")) word();
                expect(")");
                accept(";");
                if (w[0] == 'F') serr("FILL is not supported", "");
                continue;
            } else if (w && !xstrcmp(w, "CONSTRUCTORS")) {
                continue;
            } else if (w && !xstrcmp(w, "KEEP")) {
                expect("(");
                it = stmt_new(SS_INPUT);
                if (parse_input(it, 1) != 0) return 0;
                expect(")");
            } else {
                skip_ws();
                if (w && is_namec((u8)w[0]) && ((sp[0] == '=' && sp[1] != '=') ||
                    ((sp[0] == '+' || sp[0] == '-' || sp[0] == '*' || sp[0] == '/' || sp[0] == '&' || sp[0] == '|') && sp[1] == '=') ||
                    (sp[0] == '<' && sp[1] == '<' && sp[2] == '=') || (sp[0] == '>' && sp[1] == '>' && sp[2] == '='))) {
                    it = parse_assign_rest(w);
                    accept(";");
                } else {
                    sp = save;
                    it = stmt_new(SS_INPUT);
                    if (parse_input(it, 0) != 0) return 0;
                }
            }
        }
        if (!it) return 0;
        push(&s->body, &s->nbody, &cap, it);
    }
    /* > region, AT> region, :phdr, =fill */
    for (;;) {
        skip_ws();
        if (sp[0] == '>' ) { sp++; word(); continue; }
        if (!xstrncmp(sp, "AT>", 3)) { sp += 3; word(); continue; }
        if (sp[0] == ':' ) { sp++; word(); continue; }
        if (sp[0] == '=' ) { sp++; p_cond(); serr("=fill is not supported", ""); continue; }
        break;
    }
    accept(",");
    return s;
}

static int parse_sections(void)
{
    have_sections = 1;
    expect("{");
    for (;;) {
        int c = peekc();
        SStmt *s = 0;
        char *w;
        if (c == '}') { sp++; break; }
        if (!c) { serr("unterminated SECTIONS", ""); return -1; }
        if (c == ';') { sp++; continue; }
        if (c == '.' && !is_namec((u8)sp[1])) {
            sp++;
            s = parse_assign_rest(xstrdup("."));
            accept(";");
        } else {
            const char *save = sp;
            w = ident();
            if (w && (!xstrcmp(w, "PROVIDE") || !xstrcmp(w, "PROVIDE_HIDDEN") || !xstrcmp(w, "HIDDEN"))) {
                s = parse_provide(w);
            } else if (w && !xstrcmp(w, "ENTRY")) {
                expect("(");
                if (!ld_entry) ld_entry = ident();
                else ident();
                expect(")");
                continue;
            } else if (w && !xstrcmp(w, "ASSERT")) {
                expect("(");
                p_cond();
                if (accept(",")) word();
                expect(")");
                accept(";");
                continue;
            } else {
                skip_ws();
                if (w && ((sp[0] == '=' && sp[1] != '=') ||
                    ((sp[0] == '+' || sp[0] == '-' || sp[0] == '*' || sp[0] == '/' || sp[0] == '&' || sp[0] == '|') && sp[1] == '='))) {
                    s = parse_assign_rest(w);
                    accept(";");
                } else {
                    sp = save;
                    w = word();
                    if (!w) { serr("output section expected", ""); return -1; }
                    s = parse_osec(w);
                }
            }
        }
        if (!s) return -1;
        push(&top, &ntop, &topcap, s);
    }
    return 0;
}


/* GNU ld enters the script's symbols into its hash table before any
 * object's (which decides where they land in the output symtab) */
static void enter_script_syms(SStmt **list, int n)
{
    int i;
    for (i = 0; i < n; i++) {
        SStmt *s = list[i];
        if (s->kind == SS_ASSIGN && !s->provide && xstrcmp(s->sym, ".")) gsym_get(s->sym);
        else if (s->kind == SS_OSEC) enter_script_syms(s->body, s->nbody);
    }
}

static int script_parse_text(void);

int script_parse(const char *path, const char *text)
{
    int r;
    src = text;
    sp = text;
    spath = path;
    lineno = 1;
    r = script_parse_text();
    if (r == 0) enter_script_syms(top, ntop);
    return r;
}

static int script_parse_text(void)
{
    for (;;) {
        char *w;
        int c = peekc();
        if (!c) break;
        if (c == ';') { sp++; continue; }
        w = ident();
        if (!w) { serr("unexpected character", ""); return -1; }
        if (!xstrcmp(w, "SECTIONS")) {
            if (parse_sections() != 0) return -1;
        } else if (!xstrcmp(w, "ENTRY")) {
            expect("(");
            if (!ld_entry) ld_entry = ident();
            else ident();
            expect(")");
        } else if (!xstrcmp(w, "OUTPUT_FORMAT") || !xstrcmp(w, "OUTPUT_ARCH") || !xstrcmp(w, "SEARCH_DIR") ||
                   !xstrcmp(w, "TARGET") || !xstrcmp(w, "STARTUP") || !xstrcmp(w, "INPUT") || !xstrcmp(w, "GROUP")) {
            int depth = 0;
            expect("(");
            depth = 1;
            while (*sp && depth) {
                if (*sp == '(') depth++;
                if (*sp == ')') depth--;
                sp++;
            }
            if (!xstrcmp(w, "INPUT") || !xstrcmp(w, "GROUP") || !xstrcmp(w, "STARTUP"))
                serr(w, " is not supported");
        } else if (!xstrcmp(w, "PROVIDE") || !xstrcmp(w, "PROVIDE_HIDDEN")) {
            SStmt *s = parse_provide(w);
            if (!s) return -1;
            push(&top, &ntop, &topcap, s);
        } else {
            SStmt *s = parse_assign_rest(w);
            if (!s) return -1;
            accept(";");
            push(&top, &ntop, &topcap, s);
        }
        if (ld_errors) return -1;
    }
    return ld_errors ? -1 : 0;
}

/* ------------------------------------------------------------------ */
/* input sections -> statements */
static int candidate(ISec *s)
{
    if (s->idx == 0) return 0;
    if (s->type == SHT_RELA || s->type == SHT_SYMTAB || s->type == SHT_STRTAB || s->type == SHT_GROUP || s->type == 9)
        return 0;
    if (!s->name || !s->name[0]) return 0;
    return 1;
}


static int file_match(const char *pat, IFile *f)
{
    if (!xstrcmp(pat, "*")) return 1;
    if (glob_match(pat, f->name)) return 1;
    return glob_match(pat, asld_basename(f->name));
}

static void input_add(SStmt *it, ISec *s)
{
    if (it->nin == it->capin) {
        int nc = it->capin ? it->capin * 2 : 16;
        it->in = (ISec **)xgrow(it->in, sizeof(ISec *) * (u64)it->capin, sizeof(ISec *) * (u64)nc);
        it->capin = nc;
    }
    it->in[it->nin++] = s;
}

/* *(COMMON): like GNU ld, each file's common symbols go into a COMMON
 * section of that file, allocated in the order of the global hash table;
 * the sections follow in file order */
static void make_commons(SStmt *it, OSec *os)
{
    int i, n, fi;
    int *ord = global_order(&n);
    ISec **sec = (ISec **)xalloc(sizeof(ISec *) * (u64)(ld_nfiles + 1));
    for (i = 0; i < n; i++) {
        GSym *g = ld_gsyms[ord[i]];
        ISec *s;
        u64 al;
        if (g->defined != 3) continue;
        for (fi = 0; fi < ld_nfiles && ld_files[fi] != g->cfile; fi++) {}
        if (fi == ld_nfiles) fi = 0;
        s = sec[fi];
        if (!s) {
            s = (ISec *)xalloc(sizeof(ISec));
            s->name = xstrdup("COMMON");
            s->type = SHT_NOBITS;
            s->flags = SHF_ALLOC | SHF_WRITE;
            s->align = 1;
            s->file = ld_files[fi];
            sec[fi] = s;
        }
        al = g->value ? g->value : 1;
        if (al > s->align) s->align = al;
        s->size = (s->size + al - 1) / al * al;
        g->defined = 1;
        g->sec = s;
        g->value = s->size;
        s->size += g->size;
        s->rawsize = s->size;
    }
    for (fi = 0; fi < ld_nfiles; fi++) {
        if (!sec[fi]) continue;
        if (os) osec_add(os, sec[fi]);
        else sec[fi]->discard = 1;
        input_add(it, sec[fi]);
    }
}

/* GNU ld's get_init_priority: .init_array.N / .fini_array.N sort by N,
 * .ctors.N / .dtors.N by 65535 - N; anything else is 0 */
static u64 init_priority(const char *name)
{
    const char *d = 0, *p;
    u64 v = 0;
    int ctors = 0;
    if (!xstrncmp(name, ".init_array.", 12) || !xstrncmp(name, ".fini_array.", 12)) d = name + 12;
    else if (!xstrncmp(name, ".ctors.", 7) || !xstrncmp(name, ".dtors.", 7)) { d = name + 7; ctors = 1; }
    if (!d || !*d) return 0;
    for (p = d; *p; p++) {
        if (*p < '0' || *p > '9') return 0;
        v = v * 10 + (u64)(*p - '0');
    }
    return ctors ? 65535 - v : v;
}

static int prio_cmp(ISec *a, ISec *b)
{
    u64 pa = init_priority(a->name), pb = init_priority(b->name);
    if (pa != pb) return pa < pb ? -1 : 1;
    return xstrcmp(a->name, b->name);
}

/* a stable merge sort by init priority (there can be many of them) */
static void isec_sort(ISec **v, int n)
{
    ISec **tmp;
    int width, i;
    if (n < 2) return;
    tmp = (ISec **)xalloc(sizeof(ISec *) * (u64)n);
    for (width = 1; width < n; width *= 2) {
        for (i = 0; i < n; i += 2 * width) {
            int lo = i, mid = i + width < n ? i + width : n, hi = i + 2 * width < n ? i + 2 * width : n;
            int a = lo, b = mid, k = lo;
            while (a < mid && b < hi) tmp[k++] = prio_cmp(v[b], v[a]) < 0 ? v[b++] : v[a++];
            while (a < mid) tmp[k++] = v[a++];
            while (b < hi) tmp[k++] = v[b++];
        }
        for (i = 0; i < n; i++) v[i] = tmp[i];
    }
}

static void assign_list(SStmt **list, int n, OSec *os, int discard)
{
    int i, fi, k, p;
    for (i = 0; i < n; i++) {
        SStmt *it = list[i];
        if (it->kind != SS_INPUT) continue;
        if (it->common) make_commons(it, os);
        for (fi = 0; fi < ld_nfiles; fi++) {
            IFile *f = ld_files[fi];
            int skipfile = 0;
            if (!file_match(it->filepat, f)) continue;
            for (k = 0; k < it->nexclude; k++) if (file_match(it->exclude[k], f)) skipfile = 1;
            if (skipfile) continue;
            for (k = 1; k < f->nsecs; k++) {
                ISec *s = &f->secs[k];
                if (s->out || s->discard || !candidate(s)) continue;
                for (p = 0; p < it->nsecpats; p++) {
                    if (!xstrcmp(it->secpats[p], "COMMON")) continue;
                    if (glob_match(it->secpats[p], s->name)) break;
                }
                if (p == it->nsecpats) continue;
                if (discard) s->discard = 1;
                else osec_add(os, s);
                input_add(it, s);
            }
        }
        if (it->sort && it->nin > 1) {
            /* a stable sort by section name, or by init priority (then name) */
            int a, b;
            if (it->sort == 2) {
                isec_sort(it->in, it->nin);
            } else
            for (a = 1; a < it->nin; a++) {
                ISec *x = it->in[a];
                for (b = a; b > 0 && xstrcmp(it->in[b - 1]->name, x->name) > 0; b--) it->in[b] = it->in[b - 1];
                it->in[b] = x;
            }
            /* keep the output section's list in the same order */
            if (os) {
                int base_i = os->nin - it->nin;
                for (a = 0; a < it->nin; a++) os->in[base_i + a] = it->in[a];
            }
        }
    }
}

/* orphans: an allocated section no statement took */
static int flag_class(u64 flags, u32 type)
{
    if (flags & SHF_EXEC) return 0;
    if (type == SHT_NOBITS) return 3;
    if (flags & SHF_WRITE) return 2;
    return 1;
}

static void place_orphans(void)
{
    int fi, k, i;
    for (fi = 0; fi < ld_nfiles; fi++) {
        IFile *f = ld_files[fi];
        for (k = 1; k < f->nsecs; k++) {
            ISec *s = &f->secs[k];
            SStmt *os = 0, *it;
            int cls, pos = -1;
            if (s->out || s->discard || !candidate(s)) continue;
            if (!(s->flags & SHF_ALLOC)) {
                if (!is_debug_section(s) || ld_strip_debug) s->discard = 1;   /* debug: script_place_debug() */
                continue;
            }
            cls = flag_class(s->flags, s->type);
            /* an output section of that name already made for an orphan */
            for (i = 0; i < ntop; i++)
                if (top[i]->kind == SS_OSEC && !top[i]->discard && !xstrcmp(top[i]->name, s->name)) { os = top[i]; break; }
            if (!os) {
                /* after the last output section of its kind (code, read-only
                 * data, data, bss), or of the nearest kind before it */
                int c;
                for (c = cls; c >= 0 && pos < 0; c--)
                    for (i = 0; i < ntop; i++) {
                        if (top[i]->kind != SS_OSEC || top[i]->discard || !top[i]->os) continue;
                        if (top[i]->os->nin && flag_class(top[i]->os->in[0]->flags, top[i]->os->in[0]->type) == c) pos = i;
                    }
                os = stmt_new(SS_OSEC);
                os->name = s->name;
                os->os = osec_new(s->name);
                it = stmt_new(SS_INPUT);
                it->filepat = xstrdup("*");
                os->body = (SStmt **)xalloc(sizeof(SStmt *));
                os->body[0] = it;
                os->nbody = 1;
                if (pos < 0) pos = ntop - 1;
                if (ntop == topcap) {
                    top = (SStmt **)xgrow(top, sizeof(SStmt *) * (u64)topcap, sizeof(SStmt *) * (u64)(topcap + 16));
                    topcap += 16;
                }
                for (i = ntop; i > pos + 1; i--) top[i] = top[i - 1];
                top[pos + 1] = os;
                ntop++;
                if (!ld_program) {
                    out_str(2, "ld: warning: orphan section `");
                    out_str(2, s->name);
                    out_str(2, "' placed in its own output section\n");
                }
            }
            osec_add(os->os, s);
            input_add(os->body[0], s);
        }
    }
}

/* (cc-dwarf) debug information: a section .debug_* that is not loaded */
int ld_strip_debug;

/* (an object whose debug information is compressed, as Alpine's gcc writes it, keeps none of it: ld does not
 * inflate; the program links as before) */
int is_debug_section(ISec *s)
{
    int k;
    if (!s->name || xstrncmp(s->name, ".debug_", 7) || (s->flags & SHF_ALLOC) || s->type != SHT_PROGBITS) return 0;
    for (k = 1; k < s->file->nsecs; k++) {
        ISec *o = &s->file->secs[k];
        if ((o->flags & 0x800) && o->name && !xstrncmp(o->name, ".debug_", 7)) return 0;   /* SHF_COMPRESSED */
    }
    return 1;
}

/* the .debug_* sections no script statement took: one output section for each name, in the order the names
 * first come, each the inputs' sections in link order (aligned); not loaded, so at address 0 and after the
 * layout, which they cannot change */
void script_place_debug(void)
{
    int fi, k, i;
    for (fi = 0; fi < ld_nfiles; fi++) {
        IFile *f = ld_files[fi];
        for (k = 1; k < f->nsecs; k++) {
            ISec *s = &f->secs[k];
            OSec *o = 0;
            if (s->out || s->discard || !candidate(s) || !is_debug_section(s)) continue;
            for (i = 0; i < ld_nosecs; i++)
                if (!(ld_osecs[i]->flags & SHF_ALLOC) && ld_osecs[i]->dbg && !xstrcmp(ld_osecs[i]->name, s->name)) { o = ld_osecs[i]; break; }
            if (!o) {
                o = osec_new(s->name);
                o->dbg = 1;
                o->nobits = 0;
                o->flags = 0;
            }
            if (s->align > o->align) o->align = s->align;
            s->outoff = align_up(o->size, s->align);
            o->size = s->outoff + s->size;
            if (o->size) o->used = 1;
            s->out = o;
            osec_add(o, s);
        }
    }
}

void script_assign_sections(void)
{
    int i;
    for (i = 0; i < ntop; i++) {
        SStmt *s = top[i];
        if (s->kind != SS_OSEC) continue;
        if (ld_program && !xstrcmp(s->name, ".eh_frame") && !gsym_find("__eh_frame_start")) s->discard = 1;
        if (!s->discard) s->os = osec_new(s->name);
        assign_list(s->body, s->nbody, s->os, s->discard);
    }
    place_orphans();
}

/* ------------------------------------------------------------------ */
/* evaluation */
typedef struct EVal EVal;
struct EVal {
    u64 v;
    int rel;              /* derived from dot or a section address */
};

static u64 dot;
static OSec *cur_os;      /* inside this output section's statement */
static OSec *tls_first;   /* the first TLS output section */
static u64 tls_align;
static int final_pass;

static OSec *find_osec(const char *name)
{
    int i;
    for (i = 0; i < ntop; i++)
        if (top[i]->kind == SS_OSEC && top[i]->os && !xstrcmp(top[i]->name, name)) return top[i]->os;
    return 0;
}


extern u64 lsym_gaddr(GSym *g);

/* the program headers of a Linux program: two PT_LOADs, PT_TLS when
 * there is thread-local data, PT_GNU_STACK when an input says how the
 * stack should be (SIZEOF_HEADERS makes room for them; at least 3) */
static int program_phdrs(void)
{
    static int n;
    int fi, k, stack = 0;
    if (n) return n;
    for (fi = 0; fi < ld_nfiles; fi++) {
        IFile *f = ld_files[fi];
        for (k = 1; k < f->nsecs; k++)
            if (f->secs[k].name && !xstrcmp(f->secs[k].name, ".note.GNU-stack")) stack = 1;
    }
    n = 2 + (tls_has_sections() ? 1 : 0) + stack;
    if (n < 3) n = 3;
    return n;
}

static void eval(SExpr *e, EVal *r)
{
    EVal a, b;
    r->v = 0;
    r->rel = 0;
    switch (e->kind) {
    case SE_NUM:
        r->v = e->num;
        return;
    case SE_DOT:
        r->v = dot;
        r->rel = 1;
        return;
    case SE_SYM:
        {
            GSym *g = gsym_find(e->name);
            if (!g || !g->defined) {
                if (final_pass) ld_error("undefined symbol `", e->name, "' referenced in expression");
                return;
            }
            r->v = lsym_gaddr(g);
            r->rel = !g->abs;
            return;
        }
    case SE_UN:
        eval(e->a, &a);
        if (e->op == '-') r->v = (u64)0 - a.v;
        else if (e->op == '~') r->v = ~a.v;
        else r->v = !a.v;
        return;
    case SE_COND:
        eval(e->a, &a);
        if (a.v) eval(e->b, r);
        else eval(e->c, r);
        return;
    case SE_BIN:
        eval(e->a, &a);
        eval(e->b, &b);
        r->rel = a.rel || b.rel;
        switch (e->op) {
        case '+': r->v = a.v + b.v; return;
        case '-': r->v = a.v - b.v; r->rel = a.rel && !b.rel; return;
        case '*': r->v = a.v * b.v; return;
        case '/': r->v = b.v ? a.v / b.v : 0; if (!b.v) ld_error("division by zero in the linker script", "", ""); return;
        case '%': r->v = b.v ? a.v % b.v : 0; return;
        case '&': r->v = a.v & b.v; return;
        case '|': r->v = a.v | b.v; return;
        case OP_SHL: r->v = a.v << (b.v & 63); return;
        case OP_SHR: r->v = a.v >> (b.v & 63); return;
        case '<': r->v = a.v < b.v; r->rel = 0; return;
        case '>': r->v = a.v > b.v; r->rel = 0; return;
        case OP_LE: r->v = a.v <= b.v; r->rel = 0; return;
        case OP_GE: r->v = a.v >= b.v; r->rel = 0; return;
        case OP_EQ: r->v = a.v == b.v; r->rel = 0; return;
        case OP_NE: r->v = a.v != b.v; r->rel = 0; return;
        case OP_LAND: r->v = a.v && b.v; r->rel = 0; return;
        case OP_LOR: r->v = a.v || b.v; r->rel = 0; return;
        }
        return;
    case SE_CALL:
        {
            const char *n = e->name;
            if (!xstrcmp(n, "ALIGN")) {
                if (e->b) { eval(e->a, &a); eval(e->b, &b); r->v = align_up(a.v, b.v); r->rel = a.rel; }
                else { eval(e->a, &a); r->v = align_up(dot, a.v); r->rel = 1; }
                return;
            }
            if (!xstrcmp(n, "ADDR") || !xstrcmp(n, "LOADADDR") || !xstrcmp(n, "SIZEOF") || !xstrcmp(n, "ALIGNOF")) {
                OSec *o = find_osec(e->a->name);
                if (!o) { ld_error("unknown section `", e->a->name, "' in expression"); return; }
                if (n[0] == 'S') r->v = o->size;
                else if (n[0] == 'A' && n[1] == 'L') r->v = o->align;
                else { r->v = n[0] == 'L' ? o->lma : o->vma; r->rel = 1; }
                return;
            }
            if (!xstrcmp(n, "DEFINED")) {
                GSym *g = gsym_find(e->a->name);
                r->v = g && g->defined;
                return;
            }
            if (!xstrcmp(n, "CONSTANT")) {
                r->v = 0x1000;
                return;
            }
            if (!xstrcmp(n, "SEGMENT_START")) {
                eval(e->b, r);
                return;
            }
            if (!xstrcmp(n, "SIZEOF_HEADERS")) {
                r->v = 64 + 3 * 56;
                if (ld_program && program_phdrs() > 3) r->v = 64 + 56 * (u64)program_phdrs();
                return;
            }
            if (!xstrcmp(n, "ABSOLUTE")) {
                eval(e->a, r);
                r->rel = 0;
                return;
            }
            if (!xstrcmp(n, "MAX") || !xstrcmp(n, "MIN")) {
                eval(e->a, &a);
                eval(e->b, &b);
                if (n[1] == 'A') *r = a.v > b.v ? a : b;
                else *r = a.v < b.v ? a : b;
                return;
            }
            if (!xstrcmp(n, "LENGTH") || !xstrcmp(n, "ORIGIN")) {
                ld_error("MEMORY regions are not supported", "", "");
                return;
            }
            ld_error("unknown function `", n, "' in the linker script");
            return;
        }
    }
}

/* a script symbol: its value is an address; rel says it is dot-based */
/* GNU ld's section_for_dot (ldexp.c): a dot-based symbol assigned
 * outside the output sections belongs to the last kept output section
 * before it -- unless dot was assigned since, which means dot is being
 * set up for the next section: then it belongs to the next kept output
 * section (or, with none, the last one). */
static int top_at;            /* the statement being evaluated */
static OSec *last_kept;       /* the last kept allocated output section so far */
static int prefer_next;

static OSec *last_alloc_before(int end)
{
    int j;
    for (j = end - 1; j >= 0; j--) {
        SStmt *t = top[j];
        if (t->kind == SS_OSEC && !t->discard && t->kept && t->os && (t->os->flags & SHF_ALLOC)) return t->os;
    }
    return 0;
}

static OSec *section_for_dot(void)
{
    int j;
    if (!last_kept || prefer_next) {
        for (j = top_at + 1; j < ntop; j++) {
            SStmt *t = top[j];
            if (t->kind == SS_OSEC && !t->discard && t->kept) {
                if (t->os->flags & SHF_ALLOC) return t->os;
                return last_alloc_before(j);
            }
        }
        return last_alloc_before(ntop);
    }
    return last_kept;
}

static void define_script_sym(SStmt *a, u64 v, int rel)
{
    GSym *g = a->provide ? gsym_find(a->sym) : gsym_get(a->sym);
    if (!g) return;
    if (a->provide && (g->defined == 1 || g->defined == 3 || !g->referenced)) return;
    if (a->hidden && (!g->other || g->other > STV_HIDDEN)) g->other = STV_HIDDEN;
    if (g->defined == 1 || g->defined == 3) {
        ld_error("symbol `", a->sym, "' defined both in the script and in an object");
        return;
    }
    g->defined = 2;
    g->bind = STB_GLOBAL;
    g->type = STT_NOTYPE;
    g->size = 0;
    g->value = v;
    g->final = v;
    g->sec = 0;
    if (cur_os) { g->osec = cur_os; g->abs = 0; }
    else if (rel) { g->osec = section_for_dot(); g->abs = g->osec == 0; }
    else { g->osec = 0; g->abs = 1; }
}

static u64 apply_op(int op, u64 old, u64 v)
{
    switch (op) {
    case '=': return v;
    case '+': return old + v;
    case '-': return old - v;
    case '*': return old * v;
    case '/': return v ? old / v : 0;
    case '&': return old & v;
    case '|': return old | v;
    case OP_SHL: return old << (v & 63);
    case OP_SHR: return old >> (v & 63);
    }
    return v;
}

static void do_assign(SStmt *a)
{
    EVal r;
    eval(a->e, &r);
    if (!xstrcmp(a->sym, ".")) {
        u64 nd = apply_op(a->op, dot, r.v);
        if (cur_os && nd < dot && final_pass) ld_error("cannot move the location counter backwards in `", cur_os->name, "'");
        dot = nd;
        return;
    }
    if (a->op != '=') {
        GSym *g = gsym_find(a->sym);
        r.v = apply_op(a->op, g && g->defined ? lsym_gaddr(g) : 0, r.v);
    }
    define_script_sym(a, r.v, r.rel);
}

/* is the output section statement kept? */
static int osec_kept(SStmt *s)
{
    int i, k;
    for (i = 0; i < s->nbody; i++) {
        SStmt *it = s->body[i];
        if ((it->kind == SS_ASSIGN && !it->provide) || it->kind == SS_DATA) return 1;
        if (it->kind != SS_INPUT) continue;
        for (k = 0; k < it->nin; k++)
            if (!it->in[k]->excluded && it->in[k]->size) return 1;
    }
    return 0;
}

static void layout_osec(SStmt *s)
{
    OSec *o = s->os;
    int i, k;
    u64 align = 1;
    s->kept = osec_kept(s);
    o->used = s->kept;
    o->ndata = 0;
    /* flags and alignment from the inputs */
    o->flags = 0;
    o->nobits = 1;
    for (i = 0; i < o->nin; i++) {
        ISec *in = o->in[i];
        if (in->excluded) continue;
        if (in->align > align) align = in->align;
        o->flags |= in->flags & (SHF_ALLOC | SHF_WRITE | SHF_EXEC | SHF_TLS);
        if (in->type != SHT_NOBITS) o->nobits = 0;
    }
    if (!o->nin) { o->flags = SHF_ALLOC | SHF_WRITE; }
    for (i = 0; i < s->nbody; i++) if (s->body[i]->kind == SS_DATA) o->nobits = 0;
    if (s->noload) { o->nobits = 1; o->noload = 1; }
    if (s->alignx) {
        EVal r;
        eval(s->alignx, &r);
        if (r.v > align) align = r.v;
    }
    /* the first TLS section starts the TLS template: it gets the largest
     * alignment of them all (BFD's _bfd_elf_tls_setup) */
    if (o == tls_first && tls_align > align) align = tls_align;
    o->align = align;
    if (s->addr) {
        EVal r;
        eval(s->addr, &r);
        o->vma = r.v;
    } else if (s->kept) o->vma = align_up(dot, align);
    else o->vma = dot;
    dot = o->vma;
    cur_os = o;
    for (i = 0; i < s->nbody; i++) {
        SStmt *it = s->body[i];
        if (it->kind == SS_ASSIGN) do_assign(it);
        else if (it->kind == SS_DATA) {
            EVal r;
            eval(it->e, &r);
            if (o->ndata == o->capdata) {
                int nc = o->capdata ? o->capdata * 2 : 8;
                o->dofs = (u64 *)xgrow(o->dofs, 8 * (u64)o->capdata, 8 * (u64)nc);
                o->dval = (u64 *)xgrow(o->dval, 8 * (u64)o->capdata, 8 * (u64)nc);
                o->dsz = (int *)xgrow(o->dsz, sizeof(int) * (u64)o->capdata, sizeof(int) * (u64)nc);
                o->capdata = nc;
            }
            o->dofs[o->ndata] = dot - o->vma;
            o->dval[o->ndata] = r.v;
            o->dsz[o->ndata] = it->dsize;
            o->ndata++;
            dot += (u64)it->dsize;
        } else if (it->kind == SS_INPUT) {
            for (k = 0; k < it->nin; k++) {
                ISec *in = it->in[k];
                if (in->excluded) { in->outoff = dot - o->vma; continue; }
                dot = align_up(dot, in->align);
                in->outoff = dot - o->vma;
                dot += in->size;
            }
        }
    }
    cur_os = 0;
    o->size = dot - o->vma;
    o->lma = o->vma;
    /* .tbss takes no address space: what follows starts where it starts */
    if ((o->flags & SHF_TLS) && o->nobits && !s->noload) dot = o->vma;
    if (s->at) {
        EVal r;
        eval(s->at, &r);
        o->lma = r.v;
    }
}

/* the TLS output sections: the first one and the largest alignment */
static void tls_setup(void)
{
    int i, k;
    for (i = 0; i < ntop; i++) {
        SStmt *s = top[i];
        OSec *o;
        if (s->kind != SS_OSEC || s->discard || !s->os) continue;
        o = s->os;
        for (k = 0; k < o->nin; k++) {
            ISec *in = o->in[k];
            if (in->excluded || !(in->flags & SHF_TLS) || !in->size) continue;
            if (!tls_first) tls_first = o;
            if (in->align > tls_align) tls_align = in->align;
        }
    }
}

/* __start_SEC / __stop_SEC for an output section whose name is a C
 * identifier, when something refers to them (GNU ld does the same) */
static void start_stop_syms(void)
{
    int i;
    for (i = 0; i < ld_nosecs; i++) {
        OSec *o = ld_osecs[i];
        const char *p;
        int k;
        if (!o->used) continue;
        for (p = o->name; *p; p++)
            if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '_')) break;
        if (*p || !o->name[0]) continue;
        for (k = 0; k < 2; k++) {
            GSym *g = gsym_find(xstrcat3(k ? "__stop_" : "__start_", o->name, ""));
            if (!g || g->defined || !g->referenced) continue;
            g->defined = 2;
            g->bind = STB_GLOBAL;
            g->type = STT_NOTYPE;
            g->value = k ? o->vma + o->size : o->vma;
            g->final = g->value;
            g->osec = o;
            g->abs = 0;
            if (!g->other) g->other = 3;
        }
    }
}

void script_layout(void)
{
    int pass, i;
    tls_setup();
    for (pass = 0; pass < 2; pass++) {
        final_pass = pass == 1;
        dot = 0;
        cur_os = 0;
        last_kept = 0;
        prefer_next = 0;
        for (i = 0; i < ntop; i++) {
            SStmt *s = top[i];
            top_at = i;
            if (s->kind == SS_ASSIGN) {
                if (!xstrcmp(s->sym, ".")) prefer_next = 1;
                do_assign(s);
            } else if (s->kind == SS_OSEC && !s->discard) {
                layout_osec(s);
                if (s->kept && (s->os->flags & SHF_ALLOC)) {
                    last_kept = s->os;
                    prefer_next = 0;
                }
            }
        }
    }
    /* the output sections in script order, kept ones only */
    {
        int n = 0;
        for (i = 0; i < ntop; i++) {
            SStmt *s = top[i];
            if (s->kind == SS_OSEC && !s->discard && s->os) ld_osecs[n++] = s->os;
        }
        ld_nosecs = n;
    }
    start_stop_syms();
}
