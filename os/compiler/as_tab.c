/* as_tab.c -- the assembler's instruction templates and mnemonics.
 *
 * A template is written like a line of nasm's insns.dat:
 *   mnemonic, operand kinds, operand roles, encoding, flags
 * Operand kinds: reg8..reg64, rm8..rm64, mem, mem8..mem64, imm (sized by the
 * instruction), imm8/imm16 (a natural fixed size, e.g. int 0x80), ibyte (an
 * explicit `byte` immediate), sbyteword/sbytedword/sbyteqword (fits in a
 * sign-extended byte), udword/sdword (64-bit mov), unity (the number 1),
 * reg_XX (that register), regNNna (not the accumulator), sreg, creg, dreg,
 * mem_offs (a plain address, the A0-A3 forms).
 * Roles, one per operand: r = ModRM.reg (or +r), m = ModRM.rm, b = both,
 * i / j = the first / second immediate, - = implicit.
 * Encoding: o16 o32 o64 (REX.W) o64nw (64-bit, no REX.W), a16 a32, pf3 pf2
 * p66 (mandatory prefixes), hex bytes, XX+r, /r, /0../7, ib ib,s ib,u iw id
 * id,s iq iwd iwdq.
 * The first template that matches wins, so the order follows nasm's.
 * Jumps, calls and loops are encoded in as_enc.c (short/near relaxation). */
#include "as_tab.h"

typedef struct TSrc TSrc;
struct TSrc {
    const char *mn;
    const char *ops;
    const char *roles;
    const char *code;
    int flags;
};

