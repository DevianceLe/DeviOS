/* cc.h -- the shared header for the DeviOS C compiler.
 *
 * Everything the compiler is made of includes this: the lexer (lex.c), the
 * parser (parse.c), the codegen (codegen.c), the driver, the OS runtime
 * (runtime.c) and the host runtime (host_runtime.c).  It holds three things:
 *
 *   1. the syscall wrapper prototypes -- the six int 0x80 services a ring-3
 *      program calls.  runtime.c defines them as int 0x80 wrappers (on the OS);
 *      host_runtime.c defines the same six as plain C (on the host) so lex /
 *      parse / codegen can be unit-tested without QEMU.
 *   2. the token set the lexer produces and the parser consumes.
 *   3. the AST node types the parser builds and the codegen walks.
 *
 * Later tasks extend this header ADDITIVELY (append token / AST cases); existing
 * enumerators and struct fields are never renamed or reordered.
 *
 * The C subset (see the design spec): 8/16/32-bit ints, pointers, arrays,
 * structs, functions, control flow, arithmetic/bitwise/compare, casts,
 * globals/statics, recursion, static inline, aligned/packed, volatile, inline
 * asm.  No float, no varargs, no long long. */
#ifndef CC_H
#define CC_H

#include "stdint.h"

/* ------------------------------------------------------------------ */
/* 1. syscall wrappers (int 0x80).  eax = call number; args in
 *    ebx, ecx, edx, esi, edi, ebp; return in eax.
 *      0 print(str)            1 read_file(path, buf, &len)
 *      2 list_dir(dir, names, max)   3 alloc(size) -> ptr
 *      4 free(ptr)             5 exit(code)
 * ------------------------------------------------------------------ */
uint32_t syscall_print(const char *s);
uint32_t syscall_read_file(const char *path, char *buf, uint32_t *len);
int      syscall_list_dir(const char *dir, char names[][64], int max);
void    *syscall_alloc(uint32_t size);
void     syscall_free(void *p);
void     syscall_exit(int code);

/* the compiler's own bump heap, implemented over syscall_alloc (kalloc). */
void     heap_init(void);
void    *heap_alloc(uint32_t size);
void     heap_free(void *p);   /* no-op: kalloc never reclaims */

/* Include-path bases the preprocessor resolves #include against: <...> comes
 * from cc_builtin_inc (the compiler's built-in include dir, e.g. "compiler" on
 * the host or "/compiler" on the OS), "..." from cc_src_inc (the source dir). */
extern const char *cc_builtin_inc;
extern const char *cc_src_inc;

/* ------------------------------------------------------------------ */
/* 2. tokens.  A single flat enum: every keyword and every operator /
 *    punctuation mark is its own enumerator, so the lexer emits one kind per
 *    token and the parser switches on it directly. */
typedef enum {
    TOK_EOF = 0,

    /* literals + identifiers */
    TOK_IDENT,          /* identifier                       text = name        */
    TOK_INTLIT,         /* integer literal                  ival = value       */
    TOK_STRLIT,         /* string literal "..."             sval/slen = bytes  */
    TOK_CHARLIT,        /* character literal 'x'            ival = value       */

    /* keywords */
    TOK_VOID, TOK_CHAR, TOK_INT,
    TOK_SIGNED, TOK_UNSIGNED, TOK_SHORT, TOK_LONG,
    TOK_STATIC, TOK_INLINE, TOK_CONST, TOK_VOLATILE,
    TOK_STRUCT, TOK_UNION, TOK_TYPEDEF, TOK_ENUM,
    TOK_IF, TOK_ELSE, TOK_FOR, TOK_WHILE, TOK_DO,
    TOK_SWITCH, TOK_CASE, TOK_DEFAULT,
    TOK_BREAK, TOK_CONTINUE, TOK_RETURN, TOK_GOTO,
    TOK_SIZEOF, TOK_EXTERN,
    TOK_ATTRIBUTE,      /* __attribute__ */
    TOK_ASM,            /* __asm__ / asm */

    /* operators + punctuation */
    TOK_LPAR, TOK_RPAR,             /* ( ) */
    TOK_LBRACE, TOK_RBRACE,         /* { } */
    TOK_LBRACK, TOK_RBRACK,         /* [ ] */
    TOK_SEMI,                       /* ; */
    TOK_COMMA,                      /* , */
    TOK_COLON, TOK_QUESTION,        /* :  ? */
    TOK_DOT, TOK_ARROW,             /* .  -> */
    TOK_AMP, TOK_STAR, TOK_PLUS, TOK_MINUS, TOK_TILDE, TOK_BANG,
    TOK_SLASH, TOK_PCT,
    TOK_LT, TOK_GT, TOK_LE, TOK_GE, TOK_EQ, TOK_NE,
    TOK_LAND, TOK_LOR, TOK_BANGAND, TOK_BANGOR,   /* && || !& !| (taken) */
    TOK_AND, TOK_OR, TOK_XOR,
    TOK_SHL, TOK_SHR,
    TOK_INC, TOK_DEC,               /* ++ -- */
    TOK_ASSIGN,
    TOK_PLUSASSIGN, TOK_MINUSASSIGN, TOK_STARASSIGN, TOK_SLASHASSIGN,
    TOK_PCTASSIGN, TOK_AMPASSIGN, TOK_ORASSIGN, TOK_XORASSIGN,
    TOK_SHLASSIGN, TOK_SHRASSIGN,
    TOK_COUNT,

    TOK_ELLIPSIS,                   /* ...  (x86-64 lexer only) */

    TOK_FLTLIT                      /* floating constant (x86-64 lexer only): text/slen = its
                                     * spelling without the suffix, lflags CC_LIT_F / CC_LIT_L */
} TokenKind;

