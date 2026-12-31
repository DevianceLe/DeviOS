/* comp_sys.c -- the kernel calls dv-compositor's files (wm.c,
 * wl_server.c, the toolkit) were written against, over system calls and
 * the kernel's devices.
 *
 *  - The screen: the kernel's back buffer, mmap of /dev/fb (offset 0); a
 *    frame's rectangles go to the screen in one FBIO_PRESENTV (the kernel
 *    copies or flips them with the display driver, its copy engine
 *    included, as it did for its own compositor).  The pointer's shape:
 *    FBIO_CURSOR (the kernel draws and moves it).
 *  - smp_run: the bands of a big frame on helper threads (one per CPU but
 *    ours, at most 3).
 *  - usock_*: the Wayland sockets, real AF_UNIX sockets (nonblocking, fds
 *    with SCM_RIGHTS); a struct pfile is a counted fd.
 *  - memfd_*: a client's shm pool, mapped from its fd (again when it grows).
 *  - sess_*: the kernel's session manager through WMIO_SESS; its calls back
 *    arrive as WME_SESS (comp_sess_event).
 *  - The old kernel desktop's calls (taskbar_*, start_menu_*, the worker
 *    CPU, modules): dv-shell or nothing. */
#include "ui_priv.h"
#include "devshell.h"
#include "devwm.h"
#include "session.h"
#include "wl.h"
#include "input.h"
#include "comp.h"
#include "comp_out.h"
#include "nvheads_io.h"   /* multimon: the heads of nvidia-heads.ko */

/* ------------------------------------------------------------------ the screen */
int vga_w, vga_h;
static uint32_t *bb;
static struct fbio_rects pv;
static int batching;
static int cur_shape = -2;
/* multimon (docs/multi-monitor.md): with a layout of several outputs the canvas (bb) is ours, and each
 * frame's rectangles are copied to the outputs they touch: the fb output's part into the kernel's back
 * buffer (kbb, then FBIO_PRESENTV), a fake output's into its own memory.  Without one, bb is kbb. */
static uint32_t *kbb;
static int kbb_w, kbb_h;
static struct fbio_rects kpv;
static struct ui_rect *mpend;
static int nmpend;
#define MPEND_MAX 256

static const char *outputs_text(void **freeme)
{
    *freeme = 0;
    const char *v = kcmdline_get("comp.outputs");
    if (v && *v) return v;
    void *d = 0;
    size_t n = 0;
    if (!vfs_read_all("/etc/devios/outputs.conf", &d, &n, 16384) && d) { *freeme = d; return d; }
    return 0;
}

/* multimon: the heads of a display add-on (nvidia-heads.ko), if it has them up: their number, *info filled */
static int nvh_fd = -1;
static struct nvh_info nvh;
/* nvidia-heads with one monitor (no nvidia-heads.on): its one head shows the kernel's screen, which /dev/fb draws as ever, so
 * that is one screen as without the add-on: no canvas of its own, the kernel's pointer, the engine's copies (gfxaccel) */
static int lone_console(const struct nvh_info *in) { return in->n == 1 && (in->h[0].flags & NVH_CONSOLE); }
static int heads_up(void)
{
    nvh_fd = dv_open(NVH_DEV, 2 | DV_O_CLOEXEC, 0);
    if (nvh_fd < 0) return 0;
    memset(&nvh, 0, sizeof nvh);
    if (dv_syscall(16, nvh_fd, NVH_INFO, (long)&nvh, 0, 0, 0) < 0 || nvh.stage < 2 || !nvh.n || nvh.n > NVH_MAX || lone_console(&nvh)) {
        dv_close(nvh_fd);
        nvh_fd = -1;
        return 0;
    }
    return (int)nvh.n;
}

/* a dev output gets its head by name (a size of its own in the layout gives way to the head's mode) */
static void dev_attach(struct comp_out *o)
{
    if (o->dev < 0) {
        for (int k = 0; k < (int)nvh.n; k++) if (!strcmp(nvh.h[k].name, o->name)) o->dev = k;
    }
    if (o->dev < 0 || o->dev >= (int)nvh.n) {
        o->dev = -1;
        klog(KLOG_WARN, "comp: outputs: %s: no head of that name (%s): it stays dark", o->name, NVH_DEV);
        return;
    }
    const struct nvh_head *h = &nvh.h[o->dev];
    if (h->flags & NVH_CONSOLE) {              /* it shows the kernel's screen: drawn through /dev/fb, as an fb output */
        if (h->w != kbb_w || h->h != kbb_h || o->w != kbb_w || o->h != kbb_h) {
            klog(KLOG_WARN, "comp: outputs: %s shows the kernel's screen but is %dx%d in the layout: it stays dark", o->name, o->w, o->h);
            o->dev = -1;
            return;
        }
        o->kind = OUT_FB;
        o->px = kbb;
        o->stride = kbb_w;
        if (!o->mm_w && h->mm_w) { o->mm_w = (int)h->mm_w; o->mm_h = (int)h->mm_h; }
        return;
    }
    if (h->w != o->w || h->h != o->h)
        klog(KLOG_WARN, "comp: outputs: %s is %dx%d in the layout, its head shows %dx%d: the head's part of the desktop only", o->name, o->w, o->h, h->w, h->h);
    size_t b = ((size_t)h->pitch * (size_t)h->h + 4095) & ~(size_t)4095;
    void *m = dv_mmap(0, b, DV_PROT_READ | DV_PROT_WRITE, DV_MAP_SHARED, nvh_fd, (long)NVH_MMAP_OFF(o->dev));
    if (m == DV_MAP_FAILED || ((long)m < 0 && (long)m > -4096)) {
        klog(KLOG_WARN, "comp: outputs: %s: its head's picture cannot be mapped: it stays dark", o->name);
        o->dev = -1;
        return;
    }
    o->px = m;
    o->stride = (int)(h->pitch / 4);
    if (h->w < o->w) o->w = h->w;              /* never past the head's picture */
    if (h->h < o->h) o->h = h->h;
    if (!o->mm_w && h->mm_w) { o->mm_w = (int)h->mm_w; o->mm_h = (int)h->mm_h; }
}

