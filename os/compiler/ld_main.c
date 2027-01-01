/* ld_main.c -- the linker's driver: the command line, reading objects and
 * archives, the global symbol table and the steps of a link.
 *
 *   ld -T SCRIPT [-m elf_x86_64] [--oformat binary] [-e ENTRY] OBJS... -o OUT
 *   ld -static [-e _start] [-L DIR]... INPUTS... -o OUT
 *
 * Inputs are loaded in command-line order and their symbols resolved as
 * they come (GNU ld's order); an archive is scanned where it stands and
 * gives the members that define symbols still undefined, a group is
 * rescanned until it gives nothing more.
 *
 * Without -T the built-in script lays a Linux program out at 0x400000:
 * the ELF header, .init, .text, .fini and .rodata in one read/execute
 * segment; .tdata/.tbss (the TLS template, PT_TLS), the init/fini arrays,
 * .data.rel.ro, .got, .data and .bss in a read/write one on the next page.
 * The symbols GNU ld provides (__init_array_start, _end, __bss_start,
 * etext, __ehdr_start...) are defined when something refers to them. */
#include "ld.h"

IFile **ld_files;
int     ld_nfiles;
static int capfiles;
OSec  **ld_osecs;
int     ld_nosecs;
static int caposecs;
GSym  **ld_gsyms;
int     ld_ngsyms;
static int capgsyms;
int     ld_errors;
const char *ld_entry;
u64 ld_stack_size;
int     ld_program;          /* no script: a Linux program */
static Map gmap;

/* .eh_frame is kept only for a program that asks for __eh_frame_start: that is the C++ runtime's
 * unwinder (compiler/cxxrt/unwind.c).  Everybody else gets the file as before (script_assign_sections) */
static const char default_script[] =
    "ENTRY(_start)\n"
    "SECTIONS\n"
    "{\n"
    "  PROVIDE(__executable_start = 0x400000);\n"
    "  PROVIDE_HIDDEN(__ehdr_start = 0x400000);\n"
    "  . = 0x400000 + SIZEOF_HEADERS;\n"
    "  .init : { KEEP(*(SORT_NONE(.init))) }\n"
    "  .text : { *(.text.unlikely .text.unlikely.*) *(.text.exit .text.exit.*) *(.text.startup .text.startup.*)\n"
    "            *(.text.hot .text.hot.*) *(.text .text.*) }\n"
    "  .fini : { KEEP(*(SORT_NONE(.fini))) }\n"
    "  PROVIDE(__etext = .);\n"
    "  PROVIDE(_etext = .);\n"
    "  PROVIDE(etext = .);\n"
    "  .rodata : { *(.rodata .rodata.*) }\n"
    "  .eh_frame : { PROVIDE_HIDDEN(__eh_frame_start = .); KEEP(*(.eh_frame)) PROVIDE_HIDDEN(__eh_frame_end = .); }\n"
    "  .gcc_except_table : { *(.gcc_except_table .gcc_except_table.*) }\n"
    "  . = ALIGN(0x1000) + (. & 0xfff);\n"
    "  .tdata : { *(.tdata .tdata.*) }\n"
    "  .tbss : { *(.tbss .tbss.*) *(.tcommon) }\n"
    "  .preinit_array : { PROVIDE_HIDDEN(__preinit_array_start = .); KEEP(*(.preinit_array))\n"
    "                     PROVIDE_HIDDEN(__preinit_array_end = .); }\n"
    "  .init_array : { PROVIDE_HIDDEN(__init_array_start = .); KEEP(*(SORT_BY_INIT_PRIORITY(.init_array.*)))\n"
    "                  KEEP(*(.init_array)) PROVIDE_HIDDEN(__init_array_end = .); }\n"
    "  .fini_array : { PROVIDE_HIDDEN(__fini_array_start = .); KEEP(*(SORT_BY_INIT_PRIORITY(.fini_array.*)))\n"
    "                  KEEP(*(.fini_array)) PROVIDE_HIDDEN(__fini_array_end = .); }\n"
    "  .data.rel.ro : { *(.data.rel.ro.local .data.rel.ro.local.*) *(.data.rel.ro .data.rel.ro.*) }\n"
    "  .got : { *(.got) }\n"
    "  .data : { *(.data .data.*) }\n"
    "  PROVIDE(_edata = .);\n"
    "  PROVIDE(edata = .);\n"
    "  . = .;\n"
    "  PROVIDE(__bss_start = .);\n"
    "  .bss : { *(.bss .bss.*) *(COMMON) }\n"
    "  PROVIDE(_end = .);\n"
    "  PROVIDE(end = .);\n"
    "  /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame) *(.eh_frame_hdr) }\n"
    "}\n";

void ld_error(const char *a, const char *b, const char *c)
{
    ld_errors++;
    out_str(2, "ld: ");
    out_str(2, a);
    out_str(2, b);
    out_str(2, c);
    out_str(2, "\n");
}

/* ------------------------------------------------------------------ */
/* globals */
GSym *gsym_find(const char *name)
{
    return (GSym *)map_get(&gmap, name, xstrlen(name));
}

GSym *gsym_get(const char *name)
{
    GSym *g = gsym_find(name);
    if (g) return g;
    g = (GSym *)xalloc(sizeof(GSym));
    g->name = xstrdup(name);
    g->outidx = -1;
    if (ld_ngsyms == capgsyms) {
        int nc = capgsyms ? capgsyms * 2 : 1024;
        ld_gsyms = (GSym **)xgrow(ld_gsyms, sizeof(GSym *) * (u64)capgsyms, sizeof(GSym *) * (u64)nc);
        capgsyms = nc;
    }
    g->order = ld_ngsyms;
    ld_gsyms[ld_ngsyms++] = g;
    map_put(&gmap, name, xstrlen(name), g);
    return g;
}

