/* pg_time.c -- Date and time.  Zone and 12/24 h go through /proc/devctl to dv-netd, which keeps clock.conf;
 * "set from the network" and the server are lines of clock.conf that dv-netd looks at. */
#include "set.h"
void clock_reload(void);
int clock_choose_timezone(const char *tz);
#define CCONF "/etc/devios/clock.conf"

enum { ID_NOW = 1, ID_NET, ID_SERVER, ID_HAND, ID_ZONE, ID_H24 };
static const char *zone[128];
static int nzone;

static void build(void)
{
    struct clock_tm tm;
    char b[96], t[24], d[48], srv[64];
    int net = (int)conf_n(CCONF, "ntpsync", 1);
    clock_reload();
    clock_localtime(clock_time(), &tm);
    clock_strftime(d, sizeof d, "%A, %e %B %Y", &tm);
    clock_fmt_time(t, sizeof t, &tm, 1);
    ksnprintf(b, sizeof b, "%s, %s (%s)", d, t, tm.zone);
    f_head("Clock");
    f_state(ID_NOW, "Now", b);
    f_switch(ID_NET, 0, "Set the clock from the network", 0, net);
    if (net) {
        if (!conf(CCONF, "ntp", srv, sizeof srv) || !srv[0]) strlcpy(srv, "pool.ntp.org", sizeof srv);
        f_item(ID_SERVER, 0, 0, "Time server", 0, srv, "Change", 0, 0);
    } else f_button(ID_HAND, 0, "Set date and time", 0, "Set");
    f_switch(ID_H24, 0, "24-hour clock", 0, dc_n("hour12", 1) == 0);
    f_head("Place");
    if (!nzone) nzone = clock_timezone_list(zone, (int)KARRAY_SIZE(zone));
    int sel = -1;
    char z[48];
    if (!dc_field("tz", z, sizeof z)) strlcpy(z, clock_timezone(), sizeof z);
    char *sp = strchr(z, ' ');
    if (sp) *sp = 0;
    for (int i = 0; i < nzone; i++) if (!strcmp(zone[i], z)) sel = i;
    f_choice(ID_ZONE, 0, "Time zone", "Summer time comes and goes by itself.", zone, nzone, sel);
}
static int two(const char **s, int *v)                          /* the next number */
{
    while (**s && !(**s >= '0' && **s <= '9')) (*s)++;
    if (!**s) return -1;
    char *e;
    *v = (int)kstrtol(*s, &e, 10);
    *s = e;
    return 0;
}
static void hand(const char *t, int arg)
{
    struct clock_tm tm, now;
    (void)arg;
    memset(&tm, 0, sizeof tm);
    if (two(&t, &tm.year) || two(&t, &tm.mon) || two(&t, &tm.mday) || two(&t, &tm.hour) || two(&t, &tm.min) || tm.year < 2020 || tm.year > 2100 ||
        tm.mon < 1 || tm.mon > 12 || tm.mday < 1 || tm.mday > 31 || tm.hour > 23 || tm.min > 59) {
        ui_message_box(set_win, "Date and time", "That is not a date and time. Write it like 2026-12-24 18:30.", UI_ICON_WARNING, 0, 0, 0);
        return;
    }
    int64_t as_utc = clock_timegm(&tm), at = as_utc;
    for (int i = 0; i < 2; i++) { clock_localtime(at, &now); at = as_utc - now.utcoff; }    /* the offset at that time */
    cmd_say("clock set by hand", devctl("time %lld", (long long)at));
}
static void server(const char *t, int arg)
{
    (void)arg;
    for (const char *s = t; *s; s++) if (!k_isalnum((uint8_t)*s) && *s != '.' && *s != '-' && *s != ':') t = "";
    if (!*t || strlen(t) > 60) { ui_message_box(set_win, "Time server", "Write the server's name, like pool.ntp.org.", UI_ICON_WARNING, 0, 0, 0); return; }
    cmd_say("time server", conf_set(CCONF, "ntp", t));
}
static void event(int id, int arg, int v)
{
    char b[64];
    struct clock_tm tm;
    (void)arg;
    switch (id) {
    case ID_NET: cmd_say(v ? "clock from the network 1" : "clock from the network 0", conf_set(CCONF, "ntpsync", v ? "1" : "0")); break;
    case ID_SERVER:
        if (!conf(CCONF, "ntp", b, sizeof b)) b[0] = 0;
        ask_text("Time server", "The computer that tells the time:", b, 0, server, 0);
        break;
    case ID_HAND:
        clock_localtime(clock_time(), &tm);
        clock_strftime(b, sizeof b, "%Y-%m-%d %H:%M", &tm);
        ask_text("Date and time", "Year-month-day, hour:minute (24 hours):", b, 0, hand, 0);
        break;
    case ID_H24: devctl("hour12 %d", !v); clock_reload(); klog(KLOG_INFO, "settings: 24-hour clock %d", v); break;
    case ID_ZONE: cmd_say("time zone", clock_choose_timezone(zone[v])); break;
    }
}
const struct page pg_time = { "time", "Date and time", G_CLOCK, "date time clock timezone zone hour 24-hour ntp summer", build, event, 0 };
