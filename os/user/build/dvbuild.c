/* dvbuild.c -- pkg-build (stage 9): DeviOS's build tool as a ring-3 program.
 *
 * Until stage 9 this was kernel/selfbuild.c, inside the kernel.  Now it is a
 * static ELF64 program on the Linux system calls (libdvsys), installed by the
 * package pkg-build as /usr/bin/dvmake and /usr/bin/devios-rebuild (the same
 * program; the name it is started by says which).  It runs dvmake's portable
 * core (dvmake.c, dvpatch.c) over the files and processes of a Linux program:
 *
 *  - `dvmake [-C DIR] [-f FILE] [--standin] [-n] [-j N] [--only STEP] [VAR=VALUE]...`
 *    runs a build file (the terminal's test bench).
 *  - `devios-rebuild [--install] [--restart] [--standin] [--src DIR] ...`
 *    builds the OS's own source (/usr/src, unpacked from /usr/src/devios.tar
 *    when that is newer), and with --install writes the result to the
 *    installed drive (`bootinstall`: user/sys, package pkg-sys)
 *    and offers a restart (the kernel command `reboot`).
 *  - `dvmake --selfbuild --jobs N [--standin]`: the self-build contract. The kernel
 *  (kernel/addons/update/buildhook.c)
 *    starts it when QEMU's fw_cfg command line says selfbuild=1, waits for
 *    it and powers off.  It finds the SRC disk by its header among /dev/sdX,
 *    checks and unpacks it, runs build.dv with up to N programs at once,
 *    writes the OUT disk (the kernel's write gate lets a QEMU disk be written
 *    under selfbuild=1, blk.h rule 5) and exits: 0 done, 3 a failure it
 *    reported; any other status makes the kernel report one.
 *  - `devios-rebuild --boot-test [--standin] --install --restart`: the test
 *    hook (selfbuild.rebuild=1|standin); skipped on a system whose
 *    /etc/devios-release already says build=rebuilt-...
 *
 * Serial markers go to the kernel log through /dev/kmsg, word for word as
 * the kernel wrote them before: "selfbuild: start src <12 hex> <bytes> jobs
 * <n>", "selfbuild: step <name> ok <ms> ms", "selfbuild: done out <12 hex>
 * <bytes> in <s> s", "selfbuild: FAILED <step>: <reason>", the stand-in,
 * PREV and core-patch lines; "devios-rebuild: installed build rebuilt-...",
 * "devios-rebuild: restarting into the new build", "devios-rebuild: FAILED".
 *
 * The network build workers (kernel/netbuild.c) did not come
 * along: a self-build runs its parallel loops here, on this machine's CPUs. */
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "vfs.h"
#include "image.h"          /* inflate_zlib */
#include "names.h"          /* the source tar's old name */
#include "dvsys.h"
#include "dvmake.h"

#define SB_DIR      "/tmp/selfbuild"
#define SB_ROOT     SB_DIR "/src"
#define SB_LOG      SB_DIR "/build.log"
#define STANDIN_DIR "/usr/lib/selfbuild/standin"
#define SB_FILE_MAX (256u << 20)
#define SB_PREV     SB_DIR "/prev"                      /* the PREV disk's kobj.tar, unpacked */
#define SB_PATCH_RESULT "selfbuild/core-patch.txt"      /* build.dv's core-patch step: the marker */
#define EXIT_REPORTED 3                                 /* selfbuild: a FAILED line is out */

#define NR_dup2     33
#define NR_fork     57
#define NR_execve   59
#define NR_wait4    61
#define NR_uname    63
#define NR_chdir    80
#define NR_getcwd   79
#define NR_chmod    90
#define NR_ioctl    16
#define NR_sync     162
#define NR_rt_sigaction 13

static long sc(long nr, long a, long b, long c) { return dv_syscall(nr, a, b, c, 0, 0, 0); }

/* ------------------------------------------------------------ output */
static void out(int fd, const char *fmt, ...)
{
    char b[2048];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    int n = kvsnprintf(b, sizeof b, fmt, ap);
    __builtin_va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof b - 1) n = (int)sizeof b - 1;
    dv_write(fd, b, (size_t)n);
}

/* one line into the kernel log (COM1, the log, dmesg) at a klog level */
static int kmsg_fd = -2;
static void mark(int level, const char *fmt, ...)
{
    char b[1100];
    int k = ksnprintf(b, sizeof b, "<%d>", level);
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    int n = kvsnprintf(b + k, sizeof b - (size_t)k - 1, fmt, ap);
    __builtin_va_end(ap);
    if (n < 0) return;
    n += k;
    if (n > (int)sizeof b - 2) n = (int)sizeof b - 2;
    for (int i = k; i < n; i++) if (b[i] == '\n' || b[i] == '\r') b[i] = ' ';
    b[n++] = '\n';
    if (kmsg_fd == -2) kmsg_fd = dv_open("/dev/kmsg", O_WRONLY | DV_O_CLOEXEC, 0);
    if (kmsg_fd >= 0) dv_write(kmsg_fd, b, (size_t)n);
    else dv_write(2, b + k, (size_t)(n - k));
}

/* ------------------------------------------------------------- helpers */
static void hex(const uint8_t *b, int n, char *o)
{
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < n; i++) { o[2 * i] = hx[b[i] >> 4]; o[2 * i + 1] = hx[b[i] & 15]; }
    o[2 * n] = 0;
}

static int sha_file(const char *path, char o[65], uint64_t *size)
{
    void *data;
    size_t len;
    int rc = vfs_read_all(path, &data, &len, SB_FILE_MAX);
    if (rc) return rc;
    uint8_t d[32];
    dvm_sha256(data, len, d);
    hex(d, 32, o);
    if (size) *size = len;
    kmfree(data);
    return 0;
}

static int write_file(const char *path, const void *data, size_t len, uint32_t mode)
{
    int fd = dv_open(path, O_WRONLY | O_CREAT | O_TRUNC | DV_O_CLOEXEC, (int)mode);
    if (fd < 0) return fd;
    size_t done = 0;
    while (done < len) {
        long w = dv_write(fd, (const uint8_t *)data + done, len - done);
        if (w <= 0) { dv_close(fd); return w < 0 ? (int)w : -ENOSPC; }
        done += (size_t)w;
    }
    int rc = dv_close(fd);
    if (!rc && (mode & 0111)) sc(NR_chmod, (long)path, (long)mode, 0);
    return rc;
}

static void mkparent(const char *path)
{
    char d[VFS_PATH_MAX];
    strlcpy(d, path, sizeof d);
    char *s = strrchr(d, '/');
    if (s && s != d) { *s = 0; vfs_mkdir_p(d, 0755); }
}

/* path made absolute against the current directory (not normalised) */
static int abspath(const char *p, char *o, size_t cap)
{
    if (p[0] == '/') { if (strlen(p) >= cap) return -ENAMETOOLONG; strlcpy(o, p, cap); return 0; }
    long r = sc(NR_getcwd, (long)o, (long)cap, 0);
    if (r < 0) return (int)r;
    size_t l = strlen(o);
    if (l + 1 + strlen(p) >= cap) return -ENAMETOOLONG;
    if (l > 1) o[l++] = '/';
    strlcpy(o + l, p, cap - l);
    return 0;
}

static uint64_t sb_ms(void) { return clock_ms(); }

static int safe_rel(const char *p)
{
    if (!*p || *p == '/') return 0;
    for (const char *s = p; ; ) {
        const char *e = strchr(s, '/');
        size_t l = e ? (size_t)(e - s) : strlen(s);
        if (l == 0 || (l == 1 && s[0] == '.') || (l == 2 && s[0] == '.' && s[1] == '.')) return 0;
        if (!e) break;
        s = e + 1;
    }
    return 1;
}

/* ----------------------------------------------------------------- tar */
static uint64_t octal(const uint8_t *p, int n)
{
    uint64_t v = 0;
    int i = 0;
    while (i < n && (p[i] == ' ' || p[i] == 0)) i++;
    for (; i < n && p[i] >= '0' && p[i] <= '7'; i++) v = v * 8 + (uint64_t)(p[i] - '0');
    return v;
}

/* unpack a ustar in memory into dir: 0 and *files, or -errno (why says) */
static int untar(const uint8_t *t, size_t n, const char *dir, uint32_t *files, char *why, size_t wcap)
{
    size_t off = 0;
    uint32_t nf = 0;
    vfs_mkdir_p(dir, 0755);
    while (off + 512 <= n) {
        const uint8_t *h = t + off;
        int zero = 1;
        for (int i = 0; i < 512; i++) if (h[i]) { zero = 0; break; }
        if (zero) break;
        char name[260];
        size_t pl = strnlen((const char *)h + 345, 155), nl = strnlen((const char *)h, 100), k = 0;
        if (pl) { memcpy(name, h + 345, pl); k = pl; name[k++] = '/'; }
        memcpy(name + k, h, nl);
        name[k + nl] = 0;
        while (k + nl > 0 && name[k + nl - 1] == '/') name[--nl + k] = 0;
        uint64_t size = octal(h + 124, 12);
        uint32_t mode = (uint32_t)octal(h + 100, 8);
        char type = (char)h[156];
        off += 512;
        if (off + size > n) { ksnprintf(why, wcap, "the tar ends inside %s", name); return -EINVAL; }
        if (!safe_rel(name)) { ksnprintf(why, wcap, "unsafe path in the tar: %.80s", name); return -EINVAL; }
        char path[VFS_PATH_MAX];
        ksnprintf(path, sizeof path, "%s/%s", dir, name);
        int rc = 0;
        if (type == '5') rc = vfs_mkdir_p(path, 0755);
        else if (type == '0' || type == 0) {
            mkparent(path);
            rc = write_file(path, t + off, (size_t)size, (mode & 0111) ? 0755 : 0644);
            nf++;
        }
        if (rc) { ksnprintf(why, wcap, "writing %s: %s", path, kstrerror(rc)); return rc; }
        off += (size_t)((size + 511) / 512 * 512);
    }
    if (files) *files = nf;
    return 0;
}

struct tarw { uint8_t *b; size_t n, cap; int oom; };