/* a head that no output shows (not in the layout, or the layout fell back to one screen): black, not the last desktop it had */
static void dev_blank_unused(void)
{
    for (int k = 0; nvh_fd >= 0 && k < (int)nvh.n; k++) {
        const struct nvh_head *h = &nvh.h[k];
        int used = (h->flags & NVH_CONSOLE) != 0;
        for (int i = 0; i < comp_nout && !used; i++) used = comp_outs[i].kind == OUT_DEV && comp_outs[i].dev == k && comp_outs[i].px;
        if (used || h->w <= 0 || h->h <= 0) continue;
        size_t b = ((size_t)h->pitch * (size_t)h->h + 4095) & ~(size_t)4095;
        void *m = dv_mmap(0, b, DV_PROT_READ | DV_PROT_WRITE, DV_MAP_SHARED, nvh_fd, (long)NVH_MMAP_OFF(k));
        if (m == DV_MAP_FAILED || ((long)m < 0 && (long)m > -4096)) continue;
        memset(m, 0, (size_t)h->pitch * (size_t)h->h);
        dv_munmap(m, b);
        klog(KLOG_INFO, "comp: outputs: %s shows no part of the desktop: black", h->name);
    }
}

static void outputs_setup(int fb_w, int fb_h)
{
    void *fm;
    const char *why, *t = outputs_text(&fm);
    int nh = heads_up();
    comp_out_devs = nh > 0;
    int r = comp_out_parse(t, fb_w, fb_h, &why);
    if (fm) kmfree(fm);
    if (r < 0) klog(KLOG_WARN, "comp: outputs: the layout was refused (%s): %s", why, nh ? "the heads side by side" : "one screen");
    if (r && nh) {                             /* no layout (or a refused one) but heads: side by side */
        struct comp_out_head hd[NVH_MAX];
        int idx[NVH_MAX], m = 0;
        for (int k = 0; k < nh; k++) if (nvh.h[k].flags & NVH_CONSOLE) idx[m++] = k;    /* the kernel's screen first: at 0,0, the shell's place */
        for (int k = 0; k < nh; k++) if (!(nvh.h[k].flags & NVH_CONSOLE)) idx[m++] = k;
        for (int j = 0; j < nh; j++) {
            const struct nvh_head *e = &nvh.h[idx[j]];
            hd[j] = (struct comp_out_head){ e->name, e->w, e->h, (int)e->mhz, (int)e->mm_w, (int)e->mm_h };
        }
        r = comp_out_auto(hd, nh, &why) ? 1 : 0;
        for (int j = 0; !r && j < nh; j++) comp_outs[j].dev = idx[j];
        if (r) { klog(KLOG_WARN, "comp: outputs: the heads cannot be used (%s): one screen", why); comp_out_single(fb_w, fb_h); }
    }
    if (r) return;
    size_t cb = ((size_t)comp_canvas_w * (size_t)comp_canvas_h * 4 + 4095) & ~(size_t)4095;
    void *c = gxa_scene_canvas(comp_canvas_w, comp_canvas_h);       /* the graphics engine composes into it (comp_gxa.c) */
    if (!c) c = dv_mmap(0, cb, DV_PROT_READ | DV_PROT_WRITE, DV_MAP_PRIVATE | DV_MAP_ANON, -1, 0);
    mpend = kmalloc(MPEND_MAX * sizeof *mpend);
    if (c == DV_MAP_FAILED || ((long)c < 0 && (long)c > -4096) || !mpend) {
        klog(KLOG_WARN, "comp: outputs: no memory for a %dx%d canvas: one screen", comp_canvas_w, comp_canvas_h);
        comp_out_single(fb_w, fb_h);
        return;
    }
    for (int i = 0; i < comp_nout; i++) {
        struct comp_out *o = &comp_outs[i];
        if (o->kind == OUT_FB) {
            o->px = kbb;
            o->stride = kbb_w;
            int con = 0;
            for (int k = 0; k < nh; k++) con |= (nvh.h[k].flags & NVH_CONSOLE) != 0;
            if (nh && !con) klog(KLOG_WARN, "comp: outputs: %s is the kernel's screen, which no monitor shows while %s has the heads", o->name, NVH_DEV);
            continue;
        }
        if (o->kind == OUT_DEV) { dev_attach(o); continue; }
        size_t ob = ((size_t)o->w * (size_t)o->h * 4 + 4095) & ~(size_t)4095;
        void *m = dv_mmap(0, ob, DV_PROT_READ | DV_PROT_WRITE, DV_MAP_PRIVATE | DV_MAP_ANON, -1, 0);
        o->px = m == DV_MAP_FAILED || ((long)m < 0 && (long)m > -4096) ? 0 : m;   /* no memory: it shows nothing */
        o->stride = o->w;
    }
    const struct comp_out *pr = &comp_outs[comp_out_primary()];
    if (nh && (pr->x || pr->y))
        klog(KLOG_WARN, "comp: outputs: the shell draws at 0,0, the primary %s is %dx%d+%d+%d (docs/multi-monitor.md)",
             pr->name, pr->w, pr->h, pr->x, pr->y);
    else if (nh && (pr->w != fb_w || pr->h != fb_h))
        klog(KLOG_INFO, "comp: outputs: the shell takes the primary %s's size %dx%d (the kernel's screen is %dx%d)", pr->name, pr->w, pr->h, fb_w, fb_h);
    bb = c;
    vga_w = comp_canvas_w;
    vga_h = comp_canvas_h;
    struct fbio_size bnd = { vga_w, vga_h, vga_w, 32 };
    if (dv_syscall(16, comp_fb_fd, FBIO_BOUNDS, (long)&bnd, 0, 0, 0) < 0)
        klog(KLOG_WARN, "comp: outputs: the kernel keeps the pointer on the first screen (no FBIO_BOUNDS)");
    comp_ptr_force = 1;                      /* the kernel's pointer knows one screen: ours draws it (comp_ptr.c) */
    for (int i = 0; i < comp_nout; i++) {
        const struct comp_out *o = &comp_outs[i];
        klog(KLOG_INFO, "comp: output %d %s %dx%d+%d+%d%s %s", i, o->name, o->w, o->h, o->x, o->y, o->primary ? " primary" : "",
             o->kind == OUT_FB ? "fb" : o->kind == OUT_FAKE ? "fake" : o->dev >= 0 ? "dev" : "dev (dark)");
    }
    klog(KLOG_INFO, "comp: outputs: %d, the desktop %dx%d", comp_nout, comp_canvas_w, comp_canvas_h);
}

/* ------------------------------------------------------------------ multimon: the layout again, live */
/* What the layout depends on: the text (comp.outputs= or outputs.conf) and the heads that are up (/dev/nvheads).  When it
 * changes (nvidia-heads.ko comes after the compositor at a start, Settings > Displays writes outputs.conf) the outputs are
 * set up again in place: the canvas, the wallpaper, the lock's picture and the pointer follow (comp_relayout), the
 * programs stay open.  Asked for once a second (comp_outputs_tick) and on "outputs" at the lock's socket (lock.c). */
static uint32_t lay_hash(uint32_t h, const void *p, size_t n)
{
    const uint8_t *b = p;
    while (n--) { h ^= *b++; h *= 16777619u; }
    return h;
}

