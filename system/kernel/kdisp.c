/* kdisp.c -- the kernel's display loop (it replaces desktop.c,
 * the kernel desktop, when the compositor and the shell left for ring 3).
 *
 * At boot it starts dv-compositor (user/comp/, session app "dvcomp") and
 * dv-shell, keeps the intro going until the compositor's first frame is in
 * the back buffer, cross-fades into it and logs "wm: desktop up WxH".
 * From then on CPU 0 only moves the pointer and hands input to /dev/input
 * (the compositor grabs it); the compositor composes and presents.
 *
 * The rescue screen (rescue.c: a text console with a shell) takes the
 * screen when the compositor does not come up (20 s), when it ends (it is
 * started again, up to 3 times a minute) and on Ctrl+Alt+Shift+T, which also
 * gives the desktop back.  Installer mode (install_active) shows only the
 * rescue screen (under the installer's status screen) until install_go_live.
 * (the kernel has no window toolkit and no kernel windows.)
 *
 * Markers: "wm: desktop up WxH (dv-compositor pid N)", "kdisp: starting
 * dv-compositor", "kdisp: dv-compositor gone (why)", "rescue: shown (why)". */
#include "ui_priv.h"          /* ui_notify, ui_app_launch, ui_theme_init (the registry, ui_app.c) */
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "task.h"
#include "vfs.h"
#include "vga.h"
#include "io.h"
#include "desktop.h"
#include "input.h"
#include "session.h"
#include "devshell.h"
#include "sound.h"          /* devsnd_boot */
#include "devwm.h"
#include "kdisp.h"
#include "kcursor.h"
#include "proc.h"
#include "r3apps.h"
#include "livepatch.h"     /* DV_NOPATCH */
#include "recovery.h"
#include "trywd.h"
#include "handover.h"      /* coreswap_desktop_up */

#define COMP_ID     "dvcomp"
#define UP_WAIT_MS  20000
#define RETRY_MS    1500
#define RETRY_MAX   3

extern int stub_gui_disk_ready __attribute__((weak));
int install_active(void);
const char *install_note(void);
void install_screen(void);
int install_go_live_pending(void);
int install_go_live(void);
void intro_shutdown_end(void);
int intro_active(void);

static int live;               /* the intro is over: someone presents */
static int gate = 1;           /* wm_present_enable: intro.c's full-screen views have the screen when 0 */
static int comp_pid;           /* the compositor holding /dev/fb */
static int comp_up;            /* its first frame went to the screen */
static int user_rescue;        /* Ctrl+Alt+Shift+T asked for the rescue display */
static uint64_t gone_t, start_t;
static char last_why[64];      /* why the last start failed (the rescue screen keeps saying it) */
static int starts, retries_t0;
static int started;            /* the desktop (compositor + shell) was started */
extern uint64_t devfb_frames; /* devfb.c */
static uint64_t rec_f0, rec_at;
static int good;               /* the desktop has worked in this start */
static int rec;                /* Recovery has the screen, not the desktop */
int wm_build_requested;        /* F1 (devwm.c: WMQ_BUILD) */
uint64_t wm_idle_us;           /* CPU 0's idle time in the loop (task.c, wmstat.c) */
void wm_worker_wait(void) { }

/* ---------------- time (net.c uses these) ---------------- */
uint32_t desk_tsc_k(void)
{
    uint32_t lo, hi;
    __asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
    return (uint32_t)((((uint64_t)hi << 32) | lo) >> 10);
}

uint32_t desk_tsc_per_ms(void)
{
    static uint32_t per_ms;
    if (!per_ms) {
        uint32_t c = desk_tsc_k();
        delay_us(10000);
        per_ms = (desk_tsc_k() - c) / 10;
        if (!per_ms) per_ms = 1;
    }
    return per_ms;
}

uint32_t desk_ms(void) { return (uint32_t)clock_ms(); }

/* ---------------- the ring-3 boot check and the F1 build ---------------- */
/* the old i386 loader stub is gone. The boot's proof that ring 3 works is a real program: BOOTCHECK
 * (user/bootcheck/bootcheck.c, a static ELF64 Linux program built by the OS's own compiler) runs once,
 * prints "bootcheck: ..." (to the log through /dev/applog) and exits 0. anything else gives "loader:
 * bootcheck failed". It is started from a timer on the main loop and retried for 30 s while the Linux
 * program layer is not there yet (it may come as a module). */