typedef struct {
    TokenKind   kind;
    const char *text;   /* identifier / keyword source text (NUL-terminated) */
    uint32_t    ival;   /* integer / char literal value */
    const char *sval;   /* string literal bytes (not NUL-terminated) */
    uint32_t    slen;   /* string literal byte count */
    int         line;   /* 1-based source line */

    unsigned long long ival64;  /* integer / char literal, full 64-bit value */
    int         lflags;         /* integer literal suffix / base: CC_LIT_* */
    const char *file;           /* source file the token came from */
    int         pack;           /* (round 5) the #pragma pack value in force here, 0 = none */
} Token;

/* ------------------------------------------------------------------ */
/* 3. types.  A Type describes a scalar / pointer / array / struct / func
 *    type.  Types are heap-allocated (heap_alloc) and shared. */
typedef enum {
    T_void = 0,
    T_char, T_schar, T_uchar,
    T_short, T_ushort,
    T_int, T_uint,
    T_long, T_ulong,
    T_ptr,          /* pointer to *ptr_to */
    T_array,        /* array of *elem, arr_len elements (0 = incomplete) */
    T_struct,       /* struct / union, strct holds the layout */
    T_func          /* function, fret = return type, fparams = param list */
} TypeKind;

typedef struct Type Type;
typedef struct Node Node;
typedef struct StructDef StructDef;
typedef struct Field Field;

struct Type {
    TypeKind  kind;
    uint32_t  size;       /* bytes (0 for incomplete array / func) */
    uint32_t  align;      /* required alignment */
    int       is_signed;  /* for the integer kinds */
    int       is_volatile;
    int       is_const;
    Type     *ptr_to;     /* T_ptr: the pointee */
    Type     *elem;       /* T_array: the element type */
    uint32_t  arr_len;    /* T_array: element count (0 = incomplete) */
    StructDef *strct;     /* T_struct: the layout */
    Type     *fret;       /* T_func: return type */
    Node     *fparams;    /* T_func: parameter list (N_param chain) */

    int       fproto;     /* T_func: declared with a prototype */
    int       fvariadic;  /* T_func: the parameter list ends in ... */
    int       is_enum;    /* an enum type (int or unsigned int underneath) */

    int       is_bool;    /* _Bool: kind T_uchar; a conversion to it yields 0 / 1 */
    int       is_i128;    /* __int128: kind T_long / T_ulong, size and alignment 16 */
    int       is_float;   /* float / double / long double (size 4 / 8 / 16 in `size`, kind
                           * T_uint / T_ulong): round 4 had declarations only; round 5
                           *  computes with float and double (SSE), and with
                           * long double under -mlong-double-64 (8 bytes); a 16-byte long
                           * double value is still an error */

    int       is_ldbl;    /* long double (with is_float) */
    struct CcSym *vla;    /* a variable length array type (size 0 here): the hidden local
                           * (unsigned long) holding its size in bytes, set where the type
                           * is declared */
    uint32_t    talign;   /* (round 5) aligned(N) on a typedef: its alignment, 0 = the type's own */

