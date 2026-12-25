/* modset.h -- each core loads the modules built for it (module.c
 * has the design).  Not in module.h: that header is part of KABI_HASH. */
#ifndef MODSET_H
#define MODSET_H
const char *mod_core_id(void);      /* 16 hex digits: the core's code and constants */
const char *mod_set_dir(void);      /* where this core's modules load from */
void mod_sets_confirmed(void);      /* bootslot.c: this core's try confirmed itself */
#endif
