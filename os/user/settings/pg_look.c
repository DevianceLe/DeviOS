/* pg_look.c -- Appearance: the theme (ui.conf through ui_theme_set), the wallpaper, the taskbar's extras. */
#include "set.h"
#include "image.h"
int taskbar_sensors_shown(void);
void taskbar_set_sensors_shown(int on);
int wm_stats_shown(void);
void wm_stats_set_shown(int on);

enum { ID_THEME = 1, ID_ACCENT, ID_ANIM, ID_WALL, ID_SENS, ID_STATS };
#define NACC 6
static const char *const acc_name[NACC] = { "Teal", "Orchid", "Rose", "Amber", "Sky", "Mint" };
static const uint32_t acc_rgb[NACC] = { 0x14A3A0, 0xA855D8, 0xE0457B, 0xE0A030, 0x3C8DE0, 0x3CB878 };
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
static void load_work(struct job *j)                            /* only thumb[] is written here, each once */
{
    (void)j;
    dv_sleep_ms(600);                                           /* the window first: a picture is megabytes */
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
static void build(void)
{
    struct ui_theme t;
    ui_theme_get(&t);
    int acc = -1, wall = 0;
    for (int i = 0; i < NACC; i++) if ((t.accent & 0xFFFFFF) == acc_rgb[i]) acc = i;
    for (int i = 0; i < nw; i++) if (!strcmp(t.wallpaper, path[i])) wall = i + 1;
    f_head("Colours");
    f_choice(ID_THEME, 0, "Theme", 0, themes, 2, t.dark ? 0 : 1);
    f_colors(ID_ACCENT, "Accent colour", acc_rgb, acc_name, NACC, acc);
    f_switch(ID_ANIM, 0, "Animations", "Windows and menus move when they open and close.", t.animations);
    f_head("Wallpaper");
    f_pictures(ID_WALL, names, loaded ? thumb : none, nw + 1, wall);
    f_head("Taskbar and desktop");
    f_switch(ID_SENS, 0, "Temperature and fans in the taskbar", 0, taskbar_sensors_shown());
    f_switch(ID_STATS, 0, "Build and load in the corner of the desktop", 0, wm_stats_shown());
}
static void event(int id, int arg, int v)
{
    struct ui_theme t;
    (void)arg;
    if (id == ID_SENS) { taskbar_set_sensors_shown(v); klog(KLOG_INFO, "settings: sensors %d", v); return; }
    if (id == ID_STATS) { wm_stats_set_shown(v); klog(KLOG_INFO, "settings: stats %d", v); return; }
    ui_theme_get(&t);
    if (id == ID_THEME) { t.dark = v == 0; klog(KLOG_INFO, "settings: theme %s", v ? "light" : "dark"); }
    if (id == ID_ACCENT) { t.accent = UI_HEX(acc_rgb[v]); klog(KLOG_INFO, "settings: accent %s", acc_name[v]); }
    if (id == ID_ANIM) { t.animations = v; klog(KLOG_INFO, "settings: animations %d", v); }
    if (id == ID_WALL) { strlcpy(t.wallpaper, v ? path[v - 1] : "", sizeof t.wallpaper); klog(KLOG_INFO, "settings: wallpaper %d", v); }
    int r = ui_theme_set(&t);
    if (r) say_error("The look could not be changed.", r);
}
const struct page pg_look = { "appearance", "Appearance", G_LOOK, "look theme dark light accent colour color wallpaper background picture animations taskbar desktop", build, event, enter };
