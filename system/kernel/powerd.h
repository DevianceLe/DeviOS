/* powerd.h -- the core's side of power management
 * (powerd.c).  The policy (plans, fan modes, the screen's idle dim) is the
 * ring-3 daemon /usr/bin/dv-power (user/power/); the core keeps the
 * mechanism the daemon drives through /dev/dvpower and its supervision
 * (svc.c).  The thermal failsafe that needs no daemon is fanguard.c's.  Not included by kexports.c: the
 * module side is the additive exports below (kexports_add.h).
 *
 * /dev/dvpower, text.  A read gives the status lines
 *     idle <ms since the last input event>
 *     bl <backlight now, -1 none> <brightness before a dim> <0 | 1 dim | 2 off>
 *     thermal <0|1 throttled> <last m degC, -1 none>
 * then one "ev <text>" line per queued event (the daemon's file only):
 *     ev plan <id>          /proc/powerplan was written
 *     ev fan <mode> keep    `sensors fan MODE`, the taskbar's fan menu ("fan MODE" to /proc/sensors)
 *     ev fan <mode> plan    "plan MODE" to /proc/sensors (not kept)
 *     ev hot <C>            `sensors hot C` (a test: the manual modes' max point)
 *     ev wake               an input event lifted a dim
 * The daemon's file blocks up to 1 s for an event (O_NONBLOCK: never).
 * Writes, one command per line:
 *     beat                  the first beat makes this file the daemon's (-EBUSY while another is)
 *     bright <pct>          the backlight (lifts a dim)
 *     dim <pct> <1|2>       dim (1) or screen off (2); the core lifts it on any input
 *     log <text>            klog "power: <text>"
 *     pub powerplan         the rest of the write is /proc/powerplan's text
 *     faketemp <C|-1>       tests only: the failsafe's temperature (needs sensors.fake_temp= on the command line)
 * restarted (pid N, try K)", "power: dv-power (pid N) ended (status S)", "power: daemon lost (no beat for 10 s): firmware defaults",
 * "power: daemon back", "thermal: throttle on at N C", "thermal: throttle off at N C",
 * "thermal: power off at N C". */
#ifndef POWERD_H
#define POWERD_H
#include <stdint.h>

#define POWERD_DEV    "/dev/dvpower"
#define POWERD_DAEMON "/usr/bin/dv-power"

void powerd_init(void);                       /* fanguard_tick, once (so a live patch starts it too) */
/* additive exports (the sensors and powerplan modules find them with mod_symbol) */
void powerd_post(const char *ev);             /* an event line for the daemon ("fan quiet keep") */
int  powerd_daemon_up(void);                  /* 1 while the daemon beats */
/* thermal_sample, thermal_throttled: fanguard.h (fanguard.c) */
#endif
