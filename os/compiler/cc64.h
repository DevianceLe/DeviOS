/* cc64.h -- internal interface of the x86-64 back end.
 *
 * parse64*.c is the LP64 front end: it turns the Token[] stream into a fully
 * typed AST (every implicit conversion is an explicit N_cast, a[i] is
 * *(a + i), pointer arithmetic is scaled, sizeof is folded) and a table of
 * file-scope symbols.  x64*.c and opt_*.c walk that AST and emit x86-64 code and data;
 * elf64.c writes the ELF64 relocatable object.  All three are freestanding
 * (cc.h's heap_alloc only), like the rest of the compiler.
 *
 * AST conventions of the x86-64 front end (beyond cc.h's comments):
 *   N_prog       decls = the function definitions (N_func), in source order.
 *   N_func       sym, type (T_func), a = body (N_block), params = N_param
 *                chain (sym = the parameter's local), ival = frame size.
 *   N_vardecl    (in a block) sym; a = init items (below), op = 1 to zero the
 *                object before them.  A static local has no code: its
 *                initializer lives in sym->init.
 *   init items   an N_assign chain: ival = byte offset in the object, type =
 *                the leaf type, b = the value (already converted), or for a
 *                char array leaf an N_strlit.
 *   N_if         a cond, b then, c else.      N_while  a cond, b body.
 *   N_do         a cond, b body.              N_for    decls init (stmt), a cond,
 *                                                      b step, c body (each may be 0).
 *   N_switch     a cond (promoted), b body, case_next = the N_case chain,
 *                default_case = the N_default.  N_case: val64, a = stmt;
 *                b != 0: a GNU range `case lo ... hi:` (b = N_intlit hi).
 *   N_stmtexpr   GNU ({ ... }): a = N_block, b = the value (the last
 *                expression statement, taken out of the block) or 0 (void).
 *   N_label      ival = label id, a = stmt.   N_goto   ival = label id.
 *   N_return     a = value (converted) or 0.  N_exprstmt a.  N_block decls.
 *   N_ident      sym.  N_intlit val64.  N_strlit ival = string id.
 *   N_binop      op, a, b: arithmetic operands share the operation's type
 *                (a->type); comparisons have type int; OP_LAND / OP_LOR any
 *                scalars; shifts: a promoted, b int.
 *   N_unop       op = U_NEG / U_BNOT / U_LNOT, a.
 *   N_assign     op (OP_ASSIGN or the compound OP_*), a lvalue, b value
 *                (converted to optype for compound, to a's type for =),
 *                optype = the computation type.
 *   N_preinc / N_postinc   op = OP_ADD / OP_SUB, ival = step, a lvalue.
 *   N_call       a = callee (N_ident of a function: direct call; else a
 *                function pointer), params = args (converted), op = 1 if the
 *                callee is variadic / unprototyped (al = 0 is passed).
 *   N_member     a = the struct object, field.
 *   N_atomic     op = OP_ADD / OP_SUB, a = pointer, b = value (pointee type). op may also be
 *   OP_BAND / OP_BOR / OP_XOR; ival = 1
 *                returns the old value (__atomic_fetch_OP), 0 the new one
 *                (__atomic_OP_fetch).  op = AT_LOAD (a), AT_STORE (a, b; type
 *                void), AT_XCHG (a, b; the old value), AT_CAS (a, b = desired,
 *                c = expected value; ival = 0 returns the old value, 1 returns
 *                1 on success / 0 on failure), AT_FENCE (no operands; void).
 *                Every one is sequentially consistent.
 *   N_frameaddr  no operands; type void *.  Level 0 only (runtime.c's _start).
 *   N_memzero    sym (zero the whole object).
 *   N_intrin     op = INTR_*, a = operand (or 0), type = the result type.
 *   N_cliteral   a block-scope compound literal (T){...}: a = an N_vardecl
 *                that initializes sym (an SK_LOCAL), sym; the value is the
 *                object (an lvalue, like N_ident of sym).  A file-scope one
 *                is an N_ident of an anonymous static object instead.
 *   N_param      (in an N_func's params) op = the number of argument
 *                registers it arrives in (0 = on the stack), ival = the first
 *                one's index (0 = rdi ... 5 = r9); a struct in registers is
 *                stored as whole eightbytes at sym->frame_off.
 *   N_call a struct result: frame_aux = the rbp offset of the
 *                temporary it lands in; the call's value is its address (like
 *                any struct-valued expression).  Struct arguments: the value
 *                expression yields the address; classification by
 *                cc64_arg_regs().
 *   N_func frame_aux = the rbp offset where the prologue
 *                saves the hidden struct-return pointer (rdi), 0 = none.
 *   N_return a struct value: a = the struct expression.
 *   N_func op = 1 for a variadic definition: the prologue
 *                stores rdi, rsi, rdx, rcx, r8, r9 at rbp + (int)val64 (the
 *                48-byte register save area va_start points at).
 *   va_start / va_arg / va_end / va_copy, __builtin_return_address and
 *   __builtin_frame_address(n > 0) are lowered to existing nodes. */
