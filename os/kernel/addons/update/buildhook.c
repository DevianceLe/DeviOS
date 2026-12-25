/* buildhook.c -- THE MODULE selfbuild (selfbuild.ko, package mod-selfbuild): starts the self-build.
 *
 * DeviOS's build tool is a ring-3 program since stage 9 (user/build/: /usr/bin/dvmake and
 * /usr/bin/devios-rebuild, package pkg-build).  What needs the kernel is here, an add-on; the core loads it
 * once the desktop is up when the command line asks for it (debug.c):
 *
 *  - "selfbuild=1" on QEMU's fw_cfg command line (never the file /etc/devios/cmdline): starts
 *    `/usr/bin/dvmake --selfbuild --jobs N [--standin]` (selfbuild.jobs, selfbuild.standin), waits for it, and
 *    powers off (the self-build contract: within 10 s of its done or FAILED line).  Its markers reach COM1
 *    through /dev/kmsg.  A program that is missing or ends without reporting (status not 0 or 3) gets
 *    "selfbuild: FAILED start|run: ..." from here.
 *  - "selfbuild.rebuild=1|standin" on the fw_cfg command line, or in an installed drive's /etc/devios/cmdline:
 *    starts `devios-rebuild --boot-test [--standin] --install --restart` (it skips a system that is already
 *    rebuilt).
 *
 * Elsewhere: the boot medium's /usr/bin has its
 * execute bits from mediafs.c; the self-build's OUT disk is written through its /dev node (blk.c, rule 5 of the
 * write gate). */
#include "module.h"
#include "kexports_add.h"
#include "klib.h"
#include "debug.h"
#include "proc.h"
#include "r3apps.h"         /* proc_exit_status, proc_reap */
#include "vfs.h"
#include "blk.h"
#include "task.h"
#include "net.h"

#define DVMAKE_PATH  "/usr/bin/dvmake"
#define REBUILD_PATH "/usr/bin/devios-rebuild"

/* ------------------------------------------------------- the switches */
/* the value of key on QEMU's fw_cfg command line (1), or 0 */
static int fwcfg_get(const char *key, char *out, size_t cap)
{
    char cl[512];
    long n = kfwcfg_read("opt/devios/cmdline", cl, sizeof cl - 1);
    if (n <= 0) return 0;
    cl[n] = 0;
    size_t kl = strlen(key);
    for (char *p = cl; (p = strstr(p, key)); p++) {
        if ((p != cl && p[-1] != ' ') || p[kl] != '=') continue;
        char *v = p + kl + 1;
        size_t l = 0;
        while (v[l] && v[l] != ' ' && v[l] != '\n') l++;
        if (l >= cap) l = cap - 1;
        memcpy(out, v, l);
        out[l] = 0;
        return 1;
    }
    return 0;
}

/* "selfbuild.rebuild=VALUE" in the installed drive's /etc/devios/cmdline
 * (read here: debug.c reads that file only once the desktop is up) */
static int rebuild_file_word(char *out, size_t cap)
{
    static const char key[] = "selfbuild.rebuild=";
    void *d = 0;
    size_t n = 0;
    int found = 0;
    if (vfs_read_all("/etc/devios/cmdline", &d, &n, 4096) != 0) return 0;
    const char *t = (const char *)d;
    for (size_t i = 0; i + sizeof key - 1 <= n && !found; i++) {
        if (i > 0 && t[i - 1] != ' ' && t[i - 1] != '\t' && t[i - 1] != '\n') continue;
        if (memcmp(t + i, key, sizeof key - 1)) continue;
        size_t j = i + sizeof key - 1, k = 0;
        while (j < n && t[j] != ' ' && t[j] != '\t' && t[j] != '\n' && t[j] != '\r' && k + 1 < cap) out[k++] = t[j++];
        out[k] = 0;
        found = k > 0;
    }
    kmfree(d);
    if (found) klog(KLOG_NOTICE, "devios-rebuild: selfbuild.rebuild=%s from /etc/devios/cmdline", out);
    return found;
}

/* ------------------------------------------------- starting the program */
static char sb_jobs[16];
static int sb_standin, rb_standin;

