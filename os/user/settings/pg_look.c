/* pg_look.c -- Appearance: the theme (ui.conf through ui_theme_set), the wallpaper, the taskbar's extras;
 * scaling: the display size (ui_scale_write: /etc/devios/scale and /run/devios/scale, which the desktop and the programs follow). */
#include "set.h"
#include "image.h"
#include "../login/accounts.h"
#include "machcolor.h"         /* machine-color: the first swatch is the computer's own colour */
int taskbar_sensors_shown(void);
void taskbar_set_sensors_shown(int on);
int wm_stats_shown(void);
void wm_stats_set_shown(int on);

enum { ID_THEME = 1, ID_ACCENT, ID_ANIM, ID_WALL, ID_SENS, ID_STATS, ID_SCALE, ID_TBALL };
#define TB_CONF "/etc/devios/taskbar.conf"     /* dv-shell's (sh_taskbar.c): windows=all, every monitor's taskbar shows every window */
static const int scales[] = { 100, 125, 150, 175, 200 };
static const char *const scale_name[] = { "100% (normal)", "125%", "150%", "175%", "200%" };
#define NSCALE ((int)KARRAY_SIZE(scales))
#define NACC 8
static const char *const acc_name[NACC] = { "This computer", "Teal", "Orchid", "Rose", "Amber", "Sky", "Mint", "Purple" };
/* Purple (UI_PAL_PURPLE, kernel/ui_palette.h) is the whole look before the teal default, with its own wallpaper.
 * [0]: machine-color, the computer's own colour (kernel/machcolor.h): an account with it follows the computer's */
static uint32_t acc_rgb[NACC] = { MC_TEAL, 0x14A3A0, 0xA855D8, 0xE0457B, 0xE0A030, 0x3C8DE0, 0x3CB878, 0xA855D9 };
#define PURPLE_WALL "/usr/share/wallpapers/dusk-horizon.bmp"
static const char *const themes[] = { "Dark", "Light" };
#define MAXW 40
static char path[MAXW][128], name[MAXW + 1][48];
static const char *names[MAXW + 1];
static struct image thumb[MAXW + 1], none[MAXW + 1];
static int nw, loading, loaded;

