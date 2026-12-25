/* cxx_lower.h -- what the files that turn the C++ tree into the C one (cxx_lower.c, cxx_low_*.c) share */
#ifndef CXX_LOWER_H
#define CXX_LOWER_H

#include "cxx.h"

/* these names are taken elsewhere in the compiler or in the PC's C library */
#define destroy        lw_destroy
#define dup            lw_dup
#define push           lw_push

enum { R_VOID = 0, R_SCALAR, R_MEM, R_INT, R_STRUCT, R_EMPTY };         /* how a value is returned */

typedef struct SymMap SymMap;
struct SymMap { CcSym *from, *to; SymMap *next; };
typedef struct FlagList FlagList;
struct FlagList { CcSym *s; FlagList *next; };
typedef struct { Node *head, *tail; } List;

typedef struct {
    CxSym    *f;                /* the function; 0: the one that initializes variables, or a helper */
    CxClass  *cls;
    int       base;             /* C2, D2: a base class subobject */
    int       rk;               /* how it returns: R_* */
    Type     *rt;               /* ... the C type */
    CcSym    *ret;              /* the hidden pointer to the result */
    CcSym    *self;             /* this */
    CcSym    *vtt;              /* C2, D2 with virtual bases: the VTT parameter */
    CxClean  *cl;               /* what is to destroy now, the newest first */
    CxClean  *brk, *cont;       /* ... after a break, a continue */
    CxClean  *body;             /* a destructor: ... after its body */
    Node     *sw;               /* the C switch around */
    FlagList *flags;            /* of the temporaries made in only one branch: 0 at the start of the full expression */
    int       cond;             /* > 0: in an operand that is evaluated only sometimes */
    int       epi;              /* a destructor: the label after its body, -1 = none */
    int       epi_used;
    Node     *at;               /* the node being lowered: line numbers */
    CxSym    *stat;             /* the variable with static storage being initialized */
    SymMap   *map;              /* the locals C's builtins made when they were parsed */
    List     *out;
    int       noex;             /* (exceptions) nothing comes out of this function: std::terminate() */
    int       nlab;             /* the labels in use */
    CcSym    *exc, *sel;        /* what a landing pad gets: the exception, the number of the handler's type */
    CcPad    *pads, *padtail;
} LFn;

typedef struct { uint32_t off; Type *t; } Leaf;

/* full expressions */
typedef struct { CxClean *cl; FlagList *flags; int cond; } Full;

#define MAXARG 60

/* cxx_low_base.c */
extern LFn L;
void no_value(Node *n);
Type *lty(Type *t);
Type *plain(Type *t);
Type *cptr(void);
int ret_kind(Type *t, Type **c);
Type *param_ty(Type *t);
Type *low_type(Type *ft, CxClass *self, int vtt, int noret);
Node *nn(int k, Type *t);
Node *lit(long long v, Type *t);
Node *bin(int op, Node *a, Node *b, Type *t);
Node *rd(CcSym *s);
Node *cm(Node *a, Node *b);
Node *set(Node *lv, Node *v);
Node *tern(Node *c, Node *a, Node *b, Type *t);
Node *vo(Node *e);
Node *when(Node *c, Node *e);
Node *to(Node *v, Type *t);
Node *pt(Node *p, Type *t);
Node *off(Node *p, long long o, Type *t);
Node *dr(Node *p, Type *t);
Node *ad(Node *lv, Type *t);
CcSym *local(const char *name, Type *t, uint32_t align);
CcSym *tmp(Type *t);
CxPlace at_sym(CcSym *s);
CxPlace at_ptr(CcSym *s);
CxPlace moved(CxPlace p, long long o);
Node *pl_adr(CxPlace p, Type *t);
Node *pl_lv(CxPlace p, Type *t);
int stable_lv(Node *n);
Node *dup(Node *n);
Node *set_any(Node *lv, Node *v);
Node *into(Node **pre, Node *v);
Node *hold(Node **pre, Node *v);
int fx_adr(Node *lv);
int fx(Node *n);
int disturb(int a, int b);
Node *first(Node **a, int b);
int late_read(Node *n);
int leaves(Type *t, uint32_t at, Leaf *v, int n, int max);
uint32_t body_size(Type *t);
Type *raw(uint32_t n);
Type *unit_of(uint32_t n);
Node *copy_obj(Node *d, Node *s, Type *t);
Node *fill_zero(Node *p, Node *bytes);
Node *zero_at(CxPlace p, Type *t);
Node *rcall(CcSym *fn, Type *ret, Node *args);
CcSym *rt_fn(const char *name, const char *sig);
Node *vtt_at(int i);
Node *vslot(Node *obj, int slot, Type *ft);
Node *icall(Node *f, Type *ret, Node *args);
CxSym *dtor_of(Type *t);
Node *dtor_one(CxSym *d, Node *obj, int base, int vtt);
Node *block_of(List *l);
void put(Node *s);
void put_e(Node *e);
Node *sexpr(List *l, Node *v, Type *t);
Node *destroy_down(CxSym *d, Type *el, Node *from, CcSym *q);
Node *destroy(CxPlace p, Type *t, int base, int vtt);
CxClean *push(int kind, CxPlace at, Type *t);
void drop_gone(CxClean *m);
void drop(CxClean *c);
void partly(CxPlace at, Type *t);
Node *del_call(CxSym *od, Node *p, Node *size, uint32_t al);
void owned(CxPlace at, Type *t, Node **pre, int ext);
void full_begin(Full *f);
void full_end(Full *f, Node **pre, Node **post);
Node *full_eff(Node *n);
Node *full_val(Node *n);
Node *full_build(Node *n, CxPlace p);

/* cxx_low_expr.c */
Node *glv(Node *n, Node **pre);
Node *val(Node *n);
Node *eff(Node *n);
Node *build(Node *n, CxPlace p);
Node *free_new(CxClean *c);

/* cxx_lower.c */
Node *lthrow(Node *n);
Node *ltypeid(Node *n, Node **pre);
Node *ldyncast(Node *n, Node **pre);
void stmt(Node *n);

#endif