static int tw_room(struct tarw *w, size_t more)
{
    if (w->n + more <= w->cap) return 0;
    size_t cap = w->cap ? w->cap : (1u << 20);
    while (cap < w->n + more) cap *= 2;
    uint8_t *nb = krealloc(w->b, cap);
    if (!nb) { w->oom = 1; return -ENOMEM; }
    w->b = nb;
    w->cap = cap;
    return 0;
}

static void put_octal(uint8_t *p, int width, uint64_t v)
{
    p[width - 1] = 0;
    for (int i = width - 2; i >= 0; i--) { p[i] = (uint8_t)('0' + (v & 7)); v >>= 3; }
}

static void tw_add(struct tarw *w, const char *name, const void *data, size_t len, uint32_t mode)
{
    if (tw_room(w, 512 + (len + 511) / 512 * 512 + 1024)) return;
    uint8_t *h = w->b + w->n;
    memset(h, 0, 512);
    size_t nl = strlen(name);
    if (nl <= 100) memcpy(h, name, nl);
    else {
        /* ustar: prefix (<= 155) '/' name (<= 100) */
        size_t cut = nl - 101;
        while (cut < nl && name[cut] != '/') cut++;
        if (cut >= nl || cut > 155) return;
        memcpy(h + 345, name, cut);
        memcpy(h, name + cut + 1, nl - cut - 1);
    }
    put_octal(h + 100, 8, mode);
    put_octal(h + 108, 8, 0);
    put_octal(h + 116, 8, 0);
    put_octal(h + 124, 12, len);
    put_octal(h + 136, 12, 0);
    h[156] = '0';
    memcpy(h + 257, "ustar", 6);
    h[263] = '0'; h[264] = '0';
    memset(h + 148, ' ', 8);
    uint32_t sum = 0;
    for (int i = 0; i < 512; i++) sum += h[i];
    put_octal(h + 148, 7, sum);
    h[155] = ' ';
    w->n += 512;
    memcpy(w->b + w->n, data, len);
    memset(w->b + w->n + len, 0, (len + 511) / 512 * 512 - len);
    w->n += (len + 511) / 512 * 512;
}

static void tw_end(struct tarw *w)
{
    if (tw_room(w, 1024)) return;
    memset(w->b + w->n, 0, 1024);
    w->n += 1024;
}

/* unpack the OS's source tar into dir (devios-rebuild); a stamp remembers which tar */
static int unpack_src(const char *tar, const char *dir, char *why, size_t wcap)
{
    void *data;
    size_t len;
    uint32_t files = 0;
    uint64_t t0 = sb_ms();
    int rc = vfs_read_all(tar, &data, &len, SB_FILE_MAX);
    if (rc) { ksnprintf(why, wcap, "cannot read %s: %s", tar, kstrerror(rc)); return rc; }
    rc = untar(data, len, dir, &files, why, wcap);
    if (!rc) {
        uint8_t d[32];
        char hx[72], stamp[VFS_PATH_MAX];
        dvm_sha256(data, len, d);
        hex(d, 32, hx);
        strlcat(hx, "\n", sizeof hx);
        ksnprintf(stamp, sizeof stamp, "%s/.devios-tar.sha256", dir);
        write_file(stamp, hx, strlen(hx), 0644);
        mark(KLOG_NOTICE, "selfbuild: unpacked %s into %s: %u files, %llu bytes in %llu ms", tar, dir, files,
             (unsigned long long)len, (unsigned long long)(sb_ms() - t0));
    }
    kmfree(data);
    return rc;
}

/* --------------------------------------------------- programs */
struct sbctx {
    int logfd;                  /* the build log; -1 none */
    int serial;                 /* dvmake's own lines to the kernel log too (selfbuild=1, the boot test) */
    int tty;                    /* ... to fd 1 (the terminal) */
    int markers;                /* step ends as selfbuild markers */
    uint32_t nrsp;
    /* devios-rebuild: /usr/src (the release tool's devios.tar) has no data/, but an
       installed system's files ARE data/: "<root>/data/X" falls back to "/X" */
    char datadir[200];
    size_t datalen;
};

/* the installed file for a missing <root>/data/... path, or 0 */
static const char *data_fallback(void *ctx, const char *path)
{
    struct sbctx *c = ctx;
    if (!c || !c->datalen || strncmp(path, c->datadir, c->datalen)) return 0;
    return path + c->datalen - 1;               /* keeps the '/' after data */
}

static int find_prog(const char *name, char *o, unsigned long cap)
{
    struct vfs_stat st;
    if (strchr(name, '/')) {
        if (abspath(name, o, cap)) return -ENOENT;
        if (vfs_stat(o, &st) || !S_ISREG(st.mode)) return -ENOENT;
        return 0;
    }
    ksnprintf(o, cap, SB_DIR "/bin/%s", name);                  /* the self-build's copies in memory */
    if (vfs_stat(o, &st) == 0 && S_ISREG(st.mode)) return 0;
    const char *path = dv_getenv("PATH");
    if (!path || !*path) path = "/bin:/usr/bin";
    for (const char *s = path; ; ) {
        const char *e = strchr(s, ':');
        size_t l = e ? (size_t)(e - s) : strlen(s);
        if (l && l < cap - 2) {
            char cand[VFS_PATH_MAX];
            memcpy(cand, s, l);
            ksnprintf(cand + l, sizeof cand - l, "/%s", name);
            if (vfs_stat(cand, &st) == 0 && S_ISREG(st.mode)) { strlcpy(o, cand, cap); return 0; }
        }
        if (!e) break;
        s = e + 1;
    }
    return -ENOENT;
}

/* start argv in cwd with its output into outfd: the pid, or < 0.  A name
 * without '/' is looked up (find_prog); a path is given to execve as it is
 * (the kernel's own commands, /bin/NAME, are no files to stat) */
static int spawn(const char *cwd, char **argv, int outfd)
{
    char path[VFS_PATH_MAX];
    if (strchr(argv[0], '/')) strlcpy(path, argv[0], sizeof path);
    else {
        int rc = find_prog(argv[0], path, sizeof path);
        if (rc) return rc;
    }
    long pid = sc(NR_fork, 0, 0, 0);
    if (pid < 0) return (int)pid;
    if (pid == 0) {
        if (cwd && sc(NR_chdir, (long)cwd, 0, 0) < 0) dv_exit_group(126);
        int nul = dv_open("/dev/null", O_RDONLY, 0);
        if (nul >= 0 && nul != 0) { sc(NR_dup2, nul, 0, 0); dv_close(nul); }
        if (outfd >= 0) { sc(NR_dup2, outfd, 1, 0); sc(NR_dup2, outfd, 2, 0); }
        sc(NR_execve, (long)path, (long)argv, (long)dv_environ);
        dv_exit_group(127);
    }
    return (int)pid;
}

static int wait_pid(int pid, int *code)
{
    int st = 0;
    long r;
    do r = dv_syscall(NR_wait4, pid, (long)&st, 0, 0, 0, 0); while (r == -EINTR);
    if (r < 0) return (int)r;
    *code = (st & 0x7f) == 0 ? (st >> 8) & 0xff : 128 + (st & 0x7f);
    return (int)r;
}

/* a command line too long for a program's 64 arguments goes through a
 * response file (@FILE: the OS runtime, compiler/runtime.c, expands it).
 * argv as given, or av[0..2] = argv[0], "@rsp"; rsp names the file to delete */
static int prep_argv(struct sbctx *c, int argc, char **argv, char **av, char *rsp, size_t rcap, char *at, size_t acap)
{
    size_t total = 0;
    for (int i = 0; i < argc; i++) total += strlen(argv[i]) + 1;
    rsp[0] = 0;
    if (argc > 60 || total > 12000) {
        char *b = kmalloc(total + 1);
        if (!b) return -ENOMEM;
        size_t k = 0;
        for (int i = 1; i < argc; i++) {
            size_t l = strlen(argv[i]);
            memcpy(b + k, argv[i], l);
            k += l;
            b[k++] = '\n';
        }
        ksnprintf(rsp, rcap, "/tmp/dvmake-%d-%u.rsp", dv_getpid(), c->nrsp++);
        int rc = write_file(rsp, b, k, 0644);
        kmfree(b);
        if (rc) { rsp[0] = 0; return rc; }
        ksnprintf(at, acap, "@%s", rsp);
        av[0] = argv[0];
        av[1] = at;
        av[2] = 0;
    } else {
        for (int i = 0; i < argc; i++) av[i] = argv[i];
        av[argc] = 0;
    }
    return 0;
}

static int h_run(void *ctx, const char *cwd, int argc, char **argv)
{
    struct sbctx *c = ctx;
    char **av = kzalloc(sizeof(char *) * (size_t)(argc + 2));
    char rsp[96], at[100];
    if (!av) return -ENOMEM;
    int rc = prep_argv(c, argc, argv, av, rsp, sizeof rsp, at, sizeof at);
    if (!rc) {
        int pid = spawn(cwd, av, c->logfd);
        if (pid < 0) {
            if (c->logfd >= 0) out(c->logfd, "dvmake: cannot run %s: %s\n", av[0], kstrerror(pid));
            rc = pid;
        } else {
            int code = 0, w = wait_pid(pid, &code);
            rc = w < 0 ? w : code;
        }
    }
    if (rsp[0]) vfs_unlink(rsp);
    kmfree(av);
    return rc;
}

/* parallel loops (dvmake.h struct dvm_par): up to `slots` jobs, each a pass's
 * runs one after another; the programs run here, on every CPU the OS has */
#define PJ_CMDS 8
struct pjob {
    int used, pid, ncmd, next;
    long tag;
    char cwd[VFS_PATH_MAX];
    char **cmd[PJ_CMDS];
    int argc[PJ_CMDS];
    char rsp[96], at[100];
    char **av;
};
/* a farm: `dvmake --farm PROG` starts PROG with a pipe each way and hands it every job of the parallel loops; it runs
 * each here or on another DeviOS machine and answers when it ended.  Over the pipes:
 *   PROG -> dvmake   "slots N\n" once (the jobs it takes at once), then "D TAG STATUS\n" for each job that ended,
 *                    "L TEXT\n" a line for the log (what went where), "B TAG\n" a job it gives back (it cannot place
 *                    it: not a plain compile, no helper free, a helper failed it): it runs here
 * dvmake runs a job here while it has a free slot of its own (-j) and gives the farm only the jobs beyond them.
 *   dvmake -> PROG   "J TAG NCMD\n" "C LEN\n" CWD "\n", per command "A ARGC\n", per word "S LEN\n" WORD "\n";
 *                    "R TAG\n": a slot here is free and nothing else waits (a loop's end): give that job back unless
 *                    it has ended (PROG answers "B TAG" or "D TAG ..."), so a loop never waits long for a helper
 * PROG's stderr is the build log.  When PROG ends or breaks, the jobs it had run here one after another and the
 * rest of the build runs as without it: a farm can make a build faster, never fail it. */