    void     *dvl;        /* x86-64 front end, an enum type: its .note.dvlayout entry
                           * (parse64.c), 0 = none */
};

/* a struct / union definition: an ordered list of fields + its layout */
struct Field {
    const char *name;     /* field name (NUL-terminated) */
    Type       *type;     /* field type */
    uint32_t    offset;   /* byte offset within the struct */
    int         packed;   /* this field is packed (unaligned) */
    Field      *next;

    uint32_t    align_attr; /* aligned(N) on this member, 0 = none */

    int         bit_width;  /* a bit-field: its width (1..64), 0 = not a bit-field */
    int         bit_off;    /* a bit-field: its first bit within the storage unit at offset */
    int         bit_unit;   /* a bit-field: the storage unit read and written, 1/2/4/8 bytes;
                             * (round 5) 9: a packed one over 9 bytes (8 + 1) */
    int         is_bitfield;/* declared with ':' (also an unnamed or zero-width one) */
};

struct StructDef {
    const char *tag;      /* struct tag (may be NULL for anonymous) */
    int         is_union; /* 1 = union, 0 = struct */
    int         packed;   /* __attribute__((packed)) on the whole type */
    uint32_t    size;     /* total bytes */
    uint32_t    align;    /* required alignment */
    Field      *fields;   /* first field (NULL if empty) */
    int         nfields;

    int         complete;   /* x86-64 front end: the body has been seen */
    uint32_t    align_attr; /* aligned(N) on the type, 0 = none */
    uint32_t    pack;       /* (round 5) #pragma pack(N) at its body: members align to at most N */

    void       *dvl;        /* x86-64 front end: its .note.dvlayout entry (parse64.c), 0 = none */
};

/* ------------------------------------------------------------------ */
/* 4. AST nodes.  A tagged union: kind selects which union member is live. */
typedef enum {
    N_prog = 0,       /* translation unit: decls = chain of top-level decls */
    N_func,           /* function definition */
    N_param,          /* function parameter */
    N_vardecl,        /* variable declaration (global or local) */
    N_typedef,        /* typedef */
    N_structdecl,     /* struct / union type definition */

    /* statements */
    N_block,          /* { stmts } */
    N_if,             /* if (cond) then else */
    N_for,            /* for (init; cond; step) body */
    N_while,          /* while (cond) body */
    N_do,             /* do body while (cond) */
    N_switch,         /* switch (cond) body */
    N_case,           /* case value: stmt */
    N_default,        /* default: stmt */
    N_break,
    N_continue,
    N_return,         /* return expr; */
    N_exprstmt,       /* expr; */
    N_nullstmt,       /* ; */
    N_goto,
    N_label,

    /* expressions */
    N_ident,          /* identifier reference (sym = declared symbol) */
    N_intlit,         /* integer literal */
    N_strlit,         /* string literal */
    N_charlit,        /* character literal */
    N_binop,          /* a <op> b */
    N_unop,           /* <op> a */
    N_assign,         /* a <op>= b  (op == ASSIGN for plain =) */
    N_ternary,        /* a ? b : c */
    N_comma,          /* a , b */
    N_call,           /* f(args...) */
    N_index,          /* a[b]  (array subscript / pointer index) */
    N_member,         /* a.b  or  a->b */
    N_cast,           /* (type) a */
    N_sizeof_type,    /* sizeof(type) */
    N_sizeof_expr,    /* sizeof a */
    N_addr,           /* &a */
    N_deref,          /* *a */
    N_preinc,         /* ++a / --a */
    N_postinc,        /* a++ / a-- */

    /* inline asm: __asm__ [volatile] ( template : outputs : inputs [: clobbers ] ) N_asm holds the template in
 * sval/slen and an operand chain in `params` (outputs first, then inputs -- that order is what %0/%1/...
 * index). Each operand is an N_asmop whose `name` is the constraint text ("=a", "a", "Nd", "m", "0", ...),
 * whose `a` is the C expression / lvalue, and whose `op` is 1 for an output ("=" prefix) or 0 for an input.
 * `asm_clobbers` holds the clobber strings. */
    N_asm,
    N_asmop,
    N_count,

    N_memzero,        /* zero the local `sym` (before a brace initializer) */
    N_atomic,         /* __atomic_{add,sub}_fetch(a, b, ...): op = OP_ADD/OP_SUB */
    N_frameaddr,      /* __builtin_frame_address(0): this function's frame pointer */

    N_intrin,         /* a machine intrinsic: op = INTR_*, a = operand (cc64.h) */
    N_cliteral,       /* a block-scope compound literal: a = its N_vardecl, sym = the object */
    N_stmtexpr        /* GNU ({ ... }): a = N_block (its statements), b = the value (the last
                       * expression statement, taken out of the block) or 0 (type void) */
} NodeKind;

