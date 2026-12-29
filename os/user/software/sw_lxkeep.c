/* sw_lxkeep.c -- a new linux.ko, and the Linux-side work that runs on it (docs/linux-update.md).
 *
 * linux.ko is swapped while programs run (modlive.h): the new version takes over the running one's data, and every process, socket and file
 * stays.  A version that cannot take it over (a variable of another size, a new state_version) waits until no Linux program runs; it never
 * ends one.  What can end them: a linux.ko with another FENCE_VER (every fenced program) and a new linux.ko that crashes (within 60 s the
 * one before comes back; the fenced programs end).  For those cases the updater remembers, before it hands linux.ko over, what was running
 * and brings back what is gone afterwards (a look 5 s after the swap and one 70 s after it, past the 60 s in which a crash takes it back):
 *
 *   services    the boot jobs (/usr/share/devios/boot-jobs.d) of a SERVICE below whose program ran: their command line again, as at a start of the
 *               computer.  Each of them starts only what its own file says was on,
 *               so running one again is what the computer's next start would do.
 * `dv-vm start NAME` as that user, with the machine's own
 *               file, once no QEMU names that pid file any more.  For the guest that is a power cut and a new start, the same as after a
 *               power cut of this computer.  A QEMU that dv-vm does not know (one started by hand, vmctl) gets a notice instead.
 *   apps        Chrome, Discord, Firefox, Prism: one notice that says they closed, if they did.  They are never started by the updater.
 *
 * The log has one plain line for each thing brought back, by its job's name or "a virtual machine", never a machine's name. */
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "debug.h"
#include "vfs.h"
#include "clock.h"
#include "ui.h"
#include "dvsys.h"
#include "sw.h"
#include "update_int.h"                /* upd_dir_names */

#define NR_fork      57
#define NR_execve    59
#define NR_setsid   112
#define NR_setgid   106
#define NR_setuid   105
#define NR_setgroups 116
#define LX_JOBS  "/usr/share/devios/boot-jobs.d"
#define LX_MAX   16

/* the boot jobs that are services, and the program each keeps running */
static const char *const lx_services[] = { "netmount", "jellyfin", 0 };
static struct {
    char job[24], cmd[200], prog[64];
} lx_job[LX_MAX];
static int lx_njob;
static struct { char rt[48], name[40]; int uid; } lx_vm[LX_MAX];
static int lx_nvm;
static int lx_apps;                      /* bits: lx_app_names[] that ran */
static const char *const lx_app_names[] = { "chrome", "Discord", "firefox", "prismlauncher", 0 };
static const char *const lx_app_words[] = { "Chrome", "Discord", "Firefox", "Prism Launcher" };
static volatile int lx_busy;

static char *lx_text(const char *path, size_t max)
{
    void *d = 0;
    size_t n = 0;
    if (vfs_read_all(path, &d, &n, max) || !d) return 0;
    char *t = kmalloc(n + 1);
    if (t) { memcpy(t, d, n); t[n] = 0; }
    kmfree(d);
    return t;
}
static const char *lx_base(const char *p) { const char *b = strrchr(p, '/'); return b ? b + 1 : p; }
static int lx_bits(unsigned v) { int n = 0; for (; v; v &= v - 1) n++; return n; }

/* every process's command line: calls fn(pid, argv0, the whole line with spaces) until it answers nonzero; that answer */
static int lx_procs(int (*fn)(int pid, const char *argv0, const char *line, const void *arg), const void *arg)
{
    char *names = 0, *x, p[48];
    int n = upd_dir_names("/proc", &names), r = 0;
    x = names;
    for (int i = 0; i < n && !r; i++, x += strlen(x) + 1) {
        if (*x < '1' || *x > '9') continue;
        ksnprintf(p, sizeof p, "/proc/%s/cmdline", x);
        void *d = 0;
        size_t len = 0;
        if (vfs_read_all(p, &d, &len, 4096) || !d || !len) { kmfree(d); continue; }
        char *c = d, line[600];
        size_t o = 0;
        for (size_t k = 0; k < len && o + 1 < sizeof line; k++) line[o++] = c[k] ? c[k] : ' ';
        line[o] = 0;
        c[len - 1] = 0;
        r = fn((int)kstrtol(x, 0, 10), c, line, arg);
        kmfree(d);
    }
    kmfree(names);
    return r;
}
static int lx_is_prog(int pid, const char *argv0, const char *line, const void *arg)
{
    (void)pid; (void)line;
    return !strcmp(lx_base(argv0), lx_base((const char *)arg));
}
static int lx_names(int pid, const char *argv0, const char *line, const void *arg)
{
    (void)pid; (void)arg;
    if (strstr(line, "qemu-system") || strstr(line, "qemu-kvm")) return 0;
    for (int i = 0; lx_app_names[i]; i++)
        if (strstr(lx_base(argv0), lx_app_names[i]) || (i == 0 && strstr(line, "/opt/google/chrome/"))) lx_apps |= 1 << i;
    return 0;
}
static int lx_has_text(int pid, const char *argv0, const char *line, const void *arg)
{
    (void)pid; (void)argv0;
    return strstr(line, (const char *)arg) != 0;
}
static int lx_runs(const char *prog) { return lx_procs(lx_is_prog, prog); }
static int lx_pid_qemu(const char *file)
{
    char *t = lx_text(file, 32), p[48];
    int pid = t ? (int)kstrtol(t, 0, 10) : 0;
    kmfree(t);
    if (pid < 2) return 0;
    ksnprintf(p, sizeof p, "/proc/%d/comm", pid);
    t = lx_text(p, 64);
    int r = t && strstr(t, "qemu");
    kmfree(t);
    return r;
}