static const TSrc tsrc[] = {
    /* MOV */
    { "mov", "mem,sreg", "mr", "8c /r", 0 },
    { "mov", "reg16,sreg", "mr", "o16 8c /r", 0 },
    { "mov", "reg32,sreg", "mr", "o32 8c /r", 0 },
    { "mov", "reg64,sreg", "mr", "o64nw 8c /r", TF_LONG },
    { "mov", "sreg,mem", "rm", "8e /r", 0 },
    { "mov", "sreg,reg16", "rm", "8e /r", 0 },
    { "mov", "sreg,reg32", "rm", "8e /r", 0 },
    { "mov", "sreg,reg64", "rm", "o64nw 8e /r", TF_LONG },
    { "mov", "reg_al,mem_offs", "-i", "a0 iwdq", TF_SM },
    { "mov", "reg_ax,mem_offs", "-i", "o16 a1 iwdq", TF_SM },
    { "mov", "reg_eax,mem_offs", "-i", "o32 a1 iwdq", TF_SM },
    { "mov", "reg_rax,mem_offs", "-i", "o64 a1 iwdq", TF_SM | TF_LONG },
    { "mov", "mem_offs,reg_al", "i-", "a2 iwdq", TF_SM },
    { "mov", "mem_offs,reg_ax", "i-", "o16 a3 iwdq", TF_SM },
    { "mov", "mem_offs,reg_eax", "i-", "o32 a3 iwdq", TF_SM },
    { "mov", "mem_offs,reg_rax", "i-", "o64 a3 iwdq", TF_SM | TF_LONG },
    { "mov", "reg32,creg", "mr", "0f 20 /r", TF_NOLONG },
    { "mov", "reg64,creg", "mr", "o64nw 0f 20 /r", TF_LONG },
    { "mov", "creg,reg32", "rm", "0f 22 /r", TF_NOLONG },
    { "mov", "creg,reg64", "rm", "o64nw 0f 22 /r", TF_LONG },
    { "mov", "reg32,dreg", "mr", "0f 21 /r", TF_NOLONG },
    { "mov", "reg64,dreg", "mr", "o64nw 0f 21 /r", TF_LONG },
    { "mov", "dreg,reg32", "rm", "0f 23 /r", TF_NOLONG },
    { "mov", "dreg,reg64", "rm", "o64nw 0f 23 /r", TF_LONG },
    { "mov", "rm8,reg8", "mr", "88 /r", TF_SM },
    { "mov", "rm16,reg16", "mr", "o16 89 /r", TF_SM },
    { "mov", "rm32,reg32", "mr", "o32 89 /r", TF_SM },
    { "mov", "rm64,reg64", "mr", "o64 89 /r", TF_SM | TF_LONG },
    { "mov", "reg8,rm8", "rm", "8a /r", TF_SM },
    { "mov", "reg16,rm16", "rm", "o16 8b /r", TF_SM },
    { "mov", "reg32,rm32", "rm", "o32 8b /r", TF_SM },
    { "mov", "reg64,rm64", "rm", "o64 8b /r", TF_SM | TF_LONG },
    { "mov", "reg8,imm", "ri", "b0+r ib", TF_SM },
    { "mov", "reg16,imm", "ri", "o16 b8+r iw", TF_SM },
    { "mov", "reg32,imm", "ri", "o32 b8+r id", TF_SM },
    { "mov", "reg64,udword", "ri", "o64nw b8+r id", TF_SM | TF_LONG },
    { "mov", "reg64,sdword", "mi", "o64 c7 /0 id,s", TF_SM | TF_LONG },
    { "mov", "reg64,imm", "ri", "o64 b8+r iq", TF_SM | TF_LONG },
    { "mov", "rm8,imm", "mi", "c6 /0 ib", TF_SM },
    { "mov", "rm16,imm", "mi", "o16 c7 /0 iw", TF_SM },
    { "mov", "rm32,imm", "mi", "o32 c7 /0 id", TF_SM },
    { "mov", "rm64,imm", "mi", "o64 c7 /0 id,s", TF_SM | TF_LONG },

    /* TEST */
    { "test", "rm8,reg8", "mr", "84 /r", TF_SM },
    { "test", "rm16,reg16", "mr", "o16 85 /r", TF_SM },
    { "test", "rm32,reg32", "mr", "o32 85 /r", TF_SM },
    { "test", "rm64,reg64", "mr", "o64 85 /r", TF_SM | TF_LONG },
    { "test", "reg8,mem", "rm", "84 /r", TF_SM },
    { "test", "reg16,mem", "rm", "o16 85 /r", TF_SM },
    { "test", "reg32,mem", "rm", "o32 85 /r", TF_SM },
    { "test", "reg64,mem", "rm", "o64 85 /r", TF_SM | TF_LONG },
    { "test", "reg_al,imm", "-i", "a8 ib", TF_SM },
    { "test", "reg_ax,imm", "-i", "o16 a9 iw", TF_SM },
    { "test", "reg_eax,imm", "-i", "o32 a9 id", TF_SM },
    { "test", "reg_rax,imm", "-i", "o64 a9 id,s", TF_SM | TF_LONG },
    { "test", "rm8,imm", "mi", "f6 /0 ib", TF_SM },
    { "test", "rm16,imm", "mi", "o16 f7 /0 iw", TF_SM },
    { "test", "rm32,imm", "mi", "o32 f7 /0 id", TF_SM },
    { "test", "rm64,imm", "mi", "o64 f7 /0 id,s", TF_SM | TF_LONG },

    /* IMUL with two and three operands (the one-operand form is generated) */
    { "imul", "reg16,rm16", "rm", "o16 0f af /r", TF_SM },
    { "imul", "reg32,rm32", "rm", "o32 0f af /r", TF_SM },
    { "imul", "reg64,rm64", "rm", "o64 0f af /r", TF_SM | TF_LONG },
    { "imul", "reg16,ibyte", "bi", "o16 6b /r ib,s", 0 },
    { "imul", "reg16,sbyteword", "bi", "o16 6b /r ib,s", TF_SM },
    { "imul", "reg16,imm", "bi", "o16 69 /r iw", TF_SM },
    { "imul", "reg32,ibyte", "bi", "o32 6b /r ib,s", 0 },
    { "imul", "reg32,sbytedword", "bi", "o32 6b /r ib,s", TF_SM },
    { "imul", "reg32,imm", "bi", "o32 69 /r id", TF_SM },
    { "imul", "reg64,ibyte", "bi", "o64 6b /r ib,s", TF_LONG },
    { "imul", "reg64,sbyteqword", "bi", "o64 6b /r ib,s", TF_SM | TF_LONG },
    { "imul", "reg64,imm", "bi", "o64 69 /r id,s", TF_SM | TF_LONG },
    { "imul", "reg16,rm16,ibyte", "rmi", "o16 6b /r ib,s", 0 },
    { "imul", "reg16,rm16,sbyteword", "rmi", "o16 6b /r ib,s", TF_SM },
    { "imul", "reg16,rm16,imm", "rmi", "o16 69 /r iw", TF_SM },
    { "imul", "reg32,rm32,ibyte", "rmi", "o32 6b /r ib,s", 0 },
    { "imul", "reg32,rm32,sbytedword", "rmi", "o32 6b /r ib,s", TF_SM },
    { "imul", "reg32,rm32,imm", "rmi", "o32 69 /r id", TF_SM },
    { "imul", "reg64,rm64,ibyte", "rmi", "o64 6b /r ib,s", TF_LONG },
    { "imul", "reg64,rm64,sbyteqword", "rmi", "o64 6b /r ib,s", TF_SM | TF_LONG },
    { "imul", "reg64,rm64,imm", "rmi", "o64 69 /r id,s", TF_SM | TF_LONG },

    /* INC / DEC */
    { "inc", "reg16", "r", "o16 40+r", TF_NOLONG },
    { "inc", "reg32", "r", "o32 40+r", TF_NOLONG },
    { "inc", "rm8", "m", "fe /0", TF_LOCK },
    { "inc", "rm16", "m", "o16 ff /0", TF_LOCK },
    { "inc", "rm32", "m", "o32 ff /0", TF_LOCK },
    { "inc", "rm64", "m", "o64 ff /0", TF_LOCK | TF_LONG },
    { "dec", "reg16", "r", "o16 48+r", TF_NOLONG },
    { "dec", "reg32", "r", "o32 48+r", TF_NOLONG },
    { "dec", "rm8", "m", "fe /1", TF_LOCK },
    { "dec", "rm16", "m", "o16 ff /1", TF_LOCK },
    { "dec", "rm32", "m", "o32 ff /1", TF_LOCK },
    { "dec", "rm64", "m", "o64 ff /1", TF_LOCK | TF_LONG },

    /* PUSH / POP */
    { "push", "reg16", "r", "o16 50+r", 0 },
    { "push", "reg32", "r", "o32 50+r", TF_NOLONG },
    { "push", "reg64", "r", "o64nw 50+r", TF_LONG },
    { "push", "rm16", "m", "o16 ff /6", 0 },
    { "push", "rm32", "m", "o32 ff /6", TF_NOLONG },
    { "push", "rm64", "m", "o64nw ff /6", TF_LONG },
    { "push", "reg_es", "-", "06", TF_NOLONG },
    { "push", "reg_cs", "-", "0e", TF_NOLONG },
    { "push", "reg_ss", "-", "16", TF_NOLONG },
    { "push", "reg_ds", "-", "1e", TF_NOLONG },
    { "push", "reg_fs", "-", "0f a0", 0 },
    { "push", "reg_gs", "-", "0f a8", 0 },
    { "push", "ibyte", "i", "6a ib,s", 0 },
    { "push", "sbyteword", "i", "o16 6a ib,s", TF_DEFSZ },
    { "push", "imm", "i", "o16 68 iw", TF_DEFSZ | TF_O16IMM },
    { "push", "sbytedword", "i", "o32 6a ib,s", TF_DEFSZ | TF_NOLONG },
    { "push", "imm", "i", "o32 68 id", TF_DEFSZ | TF_NOLONG | TF_O32IMM },
    { "push", "sbyteqword", "i", "o64nw 6a ib,s", TF_DEFSZ | TF_LONG },
    { "push", "imm", "i", "o64nw 68 id,s", TF_DEFSZ | TF_LONG | TF_O64IMM },
    { "pop", "reg16", "r", "o16 58+r", 0 },
    { "pop", "reg32", "r", "o32 58+r", TF_NOLONG },
    { "pop", "reg64", "r", "o64nw 58+r", TF_LONG },
    { "pop", "rm16", "m", "o16 8f /0", 0 },
    { "pop", "rm32", "m", "o32 8f /0", TF_NOLONG },
    { "pop", "rm64", "m", "o64nw 8f /0", TF_LONG },
    { "pop", "reg_es", "-", "07", TF_NOLONG },
    { "pop", "reg_ss", "-", "17", TF_NOLONG },
    { "pop", "reg_ds", "-", "1f", TF_NOLONG },
    { "pop", "reg_fs", "-", "0f a1", 0 },
    { "pop", "reg_gs", "-", "0f a9", 0 },

    /* XCHG */
    { "xchg", "reg_ax,reg16", "-r", "o16 90+r", 0 },
    { "xchg", "reg_eax,reg32na", "-r", "o32 90+r", 0 },
    { "xchg", "reg_rax,reg64", "-r", "o64 90+r", TF_LONG },
    { "xchg", "reg16,reg_ax", "r-", "o16 90+r", 0 },
    { "xchg", "reg32na,reg_eax", "r-", "o32 90+r", 0 },
    { "xchg", "reg64,reg_rax", "r-", "o64 90+r", TF_LONG },
    { "xchg", "reg_eax,reg_eax", "--", "o32 90", TF_NOLONG },
    { "xchg", "reg8,mem", "rm", "86 /r", TF_SM | TF_LOCK },
    { "xchg", "reg8,reg8", "rm", "86 /r", 0 },
    { "xchg", "reg16,mem", "rm", "o16 87 /r", TF_SM | TF_LOCK },
    { "xchg", "reg16,reg16", "rm", "o16 87 /r", 0 },
    { "xchg", "reg32,mem", "rm", "o32 87 /r", TF_SM | TF_LOCK },
    { "xchg", "reg32,reg32", "rm", "o32 87 /r", 0 },
    { "xchg", "reg64,mem", "rm", "o64 87 /r", TF_SM | TF_LOCK | TF_LONG },
    { "xchg", "reg64,reg64", "rm", "o64 87 /r", TF_LONG },
    { "xchg", "mem,reg8", "mr", "86 /r", TF_SM | TF_LOCK },
    { "xchg", "mem,reg16", "mr", "o16 87 /r", TF_SM | TF_LOCK },
    { "xchg", "mem,reg32", "mr", "o32 87 /r", TF_SM | TF_LOCK },
    { "xchg", "mem,reg64", "mr", "o64 87 /r", TF_SM | TF_LOCK | TF_LONG },

    /* LEA, the far-pointer loads, MOVZX / MOVSX */
    { "lea", "reg16,mem", "rm", "o16 8d /r", 0 },
    { "lea", "reg32,mem", "rm", "o32 8d /r", 0 },
    { "lea", "reg64,mem", "rm", "o64 8d /r", TF_LONG },
    { "les", "reg16,mem", "rm", "o16 c4 /r", TF_NOLONG },
    { "les", "reg32,mem", "rm", "o32 c4 /r", TF_NOLONG },
    { "lds", "reg16,mem", "rm", "o16 c5 /r", TF_NOLONG },
    { "lds", "reg32,mem", "rm", "o32 c5 /r", TF_NOLONG },
    { "lss", "reg16,mem", "rm", "o16 0f b2 /r", 0 },
    { "lss", "reg32,mem", "rm", "o32 0f b2 /r", 0 },
    { "lss", "reg64,mem", "rm", "o64 0f b2 /r", TF_LONG },
    { "lfs", "reg16,mem", "rm", "o16 0f b4 /r", 0 },
    { "lfs", "reg32,mem", "rm", "o32 0f b4 /r", 0 },
    { "lfs", "reg64,mem", "rm", "o64 0f b4 /r", TF_LONG },
    { "lgs", "reg16,mem", "rm", "o16 0f b5 /r", 0 },
    { "lgs", "reg32,mem", "rm", "o32 0f b5 /r", 0 },
    { "lgs", "reg64,mem", "rm", "o64 0f b5 /r", TF_LONG },
    { "movzx", "reg16,rm8", "rm", "o16 0f b6 /r", 0 },
    { "movzx", "reg32,rm8", "rm", "o32 0f b6 /r", 0 },
    { "movzx", "reg64,rm8", "rm", "o64 0f b6 /r", TF_LONG },
    { "movzx", "reg32,rm16", "rm", "o32 0f b7 /r", 0 },
    { "movzx", "reg64,rm16", "rm", "o64 0f b7 /r", TF_LONG },
    { "movsx", "reg16,rm8", "rm", "o16 0f be /r", 0 },
    { "movsx", "reg32,rm8", "rm", "o32 0f be /r", 0 },
    { "movsx", "reg64,rm8", "rm", "o64 0f be /r", TF_LONG },
    { "movsx", "reg32,rm16", "rm", "o32 0f bf /r", 0 },
    { "movsx", "reg64,rm16", "rm", "o64 0f bf /r", TF_LONG },
    { "movsxd", "reg64,rm32", "rm", "o64 63 /r", TF_LONG },
    { "movsx", "reg64,rm32", "rm", "o64 63 /r", TF_LONG },

    /* IN / OUT / INT / RET / ENTER */
    { "in", "reg_al,imm8", "-i", "e4 ib,u", 0 },
    { "in", "reg_ax,imm8", "-i", "o16 e5 ib,u", 0 },
    { "in", "reg_eax,imm8", "-i", "o32 e5 ib,u", 0 },
    { "in", "reg_al,reg_dx", "--", "ec", 0 },
    { "in", "reg_ax,reg_dx", "--", "o16 ed", 0 },
    { "in", "reg_eax,reg_dx", "--", "o32 ed", 0 },
    { "out", "imm8,reg_al", "i-", "e6 ib,u", 0 },
    { "out", "imm8,reg_ax", "i-", "o16 e7 ib,u", 0 },
    { "out", "imm8,reg_eax", "i-", "o32 e7 ib,u", 0 },
    { "out", "reg_dx,reg_al", "--", "ee", 0 },
    { "out", "reg_dx,reg_ax", "--", "o16 ef", 0 },
    { "out", "reg_dx,reg_eax", "--", "o32 ef", 0 },
    { "int", "imm8", "i", "cd ib,u", 0 },
    { "int1", "", "", "f1", 0 },
    { "icebp", "", "", "f1", 0 },
    { "int3", "", "", "cc", 0 },
    { "into", "", "", "ce", TF_NOLONG },
    { "ret", "", "", "c3", 0 },
    { "ret", "imm16", "i", "c2 iw", 0 },
    { "retn", "", "", "c3", 0 },
    { "retn", "imm16", "i", "c2 iw", 0 },
    { "retq", "", "", "c3", TF_LONG },
    { "retq", "imm16", "i", "c2 iw", TF_LONG },
    { "retf", "", "", "cb", 0 },
    { "retf", "imm16", "i", "ca iw", 0 },
    { "retfw", "", "", "o16 cb", 0 },
    { "retfw", "imm16", "i", "o16 ca iw", 0 },
    { "retfd", "", "", "o32 cb", 0 },
    { "retfd", "imm16", "i", "o32 ca iw", 0 },
    { "retfq", "", "", "o64 cb", TF_LONG },
    { "retfq", "imm16", "i", "o64 ca iw", TF_LONG },
    { "iret", "", "", "cf", 0 },
    { "iretw", "", "", "o16 cf", 0 },
    { "iretd", "", "", "o32 cf", 0 },
    { "iretq", "", "", "o64 cf", TF_LONG },
    { "enter", "imm16,imm8", "ij", "c8 iw ib,u", 0 },
    { "leave", "", "", "c9", 0 },

    /* string instructions */
    { "movsb", "", "", "a4", 0 }, { "movsw", "", "", "o16 a5", 0 },
    { "movsd", "", "", "o32 a5", 0 }, { "movsq", "", "", "o64 a5", TF_LONG },
    { "cmpsb", "", "", "a6", 0 }, { "cmpsw", "", "", "o16 a7", 0 },
    { "cmpsd", "", "", "o32 a7", 0 }, { "cmpsq", "", "", "o64 a7", TF_LONG },
    { "stosb", "", "", "aa", 0 }, { "stosw", "", "", "o16 ab", 0 },
    { "stosd", "", "", "o32 ab", 0 }, { "stosq", "", "", "o64 ab", TF_LONG },
    { "lodsb", "", "", "ac", 0 }, { "lodsw", "", "", "o16 ad", 0 },
    { "lodsd", "", "", "o32 ad", 0 }, { "lodsq", "", "", "o64 ad", TF_LONG },
    { "scasb", "", "", "ae", 0 }, { "scasw", "", "", "o16 af", 0 },
    { "scasd", "", "", "o32 af", 0 }, { "scasq", "", "", "o64 af", TF_LONG },
    { "insb", "", "", "6c", 0 }, { "insw", "", "", "o16 6d", 0 }, { "insd", "", "", "o32 6d", 0 },
    { "outsb", "", "", "6e", 0 }, { "outsw", "", "", "o16 6f", 0 }, { "outsd", "", "", "o32 6f", 0 },

    /* no operands */
    { "nop", "", "", "90", 0 },
    { "nop", "rm16", "m", "o16 0f 1f /0", 0 },
    { "nop", "rm32", "m", "o32 0f 1f /0", 0 },
    { "nop", "rm64", "m", "o64 0f 1f /0", TF_LONG },
    { "pause", "", "", "pf3 90", 0 },
    { "hlt", "", "", "f4", 0 },
    { "cli", "", "", "fa", 0 }, { "sti", "", "", "fb", 0 },
    { "cld", "", "", "fc", 0 }, { "std", "", "", "fd", 0 },
    { "clc", "", "", "f8", 0 }, { "stc", "", "", "f9", 0 }, { "cmc", "", "", "f5", 0 },
    { "lahf", "", "", "9f", 0 }, { "sahf", "", "", "9e", 0 },
    { "wait", "", "", "9b", 0 }, { "fwait", "", "", "9b", 0 },
    /* x87 control (FPU state set-up; no x87 arithmetic) */
    { "fninit", "", "", "db e3", 0 }, { "finit", "", "", "9b db e3", 0 },
    { "fnclex", "", "", "db e2", 0 }, { "fclex", "", "", "9b db e2", 0 },
    { "fldcw", "mem", "m", "d9 /5", 0 },
    { "fnstcw", "mem", "m", "d9 /7", 0 }, { "fstcw", "mem", "m", "9b d9 /7", 0 },
    { "fnstsw", "reg_ax", "-", "df e0", 0 }, { "fnstsw", "mem", "m", "dd /7", 0 },
    { "fstsw", "reg_ax", "-", "9b df e0", 0 }, { "fstsw", "mem", "m", "9b dd /7", 0 },
    { "fldenv", "mem", "m", "d9 /4", 0 },
    { "fnstenv", "mem", "m", "d9 /6", 0 }, { "fstenv", "mem", "m", "9b d9 /6", 0 },
    { "frstor", "mem", "m", "dd /4", 0 },
    { "fnsave", "mem", "m", "dd /6", 0 }, { "fsave", "mem", "m", "9b dd /6", 0 },
    { "emms", "", "", "0f 77", 0 },
    { "xlatb", "", "", "d7", 0 }, { "xlat", "", "", "d7", 0 },
    { "cbw", "", "", "o16 98", 0 }, { "cwde", "", "", "o32 98", 0 }, { "cdqe", "", "", "o64 98", TF_LONG },
    { "cwd", "", "", "o16 99", 0 }, { "cdq", "", "", "o32 99", 0 }, { "cqo", "", "", "o64 99", TF_LONG },
    { "pushf", "", "", "9c", 0 }, { "pushfw", "", "", "o16 9c", 0 },
    { "pushfd", "", "", "o32 9c", TF_NOLONG }, { "pushfq", "", "", "9c", TF_LONG },
    { "popf", "", "", "9d", 0 }, { "popfw", "", "", "o16 9d", 0 },
    { "popfd", "", "", "o32 9d", TF_NOLONG }, { "popfq", "", "", "9d", TF_LONG },
    { "pusha", "", "", "60", TF_NOLONG }, { "pushaw", "", "", "o16 60", TF_NOLONG },
    { "pushad", "", "", "o32 60", TF_NOLONG },
    { "popa", "", "", "61", TF_NOLONG }, { "popaw", "", "", "o16 61", TF_NOLONG },
    { "popad", "", "", "o32 61", TF_NOLONG },
    { "ud2", "", "", "0f 0b", 0 },
    { "cpuid", "", "", "0f a2", 0 },
    { "rdmsr", "", "", "0f 32", 0 }, { "wrmsr", "", "", "0f 30", 0 },
    { "rdtsc", "", "", "0f 31", 0 }, { "rdpmc", "", "", "0f 33", 0 },
    { "rdtscp", "", "", "0f 01 f9", 0 },
    { "wbinvd", "", "", "0f 09", 0 }, { "invd", "", "", "0f 08", 0 }, { "clts", "", "", "0f 06", 0 },
    { "syscall", "", "", "0f 05", 0 }, { "sysret", "", "", "0f 07", 0 },
    { "sysretq", "", "", "o64 0f 07", TF_LONG },
    { "sysenter", "", "", "0f 34", 0 }, { "sysexit", "", "", "0f 35", 0 },
    { "swapgs", "", "", "0f 01 f8", TF_LONG },
    { "mfence", "", "", "0f ae f0", 0 }, { "lfence", "", "", "0f ae e8", 0 }, { "sfence", "", "", "0f ae f8", 0 },
    { "monitor", "", "", "0f 01 c8", 0 }, { "mwait", "", "", "0f 01 c9", 0 },
    { "xgetbv", "", "", "0f 01 d0", 0 }, { "xsetbv", "", "", "0f 01 d1", 0 },
    { "stac", "", "", "0f 01 cb", 0 }, { "clac", "", "", "0f 01 ca", 0 },
    { "endbr64", "", "", "pf3 0f 1e fa", 0 }, { "endbr32", "", "", "pf3 0f 1e fb", 0 },

    /* system */
    { "lgdt", "mem", "m", "0f 01 /2", 0 },
    { "lidt", "mem", "m", "0f 01 /3", 0 },
    { "sgdt", "mem", "m", "0f 01 /0", 0 },
    { "sidt", "mem", "m", "0f 01 /1", 0 },
    { "lmsw", "mem", "m", "0f 01 /6", 0 },
    { "lmsw", "reg16", "m", "0f 01 /6", 0 },
    { "smsw", "mem", "m", "0f 01 /4", 0 },
    { "smsw", "reg16", "m", "0f 01 /4", 0 },
    { "smsw", "reg32", "m", "o32 0f 01 /4", 0 },
    { "smsw", "reg64", "m", "o64 0f 01 /4", TF_LONG },
    { "invlpg", "mem", "m", "0f 01 /7", 0 },
    { "lldt", "mem", "m", "0f 00 /2", 0 },
    { "lldt", "reg16", "m", "0f 00 /2", 0 },
    { "ltr", "mem", "m", "0f 00 /3", 0 },
    { "ltr", "reg16", "m", "0f 00 /3", 0 },
    { "sldt", "mem", "m", "0f 00 /0", 0 },
    { "sldt", "reg16", "m", "o16 0f 00 /0", 0 },
    { "sldt", "reg32", "m", "o32 0f 00 /0", 0 },
    { "sldt", "reg64", "m", "o64 0f 00 /0", TF_LONG },
    { "str", "mem", "m", "0f 00 /1", 0 },
    { "str", "reg16", "m", "o16 0f 00 /1", 0 },
    { "str", "reg32", "m", "o32 0f 00 /1", 0 },
    { "str", "reg64", "m", "o64 0f 00 /1", TF_LONG },
    { "verr", "mem", "m", "0f 00 /4", 0 },
    { "verr", "reg16", "m", "0f 00 /4", 0 },
    { "verw", "mem", "m", "0f 00 /5", 0 },
    { "verw", "reg16", "m", "0f 00 /5", 0 },
    { "clflush", "mem", "m", "0f ae /7", 0 },
    { "fxsave", "mem", "m", "0f ae /0", 0 },
    { "fxrstor", "mem", "m", "0f ae /1", 0 },
    { "fxsave64", "mem", "m", "o64 0f ae /0", TF_LONG },
    { "fxrstor64", "mem", "m", "o64 0f ae /1", TF_LONG },
    { "ldmxcsr", "mem", "m", "0f ae /2", 0 },
    { "stmxcsr", "mem", "m", "0f ae /3", 0 },
    { "xsave", "mem", "m", "0f ae /4", 0 },
    { "xrstor", "mem", "m", "0f ae /5", 0 },
    { "xsaveopt", "mem", "m", "0f ae /6", 0 },
    { "xsave64", "mem", "m", "o64 0f ae /4", TF_LONG },
    { "xrstor64", "mem", "m", "o64 0f ae /5", TF_LONG },
    { "xsaveopt64", "mem", "m", "o64 0f ae /6", TF_LONG },
    { "rdrand", "reg16", "m", "o16 0f c7 /6", 0 },
    { "rdrand", "reg32", "m", "o32 0f c7 /6", 0 },
    { "rdrand", "reg64", "m", "o64 0f c7 /6", TF_LONG },
    { "rdseed", "reg16", "m", "o16 0f c7 /7", 0 },
    { "rdseed", "reg32", "m", "o32 0f c7 /7", 0 },
    { "rdseed", "reg64", "m", "o64 0f c7 /7", TF_LONG },

    /* bits */
    { "bswap", "reg32", "r", "o32 0f c8+r", 0 },
    { "bswap", "reg64", "r", "o64 0f c8+r", TF_LONG },
    { "xadd", "rm8,reg8", "mr", "0f c0 /r", TF_SM | TF_LOCK },
    { "xadd", "rm16,reg16", "mr", "o16 0f c1 /r", TF_SM | TF_LOCK },
    { "xadd", "rm32,reg32", "mr", "o32 0f c1 /r", TF_SM | TF_LOCK },
    { "xadd", "rm64,reg64", "mr", "o64 0f c1 /r", TF_SM | TF_LOCK | TF_LONG },
    { "cmpxchg", "rm8,reg8", "mr", "0f b0 /r", TF_SM | TF_LOCK },
    { "cmpxchg", "rm16,reg16", "mr", "o16 0f b1 /r", TF_SM | TF_LOCK },
    { "cmpxchg", "rm32,reg32", "mr", "o32 0f b1 /r", TF_SM | TF_LOCK },
    { "cmpxchg", "rm64,reg64", "mr", "o64 0f b1 /r", TF_SM | TF_LOCK | TF_LONG },
    { "cmpxchg8b", "mem", "m", "0f c7 /1", TF_LOCK },
    { "cmpxchg16b", "mem", "m", "o64 0f c7 /1", TF_LOCK | TF_LONG },
    { "bsf", "reg16,rm16", "rm", "o16 0f bc /r", TF_SM },
    { "bsf", "reg32,rm32", "rm", "o32 0f bc /r", TF_SM },
    { "bsf", "reg64,rm64", "rm", "o64 0f bc /r", TF_SM | TF_LONG },
    { "bsr", "reg16,rm16", "rm", "o16 0f bd /r", TF_SM },
    { "bsr", "reg32,rm32", "rm", "o32 0f bd /r", TF_SM },
    { "bsr", "reg64,rm64", "rm", "o64 0f bd /r", TF_SM | TF_LONG },
    { "popcnt", "reg16,rm16", "rm", "o16 pf3 0f b8 /r", TF_SM },
    { "popcnt", "reg32,rm32", "rm", "o32 pf3 0f b8 /r", TF_SM },
    { "popcnt", "reg64,rm64", "rm", "o64 pf3 0f b8 /r", TF_SM | TF_LONG },
    { "lzcnt", "reg16,rm16", "rm", "o16 pf3 0f bd /r", TF_SM },
    { "lzcnt", "reg32,rm32", "rm", "o32 pf3 0f bd /r", TF_SM },
    { "lzcnt", "reg64,rm64", "rm", "o64 pf3 0f bd /r", TF_SM | TF_LONG },
    { "tzcnt", "reg16,rm16", "rm", "o16 pf3 0f bc /r", TF_SM },
    { "tzcnt", "reg32,rm32", "rm", "o32 pf3 0f bc /r", TF_SM },
    { "tzcnt", "reg64,rm64", "rm", "o64 pf3 0f bc /r", TF_SM | TF_LONG },
    { "shld", "rm16,reg16,imm8", "mri", "o16 0f a4 /r ib,u", 0 },
    { "shld", "rm32,reg32,imm8", "mri", "o32 0f a4 /r ib,u", 0 },
    { "shld", "rm64,reg64,imm8", "mri", "o64 0f a4 /r ib,u", TF_LONG },
    { "shld", "rm16,reg16,reg_cl", "mr-", "o16 0f a5 /r", 0 },
    { "shld", "rm32,reg32,reg_cl", "mr-", "o32 0f a5 /r", 0 },
    { "shld", "rm64,reg64,reg_cl", "mr-", "o64 0f a5 /r", TF_LONG },
    { "shrd", "rm16,reg16,imm8", "mri", "o16 0f ac /r ib,u", 0 },
    { "shrd", "rm32,reg32,imm8", "mri", "o32 0f ac /r ib,u", 0 },
    { "shrd", "rm64,reg64,imm8", "mri", "o64 0f ac /r ib,u", TF_LONG },
    { "shrd", "rm16,reg16,reg_cl", "mr-", "o16 0f ad /r", 0 },
    { "shrd", "rm32,reg32,reg_cl", "mr-", "o32 0f ad /r", 0 },
    { "shrd", "rm64,reg64,reg_cl", "mr-", "o64 0f ad /r", TF_LONG },

    /* indirect jumps and calls (direct ones are in as_enc.c) */
    { "call", "memfar", "m", "o64 ff /3", TF_LONG },
    { "call", "memfar", "m", "ff /3", TF_NOLONG },
    { "call", "memfar16", "m", "o16 ff /3", 0 },
    { "call", "memfar32", "m", "o32 ff /3", 0 },
    { "call", "memfar64", "m", "o64 ff /3", TF_LONG },
    { "jmp", "memfar", "m", "o64 ff /5", TF_LONG },
    { "jmp", "memfar", "m", "ff /5", TF_NOLONG },
    { "jmp", "memfar16", "m", "o16 ff /5", 0 },
    { "jmp", "memfar32", "m", "o32 ff /5", 0 },
    { "jmp", "memfar64", "m", "o64 ff /5", TF_LONG },
    { "call", "rm16", "m", "o16 ff /2", TF_NOLONG },
    { "call", "rm32", "m", "o32 ff /2", TF_NOLONG },
    { "call", "rm64", "m", "o64nw ff /2", TF_LONG },
    { "jmp", "rm16", "m", "o16 ff /4", TF_NOLONG },
    { "jmp", "rm32", "m", "o32 ff /4", TF_NOLONG },
    { "jmp", "rm64", "m", "o64nw ff /4", TF_LONG },
    { 0, 0, 0, 0, 0 }
};

