/* ld_out.c -- the linker's output: section contents (code gaps filled
 * with the NOPs GNU ld uses), relocations, the ELF executable (with a
 * symbol table nm reads like GNU ld's) and the flat binary.
 *
 * thread-local storage (the .tdata/.tbss template, PT_TLS,
 * TPOFF32/64 for variant II: %fs points at the end of the block, and
 * GOTTPOFF relaxed to local-exec the way GNU ld does it) and a GOT for
 * GOTPCREL and the GOTTPOFF forms that cannot be relaxed. */
#include "ld.h"

u64 isec_addr(ISec *s)
{
    if (!s || !s->out) return 0;
    return s->out->vma + s->outoff;
}

/* the address of a section-relative value, through merging */
static u64 sec_value_addr(ISec *sec, u64 value)
{
    if (sec->mg) {
        ISec *r = sec;
        u64 off = merge_offset(&r, value);
        return isec_addr(r) + off;
    }
    return isec_addr(sec) + value;
}

u64 lsym_gaddr(GSym *g)
{
    if (!g->defined) return 0;
    if (g->defined == 2) return g->value;
    if (g->abs || !g->sec) return g->value;
    return sec_value_addr(g->sec, g->value);
}

static int placed(ISec *s)
{
    return s && s->out && !s->discard;
}

/* ------------------------------------------------------------------ */
/* thread-local storage: the template is the TLS output sections (.tdata
 * then .tbss), from the first one's address to the last one's end */
static int tls_known;
static u64 tls_start, tls_end, tls_falign, tls_filesz;
static OSec *tls_osec;

int tls_has_sections(void)
{
    int fi, k;
    for (fi = 0; fi < ld_nfiles; fi++) {
        IFile *f = ld_files[fi];
        for (k = 1; k < f->nsecs; k++) {
            ISec *s = &f->secs[k];
            if ((s->flags & SHF_TLS) && (s->flags & SHF_ALLOC) && s->size && !s->discard) return 1;
        }
    }
    return 0;
}

static void tls_compute(void)
{
    int i;
    if (tls_known) return;
    tls_known = 1;
    for (i = 0; i < ld_nosecs; i++) {
        OSec *o = ld_osecs[i];
        if (!o->used || !(o->flags & SHF_TLS) || !(o->flags & SHF_ALLOC)) continue;
        if (!tls_osec) {
            tls_osec = o;
            tls_start = o->vma;
        }
        if (o->vma + o->size > tls_end) tls_end = o->vma + o->size;
        if (!o->nobits) tls_filesz = o->vma + o->size - tls_start;
        if (o->align > tls_falign) tls_falign = o->align;
    }
    if (tls_falign == 0) tls_falign = 1;
}

/* the thread pointer's offset of a TLS address (x86-64 variant II: the
 * block ends at %fs; BFD's elf_x86_64_tpoff) */
static u64 tpoff(u64 addr)
{
    u64 size;
    tls_compute();
    size = tls_end - tls_start;
    size = (size + tls_falign - 1) / tls_falign * tls_falign;
    return addr - size - tls_start;
}

/* ------------------------------------------------------------------ */
/* the GOT: 8-byte slots (a symbol's address, or its TP offset), made
 * before the layout when an input needs one */
enum { R_GOTTPOFF_ = 22, R_GOTPCREL_ = 9, R_GOTPCRELX_ = 41, R_REX_GOTPCRELX_ = 42, R_GOTOFF64_ = 25,
       R_GOTPC32_ = 26, R_GOTPC64_ = 29 };

static ISec *got_sec;
static u64 got_n;
static GSym **got_g;          /* slot -> global (or 0) */
static IFile **got_f;         /* slot -> file of a local */
static int *got_sym;          /* slot -> symbol index of that local */
static u8 *got_tp;            /* slot holds a TP offset */
static u64 got_cap;

static u64 got_slot(IFile *f, int symi, int tp)
{
    LSym *sym = &f->syms[symi];
    int *slotp;
    if (sym->g) slotp = tp ? &sym->g->gottp : &sym->g->got;
    else {
        if (!f->lgot) f->lgot = (int *)xalloc(sizeof(int) * 2 * (u64)(f->nsyms + 1));
        slotp = &f->lgot[2 * symi + (tp ? 1 : 0)];
    }
    if (!*slotp) {
        if (got_n == got_cap) {
            u64 nc = got_cap ? got_cap * 2 : 64;
            got_g = (GSym **)xgrow(got_g, sizeof(GSym *) * got_cap, sizeof(GSym *) * nc);
            got_f = (IFile **)xgrow(got_f, sizeof(IFile *) * got_cap, sizeof(IFile *) * nc);
            got_sym = (int *)xgrow(got_sym, sizeof(int) * got_cap, sizeof(int) * nc);
            got_tp = (u8 *)xgrow(got_tp, got_cap, nc);
            got_cap = nc;
        }
        got_g[got_n] = sym->g;
        got_f[got_n] = f;
        got_sym[got_n] = symi;
        got_tp[got_n] = (u8)tp;
        got_n++;
        *slotp = (int)got_n;
    }
    return (u64)(*slotp - 1);
}

/* can GNU ld's IE -> LE rewrite handle the instruction before a
 * GOTTPOFF at off?  movq/addq foo@gottpoff(%rip), %reg with REX.W */
static int gottpoff_relaxable(const u8 *data, u64 off)
{
    int rex, op, modrm;
    if (!data || off < 3) return 0;
    rex = data[off - 3];
    op = data[off - 2];
    modrm = data[off - 1];
    if (rex != 0x48 && rex != 0x4c) return 0;
    if (op != 0x8b && op != 0x03) return 0;
    return (modrm & 0xc7) == 5;
}