OSec *osec_new(const char *name)
{
    OSec *o = (OSec *)xalloc(sizeof(OSec));
    o->name = xstrdup(name);
    o->align = 1;
    if (ld_nosecs == caposecs) {
        int nc = caposecs ? caposecs * 2 : 16;
        ld_osecs = (OSec **)xgrow(ld_osecs, sizeof(OSec *) * (u64)caposecs, sizeof(OSec *) * (u64)nc);
        caposecs = nc;
    }
    ld_osecs[ld_nosecs++] = o;
    return o;
}

void osec_add(OSec *o, ISec *s)
{
    if (o->nin == o->capin) {
        int nc = o->capin ? o->capin * 2 : 16;
        o->in = (ISec **)xgrow(o->in, sizeof(ISec *) * (u64)o->capin, sizeof(ISec *) * (u64)nc);
        o->capin = nc;
    }
    o->in[o->nin++] = s;
    s->out = o;
}

/* shell-style patterns: * ? [abc] [a-z] [!x] */
int glob_match(const char *p, const char *s)
{
    while (*p) {
        if (*p == '*') {
            p++;
            if (!*p) return 1;
            while (*s) {
                if (glob_match(p, s)) return 1;
                s++;
            }
            return glob_match(p, s);
        }
        if (!*s) return 0;
        if (*p == '?') { p++; s++; continue; }
        if (*p == '[') {
            const char *q = p + 1;
            int neg = 0, ok = 0;
            if (*q == '!' || *q == '^') { neg = 1; q++; }
            while (*q && *q != ']') {
                if (q[1] == '-' && q[2] && q[2] != ']') {
                    if ((u8)*s >= (u8)q[0] && (u8)*s <= (u8)q[2]) ok = 1;
                    q += 3;
                } else {
                    if (*q == *s) ok = 1;
                    q++;
                }
            }
            if (*q != ']') return *p == *s && glob_match(p + 1, s + 1);
            if (ok == neg) return 0;
            p = q + 1;
            s++;
            continue;
        }
        if (*p != *s) return 0;
        p++;
        s++;
    }
    return *s == 0;
}

/* ------------------------------------------------------------------ */
/* reading an object */
static u64 rd(const u8 *p, int n)
{
    return get_le(p, n);
}

static void bad_file(IFile *f, const char *why)
{
    ld_error(f->name, ": ", why);
}

static Map comdat_map;       /* COMDAT group signatures already kept */

/* COMDAT groups (SHT_GROUP with GRP_COMDAT): the first group of a
 * signature is kept, the sections of a later one are discarded */
static void read_groups(IFile *f, const u8 *sh, u64 shnum)
{
    u64 i, k;
    const u8 *d = f->data;
    for (i = 1; i < shnum; i++) {
        const u8 *h = sh + i * 64;
        u64 off, size, link, info, symoff, strndx;
        const u8 *g;
        const char *sig;
        if (rd(h + 4, 4) != SHT_GROUP) continue;
        off = rd(h + 24, 8);
        size = rd(h + 32, 8);
        link = rd(h + 40, 4);
        info = rd(h + 44, 4);
        if (off + size > f->len || size < 4 || link >= shnum) continue;
        g = d + off;
        if (!(rd(g, 4) & 1)) continue;
        /* the signature: the name of symbol info of the group's symtab */
        symoff = rd(sh + link * 64 + 24, 8) + info * 24;
        strndx = rd(sh + link * 64 + 40, 4);
        if (symoff + 24 > f->len || strndx >= shnum) continue;
        sig = (const char *)d + rd(sh + strndx * 64 + 24, 8) + rd(d + symoff, 4);
        if (!map_get(&comdat_map, sig, xstrlen(sig))) {
            map_put(&comdat_map, sig, xstrlen(sig), f);
            continue;
        }
        for (k = 4; k + 4 <= size; k += 4) {
            u64 m = rd(g + k, 4);
            if (m > 0 && m < shnum) f->secs[m].discard = 1;
        }
    }
}

