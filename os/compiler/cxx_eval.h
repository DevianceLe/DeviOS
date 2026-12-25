/* cxx_eval.h -- what the files that compute constant expressions (cxx_eval.c, cxx_eval_obj.c) share */
#ifndef CXX_EVAL_H
#define CXX_EVAL_H

#include "cxx.h"

/* these names are taken elsewhere in the compiler or in the PC's C library */
#define advance        ev_advance
#define call           ev_call
#define depth          ev_depth
#define destroy        ev_destroy
#define load           ev_load
#define step           ev_step
#define store          ev_store
#define zero           ev_zero

typedef struct { CvObj *o; unsigned long long v, hi; } Val;     /* a pointer: o + v; a member function: o, v = the adjustment */
typedef struct { CvObj *o; long long off; Field *bf; } Ref;
typedef struct Fr Fr;
struct Fr {                     /* a function that is running */
    CxSym    *fn;               /* 0: the expression itself */
    Val       self;             /* this */
    CxClass  *making;           /* a constructor or destructor: the class */
    CvObj    *ro;               /* where a class result goes */
    long long roff;
    Val       rv;
    Fr       *up;
};
typedef struct { CxSym *v; CvObj *old, *o; Type *dt; } Env;     /* a variable; dt: to destroy at the end of its scope */
typedef struct { CvObj *o; Type *t; } Tmp;
typedef struct { CcSym *s; Fr *fr; CvObj *o; } CTmp;

enum { X_OK = 0, X_BREAK, X_CONT, X_RET, X_FAIL };

/* cxx_eval.c */
extern Env *env;
extern int nenv, capenv;
extern Tmp *tmps;
extern int ntmp, captmp;
extern CTmp ctmp[64];
extern int nctmp;
extern Fr *fr;
extern int ids, base;
extern int steps, limit, depth;
extern int nheap;
extern int manifest;
extern const char *whyf;
extern CvObj *freeo;
int bad(const char *f);
int bad_s(const char *f, CxSym *s);
int lv(Node *n, Ref *r);
int ex(Node *n, Val *r);
int dis(Node *n);
int bld(Node *n, CvObj *o, long long off);
int xs(Node *n);

/* cxx_eval_obj.c */
extern int lax;
CvObj *mkobj(Type *t, uint32_t size);
CvObj *sym_obj(CxSym *v);
void need_bytes(CvObj *o);
CvObj *str_obj(Node *n);
int usable(CxSym *v);
int in_bounds(CvObj *o, long long off, uint32_t n);
void bytes_out(CvObj *o, long long off, uint32_t n, unsigned long long v);
int is_p(Type *t);
int load(Ref *r, Type *t, Val *v);
int store(Ref *r, Type *t, Val *v);
uint32_t own_size(Type *t);
int copy(CvObj *d, long long doff, CvObj *s, long long soff, uint32_t n);
void minus_ones(CvObj *o, long long off, Type *t, int base);
int zero(CvObj *o, long long off, Type *t);
void push_env(CxSym *v, CvObj *o, Type *dt);
int pop_env(int m, int run);
int has_dtor(Type *t);
int flush(int m);
void push_tmp(CvObj *o, Type *t);
int fullx(Node *n, Val *r);
int fullb(Node *n, CvObj *o, long long off);
int fulld(Node *n);
int step(void);
void neg128(unsigned long long *lo, unsigned long long *hi);
int truth(Val *v, Type *t, int *r);
int vconv(Val *v, Type *f, Type *t);
int binop(int op, Val *a, Val *b, Type *t, Val *r);
int compare(int op, Val *a, Val *b, Type *t, long long *r);
int advance(Val *p, long long d, Type *el);
int find_dyn(Type *t, long long at, long long off, CxClass *want, CxClass **c, long long *where);
int run_ctor(CxSym *f, CvObj *o, long long off, Node *args);
int destroy(CvObj *o, long long off, Type *t);
int is_op_new(CxSym *f);
int is_op_del(CxSym *f);
int is_place(CxSym *f);
int allocate(unsigned long long n, Type *t, Val *r);
int release(Val *p);
int call(Node *n, CvObj *ro, long long roff, Val *rv);

#endif