void prepare_got(void)
{
    int fi, k, gotbase = 0;
    u64 r;
    IFile *lf;
    GSym *gotsym = gsym_find("_GLOBAL_OFFSET_TABLE_");
    for (fi = 0; fi < ld_nfiles; fi++) {
        IFile *f = ld_files[fi];
        for (k = 1; k < f->nsecs; k++) {
            ISec *s = &f->secs[k];
            if (!s->nrela || s->discard || !(s->flags & SHF_ALLOC)) continue;
            for (r = 0; r < s->nrela; r++) {
                const u8 *e = s->rela + r * 24;
                u64 off = get_le(e, 8), info = get_le(e + 8, 8);
                u32 type = (u32)(info & 0xffffffffu), symi = (u32)(info >> 32);
                if (symi >= (u32)f->nsyms) continue;
                if (type == R_GOTPCREL_ || type == R_GOTPCRELX_ || type == R_REX_GOTPCRELX_) got_slot(f, (int)symi, 0);
                else if (type == R_GOTTPOFF_ && !gottpoff_relaxable(s->data, off)) got_slot(f, (int)symi, 1);
                else if (type == R_GOTOFF64_ || type == R_GOTPC32_ || type == R_GOTPC64_) gotbase = 1;
                else if (gotsym && type && f->syms[symi].g == gotsym) gotbase = 1;
            }
        }
    }
    if (gotbase && !got_n) {
        /* a GOT for _GLOBAL_OFFSET_TABLE_ to point at: one empty slot */
        if (!got_cap) {
            got_cap = 1;
            got_g = (GSym **)xalloc(sizeof(GSym *));
            got_f = (IFile **)xalloc(sizeof(IFile *));
            got_sym = (int *)xalloc(sizeof(int));
            got_tp = (u8 *)xalloc(1);
        }
        got_n = 1;
        got_f[0] = 0;
    }
    if (!got_n) return;
    /* the linker's own input file, holding .got */
    lf = (IFile *)xalloc(sizeof(IFile));
    lf->name = xstrdup("(linker)");
    lf->member = lf->name;
    lf->nsecs = 2;
    lf->secs = (ISec *)xalloc(sizeof(ISec) * 2);
    got_sec = &lf->secs[1];
    got_sec->file = lf;
    got_sec->idx = 1;
    got_sec->name = xstrdup(".got");
    got_sec->type = SHT_PROGBITS;
    got_sec->flags = SHF_ALLOC | SHF_WRITE;
    got_sec->size = got_n * 8;
    got_sec->rawsize = got_sec->size;
    got_sec->align = 8;
    got_sec->entsize = 8;
    got_sec->data = (u8 *)xalloc(got_sec->size);
    if (ld_nfiles >= 1) {
        ld_files = (IFile **)xgrow(ld_files, sizeof(IFile *) * (u64)ld_nfiles, sizeof(IFile *) * (u64)(ld_nfiles + 1));
        lf->index = ld_nfiles;
        ld_files[ld_nfiles++] = lf;
    }
    /* _GLOBAL_OFFSET_TABLE_ is the GOT's start when something uses it */
    if (gotsym && !gotsym->defined && gotbase) {
        gotsym->defined = 1;
        gotsym->bind = STB_GLOBAL;
        gotsym->type = STT_NOTYPE;
        gotsym->other = STV_HIDDEN;
        gotsym->sec = got_sec;
        gotsym->value = 0;
        gotsym->dfile = lf;
    }
}

static u64 sym_value(IFile *f, LSym *sym);

static void fill_got(void)
{
    u64 i;
    if (!got_sec || !got_sec->out || !got_sec->out->data) return;
    for (i = 0; i < got_n; i++) {
        IFile *f = got_f[i];
        u64 v;
        if (!f) continue;
        v = sym_value(f, &f->syms[got_sym[i]]);
        if (got_tp[i]) v = tpoff(v);
        put_le(got_sec->out->data + got_sec->outoff + i * 8, v, 8);
    }
}

/* ------------------------------------------------------------------ */
/* contents */
static const u8 nops[10][10] = {
    { 0x90 },
    { 0x66, 0x90 },
    { 0x0f, 0x1f, 0x00 },
    { 0x0f, 0x1f, 0x40, 0x00 },
    { 0x0f, 0x1f, 0x44, 0x00, 0x00 },
    { 0x66, 0x0f, 0x1f, 0x44, 0x00, 0x00 },
    { 0x0f, 0x1f, 0x80, 0x00, 0x00, 0x00, 0x00 },
    { 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00 },
    { 0x66, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00 },
    { 0x66, 0x2e, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00 }
};

static void fill_gap(OSec *o, u64 from, u64 to)
{
    u8 *p = o->data + from;
    u64 n = to - from;
    if (to <= from) return;
    if (!(o->flags & SHF_EXEC)) {
        xmemset(p, 0, n);
        return;
    }
    while (n >= 10) {
        xmemcpy(p, nops[9], 10);
        p += 10;
        n -= 10;
    }
    if (n) xmemcpy(p, nops[n - 1], n);
}

void build_contents(void)
{
    int i, k;
    for (i = 0; i < ld_nosecs; i++) {
        OSec *o = ld_osecs[i];
        u64 pos = 0;
        int d = 0;
        if (!o->used || o->nobits || !o->size) continue;
        o->data = (u8 *)xalloc(o->size);
        for (k = 0; k <= o->nin; k++) {
            ISec *s = k < o->nin ? o->in[k] : 0;
            /* data statements that come before this input section */
            while (d < o->ndata && (!s || o->dofs[d] <= s->outoff)) {
                fill_gap(o, pos, o->dofs[d]);
                put_le(o->data + o->dofs[d], o->dval[d], o->dsz[d]);
                pos = o->dofs[d] + (u64)o->dsz[d];
                d++;
            }
            if (!s) break;
            if (s->excluded) continue;
            fill_gap(o, pos, s->outoff);
            if (s->mg) merge_fill(s, o->data + s->outoff);
            else if (s->data && s->type != SHT_NOBITS) xmemcpy(o->data + s->outoff, s->data, s->size);
            else xmemset(o->data + s->outoff, 0, s->size);
            if (s->outoff + s->size > pos) pos = s->outoff + s->size;
        }
        fill_gap(o, pos, o->size);
    }
}

/* ------------------------------------------------------------------ */
/* relocations */
enum { R_NONE = 0, R_64 = 1, R_PC32 = 2, R_PLT32 = 4, R_GOTPCREL = 9, R_32 = 10, R_32S = 11, R_16 = 12,
       R_PC16 = 13, R_8 = 14, R_PC8 = 15, R_DTPOFF64 = 17, R_TPOFF64 = 18, R_DTPOFF32 = 21, R_GOTTPOFF = 22,
       R_TPOFF32 = 23, R_PC64 = 24, R_GOTOFF64 = 25, R_GOTPC32 = 26, R_GOTPC64 = 29, R_SIZE32 = 32, R_SIZE64 = 33, R_GOTPCRELX = 41,
       R_REX_GOTPCRELX = 42 };