static uint32_t lay_now(void)
{
    void *fm;
    const char *t = outputs_text(&fm);
    uint32_t h = lay_hash(2166136261u, t ? t : "", t ? strlen(t) : 0);
    if (fm) kmfree(fm);
    struct nvh_info in;
    memset(&in, 0, sizeof in);
    int fd = nvh_fd >= 0 ? nvh_fd : dv_open(NVH_DEV, 2 | DV_O_CLOEXEC, 0);
    if (fd >= 0) {
        if (dv_syscall(16, fd, NVH_INFO, (long)&in, 0, 0, 0) < 0 || in.stage < 2 || in.n > NVH_MAX || lone_console(&in)) memset(&in, 0, sizeof in);
        if (fd != nvh_fd) dv_close(fd);
    }
    h = lay_hash(h, &in.n, sizeof in.n);
    for (uint32_t k = 0; k < in.n; k++) {
        const struct nvh_head *e = &in.h[k];
        h = lay_hash(h, e->name, sizeof e->name);
        h = lay_hash(h, &e->w, sizeof e->w);
        h = lay_hash(h, &e->h, sizeof e->h);
        h = lay_hash(h, &e->pitch, sizeof e->pitch);
        h = lay_hash(h, &e->flags, sizeof e->flags);
    }
    return h;
}
static uint32_t lay_sig;

static void outputs_teardown(void)
{
    wm_worker_wait();
    for (int i = 0; i < comp_nout; i++) {
        struct comp_out *o = &comp_outs[i];
        if (!o->px) continue;
        if (o->kind == OUT_DEV && o->dev >= 0 && o->dev < (int)nvh.n)
            dv_munmap(o->px, ((size_t)nvh.h[o->dev].pitch * (size_t)nvh.h[o->dev].h + 4095) & ~(size_t)4095);
        else if (o->kind == OUT_FAKE) dv_munmap(o->px, ((size_t)o->w * (size_t)o->h * 4 + 4095) & ~(size_t)4095);
        o->px = 0;
    }
    if (bb && bb != kbb && !gxa_scene_release(bb)) dv_munmap(bb, ((size_t)comp_canvas_w * (size_t)comp_canvas_h * 4 + 4095) & ~(size_t)4095);
    if (mpend) kmfree(mpend);
    mpend = 0;
    nmpend = 0;
    if (nvh_fd >= 0) dv_close(nvh_fd);
    nvh_fd = -1;
    memset(&nvh, 0, sizeof nvh);
    bb = kbb;
    vga_w = kbb_w;
    vga_h = kbb_h;
}

int comp_outputs_reload(const char *why)
{
    uint32_t sig = lay_now();
    if (sig == lay_sig) return 0;
    int was_n = comp_nout, was_w = vga_w, was_h = vga_h;
    klog(KLOG_INFO, "comp: outputs: set up again (%s)", why);
    outputs_teardown();
    outputs_setup(kbb_w, kbb_h);
    dev_blank_unused();
    lay_sig = lay_now();                     /* the heads as they were read in outputs_setup */
    if (!mpend) {                            /* one screen again: the kernel's back buffer, its pointer */
        struct fbio_size bnd = { kbb_w, kbb_h, kbb_w, 32 };
        dv_syscall(16, comp_fb_fd, FBIO_BOUNDS, (long)&bnd, 0, 0, 0);
        comp_ptr_force = 0;
        klog(KLOG_INFO, "comp: outputs: one screen %dx%d", vga_w, vga_h);
    }
    comp_relayout(was_w, was_h);
    comp_shell_screen();                     /* the main screen's size may have changed */
    klog(KLOG_INFO, "comp: outputs: %d -> %d, the desktop %dx%d -> %dx%d, programs kept", was_n, comp_nout, was_w, was_h, vga_w, vga_h);
    return 1;
}

/* Settings > Displays writes a layout that only fits the heads after nvidia-heads takes them again (a new console monitor, new
 * resolutions: nvidia-heads.on, at the next start) to outputs.conf.next, so the monitors in use do not go dark meanwhile.  It
 * becomes outputs.conf as soon as the heads that are up fit it: its fb output the head that shows the kernel's screen, each dev
 * output a head of that name and size. */
#define OUT_NEXT "/etc/devios/outputs.conf.next"
static int next_fits(const char *t, const struct nvh_info *in)
{
    int lines = 0;
    for (const char *l = t; l && *l; ) {
        const char *e = strchr(l, '\n');
        size_t n = e ? (size_t)(e - l) : strlen(l);
        char b[160], *w[6];
        if (n >= sizeof b) n = sizeof b - 1;
        memcpy(b, l, n);
        b[n] = 0;
        l = e ? e + 1 : 0;
        char *h = strchr(b, '#');
        if (h) *h = 0;
        int k = 0;
        for (char *c = b; *c && k < 6; ) {
            while (*c == ' ' || *c == '\t' || *c == '\r') *c++ = 0;
            if (!*c) break;
            w[k++] = c;
            while (*c && *c != ' ' && *c != '\t' && *c != '\r') c++;
        }
        if (k < 3) continue;
        char *x;
        int ww = (int)kstrtol(w[1], &x, 10), hh = *x == 'x' ? (int)kstrtol(x + 1, 0, 10) : 0;
        int fb = !strcmp(w[2], "fb"), ok = 0;
        for (uint32_t i = 0; i < in->n; i++) {
            const struct nvh_head *d = &in->h[i];
            if (strcmp(d->name, w[0])) continue;
            ok = fb ? (d->flags & NVH_CONSOLE) && d->w == kbb_w && d->h == kbb_h && ww == kbb_w && hh == kbb_h
                    : !(d->flags & NVH_CONSOLE) && d->w == ww && d->h == hh;
        }
        if (!ok) return 0;
        lines++;
    }
    return lines > 0;
}
static void outputs_next(void)
{
    struct vfs_stat st;
    if (vfs_stat(OUT_NEXT, &st)) return;
    void *d = 0;
    size_t n = 0;
    if (vfs_read_all(OUT_NEXT, &d, &n, 16384) || !d) return;
    struct nvh_info in;
    memset(&in, 0, sizeof in);
    int fd = nvh_fd >= 0 ? nvh_fd : dv_open(NVH_DEV, 2 | DV_O_CLOEXEC, 0), fits = 0;
    if (fd >= 0) {
        if (dv_syscall(16, fd, NVH_INFO, (long)&in, 0, 0, 0) >= 0 && in.stage >= 2 && in.n <= NVH_MAX) fits = next_fits(d, &in);
        if (fd != nvh_fd) dv_close(fd);
    }
    kmfree(d);
    if (!fits) return;
    int r = vfs_rename(OUT_NEXT, "/etc/devios/outputs.conf");
    klog(r ? KLOG_WARN : KLOG_INFO, "comp: outputs: the heads fit outputs.conf.next: %s (%d)", r ? "it could not be taken" : "it is the layout now", r);
}

