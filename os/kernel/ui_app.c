/* ui_app.c -- the app registry (ui_app_*, ui_open_*), the theme and its
 * file /etc/devios/ui.conf, wallpapers, and the fonts: every face comes from
 * /usr/share/fonts/devios-ui.dvf (font_pack.c; tools/mkfont.py documents the
 * format); until that file loads, everything draws with the compiled-in
 * rescue face (font_data.c: MONO's ASCII) and BOLD is it drawn
 * one pixel wider.
 *
 * the core builds this file too (the app registry, the
 * theme, launching and opening, for session.c, devshell.c and devwm.c), as
 * UI_KCORE: no fonts, no pictures (no icon or wallpaper decoding: the ring-3
 * programs that draw load those themselves), no drawing. */
#include "ui_priv.h"
#ifndef UI_BACKEND_WAYLAND
#define UI_KCORE 1
#endif
#include "input.h"
#include "smp.h"
#include "session.h"
#include "handover.h"
#include "ui_palette.h"    /* appearance: the roles and tints from the accent */
#include "machcolor.h"     /* machine-color: the computer's own colour, the accent of an account without one */
#ifndef UI_BACKEND_WAYLAND
#include "devwm.h"         /* the wallpaper goes to dv-compositor */
#endif

/* ------------------------------------------------------------------ fonts */
#ifndef UI_KCORE
static const struct font *faces[7];
static struct font fake_bold, fake_mono_bold;

const struct font *ui_font(int role)
{
    if (role < 0 || role > 6) role = 0;
    if (faces[role]) return faces[role];
    switch (role) {
    case UI_FONT_BOLD: case UI_FONT_HEADING: case UI_FONT_TITLE:
        if (!fake_bold.px) { fake_bold = font_body; fake_bold.flags |= 0x80; }
        return &fake_bold;
    case UI_FONT_MONO: return &font_mono;
    case UI_FONT_MONO_BOLD:
        if (!fake_mono_bold.px) { fake_mono_bold = font_mono; fake_mono_bold.flags |= 0x80; }
        return &fake_mono_bold;
    default: return &font_body;
    }
}

const struct font *ui_font_find(int family, int px, int bold, int italic)
{
    (void)italic;
    static const int sans[] = { UI_FONT_SMALL, UI_FONT_BODY, UI_FONT_BOLD, UI_FONT_HEADING, UI_FONT_TITLE };
    if (family == UI_FAMILY_MONO) return ui_font(bold ? UI_FONT_MONO_BOLD : UI_FONT_MONO);
    const struct font *best = ui_font(bold ? UI_FONT_BOLD : UI_FONT_BODY);
    int bd = 1 << 20;
    for (int i = 0; i < 5; i++) {
        const struct font *f = ui_font(sans[i]);
        int d = f->px - px;
        if (d < 0) d = -d;
        int isb = sans[i] == UI_FONT_BOLD || sans[i] == UI_FONT_HEADING || (f->flags & (FONT_BOLD | 0x80));
        if (bold && !isb) d += 3;
        if (!bold && sans[i] == UI_FONT_BOLD) d += 3;
        if (d < bd) { bd = d; best = f; }
    }
    return best;
}

void ui_fonts_load(void)
{
    static int done;
    if (done) return;                     /* once (intro_caption may come first) */
    faces[UI_FONT_BODY] = &font_body;
    faces[UI_FONT_MONO] = &font_mono;
    int n = font_pack_load();
    if (n <= 0) { ui_mk("ui: fonts: no devios-ui.dvf (%d), using the rescue face", n); return; }
    done = 1;
    for (int r = 0; r < 7; r++) {
        const struct font *f = font_pack_face(r);
        if (f && r != UI_FONT_BODY) faces[r] = f;    /* BODY: font_body, now the file's */
    }
    ui_mk("ui: fonts: %d faces from /usr/share/fonts/devios-ui.dvf", n);
}
#endif /* !UI_KCORE */

/* ------------------------------------------------------------------ theme */
struct ui_theme ui_cur_theme = { 1, UI_HEX(0x14A3A0), "", 1 };
ui_color ui_pal[UI_C_COUNT];
ui_color ui_tints[UI_T_COUNT];

/* appearance: every role and tint from the mode and the accent (ui_palette.h); each program runs this
 * on every theme change (ui_theme_apply), so open windows follow all of it, not only the accent */
static void palette(void)
{
    uint32_t p[UI_C_COUNT], t[UI_T_COUNT];
    ui_palette_make(ui_cur_theme.dark, ui_cur_theme.accent & 0xFFFFFF, p, t);
    for (int i = 0; i < UI_C_COUNT; i++) ui_pal[i] = UI_HEX(p[i]);
    for (int i = 0; i < UI_T_COUNT; i++) ui_tints[i] = UI_HEX(t[i]);
    ui_pal[UI_C_SELECTION] = p[UI_C_SELECTION];
}

ui_color ui_color_of(int role) { return role >= 0 && role < UI_C_COUNT ? ui_pal[role] : UI_HEX(0xFF00FF); }
ui_color ui_tint(int t) { return t >= 0 && t < UI_T_COUNT ? ui_tints[t] : UI_HEX(0xFF00FF); }
void ui_theme_get(struct ui_theme *t) { *t = ui_cur_theme; }

static int hexval(const char *s)
{
    if (*s == '#') s++;
    return (int)kstrtoul(s, 0, 16);
}

/* machine-color: an accent that is the computer's colour is kept as "the computer's" (accent.machine=1), so it follows
 * when that colour changes; any other is the account's own choice.  style=3: files from before (style 2) had the teal
 * default written out, which counts as not chosen (ui_theme_init). */
static void conf_text(char *buf, size_t cap, const struct ui_theme *t)
{
    uint32_t a = t->accent & 0xFFFFFF;
    ksnprintf(buf, cap, "theme=%s\naccent=#%06X\n%swallpaper=%s\nanimations=%d\nstyle=3\n",
              t->dark ? "dusk" : "lilac", a, a == mc_machine(0) ? "accent.machine=1\n" : "", t->wallpaper, t->animations);
}

