/* opt.h -- the optimizing back end of the x86-64 compiler.
 *
 * At -O1 / -O2, x64.c's gen_func() hands each function to opt_func() first.
 * opt_func() lowers the typed AST to a small IR with virtual registers
 * (opt_lower.c, opt_low_expr.c, opt_ir.c), improves it (opt_pass.c, opt_mem.c,
 * opt_loop.c), maps the virtual registers to
 * machine registers or stack slots (opt_ra.c) and writes x86-64 code
 * (opt_emit.c).  If a function holds anything the IR does not know (a new
 * AST node, an unusual asm, ...), opt_func() returns 0 before writing a byte
 * and x64.c compiles that function with its unchanged -O0 code.
 *
 * The IR:
 *   - A function is a list of blocks; a block is a doubly linked list of
 *     instructions that ends in exactly one terminator (JMP, CBR, RET,
 *     SWITCH).
 *   - Virtual registers (vregs) are numbered from 0.  A vreg holds a value
 *     with the -O0 convention: a 1- or 2-byte value is extended to 32 bits
 *     by its type's signedness, a 4-byte value is valid in the low 32 bits
 *     (the upper half is unspecified), an 8-byte value uses all 64 bits.
 *   - Local variables whose address is never taken are vregs (assigned more
 *     than once); expression temporaries are vregs assigned once.  Other
 *     locals, spilled vregs and incoming stack arguments live in frame
 *     slots.
 *   - Memory operands (OMem) use x86 addressing directly:
 *     base + index * scale + disp, plus one of: a frame slot (rbp-based), a
 *     global symbol or a string literal (rip-relative, or absolute
 *     R_X86_64_32S when an index is present).
 *
 * Written in the plain C that the round-start compiler accepts (no
 * function-like macros, no designated initializers, ...), freestanding,
 * heap_alloc only: the OS compiles this file itself. */
#ifndef OPT_H
#define OPT_H

#include "cc64.h"

/* the driver's switch: 0 = -O0 (x64.c only), 1 = -O1, 2 = -O2 */
extern int cc_opt_level;
extern int cc_opt_size;

/* compile fn into section sec at -O1/-O2: 1 = done (code, symbol size and
 * relocations are written), 0 = not handled, nothing written */
int opt_func(Node *fn, int sec);

/* x64.c helpers shared with the optimizer */
int      x64_sym_ref(CcSym *s);          /* object-file symbol of s, marked referenced */
int      x64_str_target(int id, long long *add);  /* string literal id as a code reference: its symbol;
                                                    adds the symbol's offset from the string to *add */
void     x64_emit_object(CcSym *s);      /* emit a (static local) object now */

/* an asm statement: what an IR instruction's imm points to (opt_low_expr.c makes it) */
#define MAXASMOPS 10
typedef struct OAsm {
    int nops;
    int kind[MAXASMOPS], fixed[MAXASMOPS], match[MAXASMOPS], is_out[MAXASMOPS], inout[MAXASMOPS];
    int isconst[MAXASMOPS], size[MAXASMOPS];
    long long imm[MAXASMOPS];
    uint32_t clob;       /* registers the asm destroys (named clobbers and fixed operands) */
} OAsm;

#define OPT_REP_MIN 128   /* COPY / ZERO of at least this many bytes use rep movsb / stosb */

/* ------------------------------------------------------------------ */
/* machine registers (x64.c numbering) and condition codes */
enum { O_RAX = 0, O_RCX, O_RDX, O_RBX, O_RSP, O_RBP, O_RSI, O_RDI,
       O_R8, O_R9, O_R10, O_R11, O_R12, O_R13, O_R14, O_R15 };
enum { OC_O = 0, OC_NO = 1, OC_B = 2, OC_AE = 3, OC_E = 4, OC_NE = 5, OC_BE = 6, OC_A = 7,
       OC_S = 8, OC_NS = 9, OC_L = 12, OC_GE = 13, OC_LE = 14, OC_G = 15 };

/* the emitter's scratch register: never allocated */
#define O_SCRATCH O_R11
/* caller-saved registers the allocator hands out, and the callee-saved ones */
#define O_CALLER_MASK 0x07C7      /* rax rcx rdx rsi rdi r8 r9 r10 */
#define O_CALLEE_MASK 0xF008      /* rbx r12 r13 r14 r15 */
#define O_ALLOC_MASK  0xF7CF      /* both */
#define O_CLOBBER_CALL 0x0FC7     /* what a call destroys: rax rcx rdx rsi rdi r8-r11 */

