/* intro.c -- the boot intro's player (intro-universe).  Before that this file also drew the neon "D" over a
 * grid; the look is now the boot bundle's add-on intro.ko (introops.h, kernel/addons/boot/ intro_mod.c and
 * universe.c), so a new look needs no new core.
 *
 * What stays here: the animation clock; a frame on CPU 0 for each intro_progress call until smp_init has run,
 * then the animation on an AP (smp_spawn_ap; about 60 frames a second at most); with no AP to spare a frame per
 * intro_progress call, and intro_finish plays the rest (bands on every CPU through smp_run) before the hand-over
 * into the desktop's first frame (already composed in the back buffer).  When the desktop is ready before the
 * look's ready_ms, the rest plays three times as fast, so a quick start stays quick.  Without intro.ko (or with
 * modules.blacklist=intro) the screen is a plain teal sky with the progress line and a cross-fade.
 *
 * Test hooks: intro.hold=t1,t2,... freezes the animation clock at each time for 2 s ("intro: hold t=<ms>");
 * intro.hold=fade:<ms> freezes the hand-over ("intro: hold fade=<ms>").  With any hold set, the hand-over starts
 * from the still picture (as the shutdown screen's), so separate boots give the same frames.
 *
 * the kernel has no toolkit and no font pack, so the words (the caption, the shutdown and
 * status screens) are drawn here in the one built-in face (font_data.c's mono ASCII), headings twice as big. */
#include "ui_priv.h"
#include "io.h"
#include "mem.h"
#include "smp.h"
#include "module.h"
#include "bootmods.h"
#include "introops.h"

#define PLAIN_READY_MS 1200     /* without intro.ko */
#define PLAIN_FADE_MS 700
#define FRAME_MS 16             /* the AP draws at most about 60 frames a second */

static uint32_t *ib;                    /* the intro frame, vga_w x vga_h */
static int W, H, hy;                    /* screen, horizon row */
static int active;                      /* 1 from intro_begin until intro_finish returns */
static uint64_t t0_ms, clk_real;
static int clk_vt;                      /* the animation clock, ms */
static volatile int prog_permille;
static volatile int ap_stop, ap_cpu = -1;
static int revealed, chimed, smp_ok;
static uint64_t last_frame_ms;
static int holds[8], nholds, hold_k, fade_hold = -1;
static int nframes;
static uint64_t held_ms;                /* real time spent in holds (not counted against the time limit) */
static int cur_t;                       /* the animation time of the frame in ib */
static uint32_t *cap_px;                /* the caption ("DeviOS Build 101"): white on black, R = coverage */
static int cap_w, cap_h;
static volatile int cap_ready;
static int hurry = 1;                   /* the clock's speed: 3 when the desktop is ready early */

/* intro.ko */
static const struct intro_ops *iops;
static struct module *iops_mod;
static int iops_ok;                     /* its setup took this screen's size */

static void iops_gone(struct module *m, int handover)
{
    (void)handover;
    if (m == iops_mod) { iops = 0; iops_mod = 0; iops_ok = 0; }
}

int intro_ops_register(struct module *self, const struct intro_ops *o)
{
    static int hooked;
    if (!self || !o || o->size != sizeof *o) return -EINVAL;
    if (!hooked) hooked = mod_on_gone(iops_gone) == 0;
    if (!hooked) return -ENOSPC;
    iops_mod = self;
    iops = o;
    iops_ok = 0;
    return 0;
}

static int ready_ms(void) { return iops_ok ? iops->ready_ms : PLAIN_READY_MS; }
static int still_ms(void) { return iops_ok ? iops->rest_ms + 1000 : PLAIN_READY_MS; }

