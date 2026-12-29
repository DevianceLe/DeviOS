/* sw_main.c -- dv-software, the
 * updater and the Software app as one ring-3 program (package app-software).
 *
 *   dv-software --daemon [--fallback]   the update daemon: the kernel starts it
 *                at boot and again when it ends (kernel/addons/update/devupd.c); automatic
 *                mode, the restart offer, what Software asks for.  --fallback:
 *                the kernel started the previous version (the new one kept
 *                crashing): it puts app-software back first.
 *   dv-software [PAGE]   the Software window (app id update): updates, offer, history, programs [NAME], check;
 *                the old names go on: installed, available, parts, catalog
 *   dv-software --files 0|1   the check of DeviOS's files (1: with the repair), started by the daemon
 *   dv-software devios-update|pkg|apk|curl|wget ARGS...   the commands
 *                (/usr/bin/devios-update, pkg, apk, curl and wget run this)
 *
 * Every mode puts fd 2 on /dev/dvulog, so the updater's klog lines are the
 * kernel log's, word for word, as when it was the kernel (the release tool and the
 * tests read those markers); the commands' own error output still goes to the
 * terminal (sw_kapi.c's p_dprintf(2, ...)).
 *
 * The updater first: a release that changes app-software installs it alone,
 * then this process becomes the new dv-software (execve, same pid) and that
 * one does the rest of the release (sw_rerun).  The daemon also becomes the
 * new dv-software when another process (devios-update, Software) installed
 * one (sw_daemon_idle). */
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "debug.h"
#include "vfs.h"
#include "proc.h"
#include "task.h"
#include "update.h"
#include "update_int.h"
#include "pkg.h"
#include "names.h"
#include "dvsys.h"
#include "sw.h"
#include "own.h"
#include "sw_eng.h"
#include "sw_progs.h"

#define SELF "/usr/bin/dv-software"
#define NR_dup2   33
#define NR_execve 59
#define NR_fcntl  72

int update_app_main(int argc, char **argv);     /* update_app.c (UPD_RING3) */
void br_cmd_init(void);                         /* browser_cmd.c: curl and wget */
int apk_selftest_main(void);                    /* apk.c: selftest=apk's script (fw_cfg opt/devios/apk-test) */
int upd_rerun_main(int op, const char *to, const char *url, int automatic, int out);   /* update.c */
void upd_ring3_set_rerun(int op, const char *to, const char *url, int automatic);      /* update.c: the daemon's first run */

static int real_err = 2;
static const char *cli_name = "devios-update";
static int rerun_done;                  /* this process is the new updater of a run: it never re-executes for it again */
static struct vfs_stat self_st;
static int self_known;

static const char *base(const char *p)
{
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}

static int is_cmd(const char *n)
{
    return !strcmp(n, "devios-update") || !strcmp(n, OLD_UPDATE_CMD) || !strcmp(n, "pkg") || !strcmp(n, "apk") ||
           !strcmp(n, "curl") || !strcmp(n, "wget");
}

static void exec_self(char **av)
{
    char *envp[64], wk[40];
    int k = 0, w = sw_progs_stop();                              /* the kernel replaces no program that has a second thread */
    for (char **e = dv_environ; e && *e && k < 61; e++) if (strncmp(*e, SW_PROGS_ENV "=", sizeof SW_PROGS_ENV)) envp[k++] = *e;
    if (w > 0) { ksnprintf(wk, sizeof wk, SW_PROGS_ENV "=%d", w); envp[k++] = wk; }
    envp[k] = 0;
    if (real_err != 2) dv_syscall(NR_dup2, real_err, 2, 0, 0, 0, 0);   /* the new one finds the terminal's stderr on fd 2 */
    long r;
    for (int i = 0; (r = dv_syscall(NR_execve, (long)SELF, (long)av, (long)envp, 0, 0, 0)) == -ENOSYS && i < 100; i++)
        task_sleep_ms(20);                                       /* a thread that is just ending, or a short one (ktimer_start) */
    int lg = dv_open("/dev/dvulog", DV_O_WRONLY, 0);
    if (lg >= 0) { dv_syscall(NR_dup2, lg, 2, 0, 0, 0, 0); dv_close(lg); }
    klog(KLOG_ERR, "update: could not start the new %s (%ld); this one goes on", SELF, r);
    if (w >= 0) sw_progs_start();
}

/* update.c: run() put the updater first (UPD_RERUN): the new one does the rest */
void sw_rerun(int op, const char *to, const char *url, int automatic)
{
    if (sw_mode == SW_GUI || rerun_done) return;
    struct vfs_stat sb;
    if (vfs_stat(SELF, &sb) || !sb.size) return;
    char ops[8], au[4];
    ksnprintf(ops, sizeof ops, "%d", op);
    ksnprintf(au, sizeof au, "%d", automatic);
    char *av[12];
    int k = 0;
    av[k++] = "dv-software";
    av[k++] = sw_mode == SW_DAEMON ? "--daemon" : "--cli";
    av[k++] = "--rerun";
    av[k++] = ops;
    av[k++] = (char *)(to ? to : "-");
    av[k++] = (char *)(url ? url : "-");
    av[k++] = au;
    av[k] = 0;
    klog(KLOG_NOTICE, "update: the new updater (%s) goes on with this update in pid %d", SELF, dv_getpid());
    exec_self(av);
}

/* that run is over: the next one may bring a new updater again (a daemon that was started for a run never
 * handed over again: the old updater did the rest of every later update, and the offered restart was forgotten) */
void sw_rerun_over(void) { rerun_done = 0; }

