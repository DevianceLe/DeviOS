/* comp_shot.c -- screenshots: Print Screen, in dv-compositor, which has the finished frame (docs/screenshots.md).
 *
 *   Print Screen          the whole desktop: every monitor, side by side as they stand (the canvas, comp_out.h)
 *   Shift+Print Screen    the monitor the pointer is on
 *   Alt+Print Screen      the window in use, with its title bar (and whatever lies over it)
 *   "shot", "shot screen", "shot window" on /run/dv-lock (lock.c): the same from a program or a script (never from
 *                         one inside the fence: lock.c asks linux.ko)
 *
 * The picture is the frame the monitors show (vga_backbuf), without the pointer: the kernel's pointer is never in
 * that frame, and where dv-compositor draws the pointer itself (several monitors, an account's larger pointer:
 * comp_ptr.c) it is held out of the one frame the picture is taken from.  The pixels are copied on the loop (a few
 * ms for 9 Mpx); the PNG (apps/appkit/kit/app_png.c) is made and written by a thread of our own, and the toast comes
 * when the file is on the disk:
 *     HOME/Pictures/Screenshots/screenshot-YYYYMMDD-HHMMSS.png   (local time; -2, -3 ... within the same second,
 *                                                                as the Camera's photo-YYYYMMDD-HHMMSS.jpg)
 * HOME is the signed-in account's (/run/devios/account), else /home/user.  Nothing behind the lock or the sign-in
 * screen (wm_route gives them every key) or while the screen is off, and one picture at a time.
 * Markers: "comp: screenshot WxH (what) N KB in N ms", "comp: screenshot not saved (what): <error>"; never the
 * file's or the account's name. */
#include "ui_priv.h"
#include "comp.h"
#include "comp_out.h"
#include "lock.h"
#include "../login/accounts.h"

uint8_t *app_kit_png(const uint32_t *px, int stride, int w, int h, int alpha, size_t *len);   /* apps/appkit/kit/app_png.c */
void clock_reload(void);                                                                      /* kernel/clock.c: clock.conf again */

#define SHOT_STACK (128 * 1024)
static const char *const what_s[] = { "", "desktop", "screen", "window" };

static int want;                            /* SHOT_*: taken right after this loop's frame (comp_shot_tick) */
static struct ui_rect want_r;               /* of the canvas */

/* the saver's job.  st: 0 none, 1 the thread has it, 2 it is done (err) and the loop shows the toast */
static struct {
    uint32_t *px;
    int w, h, what, err;
    size_t bytes;
    uint64_t t0;
    char dir[ACCT_HOME + 32], stamp[24], name[48];
} job;
static volatile int st;
static int thr;                             /* the thread: 0 not yet, 1 there, -1 none (the loop saves) */

static void save(void)
{
    char path[ACCT_HOME + 96];
    struct vfs_stat sb;
    size_t n = 0;
    uint8_t *png = app_kit_png(job.px, job.w, job.w, job.h, 0, &n);
    kmfree(job.px);
    job.px = 0;
    job.bytes = n;
    if (!png) { job.err = -ENOMEM; return; }
    job.err = vfs_mkdir_p(job.dir, 0755);
    if (!job.err) {
        ksnprintf(job.name, sizeof job.name, "screenshot-%s.png", job.stamp);
        ksnprintf(path, sizeof path, "%s/%s", job.dir, job.name);
        for (int k = 2; k < 100 && !vfs_stat(path, &sb); k++) {
            ksnprintf(job.name, sizeof job.name, "screenshot-%s-%d.png", job.stamp, k);
            ksnprintf(path, sizeof path, "%s/%s", job.dir, job.name);
        }
        job.err = vfs_write_all(path, png, n);
    }
    kmfree(png);
}

/* the thread: a picture of 9 Mpx is some hundred ms of PNG and a disk write, which the desktop does not wait for */
static void saver(void *arg)
{
    (void)arg;
    for (;;) {
        int s;
        while ((s = __atomic_load_n(&st, __ATOMIC_ACQUIRE)) != 1) dv_futex_wait(&st, s, -1);
        save();
        __atomic_store_n(&st, 2, __ATOMIC_RELEASE);
    }
}

/* Print Screen (wm.c), "shot" on the lock's socket (lock.c): what is taken is decided now, the picture comes after the
 * frame this loop composes */
