/* wm_stats.c -- the desktop's
 * top-right corner text in dv-compositor.
 *
 * "DeviOS Build N" and a few quiet lines under it: the frames per second,
 * CPU, the CPU clock, memory, uptime and the network rates.  Once a second,
 * while the text is shown (Settings > Appearance "Show build and stats",
 * stats= in /etc/devios/desktop.conf), this file samples them itself from
 * the kernel's Linux-style files (/proc/stat, /proc/cpumhz, /proc/meminfo,
 * /proc/uptime, /proc/net/dev; the build from /etc/devios-release) and
 * counts its own presents for the frame rate; the kernel no longer does
 * (kernel/wmstat.c is gone).  It draws the lines into a small ARGB buffer of
 * its own and damages only that rectangle.  It sits at the wallpaper's
 * level: wm.c compose_rect lays it over the wallpaper before any layer.
 *
 * Every 30 s it logs where the frames' time went ("wm: perf ..."). */
#include "../login/simple.h"
#include "buildnum.h"
#include "ui.h"
#include "ui_priv.h"
#include "klib.h"
#include "clock.h"
#include "comp.h"
#include "names.h"

#define ST_W      300                 /* buffer width: the CPU line with 8 cores fits */
#define ST_LINES  8
#define ST_MARGIN 12

static uint32_t *st_px;               /* ST_W x st_h, ARGB, 0 = clear */
static int st_h;
static struct ui_rect st_r;           /* on the screen; w 0 = nothing shown */
static int st_frames;
/* wm_compose, after a present: count it unless its only damage was this corner */
void wm_stats_frame(const struct ui_rect *job, int n)
{
    for (int i = 0; i < n; i++) {
        const struct ui_rect *j = &job[i];
        if (!st_r.w || j->x < st_r.x || j->y < st_r.y || j->x + j->w > st_r.x + st_r.w || j->y + j->h > st_r.y + st_r.h) {
            st_frames++;
            return;
        }
    }
}

/* compose_rect, right after the wallpaper (any CPU: reads st_px only) */
int wm_stats_rect(struct ui_rect *r) { *r = st_r; return st_r.w > 0; }

void wm_stats_paint(uint32_t *bb, int stride, const struct ui_rect *r)
{
    struct ui_rect c;
    if (!st_r.w || !st_px || !ui_rect_isect(&c, &st_r, r)) return;
    struct gfx_blit b = { st_px, ST_W, 1, ST_W, st_r.h, st_r.x, st_r.y, st_r.w, st_r.h, 0, 256 };
    gfx_blit_layer(bb, stride, &c, &b);
}

/* the lines (n 0: hide) */
static void wm_stats_lines(const char *lines, int n)
{
    if (n <= 0) {
        if (st_r.w) wm_damage(st_r.x, st_r.y, st_r.w, st_r.h);
        st_r.w = 0;
        return;
    }
    if (n > ST_LINES) n = ST_LINES;
    char ln[ST_LINES][72];
    for (int i = 0; i < n; i++) { memcpy(ln[i], lines + i * 72, 72); ln[i][71] = 0; }
    const struct font *f = ui_font(UI_FONT_SMALL);
    int lh = ui_font_height(f) + 1, hh = n * lh + 4;
    if (!st_px || hh > st_h) {
        uint32_t *p = kmalloc((size_t)ST_W * (size_t)hh * 4);
        if (!p) return;
        if (st_px) kmfree(st_px);
        st_px = p;
        st_h = hh;
    }
    ui_gc g;
    gfx_gc_init(&g, st_px, ST_W, ST_W, hh, 1);
    gfx_clear(&g, 0, 0, ST_W, hh, 0);
    int light = !ui_cur_theme.dark && !wm_wallpaper_is_image();
    ui_color fg = light ? 0xD0301848 : 0xD8FFFFFF, dim = light ? 0xA8301848 : 0xA8FFFFFF;
    ui_color sh = light ? 0x50FFFFFF : 0x60000000;
    for (int i = 0; i < n; i++) {
        int w = ui_text_width(f, ln[i], -1), x = ST_W - 3 - w, y = 1 + i * lh;
        ui_text(&g, f, x + 1, y + 1, ln[i], -1, sh);
        ui_text(&g, f, x, y, ln[i], -1, i ? dim : fg);
    }
    struct ui_rect old = st_r;
    st_r.x = wm_screen_w() - ST_MARGIN - ST_W;
    st_r.y = ST_MARGIN;
    st_r.w = ST_W;
    st_r.h = hh;
    if (old.w && (old.x != st_r.x || old.y != st_r.y || old.h != st_r.h)) wm_damage(old.x, old.y, old.w, old.h);
    wm_damage(st_r.x, st_r.y, st_r.w, st_r.h);
}

