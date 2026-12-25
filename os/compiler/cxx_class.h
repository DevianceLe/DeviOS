/* cxx_class.h -- what the files about classes (cxx_class.c, cxx_special.c) share */
#ifndef CXX_CLASS_H
#define CXX_CLASS_H

#include "cxx.h"

enum { SM_DEF = 0, SM_COPY, SM_MOVE, SM_CASSIGN, SM_MASSIGN, SM_DTOR };

/* cxx_class.c */
Type *elem_of(Type *t);
void add_member(CxClass *c, CxSym *m);
CxSym *anon_alias(CxClass *c, CxSym *under, CxSym *m, Token *t);

/* cxx_special.c */
int ctor_kind(CxClass *c, CxSym *f);
int assign_kind(CxClass *c, CxSym *f);
CxSym *sub_special(CxClass *m, int k);
int defaultable(CxClass *c, CxSym *f);

#endif