static void conf_log(const char *what, const char *txt)
{
    char one[256];
    int n = 0;
    for (const char *p = txt; *p && n < 250; p++) one[n++] = *p == '\n' ? ' ' : *p;
    while (n && one[n - 1] == ' ') n--;
    one[n] = 0;
    ui_mk("ui: theme %s \"%s\"", what, one);
}

void ui_theme_init(void)
{
    void *data;
    size_t len;
    int own = 0;                        /* machine-color: 1 when the file has an accent the account chose itself */
    if (!vfs_read_all("/etc/devios/ui.conf", &data, &len, 4096)) {
        char *s = data;
        int style = 1, has = 0, mach = 0;
        while (*s) {
            char *e = s;
            while (*e && *e != '\n') e++;
            char c = *e;
            *e = 0;
            if (!strncmp(s, "theme=", 6)) ui_cur_theme.dark = strcmp(s + 6, "lilac") != 0;
            else if (!strncmp(s, "accent=", 7)) { ui_cur_theme.accent = UI_HEX(hexval(s + 7) & 0xFFFFFF); has = 1; }
            else if (!strncmp(s, "accent.machine=", 15)) mach = s[15] == '1';
            else if (!strncmp(s, "wallpaper=", 10)) strlcpy(ui_cur_theme.wallpaper, s + 10, sizeof ui_cur_theme.wallpaper);
            else if (!strncmp(s, "animations=", 11)) ui_cur_theme.animations = s[11] != '0';
            else if (!strncmp(s, "style=", 6)) style = hexval(s + 6);
            *e = c;
            s = c ? e + 1 : e;
        }
        kmfree(data);
        if (style < 2) {                /* saved before the default became teal: once */
            has = 0;
            ui_cur_theme.wallpaper[0] = 0;
        }
        /* the teal of a file from before machine-color (style 2) was the default written out, not a choice */
        own = has && !mach && !(style < 3 && (ui_cur_theme.accent & 0xFFFFFF) == UI_PAL_TEAL);
        if (!own) ui_cur_theme.accent = UI_HEX(mc_machine(0));
        char txt[256];
        conf_text(txt, sizeof txt, &ui_cur_theme);
        conf_log("loaded", txt);
    } else ui_cur_theme.accent = UI_HEX(mc_machine(0));              /* no file yet: the computer's colour */
    const char *v = kcmdline_get("ui.theme");
    if (v) ui_cur_theme.dark = strcmp(v, "lilac") != 0;
    ui_anim_scale = (int)kcmdline_int("ui.anim_scale", 1);
    if (ui_anim_scale < 1) ui_anim_scale = 1;
    if (kcmdline_has("ui.noanim")) ui_cur_theme.animations = 0;
    palette();
}

/* a theme from elsewhere (the compositor's dv_session.theme): applied, not saved */
void ui_theme_apply(const struct ui_theme *t)
{
    struct ui_theme n = *t;
    n.accent |= 0xFF000000u;
    ui_cur_theme = n;
    palette();
    wm_theme_changed();
    taskbar_update();
    ui_mk("ui: theme applied %s accent=#%06X", n.dark ? "dusk" : "lilac", n.accent & 0xFFFFFF);
}

int ui_theme_set(const struct ui_theme *t)
{
    struct ui_theme n = *t;
    n.accent |= 0xFF000000u;
    if (strcmp(n.wallpaper, ui_cur_theme.wallpaper)) {
        int e = ui_wallpaper_apply(n.wallpaper);
        if (e) return e;
    }
    int bg_changed = n.dark != ui_cur_theme.dark;
    ui_cur_theme = n;
    palette();
#ifndef UI_KCORE
    if (bg_changed && !wm_wallpaper_is_image()) wm_wallpaper_gradient();
#else
    (void)bg_changed;                                /* the compositor draws the wallpaper */
#endif
    wm_theme_changed();
    taskbar_update();
    ui_mk("ui: theme set %s accent=#%06X", n.dark ? "dusk" : "lilac", n.accent & 0xFFFFFF);
    char txt[256];
    conf_text(txt, sizeof txt, &n);
    vfs_mkdir_p("/etc/devios", 0755);
    int e = vfs_write_all("/etc/devios/ui.conf", txt, strlen(txt));
    if (e) ui_mk("ui: theme not saved: %s", kstrerror(e));
    else {
        /* read it back, so the log shows what is on disk */
        void *data;
        size_t len;
        if (!vfs_read_all("/etc/devios/ui.conf", &data, &len, 4096)) { conf_log("saved", data); kmfree(data); }
    }
    return 0;
}

/* appearance: the picture that ships as the default ("Teal Horizon"): turned to the accent's hue when drawn */
int ui_wallpaper_is_builtin(const char *path)
{
    return !path || !*path || !strcmp(path, "/pictures/wallpaper.bmp");
}

#ifndef UI_BACKEND_WAYLAND
/* the wallpaper is dv-compositor's: it decodes the file and logs
 * "wp: bmp WxH path" (as "app dvcomp: wp: ...").  The kernel only checks that
 * the file is there, so Settings still gets an error for a missing one. */
int ui_wallpaper_apply(const char *path)
{
    const char *p = path && *path ? path : "/pictures/wallpaper.bmp";
    struct vfs_stat st;
    if (vfs_stat(p, &st) || !S_ISREG(st.mode)) {
        ui_mk("ui: wallpaper %s: %s", p, kstrerror(-ENOENT));
        if (path && *path) return -ENOENT;
    }
    devwm_wallpaper(p);
    return 0;
}
#else
int (*ui_wallpaper_make)(uint32_t accent, struct image *img, char *name, size_t cap);

