/* sh_desktop.c -- dv-shell's desktop : a screen-sized layer under
 * every window (LK_DESKTOP) with the theme's wallpaper (until stage 3 the
 * kernel still decodes it, so the shell asks for a copy: a 6 MB file read
 * from ring 3 took 6 s), a column of icons for the
 * everyday apps (a click selects, a double click opens), and the desktop menu
 * on a right click.  The kernel lays its corner text (build and stats) over
 * it, as over its own wallpaper.  An account with the Simple desktop has Home here instead (sh_home.c); an account
 * with icon= lines in its desktop.conf has those icons in the place of the six (pictures: sh_icons.c).
 * Markers: "desktop: up WxH (wallpaper|gradient)", "desktop: icon \"Name\"
 * x,y,w,h", "desktop: open \"id\"". */
#include "sh.h"

struct ui_layer *desk_layer;
static uint32_t *wp;                   /* the wallpaper alone, w x h (the layer's real size: screen pixels) */
static int wp_image, wp_got;
static uint64_t wp_asked;               /* desk_wallpaper: when the compositor was last asked for the picture */
static int wp_asking, wp_dirty;         /* an answer is on its way; drawn into the layer meanwhile (after 1.5 s without one) */
static int dw, dh;

#define DI_MAX 7
#define DI_W   96
#define DI_H   92
static const char *const di_ids[DI_MAX] = { "files", "terminal", "browser", "editor", "settings", "update", "doom" };   /* doom: the browser edition's add-on */
struct dicon { int app, k; struct ui_rect r; };   /* k: the account's icon (sh_sd.ic), -1 one of the six */
static struct dicon dis[SD_ICONS > DI_MAX ? SD_ICONS : DI_MAX];
static int ndis, di_sel = -1;

static void place(int app, int k, int *x, int *y)
{
    if (ndis && *y + DI_H > sh_work_h - 8) { *x += DI_W + 8; *y = 24; }   /* a low screen (a large display size): a next column */
    dis[ndis].app = app;
    dis[ndis].k = k;
    dis[ndis].r = (struct ui_rect){ *x, *y, DI_W, DI_H };
    ndis++;
    *y += DI_H + 8;
}

static void layout(void)
{
    ndis = 0;
    int x = 20, y = 24;
    for (int k = 0; k < sh_sd.nicons; k++) {        /* the account's own icons */
        const struct sd_tile *t = &sh_sd.ic[k];
        int app = t->kind == SDT_APP ? sh_sd_app(t->target) : -1;
        if (t->kind == SDT_APP && app < 0) continue;   /* not on this computer */
        place(app, k, &x, &y);
    }
    if (sh_sd.nicons) return;
    for (int k = 0; k < DI_MAX; k++) {
        int app = -1;
        for (int i = 0; i < sh_napps; i++)
            if (!strcmp(sh_apps[i].id, di_ids[k]) && sh_app_listed(&sh_apps[i])) { app = i; break; }
        if (app >= 0) place(app, -1, &x, &y);
    }
}

/* an account's icon: Files and web pages in DeviOS's icon style in the accent, an app its own picture (Chrome's too) */
static void acct_picture(ui_gc *g, const struct dicon *d, int size, int x, int y)
{
    const struct sd_tile *t = &sh_sd.ic[d->k];
    if (t->kind == SDT_WEB) sh_style_icon(g, sh_web_picture(t->arg, t->target), size, x, y);
    else if (!strcmp(sh_apps[d->app].id, "files")) sh_style_icon(g, SI_FILES, size, x, y);
    else sh_app_icon(g, &sh_apps[d->app], size, x, y);
}

static const char *icon_name(const struct dicon *d) { return d->k >= 0 ? sh_sd.ic[d->k].label : sh_apps[d->app].name; }

/* one icon with its name, dy lower than its place (logical px) */
static void draw_one(ui_gc *g, int i, int dy)
{
    struct ui_rect r = dis[i].r;
    r.y += dy;
    const struct font *f = ui_font(dis[i].k >= 0 ? UI_FONT_BODY : UI_FONT_SMALL);   /* the account's: larger words */
    if (i == di_sel) {
        ui_fill_round(g, r.x, r.y, r.w, r.h, 10, UI_TINT_A(UI_T_LIGHT, 70));
        ui_frame_round(g, r.x, r.y, r.w, r.h, 10, 1, UI_TINT_A(UI_T_LIGHT, 120));
    }
    if (dis[i].k >= 0) acct_picture(g, &dis[i], 48, r.x + (r.w - 48) / 2, r.y + 8);
    else sh_app_icon(g, &sh_apps[dis[i].app], 48, r.x + (r.w - 48) / 2, r.y + 8);
    const char *name = icon_name(&dis[i]);
    struct ui_rect tb = { r.x + 2, r.y + 60, r.w - 4, f->line_h }, sb = tb;
    sb.x += 1; sb.y += 1;
    ui_text_box(g, f, sb, name, UI_ARGB(200, 0, 0, 0), UI_ALIGN_CENTER | UI_TEXT_ELLIPSIS);
    ui_text_box(g, f, tb, name, UI_HEX(0xFFFFFF), UI_ALIGN_CENTER | UI_TEXT_ELLIPSIS);
}