#define FARM_SLOTS 256
struct fjob {
    int used, ncmd, back;               /* back: the farm gave it back, it waits for a slot here */
    int recalled;                       /* asked back ("R TAG"): a slot here was free with nothing else to start */
    long tag;
    char cwd[VFS_PATH_MAX];
    char **cmd[PJ_CMDS];
    int argc[PJ_CMDS];
};
struct par {
    struct dvm_par p;
    struct sbctx *c;
    int njobs;
    struct pjob *jobs;
    /* the farm: fin its stdin, fout its stdout; nf the jobs table's size; the done queue after it broke */
    int farm, fin, fout, fpid, nf;
    struct fjob *fj;
    char rbuf[256];
    int rn;
    long dq_tag[FARM_SLOTS];
    int dq_st[FARM_SLOTS];
    int ndq;
};

static char **copy_argv(int argc, char **argv)
{
    size_t total = 0;
    for (int i = 0; i < argc; i++) total += strlen(argv[i]) + 1;
    char **v = kmalloc(sizeof(char *) * (size_t)(argc + 1) + total);
    if (!v) return 0;
    char *s = (char *)(v + argc + 1);
    for (int i = 0; i < argc; i++) {
        size_t l = strlen(argv[i]) + 1;
        memcpy(s, argv[i], l);
        v[i] = s;
        s += l;
    }
    v[argc] = 0;
    return v;
}

static void pj_free(struct pjob *j)
{
    for (int i = 0; i < j->ncmd; i++) kmfree(j->cmd[i]);
    kmfree(j->av);
    if (j->rsp[0]) vfs_unlink(j->rsp);
    memset(j, 0, sizeof *j);
}

/* start the job's next command: 0, or < 0 */
static int pj_launch(struct par *P, struct pjob *j)
{
    int i = j->next++;
    kmfree(j->av);
    if (j->rsp[0]) { vfs_unlink(j->rsp); j->rsp[0] = 0; }
    j->av = kzalloc(sizeof(char *) * (size_t)(j->argc[i] + 2));
    if (!j->av) return -ENOMEM;
    int rc = prep_argv(P->c, j->argc[i], j->cmd[i], j->av, j->rsp, sizeof j->rsp, j->at, sizeof j->at);
    if (rc) return rc;
    int pid = spawn(j->cwd, j->av, P->c->logfd);
    if (pid < 0) {
        if (P->c->logfd >= 0) out(P->c->logfd, "dvmake: cannot run %s: %s\n", j->av[0], kstrerror(pid));
        return pid;
    }
    j->pid = pid;
    return 0;
}

/* ---- the farm (see struct fjob) */
/* SIGPIPE ignored only while dvmake writes to the farm (a farm that ended must not end dvmake); the programs it starts
 * keep the default, as without a farm */
static void farm_sigpipe(int ignore)
{
    struct { long handler, flags, restorer; unsigned long mask; } sa;
    memset(&sa, 0, sizeof sa);
    sa.handler = ignore ? 1 /* SIG_IGN */ : 0 /* SIG_DFL */;
    dv_syscall(NR_rt_sigaction, 13 /* SIGPIPE */, (long)&sa, 0, 8, 0, 0);
}

static int farm_put(struct par *P, const char *b, size_t n)
{
    int rc = 0;
    farm_sigpipe(1);
    while (n > 0) {
        long w = dv_write(P->fin, b, n);
        if (w == -EINTR) continue;
        if (w <= 0) { rc = -1; break; }
        b += w;
        n -= (size_t)w;
    }
    farm_sigpipe(0);
    return rc;
}

/* a line from the farm without its newline: its length, or < 0 at the end */
static int farm_line(struct par *P, char *o, int cap)
{
    for (;;) {
        for (int i = 0; i < P->rn; i++) {
            if (P->rbuf[i] != '\n') continue;
            int n = i < cap - 1 ? i : cap - 1;
            memcpy(o, P->rbuf, (size_t)n);
            o[n] = 0;
            memmove(P->rbuf, P->rbuf + i + 1, (size_t)(P->rn - i - 1));
            P->rn -= i + 1;
            return n;
        }
        if (P->rn == (int)sizeof P->rbuf) P->rn = 0;            /* a line too long: not ours, dropped */
        long r = dv_read(P->fout, P->rbuf + P->rn, sizeof P->rbuf - (size_t)P->rn);
        if (r == -EINTR) continue;
        if (r <= 0) return -1;
        P->rn += (int)r;
    }
}

static void fj_free(struct fjob *j)
{
    for (int i = 0; i < j->ncmd; i++) kmfree(j->cmd[i]);
    memset(j, 0, sizeof *j);
}

/* the farm ended or broke: its jobs run here, one after another; their ends wait in the done queue */
static void farm_lost(struct par *P, const char *why)
{
    if (!P->farm) return;
    P->farm = 0;
    if (P->c->logfd >= 0) out(P->c->logfd, "dvmake: the farm %s; its jobs and the rest of the build run here\n", why);
    dv_close(P->fin);
    dv_close(P->fout);
    for (int i = 0; i < P->nf; i++) {
        struct fjob *j = &P->fj[i];
        if (!j->used) continue;
        int st = 0;
        for (int k = 0; k < j->ncmd && !st; k++) st = h_run(P->c, j->cwd, j->argc[k], j->cmd[k]);
        if (P->ndq < FARM_SLOTS) { P->dq_tag[P->ndq] = j->tag; P->dq_st[P->ndq++] = st; }
        fj_free(j);
    }
}

static int farm_start(struct par *P, long tag, const char *cwd, int ncmd, const int *argc, char **const *argv)
{
    struct fjob *j = 0;
    for (int i = 0; i < P->nf && !j; i++) if (!P->fj[i].used) j = &P->fj[i];
    if (!j) return -EBUSY;
    size_t total = 64 + strlen(cwd);
    for (int k = 0; k < ncmd; k++) for (int a = 0; a < argc[k]; a++) total += strlen(argv[k][a]) + 24;
    total += (size_t)ncmd * 24;
    char *b = kmalloc(total);
    if (!b) return -ENOMEM;
    size_t n = (size_t)ksnprintf(b, total, "J %ld %d\nC %d\n", tag, ncmd, (int)strlen(cwd));
    memcpy(b + n, cwd, strlen(cwd));
    n += strlen(cwd);
    b[n++] = '\n';
    for (int k = 0; k < ncmd; k++) {
        n += (size_t)ksnprintf(b + n, total - n, "A %d\n", argc[k]);
        for (int a = 0; a < argc[k]; a++) {
            size_t l = strlen(argv[k][a]);
            n += (size_t)ksnprintf(b + n, total - n, "S %d\n", (int)l);
            memcpy(b + n, argv[k][a], l);
            n += l;
            b[n++] = '\n';
        }
    }
    memset(j, 0, sizeof *j);
    j->used = 1;
    j->tag = tag;
    strlcpy(j->cwd, cwd, sizeof j->cwd);
    for (int k = 0; k < ncmd; k++) {
        j->cmd[k] = copy_argv(argc[k], argv[k]);
        j->argc[k] = argc[k];
        j->ncmd = k + 1;
        if (!j->cmd[k]) { kmfree(b); fj_free(j); return -ENOMEM; }
    }
    int rc = farm_put(P, b, n);
    kmfree(b);
    if (rc) { fj_free(j); farm_lost(P, "does not take jobs"); return -EPIPE; }
    return 0;
}

static void h_log(void *ctx, const char *line);

static int farm_busy(struct par *P)
{
    int n = 0;
    for (int i = 0; i < P->nf; i++) if (P->fj[i].used && !P->fj[i].back) n++;
    return n;
}

/* one line from the farm: 1 a job ended (*tag, *status), 0 anything else, < 0 the farm is gone */
static int farm_event(struct par *P, long *tag, int *status)
{
    char ln[256];
    if (farm_line(P, ln, sizeof ln) < 0) { farm_lost(P, "ended"); return -1; }
    if (ln[0] == 'L' && ln[1] == ' ') { h_log(P->c, ln + 2); return 0; }   /* a line for the log */
    if ((ln[0] != 'D' && ln[0] != 'B') || ln[1] != ' ') return 0;
    char *e = 0;
    long t = kstrtol(ln + 2, &e, 10);
    for (int i = 0; i < P->nf; i++) {
        struct fjob *j = &P->fj[i];
        if (!j->used || j->back || j->tag != t) continue;
        if (ln[0] == 'B') { j->back = 1; return 0; }        /* it runs here when a slot is free */
        *tag = t;
        *status = e && *e == ' ' ? (int)kstrtol(e + 1, 0, 10) : 1;
        fj_free(j);
        return 1;
    }
    return 0;
}

/* a job the farm gave back into a free slot here: 1 started, 0 none waits or no slot */
static int farm_take_back(struct par *P)
{
    struct fjob *f = 0;
    struct pjob *j = 0;
    for (int i = 0; i < P->nf && !f; i++) if (P->fj[i].used && P->fj[i].back) f = &P->fj[i];
    for (int i = 0; i < P->njobs && !j && f; i++) if (!P->jobs[i].used) j = &P->jobs[i];
    if (!f || !j) return 0;
    memset(j, 0, sizeof *j);
    j->used = 1;
    j->tag = f->tag;
    strlcpy(j->cwd, f->cwd, sizeof j->cwd);
    for (int k = 0; k < f->ncmd; k++) { j->cmd[k] = f->cmd[k]; j->argc[k] = f->argc[k]; }
    j->ncmd = f->ncmd;
    memset(f, 0, sizeof *f);                    /* its words belong to the local job now */
    if (pj_launch(P, j) < 0) {
        if (P->ndq < FARM_SLOTS) { P->dq_tag[P->ndq] = j->tag; P->dq_st[P->ndq++] = 127; }
        pj_free(j);
    }
    return 1;
}

