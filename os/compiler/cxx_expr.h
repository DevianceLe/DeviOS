/* cxx_expr.h -- what the files about expressions (cxx_expr*.c) share */
#ifndef CXX_EXPR_H
#define CXX_EXPR_H

#include "cxx.h"

/* these names are taken elsewhere in the compiler or in the PC's C library */
#define call           ex_call

/* cxx_expr.c */
extern Token *amp_at;
extern int amp_null;
extern Token *id_at;
int op_tok(int op);
int opassign_tok(int op);
Node *one_function(Node *n);

/* cxx_expr_op.c */
Node *comma(Node *a, Node *b, Token *t);
Node *mkbin(int op, Node *a, Node *b, Type *ty, Token *t);
Field *bitf(Node *n);
Node *prom(Node *n);
Node *over_node(CxSet *s, const char *name, Token *t);
Node *cond_op(Node *c, Node *a, Node *b, Token *t);
Node *const_cast_(Node *n, Type *to, Token *t, int quiet);
Node *reinterpret_(Node *n, Type *to, Token *t, int quiet, int cstyle);

/* cxx_expr_call.c */
Node *call(Node *f, Token *t);
Node *member_access(Node *obj, int arrow, Token *t);
Node *ptr_member(Node *a, Node *p, int arrow, Token *t);
Node *builtin(Token *t);
Node *func_name(Token *t);

#endif