/* ------------------------------------------------------------ sampling */
#define ST_CPUS 64
static long st_num = -1;              /* the build number, -1 unknown */
static long st_pt;                    /* its point release: Build 289.3 (0: none) */
static char st_id[16];                /* build=<id> when there is no number */
static uint64_t st_next_ms, st_rel_ms, st_conf_ms, st_last_us, st_rx, st_tx;
static uint64_t st_busy[ST_CPUS];     /* each CPU's busy time (/proc/stat, 1/100 s) at the last sample */
static int st_fr, st_was, st_on = -1;

static char *st_file(const char *path, size_t max)
{
    void *d = 0;
    size_t n = 0;
    if (vfs_read_all(path, &d, &n, max) || !d) return 0;
    return d;
}

static void st_read_release(void)
{
    st_num = -1;
    st_pt = 0;
    st_id[0] = 0;
    char *d = st_file(NOW_RELEASE, 4096);
    if (!d && NAMES_MOVED) d = st_file(OLD_RELEASE, 4096);
    for (const char *l = d; l && *l; ) {
        if (!strncmp(l, "number=", 7)) st_num = kstrtol(l + 7, 0, 10);
        else if (!strncmp(l, "point=", 6)) st_pt = kstrtol(l + 6, 0, 10);
        else if (!strncmp(l, "build=", 6)) {
            size_t k = 0;
            for (const char *v = l + 6; *v && *v != '\n' && *v != '\r' && *v != ' ' && k < 10; v++) st_id[k++] = *v;
            st_id[k] = 0;
        }
        l = strchr(l, '\n');
        if (l) l++;
    }
    if (d) kmfree(d);
}

/* desktop.conf's stats= (Settings writes it through the kernel's /proc/devctl) */
static int st_shown(uint64_t now)
{
    if (st_on >= 0 && now < st_conf_ms) return st_on;
    st_conf_ms = now + 2000;
    st_on = 1;
    char *d = st_file(NOW_ETC_DIR "/desktop.conf", 1024);
    if (d) {
        const char *s = strstr(d, "stats=");
        if (s && (s == d || s[-1] == '\n')) st_on = s[6] != '0';
        kmfree(d);
    }
    struct sd_conf c;                                 /* the Simple desktop of the account on the screen: no corner text */
    sd_load_current(&c, 0, 0);
    if (c.simple) st_on = 0;
    return st_on;
}

static int st_size(char *o, size_t cap, uint64_t mb)
{
    if (mb >= 1024) return ksnprintf(o, cap, "%llu.%llu GB", (unsigned long long)(mb / 1024), (unsigned long long)(mb % 1024 * 10 / 1024));
    return ksnprintf(o, cap, "%llu MB", (unsigned long long)mb);
}

static int st_rate(char *o, size_t cap, uint64_t bps)
{
    if (bps < 1024) return ksnprintf(o, cap, "%llu B/s", (unsigned long long)bps);
    if (bps < 1024 * 1024)
        return ksnprintf(o, cap, "%llu.%llu KB/s", (unsigned long long)(bps / 1024), (unsigned long long)(bps % 1024 * 10 / 1024));
    return ksnprintf(o, cap, "%llu.%llu MB/s", (unsigned long long)(bps >> 20), (unsigned long long)((bps & 0xFFFFF) * 10 >> 20));
}

/* the n-th number after `key` on its line, 0 when absent */
static uint64_t st_field(const char *t, const char *key, int nth)
{
    size_t kl = strlen(key);
    for (const char *l = t; l && *l; ) {
        if (!strncmp(l, key, kl)) {
            const char *p = l + kl;
            uint64_t v = 0;
            for (int i = 0; i <= nth; i++) {
                while (*p == ' ' || *p == '\t' || *p == ':') p++;
                if (*p < '0' || *p > '9') return 0;
                char *e;
                v = kstrtoull(p, &e, 10);
                p = e;
            }
            return v;
        }
        l = strchr(l, '\n');
        if (l) l++;
    }
    return 0;
}

