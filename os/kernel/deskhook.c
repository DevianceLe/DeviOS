/* deskhook.c -- the core's side of the desktop module (deskmod.h has the design): the main
 * loop, the names the rest of the core and other modules call, and the table of ring-3 daemons (svc.h). */
#include "ui_priv.h"
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "task.h"
#include "vfs.h"
#include "input.h"
#include "desktop.h"
#include "session.h"
#include "devwm.h"
#include "kdisp.h"
#include "kcursor.h"
#include "proc.h"
#include "r3apps.h"
#include "net.h"
#include "update.h"
#include "update_progress.h"
#include "svc.h"
#include "installmod.h"
#include "recovery.h"
#include "livepatch.h"     /* DV_NOPATCH */
#include "trywd.h"
#include "modlive.h"
#include "deskmod.h"

void intro_shutdown_end(void);

int desk_live, desk_gate = 1, desk_stand_in;
uint64_t wm_idle_us;           /* CPU 0's idle time in the loop (task.c, proc.c, linux.ko) */
void wm_worker_wait(void) { }  /* vga.c: no compositor worker in the kernel */

static struct module *desk;
static const struct desk_ops *ops;
static uint64_t away_ms;       /* it went (a crash, a reload that failed): when; 0: it never came */

/* ---- the module comes and goes */
static void gone(struct module *m, int handover)
{
    (void)handover;
    if (m != desk) return;
    desk = 0;
    ops = 0;
    away_ms = clock_ms();
}
static int busy(char *msg, int cap) { strlcpy(msg, "the desktop runs in it", (size_t)cap); return 1; }
static const struct mod_live_ops live_ops = { 0, 0, busy };

int desk_ops_register(struct module *self, const struct desk_ops *o)
{
    static int hooked;
    if (o->version != DESKMOD_VERSION || o->size != sizeof *o) {
        klog(KLOG_ERR, "desktop: desktop.ko speaks version %u to this core's %u: not used", o->version, DESKMOD_VERSION);
        return -EPROTO;
    }
    int rc = hooked ? 0 : mod_on_gone(gone);
    if (rc) return rc;
    hooked = 1;
    desk = self;
    ops = o;
    return mod_live_register(mod_name(self), &live_ops);
}

/* ---- the calls: guarded (module.c), so a crash in one ends that call.  op: the function's place in the table */
static __attribute__((noinline)) long go(long a, long b, long c, long d, size_t op)
{
    const struct desk_ops *o = ops;
    return mod_call(desk, o ? *(const void *const *)(const void *)((const char *)o + op) : 0, a, b, c, d);
}
/* 0 when there is no desktop */
static __attribute__((noinline)) int go0(long a, long b, long c, long d, size_t op)
{
    int r = (int)go(a, b, c, d, op);
    return r == -ENOSYS || r == -ENODEV || r == -EFAULT ? 0 : r;
}
#define L(x) (long)(uintptr_t)(x)
#define OP(f) offsetof(struct desk_ops, f)

void wm_present_enable(int on)
{
    desk_gate = on;
    if (on && rescue_shown()) rescue_redraw();
    go(on, 0, 0, 0, OP(present_enable));
}
void kcursor_after_present(int x, int y, int w, int h) { go(x, y, w, h, OP(after_present)); }
int  kdisp_in_recovery(void) { return go0(0, 0, 0, 0, OP(in_recovery)); }
void kdisp_rescue_done(void) { go(0, 0, 0, 0, OP(rescue_done)); }
void kdisp_desktop_restart(void)             /* the rescue screen's `desktop` */
{
    char m[160];
    if (ops) { go(0, 0, 0, 0, OP(restart)); return; }
    if (mod_load("desktop", 0, m, sizeof m)) { klog(KLOG_ERR, "desktop: %s", m); rescue_message(m); }
}
int  devwm_live(void) { return go0(0, 0, 0, 0, OP(comp_up)); }
int  devwm_wl_clients(void) { return go0(0, 0, 0, 0, OP(wl_clients)); }
int  wl_stats_text(char *b, int cap) { return go0(L(b), cap, 0, 0, OP(wl_stats)); }
struct ui_window *wm_win_by_index(int i)
{
    long r = go(i, 0, 0, 0, OP(window));
    return r < 0 && r >= -4095 ? 0 : (struct ui_window *)(uintptr_t)r;
}

void ui_notify(const char *title, const char *body, int icon)
{
    if (ops) go(L(title), L(body), icon, 0, OP(notify));
    else klog(KLOG_NOTICE, "notify: dropped (no desktop), %u characters", (unsigned)strlen(title ? title : ""));     /* not its words (kui.c) */
}
void taskbar_set_update_badge(int badge) { go(badge, 0, 0, 0, OP(badge)); }
int  ui_app_launch(const char *id, const char *arg) { return (int)go(L(id), L(arg), 0, 0, OP(launch)); }
void settings_launch(const char *page) { ui_app_launch("settings", page); }
int  desk_open_path(const char *path) { return (int)go(L(path), 0, 0, 0, OP(open_path)); }
int  ui_app_set_hidden(const char *id, int hidden) { return (int)go(L(id), hidden, 0, 0, OP(set_hidden)); }
int  desk_app_name(int pid, char *b, int cap) { return go0(pid, L(b), cap, 0, OP(app_name)); }
void update_progress(int stage, uint64_t done, uint64_t total, const char *label)
{
    go(stage, (long)done, (long)total, L(label), OP(progress));
}
void update_progress_view(struct upr_view *v)
{
    memset(v, 0, sizeof *v);
    go(L(v), 0, 0, 0, OP(progress_view));
}

