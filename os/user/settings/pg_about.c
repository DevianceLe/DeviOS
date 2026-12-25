/* pg_about.c -- About this computer. */
#include "set.h"
#include "mem.h"
const char *debug_build_label(void);
enum { ID_NAME = 1, ID_BUILD, ID_CPU, ID_MEM, ID_SCREEN, ID_DISK, ID_UP };

static void after(const char *t, const char *key, char *out, size_t cap)   /* "key<blanks>: value" */
{
    size_t l = strlen(key);
    out[0] = 0;
    for (const char *s = t; s && *s; s = strchr(s, '\n') ? strchr(s, '\n') + 1 : 0) {
        if (strncmp(s, key, l)) continue;
        s += l;
        while (*s == ' ' || *s == '\t' || *s == ':') s++;
        size_t n = 0;
        while (s[n] && s[n] != '\n' && n + 1 < cap) { out[n] = s[n]; n++; }
        out[n] = 0;
        return;
    }
}
static void build(void)
{
    char b[200], c[128], u[32], w[32];
    struct vfs_statfs fs;
    int sw = 0, sh = 0, n = 0;
    f_head("This computer");
    name_get(c, sizeof c);
    f_item(ID_NAME, 0, 0, "Computer name", "Your router, programs and the terminal see this name.", c, "Change", 0, 0);
    char *t = rd("/proc/cpuinfo", 65536);
    after(t, "model name", c, sizeof c);
    for (const char *s = t; s && (s = strstr(s, "processor")); s++) if (s == t || s[-1] == '\n') n++;
    kmfree(t);
    { size_t l = strlen(c); while (l && c[l - 1] == 32) c[--l] = 0; }
    ksnprintf(b, sizeof b, "%s (%d threads)", c[0] ? c : "x86-64", n);
    f_state(ID_CPU, "Processor", b);
    ksnprintf(b, sizeof b, "%u MB", (unsigned)mem_total_mb());
    f_state(ID_MEM, "Memory", b);
    ui_screen_size(&sw, &sh);
    ksnprintf(b, sizeof b, "%d x %d", sw, sh);
    f_state(ID_SCREEN, "Screen", b);
    if (!vfs_statfs("/", &fs)) {
        size_text((uint64_t)fs.bsize * fs.blocks, u, sizeof u);
        size_text((uint64_t)fs.bsize * fs.bfree, w, sizeof w);
        ksnprintf(b, sizeof b, "%s, %s free", u, w);
        f_state(ID_DISK, "Storage", b);
    }
    unsigned m = (unsigned)(clock_ms() / 60000);
    t = rd("/proc/uptime", 64);
    if (t) m = (unsigned)(kstrtol(t, 0, 10) / 60);
    kmfree(t);
    if (m >= 1440) ksnprintf(b, sizeof b, "%u days, %u hours", m / 1440, m / 60 % 24);
    else ksnprintf(b, sizeof b, "%u hours, %u minutes", m / 60, m % 60);
    f_state(ID_UP, "Running for", b);
    f_head("DeviOS");
    f_state(ID_BUILD, "Version", debug_build_label());
}
static void event(int id, int arg, int v)
{
    (void)arg; (void)v;
    if (id == ID_NAME) name_ask();
}
const struct page pg_about = { "about", "About", G_INFO, "version build name hostname host processor memory cpu computer system information", build, event, 0 };
