/* opt_lower.h -- what the files that make the IR out of the tree (opt_lower.c, opt_low_expr.c, opt_ir.c) share */
#ifndef OPT_LOWER_H
#define OPT_LOWER_H

#include "opt.h"

/* these names are taken elsewhere in the compiler or in the PC's C library */
#define store          ol_store

typedef struct { void *key; int inst; int val; } OMapEnt;
typedef struct { OMapEnt *e; int n, cap; } OMap;

#define MAXNEST 256

typedef struct {
    Node  *fn;
    int    retv;        /* the result vreg, -1 = void */
    int    retblk;
    int    retw;
    int   *labels;      /* goto label id -> block */
    int    inst;
    int    how, pad;    /* inlined: where an exception out of its calls goes on (OIns) */
    CcPad *cpad;
} OFrame;
#define MAXINL 16

typedef struct {
    Node  *sw;
    Node **cases;
    int   *blks;
    int    ncase;
    int    defblk;
} OSw;

/* opt_ir.c */
extern OIns **ovdef;
extern int cur_loop;
extern int cur;
void oarena_reset(void);
int is_terminated(int b);
OIns *emit(int op);
void jmp(int b);
void start(int b);
int wid(Type *t);
int is_scalar_t(Type *t);
long long norm(long long v, int w);
int vconst(int v, long long *out);
OIns *def_temp(int op, int size);
int li(long long v, int w);
int ext(int sub, int v);
int lcast(int v, Type *from, Type *to);
long long fold_alu(int sub, int w, long long x, long long y);
int alu(int sub, int w, int a, int b);
int div_op(int sub, int w, int a, int b);
int mov(int src, int w);
void mov_to(int dst, int src, int w);
void map_init(OMap *m, int cap);
int map_get(OMap *m, void *k, int inst, int *out);
void map_put(OMap *m, void *k, int inst, int val);

/* opt_low_expr.c */
extern OMap locals;
extern OMap addrtaken;
extern OMap scanned;
extern int inst;
extern int ninst;
extern int brk_st[MAXNEST], cont_st[MAXNEST];
extern int nbrk, ncont;
extern OFrame frames[MAXINL];
extern int nframes;
extern int inl_budget;
extern OSw sws[MAXNEST];
extern int nsws;
extern OMap statics;
extern CcSym *stat_list[1024];
extern int nstat;
void scan_func(Node *fn);
int reg_candidate(CcSym *s);
int local_get(CcSym *s);
void note_sym(CcSym *s);
int lea_of(OMem *m);
void store(uint32_t sz, OMem *m, int v, int vol);
void copy_mem(OMem *dst, int src, uint32_t n);
void cbr(int cc, int w, int a, int b, int test, int t, int f);
void lc(Node *n, int t, int f);
int ll(Node *n);
void lasm(Node *n);

/* opt_lower.c */
int lcall(Node *n);
void ls(Node *n);

#endif