/* the ALU group: add or adc sbb and sub xor cmp */
static const char *alu_names[8] = { "add", "or", "adc", "sbb", "and", "sub", "xor", "cmp" };
/* shifts: rol ror rcl rcr shl shr sal sar */
static const char *sh_names[8] = { "rol", "ror", "rcl", "rcr", "shl", "shr", "sal", "sar" };
static const int sh_digit[8] = { 0, 1, 2, 3, 4, 5, 4, 7 };
/* F6/F7: not neg mul imul div idiv */
static const char *f7_names[6] = { "not", "neg", "mul", "imul", "div", "idiv" };
static const int f7_digit[6] = { 2, 3, 4, 5, 6, 7 };
/* bit tests: bt bts btr btc */
static const char *bt_names[4] = { "bt", "bts", "btr", "btc" };
static const int bt_op[4] = { 0xa3, 0xab, 0xb3, 0xbb };
static const int bt_digit[4] = { 4, 5, 6, 7 };

/* condition codes and their aliases */
static const char *cc_names[] = {
    "o", "no", "b", "c", "nae", "ae", "nb", "nc", "e", "z", "ne", "nz", "be", "na", "a", "nbe",
    "s", "ns", "p", "pe", "np", "po", "l", "nge", "ge", "nl", "le", "ng", "g", "nle", 0
};
static const int cc_codes[] = {
    0, 1, 2, 2, 2, 3, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7,
    8, 9, 10, 10, 11, 11, 12, 12, 13, 13, 14, 14, 15, 15
};

