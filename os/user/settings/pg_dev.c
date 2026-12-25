/* pg_dev.c -- Developer: build, start line, log. */
#include "set.h"
enum { ID_BUILD = 1, ID_CORE, ID_LINE, ID_FILE, ID_LEVEL, ID_LOG, ID_TERM, ID_UP };
static const char *const lev[4] = { "Errors and warnings", "Normal", "More", "Everything" };
static const int num[4] = { 4, 5, 6, 7 };
static int level = -1;
static void build(void)
{
    char b[160], *t;
    const char *debug_build_label(void);
    f_head("Build");
    ksnprintf(b, sizeof b, "%s (%s)", debug_build_label(), debug_build_id());
    f_state(ID_BUILD, "Build", b);
    t = rd("/proc/recovery", 512);
    if (field(t, "abi", b, sizeof b)) f_state(ID_CORE, "Core interface", b);
    kmfree(t);
    f_head("Start line");
    t = rd("/proc/cmdline", 4096);
    f_state(ID_LINE, "As the core got it", t && *t ? t : "Empty");
    kmfree(t);
    t = rd("/etc/devios/cmdline", 4096);
    f_state(ID_FILE, "/etc/devios/cmdline", t && *t ? t : "Not there");
    kmfree(t);
    f_head("Log");
    f_choice(ID_LEVEL, 0, "How much is logged", "Until the next start; for good: loglevel= in /etc/devios/cmdline.", lev, 4, level);
    f_button(ID_TERM, 0, "The whole log", "In a terminal: dmesg shows it, dmesg -w follows it.", "Terminal");
    t = rd("/proc/kmsg", 1u << 20);                              /* "LEVEL MS TEXT" lines: the last warnings and errors */
    size_t n = t ? strlen(t) : 0;
    char out[2400];
    int k = 0;
    size_t o = sizeof out - 1;
    out[o] = 0;
    while (n && k < 14) {
        while (n && t[n - 1] == '\n') t[--n] = 0;
        char *l = strrchr(t, '\n');
        l = l ? l + 1 : t;
        n = (size_t)(l - t);
        if (*l >= '0' && *l <= '4' && l[1] == ' ') {
            const char *x = strchr(l + 2, ' ');
            size_t m = x ? strlen(x + 1) : 0;
            if (m > 200) m = 200;
            if (m + 1 > o) break;
            if (m) { out[--o] = '\n'; o -= m; memcpy(out + o, x + 1, m); k++; }
        }
        if (l == t) break;
    }
    kmfree(t);
    f_head("Last warnings and errors");
    f_note(k ? out + o : "None.");
}
static void event(int id, int arg, int v)
{
    (void)arg;
    if (id == ID_LEVEL) { int r = devctl("loglevel %d", num[v]); if (r >= 0) level = v; cmd_say("log level", r); }
    if (id == ID_TERM) ui_app_launch("terminal", 0);
}
const struct page pg_dev = { "developer", "Developer", G_DEV, "developer log dmesg debug kernel command line cmdline boot build", build, event, 0 };
