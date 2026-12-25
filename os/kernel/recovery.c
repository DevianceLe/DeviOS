/* recovery.c -- the core's part of the recovery mode
 * (docs/recovery.md).  It decides, before any driver module is
 * loaded, whether this start is a normal one, a safe start or Recovery, and
 * starts the Recovery program (dv-recovery, user/recovery/: everything the
 * owner sees and every repair is there).
 *
 * Files in REC_DIR, on an installed drive only:
 *   want      written by "Restart into Recovery" and by "Safe start": the
 *             word "recovery" or "safe"; read and deleted here (one shot)
 *   starts    one line of STARTS_LEN bytes, written in place: "starts=N
 *             stage=S build=B": the starts in a row that did not get to a
 *             working desktop, this one included.  N goes to 0 when the
 *             desktop has worked for 10 s (kdisp.c) and when Recovery shows
 *   failed    that line of the last start that did not finish
 *   kept-<KABI>/  the last add-ons, network programs and dv-recovery that had
 *             a good start (dv-recovery --keep writes it), with their signed
 *             manifest: in Recovery modules load from there first
 *
 * The key is F8: in the BIOS keyboard buffer (pressed before the kernel ran)
 * or as an input event until the desktop shows.
 *
 * Markers: "recovery: normal start (N unfinished before it)", "recovery: safe
 * start", "recovery: wanted (why)", "recovery: F8", "recovery: starting PATH",
 * "recovery: screen up", "recovery: the desktop works". */
#pragma GCC optimize ("Os")
#include <stdint.h>
#include <stddef.h>
#include "recovery.h"
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "vfs.h"
#include "proc.h"
#include "r3apps.h"
#include "session.h"
#include "input.h"
#include "module.h"
#include "modset.h"
#include "handover.h"
#include "kabi.h"

int install_active(void);
int power_stopping(void);

#define REC_DIR    "/var/lib/devios/recovery"
#define F_WANT     REC_DIR "/want"
#define F_STARTS   REC_DIR "/starts"
#define F_FAILED   REC_DIR "/failed"
#define KEPT       REC_DIR "/kept-"
#define PROGRAM    "/usr/bin/dv-recovery"
#define KEPT_PROG  KEPT KABI_HASH "/dv-recovery"
#define STARTS_LEN 96
#define STARTS_MAX 3           /* this many unfinished starts in a row: the next one is Recovery */
#define DRAW_MS    10000       /* the program draws within this, or the next one is tried */

enum { M_NORMAL, M_SAFE, M_RECOVERY };
static int mode, disk, count, worked;
static volatile int key;
static const char *why = "";

/* ------------------------------------------------------------------ the key */
static int on_input(const struct input_event *ev, void *arg)
{
    (void)arg;
    if (worked || ev->type != INPUT_KEY || ev->key.code != KEY_F8 || !ev->key.down) return 0;
    if (key < 2) {
        if (!key) klog(KLOG_NOTICE, "recovery: F8");
        key = 1;
    }
    return key != 2;           /* 2: the desktop (or Recovery) has the keyboard: F8 is the programs' again */
}

/* the BIOS keyboard buffer: a ring of {ASCII, scan code} words, head and tail
 * at 40:1A and 40:1C, nobody reads it after stage 2 started */
static int bios_f8(void)
{
    const volatile uint16_t *head = (const volatile uint16_t *)0x41A, *tail = (const volatile uint16_t *)0x41C;
    __asm__ volatile ("" : "+r"(head), "+r"(tail));
    unsigned h = *head, t = *tail;
    for (int i = 0; i < 16 && h != t && h >= 0x1E && h < 0x3E && !(h & 1); i++) {
        const volatile uint16_t *w = (const volatile uint16_t *)(uintptr_t)(0x400 + h);
        __asm__ volatile ("" : "+r"(w));
        if (*w >> 8 == 0x42) return 1;
        h = h + 2 >= 0x3E ? 0x1E : h + 2;
    }
    return 0;
}

/* ------------------------------------------------------------------ the count */
static void starts_write(const char *stage)
{
    char b[STARTS_LEN + 1];
    int e;
    if (!disk) return;
    int n = ksnprintf(b, sizeof b, "starts=%d stage=%s build=%s core=%s", count, stage, debug_build_id(), mod_core_id());
    if (n > STARTS_LEN - 1) n = STARTS_LEN - 1;
    memset(b + n, ' ', (size_t)(STARTS_LEN - n));
    b[STARTS_LEN - 1] = '\n';
    vfs_file *f = vfs_open(F_STARTS, O_WRONLY | O_CREAT, 0644, &e);      /* in place: never an empty file */
    if (!f) { klog(KLOG_WARN, "recovery: cannot count the starts: %s", kstrerror(e)); return; }
    vfs_pwrite(f, b, STARTS_LEN, 0);
    vfs_fsync(f);
    vfs_close(f);
}

