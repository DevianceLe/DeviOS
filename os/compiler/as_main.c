/* as_main.c -- the assembler's driver: the command line, the passes,
 * sections, labels and the data directives.
 *
 *   as -f bin|elf64 [-D NAME[=VAL]]... [-I DIR/]... [-w...] SRC -o OUT
 *
 * Pass 1 runs line by line together with the preprocessor, so a %if can
 * read an equ defined above it.  The statements are kept, and passes 2, 3 ...
 * go over them again until no label moves (jumps start out short; a jump
 * whose target turns out too far grows to near).  The last pass writes the
 * bytes and the relocations. */
#include "as.h"

const char *as_file = "";
int         as_line;
int         as_errors;
int         as_default_rel;
u64         as_org;
Section   **as_secs;
int         as_nsecs;
static int  capsecs;
static int  changed;          /* a label moved in this pass */
static int  bits_default;

static Stmt **stmts;
static int    nstmts, capstmts;

/* ------------------------------------------------------------------ */
/* diagnostics */
static void msg(const char *kind, const char *a, const char *b, const char *c)
{
    char num[24];
    out_str(2, as_file && *as_file ? as_file : "as");
    if (as_line > 0) {
        fmt_i64(num, as_line);
        out_str(2, ":");
        out_str(2, num);
    }
    out_str(2, ": ");
    out_str(2, kind);
    out_str(2, a);
    out_str(2, b);
    out_str(2, c);
    out_str(2, "\n");
}

void as_error(const char *a, const char *b, const char *c)
{
    as_errors++;
    msg("error: ", a, b, c);
}

/* warnings come only from the preprocessor and the parser, which see each
 * line once, so each is printed once (as nasm prints them) */
void as_warn(const char *a, const char *b, const char *c)
{
    msg("warning: ", a, b, c);
}

void as_fatal(const char *a, const char *b, const char *c)
{
    msg("fatal: ", a, b, c);
    aio_exit(1);
}

/* ------------------------------------------------------------------ */
/* sections */
Section *as_sec(int i)
{
    return as_secs[i];
}

static int sec_find(const char *name)
{
    int i;
    for (i = 0; i < as_nsecs; i++)
        if (!xstrcmp(as_secs[i]->name, name)) return i;
    return -1;
}

static int sec_new(const char *name)
{
    Section *s;
    if (as_nsecs == capsecs) {
        int nc = capsecs ? capsecs * 2 : 16;
        as_secs = (Section **)xgrow(as_secs, sizeof(Section *) * (u64)capsecs, sizeof(Section *) * (u64)nc);
        capsecs = nc;
    }
    s = (Section *)xalloc(sizeof(Section));
    s->name = xstrdup(name);
    s->alloc = 1;
    s->align = 1;
    as_secs[as_nsecs] = s;
    return as_nsecs++;
}

/* nasm's elf64 defaults for a new section, by name */
static void sec_defaults(Section *s)
{
    const char *n = s->name;
    s->nobits = 0;
    s->alloc = 1;
    s->exec = 0;
    s->write = 0;
    s->tls = 0;
    s->align = 1;
    if (!xstrcmp(n, ".text")) { s->exec = 1; s->align = 16; }
    else if (!xstrcmp(n, ".rodata") || !xstrcmp(n, ".lrodata")) { s->align = 4; }
    else if (!xstrcmp(n, ".data") || !xstrcmp(n, ".ldata")) { s->write = 1; s->align = 4; }
    else if (!xstrcmp(n, ".bss") || !xstrcmp(n, ".lbss")) { s->nobits = 1; s->write = 1; s->align = 4; }
    else if (!xstrcmp(n, ".tdata")) { s->write = 1; s->tls = 1; s->align = 4; }
    else if (!xstrcmp(n, ".tbss")) { s->nobits = 1; s->write = 1; s->tls = 1; s->align = 4; }
    else if (!xstrcmp(n, ".comment")) { s->alloc = 0; s->align = 1; }
}

int as_section_get(const char *name, Stmt *st, int have_attrs, int progbits, int alloc, int exec, int write,
                   int tls, u64 align)
{
    int i = sec_find(name);
    Section *s;
    (void)st;
    if (i >= 0) return i;
    if (!as_fmt_elf && as_nsecs > 0) {
        as_error("this assembler writes one section in -f bin (`", name, "')");
        return -1;
    }
    i = sec_new(name);
    s = as_secs[i];
    if (as_fmt_elf) sec_defaults(s);
    else { s->exec = 1; s->align = 4; }
    if (have_attrs) {
        s->nobits = !progbits;
        s->alloc = alloc;
        s->exec = exec;
        s->write = write;
        s->tls = tls;
        if (align) s->align = align;
    }
    return i;
}

