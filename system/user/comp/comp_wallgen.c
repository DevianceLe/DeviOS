/* comp_wallgen.c -- machine-color: the built-in wallpaper is the boot intro's own still scene, in the accent.
 *
 * intro.ko's drawing (kernel/addons/boot/universe.c) is included here as it is: the horizon, the sun, the grid and
 * the stars the desktop's sky keeps, drawn at the screen's size in the accent (teal, the computer's colour, or the
 * account's; Purple gets its Dusk Horizon colours).  So the intro's last frame and the desktop's picture are the same
 * picture, and every computer's desktop has its own colour (kernel/machcolor.h, docs/machine-color.md).
 *
 * KEPT: /var/cache/devios/wallpaper/horizon-RRGGBB-WxH-KEY.bmp (24-bit, as the shipped pictures).  KEY is a checksum
 * of the scene drawn small (128x72), so a changed universe.c draws its pictures again by itself.  A start finds the
 * file and only decodes it, as it decoded /pictures/wallpaper.bmp before; the first start in a new colour or size
 * draws it (on all bands, about 10 ms at 1080p) and writes it.  Without a writable /var the picture is drawn and not
 * kept.  At most WG_KEEP files stay (the oldest go).
 *
 * The toolkit's ui_wallpaper_apply asks here (ui_wallpaper_make, kernel/ui_app.c) for the built-in picture
 * ("" or /pictures/wallpaper.bmp); every other wallpaper is decoded as before. */
#include "klib.h"
#include "debug.h"
#include "vfs.h"
#include "image.h"
#include "clock.h"
#include "introops.h"

static void *uv_alloc(size_t n) { return kmalloc(n); }
static void uv_free(void *p) { if (p) kmfree(p); }

#include "addons/boot/universe.c"

#define WG_DIR  "/var/cache/devios/wallpaper"
#define WG_KEEP 8

extern int vga_w, vga_h;                                         /* comp_sys.c: the screen */
void smp_run(void (*fn)(int part, int parts, void *arg), void *arg);

static uint32_t *wg_px;

static void wg_band(int part, int parts, void *arg)
{
    (void)arg;
    int y0 = H * part / parts, y1 = H * (part + 1) / parts;
    uv_band(wg_px, y0, y1);
}

/* the still scene in this accent into px (W x H, after uv_setup) */
static void wg_still(uint32_t accent, uint32_t *px, int bands)
{
    struct intro_frame fr = { T_REST, 1000, 0, 1, 0, 0, 0 };
    uv_look(accent);
    uv_prepare(&fr);
    wg_px = px;
    if (bands) smp_run(wg_band, 0);
    else uv_band(px, 0, H);
}

/* the scene drawn small, as a checksum: the cache's key (it changes with the colours and with universe.c) */
static uint32_t wg_key(uint32_t accent)
{
    uint32_t h = 2166136261u;
    if (uv_setup(128, 72)) return 0;
    uint32_t *px = kmalloc(128 * 72 * 4);
    if (!px) { uv_free_all(); return 0; }
    wg_still(accent, px, 0);
    for (int i = 0; i < 128 * 72; i++) { h ^= px[i] & 0xFFFFFF; h *= 16777619u; }
    kmfree(px);
    uv_free_all();
    return h ? h : 1;
}

/* the still scene, w x h, in this accent; 0 */
int wallgen_draw(uint32_t accent, int w, int h, struct image *img, int bands)
{
    memset(img, 0, sizeof *img);
    if (uv_setup(w, h)) return -ENOMEM;
    uint32_t *px = kmalloc((size_t)w * (size_t)h * 4);
    if (!px) { uv_free_all(); return -ENOMEM; }
    wg_still(accent, px, bands);
    for (size_t i = 0; i < (size_t)w * (size_t)h; i++) px[i] |= 0xFF000000u;
    img->w = img->stride = w;
    img->h = h;
    img->px = px;
    uv_free_all();
    return 0;
}