int ui_wallpaper_apply(const char *path)
{
    struct image img;
    const char *p = path && *path ? path : "/pictures/wallpaper.bmp";
    char made[160];
    if (ui_wallpaper_is_builtin(p) && ui_wallpaper_make && !ui_wallpaper_make(ui_cur_theme.accent & 0xFFFFFF, &img, made, sizeof made)) {
        wm_set_wallpaper_img(&img);                  /* machine-color: the intro's horizon in the accent */
        ui_mk("wp: bmp %dx%d %s", img.w, img.h, made);
        image_free(&img);
        return 0;
    }
    int e = image_load(p, &img);
    if (e) {
        ui_mk("ui: wallpaper %s: %s", p, kstrerror(e));
        if (!path || !*path) { wm_wallpaper_gradient(); ui_mk("wp: procedural"); return 0; }
        return e;
    }
    if (ui_wallpaper_is_builtin(p)) {                /* appearance: the built-in picture in the accent's hue */
        int dh, k;
        ui_pal_shift(ui_cur_theme.accent & 0xFFFFFF, &dh, &k);
        if (dh || k < 256)
            for (int y = 0; y < img.h; y++) {
                uint32_t *row = img.px + (size_t)y * (size_t)img.stride;
                for (int x = 0; x < img.w; x++) row[x] = (row[x] & 0xFF000000u) | ui_pal_turn(row[x], dh, k);
            }
    }
    wm_set_wallpaper_img(&img);
    ui_mk("wp: bmp %dx%d %s", img.w, img.h, p);
    image_free(&img);
    return 0;
}
#endif

#ifndef UI_KCORE
int ui_wallpaper_list(char names[][128], int max)
{
    int n = 0;
    if (n < max) strlcpy(names[n++], "/pictures/wallpaper.bmp", 128);
    struct ui_dent *v;
    int k = ui_dir_read("/usr/share/wallpapers", &v);
    for (int i = 0; i < k && n < max; i++)
        if (!v[i].dir && ui_ext_is(v[i].name, ".bmp .png .jpg .jpeg")) ui_path_join(names[n++], 128, "/usr/share/wallpapers", v[i].name);
    if (k > 0) kmfree(v);
    return n;
}
#endif

/* ------------------------------------------------------------------ apps
 * the registry holds the core's own entries
 * (ui_app_register) and every app manifest in /usr/share/applications.  A
 * manifest with a built-in's id takes over its entry (same index, so
 * windows' app_tag and taskbar grouping hold) and keeps the built-in's
 * launch as the fallback while the manifest's program is not installed.
 * Entries are never removed (indices are window tags): a vanished manifest
 * makes its entry unlisted, or gives the built-in back. */
#define APP_MAX 64
static struct ui_app_rec apps[APP_MAX];
static int napps;

int ui_app_count(void) { return napps; }
const struct ui_app_rec *ui_app_get(int i) { return i >= 0 && i < napps ? &apps[i] : 0; }
struct ui_app_rec *ui_app_rec_mut(int i) { return i >= 0 && i < napps ? &apps[i] : 0; }
int ui_app_listed(const struct ui_app_rec *a) { return a && !a->nodisplay && !a->hidden && (a->app.launch || a->manifest); }

/* an app whose package the owner removed is neither listed nor
 * launched (kept by id, so it holds for an app registered later too) */
#define HID_MAX 32
static char hid_ids[HID_MAX][48];
static int nhid;
static int hid_find(const char *id)
{
    for (int i = 0; i < nhid; i++) if (!strcmp(hid_ids[i], id)) return i;
    return -1;
}

static int app_find(const char *id)
{
    for (int i = 0; i < napps; i++) if (apps[i].app.id && !strcmp(apps[i].app.id, id)) return i;
    return -1;
}
int ui_app_find(const char *id) { return id ? app_find(id) : -1; }

int ui_app_register_builtin(const struct ui_app *app, int fallback, int pinned)
{
    if (!app || !app->id) return -EINVAL;
    int i = app_find(app->id);
    if (i >= 0 && apps[i].manifest) { apps[i].builtin = *app; apps[i].app.launch = app->launch; return 0; }
    if (i >= 0 && !fallback) { apps[i].app = *app; apps[i].builtin_fallback = 0; return 0; }
    if (i >= 0) return 0;                  /* a real app with this id is already there */
    if (napps >= APP_MAX) return -ENOSPC;
    memset(&apps[napps], 0, sizeof apps[napps]);
    apps[napps].app = *app;
    apps[napps].builtin_fallback = fallback;
    apps[napps].pinned = pinned;
    apps[napps].hidden = hid_find(app->id) >= 0;
    napps++;
    taskbar_update();
    return 0;
}

int ui_app_set_hidden(const char *id, int hidden)
{
    if (!id || !*id) return -EINVAL;
    int h = hid_find(id), i = app_find(id);
    if (hidden && h < 0) {
        if (nhid >= HID_MAX) return -ENOSPC;
        strlcpy(hid_ids[nhid++], id, sizeof hid_ids[0]);
    } else if (!hidden && h >= 0) {
        memmove(hid_ids[h], hid_ids[h + 1], sizeof hid_ids[0] * (size_t)(nhid - h - 1));
        nhid--;
    }
    if (i >= 0 && apps[i].hidden != (hidden != 0)) {
        apps[i].hidden = hidden != 0;
        taskbar_update();
        ui_mk("ui: app %s %s", id, hidden ? "hidden (its package is not installed)" : "shown (its package is installed)");
    }
    return 0;
}

int ui_app_register(const struct ui_app *app)
{
    int i = app ? app_find(app->id) : -1;
    int pinned = i >= 0 ? apps[i].pinned : 0;
    if (app && (!strcmp(app->id, "terminal") || !strcmp(app->id, "browser") || !strcmp(app->id, "editor") ||
                !strcmp(app->id, "settings"))) pinned = 1;
    int e = ui_app_register_builtin(app, 0, pinned);
    if (!e) { i = app_find(app->id); if (i >= 0) apps[i].pinned = pinned; ui_mk("ui: app %s registered", app->id); }
    return e;
}

