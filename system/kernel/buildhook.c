/* buildhook.c -- stage 9 (pkg-build): what the kernel keeps of the self-build.
 *
 * DeviOS's build tool is a ring-3 program since stage 9 (user/build/:
 * /usr/bin/dvmake and /usr/bin/devios-rebuild, package pkg-build); the kernel
 * has no build code.  It keeps only the hooks that need the kernel:
 *
 *  - selfbuild_init() (kern.c): the boot checks (/usr/bin's programs get their
 *    execute bits, since the media root stores 0644; a padded test kernel,
 *    bytes intact"), then
 *      * "selfbuild=1" on QEMU's fw_cfg command line (never the file
 *        /etc/devios/cmdline): starts `/usr/bin/dvmake --selfbuild --jobs N
 *        [--standin]` (selfbuild.jobs, selfbuild.standin), waits for it, and
 *        powers off (the self-build contract: within 10 s of its done or
 *        FAILED line).  Its markers reach COM1 through /dev/kmsg.  A program
 *        that is missing or ends without reporting (status not 0 or 3) gets
 *        "selfbuild: FAILED start|run: ..." from here.
 *      * "selfbuild.rebuild=1|standin" on the fw_cfg command line, or in an
 *        installed drive's /etc/devios/cmdline: starts `devios-rebuild
 *        --boot-test [--standin] --install --restart` (it skips a system that
 *        is already rebuilt).
 *  - `bootinstall MBR STAGE2 KERNEL`: the boot code and kernel onto the drive
 *    this system started from (install.c's install_update_boot), for
 *    `devios-rebuild --install`.
 *  - (blk.c) the self-build's OUT disk is written through its /dev node:
 *    rule 5 of the write gate (blk.h). */
#include "klib.h"
#include "debug.h"
#include "debug_int.h"        /* ksym_count */
#include "proc.h"
#include "vfs.h"
#include "blk.h"
#include "task.h"
#include "net.h"
#include "r3apps.h"         /* proc_spawn_fn */

int install_update_boot(const void *mbr, size_t lm, const void *st2, size_t ls,
                        const void *ker, size_t lk, char *why, size_t wcap);      /* install.c */
void power_off(void);                                                             /* power.c */

#define DVMAKE_PATH  "/usr/bin/dvmake"
#define REBUILD_PATH "/usr/bin/devios-rebuild"

/* ------------------------------------------------------- boot checks */
extern const unsigned int r4pad_len __attribute__((weak));
extern const unsigned int r4pad_sum __attribute__((weak));
extern unsigned int r4pad_data[] __attribute__((weak));
extern char __image_end[], __kernel_start[];

static void bootpad_check(void)
{
    if (!&r4pad_len || !r4pad_data) return;
    const uint8_t *b = (const uint8_t *)r4pad_data;
    uint32_t h = 0x811C9DC5u;
    for (uint32_t i = 0; i < r4pad_len; i++) h = (h ^ b[i]) * 0x01000193u;
    uint32_t img = (uint32_t)(__image_end - __kernel_start);
    if (h == r4pad_sum)
        klog(KLOG_NOTICE, "bootpad: %u bytes intact (kernel image %u bytes, %u sectors; symbol table %u functions)",
             r4pad_len, img, (img + 511) / 512, ksym_count());
    else
        klog(KLOG_ERR, "bootpad: BAD (fnv %08x, want %08x): the kernel image did not load whole", h, r4pad_sum);
}

/* the media root stores every file 0644: the programs in /usr/bin run */
static void usr_bin_exec(void)
{
    int e;
    vfs_file *d = vfs_open("/usr/bin", O_RDONLY | O_DIRECTORY, 0, &e);
    if (!d) return;
    struct vfs_dirent de;
    int n = 0;
    while (vfs_readdir(d, &de) == 1) {
        char p[VFS_PATH_MAX];
        struct vfs_stat st;
        if (de.name[0] == '.') continue;
        ksnprintf(p, sizeof p, "/usr/bin/%s", de.name);
        if (vfs_stat(p, &st) == 0 && S_ISREG(st.mode) && !(st.mode & 0111) && vfs_chmod(p, 0755) == 0) n++;
    }
    vfs_close(d);
    if (n) klog(KLOG_INFO, "selfbuild: %d programs in /usr/bin made executable", n);
}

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
static int sb_standin;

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
    int st = 0, w;
    do { w = proc_wait(pid, &st, 0); } while (w == -EINTR || w == -EAGAIN);
    if (w < 0) return w;
    return PROC_WIFEXITED(st) ? PROC_WEXITSTATUS(st) : 128 + PROC_WTERMSIG(st);
}