/* in /usr/bin: a netboot root keeps the exec bit only for packed folders */
#define BOOTCHECK "/usr/bin/devios-bootcheck"
static int bc_pid, bc_tries;
static void bootcheck_start(void *arg);
static void bootcheck_poll(void *arg)
{
    (void)arg;
    int st = 0, r = proc_exit_status(bc_pid, &st);
    if (r == 0) { ktimer_start(20, bootcheck_poll, 0); return; }
    if (r == 1) proc_reap(bc_pid);
    int code = r != 1 ? -1 : PROC_WIFSIGNALED(st) ? 128 + PROC_WTERMSIG(st) : PROC_WEXITSTATUS(st);
    if (code == 0) klog(KLOG_INFO, "loader: returned code=0 (%s pid %d)", BOOTCHECK, bc_pid);
    else klog(KLOG_ERR, "loader: bootcheck failed: %s pid %d status %d", BOOTCHECK, bc_pid, code);
}
static void bootcheck_start(void *arg)
{
    (void)arg;
    static char *const argv[] = { "bootcheck", 0 };
    static char *const envp[] = { "PATH=/usr/bin:/bin", "HOME=/", 0 };
    static const char *const io[3] = { "/dev/null", "/dev/applog", "/dev/applog" };
    struct proc_spawn_opts o = { -1, -1, -1, "/", -1, PROC_SPAWN_NO_TTY };
    int pid = proc_spawn_io(BOOTCHECK, argv, envp, &o, io);
    if (pid > 0) {
        bc_pid = pid;
        ktimer_start(20, bootcheck_poll, 0);
        return;
    }
    if (pid != -ENOENT && ++bc_tries < 60) { ktimer_start(500, bootcheck_start, 0); return; }
    klog(KLOG_ERR, "loader: bootcheck failed: %s did not start (%s)", BOOTCHECK, kstrerror(pid));
}

/* F1 (the compositor sends WMQ_BUILD): build /hello.c with the OS's own 64-bit
 * compiler and linker and run it; the result is a notification, as in the
 * i386 days.  (dvsh -c in the background; the kernel Terminal
 * would take the screen as the rescue display.)  hello.c brings its own
 * _start and system calls. */
#define F1_CMD "cc -c /hello.c -o /tmp/hello.o && ld -static -e _start /tmp/hello.o -o /tmp/hello && /tmp/hello"
static int f1_pid;
static void f1_poll(void *arg)
{
    (void)arg;
    int st = 0, r = proc_exit_status(f1_pid, &st);
    if (r == 0) { ktimer_start(50, f1_poll, 0); return; }
    if (r == 1) proc_reap(f1_pid);
    int code = r != 1 ? -1 : PROC_WIFSIGNALED(st) ? 128 + PROC_WTERMSIG(st) : PROC_WEXITSTATUS(st);
    char msg[96];
    ksnprintf(msg, sizeof msg, code == 0 ? "hello.c was built and ran: exit code %d." : "hello.c did not build or run: exit code %d.", code);
    klog(KLOG_INFO, "cc: F1 build of /hello.c: exit code %d", code);
    ui_notify("Build finished", msg, code == 0 ? UI_ICON_INFO : UI_ICON_WARNING);
    f1_pid = 0;
}
static void do_build(void)
{
    if (f1_pid) return;
    static char *const argv[] = { "dvsh", "-c", F1_CMD, 0 };
    static char *const envp[] = { "PATH=/usr/bin:/bin", "HOME=/home/user", 0 };
    static const char *const io[3] = { "/dev/null", "/dev/applog", "/dev/applog" };
    struct proc_spawn_opts o = { -1, -1, -1, "/tmp", -1, PROC_SPAWN_NO_TTY };
    klog(KLOG_INFO, "cc: F1 build of /hello.c");
    int pid = proc_spawn_io("/usr/bin/dvsh", argv, envp, &o, io);
    if (pid <= 0) { ui_notify("Build", "The shell (/usr/bin/dvsh) could not be started.", UI_ICON_WARNING); return; }
    f1_pid = pid;
    ktimer_start(50, f1_poll, 0);
}

/* ---------------- who has the screen ---------------- */
int kdisp_live(void) { return live; }
int kdisp_presenting(void) { return live && gate && comp_pid && !rescue_shown(); }

static void present_all(void)
{
    if (!live || !gate) return;
    vga_present_rect(0, 0, vga_w, vga_h);
    kcursor_enable(1);
    kcursor_update();
}