/* wm_tick: once a second, the lines (none while hidden) */
static void st_sample(void)
{
    uint64_t now = clock_ms();
    if (now < st_next_ms) return;
    st_next_ms = now + 1000;
    if (!st_shown(now)) {
        if (st_was) wm_stats_lines(0, 0);
        st_was = 0;
        return;
    }
    if (now >= st_rel_ms) { st_read_release(); st_rel_ms = now + 5000; }
    uint64_t us = clock_us(), el = us - st_last_us;
    if (!el) el = 1;
    char ln[ST_LINES][72];
    int nl = 0;
    if (st_num >= 0) { char x[24]; ksnprintf(ln[nl++], 72, "DeviOS Build %s", build_num(x, sizeof x, (int)st_num, (int)st_pt)); }
    else if (st_id[0]) ksnprintf(ln[nl++], 72, "DeviOS build %s", st_id);
    else ksnprintf(ln[nl++], 72, "DeviOS");
    int fr = st_frames - st_fr;
    st_fr = st_frames;
    ksnprintf(ln[nl++], 72, "%d fps", st_was ? (int)(((uint64_t)fr * 1000000 + el / 2) / el) : 0);

    /* /proc/stat: "cpuN user nice system idle ..." in 1/100 s; busy = user + nice + system */
    char *d = st_file("/proc/stat", 16384);
    if (d) {
        int pct[ST_CPUS], nc = 0, sum = 0;
        for (const char *l = d; l && *l && nc < ST_CPUS; ) {
            if (!strncmp(l, "cpu", 3) && l[3] >= '0' && l[3] <= '9') {
                char *e;
                int c = (int)kstrtol(l + 3, &e, 10);
                uint64_t v[3] = { 0, 0, 0 };
                const char *p = e;
                for (int i = 0; i < 3; i++) { while (*p == ' ') p++; v[i] = kstrtoull(p, &e, 10); p = e; }
                if (c == nc) {
                    uint64_t b = v[0] + v[1] + v[2], db = st_last_us && b >= st_busy[c] ? b - st_busy[c] : 0;
                    st_busy[c] = b;
                    pct[c] = (int)(db * 1000000 / el);     /* (db / 100 s) / (el / 1e6 s) * 100 % */
                    if (pct[c] > 100) pct[c] = 100;
                    sum += pct[c];
                    nc++;
                }
            }
            l = strchr(l, '\n');
            if (l) l++;
        }
        kmfree(d);
        if (nc) {
            int k = ksnprintf(ln[nl], 72, "CPU %d%%", sum / nc);
            if (nc > 1 && nc <= 8) {
                k += ksnprintf(ln[nl] + k, 72 - (size_t)k, "  (");
                for (int c = 0; c < nc; c++) k += ksnprintf(ln[nl] + k, 72 - (size_t)k, c ? " %d" : "%d", pct[c]);
                ksnprintf(ln[nl] + k, 72 - (size_t)k, ")");
            } else if (nc > 8) ksnprintf(ln[nl] + k, 72 - (size_t)k, "  of %d cores", nc);
            nl++;
        }
    }
    if ((d = st_file("/proc/cpumhz", 1024))) {   /* every core's average; no file or no sample: no line */
        long mhz = kstrtol(d, 0, 10);
        if (mhz > 0 && mhz < 100000) ksnprintf(ln[nl++], 72, "CPU %ld.%ld GHz", (mhz + 50) / 1000, (mhz + 50) / 100 % 10);
        kmfree(d);
    }
    if ((d = st_file("/proc/meminfo", 4096))) {
        uint64_t tot = st_field(d, "MemTotal:", 0) >> 10, av = st_field(d, "MemAvailable:", 0) >> 10;
        kmfree(d);
        if (tot) {
            char a[24], b[24];
            st_size(a, sizeof a, av < tot ? tot - av : 0);
            st_size(b, sizeof b, tot);
            ksnprintf(ln[nl++], 72, "Mem %s / %s", a, b);
        }
    }
    if ((d = st_file("/proc/uptime", 256))) {
        uint64_t up = kstrtoull(d, 0, 10);
        kmfree(d);
        if (up >= 86400)
            ksnprintf(ln[nl++], 72, "Up %llud %llu:%02llu:%02llu", (unsigned long long)(up / 86400), (unsigned long long)(up / 3600 % 24),
                      (unsigned long long)(up / 60 % 60), (unsigned long long)(up % 60));
        else
            ksnprintf(ln[nl++], 72, "Up %llu:%02llu:%02llu", (unsigned long long)(up / 3600), (unsigned long long)(up / 60 % 60),
                      (unsigned long long)(up % 60));
    }
    if ((d = st_file("/proc/net/dev", 16384))) {  /* "  name: rx_bytes ... (8 rx fields) tx_bytes ..." */
        uint64_t rx = 0, tx = 0;
        int ni = 0;
        for (const char *l = d; l && *l; ) {
            const char *c = strchr(l, ':'), *nlp = strchr(l, '\n');
            if (c && (!nlp || c < nlp)) {
                const char *nm = l;
                while (*nm == ' ') nm++;
                if (strncmp(nm, "lo:", 3)) {
                    const char *p = c + 1;
                    char *e;
                    for (int i = 0; i < 9; i++) {
                        while (*p == ' ') p++;
                        uint64_t v = kstrtoull(p, &e, 10);
                        p = e;
                        if (i == 0) rx += v;
                        if (i == 8) tx += v;
                    }
                    ni++;
                }
            }
            l = nlp ? nlp + 1 : 0;
        }
        kmfree(d);
        if (ni) {
            uint64_t dr = st_last_us && rx >= st_rx ? (rx - st_rx) * 1000000 / el : 0;
            uint64_t dt = st_last_us && tx >= st_tx ? (tx - st_tx) * 1000000 / el : 0;
            st_rx = rx; st_tx = tx;
            char a[24], b[24];
            st_rate(a, sizeof a, dr);
            st_rate(b, sizeof b, dt);
            ksnprintf(ln[nl++], 72, "Net down %s  up %s", a, b);
        }
    }
    st_last_us = us;
    wm_stats_lines(&ln[0][0], nl);
    st_was = 1;
}

