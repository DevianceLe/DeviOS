/* kui.c -- the little of ui.h the kernel still has (in desktop.ko).
 *
 * The window toolkit (ui_gfx, ui_widgets, ui_menu, ui_dialog), the picture
 * decoders and the font pack left the kernel: the ring-3 programs build them
 * from the same sources (lib/ui with -DUI_BACKEND_WAYLAND).  The kernel
 * keeps the app registry and the theme (ui_app.c as UI_KCORE), the rescue
 * screen (rescue.c, plain pixels in the built-in face), and this file:
 *
 *  - ui_notify: a notification goes to dv-shell (/dev/shell); with no
 *    desktop to show it, it is dropped ("notify: dropped ..."; the log never has its words);
 *  - ui_mk and the path helpers the registry uses (ui_dir_read, ui_path_join,
 *    ui_ext_is: copies of ui_dialog.c's), ui_rect_isect/hit.
 *  (the no-op drawing calls for update_progress.c's toast and
 *  devupd.c's tray icon went with them: both dead.) */
#include "ui_priv.h"
#include "devshell.h"
#include "devwm.h"

int ui_anim_scale = 1;           /* ui.anim_scale (ui_theme_init) */
int ui_launching_app;            /* app index + 1 while its launch runs (ui_app.c) */

void ui_mk(const char *fmt, ...)
{
    char b[UI_MKR_MAX + 2];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvsnprintf(b, sizeof b - 1, fmt, ap);
    __builtin_va_end(ap);
    klog(KLOG_INFO, "%s", b);
}

/* ------------------------------------------------------------------ notifications */
void ui_notify(const char *title, const char *body, int icon)
{
    if (devshell_notify(title, body, icon)) {     /* a version-2 dv-shell shows it */
        ui_mk("ui: notify (%u characters)", (unsigned)strlen(title ? title : ""));     /* no words: any program's come through here */
        if (sound_ready()) sound_play_event(SOUND_EV_NOTIFY);
        return;
    }
    klog(KLOG_NOTICE, "notify: dropped (no desktop), %u characters", (unsigned)strlen(title ? title : ""));     /* not its words: a network's name, a message */
}

/* ------------------------------------------------------------------ the theme went to the compositor */
void wm_theme_changed(void) { devwm_theme(); }    /* dv-compositor and, through it, dv-shell */

/* ------------------------------------------------------------------ rectangles and paths */
int ui_rect_isect(struct ui_rect *o, const struct ui_rect *a, const struct ui_rect *b)
{
    int x0 = a->x > b->x ? a->x : b->x, y0 = a->y > b->y ? a->y : b->y;
    int x1 = a->x + a->w < b->x + b->w ? a->x + a->w : b->x + b->w;
    int y1 = a->y + a->h < b->y + b->h ? a->y + a->h : b->y + b->h;
    o->x = x0; o->y = y0; o->w = x1 - x0; o->h = y1 - y0;
    if (o->w <= 0 || o->h <= 0) { o->w = o->h = 0; return 0; }
    return 1;
}

int ui_rect_hit(const struct ui_rect *r, int x, int y)
{
    return x >= r->x && y >= r->y && x < r->x + r->w && y < r->y + r->h;
}

void ui_path_join(char *out, size_t cap, const char *dir, const char *name)
{
    size_t l = strlen(dir);
    ksnprintf(out, cap, "%s%s%s", dir, l && dir[l - 1] == '/' ? "" : "/", name);
}

int ui_ext_is(const char *path, const char *exts)
{
    const char *dot = strrchr(path, '.');
    if (!dot || strchr(dot, '/')) return 0;
    size_t l = strlen(dot);
    for (const char *p = exts; *p; ) {
        while (*p == ' ') p++;
        const char *e = p;
        while (*e && *e != ' ') e++;
        if ((size_t)(e - p) == l && !strncasecmp(p, dot, l)) return 1;
        p = e;
    }
    return 0;
}

