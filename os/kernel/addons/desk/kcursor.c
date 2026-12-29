/* kcursor.c -- the mouse pointer, the kernel's (moved here from
 * wm.c when the compositor left for ring 3).  The kernel moves it on every
 * mouse event it reads (no round trip through the compositor); the
 * compositor (FBIO_CURSOR) or the rescue display picks the shape.  With a
 * display driver's cursor plane (vga_hw_cursor) the plane shows it, else it
 * is drawn on the visible framebuffer over the back buffer's pixels.
 * Without page flips a present that covers it copies around its square and
 * then each row of the square with the pointer put back at once, and a move
 * draws the new square before it clears the old place outside it: the screen
 * never shows its place without it (the pointer used to flicker over
 * anything that redrew under it).  With page flips (and no cursor plane) it
 * is drawn into the new frame right after that frame ends.  One lock between
 * a present (dv-compositor's ioctl, any CPU) and a move (the main loop): the
 * main loop never waits on it, a move it could not do is done by the
 * present when that ends. */
#include "ui_priv.h"
#include "kcursor.h"
#include "input.h"

static int scr_w, scr_h, ptr_x, ptr_y, want = 0, enabled;
#define SPR 24
static uint32_t spr[6][SPR * SPR];
static int spr_hx[6], spr_hy[6];
static int cur_x = -100, cur_y = -100, cur_shape, cur_drawn;
static int kc_hw_hidden;
static kspinlock kc_lock = KSPINLOCK_INIT;
static int kc_want;                                 /* a move waits for the lock's holder */

static int kc_frames(void)                          /* a driver with page flips */
{
    const struct vga_driver *d = vga_driver();
    return d && d->begin;
}

static int spr_inside(const int *p, int n, int x, int y)    /* coordinates in 1/16 px */
{
    int in = 0;
    for (int i = 0, j = n - 1; i < n; j = i++) {
        int xi = p[2 * i], yi = p[2 * i + 1], xj = p[2 * j], yj = p[2 * j + 1];
        if ((yi > y) != (yj > y) && x < (int)((int64_t)(xj - xi) * (y - yi) / (yj - yi)) + xi) in = !in;
    }
    return in;
}

static void spr_poly(uint8_t *m, const int *pts, int n, int ox, int oy)
{
    int p[32];
    for (int i = 0; i < 2 * n; i++) p[i] = pts[i] * 8 + (i & 1 ? oy : ox) * 16;
    for (int y = 0; y < SPR; y++)
        for (int x = 0; x < SPR; x++) {
            int c = 0;
            for (int sy = 0; sy < 4; sy++)
                for (int sx = 0; sx < 4; sx++) c += spr_inside(p, n, x * 16 + sx * 4 + 2, y * 16 + sy * 4 + 2);
            int v = m[y * SPR + x] + c * 255 / 16;
            m[y * SPR + x] = (uint8_t)(v > 255 ? 255 : v);
        }
}

static void spr_rect(uint8_t *m, int x, int y, int w, int h)
{
    for (int j = y; j < y + h; j++) for (int i = x; i < x + w; i++) if (i >= 0 && j >= 0 && i < SPR && j < SPR) m[j * SPR + i] = 255;
}

static void spr_finish(int k, const uint8_t *m, int hx, int hy)
{
    for (int y = 0; y < SPR; y++)
        for (int x = 0; x < SPR; x++) {
            int o = 0;
            for (int dy = -1; dy <= 1; dy++)
                for (int dx = -1; dx <= 1; dx++) {
                    int xx = x + dx, yy = y + dy;
                    if (xx < 0 || yy < 0 || xx >= SPR || yy >= SPR) continue;
                    int v = m[yy * SPR + xx];
                    if (dx && dy) v = v * 3 / 4;
                    if (v > o) o = v;
                }
            int in = m[y * SPR + x];
            int a = o > in ? o : in;
            if (!a) { spr[k][y * SPR + x] = 0; continue; }
            uint32_t c = gfx_mix(0x1A0E2A, 0xFFFFFF, in * 256 / a);
            spr[k][y * SPR + x] = (uint32_t)a << 24 | c;
        }
    spr_hx[k] = hx; spr_hy[k] = hy;
}