/* ------------------------------------------------------------------ words */
#define TXT_H(sc) (font_mono.line_h * (sc))
static int txt_w(const char *s, int sc)
{
    int w = 0;
    for (; *s; s++) {
        const struct font_glyph *g = font_glyph(&font_mono, (unsigned char)*s < 32 || (unsigned char)*s > 126 ? '?' : (unsigned char)*s);
        if (g) w += g->adv * sc;
    }
    return w;
}
/* s at (x, y) (the top of its line) into buf (bw x bh), colour argb (alpha = opacity), sc times as big */
static void txt(uint32_t *buf, int bw, int bh, int x, int y, const char *s, uint32_t argb, int sc)
{
    int al = (int)(argb >> 24);
    al += al >> 7;
    for (; *s; s++) {
        unsigned c = (unsigned char)*s;
        const struct font_glyph *g = font_glyph(&font_mono, c < 32 || c > 126 ? '?' : c);
        if (!g) continue;
        const uint8_t *a = font_mono.a + g->off;
        for (int j = 0; j < g->h * sc; j++) {
            int py = y + g->by * sc + j;
            if ((unsigned)py >= (unsigned)bh) continue;
            uint32_t *row = buf + (size_t)py * (size_t)bw;
            for (int i = 0; i < g->w * sc; i++) {
                int px = x + g->bx * sc + i, v = a[(j / sc) * g->w + i / sc];
                if (!v || (unsigned)px >= (unsigned)bw) continue;
                row[px] = vga_mix(row[px], argb & 0xFFFFFF, (v + (v >> 7)) * al >> 8);
            }
        }
        x += g->adv * sc;
    }
}
/* a translucent rectangle with round corners (radius r) */
static void fill_round(uint32_t *buf, int bw, int bh, int x, int y, int w, int h, int r, uint32_t argb)
{
    int al = (int)(argb >> 24);
    al += al >> 7;
    for (int j = 0; j < h; j++) {
        int py = y + j;
        if ((unsigned)py >= (unsigned)bh) continue;
        int dy = j < r ? r - j : j >= h - r ? j - (h - r - 1) : 0;
        for (int i = 0; i < w; i++) {
            int px = x + i;
            if ((unsigned)px >= (unsigned)bw) continue;
            int dx = i < r ? r - i : i >= w - r ? i - (w - r - 1) : 0;
            if (dx && dy && dx * dx + dy * dy > r * r) continue;
            buf[(size_t)py * (size_t)bw + (size_t)px] = vga_mix(buf[(size_t)py * (size_t)bw + (size_t)px], argb & 0xFFFFFF, al);
        }
    }
}
static int smooth(int t)                /* smoothstep, 0..1024 */
{
    if (t <= 0) return 0;
    if (t >= 1024) return 1024;
    return (int)((int64_t)t * t * (3072 - 2 * t) >> 20);
}

/* ------------------------------------------------------------------ the plain screen (no intro.ko) */
static void plain_band(int y0, int y1, const struct intro_frame *f)
{
    int a = f->t >= 600 ? 256 : f->t * 256 / 600;
    for (int y = y0; y < y1; y++) {
        uint32_t *row = ib + (size_t)y * (size_t)W;
        uint32_t c;
        if (y < hy) {
            int u = y * 256 / (hy ? hy : 1);
            c = (uint32_t)(6 + 0x11 * u / 256) << 16 | (uint32_t)(0x19 + 0x8E * u * u / 65536) << 8 | (uint32_t)(0x1C + 0x83 * u * u / 65536);
        } else if (y == hy) c = 0xC8FFF4;
        else {
            int u = (y - hy) * 256 / (H - hy ? H - hy : 1);
            c = (uint32_t)(8 - 4 * u / 256) << 16 | (uint32_t)(0x26 - 0x17 * u / 256) << 8 | (uint32_t)(0x29 - 0x1A * u / 256);
        }
        c = vga_mix(0, c, a);
        for (int x = 0; x < W; x++) row[x] = c;
    }
    if (!f->bar) return;
    int by = H - H * 90 / 1080, bwid = W * 26 / 100, bxs = (W - bwid) / 2, fill = bwid * f->prog / 1000;
    for (int y = by; y < by + 3; y++) {
        if (y < y0 || y >= y1) continue;
        uint32_t *row = ib + (size_t)y * (size_t)W + bxs;
        for (int x = 0; x < bwid; x++) row[x] = vga_mix(row[x], x < fill ? 0x7AF0D2 : 0x164648, y == by + 1 ? 230 : 140);
    }
    if (!f->cap) return;
    int cy = by + H * 18 / 1080, cx = (W - f->cap_w) / 2;
    for (int y = cy; y < cy + f->cap_h; y++) {
        if (y < y0 || y >= y1 || y >= H) continue;
        uint32_t *row = ib + (size_t)y * (size_t)W;
        const uint32_t *src = f->cap + (size_t)(y - cy) * (size_t)f->cap_w;
        for (int x = 0; x < f->cap_w; x++) {
            int al = (int)(src[x] >> 16 & 255);
            if (al > 0 && cx + x >= 0 && cx + x < W) row[cx + x] = vga_mix(row[cx + x], 0xE6FFFB, al * 7 / 8);
        }
    }
}