#define NR_poll 7
struct pfd { int fd; short events, revents; };

/* start the farm: 0 and the slots it takes, or < 0 (the build runs without it) */
static int farm_open(struct par *P, const char *prog)
{
    char cmd[512], *av[10];
    int na = 0, in[2], outp[2];
    strlcpy(cmd, prog, sizeof cmd);
    for (char *q = cmd; *q && na < 9;) {
        while (*q == ' ') *q++ = 0;
        if (!*q) break;
        av[na++] = q;
        while (*q && *q != ' ') q++;
    }
    av[na] = 0;
    if (!na) return -EINVAL;
    char path[VFS_PATH_MAX];
    if (strchr(av[0], '/')) strlcpy(path, av[0], sizeof path);
    else if (find_prog(av[0], path, sizeof path)) return -ENOENT;
    if (dv_pipe2(in, 02000000) < 0) return -EPIPE;
    if (dv_pipe2(outp, 02000000) < 0) { dv_close(in[0]); dv_close(in[1]); return -EPIPE; }
    long pid = sc(NR_fork, 0, 0, 0);
    if (pid == 0) {
        sc(NR_dup2, in[0], 0, 0);
        sc(NR_dup2, outp[1], 1, 0);
        if (P->c->logfd >= 0) sc(NR_dup2, P->c->logfd, 2, 0);
        sc(NR_execve, (long)path, (long)av, (long)dv_environ);
        dv_exit_group(127);
    }
    dv_close(in[0]);
    dv_close(outp[1]);
    if (pid < 0) { dv_close(in[1]); dv_close(outp[0]); return (int)pid; }
    P->fin = in[1];
    P->fout = outp[0];
    P->fpid = (int)pid;
    P->farm = 1;
    char ln[128];
    int n = 0;
    if (farm_line(P, ln, sizeof ln) < 0 || strncmp(ln, "slots ", 6) || (n = (int)kstrtol(ln + 6, 0, 10)) < 1) {
        P->farm = 0;
        dv_close(P->fin);
        dv_close(P->fout);
        return -EPROTO;
    }
    return n > FARM_SLOTS ? FARM_SLOTS : n;
}

static int par_start(void *ctx, long tag, const char *cwd, int ncmd, const int *argc, char **const *argv)
{
    struct par *P = ctx;
    struct pjob *j = 0;
    if (ncmd < 1 || ncmd > PJ_CMDS) return -EINVAL;
    if (P->farm) {                              /* a free slot here first; the farm gets the jobs beyond them */
        while (farm_take_back(P)) { }           /* (jobs it gave back go before new ones) */
        int free_here = 0;
        for (int i = 0; i < P->njobs; i++) if (!P->jobs[i].used) free_here++;
        if (!free_here) {
            int rc = farm_start(P, tag, cwd, ncmd, argc, argv);
            if (rc != -EPIPE) return rc;        /* a farm that broke: this job starts here */
        }
    }
    for (int i = 0; i < P->njobs && !j; i++) if (!P->jobs[i].used) j = &P->jobs[i];
    if (!j) return -EBUSY;
    memset(j, 0, sizeof *j);
    j->used = 1;
    j->tag = tag;
    strlcpy(j->cwd, cwd, sizeof j->cwd);
    for (int i = 0; i < ncmd; i++) {
        j->cmd[i] = copy_argv(argc[i], argv[i]);
        j->argc[i] = argc[i];
        j->ncmd = i + 1;
        if (!j->cmd[i]) { pj_free(j); return -ENOMEM; }
    }
    if (pj_launch(P, j) < 0) { pj_free(j); return -1; }     /* dvmake runs that pass itself */
    return 0;
}

static int par_wait(void *ctx, long *tag, int *status)
{
    struct par *P = ctx;
    for (;;) {
        while (P->farm && farm_take_back(P)) { }
        if (P->ndq) {                                           /* ended here after the farm broke */
            *tag = P->dq_tag[0];
            *status = P->dq_st[0];
            P->ndq--;
            memmove(P->dq_tag, P->dq_tag + 1, sizeof(long) * (size_t)P->ndq);
            memmove(P->dq_st, P->dq_st + 1, sizeof(int) * (size_t)P->ndq);
            return 0;
        }
        int running = 0, fbusy = P->farm ? farm_busy(P) : 0;
        for (int i = 0; i < P->njobs; i++) if (P->jobs[i].used) running++;
        if (fbusy && P->farm) {                                 /* free slots here at a loop's end: the farm's jobs back */
            int idle = P->njobs - running;
            for (int i = 0; i < P->nf; i++) if (P->fj[i].used && P->fj[i].back) idle--;
            for (int i = 0; i < P->nf && idle > 0 && P->farm; i++) {
                struct fjob *f = &P->fj[i];
                if (!f->used || f->back || f->recalled) continue;
                char ln[40];
                int n = ksnprintf(ln, sizeof ln, "R %ld\n", f->tag);
                if (farm_put(P, ln, (size_t)n)) { farm_lost(P, "does not take jobs"); break; }
                f->recalled = 1;
                idle--;
            }
            if (!P->farm) continue;
        }
        if (!running && !fbusy) {
            if (P->farm) {                                      /* jobs given back with every slot free cannot be */
                for (int i = 0; i < P->nf; i++) if (P->fj[i].used) return -EAGAIN;
            }
            return -ECHILD;
        }
        if (fbusy) {                                            /* the farm's answer, or (with jobs here) 2 ms */
            struct pfd pf;
            pf.fd = P->fout;
            pf.events = 1;
            pf.revents = 0;
            long r = running ? (P->rn ? 1 : sc(NR_poll, (long)&pf, 1, 2)) : 1;
            if (r > 0 || r == -EINTR || (r < 0 && running == 0)) {
                if (r == -EINTR) continue;
                int got = farm_event(P, tag, status);
                if (got == 1) return 0;
                if (got < 0 || !running) continue;
            } else if (r < 0) {
                /* no poll: wait for a local job below, the farm's lines wait in the pipe */
            }
        }
        if (!running) continue;
        int code = 0, st = 0;
        long pid;
        if (fbusy && P->farm) {
            do pid = dv_syscall(NR_wait4, -1, (long)&st, 1 /* WNOHANG */, 0, 0, 0); while (pid == -EINTR);
            if (pid == 0) continue;
            if (pid > 0) code = (st & 0x7f) == 0 ? (st >> 8) & 0xff : 128 + (st & 0x7f);
        } else {
            int c2 = 0;
            pid = wait_pid(-1, &c2);
            code = c2;
        }
        if (pid < 0) return (int)pid;
        struct pjob *j = 0;
        for (int i = 0; i < P->njobs && !j; i++) if (P->jobs[i].used && P->jobs[i].pid == pid) j = &P->jobs[i];
        if (!j) continue;                                       /* not ours */
        if (!code && j->next < j->ncmd) {                       /* the pass's next run */
            int rc = pj_launch(P, j);
            if (rc == 0) continue;
            code = rc;
        }
        *tag = j->tag;
        *status = code;
        pj_free(j);
        return 0;
    }
}

/* jobs > 1: parallel loops for the next dvm_build; farm: the program that spreads them over other machines, or 0 */
static void par_init(struct par *P, struct sbctx *c, int jobs, const char *farm)
{
    memset(P, 0, sizeof *P);
    P->c = c;
    int fs = farm && *farm ? farm_open(P, farm) : -1;
    if (farm && *farm && c->logfd >= 0) {
        if (fs > 0) out(c->logfd, "dvmake: farm %s takes %d jobs at once\n", farm, fs);
        else out(c->logfd, "dvmake: the farm %s did not start (%s): the jobs run here\n", farm, kstrerror(fs));
    }
    if (fs > 0) {
        P->fj = kzalloc(sizeof(struct fjob) * (size_t)fs);
        if (!P->fj) { P->farm = 0; dv_close(P->fin); dv_close(P->fout); fs = -1; }
        else P->nf = fs;
    }
    if (jobs < 2 && fs <= 0) return;
    if (jobs < 1) jobs = 1;
    if (jobs > 64) jobs = 64;
    P->p.ctx = P;
    P->p.slots = fs > 0 ? (jobs + fs > FARM_SLOTS ? FARM_SLOTS : jobs + fs) : jobs;
    P->p.start = par_start;
    P->p.wait = par_wait;
    P->njobs = jobs;
    P->jobs = kzalloc(sizeof(struct pjob) * (size_t)jobs);
    if (P->jobs) dvm_set_par(&P->p);
}

static void par_end(struct par *P)
{
    dvm_set_par(0);
    if (P->farm) {                      /* its stdin ends: it closes its sessions, says what went where, and ends */
        char ln[256];
        dv_close(P->fin);
        while (farm_line(P, ln, sizeof ln) >= 0) if (ln[0] == 'L' && ln[1] == ' ') h_log(P->c, ln + 2);
        dv_close(P->fout);
        P->farm = 0;
    }
    if (P->fpid > 0) {
        int code = 0;
        wait_pid(P->fpid, &code);
    }
    kmfree(P->fj);
    P->fj = 0;
    kmfree(P->jobs);
    P->jobs = 0;
}

