/* elf64.c -- the ELF64 relocatable-object writer of the x86-64 back end.
 *
 * x64.c fills sections (bytes, or a size for NOBITS), defines symbols and
 * records relocations through the obj_* calls in cc64.h; obj_write() lays the
 * object out:
 *
 *   ELF header | section contents | .rela.* | .symtab | .strtab | .shstrtab |
 *   section header table
 *
 * Section order: the sections in creation order, an empty .note.GNU-stack,
 * one .rela.<name> per section that has relocations, then .symtab, .strtab,
 * .shstrtab.  Symbol order: the null symbol, an STT_FILE symbol, one
 * STT_SECTION symbol per allocated section, every local symbol, then every
 * global / weak symbol, each group in creation order -- the output depends
 * only on the input, never on addresses or the clock. The section table grows as needed: with
 * -ffunction-sections / -fdata-sections (x64.c) a big kernel file has a
 * section per function and per object, hundreds of them.  The ELF header's
 * 16-bit section count and st_shndx cap an object at 0xff00 sections
 * (SHN_LORESERVE); past that obj_write() fails with "too many sections".
 * OBJ_MERGE | OBJ_STRINGS make a SHF_MERGE | SHF_STRINGS section with
 * entsize 1 (.rodata.str1.1); obj_section() never hands such a section out
 * for a name looked up without those flags, and the other way round. C++ puts what several files
 * may define into section groups (SHT_GROUP,
 * GRP_COMDAT).  Their headers stand first in the section table, before section 1, so
 * with groups every index is higher by their number; without any nothing changes.
 *
 * Freestanding (heap_alloc only); 64-bit fields are written byte by byte. */
#include "cc64.h"

#define OBJ_SECTION_SYM 3       /* STT_SECTION, internal */

typedef struct { uint32_t off; int type; int sym; long long addend; } ORel;
typedef struct {
    const char *name;
    int type, flags;          /* OBJ_PROGBITS / OBJ_NOBITS; OBJ_WRITE | OBJ_ALLOC | OBJ_EXEC | OBJ_MERGE | OBJ_STRINGS */
    uint32_t align;
    uint32_t entsize;           /* sh_entsize */
    uint8_t *d;
    uint32_t n, cap;
    ORel *rel;
    int nrel, relcap;
    int secsym;
    int group;                  /* its COMDAT group, 0 = none */
} OSec;
typedef struct { const char *name; int bind, type, sec; uint32_t value, size; int vis; } OSym;

#define OBJ_MAXSEC 0xFEF0          /* section header indices stay below SHN_LORESERVE (0xff00) */
static OSec *secs;                     /* 1-based; 0 = undefined; grows */
static int  nsecs, seccap;
static OSym *syms;
static int  nsyms, symcap;
static const char *obj_srcname;
typedef struct { const char *sig; int sym; int next; } OGroup;     /* 1-based */
static OGroup *groups;
static int  ngroups, groupcap;
static int  ghash[1024];


void obj_reset(const char *srcname)
{
    nsecs = 0;
    nsyms = 0; symcap = 0; syms = 0;
    ngroups = 0;
    for (int i = 0; i < 1024; i++) ghash[i] = 0;
    obj_srcname = srcname;
}

int obj_section(const char *name, int type, int flags, uint32_t align)
{
    int mflags = flags & (OBJ_MERGE | OBJ_STRINGS);
    for (int i = 1; i <= nsecs; i++)
        if (p_streq(secs[i].name, name) && (secs[i].flags & (OBJ_MERGE | OBJ_STRINGS)) == mflags) {
            if (secs[i].group) continue;
            if (align > secs[i].align) secs[i].align = align;
            return i;
        }
    return obj_new_section(name, type, flags, align);
}
int obj_new_section(const char *name, int type, int flags, uint32_t align)
{
    if (nsecs >= OBJ_MAXSEC) { cc_error(0, 0, "too many sections", 0, 0); return 1; }
    if (nsecs + 1 >= seccap) {
        int nc = seccap ? seccap * 2 : 128;
        OSec *nd = (OSec *)heap_alloc((uint32_t)nc * (uint32_t)sizeof(OSec));
        if (secs) for (int i = 0; i <= nsecs; i++) nd[i] = secs[i];
        secs = nd; seccap = nc;
    }
    OSec *s = &secs[++nsecs];
    s->name = name; s->type = type; s->flags = flags; s->align = align ? align : 1;
    s->d = 0; s->n = 0; s->cap = 0;
    s->rel = 0; s->nrel = 0; s->relcap = 0;
    s->secsym = -1;
    s->entsize = 0;
    s->group = 0;
    return nsecs;
}

