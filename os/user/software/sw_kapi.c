/* sw_kapi.c -- the kernel-API names the updater (update.c, pkg.c,
 * apk.c, update_app.c) calls, in ring 3.  Files, clocks, tasks and the heap
 * are libdvsys's (dvsys_kapi.c), the sockets dvsys_net.c's; what needs the
 * kernel goes through /dev/dvupdate (kernel/devupd.h). */
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "debug.h"
#include "vfs.h"
#include "task.h"
#include "proc.h"
#include "r3apps.h"
#include "input.h"
#include "update.h"
#include "update_int.h"
#include "update_progress.h"
#include "dvsys.h"
#include "sw.h"

int sw_mode = SW_CLI;

/* ------------------------------------------------------------ the device */
static int dev_fd = -1;
static struct dv_mutex dev_mu;

static int dev(void)
{
    if (dev_fd < 0) dev_fd = dv_open(DVUPD_PATH, 02 | DV_O_CLOEXEC, 0);   /* O_RDWR */
    return dev_fd;
}

static int write_all(int fd, const void *p, size_t n)
{
    const char *s = p;
    while (n) {
        long w = dv_write(fd, s, n);
        if (w <= 0) return w < 0 ? (int)w : -EIO;
        s += w;
        n -= (size_t)w;
    }
    return 0;
}

long sw_req2(uint32_t op, const void *a, size_t an, const void *b, size_t bn, void **out, size_t *on)
{
    if (out) *out = 0;
    if (on) *on = 0;
    dv_mutex_lock(&dev_mu);
    int fd = dev();
    if (fd < 0) { dv_mutex_unlock(&dev_mu); return fd; }
    struct dvupd_hdr h = { op, (uint32_t)(an + bn) };
    long rc = write_all(fd, &h, sizeof h);
    if (!rc && an) rc = write_all(fd, a, an);
    if (!rc && bn) rc = write_all(fd, b, bn);
    struct dvupd_rep r = { -EIO, 0 };
    if (!rc) {
        long n = dv_read(fd, &r, sizeof r);
        if (n != (long)sizeof r) rc = n < 0 ? n : -EIO;
    }
    char *buf = 0;
    if (!rc && r.len) {
        buf = kmalloc((size_t)r.len + 1);
        size_t got = 0;
        while (buf && got < r.len) {
            long n = dv_read(fd, buf + got, r.len - got);
            if (n <= 0) break;
            got += (size_t)n;
        }
        if (buf) buf[got] = 0;
        if (on) *on = got;
    }
    dv_mutex_unlock(&dev_mu);
    if (rc) { kmfree(buf); return rc; }
    if (out) *out = buf ? buf : kzalloc(1);
    else kmfree(buf);
    return r.rc;
}

long sw_req(uint32_t op, const void *p, size_t n, void **out, size_t *on)
{
    return sw_req2(op, p, n, 0, 0, out, on);
}

/* NUL-separated strings */
static size_t pack(char *b, size_t cap, const char *const *v, int n)
{
    size_t o = 0;
    for (int i = 0; i < n; i++) {
        const char *s = v[i] ? v[i] : "";
        size_t l = strlen(s);
        if (o + l + 1 > cap) l = cap > o + 1 ? cap - o - 1 : 0;
        memcpy(b + o, s, l);
        o += l;
        if (o < cap) b[o++] = 0;
    }
    return o;
}

static long req_str(uint32_t op, const char *a, const char *b, const char *c, char *why, size_t wcap)
{
    char buf[1024];
    const char *v[3] = { a, b, c };
    size_t n = pack(buf, sizeof buf, v, c ? 3 : b ? 2 : a ? 1 : 0);
    void *o = 0;
    long rc = sw_req(op, buf, n, why ? &o : 0, 0);
    if (why && wcap) { strlcpy(why, o ? (const char *)o : "", wcap); }
    kmfree(o);
    return rc;
}

/* 0: this start has no /dev/dvupdate (the add-on update.ko did not load: kernel/updmod.h) */
int sw_there(void)
{
    dv_mutex_lock(&dev_mu);
    int fd = dev();
    dv_mutex_unlock(&dev_mu);
    return fd >= 0;
}

