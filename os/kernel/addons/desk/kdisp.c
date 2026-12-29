/* kdisp.c -- the kernel's display loop (it replaces desktop.c,
 * the kernel desktop, when the compositor and the shell left for ring 3).
 *
 * At boot it starts dv-compositor (user/comp/, session app "dvcomp") and
 * dv-shell, keeps the intro going until the compositor's first frame is in
 * the back buffer, cross-fades into it and logs "wm: desktop up WxH".
 * From then on CPU 0 only moves the pointer and hands input to /dev/input
 * (the compositor grabs it); the compositor composes and presents.
 * (in desktop.ko; the loop itself is the core's, deskhook.c, and
 * calls kdisp_pass every round.  What waits for a moment has a deadline here,
 * not a timer: a crash in it then stays inside the module.)
 *
 * The rescue screen (rescue.c: a text console with a shell) takes the
 * screen when the compositor does not come up (20 s), when it ends (it is
 * started again, up to 3 times a minute) and on Ctrl+Alt+Shift+T, which also
 * gives the desktop back.  Installer mode (install_active) shows only the
 * rescue screen (under the installer's status screen) until install_go_live.
 * (the kernel has no window toolkit and no kernel windows.)
 *
 * bootsettle: at a start the desktop waits until the boot has settled: dv-session (user/session/settle.h) waits for
 * usbcore's first pass and the card's boot job (the monitors' heads) and then writes BS_DESKTOP (kernel/bootsettle.h);
 * the intro plays on meanwhile (BS_KDISP_CAP_MS at most).  A dv-session that does not settle says hello without
 * BS_SETTLING: the desktop starts then.  A live update of this module (started is 1) never waits.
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
#include "devwm.h"
#include "kdisp.h"
#include "kcursor.h"
#include "proc.h"
#include "r3apps.h"
#include "recovery.h"
#include "trywd.h"
#include "handover.h"      /* coreswap_desktop_up */
#include "deskmod.h"       /* desk_live, desk_gate */
#include "bootsettle.h"     /* bootsettle: BS_SETTLING, BS_DESKTOP */

#define COMP_ID     "dvcomp"
#define UP_WAIT_MS  20000
#define RETRY_MS    1500
#define RETRY_MAX   3

int install_active(void);
int power_stopping(void);      /* power.c: the machine shuts down; the programs are being ended */

static int comp_pid;           /* the compositor holding /dev/fb */
static int comp_up;            /* its first frame went to the screen */
static int user_rescue;        /* Ctrl+Alt+Shift+T asked for the rescue display */
static uint64_t comp_gone_t, start_t;
static char last_why[64];      /* why the last start failed (the rescue screen keeps saying it) */
static int starts, retries_t0;
static int started;            /* the desktop (compositor + shell) was started */
extern uint64_t devfb_frames; /* devfb.c */
static uint64_t rec_f0, rec_at;
static int rec_shell;          /* rec_at is for a missing dv-shell, not for the compositor */
static int slow;               /* the compositor holding the screen has been told off for drawing nothing */
static int good;               /* the desktop has worked in this start */
static int rec;                /* Recovery has the screen, not the desktop */
int wm_build_requested;        /* F1 (devwm.c: WMQ_BUILD) */

/* ---------------- the ring-3 boot check and the F1 build ---------------- */
/* the old i386 loader stub is gone.  The boot's proof that
 * ring 3 works is a real program: BOOTCHECK (user/bootcheck/bootcheck.c, a
 * static ELF64 Linux program built by the OS's own compiler) runs once,
 * prints "bootcheck: ..." (to the log through /dev/applog) and exits 0.  Its
 * exit status 0 gives the marker the release tool's test boot waits for,
 * "loader: returned code=0"; anything else gives "loader: bootcheck failed".
 * It is started from the loop and retried for 30 s while the Linux program
 * layer is not there yet (it may come as a module). */