/* a 24-bit BMP of img (bottom-up, rows padded to 4 bytes) */
static int wg_save(const char *path, const struct image *img)
{
    size_t line = ((size_t)img->w * 3 + 3) & ~(size_t)3, n = 54 + line * (size_t)img->h;
    uint8_t *b = kzalloc(n);
    if (!b) return -ENOMEM;
    uint32_t v;
    b[0] = 'B'; b[1] = 'M';
    v = (uint32_t)n; memcpy(b + 2, &v, 4);
    v = 54; memcpy(b + 10, &v, 4);
    v = 40; memcpy(b + 14, &v, 4);
    v = (uint32_t)img->w; memcpy(b + 18, &v, 4);
    v = (uint32_t)img->h; memcpy(b + 22, &v, 4);
    b[26] = 1; b[28] = 24;
    v = (uint32_t)(line * (size_t)img->h); memcpy(b + 34, &v, 4);
    v = 2835; memcpy(b + 38, &v, 4); memcpy(b + 42, &v, 4);
    for (int y = 0; y < img->h; y++) {
        const uint32_t *s = img->px + (size_t)y * (size_t)img->stride;
        uint8_t *d = b + 54 + line * (size_t)(img->h - 1 - y);
        for (int x = 0; x < img->w; x++, d += 3) { d[0] = (uint8_t)s[x]; d[1] = (uint8_t)(s[x] >> 8); d[2] = (uint8_t)(s[x] >> 16); }
    }
    int e = vfs_write_all(path, b, n);
    kmfree(b);
    return e;
}

/* at most WG_KEEP pictures stay: the oldest go */
static void wg_prune(void)
{
    for (int round = 0; round < 64; round++) {
        int e = 0, n = 0;
        int64_t old = 0;
        char oldest[VFS_NAME_MAX + 1] = "";
        vfs_file *d = vfs_open(WG_DIR, O_RDONLY, 0, &e);
        if (!d) return;
        struct vfs_dirent de;
        while (vfs_readdir(d, &de) == 1) {
            if (strncmp(de.name, "horizon-", 8)) continue;
            char p[200];
            struct vfs_stat st;
            ksnprintf(p, sizeof p, "%s/%s", WG_DIR, de.name);
            if (vfs_stat(p, &st)) continue;
            n++;
            if (!oldest[0] || st.mtime < old) { old = st.mtime; strlcpy(oldest, de.name, sizeof oldest); }
        }
        vfs_close(d);
        if (n <= WG_KEEP || !oldest[0]) return;
        char p[200];
        ksnprintf(p, sizeof p, "%s/%s", WG_DIR, oldest);
        if (vfs_unlink(p)) return;
    }
}

/* ui_wallpaper_make: the built-in picture in this accent, at the screen's size: from the cache, else drawn and kept */
int comp_wallgen(uint32_t accent, struct image *img, char *name, size_t cap)
{
    int w = vga_w, h = vga_h;
    if (w < 64 || h < 64) return -EINVAL;
    accent &= 0xFFFFFF;
    uint64_t t0 = clock_ms();
    uint32_t key = wg_key(accent);
    char path[160];
    ksnprintf(path, sizeof path, "%s/horizon-%06X-%dx%d-%08x.bmp", WG_DIR, (unsigned)accent, w, h, (unsigned)key);
    if (key && !image_load(path, img)) {
        if (img->w == w && img->h == h) { strlcpy(name, path, cap); return 0; }
        image_free(img);
    }
    int e = wallgen_draw(accent, w, h, img, 1);
    if (e) { klog(KLOG_WARN, "wallgen: the horizon could not be drawn (%d): the shipped picture", e); return e; }
    uint64_t t1 = clock_ms();
    strlcpy(name, path, cap);
    int s = key ? vfs_mkdir_p(WG_DIR, 0755) : -EINVAL;
    if (!s) s = wg_save(path, img);
    if (s) {
        klog(KLOG_INFO, "wallgen: drew the horizon #%06X %dx%d in %u ms (not kept: %d)", (unsigned)accent, w, h, (unsigned)(t1 - t0), s);
        ksnprintf(name, cap, "(drawn #%06X)", (unsigned)accent);
    } else {
        klog(KLOG_INFO, "wallgen: drew the horizon #%06X %dx%d in %u ms, kept (%u ms)", (unsigned)accent, w, h, (unsigned)(t1 - t0),
             (unsigned)(clock_ms() - t1));
        wg_prune();
    }
    return 0;
}
