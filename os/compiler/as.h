/* as.h -- the internals of the OS's assembler (as_*.c).
 *
 *   as -f bin|elf64 [-D NAME[=VAL]]... [-I DIR/]... SRC -o OUT
 *
 * A NASM-syntax assembler whose output is byte-identical to nasm 3.02 for the
 * subset the tree uses.  The flow:
 *   as_pp.c     the preprocessor (%define, %macro, %if, %rep, %include ...);
 *               it hands out one expanded line at a time
 *   as_expr.c   the line tokenizer, expressions (parsed once into trees,
 *               evaluated every pass) and the symbol table
 *   as_parse.c  a line -> a statement (label, times, prefixes, instruction or
 *               directive, operands)
 *   as_enc.c    operand matching against the instruction templates
 *               (as_tab.c) and x86 encoding
 *   as_main.c   the driver: the passes (pass 1 interleaved with the
 *               preprocessor so %if can read earlier equ's, then more passes
 *               over the statement list until no label moves, then the
 *               output pass), sections and directives
 *   as_out.c    the flat binary and the ELF64 relocatable writers
 */
#ifndef AS_H
#define AS_H

#include "asld.h"

/* the characters of a symbol's name: the first one, the others */
static inline int is_idstart(int c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '.' || c == '?' || c == '@';
}
static inline int is_idchar(int c)
{
    return is_idstart(c) || (c >= '0' && c <= '9') || c == '$' || c == '#' || c == '~';
}

/* ------------------------------------------------------------------ */
/* diagnostics */
extern const char *as_file;     /* the current file and line, for messages */
extern int         as_line;
extern int         as_errors;
void as_error(const char *a, const char *b, const char *c);
void as_warn(const char *a, const char *b, const char *c);
void as_fatal(const char *a, const char *b, const char *c);

/* ------------------------------------------------------------------ */
/* the preprocessor (as_pp.c) */
void  pp_init(const char *srcpath);
void  pp_define_cmdline(const char *def);        /* "NAME" or "NAME=VALUE" */
void  pp_add_incdir(const char *dir);
char *pp_getline(const char **file, int *line);  /* the next expanded line, 0 at the end */
char *pp_find_include(const char *name);          /* incbin: the path, or 0 */

/* ------------------------------------------------------------------ */
/* registers */
enum {
    RC_NONE = 0,
    RC_GPR8,      /* al cl dl bl spl bpl sil dil r8b..r15b */
    RC_GPR8H,     /* ah ch dh bh */
    RC_GPR16,
    RC_GPR32,
    RC_GPR64,
    RC_SEG,       /* es cs ss ds fs gs (num 0-5) */
    RC_CR,
    RC_DR,
    RC_RIP
};
typedef struct RegInfo RegInfo;
struct RegInfo {
    const char *name;
    int cls;
    int num;       /* 0-15 */
    int size;      /* bytes */
};
extern const RegInfo as_regs[];
int reg_lookup(const char *s, u64 n);          /* index into as_regs, or -1 */

/* ------------------------------------------------------------------ */
/* sections */
typedef struct Reloc Reloc;
struct Reloc {
    u64    offset;
    int    type;          /* R_X86_64_* */
    int    symidx;        /* filled by the ELF writer */
    struct Sym *sym;      /* an external (or forced) symbol, or 0 */
    int    sec;           /* else the section (its section symbol) */
    i64    addend;
};

typedef struct Section Section;
struct Section {
    char   *name;
    int     nobits;
    int     alloc, exec, write;
    u64     align;        /* sh_addralign */
    int     tls;
    u64     size;         /* size in the current pass */
    u64     lastsize;
    Buf     data;         /* the output pass */
    Reloc  *relocs;
    int     nrelocs, caprelocs;
    int     index;        /* ELF section header index */
};
extern Section **as_secs;
extern int       as_nsecs;

/* ------------------------------------------------------------------ */
/* symbols */
enum { SYM_UNDEF = 0, SYM_LABEL, SYM_EQU, SYM_EXTERN };