/* a symbol's address for the GOT (0 for an undefined weak one) */
static u64 sym_value(IFile *f, LSym *sym)
{
    if (sym->bind == STB_LOCAL || !sym->g) {
        if (sym->shndx == SHN_ABS) return sym->value;
        if (sym->sec && placed(sym->sec)) return sec_value_addr(sym->sec, sym->value);
        (void)f;
        return 0;
    }
    return lsym_gaddr(sym->g);
}

static void reloc_error(ISec *s, u64 off, const char *what)
{
    char num[24];
    fmt_hex(num, off, 1);
    ld_error(s->file->name, xstrcat3(": ", s->name, "+0x"), xstrcat3(num, ": ", what));
}

static void apply_one(ISec *s, const u8 *r)
{
    u64 off = get_le(r, 8), info = get_le(r + 8, 8);
    i64 A = (i64)get_le(r + 16, 8);
    u32 type = (u32)(info & 0xffffffffu), symi = (u32)(info >> 32);
    IFile *f = s->file;
    LSym *sym;
    u64 S = 0, P, val, symsize = 0;
    u8 *at;
    int pcrel = 0, size = 0;
    if (type == R_NONE) return;
    if (symi >= (u32)f->nsyms) { reloc_error(s, off, "bad symbol index"); return; }
    sym = &f->syms[symi];
    if (off >= s->size + 1 && !s->mg) { reloc_error(s, off, "relocation outside the section"); return; }
    if (sym->bind == STB_LOCAL || !sym->g) {
        if (sym->shndx == SHN_ABS) S = sym->value;
        else if (sym->sec) {
            if (!placed(sym->sec)) {
                /* the frame entry of a function another file has too: it starts at 0, the C++ unwinder skips it;
                 * (cc-dwarf) so does debug information about it */
                if ((!ld_program || xstrcmp(s->name, ".eh_frame")) && !s->out->dbg) { reloc_error(s, off, xstrcat3("refers to the discarded section ", sym->sec->name, "")); return; }
                A = 0;
                if (s->out->dbg && (!xstrcmp(s->name, ".debug_ranges") || !xstrcmp(s->name, ".debug_loc"))) S = 1;   /* 0, 0 would end the list */
            } else if (sym->type == STT_SECTION && sym->sec->mg) {
                ISec *rp = sym->sec;
                u64 m = merge_offset(&rp, sym->value + (u64)A);
                S = isec_addr(rp) + m;
                A = 0;
            } else S = sec_value_addr(sym->sec, sym->value);
        }
        symsize = sym->size;
    } else {
        GSym *g = sym->g;
        if (!g->defined) {
            if (g->bind != STB_WEAK && !s->out->dbg) { reloc_error(s, off, xstrcat3("undefined symbol `", g->name, "'")); return; }
            S = 0;
        } else {
            if (g->defined == 1 && g->sec && !placed(g->sec)) {
                if (!s->out->dbg) { reloc_error(s, off, xstrcat3("`", g->name, "' is in a discarded section")); return; }
                S = 0;
                A = 0;
            } else S = lsym_gaddr(g);
        }
        symsize = g->size;
    }
    P = isec_addr(s) + off;
    at = s->out->data + s->outoff + off;
    if (type == R_GOTTPOFF && s->out->data && off + 4 <= s->size && gottpoff_relaxable(s->data, off)) {
        /* initial-exec -> local-exec, as GNU ld rewrites it:
         *   movq foo@gottpoff(%rip), %reg  ->  movq $tpoff, %reg
         *   addq foo@gottpoff(%rip), %reg  ->  addq $tpoff, %reg (%rsp, %r12)
         *                                      leaq tpoff(%reg), %reg (others) */
        int rex = at[-3], op = at[-2], reg = (at[-1] >> 3) & 7;
        if (op == 0x8b) {
            if (rex == 0x4c) at[-3] = 0x49;
            at[-2] = 0xc7;
            at[-1] = (u8)(0xc0 | reg);
        } else if (reg == 4) {
            if (rex == 0x4c) at[-3] = 0x49;
            at[-2] = 0x81;
            at[-1] = (u8)(0xc0 | reg);
        } else {
            if (rex == 0x4c) at[-3] = 0x4d;
            at[-2] = 0x8d;
            at[-1] = (u8)(0x80 | reg | (reg << 3));
        }
        val = tpoff(S);
        if ((i64)val < -((i64)1 << 31) || (i64)val >= ((i64)1 << 31)) reloc_error(s, off, "TLS offset out of range");
        put_le(at, val, 4);
        return;
    }
    switch (type) {
    case R_64: size = 8; val = S + (u64)A; break;
    case R_PC64: size = 8; val = S + (u64)A - P; pcrel = 1; break;
    case R_PC32: case R_PLT32: size = 4; val = S + (u64)A - P; pcrel = 1; break;
    case R_32: size = 4; val = S + (u64)A; break;
    case R_32S: size = 4; val = S + (u64)A; pcrel = 1; break;
    case R_16: size = 2; val = S + (u64)A; break;
    case R_PC16: size = 2; val = S + (u64)A - P; pcrel = 1; break;
    case R_8: size = 1; val = S + (u64)A; break;
    case R_PC8: size = 1; val = S + (u64)A - P; pcrel = 1; break;
    case R_SIZE32: size = 4; val = symsize + (u64)A; break;
    case R_SIZE64: size = 8; val = symsize + (u64)A; break;
    case R_TPOFF32: size = 4; val = tpoff(S + (u64)A); pcrel = 1; break;
    case R_TPOFF64: size = 8; val = tpoff(S + (u64)A); break;
    case R_DTPOFF32: size = 4; tls_compute(); val = S + (u64)A - tls_start; pcrel = 1; break;
    case R_DTPOFF64: size = 8; tls_compute(); val = S + (u64)A - tls_start; break;
    case R_GOTPCREL: case R_GOTPCRELX: case R_REX_GOTPCRELX: case R_GOTTPOFF:
        {
            u64 slot = got_slot(f, (int)symi, type == R_GOTTPOFF);
            if (!got_sec || !placed(got_sec)) { reloc_error(s, off, "no GOT"); return; }
            size = 4;
            val = isec_addr(got_sec) + slot * 8 + (u64)A - P;
            pcrel = 1;
            break;
        }
    case R_GOTPC32: case R_GOTPC64: case R_GOTOFF64:
        if (!got_sec || !placed(got_sec)) { reloc_error(s, off, "no GOT"); return; }
        if (type == R_GOTPC32) { size = 4; val = isec_addr(got_sec) + (u64)A - P; pcrel = 1; }
        else if (type == R_GOTPC64) { size = 8; val = isec_addr(got_sec) + (u64)A - P; }
        else { size = 8; val = S + (u64)A - isec_addr(got_sec); }
        break;
    default:
        {
            char num[24];
            fmt_u64(num, type);
            reloc_error(s, off, xstrcat3("unsupported relocation type ", num, ""));
            return;
        }
    }
    if (off + (u64)size > s->size) { reloc_error(s, off, "relocation outside the section"); return; }
    if (size < 8) {
        i64 sv = (i64)val;
        int bits = size * 8;
        i64 lo = -((i64)1 << (bits - 1)), hi = ((i64)1 << (bits - 1)) - 1;
        u64 uhi = ((u64)1 << bits) - 1;
        if (pcrel) {
            if (sv < lo || sv > hi) reloc_error(s, off, "relocation truncated to fit (signed)");
        } else if (type == R_32 || type == R_SIZE32) {
            if (val > uhi) reloc_error(s, off, "relocation truncated to fit (R_X86_64_32)");
        } else {
            if (!(val <= uhi || sv >= lo)) reloc_error(s, off, "relocation truncated to fit");
        }
    }
    if (s->out->data) put_le(at, val, size);
}

