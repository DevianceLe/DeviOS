/* opt_pass.h -- what the files with the passes over the IR (opt_pass.c, opt_mem.c, opt_loop.c) share */
#ifndef OPT_PASS_H
#define OPT_PASS_H

#include "opt.h"

/* opt_pass.c */
extern int *ndef, *nuse;
extern OIns **sdef;
extern int *sdefblk;
extern uint32_t *entry_live;
int const_at_end(OBlk *k, OIns *before, int v, long long *out);
int vsingle(int v);
int subst_use(OIns *x, int from, int to);
int uses_vreg(OIns *x, int v);
int defs_vreg(OIns *x, int v);

/* opt_mem.c */
int ext_elim(void);
int combine_bytes(void);
int fold_addr(void);
void ins_reset(OIns *x, int op);
int sra(void);

/* opt_loop.c */
int licm(void);
int iv_widen(void);
int iv_merge(void);

#endif