/* ---- machine-color: the icons arrive (sh_arrive.c).  Each falls DROP_UP px in FALL_MS (gravity: slow, then fast),
 * fading in, one after another; where it lands a small ripple runs out under it and fades (RIPPLE_MS), in the
 * accent's light.  Only the icons' column is drawn again, from the picture kept in wp. */
#define DROP_UP   44
#define FALL_MS   300
#define RIPPLE_MS 540
static int wp_gen, wp_drawn;            /* the picture changed as a whole / what arrive_paint has of it */
static uint32_t isqrt_u(uint64_t v)
{
    uint64_t r = 0, b = (uint64_t)1 << 62;
    while (b > v) b >>= 2;
    while (b) { if (v >= r + b) { v -= r + b; r = (r >> 1) + b; } else r >>= 1; b >>= 2; }
    return (uint32_t)r;
}
static int icon_start(int i) { int step = ndis > 1 ? KMIN(75, 520 / (ndis - 1)) : 0; return 140 + i * step; }

static void px_box(struct ui_rect r, int *x0, int *y0, int *x1, int *y1)       /* a logical rect -> real pixels, clipped */
{
    *x0 = KMAX(0, gfx_px(r.x)); *y0 = KMAX(0, gfx_px(r.y));
    *x1 = KMIN(dw, gfx_px(r.x + r.w)); *y1 = KMIN(dh, gfx_px(r.y + r.h));
}

static void ripple(int cx, int cy, int q)                                      /* real px; q: ms since it landed */
{
    int e = 1024 - (RIPPLE_MS - q) * 1024 / RIPPLE_MS;
    e = 1024 - (1024 - e) * (1024 - e) / 1024;                                 /* ease out */
    int rx = gfx_px(10 + 36 * e / 1024), ry = rx * 34 / 100 + 1, th = KMAX(2, gfx_px(2));
    int f = 1024 - q * 1024 / RIPPLE_MS, al = 190 * f / 1024 * f / 1024;
    uint32_t c = gfx_mix(ui_cur_theme.accent & 0xFFFFFF, 0xFFFFFF, 130);
    for (int y = KMAX(0, cy - ry - th - 1); y < KMIN(dh, cy + ry + th + 2); y++) {
        uint32_t *row = desk_layer->px + (size_t)y * (size_t)dw;
        int64_t dy = (int64_t)(y - cy) * rx * 16 / ry;                           /* the ellipse made round, 1/16 px */
        for (int x = KMAX(0, cx - rx - th - 1); x < KMIN(dw, cx + rx + th + 2); x++) {
            int64_t dx = (int64_t)(x - cx) * 16;
            int d = (int)isqrt_u((uint64_t)(dx * dx + dy * dy)) - rx * 16;
            if (d < 0) d = -d;
            int cov = th * 16 - d;
            if (cov <= 0) continue;
            int a = al * KMIN(cov, 16) / 16;
            row[x] = (row[x] & 0xFF000000u) | gfx_mix(row[x], c, a);
        }
    }
}

static int arrive_paint(int am)
{
    if (!ndis) return 0;
    struct ui_rect b = dis[0].r;
    for (int i = 1; i < ndis; i++) ui_rect_union(&b, &dis[i].r);
    b.x -= 52; b.w += 104; b.y -= DROP_UP + 6; b.h += DROP_UP + 6 + 26;
    int x0, y0, x1, y1;
    px_box(b, &x0, &y0, &x1, &y1);
    if (wp_drawn != wp_gen) {                                                  /* a new picture: all of it once */
        wp_drawn = wp_gen;
        memcpy(desk_layer->px, wp, (size_t)dw * (size_t)dh * 4);
        b = (struct ui_rect){ 0, 0, sh_scr_w, sh_scr_h };
    }
    for (int y = y0; y < y1; y++) memcpy(desk_layer->px + (size_t)y * (size_t)dw + x0, wp + (size_t)y * (size_t)dw + x0, (size_t)(x1 - x0) * 4);
    if (am >= 0) {
        ui_gc g;
        wm_layer_gc(desk_layer, &g);
        for (int i = 0; i < ndis; i++) {                                       /* the ripples under them */
            int q = am - icon_start(i) - FALL_MS;
            if (q >= 0 && q < RIPPLE_MS) ripple(gfx_px(dis[i].r.x + dis[i].r.w / 2), gfx_px(dis[i].r.y + 8 + 48 + 3), q);
        }
        for (int i = 0; i < ndis; i++) {
            int p = am - icon_start(i);
            if (p <= 0) continue;
            int k = p >= FALL_MS ? 1024 : p * 1024 / FALL_MS;
            int dy = -DROP_UP * (1024 - k * k / 1024) / 1024, al = KMIN(256, k * 640 / 1024);
            draw_one(&g, i, dy);
            if (al >= 256) continue;
            struct ui_rect c = dis[i].r;
            c.y += dy;
            int cx0, cy0, cx1, cy1;
            px_box(c, &cx0, &cy0, &cx1, &cy1);
            for (int y = cy0; y < cy1; y++) {                                  /* fading in: back towards the picture */
                uint32_t *row = desk_layer->px + (size_t)y * (size_t)dw;
                const uint32_t *w0 = wp + (size_t)y * (size_t)dw;
                for (int x = cx0; x < cx1; x++) row[x] = (row[x] & 0xFF000000u) | gfx_mix(w0[x], row[x], al);
            }
        }
    }
    wm_layer_damage_rect(desk_layer, b.x, b.y, b.w, b.h);
    return 1;
}