static void rescue_on(const char *why)
{
    if (rescue_shown()) { if (why) rescue_message(why); return; }
    devwm_suspend(1);
    rescue_show(1, why);
}

static void rescue_off(void)
{
    if (!rescue_shown()) return;
    rescue_show(0, 0);
    devwm_suspend(0);                         /* it redraws everything */
    present_all();
}

void kdisp_fb_owner(int pid)
{
    if (pid) {
        comp_pid = pid;
        rec_f0 = devfb_frames;
        return;
    }
    if (!comp_pid) return;
    klog(KLOG_WARN, "kdisp: dv-compositor pid %d gave the screen back", comp_pid);
    comp_pid = 0;
    comp_up = 0;
    gone_t = clock_ms();
    if (rec) rescue_redraw();
    if (started) rescue_on("The desktop (dv-compositor) stopped; it is being started again.");
}

/* devshell.c: dv-shell is missing (1) or back (0); the screen goes back only
 * when nobody asked for the rescue screen or works in it */
void kdisp_rescue(int on, const char *why)
{
    if (rec) return;                                   /* no shell is expected there */
    if (on) {
        rescue_on(why);
        if (!good) rec_at = clock_ms() + 8000;         /* a shell that never came up: Recovery */
        return;
    }
    rec_at = 0;
    if (comp_up && !user_rescue && !rescue_in_use()) rescue_off();
}

/* Recovery (dv-recovery on /dev/fb) in place of the desktop: asked for at the start, F8
 * until the desktop shows, or a desktop that does not come up; the rescue screen only if that fails too */
int kdisp_in_recovery(void) { return rec; }
static void rec_start(const char *why)
{
    if (rec) return;
    rec = 1;
    started = 0;
    devshell_stop();
    session_kill(COMP_ID);
    comp_pid = comp_up = 0;
    recovery_begin(why);
}

/* the rescue shell ended (exit) while the desktop runs: the desktop again */
void kdisp_rescue_done(void)
{
    if (rec && !comp_up) { user_rescue = 0; recovery_again(); return; }
    if (comp_up) { user_rescue = 0; rescue_off(); }
}

void kdisp_rescue_key(void)
{
    if (install_active()) return;
    if (rescue_shown() && comp_up) { user_rescue = 0; rescue_off(); return; }
    user_rescue = 1;
    rescue_on(comp_up ? "You asked for the rescue screen." : 0);   /* its shell starts with it */
}

void wm_present_enable(int on)
{
    gate = on;
    if (!on) { kcursor_enable(0); return; }
    if (rescue_shown()) rescue_redraw();
    present_all();
}

/* ---------------- the desktop's processes ---------------- */
static void comp_start(void)
{
    start_t = clock_ms();
    starts++;
    klog(KLOG_INFO, "kdisp: starting dv-compositor");
    int r = session_launch(COMP_ID, 0);
    if (r < 0 && r != -EALREADY) {
        char b[120];
        const char *why = r == -ENOENT ? "it is not installed" : kstrerror(r);
        ksnprintf(b, sizeof b, "The desktop (dv-compositor) would not start: %s.", why);
        klog(KLOG_ERR, "kdisp: %s", b);
        rescue_on(b);
        gone_t = clock_ms();                   /* the retries below, with this reason kept */
        strlcpy(last_why, why, sizeof last_why);
        if (starts >= 2) rec_at = clock_ms();   /* it cannot run at all */
    }
}

static void desktop_start(void)
{
    started = 1;
    retries_t0 = (int)(clock_ms() / 1000);
    comp_start();
    devsnd_boot();          /* dv-sound (event sounds, sound.conf) starts with the desktop */
    devshell_boot();
}

/* the rescue shell's `desktop`: start dv-compositor again, now (its restart limit starts over) */
void kdisp_desktop_restart(void)
{
    if (!started) return;
    starts = 0;
    retries_t0 = (int)(clock_ms() / 1000);
    klog(KLOG_INFO, "kdisp: the rescue shell restarts the desktop");
    if (comp_pid) { proc_kill(comp_pid, 9); return; }    /* comp_watch starts the next one */
    gone_t = 0;
    comp_start();
}