#ifndef CC64_H
#define CC64_H

#include "cc.h"
#include "util.h"

/* symbol kinds */
enum { SK_FUNC = 1, SK_OBJ, SK_LOCAL, SK_ENUMC, SK_TYPEDEF };

/* N_unop operators of the x86-64 front end */
enum { U_NEG = 1, U_BNOT, U_LNOT };

/* N_atomic operations beyond the OP_* read-modify-write ones */
enum { AT_LOAD = 100, AT_STORE, AT_XCHG, AT_CAS, AT_FENCE };

/* N_intrin operations */
enum {
    INTR_BSWAP16 = 1, INTR_BSWAP32, INTR_BSWAP64,
    INTR_CTZ32, INTR_CTZ64, INTR_CLZ32, INTR_CLZ64,
    INTR_POPCNT32, INTR_POPCNT64,
    INTR_TRAP,            /* ud2; no operand, type void */
    /* floating point: a = the operand (b = the second);
     * the operands' type is float or double */
    INTR_FABS,            /* |a| (the sign bit cleared) */
    INTR_COPYSIGN,        /* a with b's sign */
    INTR_SQRT,            /* sqrtss / sqrtsd */
    INTR_ISNAN, INTR_ISINF, INTR_ISFINITE, INTR_SIGNBIT,           /* int results */
    INTR_ISGREATER, INTR_ISGREATEREQUAL, INTR_ISLESS, INTR_ISLESSEQUAL,
    INTR_ISLESSGREATER, INTR_ISUNORDERED,                           /* quiet comparisons of a, b */
    /* the stack: a = the size (unsigned long); 16-byte aligned, released at
     * function exit or by INTR_STACKRESTORE; the value is void * */
    INTR_ALLOCA,
    INTR_STACKSAVE,       /* no operand: rsp (void *), before a block's first VLA */
    INTR_STACKRESTORE     /* a = a saved rsp: VLA storage released at the end of its block */
};

typedef struct CcSym CcSym;
struct CcSym {
    const char *name;        /* the C name */
    const char *elfname;     /* the object-file name (a static local: name.N) */
    int         kind;        /* SK_* */
    Type       *type;
    int         is_static;   /* internal linkage */
    int         is_extern;
    int         is_inline;
    int         is_weak;
    int         is_used;     /* __attribute__((used)) */
    int         defined;     /* function body / object definition seen */
    int         tentative;   /* object: a tentative definition was seen */
    int         is_local_static;
    int         ext_decl;    /* function: some declaration was not plain `inline` */
    uint32_t    align_attr;  /* aligned(N) */
    const char *section;     /* section("...") */
    Node       *init;        /* object: init items */
    Node       *func;        /* function: the N_func definition */
    long long   enumval;     /* SK_ENUMC */
    int32_t     frame_off;   /* SK_LOCAL: offset from rbp */
    const char *file;        /* where it was declared */
    int         line;
    /* back end */
    int         referenced;
    int         emitted;
    int         objsym;      /* elf64 symbol id, -1 = none yet */
    CcSym      *next_global; /* every file-scope / static-local symbol, in order */
    /* --- appended --- */
    int         is_tls;      /* _Thread_local / __thread: .tdata / .tbss, STT_TLS, local-exec */
    int         visibility;  /* OBJ_VIS_* from visibility("...") */
    const char *alias;       /* alias("target"): defined at the target's address */
    int         asmreg;      /* register long r10 __asm__("r10"): the register + 1 */
    Type       *vla_type;    /* a variable length array object: this SK_LOCAL is a
                              * hidden pointer to its storage (type: pointer to vla_type) */
    uint32_t    flex_size;   /* a static struct object whose flexible array member
                              * is initialized (GNU): its size with that data, else 0 */
    /* --- appended: C++ only, 0 in C --- */
    const char *comdat;      /* it goes into a section of its own, in the COMDAT group of this name */
    const char *cosect;      /* ... the section's name; 0 = .text. / .data. / .rodata. / .bss. + elfname */
    CcSym      *also;        /* more symbols for the same function: a constructor's C1 and C2 */
    struct CcThunk *thunk;   /* a function that only moves `this' and jumps to another */
    int         cxtmp;       /* an SK_LOCAL cxx_lower.c made for itself: nothing else can change it */
    int         nothrow;     /* a function: no exception comes out of it */
};