/* ------------------------------------------------------------------ */
/* opcodes */
enum {
    I_NOP = 0,
    I_MOV,        /* d = a                          (w: 4 or 8) */
    I_LI,         /* d = imm                        (w: 4 = mov r32,imm32; 8 = 64-bit) */
    I_LEA,        /* d = &m */
    I_LOAD,       /* d = *m                         (w: 1,2,4,8 bytes; sg: sign-extend) */
    I_STORE,      /* *m = a | imm (bimm)            (w: 1,2,4,8 bytes) */
    I_ALU,        /* d = a sub b|imm                (w: 4 or 8; sub: A_*) */
    I_DIV,        /* d = a / b  or  a % b           (sub: D_*; b may be imm only via a vreg) */
    I_UN,         /* d = -a / ~a                    (sub: U_NEG / U_BNOT from cc64.h) */
    I_EXT,        /* d = extend(a)                  (sub: X_*) */
    I_SETCC,      /* d = (a cmp b|imm) ? 1 : 0      (sub: cc, w: compare width, test: TEST) */
    I_CBR,        /* if (a cmp b|imm) goto t else f */
    I_JMP,        /* goto t */
    I_SWITCH,     /* goto table[a]  (a in range, 64-bit; d = a scratch vreg; args = blocks) */
    I_CALL,       /* d = callee(args)               (callee sym, or a = pointer vreg) */
    I_RET,        /* return a (a = -1: none) */
    I_ASM,        /* inline asm (node; args = 2 per operand: in vreg, out vreg) */
    I_XADD,       /* d = (lock xadd [a], b) + b; sub OP_ADD/OP_SUB  (w = 1,2,4,8) */
    I_FRAMEADDR,  /* d = rbp */
    I_COPY,       /* memcpy(a, b, imm) : a = dst address vreg, b = src address vreg */
    I_ZERO,       /* memset(a, 0, imm) */
    I_PARAMS,     /* args[k] = incoming register argument k (k < nargs <= 6), all at once */
    I_EHPAD,     /* an exception arrives: args = the vregs that get rax and rdx; rsp is set again */
    I_CMOV,       /* d = (a cmp b|imm) ? c : d   (a select; c in imm field as vreg number) */
    I_PMOV,       /* register allocation: a parallel move between machine locations;
                   * args = 4 per move: dst kind, dst, src kind, src (kind 0 register, 1 frame slot) */
    I_COUNT
};

/* the AST.  New node
 * kinds come after N_frameaddr, and the optimizer leaves every function that
 * has one to the -O0 path.  Bit-field members and _Bool conversions need
 * fields only the cc.h has: with that cc.h, define OPT_R4CC_AST here and
 * opt_lower.c's opt_ast_check() sends those functions to -O0 as well.
 * Without it the enum below makes the build fail cc.h (which has
 * an N_intrin of its own), so the define cannot be forgotten. */
#define OPT_R4CC_AST
#ifndef OPT_R4CC_AST
enum { N_intrin = 0x7FFF0000 };
#endif

/* I_UN sub-operation of the optimizer's own (cc64.h has U_NEG, U_BNOT, U_LNOT) */
#define U_BSWAP 9

/* I_ALU sub-operations */
enum { A_ADD = 1, A_SUB, A_AND, A_OR, A_XOR, A_MUL, A_SHL, A_SHR, A_SAR, A_ROL, A_ROR };
/* I_DIV sub-operations */
enum { D_SDIV = 1, D_UDIV, D_SMOD, D_UMOD };
/* I_EXT sub-operations: the source width and signedness; the result is 32-bit
 * (8/16-bit sources) or 64-bit (32-bit sources) */
enum { X_S8 = 1, X_U8, X_S16, X_U16, X_S32, X_U32 };

/* a memory operand */
typedef struct OMem {
    int        base;      /* vreg or -1 */
    int        index;     /* vreg or -1 */
    int        scale;     /* 1, 2, 4, 8 */
    int        slot;      /* frame slot (rbp-based) or -1 */
    CcSym     *sym;       /* global symbol or 0 */
    int        str;       /* string literal id or -1 */
    long long  disp;
} OMem;

typedef struct OIns OIns;
struct OIns {
    int        op;
    int        sub;       /* A_* / D_* / X_* / U_* / condition code / OP_* */
    int        w;         /* operation width or access size */
    int        sg;        /* I_LOAD: sign-extend; I_CALL: the result is signed */
    int        test;      /* I_CBR / I_SETCC: test (a & b) instead of cmp */
    int        d;         /* defined vreg or -1 */
    int        a, b;      /* used vregs or -1 */
    int        bimm;      /* b is the immediate imm */
    long long  imm;
    int        c;         /* I_CMOV: the value vreg chosen when the condition holds */
    OMem       m;         /* LOAD / STORE / LEA */
    int        vol;       /* a volatile access: never removed, never merged */
    int        t, f;      /* branch targets (block ids) */
    int       *args;      /* CALL: argument vregs; SWITCH: target blocks; ASM: operand vregs; PARAMS: defs */
    int        nargs;
    int        variadic;  /* CALL: set al = 0 */
    int        rsz;       /* CALL: the result's size (1, 2: extend it), 0 = none */
    CcSym     *callee;    /* CALL: a direct call */
    int        how;       /* CALL: CALL_*; */
    int        pad;       /* ... the block an exception goes to + 1, 0 = none */
    CcPad     *cpad;      /* ... and its list of types */
    Node      *node;      /* ASM: the N_asm */
    int        pos;       /* register allocation: the instruction's number */
    OIns      *next, *prev;
    /* (cc-dwarf) -g: the source line it was lowered from, 0 = the one before it (made by a pass) */
    int        dline;
    const char *dfile;
};