void apply_relocs(void)
{
    int i, k;
    u64 r;
    fill_got();
    for (i = 0; i < ld_nosecs; i++) {
        OSec *o = ld_osecs[i];
        if (!o->used) continue;
        for (k = 0; k < o->nin; k++) {
            ISec *s = o->in[k];
            if (s->excluded || !s->nrela) continue;
            if (o->nobits) continue;
            for (r = 0; r < s->nrela; r++) apply_one(s, s->rela + r * 24);
        }
    }
}

/* ------------------------------------------------------------------ */
/* the ELF executable */
typedef struct Seg Seg;
struct Seg {
    u64 vaddr, paddr, off, filesz, memsz, align;
    int flags;
};


static int local_label(const char *n)
{
    return n[0] == '.' && n[1] == 'L';
}

static void put_sym(Buf *b, u32 name, int info, int other, int shndx, u64 value, u64 size)
{
    buf_le(b, name, 4);
    buf_byte(b, info);
    buf_byte(b, other);
    buf_le(b, (u64)shndx & 0xffff, 2);
    buf_le(b, value, 8);
    buf_le(b, size, 8);
}

/* A string table built the way BFD's elf-strtab.c builds one: each
 * distinct string once (in first-use order), and a string that ends
 * another one points into it.  Strings are referred to by their id
 * until st_finish gives them offsets. */
typedef struct StrEnt StrEnt;
struct StrEnt {
    const char *s;
    i64     len;          /* with the NUL; negative once a suffix */
    u32     hash;
    u64     index;
    StrEnt *suffix;
};

typedef struct StrTab StrTab;
struct StrTab {
    StrEnt **ents;        /* by id, id 0 is "" */
    u32      n, cap;
    u32     *table;       /* open addressing over ids + 1 */
    u32      tcap;
    Buf      out;
};

static u32 st_hash(const char *s)
{
    u32 h = 2166136261u;
    for (; *s; s++) h = (h ^ (u8)*s) * 16777619u;
    return h;
}

static void st_rehash(StrTab *t)
{
    u32 nc = t->tcap ? t->tcap * 2 : 4096, i;
    u32 *nt = (u32 *)xalloc(sizeof(u32) * nc);
    for (i = 1; i < t->n; i++) {
        u32 k = t->ents[i]->hash & (nc - 1);
        while (nt[k]) k = (k + 1) & (nc - 1);
        nt[k] = i + 1;
    }
    t->table = nt;
    t->tcap = nc;
}

static void st_init(StrTab *t)
{
    t->cap = 256;
    t->ents = (StrEnt **)xalloc(sizeof(StrEnt *) * t->cap);
    t->ents[0] = (StrEnt *)xalloc(sizeof(StrEnt));
    t->ents[0]->s = "";
    t->n = 1;
}

static u32 st_add(StrTab *t, const char *s)
{
    u32 h, k, id;
    StrEnt *e;
    if (!t->n) st_init(t);
    if (!s[0]) return 0;
    if ((t->n + 1) * 2 > t->tcap) st_rehash(t);
    h = st_hash(s);
    k = h & (t->tcap - 1);
    while ((id = t->table[k]) != 0) {
        if (t->ents[id - 1]->hash == h && !xstrcmp(t->ents[id - 1]->s, s)) return id - 1;
        k = (k + 1) & (t->tcap - 1);
    }
    if (t->n == t->cap) {
        t->ents = (StrEnt **)xgrow(t->ents, sizeof(StrEnt *) * t->cap, sizeof(StrEnt *) * t->cap * 2);
        t->cap *= 2;
    }
    e = (StrEnt *)xalloc(sizeof(StrEnt));
    e->s = s;
    e->len = (i64)xstrlen(s) + 1;
    e->hash = h;
    id = t->n++;
    t->ents[id] = e;
    t->table[k] = id + 1;
    return id;
}

/* elf-strtab.c's strrevcmp: from the end, as signed chars */
static int st_revcmp(StrEnt *A, StrEnt *B)
{
    i64 la = A->len, lb = B->len, l = la < lb ? la : lb;
    const signed char *a = (const signed char *)A->s + la - 1;
    const signed char *b = (const signed char *)B->s + lb - 1;
    while (l) {
        if (*a != *b) return (int)*a - (int)*b;
        a--;
        b--;
        l--;
    }
    return (int)(la - lb);
}

static void st_sort(StrEnt **v, u32 n, StrEnt **tmp)
{
    u32 n1, n2, i = 0, k;
    StrEnt **b1, **b2;
    if (n <= 1) return;
    n1 = n / 2;
    n2 = n - n1;
    b1 = v;
    b2 = v + n1;
    st_sort(b1, n1, tmp);
    st_sort(b2, n2, tmp);
    while (n1 > 0 && n2 > 0) {
        if (st_revcmp(*b1, *b2) <= 0) { tmp[i++] = *b1++; n1--; }
        else { tmp[i++] = *b2++; n2--; }
    }
    for (k = 0; k < n1; k++) tmp[i++] = b1[k];
    for (k = 0; k < i; k++) v[k] = tmp[k];
}