/* ------------------------------------------------------------------ a frame */
static struct intro_frame fpar;

static void render_band(int part, int parts, void *arg)
{
    const struct intro_frame *f = arg;
    int y0, y1;
    smp_band(part, parts, H, &y0, &y1);
    if (iops_ok) iops->band(ib, y0, y1);
    else plain_band(y0, y1, f);
}

static void params(int t, int permille, int bar, int still, struct intro_frame *f)
{
    f->t = t;
    f->prog = permille;
    f->bar = bar;
    f->still = still;
    f->cap = cap_ready ? cap_px : 0;
    f->cap_w = cap_w;
    f->cap_h = cap_h;
}

/* the frame for f into ib, on all CPUs or this one */
static void render(struct intro_frame *f, int all_cpus)
{
    if (iops_ok) iops->prepare(f);
    if (all_cpus) smp_run(render_band, f);
    else render_band(0, 1, f);
}

static void present_band(int part, int parts, void *arg)
{
    (void)arg;
    int y0, y1;
    smp_band(part, parts, H, &y0, &y1);
    uint32_t *fb = vga_fb();
    int pitch = vga_fb_pitch();
    for (int y = y0; y < y1; y++) {
        uint32_t *d = fb + (size_t)y * (size_t)pitch;
        const uint32_t *s = ib + (size_t)y * (size_t)W;
        for (int x = 0; x < W; x++) d[x] = s[x];
    }
}

static void frame(int t, int all_cpus, int still)
{
    params(t, prog_permille, 1, still, &fpar);
    render(&fpar, all_cpus);
    if (all_cpus) smp_run(present_band, 0);
    else present_band(0, 1, 0);
    cur_t = t;
    nframes++;
}

/* ------------------------------------------------------------------ the clock and holds */
static void parse_holds(void)
{
    const char *v = kcmdline_get("intro.hold");
    nholds = 0;
    fade_hold = -1;
    if (!v) return;
    if (!strncmp(v, "fade:", 5)) { fade_hold = (int)kstrtol(v + 5, 0, 10); return; }
    while (*v && nholds < 8) {
        char *e;
        holds[nholds++] = (int)kstrtol(v, &e, 10);
        v = e;
        while (*v == ',') v++;
        if (e == v && *v && *v != ',') break;
    }
}

/* The animation clock follows real time (hurry times as fast), but a gap between two frames counts for at most
 * GAP_MAX ms: when CPU 0 draws a frame per intro_progress call and a boot step takes seconds (a big file read
 * over ATA PIO), the animation carries on from where the screen last showed it instead of jumping ahead. */
#define GAP_MAX 120
static int anim_now(void)
{
    uint64_t r = clock_ms(), d = r - clk_real;
    clk_real = r;
    clk_vt += (int)(d > GAP_MAX ? GAP_MAX : d) * hurry;
    return clk_vt;
}

static void wait_ms(int ms)
{
    uint64_t end = clock_ms() + (uint64_t)ms;
    while (clock_ms() < end) __asm__ volatile ("pause");
}

/* draw the frame for now; handles holds; returns the frame's time */
static int step(int all_cpus)
{
    int t = anim_now();
    if (hold_k < nholds && t >= holds[hold_k]) {
        int h = holds[hold_k++];
        frame(h, all_cpus, 0);
        klog(KLOG_INFO, "intro: hold t=%d", h);
        wait_ms(2000);
        held_ms += 2000;
        clk_real = clock_ms();
        clk_vt = h;
        t = h;
    } else frame(t, all_cpus, 0);
    if (!revealed && t >= (iops_ok ? iops->reveal_ms : 0)) { revealed = 1; klog(KLOG_INFO, "intro: reveal t=%d", t); }
    last_frame_ms = clock_ms();
    return t;
}

static void chime(void)
{
    if (revealed && !chimed && sound_ready()) {
        chimed = 1;
        if (sound_startup())
            sound_play_event(SOUND_EV_BOOT);
        else
            klog(KLOG_INFO, "sound: startup sound off");
    }
}