typedef struct Val Val;
struct Val {
    i64  off;
    int  seg;            /* -1 absolute, else a section index */
    int  scoef;          /* coefficient of the section term (0 or 1 when valid) */
    struct Sym *ext;     /* an external symbol term */
    int  ecoef;
    int  r1, s1, r2, s2; /* register terms (reg index, scale), -1 = none */
    int  unknown;        /* uses a symbol not (yet) defined */
    int  bad;            /* not representable */
};

typedef struct Expr Expr;

typedef struct Sym Sym;
struct Sym {
    char  *name;
    int    kind;          /* SYM_* */
    int    global;
    int    defpass;       /* the last pass that defined it (0 = never) */
    int    seg;           /* SYM_LABEL: section; SYM_EQU: from the value */
    i64    off;
    Val    val;           /* SYM_EQU */
    int    order;         /* definition order (ELF strtab), -1 = not yet */
    int    elftype;       /* global name:function / :data */
    u64    elfsize;
    int    symidx;        /* ELF symbol index */
    u32    strofs;
    int    referenced;
};
Sym  *sym_get(const char *name, u64 n);        /* find or create */
extern Sym **as_symorder;                       /* in definition order */
extern int   as_nsymorder;
void  sym_note_order(Sym *s);
void  sym_move_order(Sym *s);                    /* to the end (an extern being defined) */

/* ------------------------------------------------------------------ */
/* the line tokenizer and expressions (as_expr.c) */
enum {
    TK_EOL = 0, TK_ID, TK_NUM, TK_STR, TK_DOLLAR, TK_DOLLAR2,
    TK_PLUS, TK_MINUS, TK_STAR, TK_SLASH, TK_SLASH2, TK_PERCENT, TK_PERCENT2,
    TK_SHL, TK_SHR, TK_SAR, TK_AND, TK_OR, TK_XOR, TK_TILDE, TK_NOT,
    TK_LPAREN, TK_RPAREN, TK_LBRACK, TK_RBRACK, TK_COMMA, TK_COLON,
    TK_EQ, TK_NE, TK_LT, TK_LE, TK_GT, TK_GE, TK_CMP3, TK_LAND, TK_LOR, TK_LXOR,
    TK_QUEST, TK_OTHER
};
typedef struct Tok Tok;
struct Tok {
    int         kind;
    const char *s;        /* the text (TK_ID: name; TK_STR: the bytes) */
    u64         n;        /* its length */
    u64         num;      /* TK_NUM */
};
typedef struct TokList TokList;
struct TokList {
    Tok *t;
    int  n;
    int  pos;
};
int  tokenize(const char *line, TokList *out);   /* 0 on success */

enum { EX_NUM = 1, EX_SYM, EX_HERE, EX_BASE, EX_REG, EX_UN, EX_BIN, EX_COND };
struct Expr {
    int   kind;
    int   op;             /* TK_* operator */
    i64   num;
    Sym  *sym;
    int   reg;
    Expr *a, *b, *c;
};
Expr *parse_expr(TokList *tl, int allow_regs);  /* 0 on a syntax error (reported) */
void  eval_expr(Expr *e, Val *out);
void  val_abs(Val *v, i64 n);
int   val_is_abs(Val *v);                       /* absolute, no registers, known */
int   val_is_simple(Val *v);                    /* absolute, no registers (maybe unknown) */
const char *local_name(const char *s, u64 n);   /* .x -> prevlabel.x */
extern char *as_prevlabel;

/* evaluation context (as_main.c sets them) */
extern int as_cur_sec;     /* current section index, -1 = none yet (bin/elf default .text) */
extern u64 as_cur_off;     /* the current offset in the section */
extern u64 as_here;        /* $: the offset where the statement (with its times) starts */
extern int as_pass;        /* 1, 2, ... */
extern int as_final;       /* the output pass */
extern int as_bits;        /* 16, 32, 64 */
extern int as_fmt_elf;     /* 1: elf64, 0: bin */
int  as_cur_section(void); /* creates the default section if needed */