static void cursor_init(void)
{
    static const int arrow[] = { 0, 0, 0, 32, 8, 25, 14, 38, 19, 36, 13, 23, 23, 23 };   /* half pixels */
    uint8_t m[SPR * SPR];
    memset(m, 0, sizeof m);
    spr_poly(m, arrow, 7, 1, 1);
    spr_finish(0, m, 1, 1);
    memset(m, 0, sizeof m);                          /* I-beam */
    spr_rect(m, 10, 3, 2, 16); spr_rect(m, 7, 2, 3, 1); spr_rect(m, 12, 2, 3, 1);
    spr_rect(m, 7, 19, 3, 1); spr_rect(m, 12, 19, 3, 1);
    spr_finish(1, m, 11, 11);
    memset(m, 0, sizeof m);                          /* cross */
    spr_rect(m, 11, 2, 2, 20); spr_rect(m, 2, 11, 20, 2);
    spr_finish(2, m, 12, 12);
    memset(m, 0, sizeof m);                          /* resize, horizontal */
    static const int al[] = { 4, 24, 14, 14, 14, 34 }, ar[] = { 44, 24, 34, 14, 34, 34 };
    spr_rect(m, 6, 11, 12, 2);
    spr_poly(m, al, 3, 0, 0); spr_poly(m, ar, 3, 0, 0);
    spr_finish(3, m, 12, 12);
    memset(m, 0, sizeof m);                          /* resize, vertical */
    static const int au[] = { 24, 4, 14, 14, 34, 14 }, ad[] = { 24, 44, 14, 34, 34, 34 };
    spr_rect(m, 11, 6, 2, 12);
    spr_poly(m, au, 3, 0, 0); spr_poly(m, ad, 3, 0, 0);
    spr_finish(4, m, 12, 12);
    memset(m, 0, sizeof m);                          /* busy (an hourglass), over ghosts */
    static const int hu[] = { 14, 8, 34, 8, 24, 24 }, hd[] = { 24, 24, 34, 40, 14, 40 };
    spr_rect(m, 6, 2, 12, 2); spr_rect(m, 6, 20, 12, 2);
    spr_poly(m, hu, 3, 0, 0); spr_poly(m, hd, 3, 0, 0);
    spr_finish(5, m, 12, 12);
}

static int shape_slot(int c)
{
    switch (c) {
    case UI_CURSOR_IBEAM: return 1;
    case UI_CURSOR_CROSS: return 2;
    case UI_CURSOR_RESIZE_H: return 3;
    case UI_CURSOR_RESIZE_V: return 4;
    case UI_CURSOR_WAIT: return 5;
    default: return 0;
    }
}

static void cursor_rect(struct ui_rect *r)
{
    r->x = cur_x - spr_hx[cur_shape]; r->y = cur_y - spr_hy[cur_shape]; r->w = SPR; r->h = SPR;
}

static void cursor_draw(void)
{
    uint32_t *fb = vga_fb();
    int pitch = vga_fb_pitch();
    const uint32_t *bb = vga_backbuf();
    struct ui_rect r;
    cursor_rect(&r);
    for (int j = 0; j < SPR; j++) {
        int y = r.y + j;
        if (y < 0 || y >= scr_h) continue;
        for (int i = 0; i < SPR; i++) {
            int x = r.x + i;
            uint32_t s = spr[cur_shape][j * SPR + i];
            if (x < 0 || x >= scr_w || !(s >> 24)) continue;
            int a = (int)(s >> 24);
            fb[y * pitch + x] = gfx_mix(bb[y * vga_w + x], s, a + (a >> 7));
        }
    }
    cur_drawn = 1;
}

/* one row of the pointer's square over what the present just copied there */
static void row_draw(int y, int x0, int w)
{
    uint32_t *fb = vga_fb();
    int pitch = vga_fb_pitch();
    const uint32_t *bb = vga_backbuf();
    struct ui_rect r;
    cursor_rect(&r);
    const uint32_t *s = spr[cur_shape] + (y - r.y) * SPR;
    for (int x = x0; x < x0 + w; x++) {
        uint32_t v = s[x - r.x];
        int a = (int)(v >> 24);
        if (a) fb[y * pitch + x] = gfx_mix(bb[y * vga_w + x], v, a + (a >> 7));
    }
}

/* without page flips: the pointer's new square, every pixel (the back buffer's where it is clear), then the old
 * square's pixels outside it back to the back buffer's: no moment without the pointer on the screen */
static void plain_move(const struct ui_rect *o, int had)
{
    uint32_t *fb = vga_fb();
    int pitch = vga_fb_pitch();
    const uint32_t *bb = vga_backbuf();
    struct ui_rect n;
    cursor_rect(&n);
    for (int j = 0; j < SPR; j++) {
        int y = n.y + j;
        if (y < 0 || y >= scr_h) continue;
        for (int i = 0; i < SPR; i++) {
            int x = n.x + i;
            if (x < 0 || x >= scr_w) continue;
            uint32_t s = spr[cur_shape][j * SPR + i];
            int a = (int)(s >> 24);
            fb[y * pitch + x] = a ? gfx_mix(bb[y * vga_w + x], s, a + (a >> 7)) : bb[y * vga_w + x];
        }
    }
    if (had)
        for (int y = o->y; y < o->y + o->h; y++) {
            if (y < 0 || y >= scr_h) continue;
            for (int x = o->x; x < o->x + o->w; x++) {
                if (x < 0 || x >= scr_w || (x >= n.x && x < n.x + n.w && y >= n.y && y < n.y + n.h)) continue;
                fb[y * pitch + x] = bb[y * vga_w + x];
            }
        }
    cur_drawn = 1;
}