/* in /usr/bin: a netboot root keeps the exec bit only for packed folders */
#define BOOTCHECK "/usr/bin/devios-bootcheck"
static int bc_pid, bc_tries;
static uint64_t bc_at;                  /* the next look at it; 0: done */
static void bootcheck_tick(uint64_t now)
{
    if (!bc_at || now < bc_at) return;
    if (bc_pid > 0) {
        int st = 0, r = proc_exit_status(bc_pid, &st);
        if (r == 0) { bc_at = now + 20; return; }
        if (r == 1) proc_reap(bc_pid);
        int code = r != 1 ? -1 : PROC_WIFSIGNALED(st) ? 128 + PROC_WTERMSIG(st) : PROC_WEXITSTATUS(st);
        if (code == 0) klog(KLOG_INFO, "loader: returned code=0 (%s pid %d)", BOOTCHECK, bc_pid);
        else klog(KLOG_ERR, "loader: bootcheck failed: %s pid %d status %d", BOOTCHECK, bc_pid, code);
        bc_at = 0;
        return;
    }
    static char *const argv[] = { "bootcheck", 0 };
    static char *const envp[] = { "PATH=/usr/bin:/bin", "HOME=/", 0 };
    static const char *const io[3] = { "/dev/null", "/dev/applog", "/dev/applog" };
    struct proc_spawn_opts o = { -1, -1, -1, "/", -1, PROC_SPAWN_NO_TTY };
    bc_at = 0;
    int pid = proc_spawn_io(BOOTCHECK, argv, envp, &o, io);
    if (pid > 0) { bc_pid = pid; bc_at = now + 20; return; }
    if (pid != -ENOENT && ++bc_tries < 60) { bc_at = now + 500; return; }
    klog(KLOG_ERR, "loader: bootcheck failed: %s did not start (%s)", BOOTCHECK, kstrerror(pid));
}

/* F1 (the compositor sends WMQ_BUILD): build /hello.c with the OS's own 64-bit
 * compiler and linker and run it; the result is a notification, as in the
 * i386 days.  (dvsh -c in the background; the kernel Terminal
 * would take the screen as the rescue display.)  hello.c brings its own
 * _start and system calls. */
#define F1_CMD "cc -c /hello.c -o /tmp/hello.o && ld -static -e _start /tmp/hello.o -o /tmp/hello && /tmp/hello"
static int f1_pid;
static uint64_t f1_at;
static void f1_tick(uint64_t now)
{
    if (!f1_pid || now < f1_at) return;
    f1_at = now + 50;
    int st = 0, r = proc_exit_status(f1_pid, &st);
    if (r == 0) return;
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
}

/* ---------------- who has the screen ---------------- */
int kdisp_live(void) { return desk_live; }
int kdisp_presenting(void) { return desk_live && desk_gate && comp_pid && !rescue_shown(); }

static void present_all(void)
{
    if (!desk_live || !desk_gate) return;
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
        start_t = clock_ms();                  /* a live update brings a new one: its 20 seconds begin here */
        return;
    }
    if (!comp_pid) return;
    int planned = desk_swap_now() && !rec;
    if (planned) {                                      /* an update's new version takes over (sessrelay.c): no rescue screen, no warning */
        desk_swap_until = 0;                            /* this end only */
        klog(KLOG_INFO, "kdisp: dv-compositor pid %d gave the screen back for the planned swap; the new version takes over", comp_pid);
    } else klog(KLOG_WARN, "kdisp: dv-compositor pid %d gave the screen back", comp_pid);
    comp_pid = 0;
    comp_up = 0;
    comp_gone_t = clock_ms();
    if (rec) rescue_redraw();
    if (started && !power_stopping() && !planned) rescue_on("The desktop (dv-compositor) stopped; it is being started again.");
}

/* devshell.c: dv-shell is missing (1) or back (0); the screen goes back only
 * when nobody asked for the rescue screen or works in it */