static void st_finish(StrTab *t)
{
    StrEnt **arr, **tmp, *e;
    u32 i, n = 0;
    u64 size = 1;
    if (!t->n) st_init(t);
    arr = (StrEnt **)xalloc(sizeof(StrEnt *) * t->n);
    tmp = (StrEnt **)xalloc(sizeof(StrEnt *) * t->n);
    for (i = 1; i < t->n; i++) {
        t->ents[i]->len -= 1;
        arr[n++] = t->ents[i];
    }
    if (n) {
        st_sort(arr, n, tmp);
        e = arr[n - 1];
        e->len += 1;
        for (i = n - 1; i > 0; i--) {
            StrEnt *c = arr[i - 1];
            c->len += 1;
            if (e->len > c->len && !xmemcmp(e->s + (e->len - c->len), c->s, (u64)(c->len - 1))) {
                c->suffix = e;
                c->len = -c->len;
            } else e = c;
        }
    }
    for (i = 1; i < t->n; i++) {
        e = t->ents[i];
        if (e->len > 0) {
            e->index = size;
            size += (u64)e->len;
        }
    }
    for (i = 1; i < t->n; i++) {
        e = t->ents[i];
        if (e->len < 0) e->index = e->suffix->index + (u64)(e->suffix->len + e->len);
    }
    buf_reserve(&t->out, size);
    buf_byte(&t->out, 0);
    for (i = 1; i < t->n; i++) {
        e = t->ents[i];
        if (e->len > 0) buf_put(&t->out, e->s, (u64)e->len);
    }
}

static u32 st_off(StrTab *t, u32 id)
{
    if (!id) return 0;
    return (u32)t->ents[id]->index;
}

/* BFD's hash table (bfd_hash_hash, 4051 buckets growing through primes,
 * new entries at the head of their chain): the order GNU ld writes the
 * global symbols in */
static u64 bfd_hash(const char *s)
{
    u64 h = 0, len = 0;
    for (; *s; s++, len++) {
        u64 c = (u8)*s;
        h += c + (c << 17);
        h ^= h >> 2;
    }
    h += len + (len << 17);
    h ^= h >> 2;
    return h;
}

static const u64 bfd_primes[] = { 31, 61, 127, 251, 509, 1021, 2039, 4093, 8191, 16381, 32749, 65521, 131071,
    262139, 524287, 1048573, 2097143, 4194301, 8388593, 16777213, 33554393, 67108859 };

int *global_order(int *count)
{
    u64 size = 4051, i;
    int *head, *next, *out, n = 0, k;
    u64 *hash;
    u64 cnt = 0;
    head = (int *)xalloc(sizeof(int) * size);
    for (i = 0; i < size; i++) head[i] = -1;
    next = (int *)xalloc(sizeof(int) * (u64)(ld_ngsyms + 1));
    hash = (u64 *)xalloc(8 * (u64)(ld_ngsyms + 1));
    for (k = 0; k < ld_ngsyms; k++) {
        u64 b;
        hash[k] = bfd_hash(ld_gsyms[k]->name);
        b = hash[k] % size;
        next[k] = head[b];
        head[b] = k;
        cnt++;
        if (cnt > size * 3 / 4) {
            u64 ns = 0, j;
            int *nh;
            for (j = 0; j < sizeof(bfd_primes) / sizeof(bfd_primes[0]); j++)
                if (bfd_primes[j] > size) { ns = bfd_primes[j]; break; }
            if (!ns) continue;
            nh = (int *)xalloc(sizeof(int) * ns);
            for (j = 0; j < ns; j++) nh[j] = -1;
            for (j = 0; j < size; j++) {
                while (head[j] >= 0) {
                    int chain = head[j], end = chain;
                    u64 nb;
                    while (next[end] >= 0 && hash[next[end]] == hash[chain]) end = next[end];
                    head[j] = next[end];
                    nb = hash[chain] % ns;
                    next[end] = nh[nb];
                    nh[nb] = chain;
                }
            }
            head = nh;
            size = ns;
        }
    }
    out = (int *)xalloc(sizeof(int) * (u64)(ld_ngsyms + 1));
    for (i = 0; i < size; i++)
        for (k = head[i]; k >= 0; k = next[k]) out[n++] = k;
    *count = n;
    return out;
}

static int osec_index_of(OSec *o)
{
    if (!o || !o->used) return SHN_ABS;
    return o->index;
}

/* a script symbol in an output section that was dropped (a PROVIDE in an
 * empty .init_array): GNU ld gives it the next section (or the last one) */
static int script_osec_index(OSec *o)
{
    int i, at = -1;
    if (!o) return SHN_ABS;
    if (o->used) return o->index;
    for (i = 0; i < ld_nosecs; i++) if (ld_osecs[i] == o) at = i;
    if (at < 0) return SHN_ABS;
    for (i = at + 1; i < ld_nosecs; i++)
        if (ld_osecs[i]->used && (ld_osecs[i]->flags & SHF_ALLOC)) return ld_osecs[i]->index;
    for (i = at - 1; i >= 0; i--)
        if (ld_osecs[i]->used && (ld_osecs[i]->flags & SHF_ALLOC)) return ld_osecs[i]->index;
    return SHN_ABS;
}

/* the smallest file offset at or after pos that is congruent to vaddr
 * modulo the page size */
static u64 congruent(u64 pos, u64 vaddr)
{
    u64 want = vaddr & 0xfff;
    u64 o = (pos & ~(u64)0xfff) + want;
    if (o < pos) o += 0x1000;
    return o;
}

typedef struct OutSym OutSym;
struct OutSym {
    u32 name;
    int info, other, shndx;
    u64 value, size;
};

static OutSym *osyms;
static int nosyms, caposyms;

static void add_osym(u32 name, int info, int other, int shndx, u64 value, u64 size)
{
    OutSym *o;
    if (nosyms == caposyms) {
        int nc = caposyms ? caposyms * 2 : 1024;
        osyms = (OutSym *)xgrow(osyms, sizeof(OutSym) * (u64)caposyms, sizeof(OutSym) * (u64)nc);
        caposyms = nc;
    }
    o = &osyms[nosyms++];
    o->name = name;
    o->info = info;
    o->other = other;
    o->shndx = shndx;
    o->value = value;
    o->size = size;
}