static void read_object(IFile *f)
{
    const u8 *d = f->data;
    u64 shoff, i, shnum, shentsize, shstrndx, symidx = 0;
    const u8 *sh;
    const char *shstr;
    int groups = 0;
    if (f->len < 64 || d[0] != 0x7f || d[1] != 'E' || d[2] != 'L' || d[3] != 'F') { bad_file(f, "not an ELF file"); return; }
    if (d[4] != 2 || d[5] != 1) { bad_file(f, "not a 64-bit little-endian ELF file"); return; }
    if (rd(d + 16, 2) != 1) { bad_file(f, "not a relocatable object"); return; }
    if (rd(d + 18, 2) != 62) { bad_file(f, "not an x86-64 object"); return; }
    shoff = rd(d + 40, 8);
    shentsize = rd(d + 58, 2);
    shnum = rd(d + 60, 2);
    shstrndx = rd(d + 62, 2);
    if (shentsize != 64 || shoff + shnum * 64 > f->len) { bad_file(f, "bad section headers"); return; }
    sh = d + shoff;
    shstr = (const char *)d + rd(sh + shstrndx * 64 + 24, 8);
    f->nsecs = (int)shnum;
    f->secs = (ISec *)xalloc(sizeof(ISec) * shnum);
    for (i = 0; i < shnum; i++) {
        const u8 *h = sh + i * 64;
        ISec *s = &f->secs[i];
        u64 off = rd(h + 24, 8);
        s->file = f;
        s->idx = (int)i;
        s->name = (char *)shstr + rd(h, 4);
        s->type = (u32)rd(h + 4, 4);
        s->flags = rd(h + 8, 8);
        s->size = rd(h + 32, 8);
        s->rawsize = s->size;
        s->align = rd(h + 48, 8);
        if (s->align == 0) s->align = 1;
        s->entsize = rd(h + 56, 8);
        if (s->type != SHT_NOBITS && s->size) {
            if (off + s->size > f->len) { bad_file(f, "section past the end of the file"); return; }
            s->data = (u8 *)d + off;
        }
        if (s->type == SHT_SYMTAB) symidx = i;
        if (s->type == SHT_GROUP) groups = 1;
    }
    if (groups) read_groups(f, sh, shnum);
    /* relocations */
    for (i = 0; i < shnum; i++) {
        const u8 *h = sh + i * 64;
        if (rd(h + 4, 4) == SHT_RELA) {
            u64 target = rd(h + 44, 4);
            if (target < shnum) {
                f->secs[target].rela = (u8 *)d + rd(h + 24, 8);
                f->secs[target].nrela = rd(h + 32, 8) / 24;
            }
        } else if (rd(h + 4, 4) == 9) {
            bad_file(f, "REL relocations are not supported");
        }
    }
    /* symbols */
    if (symidx) {
        const u8 *h = sh + symidx * 64;
        const u8 *sy = d + rd(h + 24, 8);
        u64 n = rd(h + 32, 8) / 24, link = rd(h + 40, 4);
        const char *str = (const char *)d + rd(sh + link * 64 + 24, 8);
        f->nsyms = (int)n;
        f->firstglobal = (int)rd(h + 44, 4);
        f->syms = (LSym *)xalloc(sizeof(LSym) * (n ? n : 1));
        for (i = 0; i < n; i++) {
            const u8 *e = sy + i * 24;
            LSym *s = &f->syms[i];
            int info = e[4];
            s->name = (char *)str + rd(e, 4);
            s->bind = info >> 4;
            s->type = info & 15;
            s->other = e[5];
            s->shndx = (int)rd(e + 6, 2);
            s->value = rd(e + 8, 8);
            s->size = rd(e + 16, 8);
            if (s->shndx > 0 && s->shndx < (int)shnum) s->sec = &f->secs[s->shndx];
            if (s->type == STT_FILE && !f->filesym) f->filesym = s->name;
        }
    }
}

static void file_append(IFile *f)
{
    if (ld_nfiles == capfiles) {
        int nc = capfiles ? capfiles * 2 : 64;
        ld_files = (IFile **)xgrow(ld_files, sizeof(IFile *) * (u64)capfiles, sizeof(IFile *) * (u64)nc);
        capfiles = nc;
    }
    f->index = ld_nfiles;
    ld_files[ld_nfiles++] = f;
}

/* ------------------------------------------------------------------ */
/* symbol resolution, file by file as they are loaded (GNU ld's order):
 *   a strong definition beats a weak one, two strong ones are an error;
 *   a common symbol beats a weak definition and loses to a strong one,
 *   commons merge (the largest size, the largest alignment);
 *   the most constraining visibility of all references wins. */
static void merge_vis(GSym *g, int other)
{
    int v = other & 3;
    if (v && (!g->other || v < g->other)) g->other = v;
}

static void multiple_def(IFile *f, LSym *s, GSym *g)
{
    IFile *first = g->dfile ? g->dfile : (g->sec ? g->sec->file : 0);
    ld_error(f->name, ": multiple definition of `",
             xstrcat3(s->name, "'", first ? xstrcat3("; ", first->name, ": first defined here") : ""));
}

static void resolve_file(IFile *f)
{
    int i;
    for (i = 1; i < f->nsyms; i++) {
        LSym *s = &f->syms[i];
        GSym *g;
        if (s->bind == STB_LOCAL) continue;
        g = gsym_get(s->name);
        s->g = g;
        if (s->shndx == SHN_UNDEF || (s->sec && s->sec->discard)) {
            /* a reference (a definition in a discarded COMDAT group is one too) */
            merge_vis(g, s->other);
            g->referenced = 1;
            if (!g->rfile) g->rfile = f;
            if (!g->defined && s->bind == STB_GLOBAL) g->bind = STB_GLOBAL;
            if (!g->defined && !g->bind) g->bind = s->bind;
            continue;
        }
        if (s->type == STT_GNU_IFUNC) ld_error(f->name, ": IFUNC symbols are not supported: ", s->name);
        if (s->shndx == SHN_COMMON) {
            /* the larger common wins (and lands in its file's COMMON
             * section); the alignment is the larger of the two */
            u64 al = s->value;
            merge_vis(g, s->other);
            if (g->defined == 2) continue;
            if (g->defined == 1 && g->bind != STB_WEAK) continue;
            if (g->defined == 3) {
                if (g->value > al) al = g->value;
                if (g->size >= s->size) { g->value = al; continue; }
            }
            g->defined = 3;
            g->bind = s->bind;
            g->type = s->type;
            g->size = s->size;
            g->value = al;
            g->cfile = f;
            g->dfile = f;
            g->sec = 0;
            g->abs = 0;
            continue;
        }
        if (g->defined == 1) {
            if (s->bind == STB_WEAK) { merge_vis(g, s->other); continue; }
            if (g->bind != STB_WEAK) {
                multiple_def(f, s, g);
                continue;
            }
        }
        if (g->defined == 3 && s->bind == STB_WEAK) { merge_vis(g, s->other); continue; }
        g->defined = 1;
        g->bind = s->bind;
        g->type = s->type;
        merge_vis(g, s->other);
        g->size = s->size;
        g->sec = s->sec;
        g->value = s->value;
        g->abs = s->shndx == SHN_ABS;
        g->dfile = f;
    }
}