void desk_repaint(void)
{
    if (!desk_layer || !wp) return;
    if (wp_asking && wm_now() - wp_asked < 1500) return;          /* the picture is on its way into the layer */
    if (wp_asking) wp_dirty = 1;                                  /* no answer for long: drawn anyway, and the answer is not taken */
    layout();
    int am = arrive_ms();
    if (!sh_simple_on && (arrive_waiting() || am >= 0) && arrive_paint(am)) return;
    memcpy(desk_layer->px, wp, (size_t)dw * (size_t)dh * 4);
    ui_gc g;
    wm_layer_gc(desk_layer, &g);
    if (sh_simple_on) {                              /* the Simple desktop: Home in the place of the icons (sh_home.c) */
        home_paint(&g, sh_scr_w, sh_work_h);
        wm_layer_damage(desk_layer);
        return;
    }
    for (int i = 0; i < ndis; i++) draw_one(&g, i, 0);
    wm_layer_damage(desk_layer);
}

static void log_icons(void)
{
    for (int i = 0; i < ndis; i++) {                 /* an account's web icon by its number: no addresses in the log */
        char web[16];
        ksnprintf(web, sizeof web, "web %d", dis[i].k + 1);
        ui_mk("desktop: icon \"%s\" %d,%d,%d,%d", dis[i].app >= 0 ? sh_apps[dis[i].app].name : web,
              dis[i].r.x, dis[i].r.y, dis[i].r.w, dis[i].r.h);
    }
}

/* the toolkit's ui_wallpaper_apply lands here (wm.c's, into our buffer) */
int wm_set_wallpaper_img(const struct image *img)
{
    if (!img || !img->px || img->w <= 0 || img->h <= 0 || !wp) return -EINVAL;
    int lw = gfx_draw_pct == 100 ? dw : sh_scr_w, lh = gfx_draw_pct == 100 ? dh : sh_scr_h;   /* scaling: the gc is logical */
    int64_t sx = ((int64_t)img->w << 16) / lw, sy = ((int64_t)img->h << 16) / lh;
    int64_t s = sx < sy ? sx : sy;
    int64_t ox = (((int64_t)img->w << 16) - s * lw) / 2, oy = (((int64_t)img->h << 16) - s * lh) / 2;
    ui_gc g;
    gfx_gc_init(&g, wp, dw, dw, dh, 0);
    if (s == 65536 && !ox && !oy && gfx_draw_pct == 100) {
        for (int y = 0; y < dh; y++)
            for (int x = 0; x < dw; x++) wp[(size_t)y * (size_t)dw + (size_t)x] = img->px[(size_t)y * (size_t)img->stride + (size_t)x] & 0xFFFFFF;
    } else {
        int iw = (int)(((int64_t)img->w << 16) / s), ih = (int)(((int64_t)img->h << 16) / s);
        ui_image_scaled(&g, -(int)(ox / s), -(int)(oy / s), iw, ih, img);
    }
    wp_image = 1;
    wp_gen++;
    desk_repaint();
    return 0;
}

int wm_wallpaper_is_image(void) { return wp_image; }

void wm_wallpaper_gradient(void)
{
    if (!wp) return;
    ui_gc g;
    gfx_gc_init(&g, wp, dw, dw, dh, 0);
    ui_gradient(&g, 0, 0, gfx_draw_pct == 100 ? dw : sh_scr_w, gfx_draw_pct == 100 ? dh : sh_scr_h,
                ui_tint(UI_T_DESK0), ui_tint(UI_T_DESK1));   /* appearance: from the accent */
    wp_image = 0;
    wp_gen++;
    desk_repaint();
}

