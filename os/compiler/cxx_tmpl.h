/* cxx_tmpl.h -- what the files about templates (cxx_tmpl*.c) share: a template, its parameters, a list of arguments */
#ifndef CXX_TMPL_H
#define CXX_TMPL_H

#include "cxx.h"

/* these names are taken elsewhere in the compiler or in the PC's C library */
#define depth          tp_depth
#define more           tp_more
#define type_of        tp_type_of

enum { TP_TYPE = 1, TP_VAL, TP_TMPL };
typedef struct TArgs TArgs;
typedef struct Tmpl Tmpl;
typedef struct {
    uint8_t   kind;             /* TP_*, 0 = not known yet */
    uint8_t   pack;             /* a pack: el */
    uint8_t   exp;              /* in a pattern: this ... */
    uint8_t   dep;              /* a value in a pattern: 1 = the parameter idx, 2 = something else that depends on one */
    uint8_t   fixed;            /* written by the user: deduction leaves it */
    int       idx, tok;
    Type     *type;
    long long val;
    CxSym    *sym;              /* the template; what a pointer or reference points to */
    Node     *n;                /* a value that is no integer; before cv_arg(): any value */
    TArgs    *el;
} TArg;
struct TArgs { int n, cap; TArg *v; };

typedef struct TParms TParms;
typedef struct {
    uint8_t     kind, pack, bare;       /* bare: its type is the name of a class template alone */
    const char *name;
    Token      *tok;
    int         vtok, vend;     /* a value: where its type stands ... */
    Type       *vtype;          /* ... and the type when it is always the same */
    int         deftok;         /* its default argument, 0 = none */
    TParms     *dps;            /* ... and the list it stands in (its names) */
    int         ctok, cend;     /* C T: the concept C, and the token behind the constraint */
    CxSym      *psym;           /* in patterns */
} TParm;
struct TParms { int n, cap; TParm *v; int req, reqend /* requires clause */; CxScope *pscope; int packs;     struct Tmpl *self;          /* made of a constructor: its class, whose name means the class itself */
};

typedef struct Spec Spec;
struct Spec {                   /* a partial specialization */
    TParms  *ps;
    TArgs   *args;              /* the pattern */
    int      argtok;            /* its '<' */
    int      recheck;           /* parts of it cannot be compared: read it again with the arguments */
    int      body, decl, limit, un, dflt;
    CxScope *home;
    Spec    *next;
};
typedef struct Out Out;
struct Out {                    /* a member defined outside its class template */
    TParms  *ps, *ps2;          /* ps2: a member template's own */
    Spec    *spec;              /* the partial specialization it belongs to, 0 = the template itself */
    const char *name;           /* cx_n_ctor and so on, too */
    const char *path[8];        /* the member classes on the way */
    int      npath, mid;        /* mid: path[mid - 1] is a member class template, ps2 its parameters */
    int      decl, limit, cls, body;
    int      un, dflt;
    struct Autos *au;
    CxScope *home;
    Out     *next;
};
typedef struct Autos { int n, base; int tok[32], idx[32]; } Autos;
typedef struct Guide Guide;
struct Guide { Tmpl *t; Guide *next; };
typedef struct { const char *name; int at; } Mtype;
enum { TK_CLASS = 1, TK_ALIAS, TK_VAR, TK_FUNC, TK_CONCEPT, TK_PARM, TK_GUIDE };
struct Tmpl {
    CxSym   *sym;
    int      kind;
    TParms  *ps;
    int      decl;              /* the declaration behind the template heads; an alias: its type; a concept: its expression */
    int      body;              /* a class: final, ':' or '{'; 0 = only declared */
    int      un, dflt;
    CxScope *home;              /* what its tokens are read in */
    int      limit;
    int      idx;               /* TK_PARM: which one, of */
    TParms  *of;
    Spec    *specs;
    Out     *outs;
    Guide   *guides;            /* a class: what its arguments can be deduced with, its constructors at the end */
    int      ctors;             /* they are there */
    Mtype   *mt;                /* the types its body names */
    int      nmt, cmt;
    Tmpl    *gof;               /* a guide: of that class */
    CxSym   *from;              /* an inherited constructor template: the base's, and the using declaration */
    CxSym   *fromu;
    CxClass *fromc;
    struct Inh *inh;
    struct Memo **memo;         /* a function: what came of the arguments found by deduction */
    int      arrow, expl;       /* its '->'; 0 = made of a constructor, -1 = X() */
    TParms  *fps;               /* a function: the declaration with the body, when it is another one */
    int      fdef, flimit;
    CxScope *fhome;
    int      hasbody;
    /* the pattern of a function */
    int      patst;             /* 0 = not read yet, 1 = there, 2 = it cannot be read */
    Type    *pat;
    int      nreq, npar, haspack, conv, tokreq, reqend;
    int      lambda;            /* operator() of a generic lambda: decl is at its '(', body at the '{' */
    Autos   *autos;
};
typedef struct Memo { TArgs *key; CxSym *f; struct Memo *next; } Memo;
typedef struct Inh { CxSym *x, *f; struct Inh *next; } Inh;
typedef struct TInst TInst;
struct TInst {
    Tmpl    *t;
    TArgs   *a;
    TInst   *next;
    CxSym   *s;
    Type    *ty;
    uint8_t  dep, state /* a function: 1 made, 2 cannot be made, 3 being made */, expl;
    Spec    *spec;
    TArgs   *bind;              /* the arguments of spec */
};
#define TM(s) ((Tmpl *)(s)->tinfo)
#define TA(s) ((TArgs *)(s)->targs)
#define TI(c) ((TInst *)(c)->tinfo2)
#define MAXDEPTH 900

