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
 * THE LOOK OF WHAT COMES NEXT (rooted, once the root is mounted): the sign-in screen at the start is always
 * Purple's (dv-login); else the account that signs in by itself (login.auto=, or account 1): the accent of its own
 * ui.conf, else of the computer's /etc/devios/ui.conf, as the desktop will have it (kernel/ui_app.c): an accent the
 * account has not chosen is the computer's colour (machine-color, kernel/machcolor.h; teal on the test laptop).  Teal
 * stays teal.  The log names no account, only its number.  Then the build joins the title "DeviOS" (the release
 * file's number and point, as people see it: "DeviOS · Build 293.1").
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
#include "machcolor.h"          /* machine-color: the computer's own colour */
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

static int on_word(const char *v) { return !strcmp(v, "1") || !strcmp(v, "yes") || !strcmp(v, "on") || !strcmp(v, "true"); }

/* /etc/devios/accounts: name:uid:admin:home:...; the home of `name` (or of the first account when name is ""), and
 * its number from 1; 0: none */
static int account_home(const char *name, char *home, size_t cap)
{
    void *d = 0;
    size_t n = 0;
    int k = 0, found = 0;
    if (vfs_read_all("/etc/devios/accounts", &d, &n, 65536) || !d) return 0;
    for (char *l = d, *e; l && *l && !found; l = e) {
        e = strchr(l, '\n');
        if (e) *e++ = 0;
        if (!*l || *l == '#') continue;
        k++;
        char *f[5] = { l, 0, 0, 0, 0 };
        for (int i = 1; i < 5 && f[i - 1]; i++) {
            char *c = strchr(f[i - 1], ':');
            if (c) { *c = 0; f[i] = c + 1; }
        }
        if (!f[3]) continue;
        if (*name && strcmp(f[0], name)) continue;
        char *c = strchr(f[3], ':');
        if (c) *c = 0;
        strlcpy(home, f[3], cap);
        found = k;
    }
    kmfree(d);
    return found;
}

static uint32_t hexval(const char *s)
{
    uint32_t v = 0;
    if (*s == '#') s++;
    for (int i = 0; i < 6 && *s; i++, s++) {
        int c = *s, h = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (h < 0) return MC_TEAL;
        v = v << 4 | (uint32_t)h;
    }
    return v;
}

/* the accent a ui.conf gives, as ui_theme_init reads it: its own accent, or the computer's colour (no accent, the
 * mark accent.machine=1, a file older than style 2, or the teal default a style-2 file wrote out); -1: no file */
static int conf_accent(const char *path, uint32_t machine, uint32_t *accent, int *own)
{
    void *d = 0;
    size_t n = 0;
    char v[64];
    if (vfs_read_all(path, &d, &n, 16384) || !d) return -1;
    const char *t = d;
    int style = conf_value(t, "style", v, sizeof v) ? 1 : (int)hexval(v);
    int mach = !conf_value(t, "accent.machine", v, sizeof v) && v[0] == '1';
    int has = !conf_value(t, "accent", v, sizeof v);
    uint32_t a = has ? hexval(v) : 0;
    kmfree(d);
    *own = has && !mach && style >= 2 && !(style < 3 && a == MC_TEAL);
    *accent = *own ? a : machine;
    return 0;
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

static void look_of_next(void);
static void rooted(void)
{
    char b[40];
    static int filed;
    if (!filed++) ptext_add(&intro_file, i_self);
    if (build_words(b, sizeof b)) {
        uv_build_words(b);
        klog(KLOG_INFO, "intro: title \"DeviOS %s\"", b + 2);
    }
    look_of_next();
}

static void look_of_next(void)
{
    char v[64], autoname[40] = "", home[160], path[200];
    if (recovery_safe()) { klog(KLOG_INFO, "intro: look teal (a safe start)"); return; }
    int at_start = 0;
    if (!file_value("/etc/devios/login.conf", "login.at_start", v, sizeof v) || !file_value("/etc/devios/login.conf", "at_start", v, sizeof v))
        at_start = on_word(v);
    if (file_value("/etc/devios/login.conf", "login.auto", autoname, sizeof autoname))
        file_value("/etc/devios/login.conf", "auto", autoname, sizeof autoname);
    int acct = autoname[0] ? account_home(autoname, home, sizeof home) : 0;
    if (at_start && !acct) {                                            /* the sign-in screen comes first: Purple's dusk */
        uv_look(0xA855D9);
        klog(KLOG_INFO, "intro: look Purple (the sign-in screen comes next)");
        return;
    }
    if (!acct) acct = account_home("", home, sizeof home);             /* account 1 signs in by itself */
    uint32_t machine = mc_machine(0), accent = machine;
    int own = 0, got = -1;
    if (acct) {                                                         /* its own file goes to /etc at its sign-in */
        ksnprintf(path, sizeof path, "%s/.config/devios/ui.conf", home);
        got = conf_accent(path, machine, &accent, &own);
    }
    if (got) got = conf_accent("/etc/devios/ui.conf", machine, &accent, &own);
    if (got) { accent = machine; own = 0; }
    accent &= 0xFFFFFF;
    if (accent == MC_TEAL) { klog(KLOG_INFO, "intro: look teal%s", own ? "" : " (the computer's colour)"); return; }
    uv_look(accent);
    if (!own) klog(KLOG_INFO, "intro: look the computer's colour #%06X", (unsigned)accent);
    else if (acct) klog(KLOG_INFO, "intro: look accent #%06X (account %d)", (unsigned)accent, acct);
    else klog(KLOG_INFO, "intro: look accent #%06X", (unsigned)accent);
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