/* ------------------------------------------------------------------ */
/* the compiled table */
CTmpl *as_tmpl;
int    as_ntmpl;
static int captmpl;

static Map mnmap;
static char **mnnames;
static int  *mnfirst;
static int  *mnlast;
int  as_nmnem;
static int capmnem;
int *as_mnem_first;
int *as_mnem_ccode;     /* Jcc/SETcc/CMOVcc: the condition, else -1 */
int *as_mnem_branch;    /* BR_* */

static int mnem_add(const char *name)
{
    void *v = map_get(&mnmap, name, xstrlen(name));
    int id;
    if (v) return (int)((u64)v - 1);
    if (as_nmnem == capmnem) {
        int nc = capmnem ? capmnem * 2 : 256;
        mnnames = (char **)xgrow(mnnames, sizeof(char *) * (u64)capmnem, sizeof(char *) * (u64)nc);
        mnfirst = (int *)xgrow(mnfirst, sizeof(int) * (u64)capmnem, sizeof(int) * (u64)nc);
        mnlast = (int *)xgrow(mnlast, sizeof(int) * (u64)capmnem, sizeof(int) * (u64)nc);
        as_mnem_ccode = (int *)xgrow(as_mnem_ccode, sizeof(int) * (u64)capmnem, sizeof(int) * (u64)nc);
        as_mnem_branch = (int *)xgrow(as_mnem_branch, sizeof(int) * (u64)capmnem, sizeof(int) * (u64)nc);
        capmnem = nc;
    }
    id = as_nmnem++;
    mnnames[id] = xstrdup(name);
    mnfirst[id] = -1;
    mnlast[id] = -1;
    as_mnem_ccode[id] = -1;
    as_mnem_branch[id] = 0;
    map_put(&mnmap, name, xstrlen(name), (void *)(u64)(id + 1));
    return id;
}

