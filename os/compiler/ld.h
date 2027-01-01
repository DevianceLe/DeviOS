/* ld.h -- the internals of the OS's linker (ld_*.c).
 *
 *   ld -T SCRIPT [-m elf_x86_64] [--oformat binary] [-e ENTRY] OBJS... -o OUT
 *   ld -static [-e _start] [-L DIR]... INPUTS... -o OUT
 *      INPUTS: objects, archives (lib.a, -lNAME, -l:FILE), --start-group ..
 *      --end-group, --whole-archive / --no-whole-archive, -u SYM
 *
 * Links ELF64 x86-64 relocatable objects (gcc, nasm, the OS's cc and as)
 * and GNU/SysV archives of them into a static executable or a flat binary.
 * adds archives, weak/strong/common resolution with
 * GNU ld's rules, TLS (PT_TLS, TPOFF, GOTTPOFF relaxed to local-exec), a
 * GOT for GOTPCREL, COMDAT groups, init/fini arrays and the symbols GNU
 * ld defines for a static program (docs/ports-linker.md).  With a linker script (the
 * subset kernel/linker.ld and compiler/linker.ld use) the output matches
 * GNU ld 2.47 byte for byte: input sections are placed in script order,
 * SHF_MERGE sections are merged the way BFD merges them (duplicates and
 * string tails shared), code gaps are filled with the same NOPs.  Without
 * a script it lays a program out at 0x400000 for Linux.
 * (cc-dwarf) Debug information: the inputs' .debug_* sections (not allocated,
 * not compressed) go into the output as GNU ld puts them, one output section for each name,
 * at address 0 after everything that is loaded; a relocation in them to a
 * section that was dropped (a COMDAT copy) or to an undefined symbol writes
 * 0 instead of failing.  -S / --strip-debug (and -s / --strip-all, which
 * keep the symbol table here) leave them out.  The loaded image is the
 * same with them or without them.
 *
 *   ld_main.c    the command line, reading objects, symbols, the driver
 *   ld_script.c  the linker script: parsing and the layout walk
 *   ld_merge.c   SHF_MERGE sections (BFD's algorithm)
 *   ld_out.c     relocations, the ELF executable and the flat binary */
#ifndef LD_H
#define LD_H

#include "asld.h"

static inline u64 align_up(u64 v, u64 a)
{
    if (a <= 1) return v;
    return (v + a - 1) / a * a;
}

/* ELF constants */
#define SHT_PROGBITS 1
#define SHT_SYMTAB   2
#define SHT_STRTAB   3
#define SHT_RELA     4
#define SHT_NOBITS   8
#define SHT_NOTE     7
#define SHT_GROUP    17
#define SHF_WRITE    1
#define SHF_ALLOC    2
#define SHF_EXEC     4
#define SHF_MERGE    0x10
#define SHF_STRINGS  0x20
#define SHF_TLS      0x400
#define SHN_UNDEF    0
#define SHN_ABS      0xfff1
#define SHN_COMMON   0xfff2
#define STB_LOCAL    0
#define STB_GLOBAL   1
#define STB_WEAK     2
#define STT_NOTYPE   0
#define STT_OBJECT   1
#define STT_FUNC     2
#define STT_SECTION  3
#define STT_FILE     4
#define STT_TLS      6
#define STT_GNU_IFUNC 10
#define SHF_GROUP    0x200
#define STV_HIDDEN   2

typedef struct IFile IFile;
typedef struct ISec ISec;
typedef struct LSym LSym;
typedef struct GSym GSym;
typedef struct OSec OSec;
typedef struct MEnt MEnt;
typedef struct MGroup MGroup;

/* an input section */
struct ISec {
    IFile *file;
    int    idx;            /* section header index in its file */
    char  *name;
    u32    type;
    u64    flags;
    u64    size;           /* after merging */
    u64    rawsize;        /* as read */
    u64    align;
    u64    entsize;
    u8    *data;           /* contents (0 for NOBITS) */
    OSec  *out;            /* the output section, 0 = not placed */
    int    discard;        /* placed in /DISCARD/ */
    int    excluded;       /* merged away: takes no space */
    u64    outoff;         /* offset in the output section */
    u8    *rela;           /* its .rela section's entries */
    u64    nrela;
    /* SHF_MERGE */
    MGroup *mg;
    ISec   *repr;          /* the section that holds the group's contents */
    u64    *mapofs;        /* blob start offsets (ascending), nmap of them */
    MEnt  **mapent;
    u64     nmap;
};

/* an input symbol */
struct LSym {
    char  *name;
    int    bind;
    int    type;
    int    other;
    int    shndx;
    u64    value;
    u64    size;
    ISec  *sec;            /* defined in this section (0: undefined/abs/common) */
    GSym  *g;              /* a global: its entry in the global table */
};