static void ap_loop(void *arg)
{
    (void)arg;
    while (!ap_stop) {
        uint64_t f0 = clock_ms();
        step(0);
        if (cur_t > 9000 && prog_permille >= 1000) break;
        while (!ap_stop && clock_ms() - f0 < FRAME_MS) __asm__ volatile ("pause");
    }
}

/* a screen of this size: ib and the look's tables */
static int screen_ready(void)
{
    if (ib && W == vga_w && H == vga_h) return 0;
    W = vga_w; H = vga_h;
    hy = H * 64 / 100;
    ib = kalloc_big((size_t)W * (size_t)H * 4);
    if (!ib) return -1;
    iops_ok = iops && iops->setup && (int)mod_call(iops_mod, (const void *)(uintptr_t)iops->setup, W, H, 0, 0) == 0;
    return 0;
}

/* ------------------------------------------------------------------ hooks */
void intro_begin(void)
{
    mod_boot_load("intro");                 /* the look (bootmods.h): its init registers it */
    if (screen_ready()) { dbg_print("intro: no memory, skipped\n"); return; }
    active = 1;
    t0_ms = clk_real = clock_ms();
    clk_vt = 0;
    parse_holds();
    klog(KLOG_INFO, "intro: start %dx%d, %s", W, H, iops_ok ? "the look of intro.ko" : "the plain screen (no intro.ko)");
    step(0);
}

/* kern.c, once the root is mounted: the build under the progress line; the look learns what comes next */
void intro_caption(const char *text)
{
    static int rooted;
    if (!active) return;
    if (!rooted++ && iops_ok && iops->rooted) mod_call(iops_mod, (const void *)(uintptr_t)iops->rooted, 0, 0, 0, 0);
    if (cap_ready || !text || !*text) return;
    int w = txt_w(text, 1) + 4, h = TXT_H(1) + 2;
    uint32_t *px = kmalloc((size_t)w * (size_t)h * 4);
    if (!px) return;
    for (int i = 0; i < w * h; i++) px[i] = 0xFF000000u;
    txt(px, w, h, 2, 1, text, 0xFFFFFFFFu, 1);
    cap_px = px;
    cap_w = w;
    cap_h = h;
    __asm__ volatile ("" ::: "memory");
    cap_ready = 1;
    klog(KLOG_INFO, "intro: caption \"%s\"", text);
}

void intro_progress(int permille, const char *step_name)
{
    if (!active) return;
    static int said = -1;               /* the wait for the desktop's first frame calls this every round */
    if (permille != said) klog(KLOG_INFO, "intro: step %s %d t=%u", step_name ? step_name : "?", permille, (unsigned)(clock_ms() - t0_ms));
    said = permille;
    if (permille > prog_permille) prog_permille = permille > 1000 ? 1000 : permille;
    if (ap_cpu < 0 && smp_cpus() > 1 && !smp_ok) {
        smp_ok = 1;
        int c = smp_spawn_ap(ap_loop, 0);
        if (c >= 0) { ap_cpu = c; klog(KLOG_INFO, "intro: animating on CPU %d", c); }
    }
    if (ap_cpu < 0 && clock_ms() - last_frame_ms >= 15) step(smp_ok);
    chime();
}

static const uint32_t *fade_desk;
static int fade_k, fade_ms;
static void fade_band(int part, int parts, void *arg)
{
    (void)arg;
    int y0, y1;
    smp_band(part, parts, H, &y0, &y1);
    uint32_t *fb = vga_fb();
    int pitch = vga_fb_pitch();
    if (iops_ok) { iops->fade(fb, pitch, ib, fade_desk, y0, y1, fade_k); return; }
    int s = smooth(fade_k) / 4;
    for (int y = y0; y < y1; y++) {
        uint32_t *d = fb + (size_t)y * (size_t)pitch;
        const uint32_t *a = ib + (size_t)y * (size_t)W, *b = fade_desk + (size_t)y * (size_t)vga_w;
        for (int x = 0; x < W; x++) d[x] = gfx_mix(a[x], b[x], s);
    }
}

static void fade_frame(int f)
{
    fade_k = f >= fade_ms ? 1024 : f * 1024 / fade_ms;
    if (smp_cpus() > 1) smp_run(fade_band, 0);
    else fade_band(0, 1, 0);
}

