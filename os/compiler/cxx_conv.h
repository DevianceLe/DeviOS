/* cxx_conv.h -- what the files about conversions, calls and initialization (cxx_conv.c, cxx_call.c, cxx_init.c) share */
#ifndef CXX_CONV_H
#define CXX_CONV_H

#include "cxx.h"

/* these names are taken elsewhere in the compiler or in the PC's C library */
#define type_of        cv_type_of

/* cxx_conv.c */
extern int no_narrow;
int is_zero(Node *n);
Field *bf_of(Node *n);
const char *type_of(Node *n);
int ref_related(Type *to, Type *from);
CxIcs ics_none(void);
CxIcs this_ics(CxSym *f, Node *obj);
Node *only_fn(Node *n, Type *to);
CxIcs list_ref_ics(Node *e, Type *to, int flags);

/* cxx_call.c */
extern Type *cx_whole;
int copies(CxSym *f);
int bad_narrow(Node *n, Type *to);

/* cxx_init.c */
void ctor_set(CxClass *c, CxSet *s);
CxSym *list_ctor(CxClass *c, Node *l, int flags, int *isil, int *amb, CxIcs **ics);

#endif