/* ------------------------------------------------------ the dvmake host */
static void *h_alloc(void *ctx, unsigned long n) { (void)ctx; return kzalloc(n ? n : 1); }
static void h_release(void *ctx, void *p) { (void)ctx; kmfree(p); }
static int h_read_file(void *ctx, const char *path, char **data, unsigned long *len)
{
    void *v;
    size_t l;
    int rc = vfs_read_all(path, &v, &l, SB_FILE_MAX);
    const char *alt;
    if (rc && (alt = data_fallback(ctx, path))) rc = vfs_read_all(alt, &v, &l, SB_FILE_MAX);
    if (rc) { *data = 0; return rc; }
    *data = v;
    *len = l;
    return 0;
}
static int h_write_file(void *ctx, const char *path, const char *data, unsigned long len, int exec)
{
    (void)ctx;
    return write_file(path, data, len, exec ? 0755 : 0644);
}
static int h_stat(void *ctx, const char *path, long *mtime, unsigned long *size)
{
    struct vfs_stat st;
    const char *alt;
    if (vfs_stat(path, &st) && (!(alt = data_fallback(ctx, path)) || vfs_stat(alt, &st))) return 0;
    if (mtime) *mtime = (long)st.mtime;
    if (size) *size = st.size;
    return S_ISDIR(st.mode) ? 2 : 1;
}
static int h_list_dir(void *ctx, const char *dir, char **names)
{
    int e, n = 0;
    vfs_file *d = vfs_open(dir, O_RDONLY | O_DIRECTORY, 0, &e);
    const char *alt;
    if (!d && (alt = data_fallback(ctx, dir))) d = vfs_open(alt, O_RDONLY | O_DIRECTORY, 0, &e);
    *names = 0;
    if (!d) return e ? e : -ENOENT;
    size_t cap = 4096, used = 0;
    char *b = kzalloc(cap);
    struct vfs_dirent de;
    while (b && vfs_readdir(d, &de) == 1) {
        if (!strcmp(de.name, ".") || !strcmp(de.name, "..")) continue;
        size_t l = strlen(de.name) + 1;
        if (used + l + 1 > cap) {
            char *nb = krealloc(b, cap * 2);
            if (!nb) { kmfree(b); b = 0; break; }
            b = nb;
            cap *= 2;
        }
        memcpy(b + used, de.name, l);
        used += l;
        b[used] = 0;
        n++;
    }
    vfs_close(d);
    if (!b) return -ENOMEM;
    *names = b;
    return n;
}
static int h_mkdir_p(void *ctx, const char *path) { (void)ctx; return vfs_mkdir_p(path, 0755); }
static int h_remove(void *ctx, const char *path) { (void)ctx; return vfs_unlink(path); }
static int h_make_exec(void *ctx, const char *path) { (void)ctx; return (int)sc(NR_chmod, (long)path, 0755, 0); }
static int h_find_prog(void *ctx, const char *name, char *o, unsigned long cap) { (void)ctx; return find_prog(name, o, cap); }
static void h_log(void *ctx, const char *line)
{
    struct sbctx *c = ctx;
    if (c->logfd >= 0) out(c->logfd, "%s\n", line);
    if (c->serial) mark(KLOG_INFO, "%s", line);
    if (c->tty) out(1, "%s\n", line);
}
static long h_now_ms(void *ctx) { (void)ctx; return (long)sb_ms(); }
static int h_inflate(void *ctx, const void *in, unsigned long n, void **o, unsigned long *outlen, unsigned long max)
{
    (void)ctx;
    size_t ol = 0;
    int rc = inflate_zlib(in, n, o, &ol, max);
    *outlen = ol;
    return rc;
}
static int h_interrupted(void *ctx) { (void)ctx; return 0; }   /* Ctrl-C ends the program itself */
static void h_step_end(void *ctx, const char *name, int how, long ms, const char *why)
{
    struct sbctx *c = ctx;
    if (c->markers) {
        /* the packages step's marker names its count (collect() logs it) */
        if (how == 0 && !strcmp(name, "packages")) {}
        else if (how == 0) mark(KLOG_NOTICE, "selfbuild: step %s ok %ld ms", name, ms);
        else mark(KLOG_NOTICE, "selfbuild: step %s stand-in %ld ms: %s", name, ms, why ? why : "");
    }
    if (c->tty) {
        if (how == 0) out(1, "dvmake: step %s ok (%ld ms)\n", name, ms);
        else out(1, "dvmake: step %s done by stand-ins (%ld ms): %s\n", name, ms, why ? why : "");
    }
    if (c->logfd >= 0) out(c->logfd, "dvmake: step %s %s %ld ms%s%s\n", name, how ? "stand-in" : "ok", ms,
                           why ? ": " : "", why ? why : "");
}

static void host_init(struct dvm_host *h, struct sbctx *c)
{
    memset(h, 0, sizeof *h);
    h->ctx = c;
    h->alloc = h_alloc;
    h->release = h_release;
    h->read_file = h_read_file;
    h->write_file = h_write_file;
    h->stat = h_stat;
    h->list_dir = h_list_dir;
    h->mkdir_p = h_mkdir_p;
    h->remove = h_remove;
    h->make_exec = h_make_exec;
    h->find_prog = h_find_prog;
    h->run = h_run;
    h->log = h_log;
    h->now_ms = h_now_ms;
    h->inflate = h_inflate;
    h->interrupted = h_interrupted;
    h->step_end = h_step_end;
}

/* the last lines of the build log to the kernel log (a failure's context) */
static void log_tail(const char *path, int lines)
{
    void *data;
    size_t len;
    if (vfs_read_all(path, &data, &len, SB_FILE_MAX)) return;
    char *s = data;
    size_t i = len;
    int n = 0;
    while (i > 0 && n <= lines) { i--; if (s[i] == '\n') n++; }
    if (i) i++;
    for (char *l = s + i; l < s + len; ) {
        char *e = memchr(l, '\n', (size_t)(s + len - l));
        if (!e) e = s + len;
        *e = 0;
        if (*l) mark(KLOG_INFO, "build.log: %.200s", l);
        l = e + 1;
    }
    kmfree(data);
}

/* ------------------------------------------------- the self-build mode */
struct disk { int fd; uint64_t bytes; char name[32]; };

static int disk_read(struct disk *d, uint64_t off, void *buf, size_t n)
{
    size_t done = 0;
    while (done < n) {
        size_t k = n - done > (1u << 20) ? (1u << 20) : n - done;
        long r = dv_syscall(17 /* pread64 */, d->fd, (long)((uint8_t *)buf + done), (long)k, (long)(off + done), 0, 0);
        if (r <= 0) return r < 0 ? (int)r : -EIO;
        done += (size_t)r;
    }
    return 0;
}

static int disk_write(struct disk *d, uint64_t off, const void *buf, size_t n)
{
    size_t done = 0;
    while (done < n) {
        size_t k = n - done > (1u << 20) ? (1u << 20) : n - done;
        long r = dv_syscall(18 /* pwrite64 */, d->fd, (long)((const uint8_t *)buf + done), (long)k,
                            (long)(off + done), 0, 0);
        if (r <= 0) return r < 0 ? (int)r : -EIO;
        done += (size_t)r;
    }
    return 0;
}

/* the whole disks (/dev/sdX, /dev/hdX, no partitions) in name order */
static int whole_disk(const char *n)
{
    if (!((n[0] == 's' || n[0] == 'h') && n[1] == 'd' && n[2] >= 'a' && n[2] <= 'z')) return 0;
    for (const char *p = n + 2; *p; p++) if (*p < 'a' || *p > 'z') return 0;
    return 1;
}

/* a disk whose first sector starts with magic (8 bytes), or with magic 0 a
 * blank one of at least 64 MiB (OUT); not `not`.  The sector in sec. */
static int find_disk(const char *magic, const struct disk *not, uint8_t *sec, struct disk *o, int wr)
{
    char *names = 0;
    int n = h_list_dir(0, "/dev", &names);
    int found = 0;
    for (int pass = 0; pass < 2 && !found; pass++) {           /* sdX before hdX: AHCI holds SRC, OUT, PREV */
        for (char *nm = names; n > 0 && nm && *nm && !found; nm += strlen(nm) + 1) {
            if (!whole_disk(nm) || (nm[0] == 's') != (pass == 0)) continue;
            if (not && !strcmp(not->name, nm)) continue;
            char p[48];
            ksnprintf(p, sizeof p, "/dev/%s", nm);
            int fd = dv_open(p, (wr ? O_RDWR : O_RDONLY) | DV_O_CLOEXEC, 0);
            if (fd < 0) continue;
            struct disk d;
            memset(&d, 0, sizeof d);
            d.fd = fd;
            strlcpy(d.name, nm, sizeof d.name);
            d.bytes = (uint64_t)dv_syscall(8 /* lseek */, fd, 0, 2 /* SEEK_END */, 0, 0, 0);
            if ((int64_t)d.bytes < 0 || disk_read(&d, 0, sec, 512)) { dv_close(fd); continue; }
            if (magic) found = !memcmp(sec, magic, 8);
            else {
                int zero = 1;
                for (int k = 0; k < 512; k++) if (sec[k]) { zero = 0; break; }
                found = zero && d.bytes >= 131072ull * 512;
            }
            if (found) *o = d;
            else dv_close(fd);
        }
    }
    kmfree(names);
    return found;
}

/* read a SRC/PREV disk's tar (header in hdr) and check its SHA-256: the tar, or 0 */
static uint8_t *read_tar(struct disk *d, const uint8_t *hdr, uint64_t *np, char *why, size_t cap)
{
    uint64_t n = get_le64(hdr + 8);
    if (!n || d->bytes < 512 || n > d->bytes - 512 || n > SB_FILE_MAX) {
        ksnprintf(why, cap, "bad length %llu", (unsigned long long)n);
        return 0;
    }
    uint8_t *tar = kmalloc((size_t)((n + 511) / 512 * 512));
    if (!tar) { ksnprintf(why, cap, "out of memory"); return 0; }
    if (disk_read(d, 512, tar, (size_t)((n + 511) / 512 * 512))) {
        ksnprintf(why, cap, "reading it failed");
        kmfree(tar);
        return 0;
    }
    uint8_t got[32];
    dvm_sha256(tar, (unsigned long)n, got);
    if (memcmp(got, hdr + 16, 32)) {
        ksnprintf(why, cap, "its SHA-256 is wrong");
        kmfree(tar);
        return 0;
    }
    *np = n;
    return tar;
}

/* the PREV disk, whose header
 * (SRC's, magic DEVPRV01) is in hdr: the previous release's kobj.tar,
 * unpacked into SB_PREV.  0, or -errno with why: the build then goes on
 * without it (no core patch) */