int sw_lock(void) { return (int)sw_req(DVU_LOCK, 0, 0, 0, 0); }
void sw_unlock(void) { sw_req(DVU_UNLOCK, 0, 0, 0, 0); }
void sw_log_line(const char *s) { sw_req(DVU_LOG, s, strlen(s), 0, 0); }

int sw_status_get(struct upd_status *out)
{
    void *o = 0;
    size_t n = 0;
    long rc = sw_req(DVU_STATUS_GET, 0, 0, &o, &n);
    if (rc == 0 && n == sizeof *out) memcpy(out, o, sizeof *out);
    else if (rc == 0) rc = 1;
    kmfree(o);
    return rc < 0 ? (int)rc : (int)rc;
}

void sw_status_set(const struct upd_status *s) { sw_req(DVU_STATUS_SET, s, sizeof *s, 0, 0); }

int sw_daemon_request(const char *line) { return (int)sw_req(DVU_REQUEST, line, strlen(line), 0, 0); }

int sw_info(struct dvupd_info *in)
{
    void *o = 0;
    size_t n = 0;
    memset(in, 0, sizeof *in);
    long rc = sw_req(DVU_INFO, 0, 0, &o, &n);
    if (!rc && n >= sizeof *in) memcpy(in, o, sizeof *in);
    kmfree(o);
    return rc ? (int)rc : n >= sizeof *in ? 0 : -EIO;
}

/* ------------------------------------------------------------ output */
static int err_fd = 2;       /* the terminal's stderr (sw_main puts fd 2 on /dev/dvulog) */
void sw_set_err_fd(int fd) { err_fd = fd; }

int p_dprintf(int fd, const char *fmt, ...)
{
    char b[2048];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    int n = kvsnprintf(b, sizeof b, fmt, ap);
    __builtin_va_end(ap);
    if (n > (int)sizeof b - 1) n = (int)sizeof b - 1;
    if (n > 0) write_all(fd == 2 ? err_fd : fd, b, (size_t)n);
    return n;
}

int p_printf(const char *fmt, ...)
{
    char b[2048];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    int n = kvsnprintf(b, sizeof b, fmt, ap);
    __builtin_va_end(ap);
    if (n > (int)sizeof b - 1) n = (int)sizeof b - 1;
    if (n > 0) write_all(1, b, (size_t)n);
    return n;
}

int p_signal_pending(void) { return 0; }

/* the commands' file calls (curl -o, wget): proc.h's p_* over Linux calls
 * (the O_ flags are Linux's); fd 2 is the terminal's stderr, as above */
static int fdmap(int fd) { return fd == 2 ? err_fd : fd; }
ssize_t p_read(int fd, void *buf, size_t n) { return dv_read(fdmap(fd), buf, n); }
ssize_t p_write(int fd, const void *buf, size_t n) { return dv_write(fdmap(fd), buf, n); }
int p_open(const char *path, int flags, uint32_t mode) { return dv_open(path, flags | DV_O_CLOEXEC, (int)mode); }
int p_close(int fd) { return dv_close(fd); }
int p_isatty(int fd)
{
    uint8_t t[64];
    return dv_syscall(16, fdmap(fd), 0x5401 /* TCGETS */, (long)t, 0, 0, 0) == 0;
}

/* ------------------------------------------------------------ the commands */
static const struct proc_prog *progs[8];
int proc_register(const struct proc_prog *p)
{
    for (int i = 0; i < 8; i++) if (!progs[i]) { progs[i] = p; return 0; }
    return -ENOMEM;
}
const struct proc_prog *sw_prog(const char *name)
{
    for (int i = 0; i < 8; i++) if (progs[i] && !strcmp(progs[i]->name, name)) return progs[i];
    return 0;
}

/* a kernel command or a program on the PATH (devios-rebuild) */
const struct proc_prog *proc_find_prog(const char *name)
{
    static const struct proc_prog found = { "?", 0, 0, 0 };
    char p[96];
    struct vfs_stat sb;
    ksnprintf(p, sizeof p, "/bin/%s", name);
    return !vfs_stat(p, &sb) ? &found : 0;
}