void kdisp_rescue(int on, const char *why)
{
    if (rec) return;                                   /* no shell is expected there */
    if (on) {
        rescue_on(why);
        if (!good) { rec_at = clock_ms() + 8000; rec_shell = 1; }   /* a shell that never came up: Recovery */
        return;
    }
    rec_at = 0;
    rec_shell = 0;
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

/* deskhook.c has set desk_gate and drawn the rescue screen again */
void wm_present_enable(int on)
{
    if (on) present_all();
    else kcursor_enable(0);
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
        comp_gone_t = clock_ms();                   /* the retries below, with this reason kept */
        strlcpy(last_why, why, sizeof last_why);
        if (starts >= 2) rec_at = clock_ms();   /* it cannot run at all */
    }
}

/* 1: an own build of the owner's that was on trial is being taken back first (svc.c, in linux.ko) */
static int own_first(void)
{
    int (*w)(void) = (int (*)(void))(uintptr_t)mod_symbol("ux_own_starting");
    return w && w();
}

/* bootsettle: 1 while the desktop waits for the boot to settle (kdisp_pass asks again; the comment at the top) */
static uint64_t settle_t0, settle_look_t, settle_end_t;
static int settle_waiting;
static int settle_waits(void)
{
    struct vfs_stat st;
    uint64_t now = clock_ms();
    if (!settle_t0) settle_t0 = now;
    if (settle_waiting && now - settle_look_t < 20) return 1;      /* the main loop runs often: a look every 20 ms */
    settle_look_t = now;
    unsigned el = (unsigned)(now - settle_t0);
    int go = 0;
    if (!vfs_stat(BS_DESKTOP, &st) || !vfs_stat(BS_SETTLED, &st)) {
        if (settle_waiting) klog(KLOG_INFO, "kdisp: the boot has settled: the desktop starts after %u ms", el);
        go = 1;
    } else if (!vfs_stat(BS_SETTLING, &st)) {
        if (settle_waiting != 2) klog(KLOG_INFO, "kdisp: dv-session settles the boot first (USB, the card): the desktop waits, the intro plays on");
        settle_waiting = 2;
        if (el >= BS_KDISP_CAP_MS) {
            klog(KLOG_WARN, "kdisp: the boot has not settled in %u s: the desktop starts all the same", BS_KDISP_CAP_MS / 1000);
            go = 1;
        }
    } else if (sr_daemon_state() != 1 || el >= BS_KDISP_HELLO_MS) {
        go = 1;                                 /* dv-session said hello (and settles nothing), is not there, or is slow */
        if (el >= BS_KDISP_HELLO_MS) klog(KLOG_WARN, "kdisp: no hello from dv-session in %u ms: the desktop starts", el);
    } else settle_waiting = settle_waiting ? settle_waiting : 1;
    if (!go) return 1;
    if (settle_waiting) settle_end_t = now;
    settle_waiting = 0;
    return 0;
}

static void desktop_start(void)
{
    if (own_first()) return;                   /* kdisp_pass asks again */
    if (settle_waits()) return;                /* bootsettle: so does this */
    started = 1;
    retries_t0 = (int)(clock_ms() / 1000);
    comp_start();
    devshell_boot();
}

/* the rescue shell's `desktop`: start dv-compositor again, now (its restart limit starts over) */
void kdisp_desktop_restart(void)
{
    if (!started) return;
    starts = 0;
    retries_t0 = (int)(clock_ms() / 1000);
    klog(KLOG_INFO, "kdisp: the rescue shell restarts the desktop");
    if (!devshell_up()) devshell_boot();                 /* dv-shell ended for good: it too */
    if (comp_pid) { proc_kill(comp_pid, 9); return; }    /* comp_watch starts the next one */
    comp_gone_t = 0;
    comp_start();
}

static void intro_over(void)        /* cross-fade into the back buffer */
{
    if (desk_live) return;
    intro_progress(1000, "ready");
    intro_finish();
    desk_live = 1;
}