static void put_shdr(Buf *b, u32 name, u32 type, u64 flags, u64 addr, u64 off, u64 size, u32 link, u32 info,
                     u64 align, u64 entsize)
{
    buf_le(b, name, 4);
    buf_le(b, type, 4);
    buf_le(b, flags, 8);
    buf_le(b, addr, 8);
    buf_le(b, off, 8);
    buf_le(b, size, 8);
    buf_le(b, link, 4);
    buf_le(b, info, 4);
    buf_le(b, align, 8);
    buf_le(b, entsize, 8);
}

/* zeros to the output file (gaps between the pieces) */
static int write_zeros(long fd, u64 n)
{
    static u8 zeros[4096];
    while (n) {
        long c = n > sizeof(zeros) ? (long)sizeof(zeros) : (long)n;
        if (aio_write(fd, zeros, c) != c) return -1;
        n -= (u64)c;
    }
    return 0;
}

static int write_all(long fd, const u8 *p, u64 n)
{
    while (n) {
        long c = n > (1 << 20) ? (1 << 20) : (long)n;
        long w = aio_write(fd, p, c);
        if (w <= 0) return -1;
        p += w;
        n -= (u64)w;
    }
    return 0;
}

void write_elf(const char *path)
{
    Buf file, tail;
    long fd;
    StrTab strt, shstr;
    Seg segs[16];
    int nseg = 0, i, k, nsh, firstglobal, ng;
    int *gorder;
    u64 pos, phoff = 64, shoff, symoff, stroff, shstroff, symsize;
    u32 *names;
    u32 n_symtab, n_strtab, n_shstrtab;
    GSym *entry;
    u64 entry_addr = 0;
    int phnum, stackflags, nfilesyms, filedone = 0;
    int *segof;
    u64 segend[16];
    IFile **forder;
    int nforder;

    xmemset(&file, 0, sizeof(file));
    xmemset(&tail, 0, sizeof(tail));
    xmemset(&strt, 0, sizeof(strt));
    xmemset(&shstr, 0, sizeof(shstr));
    nosyms = 0;

    /* section indexes */
    nsh = 1;
    for (i = 0; i < ld_nosecs; i++) {
        OSec *o = ld_osecs[i];
        if (!o->used) continue;
        o->index = nsh++;
    }

    /* segments: allocated sections in address order (as BFD maps them) */
    segof = (int *)xalloc(sizeof(int) * (u64)(ld_nosecs + 1));
    for (i = 0; i < ld_nosecs; i++) segof[i] = -1;
    for (i = 0; i < ld_nosecs; i++) {
        OSec *o = ld_osecs[i];
        Seg *g;
        int fl;
        if (!o->used || !(o->flags & SHF_ALLOC)) continue;
        if ((o->flags & SHF_TLS) && o->nobits) continue;    /* .tbss: only in PT_TLS */
        fl = 4 | ((o->flags & SHF_WRITE) ? 2 : 0) | ((o->flags & SHF_EXEC) ? 1 : 0);
        g = nseg ? &segs[nseg - 1] : 0;
        if (g) {
            u64 last_end = g->paddr + g->memsz;
            int newseg = 0;
            if (o->lma - o->vma != g->paddr - g->vaddr) newseg = 1;
            else if (align_up(last_end, 0x1000) < align_up(o->lma, 0x1000)) newseg = 1;
            else if (g->memsz > g->filesz && !o->nobits) newseg = 1;
            else if (!(g->flags & 2) && (fl & 2) && ((last_end - 1) & ~(u64)0xfff) != (o->lma & ~(u64)0xfff)) newseg = 1;
            else if (o->vma < g->vaddr + g->memsz) newseg = 1;
            if (!newseg) {
                g->memsz = o->vma + o->size - g->vaddr;
                if (!o->nobits) g->filesz = g->memsz;
                g->flags |= fl;
                segof[i] = nseg - 1;
                continue;
            }
        }
        if (nseg == 15) { ld_error("too many segments", "", ""); return; }
        segof[i] = nseg;
        segend[nseg] = 0;
        g = &segs[nseg++];
        g->vaddr = o->vma;
        g->paddr = o->lma;
        g->memsz = o->size;
        g->filesz = o->nobits ? 0 : o->size;
        g->align = 0x1000;
        g->flags = fl;
    }
    /* PT_GNU_STACK only when some input says how the stack should be */
    stackflags = 0;
    for (i = 0; i < ld_nfiles; i++) {
        IFile *f = ld_files[i];
        for (k = 1; k < f->nsecs; k++) {
            if (!f->secs[k].name || xstrcmp(f->secs[k].name, ".note.GNU-stack")) continue;
            stackflags |= 6;
            if (f->secs[k].flags & SHF_EXEC) stackflags |= 1;
        }
    }
    if (ld_stack_size) stackflags |= 6;
    tls_compute();
    phnum = nseg + (stackflags ? 1 : 0) + (tls_osec ? 1 : 0);

    /* file offsets: a segment's offset is congruent to its address */
    pos = 64 + (u64)phnum * 56;
    for (k = 0; k < nseg; k++) {
        Seg *g = &segs[k];
        if (ld_program && k == 0 && (g->vaddr & 0xfff) >= pos) {
            /* the first segment starts with the headers */
            u64 back = g->vaddr & 0xfff;
            g->off = 0;
            g->vaddr -= back;
            g->paddr -= back;
            g->memsz += back;
            g->filesz += back;
            pos = g->filesz;
            continue;
        }
        if (!g->filesz) {
            /* no file contents: GNU ld points it at the first offset that fits */
            g->off = g->vaddr & 0xfff;
            if (!g->off) g->off = 0x1000;
            continue;
        }
        g->off = congruent(pos, g->vaddr);
        pos = g->off + g->filesz;
    }
    /* section offsets: contents at their place in the segment; a bss
     * section just after the contents before it (GNU ld's choice), or,
     * in a segment of its own, at the first congruent offset past all
     * the contents */
    for (i = 0; i < ld_nosecs; i++) {
        OSec *o = ld_osecs[i];
        Seg *g;
        if (!o->used || !(o->flags & SHF_ALLOC) || segof[i] < 0) continue;
        g = &segs[segof[i]];
        if (!g->filesz) continue;
        if (!o->nobits) {
            o->fileoff = g->off + (o->vma - g->vaddr);
            segend[segof[i]] = o->fileoff + o->size;
        } else o->fileoff = segend[segof[i]] ? segend[segof[i]] : g->off + (o->vma - g->vaddr);
    }
    for (i = 0; i < ld_nosecs; i++) {
        OSec *o = ld_osecs[i];
        if (!o->used || !(o->flags & SHF_ALLOC) || o->nobits) continue;
        if (o->fileoff + o->size > pos) pos = o->fileoff + o->size;
    }
    for (i = 0; i < ld_nosecs; i++) {
        OSec *o = ld_osecs[i];
        if (!o->used || !(o->flags & SHF_ALLOC) || segof[i] < 0) continue;
        if (!segs[segof[i]].filesz) o->fileoff = congruent(pos, o->vma);
    }
    /* .tbss: where it would be in the segment its address falls in */
    for (i = 0; i < ld_nosecs; i++) {
        OSec *o = ld_osecs[i];
        if (!o->used || !(o->flags & SHF_ALLOC) || !(o->flags & SHF_TLS) || !o->nobits) continue;
        o->fileoff = congruent(pos, o->vma);
        for (k = 0; k < nseg; k++)
            if (segs[k].filesz && o->vma >= segs[k].vaddr && o->vma <= segs[k].vaddr + segs[k].memsz)
                o->fileoff = segs[k].off + (o->vma - segs[k].vaddr);
    }

    /* the symbol table: each file's name and locals, then the globals in
     * the order of GNU ld's hash table */
    add_osym(0, 0, 0, 0, 0, 0);
    nfilesyms = 0;
    /* files in the order their sections first appear in the output (as
     * BFD walks the link orders); a file with nothing linked has no
     * symbols in the output */
    forder = (IFile **)xalloc(sizeof(IFile *) * (u64)(ld_nfiles + 1));
    nforder = 0;
    for (i = 0; i < ld_nfiles; i++) ld_files[i]->linked = 0;
    for (i = 0; i < ld_nosecs; i++) {
        OSec *o = ld_osecs[i];
        if (!o->used) continue;
        for (k = 0; k < o->nin; k++) {
            ISec *in = o->in[k];
            if (in->excluded || in->discard || in->file->linked) continue;
            in->file->linked = 1;
            forder[nforder++] = in->file;
        }
    }
    for (i = 0; i < nforder; i++) {
        IFile *f = forder[i];
        int havefile = 0;
        for (k = 1; k < f->nsyms; k++) {
            LSym *s = &f->syms[k];
            int shndx;
            u64 v;
            if (s->bind != STB_LOCAL) continue;
            if (s->type == STT_SECTION) continue;
            if (s->type == STT_FILE) {
                add_osym(st_add(&strt, s->name), STT_FILE, 0, SHN_ABS, 0, 0);
                havefile = 1;
                nfilesyms++;
                continue;
            }
            if (!s->name[0]) continue;
            if (s->shndx == SHN_ABS) {
                shndx = SHN_ABS;
                v = s->value;
            } else {
                ISec *sec = s->sec;
                if (!placed(sec)) continue;
                if (sec->mg && local_label(s->name)) continue;
                if (sec->mg) {
                    ISec *r = sec;
                    u64 m = merge_offset(&r, s->value);
                    v = isec_addr(r) + m;
                    shndx = osec_index_of(r->out);
                } else {
                    v = isec_addr(sec) + s->value;
                    shndx = osec_index_of(sec->out);
                }
                if (s->type == STT_TLS && tls_osec) v -= tls_start;
            }
            if (!havefile) {
                /* like GNU ld: name the file the locals come from */
                add_osym(st_add(&strt, f->member ? f->member : asld_basename(f->name)), STT_FILE, 0, SHN_ABS, 0, 0);
                havefile = 1;
                nfilesyms++;
            }
            add_osym(st_add(&strt, s->name), (STB_LOCAL << 4) | s->type, s->other, shndx, v, s->size);
        }
    }
    /* hidden globals become locals (first), then the globals */
    gorder = global_order(&ng);
    firstglobal = -1;
    for (i = 0; i < 2 * ng; i++) {
        GSym *g = ld_gsyms[gorder[i % ng]];
        int shndx, bind = g->bind;
        u64 v = lsym_gaddr(g);
        if (i == ng) firstglobal = nosyms;
        if (!g->defined) continue;
        if ((i < ng) != (g->other == 1 || g->other == 2)) continue;
        if (i < ng) {
            bind = STB_LOCAL;
            if (!filedone && nfilesyms > 1) add_osym(0, STT_FILE, 0, SHN_ABS, 0, 0);
            filedone = 1;
        }
        if (g->defined == 2) shndx = g->abs ? SHN_ABS : script_osec_index(g->osec);
        else if (g->abs || !g->sec) shndx = SHN_ABS;
        else {
            ISec *r = g->sec;
            if (!placed(r)) continue;
            if (r->mg) merge_offset(&r, g->value);
            shndx = osec_index_of(r->out);
        }
        g->outidx = nosyms;
        if (g->type == STT_TLS && tls_osec) v -= tls_start;
        add_osym(st_add(&strt, g->name), (bind << 4) | g->type, g->other, shndx, v, g->size);
    }
    if (firstglobal < 0) firstglobal = nosyms;
    st_finish(&strt);

    /* the entry point */
    entry = gsym_find(ld_entry ? ld_entry : "_start");
    if (entry && entry->defined) entry_addr = lsym_gaddr(entry);
    else if (ld_entry && parse_u64(ld_entry, &entry_addr)) {
    } else {
        for (i = 0; i < ld_nosecs; i++)
            if (ld_osecs[i]->used && (ld_osecs[i]->flags & SHF_EXEC)) { entry_addr = ld_osecs[i]->vma; break; }
        out_str(2, "ld: warning: cannot find entry symbol ");
        out_str(2, ld_entry ? ld_entry : "_start");
        out_str(2, "; defaulting to the start of .text\n");
    }

    /* section names */
    names = (u32 *)xalloc(sizeof(u32) * (u64)(ld_nosecs + 1));
    n_symtab = st_add(&shstr, ".symtab");
    n_strtab = st_add(&shstr, ".strtab");
    n_shstrtab = st_add(&shstr, ".shstrtab");
    for (i = 0; i < ld_nosecs; i++) if (ld_osecs[i]->used) names[i] = st_add(&shstr, ld_osecs[i]->name);
    st_finish(&shstr);

    /* non-allocated output sections (the debug information) after the contents */
    for (i = 0; i < ld_nosecs; i++) {
        OSec *o = ld_osecs[i];
        if (!o->used || o->nobits || (o->flags & SHF_ALLOC)) continue;
        o->fileoff = align_up(pos, o->align);
        pos = o->fileoff + o->size;
    }
    symsize = (u64)nosyms * 24;
    symoff = align_up(pos, 8);
    stroff = symoff + symsize;
    shstroff = stroff + strt.out.len;
    shoff = align_up(shstroff + shstr.out.len, 8);

    /* the output in three pieces: `file' (the ELF and program headers), the
     * sections' contents straight from o->data, `tail' (symbol table, string
     * tables, section headers) -- so the image is never in memory twice */
    buf_byte(&file, 0x7f);
    buf_str(&file, "ELF");
    buf_byte(&file, 2);
    buf_byte(&file, 1);
    buf_byte(&file, 1);
    buf_zero(&file, 9);
    buf_le(&file, 2, 2);                 /* ET_EXEC */
    buf_le(&file, 62, 2);
    buf_le(&file, 1, 4);
    buf_le(&file, entry_addr, 8);
    buf_le(&file, phoff, 8);
    buf_le(&file, shoff, 8);
    buf_le(&file, 0, 4);
    buf_le(&file, 64, 2);
    buf_le(&file, 56, 2);
    buf_le(&file, (u64)phnum, 2);
    buf_le(&file, 64, 2);
    buf_le(&file, (u64)(nsh + 3), 2);
    buf_le(&file, (u64)(nsh + 2), 2);
    for (k = 0; k < nseg; k++) {
        Seg *g = &segs[k];
        buf_le(&file, 1, 4);
        buf_le(&file, (u64)g->flags, 4);
        buf_le(&file, g->off, 8);
        buf_le(&file, g->vaddr, 8);
        buf_le(&file, g->paddr, 8);
        buf_le(&file, g->filesz, 8);
        buf_le(&file, g->memsz, 8);
        buf_le(&file, g->align, 8);
    }
    if (tls_osec) {
        buf_le(&file, 7, 4);                 /* PT_TLS */
        buf_le(&file, 4, 4);
        buf_le(&file, tls_osec->fileoff, 8);
        buf_le(&file, tls_start, 8);
        buf_le(&file, tls_osec->lma, 8);
        buf_le(&file, tls_filesz, 8);
        buf_le(&file, tls_end - tls_start, 8);
        buf_le(&file, tls_falign, 8);
    }
    if (stackflags) {
        buf_le(&file, 0x6474e551, 4);
        buf_le(&file, (u64)stackflags, 4);
        buf_zero(&file, 32);
        buf_le(&file, ld_stack_size, 8);        /* p_memsz: -z stack-size, else 0 */
        buf_le(&file, 16, 8);
    }
    pos = file.len;
    for (i = 0; i < ld_nosecs; i++) {
        OSec *o = ld_osecs[i];
        if (!o->used || o->nobits || !o->size) continue;
        if (pos > o->fileoff) { ld_error("internal: overlapping file contents in ", o->name, ""); return; }
        pos = o->fileoff + o->size;
    }
    if (pos < symoff) pos = symoff;
    for (i = 0; i < nosyms; i++) {
        OutSym *o = &osyms[i];
        put_sym(&tail, st_off(&strt, o->name), o->info, o->other, o->shndx, o->value, o->size);
    }
    buf_put(&tail, strt.out.p, strt.out.len);
    buf_put(&tail, shstr.out.p, shstr.out.len);
    if (pos + tail.len < shoff) buf_zero(&tail, shoff - (pos + tail.len));
    /* section headers */
    buf_zero(&tail, 64);
    for (i = 0; i < ld_nosecs; i++) {
        OSec *o = ld_osecs[i];
        if (!o->used) continue;
        put_shdr(&tail, st_off(&shstr, names[i]), o->nobits ? SHT_NOBITS : SHT_PROGBITS, o->flags,
                 (o->flags & SHF_ALLOC) ? o->vma : 0, o->fileoff, o->size, 0, 0, o->align, 0);
    }
    put_shdr(&tail, st_off(&shstr, n_symtab), SHT_SYMTAB, 0, 0, symoff, symsize, (u32)(nsh + 1), (u32)firstglobal, 8, 24);
    put_shdr(&tail, st_off(&shstr, n_strtab), SHT_STRTAB, 0, 0, stroff, strt.out.len, 0, 0, 1, 0);
    put_shdr(&tail, st_off(&shstr, n_shstrtab), SHT_STRTAB, 0, 0, shstroff, shstr.out.len, 0, 0, 1, 0);
    if (ld_errors) return;

    fd = aio_open(path, 2);
    if (fd < 0) { ld_error("cannot write `", path, "'"); return; }
    pos = file.len;
    if (write_all(fd, file.p, file.len) != 0) goto bad;
    for (i = 0; i < ld_nosecs; i++) {
        OSec *o = ld_osecs[i];
        if (!o->used || o->nobits || !o->size) continue;
        if (write_zeros(fd, o->fileoff - pos) != 0 || write_all(fd, o->data, o->size) != 0) goto bad;
        pos = o->fileoff + o->size;
    }
    if (pos < symoff) { if (write_zeros(fd, symoff - pos) != 0) goto bad; pos = symoff; }
    if (write_all(fd, tail.p, tail.len) != 0) goto bad;
    if (aio_close(fd) < 0) { ld_error("cannot write `", path, "'"); return; }
    return;
bad:
    aio_close(fd);
    ld_error("cannot write `", path, "'");
}

/* ------------------------------------------------------------------ */
/* the flat binary: the loadable sections from the lowest load address */
void write_binary(const char *path)
{
    u64 lo = 0, hi = 0;
    int i, any = 0;
    u8 *img;
    for (i = 0; i < ld_nosecs; i++) {
        OSec *o = ld_osecs[i];
        if (!o->used || o->nobits || !(o->flags & SHF_ALLOC) || !o->size) continue;
        if (!any || o->lma < lo) lo = o->lma;
        if (!any || o->lma + o->size > hi) hi = o->lma + o->size;
        any = 1;
    }
    if (!any) { write_file_exec(path, "", 0); return; }
    if (hi - lo > ((u64)1 << 32)) { ld_error("the binary would be over 4 GiB", "", ""); return; }
    img = (u8 *)xalloc(hi - lo);
    for (i = 0; i < ld_nosecs; i++) {
        OSec *o = ld_osecs[i];
        if (!o->used || o->nobits || !(o->flags & SHF_ALLOC) || !o->size) continue;
        xmemcpy(img + (o->lma - lo), o->data, o->size);
    }
    if (write_file_exec(path, img, hi - lo) != 0) ld_error("cannot write `", path, "'");
}