/* binary / unary operator ids stored in Node.op.
 * OP_NONE = 0 is the "no operator" sentinel: the precedence-climbing loops and
 * map_assign test the mapped op for truthiness, so every real operator must be
 * non-zero (otherwise e.g. '+' would map to 0 and be treated as "stop"). */
enum {
    OP_NONE = 0,
    OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_MOD,
    OP_LT, OP_LE, OP_GT, OP_GE, OP_EQ, OP_NE,
    OP_LAND, OP_LOR,
    OP_BAND, OP_BOR, OP_XOR, OP_SHL, OP_SHR,
    OP_ASSIGN,          /* plain '=' (N_assign only) */
    OP_COUNT
};

struct Node {
    NodeKind  kind;
    int       line;
    Type     *type;         /* the node's type (expr nodes) / decl type */
    /* --- per-kind payload (only the member for `kind` is live) --- */
    const char *name;       /* N_ident / N_func / N_param / N_vardecl / label */
    uint32_t    ival;       /* N_intlit / N_charlit / N_case value */
    const char *sval;       /* N_strlit bytes */
    uint32_t    slen;       /* N_strlit byte count */
    int         op;         /* N_binop / N_unop / N_assign operator (OP_*) */
    Node       *a, *b, *c;  /* operands / branches / init / cond / step */
    Node       *decls;      /* N_prog / N_block / N_for-init: child chain */
    Node       *params;     /* N_func / N_call: child chain */
    Node       *next;       /* sibling link (chains of decls / stmts / args) */
    StructDef  *strct;      /* N_structdecl / N_member (via type) */
    int         is_static;  /* N_func / N_vardecl: static linkage */
    int         is_inline;  /* N_func: static inline */
    int         is_extern;  /* N_vardecl / N_func: extern */
    int         is_const;   /* N_vardecl: const */
    int         is_volatile;/* N_vardecl: volatile */
    int         packed;     /* N_structdecl / N_vardecl: packed attribute */
    uint32_t    align_attr; /* N_vardecl / N_structdecl: aligned(N), 0 = none */

    unsigned long long val64;  /* N_intlit / N_charlit / N_case: full value */
    const char *file;          /* source file of `line` */
    struct CcSym *sym;         /* x86-64: the object / function an N_ident names */
    Field      *field;         /* x86-64: N_member's field */
    Node       *asm_clobbers;  /* N_asm: clobber strings, an N_asmop chain */
    Node       *case_next;     /* x86-64: next N_case / N_default of a switch */
    Node       *default_case;  /* x86-64: N_switch's default label */
    Type       *optype;        /* x86-64: N_assign compound operation type */

    int32_t     frame_aux;     /* N_func: rbp offset of the saved hidden struct-return
                                * pointer (0 = none); N_call returning a struct: rbp
                                * offset of the temporary that receives the value */
};

/* the lexer + preprocessor entry point: preprocess src (object-like #define
 * substitution, include guards, #include inlining) then tokenize it.  Returns 0
 * on success; *out receives a heap Token[] array and *count its length (the
 * last token is always TOK_EOF). */
int      lex(const char *src, Token **out, int *count);

/* the parser entry point: recursive-descent parse of a Token[] stream into an
 * AST rooted at an N_prog node (its `decls` chain holds the top-level decls). */
Node    *parse(Token *tokens, int count);

/* the codegen entry point: walk an N_prog AST and emit a position-independent
 * flat x86 binary (.text/.rodata/.data/.bss laid out at linked address 0,
 * intra-module symbols resolved).  Returns the heap-allocated image and stores
 * its byte count in *size. */
uint8_t *codegen(Node *prog, uint32_t *size);