int as_cur_section(void)
{
    if (as_cur_sec < 0) {
        int i = sec_find(".text");
        if (i < 0) {
            i = sec_new(".text");
            if (as_fmt_elf) sec_defaults(as_secs[i]);
            else { as_secs[i]->exec = 1; as_secs[i]->align = 4; }
        }
        as_cur_sec = i;
        as_cur_off = as_secs[i]->size;
    }
    return as_cur_sec;
}

static void switch_section(int i)
{
    if (as_cur_sec >= 0) as_secs[as_cur_sec]->size = as_cur_off;
    as_cur_sec = i;
    as_cur_off = as_secs[i]->size;
}

/* ------------------------------------------------------------------ */
/* output of bytes in the current section */
static void emit_bytes(const u8 *p, u64 n)
{
    Section *s;
    int i = as_cur_section();
    s = as_secs[i];
    if (as_final && !s->nobits) {
        if (s->data.len != as_cur_off) {
            /* only happens after an error */
            buf_fill(&s->data, 0, as_cur_off > s->data.len ? as_cur_off - s->data.len : 0);
        }
        buf_put(&s->data, p, n);
    }
    as_cur_off += n;
}

static void emit_zeros(u64 n)
{
    Section *s;
    int i = as_cur_section();
    s = as_secs[i];
    if (as_final && !s->nobits) buf_fill(&s->data, 0, n);
    as_cur_off += n;
}

static void emit_fill(int byte, u64 n)
{
    Section *s;
    int i = as_cur_section();
    s = as_secs[i];
    if (as_final && !s->nobits) buf_fill(&s->data, byte, n);
    as_cur_off += n;
}

/* ------------------------------------------------------------------ */
/* labels */
static void define_label(Sym *s)
{
    int seg = as_cur_section();
    i64 off = (i64)as_cur_off;
    if (s->kind == SYM_EXTERN) {
        /* nasm: an extern that the file defines is a global definition */
        s->global = 1;
        changed = 1;
        sym_move_order(s);
    }
    if (s->kind == SYM_EQU || (s->kind == SYM_LABEL && s->defpass == as_pass)) {
        as_error("label `", s->name, "' inconsistently redefined");
        return;
    }
    if (s->kind == SYM_LABEL && s->defpass && (s->seg != seg || s->off != off)) changed = 1;
    if (s->kind != SYM_LABEL) changed = 1;
    s->kind = SYM_LABEL;
    s->seg = seg;
    s->off = off;
    s->defpass = as_pass;
    sym_note_order(s);
}

static void define_equ(Sym *s, Expr *e)
{
    Val v;
    eval_expr(e, &v);
    if (v.r1 >= 0 || v.bad) {
        if (!v.unknown) as_error("invalid value in an equ", "", "");
        return;
    }
    if (v.ext) {
        as_error("an equ cannot refer to an external symbol", "", "");
        return;
    }
    if (s->kind == SYM_LABEL || s->kind == SYM_EXTERN) {
        as_error("symbol `", s->name, "' redefined");
        return;
    }
    if (v.unknown) {
        if (s->kind == SYM_EQU && s->defpass) changed = 1;
        s->defpass = 0;
        s->kind = SYM_EQU;
        sym_note_order(s);
        return;
    }
    if (s->kind == SYM_EQU && s->defpass) {
        if (s->defpass == as_pass) {
            as_error("symbol `", s->name, "' redefined");
            return;
        }
        if (s->val.off != v.off || s->val.seg != v.seg || s->val.scoef != v.scoef) changed = 1;
    } else changed = 1;
    s->kind = SYM_EQU;
    s->val = v;
    s->defpass = as_pass;
    sym_note_order(s);
}

/* ------------------------------------------------------------------ */
/* one statement */
static i64 eval_count(Expr *e, const char *what)
{
    Val v;
    eval_expr(e, &v);
    if (!val_is_abs(&v)) {
        if (as_final || !v.unknown) as_error("non-constant argument supplied to ", what, "");
        return 0;
    }
    return v.off;
}

static void do_data(Stmt *st)
{
    int i;
    u8 tmp[16];
    for (i = 0; i < st->nitems; i++) {
        DItem *it = &st->items[i];
        if (it->isstr) {
            u64 n = it->n, pad = 0;
            if (st->unit > 1 && n % (u64)st->unit) pad = (u64)st->unit - n % (u64)st->unit;
            if (n == 0 && st->unit > 1) pad = 0;
            emit_bytes(it->s, n);
            emit_zeros(pad);
        } else {
            Val v;
            int n = st->unit;
            if (n > 8) {
                as_error("dt/do/dy/dz with numbers is not supported", "", "");
                emit_zeros((u64)n);
                continue;
            }
            eval_expr(it->e, &v);
            xmemset(tmp, 0, sizeof(tmp));
            if (as_final) emit_value(tmp, &v, n, as_cur_off, 0, 0, 0);
            emit_bytes(tmp, (u64)n);
        }
    }
}