int obj_group(const char *sig, int sym)
{
    uint32_t h = 5381;
    for (const char *p = sig; *p; p++) h = h * 33 + (uint8_t)*p;
    h &= 1023;
    for (int g = ghash[h]; g; g = groups[g].next)
        if (p_streq(groups[g].sig, sig)) { if (sym >= 0) groups[g].sym = sym; return g; }
    if (ngroups + 1 >= groupcap) {
        int nc = groupcap ? groupcap * 2 : 64;
        OGroup *nd = (OGroup *)heap_alloc((uint32_t)nc * (uint32_t)sizeof(OGroup));
        if (groups) for (int i = 0; i <= ngroups; i++) nd[i] = groups[i];
        groups = nd; groupcap = nc;
    }
    OGroup *g = &groups[++ngroups];
    g->sig = sig; g->sym = sym; g->next = ghash[h];
    ghash[h] = ngroups;
    return ngroups;
}
void obj_in_group(int sec, int group) { secs[sec].group = group; }

/* a section of any ELF type (SHT_*), flags OBJ_*, sh_entsize */
int obj_section_ex(const char *name, int type, int flags, uint32_t align, uint32_t entsize)
{
    int was = nsecs;
    int i = obj_section(name, type, flags, align);
    if (i > was) secs[i].entsize = entsize;
    return i;
}
const char *obj_section_name(int sec) { return secs[sec].name; }
int obj_section_flags(int sec) { return secs[sec].flags; }
int obj_section_type(int sec) { return secs[sec].type; }

uint32_t obj_size(int sec) { return secs[sec].n; }

static void sec_reserve(OSec *s, uint32_t extra)
{
    if (s->type == OBJ_NOBITS) return;
    if (s->n + extra <= s->cap) return;
    uint32_t nc = s->cap ? s->cap * 2 : 1024;
    while (nc < s->n + extra) nc *= 2;
    uint8_t *nd = (uint8_t *)heap_alloc(nc);
    for (uint32_t i = 0; i < s->n; i++) nd[i] = s->d[i];
    s->d = nd; s->cap = nc;
}

void obj_align(int sec, uint32_t align, uint8_t fill)
{
    OSec *s = &secs[sec];
    if (align > s->align) s->align = align;
    if (!align) return;
    while (s->n % align) {
        if (s->type != OBJ_NOBITS) { sec_reserve(s, 1); s->d[s->n] = fill; }
        s->n++;
    }
}

uint32_t obj_put(int sec, const uint8_t *bytes, uint32_t n)
{
    OSec *s = &secs[sec];
    uint32_t at = s->n;
    sec_reserve(s, n);
    if (s->type != OBJ_NOBITS)
        for (uint32_t i = 0; i < n; i++) s->d[at + i] = bytes ? bytes[i] : 0;
    s->n += n;
    return at;
}


void obj_patch32(int sec, uint32_t off, uint32_t v)
{
    uint8_t *d = secs[sec].d;
    d[off] = (uint8_t)v; d[off + 1] = (uint8_t)(v >> 8);
    d[off + 2] = (uint8_t)(v >> 16); d[off + 3] = (uint8_t)(v >> 24);
}

int obj_symbol(const char *name, int bind, int type, int sec, uint32_t value, uint32_t size)
{
    if (nsyms >= symcap) {
        int nc = symcap ? symcap * 2 : 128;
        OSym *nd = (OSym *)heap_alloc((uint32_t)nc * (uint32_t)sizeof(OSym));
        for (int i = 0; i < nsyms; i++) nd[i] = syms[i];
        syms = nd; symcap = nc;
    }
    OSym *s = &syms[nsyms];
    s->name = name; s->bind = bind; s->type = type; s->sec = sec; s->value = value; s->size = size;
    s->vis = 0;
    return nsyms++;
}