/* ------------------------------------------------------------------ */
/* archives: "!<arch>\n", 60-byte member headers, the GNU symbol index "/"
 * (or "/SYM64/"), the long-name table "//" and "/123" names.  The index is
 * read once; members are pulled in to define symbols that are undefined
 * and strongly referenced, over and over until nothing new is pulled. */
typedef struct Archive Archive;
struct Archive {
    char   *name;
    u8     *data;
    u64     len;
    int     nmem;
    u64    *moff;          /* member header offsets, ascending */
    char  **mname;
    u8    **mdata;
    u64    *msize;
    IFile **mfile;         /* the loaded member, 0 = not loaded */
    int     nsym;
    char  **sname;         /* the index: symbol -> member */
    int    *smem;
    u8     *sdone;
};

static u64 ar_num(const u8 *p, int n)
{
    u64 v = 0;
    int i;
    for (i = 0; i < n && p[i] >= '0' && p[i] <= '9'; i++) v = v * 10 + (u64)(p[i] - '0');
    return v;
}

static int ar_member_at(Archive *a, u64 off)
{
    int lo = 0, hi = a->nmem - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (a->moff[mid] == off) return mid;
        if (a->moff[mid] < off) lo = mid + 1;
        else hi = mid - 1;
    }
    return -1;
}

static void ar_add_sym(Archive *a, int *cap, char *name, int mi)
{
    if (a->nsym == *cap) {
        int nc = *cap ? *cap * 2 : 256;
        a->sname = (char **)xgrow(a->sname, sizeof(char *) * (u64)*cap, sizeof(char *) * (u64)nc);
        a->smem = (int *)xgrow(a->smem, sizeof(int) * (u64)*cap, sizeof(int) * (u64)nc);
        *cap = nc;
    }
    a->sname[a->nsym] = name;
    a->smem[a->nsym] = mi;
    a->nsym++;
}

static int is_elf(const u8 *p, u64 n)
{
    return n >= 64 && p[0] == 0x7f && p[1] == 'E' && p[2] == 'L' && p[3] == 'F';
}

static Archive *ar_open(const char *name, u8 *data, u64 len)
{
    Archive *a = (Archive *)xalloc(sizeof(Archive));
    u64 pos = 8, symoff = 0, symsize = 0;
    const char *longnames = 0;
    u64 longlen = 0;
    int capm = 0, caps = 0, sym64 = 0, i;
    a->name = xstrdup(name);
    a->data = data;
    a->len = len;
    while (pos + 60 <= len) {
        const u8 *h = data + pos;
        u64 size = ar_num(h + 48, 10);
        u64 body = pos + 60;
        if (h[58] != '`' || h[59] != '\n' || body + size > len) {
            ld_error(name, ": malformed archive", "");
            return 0;
        }
        if (h[0] == '/' && h[1] == ' ') { symoff = body; symsize = size; }
        else if (!xmemcmp(h, "/SYM64/ ", 8)) { symoff = body; symsize = size; sym64 = 1; }
        else if (h[0] == '/' && h[1] == '/') { longnames = (const char *)data + body; longlen = size; }
        else if (!xmemcmp(h, "__.SYMDEF", 9)) { }
        else {
            char *mn;
            if (h[0] == '/' && h[1] >= '0' && h[1] <= '9') {
                u64 lo = ar_num(h + 1, 15), e = lo;
                if (!longnames || lo >= longlen) { ld_error(name, ": bad long member name", ""); return 0; }
                while (e < longlen && longnames[e] != '\n' && !(longnames[e] == '/' && (e + 1 >= longlen || longnames[e + 1] == '\n'))) e++;
                mn = xstrndup(longnames + lo, e - lo);
            } else {
                int e = 0;
                while (e < 16 && h[e] != '/' && h[e] != ' ') e++;
                mn = xstrndup((const char *)h, (u64)e);
            }
            if (a->nmem == capm) {
                int nc = capm ? capm * 2 : 64;
                a->moff = (u64 *)xgrow(a->moff, 8 * (u64)capm, 8 * (u64)nc);
                a->mname = (char **)xgrow(a->mname, sizeof(char *) * (u64)capm, sizeof(char *) * (u64)nc);
                a->mdata = (u8 **)xgrow(a->mdata, sizeof(u8 *) * (u64)capm, sizeof(u8 *) * (u64)nc);
                a->msize = (u64 *)xgrow(a->msize, 8 * (u64)capm, 8 * (u64)nc);
                capm = nc;
            }
            a->moff[a->nmem] = pos;
            a->mname[a->nmem] = mn;
            a->mdata[a->nmem] = data + body;
            a->msize[a->nmem] = size;
            a->nmem++;
        }
        pos = body + size + (size & 1);
    }
    a->mfile = (IFile **)xalloc(sizeof(IFile *) * (u64)(a->nmem + 1));
    if (symoff) {
        /* big-endian count, offsets, then the names */
        int w = sym64 ? 8 : 4, k;
        u64 n, j, sp;
        const u8 *p = data + symoff;
        if (symsize < (u64)w) { ld_error(name, ": bad archive symbol index", ""); return 0; }
        n = 0;
        for (k = 0; k < w; k++) n = (n << 8) | p[k];
        if ((u64)w + n * (u64)w > symsize) { ld_error(name, ": bad archive symbol index", ""); return 0; }
        sp = (u64)w + n * (u64)w;
        for (j = 0; j < n; j++) {
            u64 off = 0, e = sp;
            int mi;
            for (k = 0; k < w; k++) off = (off << 8) | p[(u64)w + j * (u64)w + (u64)k];
            while (e < symsize && p[e]) e++;
            if (e >= symsize) { ld_error(name, ": bad archive symbol index", ""); return 0; }
            mi = ar_member_at(a, off);
            if (mi >= 0) ar_add_sym(a, &caps, (char *)p + sp, mi);
            sp = e + 1;
        }
    } else {
        /* no index (ar without s): make one from the members' symbol tables */
        for (i = 0; i < a->nmem; i++) {
            IFile tmp;
            int k;
            if (!is_elf(a->mdata[i], a->msize[i])) continue;
            xmemset(&tmp, 0, sizeof(tmp));
            tmp.name = xstrcat3(name, "(", xstrcat3(a->mname[i], ")", ""));
            tmp.data = a->mdata[i];
            tmp.len = a->msize[i];
            read_object(&tmp);
            for (k = 1; k < tmp.nsyms; k++) {
                LSym *s = &tmp.syms[k];
                if (s->bind == STB_LOCAL || s->shndx == SHN_UNDEF) continue;
                ar_add_sym(a, &caps, s->name, i);
            }
        }
    }
    a->sdone = (u8 *)xalloc((u64)a->nsym + 1);
    return a;
}