/* an input object file */
struct IFile {
    char  *name;
    u8    *data;
    u64    len;
    ISec  *secs;
    int    nsecs;
    LSym  *syms;
    int    nsyms;
    int    firstglobal;
    char  *filesym;        /* the FILE symbol's name, or 0 */
    int    linked;         /* its symbols are in the output symtab already */
    char  *member;         /* an archive member: its name in the archive (else 0) */
    int    index;          /* its place in ld_files */
    int   *lgot;           /* GOT slots of its local symbols (2 per symbol: address, tpoff), 0 = none */
};

/* a global symbol */
struct GSym {
    char  *name;
    int    defined;        /* 0 undefined, 1 defined in an object, 2 by the script, 3 common */
    int    bind;
    int    type;
    int    other;          /* visibility; hidden ones become locals */
    IFile *cfile;          /* a common symbol: the file whose COMMON holds it */
    u64    size;
    ISec  *sec;            /* defined in an input section */
    u64    value;          /* section offset (sec), or the address */
    int    abs;            /* absolute (SHN_ABS, or a script number) */
    OSec  *osec;           /* script symbols: the output section it belongs to */
    int    referenced;
    int    provide;        /* defined by PROVIDE (only if referenced) */
    int    order;          /* first-seen order */
    u64    final;          /* the address after layout */
    int    outidx;         /* index in the output symtab */
    IFile *dfile;          /* the object that defines it */
    IFile *rfile;          /* the first object that refers to it */
    int    got, gottp;     /* GOT slot + 1 of its address / its TP offset, 0 = none */
    int    undef_reported;
};

/* an output section */
struct OSec {
    char  *name;
    int    nobits;         /* NOBITS (no input had contents, or NOLOAD) */
    int    noload;
    u64    flags;
    u64    align;
    u64    vma;
    u64    lma;
    u64    size;
    ISec **in;
    int    nin, capin;
    int    used;           /* keep it in the output */
    int    index;          /* its ELF section header index */
    u64    fileoff;
    u8    *data;           /* the bytes (size of them), PROGBITS only */
    /* data statements (BYTE/SHORT/LONG/QUAD) recorded during layout */
    u64   *dofs;
    u64   *dval;
    int   *dsz;
    int    ndata, capdata;
    int    dbg;            /* (cc-dwarf) made by script_place_debug() */
};

/* merging */
struct MEnt {
    const u8 *str;         /* the blob's bytes */
    u32    len;            /* with the terminating NUL (strings) */
    u32    hash;
    u32    alignment;      /* 0 = merged into another entry */
    u64    index;          /* its offset in the merged contents */
    MEnt  *suffix;
    MEnt  *next;           /* in first-insertion order */
};

struct MGroup {
    u64     flags;         /* SHF_MERGE | SHF_STRINGS bits */
    u64     entsize;
    u64     align;
    OSec   *out;
    ISec  **secs;
    int     nsecs, capsecs;
    MEnt  **table;         /* open-addressing hash table */
    u32     tcap;
    u32     count;
    MEnt   *first, *last;
    ISec   *repr;
    MGroup *next;
};

/* ld_main.c */
extern IFile **ld_files;
extern int     ld_nfiles;
extern OSec  **ld_osecs;
extern int     ld_nosecs;
extern GSym  **ld_gsyms;          /* in first-seen order */
extern int     ld_ngsyms;
extern int     ld_errors;
extern const char *ld_entry;
extern u64 ld_stack_size;      /* -z stack-size=N: PT_GNU_STACK's p_memsz, 0 if not given */
extern int     ld_program;        /* no -T: a Linux static program (the built-in script) */
void   ld_error(const char *a, const char *b, const char *c);
GSym  *gsym_get(const char *name);
GSym  *gsym_find(const char *name);
OSec  *osec_new(const char *name);
void   osec_add(OSec *o, ISec *s);
int    glob_match(const char *pat, const char *s);

/* ld_script.c */
int    script_parse(const char *path, const char *text);
void   script_assign_sections(void);   /* input sections -> output sections */
void   script_layout(void);            /* addresses and symbol values */
void   script_place_debug(void);       /* (cc-dwarf) the .debug_* sections no statement took, after the layout */
extern int ld_strip_debug;             /* -S / --strip-debug / -s / --strip-all */
int    is_debug_section(ISec *s);

/* ld_merge.c */
void   merge_sections(void);
int   *global_order(int *count);   /* ld_gsyms indexes in GNU ld's hash-table order */
u64    merge_offset(ISec **psec, u64 offset);   /* an input offset -> offset in *psec (the repr) */
void   merge_fill(ISec *repr, u8 *out);          /* the merged contents of a group's repr */

/* ld_out.c */
void   prepare_got(void);                   /* GOT slots for GOTPCREL/GOTTPOFF; before section assignment */
int    tls_has_sections(void);
u64    isec_addr(ISec *s);
u64    lsym_addr(IFile *f, LSym *s, int *ok);
void   apply_relocs(void);
void   build_contents(void);
void   write_elf(const char *path);
void   write_binary(const char *path);

#endif /* LD_H */