/* ------------------------------------------------------------ before the swap */
void sw_lx_before(void)
{
    lx_njob = lx_nvm = lx_apps = 0;
    for (int i = 0; lx_services[i] && lx_njob < LX_MAX; i++) {
        char path[160];
        ksnprintf(path, sizeof path, "%s/%s", LX_JOBS, lx_services[i]);
        char *t = lx_text(path, 199);
        if (!t) continue;
        char *nl = strchr(t, '\n');
        if (nl) *nl = 0;
        char prog[64];
        size_t k = 0;
        while (t[k] && t[k] != ' ' && k + 1 < sizeof prog) { prog[k] = t[k]; k++; }
        prog[k] = 0;
        if (prog[0] == '/' && lx_runs(prog)) {
            strlcpy(lx_job[lx_njob].job, lx_services[i], sizeof lx_job[0].job);
            strlcpy(lx_job[lx_njob].cmd, t, sizeof lx_job[0].cmd);
            strlcpy(lx_job[lx_njob].prog, prog, sizeof lx_job[0].prog);
            lx_njob++;
        }
        kmfree(t);
    }
    /* the machines of Virtual Machines: /run/user/UID/vm-NAME.pid with its QEMU */
    char *users = 0, *u;
    int nu = upd_dir_names("/run/user", &users);
    u = users;
    for (int i = 0; i < nu; i++, u += strlen(u) + 1) {
        char rt[48], *files = 0, *f;
        ksnprintf(rt, sizeof rt, "/run/user/%s", u);
        int nf = upd_dir_names(rt, &files);
        f = files;
        for (int k = 0; k < nf && lx_nvm < LX_MAX; k++, f += strlen(f) + 1) {
            size_t l = strlen(f);
            char pf[128];
            if (strncmp(f, "vm-", 3) || l <= 7 || l - 7 >= sizeof lx_vm[0].name || strcmp(f + l - 4, ".pid")) continue;
            ksnprintf(pf, sizeof pf, "%s/%s", rt, f);
            if (!lx_pid_qemu(pf)) continue;
            strlcpy(lx_vm[lx_nvm].rt, rt, sizeof lx_vm[0].rt);
            memcpy(lx_vm[lx_nvm].name, f + 3, l - 7);
            lx_vm[lx_nvm].name[l - 7] = 0;
            lx_vm[lx_nvm].uid = (int)kstrtol(u, 0, 10);
            lx_nvm++;
        }
        kmfree(files);
    }
    kmfree(users);
    lx_procs(lx_names, 0);
    klog(KLOG_INFO, "update: before the Linux layer's update: %d services, %d virtual machines, %d apps run", lx_njob, lx_nvm,
         lx_bits((unsigned)lx_apps));
}

/* ------------------------------------------------------------ after it */
/* av as dv-session starts a boot job (PATH, HOME=/root, USER=root), or as uid with its HOME and runtime folder; in a session of its own and
 * no child of this daemon (two forks: nothing is left to reap) */