static IFile *load_member(Archive *a, int mi)
{
    IFile *f = (IFile *)xalloc(sizeof(IFile));
    f->name = xstrcat3(a->name, "(", xstrcat3(a->mname[mi], ")", ""));
    f->member = a->mname[mi];
    f->data = a->mdata[mi];
    f->len = a->msize[mi];
    a->mfile[mi] = f;
    file_append(f);
    read_object(f);
    resolve_file(f);
    return f;
}

/* does member mi define name for real (not as another common)?  GNU ld
 * pulls a member for a common symbol only then */
static int member_defines(Archive *a, int mi, const char *name)
{
    IFile tmp;
    int k;
    if (!is_elf(a->mdata[mi], a->msize[mi])) return 0;
    xmemset(&tmp, 0, sizeof(tmp));
    tmp.name = a->name;
    tmp.data = a->mdata[mi];
    tmp.len = a->msize[mi];
    read_object(&tmp);
    for (k = 1; k < tmp.nsyms; k++) {
        LSym *s = &tmp.syms[k];
        if (s->bind == STB_LOCAL || s->shndx == SHN_UNDEF || s->shndx == SHN_COMMON) continue;
        if (!xstrcmp(s->name, name)) return 1;
    }
    return 0;
}

/* one scan of an archive (GNU ld's elf_link_add_archive_symbols); the
 * number of members it pulled in */
static int scan_archive(Archive *a)
{
    int pulled = 0, loop, i;
    do {
        loop = 0;
        for (i = 0; i < a->nsym; i++) {
            GSym *g;
            int mi = a->smem[i];
            if (a->sdone[i]) continue;
            if (a->mfile[mi]) { a->sdone[i] = 1; continue; }
            g = gsym_find(a->sname[i]);
            if (!g) continue;
            if (g->defined == 3) {
                if (!member_defines(a, mi, a->sname[i])) continue;
            } else if (g->defined) {
                a->sdone[i] = 1;
                continue;
            } else if (!g->referenced || g->bind != STB_GLOBAL) continue;
            if (!is_elf(a->mdata[mi], a->msize[mi])) {
                ld_error(a->name, xstrcat3("(", a->mname[mi], "): "), "not an ELF object");
                a->sdone[i] = 1;
                continue;
            }
            load_member(a, mi);
            a->sdone[i] = 1;
            pulled++;
            loop = 1;
        }
    } while (loop);
    return pulled;
}

static void whole_archive(Archive *a)
{
    int i;
    for (i = 0; i < a->nmem; i++) {
        if (a->mfile[i]) continue;
        if (!is_elf(a->mdata[i], a->msize[i])) {
            ld_error(a->name, xstrcat3("(", a->mname[i], "): "), "not an ELF object");
            continue;
        }
        load_member(a, i);
    }
}

/* ------------------------------------------------------------------ */
/* the inputs, in command-line order */
enum { IN_FILE = 1, IN_LIB, IN_GROUP, IN_ENDGROUP, IN_WHOLE, IN_NOWHOLE, IN_UNDEF };

typedef struct Input Input;
struct Input {
    int   kind;
    char *arg;
};

static Input *inputs;
static int ninputs, capinputs;
static char **libdirs;
static int nlibdirs, caplibdirs;
static int nostdlib;

static void input_add(int kind, const char *arg)
{
    if (ninputs == capinputs) {
        int nc = capinputs ? capinputs * 2 : 64;
        inputs = (Input *)xgrow(inputs, sizeof(Input) * (u64)capinputs, sizeof(Input) * (u64)nc);
        capinputs = nc;
    }
    inputs[ninputs].kind = kind;
    inputs[ninputs].arg = arg ? xstrdup(arg) : 0;
    ninputs++;
}

