/* kgdb_elf.c -- a symbol file of the running core for gdb, made from /proc/ksyms (kgdb.h).  gdb gets it as
 * /kgdb/core.elf when it has no kernel.elf of this build (qXfer:exec-file, vFile), and `dv-kgdb symfile` writes it.
 * Only symbols: .text and .data hold no bytes (SHT_NOBITS), so gdb reads the code from the kernel itself.
 *
 * /proc/ksyms: "ADDRESS SIZE KIND KEY" a line; KIND 1 function, 2 data, +4 a static (its KEY "file.c:name"),
 * +8 a key several have. */
#include "kgdb.h"

struct esym { uint64_t addr; uint32_t size; int kind; const char *name; };

static void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { put16(p, v); put16(p + 2, v >> 16); }
static void put64(uint8_t *p, uint64_t v) { put32(p, (uint32_t)v); put32(p + 4, (uint32_t)(v >> 32)); }

static void shdr(uint8_t *p, uint32_t name, uint32_t type, uint64_t flags, uint64_t addr, uint64_t off, uint64_t size,
                 uint32_t link, uint32_t info, uint64_t align, uint64_t entsize)
{
    put32(p, name); put32(p + 4, type); put64(p + 8, flags); put64(p + 16, addr); put64(p + 24, off);
    put64(p + 32, size); put32(p + 40, link); put32(p + 44, info); put64(p + 48, align); put64(p + 56, entsize);
}

uint8_t *kg_core_elf(const char *ksyms, size_t *len)
{
    /* count, then take the lines apart (a copy: the names stay in it) */
    size_t tl = strlen(ksyms);
    char *t = kmalloc(tl + 1);
    if (!t) return 0;
    memcpy(t, ksyms, tl + 1);
    int max = 1;
    for (size_t i = 0; i < tl; i++) max += t[i] == '\n';
    struct esym *s = kmalloc(sizeof *s * (size_t)max);
    if (!s) { kmfree(t); return 0; }
    int n = 0;
    uint64_t tlo = ~0ull, thi = 0, dlo = ~0ull, dhi = 0;
    size_t strsz = 1;
    for (char *l = t; *l;) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        char *p = l, *q;
        uint64_t a = kstrtoull(p, &q, 16);
        uint32_t sz = (uint32_t)kstrtoull(q, &q, 16);
        int kind = (int)kstrtol(q, &q, 10);
        while (*q == ' ') q++;
        if (*q && (kind & 3)) {
            char *c = strchr(q, ':');                 /* "file.c:name": gdb knows it as name */
            if (c && (kind & 4)) q = c + 1;
            s[n].addr = a;
            s[n].size = sz;
            s[n].kind = kind;
            s[n].name = q;
            strsz += strlen(q) + 1;
            uint64_t end = a + (sz ? sz : 1);
            if (kind & 1) { if (a < tlo) tlo = a; if (end > thi) thi = end; }
            else { if (a < dlo) dlo = a; if (end > dhi) dhi = end; }
            n++;
        }
        if (!e) break;
        l = e + 1;
    }
    if (tlo == ~0ull) tlo = thi = 0x100000;
    if (dlo == ~0ull) dlo = dhi = thi;
    /* the file: header, .symtab, .strtab, .shstrtab, then the section headers */
    static const char shs[] = "\0.text\0.data\0.symtab\0.strtab\0.shstrtab";
    enum { N_TEXT = 1, N_DATA = 7, N_SYMTAB = 13, N_STRTAB = 21, N_SHSTRTAB = 29 };
    size_t symoff = 64, symsz = (size_t)(n + 1) * 24;
    size_t stroff = symoff + symsz, shsoff = stroff + strsz, shoff = (shsoff + sizeof shs + 7) & ~(size_t)7;
    size_t total = shoff + 6 * 64;
    uint8_t *f = kzalloc(total);
    if (!f) { kmfree(s); kmfree(t); return 0; }
    memcpy(f, "\177ELF", 4);
    f[4] = 2; f[5] = 1; f[6] = 1;                      /* 64-bit, little-endian, version 1 */
    put16(f + 16, 2);                                   /* ET_EXEC */
    put16(f + 18, 62);                                  /* EM_X86_64 */
    put32(f + 20, 1);
    put64(f + 24, tlo);
    put64(f + 40, shoff);
    put16(f + 52, 64);
    put16(f + 58, 64);
    put16(f + 60, 6);
    put16(f + 62, 5);
    /* symbols: the statics first (ELF wants the locals before the globals) */
    char *str = (char *)f + stroff;
    size_t sp = 1;
    int k = 1, nlocal;
    for (int pass = 0; pass < 2; pass++) {
        if (pass == 1) nlocal = k;
        for (int i = 0; i < n; i++) {
            int local = (s[i].kind & 4) != 0;
            if (local != (pass == 0)) continue;
            uint8_t *y = f + symoff + 24 * (size_t)k++;
            size_t nl = strlen(s[i].name);
            memcpy(str + sp, s[i].name, nl + 1);
            put32(y, (uint32_t)sp);
            sp += nl + 1;
            y[4] = (uint8_t)((local ? 0 : 1) << 4 | ((s[i].kind & 1) ? 2 : 1));   /* STB_LOCAL/GLOBAL, STT_FUNC/OBJECT */
            put16(y + 6, (s[i].kind & 1) ? 1 : 2);
            put64(y + 8, s[i].addr);
            put64(y + 16, s[i].size);
        }
    }
    memcpy(f + shsoff, shs, sizeof shs);
    uint8_t *h = f + shoff;
    shdr(h + 64, N_TEXT, 8, 6, tlo, 64, thi - tlo, 0, 0, 16, 0);                       /* NOBITS, ALLOC|EXEC */
    shdr(h + 128, N_DATA, 8, 3, dlo, 64, dhi - dlo, 0, 0, 16, 0);                      /* NOBITS, WRITE|ALLOC */
    shdr(h + 192, N_SYMTAB, 2, 0, 0, symoff, symsz, 4, (uint32_t)nlocal, 8, 24);
    shdr(h + 256, N_STRTAB, 3, 0, 0, stroff, strsz, 0, 0, 1, 0);
    shdr(h + 320, N_SHSTRTAB, 3, 0, 0, shsoff, sizeof shs, 0, 0, 1, 0);
    kmfree(s);
    kmfree(t);
    *len = total;
    return f;
}