/* ------------------------------------------------------------ processes */
#define NR_fork   57
#define NR_execve 59
#define NR_wait4  61
#define NR_dup2   33
#define NR_chdir  80
#define NR_setsid 112

static int find_on_path(const char *name, char *out, size_t cap)
{
    struct vfs_stat sb;
    if (strchr(name, '/')) { strlcpy(out, name, cap); return 0; }
    static const char *const dirs[] = { "/usr/bin", "/bin", "/usr/sbin", "/sbin" };
    for (int i = 0; i < 4; i++) {
        ksnprintf(out, cap, "%s/%s", dirs[i], name);
        if (!vfs_stat(out, &sb)) return 0;
    }
    return -ENOENT;
}

static int spawn(const char *path, char *const argv[], char *const envp[], const char *io, const char *cwd, int newsid)
{
    char exe[256];
    if (find_on_path(path, exe, sizeof exe)) return -ENOENT;
    long pid = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0);
    if (pid < 0) return (int)pid;
    if (pid == 0) {
        if (newsid) dv_syscall(NR_setsid, 0, 0, 0, 0, 0, 0);
        if (io) {
            int i = dv_open("/dev/null", 0, 0), o = dv_open(io, DV_O_WRONLY, 0);
            if (i >= 0) dv_syscall(NR_dup2, i, 0, 0, 0, 0, 0);
            if (o >= 0) { dv_syscall(NR_dup2, o, 1, 0, 0, 0, 0); dv_syscall(NR_dup2, o, 2, 0, 0, 0, 0); }
        }
        if (cwd) dv_syscall(NR_chdir, (long)cwd, 0, 0, 0, 0, 0);
        dv_syscall(NR_execve, (long)exe, (long)argv, (long)(envp ? envp : dv_environ), 0, 0, 0);
        dv_exit_group(127);
    }
    return (int)pid;
}

int proc_spawn(const char *path, char *const argv[], char *const envp[], const struct proc_spawn_opts *opt)
{
    return spawn(path, argv, envp, 0, opt ? opt->cwd : 0, opt && (opt->flags & PROC_SPAWN_NO_TTY));
}

int proc_spawn_on_tty(const char *path, char *const argv[], char *const envp[], const char *ttypath, const char *cwd)
{
    return spawn(path, argv, envp, ttypath, cwd, 1);
}

int proc_wait(int pid, int *status, int options)
{
    int st = 0;
    long r = dv_syscall(NR_wait4, pid, (long)&st, (options & PROC_WNOHANG) ? 1 : 0, 0, 0, 0);
    if (status) *status = st;
    return (int)r;
}

/* ------------------------------------------------------------ files */
int vfs_sync(void) { return sw_there() ? (int)sw_req(DVU_SYNC, 0, 0, 0, 0) : (int)dv_syscall(162, 0, 0, 0, 0, 0, 0); }

int vfs_chmod(const char *path, uint32_t mode) { return (int)dv_syscall(90, (long)path, (long)mode, 0, 0, 0, 0); }

int vfs_symlink(const char *target, const char *linkpath)
{
    return (int)req_str(DVU_SYMLINK, target, linkpath, 0, 0, 0);
}

struct lx_statfs { int64_t type, bsize; uint64_t blocks, bfree, bavail, files, ffree; int32_t fsid[2]; int64_t namelen,
                   frsize, flags, spare[4]; };
int vfs_statfs(const char *path, struct vfs_statfs *out)
{
    struct lx_statfs s;
    memset(&s, 0, sizeof s);
    long r = dv_syscall(137, (long)path, (long)&s, 0, 0, 0, 0);
    if (r < 0) return (int)r;
    memset(out, 0, sizeof *out);
    out->bsize = (uint64_t)s.bsize;
    out->blocks = s.blocks;
    out->bfree = s.bfree;
    out->bavail = s.bavail;
    out->files = s.files;
    out->ffree = s.ffree;
    strlcpy(out->fstype, s.type == 0x58465342 ? "xfs" : s.type == 0xEF53 ? "ext4" : "?", sizeof out->fstype);
    return 0;
}