/* the compositor's first frame waits in the back buffer: on screen with it */
static void go_live(void)
{
    if (!live) {
        intro_progress(1000, "ready");
        intro_finish();             /* cross-fade into the back buffer */
        live = 1;
    }
    comp_up = 1;
    last_why[0] = 0;
    if (rescue_shown() && !user_rescue && !rescue_in_use()) rescue_off();
    present_all();
    static int once;
    if (once++) { klog(KLOG_INFO, "kdisp: the desktop is back (dv-compositor pid %d)", comp_pid); return; }
    klog(KLOG_INFO, "wm: desktop up %dx%d (dv-compositor pid %d)", vga_w, vga_h, comp_pid);
    recovery_stage("shell");
    debug_desktop_up();
    session_desktop_up();           /* session.restore= */
    if (recovery_safe()) ui_notify("Safe start", "Only the parts DeviOS needs are on, this one time. The next restart is a normal one.", UI_ICON_INFO);
    coreswap_desktop_up();          /* after a core swap, the session comes back */
}

static void open_from_cmdline(void)
{
    const char *v = kcmdline_get("ui.open");
    char buf[160], *s, *e;
    if (!v) return;
    strlcpy(buf, v, sizeof buf);
    s = buf;
    while (*s) {
        e = s;
        while (*e && *e != ',') e++;
        char c = *e;
        *e = 0;
        char *arg = strchr(s, ':');
        if (arg) *arg++ = 0;
        ui_app_launch(s, arg);
        s = c ? e + 1 : e;
    }
}

/* the compositor's health: its first frame, its end, its restarts */
static void rec_watch(void)
{
    static int told;
    if (!comp_up) { session_kill(COMP_ID); devshell_stop(); }        /* one dv-session was just starting */
    if (comp_pid && comp_pid == recovery_pid() && !comp_up && (devfb_frame_waiting() || devfb_frames != rec_f0)) {    /* its first frame */
        if (!live) { intro_progress(1000, "ready"); intro_finish(); live = 1; }
        if (!user_rescue) rescue_off();
        comp_up = 1;
        told = 0;
        present_all();
        recovery_shown();
        trywd_off("Recovery is on the screen");      /* a person is here: a new core's deadline is over */
        klog(KLOG_NOTICE, "recovery: screen up %dx%d (pid %d)", vga_w, vga_h, comp_pid);
    }
    int r = recovery_poll(comp_up);
    if (r == REC_P_RUNS || told) return;
    told = 1;
    user_rescue = 1;
    trywd_off("Recovery's commands are on the screen");
    rescue_on(r == REC_P_SHELL ? "Type exit to go back to the Recovery screen." :
              "Recovery could not be started. The commands below still work.");
}

static void comp_watch(void)
{
    uint64_t now = clock_ms();
    if (rec) { rec_watch(); return; }
    if (started && !comp_up && recovery_wanted()) { rec_start("key"); return; }     /* F8 while the desktop comes up */
    static uint64_t ok_t;                      /* compositor and shell up for 10 s: a good start */
    if (!comp_up || !devshell_up() || rescue_shown()) ok_t = now;
    else if (!good && now - ok_t > 10000) { good = 1; recovery_worked(); }
    if (rec_at && now > rec_at) {
        rec_at = 0;
        if (!user_rescue && !rescue_in_use()) { rec_start("desktop"); return; }
    }
    if (!started) return;
    if (comp_pid && !comp_up && devfb_frame_waiting()) {
        go_live();
        static int opened;
        if (!opened++) open_from_cmdline();
    }
    if (comp_pid && !comp_up && live && kdisp_presenting()) go_live();   /* after a restart: its presents show */
    if (comp_pid) {
        int st;
        if (proc_alive(comp_pid) && proc_exit_status(comp_pid, &st) != 1) {
            static int slow;
            if (!comp_up && live && !slow && now - start_t > UP_WAIT_MS) {   /* it holds the screen but draws nothing */
                slow = 1;
                rescue_on("The desktop (dv-compositor) did not draw in 20 seconds.");
                rec_at = now + 8000;
            }
            return;
        }
        kdisp_fb_owner(0);                     /* it died holding the screen */
    }
    if (!gone_t && now - start_t > UP_WAIT_MS) {
        gone_t = now;
        rescue_on("The desktop (dv-compositor) did not come up in 20 seconds.");
    }
    if (!gone_t || now - gone_t < RETRY_MS) return;
    if ((int)(now / 1000) - retries_t0 > 60) { retries_t0 = (int)(now / 1000); starts = 0; }
    if (starts > RETRY_MAX) {
        static int told;
        if (!told++) {
            char b[160];
            ksnprintf(b, sizeof b, "The desktop (dv-compositor) keeps stopping%s%s%s. The rescue shell is below.",
                      last_why[0] ? " (" : "", last_why, last_why[0] ? ")" : "");
            klog(KLOG_ERR, "kdisp: dv-compositor keeps ending; Recovery takes over (%s)", b);
            if (!user_rescue && !rescue_in_use()) rec_start("desktop");
            else rescue_on(b);
        }
        return;
    }
    gone_t = 0;
    comp_start();
}