static u64 data_size(Stmt *st)
{
    int i;
    u64 n = 0;
    for (i = 0; i < st->nitems; i++) {
        DItem *it = &st->items[i];
        if (it->isstr) {
            u64 k = it->n;
            if (st->unit > 1 && k % (u64)st->unit) k += (u64)st->unit - k % (u64)st->unit;
            n += k;
        } else n += (u64)st->unit;
    }
    return n;
}

static void do_insn(Stmt *st, i64 times)
{
    u8 buf[64];
    i64 k;
    int len;
    as_cur_section();
    if (!as_final) {
        len = encode_insn(st, buf);
        if (len < 0) return;
        as_cur_section();
        as_cur_off += (u64)len * (u64)times;
        return;
    }
    for (k = 0; k < times; k++) {
        as_cur_section();
        len = encode_insn(st, buf);
        if (len < 0) return;
        emit_bytes(buf, (u64)len);
    }
}

static void run_stmt(Stmt *st)
{
    i64 times = 1, k;
    as_file = st->file;
    as_line = st->line;
    if (st->label && st->kind != ST_EQU) define_label(st->label);
    as_here = as_cur_off;
    if (st->times) {
        times = eval_count(st->times, "TIMES");
        if (times < 0) {
            if (as_final) as_error("TIMES value is negative", "", "");
            times = 0;
        }
    }
    switch (st->kind) {
    case ST_NONE:
        break;
    case ST_INSN:
        do_insn(st, times);
        break;
    case ST_DATA:
        if (as_cur_section() >= 0 && as_secs[as_cur_sec]->nobits) {
            as_cur_off += data_size(st) * (u64)times;
            break;
        }
        if (!as_final) {
            as_cur_off += data_size(st) * (u64)times;
            break;
        }
        for (k = 0; k < times; k++) do_data(st);
        break;
    case ST_RES:
        {
            i64 n = eval_count(st->count, "RESB");
            if (n < 0) { if (as_final) as_error("negative reserve count", "", ""); n = 0; }
            emit_zeros((u64)n * (u64)st->unit * (u64)times);
        }
        break;
    case ST_EQU:
        define_equ(st->label, st->count);
        break;
    case ST_BITS:
        {
            i64 b = eval_count(st->count, "BITS");
            if (b != 16 && b != 32 && b != 64) as_error("`bits' must be 16, 32 or 64", "", "");
            else as_bits = (int)b;
        }
        break;
    case ST_SECTION:
        switch_section(st->secidx);
        break;
    case ST_ORG:
        if (as_fmt_elf) { as_error("`org' is only for -f bin", "", ""); break; }
        as_org = (u64)eval_count(st->count, "ORG");
        break;
    case ST_DEFAULT:
        as_default_rel = st->ival;
        break;
    case ST_GLOBAL:
        {
            int i;
            for (i = 0; i < st->nsyms; i++) st->syms[i]->global = 1;
        }
        break;
    case ST_EXTERN:
        {
            int i;
            for (i = 0; i < st->nsyms; i++) {
                Sym *s = st->syms[i];
                if (s->kind == SYM_UNDEF) {
                    s->kind = SYM_EXTERN;
                    sym_note_order(s);
                } else if (s->kind == SYM_LABEL) s->global = 1;   /* defined here: a global (nasm) */
            }
        }
        break;
    case ST_SECTALIGN:
    case ST_ALIGN:
        {
            i64 n = eval_count(st->count, "ALIGN");
            Section *s;
            u64 pad;
            int i = as_cur_section();
            if (n <= 0) break;
            s = as_secs[i];
            if ((n & (n - 1)) == 0 && (u64)n > s->align) s->align = (u64)n;
            if (st->kind == ST_SECTALIGN) break;
            pad = ((u64)n - as_cur_off % (u64)n) % (u64)n;
            if (st->alignb) emit_zeros(pad);
            else if (st->fill) {
                i64 f = eval_count(st->fill, "ALIGN");
                emit_fill((int)(f & 0xFF), pad);
            } else if (s->nobits) emit_zeros(pad);
            else emit_fill(0x90, pad);
        }
        break;
    case ST_INCBIN:
        {
            u64 skip = 0, len;
            if (st->incskip) skip = (u64)eval_count(st->incskip, "INCBIN");
            if (skip > st->inclen) skip = st->inclen;
            len = st->inclen - skip;
            if (st->inclen_e) {
                u64 l = (u64)eval_count(st->inclen_e, "INCBIN");
                if (l < len) len = l;
            }
            for (k = 0; k < times; k++) emit_bytes(st->incdata + skip, len);
        }
        break;
    default:
        break;
    }
}