/* ------------------------------------------------------------ the kernel's state */
/* without update.ko nobody says it, but a root on XFS or ext4 is an installed drive (boot media run from RAM) */
static int root_on_drive(void)
{
    struct vfs_statfs s;
    return !vfs_statfs("/", &s) && (!strcmp(s.fstype, "xfs") || !strcmp(s.fstype, "ext4"));
}
int vfs_root_kind(void)
{
    struct dvupd_info in;
    return !sw_info(&in) ? in.root_kind : root_on_drive() ? VFS_ROOT_XFS : VFS_ROOT_MEDIA;
}
int blk_booted_from_disk(void) { struct dvupd_info in; return sw_info(&in) ? root_on_drive() : in.booted_from_disk; }
uint32_t blk_trouble(void) { struct dvupd_info in; return sw_info(&in) ? 0 : in.blk_trouble; }
uint64_t mem_arena_free(void) { struct dvupd_info in; return sw_info(&in) ? 0 : in.arena_free; }
int debug_build_reload(void) { return (int)sw_req(DVU_BUILD_RELOAD, 0, 0, 0, 0); }
long kfwcfg_read(const char *name, void *buf, size_t cap)
{
    void *o = 0;
    size_t n = 0;
    long rc = sw_req(DVU_FWCFG, name, strlen(name) + 1, &o, &n);
    if (rc > 0) {
        if (n > cap) n = cap;
        memcpy(buf, o, n);
        rc = (long)n;
    }
    kmfree(o);
    return rc;
}
int input_add_filter(input_filter_fn fn, void *arg) { (void)fn; (void)arg; return 0; }
uint64_t sw_idle_ms(void) { struct dvupd_info in; return sw_info(&in) ? 0 : in.idle_ms; }

struct ktimer_rec { uint32_t ms; void (*fn)(void *); void *arg; };
static void ktimer_thread(void *p)
{
    struct ktimer_rec r = *(struct ktimer_rec *)p;
    kmfree(p);
    task_sleep_ms(r.ms);
    r.fn(r.arg);
}
int ktimer_start(uint32_t ms, void (*fn)(void *arg), void *arg)
{
    struct ktimer_rec *r = kmalloc(sizeof *r);
    if (!r) return -ENOMEM;
    r->ms = ms;
    r->fn = fn;
    r->arg = arg;
    int t = task_spawn("ktimer", ktimer_thread, r, 64 * 1024);
    if (t < 0) kmfree(r);
    return t < 0 ? t : 0;
}

/* ------------------------------------------------------------ the boot area */
long install_boot_room(void) { return sw_req(DVU_BOOT_ROOM, 0, 0, 0, 0); }

static int images(uint32_t op, const void *const *img, const size_t *len, int n, const char *pre, char *why, size_t wcap)
{
    size_t tot = 0, hl = (size_t)n * 8 + (pre ? strlen(pre) + 1 : 0);
    for (int i = 0; i < n; i++) tot += len[i];
    char *b = kmalloc(hl + tot);
    if (!b) return -ENOMEM;
    size_t o = 0;
    for (int i = 0; i < n; i++) { uint64_t l = len[i]; memcpy(b + o, &l, 8); o += 8; }
    if (pre) { memcpy(b + o, pre, strlen(pre) + 1); o += strlen(pre) + 1; }
    for (int i = 0; i < n; i++) { if (len[i]) memcpy(b + o, img[i], len[i]); o += len[i]; }
    void *w = 0;
    long rc = sw_req(op, b, o, &w, 0);
    kmfree(b);
    if (why && wcap) strlcpy(why, w ? (const char *)w : "", wcap);
    kmfree(w);
    return (int)rc;
}

int install_update_boot(const void *mbr, size_t lm, const void *st2, size_t ls, const void *ker, size_t lk, char *why,
                        size_t wcap)
{
    const void *im[3] = { mbr, st2, ker };
    size_t l[3] = { lm, ls, lk };
    return images(DVU_BOOT_WRITE, im, l, 3, 0, why, wcap);
}