/* the daemon between runs: another process installed a new dv-software */
void sw_daemon_idle(void)
{
    struct vfs_stat sb;
    sw_progs_start();                            /* runs already, but for a hand-over that did not come about */
    if (!self_known || vfs_stat(SELF, &sb) || !sb.size) return;
    if (sb.size == self_st.size && sb.mtime == self_st.mtime && sb.ino == self_st.ino) return;
    /* over another core an older updater comes with the restart, like all the rest: up to Build 255 it does not
     * know that a restart waits when another process installed the build, and would never do it by itself */
    if ((upd_sp()->restart || upd_sp()->core_pending) && sw_went_back()) return;
    klog(KLOG_NOTICE, "update: %s changed on the disk: the daemon (pid %d) becomes the new one", SELF, dv_getpid());
    self_st = sb;
    char *av[] = { "dv-software", "--daemon", 0 };
    exec_self(av);
}

int main(int argc, char **argv)
{
    /* fd 2 -> the kernel log (klog's lines are its markers); the terminal's stderr stays for messages */
    int lg = dv_open("/dev/dvulog", DV_O_WRONLY | DV_O_CLOEXEC, 0);
    if (lg >= 0) {
        long e = dv_syscall(NR_fcntl, 2, 1030 /* F_DUPFD_CLOEXEC */, 3, 0, 0, 0);
        if (e >= 0) { real_err = (int)e; sw_set_err_fd(real_err); }
        dv_syscall(NR_dup2, lg, 2, 0, 0, 0, 0);
        dv_close(lg);
    }
    const char *me = argc > 0 ? base(argv[0]) : "dv-software";
    char **av = argv;
    int ac = argc;
    /* "dv-software pkg ARGS", or the command files (#!/usr/bin/dv-software): "dv-software /usr/bin/pkg ARGS" */
    if (!is_cmd(me) && ac > 1 && is_cmd(base(av[1]))) { av++; ac--; me = base(av[0]); }

    int daemon = 0, fallback = 0, cli = is_cmd(me), rerun = 0, rop = 0, rauto = 0;
    const char *rto = 0, *rurl = 0;
    if (!cli)
        for (int i = 1; i < ac; i++) {
            if (!strcmp(av[i], "--daemon")) daemon = 1;
            else if (!strcmp(av[i], "--cli")) cli = 1;
            else if (!strcmp(av[i], "--fallback")) fallback = 1;
            else if (!strcmp(av[i], "--rerun") && i + 4 < ac) {
                rerun = 1;
                rop = (int)kstrtol(av[i + 1], 0, 10);
                rto = strcmp(av[i + 2], "-") ? av[i + 2] : 0;
                rurl = strcmp(av[i + 3], "-") ? av[i + 3] : 0;
                rauto = (int)kstrtol(av[i + 4], 0, 10);
                i += 4;
            }
        }
    rerun_done = rerun;

    if (ac == 3 && !strcmp(av[1], "--selftest") && !strcmp(av[2], "apk")) {   /* the kernel's selftest=apk */
        sw_mode = SW_CLI;
        upd_ring3_init();
        return apk_selftest_main() ? 1 : 0;
    }
    if (ac == 3 && !strcmp(av[1], "--unsaved")) {   /* term-hold: would an update wait for this program (dv-software --unsaved terminal)? */
        sw_mode = SW_CLI;
        upd_ring3_init();
        int r = sw_app_unsaved(av[2]);
        p_printf("%s: %s\n", av[2], r ? "busy: an update waits for it (unsaved work, or a command runs in it)" : "an update may restart it");
        return r ? 0 : 1;
    }
    if (ac == 3 && !strcmp(av[1], "--files")) {   /* the check of DeviOS's files, in the background (sw_check.c) */
        sw_mode = SW_CLI;
        upd_ring3_init();
        return sw_check_main(av[2][0] == '1');
    }
    if (daemon) {
        sw_mode = SW_DAEMON;
        if (!vfs_stat(SELF, &self_st)) self_known = 1;   /* before a fallback puts the old one back */
        if (fallback) {
            char from[24] = "", to[24] = "";
            klog(KLOG_WARN, "update: the previous dv-software runs (the new one kept ending); putting app-software back");
            int r = pkg_rollback("app-software", from, to, sizeof from);
            klog(r ? KLOG_ERR : KLOG_NOTICE, "update: app-software %s -> %s: %s", from, to, r ? kstrerror(r) : "back");
        }
        if (rerun) upd_ring3_set_rerun(rop, rto, rurl, rauto);
        else if (!sw_jr_open()) {                       /* an update that a power cut ended after its last file */
            char w[200];
            if (own_updated(0, w, sizeof w) < 0) klog(KLOG_WARN, "update: the owner's own changes: %s", w);
        }
        if (pkg_efi_after) pkg_efi_after();             /* efi-update: a devios.efi that the last start could not put on the EFI partition */
        return upd_ring3_daemon(ac, av);
    }
    if (cli) {
        sw_mode = SW_CLI;
        if (rerun) {
            upd_ring3_init();
            return upd_rerun_main(rop, rto, rurl, rauto, 1);
        }
        if (!strcmp(me, "curl") || !strcmp(me, "wget")) br_cmd_init();   /* the fetcher only: no package database */
        else upd_ring3_init();
        const struct proc_prog *p = sw_prog(me);
        if (!p || !p->main) {
            p_dprintf(2, "dv-software: no command %s\n", me);
            return 2;
        }
        av[0] = (char *)me;
        return p->main(ac, av);
    }
    sw_mode = SW_GUI;
    return update_app_main(argc, argv);
}