typedef struct OBlk {
    OIns      *first, *last;
    int        loop;      /* loop nesting depth (spill costs) */
    int        placed;    /* position in the layout order, -1 = never started */
    int        reach;     /* reachable from the entry */
    int        start, end;/* first and last instruction numbers */
    int       *preds;
    int        npred, predcap;
    uint32_t  *live_in, *live_out, *use, *def;   /* liveness bit sets */
    int        lcap;      /* words allocated in each bit set */
} OBlk;

typedef struct OSlot {
    uint32_t   size, align;
    int        fixed;     /* an incoming stack argument: off is fixed (positive) */
    int32_t    off;       /* rbp-relative offset, set at layout */
} OSlot;

/* the function being compiled */
typedef struct OFunc {
    Node      *fn;
    OBlk      *blk;
    int        nblk, blkcap;
    int       *order;     /* blocks in layout order */
    int        norder;
    int        nv, vcap;  /* vregs */
    int       *vmulti;    /* a local variable (several definitions) */
    int       *vloc;      /* allocation: machine register, or -1 */
    int       *vslot;     /* allocation: spill slot, or -1 */
    int       *vhint;     /* preferred machine register, or -1 */
    int       *vpartner;  /* a copy-related vreg, or -1 */
    int       *vsize;     /* 4 or 8: the width of its values */
    OSlot     *slot;
    int        nslot, slotcap;
    int        has_call;  /* any call (or asm): the frame must stay aligned */
    int        nins;
    /* register allocation (opt_ra.c): each vreg's value lives in a chain of
     * pieces, each in one register or in the vreg's slot (vslot) */
    int       *vpiece;    /* first piece of the vreg, -1 = never live */
    int       *pstart;    /* piece: first position */
    int       *preg;      /* piece: register, -1 = the slot */
    int       *pnext;     /* piece: next piece of the same vreg, -1 */
    int        npiece;
} OFunc;

extern OFunc of;

/* the per-function arena (reset by opt_func) */
void     *oalloc(uint32_t n);
void      ofail(Node *n, const char *why);   /* give up on this function */
extern int ofailed;
extern const char *ofail_why;

/* (cc-dwarf) -g: the line new instructions get (opt_ir.c); opt_lower.c sets it from the statements of the
 * function itself (not from inlined ones), 0 once the lowering is done */
extern int opt_dline;
extern const char *opt_dfile;

/* IR building (opt_ir.c) */
int       onew_vreg(int size);
int       onew_block(void);
int       onew_slot(uint32_t size, uint32_t align);
OIns     *onew_ins(int op);
void      oins_after(OBlk *b, OIns *after, OIns *ins);   /* after = 0: at the front */
void      oins_before(OBlk *b, OIns *before, OIns *ins);
void      oins_remove(OBlk *b, OIns *ins);
int       olower(Node *fn);                  /* 1 = ok */
void      omem_clear(OMem *m);

/* instruction operands (opt_pass.c) */
int       ins_uses(OIns *i, int *buf);       /* the vregs it reads (buf: 64 entries) */
int       ins_defs(OIns *i, int *buf);       /* the vregs it writes */
int       ins_is_term(OIns *i);
int       ins_has_side_effect(OIns *i);
uint32_t  ins_clobbers(OIns *i);             /* machine registers it destroys */
int       ins_succ(OIns *i, int *buf);       /* successor blocks of a terminator */
void      opt_passes(void);
void      ocfg_build(void);                  /* reachability, preds, layout order */

/* register allocation (opt_ra.c) */
void      onumber(void);                     /* instruction positions in layout order */
void      oliveness(void);                   /* per-block live-in / live-out bit sets */
int       oregalloc(void);                   /* 1 = ok */
uint32_t  oused_callee(void);                /* callee-saved registers in use */
void      odump_ra(void);                    /* opt_debug: the allocation */
void      oloc_reset(void);                  /* emitter: before the first instruction */
void      oloc_at(OIns *x);                  /* emitter: vloc of x's operands at x */

/* emission (opt_emit.c) */
int       oemit(int sec);                    /* 1 = ok */

/* debugging */
void      odump(const char *title);
extern int opt_debug;

#endif /* OPT_H */