/* ------------------------------------------------------------------ */
static void pass_start(int pass)
{
    int i;
    as_pass = pass;
    as_bits = bits_default;
    as_default_rel = 0;
    as_cur_sec = -1;
    as_cur_off = 0;
    changed = 0;
    for (i = 0; i < as_nsecs; i++) {
        as_secs[i]->size = 0;
        as_secs[i]->data.len = 0;
        as_secs[i]->nrelocs = 0;
    }
}

static void pass_end(void)
{
    int i;
    if (as_cur_sec >= 0) as_secs[as_cur_sec]->size = as_cur_off;
    for (i = 0; i < as_nsecs; i++) {
        if (as_secs[i]->size != as_secs[i]->lastsize) changed = 1;
        as_secs[i]->lastsize = as_secs[i]->size;
    }
}

static void add_stmt(Stmt *st)
{
    if (nstmts == capstmts) {
        int nc = capstmts ? capstmts * 2 : 1024;
        stmts = (Stmt **)xgrow(stmts, sizeof(Stmt *) * (u64)capstmts, sizeof(Stmt *) * (u64)nc);
        capstmts = nc;
    }
    stmts[nstmts++] = st;
}

static void usage(void)
{
    out_str(2, "usage: as -f bin|elf64 [-D NAME[=VAL]] [-I DIR/] SRC -o OUT\n");
    aio_exit(2);
}

int main(int argc, char **argv)
{
    const char *src = 0, *out = 0, *fmt = "bin";
    int i, pass;
    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!xstrcmp(a, "-f")) { if (++i >= argc) usage(); fmt = argv[i]; }
        else if (!xstrncmp(a, "-f", 2)) fmt = a + 2;
        else if (!xstrcmp(a, "-o")) { if (++i >= argc) usage(); out = argv[i]; }
        else if (!xstrncmp(a, "-o", 2)) out = a + 2;
        else if (!xstrcmp(a, "-D") || !xstrcmp(a, "-d")) { if (++i >= argc) usage(); pp_define_cmdline(argv[i]); }
        else if (!xstrncmp(a, "-D", 2) || !xstrncmp(a, "-d", 2)) pp_define_cmdline(a + 2);
        else if (!xstrcmp(a, "-I") || !xstrcmp(a, "-i")) { if (++i >= argc) usage(); pp_add_incdir(argv[i]); }
        else if (!xstrncmp(a, "-I", 2) || !xstrncmp(a, "-i", 2)) pp_add_incdir(a + 2);
        else if (!xstrncmp(a, "-w", 2) || !xstrncmp(a, "-W", 2)) { }
        else if (!xstrncmp(a, "-O", 2)) { }
        else if (a[0] == '-' && a[1]) { out_str(2, "as: unknown option "); out_str(2, a); out_str(2, "\n"); usage(); }
        else if (!src) src = a;
        else usage();
    }
    if (!src || !out) usage();
    if (!xstrcmp(fmt, "elf64")) as_fmt_elf = 1;
    else if (!xstrcmp(fmt, "bin")) as_fmt_elf = 0;
    else { out_str(2, "as: unsupported output format "); out_str(2, fmt); out_str(2, "\n"); aio_exit(2); }
    bits_default = as_fmt_elf ? 64 : 16;

    /* pass 1, line by line with the preprocessor */
    pp_init(src);
    pass_start(1);
    for (;;) {
        const char *file;
        int line;
        char *text = pp_getline(&file, &line);
        Stmt *st;
        if (!text) break;
        st = parse_line(text, file, line);
        if (!st) continue;
        add_stmt(st);
        run_stmt(st);
    }
    pass_end();
    if (as_errors) aio_exit(1);

    /* passes 2... until the labels stand still */
    for (pass = 2; pass < 100; pass++) {
        pass_start(pass);
        for (i = 0; i < nstmts; i++) run_stmt(stmts[i]);
        pass_end();
        if (as_errors) aio_exit(1);
        if (!changed && pass >= 2) break;
    }

    /* the output pass */
    pass_start(pass + 1);
    as_final = 1;
    for (i = 0; i < nstmts; i++) run_stmt(stmts[i]);
    pass_end();
    if (as_errors) {
        as_file = "";
        as_line = 0;
        aio_exit(1);
    }
    if (as_fmt_elf) out_elf64(out, src);
    else out_bin(out, as_org);
    aio_exit(as_errors ? 1 : 0);
    return 0;
}