/* a C++ thunk: this += adj, then this += *(long *)(*(char **)this + vcall) unless
 * vcall is 0, then a jump to `to'.  this is in rsi when the function returns through a hidden
 * pointer (mem), else in rdi. */
typedef struct CcThunk { CcSym *to; int mem; long long adj, vcall; } CcThunk;

/* where an exception out of a call goes on.  N_call (C++ only): sval = its CcPad or 0,
 * slen = CALL_*; both 0: out of the function (or, inlined, where the call that was inlined goes on) */
typedef struct CcPad CcPad;
struct CcPad {
    int     label;           /* the N_ehpad's */
    int     nact;            /* the types the handlers around catch, from the inside out */
    CcSym **act;             /* ... their type_info objects, 0 = everything */
    int     cleanup;         /* there is something to do also when no handler fits */
    CcPad  *next;
    void   *from;            /* cxx_lower.c: the list it works off */
};
enum { CALL_PASS = 0, CALL_NOTHROW = 1, CALL_TERM = 2 /* std::terminate() */ };

/* ehframe.c: .eh_frame and .gcc_except_table of the functions, one after the other */
extern int cc_unwind;        /* write them: C++, and C with -fexceptions */
void     eh_unit(void);       /* a new object */
void     eh_begin(void);      /* a new function */
int      eh_type(CcSym *s);  /* the number of a type in the function's table, from 1 on */
void     eh_call(uint32_t from, uint32_t to, int lab, CcPad *p, int how);      /* a call instruction; offsets in the section, from low to high; lab: the pad's, for at() */
/* the function is written: its frame has saved[] pushed below rbp by the offset `body'; realigned: [rbp] is the first frame's rbp */
void     eh_end(CcSym *s, int sec, uint32_t start, uint32_t size, uint32_t body, int nsaved, const int *saved, int realigned, uint32_t (*at)(int lab));

/* the unit parse() builds */
typedef struct {
    CcSym *globals;          /* chain (next_global), in order of first declaration */
    Node **strings;          /* string literals by id (N_strlit nodes) */
    int    nstrings;
} CcUnit;
extern CcUnit cc_unit;

/* LP64 type helpers (parse64_type.c) */
uint32_t cc64_size(Type *t);
uint32_t cc64_align(Type *t);
int      cc64_is_int(Type *t);       /* an integer type (incl. enum) */
int      cc64_is_scalar(Type *t);    /* integer or pointer */
int      cc64_is_signed(Type *t);

/* System V argument classes: how many registers a value of type t
 * takes as an argument or return value (1 or 2), or 0 if it goes in memory
 * (a struct over 16 bytes).  (parse64_type.c) */
int      cc64_arg_regs(Type *t);
/* the classes of those eightbytes: cls[k] = CC64_INT (rdi.. / rax,
 * rdx) or CC64_SSE (xmm0..); returns the count, 0 for memory.  float and
 * double are SSE; a struct's eightbyte is SSE when only floating members
 * overlap it.  *nint / *nsse count the general and vector registers. */
enum { CC64_INT = 1, CC64_SSE = 2 };
int      cc64_classify(Type *t, int *cls, int *nint, int *nsse);     /* C++: cls[k] = 0: nothing but padding and empty classes, it does not travel */
/* float / double / long double under -mlong-double-64: a value of
 * floating type, held as its bit pattern (4 or 8 bytes) */