static uint64_t desk_t0;               /* machine-color: the layer waits for its picture, at most 1.5 s */
static int desk_again;                  /* desk_rescale: shown at once */
void desk_init(void)
{
    dw = gfx_px(sh_scr_w);                           /* scaling: the layer's real size (wm_layer_new's) */
    dh = gfx_px(sh_scr_h);
    wp = kmalloc((size_t)dw * (size_t)dh * 4);
    desk_layer = wp ? wm_layer_new(LK_DESKTOP, 0, 0, sh_scr_w, sh_scr_h, 0) : 0;   /* logical: its buffer is dw x dh */
    if (!desk_layer) { klog(KLOG_ERR, "dv-shell: no desktop layer"); return; }
    desk_layer->visible = desk_again;                /* not the gradient first: the compositor's picture lies under it meanwhile */
    desk_t0 = wm_now();
    wm_wallpaper_gradient();                         /* at once; the picture follows (desk_wallpaper) */
    log_icons();
}

/* scaling: the scale changed (dv_shell.c): the desktop again at its new real size, with the compositor's wallpaper */
void desk_rescale(void)
{
    if (desk_layer) wm_layer_free(desk_layer);
    desk_layer = 0;
    kmfree(wp);
    wp = 0;
    wp_got = 0;
    di_sel = -1;
    desk_again = 1;
    desk_init();
    desk_wallpaper();
}

/* A slow computer (the browser edition) has a compositor that may not answer the first question: asked again every 2 s,
 * never while the icons fall. */
void desk_tick(void)
{
    if (desk_layer && !desk_layer->visible && wm_now() - desk_t0 > 1500) {
        klog(KLOG_WARN, "dv-shell: no picture from the compositor in 1.5 s: the gradient");
        wm_layer_show(desk_layer, 1);
    }
    if (desk_layer && !wp_got && arrive_ms() < 0 && wm_now() - desk_t0 > 1500 && wm_now() - wp_asked >= 2000) desk_wallpaper();
}

int desk_ready(void) { return desk_layer && desk_layer->visible; }

/* The compositor copies its picture into the desktop's layer and then says so (desk_wallpaper_done).  Nothing may be drawn
 * into the layer meanwhile, or that frame would be taken for the picture: a slow computer (the browser edition) answers
 * while the icons fall in. */
void desk_wallpaper(void)
{
    if (!desk_layer) return;
    wp_asked = wm_now();
    wp_asking = 1;
    wp_dirty = 0;
    sh_simple(SHQ_WALLPAPER, sh_layer_id(desk_layer));
}

/* the kernel copied its wallpaper into our layer: keep it, draw the icons over it */
void desk_wallpaper_done(int is_image)
{
    wp_asking = 0;
    if (!desk_layer || !wp) return;
    if (wp_dirty) { desk_wallpaper(); return; }                   /* drawn over while it came: asked once more */
    memcpy(wp, desk_layer->px, (size_t)dw * (size_t)dh * 4);
    int first = !wp_got;
    wp_got = 1;
    wp_image = is_image;
    wp_gen++;
    desk_repaint();
    if (!desk_layer->visible) wm_layer_show(desk_layer, 1);
    if (first) ui_mk("desktop: up %dx%d (%s)", dw, dh, wp_image ? "wallpaper" : "gradient");
}

void desk_theme(const struct ui_theme *old)
{
    if (!desk_layer) return;
    if (strcmp(old->wallpaper, ui_cur_theme.wallpaper) || old->dark != ui_cur_theme.dark ||
        ((old->accent ^ ui_cur_theme.accent) & 0xFFFFFF)) desk_wallpaper();    /* appearance: the accent tints it */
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
    if (home_mouse(ev, x, y)) return;               /* the Simple desktop: Home's tiles, one click; no desktop menu */
    uint8_t down = ev->mouse.changed & ev->mouse.buttons;
    if (!down) return;
    if (down & INPUT_BTN_RIGHT) { desk_menu(x, y); return; }
    if (!(down & INPUT_BTN_LEFT)) return;
    int h = -1;
    for (int i = 0; i < ndis; i++) if (ui_rect_hit(&dis[i].r, x, y)) h = i;
    if (h != di_sel) { di_sel = h; desk_repaint(); }
    if (h >= 0 && clicks >= 2 && dis[h].k >= 0) {
        const struct sd_tile *t = &sh_sd.ic[dis[h].k];
        ui_mk("desktop: open icon %d (%s)", dis[h].k + 1, sd_kind_word(t->kind));
        sh_sd_open(t);
    } else if (h >= 0 && clicks >= 2) {
        ui_mk("desktop: open \"%s\"", sh_apps[dis[h].app].id);
        sh_launch(sh_apps[dis[h].app].id, 0);
    }
}