void recovery_stage(const char *stage)
{
    if (!key && !strcmp(stage, "shell")) key = 2;             /* the desktop shows: F8 is the programs' */
    if (count) starts_write(stage);
}

static void count_clear(void)
{
    if (!count) return;
    count = 0;
    starts_write("ok");
}

void recovery_worked(void)
{
    if (worked) return;
    worked = 1;
    count_clear();
    klog(KLOG_INFO, "recovery: the desktop works");
}

/* ------------------------------------------------------------------ this start */
/* the add-ons whose installed file failed or crashed in this start ("held NAME..." in /proc/recovery):
 * dv-recovery --keep must not put such a file in the place of a good copy */
static char held[64] = " ";
void recovery_keep_not(const char *name)
{
    char w[MOD_NAME_MAX + 3];
    ksnprintf(w, sizeof w, " %s ", name);
    if (!strstr(held, w) && strlen(held) + strlen(w) <= sizeof held) strlcat(held, w + 1, sizeof held);
}

static ssize_t proc_read(void *ctx, void *b, size_t n, uint64_t off, int f)
{
    (void)ctx; (void)f;
    char t[200];
    int l = ksnprintf(t, sizeof t, "mode %s\nwhy %s\nstarts %d\nworks %d\nabi %s\nheld%s\n",
                      mode == M_SAFE ? "safe" : mode == M_RECOVERY ? "recovery" : "normal", why[0] ? why : "-", count, worked,
                      KABI_HASH, held[1] ? held : " -");
    if (off >= (uint64_t)l) return 0;
    n = KMIN(n, (size_t)l - (size_t)off);
    memcpy(b, t + off, n);
    return (ssize_t)n;
}
static const struct vfs_node_ops proc_ops = { .read = proc_read };

void recovery_init(void)
{
    void *d = 0;
    size_t n = 0;
    vfs_synth_node("/proc/recovery", S_IFREG | 0444, 0, &proc_ops, 0);
    if (install_active()) return;
    input_add_filter(on_input, 0);
    if (!handover_active() && bios_f8()) { key = 1; klog(KLOG_NOTICE, "recovery: F8 (pressed before the kernel started)"); }
    /* vfs_init got the root read-only only: nothing can work but the check of the drive.  Then REC_DIR may be missing too (the first start of a new drive) */
    struct vfs_mountinfo r;
    int ro = vfs_mounts(&r, 1) > 0 && !strcmp(r.target, "/") && (r.flags & VFS_MNT_RDONLY);
    disk = vfs_root_kind() != VFS_ROOT_MEDIA && (!vfs_mkdir_p(REC_DIR, 0755) || ro);
    if (disk) {
        if (!vfs_read_all(F_WANT, &d, &n, 64) && d) {
            if (!strncmp(d, "safe", 4)) { mode = M_SAFE; why = "asked"; }
            else if (!strncmp(d, "recovery", 8)) { mode = M_RECOVERY; why = "asked"; }
            vfs_unlink(F_WANT);
        }
        kmfree(d);
        d = 0;
        if (!vfs_read_all(F_STARTS, &d, &n, 256) && d && !strncmp(d, "starts=", 7)) {
            count = (int)kstrtol((char *)d + 7, 0, 10);
            if (count < 0 || count > 1000) count = 0;
            if (count) vfs_write_all(F_FAILED, d, n);
            const char *cw = 0;                      /* another core's starts do not count for this one */
            for (size_t i = 0; i + 21 < n && !cw; i++) if (!strncmp((char *)d + i, "core=", 5)) cw = (char *)d + i + 5;
            if (cw && strncmp(cw, mod_core_id(), 16)) count = 0;
        }
        kmfree(d);
        if (count >= STARTS_MAX && mode == M_NORMAL) { mode = M_RECOVERY; why = "failed"; }
        int before = count++;
        starts_write("drivers");
        if (mode == M_NORMAL) klog(KLOG_INFO, "recovery: normal start (%d unfinished before it)", before);
    }
    if (disk && mode == M_NORMAL && ro) { mode = M_RECOVERY; why = "drive"; }
    if (key) { mode = M_RECOVERY; why = "key"; }
    if (mode == M_SAFE) klog(KLOG_NOTICE, "recovery: safe start: only the add-ons for the disk, the keyboard and the network");
    if (mode == M_RECOVERY) klog(KLOG_NOTICE, "recovery: wanted (%s)", why);
}

int recovery_wanted(void) { return mode == M_RECOVERY || key == 1; }
int recovery_safe(void) { return mode == M_SAFE; }