/* ------------------------------------------------------------------ */
/* statements (as_parse.c) */
enum {
    ST_NONE = 0, ST_INSN, ST_DATA, ST_RES, ST_EQU, ST_BITS, ST_SECTION, ST_ORG,
    ST_DEFAULT, ST_GLOBAL, ST_EXTERN, ST_ALIGN, ST_INCBIN, ST_SECTALIGN, ST_CPU
};
enum { OP_NONE = 0, OP_REG, OP_MEM, OP_IMM, OP_FAR };
enum { JK_NONE = 0, JK_SHORT, JK_NEAR, JK_FAR };

typedef struct Opnd Opnd;
struct Opnd {
    int   type;
    int   size;           /* explicit operand size in bytes, 0 = none */
    int   reg;            /* OP_REG */
    Expr *e;              /* OP_IMM value, OP_MEM address, OP_FAR offset */
    Expr *seg;            /* OP_FAR segment */
    int   segovr;         /* OP_MEM: segment register index or -1 */
    int   dispsize;       /* OP_MEM: [byte/word/dword/qword ...], 0 = none */
    int   rel;            /* OP_MEM: 1 rel, 0 abs, -1 default */
    int   nosplit;
    int   strict;
    int   jk;             /* JK_* (short/near/far) */
};

typedef struct DItem DItem;
struct DItem {
    int   isstr;
    const u8 *s;          /* string bytes */
    u64   n;
    Expr *e;
};

typedef struct Stmt Stmt;
struct Stmt {
    int    kind;
    const char *file;
    int    line;
    Sym   *label;
    Expr  *times;
    /* ST_INSN */
    int    mnem;          /* index into the mnemonic table */
    int    prefix[6];
    int    nprefix;
    Opnd   op[4];
    int    nop;
    /* ST_DATA / ST_RES */
    int    unit;          /* 1 2 4 8 10 16 */
    DItem *items;
    int    nitems;
    Expr  *count;         /* ST_RES, ST_ALIGN, ST_BITS, ST_ORG, ST_SECTALIGN */
    Expr  *fill;          /* ST_ALIGN: 0 = nop / resb */
    int    alignb;
    /* ST_SECTION, ST_DEFAULT, ST_GLOBAL, ST_EXTERN, ST_INCBIN */
    int    secidx;
    int    ival;
    Sym  **syms;
    int    nsyms;
    char  *path;
    u8    *incdata;
    u64    inclen;
    Expr  *incskip, *inclen_e;
    /* per pass */
    u64    lastsize;
};
Stmt *parse_line(const char *line, const char *file, int lineno);

/* prefixes (Stmt.prefix) */
enum {
    PF_NONE = 0, PF_LOCK, PF_REP, PF_REPE, PF_REPNE, PF_O16, PF_O32, PF_O64, PF_A16, PF_A32, PF_A64,
    PF_ES, PF_CS, PF_SS, PF_DS, PF_FS, PF_GS, PF_WAIT
};

/* ------------------------------------------------------------------ */
/* instructions (as_tab.c, as_enc.c) */
int  mnem_lookup(const char *s, u64 n);        /* -1 if not a mnemonic */
const char *mnem_name(int m);
/* encode st into out (at most 32 bytes); returns the length, or -1 after an
 * error.  With as_final set it also records relocations in the section. */
int  encode_insn(Stmt *st, u8 *out);
/* write a value of n bytes at out (data and immediates): resolves the value
 * or records a relocation at section offset `at` (output pass only) */
void emit_value(u8 *out, Val *v, int n, u64 at, int pcrel, int signed_reloc, u64 pcbase);

/* ------------------------------------------------------------------ */
/* output (as_out.c) */
void out_bin(const char *path, u64 org);
void out_elf64(const char *path, const char *srcname);
void sec_add_reloc(Section *s, u64 off, int type, Sym *sym, int sec, i64 addend);

enum { R_X86_64_NONE = 0, R_X86_64_64 = 1, R_X86_64_PC32 = 2, R_X86_64_PLT32 = 4, R_X86_64_32 = 10,
       R_X86_64_32S = 11, R_X86_64_16 = 12, R_X86_64_PC16 = 13, R_X86_64_8 = 14, R_X86_64_PC8 = 15,
       R_X86_64_PC64 = 24 };

#endif /* AS_H */
