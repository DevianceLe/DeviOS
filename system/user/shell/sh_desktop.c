/* sh_desktop.c -- dv-shell's desktop : a screen-sized layer under
 * every window (LK_DESKTOP) with the theme's wallpaper (until stage 3 the
 * kernel still decodes it, so the shell asks for a copy: a 6 MB file read
 * from ring 3 took 6 s), a column of icons for the
 * everyday apps (a click selects, a double click opens), and the desktop menu
 * on a right click.  The kernel lays its corner text (build and stats) over
 * it, as over its own wallpaper.
 * Markers: "desktop: up WxH (wallpaper|gradient)", "desktop: icon \"Name\"
 * x,y,w,h", "desktop: open \"id\"". */
#include "sh.h"

struct ui_layer *desk_layer;
static uint32_t *wp;                   /* the wallpaper alone, w x h */
static int wp_image, wp_got;
static int dw, dh;

#define DI_MAX 7
#define DI_W   96
#define DI_H   92
static const char *const di_ids[DI_MAX] = { "files", "terminal", "browser", "editor", "settings", "update", "doom" };
struct dicon { int app; struct ui_rect r; };
static struct dicon dis[DI_MAX];
static int ndis, di_sel = -1;

static void layout(void)
{
    ndis = 0;
    int y = 24;
    for (int k = 0; k < DI_MAX; k++) {
        int app = -1;
        for (int i = 0; i < sh_napps; i++)
            if (!strcmp(sh_apps[i].id, di_ids[k]) && sh_app_listed(&sh_apps[i])) { app = i; break; }
        if (app < 0) continue;
        dis[ndis].app = app;
        dis[ndis].r = (struct ui_rect){ 20, y, DI_W, DI_H };
        ndis++;
        y += DI_H + 8;
    }
}

void desk_repaint(void)
{
    if (!desk_layer || !wp) return;
    layout();
    memcpy(desk_layer->px, wp, (size_t)dw * (size_t)dh * 4);
    ui_gc g;
    wm_layer_gc(desk_layer, &g);
    const struct font *f = ui_font(UI_FONT_SMALL);
    for (int i = 0; i < ndis; i++) {
        const struct sh_app *a = &sh_apps[dis[i].app];
        struct ui_rect r = dis[i].r;
        if (i == di_sel) {
            ui_fill_round(&g, r.x, r.y, r.w, r.h, 10, UI_ARGB(70, 0xE6, 0xFA, 0xF9));
            ui_frame_round(&g, r.x, r.y, r.w, r.h, 10, 1, UI_ARGB(120, 0xE6, 0xFA, 0xF9));
        }
        sh_app_icon(&g, a, 48, r.x + (r.w - 48) / 2, r.y + 8);
        struct ui_rect tb = { r.x + 4, r.y + 62, r.w - 8, f->line_h }, sb = tb;
        sb.x += 1; sb.y += 1;
        ui_text_box(&g, f, sb, a->name, UI_ARGB(200, 0, 0, 0), UI_ALIGN_CENTER | UI_TEXT_ELLIPSIS);
        ui_text_box(&g, f, tb, a->name, UI_HEX(0xFFFFFF), UI_ALIGN_CENTER | UI_TEXT_ELLIPSIS);
    }
    wm_layer_damage(desk_layer);
}

static void log_icons(void)
{
    for (int i = 0; i < ndis; i++)
        ui_mk("desktop: icon \"%s\" %d,%d,%d,%d", sh_apps[dis[i].app].name, dis[i].r.x, dis[i].r.y, dis[i].r.w, dis[i].r.h);
}

/* the toolkit's ui_wallpaper_apply lands here (wm.c's, into our buffer) */
int wm_set_wallpaper_img(const struct image *img)
{
    if (!img || !img->px || img->w <= 0 || img->h <= 0 || !wp) return -EINVAL;
    int64_t sx = ((int64_t)img->w << 16) / dw, sy = ((int64_t)img->h << 16) / dh;
    int64_t s = sx < sy ? sx : sy;
    int64_t ox = (((int64_t)img->w << 16) - s * dw) / 2, oy = (((int64_t)img->h << 16) - s * dh) / 2;
    ui_gc g;
    gfx_gc_init(&g, wp, dw, dw, dh, 0);
    if (s == 65536 && !ox && !oy) {
        for (int y = 0; y < dh; y++)
            for (int x = 0; x < dw; x++) wp[(size_t)y * (size_t)dw + (size_t)x] = img->px[(size_t)y * (size_t)img->stride + (size_t)x] & 0xFFFFFF;
    } else {
        int iw = (int)(((int64_t)img->w << 16) / s), ih = (int)(((int64_t)img->h << 16) / s);
        ui_image_scaled(&g, -(int)(ox / s), -(int)(oy / s), iw, ih, img);
    }
    wp_image = 1;
    desk_repaint();
    return 0;
}