static int hexval(const char *s, int *out)
{
    int v = 0, i;
    for (i = 0; i < 2; i++) {
        int c = (u8)s[i], d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else return 0;
        v = v * 16 + d;
    }
    *out = v;
    return 1;
}

static int streq(const char *a, u64 n, const char *b)
{
    return xstrlen(b) == n && !xstrncmp(a, b, n);
}

static void parse_opkind(const char *s, u64 n, TOp *t)
{
    t->kind = 0;
    t->size = 0;
    t->reg = -1;
    if (n > 4 && !xstrncmp(s, "reg_", 4)) {
        t->kind = K_SPEC;
        t->reg = reg_lookup(s + 4, n - 4);
        if (t->reg < 0) die("as: bad template register", xstrndup(s, n), "");
        t->size = as_regs[t->reg].size;
        return;
    }
    if (streq(s, n, "reg8")) { t->kind = K_REG; t->size = 1; return; }
    if (streq(s, n, "reg16")) { t->kind = K_REG; t->size = 2; return; }
    if (streq(s, n, "reg32")) { t->kind = K_REG; t->size = 4; return; }
    if (streq(s, n, "reg64")) { t->kind = K_REG; t->size = 8; return; }
    if (streq(s, n, "reg16na")) { t->kind = K_REGNA; t->size = 2; return; }
    if (streq(s, n, "reg32na")) { t->kind = K_REGNA; t->size = 4; return; }
    if (streq(s, n, "reg64na")) { t->kind = K_REGNA; t->size = 8; return; }
    if (streq(s, n, "rm8")) { t->kind = K_RM; t->size = 1; return; }
    if (streq(s, n, "rm16")) { t->kind = K_RM; t->size = 2; return; }
    if (streq(s, n, "rm32")) { t->kind = K_RM; t->size = 4; return; }
    if (streq(s, n, "rm64")) { t->kind = K_RM; t->size = 8; return; }
    if (streq(s, n, "mem")) { t->kind = K_MEM; return; }
    if (streq(s, n, "mem8")) { t->kind = K_MEM; t->size = 1; return; }
    if (streq(s, n, "mem16")) { t->kind = K_MEM; t->size = 2; return; }
    if (streq(s, n, "mem32")) { t->kind = K_MEM; t->size = 4; return; }
    if (streq(s, n, "mem64")) { t->kind = K_MEM; t->size = 8; return; }
    if (streq(s, n, "memfar")) { t->kind = K_MEMFAR; return; }
    if (streq(s, n, "memfar16")) { t->kind = K_MEMFAR; t->size = 2; return; }
    if (streq(s, n, "memfar32")) { t->kind = K_MEMFAR; t->size = 4; return; }
    if (streq(s, n, "memfar64")) { t->kind = K_MEMFAR; t->size = 8; return; }
    if (streq(s, n, "mem_offs")) { t->kind = K_MOFFS; return; }
    if (streq(s, n, "imm")) { t->kind = K_IMM; return; }
    if (streq(s, n, "imm8")) { t->kind = K_IMMN; t->size = 1; return; }
    if (streq(s, n, "imm16")) { t->kind = K_IMMN; t->size = 2; return; }
    if (streq(s, n, "imm32")) { t->kind = K_IMMN; t->size = 4; return; }
    if (streq(s, n, "ibyte")) { t->kind = K_IBYTE; t->size = 1; return; }
    if (streq(s, n, "sbyteword")) { t->kind = K_SBYTE; t->size = 2; return; }
    if (streq(s, n, "sbytedword")) { t->kind = K_SBYTE; t->size = 4; return; }
    if (streq(s, n, "sbyteqword")) { t->kind = K_SBYTE; t->size = 8; return; }
    if (streq(s, n, "udword")) { t->kind = K_UDWORD; t->size = 8; return; }
    if (streq(s, n, "sdword")) { t->kind = K_SDWORD; t->size = 8; return; }
    if (streq(s, n, "unity")) { t->kind = K_UNITY; return; }
    if (streq(s, n, "sreg")) { t->kind = K_SREG; t->size = 2; return; }
    if (streq(s, n, "creg")) { t->kind = K_CREG; return; }
    if (streq(s, n, "dreg")) { t->kind = K_DREG; return; }
    die("as: bad template operand", xstrndup(s, n), "");
}