static void libdir_add(const char *d)
{
    if (nlibdirs == caplibdirs) {
        int nc = caplibdirs ? caplibdirs * 2 : 8;
        libdirs = (char **)xgrow(libdirs, sizeof(char *) * (u64)caplibdirs, sizeof(char *) * (u64)nc);
        caplibdirs = nc;
    }
    libdirs[nlibdirs++] = xstrdup(d);
}

static int file_exists(const char *p)
{
    long fd = aio_open(p, 0);
    if (fd < 0) return 0;
    aio_close(fd);
    return 1;
}

/* -lNAME: libNAME.a in each -L directory, then the system's (unless
 * -nostdlib); -l:FILE: FILE itself */
static char *find_lib(const char *name)
{
    static const char *sysdirs[] = { "/usr/local/lib", "/lib", "/usr/lib" };
    int i, n = nlibdirs + (nostdlib ? 0 : 3);
    for (i = 0; i < n; i++) {
        const char *d = i < nlibdirs ? libdirs[i] : sysdirs[i - nlibdirs];
        char *p;
        if (name[0] == ':') p = xstrcat3(d, "/", name + 1);
        else p = xstrcat3(d, "/lib", xstrcat3(name, ".a", ""));
        if (file_exists(p)) return p;
    }
    return 0;
}

/* a whole file in an allocation of its own size (read_file's doubling
 * buffer would cost 64 KiB or 2x per input): read through a scratch
 * buffer; a file bigger than it is counted, then read again exactly */
#define LD_SCRATCH (1 << 20)
static u8 *ld_scratch;

static u8 *ld_read(const char *path, u64 *len)
{
    long fd = aio_open(path, 0);
    u64 n = 0, total;
    u8 *p;
    if (fd < 0) return 0;
    if (!ld_scratch) ld_scratch = (u8 *)xalloc(LD_SCRATCH);
    for (;;) {
        long r = aio_read(fd, ld_scratch + n, (long)(LD_SCRATCH - n));
        if (r < 0) { aio_close(fd); return 0; }
        if (r == 0) break;
        n += (u64)r;
        if (n == LD_SCRATCH) break;
    }
    if (n < LD_SCRATCH) {
        aio_close(fd);
        p = (u8 *)xalloc(n + 1);
        xmemcpy(p, ld_scratch, n);
        *len = n;
        return p;
    }
    /* big: count the rest, then read it all into place */
    total = n;
    for (;;) {
        long r = aio_read(fd, ld_scratch, LD_SCRATCH);
        if (r < 0) { aio_close(fd); return 0; }
        if (r == 0) break;
        total += (u64)r;
    }
    aio_close(fd);
    fd = aio_open(path, 0);
    if (fd < 0) return 0;
    p = (u8 *)xalloc(total + 1);
    n = 0;
    while (n < total) {
        long r = aio_read(fd, p + n, (long)(total - n > ((u64)1 << 30) ? ((u64)1 << 30) : total - n));
        if (r <= 0) break;
        n += (u64)r;
    }
    aio_close(fd);
    *len = n;
    return p;
}

static Archive **group_ar;
static int ngroup_ar, capgroup_ar;

/* load every input in order: objects at once, archives scanned where
 * they stand, groups rescanned until they pull nothing more */
static void load_inputs(void)
{
    int i, ingroup = 0, whole = 0;
    /* -u symbols first, wherever they stand (as GNU ld does) */
    for (i = 0; i < ninputs; i++) {
        GSym *g;
        if (inputs[i].kind != IN_UNDEF) continue;
        g = gsym_get(inputs[i].arg);
        g->referenced = 1;
        if (!g->defined) g->bind = STB_GLOBAL;
    }
    for (i = 0; i < ninputs; i++) {
        Input *in = &inputs[i];
        char *path = in->arg;
        IFile *f;
        u8 *data;
        u64 len;
        if (in->kind == IN_GROUP) {
            if (ingroup) ld_error("nested --start-group", "", "");
            ingroup = 1;
            ngroup_ar = 0;
            continue;
        }
        if (in->kind == IN_ENDGROUP) {
            int pulled;
            if (!ingroup) { ld_error("--end-group without --start-group", "", ""); continue; }
            ingroup = 0;
            do {
                int k;
                pulled = 0;
                for (k = 0; k < ngroup_ar; k++) pulled += scan_archive(group_ar[k]);
            } while (pulled);
            continue;
        }
        if (in->kind == IN_WHOLE) { whole = 1; continue; }
        if (in->kind == IN_NOWHOLE) { whole = 0; continue; }
        if (in->kind == IN_UNDEF) continue;
        if (in->kind == IN_LIB) {
            path = find_lib(in->arg);
            if (!path) { ld_error("cannot find -l", in->arg, ": No such file or directory"); continue; }
        }
        data = ld_read(path, &len);
        if (!data) { ld_error("cannot open `", path, "'"); continue; }
        if (len >= 8 && !xmemcmp(data, "!<arch>\n", 8)) {
            Archive *a = ar_open(path, data, len);
            if (!a) continue;
            if (whole) whole_archive(a);
            else scan_archive(a);
            if (ingroup) {
                if (ngroup_ar == capgroup_ar) {
                    int nc = capgroup_ar ? capgroup_ar * 2 : 8;
                    group_ar = (Archive **)xgrow(group_ar, sizeof(Archive *) * (u64)capgroup_ar,
                                                 sizeof(Archive *) * (u64)nc);
                    capgroup_ar = nc;
                }
                group_ar[ngroup_ar++] = a;
            }
            continue;
        }
        if (len >= 8 && !xmemcmp(data, "!<thin>\n", 8)) { ld_error(path, ": thin archives are not supported", ""); continue; }
        f = (IFile *)xalloc(sizeof(IFile));
        f->name = xstrdup(path);
        f->data = data;
        f->len = len;
        file_append(f);
        read_object(f);
        resolve_file(f);
    }
    if (ingroup) ld_error("--start-group without --end-group", "", "");
}

