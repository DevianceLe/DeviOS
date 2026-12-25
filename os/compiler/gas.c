/* gas.c -- the AT&T-syntax (GNU as) assembler of the x86-64 compiler.
 *
 * `cc -c x.s`, `cc -c x.S` (preprocessed first) and every file-scope asm
 * statement of a C file are assembled here into the object elf64.c writes.
 * Instructions are encoded by the shared AT&T encoder of codegen.c
 * (cc_asm_insn); while it runs, its displacements and immediates are read by
 * this file's expression parser (cc_asm_xhook) and may be symbolic.
 *
 * A unit -- a whole .s file, or one asm statement of a C file -- is read into
 * items: bytes (an instruction or data, with fixups), branches, alignments
 * and marks (where labels are).  At its end the unit is laid out as GNU as
 * does it: a jmp / jCC to a non-weak label of the same section starts short
 * and grows to the near form while the target is out of reach; alignment in
 * code is filled with as's NOP patterns.  Then fixups are resolved: label
 * differences within a section, and pc-relative references to local labels
 * of the same section, become constants; everything else becomes a RELA
 * relocation against the symbol (global, weak, undefined) or against the
 * section symbol (local labels).  Then the bytes go into the object.  The
 * layout and what follows it are in gas_out.c.
 *
 * Supported: labels (named, .L temporaries, numeric 1: with 1b / 1f), the
 * section directives (.text .data .bss .section .pushsection .popsection
 * .previous), symbol directives (.globl .global .weak .local .hidden
 * .protected .internal .type .size .set .equ .equiv name=expr .comm .lcomm),
 * data (.byte .short .hword .value .word .2byte .long .int .4byte .quad .8byte
 * .ascii .asciz .string .zero .skip .space .fill .uleb128 .sleb128), alignment
 * (.align .balign .p2align), expressions with + - * / % << >> & | ^ ~ !
 * comparisons && || and parentheses, symbol modifiers @PLT @tpoff @gottpoff
 * @gotpcrel; .file .ident .loc .cfi_* .code64 .att_syntax are accepted and
 * ignored (no .eh_frame is made).  Not supported: macros, conditionals,
 * .include, .incbin, .org, floating-point data, Intel syntax.
 *
 * Freestanding (heap_alloc only), C (the bootstrap rule). */
#include "gas.h"

int (*gas_csym)(const char *name, uint32_t n, int *local);

/* ------------------------------------------------------------------ */
/* growable arrays */
static void *g_grow(void *old, uint32_t used, uint32_t want)
{
    uint8_t *d = (uint8_t *)heap_alloc(want);
    uint8_t *o = (uint8_t *)old;
    for (uint32_t i = 0; i < used; i++) d[i] = o[i];
    return d;
}
GSym *gs;
int ngs, gscap;
static int ghash[1024];

/* expressions: tokens in reverse Polish order */
enum { GT_NUM = 1, GT_SYM, GT_OP };
typedef struct { int kind, op; long long v; } GTok;
static GTok *gtk;
static int ngtk, gtkcap;
GExpr *gx;
static int ngx, gxcap;
GItem *gi;
int ngi, gicap;
static GFix *gf;
static int ngf, gfcap;

/* numeric labels: the last instance of N, and the one 'Nf' refers to */
typedef struct { long long num; int last, next; } GNum;
static GNum *gnum;
static int ngnum, gnumcap;

int g_cctx;                     /* a C file's file-scope asm */
int g_unit_item, g_unit_fix;    /* the current unit's first item / fixup */
static int g_sec, g_prevsec;
static int g_secstack[16], g_secprev[16], g_nsecstack;
uint32_t g_base[GMAXSEC];       /* each section's size when the unit started */
static int g_touched[GMAXSEC];
static int g_lastdata[GMAXSEC];        /* the section's last item was data, not an instruction */
static int g_unitno;
const char *g_file;
int g_line;
static int g_err0;
static int g_pend_disp, g_pend_imm;

void g_error(const char *a, const char *b, const char *c) { cc_error(g_file, g_line, a, b, c); }

