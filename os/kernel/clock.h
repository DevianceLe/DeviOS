/* clock.h -- contract: time.  A monotonic clock for everybody, the
 * wall clock (RTC, NTP), time zones and calendar formatting.
 *
 * Provider: kernel/clock.c; it takes over pit_init/delay_us from
 *           kern.c and desk_ms/desk_tsc_* users move here.
 *
 * HOW DRIVERS GET TIME
 *  - clock_init() runs first thing after mem_init on CPU 0.  It calibrates
 *    the TSC (invariant on the test laptop's Ryzen; under KVM it is stable) over
 *    ~20 ms of PIT (or the HPET when ACPI lists one), then programs PIT
 *    channel 0 as a 1000 Hz rate generator so kloop_idle's hlt wakes every
 *    millisecond.  From then on all time comes from the TSC:
 *    clock_ns/us/ms are cheap, monotonic, and callable on any CPU, in any
 *    context (also with interrupts off, also from the panic path).
 *  - Before clock_init they return 0 and delay_us busy-waits on the PIT.
 *  - Timeouts: compare clock_ms() values; never count loop iterations.
 *  - Periodic work: a kloop poller that checks clock_ms(), or ktimer_start
 *    (task.h).
 *
 * THE WALL CLOCK.  UNIX seconds, UTC.  At boot it comes from the CMOS RTC;
 * the RTC is assumed to hold UTC unless /etc/adjtime-like setting
 * "rtc=local" is stored (dv-netd sends it).  (The test laptop's RTC reads an
 * hour ahead: it probably holds local time from a previous OS.  The first
 * NTP sync fixes the wall clock and writes the RTC back in UTC.) dv-netd (ring 3) runs SNTP after
 * the first address, then hourly, and hands the offset to the kernel (clock_netd_ntp).
 *
 * Settings persist in /etc/devios/clock.conf ("tz=<zone>", "rtc=utc|local",
 * "ntp=<server>"); dv-netd reads and writes it and sends the
 * kernel the offset now and the next change (netctl.h NCC_CLOCK; the kernel
 * evaluates no rules); on media boots it lives in RAM. */
#ifndef CLOCK_H
#define CLOCK_H
#include <stdint.h>
#include <stddef.h>

/* ------------------------------------------------------------- monotonic */
void     clock_init(void);
uint64_t clock_ns(void);
uint64_t clock_us(void);
uint64_t clock_ms(void);            /* milliseconds since clock_init */
uint64_t clock_tsc_hz(void);        /* 0 before clock_init */
void clock_tsc_params(uint64_t *tsc0, uint64_t *mult);   /* clock_ns = (tsc - tsc0) * mult >> 32 */
uint64_t clock_tsc(void);           /* rdtsc */
/* Busy-wait (any CPU, any context).  Same signature as the old kern.c one. */
void     delay_us(uint32_t us);

/* ------------------------------------------------------------ wall clock */
#define CLOCK_SRC_NONE  0
#define CLOCK_SRC_RTC   1
#define CLOCK_SRC_NTP   2
#define CLOCK_SRC_USER  3
int64_t  clock_time(void);          /* UNIX seconds (UTC) now */
uint64_t clock_time_ms(void);       /* UNIX milliseconds (UTC) now */
/* Set the wall clock (date -s, Settings).  Also writes the RTC.  0 or -errno. */
int      clock_set_time(int64_t unix_sec, int source);

/* SNTP (RFC 4330) from a task: query `server` (name or dotted quad; 0 =
 * the configured one, default "pool.ntp.org"), set the clock.  Returns 0
 * and the applied offset in *offset_ms, or -errno (-ETIMEDOUT, -ENOENT).
 * Logs "ntp: synced to <server> offset <n> ms". */
int      clock_ntp_sync(const char *server, uint32_t timeout_ms, int64_t *offset_ms);
/* SNTP runs in dv-netd (user/netd): it syncs after the first
 * address and hourly; clock_ntp_sync asks it (-EAGAIN without dv-netd). */

/* -------------------------------------------------------------- calendar */
struct clock_tm {
    int year;                       /* e.g. 2026 */
    int mon;                        /* 1-12 */
    int mday;                       /* 1-31 */
    int hour, min, sec;
    int wday;                       /* 0 = Sunday */
    int yday;                       /* 0-365 */
    int32_t utcoff;                 /* seconds east of UTC in effect */
    int isdst;
    char zone[8];                   /* "UTC", "CET", "CEST" ... */
};
void    clock_gmtime(int64_t t, struct clock_tm *tm);
void    clock_localtime(int64_t t, struct clock_tm *tm);   /* in the current zone */
int64_t clock_timegm(const struct clock_tm *tm);           /* fields as UTC */
/* strftime subset: %Y %m %d %e %H %I %M %S %p %a %A %b %B %j %Z %z %s %F
 * %T %D %R %c %x %X %n %t %%.  Returns the length written (0 if it did not
 * fit).  %c is "Thu Dec 10 01:02:03 2026" (C locale). */
size_t  clock_strftime(char *buf, size_t cap, const char *fmt, const struct clock_tm *tm);

/* a zone as rules (dv-netd parses, the kernel applies): offsets
 * (seconds east of UTC) and names of standard [0] and summer [1] time; when
 * dst, summer time starts at r[0] and ends at r[1] (month, week 1-5, day of
 * the week, seconds after local midnight) */
struct clock_tzrule { int32_t off[2]; char abbr[2][8]; int32_t dst; struct { int8_t m, w, d, pad; int32_t t; } r[2]; };
int         clock_tz_rule(const char *tz, struct clock_tzrule *out);   /* ring 3 only */
/* ring 3 only (dv-netd): whether summer time is on at t, and the next change after t (0: none) */
int64_t     clock_tz_next(const struct clock_tzrule *z, int64_t t, int *dst_now);

/* ------------------------------------------------------------ time zones
 * tz is a zone name from the built-in table ("UTC", "Europe/Berlin",
 * "America/New_York" ...; the table carries POSIX rules, not tzdata) or a
 * POSIX TZ string ("CET-1CEST,M3.5.0,M10.5.0/3").  Persists.  0 / -EINVAL. */
int         clock_set_timezone(const char *tz);     /* ring 3 only (the table is not in the kernel) */
const char *clock_timezone(void);                       /* the name as set */
int         clock_timezone_list(const char **names, int max);   /* for Settings (ring 3 only) */
/* the zone nobody picked is America/New_York (EST/EDT).  Settings
 * picks with clock_choose_timezone, which also marks it chosen (clock.conf
 * tzset=1), so a picked UTC stays UTC. */
int         clock_choose_timezone(const char *tz);

/* The UI's clock times: 12-hour ("7:45 PM", the default) or 24-hour ("19:45");
 * clock.conf hour12=1|0, Settings > Date & Time "24-hour clock". */
int         clock_hour12(void);
void        clock_set_hour12(int on);                   /* persists (kernel) */
int         clock_fmt_time(char *buf, size_t cap, const struct clock_tm *tm, int secs);

#endif /* CLOCK_H */
