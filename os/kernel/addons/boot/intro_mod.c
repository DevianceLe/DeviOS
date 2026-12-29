/* intro_mod.c -- intro-universe: THE MODULE intro (intro.ko), the boot intro's look.
 *
 * universe.c draws it (see there for the sequence: a drop of light falls into dark water, its ripple opens a new
 * universe, a galaxy forms, its heart becomes the sun of a world that rises out of a sea and settles into the
 * desktop's own picture; the hand-over is a wave of the sun's light).  The core's intro.c plays it
 * (introops.h): the clock, the AP, the hand-over's timing, the words of the shutdown and status screens.
 *
 * WHERE IT COMES FROM: the core's own image (bootmods.h), loaded by name by intro_begin, before the first frame.
 * It stays (MOD_F_STAYS): the shutdown and status screens draw its scene.  A new look is a new intro.ko: the
 * boot bundle changes, not the core; it shows at the next start (dv-software never restarts for it).
 *
 * ITS COLOURS are the same on every machine and for every account ("Have a universal boot startup and
 * shutdown not based on the appearance color"): universe.c's pal_universal.  The desktop's picture is the same scene
 * in the machine's own colour (dv-compositor), so the hand-over's wave recolours the horizon into it as it passes;
 * the sign-in screen stays Purple.  rooted() (once the root is mounted) adds /proc/intro and the build to the title
 * "DeviOS" (the release file's number and point, as people see it: "DeviOS · Build 293.1").
 *
 * THE SHUTDOWN (machine-color, the owner: "also animate the shutdown as well"): power.ko finds intro_sd_frame with
 * mod_symbol and calls it for each frame of the safe shutdown instead of the core's still picture; universe.c plays
 * the story backwards (uv_sd_prepare).  It draws into its own buffer and puts it on the screen at the brightness
 * power.ko says, on every CPU that is free (smp_run; busy ones sit out), so the shutdown's steps never wait for it. */
#include "module.h"
#include "klib.h"
#include "debug.h"
#include "vfs.h"
#include "bootmods.h"           /* MOD_F_STAYS */
#include "introops.h"
#include "vga.h"
#include "smp.h"
#include "names.h"              /* NOW_RELEASE */
#include "ptext.h"
#include "clock.h"

int recovery_safe(void);        /* recovery.h: a safe start has the default look */

static void *uv_alloc(size_t n) { return kmalloc(n); }
static void uv_free(void *p) { if (p) kmfree(p); }

#include "universe.c"

/* the value of key= in a file of name=value lines (or of one line with several), into out; 0: found */
static int conf_value(const char *text, const char *key, char *out, size_t cap)
{
    size_t kl = strlen(key);
    for (const char *p = text; p && *p; ) {
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
        if (!strncmp(p, key, kl) && p[kl] == '=') {
            p += kl + 1;
            size_t n = 0;
            while (p[n] && p[n] != '\n' && p[n] != '\r' && p[n] != ' ' && n + 1 < cap) { out[n] = p[n]; n++; }
            out[n] = 0;
            return 0;
        }
        while (*p && *p != '\n' && *p != ' ') p++;
    }
    return -1;
}

static int file_value(const char *path, const char *key, char *out, size_t cap)
{
    void *d = 0;
    size_t n = 0;
    if (vfs_read_all(path, &d, &n, 16384) || !d) return -1;
    int r = conf_value((const char *)d, key, out, cap);
    kmfree(d);
    return r;
}

/* the build as people see it, from the release file: "* Build 293.1" ('*': the title's middle dot); 0: no number */
static int build_words(char *out, size_t cap)
{
    char v[24];
    int num = 0, pt = 0;
    if (!file_value(NOW_RELEASE, "number", v, sizeof v)) num = (int)kstrtol(v, 0, 10);
    if (!file_value(NOW_RELEASE, "point", v, sizeof v)) pt = (int)kstrtol(v, 0, 10);
    if (num <= 0) return 0;
    if (pt > 0) ksnprintf(out, cap, "* Build %d.%d", num, pt);
    else ksnprintf(out, cap, "* Build %d", num);
    return 1;
}

/* ------------------------------------------------------------------ /proc/intro: where the hand-over is
 * The desktop arrives after the intro's wave (machine-color, the owner: "want it to animate into the desktop"): dv-shell
 * and dv-login read this to start their part (the taskbar slides up, the icons fall in; the sign-in panel rises) while
 * the wave runs, not behind the intro and not seconds later.
 *   state rest|wave|done     the intro still plays / its wave of the sun's light runs / the desktop's frames show
 *   since N                  ms since the wave began (0 at rest)
 *   fade N                   how long the wave takes, ms */