static int g_isdig(char c) { return c >= '0' && c <= '9'; }
static int g_isid0(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '.'; }
static int g_isid(char c) { return g_isid0(c) || g_isdig(c) || c == '$'; }
static uint32_t g_ws(const char *s, uint32_t n, uint32_t i)
{ while (i < n && (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\f' || s[i] == '\v')) i++; return i; }
static int g_is(const char *s, uint32_t n, const char *z)
{
    uint32_t k = 0;
    while (z[k]) { if (k >= n || s[k] != z[k]) return 0; k++; }
    return k == n;
}
static int g_lower_is(const char *s, uint32_t n, const char *z)
{
    uint32_t k = 0;
    while (z[k]) {
        if (k >= n) return 0;
        char c = s[k];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (c != z[k]) return 0;
        k++;
    }
    return k == n;
}
static char *g_cut(const char *s, uint32_t n) { return p_dupn(s, n > 60 ? 60 : n); }

/* ------------------------------------------------------------------ */
/* symbols */
static uint32_t g_hash(const char *s, uint32_t n)
{
    uint32_t h = 5381;
    for (uint32_t i = 0; i < n; i++) h = h * 33 + (uint8_t)s[i];
    return h & 1023;
}

static int g_newsym(void)
{
    if (ngs >= gscap) {
        int nc = gscap ? gscap * 2 : 256;
        gs = (GSym *)g_grow(gs, (uint32_t)ngs * (uint32_t)sizeof(GSym), (uint32_t)nc * (uint32_t)sizeof(GSym));
        gscap = nc;
    }
    GSym *g = &gs[ngs];
    g->name = 0; g->nlen = 0; g->kind = GS_NONE; g->sec = 0; g->item = -1; g->value = 0; g->equ = -1;
    g->bind = GB_DEFAULT; g->type = -1; g->vis = -1; g->size_expr = -1; g->tls = 0; g->temp = 1;
    g->objsym = -1; g->csym = 0; g->clocal = 0; g->common = 0; g->csize = 0; g->busy = 0; g->hnext = -1;
    return ngs++;
}

/* the symbol named s[0..n), made (with its object symbol) on first use */
static int g_sym(const char *s, uint32_t n)
{
    uint32_t h = g_hash(s, n);
    for (int k = ghash[h]; k >= 0; k = gs[k].hnext)
        if (gs[k].nlen == n) {
            const char *a = gs[k].name;
            uint32_t i = 0;
            while (i < n && a[i] == s[i]) i++;
            if (i == n) return k;
        }
    int k = g_newsym();
    GSym *g = &gs[k];
    g->name = p_dupn(s, n); g->nlen = n;
    g->temp = n >= 2 && s[0] == '.' && s[1] == 'L';
    g->hnext = ghash[h]; ghash[h] = k;
    if (!g->temp) {
        if (g_cctx && gas_csym) {
            int loc = 0;
            int o = gas_csym(s, n, &loc);
            if (o >= 0) { g->objsym = o; g->csym = 1; g->clocal = loc; }
        }
        if (g->objsym < 0) g->objsym = obj_symbol(g->name, OBJ_GLOBAL, OBJ_NOTYPE, 0, 0, 0);
    }
    return k;
}

static GNum *g_numlab(long long num)
{
    for (int i = 0; i < ngnum; i++) if (gnum[i].num == num) return &gnum[i];
    if (ngnum >= gnumcap) {
        int nc = gnumcap ? gnumcap * 2 : 32;
        gnum = (GNum *)g_grow(gnum, (uint32_t)ngnum * (uint32_t)sizeof(GNum), (uint32_t)nc * (uint32_t)sizeof(GNum));
        gnumcap = nc;
    }
    GNum *l = &gnum[ngnum++];
    l->num = num; l->last = -1; l->next = -1;
    return l;
}

/* ------------------------------------------------------------------ */
/* items */
static void g_touch(int sec)
{
    if (sec <= 0 || sec >= GMAXSEC) { g_error("too many sections in assembly", 0, 0); return; }
    if (g_touched[sec] != g_unitno) { g_touched[sec] = g_unitno; g_base[sec] = obj_size(sec); }
}

static int g_item(int kind)
{
    if (ngi >= gicap) {
        int nc = gicap ? gicap * 2 : 256;
        gi = (GItem *)g_grow(gi, (uint32_t)ngi * (uint32_t)sizeof(GItem), (uint32_t)nc * (uint32_t)sizeof(GItem));
        gicap = nc;
    }
    g_touch(g_sec);
    GItem *it = &gi[ngi];
    it->kind = kind; it->sec = g_sec; it->line = g_line; it->file = g_file;
    it->off = 0; it->size = 0; it->b = 0; it->cap = 0;
    it->bop = 0; it->cc = 0; it->target = -1; it->relax = 0; it->big = 0;
    it->align = 1; it->max = 0; it->fill = 0; it->afterdata = 0;
    return ngi++;
}

static int g_mark(void) { return g_item(IT_MARK); }

static int g_nobits(int sec) { return obj_section_type(sec) == OBJ_NOBITS; }

/* append bytes (0: zeros) to the current section; *at = their offset in
 * the returned item */
static int g_emit(const uint8_t *b, uint32_t n, uint32_t *at)
{
    int k = (ngi > g_unit_item && gi[ngi - 1].kind == IT_DATA && gi[ngi - 1].sec == g_sec) ? ngi - 1 : -1;
    if (k < 0) k = g_item(IT_DATA);
    GItem *it = &gi[k];
    if (at) *at = it->size;
    if (g_nobits(g_sec)) {
        if (b) for (uint32_t i = 0; i < n; i++) if (b[i]) { g_error("non-zero data in a nobits section", 0, 0); break; }
        it->size += n;
        return k;
    }
    if (it->size + n > it->cap) {
        uint32_t nc = it->cap ? it->cap * 2 : 64;
        while (nc < it->size + n) nc *= 2;
        it->b = (uint8_t *)g_grow(it->b, it->size, nc);
        it->cap = nc;
    }
    for (uint32_t i = 0; i < n; i++) it->b[it->size + i] = b ? b[i] : 0;
    it->size += n;
    return k;
}

static void g_fix(int item, uint32_t at, int size, int expr)
{
    if (ngf >= gfcap) {
        int nc = gfcap ? gfcap * 2 : 128;
        gf = (GFix *)g_grow(gf, (uint32_t)ngf * (uint32_t)sizeof(GFix), (uint32_t)nc * (uint32_t)sizeof(GFix));
        gfcap = nc;
    }
    GFix *f = &gf[ngf++];
    f->item = item; f->at = at; f->size = size; f->expr = expr;
    f->pcrel = 0; f->tail = size; f->sx = 0; f->disp = 0; f->rex = 0; f->line = g_line; f->file = g_file;
}

/* ------------------------------------------------------------------ */
/* expressions */
static void g_tok(int kind, int op, long long v)
{
    if (ngtk >= gtkcap) {
        int nc = gtkcap ? gtkcap * 2 : 512;
        gtk = (GTok *)g_grow(gtk, (uint32_t)ngtk * (uint32_t)sizeof(GTok), (uint32_t)nc * (uint32_t)sizeof(GTok));
        gtkcap = nc;
    }
    gtk[ngtk].kind = kind; gtk[ngtk].op = op; gtk[ngtk].v = v;
    ngtk++;
}

static int gp_mod, gp_bad;

/* a binary operator at s[i]: its code, length and precedence (0: none) */
static int gp_binop(const char *s, uint32_t n, uint32_t i, int *len, int *prec)
{
    if (i >= n) return 0;
    char c = s[i], d = i + 1 < n ? s[i + 1] : 0;
    *len = 1;
    if (c == '*' || c == '/' || c == '%') { *prec = 4; return c; }
    if (c == '<' && d == '<') { *len = 2; *prec = 4; return 'S'; }
    if (c == '>' && d == '>') { *len = 2; *prec = 4; return 'R'; }
    if (c == '|' && d == '|') { *len = 2; *prec = 1; return 'O'; }
    if (c == '&' && d == '&') { *len = 2; *prec = 1; return 'A'; }
    if (c == '|' || c == '&' || c == '^') { *prec = 3; return c; }
    if (c == '+' || c == '-') { *prec = 2; return c; }
    if (c == '=' && d == '=') { *len = 2; *prec = 2; return 'E'; }
    if (c == '!' && d == '=') { *len = 2; *prec = 2; return 'N'; }
    if (c == '<' && d == '>') { *len = 2; *prec = 2; return 'N'; }
    if (c == '<' && d == '=') { *len = 2; *prec = 2; return 'l'; }
    if (c == '>' && d == '=') { *len = 2; *prec = 2; return 'g'; }
    if (c == '<') { *prec = 2; return '<'; }
    if (c == '>') { *prec = 2; return '>'; }
    return 0;
}

static int gp_bin(const char *s, uint32_t n, uint32_t *ip, int minprec);

/* one character of a string or character constant (an escape sequence or
 * a plain character): its value */
static long long gp_char(const char *s, uint32_t n, uint32_t *ip)
{
    uint32_t i = *ip;
    long long v = 0;
    if (i >= n) { gp_bad = 1; return 0; }
    if (s[i] == '\\' && i + 1 < n) {
        char c = s[i + 1];
        i += 2;
        if (c == 'n') v = 10; else if (c == 't') v = 9; else if (c == 'r') v = 13;
        else if (c == 'b') v = 8; else if (c == 'f') v = 12; else if (c == 'v') v = 11; else if (c == 'a') v = 7;
        else if (c >= '0' && c <= '7') {
            v = c - '0';
            for (int k = 0; k < 2 && i < n && s[i] >= '0' && s[i] <= '7'; k++) v = v * 8 + (s[i++] - '0');
        } else if (c == 'x') {
            while (i < n) {
                char h = s[i];
                int d = (h >= '0' && h <= '9') ? h - '0' : (h >= 'a' && h <= 'f') ? h - 'a' + 10 :
                        (h >= 'A' && h <= 'F') ? h - 'A' + 10 : -1;
                if (d < 0) break;
                v = v * 16 + d; i++;
            }
        } else v = (uint8_t)c;
    } else v = (uint8_t)s[i++];
    *ip = i;
    return v;
}

static int gp_primary(const char *s, uint32_t n, uint32_t *ip)
{
    uint32_t i = g_ws(s, n, *ip);
    if (i >= n) return 0;
    char c = s[i];
    if (c == '(') {
        i++;
        if (!gp_bin(s, n, &i, 1)) return 0;
        i = g_ws(s, n, i);
        if (i >= n || s[i] != ')') return 0;
        *ip = i + 1;
        return 1;
    }
    if (c == '-' || c == '~' || c == '!' || c == '+') {
        i++;
        if (!gp_primary(s, n, &i)) return 0;
        if (c == '-') g_tok(GT_OP, 'n', 0);
        else if (c == '~') g_tok(GT_OP, '~', 0);
        else if (c == '!') g_tok(GT_OP, '!', 0);
        *ip = i;
        return 1;
    }
    if (c == '\'') {
        i++;
        long long v = gp_char(s, n, &i);
        if (i < n && s[i] == '\'') i++;                     /* 'c' as well as 'c */
        g_tok(GT_NUM, 0, v);
        *ip = i;
        return 1;
    }
    if (g_isdig(c)) {
        uint32_t k = i;
        while (k < n && g_isdig(s[k])) k++;
        /* a numeric label reference: 1b, 1f */
        if (k < n && (s[k] == 'b' || s[k] == 'f') && !(k + 1 < n && g_isid(s[k + 1])) &&
            !(s[i] == '0' && k == i + 1 && s[k] == 'b' && k + 1 < n && (s[k + 1] == '0' || s[k + 1] == '1'))) {
            long long num = 0;
            for (uint32_t q = i; q < k; q++) num = num * 10 + (s[q] - '0');
            GNum *l = g_numlab(num);
            int si;
            if (s[k] == 'b') {
                if (l->last < 0) { g_error("undefined numeric label '", g_cut(s + i, k + 1 - i), "' (backward)"); gp_bad = 1; return 0; }
                si = l->last;
            } else {
                if (l->next < 0) l->next = g_newsym();
                si = l->next;
            }
            g_tok(GT_SYM, 0, si);
            *ip = k + 1;
            return 1;
        }
        unsigned long long v = 0;
        if (c == '0' && i + 1 < n && (s[i + 1] == 'x' || s[i + 1] == 'X')) {
            i += 2;
            int any = 0;
            for (;;) {
                char h = i < n ? s[i] : 0;
                int d = (h >= '0' && h <= '9') ? h - '0' : (h >= 'a' && h <= 'f') ? h - 'a' + 10 :
                        (h >= 'A' && h <= 'F') ? h - 'A' + 10 : -1;
                if (d < 0) break;
                v = v * 16 + (unsigned long long)d; i++; any = 1;
            }
            if (!any) return 0;
        } else if (c == '0' && i + 1 < n && (s[i + 1] == 'b' || s[i + 1] == 'B')) {
            i += 2;
            while (i < n && (s[i] == '0' || s[i] == '1')) { v = v * 2 + (unsigned long long)(s[i] - '0'); i++; }
        } else if (c == '0') {
            while (i < n && s[i] >= '0' && s[i] <= '7') { v = v * 8 + (unsigned long long)(s[i] - '0'); i++; }
        } else {
            while (i < n && g_isdig(s[i])) { v = v * 10 + (unsigned long long)(s[i] - '0'); i++; }
        }
        if (i < n && g_isid(s[i])) return 0;
        g_tok(GT_NUM, 0, (long long)v);
        *ip = i;
        return 1;
    }
    if (g_isid0(c)) {
        uint32_t k = i;
        while (k < n && g_isid(s[k])) k++;
        int si;
        if (k == i + 1 && c == '.') {
            /* '.', the current location */
            si = g_newsym();
            gs[si].kind = GS_LABEL; gs[si].sec = g_sec; gs[si].item = g_mark();
        } else si = g_sym(s + i, k - i);
        g_tok(GT_SYM, 0, si);
        if (k < n && s[k] == '@') {
            uint32_t m = k + 1, me = m;
            while (me < n && g_isid(s[me])) me++;
            int mod = 0;
            if (g_lower_is(s + m, me - m, "plt")) mod = GM_PLT;
            else if (g_lower_is(s + m, me - m, "tpoff")) mod = GM_TPOFF;
            else if (g_lower_is(s + m, me - m, "gottpoff")) mod = GM_GOTTPOFF;
            else if (g_lower_is(s + m, me - m, "gotpcrel")) mod = GM_GOTPCREL;
            else { g_error("unsupported symbol modifier '@", g_cut(s + m, me - m), "'"); gp_bad = 1; return 0; }
            if (gp_mod) { g_error("two symbol modifiers in one expression", 0, 0); gp_bad = 1; return 0; }
            gp_mod = mod;
            if (mod == GM_TPOFF || mod == GM_GOTTPOFF) gs[si].tls = 1;
            k = me;
        }
        *ip = k;
        return 1;
    }
    return 0;
}

static int gp_bin(const char *s, uint32_t n, uint32_t *ip, int minprec)
{
    uint32_t i = *ip;
    if (!gp_primary(s, n, &i)) return 0;
    for (;;) {
        uint32_t q = g_ws(s, n, i);
        int len, prec;
        int op = gp_binop(s, n, q, &len, &prec);
        if (!op || prec < minprec) break;
        i = q + (uint32_t)len;
        if (!gp_bin(s, n, &i, prec + 1)) return 0;
        g_tok(GT_OP, op, 0);
    }
    *ip = i;
    return 1;
}

/* parse an expression at s[*ip]: its index, or -1 (nothing is reported) */
static int g_parse_expr(const char *s, uint32_t n, uint32_t *ip)
{
    int first = ngtk;
    uint32_t i = *ip;
    gp_mod = 0; gp_bad = 0;
    if (!gp_bin(s, n, &i, 1) || gp_bad) { ngtk = first; return -1; }
    if (ngx >= gxcap) {
        int nc = gxcap ? gxcap * 2 : 256;
        gx = (GExpr *)g_grow(gx, (uint32_t)ngx * (uint32_t)sizeof(GExpr), (uint32_t)nc * (uint32_t)sizeof(GExpr));
        gxcap = nc;
    }
    gx[ngx].first = first; gx[ngx].n = ngtk - first; gx[ngx].mod = gp_mod;
    *ip = g_ws(s, n, i);
    return ngx++;
}

/* the whole of s[0..n) as an expression, or -1 after an error */
static int g_expr_all(const char *s, uint32_t n)
{
    uint32_t i = 0;
    int e = g_parse_expr(s, n, &i);
    if (e < 0 || i != n) { g_error("bad expression '", g_cut(s, n), "'"); return -1; }
    return e;
}

/* a label's position (phase 1: after layout) */
long long g_pos(GSym *g) { return g->item >= 0 ? (long long)gi[g->item].off : g->value; }

static int g_symval(int si, int final, GVal *out)
{
    GSym *g = &gs[si];
    out->off = 0; out->plus = -1; out->minus = -1;
    if (g->kind == GS_ABS) { out->off = g->value; return 0; }
    if (g->kind == GS_EQU) {
        if (g->busy) { g_error("'", g->name ? g->name : "?", "' is defined in terms of itself"); return 1; }
        g->busy = 1;
        int r = g_eval(g->equ, final, out);
        g->busy = 0;
        return r;
    }
    out->plus = si;
    return 0;
}

/* phase 1: a difference of two labels of one section is a constant */
static void g_reduce(GVal *v, int final)
{
    if (!final || v->plus < 0 || v->minus < 0) return;
    GSym *a = &gs[v->plus], *b = &gs[v->minus];
    if (a->kind == GS_LABEL && b->kind == GS_LABEL && a->sec == b->sec) {
        v->off += g_pos(a) - g_pos(b);
        v->plus = -1; v->minus = -1;
    }
}

/* a + b or a - b; 1 when the result has more than one symbol of a sign */
static int g_addsub(GVal *a, const GVal *b, int sub, int final)
{
    int t[4], sg[4], k = 0;
    if (a->plus >= 0) { t[k] = a->plus; sg[k++] = 1; }
    if (a->minus >= 0) { t[k] = a->minus; sg[k++] = -1; }
    if (b->plus >= 0) { t[k] = b->plus; sg[k++] = sub ? -1 : 1; }
    if (b->minus >= 0) { t[k] = b->minus; sg[k++] = sub ? 1 : -1; }
    long long off = sub ? a->off - b->off : a->off + b->off;
    for (int i = 0; i < k; i++)
        for (int j = i + 1; j < k; j++)
            if (sg[i] && sg[j] && sg[i] == -sg[j] && t[i] == t[j]) { sg[i] = 0; sg[j] = 0; }
    if (final)
        for (int i = 0; i < k; i++)
            for (int j = 0; j < k; j++) {
                if (sg[i] != 1 || sg[j] != -1) continue;
                GSym *p = &gs[t[i]], *m = &gs[t[j]];
                if (p->kind == GS_LABEL && m->kind == GS_LABEL && p->sec == m->sec) {
                    off += g_pos(p) - g_pos(m);
                    sg[i] = 0; sg[j] = 0;
                }
            }
    a->off = off; a->plus = -1; a->minus = -1;
    for (int i = 0; i < k; i++) {
        if (sg[i] == 1) { if (a->plus >= 0) return 1; a->plus = t[i]; }
        else if (sg[i] == -1) { if (a->minus >= 0) return 1; a->minus = t[i]; }
    }
    return 0;
}

/* evaluate expression e.  Returns 0 (*out set), 1 after an error, or 2 when
 * (before layout) the value is not known yet */
int g_eval(int e, int final, GVal *out)
{
    GVal st[64];
    int sp = 0, unknown = 0;
    GExpr *x = &gx[e];
    for (int k = 0; k < x->n; k++) {
        GTok *t = &gtk[x->first + k];
        if (t->kind == GT_NUM || t->kind == GT_SYM) {
            if (sp >= 64) { g_error("expression too deep", 0, 0); return 1; }
            if (t->kind == GT_NUM) { st[sp].off = t->v; st[sp].plus = -1; st[sp].minus = -1; }
            else {
                int r = g_symval((int)t->v, final, &st[sp]);
                if (r == 1) return 1;
                if (r == 2) unknown = 1;
            }
            sp++;
            continue;
        }
        int op = t->op;
        if (op == 'n' || op == '~' || op == '!') {
            if (sp < 1) return 1;
            GVal *a = &st[sp - 1];
            if (op == 'n') {
                int p = a->plus;
                a->plus = a->minus; a->minus = p; a->off = -a->off;
                continue;
            }
            g_reduce(a, final);
            if (a->plus >= 0 || a->minus >= 0) { unknown = 1; a->plus = -1; a->minus = -1; continue; }
            a->off = op == '~' ? ~a->off : !a->off;
            continue;
        }
        if (sp < 2) return 1;
        GVal *a = &st[sp - 2], *b = &st[sp - 1];
        sp--;
        if (op == '+' || op == '-') {
            if (g_addsub(a, b, op == '-', final)) {
                if (!final) { unknown = 1; a->plus = -1; a->minus = -1; continue; }
                g_error("expression too complex (more than one symbol of a sign)", 0, 0);
                return 1;
            }
            continue;
        }
        g_reduce(a, final); g_reduce(b, final);
        if (a->plus >= 0 || a->minus >= 0 || b->plus >= 0 || b->minus >= 0) {
            if (!final) { unknown = 1; a->plus = -1; a->minus = -1; continue; }
            g_error("operator on a symbol that is not a constant", 0, 0);
            return 1;
        }
        long long u = a->off, v = b->off;
        long long r = 0;
        if (op == '*') r = u * v;
        else if (op == '/' || op == '%') {
            if (v == 0) { g_error("division by zero in an expression", 0, 0); return 1; }
            r = op == '/' ? u / v : u % v;
        }
        else if (op == 'S') r = (long long)((unsigned long long)u << (v & 63));
        else if (op == 'R') r = (long long)((unsigned long long)u >> (v & 63));
        else if (op == '|') r = u | v;
        else if (op == '&') r = u & v;
        else if (op == '^') r = u ^ v;
        else if (op == 'E') r = u == v ? -1 : 0;
        else if (op == 'N') r = u != v ? -1 : 0;
        else if (op == '<') r = u < v ? -1 : 0;
        else if (op == '>') r = u > v ? -1 : 0;
        else if (op == 'l') r = u <= v ? -1 : 0;
        else if (op == 'g') r = u >= v ? -1 : 0;
        else if (op == 'A') r = (u && v) ? 1 : 0;
        else if (op == 'O') r = (u || v) ? 1 : 0;
        a->off = r;
    }
    if (sp != 1) return 1;
    *out = st[0];
    g_reduce(out, final);
    return unknown ? 2 : 0;
}

/* a constant expression (known now); 0 after an error */
static int g_const(const char *s, uint32_t n, long long *v)
{
    int e = g_expr_all(s, n);
    if (e < 0) return 0;
    GVal r;
    int st = g_eval(e, 0, &r);
    if (st == 1) return 0;
    if (st == 2 || r.plus >= 0 || r.minus >= 0 || gx[e].mod) {
        g_error("expression must be a constant: '", g_cut(s, n), "'");
        return 0;
    }
    *v = r.off;
    return 1;
}

/* ------------------------------------------------------------------ */
/* sections */
static int g_prefix(const char *nm, uint32_t nl, const char *p)
{
    uint32_t k = 0;
    while (p[k]) { if (k >= nl || nm[k] != p[k]) return 0; k++; }
    return k == nl || nm[k] == '.';
}

/* the ELF type and flags GNU as gives a section of that name by default */
static void g_secdefault(const char *nm, uint32_t nl, int *type, int *flags)
{
    *type = OBJ_PROGBITS; *flags = 0;
    if (g_prefix(nm, nl, ".text") || g_prefix(nm, nl, ".init") || g_prefix(nm, nl, ".fini")) *flags = OBJ_ALLOC | OBJ_EXEC;
    else if (g_prefix(nm, nl, ".data") || g_prefix(nm, nl, ".data1") || g_prefix(nm, nl, ".ctors") ||
             g_prefix(nm, nl, ".dtors")) *flags = OBJ_ALLOC | OBJ_WRITE;
    else if (g_prefix(nm, nl, ".bss")) { *type = OBJ_NOBITS; *flags = OBJ_ALLOC | OBJ_WRITE; }
    else if (g_prefix(nm, nl, ".rodata") || g_prefix(nm, nl, ".rodata1")) *flags = OBJ_ALLOC;
    else if (g_prefix(nm, nl, ".tdata")) *flags = OBJ_ALLOC | OBJ_WRITE | OBJ_TLS;
    else if (g_prefix(nm, nl, ".tbss")) { *type = OBJ_NOBITS; *flags = OBJ_ALLOC | OBJ_WRITE | OBJ_TLS; }
    else if (g_prefix(nm, nl, ".init_array")) { *type = 14; *flags = OBJ_ALLOC | OBJ_WRITE; }
    else if (g_prefix(nm, nl, ".fini_array")) { *type = 15; *flags = OBJ_ALLOC | OBJ_WRITE; }
    else if (g_prefix(nm, nl, ".preinit_array")) { *type = 16; *flags = OBJ_ALLOC | OBJ_WRITE; }
    else if (g_is(nm, nl, ".note.GNU-stack")) *type = OBJ_PROGBITS;
    else if (nl >= 5 && nm[0] == '.' && nm[1] == 'n' && nm[2] == 'o' && nm[3] == 't' && nm[4] == 'e') *type = 7;
}

static int g_section(const char *nm, uint32_t nl, int type, int flags, uint32_t entsize)
{
    if (!entsize && type >= 14 && type <= 16) entsize = 8;          /* init / fini arrays: pointers */
    return obj_section_ex(p_dupn(nm, nl), type, flags, 1, entsize);
}

static int g_named_section(const char *nm, uint32_t nl)
{
    int type, flags;
    g_secdefault(nm, nl, &type, &flags);
    return g_section(nm, nl, type, flags, 0);
}

static void g_set_section(int sec)
{
    if (sec != g_sec) { g_prevsec = g_sec; g_sec = sec; }
}

/* ------------------------------------------------------------------ */
/* directive arguments: split on commas outside parentheses and strings */
#define GMAXARG 64
static uint32_t ga_s[GMAXARG], ga_n[GMAXARG];
static int g_args(const char *s, uint32_t n, uint32_t i)
{
    int na = 0, depth = 0, instr = 0;
    i = g_ws(s, n, i);
    if (i >= n) return 0;
    uint32_t st = i;
    for (uint32_t k = i; k <= n; k++) {
        char c = k < n ? s[k] : ',';
        if (instr) {
            if (c == '\\' && k + 1 < n) { k++; continue; }
            if (c == '"') instr = 0;
            if (k < n) continue;
        }
        if (k < n && c == '"') { instr = 1; continue; }
        if (k < n && c == '\'') {
            /* 'c, '\n, 'c' */
            k++;
            if (k < n && s[k] == '\\') k++;
            if (k + 1 < n && s[k + 1] == '\'') k++;
            if (k > n - 1) k = n - 1;
            continue;
        }
        if (c == '(') depth++;
        else if (c == ')') depth--;
        else if (c == ',' && (depth == 0 || k == n)) {
            if (na >= GMAXARG) { g_error("too many directive arguments", 0, 0); return na; }
            uint32_t a = g_ws(s, n, st), b = k;
            while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r')) b--;
            ga_s[na] = a; ga_n[na] = b - a; na++;
            st = k + 1;
        }
    }
    return na;
}

/* a symbol name argument */
static int g_namearg(const char *s, uint32_t n, int k)
{
    const char *p = s + ga_s[k];
    uint32_t l = ga_n[k];
    if (l >= 2 && p[0] == '"' && p[l - 1] == '"') { p++; l -= 2; }
    if (l == 0 || !g_isid0(p[0])) { g_error("bad symbol name '", g_cut(p, l), "'"); return -1; }
    for (uint32_t i = 0; i < l; i++) if (!g_isid(p[i])) { g_error("bad symbol name '", g_cut(p, l), "'"); return -1; }
    return g_sym(p, l);
}

/* a string literal at s[*ip]: its bytes appended to the current section */
static int g_string(const char *s, uint32_t n, uint32_t *ip, int zero)
{
    uint32_t i = g_ws(s, n, *ip);
    if (i >= n || s[i] != '"') { g_error("expected a string", 0, 0); return 0; }
    i++;
    uint8_t buf[256];
    uint32_t bn = 0;
    while (i < n && s[i] != '"') {
        long long v;
        if (s[i] == '\\') {
            v = gp_char(s, n, &i);
        } else v = (uint8_t)s[i++];
        buf[bn++] = (uint8_t)v;
        if (bn == sizeof buf) { g_emit(buf, bn, 0); bn = 0; }
    }
    if (i >= n) { g_error("unterminated string", 0, 0); return 0; }
    i++;
    if (zero) buf[bn++] = 0;
    if (bn) g_emit(buf, bn, 0);
    *ip = g_ws(s, n, i);
    return 1;
}

/* .byte / .short / .long / .quad: each value */
static void g_data(const char *s, uint32_t n, uint32_t i, int size)
{
    int na = g_args(s, n, i);
    for (int k = 0; k < na; k++) {
        const char *p = s + ga_s[k];
        uint32_t l = ga_n[k];
        if (l && p[0] == '"' && size == 1) { uint32_t q = 0; g_string(p, l, &q, 0); continue; }
        int e = g_expr_all(p, l);
        if (e < 0) continue;
        GVal v;
        int st = g_eval(e, 0, &v);
        if (st == 1) continue;
        uint8_t b[8];
        long long c = (st == 0 && v.plus < 0 && v.minus < 0 && !gx[e].mod) ? v.off : 0;
        for (int q = 0; q < size; q++) b[q] = (uint8_t)((unsigned long long)c >> (8 * q));
        uint32_t at;
        int it = g_emit(b, (uint32_t)size, &at);
        g_lastdata[g_sec] = 1;
        if (!(st == 0 && v.plus < 0 && v.minus < 0 && !gx[e].mod)) g_fix(it, at, size, e);
    }
}

static void g_leb(const char *s, uint32_t n, uint32_t i, int sgn)
{
    int na = g_args(s, n, i);
    for (int k = 0; k < na; k++) {
        long long v;
        if (!g_const(s + ga_s[k], ga_n[k], &v)) continue;
        uint8_t b[10];
        uint32_t bn = 0;
        unsigned long long u = (unsigned long long)v;
        for (;;) {
            uint8_t byte = (uint8_t)(u & 0x7F);
            if (sgn) {
                long long sv = v >> 7;
                int done = (sv == 0 && !(byte & 0x40)) || (sv == -1 && (byte & 0x40));
                v = sv; u = (unsigned long long)v;
                if (!done) byte |= 0x80;
                b[bn++] = byte;
                if (done) break;
            } else {
                u >>= 7;
                if (u) byte |= 0x80;
                b[bn++] = byte;
                if (!u) break;
            }
        }
        g_emit(b, bn, 0);
        g_lastdata[g_sec] = 1;
    }
}

static void g_align_item(uint32_t align, int fill, uint32_t max)
{
    if (align == 0) align = 1;
    if (align & (align - 1)) { g_error("alignment is not a power of 2", 0, 0); return; }
    int k = g_item(IT_ALIGN);
    gi[k].align = align; gi[k].fill = fill; gi[k].max = max;
    gi[k].afterdata = g_lastdata[g_sec];
}

/* .align / .balign / .p2align */
static void g_align_dir(const char *s, uint32_t n, uint32_t i, int p2)
{
    int na = g_args(s, n, i);
    long long a = 0, fill = -1, max = 0;
    if (na < 1 || !g_const(s + ga_s[0], ga_n[0], &a)) { if (na < 1) g_error("alignment expected", 0, 0); return; }
    if (na >= 2 && ga_n[1] && !g_const(s + ga_s[1], ga_n[1], &fill)) return;
    if (na >= 3 && ga_n[2] && !g_const(s + ga_s[2], ga_n[2], &max)) return;
    if (p2) { if (a < 0 || a > 30) { g_error("bad .p2align", 0, 0); return; } a = 1LL << a; }
    if (a < 0 || a > 0x40000000) { g_error("bad alignment", 0, 0); return; }
    int code = (obj_section_flags(g_sec) & OBJ_EXEC) != 0;
    g_align_item((uint32_t)a, fill >= 0 ? (int)(fill & 0xFF) : (code ? -1 : 0), (uint32_t)max);
}

/* .section NAME [, "flags" [, @type [, entsize]]] */
static int g_section_dir(const char *s, uint32_t n, uint32_t i)
{
    int na = g_args(s, n, i);
    if (na < 1) { g_error("section name expected", 0, 0); return -1; }
    const char *nm = s + ga_s[0];
    uint32_t nl = ga_n[0];
    if (nl >= 2 && nm[0] == '"' && nm[nl - 1] == '"') { nm++; nl -= 2; }
    if (!nl) { g_error("section name expected", 0, 0); return -1; }
    int type, flags;
    g_secdefault(nm, nl, &type, &flags);
    uint32_t entsize = 0;
    if (na >= 2) {
        const char *f = s + ga_s[1];
        uint32_t fl = ga_n[1];
        if (fl < 2 || f[0] != '"' || f[fl - 1] != '"') { g_error("section flags must be a string", 0, 0); return -1; }
        flags = 0;
        for (uint32_t k = 1; k + 1 < fl; k++) {
            char c = f[k];
            if (c == 'a') flags |= OBJ_ALLOC;
            else if (c == 'w') flags |= OBJ_WRITE;
            else if (c == 'x') flags |= OBJ_EXEC;
            else if (c == 'M') flags |= OBJ_MERGE;
            else if (c == 'S') flags |= OBJ_STRINGS;
            else if (c == 'T') flags |= OBJ_TLS;
            else { char cs[2]; cs[0] = c; cs[1] = 0; g_error("unsupported section flag '", p_dupn(cs, 1), "'"); return -1; }
        }
    }
    if (na >= 3) {
        const char *t = s + ga_s[2];
        uint32_t tl = ga_n[2];
        if (tl && (t[0] == '@' || t[0] == '%')) { t++; tl--; }
        if (g_is(t, tl, "progbits")) type = OBJ_PROGBITS;
        else if (g_is(t, tl, "nobits")) type = OBJ_NOBITS;
        else if (g_is(t, tl, "note")) type = 7;
        else if (g_is(t, tl, "init_array")) type = 14;
        else if (g_is(t, tl, "fini_array")) type = 15;
        else if (g_is(t, tl, "preinit_array")) type = 16;
        else { g_error("unsupported section type '", g_cut(t, tl), "'"); return -1; }
    }
    if (na >= 4) {
        long long es;
        if (!g_const(s + ga_s[3], ga_n[3], &es)) return -1;
        entsize = (uint32_t)es;
    }
    if (na >= 5) { g_error("section groups and extra section arguments are not supported", 0, 0); return -1; }
    return g_section(nm, nl, type, flags, entsize);
}

static void g_define_label(int si)
{
    GSym *g = &gs[si];
    if (g->kind != GS_NONE || g->common) {
        g_error("symbol '", g->name ? g->name : "?", "' is already defined");
        return;
    }
    g->kind = GS_LABEL; g->sec = g_sec; g->item = g_mark();
}

static void g_set(int si, const char *s, uint32_t n)
{
    GSym *g = &gs[si];
    if (g->kind == GS_LABEL || g->common) { g_error("symbol '", g->name, "' is already defined"); return; }
    int e = g_expr_all(s, n);
    if (e < 0) return;
    GVal v;
    int st = g_eval(e, 0, &v);
    if (st == 1) return;
    if (st == 0 && v.plus < 0 && v.minus < 0 && !gx[e].mod) { g->kind = GS_ABS; g->value = v.off; return; }
    g->kind = GS_EQU; g->equ = e;
}

/* ------------------------------------------------------------------ */
/* directives */
static void g_directive(const char *s, uint32_t n, uint32_t i)
{
    uint32_t ds = i;
    i++;
    while (i < n && g_isid(s[i])) i++;
    const char *d = s + ds;
    uint32_t dl = i - ds;
    uint32_t a = g_ws(s, n, i);
#define D(x) g_is(d, dl, x)
    if (D(".text")) { g_set_section(g_named_section(".text", 5)); return; }
    if (D(".data")) { g_set_section(g_named_section(".data", 5)); return; }
    if (D(".bss")) { g_set_section(g_named_section(".bss", 4)); return; }
    if (D(".section")) { int sec = g_section_dir(s, n, a); if (sec > 0) g_set_section(sec); return; }
    if (D(".pushsection")) {
        int sec = g_section_dir(s, n, a);
        if (sec <= 0) return;
        if (g_nsecstack >= 16) { g_error(".pushsection nested too deeply", 0, 0); return; }
        g_secstack[g_nsecstack] = g_sec; g_secprev[g_nsecstack] = g_prevsec; g_nsecstack++;
        g_set_section(sec);
        return;
    }
    if (D(".popsection")) {
        if (!g_nsecstack) { g_error(".popsection without .pushsection", 0, 0); return; }
        g_nsecstack--;
        g_sec = g_secstack[g_nsecstack]; g_prevsec = g_secprev[g_nsecstack];
        return;
    }
    if (D(".previous")) { int t = g_sec; g_sec = g_prevsec; g_prevsec = t; return; }
    if (D(".globl") || D(".global") || D(".weak") || D(".local") || D(".hidden") || D(".protected") || D(".internal")) {
        int na = g_args(s, n, a);
        if (!na) { g_error("symbol name expected", 0, 0); return; }
        for (int k = 0; k < na; k++) {
            int si = g_namearg(s, n, k);
            if (si < 0) continue;
            GSym *g = &gs[si];
            if (D(".globl") || D(".global")) { if (g->bind != GB_WEAK) g->bind = GB_GLOBAL; }
            else if (D(".weak")) g->bind = GB_WEAK;
            else if (D(".local")) g->bind = GB_LOCAL;
            else if (D(".hidden")) g->vis = OBJ_VIS_HIDDEN;
            else if (D(".protected")) g->vis = OBJ_VIS_PROTECTED;
            else g->vis = OBJ_VIS_INTERNAL;
        }
        return;
    }
    if (D(".type")) {
        int na = g_args(s, n, a);
        uint32_t nm_end = a;
        if (na == 1) {
            /* .type name STT_FUNC (no comma) */
            while (nm_end < n && g_isid(s[nm_end])) nm_end++;
            ga_s[1] = g_ws(s, n, nm_end); ga_n[1] = n - ga_s[1];
            ga_n[0] = nm_end - a;
            na = 2;
        }
        if (na != 2) { g_error("bad .type", 0, 0); return; }
        int si = g_namearg(s, n, 0);
        if (si < 0) return;
        const char *t = s + ga_s[1];
        uint32_t tl = ga_n[1];
        if (tl && (t[0] == '@' || t[0] == '%')) { t++; tl--; }
        if (tl >= 2 && t[0] == '"' && t[tl - 1] == '"') { t++; tl -= 2; }
        int ty;
        if (g_is(t, tl, "function") || g_is(t, tl, "STT_FUNC")) ty = OBJ_FUNC;
        else if (g_is(t, tl, "object") || g_is(t, tl, "STT_OBJECT") || g_is(t, tl, "common") || g_is(t, tl, "STT_COMMON")) ty = OBJ_OBJECT;
        else if (g_is(t, tl, "tls_object") || g_is(t, tl, "STT_TLS")) ty = OBJ_TLSOBJ;
        else if (g_is(t, tl, "notype") || g_is(t, tl, "STT_NOTYPE")) ty = OBJ_NOTYPE;
        else { g_error("unsupported symbol type '", g_cut(t, tl), "'"); return; }
        gs[si].type = ty;
        return;
    }
    if (D(".size")) {
        int na = g_args(s, n, a);
        if (na != 2) { g_error("bad .size", 0, 0); return; }
        int si = g_namearg(s, n, 0);
        if (si < 0) return;
        int e = g_expr_all(s + ga_s[1], ga_n[1]);
        if (e >= 0) gs[si].size_expr = e;
        return;
    }
    if (D(".set") || D(".equ") || D(".equiv")) {
        int na = g_args(s, n, a);
        if (na != 2) { g_error("bad ", g_cut(d, dl), ""); return; }
        int si = g_namearg(s, n, 0);
        if (si < 0) return;
        if (D(".equiv") && gs[si].kind != GS_NONE) { g_error("symbol '", gs[si].name, "' is already defined"); return; }
        g_set(si, s + ga_s[1], ga_n[1]);
        return;
    }
    if (D(".comm") || D(".lcomm")) {
        int na = g_args(s, n, a);
        long long size = 0, al = 0;
        if (na < 2 || na > 3) { g_error("bad ", g_cut(d, dl), ""); return; }
        int si = g_namearg(s, n, 0);
        if (si < 0 || !g_const(s + ga_s[1], ga_n[1], &size)) return;
        if (na == 3 && !g_const(s + ga_s[2], ga_n[2], &al)) return;
        GSym *g = &gs[si];
        if (g->kind != GS_NONE || g->common) { g_error("symbol '", g->name, "' is already defined"); return; }
        if (D(".comm") && g->bind != GB_LOCAL) {
            if (!al) {
                /* as: the size rounded up to a power of two, at most 16 */
                al = 1;
                while (al < 16 && al < size) al *= 2;
            }
            g->common = 1; g->csize = size; g->value = al;
            if (g->type < 0) g->type = OBJ_OBJECT;
            return;
        }
        int was = g_sec, wasprev = g_prevsec;
        g_sec = g_named_section(".bss", 4);
        if (!al) {
            /* as: the largest power of two up to the size, at most 8 */
            al = 1;
            while (al < 8 && al * 2 <= size) al *= 2;
        }
        if (al > 1) g_align_item((uint32_t)al, 0, 0);
        g_define_label(si);
        g_emit(0, (uint32_t)size, 0);
        if (g->type < 0) g->type = OBJ_OBJECT;
        if (g->size_expr < 0) {
            int first = ngtk;
            g_tok(GT_NUM, 0, size);
            if (ngx >= gxcap) {
                int nc = gxcap ? gxcap * 2 : 256;
                gx = (GExpr *)g_grow(gx, (uint32_t)ngx * (uint32_t)sizeof(GExpr), (uint32_t)nc * (uint32_t)sizeof(GExpr));
                gxcap = nc;
            }
            gx[ngx].first = first; gx[ngx].n = 1; gx[ngx].mod = 0;
            g->size_expr = ngx++;
        }
        g_sec = was; g_prevsec = wasprev;
        return;
    }
    if (D(".byte")) { g_data(s, n, a, 1); return; }
    if (D(".short") || D(".hword") || D(".value") || D(".word") || D(".2byte")) { g_data(s, n, a, 2); return; }
    if (D(".long") || D(".int") || D(".4byte")) { g_data(s, n, a, 4); return; }
    if (D(".quad") || D(".8byte")) { g_data(s, n, a, 8); return; }
    if (D(".uleb128")) { g_leb(s, n, a, 0); return; }
    if (D(".sleb128")) { g_leb(s, n, a, 1); return; }
    if (D(".ascii") || D(".asciz") || D(".string")) {
        uint32_t q = a;
        for (;;) {
            if (!g_string(s, n, &q, !D(".ascii"))) return;
            g_lastdata[g_sec] = 1;
            if (q >= n) break;
            if (s[q] != ',') { g_error("junk after a string", 0, 0); return; }
            q++;
        }
        return;
    }
    if (D(".zero") || D(".skip") || D(".space")) {
        int na = g_args(s, n, a);
        long long cnt = 0, fill = 0;
        if (na < 1 || na > 2 || !g_const(s + ga_s[0], ga_n[0], &cnt)) { if (na < 1 || na > 2) g_error("bad ", g_cut(d, dl), ""); return; }
        if (na == 2 && !g_const(s + ga_s[1], ga_n[1], &fill)) return;
        if (cnt < 0 || cnt > 0x10000000) { g_error("bad size in ", g_cut(d, dl), ""); return; }
        if (fill == 0) g_emit(0, (uint32_t)cnt, 0);
        else {
            uint8_t b = (uint8_t)fill;
            for (long long k = 0; k < cnt; k++) g_emit(&b, 1, 0);
        }
        g_lastdata[g_sec] = 1;
        return;
    }
    if (D(".fill")) {
        int na = g_args(s, n, a);
        long long rep = 0, size = 1, val = 0;
        if (na < 1 || na > 3 || !g_const(s + ga_s[0], ga_n[0], &rep)) { if (na < 1 || na > 3) g_error("bad .fill", 0, 0); return; }
        if (na >= 2 && !g_const(s + ga_s[1], ga_n[1], &size)) return;
        if (na >= 3 && !g_const(s + ga_s[2], ga_n[2], &val)) return;
        if (rep < 0 || rep > 0x10000000 || size < 0 || size > 8) { g_error("bad .fill", 0, 0); return; }
        uint8_t b[8];
        for (int q = 0; q < 8; q++) b[q] = (uint8_t)(q < 4 ? ((unsigned long long)val >> (8 * q)) : 0);
        for (long long k = 0; k < rep; k++) g_emit(b, (uint32_t)size, 0);
        g_lastdata[g_sec] = 1;
        return;
    }
    if (D(".align") || D(".balign")) { g_align_dir(s, n, a, 0); return; }
    if (D(".p2align")) { g_align_dir(s, n, a, 1); return; }
    if (D(".file") || D(".ident") || D(".loc") || D(".code64") || D(".att_syntax") || D(".arch") ||
        D(".addrsig") || D(".addrsig_sym") || D(".gnu_attribute") || D(".end") ||
        (dl > 5 && g_is(d, 5, ".cfi_")))
        return;
    g_error("unsupported assembler directive '", g_cut(d, dl), "'");
#undef D
}

/* ------------------------------------------------------------------ */
/* instructions */
static int g_xhook(const char *s, uint32_t n, uint32_t *ip, int ctx, long long *val, int *symbolic)
{
    uint32_t i = *ip;
    int e = g_parse_expr(s, n, &i);
    if (e < 0) return 0;
    *ip = i;
    GVal v;
    int st = g_eval(e, 0, &v);
    if (st == 1) return 0;
    if (st == 0 && v.plus < 0 && v.minus < 0 && !gx[e].mod) { *val = v.off; *symbolic = 0; return 1; }
    *val = 0; *symbolic = 1;
    if (ctx == 1) g_pend_disp = e; else g_pend_imm = e;
    return 1;
}

/* the REX byte of an encoded instruction (after its legacy prefixes), or 0 */
static int g_rex(const uint8_t *b, int n)
{
    int k = 0;
    while (k < n && (b[k] == 0xF0 || b[k] == 0xF2 || b[k] == 0xF3 || b[k] == 0x2E || b[k] == 0x36 ||
                     b[k] == 0x3E || b[k] == 0x26 || b[k] == 0x64 || b[k] == 0x65 || b[k] == 0x66 || b[k] == 0x67)) k++;
    return (k < n && (b[k] & 0xF0) == 0x40) ? b[k] : 0;
}

static void g_insn(const char *s, uint32_t n, uint32_t i)
{
    uint32_t ms = i;
    while (i < n && (g_isid(s[i]) && s[i] != '.')) i++;
    const char *mn = s + ms;
    uint32_t ml = i - ms;
    uint32_t a = g_ws(s, n, i);
    /* direct jmp / jCC / call to a label or symbol */
    int bop = -1, cc = 0;
    if (g_is(mn, ml, "jmp") || g_is(mn, ml, "jmpq")) bop = 0;
    else if (g_is(mn, ml, "call") || g_is(mn, ml, "callq")) bop = 1;
    else if (ml >= 2 && mn[0] == 'j') { cc = cc_asm_condcode(mn + 1, ml - 1); if (cc >= 0) bop = 2; }
    if (bop >= 0 && a < n && s[a] != '*' && s[a] != '%' && s[a] != '$') {
        int e = g_expr_all(s + a, n - a);
        if (e < 0) return;
        if (gx[e].mod && gx[e].mod != GM_PLT) { g_error("bad modifier on a branch target", 0, 0); return; }
        int k = g_item(IT_BRANCH);
        gi[k].bop = bop; gi[k].cc = cc; gi[k].target = e;
        g_lastdata[g_sec] = 0;
        return;
    }
    if (bop == 2) { g_error("unsupported operand of '", g_cut(mn, ml), "'"); return; }
    uint8_t buf[32];
    g_pend_disp = -1; g_pend_imm = -1;
    cc_asm_xhook = g_xhook;
    int len = cc_asm_insn(s + ms, n - ms, 1, buf, sizeof buf, g_file, g_line);
    cc_asm_xhook = 0;
    if (len < 0) return;
    uint32_t at;
    int it = g_emit(buf, (uint32_t)len, &at);
    g_lastdata[g_sec] = 0;
    int rex = g_rex(buf, len);
    if (g_pend_disp >= 0) {
        if (cc_asm_disp_at < 0) { g_error("internal error: no displacement field", 0, 0); return; }
        g_fix(it, at + (uint32_t)cc_asm_disp_at, 4, g_pend_disp);
        GFix *f = &gf[ngf - 1];
        f->pcrel = cc_asm_disp_rip; f->disp = 1; f->rex = rex != 0;
        f->tail = len - cc_asm_disp_at;
    }
    if (g_pend_imm >= 0) {
        if (cc_asm_imm_at < 0) { g_error("internal error: no immediate field", 0, 0); return; }
        g_fix(it, at + (uint32_t)cc_asm_imm_at, cc_asm_imm_len, g_pend_imm);
        GFix *f = &gf[ngf - 1];
        f->sx = (rex & 8) || (ml >= 4 && mn[0] == 'p' && mn[1] == 'u' && mn[2] == 's' && mn[3] == 'h');
        f->rex = rex != 0;
    }
}

/* ------------------------------------------------------------------ */
/* one statement (no comments, no ';') */
static void g_stmt(const char *s, uint32_t n)
{
    uint32_t i = g_ws(s, n, 0);
    for (;;) {
        uint32_t k = i;
        if (k < n && g_isdig(s[k])) {
            while (k < n && g_isdig(s[k])) k++;
            uint32_t q = g_ws(s, n, k);
            if (q < n && s[q] == ':') {
                long long num = 0;
                for (uint32_t p = i; p < k; p++) num = num * 10 + (s[p] - '0');
                GNum *l = g_numlab(num);
                int si = l->next >= 0 ? l->next : g_newsym();
                l->next = -1; l->last = si;
                gs[si].kind = GS_LABEL; gs[si].sec = g_sec; gs[si].item = g_mark();
                i = g_ws(s, n, q + 1);
                continue;
            }
            break;
        }
        if (k < n && g_isid0(s[k])) {
            while (k < n && g_isid(s[k])) k++;
            uint32_t q = g_ws(s, n, k);
            if (q < n && s[q] == ':' && !(q + 1 < n && s[q + 1] == ':')) {
                g_define_label(g_sym(s + i, k - i));
                i = g_ws(s, n, q + 1);
                continue;
            }
            if (q < n && s[q] == '=' && !(q + 1 < n && s[q + 1] == '=')) {
                uint32_t e = n;
                while (e > q + 1 && (s[e - 1] == ' ' || s[e - 1] == '\t')) e--;
                g_set(g_sym(s + i, k - i), s + g_ws(s, n, q + 1), e - g_ws(s, n, q + 1));
                return;
            }
        }
        break;
    }
    if (i >= n) return;
    if (s[i] == '.') { g_directive(s, n, i); return; }
    if (!g_isid0(s[i])) { g_error("junk in assembly: '", g_cut(s + i, n - i), "'"); return; }
    g_insn(s, n, i);
}

void gas_begin(int c_context)
{
    gs = 0; ngs = 0; gscap = 0;
    for (int k = 0; k < 1024; k++) ghash[k] = -1;
    gtk = 0; ngtk = 0; gtkcap = 0;
    gx = 0; ngx = 0; gxcap = 0;
    gi = 0; ngi = 0; gicap = 0;
    gf = 0; ngf = 0; gfcap = 0;
    gnum = 0; ngnum = 0; gnumcap = 0;
    g_cctx = c_context;
    g_unitno = 0;
    for (int k = 0; k < GMAXSEC; k++) { g_touched[k] = -1; g_lastdata[k] = 0; g_base[k] = 0; }
    g_nsecstack = 0;
    if (!c_context) {
        /* as GNU as: .text, .data and .bss always exist */
        g_named_section(".text", 5);
        g_named_section(".data", 5);
        g_named_section(".bss", 4);
    }
}

int gas_unit(const char *text, uint32_t len, const char *file, int line)
{
    g_err0 = cc_nerrors;
    g_unitno++;
    g_unit_item = ngi;
    g_unit_fix = ngf;
    g_file = file;
    g_line = line;
    g_sec = g_named_section(".text", 5);
    g_prevsec = g_sec;
    /* statements: split on newlines and ';', without comments */
    char *buf = (char *)heap_alloc(len + 1);
    uint32_t bn = 0;
    int bol = 1;
    for (uint32_t i = 0; i <= len; i++) {
        char c = i < len ? text[i] : '\n';
        if (bol) {
            /* a line marker from the preprocessor: # 12 "file" */
            uint32_t q = i;
            while (q < len && (text[q] == ' ' || text[q] == '\t')) q++;
            if (q < len && text[q] == '#' && q + 2 < len && text[q + 1] == ' ' && g_isdig(text[q + 2])) {
                uint32_t r = q + 2;
                int ln = 0;
                while (r < len && g_isdig(text[r])) ln = ln * 10 + (text[r++] - '0');
                while (r < len && text[r] == ' ') r++;
                if (r < len && text[r] == '"') {
                    uint32_t fe = r + 1;
                    while (fe < len && text[fe] != '"' && text[fe] != '\n') fe++;
                    g_file = p_dupn(text + r + 1, fe - r - 1);
                }
                while (r < len && text[r] != '\n') r++;
                g_line = ln - 1;
                i = r;
                bol = 1;
                g_line++;
                continue;
            }
            bol = 0;
            /* '/' first on a line starts a comment */
            if (q < len && text[q] == '/' && !(q + 1 < len && text[q + 1] == '*')) {
                while (i < len && text[i] != '\n') i++;
                c = '\n';
            }
        }
        if (c == '"') {
            buf[bn++] = c;
            i++;
            while (i < len && text[i] != '"' && text[i] != '\n') {
                if (text[i] == '\\' && i + 1 < len) buf[bn++] = text[i++];
                buf[bn++] = text[i++];
            }
            if (i < len && text[i] == '"') buf[bn++] = '"';
            else i--;
            continue;
        }
        if (c == '\'') {
            buf[bn++] = c;
            if (i + 1 < len && text[i + 1] != '\n') {
                if (text[i + 1] == '\\' && i + 2 < len) buf[bn++] = text[++i];
                buf[bn++] = text[++i];
                if (i + 1 < len && text[i + 1] == '\'') buf[bn++] = text[++i];
            }
            continue;
        }
        if (c == '/' && i + 1 < len && text[i + 1] == '*') {
            i += 2;
            while (i < len && !(text[i] == '*' && i + 1 < len && text[i + 1] == '/')) {
                if (text[i] == '\n') {
                    /* keep the line count: end the statement here */
                    if (bn) g_stmt(buf, bn);
                    bn = 0;
                    g_line++;
                }
                i++;
            }
            if (i >= len) { g_error("unterminated comment", 0, 0); break; }
            i++;
            buf[bn++] = ' ';
            continue;
        }
        if (c == '#') {
            while (i < len && text[i] != '\n') i++;
            c = '\n';
        }
        if (c == '\n' || c == ';') {
            if (bn) g_stmt(buf, bn);
            bn = 0;
            if (c == '\n') { g_line++; bol = 1; }
            if (cc_nerrors - g_err0 > 20) break;
            continue;
        }
        buf[bn++] = c;
    }
    if (cc_nerrors != g_err0) return -1;
    for (int k = 0; k < ngnum; k++)
        if (gnum[k].next >= 0) {
            g_error("numeric label referenced forward but never defined", 0, 0);
            return -1;
        }

    g_layout();
    for (int k = g_unit_item; k < ngi; k++) {
        GItem *it = &gi[k];
        if (it->kind == IT_BRANCH) g_branch_bytes(it);
        else if (it->kind == IT_ALIGN) {
            if (!g_nobits(it->sec) && it->size) {
                it->b = (uint8_t *)heap_alloc(it->size);
                if (it->fill < 0) g_nops(it->b, it->size, it->afterdata);
                else for (uint32_t q = 0; q < it->size; q++) it->b[q] = (uint8_t)it->fill;
            }
            obj_section(obj_section_name(it->sec), obj_section_type(it->sec), obj_section_flags(it->sec), it->align);
        }
    }
    for (int k = g_unit_fix; k < ngf; k++) g_resolve_fix(&gf[k]);
    if (cc_nerrors != g_err0) return -1;
    for (int k = g_unit_item; k < ngi; k++) {
        GItem *it = &gi[k];
        if (!it->size) continue;
        uint32_t at = obj_put(it->sec, g_nobits(it->sec) ? 0 : it->b, it->size);
        if (at != it->off) { cc_error(file, line, "internal error: assembler layout mismatch", 0, 0); return -1; }
    }
    g_symbols();
    /* the unit's labels are final now */
    for (int k = 0; k < ngs; k++)
        if (gs[k].kind == GS_LABEL && gs[k].item >= 0) { gs[k].value = gi[gs[k].item].off; gs[k].item = -1; }
    return cc_nerrors != g_err0 ? -1 : 0;
}