static int read_prev(struct disk *prev, const uint8_t *hdr, char *why, size_t cap)
{
    uint64_t n = 0;
    uint8_t *tar = read_tar(prev, hdr, &n, why, cap);
    if (!tar) return -EINVAL;
    uint32_t files = 0;
    int rc = untar(tar, (size_t)n, SB_PREV, &files, why, cap);
    kmfree(tar);
    if (!rc) mark(KLOG_NOTICE, "selfbuild: PREV %llu bytes, %u files", (unsigned long long)n, files);
    return rc;
}

static struct { char step[64]; char why[200]; } sb_fail;

static void sb_failed(const char *step, const char *why)
{
    strlcpy(sb_fail.step, step, sizeof sb_fail.step);
    strlcpy(sb_fail.why, why, sizeof sb_fail.why);
    for (char *p = sb_fail.why; *p; p++) if (*p == '\n' || *p == '\r') *p = ' ';
}

/* the OUT disk: header at LBA 0, the tar from LBA 1 */
static int write_out(struct disk *o, const uint8_t *tar, size_t n, const uint8_t *sid, char *why, size_t wcap)
{
    uint8_t hdr[512];
    memset(hdr, 0, sizeof hdr);
    memcpy(hdr, "DEVOUT01", 8);
    put_le64(hdr + 8, n);
    dvm_sha256(tar, n, hdr + 16);
    memcpy(hdr + 48, sid, 64);
    uint64_t secs = (n + 511) / 512;
    if ((1 + secs) * 512 > o->bytes) {
        ksnprintf(why, wcap, "the outputs (%llu bytes) do not fit OUT", (unsigned long long)n);
        return -ENOSPC;
    }
    int rc = 0;
    if (n % 512) {
        /* the tar is a multiple of 512 (tw_end); a partial last sector is padded anyway */
        uint8_t last[512];
        size_t full = n / 512 * 512;
        memset(last, 0, sizeof last);
        memcpy(last, tar + full, n - full);
        rc = disk_write(o, 512, tar, full);
        if (!rc) rc = disk_write(o, 512 + full, last, 512);
    } else rc = disk_write(o, 512, tar, n);
    if (!rc) rc = disk_write(o, 0, hdr, 512);
    if (rc == -EPERM || rc == -EROFS) ksnprintf(why, wcap, "OUT is not writable");
    else if (rc) ksnprintf(why, wcap, "writing OUT: %s", kstrerror(rc));
    return rc;
}

/* add every file under root/rel (recursively) to the tar as prefix/... */
static void tar_tree(struct tarw *w, const char *root, const char *rel, const char *prefix, const char *suffix)
{
    char dir[VFS_PATH_MAX];
    ksnprintf(dir, sizeof dir, "%s/%s", root, rel);
    int e;
    vfs_file *d = vfs_open(dir, O_RDONLY | O_DIRECTORY, 0, &e);
    if (!d) return;
    struct vfs_dirent de;
    while (vfs_readdir(d, &de) == 1) {
        if (de.name[0] == '.') continue;
        size_t l = strlen(de.name), sl = strlen(suffix);
        if (l <= sl || strcmp(de.name + l - sl, suffix)) continue;
        char p[VFS_PATH_MAX], name[VFS_PATH_MAX];
        void *data;
        size_t len;
        ksnprintf(p, sizeof p, "%s/%s", dir, de.name);
        if (*prefix) ksnprintf(name, sizeof name, "%s/%s/%s", prefix, rel, de.name);
        else ksnprintf(name, sizeof name, "%s/%s", rel, de.name);
        if (vfs_read_all(p, &data, &len, SB_FILE_MAX) == 0) { tw_add(w, name, data, len, 0644); kmfree(data); }
    }
    vfs_close(d);
}

/* the running kernel's build id (uname's version field) */
static const char *build_id(void)
{
    static char u[6 * 65];
    if (!u[0] && sc(NR_uname, (long)u, 0, 0) < 0) return "unknown";
    return u[3 * 65] ? u + 3 * 65 : "unknown";
}

/* outputs.txt, toolchain.txt, the outputs and the log into a tar */
static int collect(struct tarw *w, const char *root, const struct dvm_result *r, const char *log, char *why, size_t wcap)
{
    /* one outputs.txt line per output (under 700 bytes each; a port's
     * standard library has hundreds), then toolchain.txt in the same buffer */
    size_t cap = 16384 + (size_t)r->noutputs * 768;
    char *list = kzalloc(cap), line[768];
    size_t ll = 0;
    if (!list) return -ENOMEM;
    for (int i = 0; i < r->noutputs; i++) {
        char p[VFS_PATH_MAX], sha[72];
        uint64_t size;
        void *data;
        size_t len;
        ksnprintf(p, sizeof p, "%s/%s", root, r->out_repo[i]);
        if (sha_file(p, sha, &size) || vfs_read_all(p, &data, &len, SB_FILE_MAX)) {
            ksnprintf(why, wcap, "the output %s is missing", r->out_repo[i]);
            kmfree(list);
            return -ENOENT;
        }
        struct vfs_stat st;
        uint32_t mode = vfs_stat(p, &st) == 0 && (st.mode & 0111) ? 0755 : 0644;
        tw_add(w, r->out_repo[i], data, len, mode);
        kmfree(data);
        int k = ksnprintf(line, sizeof line, "%s %llu %s %s\n", r->out_repo[i], (unsigned long long)size, sha,
                          r->out_disk[i]);
        if (k > 0 && (size_t)k < sizeof line && ll + (size_t)k < cap) { memcpy(list + ll, line, (size_t)k); ll += (size_t)k; }
    }
    tw_add(w, "selfbuild/outputs.txt", list, ll, 0644);
    /* toolchain.txt: the builder and the tools that ran */
    ll = (size_t)ksnprintf(list, 16384, "builder %s\n", build_id());
    const char *names[3] = { "cc", "as", "ld" };
    const char *paths[3] = { r->cc, r->as, r->ld };
    for (int i = 0; i < 3; i++) {
        char sha[72];
        uint64_t size;
        if (paths[i][0] && paths[i][0] == '/' && sha_file(paths[i], sha, &size) == 0)
            ll += (size_t)ksnprintf(list + ll, 16384 - ll, "%s %s %s %llu\n", names[i], sha, paths[i],
                                    (unsigned long long)size);
        else if (paths[i][0])
            ll += (size_t)ksnprintf(list + ll, 16384 - ll, "%s - %s (native)\n", names[i], paths[i]);
        else
            ll += (size_t)ksnprintf(list + ll, 16384 - ll, "%s - missing\n", names[i]);
    }
    for (int i = 0; i < r->noutputs; i++)
        if (r->out_how[i] != 'b')
            ll += (size_t)ksnprintf(list + ll, 16384 - ll, "output %s %s\n", r->out_repo[i],
                                    r->out_how[i] == 's' ? "stand-in (not built by the OS)" :
                                    "carried from the builder (no in-OS tool makes it)");
    ll += (size_t)ksnprintf(list + ll, 16384 - ll, "steps-by-stand-ins %d\nruns %d failed %d\n", r->standins,
                            r->runs, r->run_failures);
    tw_add(w, "selfbuild/toolchain.txt", list, ll, 0644);
    kmfree(list);
    /* the compiler's objects as the OS made them (for the PC's cross-check) */
    tar_tree(w, root, "build/gen1", "selfbuild/obj", ".o");
    tar_tree(w, root, "build/gen2", "selfbuild/obj", ".o");
    /* the package manifests (build.dv's step packages) */
    char pp[VFS_PATH_MAX];
    void *pl;
    size_t pn;
    ksnprintf(pp, sizeof pp, "%s/selfbuild/packages.txt", root);
    if (vfs_read_all(pp, &pl, &pn, SB_FILE_MAX) == 0) {
        int np = 0;
        for (size_t i = 0; i < pn; i++) if (((char *)pl)[i] == '\n') np++;
        tw_add(w, "selfbuild/packages.txt", pl, pn, 0644);
        kmfree(pl);
        tar_tree(w, root, "selfbuild/pkg", "", ".json");
        mark(KLOG_NOTICE, "selfbuild: step packages ok %d packages", np);
    }
    void *data;
    size_t len;
    if (vfs_read_all(log, &data, &len, SB_FILE_MAX) == 0) { tw_add(w, "selfbuild/build.log", data, len, 0644); kmfree(data); }
    tw_end(w);
    return w->oom ? -ENOMEM : 0;
}

/* a program on the OS disk is read from the disk at every start (~0.6 s for
 * cc); a copy in memory (/tmp) starts at once */
static void fast_tools(void)
{
    static const char *const tools[] = { "cc", "as", "ld", "ar", "dvtar", 0 };
    vfs_mkdir_p(SB_DIR "/bin", 0755);
    for (int i = 0; tools[i]; i++) {
        char from[64], to[64];
        void *data = 0;
        size_t len = 0;
        ksnprintf(from, sizeof from, "/usr/bin/%s", tools[i]);
        ksnprintf(to, sizeof to, SB_DIR "/bin/%s", tools[i]);
        if (vfs_read_all(from, &data, &len, SB_FILE_MAX) == 0) {
            if (write_file(to, data, len, 0755)) vfs_unlink(to);
            kmfree(data);
        }
    }
}