int      cc64_is_flt(Type *t);
/* t is floating, or a struct / union / array holding one */
int      cc64_has_float(Type *t);

/* the .note.dvlayout text of this translation unit
 * (parse64_decl.c; the format is described there): one line per complete struct,
 * union and enum type the unit defines, sorted.  *len = its length; 0 lines
 * give an empty string. */
char    *cc64_layout_note(uint32_t *len);

/* a value's size as the code generators see it; a value that is an address */
static inline uint32_t tsize(Type *t) { return t->kind == T_ptr ? 8 : cc64_size(t); }
static inline int is_aggr(Type *t) { return t->kind == T_array || t->kind == T_struct || t->kind == T_func; }
/* main() returns 0 when it ends without a return */
static inline int p_is_main(CcSym *s) { return p_streq(s->name, "main") && s->type->fret && s->type->fret->kind == T_int; }

/* fold an integer constant expression (parse64_const.c); 1 if constant */
int      cc64_ceval(Node *n, long long *out);
/* an integer constant expression in 128 bits (lo, hi), for __int128 statics:
 * the value sign- or zero-extended by its type; 0 if not a constant */
int      cc64_ceval128(Node *n, unsigned long long *lo, unsigned long long *hi);

/* the shared AT&T inline-asm encoder (codegen.c) */
const char *cc_asm_regname(int reg, int size);
int      cc_asm_clobber_reg(const char *name);
int      cc_asm_template(const char *tpl, uint32_t tl, int basic, int nops, const int *kind, const int *reg,
                         const int *size, const long long *imm, int mode64,
                         uint8_t *out, uint32_t cap, const char *file, int line);
/* the encoder's hooks for the assembler (gas.c): see
 * codegen.c.  cc_asm_insn encodes one instruction (its length, or -1). */
extern int (*cc_asm_xhook)(const char *s, uint32_t n, uint32_t *ip, int ctx, long long *val, int *symbolic);
extern int cc_asm_disp_at, cc_asm_imm_at, cc_asm_imm_len, cc_asm_disp_rip;
int      cc_asm_insn(const char *s, uint32_t n, int mode64, uint8_t *out, uint32_t cap, const char *file, int line);
int      cc_asm_condcode(const char *c, uint32_t n);

/* the AT&T assembler (gas.c).  gas_begin() after
 * obj_reset(); gas_unit() assembles text into the object: a whole .s file
 * (c_context 0) or one file-scope asm statement of a C file (c_context 1:
 * a name the C file declares resolves through gas_csym to its object symbol,
 * *local set for a static one; -1 = not a C symbol).  gas_unit returns 0, or
 * -1 after cc_error. */
void     gas_begin(int c_context);
int      gas_unit(const char *text, uint32_t len, const char *file, int line);
extern int (*gas_csym)(const char *name, uint32_t n, int *local);

/* ------------------------------------------------------------------ */
/* the ELF64 relocatable-object writer (elf64.c) */
enum { OBJ_PROGBITS = 1, OBJ_NOBITS = 8 };
#define OBJ_WRITE 1
#define OBJ_ALLOC 2
#define OBJ_EXEC  4
#define OBJ_MERGE 8              /* SHF_MERGE, entsize 1 */
#define OBJ_STRINGS 16           /* SHF_STRINGS */
#define OBJ_TLS 32               /* SHF_TLS */
enum { OBJ_LOCAL = 0, OBJ_GLOBAL = 1, OBJ_WEAK = 2 };
enum { OBJ_NOTYPE = 0, OBJ_OBJECT = 1, OBJ_FUNC = 2 };
/* STT_TLS; and STV_* for obj_symbol_vis */
enum { OBJ_TLSOBJ = 6 };
enum { OBJ_VIS_DEFAULT = 0, OBJ_VIS_INTERNAL = 1, OBJ_VIS_HIDDEN = 2, OBJ_VIS_PROTECTED = 3 };
/* a symbol's section may also be SHN_ABS or SHN_COMMON (value = alignment) */
enum { OBJ_SEC_ABS = -1, OBJ_SEC_COMMON = -2 };
enum { R_X86_64_64 = 1, R_X86_64_PC32 = 2, R_X86_64_PLT32 = 4, R_X86_64_32 = 10, R_X86_64_32S = 11 };
/* more relocation types for TLS and the assembler */
enum { R_X86_64_TPOFF64 = 18, R_X86_64_GOTPCREL = 9, R_X86_64_16 = 12, R_X86_64_PC16 = 13, R_X86_64_8 = 14, R_X86_64_PC8 = 15,
       R_X86_64_GOTTPOFF = 22, R_X86_64_TPOFF32 = 23, R_X86_64_PC64 = 24, R_X86_64_GOTPCRELX = 41,
       R_X86_64_REX_GOTPCRELX = 42 };