int install_update_bootcode(const void *mbr, size_t lm, const void *st2, size_t ls, char *why, size_t wcap)
{
    const void *im[2] = { mbr, st2 };
    size_t l[2] = { lm, ls };
    return images(DVU_BOOT_CODE, im, l, 2, 0, why, wcap);
}

int install_boot_compare(const void *mbr, size_t lm, const void *st2, size_t ls, const void *ker, size_t lk, char *why,
                         size_t wcap)
{
    const void *im[3] = { mbr, st2, ker };
    size_t l[3] = { lm, ls, lk };
    return images(DVU_BOOT_COMPARE, im, l, 3, 0, why, wcap);
}

int bootslot_usable(char *why, size_t cap) { return (int)req_str(DVU_SLOT_USABLE, 0, 0, 0, why, cap); }

int bootslot_write_core_id(const void *image, size_t len, const char *build, char *why, size_t cap)
{
    const void *im[1] = { image };
    size_t l[1] = { len };
    return images(DVU_SLOT_WRITE, im, l, 1, build ? build : "", why, cap);
}

int bootslot_check_armed(const void *image, size_t len, char *why, size_t cap)
{
    const void *im[1] = { image };
    size_t l[1] = { len };
    return images(DVU_SLOT_ARMED, im, l, 1, 0, why, cap);
}

int bootslot_disarm(char *why, size_t cap) { return (int)req_str(DVU_SLOT_DISARM, 0, 0, 0, why, cap); }

int xfs_check_disk(uint32_t *checked, char *why, size_t cap)
{
    void *o = 0;
    size_t n = 0;
    long rc = sw_req(DVU_XFS_CHECK, 0, 0, &o, &n);
    if (checked) *checked = 0;
    if (o && n >= 4) {
        if (checked) memcpy(checked, o, 4);
        if (why && cap) strlcpy(why, (const char *)o + 4, cap);
    }
    kmfree(o);
    return (int)rc;
}

/* ------------------------------------------------------------ the core */
int coreswap_request(const char *path, const char *to) { return (int)req_str(DVU_CORESWAP, path ? path : "", to ? to : "", 0, 0, 0); }
void power_request(int reboot)
{
    int32_t r = reboot;
    /* Recovery's Restart and Switch off work without update.ko too: reboot(2) is the same request */
    if (sw_req(DVU_POWER, &r, sizeof r, 0, 0) < 0)
        dv_syscall(169, (long)0xfee1deadu, 672274793, reboot ? 0x01234567 : 0x4321FEDC, 0, 0, 0);
}

int livepatch_apply_path(const char *path, int trusted, char *why, size_t cap)
{
    char b[1024];
    int32_t t = trusted;
    memcpy(b, &t, 4);
    strlcpy(b + 4, path, sizeof b - 4);
    void *o = 0;
    long rc = sw_req(DVU_LP_APPLY, b, 4 + strlen(b + 4) + 1, &o, 0);
    if (why && cap) strlcpy(why, o ? (const char *)o : "", cap);
    kmfree(o);
    return (int)rc;
}

const char *livepatch_effective(void)
{
    static char eff[32];
    void *o = 0;
    if (sw_req(DVU_LP_EFFECTIVE, 0, 0, &o, 0) >= 0 && o) strlcpy(eff, o, sizeof eff);
    kmfree(o);
    return eff;
}

void livepatch_set_base(const char *rel) { req_str(DVU_LP_SET_BASE, rel, 0, 0, 0, 0); }
int mod_update_hook(const char *path) { return (int)req_str(DVU_MOD_UPDATE, path, 0, 0, 0, 0); }
int mod_unload(const char *name, char *msg, int cap) { return (int)req_str(DVU_MOD_UNLOAD, name, 0, 0, msg, cap > 0 ? (size_t)cap : 0); }

/* ------------------------------------------------------------ the session and the desktop */
static char deferred_restart[3][32];
static int self_restart_deferred;