int wm_wallpaper_is_image(void) { return wp_image; }

void wm_wallpaper_gradient(void)
{
    if (!wp) return;
    ui_gc g;
    gfx_gc_init(&g, wp, dw, dw, dh, 0);
    if (ui_cur_theme.dark) ui_gradient(&g, 0, 0, dw, dh, UI_HEX(0x0C2624), UI_HEX(0x10423F));
    else ui_gradient(&g, 0, 0, dw, dh, UI_HEX(0xE0F5F4), UI_HEX(0xB6E6E3));
    wp_image = 0;
    desk_repaint();
}

void desk_init(void)
{
    dw = sh_scr_w;
    dh = sh_scr_h;
    wp = kmalloc((size_t)dw * (size_t)dh * 4);
    desk_layer = wp ? wm_layer_new(LK_DESKTOP, 0, 0, dw, dh, 0) : 0;
    if (!desk_layer) { klog(KLOG_ERR, "dv-shell: no desktop layer"); return; }
    desk_layer->visible = 1;
    wm_wallpaper_gradient();                         /* at once; the picture follows (desk_wallpaper) */
    log_icons();
}

void desk_wallpaper(void)
{
    if (desk_layer) sh_simple(SHQ_WALLPAPER, sh_layer_id(desk_layer));
}

/* the kernel copied its wallpaper into our layer: keep it, draw the icons over it */
void desk_wallpaper_done(int is_image)
{
    if (!desk_layer || !wp) return;
    memcpy(wp, desk_layer->px, (size_t)dw * (size_t)dh * 4);
    int first = !wp_got;
    wp_got = 1;
    wp_image = is_image;
    desk_repaint();
    if (first) ui_mk("desktop: up %dx%d (%s)", dw, dh, wp_image ? "wallpaper" : "gradient");
}

void desk_theme(const struct ui_theme *old)
{
    if (!desk_layer) return;
    if (strcmp(old->wallpaper, ui_cur_theme.wallpaper) || old->dark != ui_cur_theme.dark) desk_wallpaper();
    else desk_repaint();
}

/* the kernel's desktop menu (wm.c), now the shell's */
static void menu_cb(void *arg, int command, int index)
{
    (void)arg; (void)index;
    switch (command) {
    case 1: sh_launch("files", 0); break;
    case 2: sh_simple(SHQ_DARK, ui_cur_theme.dark ? 0 : 1); break;
    case 3: sh_launch("about", 0); break;
    case 4: sh_launch("gallery", 0); break;
    }
}

static void desk_menu(int x, int y)
{
    static struct ui_menu_item items[5];
    struct vfs_stat st;
    int n = 2;
    items[0] = (struct ui_menu_item){ "Open Files", 1, 0, 0, 0, 0, 0 };
    items[1] = (struct ui_menu_item){ ui_cur_theme.dark ? "Light theme" : "Dark theme", 2, 0, 0, 0, 0, 0 };
    if (!vfs_stat("/usr/bin/dv-gallery", &st)) items[n++] = (struct ui_menu_item){ "Widget gallery", 4, 0, 0, 0, 0, 0 };
    items[n++] = (struct ui_menu_item){ 0, 0, 0, 0, 0, 0, 0 };
    items[n++] = (struct ui_menu_item){ "About DeviOS", 3, 0, 0, 0, 0, 0 };
    sh_menu_popup(x, y, items, n, "Desktop", menu_cb, 0, 200);
}

void desk_mouse(const struct input_event *ev, int x, int y, int clicks)
{
    uint8_t down = ev->mouse.changed & ev->mouse.buttons;
    if (!down) return;
    if (down & INPUT_BTN_RIGHT) { desk_menu(x, y); return; }
    if (!(down & INPUT_BTN_LEFT)) return;
    int h = -1;
    for (int i = 0; i < ndis; i++) if (ui_rect_hit(&dis[i].r, x, y)) h = i;
    if (h != di_sel) { di_sel = h; desk_repaint(); }
    if (h >= 0 && clicks >= 2) {
        ui_mk("desktop: open \"%s\"", sh_apps[dis[h].app].id);
        sh_launch(sh_apps[dis[h].app].id, 0);
    }
}