static void parse_code(const char *s, CTmpl *t)
{
    const char *p = s;
    t->ncode = 0;
    while (*p) {
        const char *w;
        u64 n;
        int v;
        while (*p == ' ') p++;
        if (!*p) break;
        w = p;
        while (*p && *p != ' ') p++;
        n = (u64)(p - w);
        if (streq(w, n, "o16")) t->code[t->ncode++] = CO_O16;
        else if (streq(w, n, "o32")) t->code[t->ncode++] = CO_O32;
        else if (streq(w, n, "o64")) t->code[t->ncode++] = CO_O64;
        else if (streq(w, n, "o64nw")) t->code[t->ncode++] = CO_O64NW;
        else if (streq(w, n, "a16")) t->code[t->ncode++] = CO_A16;
        else if (streq(w, n, "a32")) t->code[t->ncode++] = CO_A32;
        else if (streq(w, n, "pf3")) t->code[t->ncode++] = CO_PF3;
        else if (streq(w, n, "pf2")) t->code[t->ncode++] = CO_PF2;
        else if (streq(w, n, "p66")) t->code[t->ncode++] = CO_P66;
        else if (streq(w, n, "/r")) t->code[t->ncode++] = CO_MODRM_R;
        else if (n == 2 && w[0] == '/' && w[1] >= '0' && w[1] <= '7') {
            t->code[t->ncode++] = CO_MODRM_D;
            t->code[t->ncode++] = w[1] - '0';
        }
        else if (streq(w, n, "ib")) t->code[t->ncode++] = CO_IB;
        else if (streq(w, n, "ib,s")) t->code[t->ncode++] = CO_IBS;
        else if (streq(w, n, "ib,u")) t->code[t->ncode++] = CO_IBU;
        else if (streq(w, n, "iw")) t->code[t->ncode++] = CO_IW;
        else if (streq(w, n, "id")) t->code[t->ncode++] = CO_ID;
        else if (streq(w, n, "id,s")) t->code[t->ncode++] = CO_IDS;
        else if (streq(w, n, "iq")) t->code[t->ncode++] = CO_IQ;
        else if (streq(w, n, "iwd")) t->code[t->ncode++] = CO_IWD;
        else if (streq(w, n, "iwdq")) t->code[t->ncode++] = CO_IWDQ;
        else if (n == 4 && w[2] == '+' && w[3] == 'r' && hexval(w, &v)) {
            t->code[t->ncode++] = CO_PLUSR;
            t->code[t->ncode++] = v;
        }
        else if (n == 2 && hexval(w, &v)) {
            t->code[t->ncode++] = CO_BYTE;
            t->code[t->ncode++] = v;
        }
        else die("as: bad template code", xstrndup(w, n), s);
    }
}