const char *recovery_caption(const char *build)
{
    static char b[64];
    ksnprintf(b, sizeof b, "%s     F8: Recovery", build);
    return disk ? b : build;
}

/* ------------------------------------------------------------------ the modules */
int recovery_module_ok(const char *name)
{
    static const char *const need[] = { "linux", "net", "desktop", "update", "xfs", "usbcore", "usb-hid", "usb-storage", "vfat", "e1000",
                                        "rtl81xx", "r8152", "ath10k", "acpi" };
    if (mode == M_NORMAL) return 1;
    for (size_t i = 0; i < KARRAY_SIZE(need); i++) if (!strcmp(name, need[i])) return 1;
    klog(KLOG_INFO, "recovery: module %s left out", name);
    return 0;
}

int recovery_kept_path(const char *path) { return !strncmp(path, KEPT, sizeof KEPT - 1); }

const char *recovery_kept_dir(void)
{
    struct vfs_stat st;
    return mode == M_RECOVERY && disk && !vfs_stat(KEPT KABI_HASH, &st) ? KEPT KABI_HASH : 0;
}

/* the same copies in any start (module.c: an installed file that does not load), "" when there are none */
const char *recovery_kept_files(void)
{
    struct vfs_stat st;
    return disk && !vfs_stat(KEPT KABI_HASH, &st) ? KEPT KABI_HASH : "";
}

/* ------------------------------------------------------------------ the program */
static int pid, tries, drew;
static uint64_t t0;

static void prog_start(void)
{
    static char *const envp[] = { "PATH=/usr/bin:/bin:/usr/sbin:/sbin", "HOME=/root", "USER=root", 0 };
    static const char *const io[3] = { "/dev/null", "/dev/applog", "/dev/applog" };
    struct proc_spawn_opts o = { -1, -1, -1, "/", -1, PROC_SPAWN_NO_TTY };
    pid = drew = 0;
    while (tries < 4) {                          /* installed, kept, installed, kept */
        const char *p = tries++ & 1 ? KEPT_PROG : PROGRAM;
        char *argv[] = { "dv-recovery", "--screen", (char *)(why[0] ? why : "asked"), 0 };
        int r = proc_spawn_io(p, argv, envp, &o, io);
        if (r > 0) {
            pid = r;
            t0 = clock_ms();
            klog(KLOG_NOTICE, "recovery: starting %s (pid %d)", p, r);
            return;
        }
        klog(KLOG_WARN, "recovery: %s did not start: %s", p, kstrerror(r));
    }
}

void recovery_begin(const char *w)
{
    char msg[160];
    if (key == 1) { why = "key"; }
    else if (!why[0]) why = w;
    key = 2;
    if (mode != M_RECOVERY) klog(KLOG_NOTICE, "recovery: wanted (%s)", why);
    mode = M_RECOVERY;                           /* from here on modules come from the kept set first */
    if (!mod_find("linux")) {                    /* the installed Linux layer did not load: the kept one */
        const char *kd = recovery_kept_dir();
        char p[128];
        ksnprintf(p, sizeof p, "%s/linux.ko", kd ? kd : "");
        if (!kd || mod_load(p, 0, msg, sizeof msg)) {
            ksnprintf(p, sizeof p, "%s/linux.ko", mod_set_dir());
            mod_load(p, 0, msg, sizeof msg);
        }
    }
    tries = 0;
    prog_start();
}

void recovery_again(void) { tries = 0; prog_start(); }

void recovery_shown(void)
{
    tries = 0;
    drew = 1;
    count_clear();
}

int recovery_asked(void) { return !strcmp(why, "key") || !strcmp(why, "asked"); }

int recovery_pid(void) { return pid; }

int recovery_poll(int drawn)
{
    int st = 0;
    if (power_stopping()) return REC_P_RUNS;
    if (!pid) return REC_P_FAILED;
    int r = proc_exit_status(pid, &st);
    if (r == 0) {
        if (!drawn && !drew && clock_ms() - t0 > DRAW_MS) {
            klog(KLOG_WARN, "recovery: pid %d did not draw in 10 s", pid);
            proc_kill(pid, 9);
            t0 = clock_ms();
        }
        return REC_P_RUNS;
    }
    if (r == 1) proc_reap(pid);
    int code = r != 1 ? -1 : PROC_WIFSIGNALED(st) ? 128 + PROC_WTERMSIG(st) : PROC_WEXITSTATUS(st);
    klog(KLOG_NOTICE, "recovery: the program ended (status %d)", code);
    pid = 0;
    if (code == 10) return REC_P_SHELL;
    prog_start();
    return pid ? REC_P_RUNS : REC_P_FAILED;
}
