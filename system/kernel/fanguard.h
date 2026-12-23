/* fanguard.h -- the core's guard for manual fan control (fanguard.c).  Not
 * included by kexports.c: the module side is the additive export
 * fanguard_beat (kexports_add.h). */
#ifndef FANGUARD_H
#define FANGUARD_H
#include <stdint.h>
void fanguard_beat(uint32_t restore_cmd, uint32_t fan_mask);
void fanguard_restore(const char *why, int late);   /* late: no klog (a panic, the power going) */
void fanguard_tick(void);                           /* mod_kloop */
/* the thermal failsafe (from powerd.c); thermal_sample and
 * thermal_throttled are exported to the modules (kexports_add.h) */
int  thermal_sample(int mc);
int  thermal_throttled(void);
int  thermal_last_mc(void);                         /* the last sample, milli-C (-1: none) */
int  thermal_fake(int c);                           /* sensors.fake_temp tests: -EPERM otherwise */
#endif
