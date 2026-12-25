/* cxx_decl.h -- what the files about declarations (cxx_decl.c, cxx_spec.c) share */
#ifndef CXX_DECL_H
#define CXX_DECL_H

#include "cxx.h"

/* cxx_decl.c */
int is_tag(CxSym *s);

/* cxx_spec.c */
int at_std_attr(void);
Type *decay(Type *t);

#endif