/* ---- icons: /usr/share/icons/devios/<size>/<name>.png, else UI_ICON_* by name */
static int icon_by_name(const char *n)
{
    static const char *const names[UI_ICON_COUNT] = {
        "", "terminal", "editor", "settings", "browser", "installer", "files", "folder", "file", "text",
        "image", "audio", "program", "network", "volume", "disk", "usb", "info", "warning", "error",
        "question", "lock", "back", "forward", "reload", "home" };
    for (int i = 1; i < UI_ICON_COUNT; i++) if (!strcmp(n, names[i])) return i;
    return UI_ICON_PROGRAM;
}

/* ---- the freedesktop way.  An icon name (Icon=, else the app id)
 * looked up in /usr/share/icons/devios/<n>/, hicolor's <n>x<n>/apps/ (the
 * nearest sizes to 16..48 that exist), /usr/share/pixmaps, and Firefox's own
 * browser/chrome/icons/default/default<n>.png; or Icon=/a/path.png.  PNG
 * (any format image.c decodes); SVG-only themes are not drawn.  Each name is
 * looked up once (found or not) until the next manifest scan. */
#ifdef UI_KCORE
/* the core decodes no pictures: a theme's icon is the drawing programs' to find */
static int theme_icon(const char *name) { (void)name; return 0; }
static void tic_reset(void) { }
#else
#define TIC_MAX 64
static struct { char name[64]; int icon; } tic[TIC_MAX];
static int ntic;
static void tic_reset(void) { for (int i = 0; i < ntic; i++) if (!tic[i].icon) tic[i--] = tic[--ntic]; }

/* kind 0: path as is; 1: devios/<n>/<name>.png; 2: hicolor/<n>x<n>/apps/<name>.png;
 * 3: pixmaps/<name>.png; 4: Firefox's default<n>.png */
static int tic_load(int kind, const char *name, int n, struct image *out)
{
    char path[192];
    switch (kind) {
    case 0: strlcpy(path, name, sizeof path); break;
    case 1: ksnprintf(path, sizeof path, "/usr/share/icons/devios/%d/%s.png", n, name); break;
    case 2: ksnprintf(path, sizeof path, "/usr/share/icons/hicolor/%dx%d/apps/%s.png", n, n, name); break;
    case 3: ksnprintf(path, sizeof path, "/usr/share/pixmaps/%s.png", name); break;
    default: ksnprintf(path, sizeof path, "/usr/lib/firefox/browser/chrome/icons/default/default%d.png", n); break;
    }
    if (image_load(path, out)) { memset(out, 0, sizeof *out); return -1; }
    if (out->w > 1024 || out->h > 1024 || out->w <= 0 || out->h <= 0) { image_free(out); return -1; }
    return 0;
}

static int theme_icon(const char *name)
{
    if (!name || !*name || strlen(name) >= sizeof tic[0].name || strstr(name, "..")) return 0;
    for (int i = 0; i < ntic; i++) if (!strcmp(tic[i].name, name)) return tic[i].icon;
    struct image im[4];
    const struct image *ip[4];
    int k = 0;
    memset(im, 0, sizeof im);
    if (name[0] == '/') {
        if (!tic_load(0, name, 0, &im[0])) k = 1;
    } else if (!strchr(name, '/')) {
        /* for each size drawn (16 24 32 48) the smallest theme size at least that big, so
         * every size scales down from the nearest picture (box filter, ui_icon_add) */
        static const int want[4] = { 16, 24, 32, 48 };
        static const int have[] = { 16, 22, 24, 32, 48, 64, 96, 128, 256 };
        enum { NH = sizeof have / sizeof have[0] };
        for (int kind = 1; kind <= 4 && !k; kind++) {
            if (kind == 3) { if (!tic_load(3, name, 0, &im[0])) k = 1; continue; }
            if (kind == 4 && strcmp(name, "firefox")) continue;          /* Firefox's own copies */
            signed char got[NH];                                         /* 0 not tried, 1 loaded, -1 missing */
            memset(got, 0, sizeof got);
            for (int w = 0; w < 4; w++)
                for (int h = 0; h < NH; h++) {
                    if (have[h] < want[w] || got[h] < 0) continue;
                    if (got[h] > 0) break;
                    if (k < 4 && !tic_load(kind, name, have[h], &im[k])) { got[h] = 1; k++; break; }
                    got[h] = -1;
                }
        }
    }
    for (int i = 0; i < k; i++) ip[i] = &im[i];
    int icon = k ? ui_icon_add(ip, k) : 0;
    for (int i = 0; i < k; i++) image_free(&im[i]);
    if (ntic < TIC_MAX && (icon || name[0] != '/')) { strlcpy(tic[ntic].name, name, sizeof tic[0].name); tic[ntic].icon = icon; ntic++; }
    if (icon) ui_mk("app: icon %s (%d sizes)", name, k);
    return icon;
}
#endif /* UI_KCORE */

/* StartupWMClass= per entry (index as apps[]): an app_id that matches it */
static char app_wmclass[APP_MAX][48];
/* the theme icon's name per entry (Icon=, else the app id) when it is not one of
 * ours: the core does not decode it, dv-shell looks it up (devshell.c's app records) */
static char app_iconname[APP_MAX][64];
const char *ui_app_icon_name(int i) { return i >= 0 && i < napps ? app_iconname[i] : ""; }
#ifndef UI_KCORE
int ui_app_theme_icon(const char *name) { return theme_icon(name); }
#endif

static int lc_eq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        char x = *a >= 'A' && *a <= 'Z' ? *a + 32 : *a, y = *b >= 'A' && *b <= 'Z' ? *b + 32 : *b;
        if (x != y) return 0;
    }
    return !*a && !*b;
}

int ui_app_icon_id(const char *app_id)
{
    if (!app_id || !*app_id) return 0;
    int i = app_find(app_id);
    for (int j = 0; i < 0 && j < napps; j++)
        if (app_wmclass[j][0] && lc_eq(app_wmclass[j], app_id)) i = j;
    for (int j = 0; i < 0 && j < napps; j++)
        if (apps[j].app.id && lc_eq(apps[j].app.id, app_id)) i = j;
    if (i >= 0 && apps[i].app.icon > 0 && apps[i].app.icon != UI_ICON_PROGRAM) return apps[i].app.icon;
    if (i >= 0 && apps[i].manifest) return 0;           /* a manifest whose icon was not found: looked up already */
    return theme_icon(app_id);
}

