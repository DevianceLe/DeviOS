/* sw_ring3.h -- included last by update.c, pkg.c and apk.c when
 * they are built for ring 3 (dv-software, UPD_RING3).  The desktop calls go
 * to the kernel (/dev/dvupdate) instead of this process's toolkit: the
 * daemon has no window, and the Start menu and the tray are the kernel's. */
#ifndef SW_RING3_H
#define SW_RING3_H
#include "sw.h"
#include "sw_live.h"
#include "dvsys.h"
#define ui_notify         sw_notify
#define ui_app_set_hidden sw_app_hidden
#define update_app_offer  sw_offer
void upd_core_try_failed(const char *build);     /* pkg.c */
void upd_core_confirmed(const char *build);
void upd_slot_state(char *out, size_t cap);
void upd_try_left(void);
int  upd_try_current(void);
int  pkg_state_core(const char *base, const char *effective, const char *patches_json);   /* pkg.c */
#endif