/* run the ring-3 program and wait: its exit status (128+N for a signal), or < 0 */
static int run_wait(const char *path, char **argv)
{
    static char *const envp[] = { "PATH=/bin:/usr/bin", "HOME=/", 0 };
    struct proc_spawn_opts o;
    memset(&o, 0, sizeof o);
    o.fd_in = o.fd_out = o.fd_err = -1;
    o.cwd = "/";
    o.flags = PROC_SPAWN_NO_TTY;
    int pid = proc_spawn(path, argv, envp, &o);
    if (pid < 0) return pid;
    int st = 0, r;
    while (!(r = proc_exit_status(pid, &st))) task_sleep_ms(50);
    if (r < 0) return r;
    proc_reap(pid);
    return PROC_WIFEXITED(st) ? PROC_WEXITSTATUS(st) : 128 + PROC_WTERMSIG(st);
}

static void selfbuild_task(void *arg)
{
    (void)arg;
    char *argv[6];
    int n = 0;
    argv[n++] = "dvmake";
    argv[n++] = "--selfbuild";
    argv[n++] = "--jobs";
    argv[n++] = sb_jobs;
    if (sb_standin) argv[n++] = "--standin";
    argv[n] = 0;
    int rc = run_wait(DVMAKE_PATH, argv);
    if (rc < 0)
        klog(KLOG_ERR, "selfbuild: FAILED start: cannot start %s (package pkg-build): %s", DVMAKE_PATH, kstrerror(rc));
    else if (rc != 0 && rc != 3)
        klog(KLOG_ERR, "selfbuild: FAILED run: %s ended with status %d", DVMAKE_PATH, rc);
    /* the OUT disk's writes reach the image before QEMU exits */
    for (int i = 0; i < blk_count(); i++) {
        blk_dev *d = blk_get(i);
        if (d && !d->parent && (d->flags & BLK_WRITABLE)) blk_flush(d);
    }
    vfs_sync();
    task_sleep_ms(1500);
    klog(KLOG_NOTICE, "selfbuild: powering off");
    power_off();
    klog(KLOG_ERR, "selfbuild: ACPI power off failed");
}

static void rebuild_task(void *arg)
{
    (void)arg;
    char *argv[7];
    int n = 0;
    argv[n++] = "devios-rebuild";
    argv[n++] = "--boot-test";
    if (rb_standin) argv[n++] = "--standin";
    argv[n++] = "--install";
    argv[n++] = "--restart";
    argv[n] = 0;
    int rc = run_wait(REBUILD_PATH, argv);
    if (rc < 0) klog(KLOG_ERR, "devios-rebuild: FAILED start: cannot start %s (package pkg-build): %s", REBUILD_PATH,
                     kstrerror(rc));
    else if (rc) klog(KLOG_ERR, "devios-rebuild: FAILED (status %d)", rc);
}

static int start(struct module *self, const char *name, void (*fn)(void *))
{
    int t = mod_task_spawn(self, name, fn, 0, 0);
    if (t < 0) klog(KLOG_ERR, "%s: FAILED start: %s", name, kstrerror(t));
    return t < 0 ? t : 0;
}

static int hook_init(struct module *self)
{
    char v[16];
    if (fwcfg_get("selfbuild", v, sizeof v) && v[0] == '1') {
        if (!fwcfg_get("selfbuild.jobs", sb_jobs, sizeof sb_jobs) || sb_jobs[0] < '1' || sb_jobs[0] > '9')
            strlcpy(sb_jobs, "1", sizeof sb_jobs);
        sb_standin = fwcfg_get("selfbuild.standin", v, sizeof v) && v[0] == '1';
        return start(self, "selfbuild", selfbuild_task);
    }
    if (fwcfg_get("selfbuild.rebuild", v, sizeof v) || rebuild_file_word(v, sizeof v)) {
        rb_standin = v[0] == 's';
        return start(self, "devios-rebuild", rebuild_task);
    }
    return 0;
}

MOD_INFO_BEGIN("selfbuild", "1.0", "starts the self-build that the command line asks for")
    .init = hook_init,
MOD_INFO_END