static int selfbuild_task(void *arg)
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
    net_flush();
    power_off();
    klog(KLOG_ERR, "selfbuild: ACPI power off failed");
    return 1;
}

static int rebuild_task(void *arg)
{
    char *argv[7];
    int n = 0;
    argv[n++] = "devios-rebuild";
    argv[n++] = "--boot-test";
    if (arg) argv[n++] = "--standin";
    argv[n++] = "--install";
    argv[n++] = "--restart";
    argv[n] = 0;
    int rc = run_wait(REBUILD_PATH, argv);
    if (rc < 0) klog(KLOG_ERR, "devios-rebuild: FAILED start: cannot start %s (package pkg-build): %s", REBUILD_PATH,
                     kstrerror(rc));
    else if (rc) klog(KLOG_ERR, "devios-rebuild: FAILED (status %d)", rc);
    return rc ? 1 : 0;
}

/* ------------------------------------------------- bootinstall */
static int bootinstall_main(int argc, char **argv)
{
    static const size_t cap[3] = { 4096, 8192, 15u << 20 };     /* MBR, stage 2, layout 2's kernel limit */
    void *f[3] = { 0, 0, 0 };
    size_t len[3] = { 0, 0, 0 };
    char why[200];
    int rc = 0;
    if (argc != 4) {
        p_dprintf(2, "Usage: bootinstall MBR STAGE2 KERNEL\n");
        return 2;
    }
    for (int i = 0; i < 3 && !rc; i++) {
        char p[VFS_PATH_MAX];
        rc = p_abspath(argv[i + 1], p, sizeof p);
        if (!rc) rc = vfs_read_all(p, &f[i], &len[i], cap[i]);
        if (rc) p_dprintf(2, "bootinstall: %s: %s\n", argv[i + 1], kstrerror(rc));
    }
    if (!rc && (rc = install_update_boot(f[0], len[0], f[1], len[1], f[2], len[2], why, sizeof why)))
        p_dprintf(2, "bootinstall: %s\n", why);
    for (int i = 0; i < 3; i++) kmfree(f[i]);
    return rc ? 1 : 0;
}

static const struct proc_prog bootinstall_prog = {
    "bootinstall", bootinstall_main, "write boot code and a kernel to this installed drive",
    "Usage: bootinstall MBR STAGE2 KERNEL\n"
    "Writes the MBR's boot code, stage 2 and the kernel (LBA 17) to the drive this\n"
    "system started from (devios-rebuild --install uses it).\n"
};

static void start(const char *name, int (*fn)(void *), void *arg)
{
    struct proc_spawn_opts o;
    memset(&o, 0, sizeof o);
    o.fd_in = o.fd_out = o.fd_err = -1;
    o.flags = PROC_SPAWN_NO_TTY;
    int pid = proc_spawn_fn(name, fn, arg, 0, &o);
    if (pid < 0) klog(KLOG_ERR, "%s: FAILED start: %s", name, kstrerror(pid));
}

void selfbuild_init(void)
{
    char v[16];
    bootpad_check();
    usr_bin_exec();
    proc_register(&bootinstall_prog);
    if (fwcfg_get("selfbuild", v, sizeof v) && v[0] == '1') {
        if (!fwcfg_get("selfbuild.jobs", sb_jobs, sizeof sb_jobs) || sb_jobs[0] < '1' || sb_jobs[0] > '9')
            strlcpy(sb_jobs, "1", sizeof sb_jobs);
        sb_standin = fwcfg_get("selfbuild.standin", v, sizeof v) && v[0] == '1';
        start("selfbuild", selfbuild_task, 0);
    } else if (fwcfg_get("selfbuild.worker", v, sizeof v) && v[0] == '1') {
        klog(KLOG_ERR, "netbuild: FAILED worker: DeviOS build workers left with stage 9 (pkg-build)");
    } else if (fwcfg_get("selfbuild.rebuild", v, sizeof v) || rebuild_file_word(v, sizeof v)) {
        start("devios-rebuild", rebuild_task, v[0] == 's' ? (void *)1 : 0);
    }
}