/* nvidia-heads' heads are on their way (nvidia-heads.on is there, they are not up, the machine started less than 3 minutes ago):
 * /dev/nvheads is looked for every 100 ms and taken as soon as it is there.  Its monitors are still finding the signal after
 * the mode set, so the desktop is on them when they show a picture, not up to a second of black later. */
static int heads_due(uint64_t now)
{
    static int on = -1;
    static uint64_t on_t;
    if (nvh_fd >= 0 || now > 180000) return 0;
    if (on < 0 || now - on_t >= 1000) {
        struct vfs_stat st;
        on = !vfs_stat("/etc/devios/nvidia-heads.on", &st);
        on_t = now;
    }
    return on;
}

int comp_outputs_wait_ms(void) { return heads_due(clock_ms()) ? 100 : -1; }

void comp_outputs_tick(void)
{
    static uint64_t next, look;
    static int seen;
    uint64_t now = clock_ms();
    if (now >= look && heads_due(now)) {
        struct vfs_stat st;
        int has = !vfs_stat(NVH_DEV, &st);
        if (has && !seen) next = 0;          /* nvidia-heads has just lit them */
        seen = has;
        look = now + 100;
    }
    if (now < next) return;
    next = now + 1000;
    outputs_next();
    for (int i = 0; i < comp_nout; i++) {    /* held by a power-off that did not happen after all: ours again */
        struct comp_out *o = &comp_outs[i];
        struct nvh_damage dm = { (uint32_t)o->dev, 0 };
        if (!o->held || nvh_fd < 0 || dv_syscall(16, nvh_fd, NVH_DAMAGE, (long)&dm, 0, 0, 0) == NVH_HELD) continue;
        o->held = 0;
        wm_damage_all();
    }
    comp_outputs_reload("the heads or outputs.conf changed");
}

int comp_fb_init(void)
{
    comp_fb_fd = dv_open("/dev/fb", 2 | DV_O_CLOEXEC, 0);
    if (comp_fb_fd < 0) { klog(KLOG_ERR, "comp: no /dev/fb (%d)", comp_fb_fd); return -1; }
    struct fbio_size sz;
    if (dv_syscall(16, comp_fb_fd, FBIO_GETSIZE, (long)&sz, 0, 0, 0) < 0) { klog(KLOG_ERR, "comp: FBIO_GETSIZE failed"); return -1; }
    vga_w = sz.w;
    vga_h = sz.h;
    long r = dv_syscall(16, comp_fb_fd, FBIO_ACQUIRE, 1, 0, 0, 0);
    if (r < 0) { klog(KLOG_ERR, "comp: /dev/fb is taken (%ld)", r); return -1; }
    size_t bytes = ((size_t)sz.stride * (size_t)sz.h * 4 + 4095) & ~(size_t)4095;
    void *p = dv_mmap(0, bytes, DV_PROT_READ | DV_PROT_WRITE, DV_MAP_SHARED, comp_fb_fd, 0);
    if (p == DV_MAP_FAILED || ((long)p < 0 && (long)p > -4096)) { klog(KLOG_ERR, "comp: mmap /dev/fb failed"); return -1; }
    bb = kbb = p;
    kbb_w = sz.w;
    kbb_h = sz.h;
    if (sz.stride != sz.w) klog(KLOG_WARN, "comp: back buffer stride %d for width %d", sz.stride, sz.w);
    outputs_setup(sz.w, sz.h);
    dev_blank_unused();
    lay_sig = lay_now();
    return 0;
}

uint32_t *vga_backbuf_rw(void) { return bb; }

int comp_canvas_own(void) { return bb && bb != kbb; }

/* comp_gxa.c, between frames: the canvas of several screens to p (the device's scene); the old one is the caller's to give back */
void *comp_canvas_move(void *p)
{
    if (!comp_canvas_own() || !p) return 0;
    wm_worker_wait();
    memcpy(p, bb, (size_t)comp_canvas_w * (size_t)comp_canvas_h * 4);
    void *old = bb;
    bb = p;
    return old;
}
const uint32_t *vga_backbuf(void) { return bb; }
int vga_driver_in_module(void) { return 0; }

static void kpv_flush(void)
{
    if (!kpv.n) return;
    dv_syscall(16, comp_fb_fd, FBIO_PRESENTV, (long)&kpv, 0, 0, 0);
    kpv.n = 0;
}

/* multimon: the canvas's rectangles to every output they touch */
static void multi_flush(void)
{
    for (int k = 0; k < nmpend; k++) {
        const struct ui_rect *r = &mpend[k];
        for (int i = 0; i < comp_nout; i++) {
            struct comp_out *o = &comp_outs[i];
            int x = r->x, y = r->y, w = r->w, h = r->h;
            if (!o->px || o->held || !comp_out_clip(i, &x, &y, &w, &h)) continue;
            int ostride = o->stride ? o->stride : o->w;
            for (int row = 0; row < h; row++)
                memcpy(o->px + (size_t)(y - o->y + row) * (size_t)ostride + (size_t)(x - o->x),
                       bb + (size_t)(y + row) * (size_t)vga_w + (size_t)x, (size_t)w * 4);
            o->rects++;
            if (o->kind == OUT_FB) {
                if (kpv.n == FB_RECTS_MAX) kpv_flush();
                kpv.r[kpv.n++] = (struct fbio_rect){ x - o->x, y - o->y, w, h };
            }
        }
    }
    if (nmpend) for (int i = 0; i < comp_nout; i++) {
        struct comp_out *o = &comp_outs[i];
        if (o->kind == OUT_DEV && o->dev >= 0 && o->rects != o->frames_rects) {     /* counted in /proc/driver/nvidia/heads */
            struct nvh_damage dm = { (uint32_t)o->dev, (uint32_t)(o->rects - o->frames_rects) };
            if (dv_syscall(16, nvh_fd, NVH_DAMAGE, (long)&dm, 0, 0, 0) == NVH_HELD && !o->held) {
                o->held = 1;                     /* the machine stops: the kernel fades this monitor with its own screen */
                klog(KLOG_INFO, "comp: outputs: %s is the kernel's now (the machine stops): nothing more drawn there", o->name);
            }
            o->frames_rects = o->rects;
        }
        o->frames++;
    }
    if (nmpend) comp_presents++;
    nmpend = 0;
    kpv_flush();
}

