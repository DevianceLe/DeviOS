/* parse64_int.h -- what the files of the C front end (parse64*.c) share only with each other; parse64.h has what C++ uses, too */
#ifndef PARSE64_INT_H
#define PARSE64_INT_H

#include "cc64.h"
#include "fpconst.h"
#include "parse64.h"

/* these names are taken elsewhere in the compiler or in the PC's C library */
#define call           p64_call
#define depth          p64_depth

typedef struct { const char *name; int ns; int depth; CcSym *sym; Type *tag; } Ent;

typedef struct {
    int is_typedef, is_static, is_extern, is_inline;
    Attr attr;
    int is_thread;              /* _Thread_local / __thread */
} DeclSpec;

typedef struct DvlEnt DvlEnt;
struct DvlEnt {
    int          kind;          /* 0 enum, 1 struct, 2 union */
    int          complete;      /* the body was parsed */
    const char  *tag;           /* 0 = untagged */
    const char  *tdname;        /* untagged: the first typedef name for it, 0 = none */
    StructDef   *sd;            /* struct / union */
    Type        *et;            /* enum */
    const char **en_name;       /* enum: the enumerators, in order */
    long long   *en_val;
    int          nen, encap;
    DvlEnt      *next;          /* in definition order */
};

/* parse64_type.c */
extern Ent *ents;
extern int nents, entcap, depth;
extern CcSym *glob_tail;
Type *typedef_aligned(Type *b, uint32_t n);
void declare(const char *name, int ns, CcSym *sym, Type *tag);
Ent *lookup(const char *name, int ns);
Ent *lookup_here(const char *name, int ns);
void scope_push(void);
void scope_pop(void);
CcSym *typedef_sym(Token *t);

/* parse64_decl.c */
extern int in_params;
extern DvlEnt *dvl_head, *dvl_tail;
int is_type_start(Token *t);
int static_assert_decl(void);
Type *declspec(DeclSpec *ds);
Type *declarator(Type *ty, Token **name);
Type *type_name(void);
void dvl_typedef(Type *t, const char *name);
void struct_layout(StructDef *sd);

/* parse64_const.c */
int is_null_const(Node *n);
int ceval(Node *n, long long *out);
long long const_expr(void);

/* parse64_expr.c */
extern int nvla_saves;
extern int vla_blk_mark;
extern int vla_keep;
extern uint32_t init_flex;
extern int init_static;
extern Node *fn_statics, *fn_statics_tail;
extern int ncliterals;
void need_lvalue(Node *n, Token *t);
int vla_block_scope(void);
void vla_reset(void);
Node *rt_size(Type *t, Token *tk);
void stmt_append(Node **head, Node **tail, Node *s);
Type *vla_of(Type *inner, Node *len, Token *tk);
void vla_flush(Node **head, Node **tail);
Node *vla_restore(int i, Token *tk);
void vla_object(CcSym *s, Token *nm, Node **head, Node **tail);
void vla_loop(int loop, int enter);
Node *vla_jump(Node *j, int cont, Token *tk);
Node *primary(void);
Node *call(Node *fn, Token *t);
int field_chain(Type *t, const char *name, Field **path, int max);
Field *find_field_path(Type *t, const char *name, long long *off);
Node *conditional(void);
Node *assign(void);
Node *expr(void);

/* parse64_init.c */
Node *initializer(Type **typ);

/* parse64.c */
Node *compound(void);

#endif