#ifndef UI_KCORE
void ui_app_icon(ui_gc *g, const struct ui_app_rec *a, int size, int x, int y)
{
    const struct image *img = size <= 24 && a->icon24.w ? &a->icon24 : a->icon48.w ? &a->icon48 : 0;
    if (img) { ui_image_scaled(g, x, y, size, size, img); return; }
    ui_icon(g, a->app.icon > 0 ? a->app.icon : UI_ICON_PROGRAM, size, x, y);
}
#endif

/* ---- MimeType= to extensions (ui_open_path matches files by extension) */
static const char *mime_exts(const char *m)
{
    static const char *const tab[][2] = {
        { "text/plain", ".txt .log .conf .ini" }, { "text/markdown", ".md" }, { "text/html", ".html .htm" },
        { "text/css", ".css" }, { "text/x-csrc", ".c" }, { "text/x-chdr", ".h" }, { "text/x-python", ".py" },
        { "application/json", ".json" }, { "application/x-shellscript", ".sh" }, { "application/pdf", ".pdf" },
        { "image/png", ".png" }, { "image/jpeg", ".jpg .jpeg" }, { "image/gif", ".gif" }, { "image/bmp", ".bmp" },
        { "audio/x-wav", ".wav" }, { "audio/wav", ".wav" }, { "video/x-matroska", ".mkv" }, { "video/mp4", ".mp4" } };
    for (size_t i = 0; i < sizeof tab / sizeof tab[0]; i++) if (!strcmp(m, tab[i][0])) return tab[i][1];
    return 0;
}

/* ---- the .desktop subset of contract 3.4 */
struct mf {
    char name[64], comment[128], exec[256], icon[64], cats[128], mime[256], exts[128], builtin[48], wmclass[48];
    int type_app, nodisplay, pinned, instance, restore, hidden;
};

static void mf_value(char *dst, size_t cap, const char *v)
{
    /* the contract's example carries "   # comment" after values: drop it */
    char tmp[512];
    strlcpy(tmp, v, sizeof tmp);
    for (char *p = tmp; *p; p++)
        if (*p == '#' && p > tmp && (p[-1] == ' ' || p[-1] == '\t')) { *p = 0; break; }
    size_t l = strlen(tmp);
    while (l && (tmp[l - 1] == ' ' || tmp[l - 1] == '\t' || tmp[l - 1] == '\r')) tmp[--l] = 0;
    strlcpy(dst, tmp, cap);
}

static int mf_bool(const char *v) { return !strcmp(v, "true") || !strcmp(v, "1"); }

static int mf_parse(const char *text, struct mf *m)
{
    memset(m, 0, sizeof *m);
    int group = 0;
    for (const char *s = text; *s; ) {
        const char *e = s;
        while (*e && *e != '\n') e++;
        char line[512];
        size_t l = (size_t)(e - s) < sizeof line - 1 ? (size_t)(e - s) : sizeof line - 1;
        memcpy(line, s, l);
        line[l] = 0;
        s = *e ? e + 1 : e;
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (!*p || *p == '#') continue;
        if (*p == '[') { group = !strncmp(p, "[Desktop Entry]", 15); continue; }
        if (!group) continue;
        char *eq = strchr(p, '=');
        if (!eq) continue;
        char *k = p, *ke = eq;
        while (ke > k && (ke[-1] == ' ' || ke[-1] == '\t')) ke--;
        *ke = 0;
        char *v = eq + 1;
        while (*v == ' ' || *v == '\t') v++;
        char val[512];
        mf_value(val, sizeof val, v);
        if (strchr(k, '[')) continue;                      /* Name[de]= ... */
        if (!strcmp(k, "Type")) m->type_app = !strcmp(val, "Application");
        else if (!strcmp(k, "Name")) strlcpy(m->name, val, sizeof m->name);
        else if (!strcmp(k, "Comment")) strlcpy(m->comment, val, sizeof m->comment);
        else if (!strcmp(k, "Exec")) strlcpy(m->exec, val, sizeof m->exec);
        else if (!strcmp(k, "Icon")) strlcpy(m->icon, val, sizeof m->icon);
        else if (!strcmp(k, "StartupWMClass")) strlcpy(m->wmclass, val, sizeof m->wmclass);
        else if (!strcmp(k, "Categories")) strlcpy(m->cats, val, sizeof m->cats);
        else if (!strcmp(k, "MimeType")) strlcpy(m->mime, val, sizeof m->mime);
        else if (!strcmp(k, "X-DeviOS-Extensions")) strlcpy(m->exts, val, sizeof m->exts);
        else if (!strcmp(k, "X-DeviOS-Instance"))
            m->instance = !strcmp(val, "single") ? SESS_INST_SINGLE : !strcmp(val, "multi") ? SESS_INST_MULTI : SESS_INST_WINDOW;
        else if (!strcmp(k, "X-DeviOS-Restore"))
            m->restore = !strcmp(val, "relaunch") ? SESS_RESTORE_RELAUNCH : !strcmp(val, "none") ? SESS_RESTORE_NONE : SESS_RESTORE_STATE;
        else if (!strcmp(k, "X-DeviOS-Pinned")) m->pinned = mf_bool(val);
        else if (!strcmp(k, "X-DeviOS-Builtin")) strlcpy(m->builtin, val, sizeof m->builtin);
        else if (!strcmp(k, "NoDisplay")) m->nodisplay = mf_bool(val);
        else if (!strcmp(k, "Hidden")) m->hidden = mf_bool(val);
    }
    return m->type_app && m->name[0] && m->exec[0] && !m->hidden ? 0 : -EINVAL;
}

