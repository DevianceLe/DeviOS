/* as_out.c -- the assembler's output: a flat binary (-f bin) or an ELF64
 * relocatable object laid out exactly as nasm 3.02 writes it (-f elf64):
 *
 *   ELF header, the section header table at offset 64, then the contents
 *   in section header order, each started on a 16-byte boundary:
 *   NULL, the program's sections (in the order they were first named),
 *   .shstrtab, .symtab, .strtab, .rela<sec> for each section with
 *   relocations.  Symbols: null, FILE, one SECTION symbol per section,
 *   the local symbols (labels and equ's) in definition order, then the
 *   globals and externals.  A relocation against a symbol defined in this
 *   file points at its section symbol plus the offset. */
#include "as.h"

void sec_add_reloc(Section *s, u64 off, int type, Sym *sym, int sec, i64 addend)
{
    Reloc *r;
    if (s->nrelocs == s->caprelocs) {
        int nc = s->caprelocs ? s->caprelocs * 2 : 64;
        s->relocs = (Reloc *)xgrow(s->relocs, sizeof(Reloc) * (u64)s->caprelocs, sizeof(Reloc) * (u64)nc);
        s->caprelocs = nc;
    }
    r = &s->relocs[s->nrelocs++];
    r->offset = off;
    r->type = type;
    r->sym = sym;
    r->sec = sec;
    r->addend = addend;
    r->symidx = 0;
}

void out_bin(const char *path, u64 org)
{
    Buf b;
    int i;
    (void)org;
    xmemset(&b, 0, sizeof(b));
    for (i = 0; i < as_nsecs; i++) {
        Section *s = as_secs[i];
        if (s->nobits) continue;
        buf_put(&b, s->data.p, s->data.len);
    }
    if (write_file(path, b.p, b.len) != 0) as_fatal("unable to write `", path, "'");
}

/* ------------------------------------------------------------------ */
static void put_shdr(Buf *b, u32 name, u32 type, u64 flags, u64 off, u64 size, u32 link, u32 info, u64 align,
                     u64 entsize)
{
    buf_le(b, name, 4);
    buf_le(b, type, 4);
    buf_le(b, flags, 8);
    buf_le(b, 0, 8);
    buf_le(b, off, 8);
    buf_le(b, size, 8);
    buf_le(b, link, 4);
    buf_le(b, info, 4);
    buf_le(b, align, 8);
    buf_le(b, entsize, 8);
}

static void put_sym(Buf *b, u32 name, int info, int shndx, u64 value, u64 size)
{
    buf_le(b, name, 4);
    buf_byte(b, info);
    buf_byte(b, 0);
    buf_le(b, (u64)shndx, 2);
    buf_le(b, value, 8);
    buf_le(b, size, 8);
}

static int sym_emitted(Sym *s)
{
    if (s->kind == SYM_LABEL) return 1;
    if (s->kind == SYM_EQU && s->defpass) return 1;
    if (s->kind == SYM_EXTERN) return s->referenced;   /* nasm leaves out unused externs */
    return 0;
}

static const char *base_name(const char *p)
{
    return p;
}

