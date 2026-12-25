/* trywd.h -- the watch over a new core's one try (trywd.c). */
#ifndef TRYWD_H
#define TRYWD_H
#include <stdint.h>
#include "debug.h"

#define TRYWD_S        90               /* the desktop must be up this long after the start (cmdline trywd.s, 0: off) */
#define TRYWD_WHAT     "the new core in slot"    /* in the report's first line; bootslot.c looks for it */

/* kern.c, in this order; each does nothing unless this start is a try */
void trywd_start(void);                 /* the first thing in kern_main: the NMI timer runs from here on */
void trywd_mem_ready(void);             /* after mem_init: a hang from here on leaves a report in RAM */
void trywd_log_ready(void);             /* after debug_init: the full panic report; trywd.s is read */
void trywd_smp_ready(void);             /* after smp_init and task_init: another CPU watches too */

/* a start that cannot get to the desktop (no root file system): on a try a panic, and so the
 * restart into the confirmed core; on any other start nothing */
void trywd_failed(const char *why);
/* over for good: the desktop is up, the core is confirmed, or the machine goes down */
void trywd_off(const char *why);        /* why 0: say nothing (the restart path) */
int  trywd_watching(void);              /* 1 while the watch runs: this start is a try and its deadline counts */

int  trywd_nmi(struct dbg_regs *r);     /* debug_nmi on CPU 0: 1 if the NMI was the watch's */
void trywd_ap_check(void);              /* the watchdog's CPU, every 50 ms */
void trywd_park(int cpu);               /* a panic is on: this CPU restarts the machine if it gets stuck */
#endif
