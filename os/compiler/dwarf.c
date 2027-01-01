/* dwarf.c -- -g: the debug information of an object, DWARF version 4 (cc-dwarf).
 *
 * The parser tells, as it reads a function, its blocks and the variables declared in each
 * (dw_blk_open, dw_local, dw_blk_close; dw_fn_open, dw_fn_close).  The code generators tell, as
 * they write a function, where its statements start (dw_row), at -O0 the code of each block
 * (dw_blk_code), its frame (dw_frame), and at the end the function itself (dw_fn_end).
 * dw_finish(), the last thing before obj_write(), writes what gcc -g writes for a C file:
 *
 *   .debug_info    one compile unit: each function written (its parameters, locals and, at -O0,
 *                  blocks), the variables of the file, and the types all of them use
 *   .debug_abbrev  the shapes of those entries
 *   .debug_line    the line program: a sequence for each function, a row where a statement starts
 *   .debug_ranges  the unit's code: one range for each function (they may be in several sections)
 *   .debug_frame   for every instruction of every function, where the caller's frame is: the CFA is
 *                  rsp + 8 at the entry, rsp + 16 after push rbp, rbp + 16 from mov rbp, rsp on (both
 *                  code generators keep that frame), [rbp] + 16 in a frame -O0 realigns, rsp + 8 again
 *                  at each ret; the callee-saved registers -O1/-O2 push below rbp
 *
 * Nothing here is allocated and nothing changes a byte of the code or the data: an object with -g
 * has the same .text, .data, .rodata and .bss as without, only more sections, their relocations and
 * their section symbols.  Without -g none of this runs.
 *
 * Where a variable lives.  The frame base is the CFA (DW_OP_call_frame_cfa), rbp + 16, so it is right
 * in the prologue too; a frame -O0 realigns uses rbp itself.  At -O0 every local and parameter has its
 * own slot for the whole function.  At -O1 / -O2 only a variable that stays in its frame slot
 * (its address is taken, a struct or an array the optimizer did not split) gets a location; one in
 * registers gets none, and gdb says <optimized out> instead of showing a wrong value.  Static locals
 * and file-scope variables are at their symbols (DW_OP_addr); thread-local ones have no location.
 *
 * Strings are inline (DW_FORM_string); types are described once each (base types by their name and
 * size, pointers by what they point to, structs and enums by their definition) and referred to by
 * DW_FORM_ref4.  -g1 writes the lines, the functions and the frames only.
 *
 * Freestanding (heap_alloc only), in the C the compiler itself takes. */
#include "parse64_int.h"          /* DvlEnt: what the parser knows of a struct or an enum */
#include "cxx.h"                  /* CX_*: what C++ tells apart in a type */

int cc_debug;                   /* the drivers: -g 2, -g1 1, -g0 0 */
const char *cc_comp_dir;        /* the drivers: the working directory, DW_AT_comp_dir */

/* the level a gcc -g option asks for: -g -g2 -g3 -ggdb -gdwarf -gdwarf-N 2, -g1 -ggdb1 1, -g0 -ggdb0 0;
 * -1: not one of them (-gsplit-dwarf, -gz, -gno-record-gcc-switches ... change nothing) */
int cc_g_option(const char *a)
{
    if (!p_prefix(a, "-g")) return -1;
    a += 2;
    if (p_prefix(a, "gdb")) a += 3;
    else if (p_prefix(a, "dwarf")) { a += 5; if (*a == '-' && a[1] >= '2' && a[1] <= '5' && !a[2]) return 2; }
    if (!*a) return 2;
    if (a[1]) return -1;
    if (*a == '0') return 0;
    if (*a == '1') return 1;
    if (*a == '2' || *a == '3') return 2;
    return -1;
}

/* ------------------------------------------------------------------ */
/* DWARF's numbers */
enum {
    DW_TAG_array_type = 0x01, DW_TAG_enumeration_type = 0x04, DW_TAG_formal_parameter = 0x05,
    DW_TAG_lexical_block = 0x0b, DW_TAG_member = 0x0d, DW_TAG_pointer_type = 0x0f,
    DW_TAG_reference_type = 0x10, DW_TAG_compile_unit = 0x11, DW_TAG_structure_type = 0x13,
    DW_TAG_subroutine_type = 0x15, DW_TAG_typedef = 0x16, DW_TAG_union_type = 0x17,
    DW_TAG_unspecified_parameters = 0x18, DW_TAG_inheritance = 0x1c, DW_TAG_subrange_type = 0x21,
    DW_TAG_base_type = 0x24, DW_TAG_const_type = 0x26, DW_TAG_enumerator = 0x28, DW_TAG_subprogram = 0x2e,
    DW_TAG_variable = 0x34, DW_TAG_volatile_type = 0x35, DW_TAG_rvalue_reference_type = 0x42
};
enum {
    DW_AT_location = 0x02, DW_AT_name = 0x03, DW_AT_byte_size = 0x0b, DW_AT_stmt_list = 0x10,
    DW_AT_low_pc = 0x11, DW_AT_high_pc = 0x12, DW_AT_language = 0x13, DW_AT_comp_dir = 0x1b,
    DW_AT_const_value = 0x1c, DW_AT_upper_bound = 0x2f, DW_AT_producer = 0x25, DW_AT_prototyped = 0x27,
    DW_AT_count = 0x37, DW_AT_data_member_location = 0x38, DW_AT_decl_file = 0x3a, DW_AT_decl_line = 0x3b,
    DW_AT_declaration = 0x3c, DW_AT_encoding = 0x3e, DW_AT_external = 0x3f, DW_AT_frame_base = 0x40,
    DW_AT_type = 0x49, DW_AT_ranges = 0x55, DW_AT_data_bit_offset = 0x6b, DW_AT_bit_size = 0x0d,
    DW_AT_linkage_name = 0x6e
};
enum {
    DW_FORM_addr = 0x01, DW_FORM_data1 = 0x0b, DW_FORM_data2 = 0x05, DW_FORM_data4 = 0x06,
    DW_FORM_data8 = 0x07, DW_FORM_string = 0x08, DW_FORM_sdata = 0x0d, DW_FORM_udata = 0x0f,
    DW_FORM_ref4 = 0x13, DW_FORM_sec_offset = 0x17, DW_FORM_exprloc = 0x18, DW_FORM_flag_present = 0x19
};
enum { DW_ATE_boolean = 0x02, DW_ATE_float = 0x04, DW_ATE_signed = 0x05, DW_ATE_signed_char = 0x06,
       DW_ATE_unsigned = 0x07, DW_ATE_unsigned_char = 0x08, DW_ATE_UTF = 0x10 };
enum { DW_OP_addr = 0x03, DW_OP_deref = 0x06, DW_OP_constu = 0x10, DW_OP_div = 0x1b, DW_OP_breg6 = 0x76,
       DW_OP_fbreg = 0x91, DW_OP_call_frame_cfa = 0x9c };
enum { DW_LANG_C_plus_plus = 0x04, DW_LANG_C99 = 0x0c };

/* debug sections a relocation may name before they exist (DwRel.sym < 0) */
enum { DS_ABBREV = -1, DS_LINE = -2, DS_RANGES = -3, DS_FRAME = -4 };

/* ------------------------------------------------------------------ */
/* bytes and their relocations */
typedef struct { uint32_t off; int type; int sym; long long add; } DwRel;
typedef struct {
    uint8_t *d;
    uint32_t n, cap;
    DwRel *r;
    int nr, rcap;
} DwBuf;