static void add_tmpl(const char *mn, const char *ops, const char *roles, const char *code, int flags)
{
    CTmpl *t;
    int m = mnem_add(mn), i;
    const char *p = ops;
    if (as_ntmpl == captmpl) {
        int nc = captmpl ? captmpl * 2 : 512;
        as_tmpl = (CTmpl *)xgrow(as_tmpl, sizeof(CTmpl) * (u64)captmpl, sizeof(CTmpl) * (u64)nc);
        captmpl = nc;
    }
    t = &as_tmpl[as_ntmpl];
    xmemset(t, 0, sizeof(CTmpl));
    t->mnem = m;
    t->flags = flags;
    t->next = -1;
    t->nops = 0;
    while (*p) {
        const char *s = p;
        while (*p && *p != ',') p++;
        parse_opkind(s, (u64)(p - s), &t->op[t->nops]);
        t->nops++;
        if (*p == ',') p++;
    }
    for (i = 0; i < t->nops; i++) t->role[i] = roles[i];
    parse_code(code, t);
    if (mnlast[m] >= 0) as_tmpl[mnlast[m]].next = as_ntmpl;
    else mnfirst[m] = as_ntmpl;
    mnlast[m] = as_ntmpl;
    as_ntmpl++;
}

static char *hx(int v)
{
    char *s = (char *)xalloc(3);
    const char *h = "0123456789abcdef";
    s[0] = h[(v >> 4) & 15];
    s[1] = h[v & 15];
    s[2] = 0;
    return s;
}

static char *cat(const char *a, const char *b)
{
    return xstrcat3(a, b, "");
}

static char *dig(int d)
{
    char *s = (char *)xalloc(3);
    s[0] = '/';
    s[1] = (char)('0' + d);
    s[2] = 0;
    return s;
}

static void gen_alu(void)
{
    int i;
    for (i = 0; i < 8; i++) {
        const char *n = alu_names[i];
        int b = i * 8, lk = i == 7 ? 0 : TF_LOCK;
        char *d = dig(i);
        add_tmpl(n, "rm8,reg8", "mr", xstrcat3(hx(b), " /r", ""), TF_SM | lk);
        add_tmpl(n, "rm16,reg16", "mr", xstrcat3("o16 ", hx(b + 1), " /r"), TF_SM | lk);
        add_tmpl(n, "rm32,reg32", "mr", xstrcat3("o32 ", hx(b + 1), " /r"), TF_SM | lk);
        add_tmpl(n, "rm64,reg64", "mr", xstrcat3("o64 ", hx(b + 1), " /r"), TF_SM | lk | TF_LONG);
        add_tmpl(n, "reg8,rm8", "rm", xstrcat3(hx(b + 2), " /r", ""), TF_SM);
        add_tmpl(n, "reg16,rm16", "rm", xstrcat3("o16 ", hx(b + 3), " /r"), TF_SM);
        add_tmpl(n, "reg32,rm32", "rm", xstrcat3("o32 ", hx(b + 3), " /r"), TF_SM);
        add_tmpl(n, "reg64,rm64", "rm", xstrcat3("o64 ", hx(b + 3), " /r"), TF_SM | TF_LONG);
        add_tmpl(n, "rm16,ibyte", "mi", xstrcat3("o16 83 ", d, " ib,s"), lk);
        add_tmpl(n, "rm32,ibyte", "mi", xstrcat3("o32 83 ", d, " ib,s"), lk);
        add_tmpl(n, "rm64,ibyte", "mi", xstrcat3("o64 83 ", d, " ib,s"), lk | TF_LONG);
        add_tmpl(n, "reg_al,imm", "-i", xstrcat3(hx(b + 4), " ib", ""), TF_SM);
        add_tmpl(n, "reg_ax,sbyteword", "mi", xstrcat3("o16 83 ", d, " ib,s"), TF_SM);
        add_tmpl(n, "reg_ax,imm", "-i", xstrcat3("o16 ", hx(b + 5), " iw"), TF_SM);
        add_tmpl(n, "reg_eax,sbytedword", "mi", xstrcat3("o32 83 ", d, " ib,s"), TF_SM);
        add_tmpl(n, "reg_eax,imm", "-i", xstrcat3("o32 ", hx(b + 5), " id"), TF_SM);
        add_tmpl(n, "reg_rax,sbyteqword", "mi", xstrcat3("o64 83 ", d, " ib,s"), TF_SM | TF_LONG);
        add_tmpl(n, "reg_rax,imm", "-i", xstrcat3("o64 ", hx(b + 5), " id,s"), TF_SM | TF_LONG);
        add_tmpl(n, "rm8,imm", "mi", xstrcat3("80 ", d, " ib"), TF_SM | lk);
        add_tmpl(n, "rm16,sbyteword", "mi", xstrcat3("o16 83 ", d, " ib,s"), TF_SM | lk);
        add_tmpl(n, "rm16,imm", "mi", xstrcat3("o16 81 ", d, " iw"), TF_SM | lk);
        add_tmpl(n, "rm32,sbytedword", "mi", xstrcat3("o32 83 ", d, " ib,s"), TF_SM | lk);
        add_tmpl(n, "rm32,imm", "mi", xstrcat3("o32 81 ", d, " id"), TF_SM | lk);
        add_tmpl(n, "rm64,sbyteqword", "mi", xstrcat3("o64 83 ", d, " ib,s"), TF_SM | lk | TF_LONG);
        add_tmpl(n, "rm64,imm", "mi", xstrcat3("o64 81 ", d, " id,s"), TF_SM | lk | TF_LONG);
    }
}