int session_app_restart(const char *app_id, const char *from, const char *to)
{
    /* the Software window updating its own package: restarted when its run is done (sw_main) */
    if (sw_mode == SW_GUI && app_id && !strcmp(app_id, "update")) {
        strlcpy(deferred_restart[0], app_id, 32);
        strlcpy(deferred_restart[1], from ? from : "", 32);
        strlcpy(deferred_restart[2], to ? to : "", 32);
        self_restart_deferred = 1;
        return 0;
    }
    /* the two halves of the desktop change together.  dv-compositor waits for the restart while windows are open, and
     * always under a core older than r186: there it would end on the Recovery screen 8 s after it starts again (kdisp.c has the cure
     * since then).  A new dv-shell, which comes after it, waits with it: what it needs the old one may not say (a window's program) */
    static int comp_waits;
    int comp = app_id && !strcmp(app_id, "dvcomp");
    const char *run = comp ? livepatch_effective() : "";
    /* auto-update: with "Restart apps right away" the new dv-shell takes over at once all the same: the old one may be the
     * reason for the update (a crash), and until the compositor follows the taskbar only knows less */
    if (comp_waits && app_id && !strcmp(app_id, "dvshell") && !sw_apps_now()) return -EBUSY;
    int r = comp && (run[0] != 'r' || kstrtol(run + 1, 0, 10) < 186) ? -EBUSY :
            (int)req_str(DVU_APP_RESTART, app_id, from ? from : "", to ? to : "", 0, 0);
    if (comp) comp_waits = r == -EBUSY;
    return r;
}

void sw_flush_deferred(void)
{
    if (!self_restart_deferred) return;
    self_restart_deferred = 0;
    req_str(DVU_APP_RESTART, deferred_restart[0], deferred_restart[1], deferred_restart[2], 0, 0);
}

int session_app_close(const char *app_id, char *why, int cap) { return (int)req_str(DVU_APP_CLOSE, app_id, 0, 0, why, cap > 0 ? (size_t)cap : 0); }
void session_apps_changed(void) { sw_req(DVU_APPS_CHANGED, 0, 0, 0, 0); }

int sw_app_hidden(const char *id, int hidden)
{
    char b[96];
    int32_t h = hidden;
    memcpy(b, &h, 4);
    strlcpy(b + 4, id, sizeof b - 4);
    return (int)sw_req(DVU_APP_HIDDEN, b, 4 + strlen(b + 4) + 1, 0, 0);
}

void sw_notify(const char *title, const char *body, int icon)
{
    char b[1024];
    int32_t ic = icon;
    memcpy(b, &ic, 4);
    const char *v[2] = { title, body };
    size_t n = pack(b + 4, sizeof b - 4, v, 2);
    sw_req(DVU_NOTIFY, b, 4 + n, 0, 0);
}

void sw_offer(void) { sw_req(DVU_OFFER, 0, 0, 0, 0); }
void taskbar_set_update_badge(int badge) { int32_t b = badge; sw_req(DVU_BADGE, &b, sizeof b, 0, 0); }

void update_progress(int stage, uint64_t done, uint64_t total, const char *label)
{
    size_t l = label ? strlen(label) : 0;
    char *b = kmalloc(20 + l + 1);
    if (!b) return;
    int32_t s = stage;
    memcpy(b, &s, 4);
    memcpy(b + 4, &done, 8);
    memcpy(b + 12, &total, 8);
    if (l) memcpy(b + 20, label, l);
    b[20 + l] = 0;
    sw_req(DVU_PROGRESS, b, 20 + l + 1, 0, 0);
    kmfree(b);
}

void update_progress_view(struct upr_view *v)
{
    void *o = 0;
    size_t n = 0;
    memset(v, 0, sizeof *v);
    if (sw_req(DVU_PROGRESS_VIEW, 0, 0, &o, &n) == 0 && n == sizeof *v) memcpy(v, o, sizeof *v);
    kmfree(o);
}

/* http.c's charset table lives in the browser (html.c) */
__attribute__((weak)) const uint16_t br_cp1252[32];