/* the first category the Start menu knows, else the first one given */
static void mf_category(const char *cats, char *out, size_t cap)
{
    static const char *const known[] = { "System", "Accessories", "Internet", "Development", "Settings", "Multimedia" };
    out[0] = 0;
    for (const char *s = cats; *s; ) {
        const char *e = s;
        while (*e && *e != ';') e++;
        size_t l = (size_t)(e - s);
        for (size_t k = 0; k < sizeof known / sizeof known[0]; k++)
            if (strlen(known[k]) == l && !strncmp(s, known[k], l)) { strlcpy(out, known[k], cap); return; }
        if (!out[0] && l && l < cap) { memcpy(out, s, l); out[l] = 0; }
        s = *e ? e + 1 : e;
    }
    if (!out[0]) strlcpy(out, "Other", cap);
}

/* one allocation holding every string the entry points at */
static char *sb_put(char **cur, const char *s)
{
    char *r = *cur;
    size_t l = strlen(s) + 1;
    memcpy(r, s, l);
    *cur += l;
    return r;
}

static void mf_apply(struct ui_app_rec *a, const char *id, const struct mf *m)
{
    char cat[32], exts[256], schemes[128];
    mf_category(m->cats, cat, sizeof cat);
    exts[0] = schemes[0] = 0;
    strlcpy(exts, m->exts, sizeof exts);
    for (const char *s = m->mime; *s; ) {                       /* MimeType=a/b;x-scheme-handler/http; */
        const char *e = s;
        while (*e && *e != ';') e++;
        char one[96];
        size_t l = (size_t)(e - s) < sizeof one - 1 ? (size_t)(e - s) : sizeof one - 1;
        memcpy(one, s, l);
        one[l] = 0;
        if (!strncmp(one, "x-scheme-handler/", 17)) {
            if (schemes[0]) strlcat(schemes, " ", sizeof schemes);
            strlcat(schemes, one + 17, sizeof schemes);
        } else if (mime_exts(one)) {
            if (exts[0]) strlcat(exts, " ", sizeof exts);
            strlcat(exts, mime_exts(one), sizeof exts);
        }
        s = *e ? e + 1 : e;
    }
    size_t need = strlen(id) + strlen(m->name) + strlen(cat) + strlen(exts) + strlen(schemes) + strlen(m->exec) +
                  strlen(m->comment) + strlen(m->mime) + 8;
    char *buf = kmalloc(need), *cur = buf;
    if (!buf) return;
    if (!a->manifest && a->app.id) a->builtin = a->app;          /* a built-in it replaces */
    kmfree(a->strs);
#ifndef UI_KCORE
    image_free(&a->icon48);
    image_free(&a->icon24);
#endif
    a->strs = buf;
    a->app.id = sb_put(&cur, id);
    a->app.name = sb_put(&cur, m->name);
    a->app.category = sb_put(&cur, cat);
    a->app.exts = exts[0] ? sb_put(&cur, exts) : 0;
    a->app.schemes = schemes[0] ? sb_put(&cur, schemes) : 0;
    a->app.launch = a->builtin.launch;
    a->exec = sb_put(&cur, m->exec);
    /* Exec=builtin:<id> / X-DeviOS-Builtin=<id>: an app still compiled into the core (the manifests) */
    const char *bi = m->builtin[0] ? m->builtin : !strncmp(m->exec, "builtin:", 8) ? m->exec + 8 : 0;
    if (bi && strcmp(bi, id)) {
        int t = app_find(bi);
        if (t >= 0) a->app.launch = apps[t].manifest ? apps[t].builtin.launch : apps[t].app.launch;
    }
    a->comment = sb_put(&cur, m->comment);
    a->mime = sb_put(&cur, m->mime);
    a->app.icon = m->icon[0] ? icon_by_name(m->icon) : (a->builtin.icon > 0 ? a->builtin.icon : UI_ICON_PROGRAM);
    if (a->app.icon == UI_ICON_PROGRAM && (!m->icon[0] || strcmp(m->icon, "program"))) {
        /* not one of ours: the app's own (Icon=, else the id: firefox, org.telegram.desktop) */
        int ti = theme_icon(m->icon[0] ? m->icon : id);
        if (!ti && m->icon[0]) ti = theme_icon(id);
        if (ti) a->app.icon = ti;
    }
    {
        int ai = (int)(a - apps);
        if (ai >= 0 && ai < APP_MAX) strlcpy(app_wmclass[ai], m->wmclass, sizeof app_wmclass[0]);
        if (ai >= 0 && ai < APP_MAX)
            strlcpy(app_iconname[ai], a->app.icon == UI_ICON_PROGRAM && (!m->icon[0] || strcmp(m->icon, "program")) ?
                    (m->icon[0] ? m->icon : id) : "", sizeof app_iconname[0]);
    }
#ifndef UI_KCORE
    if (m->icon[0] && !strchr(m->icon, '/')) {
        char path[160];
        ksnprintf(path, sizeof path, "/usr/share/icons/devios/48/%s.png", m->icon);
        if (image_load(path, &a->icon48)) memset(&a->icon48, 0, sizeof a->icon48);
        ksnprintf(path, sizeof path, "/usr/share/icons/devios/24/%s.png", m->icon);
        if (image_load(path, &a->icon24)) memset(&a->icon24, 0, sizeof a->icon24);
    } else if (m->icon[0] == '/') {
        if (image_load(m->icon, &a->icon48)) memset(&a->icon48, 0, sizeof a->icon48);
    }
#endif
    a->manifest = 1;
    a->nodisplay = m->nodisplay;
    a->start_pinned = m->pinned;
    a->instance = m->instance;
    a->restore = m->restore;
    a->builtin_fallback = 0;
    a->seen = 1;
}