void comp_present_flush(void)
{
    if (mpend) { multi_flush(); return; }
    if (!pv.n) return;
    dv_syscall(16, comp_fb_fd, FBIO_PRESENTV, (long)&pv, 0, 0, 0);
    pv.n = 0;
    comp_presents++;
}

int vga_present_begin(void) { batching = 1; pv.n = 0; nmpend = 0; return 1; }
void vga_present_end(void) { batching = 0; comp_present_flush(); }

void vga_present_rect(int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0) return;
    if (mpend) {
        if (nmpend == MPEND_MAX) multi_flush();
        mpend[nmpend++] = (struct ui_rect){ x, y, w, h };
    } else {
        if (pv.n == FB_RECTS_MAX) comp_present_flush();
        pv.r[pv.n++] = (struct fbio_rect){ x, y, w, h };
    }
    if (!batching) comp_present_flush();
}

void comp_cursor(int shape)
{
    if (shape == cur_shape) return;
    cur_shape = shape;
    dv_syscall(16, comp_fb_fd, FBIO_CURSOR, shape, 0, 0, 0);
}

/* ------------------------------------------------------------------ input state */
static uint16_t mods;
void comp_input_key_mods(uint16_t m) { mods = m; }
uint16_t input_mods(void) { return mods; }

/* ------------------------------------------------------------------ smp_run: helper threads */
#define BAND_MAX 4
static int nband = 1;
static void (*band_fn)(int, int, void *);
static void *band_arg;
static volatile int band_go[BAND_MAX], band_done;

static void band_thread(void *a)
{
    int i = (int)(uintptr_t)a;
    for (;;) {
        while (!__atomic_load_n(&band_go[i], __ATOMIC_ACQUIRE)) dv_futex_wait(&band_go[i], 0, -1);
        __atomic_store_n(&band_go[i], 0, __ATOMIC_RELAXED);
        band_fn(i, nband, band_arg);
        if (__atomic_add_fetch(&band_done, 1, __ATOMIC_ACQ_REL) == nband - 1) dv_futex_wake(&band_done, 1);
    }
}

void comp_band_init(void)
{
    int n = dv_ncpus();
    int want = (int)kcmdline_int("comp.bands", n > 1 ? (n - 1 < BAND_MAX - 1 ? n - 1 : BAND_MAX - 1) + 1 : 1);
    if (want > BAND_MAX) want = BAND_MAX;
    nband = 1;
    for (int i = 1; i < want; i++) {
        if (dv_thread_spawn(band_thread, (void *)(uintptr_t)i, 256 * 1024) < 0) break;
        nband = i + 1;
    }
    klog(KLOG_INFO, "comp: %d compose band%s (%d cpus)", nband, nband == 1 ? "" : "s", n);
}

void smp_run(void (*fn)(int part, int parts, void *arg), void *arg)
{
    if (nband <= 1) { fn(0, 1, arg); return; }
    band_fn = fn;
    band_arg = arg;
    __atomic_store_n(&band_done, 0, __ATOMIC_RELEASE);
    for (int i = 1; i < nband; i++) { __atomic_store_n(&band_go[i], 1, __ATOMIC_RELEASE); dv_futex_wake(&band_go[i], 1); }
    fn(0, nband, arg);
    for (;;) {
        int d = __atomic_load_n(&band_done, __ATOMIC_ACQUIRE);
        if (d >= nband - 1) break;
        dv_futex_wait(&band_done, d, 100);
    }
}

/* ------------------------------------------------------------------ the old kernel desktop's calls */
int install_active(void) { return 0; }
void wm_worker_wait(void) { }
int wm_worker_busy(void) { return 0; }
int wm_worker_post(void) { return 0; }
int wm_worker_running(void) { return 0; }
int wm_worker_self(void) { return 0; }
int wm_worker_pct(uint64_t el) { (void)el; return 0; }
void taskbar_update(void) { comp_wins_dirty(); }
void taskbar_tick(void) { }
int taskbar_mouse(const struct input_event *ev, int x, int y) { (void)ev; return devshell_mouse(ev, x, y); }
void taskbar_button_rect(struct ui_window *w, struct ui_rect *r) { devshell_button_rect(w, r); }
int taskbar_hit(int x, int y) { return devshell_hit(x, y); }
void start_menu_toggle(void) { devshell_start(1); }
int start_menu_open(void) { return devshell_start_open(); }
void start_menu_close(void) { devshell_start(0); }
int start_menu_key(const struct input_key *k) { return devshell_key(k); }
int start_menu_mouse(const struct input_event *ev, int x, int y) { (void)ev; (void)x; (void)y; return 0; }
struct ui_layer *taskbar_layer;
int update_toast_click(struct ui_layer *l, int x, int y) { (void)l; (void)x; (void)y; return 0; }
struct module;
long mod_call(struct module *m, const void *fn, long a, long b, long c, long d)
{
    (void)m; (void)fn; (void)a; (void)b; (void)c; (void)d;
    return 0;
}
int mod_on_gone(void (*fn)(struct module *m, int handover)) { (void)fn; return 0; }

/* ------------------------------------------------------------------ toolkit hooks (UI_BACKEND_WAYLAND) */
static void wr32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

int ui_backend_launch(const char *id, const char *arg)
{
    uint8_t b[308];
    memset(b, 0, sizeof b);
    if (!id || !*id) {                               /* a path or URL: the kernel picks the app */
        if (!arg) return -EINVAL;
        uint8_t o[516];
        memset(o, 0, sizeof o);
        wr32(o, strstr(arg, "://") ? 1 : 2);
        strlcpy((char *)o + 4, arg, 512);
        comp_send(WMQ_OPEN, o, sizeof o);
        return 0;
    }
    strlcpy((char *)b, id, 48);
    if (arg) { strlcpy((char *)b + 48, arg, 256); wr32(b + 304, 1); }
    comp_send(WMQ_LAUNCH, b, sizeof b);
    return 0;
}

void ui_notify(const char *title, const char *body, int icon)
{
    uint8_t b[228];
    memset(b, 0, sizeof b);
    strlcpy((char *)b, title ? title : "", 64);
    strlcpy((char *)b + 64, body ? body : "", 160);
    wr32(b + 224, (uint32_t)(icon > 0 && icon < UI_ICON_DYN ? icon : UI_ICON_INFO));
    comp_send(WMQ_NOTIFY, b, sizeof b);
}
void ui_toast_tick(void) { }

void comp_theme_request(const struct ui_theme *t) { comp_send(WMQ_THEME, t, sizeof *t); }

/* ------------------------------------------------------------------ pfile: a counted fd */
struct memfd { void *map; size_t len; int fd; };
struct pfile { int fd; int refs; struct memfd m; int has_m; };