void intro_finish(void)
{
    if (!active) { vga_present_rect(0, 0, vga_w, vga_h); return; }
    parse_holds();                      /* the command line may only now be readable */
    hold_k = 0;
    while (hold_k < nholds && holds[hold_k] <= cur_t) hold_k++;
    if (ap_cpu >= 0) {
        ap_stop = 1;
        while (smp_ap_running(ap_cpu)) __asm__ volatile ("pause");
    }
    prog_permille = 1000;
    /* play the rest of the look (and any holds still due): three times as fast, the start is done */
    hurry = nholds ? 1 : 3;
    while (cur_t < ready_ms() || hold_k < nholds) {
        step(smp_cpus() > 1);
        chime();
        if (cur_t > 9000 || clock_ms() - t0_ms > 9000 + held_ms) break;
    }
    hurry = 1;
    if (!revealed) { revealed = 1; klog(KLOG_INFO, "intro: reveal t=%d", cur_t); }
    chime();
    if (nholds || fade_hold >= 0) frame(still_ms(), smp_cpus() > 1, 1);
    klog(KLOG_INFO, "intro: fade start t=%d", cur_t);
    fade_desk = vga_backbuf();
    fade_ms = iops_ok && iops->fade_ms > 0 ? iops->fade_ms : PLAIN_FADE_MS;
    uint64_t f0 = clock_ms();
    for (;;) {
        int f = (int)(clock_ms() - f0);
        if (fade_hold >= 0 && f >= fade_hold) {
            fade_frame(fade_hold);
            klog(KLOG_INFO, "intro: hold fade=%d", fade_hold);
            wait_ms(2000);
            f0 = clock_ms() - (uint64_t)fade_hold;
            fade_hold = -1;
            continue;
        }
        if (f >= fade_ms) break;
        fade_frame(f);
    }
    vga_present_rect(0, 0, vga_w, vga_h);
    active = 0;
    klog(KLOG_INFO, "intro: done %u ms", (unsigned)(clock_ms() - t0_ms));
    klog(KLOG_INFO, "intro: %d frames, %s", nframes, ap_cpu >= 0 ? "animated on an AP" : "drawn on CPU 0");
}

/* ------------------------------------------------------------------ the shutdown screen
 * power.c shows it when the machine powers off or restarts (power_request), while the safe shutdown runs: the
 * look's still picture (intro.ko's new world, or the plain sky), no progress line, with "Powering Off" or
 * "Restarting..." in the sky.  power.c then fades it to black with intro_shutdown_level, paced to the shutdown
 * sound and held dim until the disks are clean.  The fade is ordered-dithered (4 x 4 Bayer, 12-bit levels), so the
 * dark gradients do not band as they dim.  The desktop stops presenting while the screen is up
 * (wm_present_enable(0)); a display driver's hardware pointer gets an empty image.  Frames are drawn on every
 * CPU, like the intro's fade (busy CPUs sit out). */
static struct intro_frame sd_par;
static int sd_level, sd_on;
static const uint32_t sd_no_pointer[1] = { 0 };

static void sd_band(int part, int parts, void *arg)
{
    static const uint16_t bayer[16] = { 0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5 };
    (void)arg;
    int y0, y1;
    smp_band(part, parts, H, &y0, &y1);
    uint32_t *fb = vga_fb();
    int pitch = vga_fb_pitch();
    uint32_t k = (uint32_t)sd_level;                /* 0..4096 */
    for (int y = y0; y < y1; y++) {
        uint32_t *d = fb + (size_t)y * (size_t)pitch;
        const uint32_t *s = ib + (size_t)y * (size_t)W;
        const uint16_t *bz = bayer + (y & 3) * 4;
        if (k >= 4096) {
            for (int x = 0; x < W; x++) d[x] = s[x];
            continue;
        }
        for (int x = 0; x < W; x++) {
            uint32_t c = s[x], e = (uint32_t)bz[x & 3] * 256 + 128;
            uint32_t r = ((c >> 16 & 255) * k + e) >> 12, g = ((c >> 8 & 255) * k + e) >> 12, b = ((c & 255) * k + e) >> 12;
            d[x] = r << 16 | g << 8 | b;
        }
    }
}

static void sd_present(int level)
{
    sd_level = level;
    if (smp_cpus() > 1) smp_run(sd_band, 0);
    else sd_band(0, 1, 0);
}

