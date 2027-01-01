/* fextract.c -- Files' "Extract here" (files-extract): runs on Files' extract thread.  The archive is unpacked
 * by Alpine's programs (package pkg-unix-tools): GNU tar for .tar and its compressed forms (tar runs gzip, xz, bzip2 or
 * zstd itself), unzip for .zip, and gzip, xz, bzip2 or zstd alone for a single compressed file.  Each runs as a child
 * process: its own session (no terminal to ask on), stdin /dev/null, stderr (and an archive tool's stdout) into a pipe
 * whose first error line Files shows, and an environment of its own (PATH and LC_ALL only: TAR_OPTIONS, UNZIP, GZIP or
 * XZ_OPT of Files' own environment cannot change what they do).
 *
 * Where it goes (as GNOME does it): into a new hidden folder beside the archive (".extracting-PID-N", the tool writes into
 * its folder "x").  One item in it: that item moves up beside the archive.  More: the folder "x" moves up named after the
 * archive (its name without ".zip", ".tar.gz" ...).  A single compressed file becomes the file without its ending.  A
 * name that is taken becomes "NAME (2).ext", "NAME (3).ext" ... (tracker.c's copy_name for a move): nothing is
 * overwritten.  The hidden folder is removed afterwards, also after a failure (links in it are never followed).
 *
 * Safe options: tar --no-same-owner --no-same-permissions (the files get the user's umask, never an archive's setuid bits)
 * refuses members with ".." and strips a leading "/"; unzip strips "../" and "/" itself; unzip -n never asks about a
 * name it meets twice.  So nothing of the archive lands outside the hidden folder, and moving up uses rename, which takes
 * a link as the link.  Only system calls. */
#include "fextract.h"
#include "dvsys.h"
#ifdef FX_HOST
#include <errno.h>
#include <string.h>
#else
#include "klib.h"
#include "vfs.h"
#endif

#define NR_stat          4
#define NR_lstat         6
#define NR_rt_sigaction  13
#define NR_rt_sigprocmask 14
#define NR_dup2          33
#define NR_fork          57
#define NR_execve        59
#define NR_wait4         61
#define NR_rmdir         84
#define NR_symlink       88
#define NR_setsid        112
#define NR_getdents64    217
#define NR_close_range   436

#define X_O_RDONLY    0
#define X_O_WRONLY    01
#define X_O_CREAT     0100
#define X_O_EXCL      0200
#define X_O_DIRECTORY 0200000
#define X_O_NOFOLLOW  0400000
#define X_O_CLOEXEC   02000000
#define X_F_DUPFD     0
#define X_ISDIR(m)    (((m) & 0170000) == 0040000)
#define X_ISREG(m)    (((m) & 0170000) == 0100000)

static char *const fx_env[] = { "PATH=/usr/bin:/bin", "LC_ALL=C", 0 };

/* ------------------------------------------------------------------ names */
static const struct { const char *end; int kind; } endings[] = {
    { ".tar.gz", FX_TGZ }, { ".tar.xz", FX_TXZ }, { ".tar.bz2", FX_TBZ }, { ".tar.zst", FX_TZST },
    { ".tgz", FX_TGZ }, { ".txz", FX_TXZ }, { ".tbz2", FX_TBZ }, { ".tbz", FX_TBZ }, { ".tzst", FX_TZST },
    { ".tar", FX_TAR }, { ".zip", FX_ZIP }, { ".gz", FX_GZ }, { ".xz", FX_XZ }, { ".bz2", FX_BZ2 }, { ".zst", FX_ZST },
    { ".7z", FX_NOTOOL }, { ".rar", FX_NOTOOL },
};

int fx_kind(const char *name, int *ext)
{
    size_t n = strlen(name);
    for (size_t i = 0; i < sizeof endings / sizeof endings[0]; i++) {
        size_t k = strlen(endings[i].end), s = n - k, j = 0;
        if (n <= k) continue;                               /* the name must keep something: ".gz" alone is no archive */
        for (; j < k; j++) {
            char c = name[s + j];
            if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
            if (c != endings[i].end[j]) break;
        }
        if (j < k) continue;
        if ((s == 1 && name[0] == '.') || (s == 2 && name[0] == '.' && name[1] == '.')) return FX_NONE;   /* "..gz" */
        if (ext) *ext = (int)k;
        return endings[i].kind;
    }
    return FX_NONE;
}