/* the compositor's first frame waits in the back buffer: on screen with it */
static int up_said, opened;         /* "wm: desktop up" was said; ui.open= was done */
static void go_live(void)
{
    intro_over();
    comp_up = 1;
    last_why[0] = 0;
    slow = 0;
    if (!rec_shell) rec_at = 0;     /* it draws: no Recovery on its account */
    if (rescue_shown() && !user_rescue && !rescue_in_use()) rescue_off();
    present_all();
    if (up_said++) { klog(KLOG_INFO, "kdisp: the desktop is back (dv-compositor pid %d)", comp_pid); return; }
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
static int rec_told, stop_told;            /* Recovery's screen failed; the compositor keeps stopping: said */
static uint64_t ok_t;                      /* compositor and shell up for 10 s: a good start */
static void rec_watch(void)
{
    if (!comp_up) { session_kill(COMP_ID); devshell_stop(); }        /* one dv-session was just starting */
    if (comp_pid && comp_pid == recovery_pid() && !comp_up && (devfb_frame_waiting() || devfb_frames != rec_f0)) {    /* its first frame */
        intro_over();
        if (!user_rescue) rescue_off();
        comp_up = 1;
        rec_told = 0;
        present_all();
        recovery_shown();
        trywd_off("Recovery is on the screen");      /* a person is here: a new core's deadline is over */
        klog(KLOG_NOTICE, "recovery: screen up %dx%d (pid %d)", vga_w, vga_h, comp_pid);
    }
    int r = recovery_poll(comp_up);
    if (r == REC_P_RUNS || rec_told) return;
    rec_told = 1;
    user_rescue = 1;
    if (r == REC_P_SHELL) trywd_off("Recovery's commands are on the screen");     /* when not even Recovery starts, */
                                                      /* a new core's try ends at its deadline: back to the core before it */
    rescue_on(r == REC_P_SHELL ? "Type exit to go back to the Recovery screen." :
              trywd_watching() ? "Recovery could not be started. This computer restarts with its version before the update in a minute." :
              "Recovery could not be started. The commands below still work.");
}

static void comp_watch(void)
{
    uint64_t now = clock_ms();
    if (power_stopping()) return;              /* it has the screen, and nothing is started again */
    if (rec) { rec_watch(); return; }
    if (started && !comp_up && recovery_wanted()) { rec_start("key"); return; }     /* F8 while the desktop comes up */
    if (!comp_up || !devshell_up() || rescue_shown()) ok_t = now;
    else if (!good && now - ok_t > 10000) { good = 1; recovery_worked(); }
    if (rec_at && now > rec_at) {
        rec_at = 0;
        if (!user_rescue && !rescue_in_use()) { rec_start("desktop"); return; }
    }
    if (!started) return;
    if (comp_pid && !comp_up && devfb_frame_waiting()) {
        go_live();
        if (!opened++) open_from_cmdline();
    }
    if (comp_pid && !comp_up && kdisp_presenting()) go_live();   /* after a restart: its presents show */
    if (comp_pid) {
        int st;
        if (proc_alive(comp_pid) && proc_exit_status(comp_pid, &st) != 1) {
            if (!comp_up && desk_live && !slow && now - start_t > UP_WAIT_MS) {   /* it holds the screen but draws nothing */
                slow = 1;
                rescue_on("The desktop (dv-compositor) did not draw in 20 seconds.");
                rec_at = now + 8000;
            }
            return;
        }
        kdisp_fb_owner(0);                     /* it died holding the screen */
    }
    if (!comp_gone_t && now - start_t > UP_WAIT_MS) {
        comp_gone_t = now;
        rescue_on("The desktop (dv-compositor) did not come up in 20 seconds.");
        session_kill(COMP_ID);                 /* one that hangs before it takes the screen: another try, then Recovery */
        if (!good && starts >= 2) rec_at = now;
    }
    if (!comp_gone_t || now - comp_gone_t < RETRY_MS) return;
    if ((int)(now / 1000) - retries_t0 > 60) { retries_t0 = (int)(now / 1000); starts = 0; }
    if (starts > RETRY_MAX) {
        if (!stop_told++) {
            char b[160];
            ksnprintf(b, sizeof b, "The desktop (dv-compositor) keeps stopping%s%s%s. The rescue shell is below.",
                      last_why[0] ? " (" : "", last_why, last_why[0] ? ")" : "");
            klog(KLOG_ERR, "kdisp: dv-compositor keeps ending; Recovery takes over (%s)", b);
            if (!user_rescue && !rescue_in_use()) rec_start("desktop");
            else rescue_on(b);
        }
        return;
    }
    comp_gone_t = 0;
    comp_start();
}

/* ---------------- the loop's part ---------------- */
static int begun;              /* the desktop's start: 0 not yet, 1 on its way, 2 done */
static uint64_t first_t0;      /* the wait for the first frame began */

/* once in a start of the machine: a new version of this module takes over the running desktop.  (After a
 * crash in here it runs again from the top.) */
static void begin(void)
{
    begun = 1;
    if (recovery_safe()) {          /* the default look; no boot jobs, no apps started (their once-a-boot marks) */
        ui_theme_apply(&ui_cur_theme);
        vfs_write_all("/tmp/.dv-session-boot", "jobs\nrestore\n", 13);
        vfs_write_all("/tmp/.dv-shell-autostart", "", 0);
    } else ui_theme_init();
    kcursor_init();
    bc_at = clock_ms();             /* the ring-3 boot check (above) */
    intro_progress(880, "loader");
    apps_start();
    session_start();                /* app manifests, the session manager */
    if (install_active()) kcursor_enable(1);        /* installer mode: deskhook.c shows its screen; the desktop comes after it */
    else if (recovery_wanted()) rec_start("asked");
    else desktop_start();
    intro_progress(950, "desktop");
    first_t0 = clock_ms();
    begun = 2;
}

/* the intro plays on until the compositor's first frame (comp_watch goes live), 20 s at most */
static void first_wait(uint64_t now)
{
    if (settle_waiting && !started && !rec) {   /* bootsettle: the boot settles first; one step (one log line), drawn every round */
        intro_progress(950, "desktop");
        return;
    }
    uint64_t t0 = settle_end_t > first_t0 ? settle_end_t : first_t0;     /* bootsettle: its 20 s from the compositor's start */
    if (now - t0 < UP_WAIT_MS && !(rescue_shown() && !comp_pid)) {     /* it would not start: no wait */
        intro_progress(950 + (int)((now - t0) * 49 / UP_WAIT_MS), "desktop");      /* every round: with one CPU it draws the intro */
        return;
    }
    rescue_on(rescue_shown() ? 0 : "The desktop (dv-compositor) did not come up in 20 seconds.");
    desk_rescue_live();
    kcursor_enable(1);
}

/* one round of the main loop (deskhook.c): the input, the pointer, the desktop's processes and their requests */
int kdisp_pass(void)
{
    struct input_event ev;
    int n = 0, mouse = 0;
    if (begun != 2) begin();
    if (!started && !rec && !install_active()) {         /* the installer is done, with no restart; or own_first() was waited for */
        if (recovery_wanted()) rec_start("key");
        else desktop_start();
    }
    if (desk_stand_in && comp_up) { desk_stand_in = 0; user_rescue = 0; rescue_off(); }   /* it was there for want of a desktop */
    while (n < 128 && input_next(&ev)) {
        n++;
        if (ev.type == INPUT_MOUSE) { kcursor_move(ev.mouse.x, ev.mouse.y); mouse = 1; }
        const struct input_key *k = &ev.key;
        if (ev.type == INPUT_KEY && k->down && k->code == KEY_T && (k->mods & MOD_CTRL) && (k->mods & MOD_ALT) &&
            (k->mods & MOD_SHIFT)) { kdisp_rescue_key(); continue; }
        if (!rescue_shown() && comp_pid) { devin_take(&ev); continue; }
        if (rescue_shown()) rescue_input(&ev);
    }
    if (mouse && desk_live && desk_gate && !rescue_shown()) kcursor_update();
    comp_watch();
    devwm_tick();
    devshell_tick();
    if (!(rec && comp_pid && !comp_up)) rescue_tick(desk_live && desk_gate);  /* Recovery has the screen: nothing over its first picture */
    uint64_t now = clock_ms();
    bootcheck_tick(now);
    f1_tick(now);
    apps_tick(now);
    if (!desk_live) first_wait(now);
    if (wm_build_requested) {
        wm_build_requested = 0;
        do_build();
    }
    return 0;
}
