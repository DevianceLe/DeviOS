/* as_tab.h -- the compiled instruction templates (as_tab.c), used by the
 * encoder (as_enc.c). */
#ifndef AS_TAB_H
#define AS_TAB_H

#include "as.h"

/* template operand kinds */
enum {
    K_REG = 1, K_REGNA, K_RM, K_MEM, K_MOFFS, K_IMM, K_IMMN, K_IBYTE, K_SBYTE,
    K_UDWORD, K_SDWORD, K_UNITY, K_SPEC, K_SREG, K_CREG, K_DREG, K_MEMFAR
};

/* template flags */
#define TF_SM     1      /* operand sizes must match (an unsized one takes the others') */
#define TF_LOCK   2
#define TF_NOLONG 4      /* not in 64-bit mode */
#define TF_LONG   8      /* 64-bit mode only */
#define TF_DEFSZ  16     /* an unsized immediate has the mode's default size */
#define TF_O16IMM 32     /* (push) the immediate is 16-bit */
#define TF_O32IMM 64
#define TF_O64IMM 128

/* encoding codes */
enum {
    CO_O16 = 1, CO_O32, CO_O64, CO_O64NW, CO_A16, CO_A32, CO_PF3, CO_PF2, CO_P66,
    CO_BYTE, CO_PLUSR, CO_MODRM_R, CO_MODRM_D,
    CO_IB, CO_IBS, CO_IBU, CO_IW, CO_ID, CO_IDS, CO_IQ, CO_IWD, CO_IWDQ
};

/* branch kinds of mnemonics */
enum { BR_NONE = 0, BR_JMP, BR_CALL, BR_JCC, BR_LOOP, BR_LOOPE, BR_LOOPNE, BR_JCXZ, BR_JECXZ, BR_JRCXZ };

typedef struct TOp TOp;
struct TOp {
    int kind;
    int size;
    int reg;
};

typedef struct CTmpl CTmpl;
struct CTmpl {
    int  mnem;
    int  nops;
    TOp  op[4];
    char role[4];
    int  code[24];
    int  ncode;
    int  flags;
    int  next;           /* the next template of this mnemonic, -1 = none */
};

extern CTmpl *as_tmpl;
extern int    as_ntmpl;
extern int    as_nmnem;
extern int   *as_mnem_first;
extern int   *as_mnem_ccode;
extern int   *as_mnem_branch;
void as_tab_init(void);

#endif /* AS_TAB_H */