static int selfbuild_main(int jobs, int standin)
{
    uint64_t t0 = sb_ms();
    uint8_t *sec = kmalloc(512), *tar = 0;
    uint8_t sid[64];
    char why[256];
    struct dvm_result *res = kzalloc(sizeof *res);
    struct tarw w;
    struct disk src, odisk, prev;
    int have_out = 0, rc = -1;
    memset(&w, 0, sizeof w);
    memset(sid, 0, sizeof sid);
    memset(&src, 0, sizeof src);
    why[0] = 0;
    if (jobs < 1) jobs = 1;
    if (!sec || !res) { sb_failed("start", "out of memory"); goto done; }
    if (!find_disk("DEVSRC01", 0, sec, &src, 0)) { sb_failed("start", "no SRC disk (DEVSRC01)"); goto done; }
    memcpy(sid, sec + 48, 64);
    uint64_t n = 0;
    {
        uint8_t hdr[512];
        memcpy(hdr, sec, 512);
        uint64_t want = get_le64(hdr + 8);
        if (!want || src.bytes < 512 || want > src.bytes - 512 || want > SB_FILE_MAX) {
            sb_failed("start", "bad SRC length");
            goto done;
        }
        if (!find_disk(0, &src, sec, &odisk, 1)) { sb_failed("start", "no OUT disk (a blank QEMU disk)"); goto done; }
        have_out = 1;
        tar = read_tar(&src, hdr, &n, why, sizeof why);
        if (!tar) {
            sb_failed("start", !strcmp(why, "its SHA-256 is wrong") ? "the source's SHA-256 is wrong" :
                               !strcmp(why, "out of memory") ? "out of memory for the source" : "reading SRC failed");
            goto done;
        }
    }
    char ghex[72];
    {
        uint8_t got[32];
        dvm_sha256(tar, (unsigned long)n, got);
        hex(got, 32, ghex);
    }
    mark(KLOG_NOTICE, "selfbuild: start src %.12s %llu jobs %d", ghex, (unsigned long long)n, jobs);
    if (standin) mark(KLOG_NOTICE, "selfbuild: stand-in mode (tests): steps without their tools take %s", STANDIN_DIR);
    /* unpack */
    uint64_t ts = sb_ms();
    uint32_t files = 0;
    if (untar(tar, (size_t)n, SB_ROOT, &files, why, sizeof why)) { sb_failed("unpack", why); goto done; }
    kmfree(tar);
    tar = 0;
    mark(KLOG_NOTICE, "selfbuild: step unpack ok %llu ms", (unsigned long long)(sb_ms() - ts));
    mark(KLOG_INFO, "selfbuild: %u files in %s", files, SB_ROOT);
    fast_tools();
    /* the previous release's core objects, for the core patch */
    char prev_var[sizeof SB_PREV + 8];
    strlcpy(prev_var, "PREV=-", sizeof prev_var);
    if (find_disk("DEVPRV01", &src, sec, &prev, 0)) {
        if (read_prev(&prev, sec, why, sizeof why) == 0) strlcpy(prev_var, "PREV=" SB_PREV, sizeof prev_var);
        else mark(KLOG_NOTICE, "selfbuild: PREV disk unusable (%s): no core patch", why);
        why[0] = 0;
        dv_close(prev.fd);
    }
    /* build */
    struct sbctx scx;
    memset(&scx, 0, sizeof scx);
    scx.logfd = dv_open(SB_LOG, O_WRONLY | O_CREAT | O_TRUNC | DV_O_CLOEXEC, 0644);
    scx.serial = 1;
    scx.markers = 1;
    if (scx.logfd >= 0)
        out(scx.logfd, "selfbuild: builder %s, source %.12s (%llu bytes), jobs %d (a ring-3 dvmake, pkg-build), "
            "stand-ins %s\n", build_id(), ghex, (unsigned long long)n, jobs, standin ? "on" : "off");
    struct dvm_host h;
    host_init(&h, &scx);
    struct dvm_opts o;
    memset(&o, 0, sizeof o);
    o.root = SB_ROOT;
    o.file = "build.dv";
    o.standin = standin;
    char v1[32], v2[64];
    ksnprintf(v1, sizeof v1, "JOBS=%d", jobs);
    ksnprintf(v2, sizeof v2, "STANDIN=%s", STANDIN_DIR);
    o.vars[o.nvars++] = v1;
    o.vars[o.nvars++] = v2;
    o.vars[o.nvars++] = "SELFBUILD=1";
    o.vars[o.nvars++] = prev_var;
    struct par P;
    par_init(&P, &scx, jobs, 0);
    rc = dvm_build(&h, &o, res);
    par_end(&P);
    if (rc) {
        log_tail(SB_LOG, 20);
        sb_failed(res->failed_step[0] ? res->failed_step : "build", res->reason);
    } else {
        /* the core-patch step's result, as the marker */
        char rp[VFS_PATH_MAX];
        void *pd;
        size_t pl;
        ksnprintf(rp, sizeof rp, "%s/%s", SB_ROOT, SB_PATCH_RESULT);
        if (vfs_read_all(rp, &pd, &pl, 4096) == 0) {
            const char *e = memchr(pd, '\n', pl);
            mark(KLOG_NOTICE, "selfbuild: %.*s", (int)(e ? (size_t)(e - (const char *)pd) : pl), (const char *)pd);
            kmfree(pd);
        }
    }
    /* OUT: the outputs (or just the log of a failure) */
    ts = sb_ms();
    if (!rc && collect(&w, SB_ROOT, res, SB_LOG, why, sizeof why)) { sb_failed("out", why); rc = -1; }
    if (rc) {
        void *data;
        size_t len;
        kmfree(w.b);
        memset(&w, 0, sizeof w);
        if (vfs_read_all(SB_LOG, &data, &len, SB_FILE_MAX) == 0) { tw_add(&w, "selfbuild/build.log", data, len, 0644); kmfree(data); }
        tw_end(&w);
    }
    if (scx.logfd >= 0) dv_close(scx.logfd);
    if (w.oom || !w.b) { if (!rc) sb_failed("out", "out of memory"); rc = -1; goto done; }
    if (write_out(&odisk, w.b, w.n, sid, why, sizeof why)) { if (!rc) sb_failed("out", why); rc = -1; goto done; }
    if (!rc) {
        uint8_t oh[32];
        char ohex[72];
        dvm_sha256(w.b, w.n, oh);
        hex(oh, 32, ohex);
        mark(KLOG_NOTICE, "selfbuild: step out ok %llu ms", (unsigned long long)(sb_ms() - ts));
        mark(KLOG_NOTICE, "selfbuild: %d outputs, %d steps by stand-ins, %d programs run",
             res->noutputs, res->standins, res->runs);
        mark(KLOG_NOTICE, "selfbuild: done out %.12s %llu in %llu s", ohex, (unsigned long long)w.n,
             (unsigned long long)((sb_ms() - t0) / 1000));
    }
done:
    if (sb_fail.step[0]) mark(KLOG_ERR, "selfbuild: FAILED %s: %s", sb_fail.step, sb_fail.why);
    if (have_out) dv_close(odisk.fd);
    if (src.name[0]) dv_close(src.fd);
    kmfree(w.b);
    kmfree(tar);
    kmfree(sec);
    kmfree(res);
    sc(NR_sync, 0, 0, 0);
    return rc ? EXIT_REPORTED : 0;      /* the kernel powers off (kernel/addons/update/buildhook.c) */
}

/* --------------------------------------------- dvmake / devios-rebuild */
static int ensure_src(const char *dir, int quiet)
{
    char tarp[VFS_PATH_MAX], stamp[VFS_PATH_MAX], bf[VFS_PATH_MAX], why[200];
    struct vfs_stat st;
    ksnprintf(tarp, sizeof tarp, "%s/devios.tar", dir);
    ksnprintf(stamp, sizeof stamp, "%s/.devios-tar.sha256", dir);
    ksnprintf(bf, sizeof bf, "%s/build.dv", dir);
    if (vfs_stat(tarp, &st) && NAMES_MOVED)                  /* a tar an older feed shipped */
        ksnprintf(tarp, sizeof tarp, "%s/%s", dir, strrchr(OLD_SRC_TAR, '/') + 1);
    if (vfs_stat(tarp, &st) == 0) {
        char sha[72];
        void *old = 0;
        size_t ol = 0;
        int fresh = vfs_stat(bf, &st) == 0 && sha_file(tarp, sha, 0) == 0 &&
                    vfs_read_all(stamp, &old, &ol, 256) == 0 && ol >= 64 && !memcmp(old, sha, 64);
        kmfree(old);
        if (!fresh) {
            if (!quiet) out(1, "devios-rebuild: unpacking %s\n", tarp);
            if (unpack_src(tarp, dir, why, sizeof why)) { out(2, "devios-rebuild: %s\n", why); return -1; }
        }
    }
    if (vfs_stat(bf, &st)) { out(2, "devios-rebuild: no build file %s (and no devios.tar to unpack)\n", bf); return -1; }
    return 0;
}

static int copy_to(const char *from, const char *to, uint32_t mode)
{
    void *data;
    size_t len;
    int rc = vfs_read_all(from, &data, &len, SB_FILE_MAX);
    if (rc) return rc;
    mkparent(to);
    rc = write_file(to, data, len, mode);
    kmfree(data);
    return rc;
}

/* run a kernel command (/bin/NAME) and wait: its exit status, or < 0 */
static int run_cmd(char **argv)
{
    int pid = spawn(0, argv, -1);
    if (pid < 0) return pid;
    int code = 0, w = wait_pid(pid, &code);
    return w < 0 ? w : code;
}

/* --install: the new boot code on the drive this system started from, the
 * outputs into their places, a new build id */
static int rebuild_install(const char *dir, const struct dvm_result *r)
{
    char p1[VFS_PATH_MAX], p2[VFS_PATH_MAX], p3[VFS_PATH_MAX];
    void *ker = 0;
    size_t lk;
    struct vfs_stat st;
    int rc;
    ksnprintf(p1, sizeof p1, "%s/boot.bin", dir);
    ksnprintf(p2, sizeof p2, "%s/anim-disk.bin", dir);
    ksnprintf(p3, sizeof p3, "%s/kernel/kernel.bin", dir);
    if (vfs_stat(p1, &st) || vfs_stat(p2, &st) || (rc = vfs_read_all(p3, &ker, &lk, 15u << 20))) {
        out(2, "devios-rebuild: the build has no boot.bin, anim-disk.bin and kernel/kernel.bin\n");
        rc = -ENOENT;
        goto done;
    }
    /* the files first (the updater's rule: /boot mirrors the boot area) */
    if ((rc = copy_to(p1, "/boot/mbr.bin", 0644)) || (rc = copy_to(p2, "/boot/stage2-disk.bin", 0644)) ||
        (rc = copy_to(p3, "/boot/kernel.bin", 0644))) {
        out(2, "devios-rebuild: writing /boot: %s\n", kstrerror(rc));
        goto done;
    }
    for (int i = 0; i < r->noutputs; i++) {
        if (r->out_disk[i][0] != '/') continue;
        char from[VFS_PATH_MAX];
        ksnprintf(from, sizeof from, "%s/%s", dir, r->out_repo[i]);
        uint32_t mode = !strncmp(r->out_disk[i], "/usr/bin/", 9) ? 0755 : 0644;
        if ((rc = copy_to(from, r->out_disk[i], mode))) {
            out(2, "devios-rebuild: installing %s: %s\n", r->out_disk[i], kstrerror(rc));
            goto done;
        }
        out(1, "devios-rebuild: installed %s\n", r->out_disk[i]);
    }
    /* the boot area: `bootinstall` (user/sys) */
    {
        char *av[5] = { "/usr/bin/bootinstall", p1, p2, p3, 0 };
        int st2 = run_cmd(av);
        if (st2) {
            out(2, "devios-rebuild: the boot code: bootinstall %s %d\n", st2 < 0 ? "did not start:" : "exited with", st2);
            rc = -EIO;
            goto done;
        }
    }
    {
        uint8_t d[32];
        char hx[72], rel[96];
        dvm_sha256(ker, lk, d);
        hex(d, 32, hx);
        int n = ksnprintf(rel, sizeof rel, "build=rebuilt-%.12s\n", hx);
        vfs_write_all("/etc/devios-release", rel, (size_t)n);
        mark(KLOG_NOTICE, "devios-rebuild: installed build rebuilt-%.12s (kernel %u bytes)", hx, (unsigned)lk);
        out(1, "devios-rebuild: installed build rebuilt-%.12s; it starts at the next restart\n", hx);
    }
    sc(NR_sync, 0, 0, 0);
    rc = 0;
done:
    kmfree(ker);
    return rc;
}