void fx_tools(int kind, const char **prog, const char **helper)
{
    static const char *const p[] = { 0, "unzip", "tar", "tar", "tar", "tar", "tar", "gzip", "xz", "bzip2", "zstd", 0 };
    static const char *const h[] = { 0, 0, 0, "gzip", "xz", "bzip2", "zstd", 0, 0, 0, 0, 0 };
    *prog = kind >= 0 && kind <= FX_NOTOOL ? p[kind] : 0;
    if (helper) *helper = kind >= 0 && kind <= FX_NOTOOL ? h[kind] : 0;
}

static int join(char *out, size_t cap, const char *a, const char *b)
{
    size_t x = strlen(a), y = strlen(b);
    if (x + 1 + y + 1 > cap) return -ENAMETOOLONG;
    memcpy(out, a, x);
    if (!x || out[x - 1] != '/') out[x++] = '/';
    memcpy(out + x, b, y + 1);
    return 0;
}

static int lmode(const char *p, uint32_t *mode, int follow)
{
    uint64_t sb[18];                                        /* Linux x86-64 struct stat: st_mode at byte 24 */
    long r = dv_syscall(follow ? NR_stat : NR_lstat, (long)p, (long)sb, 0, 0, 0, 0);
    if (r < 0) return (int)r;
    *mode = (uint32_t)sb[3];
    return 0;
}

int fx_find(const char *prog, char *out, size_t cap)
{
    static const char *const dirs[] = { "/usr/bin", "/bin" };
    uint32_t m;
    for (int i = 0; prog && i < 2; i++)
        if (!join(out, cap, dirs[i], prog) && !lmode(out, &m, 1) && X_ISREG(m) && (m & 0111)) return 0;
    return -ENOENT;
}

const char *fx_missing(int kind)
{
    const char *p, *h;
    char b[FX_PATH];
    fx_tools(kind, &p, &h);
    if (!p) return 0;
    if (fx_find(p, b, sizeof b)) return p;
    if (h && fx_find(h, b, sizeof b)) return h;
    return 0;
}

static size_t put_num(char *b, unsigned v)
{
    char t[12];
    size_t n = 0, k = 0;
    do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (n) b[k++] = t[--n];
    b[k] = 0;
    return k;
}

int fx_free_name(const char *dir, const char *name, int is_dir, char *out, size_t cap)
{
    uint32_t m;
    if (join(out, cap, dir, name)) return -ENAMETOOLONG;
    if (lmode(out, &m, 0) == -ENOENT) return 0;
    const char *dot = is_dir ? 0 : strrchr(name, '.');
    if (dot == name) dot = 0;                               /* ".profile" */
    size_t bl = dot ? (size_t)(dot - name) : strlen(name), xl = dot ? strlen(dot) : 0;
    for (unsigned k = 2; k < 1000; k++) {
        char suf[16], nm[FX_NAME + 1];
        suf[0] = ' ';
        suf[1] = '(';
        size_t sl = 2 + put_num(suf + 2, k);
        suf[sl++] = ')';
        suf[sl] = 0;
        if (sl + xl + 1 > FX_NAME) return -ENAMETOOLONG;
        size_t room = FX_NAME - sl - xl, b = bl < room ? bl : room;
        memcpy(nm, name, b);
        memcpy(nm + b, suf, sl);
        if (dot) memcpy(nm + b + sl, dot, xl);
        nm[b + sl + xl] = 0;
        if (join(out, cap, dir, nm)) return -ENAMETOOLONG;
        if (lmode(out, &m, 0) == -ENOENT) return 0;
    }
    return -EEXIST;
}

/* ------------------------------------------------------------------ removing what it made */
/* p (a buffer of FX_PATH) holds the path, len its length; a folder is read a batch at a time and opened again after each
 * (what was removed is gone, so every batch is new) */