/* where the heading goes: the look says (in its sky), else where the old logo's wordmark ended */
static int head_y(void)
{
    return iops_ok && iops->text_y > 0 ? H * iops->text_y / 1000 : H * 50 / 100;
}

/* Draw the screen at full brightness.  0, or -1 (the boot intro still owns the screen, or no memory): the
 * screen is left as it is. */
int intro_shutdown_show(int reboot)
{
    if (active || sd_on || !vga_fb() || vga_w <= 0 || vga_h <= 0) return -1;
    uint64_t t0 = clock_ms();
    if (screen_ready()) { klog(KLOG_WARN, "intro: no memory for the shutdown screen"); return -1; }
    params(still_ms(), 1000, 0, 1, &sd_par);                /* no progress line */
    render(&sd_par, smp_cpus() > 1);
    const char *msg = reboot ? "Restarting..." : "Powering Off";
    int lh = TXT_H(2), tx = (W - txt_w(msg, 2)) / 2, ty = head_y();
    (void)lh;
    txt(ib, W, H, tx, ty + 2, msg, 0x8C041618u, 2);
    txt(ib, W, H, tx, ty, msg, 0xFFE6FFFBu, 2);
    vga_hw_cursor(sd_no_pointer, 1, 1, 0, 0, 0, 0);
    wm_present_enable(0);
    sd_on = 1;
    sd_present(4096);
    klog(KLOG_INFO, "intro: shutdown screen \"%s\" %dx%d in %u ms", reboot ? "Restarting" : "Powering Off",
         W, H, (unsigned)(clock_ms() - t0));
    return 0;
}

/* The status screen (the installer now, Recovery Mode later): the look's still picture with its progress line at
 * permille (-1: none), a heading and a line in the sky.  Call again for every change; intro_shutdown_end gives the
 * screen back.  0, or -1 as above. */
int intro_status_detail(const char *head, const char *line, int permille, const char *const *det, int ndet);
int intro_status(const char *head, const char *line, int permille)
{
    return intro_status_detail(head, line, permille, 0, 0);
}

/* the same with detail lines under the horizon (small font; the first four bright) */
int intro_status_detail(const char *head, const char *line, int permille, const char *const *det, int ndet)
{
    if (active || !vga_fb() || vga_w <= 0 || vga_h <= 0) return -1;
    if (screen_ready()) return -1;
    params(still_ms(), permille < 0 ? 0 : permille > 1000 ? 1000 : permille, permille >= 0, 1, &sd_par);
    render(&sd_par, smp_cpus() > 1);
    int lh = TXT_H(2), ty = head_y();
    const char *t[2] = { head, line };
    for (int i = 0; i < 2; i++) {
        if (!t[i] || !*t[i]) continue;
        int sc = i ? 1 : 2, tx = (W - txt_w(t[i], sc)) / 2, y = i ? ty + lh + 10 : ty;
        txt(ib, W, H, tx, y + 2, t[i], 0x8C041618u, sc);
        txt(ib, W, H, tx, y, t[i], i ? 0xFFC4ECE8u : 0xFFE6FFFBu, sc);
    }
    int ls = TXT_H(1) + 4, dy = hy + 24, dw = 0;
    for (int i = 0; i < ndet; i++) if (det[i]) { int w = txt_w(det[i], 1); if (w > dw) dw = w; }
    int dx = (W - dw) / 2;
    if (ndet > 0) fill_round(ib, W, H, dx - 16, dy - 10, dw + 32, ndet * ls + 16, 8, 0x96041416u);
    for (int i = 0; i < ndet && dy + ls < H; i++, dy += ls)
        if (det[i]) txt(ib, W, H, dx, dy, det[i], i < 4 ? 0xFFE6FFFBu : 0xFFA0CCC8u, 1);
    if (!sd_on) { vga_hw_cursor(sd_no_pointer, 1, 1, 0, 0, 0, 0); wm_present_enable(0); sd_on = 1; }
    sd_present(4096);
    return 0;
}

/* The screen at brightness k (0 black .. 4096 full); power.c times it. */
void intro_shutdown_level(int k)
{
    if (!sd_on) return;
    sd_present(k < 0 ? 0 : k > 4096 ? 4096 : k);
}

/* The power-off did not happen: give the screen back to the desktop. */
void intro_shutdown_end(void)
{
    if (!sd_on) return;
    sd_on = 0;
    wm_present_enable(1);
}