/* wm_tick: where the frames' time goes (wm.statlog=off: none; wm.statlog=1:
 * every second) */
void wm_stats_tick(void)
{
    st_sample();
    extern uint32_t wl_commits_total;
    extern uint64_t wl_copy_us, wm_compose_cpu_us, wm_paint_us, wm_present_us, wl_cb_n, wl_cb_lat_ms;
    static uint64_t next, t0, s_cm, s_pt, s_cp, s_pr, s_cn, s_cl;
    static uint32_t s_wc, fr;
    static int sl = -2;
    uint64_t now = clock_ms();
    if (sl == -2) {
        const char *v = kcmdline_get("wm.statlog");
        sl = v ? (int)kcmdline_int("wm.statlog", 0) : 0;
        if ((v && v[0] == 'o') || sl < 0) sl = -1;
    }
    if (sl < 0 || now < next) return;
    if (!next) next = now;
    uint64_t span = sl > 0 ? 1000 : 30000;
    if (t0) {
        uint64_t ms = now - t0 ? now - t0 : 1, cn = wl_cb_n - s_cn, fr_n = (uint64_t)(st_frames - (int)fr);
        klog(KLOG_INFO, "wm: perf %llus: fps %llu; wl commits %llu/s, frame callbacks %llu/s %llu ms after the commit; "
             "ms/s: wl copy %llu, paint %llu, compose %llu, present %llu; ms a frame: %llu.%llu",
             (unsigned long long)(ms / 1000), (unsigned long long)(fr_n * 1000 / ms),
             (unsigned long long)((uint64_t)(wl_commits_total - s_wc) * 1000 / ms), (unsigned long long)(cn * 1000 / ms),
             (unsigned long long)(cn ? (wl_cb_lat_ms - s_cl) / cn : 0),
             (unsigned long long)((wl_copy_us - s_cp) / ms), (unsigned long long)((wm_paint_us - s_pt) / ms),
             (unsigned long long)((wm_compose_cpu_us - s_cm) / ms), (unsigned long long)((wm_present_us - s_pr) / ms),
             (unsigned long long)(fr_n ? (wm_compose_cpu_us - s_cm) / fr_n / 1000 : 0),
             (unsigned long long)(fr_n ? (wm_compose_cpu_us - s_cm) / fr_n / 100 % 10 : 0));
    }
    t0 = now;
    next = now + span;
    s_cm = wm_compose_cpu_us; s_pt = wm_paint_us; s_cp = wl_copy_us; s_pr = wm_present_us;
    s_cn = wl_cb_n; s_cl = wl_cb_lat_ms; s_wc = wl_commits_total; fr = (uint32_t)st_frames;
}