/* undefined symbols: like GNU ld, only the ones a relocation in a linked
 * section uses (an unused extern in a symbol table is no error); each is
 * named once, with the first object whose relocation needs it */
static void check_undefined(void)
{
    int fi, k;
    u64 r;
    for (fi = 0; fi < ld_nfiles; fi++) {
        IFile *f = ld_files[fi];
        for (k = 1; k < f->nsecs; k++) {
            ISec *s = &f->secs[k];
            if (!s->nrela || !s->out || s->discard || s->excluded) continue;
            for (r = 0; r < s->nrela; r++) {
                u64 symi = get_le(s->rela + r * 24 + 12, 4);
                GSym *g;
                if (symi >= (u64)f->nsyms || get_le(s->rela + r * 24 + 8, 4) == 0) continue;
                g = f->syms[symi].g;
                if (!g || g->defined || g->bind == STB_WEAK || g->undef_reported) continue;
                g->undef_reported = 1;
                ld_error(f->name, ": undefined reference to `", xstrcat3(g->name, "'", ""));
            }
        }
    }
}

static void usage(void)
{
    out_str(2, "usage: ld -T SCRIPT [-m elf_x86_64] [--oformat binary] [-e ENTRY] OBJS... -o OUT\n"
               "       ld -static [-e _start] [-L DIR]... INPUTS... -o OUT\n"
               "         INPUTS: OBJ.o LIB.a -lNAME -l:FILE --start-group/-( .. --end-group/-)\n"
               "                 --whole-archive --no-whole-archive -u SYM --defsym SYM=EXPR\n");
    aio_exit(2);
}

/* options that change nothing for a static link (gcc's driver passes
 * some of them); the ones in the second list take an argument */
static const char *ignored_opts[] = {
    "-static", "--static", "-Bstatic", "-dn", "-non_shared", "--no-dynamic-linker", "-no-pie", "--no-pie",
    "--gc-sections", "--no-gc-sections", "--as-needed", "--no-as-needed", "--eh-frame-hdr", "--no-eh-frame-hdr",
    "-E", "--export-dynamic", "--no-export-dynamic", "--no-undefined", "-O0", "-O1", "-O2", "-O3",
    "--build-id", "--build-id=none", "-X", "--discard-locals", "-x", "--discard-all", "--relax", "--no-relax",
    "--sort-common", "--warn-common", "--fatal-warnings", "--no-fatal-warnings", "--no-warn-rwx-segments",
    "--no-warn-execstack", "--enable-new-dtags", "--disable-new-dtags", "-g", "--color-diagnostics", 0
};
static const char *ignored_arg_opts[] = {
    "-z", "--hash-style", "-dynamic-linker", "--dynamic-linker", "-plugin", "-plugin-opt", "--sysroot",
    "-soname", "-h", "-Map", "-rpath", "-rpath-link", "--version-script", "-m", 0
};

static int in_list(const char **l, const char *a)
{
    int i;
    for (i = 0; l[i]; i++) if (!xstrcmp(l[i], a)) return 1;
    return 0;
}

