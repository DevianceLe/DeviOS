/* machcolor.h -- machine-color: every computer has a colour of its own, so that several machines can be told apart at
 * a glance.  docs/machine-color.md.
 *
 * THE COLOUR, first that applies:
 *   1. /etc/devios/machine-color: a name of the palette below or #RRGGBB (`dvsys machine-color NAME`, root);
 *   2. the computer's name (/etc/hostname, any case) in the table below;
 *   3. else the name's FNV-1a hash picks one of the palette (the same name gives the same colour everywhere);
 *   no name at all: teal, the default look.
 *
 * WHO USES IT: the theme (kernel/ui_app.c: an account that has not chosen an accent of its own has this one; desktop.ko
 * and every program), the boot intro (kernel/addons/boot/intro_mod.c), dv-compositor (the wallpaper drawn in the accent,
 * comp_wallgen.c; it looks at the files once a second and the desktop follows a change), the sign-in screen's band
 * (user/login/dv_login.c), Settings > Appearance ("This computer"), `dvsys machine-color` (user/sys/look.c).
 *
 * Plain C, no state: functions are static inline, the tables static const (unused ones cost nothing).  It needs only
 * klib.h and vfs.h, which the core, the add-ons and the programs (libdvsys) all have. */
#ifndef MACHCOLOR_H
#define MACHCOLOR_H
#include "klib.h"
#include "vfs.h"

#define MC_FILE     "/etc/devios/machine-color"
#define MC_HOSTNAME "/etc/hostname"
#define MC_TEAL     0x14A3A0u            /* the default look's accent (UI_PAL_TEAL) */

/* the palette: clearly different hues on the dark horizon (the wallpaper and the intro take the hue; the toolkit the
 * whole colour).  Purple is the Purple look's own accent (UI_PAL_PURPLE: its tables and its Dusk Horizon). */
struct mc_color { const char *name; uint32_t rgb; };
static const struct mc_color mc_colors[] = {
    { "teal",    0x14A3A0 },
    { "amber",   0xEB7A28 },
    { "purple",  0xA855D9 },
    { "blue",    0x3E6FE6 },
    { "green",   0x3CB85E },
    { "crimson", 0xDC3350 },
    { "lime",    0x8CC63A },
    { "gold",    0xDDBA2C },
    { "magenta", 0xD946B8 },
    { "azure",   0x2FA9E6 },
    { "indigo",  0x6A5BE0 },
};
#define MC_NCOLORS ((int)(sizeof mc_colors / sizeof mc_colors[0]))

/* other words for them */
static const char *const mc_alias[][2] = {
    { "orange", "amber" }, { "red", "crimson" }, { "pink", "magenta" }, { "yellow", "gold" }, { "emerald", "lime" },
    { "ice", "azure" }, { "violet", "purple" }, { "cyan", "teal" },
};

/* names with a colour of their own; every other name gets one by its hash.  The image's own name, "devios"
 * (data/etc/hostname), keeps the default look.  Add your machines here, for example { "office", "blue" }. */
static const char *const mc_hosts[][2] = {
    { "devios", "teal" },
};

static inline int mc_lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static inline int mc_space(int c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

/* the word of s (its first line, without spaces around it) equals w, in any case */
static inline int mc_is(const char *s, int n, const char *w)
{
    int i = 0;
    for (; i < n && w[i]; i++) if (mc_lower((unsigned char)s[i]) != w[i]) return 0;
    return i == n && !w[i];
}

/* the first word of a text: where it starts, its length */
static inline const char *mc_word(const char *s, int *n)
{
    *n = 0;
    if (!s) return "";
    while (mc_space(*s)) s++;
    while (s[*n] && !mc_space(s[*n]) && *n < 64) (*n)++;
    return s;
}

static inline int mc_by_name(const char *s, int n, uint32_t *rgb)
{
    for (int i = 0; i < MC_NCOLORS; i++) if (mc_is(s, n, mc_colors[i].name)) { *rgb = mc_colors[i].rgb; return 0; }
    for (int i = 0; i < (int)(sizeof mc_alias / sizeof mc_alias[0]); i++)
        if (mc_is(s, n, mc_alias[i][0])) return mc_by_name(mc_alias[i][1], (int)strlen(mc_alias[i][1]), rgb);
    return -1;
}

/* a colour from text: a palette name (or another word for one), #RRGGBB or RRGGBB; 0 and *rgb, else -1 */
static inline int mc_parse(const char *text, uint32_t *rgb)
{
    int n;
    const char *s = mc_word(text, &n);
    if (!n) return -1;
    if (!mc_by_name(s, n, rgb)) return 0;
    if (*s == '#') { s++; n--; }
    if (n != 6) return -1;
    uint32_t v = 0;
    for (int i = 0; i < 6; i++) {
        int c = mc_lower((unsigned char)s[i]);
        int h = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
        if (h < 0) return -1;
        v = v << 4 | (uint32_t)h;
    }
    *rgb = v;
    return 0;
}

/* the palette's name of a colour, or 0 */
static inline const char *mc_name(uint32_t rgb)
{
    for (int i = 0; i < MC_NCOLORS; i++) if (mc_colors[i].rgb == (rgb & 0xFFFFFF)) return mc_colors[i].name;
    return 0;
}

/* a computer's name -> its colour: the table, else the name's FNV-1a hash into the palette; *from 2 table, 3 hash */
static inline uint32_t mc_for_host(const char *host, int *from)
{
    int n;
    const char *s = mc_word(host, &n);
    uint32_t rgb = MC_TEAL;
    if (from) *from = 0;
    if (!n) return MC_TEAL;
    for (int i = 0; i < (int)(sizeof mc_hosts / sizeof mc_hosts[0]); i++)
        if (mc_is(s, n, mc_hosts[i][0])) {
            if (from) *from = 2;
            mc_by_name(mc_hosts[i][1], (int)strlen(mc_hosts[i][1]), &rgb);
            return rgb;
        }
    uint32_t h = 2166136261u;
    for (int i = 0; i < n; i++) { h ^= (uint32_t)mc_lower((unsigned char)s[i]); h *= 16777619u; }
    if (from) *from = 3;
    return mc_colors[h % (uint32_t)MC_NCOLORS].rgb;
}

/* the two files' text (either may be 0) -> the colour; *from: 1 the file, 2 the table, 3 the hash, 0 the default */
static inline uint32_t mc_pick(const char *file, const char *host, int *from)
{
    uint32_t rgb;
    if (file && !mc_parse(file, &rgb)) { if (from) *from = 1; return rgb; }
    return mc_for_host(host, from);
}

/* this computer's colour, from the files */
static inline uint32_t mc_machine(int *from)
{
    void *f = 0, *h = 0;
    size_t n = 0;
    if (vfs_read_all(MC_FILE, &f, &n, 256)) f = 0;
    if (vfs_read_all(MC_HOSTNAME, &h, &n, 256)) h = 0;
    uint32_t rgb = mc_pick((const char *)f, (const char *)h, from);
    kmfree(f);
    kmfree(h);
    return rgb;
}

#endif