static void gen_misc(void)
{
    int i;
    for (i = 0; i < 8; i++) {
        const char *n = sh_names[i];
        char *d = dig(sh_digit[i]);
        add_tmpl(n, "rm8,unity", "m-", xstrcat3("d0 ", d, ""), 0);
        add_tmpl(n, "rm8,reg_cl", "m-", xstrcat3("d2 ", d, ""), 0);
        add_tmpl(n, "rm8,imm8", "mi", xstrcat3("c0 ", d, " ib,u"), 0);
        add_tmpl(n, "rm16,unity", "m-", xstrcat3("o16 d1 ", d, ""), 0);
        add_tmpl(n, "rm16,reg_cl", "m-", xstrcat3("o16 d3 ", d, ""), 0);
        add_tmpl(n, "rm16,imm8", "mi", xstrcat3("o16 c1 ", d, " ib,u"), 0);
        add_tmpl(n, "rm32,unity", "m-", xstrcat3("o32 d1 ", d, ""), 0);
        add_tmpl(n, "rm32,reg_cl", "m-", xstrcat3("o32 d3 ", d, ""), 0);
        add_tmpl(n, "rm32,imm8", "mi", xstrcat3("o32 c1 ", d, " ib,u"), 0);
        add_tmpl(n, "rm64,unity", "m-", xstrcat3("o64 d1 ", d, ""), TF_LONG);
        add_tmpl(n, "rm64,reg_cl", "m-", xstrcat3("o64 d3 ", d, ""), TF_LONG);
        add_tmpl(n, "rm64,imm8", "mi", xstrcat3("o64 c1 ", d, " ib,u"), TF_LONG);
    }
    for (i = 0; i < 6; i++) {
        const char *n = f7_names[i];
        char *d = dig(f7_digit[i]);
        int lk = i < 2 ? TF_LOCK : 0;
        add_tmpl(n, "rm8", "m", xstrcat3("f6 ", d, ""), lk);
        add_tmpl(n, "rm16", "m", xstrcat3("o16 f7 ", d, ""), lk);
        add_tmpl(n, "rm32", "m", xstrcat3("o32 f7 ", d, ""), lk);
        add_tmpl(n, "rm64", "m", xstrcat3("o64 f7 ", d, ""), lk | TF_LONG);
    }
    for (i = 0; i < 4; i++) {
        const char *n = bt_names[i];
        char *d = dig(bt_digit[i]);
        int lk = i ? TF_LOCK : 0;
        add_tmpl(n, "rm16,reg16", "mr", xstrcat3("o16 0f ", hx(bt_op[i]), " /r"), TF_SM | lk);
        add_tmpl(n, "rm32,reg32", "mr", xstrcat3("o32 0f ", hx(bt_op[i]), " /r"), TF_SM | lk);
        add_tmpl(n, "rm64,reg64", "mr", xstrcat3("o64 0f ", hx(bt_op[i]), " /r"), TF_SM | lk | TF_LONG);
        add_tmpl(n, "rm16,imm8", "mi", xstrcat3("o16 0f ba ", d, " ib,u"), lk);
        add_tmpl(n, "rm32,imm8", "mi", xstrcat3("o32 0f ba ", d, " ib,u"), lk);
        add_tmpl(n, "rm64,imm8", "mi", xstrcat3("o64 0f ba ", d, " ib,u"), lk | TF_LONG);
    }
    for (i = 0; cc_names[i]; i++) {
        int c = cc_codes[i];
        char *jn = cat("j", cc_names[i]);
        char *sn = cat("set", cc_names[i]);
        char *cn = cat("cmov", cc_names[i]);
        int m = mnem_add(jn);
        as_mnem_ccode[m] = c;
        as_mnem_branch[m] = BR_JCC;
        add_tmpl(sn, "rm8", "m", xstrcat3("0f ", hx(0x90 + c), " /0"), 0);
        add_tmpl(cn, "reg16,rm16", "rm", xstrcat3("o16 0f ", hx(0x40 + c), " /r"), TF_SM);
        add_tmpl(cn, "reg32,rm32", "rm", xstrcat3("o32 0f ", hx(0x40 + c), " /r"), TF_SM);
        add_tmpl(cn, "reg64,rm64", "rm", xstrcat3("o64 0f ", hx(0x40 + c), " /r"), TF_SM | TF_LONG);
    }
}

static int tab_ready;

void as_tab_init(void)
{
    int i;
    if (tab_ready) return;
    tab_ready = 1;
    gen_alu();
    for (i = 0; tsrc[i].mn; i++) {
        /* imul's one-operand forms go before the table's two/three-operand ones */
        if (i == 0) gen_misc();
        add_tmpl(tsrc[i].mn, tsrc[i].ops, tsrc[i].roles, tsrc[i].code, tsrc[i].flags);
    }
    as_mnem_branch[mnem_add("jmp")] = BR_JMP;
    as_mnem_branch[mnem_add("call")] = BR_CALL;
    as_mnem_branch[mnem_add("loop")] = BR_LOOP;
    as_mnem_branch[mnem_add("loope")] = BR_LOOPE;
    as_mnem_branch[mnem_add("loopz")] = BR_LOOPE;
    as_mnem_branch[mnem_add("loopne")] = BR_LOOPNE;
    as_mnem_branch[mnem_add("loopnz")] = BR_LOOPNE;
    as_mnem_branch[mnem_add("jcxz")] = BR_JCXZ;
    as_mnem_branch[mnem_add("jecxz")] = BR_JECXZ;
    as_mnem_branch[mnem_add("jrcxz")] = BR_JRCXZ;
    as_mnem_first = mnfirst;
}

int mnem_lookup(const char *s, u64 n)
{
    char tmp[32];
    u64 i;
    void *v;
    as_tab_init();
    if (n >= sizeof(tmp)) return -1;
    for (i = 0; i < n; i++) tmp[i] = (char)xtolower((u8)s[i]);
    tmp[n] = 0;
    v = map_get(&mnmap, tmp, n);
    if (!v) return -1;
    return (int)((u64)v - 1);
}

const char *mnem_name(int m)
{
    return mnnames[m];
}