void out_elf64(const char *path, const char *srcname)
{
    Buf shstr, strt, symt, file;
    u32 *secname;
    u32 n_shstrtab, n_symtab, n_strtab, *n_rela;
    int i, nrel = 0, shnum, idx_shstr, idx_sym, idx_str, firstglobal, nsyms;
    u64 pos, *offs;
    Buf *rela;
    int *relsec;

    xmemset(&shstr, 0, sizeof(shstr));
    xmemset(&strt, 0, sizeof(strt));
    xmemset(&symt, 0, sizeof(symt));
    xmemset(&file, 0, sizeof(file));
    for (i = 0; i < as_nsecs; i++) {
        as_secs[i]->index = i + 1;
        if (as_secs[i]->nrelocs) nrel++;
    }
    idx_shstr = as_nsecs + 1;
    idx_sym = as_nsecs + 2;
    idx_str = as_nsecs + 3;
    shnum = as_nsecs + 4 + nrel;

    /* section names */
    secname = (u32 *)xalloc(sizeof(u32) * (u64)(as_nsecs + 1));
    n_rela = (u32 *)xalloc(sizeof(u32) * (u64)(nrel + 1));
    relsec = (int *)xalloc(sizeof(int) * (u64)(nrel + 1));
    buf_byte(&shstr, 0);
    for (i = 0; i < as_nsecs; i++) {
        secname[i] = (u32)shstr.len;
        buf_str(&shstr, as_secs[i]->name);
        buf_byte(&shstr, 0);
    }
    n_shstrtab = (u32)shstr.len;
    buf_str(&shstr, ".shstrtab");
    buf_byte(&shstr, 0);
    n_symtab = (u32)shstr.len;
    buf_str(&shstr, ".symtab");
    buf_byte(&shstr, 0);
    n_strtab = (u32)shstr.len;
    buf_str(&shstr, ".strtab");
    buf_byte(&shstr, 0);
    nrel = 0;
    for (i = 0; i < as_nsecs; i++) {
        if (!as_secs[i]->nrelocs) continue;
        n_rela[nrel] = (u32)shstr.len;
        relsec[nrel] = i;
        buf_str(&shstr, ".rela");
        buf_str(&shstr, as_secs[i]->name);
        buf_byte(&shstr, 0);
        nrel++;
    }

    /* the string table, in definition order */
    buf_byte(&strt, 0);
    buf_str(&strt, base_name(srcname));
    buf_byte(&strt, 0);
    for (i = 0; i < as_nsymorder; i++) {
        Sym *s = as_symorder[i];
        if (!sym_emitted(s)) continue;
        s->strofs = (u32)strt.len;
        buf_str(&strt, s->name);
        buf_byte(&strt, 0);
    }

    /* the symbol table */
    put_sym(&symt, 0, 0, 0, 0, 0);
    put_sym(&symt, 1, 4, 0xfff1, 0, 0);
    nsyms = 2;
    for (i = 0; i < as_nsecs; i++) {
        put_sym(&symt, 0, 3, i + 1, 0, 0);
        nsyms++;
    }
    for (i = 0; i < as_nsymorder; i++) {
        Sym *s = as_symorder[i];
        if (!sym_emitted(s) || s->global || s->kind == SYM_EXTERN) continue;
        if (s->kind == SYM_LABEL) put_sym(&symt, s->strofs, s->elftype, s->seg + 1, (u64)s->off, s->elfsize);
        else if (s->val.scoef && s->val.seg >= 0)
            put_sym(&symt, s->strofs, s->elftype, s->val.seg + 1, (u64)s->val.off, s->elfsize);
        else put_sym(&symt, s->strofs, s->elftype, 0xfff1, (u64)s->val.off, s->elfsize);
        s->symidx = nsyms++;
    }
    firstglobal = nsyms;
    for (i = 0; i < as_nsymorder; i++) {
        Sym *s = as_symorder[i];
        int info;
        if (!sym_emitted(s) || !(s->global || s->kind == SYM_EXTERN)) continue;
        info = 0x10 | s->elftype;
        if (s->kind == SYM_EXTERN) put_sym(&symt, s->strofs, info, 0, 0, 0);
        else if (s->kind == SYM_LABEL) put_sym(&symt, s->strofs, info, s->seg + 1, (u64)s->off, s->elfsize);
        else if (s->val.scoef && s->val.seg >= 0)
            put_sym(&symt, s->strofs, info, s->val.seg + 1, (u64)s->val.off, s->elfsize);
        else put_sym(&symt, s->strofs, info, 0xfff1, (u64)s->val.off, s->elfsize);
        s->symidx = nsyms++;
    }

    /* the relocation sections */
    rela = (Buf *)xalloc(sizeof(Buf) * (u64)(nrel + 1));
    for (i = 0; i < nrel; i++) {
        Section *s = as_secs[relsec[i]];
        int k;
        for (k = 0; k < s->nrelocs; k++) {
            Reloc *r = &s->relocs[k];
            u64 sym = r->sym ? (u64)r->sym->symidx : (u64)(r->sec + 2);
            buf_le(&rela[i], r->offset, 8);
            buf_le(&rela[i], (sym << 32) | (u64)r->type, 8);
            buf_le(&rela[i], (u64)r->addend, 8);
        }
    }

    /* the layout */
    offs = (u64 *)xalloc(sizeof(u64) * (u64)(shnum + 1));
    pos = 64 + (u64)shnum * 64;
    for (i = 1; i < shnum; i++) {
        u64 size;
        int nob = 0;
        pos = (pos + 15) & ~(u64)15;
        offs[i] = pos;
        if (i <= as_nsecs) { size = as_secs[i - 1]->data.len; nob = as_secs[i - 1]->nobits; }
        else if (i == idx_shstr) size = shstr.len;
        else if (i == idx_sym) size = symt.len;
        else if (i == idx_str) size = strt.len;
        else size = rela[i - idx_str - 1].len;
        if (!nob) pos += size;
    }
    pos = (pos + 15) & ~(u64)15;

    /* ELF header */
    buf_byte(&file, 0x7f);
    buf_str(&file, "ELF");
    buf_byte(&file, 2);
    buf_byte(&file, 1);
    buf_byte(&file, 1);
    buf_zero(&file, 9);
    buf_le(&file, 1, 2);          /* ET_REL */
    buf_le(&file, 62, 2);         /* EM_X86_64 */
    buf_le(&file, 1, 4);
    buf_le(&file, 0, 8);
    buf_le(&file, 0, 8);
    buf_le(&file, 64, 8);
    buf_le(&file, 0, 4);
    buf_le(&file, 64, 2);
    buf_le(&file, 0, 2);
    buf_le(&file, 0, 2);
    buf_le(&file, 64, 2);
    buf_le(&file, (u64)shnum, 2);
    buf_le(&file, (u64)idx_shstr, 2);

    /* section headers */
    put_shdr(&file, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    for (i = 0; i < as_nsecs; i++) {
        Section *s = as_secs[i];
        u64 fl = 0;
        if (s->write) fl |= 1;
        if (s->alloc) fl |= 2;
        if (s->exec) fl |= 4;
        if (s->tls) fl |= 0x400;
        put_shdr(&file, secname[i], s->nobits ? 8 : 1, fl, offs[i + 1], s->nobits ? s->size : s->data.len, 0, 0,
                 s->align, 0);
    }
    put_shdr(&file, n_shstrtab, 3, 0, offs[idx_shstr], shstr.len, 0, 0, 1, 0);
    put_shdr(&file, n_symtab, 2, 0, offs[idx_sym], symt.len, (u32)idx_str, (u32)firstglobal, 8, 24);
    put_shdr(&file, n_strtab, 3, 0, offs[idx_str], strt.len, 0, 0, 1, 0);
    for (i = 0; i < nrel; i++)
        put_shdr(&file, n_rela[i], 4, 0, offs[idx_str + 1 + i], rela[i].len, (u32)idx_sym, (u32)(relsec[i] + 1), 8, 24);

    /* contents */
    for (i = 1; i < shnum; i++) {
        const u8 *p;
        u64 n;
        if (i <= as_nsecs) {
            if (as_secs[i - 1]->nobits) continue;
            p = as_secs[i - 1]->data.p;
            n = as_secs[i - 1]->data.len;
        } else if (i == idx_shstr) { p = shstr.p; n = shstr.len; }
        else if (i == idx_sym) { p = symt.p; n = symt.len; }
        else if (i == idx_str) { p = strt.p; n = strt.len; }
        else { p = rela[i - idx_str - 1].p; n = rela[i - idx_str - 1].len; }
        if (file.len < offs[i]) buf_zero(&file, offs[i] - file.len);
        buf_put(&file, p, n);
    }
    if (file.len < pos) buf_zero(&file, pos - file.len);
    if (write_file(path, file.p, file.len) != 0) as_fatal("unable to write `", path, "'");
}