static int rm_tree(char *p, size_t len, int depth)
{
    uint32_t m;
    int e = lmode(p, &m, 0);
    if (e) return e == -ENOENT ? 0 : e;
    if (!X_ISDIR(m)) return dv_unlink(p);
    if (depth > 128) return -ELOOP;
    for (;;) {
        char b[512];
        int fd = dv_open(p, X_O_RDONLY | X_O_DIRECTORY | X_O_NOFOLLOW | X_O_CLOEXEC, 0);
        if (fd < 0) return fd;
        long n = dv_syscall(NR_getdents64, fd, (long)b, sizeof b, 0, 0, 0);
        dv_close(fd);
        if (n <= 0) break;
        int seen = 0, gone = 0;
        for (long o = 0; o + 19 < n; ) {
            uint16_t rl;
            memcpy(&rl, b + o + 16, 2);
            const char *nm = b + o + 19;
            if (!rl) break;
            o += rl;
            if (!strcmp(nm, ".") || !strcmp(nm, "..")) continue;
            seen++;
            size_t l = strlen(nm);
            if (len + 1 + l + 1 > FX_PATH) continue;
            p[len] = '/';
            memcpy(p + len + 1, nm, l + 1);
            if (!rm_tree(p, len + 1 + l, depth + 1)) gone++;
            p[len] = 0;
        }
        if (!seen) break;
        if (!gone) return -ENOTEMPTY;
    }
    return (int)dv_syscall(NR_rmdir, (long)p, 0, 0, 0, 0, 0);
}

int fx_remove(const char *path)
{
    char p[FX_PATH];
    size_t l = strlen(path);
    if (l + 1 > sizeof p) return -ENAMETOOLONG;
    memcpy(p, path, l + 1);
    return rm_tree(p, l, 0);
}

/* ------------------------------------------------------------------ the tool */
static void child(const char *exe, char *const *argv, int out, int w) __attribute__((noreturn));
static void child(const char *exe, char *const *argv, int out, int w)
{
    uint64_t act[4] = { 0, 0, 0, 0 }, none = 0;            /* SIGPIPE back to its default (Files ignores it), no signal blocked */
    dv_syscall(NR_rt_sigaction, 13, (long)act, 0, 8, 0, 0);
    dv_syscall(NR_rt_sigprocmask, 2, (long)&none, 0, 8, 0, 0);
    dv_syscall(NR_setsid, 0, 0, 0, 0, 0, 0);               /* no terminal: unzip can't stop to ask for a password */
    int nul = dv_open("/dev/null", X_O_RDONLY, 0);
    int hw = dv_fcntl(w, X_F_DUPFD, 10);                    /* above 0..2 first, so no dup2 below overwrites another */
    int ho = out >= 0 ? dv_fcntl(out, X_F_DUPFD, 10) : hw;
    int hn = nul >= 0 ? dv_fcntl(nul, X_F_DUPFD, 10) : -1;
    if (hw < 0 || ho < 0) dv_exit_group(126);
    if (hn >= 0) dv_syscall(NR_dup2, hn, 0, 0, 0, 0, 0);
    dv_syscall(NR_dup2, ho, 1, 0, 0, 0, 0);
    dv_syscall(NR_dup2, hw, 2, 0, 0, 0, 0);
    dv_syscall(NR_close_range, 3, 0x7fffffff, 0, 0, 0, 0);  /* Files' own (its window's socket ...) */
    dv_syscall(NR_execve, (long)exe, (long)argv, (long)fx_env, 0, 0, 0);
    dv_exit_group(127);
}

static int is_space(char c) { return c == ' ' || c == '\t' || c == '\r'; }

/* the line worth showing: not empty, not unzip's "[archive]" heading, not tar's notes on names it made safe or its last
 * line; an indented line after it goes on it (unzip breaks its sentences) */
static void first_line(const char *b, char *out, size_t cap)
{
    size_t k = 0;
    int got = 0;
    out[0] = 0;
    for (const char *l = b; *l; ) {
        const char *e = strchr(l, '\n');
        size_t n = e ? (size_t)(e - l) : strlen(l);
        const char *s = l;
        size_t m = n;
        while (m && is_space(*s)) { s++; m--; }
        while (m && is_space(s[m - 1])) m--;
        int indented = s != l;
        l = e ? e + 1 : l + n;
        if (!m) { if (got) break; continue; }
        if (got) {
            if (!indented) break;
            if (k + 1 < cap) out[k++] = ' ';
        } else {
            if (s[0] == '[' && s[m - 1] == ']') continue;
            if (m >= 21 && !strncmp(s, "tar: Removing leading", 21)) continue;
            if (m >= 12 && !strncmp(s, "tar: Exiting", 12)) continue;
            got = 1;
        }
        for (size_t i = 0; i < m && k + 1 < cap; i++) out[k++] = s[i];
        if (k + 1 >= cap) {
            if (cap > 4) { out[cap - 4] = out[cap - 3] = out[cap - 2] = '.'; k = cap - 1; }
            break;
        }
    }
    out[k] = 0;
}

