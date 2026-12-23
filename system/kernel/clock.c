/* clock.c -- time for the whole kernel (clock.h): the TSC as a monotonic
 * clock, the PIT as the 1 kHz idle wake-up, the CMOS RTC and SNTP for the
 * wall clock, POSIX-rule time zones and strftime.
 *
 * Monotonic: clock_init measures the TSC against PIT channel 2 (three 20 ms
 * one-shots, the median wins), then clock_ns = (tsc - tsc0) * mult >> 32 with
 * mult = 2^32 * 1e9 / hz (a 64x64->128 multiply, no division, any CPU).
 * Wall: one 64-bit offset (UNIX microseconds minus clock_us), so readers on
 * other CPUs never see a torn value.
 *
 * SNTP, clock.conf and the zone table are dv-netd's (user/netd,
 * netctl.h); the kernel applies what it hands over (clock_netd_*).
 *
 * Ring 3 (libdvui programs, -DUI_BACKEND_WAYLAND) compiles only the
 * calendar, the time zones and strftime from here; the zone is the one the
 * kernel's clock uses, read once from /etc/devios/clock.conf.  libdvsys has
 * the clocks themselves. */
#include <stdint.h>
#include <stddef.h>
#include "io.h"
#include "klib.h"
#include "debug.h"
#include "task.h"
#include "vfs.h"
#include "net.h"
#include "clock.h"
#include "netctl.h"        /* what dv-netd hands the clock */

#define CONF "/etc/devios/clock.conf"

#ifndef UI_BACKEND_WAYLAND
static uint64_t tsc0, hz, mult;
static volatile int64_t wall_off_us;           /* UNIX us = clock_us() + wall_off_us */
static int wall_src, ntp_ok, rtc_local;

uint64_t clock_tsc(void)
{
    uint32_t lo, hi;
    __asm__ volatile ("lfence; rdtsc" : "=a"(lo), "=d"(hi) :: "memory");   /* ordered after earlier loads */
    return (uint64_t)hi << 32 | lo;
}
uint64_t clock_tsc_hz(void) { return hz; }
void clock_tsc_params(uint64_t *t0, uint64_t *m) { *t0 = tsc0; *m = mult; }   /* the vDSO's copy */