static struct pfile *pf_new(int fd)
{
    struct pfile *f = kzalloc(sizeof *f);
    if (!f) { dv_close(fd); return 0; }
    f->fd = fd;
    f->refs = 1;
    return f;
}

void proc_pfile_get(struct pfile *f) { if (f) f->refs++; }
void proc_pfile_put(struct pfile *f)
{
    if (!f || --f->refs > 0) return;
    if (f->has_m && f->m.map) dv_munmap(f->m.map, f->m.len);
    dv_close(f->fd);
    kmfree(f);
}

/* ------------------------------------------------------------------ memfd */
struct lstat_ { uint64_t dev, ino, nlink; uint32_t mode, uid, gid, pad; uint64_t rdev; int64_t size, blksize, blocks; uint64_t t[6]; long r[3]; };
static int64_t fd_size(int fd)
{
    struct lstat_ st;
    memset(&st, 0, sizeof st);
    long r = dv_syscall(5, fd, (long)&st, 0, 0, 0, 0);    /* fstat */
    return r < 0 ? r : st.size;
}

static int m_map(struct memfd *m, uint64_t need)
{
    int64_t sz = fd_size(m->fd);
    if (sz <= 0 || (uint64_t)sz < need) return -EINVAL;
    size_t len = ((size_t)sz + 4095) & ~(size_t)4095;
    if (m->map && len == m->len) return 0;
    void *p = dv_mmap(0, len, DV_PROT_READ, DV_MAP_SHARED, m->fd, 0);
    if (p == DV_MAP_FAILED || ((long)p < 0 && (long)p > -4096)) return -ENOMEM;
    if (m->map) dv_munmap(m->map, m->len);
    m->map = p;
    m->len = len;
    return 0;
}

struct memfd *memfd_of(struct pfile *f)
{
    if (!f) return 0;
    if (!f->has_m) {
        f->m.fd = f->fd;
        if (m_map(&f->m, 1)) return 0;
        f->has_m = 1;
    }
    return &f->m;
}

/* a dma-buf's first need bytes (fstat says 0 for it; the driver refuses a mapping past its end) */
struct memfd *memfd_of_dmabuf(struct pfile *f, uint64_t need)
{
    if (!f || f->has_m || !need) return 0;
    size_t len = ((size_t)need + 4095) & ~(size_t)4095;
    void *p = dv_mmap(0, len, DV_PROT_READ, DV_MAP_SHARED, f->fd, 0);
    if (p == DV_MAP_FAILED || ((long)p < 0 && (long)p > -4096)) return 0;
    f->m.fd = f->fd;
    f->m.map = p;
    f->m.len = len;
    f->has_m = 1;
    return &f->m;
}

int pfile_fd(const struct pfile *f) { return f->fd; }      /* wl_dmabuf.c polls a dma-buf */

uint64_t memfd_size(struct memfd *m)
{
    int64_t sz = fd_size(m->fd);
    return sz > 0 ? (uint64_t)sz : 0;
}

/* an ordinary client's pictures are read where they lie, and it can make their memory shorter while we read.
 * That read (a bus error) then finds zeros and we go on; every other fault ends this program as before. */
static volatile uint64_t rd_lo, rd_hi;                        /* what memfd_ptr gave out last; only the main thread reads there */
static volatile int rd_prot = DV_PROT_READ;                   /* comp_bus_guard's range is written to */
__asm__(".globl comp_restorer\ncomp_restorer:\n\tmovl $15, %eax\n\tsyscall\n");
void comp_restorer(void);
static void bus_action(uint64_t handler)
{
    uint64_t sa[4] = { handler, 0x04000004u, (uint64_t)(uintptr_t)comp_restorer, 0 };   /* SA_RESTORER | SA_SIGINFO */
    dv_syscall(13, 7, (long)sa, 0, 8, 0, 0);                  /* rt_sigaction(SIGBUS) */
}
static void on_bus(int sig, const uint64_t *info, void *uc)
{
    (void)sig; (void)uc;
    uint64_t at = info[2], lo = rd_lo, hi = rd_hi;            /* si_addr */
    if (at >= lo && at < hi && dv_syscall(9, (long)lo, (long)(hi - lo), rd_prot, 0x32, -1, 0) == (long)lo) return;   /* PRIVATE FIXED ANONYMOUS */
    bus_action(0);
}

/* a client's buffer, mapped to write, is written next; a client that made it shorter meanwhile
 * gets zeros there (and its picture is its own fault), not an end of the desktop.  Size: the file's now, or -errno */
void comp_bus_guard(void *p, size_t len)
{
    rd_prot = DV_PROT_READ | DV_PROT_WRITE;
    rd_lo = (uint64_t)(uintptr_t)p;
    rd_hi = rd_lo + len;
}
int64_t comp_fd_size(int fd) { return fd_size(fd); }

const void *memfd_ptr(struct memfd *m, uint64_t off, uint64_t n)
{
    if (off + n > m->len && m_map(m, off + n)) return 0;     /* the pool grew: map it again */
    if (off + n > m->len) return 0;
    rd_prot = DV_PROT_READ;
    rd_lo = (uint64_t)(uintptr_t)m->map;
    rd_hi = rd_lo + m->len;
    return (const uint8_t *)m->map + off;
}

int memfd_read(struct memfd *m, uint64_t off, void *dst, uint64_t n)
{
    const void *p = memfd_ptr(m, off, n);
    if (!p) return -EFAULT;
    memcpy(dst, p, (size_t)n);
    return 0;
}

/* for a fenced client's pictures: a memfd and nothing else (a file could make us wait for the drive), read by
 * calls and never mapped: its owner can make it shorter at any time, and a mapping read past its end would end this program */
struct memfd *memfd_unmapped(struct pfile *f)
{
    if (!f || dv_fcntl(f->fd, 1034, 0) < 0) return 0;    /* F_GET_SEALS: only a memfd has an answer */
    f->m.fd = f->fd;
    return &f->m;
}
/* rows of len bytes, step bytes from one to the next in the memfd (step >= len) and dstep in dst; what is not there is zeros.
 * Many rows in one call: a call costs some 50 us whatever it brings, and with one for each row a picture of 1600x900 took 50 ms */