int ui_app_scan_manifests(void)
{
    struct ui_dent *v;
    int changed = 0, n = 0;
    for (int i = 0; i < napps; i++) apps[i].seen = 0;
    tic_reset();                                    /* look again for icons not found */
    int k = ui_dir_read("/usr/share/applications", &v);
    for (int i = 0; i < k; i++) {
        size_t l = strlen(v[i].name);
        if (v[i].dir || l <= 8 || strcmp(v[i].name + l - 8, ".desktop")) continue;
        char id[64], path[160];
        if (l - 8 >= sizeof id) continue;
        memcpy(id, v[i].name, l - 8);
        id[l - 8] = 0;
        ui_path_join(path, sizeof path, "/usr/share/applications", v[i].name);
        void *data;
        size_t len;
        if (vfs_read_all(path, &data, &len, 64 * 1024)) continue;
        struct mf *m = kmalloc(sizeof *m);
        int e = m ? mf_parse(data, m) : -ENOMEM;
        kmfree(data);
        if (e) { ui_mk("app: manifest %s ignored (%s)", v[i].name, e == -EINVAL ? "not an application" : kstrerror(e)); kmfree(m); continue; }
        int j = app_find(id);
        if (j < 0) {
            if (napps >= APP_MAX) { kmfree(m); continue; }
            j = napps++;
            memset(&apps[j], 0, sizeof apps[j]);
        }
        struct ui_app_rec *a = &apps[j];
        int was = a->manifest && !a->nodisplay && a->exec && !strcmp(a->exec, m->exec) && !strcmp(a->app.name, m->name);
        mf_apply(a, id, m);
        if (!was) {                             /* sweep3: a new or changed one; every rescan logged all of them (46 times a night) */
            changed = 1;
            ui_mk("app: manifest %s \"%s\" exec %s%s", id, a->app.name, a->exec, a->builtin.launch ? " (replaces the built-in)" : "");
        }
        n++;
        kmfree(m);
    }
    if (k > 0) kmfree(v);
    for (int i = 0; i < napps; i++) {
        struct ui_app_rec *a = &apps[i];
        if (!a->manifest || a->seen) continue;
        changed = 1;
        ui_mk("app: manifest %s gone", a->app.id);
        app_iconname[i][0] = 0;
        if (a->builtin.launch) {                                  /* the built-in comes back */
            char *strs = a->strs;
            a->app = a->builtin;
            a->manifest = 0;
            a->strs = 0;
            a->exec = a->comment = a->mime = 0;
#ifndef UI_KCORE
            image_free(&a->icon48);
            image_free(&a->icon24);
#endif
            kmfree(strs);                                         /* app.* now point at the built-in's */
        } else {
            a->nodisplay = 1;                                     /* unlisted; the index stays a window tag */
            a->app.launch = 0;
            a->exec = 0;                                          /* not a program any more */
            a->app.exts = a->app.schemes = 0;
        }
    }
    ui_mk("app: %d manifests, %d apps", n, napps);
    if (changed) taskbar_update();
    return changed;
}

#ifdef UI_KCORE
static char ro[VFS_PATH_MAX + 16];       /* desktop.ko has no variable inside a function (desk_mod.c) */
#endif
int ui_app_launch(const char *id, const char *arg)
{
    if (id && !strcmp(id, "textview")) {
        /* the Text Viewer is part of the Editor now; "textview" opens the file read-only
         * there ("--read-only=FILE", editor.c's editor_launch and dv-editor) */
#ifndef UI_KCORE
        static char ro[VFS_PATH_MAX + 16];
#endif
        if (arg && *arg) { ksnprintf(ro, sizeof ro, "--read-only=%s", arg); arg = ro; }
        id = "editor";
    }
    ui_mk("ui: launch %s %s", id ? id : "", arg ? arg : "");
    int i = id ? app_find(id) : -1;
#ifdef UI_BACKEND_WAYLAND
    /* ring 3: apps that are not in this program start through the session */
    if (i < 0 || !apps[i].app.launch) return ui_backend_launch(id, arg);
#else
    if (i >= 0 && !apps[i].hidden && session_is_program(id)) {                       /* a manifest's program */
        int e = session_launch(id, arg);
        if (e && e != -EALREADY && apps[i].app.launch) e = 0, apps[i].app.launch(arg);   /* the built-in fallback */
        return e == -EALREADY ? 0 : e;
    }
#endif
    if (i < 0 || !apps[i].app.launch || apps[i].hidden) {
        char b[96];
        ksnprintf(b, sizeof b, "\"%s\" is not installed on this system.", id ? id : "?");
        ui_notify("Can't open the app", b, UI_ICON_WARNING);
        return -ENOENT;
    }
    if (sound_ready()) sound_play_event(SOUND_EV_OPEN);
    int prev = ui_launching_app;
    ui_launching_app = i + 1;
    apps[i].app.launch(arg);
    ui_launching_app = prev;
    return 0;
}

#ifdef UI_BACKEND_WAYLAND
static int app_usable(int i) { return !apps[i].hidden && apps[i].app.launch; }
#else
static int app_usable(int i) { return !apps[i].hidden && (apps[i].app.launch || session_is_program(apps[i].app.id)); }
#endif

#ifdef UI_BACKEND_WAYLAND
/* the web browser of the account on the screen (docs/accounts.md browser=; user/login/simple.c's sd_browser, which the toolkit does
 * not link): its desktop.conf browser= list (Settings > Programs > Default browser), then Chrome ("chrome": any app whose id has
 * chrome in it), Firefox, DeviOS's own Browser; the first whose desktop entry is installed.  /run/devios/account is "UID NAME HOME
 * ..."; without it the implicit account's home.  0: none is installed */