static void db1(DwBuf *b, int v)
{
    if (b->n >= b->cap) {
        uint32_t nc = b->cap ? b->cap * 2 : 1024;
        uint8_t *nd = (uint8_t *)heap_alloc(nc);
        for (uint32_t i = 0; i < b->n; i++) nd[i] = b->d[i];
        b->d = nd;
        b->cap = nc;
    }
    b->d[b->n++] = (uint8_t)v;
}
static void db2(DwBuf *b, uint32_t v) { db1(b, (int)(v & 0xFF)); db1(b, (int)((v >> 8) & 0xFF)); }
static void db4(DwBuf *b, uint32_t v) { db2(b, v & 0xFFFF); db2(b, v >> 16); }
static void db8(DwBuf *b, unsigned long long v) { db4(b, (uint32_t)v); db4(b, (uint32_t)(v >> 32)); }
static void dbu(DwBuf *b, unsigned long long v)
{
    do {
        int c = (int)(v & 0x7F);
        v >>= 7;
        db1(b, v ? c | 0x80 : c);
    } while (v);
}
static void dbs(DwBuf *b, long long v)
{
    for (;;) {
        int c = (int)(v & 0x7F);
        v >>= 7;
        if ((v == 0 && !(c & 0x40)) || (v == -1 && (c & 0x40))) { db1(b, c); return; }
        db1(b, c | 0x80);
    }
}
static void dbstr(DwBuf *b, const char *s)
{
    while (*s) db1(b, (uint8_t)*s++);
    db1(b, 0);
}
static void dbput4(DwBuf *b, uint32_t at, uint32_t v)
{
    for (int i = 0; i < 4; i++) b->d[at + (uint32_t)i] = (uint8_t)(v >> (8 * i));
}
static uint32_t uleb_len(unsigned long long v) { uint32_t n = 1; while (v >>= 7) n++; return n; }
static uint32_t sleb_len(long long v)
{
    uint32_t n = 1;
    for (;;) {
        int c = (int)(v & 0x7F);
        v >>= 7;
        if ((v == 0 && !(c & 0x40)) || (v == -1 && (c & 0x40))) return n;
        n++;
    }
}
/* a relocation at the buffer's end (the field comes next) */
static void dbrel(DwBuf *b, int type, int sym, long long add)
{
    b->r = (DwRel *)cc_grow(b->r, b->nr, &b->rcap, (uint32_t)sizeof(DwRel));
    DwRel *r = &b->r[b->nr++];
    r->off = b->n;
    r->type = type;
    r->sym = sym;
    r->add = add;
}
/* an address: section symbol + offset */
static void dbaddr(DwBuf *b, int sec, uint32_t off)
{
    dbrel(b, R_X86_64_64, obj_section_symbol(sec), (long long)off);
    db8(b, 0);
}