static volatile uint64_t ns_last;
uint64_t clock_ns(void)
{
    if (!mult) return 0;
    uint64_t t = (uint64_t)(((unsigned __int128)(clock_tsc() - tsc0) * mult) >> 32);
    uint64_t l = __atomic_load_n(&ns_last, __ATOMIC_RELAXED);
    while (t > l)
        if (__atomic_compare_exchange_n(&ns_last, &l, t, 1, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) return t;
    return l;
}
uint64_t clock_us(void) { return clock_ns() / 1000; }
uint64_t clock_ms(void) { return clock_ns() / 1000000; }

/* PIT channel 2 as a one-shot of `count` ticks (1.193182 MHz), gated on with
 * the speaker off; returns the TSC cycles it took, 0 if OUT2 never rose */
static uint64_t pit2_oneshot(uint32_t count)
{
    outb(0x61, (uint8_t)((inb(0x61) & ~0x02) | 0x01));
    outb(0x43, 0xB0);                          /* ch2, lo/hi, mode 0 */
    outb(0x42, (uint8_t)count);
    outb(0x42, (uint8_t)(count >> 8));
    uint64_t t0 = clock_tsc();
    while (!(inb(0x61) & 0x20))
        if (clock_tsc() - t0 > (1ull << 33)) return 0;     /* seconds: no PIT here */
    return clock_tsc() - t0;
}

void delay_us(uint32_t us)
{
    if (mult) {
        uint64_t end = clock_tsc() + (uint64_t)us * hz / 1000000;
        while ((int64_t)(clock_tsc() - end) < 0) __asm__ volatile ("pause");
        return;
    }
    while (us) {                               /* before clock_init: PIT channel 2 */
        uint32_t n = us > 50000 ? 50000 : us;
        pit2_oneshot(n * 1193u / 1000u + 1);
        us -= n;
    }
}

/* ------------------------------------------------------------- the RTC */
static uint8_t cmos(uint8_t r) { outb(0x70, r); return inb(0x71); }
static void cmos_w(uint8_t r, uint8_t v) { outb(0x70, r); outb(0x71, v); }
static int bcd(int v, int binary) { return binary ? v : (v & 15) + (v >> 4) * 10; }
static int tobcd(int v, int binary) { return binary ? v : (v / 10) << 4 | v % 10; }

static int64_t rtc_read(void)
{
    uint8_t r[6], s[6];
    for (int tries = 0; tries < 10; tries++) {
        for (int t = 0; t < 100000 && (cmos(0x0A) & 0x80); t++) { }
        static const uint8_t reg[6] = { 0, 2, 4, 7, 8, 9 };
        for (int i = 0; i < 6; i++) r[i] = cmos(reg[i]);
        for (int t = 0; t < 100000 && (cmos(0x0A) & 0x80); t++) { }
        for (int i = 0; i < 6; i++) s[i] = cmos(reg[i]);
        if (!memcmp(r, s, 6)) break;
    }
    uint8_t b = cmos(0x0B);
    int bin = b & 4, pm = !(b & 2) && (r[2] & 0x80);
    struct clock_tm tm;
    memset(&tm, 0, sizeof tm);
    tm.sec = bcd(r[0], bin); tm.min = bcd(r[1], bin);
    tm.hour = bcd(r[2] & 0x7F, bin) % 24;
    if (pm) tm.hour = (tm.hour % 12) + 12;
    tm.mday = bcd(r[3], bin); tm.mon = bcd(r[4], bin); tm.year = 2000 + bcd(r[5], bin);
    if (tm.mon < 1 || tm.mon > 12 || tm.mday < 1 || tm.mday > 31) return 0;
    return clock_timegm(&tm);
}

static void rtc_write(int64_t t)
{
    struct clock_tm tm;
    if (rtc_local) clock_localtime(t, &tm); else clock_gmtime(t, &tm);
    uint8_t b = cmos(0x0B);
    int bin = b & 4, h = tm.hour;
    if (!(b & 2)) h = (h % 12 ? h % 12 : 12) | (h >= 12 ? 0x80 << 8 : 0);
    cmos_w(0x0B, b | 0x80);                    /* SET: stop updates while writing */
    cmos_w(0x00, (uint8_t)tobcd(tm.sec, bin));
    cmos_w(0x02, (uint8_t)tobcd(tm.min, bin));
    cmos_w(0x04, (uint8_t)(tobcd(h & 0xFF, bin) | (h >> 8)));
    cmos_w(0x07, (uint8_t)tobcd(tm.mday, bin));
    cmos_w(0x08, (uint8_t)tobcd(tm.mon, bin));
    cmos_w(0x09, (uint8_t)tobcd(tm.year % 100, bin));
    cmos_w(0x0B, b & 0x7F);
}

/* the RTC as UNIX seconds, honouring rtc=local */
static int64_t rtc_unix(void)
{
    int64_t t = rtc_read();
    if (t && rtc_local) {
        struct clock_tm tm;
        clock_localtime(t, &tm);               /* the offset in effect around then */
        t -= tm.utcoff;
    }
    return t;
}

void clock_init(void)
{
    uint64_t c[3];
    for (int i = 0; i < 3; i++) c[i] = pit2_oneshot(23864);   /* 20.000 ms */
    for (int i = 0; i < 2; i++)                               /* median of three */
        for (int j = 0; j < 2 - i; j++)
            if (c[j] > c[j + 1]) { uint64_t t = c[j]; c[j] = c[j + 1]; c[j + 1] = t; }
    hz = c[1] * 1193182 / 23864;
    if (!hz) { hz = 2000000000; dbg_print("clock: PIT channel 2 does not count, guessing 2 GHz\n"); }
    outb(0x43, 0x34);                          /* PIT ch0: rate generator at 1000 Hz */
    outb(0x40, 1193 & 0xFF);
    outb(0x40, 1193 >> 8);
    tsc0 = clock_tsc();
    mult = (1000000000ull << 32) / hz;
    int64_t t = rtc_unix();
    wall_off_us = t * 1000000 - (int64_t)clock_us();
    wall_src = t ? CLOCK_SRC_RTC : CLOCK_SRC_NONE;
    char b[40];
    struct clock_tm tm;
    clock_gmtime(t, &tm);
    clock_strftime(b, sizeof b, "%F %T", &tm);
    klog(KLOG_INFO, "clock: tsc %lu.%03lu MHz (pit), rtc %s UTC, pit 1000 Hz",
         (unsigned long)(hz / 1000000), (unsigned long)(hz / 1000 % 1000), b);
}

/* ------------------------------------------------------------ wall time */
int64_t clock_time(void) { return (int64_t)(clock_time_ms() / 1000); }
uint64_t clock_time_ms(void) { return (uint64_t)(((int64_t)clock_us() + wall_off_us) / 1000); }
int clock_time_source(void) { return wall_src; }

int clock_set_time(int64_t unix_sec, int source)
{
    if (unix_sec < 0) return -EINVAL;
    wall_off_us = unix_sec * 1000000 - (int64_t)clock_us();
    wall_src = source;
    rtc_write(unix_sec);
    return 0;
}
#endif /* !UI_BACKEND_WAYLAND */

/* ------------------------------------------------------------ calendar */
static int64_t days_from_civil(int64_t y, int m, int d)
{
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}
#ifdef UI_BACKEND_WAYLAND
static int dim(int y, int m)
{
    static const uint8_t n[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    return m == 2 && (y % 4 == 0 && (y % 100 || y % 400 == 0)) ? 29 : n[m - 1];
}
#endif
static int64_t fdiv(int64_t a, int64_t b) { return a / b - (a % b < 0); }

void clock_gmtime(int64_t t, struct clock_tm *tm)
{
    int64_t z = fdiv(t, 86400), s = t - z * 86400;
    memset(tm, 0, sizeof *tm);
    tm->hour = (int)(s / 3600); tm->min = (int)(s / 60 % 60); tm->sec = (int)(s % 60);
    tm->wday = (int)((z % 7 + 11) % 7);        /* 1970-01-01 was a Thursday */
    int64_t zz = z + 719468, era = fdiv(zz, 146097), doe = zz - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    tm->mday = (int)(doy - (153 * mp + 2) / 5 + 1);
    tm->mon = (int)(mp < 10 ? mp + 3 : mp - 9);
    tm->year = (int)(yoe + era * 400 + (tm->mon <= 2));
    tm->yday = (int)(z - days_from_civil(tm->year, 1, 1));
    memcpy(tm->zone, "UTC", 4);
}

int64_t clock_timegm(const struct clock_tm *tm)
{
    int y = tm->year, m = tm->mon;
    if (m < 1 || m > 12) { y += fdiv(m - 1, 12); m = (int)(m - 1 - fdiv(m - 1, 12) * 12) + 1; }
    return days_from_civil(y, m, tm->mday) * 86400 + (int64_t)tm->hour * 3600 + tm->min * 60 + tm->sec;
}

/* ------------------------------------------------------------ time zones */
#ifdef UI_BACKEND_WAYLAND
/* the zone table and the rule parser are ring 3's (dv-netd hands
 * the kernel the parsed rule, netctl.h NCC_CLOCK; the toolkit's apps read
 * clock.conf themselves); the kernel only applies a rule (clock_localtime) */
/* zone names, then "=<POSIX rule>" for the names before it ("" ends it) */
static const char tzdb[] =
    "UTC\0=UTC0\0"
    "Europe/London\0=GMT0BST,M3.5.0/1,M10.5.0\0"
    "Europe/Lisbon\0=WET0WEST,M3.5.0/1,M10.5.0\0"
    "Europe/Berlin\0Europe/Paris\0Europe/Madrid\0Europe/Rome\0Europe/Amsterdam\0Europe/Brussels\0Europe/Vienna\0Europe/Zurich\0Europe/Stockholm\0Europe/Oslo\0Europe/Warsaw\0Europe/Prague\0=CET-1CEST,M3.5.0,M10.5.0/3\0"
    "Europe/Helsinki\0Europe/Athens\0Europe/Kyiv\0Europe/Bucharest\0=EET-2EEST,M3.5.0/3,M10.5.0/4\0"
    "Europe/Istanbul\0=<+03>-3\0"
    "Europe/Moscow\0=MSK-3\0"
    "America/New_York\0America/Toronto\0=EST5EDT,M3.2.0,M11.1.0\0"
    "America/Chicago\0=CST6CDT,M3.2.0,M11.1.0\0"
    "America/Denver\0=MST7MDT,M3.2.0,M11.1.0\0"
    "America/Phoenix\0=MST7\0"
    "America/Los_Angeles\0America/Vancouver\0=PST8PDT,M3.2.0,M11.1.0\0"
    "America/Anchorage\0=AKST9AKDT,M3.2.0,M11.1.0\0"
    "America/Halifax\0=AST4ADT,M3.2.0,M11.1.0\0"
    "America/St_Johns\0=NST3:30NDT,M3.2.0,M11.1.0\0"
    "America/Mexico_City\0=CST6\0"
    "America/Bogota\0=<-05>5\0"
    "America/Sao_Paulo\0America/Argentina/Buenos_Aires\0=<-03>3\0"
    "Pacific/Honolulu\0=HST10\0"
    "Asia/Tokyo\0=JST-9\0"
    "Asia/Seoul\0=KST-9\0"
    "Asia/Shanghai\0=CST-8\0"
    "Asia/Hong_Kong\0=HKT-8\0"
    "Asia/Singapore\0=<+08>-8\0"
    "Asia/Manila\0=PST-8\0"
    "Asia/Bangkok\0=<+07>-7\0"
    "Asia/Jakarta\0=WIB-7\0"
    "Asia/Kolkata\0=IST-5:30\0"
    "Asia/Kathmandu\0=<+0545>-5:45\0"
    "Asia/Karachi\0=PKT-5\0"
    "Asia/Dubai\0=<+04>-4\0"
    "Australia/Perth\0=AWST-8\0"
    "Australia/Brisbane\0=AEST-10\0"
    "Australia/Adelaide\0=ACST-9:30ACDT,M10.1.0,M4.1.0/3\0"
    "Australia/Sydney\0Australia/Melbourne\0=AEST-10AEDT,M10.1.0,M4.1.0/3\0"
    "Pacific/Auckland\0=NZST-12NZDT,M9.5.0,M4.1.0/3\0"
    "Africa/Johannesburg\0=SAST-2\0"
    "Africa/Cairo\0=EET-2EEST,M4.5.5/0,M10.5.4/24\0"
    "Africa/Lagos\0=WAT-1\0"
    "Africa/Nairobi\0=EAT-3\0";
static const char *tz_next(const char *p) { return p + strlen(p) + 1; }
#endif /* UI_BACKEND_WAYLAND */

#ifdef UI_BACKEND_WAYLAND
static struct clock_tzrule tz = { { 0, 0 }, { "UTC", "UTC" }, 0, { { 0, 0, 0, 0, 0 }, { 0, 0, 0, 0, 0 } } };
#else
/* the kernel no longer evaluates zone rules.  dv-netd hands it
 * the offset in effect now and the next change (netctl.h struct nc_clock),
 * and sends it again when that change has come. */
static struct { int32_t off[2]; char abbr[2][8]; int32_t dst[2]; int64_t next; } tzn = { { 0, 0 }, { "UTC", "UTC" }, { 0, 0 }, 0 };
#endif
static char tz_name[48] = "UTC";
/* clock-et: the zone when nobody picked one is Eastern; tzset=1 in clock.conf
 * once a zone was picked in Settings (then even UTC stays).  hour12: the UI's
 * clock times are 12-hour ("7:45 PM") unless clock.conf says hour12=0. */
#define TZ_DEFAULT "America/New_York"
static int tz_chosen;
static int hour12 = 1;

#ifdef UI_BACKEND_WAYLAND
static const char *tz_abbr(const char *p, char *out)
{
    int n = 0;
    if (*p == '<') {
        for (p++; *p && *p != '>'; p++) if (n < 7) out[n++] = *p;
        if (*p) p++;
    } else
        for (; k_isalpha(*p); p++) if (n < 7) out[n++] = *p;
    out[n] = 0;
    return n >= 1 ? p : 0;
}
static const char *tz_hms(const char *p, int32_t *v)
{
    int neg = 0;
    if (*p == '+' || *p == '-') neg = *p++ == '-';
    if (!k_isdigit(*p)) return 0;
    int32_t s = 0;
    for (int part = 0; part < 3; part++) {
        int x = 0;
        while (k_isdigit(*p)) x = x * 10 + *p++ - '0';
        s += x * (part == 0 ? 3600 : part == 1 ? 60 : 1);
        if (*p != ':' || part == 2) break;
        p++;
    }
    *v = neg ? -s : s;
    return p;
}
static int tz_parse(const char *s, struct clock_tzrule *r)
{
    memset(r, 0, sizeof *r);
    const char *p = tz_abbr(s, r->abbr[0]);
    int32_t v;
    if (!p || !(p = tz_hms(p, &v))) return -EINVAL;
    r->off[0] = r->off[1] = -v;
    memcpy(r->abbr[1], r->abbr[0], 8);
    if (!*p) return 0;
    if (!(p = tz_abbr(p, r->abbr[1]))) return -EINVAL;
    r->off[1] = r->off[0] + 3600;
    if (*p && *p != ',') { if (!(p = tz_hms(p, &v))) return -EINVAL; r->off[1] = -v; }
    for (int i = 0; i < 2; i++) {
        if (*p++ != ',' || *p++ != 'M') return -EINVAL;
        int x[3] = { 0, 0, 0 };
        for (int k = 0; k < 3; k++) {
            while (k_isdigit(*p)) x[k] = x[k] * 10 + *p++ - '0';
            if (k < 2 && *p++ != '.') return -EINVAL;
        }
        if (x[0] < 1 || x[0] > 12 || x[1] < 1 || x[1] > 5 || x[2] > 6) return -EINVAL;
        r->r[i].m = (int8_t)x[0]; r->r[i].w = (int8_t)x[1]; r->r[i].d = (int8_t)x[2];
        r->r[i].t = 7200;
        if (*p == '/' && !(p = tz_hms(p + 1, &r->r[i].t))) return -EINVAL;
    }
    r->dst = 1;
    return *p ? -EINVAL : 0;
}
#endif /* UI_BACKEND_WAYLAND */

#ifdef UI_BACKEND_WAYLAND
/* UTC instant of rule i of z in year y (start is in standard time, end in DST) */
static int64_t tz_when(const struct clock_tzrule *z, int i, int y)
{
    int m = z->r[i].m, wd1 = (int)((days_from_civil(y, m, 1) % 7 + 11) % 7);
    int d = 1 + (z->r[i].d - wd1 + 7) % 7 + (z->r[i].w - 1) * 7;
    while (d > dim(y, m)) d -= 7;
    return days_from_civil(y, m, d) * 86400 + z->r[i].t - z->off[i];
}

/* 1 when summer time is in effect at t under z */
static int tz_dst_at(const struct clock_tzrule *z, int64_t t)
{
    if (!z->dst) return 0;
    struct clock_tm tm;
    clock_gmtime(t + z->off[0], &tm);
    int64_t a = tz_when(z, 0, tm.year), b = tz_when(z, 1, tm.year);
    return a < b ? (t >= a && t < b) : !(t >= b && t < a);
}

int64_t clock_tz_next(const struct clock_tzrule *z, int64_t t, int *dst_now)
{
    int d = tz_dst_at(z, t);
    if (dst_now) *dst_now = d;
    if (!z->dst) return 0;
    struct clock_tm tm;
    clock_gmtime(t, &tm);
    int64_t best = 0;
    for (int y = tm.year; y <= tm.year + 1; y++)
        for (int i = 0; i < 2; i++) {
            int64_t w = tz_when(z, i, y);
            if (w > t && (!best || w < best)) best = w;
        }
    return best;
}

static void tz_load(void);
void clock_localtime(int64_t t, struct clock_tm *tm)
{
    tz_load();
    int dst = tz_dst_at(&tz, t);
    clock_gmtime(t + tz.off[dst], tm);
    tm->utcoff = tz.off[dst];
    tm->isdst = dst;
    memcpy(tm->zone, tz.abbr[dst], 8);
}
#else
/* the offset dv-netd handed over: the one now, or the next one from its change on */
void clock_localtime(int64_t t, struct clock_tm *tm)
{
    int k = tzn.next && t >= tzn.next;
    clock_gmtime(t + tzn.off[k], tm);
    tm->utcoff = tzn.off[k];
    tm->isdst = tzn.dst[k];
    memcpy(tm->zone, tzn.abbr[k], 8);
}
#endif

#ifdef UI_BACKEND_WAYLAND
static void conf_save(void);
int clock_set_timezone(const char *name)
{
    struct clock_tzrule r;
    const char *rule = name;
    for (const char *p = tzdb; *p && rule == name; p = tz_next(p))
        if (!strcmp(p, name)) { while (*p != '=') p = tz_next(p); rule = p + 1; }
    if (!name || strlen(name) >= sizeof tz_name || tz_parse(rule, &r)) return -EINVAL;
    tz = r;
    strlcpy(tz_name, name, sizeof tz_name);
    conf_save();
    return 0;
}
const char *clock_timezone(void) { return tz_name; }
int clock_timezone_list(const char **names, int max)
{
    int n = 0;
    for (const char *p = tzdb; *p && n < max; p = tz_next(p)) if (*p != '=') names[n++] = p;
    return n;
}

int clock_tz_rule(const char *name, struct clock_tzrule *r)
{
    const char *rule = name;
    for (const char *p = tzdb; *p && rule == name; p = tz_next(p))
        if (!strcmp(p, name)) { while (*p != '=') p = tz_next(p); rule = p + 1; }
    if (!name || strlen(name) >= sizeof tz_name) return -EINVAL;
    return tz_parse(rule, r);
}
#else
const char *clock_timezone(void) { return tz_name; }
#endif /* UI_BACKEND_WAYLAND */

/* ------------------------------------------------------------- strftime */
size_t clock_strftime(char *buf, size_t cap, const char *f, const struct clock_tm *tm)
{
    static const char wd[] = "SunMonTueWedThuFriSat", mo[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    static const char *const wdl[] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
    static const char *const mol[] = { "January", "February", "March", "April", "May", "June", "July",
                                       "August", "September", "October", "November", "December" };
    size_t n = 0;
    if (!cap) return 0;
    for (; *f; f++) {
        char t[32];
        const char *s = t;
        if (*f != '%') { t[0] = *f; t[1] = 0; }
        else {
            int wdi = tm->wday >= 0 && tm->wday < 7 ? tm->wday : 0, mi = tm->mon >= 1 && tm->mon <= 12 ? tm->mon - 1 : 0;
            switch (*++f) {
            case 'Y': ksnprintf(t, sizeof t, "%d", tm->year); break;
            case 'y': ksnprintf(t, sizeof t, "%02d", tm->year % 100); break;
            case 'm': ksnprintf(t, sizeof t, "%02d", tm->mon); break;
            case 'd': ksnprintf(t, sizeof t, "%02d", tm->mday); break;
            case 'e': ksnprintf(t, sizeof t, "%2d", tm->mday); break;
            case 'H': ksnprintf(t, sizeof t, "%02d", tm->hour); break;
            case 'I': ksnprintf(t, sizeof t, "%02d", tm->hour % 12 ? tm->hour % 12 : 12); break;
            case 'M': ksnprintf(t, sizeof t, "%02d", tm->min); break;
            case 'S': ksnprintf(t, sizeof t, "%02d", tm->sec); break;
            case 'j': ksnprintf(t, sizeof t, "%03d", tm->yday + 1); break;
            case 'u': ksnprintf(t, sizeof t, "%d", wdi ? wdi : 7); break;
            case 'w': ksnprintf(t, sizeof t, "%d", wdi); break;
            case 'p': s = tm->hour < 12 ? "AM" : "PM"; break;
            case 'a': ksnprintf(t, sizeof t, "%.3s", wd + 3 * wdi); break;
            case 'A': s = wdl[wdi]; break;
            case 'b': case 'h': ksnprintf(t, sizeof t, "%.3s", mo + 3 * mi); break;
            case 'B': s = mol[mi]; break;
            case 'Z': s = tm->zone[0] ? tm->zone : "UTC"; break;
            case 'z': {
                int32_t o = tm->utcoff < 0 ? -tm->utcoff : tm->utcoff;
                ksnprintf(t, sizeof t, "%c%02d%02d", tm->utcoff < 0 ? '-' : '+', (int)(o / 3600), (int)(o / 60 % 60));
                break;
            }
            case 's': ksnprintf(t, sizeof t, "%ld", (long)(clock_timegm(tm) - tm->utcoff)); break;
            case 'F': case 'T': case 'D': case 'R': case 'c': case 'x': case 'X': {
                const char *sub = *f == 'F' ? "%Y-%m-%d" : *f == 'T' || *f == 'X' ? "%H:%M:%S" :
                                  *f == 'D' || *f == 'x' ? "%m/%d/%y" : *f == 'R' ? "%H:%M" : "%a %b %e %H:%M:%S %Y";
                if (!clock_strftime(t, sizeof t, sub, tm)) t[0] = 0;
                break;
            }
            case 'n': s = "\n"; break;
            case 't': s = "\t"; break;
            case '%': s = "%"; break;
            case 0: f--; s = ""; break;
            default: ksnprintf(t, sizeof t, "%%%c", *f); break;
            }
        }
        size_t k = strlen(s);
        if (n + k >= cap) { buf[0] = 0; return 0; }
        memcpy(buf + n, s, k);
        n += k;
    }
    buf[n] = 0;
    return n;
}

/* ------------------------------------------------- /etc/devios/clock.conf */
#ifdef UI_BACKEND_WAYLAND
/* ring 3: the kernel's zone, read once; nothing is saved from a program */
static void conf_save(void) { }
static int tz_loaded;
/* read clock.conf again (dv-settings, after the kernel saved a change) */
void clock_reload(void) { tz_loaded = 0; }
static void tz_load(void)
{
    void *d;
    size_t len;
    if (tz_loaded) return;
    tz_loaded = 1;
    if (vfs_read_all(CONF, &d, &len, 4096) == 0) {
        for (char *s = d; *s; ) {
            char *e = s;
            while (*e && *e != '\n') e++;
            char c = *e;
            *e = 0;
            if (!strncmp(s, "tz=", 3)) clock_set_timezone(s + 3);
            else if (!strncmp(s, "tzset=", 6)) tz_chosen = s[6] == '1';
            else if (!strncmp(s, "hour12=", 7)) hour12 = s[7] != '0';
            if (!c) break;
            s = e + 1;
        }
        kmfree(d);
    }
    if (!tz_chosen && !strcmp(tz_name, "UTC")) clock_set_timezone(TZ_DEFAULT);   /* as the kernel does */
}
#else
/* /etc/devios/clock.conf, the zone table, the default zone and
 * SNTP are dv-netd's (user/netd).  The kernel keeps the settings it applies
 * (the zone's rule, 12/24 hours, an RTC in local time) and hands a change
 * made here (Settings) to dv-netd to save. */
void netd_clock_note(const char *what);           /* netd.c: NCR_CLOCK, fire and forget */

static void rtc_local_apply(int local)
{
    if (rtc_local == !!local) return;
    rtc_local = !!local;
    if (wall_src == CLOCK_SRC_RTC) {           /* re-read the boot time the new way */
        int64_t t = rtc_unix();
        if (t) wall_off_us = t * 1000000 - (int64_t)clock_us();
    }
}
void clock_set_rtc_local(int local)
{
    rtc_local_apply(local);
    netd_clock_note(local ? "rtc local" : "rtc utc");
}

/* dv-netd's settings: the zone (its name, the offset now and the next change) and the rest. */
void clock_netd_set(const struct nc_clock *c, uint32_t len)
{
    if (len >= sizeof *c && c->tz_name[0]) {
        tzn.off[0] = c->off_now; tzn.off[1] = c->off_next;
        tzn.dst[0] = (int32_t)c->dst_now; tzn.dst[1] = (int32_t)c->dst_next;
        memcpy(tzn.abbr[0], c->abbr_now, 8); memcpy(tzn.abbr[1], c->abbr_next, 8);
        tzn.abbr[0][7] = tzn.abbr[1][7] = 0;
        tzn.next = c->next_change;
        strlcpy(tz_name, c->tz_name, sizeof tz_name);
    }
    hour12 = c->hour12 != 0;
    tz_chosen = c->tzset != 0;
    rtc_local_apply((int)c->rtc_local);
}

/* Settings picks a zone: dv-netd checks it against its table, saves it and
 * sends the offsets back (NCC_CLOCK) */
int clock_choose_timezone(const char *name)
{
    if (!name || !*name || strlen(name) >= sizeof tz_name || strchr(name, ' ')) return -EINVAL;
    char b[64];
    ksnprintf(b, sizeof b, "tz %s", name);
    netd_clock_note(b);
    strlcpy(tz_name, name, sizeof tz_name);
    tz_chosen = 1;
    klog(KLOG_INFO, "clock: zone %s, picked in Settings", tz_name);
    return 0;
}

void clock_set_hour12(int on)
{
    hour12 = !!on;
    netd_clock_note(hour12 ? "hour12 1" : "hour12 0");
    klog(KLOG_INFO, "clock: %s-hour clock", hour12 ? "12" : "24");
}

/* SNTP's result (dv-netd, through net.ko's netd.c): what the RTC said before */
int64_t clock_ntp_adjust(int64_t offset_us)
{
    int64_t rtc_before = rtc_unix();
    wall_off_us += offset_us;
    wall_src = CLOCK_SRC_NTP;
    ntp_ok = 1;
    rtc_write(clock_time());
    return rtc_before;
}
int clock_ntp_synced(void) { return ntp_ok; }
#endif /* !UI_BACKEND_WAYLAND */

/* ------------------------------------------- the UI's clock times (clock-et) */
int clock_hour12(void)
{
#ifdef UI_BACKEND_WAYLAND
    tz_load();
#endif
    return hour12;
}

/* "7:45 PM" / "7:45:09 PM" (12-hour, the default) or "19:45" / "19:45:09" */
int clock_fmt_time(char *buf, size_t cap, const struct clock_tm *tm, int secs)
{
    if (!clock_hour12())
        return secs ? ksnprintf(buf, cap, "%02d:%02d:%02d", tm->hour, tm->min, tm->sec)
                    : ksnprintf(buf, cap, "%02d:%02d", tm->hour, tm->min);
    int h = tm->hour % 12;
    const char *ap = tm->hour < 12 ? "AM" : "PM";
    if (!h) h = 12;
    return secs ? ksnprintf(buf, cap, "%d:%02d:%02d %s", h, tm->min, tm->sec, ap)
                : ksnprintf(buf, cap, "%d:%02d %s", h, tm->min, ap);
}