void memfd_rows(struct memfd *m, uint64_t off, uint64_t step, void *dst, uint64_t dstep, uint64_t len, int rows)
{
    static struct { void *p; uint64_t n; } v[512];
    static uint8_t skip[32768];                           /* what lies between two rows goes here */
    uint8_t *d = dst;
    uint64_t gap = step - len, last = len;
    if (rows <= 0 || !len) return;
    if (!gap && dstep == len) {                           /* nothing between them, here nor there: pieces of 64 KB, the most the kernel gives at once */
        uint64_t all = len * (uint64_t)rows;
        step = dstep = len = 65536;
        rows = (int)((all + 65535) / 65536);
        last = all - (uint64_t)(rows - 1) * 65536;
    }
    for (int y = 0; y < rows; ) {
        int n = 0, y0 = y;
        uint64_t want = 0;
        do {
            v[n].p = d + (uint64_t)y * dstep;
            v[n].n = y == rows - 1 ? last : len;
            want += v[n++].n;
            y++;
            if (!gap || y == rows) continue;
            if (gap > sizeof skip || n == 511) break;
            v[n].p = skip;
            v[n++].n = gap;
            want += gap;
        } while (y < rows && n < 512);
        long r = dv_syscall(295, m->fd, (long)v, n, (long)(off + (uint64_t)y0 * step), 0, 0);   /* preadv */
        if (r == (long)want) continue;
        for (int k = y0 + (r > 0 ? (int)((uint64_t)r / step) : 0); k < y; k++) memset(d + (uint64_t)k * dstep, 0, k == rows - 1 ? last : len);
    }
}

/* screen-share (wl_cast.h): shared memory that we write and give to a client to read; 0 when there is none */
struct pfile *memfd_rw(const char *name, size_t n, void **map)
{
    int fd = dv_shm_create(name, n);
    if (fd < 0) return 0;
    void *p = dv_mmap(0, n, DV_PROT_READ | DV_PROT_WRITE, DV_MAP_SHARED, fd, 0);
    if (p == DV_MAP_FAILED || ((long)p < 0 && (long)p > -4096)) { dv_close(fd); return 0; }
    struct pfile *f = pf_new(fd);
    if (!f) { dv_munmap(p, n); return 0; }
    *map = p;
    return f;
}

struct pfile *memfd_kernel(const char *name, const void *data, size_t n)
{
    int fd = dv_shm_create(name, n);
    if (fd < 0) return 0;
    const uint8_t *p = data;
    size_t k = 0;
    while (k < n) {
        long r = dv_syscall(18, fd, (long)(p + k), (long)(n - k), (long)k, 0, 0);   /* pwrite64 */
        if (r <= 0) break;
        k += (size_t)r;
    }
    return pf_new(fd);
}

/* ------------------------------------------------------------------ usock: the Wayland sockets */
struct usock { int fd; int listening; int who; };         /* who: the process that wrote what was read last */

int usock_fd(struct usock *s) { return s ? s->fd : -1; }
int usock_writer(struct usock *s) { return s->who; }

struct usock *usock_listen_unix(const char *path, int backlog, int *err)
{
    int fd = dv_socket(DV_AF_UNIX, DV_SOCK_STREAM | DV_SOCK_NONBLOCK | DV_SOCK_CLOEXEC, 0);
    if (fd < 0) { *err = fd; return 0; }
    struct dv_sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.family = DV_AF_UNIX;
    strlcpy(a.path, path, sizeof a.path);
    dv_unlink(path);                                  /* a stale name */
    long r = dv_syscall(49, fd, (long)&a, (long)(2 + strlen(path) + 1), 0, 0, 0);
    if (r >= 0) r = dv_syscall(50, fd, backlog, 0, 0, 0, 0);
    if (r < 0) { dv_close(fd); *err = (int)r; return 0; }
    int on = 1;                                       /* SO_PASSCRED, for every connection made here: what is read says who wrote it */
    dv_syscall(54, fd, 1, 16, (long)&on, sizeof on, 0);
    struct usock *s = kzalloc(sizeof *s);
    if (!s) { dv_close(fd); *err = -ENOMEM; return 0; }
    s->fd = fd;
    s->listening = 1;
    return s;
}

struct usock *usock_accept(struct usock *l)
{
    int fd = (int)dv_syscall(288, l->fd, 0, 0, DV_SOCK_NONBLOCK | DV_SOCK_CLOEXEC, 0, 0);
    if (fd < 0) return 0;
    struct usock *s = kzalloc(sizeof *s);
    if (!s) { dv_close(fd); return 0; }
    s->fd = fd;
    return s;
}

long usock_recv(struct usock *s, void *buf, size_t n, struct pfile **fds, int *nfds, int max)
{
    struct dv_iovec iov = { buf, n };
    uint64_t cbuf[(2 * sizeof(struct dv_cmsghdr) + 16 + 4 * 32 + 7) / 8 + 1];       /* the writer, the files */
    struct dv_msghdr m;
    memset(&m, 0, sizeof m);
    m.iov = &iov;
    m.iovlen = 1;
    m.control = cbuf;
    m.controllen = sizeof cbuf;
    *nfds = 0;
    s->who = 0;
    long r = dv_recvmsg(s->fd, &m, DV_MSG_DONTWAIT | DV_MSG_CMSG_CLOEXEC);
    if (r < 0) return r == -11 ? -EAGAIN : r;
    if (m.controllen >= sizeof(struct dv_cmsghdr)) {
        const uint8_t *cp = (const uint8_t *)cbuf, *end = cp + m.controllen;
        while (cp + sizeof(struct dv_cmsghdr) <= end) {
            const struct dv_cmsghdr *h = (const void *)cp;
            if (h->len < sizeof *h || cp + h->len > end) break;
            if (h->level == DV_SOL_SOCKET && h->type == 2 && h->len >= sizeof *h + 4) s->who = *(const int *)(cp + sizeof *h);   /* SCM_CREDENTIALS */
            if (h->level == DV_SOL_SOCKET && h->type == DV_SCM_RIGHTS) {
                const int *fp = (const int *)(cp + sizeof *h);
                int k = (int)((h->len - sizeof *h) / 4);
                for (int i = 0; i < k; i++) {
                    if (*nfds < max) { struct pfile *f = pf_new(fp[i]); if (f) fds[(*nfds)++] = f; }
                    else dv_close(fp[i]);
                }
            }
            cp += (h->len + 7) & ~(size_t)7;
        }
    }
    return r;
}