void comp_shot_take(int what)
{
    if (lock_on() || wm_blank_on || want || what < SHOT_DESKTOP || what > SHOT_WINDOW) return;   /* the screen off: black */
    if (__atomic_load_n(&st, __ATOMIC_ACQUIRE) == 1) {     /* 2: on the disk, its toast comes first (comp_shot_tick) */
        ui_notify("Screenshot not taken", "The last one is still being saved.", UI_ICON_INFO);
        return;
    }
    struct ui_rect r = { 0, 0, vga_w, vga_h };
    if (what == SHOT_SCREEN) {
        int x, y;
        wm_pointer(&x, &y);
        comp_out_rect(comp_out_at(x, y), 0, 0, &r.x, &r.y, &r.w, &r.h);   /* in a gap: the primary */
    } else if (what == SHOT_WINDOW) {
        struct ui_window *w = wm_focused();
        if (!w) { ui_notify("Screenshot not taken", "No window is in use.", UI_ICON_INFO); return; }
        wm_frame_rect(w, &r);
    }
    want = what;
    want_r = r;
    comp_ptr_hold(1);                       /* our pointer stays out of the next frame */
}

/* the frame is composed: the picture from it, to the thread */
static void take(void)
{
    struct ui_rect r = want_r, all = { 0, 0, vga_w, vga_h };
    struct acct me;
    struct clock_tm tm;
    int what = want;
    want = 0;
    comp_ptr_hold(0);
    if (!ui_rect_isect(&r, &r, &all)) return;       /* a window off the canvas */
    uint32_t *px = kmalloc((size_t)r.w * (size_t)r.h * 4);
    if (!px) {
        klog(KLOG_WARN, "comp: screenshot not saved (%s): no memory for %dx%d", what_s[what], r.w, r.h);
        ui_notify("Screenshot not saved", kstrerror(-ENOMEM), UI_ICON_WARNING);
        return;
    }
    const uint32_t *bb = vga_backbuf();
    for (int y = 0; y < r.h; y++)
        memcpy(px + (size_t)y * (size_t)r.w, bb + (size_t)(r.y + y) * (size_t)vga_w + (size_t)r.x, (size_t)r.w * 4);
    memset(&job, 0, sizeof job);
    job.px = px;
    job.w = r.w;
    job.h = r.h;
    job.what = what;
    job.t0 = clock_ms();
    if (acct_current(&me)) strlcpy(me.home, ACCT_OLD_HOME, sizeof me.home);
    ksnprintf(job.dir, sizeof job.dir, "%s/Pictures/Screenshots", me.home);
    clock_reload();                                              /* the zone as it is now (Settings > Date and time) */
    clock_localtime((int64_t)(clock_time_ms() / 1000), &tm);
    clock_strftime(job.stamp, sizeof job.stamp, "%Y%m%d-%H%M%S", &tm);
    if (!thr) {
        int rc = dv_thread_spawn(saver, 0, SHOT_STACK);
        thr = rc < 0 ? -1 : 1;
        if (rc < 0) klog(KLOG_WARN, "comp: screenshots are saved without a thread (%d)", rc);
    }
    if (thr < 0) { save(); st = 2; return; }
    __atomic_store_n(&st, 1, __ATOMIC_RELEASE);
    dv_futex_wake(&st, 1);
}

/* the thread is done with the job: its toast, and the job is free again */
static void saved(void)
{
    st = 0;
    if (job.err) {
        klog(KLOG_WARN, "comp: screenshot not saved (%s): %s", what_s[job.what], kstrerror(job.err));
        ui_notify("Screenshot not saved", kstrerror(job.err), UI_ICON_WARNING);
        return;
    }
    klog(KLOG_INFO, "comp: screenshot %dx%d (%s) %u KB in %u ms", job.w, job.h, what_s[job.what],
         (unsigned)((job.bytes + 1023) / 1024), (unsigned)(clock_ms() - job.t0));
    char b[96];
    ksnprintf(b, sizeof b, "%s in Pictures > Screenshots", job.name);
    ui_notify("Screenshot saved", b, UI_ICON_IMAGE);
}

/* the loop, after wm_compose: the toast of one that is saved (before a new one takes the job), then a picture that was asked for */
void comp_shot_tick(void)
{
    if (__atomic_load_n(&st, __ATOMIC_ACQUIRE) == 2) saved();
    if (want && (comp_suspended() || lock_on())) {   /* the rescue screen or the lock came first: not their picture */
        klog(KLOG_INFO, "comp: screenshot (%s) not taken: the desktop is not on the screen", what_s[want]);
        want = 0;
        comp_ptr_hold(0);
    }
    if (want) take();
}

int comp_shot_wait_ms(void) { return st ? 50 : -1; }