/* devfb's present, one rectangle (clipped to the screen); fr: inside a driver's frame.  Returns 1 when it covered
 * the pointer inside a frame (kcursor_present_end draws it into that frame then). */
int kcursor_present_rect(int x, int y, int w, int h, int fr)
{
    struct ui_rect c, t, p = { x, y, w, h };
    if (!cur_drawn) { vga_present_rect(x, y, w, h); return 0; }
    cursor_rect(&c);
    if (!ui_rect_isect(&t, &c, &p)) { vga_present_rect(x, y, w, h); return 0; }
    if (fr || kc_frames()) { vga_present_rect(x, y, w, h); return 1; }
    if (t.y > y) vga_present_rect(x, y, w, t.y - y);
    if (t.y + t.h < y + h) vga_present_rect(x, t.y + t.h, w, y + h - (t.y + t.h));
    if (t.x > x) vga_present_rect(x, t.y, t.x - x, t.h);
    if (t.x + t.w < x + w) vga_present_rect(t.x + t.w, t.y, x + w - (t.x + t.w), t.h);
    for (int yy = t.y; yy < t.y + t.h; yy++) {      /* a row copied (a screen viewer sees it change), the pointer over it at once */
        vga_present_rect(t.x, yy, t.w, 1);
        row_draw(yy, t.x, t.w);
    }
    return 0;
}

static void update_locked(void);

static void kc_pending(void)
{
    while (__atomic_load_n(&kc_want, __ATOMIC_SEQ_CST) && kspin_trylock(&kc_lock)) {
        __atomic_store_n(&kc_want, 0, __ATOMIC_SEQ_CST);
        update_locked();
        kspin_unlock(&kc_lock);
    }
}

void kcursor_present_begin(void)
{
    while (!kspin_trylock(&kc_lock)) task_yield();
}

void kcursor_present_end(int hit)
{
    if (hit && cur_drawn) cursor_draw();             /* the frame that is on screen now */
    kspin_unlock(&kc_lock);
    kc_pending();
}

void kcursor_after_present(int x, int y, int w, int h)
{
    struct ui_rect r, t, p = { x, y, w, h };
    if (!cur_drawn) return;
    cursor_rect(&r);
    if (ui_rect_isect(&t, &r, &p)) cursor_draw();
}

static void take_off(void)
{
    if (!cur_drawn) return;
    struct ui_rect r;
    cursor_rect(&r);
    cur_drawn = 0;
    vga_present_rect(r.x, r.y, r.w, r.h);
}

static void update_locked(void)
{
    if (!enabled || want < 0) {
        take_off();
        if (!kc_hw_hidden) {                                /* a 1x1 clear image hides the plane */
            static const uint32_t none[1];
            vga_hw_cursor(none, 1, 1, 0, 0, 0, 0);
            kc_hw_hidden = 1;
        }
        return;
    }
    int shape = want;
    if (vga_hw_cursor(spr[shape], SPR, SPR, spr_hx[shape], spr_hy[shape], ptr_x, ptr_y)) {
        kc_hw_hidden = 0;
        take_off();
        cur_x = ptr_x; cur_y = ptr_y; cur_shape = shape;
        return;
    }
    if (cur_drawn && cur_x == ptr_x && cur_y == ptr_y && shape == cur_shape) return;
    if (!kc_frames()) {
        struct ui_rect o;
        int had = cur_drawn;
        cursor_rect(&o);
        cur_x = ptr_x; cur_y = ptr_y; cur_shape = shape;
        plain_move(&o, had);
        return;
    }
    take_off();
    cur_x = ptr_x; cur_y = ptr_y; cur_shape = shape;
    cursor_draw();
}

void kcursor_update(void)
{
    __atomic_store_n(&kc_want, 1, __ATOMIC_SEQ_CST);
    kc_pending();
}

void kcursor_move(int x, int y) { ptr_x = x; ptr_y = y; }
void kcursor_pos(int *x, int *y) { *x = ptr_x; *y = ptr_y; }
void kcursor_set(int shape) { want = shape < 0 ? -1 : shape > 5 ? 0 : shape; }
int  kcursor_shape_of(int ui_cursor) { return shape_slot(ui_cursor); }
void kcursor_enable(int on) { enabled = on; if (!on) cur_drawn = 0; }

void kcursor_init(void)
{
    scr_w = vga_w; scr_h = vga_h;
    cursor_init();
    ptr_x = scr_w / 2; ptr_y = scr_h / 2;
    input_set_bounds(scr_w, scr_h);
    input_set_pointer(ptr_x, ptr_y);
}