typedef struct { CxPos p; Type *tt; int acc, langc, pat, expl; Token *loc; CxScope *on; } Env;
typedef struct { int from, to; } Opaque;

typedef struct { int n, type; CxSym **v; char *exp; } Pack;     /* exp: in a pattern, the element stands for the expansion of a pack */

typedef struct { TArgs *d; TParms *ps; int pk; } Ded;
struct CNorm;

/* which of two is more constrained: their normal forms, with the arguments they were made with.
 * A part that is no concept is the same as another one when it is the same place with the same arguments */
typedef struct CNorm { TokenKind op; int tok; TArgs *map; struct CNorm *a, *b; } CNorm;

typedef struct { int start, last, after, args; uint8_t func, conv, dtor, op; } Dn;

/* cxx_tmpl.c */
extern int pat_alias;
extern int depth;
void *more(void *v, int n, int *cap, uint32_t sz);
TArg *arg_new(TArgs *a);
TArgs *args_new(int n);
void args_free(TArgs *a);
TArgs *args_copy(TArgs *a);
void env_save(Env *e);
void env_back(Env *e, int quiet);
void enter(CxScope *s, CxScope *home, int at, int limit);
CxClass *dep_class(Type *t);
int args_dep(TArgs *a);
int is_opaque(Type *t);
uint32_t ptr_hash(void *p);
uint32_t args_hash(TArgs *a);
int arg_same(TArg *a, TArg *b);
int args_same(TArgs *a, TArgs *b);
TInst *inst_get(Tmpl *t, TArgs *a);
Pack *pack_of(CxSym *s);
CxSym *pack_sym(const char *name, int n);
CxSym *arg_sym(const char *name, TArg *a);
void bind_names(CxScope *s, TParms *ps, TArgs *a, int n);
CxScope *bind_scope(TParms *ps, TArgs *a, CxScope *up);
int tmpl_at(int p);
int cast_tok(TokenKind k);
int op_end(int p);
int elem_end(int p, int gt);
int angles_end(int p);
int have_packs(void);
int exp_over(CxExpand *e, int gt, int end);
int toks_same(int a, int ae, TParms *p1, TParms *q1, int b, int be, TParms *p2, TParms *q2);
int heads_same(TParms *a, TParms *o1, TParms *b, TParms *o2);

/* cxx_tmpl_arg.c */
void pat_bind(TParms *ps, int i, CxScope *s);
CxScope *pat_scope(TParms *ps, CxScope *up);
int dep_tokens(int from, int to);
Type *expansion(Type *t);
int parse_args(TArgs *a);
Type *value_type(TParm *p, CxScope *sc);
int value_arg(TArg *a, Type *ty, Token *t);
CxSym *bare_at(int *end);
int default_arg(TParms *ps, int i, TArgs *a, CxScope *home, int limit, TArg *out, Token *t);
int wants_scope(TParm *p);
CxScope *scope_so_far(CxScope *sc, int *nb, TParms *ps, TArgs *a, int i, CxScope *home);
TArgs *all_args(TParms *ps, TArgs *raw, CxScope *home, int limit, int part, Token *t);
Type *type_of(Tmpl *t, TArgs *a, Token *tk, int from);

/* cxx_tmpl_ded.c */
extern Autos *autos_now;
int match_args(Ded *d, TArgs *p, TArgs *a);
CxClass *std_class(Type *t, const char *name);
int ded_rest(Ded *d, CxScope *home, int limit, Token *t);
const char *auto_name(int p);
int pattern(Tmpl *t);

/* cxx_tmpl_con.c */
CxSym *concept_at(int p, int *end);
int req_ok(int tok, CxScope *sc, CxScope *home, int limit);
int concept_true(Tmpl *t, TArgs *a);
int concept_ok(TParm *p, TArg *a, CxScope *sc);
CNorm *cn_head(TParms *ps, TArgs *a, CxScope *home, int limit);
int cn_order(CNorm *a, CNorm *b);
int skip_req(int p);

/* cxx_tmpl_decl.c */
TParms *parse_head(void);
int find_name(int p, Dn *d);
int to_semi(int p);
void merge_defaults(TParms *to, TParms *from);
Tmpl *guide_new(Tmpl *ct, TParms *ps, int at, CxScope *home, int limit);

/* cxx_tmpl_ctad.c */
void bind_self(CxScope *s, TParms *ps, TArgs *a, int n);
Type *guide_head(Tmpl *t, CxDecl *d, TArgs *a);

#endif