static int lx_spawn(char *const av[], int uid, const char *home, const char *rt)
{
    long pid = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0);
    if (pid < 0) return (int)pid;
    if (pid > 0) { int st; dv_syscall(61 /* wait4 */, pid, (long)&st, 0, 0, 0, 0); return (st >> 8) & 0xff ? -ECHILD : 0; }
    if (dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0) != 0) dv_exit_group(0);
    {
        static char e_home[160], e_rt[64], e_path[] = "PATH=/usr/bin:/bin:/usr/sbin:/sbin", e_user[] = "USER=root";
        char *env[6] = { e_path, 0, 0, 0, 0, 0 };
        int ne = 1;
        if (uid <= 0) env[ne++] = e_user;
        dv_syscall(NR_setsid, 0, 0, 0, 0, 0, 0);
        int nul = dv_open("/dev/null", 2, 0);
        if (nul >= 0) for (int f = 0; f < 3; f++) dv_syscall(33 /* dup2 */, nul, f, 0, 0, 0, 0);
        if (uid > 0) {
            long gid = uid;                                    /* DeviOS's accounts: the group of the same number */
            dv_syscall(NR_setgroups, 0, 0, 0, 0, 0, 0);
            if (dv_syscall(NR_setgid, gid, 0, 0, 0, 0, 0) < 0 || dv_syscall(NR_setuid, uid, 0, 0, 0, 0, 0) < 0) dv_exit_group(126);
        }
        if (home) { ksnprintf(e_home, sizeof e_home, "HOME=%s", home); env[ne++] = e_home; }
        if (rt) { ksnprintf(e_rt, sizeof e_rt, "XDG_RUNTIME_DIR=%s", rt); env[ne++] = e_rt; }
        dv_syscall(NR_execve, (long)av[0], (long)av, (long)env, 0, 0, 0);
        dv_exit_group(127);
    }
    return 0;
}
/* the home folder of uid in /etc/passwd ("name:x:uid:gid:gecos:home:shell") */
static int lx_home(int uid, char *out, size_t cap)
{
    char *t = lx_text("/etc/passwd", 65536);
    int r = -1;
    for (char *l = t; l && *l && r; ) {
        char *e = strchr(l, '\n'), *f[7];
        int n = 0;
        if (e) *e = 0;
        for (char *p = l; n < 7; n++) { f[n] = p; p = strchr(p, ':'); if (!p) { n++; break; } *p++ = 0; }
        if (n >= 6 && (int)kstrtol(f[2], 0, 10) == uid && f[5][0] == '/') { strlcpy(out, f[5], cap); r = 0; }
        l = e ? e + 1 : 0;
    }
    kmfree(t);
    return r;
}
static int lx_job_gone(int i)
{
    return !lx_runs(lx_job[i].prog);
}
static int lx_bring_back(int last)
{
    int back = 0, left = 0;
    for (int i = 0; i < lx_njob; i++) {
        if (!lx_job[i].job[0] || !lx_job_gone(i)) continue;
        char cmd[200], *av[12];
        int n = 0;
        strlcpy(cmd, lx_job[i].cmd, sizeof cmd);
        for (char *p = cmd; *p && n < 11; ) {
            while (*p == ' ') *p++ = 0;
            if (!*p) break;
            av[n++] = p;
            while (*p && *p != ' ') p++;
        }
        av[n] = 0;
        if (!n || lx_spawn(av, 0, "/root", 0)) { left++; continue; }
        klog(KLOG_NOTICE, "update: brought back after the Linux layer's update: the service %s (its boot job)", lx_job[i].job);
        lx_job[i].job[0] = 0;
        back++;
    }
    struct vfs_stat sb;
    for (int i = 0; i < lx_nvm; i++) {
        char pf[128], mf[300], home[160];
        if (!lx_vm[i].name[0]) continue;
        ksnprintf(pf, sizeof pf, "%s/vm-%s.pid", lx_vm[i].rt, lx_vm[i].name);
        if (lx_pid_qemu(pf) || lx_procs(lx_has_text, pf)) continue;            /* its QEMU (or one that names its pid file) still runs */
        int known = !lx_home(lx_vm[i].uid, home, sizeof home) && !vfs_stat("/usr/bin/dv-vm", &sb);
        if (known) {
            ksnprintf(mf, sizeof mf, "%s/Virtual Machines/%s", home, lx_vm[i].name);
            known = !vfs_stat(mf, &sb);
        }
        if (!known) {
            if (last) left++;
            if (last) lx_vm[i].name[0] = 0;
            continue;
        }
        char *av[4] = { "/usr/bin/dv-vm", "start", lx_vm[i].name, 0 };
        if (lx_spawn(av, lx_vm[i].uid, home, lx_vm[i].rt)) { left++; continue; }
        klog(KLOG_NOTICE, "update: brought back after the Linux layer's update: a virtual machine (dv-vm start, its own file)");
        lx_vm[i].name[0] = 0;
        back++;
    }
    if (left) {
        klog(KLOG_WARN, "update: after the Linux layer's update %d things that ran could not be brought back", left);
        sw_notify("A program stopped during the update", "Something that ran on Linux could not be started again by itself: look at it "
                  "in Task Manager or Virtual Machines.", UI_ICON_WARNING);
    }
    return back;
}
static void lx_after_task(void *arg)
{
    (void)arg;
    for (int round = 0; round < 2; round++) {
        dv_sleep_ms(round ? 65000 : 5000);
        lx_bring_back(round == 1);
        if (round == 0) {                                      /* the apps: told once, at the first look */
            int was = lx_apps;
            lx_apps = 0;
            lx_procs(lx_names, 0);
            int gone = was & ~lx_apps;
            char body[200];
            size_t o = 0;
            for (int i = 0; lx_app_names[i]; i++)
                if (gone & (1 << i)) o += (size_t)ksnprintf(body + o, sizeof body - o, "%s%s", o ? ", " : "", lx_app_words[i]);
            if (gone) {
                strlcpy(body + o, " closed during the update of the Linux layer. Open it again from Start.", sizeof body - o);
                sw_notify("Closed by the update", body, UI_ICON_INFO);
                klog(KLOG_NOTICE, "update: %d apps closed during the Linux layer's update: told", lx_bits((unsigned)gone));
            }
        }
    }
    lx_busy = 0;
}
void sw_lx_after(int rc)
{
    (void)rc;
    if (lx_busy || (!lx_njob && !lx_nvm && !lx_apps)) return;
    lx_busy = 1;
    if (dv_thread_spawn(lx_after_task, 0, 64 * 1024) < 0) lx_busy = 0;
}