/* ---------------- the loop ---------------- */
DV_NOPATCH(desktop_iterate);
void desktop_iterate(void)
{
    struct input_event ev;
    int n = 0, mouse = 0;
    if (install_go_live_pending()) {
        if (install_go_live(), !install_active() && !started) {
            intro_shutdown_end();
            desktop_start();
        }
    }
    kloop_step();
    while (n < 128 && input_next(&ev)) {
        n++;
        if (ev.type == INPUT_MOUSE) { kcursor_move(ev.mouse.x, ev.mouse.y); mouse = 1; }
        const struct input_key *k = &ev.key;
        if (ev.type == INPUT_KEY && k->down && k->code == KEY_T && (k->mods & MOD_CTRL) && (k->mods & MOD_ALT) &&
            (k->mods & MOD_SHIFT)) { kdisp_rescue_key(); continue; }
        if (!rescue_shown() && comp_pid) { devin_take(&ev); continue; }
        if (rescue_shown()) rescue_input(&ev);
    }
    if (mouse && live && gate && !rescue_shown()) kcursor_update();
    comp_watch();
    devwm_tick();
    devshell_tick();
    if (!(rec && comp_pid && !comp_up)) rescue_tick(live && gate);  /* Recovery has the screen: nothing over its first picture */
}

DV_NOPATCH(desktop_run);
void desktop_run(void)
{
    int inst = install_active();
    if (&stub_gui_disk_ready) stub_gui_disk_ready = 1;
    intro_progress(560, "desktop");
    vfs_mkdir_p("/tmp", 0777);
    vfs_mkdir_p("/home/user", 0755);
    if (recovery_safe()) {          /* the default look; no boot jobs, no apps started (their once-a-boot marks) */
        ui_theme_apply(&ui_cur_theme);
        vfs_write_all("/tmp/.dv-session-boot", "jobs\nrestore\n", 13);
        vfs_write_all("/tmp/.dv-shell-autostart", "", 0);
    } else ui_theme_init();
    recovery_stage("desktop");
    kcursor_init();
    rescue_init();                  /* the rescue screen */
    intro_progress(700, "display");
    if (inst) install_screen();
    ktimer_start(1, bootcheck_start, 0);   /* the ring-3 boot check (above) */
    intro_progress(880, "loader");
    session_init();                 /* app manifests, the session manager */
    if (!inst && recovery_wanted()) rec_start("asked");
    else if (!inst) desktop_start();
    intro_progress(950, "desktop");
    if (inst) {
        rescue_show(1, install_note());
        rescue_tick(0);             /* drawn into the back buffer: the intro fades into it */
        intro_finish();
        live = 1;
        rescue_redraw();
        rescue_tick(1);
        kcursor_enable(1);
        klog(KLOG_NOTICE, "install: screen up %dx%d", vga_w, vga_h);
        debug_desktop_up();
    } else {
        /* the intro plays on until the compositor's first frame (comp_watch goes live) */
        uint64_t t0 = clock_ms();
        while (!live && clock_ms() - t0 < UP_WAIT_MS && !(rescue_shown() && !comp_pid)) {   /* it would not start: no wait */
            desktop_iterate();
            int p = 950 + (int)((clock_ms() - t0) * 49 / UP_WAIT_MS);
            intro_progress(p, "desktop");
            if (!live && !kloop_busy()) kloop_idle();
        }
        if (!live) {
            if (!rescue_shown()) rescue_on("The desktop (dv-compositor) did not come up in 20 seconds.");
            else rescue_on(0);
            rescue_tick(0);
            intro_finish();
            live = 1;
            rescue_redraw();
            kcursor_enable(1);
        }
    }

    for (;;) {
        desktop_iterate();
        if (wm_build_requested) {
            wm_build_requested = 0;
            do_build();
        }
        if (!kloop_busy() && !input_pending()) {
            uint64_t h = clock_us();
            kloop_idle();
            wm_idle_us += clock_us() - h;
        }
    }
}