static int web_there(const char *one, char *id, size_t cap)
{
    struct vfs_stat st;
    char f[128];
    ksnprintf(f, sizeof f, "/usr/share/applications/%s.desktop", one);
    if (!vfs_stat(f, &st)) { strlcpy(id, one, cap); return 1; }
    if (strcmp(one, "chrome")) return 0;
    struct ui_dent *v;
    int k = ui_dir_read("/usr/share/applications", &v), got = 0;
    for (int i = 0; i < k && !got; i++) {
        size_t l = strlen(v[i].name);
        if (v[i].dir || l <= 8 || l - 8 >= cap || strcmp(v[i].name + l - 8, ".desktop") || !strstr(v[i].name, "chrome")) continue;
        memcpy(id, v[i].name, l - 8);
        id[l - 8] = 0;
        got = 1;
    }
    if (k > 0) kmfree(v);
    return got;
}
static int web_browser(char *id, size_t cap)
{
    char home[128] = "/home/user", f[192], list[160] = "";
    void *d = 0;
    size_t n = 0;
    if (!vfs_read_all("/run/devios/account", &d, &n, 512) && d) {
        const char *s = d;
        size_t k = 0;
        for (int i = 0; i < 2 && *s; i++) { while (*s && *s != ' ') s++; while (*s == ' ') s++; }
        while (*s && *s != ' ' && *s != '\n' && k < sizeof home - 1) f[k++] = *s++;
        f[k] = 0;
        if (f[0] == '/') strlcpy(home, f, sizeof home);
        kmfree(d);
        d = 0;
    }
    ksnprintf(f, sizeof f, "%s/.config/devios/desktop.conf", home);
    if (!vfs_read_all(f, &d, &n, 16384) && d) {
        for (const char *l = d; *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : l + strlen(l)) {
            size_t k = 0;
            while (*l == ' ' || *l == '\t') l++;
            if (strncmp(l, "browser=", 8)) continue;
            for (const char *v = l + 8; *v && *v != '\n' && *v != '\r' && *v != '#' && k < 100; v++) list[k++] = *v;
            list[k] = 0;
        }
        kmfree(d);
    }
    strlcat(list, list[0] ? ",chrome,firefox,browser" : "chrome,firefox,browser", sizeof list);
    for (char *s = list, *e; *s; s = *e ? e + 1 : e) {
        char one[48];
        for (e = s; *e && *e != ','; e++) { }
        size_t l = (size_t)(e - s);
        while (l && (s[l - 1] == ' ' || s[l - 1] == '\t')) l--;
        while (l && (*s == ' ' || *s == '\t')) s++, l--;
        if (!l || l >= sizeof one) continue;
        memcpy(one, s, l);
        one[l] = 0;
        if (!strchr(one, '/') && web_there(one, id, cap)) return 1;
    }
    return 0;
}

/* /etc/devios/openwith.conf, ".txt=editor" lines (Settings > Programs): the app the user chose for this
 * kind of file; 0 when there is none or it is not installed. */
static int open_with(const char *path, char *id, size_t cap)
{
    const char *b = strrchr(path, '/'), *dot = strrchr(b ? b : path, '.');
    void *d = 0;
    size_t n = 0;
    int got = 0;
    if (!dot) return 0;
    if (!vfs_read_all("/etc/devios/openwith.conf", &d, &n, 16384) && d) {
        size_t dl = strlen(dot);
        for (const char *l = d; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : 0) {
            size_t k = 0;
            if (strncasecmp(l, dot, dl) || l[dl] != '=') continue;
            for (const char *s = l + dl + 1; *s && *s != '\n' && *s != '\r' && k < cap - 1; s++) id[k++] = *s;
            id[k] = 0;
            got = k > 0 && !strchr(id, '/');
        }
        kmfree(d);
    }
    if (got ? !strcmp(id, "web-browser") : (!strcasecmp(dot, ".html") || !strcasecmp(dot, ".htm"))) return web_browser(id, cap);
    if (got) {
        struct vfs_stat st;
        char f[128];
        ksnprintf(f, sizeof f, "/usr/share/applications/%s.desktop", id);
        got = !vfs_stat(f, &st);
    }
    return got;
}
#endif

int ui_open_path(const char *path)
{
    struct vfs_stat st;
    if (!path) return -EINVAL;
    if (!vfs_stat(path, &st) && S_ISDIR(st.mode)) return ui_app_launch("files", path);
    int pick = -1;
#ifdef UI_BACKEND_WAYLAND
    char id[64];
    if (open_with(path, id, sizeof id)) return ui_backend_launch(id, path);
#endif
    for (int pass = 0; pass < 2 && pick < 0; pass++)
        for (int i = 0; i < napps; i++) {
            if (apps[i].builtin_fallback != pass || !apps[i].app.exts || !app_usable(i)) continue;
            if (ui_ext_is(path, apps[i].app.exts)) { pick = i; break; }
        }
    if (pick < 0) pick = app_find("editor");                /* the rest: the Editor (it was the Text Viewer) */
#ifdef UI_BACKEND_WAYLAND
    if (pick < 0) return ui_backend_launch("", path);       /* the session picks the app */
#endif
    if (pick < 0) return -ENOENT;
    return ui_app_launch(apps[pick].app.id, path);
}

int ui_open_url(const char *url)
{
    if (!url) return -EINVAL;
    const char *c = strchr(url, ':');
    if (!c) return -EINVAL;
#ifdef UI_BACKEND_WAYLAND
    if (!strncasecmp(url, "https://", 8) || !strncasecmp(url, "http://", 7)) {     /* web pages: the account's browser (web_browser) */
        char id[48];
        if (web_browser(id, sizeof id)) return ui_backend_launch(id, url);
    }
#endif
    size_t l = (size_t)(c - url);
    for (int i = 0; i < napps; i++) {
        const char *s = apps[i].app.schemes;
        if (!s || !app_usable(i)) continue;
        while (*s) {
            while (*s == ' ') s++;
            const char *e = s;
            while (*e && *e != ' ') e++;
            if ((size_t)(e - s) == l && !strncasecmp(s, url, l)) return ui_app_launch(apps[i].app.id, url);
            s = e;
        }
    }
    if (!strncmp(url, "file:", 5)) return ui_open_path(url + 5 + (url[5] == '/' && url[6] == '/' ? 2 : 0));
    return -ENOENT;
}

/* ------------------------------------------------------------------ self-tests
 * uiperf measured the kernel's compositor; dv-compositor's frame
 * times are in `wl stats` (WMQ_STATS). */
void ui_selftests_register(void) { }