static volatile uint64_t hand_t0;       /* clock_ms at the wave's first frame */
static volatile int hand_k;             /* the wave's progress 0..1024 */

static void i_fade(uint32_t *dst, int pitch, const uint32_t *from, const uint32_t *to, int y0, int y1, int k)
{
    if (!hand_t0) hand_t0 = clock_ms();
    if (k > hand_k) hand_k = k;
    uv_fade(dst, pitch, from, to, y0, y1, k);
}

static void intro_text(struct ptext *t)
{
    uint64_t t0 = hand_t0, since = t0 ? clock_ms() - t0 : 0;
    ptext_printf(t, "state %s\nsince %u\nfade %d\n", !t0 ? "rest" : hand_k >= 1024 || since >= T_FADE ? "done" : "wave",
                 (unsigned)since, T_FADE);
}
static struct ptext_file intro_file = { "/proc/intro", intro_text, 0, 0, 0 };
static struct module *i_self;

static void rooted(void)
{
    char b[40];
    static int filed;
    if (!filed++) ptext_add(&intro_file, i_self);
    if (recovery_safe()) klog(KLOG_INFO, "intro: look universal (a safe start)");
    else klog(KLOG_INFO, "intro: look universal");
    if (build_words(b, sizeof b)) {
        uv_build_words(b);
        klog(KLOG_INFO, "intro: title \"DeviOS %s\"", b + 2);
    }
}

/* ------------------------------------------------------------------ the shutdown's frames (power.ko) */
static uint32_t *sd_buf;
static int sd_level, sd_said;

static void sd_band(int part, int parts, void *arg)
{
    static const uint16_t bayer[16] = { 0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5 };
    (void)arg;
    int y0 = H * part / parts, y1 = H * (part + 1) / parts;
    uv_band(sd_buf, y0, y1);
    uint32_t *fb = vga_fb();
    int pitch = vga_fb_pitch();
    uint32_t k = (uint32_t)sd_level;
    for (int y = y0; y < y1; y++) {
        uint32_t *d = fb + (size_t)y * (size_t)pitch;
        const uint32_t *s = sd_buf + (size_t)y * (size_t)W;
        const uint16_t *bz = bayer + (y & 3) * 4;
        if (k >= 4096) { memcpy(d, s, (size_t)W * 4); continue; }
        for (int x = 0; x < W; x++) {                                   /* dimmed, ordered-dithered as the core's */
            uint32_t c = s[x], e = (uint32_t)bz[x & 3] * 256 + 128;
            d[x] = (((c >> 16 & 255) * k + e) >> 12) << 16 | (((c >> 8 & 255) * k + e) >> 12) << 8 | (((c & 255) * k + e) >> 12);
        }
    }
}

/* power.ko, each frame of the safe shutdown once the core's screen is up (intro_shutdown_show): the story at t of a
 * shutdown planned to take total ms, at brightness level (0..4096).  0, or -1: not drawn (power.ko goes on with the
 * core's still picture) */
int intro_sd_frame(uint32_t t, uint32_t total, int level, int reboot)
{
    if (!vga_fb() || vga_w <= 0 || vga_h <= 0) return -1;
    if ((!setup_done || W != vga_w || H != vga_h) && uv_setup(vga_w, vga_h)) return -1;
    if (!sd_buf) {
        sd_buf = uv_alloc((size_t)W * (size_t)H * 4);
        if (!sd_buf || uv_sd_begin(reboot)) return -1;
    }
    int s = total ? (int)((uint64_t)t * S_STORY / total) : (int)t;
    uv_sd_prepare(s);
    sd_level = level < 0 ? 0 : level > 4096 ? 4096 : level;
    if (smp_cpus() > 2) smp_run(sd_band, 0);
    else sd_band(0, 1, 0);
    if (!sd_said++) klog(KLOG_INFO, "intro: the shutdown animates (%s, %u ms)", reboot ? "restart" : "power off", (unsigned)total);
    return 0;
}
MOD_EXPORT(intro_sd_frame);

static const struct intro_ops i_ops = {
    .size = sizeof (struct intro_ops),
    .setup = uv_setup,
    .prepare = uv_prepare,
    .band = uv_band,
    .fade = i_fade,
    .rooted = rooted,
    .reveal_ms = T_BURST,
    .ready_ms = T_REST,
    .rest_ms = T_REST,
    .fade_ms = T_FADE,
    .text_y = 225,
};

static int i_init(struct module *self) { i_self = self; return intro_ops_register(self, &i_ops); }

MOD_INFO_BEGIN("intro", "1.0", "the boot intro's look: a new universe")
    .init = i_init,
    .flags = MOD_F_STAYS,
MOD_INFO_END