static void restart(void)
{
    char *av[2] = { "/bin/reboot", 0 };
    sc(NR_sync, 0, 0, 0);
    int rc = run_cmd(av);                   /* the shutdown sound, then the restart */
    if (rc) out(2, "devios-rebuild: reboot %s %d\n", rc < 0 ? "did not start:" : "exited with", rc);
}

static int isatty0(void)
{
    uint8_t t[64];
    return sc(NR_ioctl, 0, 0x5401 /* TCGETS */, (long)t) == 0;
}

static const char dvmake_usage[] =
    "Usage: dvmake [-C DIR] [-f FILE] [--standin] [-n] [-j N] [--only STEP] [NAME=VALUE]...\n"
    "Runs a build file (build.dv) the way the OS builds itself.\n"
    "  -C DIR      the source tree (default: the current directory)\n"
    "  -f FILE     the build file (default: build.dv)\n"
    "  --standin   steps without their tools take prebuilt stand-ins (/usr/lib/selfbuild/standin)\n"
    "  -n          print the commands, run nothing\n"
    "  -j N        up to N programs at once (the compile loops)\n"
    "  --farm PROG the compile loops' jobs go to PROG, which spreads them over other machines\n"
    "  --only STEP run that step alone\n";

static const char rebuild_usage[] =
    "Usage: devios-rebuild [--install] [--restart] [--standin] [--src DIR] [-n] [-j N] [--only STEP] [NAME=VALUE]...\n"
    "Builds DeviOS from its own source (/usr/src; unpacked from /usr/src/devios.tar when needed).\n"
    "  --install   write the new build to this installed drive (boot code, /boot, the tools)\n"
    "  --restart   then restart into it without asking\n"
    "  --standin   steps without their tools take prebuilt stand-ins (/usr/lib/selfbuild/standin)\n"
    "  --src DIR   another source tree\n";

static int build_main(int argc, char **argv, int rebuild)
{
    char root[VFS_PATH_MAX], logp[VFS_PATH_MAX];
    const char *dir = rebuild ? "/usr/src" : ".", *file = "build.dv";
    int install = 0, rst = 0, serial = 0, boot_test = 0, jobs = 1;
    const char *farm = 0;
    struct dvm_opts o;
    memset(&o, 0, sizeof o);
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--standin")) o.standin = 1;
        else if (!strcmp(a, "-n")) o.dry_run = 1;
        else if (!strcmp(a, "--install") && rebuild) install = 1;
        else if (!strcmp(a, "--restart") && rebuild) rst = 1;
        else if (!strcmp(a, "--boot-test") && rebuild) boot_test = serial = 1;
        else if (!strcmp(a, "--serial")) serial = 1;
        else if ((!strcmp(a, "-C") || !strcmp(a, "--src")) && i + 1 < argc) dir = argv[++i];
        else if (!strcmp(a, "-f") && i + 1 < argc && !rebuild) file = argv[++i];
        else if (!strcmp(a, "--only") && i + 1 < argc) o.only = argv[++i];
        else if (!strcmp(a, "-j") && i + 1 < argc) jobs = (int)kstrtol(argv[++i], 0, 10);
        else if (!strcmp(a, "--farm") && i + 1 < argc) farm = argv[++i];
        else if (strchr(a, '=') && a[0] != '-' && o.nvars < DVM_MAX_VARS) o.vars[o.nvars++] = a;
        else { out(2, "%s", rebuild ? rebuild_usage : dvmake_usage); return 2; }
    }
    if (boot_test) {
        /* the test hook runs once: the restart into its result does not build again */
        void *rel = 0;
        size_t rl = 0;
        int done = vfs_read_all("/etc/devios-release", &rel, &rl, 256) == 0 && rl >= 14 &&
                   !memcmp(rel, "build=rebuilt-", 14);
        kmfree(rel);
        if (done) {
            mark(KLOG_NOTICE, "devios-rebuild: this is a rebuilt system; the test run is not repeated");
            return 0;
        }
        mark(KLOG_NOTICE, "devios-rebuild: test run from the fw_cfg command line%s", o.standin ? " (stand-ins on)" : "");
    }
    if (vfs_realpath(dir, root, sizeof root)) { out(2, "%s: bad directory %s\n", argv[0], dir); return 2; }
    size_t rl = strlen(root);
    while (rl > 1 && root[rl - 1] == '/') root[--rl] = 0;
    if (rebuild && ensure_src(root, 0)) {
        if (serial) mark(KLOG_ERR, "devios-rebuild: FAILED unpack: no source in %s", root);
        return 1;
    }
    ksnprintf(logp, sizeof logp, "%s/build.log", root);
    struct sbctx scx;
    memset(&scx, 0, sizeof scx);
    scx.logfd = dv_open(logp, O_WRONLY | O_CREAT | O_TRUNC | DV_O_CLOEXEC, 0644);
    scx.tty = !serial;
    scx.serial = serial;
    if (rebuild) {
        struct vfs_stat dst;
        ksnprintf(scx.datadir, sizeof scx.datadir, "%s/data/", root);
        if (vfs_stat(scx.datadir, &dst) != 0) {     /* no data/ in the source: the installed files */
            scx.datalen = strlen(scx.datadir);
            out(scx.logfd >= 0 ? scx.logfd : 2, "devios-rebuild: %s has no data/: the installed files stand in for it\n", root);
        }
    }
    struct dvm_host h;
    host_init(&h, &scx);
    o.root = root;
    o.file = file;
    struct dvm_result *res = kzalloc(sizeof *res);
    if (!res) return 1;
    uint64_t t0 = sb_ms();
    const char *me = rebuild ? "devios-rebuild" : "dvmake";
    out(1, "%s: building %s (log: %s)%s\n", me, root, logp, o.standin ? ", stand-ins on" : "");
    struct par P;
    par_init(&P, &scx, jobs, farm);
    int rc = dvm_build(&h, &o, res);
    par_end(&P);
    if (scx.logfd >= 0) dv_close(scx.logfd);
    if (rc) {
        out(2, "%s: FAILED %s: %s (see %s)\n", me, res->failed_step, res->reason, logp);
        if (serial) mark(KLOG_ERR, "%s: FAILED %s: %s", me, res->failed_step, res->reason);
        kmfree(res);
        return 1;
    }
    out(1, "%s: built in %llu s: %d outputs, %d steps by stand-ins, %d programs run\n", me,
        (unsigned long long)((sb_ms() - t0) / 1000), res->noutputs, res->standins, res->runs);
    if (serial)
        mark(KLOG_NOTICE, "%s: built in %llu s: %d outputs, %d steps by stand-ins, %d programs run", me,
             (unsigned long long)((sb_ms() - t0) / 1000), res->noutputs, res->standins, res->runs);
    for (int i = 0; i < res->noutputs; i++)
        out(1, "  %-28s %s%s\n", res->out_repo[i], res->out_disk[i],
            res->out_how[i] == 's' ? "  (stand-in)" : res->out_how[i] == 'c' ? "  (carried)" : "");
    if (install) {
        if (rebuild_install(root, res)) {
            if (serial) mark(KLOG_ERR, "devios-rebuild: FAILED install (see the messages above)");
            kmfree(res);
            return 1;
        }
        if (rst) {
            out(1, "devios-rebuild: restarting\n");
            mark(KLOG_NOTICE, "devios-rebuild: restarting into the new build");
            restart();
        } else if (isatty0()) {
            char ans[8];
            out(1, "Restart now to start the new build? [y/N] ");
            long n = dv_read(0, ans, sizeof ans);
            if (n > 0 && (ans[0] == 'y' || ans[0] == 'Y')) restart();
        } else out(1, "devios-rebuild: restart to start it\n");
    }
    kmfree(res);
    return 0;
}

int main(int argc, char **argv)
{
    const char *me = argc > 0 && argv[0] ? argv[0] : "dvmake";
    const char *b = strrchr(me, '/');
    b = b ? b + 1 : me;
    if (argc > 1 && !strcmp(argv[1], "--selfbuild")) {
        int jobs = 1, standin = 0;
        for (int i = 2; i < argc; i++) {
            if (!strcmp(argv[i], "--jobs") && i + 1 < argc) jobs = (int)kstrtol(argv[++i], 0, 10);
            else if (!strcmp(argv[i], "--standin")) standin = 1;
        }
        return selfbuild_main(jobs, standin);
    }
    if (argc > 1 && !strcmp(argv[1], "--rebuild")) {      /* dvmake --rebuild ... = devios-rebuild ... */
        argv[1] = argv[0];
        return build_main(argc - 1, argv + 1, 1);
    }
    return build_main(argc, argv, !strcmp(b, NOW_REBUILD_CMD) || !strcmp(b, OLD_REBUILD_CMD));
}
