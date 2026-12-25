/* rec_stub.c -- what the toolkit's and the updater's code call
 * that Recovery has no use for: windows, wallpapers, pictures, notifications. */
#include "klib.h"
#include "debug.h"
#include "image.h"
#include "ui_priv.h"

int ui_anim_scale = 1, ui_launching_app;

int  image_load(const char *path, struct image *out) { (void)path; (void)out; return -ENOSYS; }
void image_free(struct image *im) { (void)im; }
int  image_scale(const struct image *src, int w, int h, struct image *out) { (void)src; (void)w; (void)h; (void)out; return -ENOSYS; }
int  wm_set_wallpaper_img(const struct image *img) { (void)img; return -ENOSYS; }
void wm_wallpaper_gradient(void) { }
int  wm_wallpaper_is_image(void) { return 0; }
void wm_theme_changed(void) { }
void taskbar_update(void) { }
void update_app_refresh(void) { }
int  ui_backend_launch(const char *id, const char *arg) { (void)id; (void)arg; return -ENOSYS; }
void ui_notify(const char *title, const char *body, int icon) { (void)icon; klog(KLOG_INFO, "recovery: %s: %s", title, body); }
void ui_path_join(char *out, size_t cap, const char *dir, const char *name) { ksnprintf(out, cap, "%s/%s", dir, name); }
int  ui_ext_is(const char *path, const char *exts) { (void)path; (void)exts; return 0; }
int  ui_dir_read(const char *path, struct ui_dent **out) { (void)path; *out = 0; return -ENOSYS; }

void ui_mk(const char *fmt, ...)
{
    char b[300];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvsnprintf(b, sizeof b, fmt, ap);
    __builtin_va_end(ap);
    klog(KLOG_DEBUG, "%s", b);
}
