/* gas.h -- what the two files of the AT&T assembler (gas.c, gas_out.c) share */
#ifndef GAS_H
#define GAS_H

#include "cc64.h"

#define GMAXSEC 80

/* symbols */
enum { GS_NONE = 0, GS_LABEL, GS_ABS, GS_EQU };
enum { GB_DEFAULT = 0, GB_LOCAL, GB_GLOBAL, GB_WEAK };
typedef struct {
    const char *name;            /* 0 for a numeric label's instance or a '.' */
    uint32_t nlen;
    int kind;                    /* GS_* */
    int sec;                     /* GS_LABEL: the object section */
    int item;                    /* GS_LABEL: its mark item, -1 once final */
    long long value;             /* GS_LABEL once final: the offset; GS_ABS: the value */
    int equ;                     /* GS_EQU: the expression */
    int bind, type, vis;         /* GB_*; -1 or OBJ_* type; -1 or OBJ_VIS_* */
    int size_expr;               /* .size: the expression, or -1 */
    int tls;                     /* referenced with a TLS modifier */
    int temp;                    /* never in the symbol table */
    int objsym;                  /* the object symbol, or -1 */
    int csym, clocal;            /* a symbol of the C file (static) */
    int common;                  /* .comm: csize bytes, aligned to value */
    long long csize;
    int busy;                    /* evaluating its .set expression */
    int hnext;
} GSym;
enum { GM_NONE = 0, GM_PLT, GM_TPOFF, GM_GOTTPOFF, GM_GOTPCREL };
typedef struct { int first, n, mod; } GExpr;

/* a value: off + plus - minus (symbol indices, -1 = none) */
typedef struct { long long off; int plus, minus; } GVal;

/* items */
enum { IT_DATA = 1, IT_MARK, IT_BRANCH, IT_ALIGN };
typedef struct {
    int kind, sec, line;
    const char *file;
    uint32_t off, size;
    uint8_t *b;                  /* IT_DATA: the bytes (0: zeros) */
    uint32_t cap;
    /* IT_BRANCH */
    int bop, cc, target, relax, big;
    /* IT_ALIGN */
    uint32_t align, max;
    int fill, afterdata;
    int region;                  /* layout: alignments passed in the section so far */
} GItem;

typedef struct {
    int item;
    uint32_t at;                 /* the field's offset in the item */
    int size, expr;
    int pcrel;                   /* %rip-relative: relative to the instruction's end */
    int tail;                    /* pcrel: bytes from the field to the instruction's end */
    int sx;                      /* an imm32 sign-extended to 64 bits */
    int disp;                    /* an absolute displacement */
    int rex;                     /* the instruction has a REX prefix */
    int line;
    const char *file;
} GFix;

/* gas.c */
extern int (*gas_csym)(const char *name, uint32_t n, int *local);
extern GSym *gs;
extern int ngs, gscap;
extern GExpr *gx;
extern GItem *gi;
extern int ngi, gicap;
extern int g_cctx;
extern int g_unit_item, g_unit_fix;
extern uint32_t g_base[GMAXSEC];
extern const char *g_file;
extern int g_line;
void g_error(const char *a, const char *b, const char *c);
long long g_pos(GSym *g);
int g_eval(int e, int final, GVal *out);

/* gas_out.c */
void g_nops(uint8_t *b, uint32_t n, int afterdata);
void g_layout(void);
void g_resolve_fix(GFix *f);
void g_branch_bytes(GItem *it);
void g_symbols(void);

#endif