int  session_launch(const char *id, const char *arg) { return (int)go(L(id), L(arg), 0, 0, OP(sess_launch)); }
int  session_app_restart(const char *id, const char *from, const char *to) { return (int)go(L(id), L(from), L(to), 0, OP(sess_restart)); }
int  session_app_close(const char *id, char *why, int cap) { return go0(L(id), L(why), cap, 0, OP(sess_close)); }
void session_apps_changed(void) { go(0, 0, 0, 0, OP(sess_apps_changed)); }
int  session_prepare_all(int reason) { return go0(reason, 0, 0, 0, OP(sess_prepare_all)); }
int  session_pending(void) { return go0(0, 0, 0, 0, OP(sess_pending)); }
int  session_record(char *b, size_t cap) { return (int)go(L(b), (long)cap, 0, 0, OP(sess_record)); }
int  session_restore_record(const char *b, size_t len) { return (int)go(L(b), (long)len, 0, 0, OP(sess_restore)); }
void session_end_all(void) { go(0, 0, 0, 0, OP(sess_end_all)); }

/* ---- the ring-3 daemons (svc.h): asked for here at any time, run by svc.c (in linux.ko, which their
 * programs need anyway) */
struct svc svc_tab[SVC_MAX];
struct svc *svc_add(const struct svc_def *d)
{
    for (int i = 0; i < SVC_MAX; i++) {
        struct svc *s = &svc_tab[i];
        if (s->used) continue;
        s->d = *d;
        s->used = 1;
        return s;
    }
    klog(KLOG_ERR, "%s: no room for %s (svc)", d->log, d->name);
    return 0;
}
int svc_pid(struct svc *s) { return s && s->pid > 0 ? s->pid : 0; }
void svc_kill(struct svc *s, const char *why)
{
    if (!svc_pid(s)) return;
    klog(KLOG_WARN, "%s: ending %s (pid %d): %s", s->d.log, s->d.name, s->pid, why);
    proc_kill(s->pid, SIGKILL);
}

/* ------------------------------------------------------------------ the loop */
void desk_rescue_live(void)
{
    if (desk_live) return;
    rescue_tick(0);                          /* drawn into the back buffer: the intro fades into it */
    intro_finish();
    desk_live = 1;
    rescue_redraw();
}

/* the rescue screen where a desktop would be: the installer's (its status screen lies over it), or no desktop.ko */
static void stand_in(const char *why)
{
    desk_stand_in = 1;
    rescue_show(1, why);
    if (desk_live) return;
    desk_rescue_live();
    rescue_tick(1);
    debug_desktop_up();
}

static __attribute__((noinline)) void desk_start(void)
{
    intro_progress(560, "desktop");
    vfs_mkdir_p("/tmp", 0777);
    vfs_mkdir_p("/home/user", 0755);
    recovery_stage("desktop");
    rescue_init();
    intro_progress(700, "display");
    if (!install_active()) return;
    install_screen();                        /* installer mode: dv-install and its screen, no desktop until it is done */
    stand_in(install_note());
    klog(KLOG_NOTICE, "install: screen up %dx%d", vga_w, vga_h);
}

/* no desktop.ko: the rescue screen has the display and the keyboard */
static void no_desk(void)
{
    static int said;
    struct input_event ev;
    if (away_ms && clock_ms() - away_ms < 5000) {      /* it crashed: it is back in a second; the events wait */
        if (!desk_live) intro_progress(950, "desktop");
        return;
    }
    if (!said++) klog(KLOG_ERR, "desktop: desktop.ko is not loaded: the rescue screen has the display");
    if (!install_active()) trywd_failed("its desktop (desktop.ko) does not run");    /* a new version's first start: back to the one before */
    if (!rescue_shown() || !desk_live)
        stand_in(install_active() ? install_note() :
                 "The desktop's add-on (desktop.ko) is not loaded. Type modload desktop to load it. If that fails: "
                 "dv-recovery repair, then modload desktop again.");
    for (int n = 0; n < 128 && input_next(&ev); n++) rescue_input(&ev);
    rescue_tick(desk_gate);
}

/* one round, after the pollers: when it may sleep the time, else 0 */
static __attribute__((noinline)) uint64_t desk_work(void)
{
    int more = 0;
    if (install_go_live_pending() && !install_go_live()) intro_shutdown_end();      /* installed: the desktop starts, with no restart */
    if (ops) more = (int)go(0, 0, 0, 0, OP(pass));
    else no_desk();
    return more > 0 || kloop_busy() || input_pending() ? 0 : clock_us();
}

/* Always on task 0's stack, so a live patch cannot replace it: only the loop itself. */
DV_NOPATCH(desktop_run);
void desktop_run(void)
{
    desk_start();
    for (;;) {
        kloop_step();
        uint64_t t = desk_work();
        if (!t) continue;
        kloop_idle();
        wm_idle_us += clock_us() - t;
    }
}