/* a small picture of a BMP, reading only the lines it needs (a whole one is megabytes); -1: not that kind of file */
static int bmp_small(const char *p, struct image *o)
{
    uint8_t h[54];
    int e = 0, r = -1;
    vfs_file *f = vfs_open(p, O_RDONLY, 0, &e);
    if (!f) return -1;
    if (vfs_pread(f, h, 54, 0) == 54 && h[0] == 'B' && h[1] == 'M') {
        uint32_t off, comp;
        int32_t w, ht;
        memcpy(&off, h + 10, 4); memcpy(&w, h + 18, 4); memcpy(&ht, h + 22, 4); memcpy(&comp, h + 30, 4);
        int bpp = h[28] / 8, up = ht > 0, H = up ? ht : -ht;
        size_t line = w > 0 ? ((size_t)w * (size_t)bpp + 3) & ~(size_t)3 : 0;
        if ((bpp == 3 || bpp == 4) && !comp && w >= 160 && w <= 8192 && H >= 90 && H <= 8192) {
            uint8_t *b = kmalloc(line);
            uint32_t *px = kzalloc(160 * 90 * 4);
            r = b && px ? 0 : -1;
            for (int y = 0; y < 90 && !r; y++) {
                int sy = y * H / 90;
                if (vfs_pread(f, b, line, (int64_t)off + (int64_t)line * (up ? H - 1 - sy : sy)) != (ssize_t)line) { r = -1; break; }
                for (int x = 0; x < 160; x++) { const uint8_t *s = b + (size_t)(x * w / 160) * (size_t)bpp; px[y * 160 + x] = 0xFF000000u | (uint32_t)s[2] << 16 | (uint32_t)s[1] << 8 | s[0]; }
                if (y % 8 == 7) dv_sleep_ms(2);
            }
            kmfree(b);
            if (r) kmfree(px);
            else { memset(o, 0, sizeof *o); o->w = o->stride = 160; o->h = 90; o->px = px; }
        }
    }
    vfs_close(f);
    return r;
}
/* machine-color: the built-in picture is drawn in the accent by dv-compositor and kept there (comp_wallgen.c) */
static int made_wall(uint32_t accent, char *out, size_t cap)
{
    char want[24];
    int e = 0, r = -1;
    ksnprintf(want, sizeof want, "horizon-%06X-", (unsigned)(accent & 0xFFFFFF));
    vfs_file *d = vfs_open("/var/cache/devios/wallpaper", O_RDONLY, 0, &e);
    if (!d) return -1;
    struct vfs_dirent de;
    while (vfs_readdir(d, &de) == 1)
        if (!strncmp(de.name, want, strlen(want))) { ksnprintf(out, cap, "/var/cache/devios/wallpaper/%s", de.name); r = 0; }
    vfs_close(d);
    return r;
}
static void load_work(struct job *j)                            /* only thumb[] is written here, each once */
{
    (void)j;
    char made[200];
    dv_sleep_ms(600);                                           /* the window first: a picture is megabytes */
    if (!made_wall(ui_cur_theme.accent, made, sizeof made) && !bmp_small(made, &thumb[0]))
        for (int i = 0; i < nw; i++)
            if (ui_wallpaper_is_builtin(path[i]) && !bmp_small(made, &thumb[i + 1])) break;
    for (int i = 0; i < nw; i++) {
        struct image full, small;
        if (thumb[i + 1].px || !bmp_small(path[i], &thumb[i + 1]) || image_load(path[i], &full)) continue;
        if (!image_scale(&full, 160, 90, &small)) thumb[i + 1] = small;
        image_free(&full);
    }
}
static void load_done(struct job *j) { (void)j; loading = 0; loaded = 1; form_repaint(); }
static void enter(int on)
{
    if (!on || loaded || loading) return;
    nw = ui_wallpaper_list(path, MAXW);
    strlcpy(name[0], "Built-in", sizeof name[0]);
    names[0] = name[0];
    int k = 0;
    for (int i = 0; i < nw; i++) {
        if (!exists(path[i])) continue;
        if (k != i) strlcpy(path[k], path[i], sizeof path[k]);
        const char *b = strrchr(path[k], '/');
        char *n = name[++k];
        strlcpy(n, b ? b + 1 : path[k - 1], sizeof name[0]);
        char *dot = strrchr(n, '.');
        if (dot) *dot = 0;
        for (char *s = n; *s; s++) if (*s == '-' || *s == '_') *s = ' ';
        if (n[0] >= 'a' && n[0] <= 'z') n[0] = (char)(n[0] - 32);
        names[k] = n;
    }
    nw = k;
    loading = 1;
    if (job_work(load_work, load_done, 0) < 0) loading = 0;
}
/* the scale chosen last: the session's file, then the machine's (the environment this program started with may be older) */
static int scale_now(void)
{
    const char *const f[2] = { UI_SCALE_FILE, UI_SCALE_MACHINE };
    for (int i = 0; i < 2; i++) {
        char *t = rd(f[i], 64), *e;
        int v = t ? (int)kstrtol(t, &e, 10) : 0;
        int ok = t && e != t;
        kmfree(t);
        if (ok) return v;
    }
    return ui_scale_read();
}
static void build(void)
{
    struct ui_theme t;
    ui_theme_get(&t);
    int acc = -1, wall = 0, from = 0;
    acc_rgb[0] = mc_machine(&from);
    for (int i = NACC - 1; i >= 0; i--) if ((t.accent & 0xFFFFFF) == acc_rgb[i]) acc = i;   /* the computer's own first */
    for (int i = 0; i < nw; i++) if (!strcmp(t.wallpaper, path[i])) wall = i + 1;
    int sc = scale_now(), sel = 0;
    for (int i = 0; i < NSCALE; i++) if (scales[i] <= sc) sel = i;
    f_head("Size");
    f_choice(ID_SCALE, 0, "Display size", "Makes text and everything else on the screen larger.", scale_name, NSCALE, sel);
    f_head("Colours");
    f_choice(ID_THEME, 0, "Theme", "Linux apps such as Firefox, Chrome and Discord take it when they start again.", themes, 2, t.dark ? 0 : 1);
    f_colors(ID_ACCENT, "Accent colour", acc_rgb, acc_name, NACC, acc);
    {
        char mc[48];
        const char *n = mc_name(acc_rgb[0]);
        if (n) ksnprintf(mc, sizeof mc, "%c%s, the first one", n[0] - 32, n + 1);
        else ksnprintf(mc, sizeof mc, "#%06X, the first one", (unsigned)acc_rgb[0]);
        f_state(0, "This computer's colour", mc);
    }
    f_switch(ID_ANIM, 0, "Animations", "Windows and menus move when they open and close.", t.animations);
    f_head("Wallpaper");
    f_pictures(ID_WALL, names, loaded ? thumb : none, nw + 1, wall);
    f_head("Taskbar and desktop");
    f_switch(ID_SENS, 0, "Temperature and fans in the taskbar", 0, taskbar_sensors_shown());
    f_switch(ID_STATS, 0, "Build and load in the corner of the desktop", 0, wm_stats_shown());
    char tb[16];
    f_switch(ID_TBALL, 0, "Every taskbar shows all windows",
             "With several monitors. Off: each monitor's taskbar shows the windows on that monitor.",
             conf(TB_CONF, "windows", tb, sizeof tb) && !strcmp(tb, "all"));
}
static void event(int id, int arg, int v)
{
    struct ui_theme t;
    (void)arg;
    if (id == ID_SENS) { taskbar_set_sensors_shown(v); klog(KLOG_INFO, "settings: sensors %d", v); return; }
    if (id == ID_STATS) { wm_stats_set_shown(v); klog(KLOG_INFO, "settings: stats %d", v); return; }
    if (id == ID_TBALL) {                                       /* dv-shell reads it again within 2 s */
        int r = conf_set(TB_CONF, "windows", v ? "all" : "screen");
        klog(KLOG_INFO, "settings: taskbars show %s", v ? "all windows" : "their monitor's windows");
        if (r) say_error("The taskbar setting could not be saved.", r);
        return;
    }
    if (id == ID_SCALE) {
        if (v < 0 || v >= NSCALE) return;
        klog(KLOG_INFO, "settings: display size %d%%", scales[v]);
        int r = acct_scale_set_current(scales[v]);              /* the account's own size, kept for its next sign-in too */
        if (r == -ENOENT) r = ui_scale_write(scales[v]);        /* a computer without accounts: the machine's */
        if (r) say_error("The display size could not be changed.", r);
        return;
    }
    ui_theme_get(&t);
    if (id == ID_THEME) { t.dark = v == 0; klog(KLOG_INFO, "settings: theme %s", v ? "light" : "dark"); }
    if (id == ID_ACCENT) {
        struct vfs_stat st;
        int was_purple = !strcmp(t.wallpaper, PURPLE_WALL);
        t.accent = UI_HEX(acc_rgb[v]);
        klog(KLOG_INFO, "settings: accent %s", acc_name[v]);
        /* the built-in picture follows: Purple brings its own, the others the built-in one again */
        if (acc_rgb[v] == 0xA855D9 && ui_wallpaper_is_builtin(t.wallpaper) && !vfs_stat(PURPLE_WALL, &st))
            strlcpy(t.wallpaper, PURPLE_WALL, sizeof t.wallpaper);
        else if (acc_rgb[v] != 0xA855D9 && was_purple) t.wallpaper[0] = 0;
    }
    if (id == ID_ANIM) { t.animations = v; klog(KLOG_INFO, "settings: animations %d", v); }
    if (id == ID_WALL) { strlcpy(t.wallpaper, v ? path[v - 1] : "", sizeof t.wallpaper); klog(KLOG_INFO, "settings: wallpaper %d", v); }
    int r = ui_theme_set(&t);
    if (r) say_error("The look could not be changed.", r);
}
const struct page pg_look = { "appearance", "Appearance", G_LOOK, "look theme dark light accent colour color wallpaper background picture animations taskbar desktop size scale scaling zoom larger bigger text font dpi monitors screens windows", build, event, enter };