void      obj_reset(const char *srcname);
int       obj_section(const char *name, int type, int flags, uint32_t align);
uint32_t  obj_size(int sec);
void      obj_align(int sec, uint32_t align, uint8_t fill);
uint32_t  obj_put(int sec, const uint8_t *bytes, uint32_t n);
void      obj_patch32(int sec, uint32_t off, uint32_t v);
int       obj_symbol(const char *name, int bind, int type, int sec, uint32_t value, uint32_t size);
void      obj_symbol_define(int sym, int bind, int type, int sec, uint32_t value, uint32_t size);
int       obj_section_symbol(int sec);
void      obj_reloc(int sec, uint32_t off, int type, int sym, long long addend);
uint8_t  *obj_write(uint32_t *size);
int       obj_section_ex(const char *name, int type, int flags, uint32_t align, uint32_t entsize);
void      obj_symbol_vis(int sym, int vis);
const char *obj_undefined_local(void);     /* the name of a local symbol nothing defines, or 0 */
int       obj_symbol_info(int sym, int *bind, int *type, int *sec, uint32_t *value, uint32_t *size);
void      obj_symbol_bind(int sym, int bind);
const char *obj_section_name(int sec);
int       obj_section_flags(int sec);
int       obj_section_type(int sec);
/* COMDAT groups: the linker keeps one group of each signature */
int       obj_new_section(const char *name, int type, int flags, uint32_t align);     /* never one that is there */
int       obj_group(const char *signature, int sym);      /* sym = the symbol of that name, -1 = one is made */
void      obj_in_group(int sec, int group);

/* ------------------------------------------------------------------ */
/* (cc-dwarf) -g: DWARF 4 debug information (dwarf.c).  Nothing of it changes the
 * code or the data; without -g (cc_debug 0) the calls do nothing. */
extern int cc_debug;                         /* the drivers: 2 -g, 1 -g1 (lines and functions only), 0 none */
extern const char *cc_comp_dir;              /* the drivers: the working directory (DW_AT_comp_dir), 0 = none */
int  cc_g_option(const char *a);             /* a -g option's level (2, 1, 0), -1 = not one */
/* the parser: a function's blocks and the variables declared in them */
void dw_fn_open(void);
void dw_fn_close(Node *fn);
void dw_blk_open(Node *blk);
void dw_blk_close(int eline);                /* eline: the line of the closing brace */
void dw_local(CcSym *s);                     /* a local (or a static local) of the block open now */
int  dw_blk_eline(Node *blk);
void dw_typedef(CcSym *s);                   /* a typedef name the unit uses */
/* the code generators */
void dw_unit(void);                          /* codegen_obj() starts */
void dw_fn_begin(Node *fn);                  /* a function's code starts (again, after opt_func() gave up) */
void dw_row(uint32_t off, const char *file, int line);     /* a statement starts at this offset of the function's section */
void dw_blk_code(Node *blk, uint32_t lo, uint32_t hi);    /* -O0: an N_block's code */
/* the frame: push rbp; mov rbp, rsp, then the nsaved registers saved[] pushed by the offset body; realigned: -O0's
 * second frame ([rbp] is the first one's rbp); rets: the offsets of its ret instructions, from the start, ascending */
void dw_frame(int sec, uint32_t start, uint32_t size, uint32_t body, int nsaved, const int *saved, int realigned,
              const uint32_t *rets, int nrets);
void dw_fn_end(Node *fn, int sec, uint32_t start, uint32_t size, int opt, int realigned);   /* opt: by opt_func() */
void dw_finish(void);                        /* the .debug_* sections, before obj_write() */
/* opt_lower.c, for the function opt_func() wrote last: 1 if local s stays in its frame slot (at rbp + *off) */
int  opt_local_home(CcSym *s, int32_t *off);

#endif /* CC64_H */