/* "--opt=value" for an option in the list */
static int in_list_eq(const char **l, const char *a)
{
    int i;
    for (i = 0; l[i]; i++) {
        u64 n = xstrlen(l[i]);
        if (!xstrncmp(l[i], a, n) && a[n] == '=') return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    const char *script = 0, *out = 0;
    int binary = 0, i;
    char *text;
    Buf defsyms;
    u64 len;
    xmemset(&defsyms, 0, sizeof(defsyms));
    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!xstrcmp(a, "-T")) { if (++i >= argc) usage(); script = argv[i]; }
        else if (!xstrncmp(a, "-T", 2) && a[2] && xstrncmp(a, "-Ttext", 6) && xstrncmp(a, "-Tdata", 6) &&
                 xstrncmp(a, "-Tbss", 5)) script = a + 2;
        else if (!xstrcmp(a, "--script")) { if (++i >= argc) usage(); script = argv[i]; }
        else if (!xstrncmp(a, "--script=", 9)) script = a + 9;
        else if (!xstrcmp(a, "-o") || !xstrcmp(a, "--output")) { if (++i >= argc) usage(); out = argv[i]; }
        else if (!xstrncmp(a, "--output=", 9)) out = a + 9;
        else if (!xstrncmp(a, "-o", 2) && a[2]) out = a + 2;
        else if (!xstrcmp(a, "-e") || !xstrcmp(a, "--entry")) { if (++i >= argc) usage(); ld_entry = argv[i]; }
        else if (!xstrncmp(a, "--entry=", 8)) ld_entry = a + 8;
        else if (!xstrcmp(a, "-m")) {
            if (++i >= argc) usage();
            if (xstrcmp(argv[i], "elf_x86_64")) { ld_error("unsupported emulation ", argv[i], ""); aio_exit(1); }
        }
        else if (!xstrcmp(a, "--oformat")) {
            if (++i >= argc) usage();
            if (!xstrcmp(argv[i], "binary")) binary = 1;
            else if (xstrcmp(argv[i], "elf64-x86-64")) { ld_error("unsupported output format ", argv[i], ""); aio_exit(1); }
        }
        else if (!xstrcmp(a, "--oformat=binary")) binary = 1;
        else if (!xstrcmp(a, "--oformat=elf64-x86-64")) { }
        else if (!xstrcmp(a, "-nostdlib")) nostdlib = 1;
        else if (!xstrcmp(a, "-L") || !xstrcmp(a, "--library-path")) { if (++i >= argc) usage(); libdir_add(argv[i]); }
        else if (!xstrncmp(a, "--library-path=", 15)) libdir_add(a + 15);
        else if (!xstrncmp(a, "-L", 2)) libdir_add(a + 2);
        else if (!xstrcmp(a, "-l") || !xstrcmp(a, "--library")) { if (++i >= argc) usage(); input_add(IN_LIB, argv[i]); }
        else if (!xstrncmp(a, "--library=", 10)) input_add(IN_LIB, a + 10);
        else if (!xstrncmp(a, "-l", 2)) input_add(IN_LIB, a + 2);
        else if (!xstrcmp(a, "--start-group") || !xstrcmp(a, "-(")) input_add(IN_GROUP, 0);
        else if (!xstrcmp(a, "--end-group") || !xstrcmp(a, "-)")) input_add(IN_ENDGROUP, 0);
        else if (!xstrcmp(a, "--whole-archive")) input_add(IN_WHOLE, 0);
        else if (!xstrcmp(a, "--no-whole-archive")) input_add(IN_NOWHOLE, 0);
        else if (!xstrcmp(a, "-u") || !xstrcmp(a, "--undefined")) { if (++i >= argc) usage(); input_add(IN_UNDEF, argv[i]); }
        else if (!xstrncmp(a, "--undefined=", 12)) input_add(IN_UNDEF, a + 12);
        else if (!xstrncmp(a, "-u", 2) && a[2]) input_add(IN_UNDEF, a + 2);
        else if (!xstrcmp(a, "--defsym") || !xstrncmp(a, "--defsym=", 9)) {
            const char *d = a[8] == '=' ? a + 9 : 0;
            if (!d) { if (++i >= argc) usage(); d = argv[i]; }
            buf_str(&defsyms, d);
            buf_str(&defsyms, ";\n");
        }
        else if (!xstrcmp(a, "-melf_x86_64") || !xstrcmp(a, "-Bdynamic")) { }
        /* (cc-dwarf) no debug information in the output; the symbol table stays */
        else if (!xstrcmp(a, "-S") || !xstrcmp(a, "--strip-debug") || !xstrcmp(a, "-s") || !xstrcmp(a, "--strip-all")) ld_strip_debug = 1;
        else if (!xstrcmp(a, "-call_shared") || !xstrcmp(a, "-shared") || !xstrcmp(a, "-Bshareable") ||
                 !xstrcmp(a, "-pie") || !xstrcmp(a, "--pie") || !xstrcmp(a, "-r") || !xstrcmp(a, "--relocatable")) {
            ld_error("unsupported option ", a, " (only static executables)");
            aio_exit(1);
        }
        else if (!xstrcmp(a, "--version") || !xstrcmp(a, "-v") || !xstrcmp(a, "-V")) {
            out_str(1, "GNU ld compatible: DeviOS ld\n");
            if (argc == 2) aio_exit(0);
        }
        /* -z stack-size=N: the stack threads get by default (musl reads
         * PT_GNU_STACK's p_memsz at start-up, up to 8 MiB); other -z keywords are ignored */
        else if ((!xstrcmp(a, "-z") && i + 1 < argc && !xstrncmp(argv[i + 1], "stack-size=", 11)) ||
                 !xstrncmp(a, "-zstack-size=", 13)) {
            const char *v = a[2] ? a + 13 : argv[++i] + 11;
            if (!parse_u64(v, &ld_stack_size)) { ld_error("bad -z stack-size value ", v, ""); aio_exit(1); }
        }
        else if (in_list(ignored_opts, a) || in_list_eq(ignored_arg_opts, a) || !xstrncmp(a, "-z", 2) ||
                 !xstrncmp(a, "--hash-style=", 13) || !xstrncmp(a, "-plugin-opt=", 12) || !xstrncmp(a, "--sysroot=", 10) ||
                 !xstrncmp(a, "-O", 2) || !xstrncmp(a, "--build-id=", 11) || !xstrncmp(a, "-Map=", 5)) {
            if (!xstrcmp(a, "-z") && i + 1 < argc) i++;
        }
        else if (in_list(ignored_arg_opts, a)) { if (++i >= argc) usage(); }
        else if (a[0] == '-' && a[1]) { ld_error("unknown option ", a, ""); usage(); }
        else input_add(IN_FILE, a);
    }
    if (!out || !ninputs) usage();
    if (ld_errors) aio_exit(1);
    if (script) {
        text = read_file(script, &len);
        if (!text) { ld_error("cannot open linker script `", script, "'"); aio_exit(1); }
    } else {
        ld_program = 1;
        text = xstrdup(default_script);
        script = "(built-in script)";
    }
    if (defsyms.len) {
        buf_byte(&defsyms, 0);
        text = xstrcat3(text, "\n", (char *)defsyms.p);
    }
    if (script_parse(script, text) != 0) aio_exit(1);
    load_inputs();
    if (ld_errors) aio_exit(1);
    if (!ld_nfiles) usage();
    prepare_got();
    script_assign_sections();
    merge_sections();
    script_layout();
    check_undefined();
    if (ld_errors) aio_exit(1);
    script_place_debug();
    build_contents();
    apply_relocs();
    if (ld_errors) aio_exit(1);
    if (binary) write_binary(out);
    else write_elf(out);
    aio_exit(ld_errors ? 1 : 0);
    return 0;
}