/* a local symbol that nothing defines: its name, 0 = there is none */
const char *obj_undefined_local(void)
{
    for (int i = 0; i < nsyms; i++) if (syms[i].bind == OBJ_LOCAL && !syms[i].sec && syms[i].name && syms[i].name[0]) return syms[i].name;
    return 0;
}

void obj_symbol_vis(int sym, int vis) { syms[sym].vis = vis; }
void obj_symbol_bind(int sym, int bind) { syms[sym].bind = bind; }
int obj_symbol_info(int sym, int *bind, int *type, int *sec, uint32_t *value, uint32_t *size)
{
    OSym *s = &syms[sym];
    if (bind) *bind = s->bind;
    if (type) *type = s->type;
    if (sec) *sec = s->sec;
    if (value) *value = s->value;
    if (size) *size = s->size;
    return s->sec != 0;
}

void obj_symbol_define(int sym, int bind, int type, int sec, uint32_t value, uint32_t size)
{
    OSym *s = &syms[sym];
    s->bind = bind; s->type = type; s->sec = sec; s->value = value; s->size = size;
}

int obj_section_symbol(int sec)
{
    if (secs[sec].secsym < 0)
        secs[sec].secsym = obj_symbol("", OBJ_LOCAL, OBJ_SECTION_SYM, sec, 0, 0);
    return secs[sec].secsym;
}

void obj_reloc(int sec, uint32_t off, int type, int sym, long long addend)
{
    OSec *s = &secs[sec];
    if (s->nrel >= s->relcap) {
        int nc = s->relcap ? s->relcap * 2 : 64;
        ORel *nd = (ORel *)heap_alloc((uint32_t)nc * (uint32_t)sizeof(ORel));
        for (int i = 0; i < s->nrel; i++) nd[i] = s->rel[i];
        s->rel = nd; s->relcap = nc;
    }
    ORel *r = &s->rel[s->nrel++];
    r->off = off; r->type = type; r->sym = sym; r->addend = addend;
}

/* ------------------------------------------------------------------ */
/* output buffer */
typedef struct { uint8_t *d; uint32_t n, cap; } OBuf;

static void ob_need(OBuf *b, uint32_t extra)
{
    if (b->n + extra <= b->cap) return;
    uint32_t nc = b->cap ? b->cap * 2 : 4096;
    while (nc < b->n + extra) nc *= 2;
    uint8_t *nd = (uint8_t *)heap_alloc(nc);
    for (uint32_t i = 0; i < b->n; i++) nd[i] = b->d[i];
    b->d = nd; b->cap = nc;
}
static void ob8(OBuf *b, uint32_t v) { ob_need(b, 1); b->d[b->n++] = (uint8_t)v; }
static void ob16(OBuf *b, uint32_t v) { ob8(b, v & 0xFF); ob8(b, (v >> 8) & 0xFF); }
static void ob32(OBuf *b, uint32_t v) { ob16(b, v & 0xFFFF); ob16(b, v >> 16); }
static void ob64(OBuf *b, unsigned long long v) { ob32(b, (uint32_t)v); ob32(b, (uint32_t)(v >> 32)); }
static void ob_align(OBuf *b, uint32_t a) { while (b->n % a) ob8(b, 0); }
static void ob_bytes(OBuf *b, const uint8_t *p, uint32_t n) { for (uint32_t i = 0; i < n; i++) ob8(b, p[i]); }
static uint32_t ob_str(OBuf *b, const char *s)
{
    uint32_t at = b->n;
    while (*s) ob8(b, (uint8_t)*s++);
    ob8(b, 0);
    return at;
}

/* the base name of a path */
static const char *o_basename(const char *p)
{
    const char *b = p;
    for (const char *q = p; *q; q++) if (*q == '/') b = q + 1;
    return b;
}

typedef struct {
    uint32_t name, type;
    unsigned long long flags;
    unsigned long long off, size;
    uint32_t link, info;
    unsigned long long align, entsize;
} OShdr;

#define SHF_WRITE_ 1u
#define SHF_ALLOC_ 2u
#define SHF_EXEC_  4u
#define SHF_MERGE_ 0x10u
#define SHF_STRINGS_ 0x20u
#define SHF_TLS_   0x400u
#define SHF_INFO_LINK_ 0x40u
#define SHF_GROUP_ 0x200u
#define OBJ_SEC_GROUP (-16)        /* OSym.sec: the header of group g is OBJ_SEC_GROUP - g */