long usock_send(struct usock *s, const void *buf, size_t n, struct pfile **fds, int nfds)
{
    struct dv_iovec iov = { (void *)buf, n };
    uint64_t cbuf[(sizeof(struct dv_cmsghdr) + 4 * 32 + 7) / 8 + 1];
    struct dv_msghdr m;
    memset(&m, 0, sizeof m);
    m.iov = &iov;
    m.iovlen = 1;
    if (nfds > 0) {
        if (nfds > 32) nfds = 32;
        struct dv_cmsghdr *h = (void *)cbuf;
        h->len = sizeof *h + 4 * (size_t)nfds;
        h->level = DV_SOL_SOCKET;
        h->type = DV_SCM_RIGHTS;
        int *fp = (int *)((uint8_t *)cbuf + sizeof *h);
        for (int i = 0; i < nfds; i++) fp[i] = fds[i]->fd;
        m.control = cbuf;
        m.controllen = (h->len + 7) & ~(size_t)7;
    }
    long r = dv_sendmsg(s->fd, &m, DV_MSG_DONTWAIT | DV_MSG_NOSIGNAL);
    if (r == -11) return -EAGAIN;
    return r < 0 ? -EPIPE : r;
}

int usock_room(struct usock *s) { (void)s; return 1 << 20; }   /* the socket says how much it took */
int usock_poll(struct usock *s) { (void)s; return 0; }
int usock_peer_pid(struct usock *s)
{
    struct { int pid, uid, gid; } cr = { 0, 0, 0 };
    uint32_t len = sizeof cr;
    if (dv_syscall(55, s->fd, 1, 17, (long)&cr, (long)&len, 0) < 0) return 0;   /* SO_PEERCRED */
    return cr.pid;
}
void usock_close(struct usock *s)
{
    if (!s) return;
    dv_close(s->fd);
    kmfree(s);
}

/* ------------------------------------------------------------------ the session (kernel/session.c through /dev/wm) */
#define CL_MAX 32
static struct { int used; uint32_t idx; const struct sess_client_ops *ops; void *ctx; } cls[CL_MAX];

static long sess_io(struct wmio_sess *q) { return dv_syscall(16, comp_wm_fd, WMIO_SESS, (long)q, 0, 0, 0); }
static int cl_of(struct sess_client *c) { return (int)(uintptr_t)c - 1; }

struct sess_client *sess_identify(int pid, const char *app_id, const struct sess_client_ops *ops, void *ctx)
{
    struct wmio_sess q;
    memset(&q, 0, sizeof q);
    q.op = WMI_IDENTIFY;
    q.a = pid;
    strlcpy(q.s, app_id ? app_id : "", sizeof q.s);
    long r = sess_io(&q);
    if (r < 0 || r >= CL_MAX) return 0;
    cls[r].used = 1;
    cls[r].idx = (uint32_t)r;
    cls[r].ops = ops;
    cls[r].ctx = ctx;
    return (struct sess_client *)(uintptr_t)(r + 1);
}

static long simple(struct sess_client *c, uint32_t op, uint32_t top, int a, const char *s, const char *t, const char *u)
{
    struct wmio_sess q;
    memset(&q, 0, sizeof q);
    q.op = op;
    q.client = (uint32_t)cl_of(c);
    q.top = top;
    q.a = a;
    if (s) strlcpy(q.s, s, sizeof q.s);
    if (t) strlcpy(q.t, t, sizeof q.t);
    if (u) strlcpy(q.u, u, sizeof q.u);
    return sess_io(&q);
}

void sess_client_gone(struct sess_client *c)
{
    int i = cl_of(c);
    simple(c, WMI_CLGONE, 0, 0, 0, 0, 0);
    if (i >= 0 && i < CL_MAX) cls[i].used = 0;
}

int sess_toplevel(struct sess_client *c, uint32_t toplevel, const char *key, ui_window **win, int *cw, int *ch)
{
    struct wmio_sess q;
    memset(&q, 0, sizeof q);
    q.op = WMI_TOPLEVEL;
    q.client = (uint32_t)cl_of(c);
    q.top = toplevel;
    if (key) strlcpy(q.s, key, sizeof q.s);
    long r = sess_io(&q);
    *win = 0;
    if (r == 1 && q.a) {
        *win = comp_int_handle((uint32_t)q.a);     /* the ghost: ours, or one the kernel opened */
        *cw = q.b;
        *ch = q.c;
        if (!*win) r = 0;
    }
    return (int)r;
}

void sess_toplevel_mapped(struct sess_client *c, uint32_t toplevel, ui_window *win)
{
    simple(c, WMI_MAPPED, toplevel, (int)(uint32_t)(uintptr_t)win, 0, 0, 0);
    comp_wins_dirty();
}

int sess_toplevel_shown(struct sess_client *c, uint32_t toplevel, ui_handler on_event, void *user)
{
    (void)on_event; (void)user;                    /* the caller claims the ghost when this says 1 */
    return (int)simple(c, WMI_SHOWN, toplevel, 0, 0, 0, 0);
}

void sess_toplevel_gone(struct sess_client *c, uint32_t toplevel) { simple(c, WMI_GONE, toplevel, 0, 0, 0, 0); }
void sess_ready(struct sess_client *c, uint32_t serial) { simple(c, WMI_READY, 0, (int)serial, 0, 0, 0); }

void sess_keep_fd(struct sess_client *c, const char *name, void *ref)
{
    struct pfile *f = ref;
    simple(c, WMI_KEEP_FD, 0, f ? f->fd : -1, name, 0, 0);     /* the kernel takes its own reference */
    if (f) proc_pfile_put(f);
}

void sess_notify(struct sess_client *c, const char *title, const char *body, const char *icon)
{
    simple(c, WMI_NOTIFY, 0, 0, title, body, icon);
}

void sess_widget(struct sess_client *c, const char *icon, const char *label) { simple(c, WMI_WIDGET, 0, 0, icon, label, 0); }

/* WME_SESS: u32 client, op, top, i32 a, b, char s[256] */
void comp_sess_event(const uint8_t *p, uint32_t len)
{
    if (len < 20 + 256) return;
    uint32_t i = rd32(p), op = rd32(p + 4), top = rd32(p + 8);
    int a = (int)rd32(p + 12), b = (int)rd32(p + 16);
    char s[256];
    memcpy(s, p + 20, sizeof s);
    s[255] = 0;
    if (i >= CL_MAX || !cls[i].used) {
        if (op == WMS_KEPT_FD && a >= 0) dv_close(a);
        return;
    }
    const struct sess_client_ops *o = cls[i].ops;
    void *ctx = cls[i].ctx;
    switch (op) {
    case WMS_PREPARE: o->prepare(ctx, (uint32_t)a, s); break;
    case WMS_OPEN: o->open(ctx, s); break;
    case WMS_KEPT_FD: o->kept_fd(ctx, s, a >= 0 ? pf_new(a) : 0); break;
    case WMS_ASSIGN: o->assign_key(ctx, top, s, a); break;
    case WMS_CONFIGURE: o->configure(ctx, top, a, b); break;
    case WMS_CLOSE: o->close(ctx, top); break;
    }
}

void comp_sys_init(void) { bus_action((uint64_t)(uintptr_t)on_bus); }