static int dent_cmp(const void *a, const void *b)
{
    const struct ui_dent *x = a, *y = b;
    if (x->dir != y->dir) return y->dir - x->dir;
    return strcasecmp(x->name, y->name);
}

int ui_dir_read(const char *path, struct ui_dent **out)
{
    int err = 0;
    *out = 0;
    vfs_file *d = vfs_open(path, O_RDONLY | O_DIRECTORY, 0, &err);
    if (!d) return err ? err : -ENOENT;
    int n = 0, cap = 0;
    struct ui_dent *v = 0;
    struct vfs_dirent de;
    while (vfs_readdir(d, &de) > 0) {
        if (!strcmp(de.name, ".") || !strcmp(de.name, "..")) continue;
        if (n == cap) {
            int nc = cap ? cap * 2 : 32;
            struct ui_dent *nv = kmalloc(sizeof *nv * (size_t)nc);
            if (!nv) break;
            if (v) { memcpy(nv, v, sizeof *nv * (size_t)n); kmfree(v); }
            v = nv;
            cap = nc;
        }
        strlcpy(v[n].name, de.name, sizeof v[n].name);
        v[n].dir = de.type == VFS_DT_DIR;
        v[n].size = 0;
        if (de.type == VFS_DT_UNKNOWN || de.type == VFS_DT_LNK) {
            char p[VFS_PATH_MAX];
            struct vfs_stat st;
            ui_path_join(p, sizeof p, path, de.name);
            if (!vfs_stat(p, &st)) v[n].dir = S_ISDIR(st.mode);
        }
        n++;
    }
    vfs_close(d);
    if (n > 1) kqsort(v, (size_t)n, sizeof *v, dent_cmp);
    *out = v;
    return n;
}

/* ------------------------------------------------------------------ the apps' start-up (was term.c's kernel half)
 * The "terminal" entry keeps its built-in: its icon for the manifest (dv-term), and when dv-term
 * is not installed, the rescue screen's shell.  apps.autostart=a,b opens apps once the desktop runs;
 * apps_open_path is devctl.c's open-by-file. */
#include "kdisp.h"
#include "handover.h"

static void term_builtin(const char *arg)
{
    (void)arg;
    if (!rescue_shown()) kdisp_rescue_key();
}
static const struct ui_app app_terminal = {
    .id = "terminal", .name = "Terminal", .category = "System", .icon = UI_ICON_TERMINAL,
    .launch = term_builtin };

static uint64_t autostart_at;    /* the next look at apps.autostart=; 0: no more */
static int autostart_looks;
void apps_tick(uint64_t now)
{
    char list[96];
    if (!autostart_at || now < autostart_at) return;
    autostart_at = 0;
    const char *as = kcmdline_get("apps.autostart");
    if (handover_active()) return;      /* after a core swap the session comes back instead */
    if (!as) {
        /* /etc/devios/cmdline is read when the desktop comes up, after apps_start: look again for 20 s */
        if (++autostart_looks < 40) autostart_at = now + 500;
        return;
    }
    strlcpy(list, as, sizeof list);
    for (char *s = list, *e; s && *s; s = e) {
        e = strchr(s, ',');
        if (e) *e++ = 0;
        if (*s) ui_app_launch(s, 0);
    }
}

int apps_open_path(const char *path)
{
    struct vfs_stat st;
    if (vfs_stat(path, &st) == 0 && S_ISDIR(st.mode)) return ui_open_path(path);
    const char *dot = strrchr(path, '.');
    static const char *const text_ext[] = { ".txt", ".c", ".h", ".md", ".sh", ".conf", ".asm", ".py", ".html", ".css",
                                            ".json", ".cfg", ".ini", ".log", 0 };
    if (!dot || strchr(dot, '/')) return ui_app_launch("editor", path);
    for (int i = 0; text_ext[i]; i++) if (!strcasecmp(dot, text_ext[i])) return ui_app_launch("editor", path);
    return ui_open_path(path);
}

void apps_start(void)
{
    ui_app_register(&app_terminal);
    autostart_at = clock_ms() + 1500;
}