/* the hidden folder's path out of a line of the tool's ("x/lnk exists ...": "lnk exists ...") */
static void cut_path(char *line, const char *path)
{
    size_t n = strlen(path);
    for (char *p = strstr(line, path); n && p; p = strstr(p, path)) {
        size_t k = n + (p[n] == '/');
        memmove(p, p + k, strlen(p + k) + 1);
    }
}

/* exe (argv[0] its plain name, the start of its messages) with stdout to out (-1: into the pipe too); 0 when it ran
 * (j->status, j->line), else -errno */
static int run_tool(struct fx_job *j, const char *exe, char *const *argv, int out, int *full)
{
    int p[2];
    int e = dv_pipe2(p, X_O_CLOEXEC);
    if (e < 0) return e;
    long pid = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0);
    if (pid == 0) child(exe, argv, out, p[1]);
    dv_close(p[1]);
    if (pid < 0) { dv_close(p[0]); return (int)pid; }
    char b[4096], rest[512];
    size_t n = 0;
    *full = 0;
    for (;;) {                                              /* all of it (the tool must never wait on a full pipe) */
        long r = n < sizeof b - 1 ? dv_read(p[0], b + n, sizeof b - 1 - n) : dv_read(p[0], rest, sizeof rest);
        if (r == -EINTR) continue;
        if (r <= 0) break;
        if (n < sizeof b - 1) n += (size_t)r;
        else { rest[r < (long)sizeof rest ? r : (long)sizeof rest - 1] = 0; if (strstr(rest, "No space left")) *full = 1; }
    }
    dv_close(p[0]);
    b[n] = 0;
    if (strstr(b, "No space left")) *full = 1;
    first_line(b, j->line, sizeof j->line);
    int st = 0;
    long r;
    do r = dv_syscall(NR_wait4, pid, (long)&st, 0, 0, 0, 0); while (r == -EINTR);
    if (r < 0) return (int)r;
    j->status = (st & 0x7f) ? -1 : (st >> 8) & 0xff;
    return 0;
}