/* ------------------------------------------------------------------ */
/* 5. cc_target picks the target before lex() and parse(); CC_I386 (the default) keeps every Stage-0
 * behaviour and output. CC_X86_64 selects the LP64 front end and codegen_obj(), which returns an ELF64
 * relocatable object image. Errors are collected in cc_errmsg (cc_nerrors counts them): lex() resets them,
 * and a phase that fails returns 0 / NULL after recording one. */
enum { CC_I386 = 0, CC_X86_64 = 1 };
extern int cc_target;
extern const char *cc_src_name;        /* the main file's name, for messages */

#define CC_LIT_U      1                 /* u / U suffix */
#define CC_LIT_L      2                 /* l / L suffix */
#define CC_LIT_LL     4                 /* ll / LL suffix */
#define CC_LIT_NONDEC 8                 /* hex or octal spelling */
#define CC_LIT_F      16                /* (round 5) floating constant: f / F suffix */
/* (round 5) the encoding prefix of a TOK_STRLIT / TOK_CHARLIT, in its lflags */
#define CC_ENC_W      1                 /* L: wchar_t (int), code points */
#define CC_ENC_16     2                 /* u: char16_t (unsigned short), UTF-16 */
#define CC_ENC_32     3                 /* U: char32_t (unsigned int), code points */
#define CC_ENC_8      4                 /* u8: char, UTF-8 */

#define CC_ERRMSG_MAX 2048
extern char cc_errmsg[CC_ERRMSG_MAX];
extern int  cc_nerrors;
/* record "<file>:<line>: error: <a><b><c>\n" (b, c may be 0) */
void     cc_error(const char *file, int line, const char *a, const char *b, const char *c);

/* the x86-64 back end: walk an N_prog AST (from parse() with cc_target ==
 * CC_X86_64) and build an ELF64 relocatable object.  Returns the heap image
 * and stores its byte count in *size, or returns 0 after an error. */
uint8_t *codegen_obj(Node *prog, uint32_t *size);

/* ------------------------------------------------------------------ */
/* the compile options.
 *
 * cc_pp_option() records, in command-line order, before lex():
 *   'D' "NAME" or "NAME=VALUE"   (-D)        'U' "NAME"  (-U)
 *   'i' "FILE"                    (-include)  'I' "DIR"   (-I, searched in order)
 *   'A' "DIR"                     (-idirafter: searched after the compiler's own headers)
 *   'S' "DIR"                     (round 5: -isystem, searched after every -I dir)
 * Includes: "x" next to the including file, then each -I dir, then each 'S'
 * dir, then <cc_builtin_inc>/include, then cc_builtin_inc, then each 'A' dir.
 * <x> skips the first step.
 * cc_preprocess() is `cc -E`: the preprocessed text (x86-64 rules).
 * cc_date / cc_time are what __DATE__ / __TIME__ expand to ("Mmm dd yyyy",
 * "hh:mm:ss"; the driver sets them, the default is the epoch).
 * cc_opt_level is the -O level (0, 1, 2; -O/-Os/-Oz count as 1, -O3 as 2): the
 * hostcc links without the optimizer too. */
void     cc_pp_option(int kind, const char *text);
void     cc_pp_reset_options(void);
char    *cc_preprocess(const char *src, uint32_t *len);
extern int cc_pp_asm;                  /* (round 5) preprocessing a .S file */
extern int cc_ldbl64;                  /* (round 5) -mlong-double-64: long double is double */
extern int cc_no_sse;                  /* (round 5) -mgeneral-regs-only / -mno-sse: no floating
                                        * point, no xmm register is touched (the kernel) */
extern const char *cc_date;
extern const char *cc_time;
extern int cc_opt_level;

/* ------------------------------------------------------------------ */
/* drivers (hostcc.c, main.c) set these from the command line; x64.c defines
 * them (0 = off) and uses them:
 *   cc_func_sections  -ffunction-sections: each function in .text.<name>
 *   cc_data_sections  -fdata-sections: each object in .data.<name>,
 *                     .bss.<name> or .rodata.<name>, string literals in
 *                     .rodata.str1.1 (SHF_MERGE | SHF_STRINGS)
 *   cc_dvlayout       the .note.dvlayout section: 0 = with
 *                     -ffunction-sections, 1 = -fdvlayout (always),
 *                     -1 = -fno-dvlayout (never)
 * The exact names and the note's format: x64.c's and parse64.c's comments. */
extern int cc_func_sections;
extern int cc_data_sections;
extern int cc_dvlayout;

#endif /* CC_H */