uint8_t *obj_write(uint32_t *size)
{
    OBuf out; out.d = 0; out.n = 0; out.cap = 0;
    OBuf shstr; shstr.d = 0; shstr.n = 0; shstr.cap = 0;
    OBuf str; str.d = 0; str.n = 0; str.cap = 0;
    ob8(&shstr, 0);
    ob8(&str, 0);

    /* a group whose signature is no symbol of its own (a constructor's C5) */
    for (int g = 1; g <= ngroups; g++)
        if (groups[g].sym < 0) groups[g].sym = obj_symbol(groups[g].sig, OBJ_LOCAL, OBJ_NOTYPE, OBJ_SEC_GROUP - g, 0, 0);

    /* every allocated section gets a section symbol (as gcc's objects do) */
    for (int i = 1; i <= nsecs; i++)
        if (secs[i].flags & OBJ_ALLOC) obj_section_symbol(i);

    /* final symbol order: null, file, section symbols, locals, globals */
    int *map = (int *)heap_alloc((uint32_t)(nsyms + 1) * (uint32_t)sizeof(int));
    int *order = (int *)heap_alloc((uint32_t)(nsyms + 1) * (uint32_t)sizeof(int));
    int nord = 0;
    for (int i = 1; i <= nsecs; i++)
        if (secs[i].secsym >= 0) order[nord++] = secs[i].secsym;
    for (int i = 0; i < nsyms; i++)
        if (syms[i].bind == OBJ_LOCAL && syms[i].type != OBJ_SECTION_SYM) order[nord++] = i;
    int first_global = nord + 2;          /* + null + file symbol */
    for (int i = 0; i < nsyms; i++)
        if (syms[i].bind != OBJ_LOCAL) order[nord++] = i;
    for (int k = 0; k < nord; k++) map[order[k]] = k + 2;

    /* section header indices: 1..nsecs as created, then .note.GNU-stack,
     * the .rela sections, .symtab, .strtab, .shstrtab */
    int nrela = 0;
    for (int i = 1; i <= nsecs; i++) if (secs[i].nrel) nrela++;
    /* an assembly file may name .note.GNU-stack itself */
    int have_note = 0;
    for (int i = 1; i <= nsecs; i++) if (p_streq(secs[i].name, ".note.GNU-stack")) have_note = i;
    int note_idx = (have_note ? have_note : nsecs + 1) + ngroups;
    int rela_base = have_note ? nsecs + 1 + ngroups : note_idx + 1;
    int symtab_idx = rela_base + nrela;
    int strtab_idx = symtab_idx + 1;
    int shstr_idx = strtab_idx + 1;
    int shnum = shstr_idx + 1;
    if (shnum >= 0xFF00) { cc_error(0, 0, "too many sections", 0, 0); return 0; }
    OShdr *sh = (OShdr *)heap_alloc((uint32_t)shnum * (uint32_t)sizeof(OShdr));
    for (int i = 0; i < shnum; i++) {
        sh[i].name = 0; sh[i].type = 0; sh[i].flags = 0; sh[i].off = 0; sh[i].size = 0;
        sh[i].link = 0; sh[i].info = 0; sh[i].align = 0; sh[i].entsize = 0;
    }

    /* ELF header placeholder */
    for (int i = 0; i < 64; i++) ob8(&out, 0);

    /* section groups: GRP_COMDAT, then the members and their relocation sections */
    if (ngroups) {
        int *cnt = (int *)heap_alloc((uint32_t)(ngroups + 2) * (uint32_t)sizeof(int));
        int *mem = (int *)heap_alloc((uint32_t)(2 * nsecs + 2) * (uint32_t)sizeof(int));
        int k = rela_base;
        for (int g = 0; g <= ngroups + 1; g++) cnt[g] = 0;
        for (int i = 1; i <= nsecs; i++) if (secs[i].group) cnt[secs[i].group + 1] += secs[i].nrel ? 2 : 1;
        for (int g = 1; g <= ngroups + 1; g++) cnt[g] += cnt[g - 1];
        for (int i = 1; i <= nsecs; i++) {
            int g = secs[i].group;
            if (g) { mem[cnt[g]++] = i + ngroups; if (secs[i].nrel) mem[cnt[g]++] = k; }
            if (secs[i].nrel) k++;
        }
        uint32_t gname = ob_str(&shstr, ".group");
        for (int g = 1; g <= ngroups; g++) {
            OShdr *h = &sh[g];
            int from = g == 1 ? 0 : cnt[g - 1];
            h->name = gname;
            h->type = 17;                             /* SHT_GROUP */
            h->link = (uint32_t)symtab_idx;
            h->info = (uint32_t)map[groups[g].sym];
            h->align = 4;
            h->entsize = 4;
            h->off = out.n;
            ob32(&out, 1);
            for (int i = from; i < cnt[g]; i++) ob32(&out, (uint32_t)mem[i]);
            h->size = out.n - h->off;
        }
    }

    /* section contents */
    for (int i = 1; i <= nsecs; i++) {
        OSec *s = &secs[i];
        OShdr *h = &sh[i + ngroups];
        h->name = ob_str(&shstr, s->name);
        h->type = (uint32_t)s->type;
        h->flags = ((s->flags & OBJ_WRITE) ? SHF_WRITE_ : 0) | ((s->flags & OBJ_ALLOC) ? SHF_ALLOC_ : 0) |
                   ((s->flags & OBJ_EXEC) ? SHF_EXEC_ : 0) | ((s->flags & OBJ_MERGE) ? SHF_MERGE_ : 0) |
                   ((s->flags & OBJ_STRINGS) ? SHF_STRINGS_ : 0) | ((s->flags & OBJ_TLS) ? SHF_TLS_ : 0) | (s->group ? SHF_GROUP_ : 0);
        if (s->flags & OBJ_MERGE) h->entsize = 1;       /* only .rodata.str1.1 is mergeable */
        h->align = s->align;
        h->entsize = s->entsize;
        h->size = s->n;
        if (s->type == OBJ_NOBITS) { h->off = out.n; continue; }
        ob_align(&out, s->align);
        h->off = out.n;
        ob_bytes(&out, s->d, s->n);
    }
    if (!have_note) {
        sh[note_idx].name = ob_str(&shstr, ".note.GNU-stack");
        sh[note_idx].type = OBJ_PROGBITS;
        sh[note_idx].off = out.n;
        sh[note_idx].align = 1;
    }

    /* relocations */
    int ri = rela_base;
    for (int i = 1; i <= nsecs; i++) {
        OSec *s = &secs[i];
        if (!s->nrel) continue;
        OShdr *h = &sh[ri++];
        uint32_t nl = p_slen(s->name);
        char *nm = (char *)heap_alloc(nl + 6);
        const char *pre = ".rela";
        uint32_t k = 0;
        for (; pre[k]; k++) nm[k] = pre[k];
        for (uint32_t j = 0; j < nl; j++) nm[k + j] = s->name[j];
        nm[k + nl] = 0;
        h->name = ob_str(&shstr, nm);
        h->type = 4;                                  /* SHT_RELA */
        h->flags = SHF_INFO_LINK_ | (s->group ? SHF_GROUP_ : 0);
        h->link = (uint32_t)symtab_idx;
        h->info = (uint32_t)(i + ngroups);
        h->align = 8;
        h->entsize = 24;
        ob_align(&out, 8);
        h->off = out.n;
        for (int r = 0; r < s->nrel; r++) {
            ORel *rl = &s->rel[r];
            ob64(&out, rl->off);
            ob64(&out, ((unsigned long long)(uint32_t)map[rl->sym] << 32) | (uint32_t)rl->type);
            ob64(&out, (unsigned long long)rl->addend);
        }
        h->size = (unsigned long long)s->nrel * 24;
    }

    /* symbol table */
    ob_align(&out, 8);
    sh[symtab_idx].name = ob_str(&shstr, ".symtab");
    sh[symtab_idx].type = 2;                          /* SHT_SYMTAB */
    sh[symtab_idx].off = out.n;
    sh[symtab_idx].link = (uint32_t)strtab_idx;
    sh[symtab_idx].info = (uint32_t)first_global;
    sh[symtab_idx].align = 8;
    sh[symtab_idx].entsize = 24;
    for (int i = 0; i < 24; i++) ob8(&out, 0);        /* null symbol */
    ob32(&out, ob_str(&str, o_basename(obj_srcname ? obj_srcname : "")));
    ob8(&out, 4);                                     /* STB_LOCAL, STT_FILE */
    ob8(&out, 0);
    ob16(&out, 0xFFF1);                               /* SHN_ABS */
    ob64(&out, 0);
    ob64(&out, 0);
    for (int k = 0; k < nord; k++) {
        OSym *s = &syms[order[k]];
        int bind = s->bind == OBJ_GLOBAL ? 1 : s->bind == OBJ_WEAK ? 2 : 0;
        int type = s->type == OBJ_SECTION_SYM ? 3 : s->type == OBJ_FUNC ? 2 : s->type == OBJ_OBJECT ? 1 :
                   s->type == OBJ_TLSOBJ ? 6 : 0;
        ob32(&out, (s->name && s->name[0]) ? ob_str(&str, s->name) : 0);
        ob8(&out, (uint32_t)((bind << 4) | type));
        ob8(&out, (uint32_t)(s->vis & 3));            /* STV_* (st_other) */
        /* 0 = SHN_UNDEF; SHN_ABS / SHN_COMMON for the assembler */
        ob16(&out, s->sec == OBJ_SEC_ABS ? 0xFFF1 : s->sec == OBJ_SEC_COMMON ? 0xFFF2 : s->sec <= OBJ_SEC_GROUP ? (uint32_t)(OBJ_SEC_GROUP - s->sec) :
                   (uint32_t)(s->sec ? s->sec + ngroups : 0));
        ob64(&out, s->value);
        ob64(&out, s->size);
    }
    sh[symtab_idx].size = (unsigned long long)(nord + 2) * 24;

    /* string tables */
    sh[strtab_idx].name = ob_str(&shstr, ".strtab");
    sh[shstr_idx].name = ob_str(&shstr, ".shstrtab");
    sh[strtab_idx].type = 3;
    sh[strtab_idx].off = out.n;
    sh[strtab_idx].size = str.n;
    sh[strtab_idx].align = 1;
    ob_bytes(&out, str.d, str.n);
    sh[shstr_idx].type = 3;
    sh[shstr_idx].off = out.n;
    sh[shstr_idx].size = shstr.n;
    sh[shstr_idx].align = 1;
    ob_bytes(&out, shstr.d, shstr.n);

    /* section header table */
    ob_align(&out, 8);
    uint32_t shoff = out.n;
    for (int i = 0; i < shnum; i++) {
        OShdr *h = &sh[i];
        ob32(&out, h->name);
        ob32(&out, h->type);
        ob64(&out, h->flags);
        ob64(&out, 0);                                /* sh_addr */
        ob64(&out, h->off);
        ob64(&out, h->size);
        ob32(&out, h->link);
        ob32(&out, h->info);
        ob64(&out, h->align);
        ob64(&out, h->entsize);
    }

    /* ELF header */
    uint8_t *e = out.d;
    e[0] = 0x7F; e[1] = 'E'; e[2] = 'L'; e[3] = 'F';
    e[4] = 2;                                         /* ELFCLASS64 */
    e[5] = 1;                                         /* little endian */
    e[6] = 1;                                         /* EV_CURRENT */
    e[7] = 0;                                         /* System V ABI */
    OBuf hb; hb.d = 0; hb.n = 0; hb.cap = 0;
    ob16(&hb, 1);                                     /* ET_REL */
    ob16(&hb, 62);                                    /* EM_X86_64 */
    ob32(&hb, 1);
    ob64(&hb, 0);                                     /* e_entry */
    ob64(&hb, 0);                                     /* e_phoff */
    ob64(&hb, shoff);
    ob32(&hb, 0);                                     /* e_flags */
    ob16(&hb, 64);                                    /* e_ehsize */
    ob16(&hb, 0);                                     /* e_phentsize */
    ob16(&hb, 0);                                     /* e_phnum */
    ob16(&hb, 64);                                    /* e_shentsize */
    ob16(&hb, (uint32_t)shnum);
    ob16(&hb, (uint32_t)shstr_idx);
    for (uint32_t i = 0; i < hb.n; i++) e[16 + i] = hb.d[i];

    if (size) *size = out.n;
    return out.d;
}