/* ------------------------------------------------------------------ the job */
int fx_run(struct fx_job *j)
{
    char dir[FX_PATH], work[FX_PATH], out[FX_PATH], file[FX_PATH], exe[FX_PATH], arch[FX_PATH], stem[FX_NAME + 1];
    const char *prog, *helper;
    int ext = 0, e, fd = -1, full = 0;
    j->err = j->status = j->warned = 0;
    j->tool = 0;
    j->line[0] = j->made[0] = 0;
    const char *slash = strrchr(j->src, '/');
    int kind = fx_kind(slash ? slash + 1 : j->src, &ext);
    if (!slash || kind == FX_NONE || kind == FX_NOTOOL) return j->err = -EINVAL;
    const char *name = slash + 1;
    size_t dl = (size_t)(slash - j->src), sl = strlen(name) - (size_t)ext;
    memcpy(dir, j->src, dl ? dl : 1);                       /* "/a.zip": the folder is "/" */
    dir[dl ? dl : 1] = 0;
    memcpy(stem, name, sl);
    stem[sl] = 0;
    fx_tools(kind, &prog, &helper);
    if (fx_find(prog, exe, sizeof exe)) { j->tool = prog; return j->err = FX_E_NOTOOL; }
    if (helper && fx_find(helper, file, sizeof file)) { j->tool = helper; return j->err = FX_E_NOTOOL; }

    /* the hidden folder beside the archive, and "x" in it for the tool */
    for (unsigned k = 1; ; k++) {
        char nm[48] = ".extracting-";
        size_t q = 12;
        q += put_num(nm + q, (unsigned)dv_getpid());
        nm[q++] = '-';
        put_num(nm + q, k);
        if ((e = join(work, sizeof work, dir, nm))) return j->err = e;
        e = dv_mkdir(work, 0700);
        if (!e) break;
        if (e != -EEXIST || k >= 100) return j->err = e;
    }
    if ((e = join(out, sizeof out, work, "x")) || (e = dv_mkdir(out, 0755))) goto fail;
    memcpy(arch, j->src, strlen(j->src) + 1);

    if (kind == FX_ZIP) {
        /* unzip takes * ? [ in the archive's path as a pattern (and unpacks every zip it matches): such a path is named to
         * it through a link with a plain name in the hidden folder */
        if (strchr(j->src, '*') || strchr(j->src, '?') || strchr(j->src, '[') || strchr(j->src, '\\')) {
            if (!join(file, sizeof file, work, "a.zip") && !dv_syscall(NR_symlink, (long)j->src, (long)file, 0, 0, 0, 0))
                memcpy(arch, file, strlen(file) + 1);
        }
        char *argv[] = { (char *)prog, "-q", "-n", arch, "-d", out, 0 };
        e = run_tool(j, exe, argv, -1, &full);
    } else if (kind == FX_TAR || kind == FX_TGZ || kind == FX_TXZ || kind == FX_TBZ || kind == FX_TZST) {
        static const char *const flag[] = { 0, 0, 0, "-z", "-J", "-j", "--zstd" };
        char *argv[12];
        int a = 0;
        argv[a++] = (char *)prog;
        argv[a++] = "-x";
        argv[a++] = "--no-same-owner";
        argv[a++] = "--no-same-permissions";
        argv[a++] = "--force-local";                        /* a ':' in the name is not another computer's tape */
        if (flag[kind]) argv[a++] = (char *)flag[kind];
        argv[a++] = "-f";
        argv[a++] = arch;
        argv[a++] = "-C";
        argv[a++] = out;
        argv[a] = 0;
        e = run_tool(j, exe, argv, -1, &full);
    } else {
        if ((e = join(file, sizeof file, out, stem))) goto fail;
        fd = dv_open(file, X_O_WRONLY | X_O_CREAT | X_O_EXCL | X_O_NOFOLLOW | X_O_CLOEXEC, 0644);
        if (fd < 0) { e = fd; fd = -1; goto fail; }
        char *argv[] = { (char *)prog, "-d", "-c", "--", arch, 0 };
        if (kind == FX_ZST) { argv[1] = "-q"; argv[2] = "-dc"; }
        e = run_tool(j, exe, argv, fd, &full);
        int c = dv_close(fd);
        fd = -1;
        if (!e && c < 0 && !j->status) e = c;               /* the last write's error shows at the close */
    }
    if (e) goto fail;
    cut_path(j->line, out);
    int ok = j->status == 0 || (kind == FX_ZIP && j->status == 1) || ((kind == FX_GZ || kind == FX_XZ) && j->status == 2);
    if (!ok) { e = full ? -ENOSPC : FX_E_TOOL; goto fail; }
    j->warned = j->status != 0;

    /* what is in "x": one item moves up, more go up as a folder named after the archive */
    int cnt = 0;
    char first[FX_NAME + 1] = "";
    int dfd = dv_open(out, X_O_RDONLY | X_O_DIRECTORY | X_O_NOFOLLOW | X_O_CLOEXEC, 0);
    if (dfd < 0) { e = dfd; goto fail; }
    for (;;) {
        char b[2048];
        long n = dv_syscall(NR_getdents64, dfd, (long)b, sizeof b, 0, 0, 0);
        if (n <= 0) break;
        for (long o = 0; o + 19 < n && cnt < 2; ) {
            uint16_t rl;
            memcpy(&rl, b + o + 16, 2);
            const char *nm = b + o + 19;
            if (!rl) break;
            o += rl;
            if (!strcmp(nm, ".") || !strcmp(nm, "..")) continue;
            if (!cnt++) { size_t l = strlen(nm); if (l > FX_NAME) l = FX_NAME; memcpy(first, nm, l); first[l] = 0; }
        }
        if (cnt >= 2) break;
    }
    dv_close(dfd);
    if (!cnt) { e = FX_E_EMPTY; goto fail; }
    if (cnt == 1) {
        uint32_t m = 0;
        if ((e = join(file, sizeof file, out, first)) || (e = lmode(file, &m, 0))) goto fail;
        if ((e = fx_free_name(dir, first, X_ISDIR(m), j->made, sizeof j->made))) goto fail;
        e = dv_rename(file, j->made);
    } else {
        if ((e = fx_free_name(dir, stem, 1, j->made, sizeof j->made))) goto fail;
        e = dv_rename(out, j->made);
    }
    if (e) goto fail;
    fx_remove(work);
    return 0;
fail:
    if (fd >= 0) dv_close(fd);
    j->made[0] = 0;
    fx_remove(work);
    return j->err = e;
}
