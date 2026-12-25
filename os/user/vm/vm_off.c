/* vm_off.c -- Virtual Machines: DeviOS is asked to turn off or to restart, and a machine still runs.
 *
 *   dv-vm before-off off|restart      ends when no machine runs any more: now DeviOS may go.  0: they shut down, 3: the owner did not wait, 4: LIMIT_S were over
 *
 * Whoever asks (the Start menu, `poweroff`, the power button): the request comes to acpi.ko
 * (kernel/addons/power/power.c, "virtual machines first"), which starts this program before anything is closed and goes on when it has ended.
 * It presses each machine's power button, says in a window what DeviOS waits for, and after LIMIT_S, or when the owner presses "Turn off anyway", pulls the
 * plug of what still runs.  Without a desktop it does the same without a window. */
#include "vm.h"

#define LIMIT_S 90
#define MAXON   16
enum { C_ANYWAY = 1 };
static const int press_s[] = { 0, 20, 45 };                       /* again, for a system that was still starting when it was pressed first */

static ui_window *win;
static ui_widget *l_who, *l_time, *b_any;
static char on[MAXON][40], who[200];                              /* the machines that run; the line that says so (with ui_lock, the worker writes it) */
static int restart;
static volatile int anyway, done, how;
static uint64_t t0;

static int find_on(void)                                          /* by their monitors in the run folder: also one whose file is gone from the list */
{
    static struct vfs_dirent de;
    vfs_file *d = vfs_open(vm_rt, O_RDONLY, 0, 0);
    int n = 0;
    while (d && n < MAXON && vfs_readdir(d, &de) > 0) {
        size_t l = strlen(de.name);
        if (l < 8 || l > 46 || strncmp(de.name, "vm-", 3) || strcmp(de.name + l - 4, ".ctl")) continue;
        strlcpy(on[n], de.name + 3, l - 6);
        if (vm_alive(on[n])) n++;
    }
    if (d) vfs_close(d);
    return n;
}
static void tell_who(int n)
{
    char t[200];
    if (n > 3) ksnprintf(t, sizeof t, "Waiting for %d virtual machines to shut down.", n);
    else ksnprintf(t, sizeof t, "Waiting for the virtual machine%s %s%s%s%s%s to shut down.", n > 1 ? "s" : "", on[0], n > 2 ? ", " : n > 1 ? " and " : "", n > 1 ? on[1] : "", n > 2 ? " and " : "", n > 2 ? on[2] : "");
    if (win) ui_lock();
    strlcpy(who, t, sizeof who);
    if (win) ui_unlock();
}
static void press(const char *name)
{
    char l[2048];
    int fd = ctl_open(name);
    if (fd < 0) return;                                           /* it does not answer: the next time */
    vm_button(name, fd);
    hear(fd, "POWERDOWN", l, sizeof l, 1000);
    dv_close(fd);
}
static void pull_all(int n)
{
    static int fd[MAXON];
    char l[2048];
    for (int i = 0; i < n; i++) if ((fd[i] = ctl_open(on[i])) >= 0) vm_tell(fd[i], "quit");     /* QEMU writes what it still holds and ends */
    uint64_t end = clock_ms() + 15000;
    for (int i = 0; i < n; i++) {
        while (fd[i] >= 0 && clock_ms() < end && hear(fd[i], "\"SHUTDOWN\"", l, sizeof l, (int)(end - clock_ms())) >= 0) { }
        if (fd[i] >= 0) dv_close(fd[i]);
        for (int k = 0; k < 20 && vm_alive(on[i]); k++) dv_sleep_ms(50);
        vm_kill(on[i]);
    }
}
static void quit_ui(void *a) { (void)a; ui_quit(); }
static void work(void *a)
{
    int n, p = 0;
    (void)a;
    while ((n = find_on()) > 0) {
        uint64_t ms = clock_ms() - t0;
        tell_who(n);
        if (anyway || ms >= LIMIT_S * 1000) {
            how = anyway ? 3 : 4;
            pull_all(n);
            break;
        }
        if (p < 3 && ms >= (uint64_t)press_s[p] * 1000) { p++; for (int i = 0; i < n; i++) press(on[i]); }
        for (int k = 0; k < 3 && !anyway; k++) dv_sleep_ms(100);
    }
    done = 1;
    if (win) ui_post(quit_ui, 0);
}
static void show_time(void)
{
    char t[160];
    int s = (int)((clock_ms() - t0) / 1000);
    ui_widget_set_text(l_who, who);
    if (anyway) ksnprintf(t, sizeof t, "Not waiting any longer...");
    else ksnprintf(t, sizeof t, "%d second%s so far, %d at most.", s, s == 1 ? "" : "s", LIMIT_S);
    ui_widget_set_text(l_time, t);
}
static int on_event(const struct ui_event *ev)
{
    if (ev->type == UI_EV_TIMER) { show_time(); return 1; }
    if (ev->type != UI_EV_COMMAND || ev->command.id != C_ANYWAY) return 0;
    anyway = 1;
    ui_widget_enable(b_any, 0);
    show_time();
    return 1;
}
int vm_before_off(int argc, char **argv)
{
    char p[200];
    int n;
    restart = argc > 2 && !strcmp(argv[2], "restart");
    vm_paths();
    t0 = clock_ms();
    if (!(n = find_on())) return 0;
    tell_who(n);
    ksnprintf(p, sizeof p, "%s/%s", vm_rt, dv_getenv("WAYLAND_DISPLAY"));
    if (exists(p) && !ui_init(argc, argv, "virtual-machines")) {
        struct ui_window_desc d = { restart ? "Restarting DeviOS" : "Turning DeviOS off", UI_POS_CENTER, 0, 500, 212, 0, 0, UI_WIN_NO_CLOSE | UI_WIN_DIALOG, ui_app_theme_icon("virtual-machines"), 0, on_event, 0, 0 };
        if (!d.icon) d.icon = UI_ICON_PROGRAM;
        win = ui_window_open(&d);
    }
    if (win) {
        l_who = ui_label(win, 20, 18, 460, 44, who, UI_TEXT_WRAP);
        ui_widget_set_private(l_who, 1);
        ui_label(win, 20, 66, 460, 48, restart ? "Its programs and files are being closed, as on any computer. Then DeviOS restarts by itself."
                                               : "Its programs and files are being closed, as on any computer. Then DeviOS turns off by itself.", UI_TEXT_WRAP);
        l_time = ui_label(win, 20, 122, 460, 24, "", 0);
        b_any = ui_button(win, 320, 160, 160, 34, restart ? "Restart anyway" : "Turn off anyway", C_ANYWAY);
        show_time();
        ui_timer_start(win, 1, 500, 1);
        if (ui_task_spawn(work, 0) >= 0) {
            ui_run();
            while (!done) dv_sleep_ms(100);                       /* the desktop went away: the machines are still waited for */
            return how;
        }
    }
    work(0);
    return how;
}