/* ------------------------------------------------------------------ */
/* pointer -> pointer maps (blocks and functions of the parser) */
typedef struct { void **k; void **v; uint32_t cap, n; } DwMap;
static uint32_t dw_hash(void *p)
{
    unsigned long long x = (unsigned long long)p;
    x ^= x >> 17;
    x *= 0x9E3779B97F4A7C15ull;
    return (uint32_t)(x >> 32);
}
static void dmap_put(DwMap *m, void *k, void *v);
static void dmap_grow(DwMap *m)
{
    uint32_t oc = m->cap;
    void **ok = m->k, **ov = m->v;
    m->cap = oc ? oc * 2 : 256;
    m->k = (void **)heap_alloc(m->cap * (uint32_t)sizeof(void *));
    m->v = (void **)heap_alloc(m->cap * (uint32_t)sizeof(void *));
    for (uint32_t i = 0; i < m->cap; i++) { m->k[i] = 0; m->v[i] = 0; }
    m->n = 0;
    for (uint32_t i = 0; i < oc; i++) if (ok[i]) dmap_put(m, ok[i], ov[i]);
}
static void dmap_put(DwMap *m, void *k, void *v)
{
    if ((m->n + 1) * 2 > m->cap) dmap_grow(m);
    uint32_t i = dw_hash(k) & (m->cap - 1);
    while (m->k[i] && m->k[i] != k) i = (i + 1) & (m->cap - 1);
    if (!m->k[i]) m->n++;
    m->k[i] = k;
    m->v[i] = v;
}
static void *dmap_get(DwMap *m, void *k)
{
    if (!m->cap || !k) return 0;
    uint32_t i = dw_hash(k) & (m->cap - 1);
    while (m->k[i]) {
        if (m->k[i] == k) return m->v[i];
        i = (i + 1) & (m->cap - 1);
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* what the parser tells: the blocks of a function and their variables */
typedef struct DwVar DwVar;
struct DwVar {
    CcSym  *s;
    int     home;               /* -O1/-O2: it is in its frame slot at rbp + off */
    int32_t off;
    int     clash;              /* another of its name is in the same scope: no location (gdb could take the other) */
    DwVar  *next;
};
typedef struct DwBlk DwBlk;
struct DwBlk {
    Node   *blk;
    DwBlk  *parent, *kids, *lastkid, *sib;
    DwVar  *vars, *lastvar;
    int     eline;              /* the line of its closing brace */
    int     ranged;             /* -O0 wrote its code from lo to hi */
    uint32_t lo, hi;
};
static DwMap blkmap;            /* N_block -> DwBlk */
static DwMap fnmap;             /* N_func -> its body's DwBlk */
static DwBlk *pcur, *proot;

void dw_fn_open(void) { pcur = 0; proot = 0; }
void dw_fn_close(Node *fn) { if (fn && proot) dmap_put(&fnmap, fn, proot); pcur = 0; proot = 0; }
void dw_blk_open(Node *blk)
{
    DwBlk *b = (DwBlk *)zalloc((uint32_t)sizeof(DwBlk));
    b->blk = blk;
    b->parent = pcur;
    if (pcur) {
        if (pcur->lastkid) pcur->lastkid->sib = b; else pcur->kids = b;
        pcur->lastkid = b;
    } else if (!proot) proot = b;
    pcur = b;
    dmap_put(&blkmap, blk, b);
}
void dw_blk_close(int eline)
{
    if (!pcur) return;
    pcur->eline = eline;
    pcur = pcur->parent;
}
void dw_local(CcSym *s)
{
    if (!pcur || !s || !s->name) return;
    DwVar *v = (DwVar *)zalloc((uint32_t)sizeof(DwVar));
    v->s = s;
    if (pcur->lastvar) pcur->lastvar->next = v; else pcur->vars = v;
    pcur->lastvar = v;
}
/* the typedef names the unit uses, in the order first used */
static CcSym **tdefs;
static int ntdef, tdefcap;
static DwMap tdmap;
void dw_typedef(CcSym *s)
{
    if (!s || !s->name || dmap_get(&tdmap, s)) return;
    dmap_put(&tdmap, s, s);
    tdefs = (CcSym **)cc_grow(tdefs, ntdef, &tdefcap, (uint32_t)sizeof(CcSym *));
    tdefs[ntdef++] = s;
}

int dw_blk_eline(Node *blk)
{
    DwBlk *b = (DwBlk *)dmap_get(&blkmap, blk);
    return b ? b->eline : 0;
}

/* ------------------------------------------------------------------ */
/* what the code generators tell: the function being written */
typedef struct { uint32_t off; int file; int line; int pend; } DwRow;
typedef struct DwFn DwFn;
struct DwFn {
    Node   *fn;
    CcSym  *s;
    DwBlk  *root;
    DwVar  *params;
    int     sec;
    uint32_t start, size;
    int     opt;                /* the optimizer wrote it */
    int     realigned;          /* -O0 realigned its frame: rbp is the frame base */
    DwRow  *rows;
    int     nrows;
    DwFn   *next;
};
static DwFn *fns, *lastfn;
static DwRow *rows;
static int nrows, rowcap;

/* the line program's files: 1 is the source */
static const char **files;
static int nfiles, filecap;
static const char *lastf;
static int lastfi;
static int file_index(const char *f)
{
    if (!f) f = cc_src_name ? cc_src_name : "";
    if (f == lastf) return lastfi;
    for (int i = 0; i < nfiles; i++)
        if (files[i] == f || p_streq(files[i], f)) { lastf = f; lastfi = i + 1; return i + 1; }
    files = (const char **)cc_grow(files, nfiles, &filecap, (uint32_t)sizeof(const char *));
    files[nfiles++] = f;
    lastf = f;
    lastfi = nfiles;
    return nfiles;
}

static DwBuf dfr;               /* .debug_frame */
static int frame_cie;           /* its CIE is written */

void dw_unit(void)
{
    DwBuf z;
    z.d = 0; z.n = 0; z.cap = 0; z.r = 0; z.nr = 0; z.rcap = 0;
    dfr = z;
    frame_cie = 0;
    fns = 0;
    lastfn = 0;
    nrows = 0;
    nfiles = 0;
    lastf = 0;
    file_index(cc_src_name);
}

void dw_fn_begin(Node *fn)
{
    (void)fn;
    nrows = 0;
}

void dw_row(uint32_t off, const char *file, int line)
{
    if (!cc_debug || line <= 0) return;
    int fi = file_index(file);
    if (nrows) {
        DwRow *l = &rows[nrows - 1];
        if (l->off == off && nrows > 1) { l->file = fi; l->line = line; return; }
        if (l->file == fi && l->line == line) return;
        if (off < l->off) return;                    /* never backwards */
    }
    rows = (DwRow *)cc_grow(rows, nrows, &rowcap, (uint32_t)sizeof(DwRow));
    DwRow *r = &rows[nrows++];
    r->off = off;
    r->file = fi;
    r->line = line;
    r->pend = nrows == 2;                            /* the first statement: the prologue ends */
}

void dw_blk_code(Node *blk, uint32_t lo, uint32_t hi)
{
    DwBlk *b = (DwBlk *)dmap_get(&blkmap, blk);
    if (!b || hi <= lo) return;
    b->ranged = 1;
    b->lo = lo;
    b->hi = hi;
}

/* ------------------------------------------------------------------ */
/* .debug_frame */

static void cfa_advance(DwBuf *b, uint32_t n)
{
    if (!n) return;
    if (n < 64) db1(b, (int)(0x40 | n));
    else if (n < 256) { db1(b, 0x02); db1(b, (int)n); }
    else if (n < 65536) { db1(b, 0x03); db2(b, n); }
    else { db1(b, 0x04); db4(b, n); }
}

void dw_frame(int sec, uint32_t start, uint32_t size, uint32_t body, int nsaved, const int *saved, int realigned,
              const uint32_t *rets, int nrets)
{
    DwBuf *b = &dfr;
    if (!cc_debug || size < 4) return;
    if (!frame_cie) {
        frame_cie = 1;
        db4(b, 0);                                   /* length, below */
        db4(b, 0xFFFFFFFFu);                         /* a CIE */
        db1(b, 1);                                   /* version */
        db1(b, 0);                                   /* no augmentation */
        dbu(b, 1);                                   /* code: 1 byte */
        dbs(b, -8);                                  /* data: -8 */
        db1(b, 16);                                  /* the return address */
        db1(b, 0x0C); dbu(b, 7); dbu(b, 8);          /* CFA = rsp + 8 */
        db1(b, 0x80 | 16); dbu(b, 1);                /* the return address at CFA - 8 */
        while (b->n & 7) db1(b, 0);
        dbput4(b, 0, b->n - 4);
    }
    uint32_t at = b->n;
    db4(b, 0);
    dbrel(b, R_X86_64_32, DS_FRAME, 0);
    db4(b, 0);                                       /* the CIE at 0 */
    dbaddr(b, sec, start);
    db8(b, size);
    uint32_t cur = 1;
    db1(b, 0x41);                                    /* push rbp */
    db1(b, 0x0E); dbu(b, 16);                        /* CFA = rsp + 16 */
    db1(b, 0x80 | 6); dbu(b, 2);                     /* rbp at CFA - 16 */
    db1(b, 0x43);                                    /* mov rbp, rsp */
    cur = 4;
    db1(b, 0x0D); dbu(b, 6);                         /* CFA = rbp + 16 */
    if ((nsaved || realigned) && body > cur && body <= size) {
        cfa_advance(b, body - cur);
        cur = body;
        for (int i = 0; i < nsaved; i++) { db1(b, 0x80 | saved[i]); dbu(b, (unsigned long long)(3 + i)); }
        if (realigned) { db1(b, 0x0F); dbu(b, 5); db1(b, DW_OP_breg6); dbs(b, 0); db1(b, DW_OP_deref); db1(b, 0x23); dbu(b, 16); }
    }
    for (int k = 0; k < nrets; k++) {
        uint32_t r = rets[k];
        if (r < cur || r >= size) continue;
        if (realigned && r >= 2 && r - 1 >= cur) {
            /* -O0's second leave: rbp is the first frame's again */
            cfa_advance(b, r - 1 - cur);
            cur = r - 1;
            db1(b, 0x0C); dbu(b, 6); dbu(b, 16);
        }
        cfa_advance(b, r - cur);
        cur = r;
        int more = r + 1 < size;
        if (more) db1(b, 0x0A);                      /* remember the body's rules */
        db1(b, 0x0C); dbu(b, 7); dbu(b, 8);          /* at the ret: CFA = rsp + 8 */
        db1(b, 0xC0 | 6);                            /* rbp is the caller's again */
        for (int i = 0; i < nsaved; i++) db1(b, 0xC0 | saved[i]);
        if (more) { db1(b, 0x41); cur = r + 1; db1(b, 0x0B); }
    }
    while ((b->n - at) & 7) db1(b, 0);
    dbput4(b, at, b->n - at - 4);
}

/* ------------------------------------------------------------------ */
/* the function is written */
int opt_local_home(CcSym *s, int32_t *off);

static void homes(DwBlk *b)
{
    for (; b; b = b->sib) {
        for (DwVar *v = b->vars; v; v = v->next)
            if (v->s->kind == SK_LOCAL) v->home = opt_local_home(v->s, &v->off);
        homes(b->kids);
    }
}

void dw_fn_end(Node *fn, int sec, uint32_t start, uint32_t size, int opt, int realigned)
{
    if (!cc_debug || !fn || !fn->sym) return;
    DwFn *f = (DwFn *)zalloc((uint32_t)sizeof(DwFn));
    f->fn = fn;
    f->s = fn->sym;
    f->root = (DwBlk *)dmap_get(&fnmap, fn);
    f->sec = sec;
    f->start = start;
    f->size = size;
    f->opt = opt;
    f->realigned = realigned;
    f->rows = (DwRow *)heap_alloc((uint32_t)(nrows + 1) * (uint32_t)sizeof(DwRow));
    for (int i = 0; i < nrows; i++) {
        f->rows[i] = rows[i];
        f->rows[i].off -= start;
    }
    f->nrows = nrows;
    nrows = 0;
    DwVar *lastp = 0;
    for (Node *p = fn->params; p; p = p->next) {
        if (!p->sym || !p->name) continue;
        DwVar *v = (DwVar *)zalloc((uint32_t)sizeof(DwVar));
        v->s = p->sym;
        if (opt) v->home = opt_local_home(p->sym, &v->off);
        if (lastp) lastp->next = v; else f->params = v;
        lastp = v;
    }
    if (opt && cc_debug >= 2) homes(f->root);
    if (lastfn) lastfn->next = f; else fns = f;
    lastfn = f;
}

/* ------------------------------------------------------------------ */
/* the abbreviations: each entry's shape, numbered as first used */
#define DW_MAXAT 16
typedef struct { int tag, kids, n; int at[DW_MAXAT], form[DW_MAXAT]; } DwAbb;
static DwAbb *abbs;
static int nabb, abbcap;
static DwAbb ab;

static void ab_begin(int tag, int kids) { ab.tag = tag; ab.kids = kids; ab.n = 0; }
static void ab_at(int at, int form) { if (ab.n < DW_MAXAT) { ab.at[ab.n] = at; ab.form[ab.n] = form; ab.n++; } }
/* the shape's number, written as the entry's first field */
static void ab_end(DwBuf *b)
{
    int i;
    for (i = 0; i < nabb; i++) {
        DwAbb *a = &abbs[i];
        if (a->tag != ab.tag || a->kids != ab.kids || a->n != ab.n) continue;
        int k = 0;
        while (k < ab.n && a->at[k] == ab.at[k] && a->form[k] == ab.form[k]) k++;
        if (k == ab.n) break;
    }
    if (i == nabb) {
        abbs = (DwAbb *)cc_grow(abbs, nabb, &abbcap, (uint32_t)sizeof(DwAbb));
        abbs[nabb++] = ab;
    }
    dbu(b, (unsigned long long)(i + 1));
}

/* ------------------------------------------------------------------ */
/* types: each described once, referred to by number (1 on; 0 = void) */
enum { BT_CHAR = 1, BT_SCHAR, BT_UCHAR, BT_SHORT, BT_USHORT, BT_INT, BT_UINT, BT_LONG, BT_ULONG,
       BT_LLONG, BT_ULLONG, BT_I128, BT_U128, BT_BOOL, BT_FLOAT, BT_DOUBLE, BT_LDOUBLE,
       BT_WCHAR, BT_CHAR8, BT_CHAR16, BT_CHAR32 };
typedef struct {
    int tag;
    long long a, b;             /* the key with tag: see dtype() */
    Type *t;
    uint32_t off;               /* its offset in the unit, once written */
    int written;
} DwTy;
static DwTy *tys;
static int nty, tycap;
static int *tyh;
static uint32_t tyhcap;

static uint32_t ty_hash(int tag, long long a, long long b)
{
    unsigned long long x = (unsigned long long)a * 0x9E3779B97F4A7C15ull ^ (unsigned long long)b * 0xC2B2AE3D27D4EB4Full ^ (unsigned long long)tag;
    x ^= x >> 29;
    return (uint32_t)x;
}
static void ty_rehash(void)
{
    uint32_t nc = tyhcap ? tyhcap * 2 : 512;
    tyh = (int *)heap_alloc(nc * 4);
    for (uint32_t i = 0; i < nc; i++) tyh[i] = 0;
    tyhcap = nc;
    for (int k = 0; k < nty; k++) {
        uint32_t i = ty_hash(tys[k].tag, tys[k].a, tys[k].b) & (tyhcap - 1);
        while (tyh[i]) i = (i + 1) & (tyhcap - 1);
        tyh[i] = k + 1;
    }
}
static int ty_get(int tag, long long a, long long b, Type *t)
{
    if ((uint32_t)(nty + 1) * 2 > tyhcap) ty_rehash();
    uint32_t i = ty_hash(tag, a, b) & (tyhcap - 1);
    while (tyh[i]) {
        DwTy *y = &tys[tyh[i] - 1];
        if (y->tag == tag && y->a == a && y->b == b) return tyh[i];
        i = (i + 1) & (tyhcap - 1);
    }
    tys = (DwTy *)cc_grow(tys, nty, &tycap, (uint32_t)sizeof(DwTy));
    DwTy *y = &tys[nty++];
    y->tag = tag;
    y->a = a;
    y->b = b;
    y->t = t;
    y->off = 0;
    y->written = 0;
    tyh[i] = nty;
    return nty;
}

static int dtype(Type *t);

static int base_of(Type *t)
{
    if (t->is_float) return t->size == 4 ? BT_FLOAT : (t->is_ldbl || t->size > 8) ? BT_LDOUBLE : BT_DOUBLE;
    if (t->is_bool) return BT_BOOL;
    if (t->is_i128) return t->is_signed ? BT_I128 : BT_U128;
    if (t->cx == CX_WCHAR) return BT_WCHAR;
    if (t->cx == CX_CHAR8) return BT_CHAR8;
    if (t->cx == CX_CHAR16) return BT_CHAR16;
    if (t->cx == CX_CHAR32) return BT_CHAR32;
    switch (t->kind) {
    case T_char: return BT_CHAR;
    case T_schar: return BT_SCHAR;
    case T_uchar: return BT_UCHAR;
    case T_short: return BT_SHORT;
    case T_ushort: return BT_USHORT;
    case T_int: return BT_INT;
    case T_uint: return BT_UINT;
    case T_long: return t->cx == CX_LLONG ? BT_LLONG : BT_LONG;
    case T_ulong: return t->cx == CX_LLONG ? BT_ULLONG : BT_ULONG;
    default: return BT_INT;
    }
}
static int base_type(int bt) { return ty_get(DW_TAG_base_type, bt, 0, 0); }

/* the type without its qualifiers */
static int dtype_unq(Type *t)
{
    if (!t || t->kind == T_void) return 0;
    if (cc_cxx && t->kind == T_ptr && (t->cx == CX_LREF || t->cx == CX_RREF))
        return ty_get(t->cx == CX_LREF ? DW_TAG_reference_type : DW_TAG_rvalue_reference_type, dtype(t->ptr_to), 0, t);
    if (t->is_enum) {
        void *k = t->dvl ? t->dvl : t->cs ? (void *)t->cs : (void *)t;
        return ty_get(DW_TAG_enumeration_type, (long long)k, 0, t);
    }
    switch (t->kind) {
    case T_ptr:
        return ty_get(DW_TAG_pointer_type, dtype(t->ptr_to), 0, t);
    case T_array:
        if (t->vla) return ty_get(DW_TAG_array_type, (long long)t, -2, t);
        return ty_get(DW_TAG_array_type, dtype(t->elem), t->arr_len ? (long long)t->arr_len : -1, t);
    case T_struct: {
        StructDef *sd = t->strct;
        if (!sd) return 0;
        int tag = sd->is_union ? DW_TAG_union_type : DW_TAG_structure_type;
        /* an untagged struct a typedef names: that name (C) */
        DvlEnt *e = (DvlEnt *)sd->dvl;
        if (!sd->tag && e && e->tdname && !cc_cxx) return ty_get(DW_TAG_typedef, (long long)sd, 1, t);
        return ty_get(tag, (long long)sd, 0, t);
    }
    case T_func:
        return ty_get(DW_TAG_subroutine_type, (long long)t, 0, t);
    default:
        return base_type(base_of(t));
    }
}
static int dtype(Type *t)
{
    if (!t) return 0;
    int id = dtype_unq(t);
    if (t->kind == T_void && !t->is_const && !t->is_volatile) return 0;
    if (t->is_volatile) id = ty_get(DW_TAG_volatile_type, id, 0, 0);
    if (t->is_const) id = ty_get(DW_TAG_const_type, id, 0, 0);
    return id;
}

/* the unit being written and its references to types */
static DwBuf info;
typedef struct { uint32_t at; int id; } DwFix;
static DwFix *fixes;
static int nfix, fixcap;
static void ref(int id)
{
    fixes = (DwFix *)cc_grow(fixes, nfix, &fixcap, (uint32_t)sizeof(DwFix));
    fixes[nfix].at = info.n;
    fixes[nfix].id = id;
    nfix++;
    db4(&info, 0);
}

static const char *bt_name(int bt, int *enc, int *size)
{
    static const char *const nm[] = { "", "char", "signed char", "unsigned char", "short int", "short unsigned int",
        "int", "unsigned int", "long int", "long unsigned int", "long long int", "long long unsigned int",
        "__int128", "__int128 unsigned", "_Bool", "float", "double", "long double",
        "wchar_t", "char8_t", "char16_t", "char32_t" };
    static const int en[] = { 0, DW_ATE_signed_char, DW_ATE_signed_char, DW_ATE_unsigned_char, DW_ATE_signed, DW_ATE_unsigned,
        DW_ATE_signed, DW_ATE_unsigned, DW_ATE_signed, DW_ATE_unsigned, DW_ATE_signed, DW_ATE_unsigned,
        DW_ATE_signed, DW_ATE_unsigned, DW_ATE_boolean, DW_ATE_float, DW_ATE_float, DW_ATE_float,
        DW_ATE_signed, DW_ATE_UTF, DW_ATE_UTF, DW_ATE_UTF };
    static const int sz[] = { 0, 1, 1, 1, 2, 2, 4, 4, 8, 8, 8, 8, 16, 16, 1, 4, 8, 8, 4, 1, 2, 4 };
    *enc = en[bt];
    *size = sz[bt];
    if (bt == BT_LDOUBLE && !cc_ldbl64) *size = 16;
    return nm[bt];
}

static void type_attr(int id)
{
    if (id) ab_at(DW_AT_type, DW_FORM_ref4);
}

static void write_members(StructDef *sd)
{
    for (Field *f = sd->fields; f; f = f->next) {
        int named = f->name && f->name[0];
        if (f->is_bitfield && !named) continue;            /* padding */
        int id = dtype(f->type);
        if (cc_cxx && !named && !f->cs && !f->is_bitfield) {
            ab_begin(DW_TAG_inheritance, 0);
            type_attr(id);
            ab_at(DW_AT_data_member_location, DW_FORM_udata);
            ab_end(&info);
            if (id) ref(id);
            dbu(&info, f->offset);
            continue;
        }
        ab_begin(DW_TAG_member, 0);
        if (named) ab_at(DW_AT_name, DW_FORM_string);
        type_attr(id);
        if (f->is_bitfield) {
            ab_at(DW_AT_bit_size, DW_FORM_udata);
            ab_at(DW_AT_data_bit_offset, DW_FORM_udata);
        } else ab_at(DW_AT_data_member_location, DW_FORM_udata);
        ab_end(&info);
        if (named) dbstr(&info, f->name);
        if (id) ref(id);
        if (f->is_bitfield) {
            dbu(&info, (unsigned long long)f->bit_width);
            dbu(&info, (unsigned long long)f->offset * 8 + (unsigned long long)f->bit_off);
        } else dbu(&info, f->offset);
    }
}

/* an expression in its DW_FORM_exprloc form */
static void exprloc(const uint8_t *e, uint32_t n)
{
    dbu(&info, n);
    for (uint32_t i = 0; i < n; i++) db1(&info, e[i]);
}
static uint32_t put_sleb(uint8_t *e, uint32_t k, long long v)
{
    for (;;) {
        int c = (int)(v & 0x7F);
        v >>= 7;
        if ((v == 0 && !(c & 0x40)) || (v == -1 && (c & 0x40))) { e[k++] = (uint8_t)c; return k; }
        e[k++] = (uint8_t)(c | 0x80);
    }
}
static uint32_t put_uleb(uint8_t *e, uint32_t k, unsigned long long v)
{
    do {
        int c = (int)(v & 0x7F);
        v >>= 7;
        e[k++] = (uint8_t)(v ? c | 0x80 : c);
    } while (v);
    return k;
}

static void write_type(int id)
{
    DwTy *y = &tys[id - 1];
    Type *t = y->t;
    int tag = y->tag;
    long long ya = y->a, yb = y->b;        /* y moves when numbering a type grows the table */
    if (tag == DW_TAG_structure_type || tag == DW_TAG_union_type) {
        StructDef *sd = (StructDef *)(void *)ya;
        int complete = sd->complete && (sd->fields || sd->size);
        /* the members' types first: numbering them writes nothing */
        if (complete) for (Field *f = sd->fields; f; f = f->next) dtype(f->type);
        y = &tys[id - 1];
        y->off = info.n;
        ab_begin(tag, complete && sd->fields);
        if (sd->tag) ab_at(DW_AT_name, DW_FORM_string);
        if (complete) ab_at(DW_AT_byte_size, DW_FORM_udata);
        else ab_at(DW_AT_declaration, DW_FORM_flag_present);
        ab_end(&info);
        if (sd->tag) dbstr(&info, sd->tag);
        if (complete) dbu(&info, sd->size);
        if (complete && sd->fields) {
            write_members(sd);
            db1(&info, 0);
        }
        return;
    }
    if (tag == DW_TAG_typedef) {
        StructDef *sd = (StructDef *)(void *)ya;
        DvlEnt *e = (DvlEnt *)sd->dvl;
        int inner = ty_get(sd->is_union ? DW_TAG_union_type : DW_TAG_structure_type, (long long)sd, 0, t);
        y = &tys[id - 1];
        y->off = info.n;
        ab_begin(DW_TAG_typedef, 0);
        ab_at(DW_AT_name, DW_FORM_string);
        ab_at(DW_AT_type, DW_FORM_ref4);
        ab_end(&info);
        dbstr(&info, e->tdname);
        ref(inner);
        return;
    }
    if (tag == DW_TAG_enumeration_type) {
        DvlEnt *e = cc_cxx ? 0 : (DvlEnt *)t->dvl;
        int complete = e && e->complete;
        int under = base_type(base_of(t));
        y = &tys[id - 1];
        y->off = info.n;
        const char *name = e ? e->tag : 0;              /* an untagged one: its typedef names it */
        ab_begin(tag, complete && e->nen);
        if (name) ab_at(DW_AT_name, DW_FORM_string);
        ab_at(DW_AT_byte_size, DW_FORM_udata);
        ab_at(DW_AT_type, DW_FORM_ref4);
        if (!complete) ab_at(DW_AT_declaration, DW_FORM_flag_present);
        ab_end(&info);
        if (name) dbstr(&info, name);
        dbu(&info, cc64_size(t));
        ref(under);
        if (complete && e->nen) {
            for (int i = 0; i < e->nen; i++) {
                ab_begin(DW_TAG_enumerator, 0);
                ab_at(DW_AT_name, DW_FORM_string);
                ab_at(DW_AT_const_value, DW_FORM_sdata);
                ab_end(&info);
                dbstr(&info, e->en_name[i]);
                dbs(&info, e->en_val[i]);
            }
            db1(&info, 0);
        }
        return;
    }
    if (tag == DW_TAG_subroutine_type) {
        int rt = dtype(t->fret);
        for (Node *p = t->fparams; p; p = p->next) dtype(p->type);
        y = &tys[id - 1];
        y->off = info.n;
        int kids = t->fparams || t->fvariadic;
        ab_begin(tag, kids);
        if (t->fproto) ab_at(DW_AT_prototyped, DW_FORM_flag_present);
        type_attr(rt);
        ab_end(&info);
        if (rt) ref(rt);
        if (kids) {
            for (Node *p = t->fparams; p; p = p->next) {
                int pt = dtype(p->type);
                ab_begin(DW_TAG_formal_parameter, 0);
                type_attr(pt);
                ab_end(&info);
                if (pt) ref(pt);
            }
            if (t->fvariadic) { ab_begin(DW_TAG_unspecified_parameters, 0); ab_end(&info); }
            db1(&info, 0);
        }
        return;
    }
    if (tag == DW_TAG_array_type) {
        int el = yb == -2 ? dtype(t->elem) : (int)ya;
        int ix = base_type(BT_ULONG);
        CcSym *vs = yb == -2 ? t->vla : 0;
        y = &tys[id - 1];
        y->off = info.n;
        ab_begin(tag, 1);
        type_attr(el);
        ab_end(&info);
        if (el) ref(el);
        ab_begin(DW_TAG_subrange_type, 0);
        ab_at(DW_AT_type, DW_FORM_ref4);
        uint32_t esz = cc64_size(t->elem);
        if (vs && vs->kind == SK_LOCAL && esz && !t->elem->vla) ab_at(DW_AT_count, DW_FORM_exprloc);
        else if (yb > 0) ab_at(DW_AT_upper_bound, DW_FORM_udata);
        ab_end(&info);
        ref(ix);
        if (vs && vs->kind == SK_LOCAL && esz && !t->elem->vla) {
            /* (size in bytes, in the hidden local at rbp + its offset) / element size */
            uint8_t e[32];
            uint32_t k = 0;
            e[k++] = DW_OP_breg6;
            k = put_sleb(e, k, vs->frame_off);
            e[k++] = DW_OP_deref;
            e[k++] = DW_OP_constu;
            k = put_uleb(e, k, esz);
            e[k++] = DW_OP_div;
            exprloc(e, k);
        } else if (yb > 0) dbu(&info, (unsigned long long)(yb - 1));
        db1(&info, 0);
        return;
    }
    if (tag == DW_TAG_base_type) {
        int enc, size;
        const char *nm = bt_name((int)y->a, &enc, &size);
        y->off = info.n;
        ab_begin(tag, 0);
        ab_at(DW_AT_name, DW_FORM_string);
        ab_at(DW_AT_encoding, DW_FORM_data1);
        ab_at(DW_AT_byte_size, DW_FORM_data1);
        ab_end(&info);
        dbstr(&info, nm);
        db1(&info, enc);
        db1(&info, size);
        return;
    }
    /* pointers, references, const, volatile: a = what they qualify or point to */
    y->off = info.n;
    ab_begin(tag, 0);
    if (tag == DW_TAG_pointer_type || tag == DW_TAG_reference_type || tag == DW_TAG_rvalue_reference_type)
        ab_at(DW_AT_byte_size, DW_FORM_data1);
    type_attr((int)y->a);
    ab_end(&info);
    if (tag == DW_TAG_pointer_type || tag == DW_TAG_reference_type || tag == DW_TAG_rvalue_reference_type) db1(&info, 8);
    if (y->a) ref((int)y->a);
}

/* ------------------------------------------------------------------ */
/* the functions and their variables */
static void name_line(CcSym *s, const char *file, int line)
{
    (void)s;
    dbu(&info, (unsigned long long)file_index(file));
    dbu(&info, (unsigned long long)(line > 0 ? line : 0));
}

/* a variable or a parameter; fb: the frame base is rbp (a realigned -O0 frame), else the CFA */
static void write_var(DwFn *f, DwVar *v, int param)
{
    CcSym *s = v->s;
    Type *ty = s->type;
    int isvla = s->kind == SK_LOCAL && s->vla_type && !s->vla_type->elem->vla && !f->opt;
    if (isvla) ty = s->vla_type;
    int id = dtype(ty);
    uint8_t e[24];
    uint32_t k = 0;
    if (v->clash) {
    } else if (s->kind == SK_LOCAL) {
        int32_t off = 0;
        int has = 0;
        if (!f->opt) { off = s->frame_off; has = 1; }
        else if (v->home) { off = v->off; has = 1; }
        if (has) {
            e[k++] = DW_OP_fbreg;
            k = put_sleb(e, k, f->realigned ? off : off - 16);
            if (isvla) e[k++] = DW_OP_deref;
        }
    } else if (s->kind == SK_OBJ && !s->is_tls && s->emitted && s->objsym >= 0) {
        int sec = 0;
        if (obj_symbol_info(s->objsym, 0, 0, &sec, 0, 0) && sec > 0) {
            e[k++] = DW_OP_addr;
            for (int i = 0; i < 8; i++) e[k++] = 0;
        }
    }
    ab_begin(param ? DW_TAG_formal_parameter : DW_TAG_variable, 0);
    ab_at(DW_AT_name, DW_FORM_string);
    ab_at(DW_AT_decl_file, DW_FORM_udata);
    ab_at(DW_AT_decl_line, DW_FORM_udata);
    type_attr(id);
    if (!param && s->kind == SK_OBJ && !s->is_static) ab_at(DW_AT_external, DW_FORM_flag_present);
    if (k) ab_at(DW_AT_location, DW_FORM_exprloc);
    ab_end(&info);
    dbstr(&info, s->name);
    name_line(s, s->file, s->line);
    if (id) ref(id);
    if (k) {
        dbu(&info, k);
        if (e[0] == DW_OP_addr) {
            db1(&info, DW_OP_addr);
            dbrel(&info, R_X86_64_64, s->objsym, 0);
            db8(&info, 0);
        } else for (uint32_t i = 0; i < k; i++) db1(&info, e[i]);
    }
}

static int blk_has_vars(DwBlk *b)
{
    if (b->vars) return 1;
    for (DwBlk *k = b->kids; k; k = k->sib) if (blk_has_vars(k)) return 1;
    return 0;
}

/* the variables of a block go to the scope it is written in: its own (a block -O0 wrote), else its parent's;
 * two of one name in one scope get no location, as gdb would show one of them for both (-O2, which writes no
 * blocks; a block -O0 wrote no code for) */
typedef struct { DwVar *v; DwBlk *scope; } DwSc;
static DwSc *scs;
static int nsc, sccap;
static int blk_has_vars(DwBlk *b);
static void sc_add(DwVar *v, DwBlk *scope)
{
    scs = (DwSc *)cc_grow(scs, nsc, &sccap, (uint32_t)sizeof(DwSc));
    scs[nsc].v = v;
    scs[nsc].scope = scope;
    nsc++;
}
static void sc_walk(DwFn *f, DwBlk *b, DwBlk *scope)
{
    for (DwVar *v = b->vars; v; v = v->next) sc_add(v, scope);
    for (DwBlk *k = b->kids; k; k = k->sib)
        if (blk_has_vars(k)) sc_walk(f, k, f->opt || !k->ranged ? scope : k);
}
static void mark_clashes(DwFn *f)
{
    nsc = 0;
    for (DwVar *v = f->params; v; v = v->next) sc_add(v, f->root);
    if (f->root) sc_walk(f, f->root, f->root);
    for (int i = 0; i < nsc; i++)
        for (int j = i + 1; j < nsc; j++)
            if (scs[i].scope == scs[j].scope && p_streq(scs[i].v->s->name, scs[j].v->s->name))
                scs[i].v->clash = scs[j].v->clash = 1;
}

static void write_scope(DwFn *f, DwBlk *b)
{
    for (DwVar *v = b->vars; v; v = v->next) write_var(f, v, 0);
    for (DwBlk *k = b->kids; k; k = k->sib) {
        if (!blk_has_vars(k)) continue;
        if (f->opt || !k->ranged) { write_scope(f, k); continue; }
        ab_begin(DW_TAG_lexical_block, 1);
        ab_at(DW_AT_low_pc, DW_FORM_addr);
        ab_at(DW_AT_high_pc, DW_FORM_data4);
        ab_end(&info);
        dbaddr(&info, f->sec, k->lo);
        db4(&info, k->hi - k->lo);
        write_scope(f, k);
        db1(&info, 0);
    }
}

/* C++: a function's own name from its mangled one (_Z [N [K] <len><id>...] ...): the last <len><id>, "~" before it for
 * a destructor; 0 when it is not that simple (an operator, a substitution), and gdb names it from the linkage name */
static const char *cxx_base_name(const char *m)
{
    const char *last = 0;
    int len = 0;
    if (!m || m[0] != '_' || m[1] != 'Z') return 0;
    m += 2;
    if (*m == 'N') {
        m++;
        while (*m == 'K' || *m == 'V' || *m == 'r') m++;
        if (m[0] == 'S' && m[1] == 't') m += 2;
    }
    while (*m >= '0' && *m <= '9') {
        int n = 0;
        while (*m >= '0' && *m <= '9') n = n * 10 + (*m++ - '0');
        for (int i = 0; i < n; i++) if (!m[i]) return 0;
        last = m;
        len = n;
        m += n;
        if (*m == 'I') break;                           /* template arguments follow */
    }
    if (!last) return 0;
    int dtor = m[0] == 'D' && (m[1] == '0' || m[1] == '1' || m[1] == '2');
    char *r = (char *)heap_alloc((uint32_t)len + 2);
    int k = 0;
    if (dtor) r[k++] = '~';
    for (int i = 0; i < len; i++) r[k++] = last[i];
    r[k] = 0;
    return r;
}

static void write_fn(DwFn *f)
{
    CcSym *s = f->s;
    Type *ft = s->type;
    int full = cc_debug >= 2;
    int rt = full && ft ? dtype(ft->fret) : 0;
    const char *name = s->name ? s->name : s->elfname;
    const char *mangled = s->elfname ? s->elfname : name;
    if (cc_cxx && mangled && mangled[0] == '_' && mangled[1] == 'Z') {
        const char *b = cxx_base_name(mangled);
        name = b ? b : mangled;
    }
    int linkage = cc_cxx && mangled && !p_streq(mangled, name);
    ab_begin(DW_TAG_subprogram, full);
    ab_at(DW_AT_name, DW_FORM_string);
    if (linkage) ab_at(DW_AT_linkage_name, DW_FORM_string);
    ab_at(DW_AT_decl_file, DW_FORM_udata);
    ab_at(DW_AT_decl_line, DW_FORM_udata);
    type_attr(rt);
    if (!s->is_static) ab_at(DW_AT_external, DW_FORM_flag_present);
    if (ft && ft->fproto && !cc_cxx) ab_at(DW_AT_prototyped, DW_FORM_flag_present);
    ab_at(DW_AT_low_pc, DW_FORM_addr);
    ab_at(DW_AT_high_pc, DW_FORM_data4);
    ab_at(DW_AT_frame_base, DW_FORM_exprloc);
    ab_end(&info);
    dbstr(&info, name);
    if (linkage) dbstr(&info, mangled);
    name_line(s, f->fn->file, f->fn->line);
    if (rt) ref(rt);
    dbaddr(&info, f->sec, f->start);
    db4(&info, f->size);
    if (f->realigned) { uint8_t e[2]; e[0] = DW_OP_breg6; e[1] = 0; exprloc(e, 2); }
    else { uint8_t e[1]; e[0] = DW_OP_call_frame_cfa; exprloc(e, 1); }
    if (!full) return;
    mark_clashes(f);
    for (DwVar *v = f->params; v; v = v->next) write_var(f, v, 1);
    if (ft && ft->fvariadic) { ab_begin(DW_TAG_unspecified_parameters, 0); ab_end(&info); }
    if (f->root) write_scope(f, f->root);
    db1(&info, 0);
}

/* ------------------------------------------------------------------ */
/* the line program */
static DwBuf line;

static void line_seq(DwFn *f)
{
    DwBuf *b = &line;
    if (!f->nrows) return;
    db1(b, 0); dbu(b, 9); db1(b, 2);                 /* DW_LNE_set_address */
    dbaddr(b, f->sec, f->start);
    uint32_t addr = 0;
    int file = 1, ln = 1;
    for (int i = 0; i < f->nrows; i++) {
        DwRow *r = &f->rows[i];
        if (r->file != file) { db1(b, 4); dbu(b, (unsigned long long)r->file); file = r->file; }
        if (r->pend) db1(b, 10);                     /* DW_LNS_set_prologue_end */
        int dl = r->line - ln;
        uint32_t da = r->off - addr;
        int op = -1;
        if (dl >= -5 && dl < 9) {
            unsigned long long o = (unsigned long long)(dl + 5) + 14ull * da + 13;
            if (o <= 255) op = (int)o;
        }
        if (op >= 0) db1(b, op);
        else {
            if (dl) { db1(b, 3); dbs(b, dl); }
            if (da) { db1(b, 2); dbu(b, da); }
            db1(b, 1);                               /* DW_LNS_copy */
        }
        ln = r->line;
        addr = r->off;
    }
    if (f->size > addr) { db1(b, 2); dbu(b, f->size - addr); }
    db1(b, 0); dbu(b, 1); db1(b, 1);                 /* DW_LNE_end_sequence */
}

static void write_line(void)
{
    DwBuf *b = &line;
    DwBuf prog;
    prog.d = 0; prog.n = 0; prog.cap = 0; prog.r = 0; prog.nr = 0; prog.rcap = 0;
    line = prog;
    /* the program first (it may name a file the header must list); then the header before it */
    for (DwFn *f = fns; f; f = f->next) line_seq(f);
    prog = line;
    line.d = 0; line.n = 0; line.cap = 0; line.r = 0; line.nr = 0; line.rcap = 0;
    db4(b, 0);                                       /* unit_length */
    db2(b, 4);                                       /* version */
    db4(b, 0);                                       /* header_length */
    uint32_t hstart = b->n;
    db1(b, 1);                                       /* minimum_instruction_length */
    db1(b, 1);                                       /* maximum_operations_per_instruction */
    db1(b, 1);                                       /* default_is_stmt */
    db1(b, (uint8_t)(int8_t)-5);                     /* line_base */
    db1(b, 14);                                      /* line_range */
    db1(b, 13);                                      /* opcode_base */
    static const uint8_t std_len[12] = { 0, 1, 1, 1, 1, 0, 0, 0, 1, 0, 0, 1 };
    for (int i = 0; i < 12; i++) db1(b, std_len[i]);
    db1(b, 0);                                       /* no include_directories: names are as given */
    for (int i = 0; i < nfiles; i++) {
        dbstr(b, files[i]);
        dbu(b, 0); dbu(b, 0); dbu(b, 0);
    }
    db1(b, 0);
    dbput4(b, 6, b->n - hstart);
    uint32_t base = b->n;
    for (uint32_t i = 0; i < prog.n; i++) db1(b, prog.d[i]);
    for (int i = 0; i < prog.nr; i++) {
        b->r = (DwRel *)cc_grow(b->r, b->nr, &b->rcap, (uint32_t)sizeof(DwRel));
        b->r[b->nr] = prog.r[i];
        b->r[b->nr].off += base;
        b->nr++;
    }
    dbput4(b, 0, b->n - 4);
}

/* ------------------------------------------------------------------ */
/* the sections */
static int put_section(const char *name, DwBuf *b, uint32_t align, int *secs)
{
    int sec = obj_section(name, OBJ_PROGBITS, 0, align);
    uint32_t at = obj_put(sec, b->d, b->n);
    for (int i = 0; i < b->nr; i++) {
        DwRel *r = &b->r[i];
        int sym = r->sym;
        if (sym < 0) sym = obj_section_symbol(secs[-sym]);
        obj_reloc(sec, at + r->off, r->type, sym, r->add);
    }
    return sec;
}

void dw_finish(void)
{
    if (!cc_debug) return;
    int full = cc_debug >= 2;
    int secs[5];
    DwBuf z;
    z.d = 0; z.n = 0; z.cap = 0; z.r = 0; z.nr = 0; z.rcap = 0;
    info = z;
    nfix = 0;
    nabb = 0;
    nty = 0;
    tyhcap = 0;
    /* the unit's header and its entry */
    db4(&info, 0);
    db2(&info, 4);
    dbrel(&info, R_X86_64_32, DS_ABBREV, 0);
    db4(&info, 0);
    db1(&info, 8);
    ab_begin(DW_TAG_compile_unit, 1);
    ab_at(DW_AT_producer, DW_FORM_string);
    ab_at(DW_AT_language, DW_FORM_data1);
    ab_at(DW_AT_name, DW_FORM_string);
    if (cc_comp_dir) ab_at(DW_AT_comp_dir, DW_FORM_string);
    if (fns) {
        ab_at(DW_AT_low_pc, DW_FORM_addr);
        ab_at(DW_AT_ranges, DW_FORM_sec_offset);
    }
    ab_at(DW_AT_stmt_list, DW_FORM_sec_offset);
    ab_end(&info);
    dbstr(&info, cc_opt_level >= 2 ? "DeviOS cc -O2 -g" : cc_opt_level ? "DeviOS cc -O1 -g" : "DeviOS cc -O0 -g");
    db1(&info, cc_cxx ? DW_LANG_C_plus_plus : DW_LANG_C99);
    dbstr(&info, cc_src_name ? cc_src_name : "");
    if (cc_comp_dir) dbstr(&info, cc_comp_dir);
    DwBuf ranges = z;
    if (fns) {
        db8(&info, 0);                               /* the ranges' base: 0 */
        dbrel(&info, R_X86_64_32, DS_RANGES, 0);
        db4(&info, 0);
        for (DwFn *f = fns; f; f = f->next) {
            dbaddr(&ranges, f->sec, f->start);
            dbaddr(&ranges, f->sec, f->start + f->size);
        }
        db8(&ranges, 0);
        db8(&ranges, 0);
    }
    dbrel(&info, R_X86_64_32, DS_LINE, 0);
    db4(&info, 0);
    for (DwFn *f = fns; f; f = f->next) write_fn(f);
    if (full) {
        /* the file's variables */
        for (CcSym *g = cc_unit.globals; g; g = g->next_global) {
            if (g->kind != SK_OBJ || g->is_local_static || !g->emitted || g->objsym < 0 || !g->name) continue;
            if (p_prefix(g->name, "__compound_literal")) continue;
            if (cc_cxx && p_prefix(g->elfname ? g->elfname : g->name, "_ZT")) continue;    /* C++'s tables */
            DwVar v;
            DwFn nf;
            v.s = g; v.home = 0; v.off = 0; v.clash = 0; v.next = 0;
            nf.opt = 0; nf.realigned = 0;
            write_var(&nf, &v, 0);
        }
        /* the typedef names it uses (an untagged struct's is the struct's own, above) */
        for (int i = 0; i < ntdef; i++) {
            CcSym *s = tdefs[i];
            Type *t = s->type;
            if (t && t->kind == T_struct && t->strct && !t->strct->tag && !cc_cxx) {
                DvlEnt *e = (DvlEnt *)t->strct->dvl;
                if (e && e->tdname && p_streq(e->tdname, s->name)) continue;
            }
            int id = dtype(t);
            ab_begin(DW_TAG_typedef, 0);
            ab_at(DW_AT_name, DW_FORM_string);
            ab_at(DW_AT_decl_file, DW_FORM_udata);
            ab_at(DW_AT_decl_line, DW_FORM_udata);
            type_attr(id);
            ab_end(&info);
            dbstr(&info, s->name);
            name_line(s, s->file, s->line);
            if (id) ref(id);
        }
        /* the types, each once; writing one may number more */
        for (int i = 1; i <= nty; i++) if (!tys[i - 1].written) { tys[i - 1].written = 1; write_type(i); }
    }
    db1(&info, 0);
    dbput4(&info, 0, info.n - 4);
    for (int i = 0; i < nfix; i++) dbput4(&info, fixes[i].at, tys[fixes[i].id - 1].off);

    /* the abbreviations */
    DwBuf abbrev = z;
    for (int i = 0; i < nabb; i++) {
        DwAbb *a = &abbs[i];
        dbu(&abbrev, (unsigned long long)(i + 1));
        dbu(&abbrev, (unsigned long long)a->tag);
        db1(&abbrev, a->kids ? 1 : 0);
        for (int k = 0; k < a->n; k++) { dbu(&abbrev, (unsigned long long)a->at[k]); dbu(&abbrev, (unsigned long long)a->form[k]); }
        db1(&abbrev, 0); db1(&abbrev, 0);
    }
    db1(&abbrev, 0);

    write_line();

    /* the sections, in the order gcc has them; a relocation may name one made after it */
    secs[0] = obj_section(".debug_info", OBJ_PROGBITS, 0, 1);
    secs[1] = obj_section(".debug_abbrev", OBJ_PROGBITS, 0, 1);
    secs[2] = obj_section(".debug_line", OBJ_PROGBITS, 0, 1);
    secs[3] = fns ? obj_section(".debug_ranges", OBJ_PROGBITS, 0, 1) : 0;
    secs[4] = dfr.n ? obj_section(".debug_frame", OBJ_PROGBITS, 0, 8) : 0;
    put_section(".debug_info", &info, 1, secs);
    put_section(".debug_abbrev", &abbrev, 1, secs);
    put_section(".debug_line", &line, 1, secs);
    if (fns) put_section(".debug_ranges", &ranges, 1, secs);
    if (dfr.n) put_section(".debug_frame", &dfr, 8, secs);
    dfr = z;
    frame_cie = 0;
    line = z;
}
