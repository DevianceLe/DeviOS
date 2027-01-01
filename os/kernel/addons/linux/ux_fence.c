/* ux_fence.c -- the fence around an app that nobody has read (DeviBuilder's apps and their builds).
 * Part of linux.ko (linux_mod.c includes it last).  user/include/fence.h: how a process walks in and what it may do
 * then.  docs/fence.md: every way out, what stops it, and what is still open.
 *
 * THE MARK is entry 0 of the process's signal table (up->sa[0]; no signal has that number).  fork copies it, exec
 * leaves it alone, and the table lies in the core's memory, so the next version of linux.ko finds it:
 *   handler   the struct fence; 0 for every other program, whose calls cost one load and one test more
 *   flags     its process group (the core does not tell the groups of others)
 *   restorer  bytes it still has although its areas do not show them any more (fence_protect)
 *   mask      in a program without a fence: its own pid once it has called DVF_WATCH; fork's copy does not count.
 *             In a fenced one 0, but while a new version of linux.ko takes over (fence_hold)
 *
 * Everything here runs with the kernel lock, in the K task of the thread that makes the call; only fence_fast and
 * fence_memfd_gone do not.  A path is judged by its real name (every link followed), and that name is what the file
 * system gets.  Links cannot be made inside, nor renamed, nor can a folder, so the name stays what it was. */
#include "devsnd.h"

#define FENCE_VER      1                          /* another number: the apps end at a swap, their fence cannot be read */
#define FENCE_LINKS    32                         /* pipes and sockets a process may have: their memory is the kernel's */
#define FENCE_LINES    40                         /* fence.h: at most that many reports */
#define FENCE_LINE     240
#ifndef FENCE_WAIT_MS                             /* test builds wait shorter */
#define FENCE_WAIT_MS  90000                      /* fence.h: no ENTER for so long after a version without the fence */
#define FENCE_CRASH_MS 210000                     /* and after a crash with an app inside: at the 4th within 10 minutes module.c gives up */
#endif
#define FENCE_LOG_MIN  30                         /* log lines a minute that fenced programs can cause, all together */
#define FENCE_FILE     4096ull                    /* what a new file or folder counts at least */
#define FENCE_SMALL    65536ull
#define FENCE_SPACE    (8ull << 30)               /* addresses a process may have, used or not, */
#define FENCE_AREAS    8000                       /* and in how many areas */
#define FENCE_SOCKS    64                         /* an app's sockets */
#define FENCE_NET      24                         /* those for the internet, */
#define FENCE_NET_ALL  32                         /* the ones of all fenced apps together, */
#define FENCE_NET_USED 44                         /* and none more when so many of the network's 64 are in use (a net.ko
                                                   * whose table grows has no 64: netp_sock_grows) */
#define FENCE_PIECE    (256ull << 20)             /* so much of its addresses in one go, then others get the CPU */
#define FENCE_EPOLL    1024                       /* files a process watches with epoll */
#define FENCE_TIMERS   32                         /* of the core's 128 timers, for all fenced apps together */

struct fence {
    uint32_t ver, size;
    struct fence *next;
    int refs;                                     /* processes with the mark */
    struct uproc *leader;                         /* the one that walked in; 0: it ended, so all the others do */
    int pid;                                      /* its pid */
    uint32_t flags;                               /* DVFP_* */
    char *dir[3];                                 /* project, data, tmp: real names, 0 = none */
    char *exec[4];
    uint64_t mem, disk, disk_used;                /* bytes */
    int nproc;
    int turn;                                     /* fence_turn */
    struct pfile *rep;                            /* the pipe for the reports, 0 = none */
    int nsaid;
    uint32_t said[FENCE_LINES], logged;           /* the lines so far (hashes), the kinds the log has */
    uint64_t out_ms;                              /* what it printed into the log: see fence_write */
    int64_t out_room;
};
/* memory files, for the sum: they outlive their process while the compositor has them */
struct fence_mf { struct fence_mf *next; struct memfd *m; struct fence *f; uint64_t bytes; };

/* what leads to a file that is open or mapped: see "files that are gone" */
struct fence_name { struct fence_name *next; struct fence *f; struct vfile *v; uint32_t dev; uint64_t ino; char path[]; };

static struct fence *fences;
static struct fence_mf *fence_mfs;
static kspinlock fence_lock = KSPINLOCK_INIT;     /* fence_mfs */
static int fence_here;                            /* FENCE_VER of the version before, 0: it had no fence */
static uint64_t fence_not_before;                 /* clock_ms: ENTER from then on */
static uint64_t fence_log_ms;
static int fence_log_n;
static int fence_ktimers;                         /* timerfds of fenced apps that have one of the core's timers */
static struct fence_name *fence_names;
static uint32_t fence_ram;                        /* st.dev of /tmp, ~0: it is a folder of the disk */
#define FBIG(f) ((f)->flags & DVFP_BIG)           /* a large program with its own processes, sockets and shared memory */
#define FGPU(f) (((f)->flags & (DVFP_BIG | DVFP_GPU)) == (DVFP_BIG | DVFP_GPU))   /* gpu-unified: it draws with a card's render node */
#ifndef FENCE_BIG_BY
#define FENCE_BIG_BY   "/usr/bin/dv-discord"      /* the programs that may set it */
#define FENCE_BIG_BY2  "/usr/bin/dv-chrome"       /* chrome: Google Chrome (docs/chrome.md) */
#define FENCE_BIG_BY4  "/usr/bin/dv-signal"       /* signal: Signal Desktop, Signal's (docs/signal.md) */
#endif
#ifndef FENCE_BIG_BY2
#define FENCE_BIG_BY2  FENCE_BIG_BY
#endif
#ifndef FENCE_BIG_BY3
#define FENCE_BIG_BY3  FENCE_BIG_BY2
#endif
#ifndef FENCE_BIG_BY4
#define FENCE_BIG_BY4  FENCE_BIG_BY3
#endif
#define FKEEPS(f)      ((f)->flags & DVFP_BIG)    /* its deleted files that are still open are its own: the disk keeps them until the last close */
#define FWIDE(f)       ((f)->flags & DVFP_BIG)    /* as many addresses, areas and sockets as a large program needs */
#define BIG_AREAS      60000
#define BIG_LINKS      200
#define BIG_SOCKS      1024
#define BIG_NET        40
#define FENCE_NAMES    64                         /* files of an app that were renamed while they were open */

enum { HOW_STAT, HOW_READ, HOW_WRITE, HOW_CHANGE };       /* CHANGE: make, delete, rename: not the folders themselves */
enum { NO_OPEN, NO_WRITE, NO_START, NO_CONNECT, NO_NET, NO_LISTEN, NO_SIGNAL, NO_DEVICE, NO_CALL, NO_MEM, NO_THREADS,
       NO_DISK, NO_PASS };
static const char *const fence_word[] = {
    "open", "write", "start", "connect", "internet", "listen", "signal", "device request", "system call", "memory over",
    "more than", "files over", "passing an open file" };

static const char *const fence_lib[] = { "/usr", "/lib", "/sys/devices/system/cpu", 0 };
static const char *const fence_etc[] = {                  /* files, and folders with all that is in them */
    "/etc/fonts", "/etc/terminfo", "/etc/termcap", "/etc/ssl/certs", "/etc/ssl/cert.pem", "/etc/ssl/openssl.cnf",
    "/etc/ld-musl-x86_64.path", "/etc/ld.so.cache", "/etc/localtime", "/etc/timezone", "/etc/TZ", "/etc/zoneinfo",
    "/etc/os-release", "/etc/devios-release", "/etc/alpine-release", "/etc/mime.types", "/etc/services",
    "/etc/protocols", "/etc/hosts", "/etc/nsswitch.conf", "/etc/devios/ui.conf", "/etc/devios/clock.conf", 0 };
static const char *const fence_proc_all[] = { "uptime", "meminfo", "cpuinfo", "version", "stat", "loadavg", 0 };
/* a process about itself and its own.  Names only: one that leads to another place (root, cwd, map_files; linux.ko has
 * none today) stays closed until it has a rule here */
static const char *const fence_proc_own[] = { "task", "fd", "exe", "maps", "stat", "status", "comm", "statm", "smaps_rollup", 0 };
static const char *const fence_dev_all[] = { "null", "zero", "full", "random", "urandom", "stdin", "stdout", "stderr", 0 };
static const char *const fence_sys_dirs[] = { "/proc", "/sys", "/dev", "/etc", "/bin", "/sbin", "/lib", "/usr", "/boot", 0 };

static int fence_in(const char *const *l, const char *s)
{
    for (; *l; l++) if (!strcmp(*l, s)) return 1;
    return 0;
}
/* 1: p lies below dir, 2: it is dir, 0: neither (dir without a slash at its end) */
static int fence_below(const char *p, const char *dir)
{
    size_t n = strlen(dir);
    if (strncmp(p, dir, n)) return 0;
    return !p[n] ? 2 : p[n] == '/' ? 1 : 0;
}
static struct uproc *fence_up(int pid)
{
    for (struct uproc *up = ux_all; up; up = up->next_all) if (up->p && proc_pid(up->p) == pid) return up;
    return 0;
}

/* the fenced app that a socket counts for (usock.kernel) is this one, or the same large program started once more */
static int fence_kin(struct fence *f, int pid)
{
    for (struct fence *g = pid ? fences : 0; g; g = g->next)
        if (g->pid == pid) return g == f || (FBIG(f) && FBIG(g) && f->dir[0] && g->dir[0] && !strcmp(f->dir[0], g->dir[0]));
    return 0;
}

/* ------------------------------------------------------------ what was refused */
static int fence_hush(void)
{
    uint64_t now = clock_ms();
    if (now - fence_log_ms >= 60000) { fence_log_ms = now; fence_log_n = 0; }
    return ++fence_log_n > FENCE_LOG_MIN;
}

static int fence_hides(void)
{
    struct uthread *t = ux_cur();
    return t && FENCED(t);
}
static void fence_fault(struct uthread *t, int sig, uint64_t addr)
{
    if (!fence_hush()) klog(KLOG_WARN, "fence: pid %d tid %d: %s (vector %llu) at rip %llx, address %llx", proc_pid(t->p), t->tid,
                            proc_signame(sig), (unsigned long long)t->regs.vec, (unsigned long long)t->regs.rip, (unsigned long long)addr);
}
static void fence_ends(struct uthread *t, int wstatus)
{
    if ((wstatus & 0x7F) && !fence_hush()) klog(KLOG_INFO, "fence: pid %d ends: signal %d", proc_pid(t->p), wstatus & 0x7F);
}

/* a line into the report pipe, whole or not at all, and never waiting: 1 when it is in.  p_write wants a number: the
 * pipe gets one for just that long.  Nothing gives up the CPU in between (the yield p_write may owe is taken first),
 * so no other thread of the app ever sees it. */
static int fence_tell(struct fence *f, const char *line, size_t n)
{
    struct pfile *r = f->rep;
    if (proc_pfile_poll(r) & KP_ERR) return 0;                          /* nobody reads */
    if (65536u - (proc_pfile_seq(r, 0) - proc_pfile_seq(r, 1)) < n) return 0;
    p_write(-1, "", 0);
    proc_pfile_get(r);
    int fd = proc_pfile_install(r, 1);
    if (fd < 0) { proc_pfile_put(r); return 0; }
    int ok = p_write(fd, line, n) == (ssize_t)n;
    p_close(fd);
    return ok;
}

/* chrome-fix: what the log may say about a name that was refused.  The system's own names as they are (at most 4 parts, numbers as N); in a home folder
 * only a program's own dot folder ("/home/ * /.pki"), never a name of the owner's files; anything else only by its class */
static size_t fence_part(const char *p) { size_t l = 0; while (p[l] && p[l] != '/') l++; return l; }
/* at file level with a name of its own: a new static local renumbers linux.c's (name.N), and a live update then gives them fresh data */
static const char *const fence_log_sys_dirs[] = { "/etc", "/proc", "/sys", "/dev", "/run", "/usr", "/lib", "/lib64", "/bin", "/sbin", "/opt", "/var", "/boot", "/srv", 0 };
static void fence_class(const char *p, char *out, size_t cap)
{
    const char *const *sys = fence_log_sys_dirs;
    size_t n = 0;
    out[0] = 0;
    if (*p == '@') { strlcpy(out, "an abstract socket name", cap); return; }
    if (*p != '/') { strlcpy(out, "a name of its own", cap); return; }
    if (fence_below(p, "/dev/shm")) { strlcpy(out, "/dev/shm/*", cap); return; }
    if (fence_below(p, "/media") || fence_below(p, "/mnt")) { strlcpy(out, "a file on a drive", cap); return; }
    if (fence_below(p, "/tmp")) { strlcpy(out, "/tmp/*", cap); return; }
    const char *q = 0;
    if (fence_below(p, "/home")) {
        q = p[5] ? strchr(p + 6, '/') : 0;
        n = strlcpy(out, "/home/*", cap);
    } else if (fence_below(p, "/root")) {
        q = p + 5;
        n = strlcpy(out, "/root", cap);
    }
    if (n) {                                                            /* one dot folder of a program, or nothing */
        if (q && q[0] == '/' && q[1] == '.') {
            size_t l = fence_part(q + 1);
            if (l > 32) l = 32;
            if (n + 2 + l < cap) { out[n++] = '/'; memcpy(out + n, q + 1, l); n += l; out[n] = 0; }
        } else if (q && q[0] == '/' && q[1]) strlcat(out, "/(a file of the account)", cap);
        return;
    }
    int in = 0;
    for (int i = 0; sys[i] && !in; i++) in = fence_below(p, sys[i]) != 0;
    if (!in) { strlcpy(out, "a file elsewhere", cap); return; }
    for (int part = 0; *p == '/' && part < 4 && n + 2 < cap; part++) {
        size_t l = fence_part(p + 1), k = 0;
        while (k < l && p[1 + k] >= '0' && p[1 + k] <= '9') k++;
        out[n++] = '/';
        if (l && k == l) out[n++] = 'N';
        else for (size_t j = 0; j < l && j < 32 && n + 1 < cap; j++) out[n++] = (uint8_t)p[1 + j] < 32 || p[1 + j] == 127 ? '?' : p[1 + j];
        p += 1 + l;
    }
    if (*p == '/' && n + 4 < cap) { memcpy(out + n, "/...", 4); n += 4; }
    out[n] = 0;
}

/* the log's line for a refusal: each new one once for each app, at most FENCE_LOGS of them, all apps together at most FENCE_LOG_MIN a minute */
#define FENCE_LOGS 24
static struct { int pid, n; uint32_t h[FENCE_LOGS]; } fence_seen[8];
static int fence_seen_next;
static void fence_log_no(struct fence *f, int kind, const char *arg)
{
    char d[120];
    d[0] = 0;
    if (f->logged == ~0u) return;                                       /* fence_shut: it ends now */
    if (arg && *arg) {
        size_t x = 0;
        while ((arg[x] >= '0' && arg[x] <= '9') || (arg[x] >= 'a' && arg[x] <= 'f')) x++;
        if (!arg[x]) strlcpy(d, arg, sizeof d);                         /* a number, also in hex (fence_no_nr) */
        else if (*arg == '/' || *arg == '@') fence_class(arg, d, sizeof d);
        else if ((*arg >= '0' && *arg <= '9') || !strncmp(arg, "a ", 2) || !strncmp(arg, "an ", 3) || !strncmp(arg, "the ", 4) || !strncmp(arg, "to ", 3) ||
                 !strncmp(arg, "this ", 5) || !strncmp(arg, "port ", 5) || !strncmp(arg, "socket ", 7))
            strlcpy(d, arg, sizeof d);                                  /* fence_no's own words and numbers */
        else strlcpy(d, "a name of its own", sizeof d);
    }
    uint32_t h = 5381u + (uint32_t)kind;
    for (const char *c = d; *c; c++) h = h * 33 + (uint8_t)*c;
    int s = -1;
    for (int i = 0; i < 8 && s < 0; i++) if (fence_seen[i].pid == f->pid) s = i;
    if (s < 0) {
        s = fence_seen_next;
        fence_seen_next = (fence_seen_next + 1) & 7;
        fence_seen[s].pid = f->pid;
        fence_seen[s].n = 0;
    }
    for (int i = 0; i < fence_seen[s].n; i++) if (fence_seen[s].h[i] == h) return;
    if (fence_seen[s].n >= FENCE_LOGS) return;
    if (fence_hush()) return;                                           /* a later one may still get its line */
    fence_seen[s].h[fence_seen[s].n++] = h;
    f->logged |= 1u << kind;
    klog(KLOG_NOTICE, "fence: pid %d was refused: %s%s%s", f->pid, fence_word[kind], d[0] ? " " : "", d);
}

/* it was refused: a line for whoever started the app, each new one once; one for the log, each new one once (fence_log_no)
 * and without a name of the owner's.  Returns e */
static long fence_no(struct fence *f, long e, int kind, const char *arg)
{
    fence_log_no(f, kind, arg);
    if (!f->rep || f->nsaid >= FENCE_LINES) return e;
    char b[FENCE_LINE + 4];
    int n = ksnprintf(b, FENCE_LINE, "refused %s%s%s", fence_word[kind], arg && *arg ? " " : "", arg ? arg : "");
    if (n > FENCE_LINE - 1) n = FENCE_LINE - 1;
    uint32_t h = 5381;
    for (int i = 0; i < n; i++) {
        if ((uint8_t)b[i] < 32 || b[i] == 127) b[i] = '?';
        h = h * 33 + (uint8_t)b[i];
    }
    for (int i = 0; i < f->nsaid; i++) if (f->said[i] == h) return e;
    if (f->nsaid == FENCE_LINES - 1) n = ksnprintf(b, FENCE_LINE, "refused more");
    b[n++] = '\n';
    if (fence_tell(f, b, (size_t)n)) f->said[f->nsaid++] = h;
    return e;
}
static long fence_no_nr(struct fence *f, long e, int kind, long nr, int hex)
{
    char b[24];
    ksnprintf(b, sizeof b, hex ? "%lx" : "%ld", nr);
    return fence_no(f, e, kind, b);
}

/* ------------------------------------------------------------ paths */
/* p (absolute, without dots) with every link in it followed, as the file system would walk it; what does not exist
 * stays as it is written.  last 0: a link at the end is meant itself.  The first `known` bytes have no link */
static int fence_real(char *p, int last, size_t known)
{
    int hops = 0, r = 0;
    char *b = 0;
    for (char *q = p + (known ? known : 1); *q; ) {
        char *e = q;
        while (*e && *e != '/') e++;
        char c = *e;
        if (!c && !last) break;
        struct vfs_stat st;
        *e = 0;
        int s = vfs_lstat(p, &st);
        if (s || !S_ISLNK(st.mode)) {
            *e = c;
            if (s && s != -ENOENT && s != -ENOTDIR) r = s;
            if (s || !c) break;
            q = e + 1;
            continue;
        }
        r = -ELOOP;
        if (++hops > 8) break;
        r = -ENOMEM;
        if (!b && !(b = kmalloc(3 * VFS_PATH_MAX))) break;
        char *to = b + 2 * VFS_PATH_MAX;
        ssize_t n = vfs_readlink(p, to, VFS_PATH_MAX - 1);
        r = n ? (int)n : -ENOENT;
        if (n <= 0) break;
        to[n] = 0;
        q[-1] = 0;                                /* p: the folder the link lies in, "" for / */
        ksnprintf(b, 2 * VFS_PATH_MAX, "%s%s%s%s%s", *to == '/' ? "" : p, *to == '/' ? "" : "/", to, c ? "/" : "", c ? e + 1 : "");
        if ((r = p_abspath(b, p, VFS_PATH_MAX))) break;
        q = p + 1;                                /* from the top: it may lead anywhere */
    }
    kmfree(b);
    return r;
}

/* the core's second list (modtrust.c, apps/keeper/own.h) is written by update.ko only, whatever name leads to it.  last 0: a link at
 * the end is meant itself; folders: the folders above it count too (a rename) */
static int own_guard(const char *abs, int last, int folders)
{
    static const char dir[] = "/var/lib/devios/own/", file[] = "allowed";
    if (!strncmp(abs, "/dev/", 5) || !strncmp(abs, "/proc/", 6)) return 0;
    char *p = kstrdup(abs), *q = p ? krealloc(p, VFS_PATH_MAX) : 0;
    if (!q) { kmfree(p); return 1; }
    size_t n;
    int no = fence_real(q, last, 0) == -ENOMEM;
    n = strlen(q);
    if (!strncmp(q, dir, sizeof dir - 1)) no |= !strncmp(q + sizeof dir - 1, file, sizeof file - 1);      /* allowed.new too */
    else if (folders) no |= n > 1 && n < sizeof dir && !strncmp(dir, q, n) && dir[n] == '/';
    kmfree(q);
    return no;
}
/* for update.ko: the program that is in a call now.  1: exe has its file; 0: it is behind the fence; -errno.  Exported by linux_mod.c */
int ux_own_who(char *exe, size_t cap)
{
    struct uthread *t = ux_cur();
    if (!t) return -ESRCH;
    if (FENCED(t)) return 0;
    const char *p = exe_of(t->up);
    char *b = p ? kmalloc(VFS_PATH_MAX) : 0;
    if (!b) return -ESRCH;
    strlcpy(b, p, VFS_PATH_MAX);                  /* /bin is a link to /usr/bin */
    int r = fence_real(b, 1, 0);
    strlcpy(exe, b, cap);
    kmfree(b);
    return r ? r : 1;
}

/* a large program's /dev/shm is its own: the names get its number */
static int fence_shm(struct fence *f, char *p)
{
    char b[80];
    if (!FBIG(f) || fence_below(p, "/dev/shm") != 1) return 0;
    if (strlen(p + 9) > 48 || strchr(p + 9, '/')) return -ENAMETOOLONG;
    ksnprintf(b, sizeof b, "/dev/shm/~%d~%s", f->pid, p + 9);
    strlcpy(p, b, VFS_PATH_MAX);
    return 0;
}
/* LINKS OF A LARGE PROGRAM.  None in its own folders leads out of them, whatever is moved and whichever thread is faster: a path is judged by its real name and
 * used while nothing can be moved (fence_using): this is the second lock.  They are made in its project and its tmp only (in the owner's Downloads lie the owner's
 * links).  A target is a full name in one of these two, or it has "../" at its start only, fewer than the link lies deep, and none later (behind another
 * link a ".." would count from elsewhere).  Folders and links are never moved to where they lie less deep, or from one of the two to the other.  How
 * deep: in the real folder, and look and deed are one step (fence_link_turn): another start of the same program has the same folders, so one lock for all. */
static int fence_deep(struct fence *f, const char *p, int *which)         /* how deep below its folder: 1 right in it; 0 not in there */
{
    for (int i = 0; i < 3; i += 2) {
        if (!f->dir[i] || fence_below(p, f->dir[i]) != 1) continue;
        int n = 0;
        for (const char *q = p + strlen(f->dir[i]); *q; q++) n += *q == '/';
        *which = i;
        return n;
    }
    return 0;
}
static int fence_link_ok(struct fence *f, const char *link, const char *to)
{
    int in, deep = fence_deep(f, link, &in), up = 0;
    if (!deep || !*to) return 0;
    if (*to == '/' && !(f->dir[0] && fence_below(to, f->dir[0])) && !(f->dir[2] && fence_below(to, f->dir[2]))) return 0;
    for (; !strncmp(to, "../", 3) || !strcmp(to, ".."); up++) to += to[2] ? 3 : 2;
    if (up >= deep) return 0;                                           /* right in the folder ".." is outside */
    for (const char *q = to; *q; ) {
        const char *e = q;
        while (*e && *e != '/') e++;
        if (e - q == 2 && q[0] == '.' && q[1] == '.') return 0;
        q = *e ? e + 1 : e;
    }
    return 1;
}

/* /tmp is the app's own folder for temporary files */
static int fence_tmp(struct fence *f, char *p)
{
    if (!f->dir[2] || !fence_below(p, "/tmp")) return 0;
    for (int i = 0; i < 3; i++)
        if (f->dir[i] && (fence_below(p, f->dir[i]) || fence_below(f->dir[i], p))) return 0;
    size_t a = strlen(f->dir[2]), n = strlen(p + 4);
    if (a + n + 1 > VFS_PATH_MAX) return -ENAMETOOLONG;
    memmove(p + a, p + 4, n + 1);
    memcpy(p, f->dir[2], a);
    return 0;
}

static int fence_proc_tail(const char *q)            /* what stands behind /proc/self or /proc/PID */
{
    if (!strncmp(q, "/task/", 6)) { q += 6; if (num_at(&q) < 0) return -ENOENT; }
    if (!*q) return 0;
    if (!strncmp(q, "/fd/", 4)) { q += 4; return num_at(&q) >= 0 && !*q ? 0 : -ENOENT; }
    return *q == '/' && fence_in(fence_proc_own, q + 1) ? 0 : -ENOENT;
}

static int fence_proc(struct fence *f, const char *p, int how)
{
    const char *q = p + 5;
    if (!*q) return how == HOW_STAT || (how == HOW_READ && FBIG(f)) ? 0 : -EACCES;     /* the numbers of all processes, and nothing behind them */
    q++;
    if (!strncmp(q, "self/fd/", 8)) return how <= HOW_WRITE ? fence_proc_tail(q + 4) : -EACCES;     /* ux_fd_reopen: never more than fd N may */
    if (how > HOW_READ) return -EACCES;
    if (fence_below(q, "self")) return fence_proc_tail(q + 4);
    if (fence_below(q, "thread-self")) return fence_proc_tail(q + 11);
    int n = num_at(&q);
    if (n > 0 && (!*q || *q == '/')) {
        struct uthread *u = tid_find(n);
        return u && UFENCE(u->up) == f ? fence_proc_tail(q) : -ENOENT;
    }
    return fence_in(fence_proc_all, p + 6) ? 0 : -ENOENT;
}

/* the ALSA card as a large program sees it: it plays, it records what the owner's input gives (dv-sound shows that in the tray, by DVF_WHO), and changes nothing */
static int fence_alsa(const char *p) { return !strcmp(p, "/dev/snd/controlC0") ? 1 : !strcmp(p, "/dev/snd/pcmC0D0p") ? 2 : !strcmp(p, "/dev/snd/pcmC0D0c") ? 3 : 0; }
/* the webcams: DeviOS has four at most */
static int fence_cam(const char *p) { return !strncmp(p, "/dev/video", 10) && p[10] >= '0' && p[10] <= '3' && !p[11]; }
/* V4L2, by number: what it is, its pictures' formats and sizes, buffers, start and stop.  Setting a control (28, 72, 73) is no such thing, as the driver says today
 * too; a buffer cannot be handed to another program (16) */
static int fence_v4l(uint32_t nr)
{
    static const uint8_t may[] = { 0, 2, 4, 5, 8, 9, 15, 17, 18, 19, 21, 22, 26, 27, 36, 37, 38, 39, 64, 71, 74, 75, 89, 90, 91, 103 };
    for (unsigned i = 0; i < sizeof may; i++) if (may[i] == nr) return 1;
    return 0;
}
/* gpu-unified: a card's render node, /dev/dri/renderD128..135 (kernel/gpudri.h), there or not; never cardN, which sets modes */
static int fence_render(const char *p)
{
    if (strncmp(p, "/dev/dri/renderD", 16)) return 0;
    for (int i = 16; i < 19; i++) if (p[i] < '0' || p[i] > '9') return 0;
    int m = (p[16] - '0') * 100 + (p[17] - '0') * 10 + (p[18] - '0');
    return !p[19] && m >= 128 && m < 136;
}
/* a card's dma-buf, syncobj or sync_file: an open of its hidden node DRI_SHARE ("/dev/dri/.share", "/dev/dri/.share1" ...) */
static int fence_dri_share(const char *p)
{
    if (strncmp(p, "/dev/dri/.share", 15)) return 0;
    for (p += 15; *p; p++) if (*p < '0' || *p > '9') return 0;
    return 1;
}
/* DRM requests a program that draws may make on a render node, as Linux's DRM_RENDER_ALLOW: no GEM names (FLINK, OPEN: other programs'
 * buffers by number), no mode setting, no master, not DeviOS's DEVIOS_SHOW (0x60, a window past the compositor).  The driver's own
 * (0x40..0x9F) it judges itself: every open file has its own GPU memory space */
static int fence_drm(uint32_t nr)
{
    if (nr == 0x60) return 0;
    if (nr >= 0x40 && nr <= 0x9F) return 1;
    switch (nr) {
    case 0x00: case 0x01: case 0x09: case 0x0C: case 0x0D: case 0x2D: case 0x2E:                /* VERSION, GET_UNIQUE, GEM_CLOSE, GET_CAP, SET_CLIENT_CAP, PRIME */
    case 0xBF: case 0xC0: case 0xC1: case 0xC2: case 0xC3: case 0xC4: case 0xC5:                /* SYNCOBJ_* */
    case 0xCA: case 0xCB: case 0xCC: case 0xCD: case 0xCF:                                      /* timeline syncobjs, SYNCOBJ_EVENTFD */
        return 1;
    }
    return 0;
}
static int fence_dev(struct fence *f, const char *p, int how)
{
    const char *q = p + 4;
    if (!*q) return how == HOW_STAT || (how == HOW_READ && FBIG(f)) ? 0 : -EACCES;      /* the list: only what it may open (ux_dev_dir) */
    q++;
    if (FBIG(f) && (!strncmp(q, "shm/~", 5) || (!strcmp(q, "shm") && how == HOW_STAT))) return 0;
    if (how == HOW_CHANGE) return -EACCES;
    if (fence_in(fence_dev_all, q) || fence_below(q, "fd")) return 0;
    if (!strcmp(q, "snd/dvsnd") && (f->flags & DVFP_SOUND)) return 0;
    if (FBIG(f) && (((f->flags & DVFP_SOUND) && fence_alsa(p)) || fence_cam(p))) return 0;
    if (!strcmp(q, "tty") && (f->flags & DVFP_TTY)) return 0;
    if (FGPU(f)) {                                      /* gpu-unified: drawing with a card */
        if (!strcmp(q, "dri")) return how <= HOW_READ ? 0 : -EACCES;           /* its list: libdrm's drmGetDevices2 */
        if (fence_render(p)) return 0;                  /* opened read-write; one that is not there says so */
        if (!strncmp(q, "dri/card", 8) && how == HOW_STAT) return 0;           /* looked at, never opened */
    }
    return -EACCES;
}

/* may the app do that with p, a real name?  0 or -errno */
static int fence_judge(struct fence *f, const char *p, int how)
{
    if (fence_below(p, "/proc")) return fence_proc(f, p, how);
    if (fence_below(p, "/dev")) return fence_dev(f, p, how);
    for (int i = 0; i < 3; i++) {
        int b = f->dir[i] ? fence_below(p, f->dir[i]) : 0;
        if (!b) continue;
        if (how <= HOW_READ) return 0;
        if (i == 0 && (f->flags & DVFP_RO_PROJECT)) continue;           /* its data may lie in there */
        if (how == HOW_WRITE || b == 1) return 0;
    }
    if (how > HOW_READ) return -EACCES;
    if (FBIG(f) && (fence_below(p, "/sys/class/video4linux") || (how == HOW_STAT && (!strcmp(p, "/sys") || !strcmp(p, "/sys/class"))))) return 0;      /* the webcams' names */
    if (FGPU(f)) {                                      /* gpu-unified: what libdrm and Mesa read of the card: its PCI numbers, the bus is "pci" */
        if (!strncmp(p, "/sys/dev/char/226:", 18)) return 0;
        if (how == HOW_STAT && (!strcmp(p, "/sys/dev") || !strcmp(p, "/sys/dev/char") || !strcmp(p, "/sys/bus") || !strcmp(p, "/sys/bus/pci"))) return 0;
    }
    for (int i = 0; fence_lib[i]; i++) if (fence_below(p, fence_lib[i])) return 0;
    for (int i = 0; fence_etc[i]; i++) if (fence_below(p, fence_etc[i])) return 0;
    if (!strcmp(p, "/etc/resolv.conf") && (f->flags & DVFP_NET)) return 0;
    if (how != HOW_STAT) return -EACCES;
    /* the way down to what it may read: realpath() looks at each folder */
    if (!strcmp(p, "/") || !strcmp(p, "/etc") || !strcmp(p, "/tmp") || !strcmp(p, "/run")) return 0;
    for (int i = 0; i < 3; i++) if (f->dir[i] && fence_below(f->dir[i], p)) return 0;
    return -EACCES;
}

/* ------------------------------------------------------------ files that are gone */
/* The disk gives the place of a deleted file to the next new one at once, also while somebody has it open or mapped
 * (xfs_write.c: destroy).  So an app's number or mapping could lead to a file that somebody else made later.  Whatever
 * goes through one is therefore looked at: does the file's name still lead to that place?  After a read and before it is
 * handed out, before a write.  /tmp and memory files keep what is open.
 * fence_names has the names that are not the ones a file was opened with: v 0: it was renamed while the app had it open;
 * v: a mapped file, whose pages are read and written back later, also for others. */
static int fence_leads(const char *path, uint32_t dev, uint64_t ino)
{
    struct vfs_stat s;
    return path && *path && !vfs_lstat(path, &s) && s.dev == dev && s.ino == ino;
}
static struct fence_name **fence_named(struct fence *f, struct vfile *v, uint32_t dev, uint64_t ino)
{
    struct fence_name **p = &fence_names;
    for (; *p; p = &(*p)->next)
        if (v ? (*p)->v == v : !(*p)->v && (*p)->f == f && (*p)->dev == dev && (*p)->ino == ino) break;
    return p;
}
static int fence_note(struct fence *f, struct vfile *v, uint32_t dev, uint64_t ino, const char *path)
{
    size_t l = strlen(path) + 1;
    struct fence_name *n = kmalloc(sizeof *n + l), **p = fence_named(f, v, dev, ino), *old = *p;
    if (!n) return -ENOMEM;
    if (old) { *p = old->next; kmfree(old); }
    n->f = v ? 0 : f;
    n->v = v;
    n->dev = dev;
    n->ino = ino;
    memcpy(n->path, path, l);
    n->next = fence_names;
    fence_names = n;
    int k = 0;
    for (p = &fence_names; !v && *p; ) {                                /* the oldest go */
        if (!(*p)->v && (*p)->f == f && ++k > FENCE_NAMES) { old = *p; *p = old->next; kmfree(old); }
        else p = &(*p)->next;
    }
    return 0;
}
/* a mapped file's pages go (v), or an app does (f) */
static void fence_forget(struct fence *f, struct vfile *v)
{
    for (struct fence_name **p = &fence_names; *p; ) {
        struct fence_name *n = *p;
        if (v ? n->v == v : !n->v && n->f == f) { *p = n->next; kmfree(n); }
        else p = &n->next;
    }
}
/* the name fd was opened with, for fence_still: taken together with p_file(fd), before anything can wait.  0: no memory */
static char *fence_who(int fd)
{
    char *b = kmalloc(VFS_PATH_MAX);
    if (b && proc_fd_path(fd, b, VFS_PATH_MAX)) *b = 0;
    return b;
}
/* 1: this open file is still the one that has the name who, or the name it was given since (who has that one then) */
static int fence_still(struct fence *f, vfs_file *vf, char *who)
{
    struct vfs_stat st;
    if (!who || vfs_fstat(vf, &st)) return 0;
    if (FKEEPS(f)) return 1;                                            /* Python deletes a temporary file as soon as it is open */
    if (st.dev == fence_ram || (st.mode && !S_ISREG(st.mode) && !S_ISDIR(st.mode))) return 1;
    if (!st.mode) return 0;                                             /* deleted, and nobody has its place yet */
    if (fence_leads(who, st.dev, st.ino)) return 1;
    struct fence_name *n = *fence_named(f, 0, st.dev, st.ino);
    if (!n) return 0;
    strlcpy(who, n->path, VFS_PATH_MAX);
    return fence_leads(who, st.dev, st.ino);
}
/* the same for calls that only tell about a file: 0 or the error */
static long fence_look(struct fence *f, int fd)
{
    vfs_file *vf = p_file(fd);
    if (!vf) return 0;
    struct pfile *pin = proc_fd_get(fd);
    char *who = fence_who(fd);
    long r = !fence_still(f, vf, who) ? -ESTALE : p_file(fd) != vf ? -EBADF : 0;      /* the number may mean another one by now */
    kmfree(who);
    if (pin) proc_pfile_put(pin);
    return r;
}
/* fd's file is about to be mapped: from now on whoever reads or writes its pages asks fence_vouch */
static int fence_maps(struct uthread *t, int fd, vfs_file *vf, struct vfile *v)
{
    struct vfs_stat st;
    if (p_file(fd) != vf) return -EBADF;
    char *who = fence_who(fd);
    int r = !who ? -ENOMEM : !fence_still(UFENCE(t->up), vf, who) || vfs_fstat(vf, &st) ? -ESTALE : 0;
    if (!r && !FKEEPS(UFENCE(t->up)) && st.dev != fence_ram) r = fence_note(0, v, st.dev, st.ino, who);
    kmfree(who);
    return r;
}
/* may whoever asks have these pages?  A fenced program not those that only an ordinary one has mapped: nobody can say
 * whether they are still this file's */
static int fence_shares(struct vfile *v)
{
    struct uthread *t = ux_cur();
    return !t || !FENCED(t) || FKEEPS(UFENCE(t->up)) || *fence_named(0, v, 0, 0);
}
static int fence_vouch(struct vfile *v)
{
    struct fence_name *n = fence_names ? *fence_named(0, v, 0, 0) : 0;
    if (!n) return 1;                                                   /* no fenced program has it */
    uint32_t dev = n->dev;
    uint64_t ino = n->ino;
    char *who = kstrdup(n->path);
    int ok = fence_leads(who, dev, ino);
    kmfree(who);
    return ok;
}
/* elf_load has read all of it: is it the file that was looked at? */
static int fence_loaded(vfs_file *vf, const char *path)
{
    struct vfs_stat a, b;
    return !vfs_fstat(vf, &a) && !vfs_stat(path, &b) && a.dev == b.dev && a.ino == b.ino;
}

/* one thread of an app at a time changes what counts as its disk space: the disk may make it wait halfway, and what
 * another one did meanwhile would count wrong.  0: it is about to end, nothing is to happen any more */
static int fence_turn(struct uthread *t, struct fence *f)
{
    while (f->turn) {
        if (t->dead || t->up->exiting || (*proc_sigpend_ptr(t->p) & (1u << SIGKILL))) return 0;
        task_sleep_ms(1);
    }
    return f->turn = 1;
}
/* THE NAME THAT WAS JUDGED IS THE NAME THAT IS USED.  A path is judged first, and the file system walks it once more when the call does its work.  Whoever has a
 * judged path in one of a large program's folders is in fence_using until its call is over; links are made, and files, folders and links moved (fence_mover),
 * only while nobody is in there.  So no part of the path can have become a link in between, also not one of the owner's.  One for all large programs: two
 * starts of one have the same folders.  (Without DVFP_BIG no folder and no link is ever moved or made.)  Nobody waits for an answer from outside in there: a
 * path that leads out of the folders (a device, a library) is out again as soon as it is judged. */
#define FENCE_USING 64
static struct uthread *fence_using[FENCE_USING], *fence_mover;
static int fence_nusing, fence_movers;
static int fence_ending(struct uthread *t) { return t->dead || t->up->exiting || (*proc_sigpend_ptr(t->p) & (1u << SIGKILL)); }
static int fence_use(struct uthread *t)                     /* 1: it may judge and use; 0: about to end */
{
    int at = -1;
#ifdef FENCE_NOUSE                                      /* as if this were not here */
    return 1;
#endif
    if (fence_mover == t) return 1;
    for (int i = 0; i < FENCE_USING; i++) if (fence_using[i] == t) return 1;
    while (fence_mover || fence_movers || fence_nusing == FENCE_USING) {
        if (fence_ending(t)) return 0;
        task_sleep_ms(1);
    }
    for (int i = 0; i < FENCE_USING && at < 0; i++) if (!fence_using[i]) at = i;
    fence_using[at] = t;
    fence_nusing++;
    return 1;
}
static void fence_used(struct uthread *t)                   /* its call is over, or the path cannot change */
{
    for (int i = 0; fence_nusing && i < FENCE_USING; i++) if (fence_using[i] == t) { fence_using[i] = 0; fence_nusing--; }
}
static int fence_link_turn(struct uthread *t)               /* 1: it may move and link; 0: about to end */
{
    fence_movers++;
    while (fence_mover || fence_nusing) {
        if (fence_ending(t)) { fence_movers--; return 0; }
        task_sleep_ms(1);
    }
    fence_movers--;
    fence_mover = t;
    return 1;
}
static long fence_disk(struct fence *f, uint64_t more);
static void fence_credit(struct fence *f, uint64_t less) { f->disk_used -= less < f->disk_used ? less : f->disk_used; }

/* at_path's last word on a path of a fenced program (its own thread's call, the number is still in rax).  abs becomes
 * the name to use */
static int fence_path(struct uthread *t, char *abs)
{
    struct fence *f = UFENCE(t->up);
    int how = HOW_STAT, last = 1;
    uint32_t fl = 0;
    long nr = (long)t->regs.rax;
    switch (nr) {
    case 2: fl = (uint32_t)UARG1(t); break;
    case 85: fl = O_CREAT | O_WRONLY | O_TRUNC; break;
    case 257: fl = (uint32_t)UARG2(t); break;
    case 6: case 89: case 267: last = 0; break;                         /* lstat, readlink */
    case 262: last = !(UARG3(t) & AT_SYMLINK_NOFOLLOW); break;
    case 332: last = !(UARG2(t) & AT_SYMLINK_NOFOLLOW); break;
    case 94: how = HOW_WRITE; last = 0; break;                          /* lchown, the link itself */
    case 260: how = HOW_WRITE; last = !(UARG4(t) & AT_SYMLINK_NOFOLLOW); break;     /* fchownat */
    case 4: case 21: case 269: case 439: case 80: case 137: break;      /* stat, access, chdir, statfs */
    case 82: case 83: case 84: case 87: case 88: case 258: case 263: case 264: case 266: case 316:
        how = HOW_CHANGE; last = 0; break;
    default: how = HOW_WRITE;                                           /* truncate, chmod, utimensat, and what comes later */
    }
    if (nr == 2 || nr == 85 || nr == 257) {
        int wr = !(fl & L_O_PATH) && (fl & O_ACCMODE) != O_RDONLY;
        how = wr || (fl & (O_CREAT | O_TRUNC)) ? HOW_WRITE : HOW_READ;
        last = !(fl & O_NOFOLLOW);
    }
    if (FBIG(f) && !fence_use(t)) return -EINTR;
    char *asked = kstrdup(abs);
    if (!asked) return -ENOMEM;
    int r = fence_tmp(f, abs);
    if (!r) r = fence_shm(f, abs);
    if (!r && !fence_below(abs, "/proc") && !fence_below(abs, "/dev")) {
        size_t known = 0;
        for (int i = 0; i < 3; i++) if (f->dir[i] && fence_below(abs, f->dir[i]) == 1) known = strlen(f->dir[i]) + 1;
        r = fence_real(abs, last, known);
    }
    if (FBIG(f)) {
        int own = 0;
        for (int i = 0; i < 3; i++) own |= f->dir[i] && fence_below(abs, f->dir[i]);
        if (!own) fence_used(t);
    }
    if (!r) {
        r = fence_judge(f, abs, how);
        if (r && FBIG(f) && (nr == 83 || nr == 258)) {                  /* mkdir -p of its own folder: "it is there", as stat says too */
            struct vfs_stat st;
            if (!fence_judge(f, abs, HOW_STAT) && !vfs_lstat(abs, &st)) { kmfree(asked); return -EEXIST; }
        }
        if (!r && (nr == 88 || nr == 266) && !FBIG(f)) r = -EPERM;                  /* no links: they lead others out */
        if (r && how != HOW_STAT && !fence_below(abs, "/proc") && !fence_below(abs, "/var/lib/devios/session"))
            fence_no(f, r, how == HOW_READ ? NO_OPEN : NO_WRITE, asked);
    }
    struct vfs_stat st;
    if (!r && (nr == 2 || nr == 85 || nr == 257) && how == HOW_WRITE && !fence_below(abs, "/dev") && !fence_below(abs, "/proc")) {
        if (!fence_turn(t, f)) { kmfree(asked); return -EINTR; }
        int e = vfs_lstat(abs, &st);
        if (e == -ENOENT && (fl & O_CREAT)) r = (int)fence_disk(f, FENCE_FILE);
        else if (!e && S_ISLNK(st.mode)) r = -ELOOP;                    /* O_NOFOLLOW */
        else if (!e && S_ISREG(st.mode) && st.size && (fl & O_TRUNC) && (fl & O_ACCMODE) != O_RDONLY &&
                 !(fl & (O_EXCL | O_DIRECTORY | L_O_PATH)) && !(r = vfs_truncate(abs, 0)))
            fence_credit(f, st.size);                                   /* emptied here: so it is certain that the room is free */
        f->turn = 0;
    }
    if (!r && (nr == 83 || nr == 258) && vfs_lstat(abs, &st) == -ENOENT) r = (int)fence_disk(f, FENCE_FILE);
    kmfree(asked);
#ifdef FENCE_SLOW                                       /* time between judging and using */
    if (FBIG(f) && !r) task_sleep_ms(FENCE_SLOW);
#endif
    return r;
}

/* ------------------------------------------------------------ the disk */
/* `more` bytes are to be written that were not there: 0 or -EDQUOT, -ENOSPC.  Every 16 MB the disk is asked how full
 * it is: the last part belongs to the owner */
#define EDQUOT 122
static long fence_disk(struct fence *f, uint64_t more)
{
    if (!more) return 0;
    if (more > f->disk || f->disk_used + more > f->disk) {
        char b[24];
        ksnprintf(b, sizeof b, "%llu MB", (unsigned long long)(f->disk >> 20));
        return fence_no(f, -EDQUOT, NO_DISK, b);
    }
    if (!f->disk_used || (f->disk_used >> 24) != ((f->disk_used + more) >> 24)) {
        struct vfs_statfs s;
        const char *d = f->dir[1] ? f->dir[1] : f->dir[2] ? f->dir[2] : f->dir[0];
        if (d && !vfs_statfs(d, &s) && s.blocks) {
            uint64_t all = s.blocks * s.bsize, left = s.bavail * s.bsize, keep = all / 16 < (256ull << 20) ? all / 16 : 256ull << 20;
            if (left < keep + more) return fence_no(f, -ENOSPC, NO_DISK, "the free space of the disk");
        }
    }
    f->disk_used += more;
    return 0;
}

/* does this process have the file open itself?  Then deleting it in /tmp frees nothing yet */
static int fence_has_open(const struct vfs_stat *st)
{
    struct vfs_stat s;
    for (int i = 0; i < PROC_FD_LIMIT; i++) {
        vfs_file *vf = p_file(i);
        struct pfile *pin = vf ? proc_fd_get(i) : 0;
        int is = pin && !vfs_fstat(vf, &s) && s.ino == st->ino && s.dev == st->dev;
        if (pin) proc_pfile_put(pin);
        if (is) return 1;
    }
    return 0;
}
/* a file that is about to lose its name: what comes back when it has.  On the disk that is all of it at once.  In /tmp open
 * files keep their room, so big ones count only when nobody can hold them */
static uint64_t fence_worth(struct fence *f, const char *p, struct vfs_stat *st)
{
    if (vfs_lstat(p, st) || (S_ISREG(st->mode) && st->nlink > 1)) return 0;
    if (!S_ISREG(st->mode)) return FENCE_FILE;
    return st->dev != fence_ram || st->size <= FENCE_SMALL || f->refs == 1 ? st->size + FENCE_FILE : 0;
}
/* it has lost it */
static void fence_gone(struct fence *f, const struct vfs_stat *st, uint64_t back)
{
    if (back && !(st->dev == fence_ram && S_ISREG(st->mode) && st->size > FENCE_SMALL && fence_has_open(st))) fence_credit(f, back);
}

static long fence_unlink(struct uthread *t, struct fence *f, long dirfd, uint64_t upath, int dir)
{
    char *a = kmalloc(VFS_PATH_MAX);
    if (!a) return -ENOMEM;
    int r = at_path(t, dirfd, upath, a, 0);
    if (!r && ux_shm_is(a)) r = dir ? -ENOTDIR : (int)ux_shm_unlink(a);
    else if (!r && !fence_turn(t, f)) r = -EINTR;
    else if (!r) {
        struct vfs_stat st;
        uint64_t back = fence_worth(f, a, &st);
        r = dir ? vfs_rmdir(a) : vfs_unlink(a);
        if (!r) fence_gone(f, &st, back);
        f->turn = 0;
    }
    kmfree(a);
    return r;
}

/* open files and mappings go on under the new name */
static void fence_renamed(struct fence *f, const struct vfs_stat *st, const char *to)
{
    for (struct fence_name *n = fence_names; n; ) {
        if (n->v && n->dev == st->dev && n->ino == st->ino && strcmp(n->path, to)) {
            if (fence_note(0, n->v, st->dev, st->ino, to)) break;
            n = fence_names;
        } else n = n->next;
    }
    if (f->refs > 1 || fence_has_open(st)) fence_note(f, 0, st->dev, st->ino, to);
}

/* a large program's: its target is read here once, and that is what the link gets */
static long fence_symlink(struct uthread *t, struct fence *f, uint64_t uto, long dirfd, uint64_t upath)
{
    char *a = kmalloc(2 * VFS_PATH_MAX), *to = a + VFS_PATH_MAX;
    struct vfs_stat st;
    if (!a) return -ENOMEM;
    long r = ustr_in(t->up->mm, to, uto, VFS_PATH_MAX, 1);
    r = r == -EFAULT ? r : r < 0 ? -ENAMETOOLONG : 0;
    if (!r && !fence_link_turn(t)) r = -EINTR;
    else if (!r) {
        r = at_path(t, dirfd, upath, a, 0);
        if (!r && !fence_link_ok(f, a, to)) r = fence_no(f, -EPERM, NO_WRITE, "a link that could lead out");
        if (!r && !fence_turn(t, f)) r = -EINTR;
        else if (!r) {
            r = !vfs_lstat(a, &st) ? -EEXIST : fence_disk(f, FENCE_FILE);
            if (!r && (r = vfs_symlink(to, a))) fence_credit(f, FENCE_FILE);
            f->turn = 0;
        }
        fence_mover = 0;
    }
    kmfree(a);
    return r;
}

/* files only: a folder says -EXDEV, and mv, shutil.move and the like copy it then.  (A folder with an old link in it,
 * moved into place between the look at a path and its use, would be a way out.) */
static long fence_rename1(struct uthread *t, struct fence *f, long d1, uint64_t u1, long d2, uint64_t u2, int keep)
{
    char *a = kmalloc(2 * VFS_PATH_MAX), *b = a + VFS_PATH_MAX;
    if (!a) return -ENOMEM;
    struct vfs_stat sa, sb;
    int r = at_path(t, d1, u1, a, 0);
    if (!r) r = at_path(t, d2, u2, b, 0);
    if (!r) r = vfs_lstat(a, &sa);
    if (!r && FBIG(f) && (S_ISDIR(sa.mode) || S_ISLNK(sa.mode))) {      /* fence_link_ok */
        int ia = 0, ib = 0, da = fence_deep(f, a, &ia), db = fence_deep(f, b, &ib);
        if (!da || ia != ib || db < da) r = -EXDEV;
        if (!r && S_ISLNK(sa.mode)) {                                   /* one from before, by somebody outside, may lead anywhere: it stays where it is */
            char *to = kzalloc(VFS_PATH_MAX);
            if (!to || vfs_readlink(a, to, VFS_PATH_MAX - 1) < 0 || !fence_link_ok(f, b, to)) r = -EXDEV;
            kmfree(to);
        }
    }
    if (!r && keep && !vfs_lstat(b, &sb)) r = -EEXIST;
    if (!r && S_ISDIR(sa.mode) && !FBIG(f)) r = -EXDEV;
    if (!r && S_ISLNK(sa.mode) && !FBIG(f)) r = (int)fence_no(f, -EPERM, NO_WRITE, a);
    if (!r && !fence_turn(t, f)) r = -EINTR;
    else if (!r) {
        uint64_t back = fence_worth(f, b, &sb);
        if (back && sa.ino == sb.ino && sa.dev == sb.dev) back = 0;
        r = vfs_rename(a, b);
        if (!r) fence_gone(f, &sb, back);
        if (!r && sa.dev != fence_ram) fence_renamed(f, &sa, b);
        f->turn = 0;
    }
    kmfree(a);
    return r;
}

static long fence_rename(struct uthread *t, struct fence *f, long d1, uint64_t u1, long d2, uint64_t u2, uint64_t how)
{
    if (!FBIG(f)) return fence_rename1(t, f, d1, u1, d2, u2, 0);
    if (how & ~1ull) return -EINVAL;                    /* two names exchanged: linux.ko cannot, and one of the two would come to lie less deep */
    if (!fence_link_turn(t)) return -EINTR;
    long r = fence_rename1(t, f, d1, u1, d2, u2, (int)how);
    fence_mover = 0;
    return r;
}

static long fence_truncate(struct uthread *t, struct fence *f, int fd, uint64_t upath, uint64_t len)
{
    struct vfs_stat st;
    if ((int64_t)len < 0) return -EINVAL;
    char *a = 0, *who = 0;
    vfs_file *vf = 0;
    struct pfile *pin = 0;
    long r;
    if (upath) {
        if (!(a = kmalloc(VFS_PATH_MAX))) return -ENOMEM;
        r = at_path(t, AT_FDCWD, upath, a, 0);
    } else {
        pin = proc_fd_get(fd);
        vf = p_file(fd);
        r = vf ? 0 : pin ? -EINVAL : -EBADF;
        who = vf ? fence_who(fd) : 0;
    }
    if (!r && !fence_turn(t, f)) r = -EINTR;
    else if (!r) {
        r = vf && !fence_still(f, vf, who) ? -ESTALE : a ? vfs_stat(a, &st) : vfs_fstat(vf, &st);
        uint64_t more = !r && S_ISREG(st.mode) && len > st.size ? len - st.size : 0;
        if (more) r = fence_disk(f, more);
        if (!r && (r = a ? vfs_truncate(a, len) : vfs_ftruncate(vf, len))) fence_credit(f, more);
        else if (!r && S_ISREG(st.mode) && len < st.size) {
            fence_credit(f, st.size - len);
            if (vf) sm_truncated(fd, vf, st.size, len);                 /* wine-files */
        }
        f->turn = 0;
    }
    if (pin) proc_pfile_put(pin);
    kmfree(who);
    kmfree(a);
    return r;
}

/* the next n bytes for fd (off -1: where it stands; else for vf), at most a piece.  Into a file they go here; NEED: go on
 * with p_write, which finds what was looked at here: another thread may give the number a new meaning only while this
 * one waits, so the yield p_write may owe is taken first.  What an app prints into the system's log is cut to 8 KB at
 * once and 1 KB a second then: it may not push everything else out.  The rest counts as written */
static long fence_write(struct uthread *t, int fd, vfs_file *vf, const char *kb, uint64_t n, int64_t off)
{
    struct fence *f = UFENCE(t->up);
    struct vfs_stat st;
    p_write(-1, "", 0);
    if (off < 0) vf = p_file(fd);
    else if (vf && p_file(fd) != vf) return -EBADF;
    if (!vf || proc_fd_kind(fd) != 1) return NEED;
    struct pfile *pin = off < 0 ? proc_fd_get(fd) : 0;
    char *who = fence_who(fd);
    long r = vfs_fstat(vf, &st) ? -EIO : 0;
    if (!r && (S_ISREG(st.mode) || !st.mode)) {
        uint64_t paid = 0;
        if (!fence_turn(t, f)) r = -EINTR;
        else if (!fence_still(f, vf, who)) r = -ESTALE;
        while (!r) {
            if (vfs_fstat(vf, &st)) { r = -EIO; break; }
            if (off < 0 && p_file(fd) != vf) { r = -EBADF; break; }
            uint64_t at = off >= 0 ? (uint64_t)off : (proc_fd_getflags(fd) & O_APPEND) ? st.size : (uint64_t)p_lseek(fd, 0, SEEK_CUR);
            if (at + n < at || (int64_t)(at + n) < 0) { r = -EFBIG; break; }
            uint64_t grow = at + n > st.size ? at + n - st.size : 0;
            if (grow <= paid) break;                                    /* and nobody was let in since that was counted */
            if (!(r = fence_disk(f, grow - paid))) paid = grow;
        }
        if (r == -EINTR) goto out;
        if (!r) r = off < 0 ? vfs_write(vf, kb, n) : vfs_pwrite(vf, kb, n, (uint64_t)off);
        if (r < 0) fence_credit(f, paid);
        f->turn = 0;
        goto out;
    }
    if (!r) r = NEED;
    if (r == NEED && S_ISCHR(st.mode)) {
        char b[24];
        if (proc_fd_path(fd, b, sizeof b) || (strcmp(b, "/dev/applog") && strcmp(b, "/dev/wlapplog"))) goto out;
        uint64_t now = clock_ms();
        f->out_room += (int64_t)(now - f->out_ms);
        f->out_ms = now;
        if (f->out_room > 8192) f->out_room = 8192;
        if (f->out_room < (int64_t)(n < 8192 ? n : 8192)) r = (long)n;
        else f->out_room -= (int64_t)n;
    }
out:
    if (pin) proc_pfile_put(pin);
    kmfree(who);
    return r;
}

/* open("/proc/self/fd/N"): a new number for the same file, which may do what fd N may and no more */
static int fence_reopen(int fd, int flags)
{
    int has = proc_fd_getflags(fd) & O_ACCMODE, want = flags & O_ACCMODE;
    return has != O_RDWR && want != has;
}

/* fchmod, futimens: the file system goes by the name the file was opened with */
static long fence_fdattr(const char *p)
{
    struct uthread *t = ux_cur();
    struct fence *f = t ? UFENCE(t->up) : 0;
    return f && fence_judge(f, p, HOW_WRITE) ? fence_no(f, -EACCES, NO_WRITE, p) : 0;
}

/* ------------------------------------------------------------ memory */
/* what an area counts: all of it when the app can use it, whether it has or not, and three pages for the tables that
 * lead to it.  Not: a memory file's pages (counted once, with the file) and the file cache's, which the system takes
 * back when it needs them */
static uint64_t fence_area(const struct vma *v)
{
    uint64_t base = 3 * PAGE_SIZE;
    if (!v->prot) return base;
    if (v->file && v->file->ops == &mf_vops && (v->flags & VM_SHARED)) return base;
    if (v->file && v->file->ops == &fc_vops && !(v->prot & PROT_WRITE)) return base;
    if (v->file && v->file->ops == &sm_vops) return base + ((struct smap *)v->file)->npages * PAGE_SIZE;     /* all of the file is in memory */
    return base + (v->end - v->start);
}
static uint64_t fence_areas(struct mm *mm)
{
    uint64_t n = 0;
    kspin_lock(&mm->lock);
    for (struct vma *v = mm->vmas; v; v = v->next) n += fence_area(v);
    kspin_unlock(&mm->lock);
    return n;
}
static uint64_t fence_mm(struct uproc *up) { return up->mm ? up->sa[0].restorer + fence_areas(up->mm) : 0; }
static uint64_t fence_mem_used(struct fence *f)
{
    uint64_t n = 0;
    for (struct uproc *up = ux_all; up; up = up->next_all) {
        if (UFENCE(up) != f || !up->mm) continue;
        struct uproc *o = ux_all;
        while (o != up && (UFENCE(o) != f || o->mm != up->mm)) o = o->next_all;
        if (o == up) n += fence_mm(up);                                 /* a vfork child has its parent's */
    }
    kspin_lock(&fence_lock);
    for (struct fence_mf *x = fence_mfs; x; x = x->next) if (x->f == f) n += x->bytes;
    kspin_unlock(&fence_lock);
    return n;
}
/* discord-perf: what fence_mem_used and fence_wide counted, for a while.  Both walk areas: fence_mem_used every area of every
 * process of the app, fence_wide every area of one, and mmap, mprotect, madvise, mremap and brk ask at each call, with the
 * kernel's lock.  Discord (7 processes, thousands of areas each) spent 0.8 ms in each of these calls, 5.5 s of CPU 0 in
 * 30 s on the test laptop.  Now a count stands for FMC_MS, with what was let in since then added: the sum can only be more
 * than the truth (what was given back comes off at the next count), and a call that does not fit counts again before it says
 * no. Keyed by the fence and its leader's pid, by the mm and its id; fence_free forgets its own. */
#define FMC_N   8
#define FMC_MS  200
static struct fmc { struct fence *f; int pid; uint64_t used, at_ms; } fmc_tab[FMC_N];
static struct fwc { struct mm *mm; uint32_t id; int n; uint64_t span, at_ms; } fwc_tab[FMC_N];
static uint64_t fmc_hits, fmc_counts;

static struct fmc *fmc_of(struct fence *f, uint64_t now)
{
    for (int i = 0; i < FMC_N; i++)
        if (fmc_tab[i].f == f && fmc_tab[i].pid == f->pid) return now - fmc_tab[i].at_ms < FMC_MS ? &fmc_tab[i] : 0;
    return 0;
}
static void fmc_put(struct fence *f, uint64_t used, uint64_t now)
{
    struct fmc *c = &fmc_tab[0];
    for (int i = 0; i < FMC_N; i++) {
        if (fmc_tab[i].f == f && fmc_tab[i].pid == f->pid) { c = &fmc_tab[i]; break; }
        if (fmc_tab[i].at_ms < c->at_ms) c = &fmc_tab[i];
    }
    c->f = f;
    c->pid = f->pid;
    c->used = used;
    c->at_ms = now;
}
static int fence_perf_text(char *b, size_t cap)        /* /proc/cpustat */
{
    return ksnprintf(b, cap, "fence memory checks: %llu from the kept count, %llu counted\n",
                     (unsigned long long)fmc_hits, (unsigned long long)fmc_counts);
}
static void fmc_forget(struct fence *f)
{
    for (int i = 0; i < FMC_N; i++) if (fmc_tab[i].f == f) memset(&fmc_tab[i], 0, sizeof fmc_tab[i]);
}

static long fence_mem(struct fence *f, uint64_t more, uint64_t less)
{
    uint64_t now = clock_ms() | 1;
    struct fmc *c = more <= f->mem && !less ? fmc_of(f, now) : 0;
    if (c && c->used + more <= f->mem) {
        c->used += more;
        fmc_hits++;
        return 0;
    }
    uint64_t have = more > f->mem ? 0 : fence_mem_used(f);
    fmc_counts++;
    if (more <= f->mem && have - (less < have ? less : have) + more <= f->mem) {
        fmc_put(f, have - (less < have ? less : have) + more, now);
        return 0;
    }
    if (more <= f->mem) fmc_put(f, have, now);
    char b[24];
    ksnprintf(b, sizeof b, "%llu MB", (unsigned long long)(f->mem >> 20));
    return fence_no(f, -ENOMEM, NO_MEM, b);
}

/* 1: it has all the addresses it may have.  mprotect looks at every page of an area, used or not, and other calls at every
 * area for each page: with terabytes, or a hundred thousand areas, a single call would keep the kernel for minutes */
static int fence_wide(struct mm *mm, uint64_t more)
{
    struct uthread *t = ux_cur();
    int n = 0, big = t && FENCED(t) && FWIDE(UFENCE(t->up));
    uint64_t now = clock_ms() | 1, span = 0;
    struct fwc *c = &fwc_tab[0];                    /* discord-perf: see fmc_tab; each call counts as two more areas (a split) */
    for (int i = 0; i < FMC_N; i++) {
        if (fwc_tab[i].mm == mm && fwc_tab[i].id == mm->id) { c = &fwc_tab[i]; break; }
        if (fwc_tab[i].at_ms < c->at_ms) c = &fwc_tab[i];
    }
    if (c->mm == mm && c->id == mm->id && now - c->at_ms < FMC_MS &&
        (big ? c->n + 2 <= BIG_AREAS : c->span + more <= FENCE_SPACE && c->n + 2 <= FENCE_AREAS)) {
        c->n += 2;
        c->span += more;
        fmc_hits++;
        return 0;
    }
    kspin_lock(&mm->lock);
    for (struct vma *v = mm->vmas; v; v = v->next, n++) span += v->end - v->start;
    kspin_unlock(&mm->lock);
    fmc_counts++;
    c->mm = mm;
    c->id = mm->id;
    c->n = n + 2;
    c->span = span + more;
    c->at_ms = now;
    more += span;
    return big ? n > BIG_AREAS : more > FENCE_SPACE || n > FENCE_AREAS;
}
static long fence_no_space(struct fence *f) { return fence_no(f, -ENOMEM, NO_MEM, "8192 MB of addresses"); }

static long fence_mmap(struct uthread *t, struct fence *f)
{
    uint64_t len = page_up(UARG1(t)), cost;
    uint32_t prot = (uint32_t)UARG2(t) & 7, fl = (uint32_t)UARG3(t);
    int fd = (int)UARG4(t);
    if (!len || len > USER_TOP) return NEED;                            /* mmap says what is wrong */
    if (fence_wide(t->up->mm, len)) return fence_no_space(f);
    cost = prot ? len : 0;
    if (cost && !(fl & MAP_ANONYMOUS)) {
        struct vfs_stat st;
        vfs_file *vf = p_file(fd);
        int acc = proc_fd_getflags(fd) & O_ACCMODE;
        if (proc_fd_ops(fd, 0) == &memfd_ops) { if (fl & MAP_SHARED) cost = 0; }
        else if (!(prot & PROT_WRITE) && acc == O_RDONLY && len < FC_MAX_PAGES * PAGE_SIZE) cost = 0;
        else if ((fl & MAP_SHARED) && acc == O_RDWR && vf && !vfs_fstat(vf, &st) && st.size > cost) cost = page_up(st.size);  /* sm_open */
    }
    long r = fence_mem(f, 3 * PAGE_SIZE + cost, 0);
    return r ? r : NEED;
}

/* munmap: a hole in an area makes two of it */
static long fence_unmap(struct uthread *t)
{
    struct mm *mm = t->up->mm;
    uint64_t a = UARG0(t);
    kspin_lock(&mm->lock);
    struct vma *v = mm_vma(mm, a);
    int hole = v && v->start < a && v->end > a + page_up(UARG1(t));
    kspin_unlock(&mm->lock);
    return hole && fence_wide(mm, 0) ? -ENOMEM : NEED;
}

/* madvise(DONTNEED), area by area: mm_discard goes through what is not mapped page by page */
static long fence_discard(struct uthread *t)
{
    struct mm *mm = t->up->mm;
    uint64_t a = UARG0(t), e = a + page_up(UARG1(t));
    if ((int)UARG2(t) != 4) return NEED;
    if ((a & 0xFFF) || e < a || e > USER_TOP) return -EINVAL;
    while (a < e && !t->dead && !t->up->exiting) {
        uint64_t s = 0, n = 0;
        kspin_lock(&mm->lock);
        for (struct vma *v = mm->vmas; v && v->start < e && !n; v = v->next)
            if (v->end > a) { s = v->start > a ? v->start : a; n = (v->end < e ? v->end : e) - s; }
        kspin_unlock(&mm->lock);
        if (!n) break;
        if (n > FENCE_PIECE) n = FENCE_PIECE;
        int r = mm_discard(mm, s, n);
        if (r) return r;
        if ((a = s + n) < e) task_yield();
    }
    return 0;
}

/* mprotect.  Writing into a shared area that was mapped for reading is refused: that page is every program's (the
 * clock's page, the compositor's keymap).  Memory that was used and then closed or made read-only is still there: its
 * size goes to restorer, for good */
static long fence_protect(struct uthread *t, struct fence *f)
{
    struct mm *mm = t->up->mm;
    uint64_t a = UARG0(t), e = a + page_up(UARG1(t)), more = 0, less = 0;
    uint32_t prot = (uint32_t)UARG2(t) & 7;
    int bad = 0;
    if (e < a) return NEED;
    kspin_lock(&mm->lock);
    for (struct vma *v = mm->vmas; v; v = v->next) {
        if (v->end <= a || v->start >= e) continue;
        if ((prot & PROT_WRITE) && (v->flags & VM_SHARED) && !(v->prot & PROT_WRITE)) bad = 1;
        struct vma n = *v;
        if (n.start < a) n.start = a;
        if (n.end > e) n.end = e;
        uint64_t was = fence_area(&n);
        n.prot = prot;
        uint64_t is = fence_area(&n);
        if (is > was) more += is - was; else less += was - is;
    }
    kspin_unlock(&mm->lock);
    if (bad) return fence_no_nr(f, -EACCES, NO_CALL, 10, 0);
    if (fence_wide(mm, 0)) return fence_no_space(f);
    long r = more ? fence_mem(f, more, 0) : 0;
    if (r) return r;
    t->up->sa[0].restorer += less;
    while (e - a > FENCE_PIECE) {
        if ((r = mm_protect(mm, a, FENCE_PIECE, prot))) return r;
        a += FENCE_PIECE;
        task_yield();
    }
    return mm_protect(mm, a, e - a, prot);
}

static long fence_remap(struct uthread *t, struct fence *f)
{
    struct mm *mm = t->up->mm;
    uint64_t olen = page_up(UARG1(t)), nlen = page_up(UARG2(t)), more = 0;
    if (nlen <= olen || nlen > USER_TOP) return NEED;
    if (fence_wide(mm, nlen - olen)) return fence_no_space(f);
    kspin_lock(&mm->lock);
    struct vma *v = mm_vma(mm, UARG0(t));
    if (v) {
        struct vma n = *v;
        n.start = 0;
        n.end = nlen - olen;
        more = fence_area(&n);
    }
    kspin_unlock(&mm->lock);
    long r = more ? fence_mem(f, more, 0) : 0;
    return r ? r : NEED;
}

/* a memory file changes its size */
static int fence_memfd(struct memfd *m, uint64_t size)
{
    struct uthread *t = fences ? ux_cur() : 0;
    struct fence *f = t ? UFENCE(t->up) : 0;
    uint64_t want = page_up(size), had = 0;
    struct fence_mf *x;
    kspin_lock(&fence_lock);
    for (x = fence_mfs; x && x->m != m; x = x->next) { }
    if (x) had = x->bytes;
    kspin_unlock(&fence_lock);
    if (!x && !f) return 0;                                             /* somebody else's */
    if (f && want > had) {
        long r = fence_mem(f, want - had, 0);
        if (r) return (int)r;
    }
    if (!x) {
        if (!(x = kmalloc(sizeof *x))) return -ENOMEM;
        x->m = m;
        x->f = f;
        kspin_lock(&fence_lock);
        x->next = fence_mfs;
        fence_mfs = x;
        kspin_unlock(&fence_lock);
    }
    x->bytes = want;
    return 0;
}
static void fence_memfd_gone(struct memfd *m)                          /* any CPU */
{
    struct fence_mf *x = 0;
    if (!__atomic_load_n(&fence_mfs, __ATOMIC_ACQUIRE)) return;
    kspin_lock(&fence_lock);
    for (struct fence_mf **p = &fence_mfs; *p; p = &(*p)->next) if ((*p)->m == m) { x = *p; *p = x->next; break; }
    kspin_unlock(&fence_lock);
    kmfree(x);
}

/* ------------------------------------------------------------ programs */
static int fence_runs(struct fence *f, const char *real)
{
    for (int i = 0; i < 4; i++) if (f->exec[i] && !strcmp(real, f->exec[i])) return 1;
    return f->dir[0] && fence_below(real, f->dir[0]) == 1;              /* the project's: what is no ELF file falls out later */
}

static long fence_exec(struct uthread *t, char *path, size_t cap)
{
    struct fence *f = UFENCE(t->up);
    if (FBIG(f) && !fence_use(t)) return -EINTR;                        /* until its file is loaded */
    char *b = kmalloc(VFS_PATH_MAX);
    if (!b) return -ENOMEM;
    int r = p_abspath(path, b, VFS_PATH_MAX);
    if (!r) r = fence_tmp(f, b);
    if (!r) r = fence_real(b, 1, 0);
    if (!r && !fence_runs(f, b)) {
        struct vfs_stat st;                                             /* a search along $PATH: "not there", where it may look */
        r = !fence_judge(f, b, HOW_STAT) && vfs_lstat(b, &st) ? -ENOENT : (int)fence_no(f, -EACCES, NO_START, path);
    }
    if (!r && strlen(b) >= cap) r = -ENAMETOOLONG;
    if (!r) strlcpy(path, b, cap);
    kmfree(b);
    return r;
}
static long fence_exec_elf(struct uthread *t, int kind, char *full)
{
    /* kind 0 and 2 would leave the Linux layer, and with it the fence */
    return kind == 3 ? fence_exec(t, full, VFS_PATH_MAX) : fence_no(UFENCE(t->up), -EACCES, NO_START, full);
}

/* a program's headers, before a byte of it is loaded into mm; interp "" when these are the interpreter's own */
static int fence_elf(struct mm *mm, const struct phdr *ph, int n, const char *interp)
{
    struct uthread *t = ux_cur();
    if (!t || !FENCED(t)) return 0;
    struct fence *f = UFENCE(t->up);
    uint64_t need = STACK_SIZE + 3 * PAGE_SIZE + fence_areas(mm);
    for (int i = 0; i < n; i++)
        if (ph[i].type == PT_LOAD) need += ph[i].memsz < MMAP_TOP ? page_up(ph[i].memsz) + 4 * PAGE_SIZE : MMAP_TOP;
    long r = fence_mem(f, need, t->up->mm && t->up->mm->users == 1 ? fence_mm(t->up) : 0);
    if (r || !*interp) return (int)r;
    char *b = kmalloc(VFS_PATH_MAX);
    if (!b) return -ENOMEM;
    r = p_abspath(interp, b, VFS_PATH_MAX);
    if (!r) r = fence_real(b, 1, 0);
    if (!r && !fence_below(b, "/lib") && !fence_below(b, "/usr/lib") && !(f->dir[0] && fence_below(b, f->dir[0])))
        r = fence_no(f, -EACCES, NO_START, interp);
    kmfree(b);
    return (int)r;
}

static long fence_clone(struct uthread *t, uint64_t flags)
{
    struct fence *f = UFENCE(t->up);
    int n = 0;
    if (!f->leader) return -EAGAIN;
    for (struct uproc *up = ux_all; up; up = up->next_all) if (UFENCE(up) == f) n += up->nthreads;
    if (n >= f->nproc) {
        char b[24];
        ksnprintf(b, sizeof b, "%d threads", f->nproc);
        return fence_no(f, -EAGAIN, NO_THREADS, b);
    }
    return flags & CLONE_VM ? 0 : fence_mem(f, fence_mm(t->up), 0);
}
static void fence_born(struct uproc *up)
{
    up->sa[0].mask = 0;
    UFENCE(up)->refs++;
}
static void fence_started(struct uproc *parent, int pid)
{
    if (!UFENCE(parent)->leader) proc_kill(pid, SIGKILL);               /* the app ended while this one was being made */
}

/* the parent of a vfork waits inside linux.ko until its child starts a program, and an update of linux.ko waits for the
 * parent (and wakes it ten times a second): a child that has not started one by then is ended.  w: two zeros at first */
static void fence_vfork(int pid, uint64_t *w)
{
    uint64_t now = clock_ms();
    if (!w[0]++) w[1] = now;
    if (w[0] > 15 && now - w[1] > 1500) proc_kill(pid, SIGKILL);
}

static void fence_free(struct fence *f)
{
    fmc_forget(f);
    for (struct fence **p = &fences; *p; p = &(*p)->next) if (*p == f) { *p = f->next; break; }
    for (;;) {                                                          /* memory files the compositor still has: nobody's */
        struct fence_mf *x = 0;
        kspin_lock(&fence_lock);
        for (struct fence_mf **p = &fence_mfs; *p; p = &(*p)->next) if ((*p)->f == f) { x = *p; *p = x->next; break; }
        kspin_unlock(&fence_lock);
        if (!x) break;
        kmfree(x);
    }
    fence_forget(f, 0);
    if (f->rep) proc_pfile_put(f->rep);
    if (FBIG(f)) ux_shm_end(f->pid);                       /* nobody else can say these names */
    for (int i = 0; i < 3; i++) kmfree(f->dir[i]);
    for (int i = 0; i < 4; i++) kmfree(f->exec[i]);
    kmfree(f);
}
static void fence_drop(struct uproc *up)
{
    struct fence *f = UFENCE(up);
    if (!f) return;
    up->sa[0].handler = 0;
    if (f->leader == up) {
        f->leader = 0;
        for (struct uproc *o = ux_all; o; o = o->next_all) if (UFENCE(o) == f && o->p) proc_kill(proc_pid(o->p), SIGKILL);
    }
    if (--f->refs <= 0) fence_free(f);
}

/* ------------------------------------------------------------ signals and groups */
static long fence_kill(struct uthread *t, struct fence *f, long nr)
{
    int pid = (int)UARG0(t), sig = (int)UARG1(t);
    if (nr == 234) { pid = (int)UARG1(t); sig = (int)UARG2(t); }
    if (sig < 0 || sig > 31) return NEED;
    if (nr != 62) {
        for (struct uthread *u = t->up->threads; u; u = u->next) if (u->tid == pid) return NEED;      /* its own thread */
        if (pid <= 0) return -EINVAL;
        if (nr == 234 && (int)UARG0(t) != pid) return -ESRCH;
    }
    /* a stopped program waits inside linux.ko, and an update of it would wait for the program */
    if (sig >= 19 && sig <= 22) return fence_no(f, -EPERM, NO_SIGNAL, "to stop a program");
    if (pid > 0) {
        struct uproc *up = fence_up(pid);
        if (up && UFENCE(up) == f) return NEED;
        long e = proc_kill(pid, 0);
        return e ? e : fence_no_nr(f, -EPERM, NO_SIGNAL, pid, 0);
    }
    int self = 0, n = 0;
    uint64_t g = pid == 0 ? t->up->sa[0].flags : (uint64_t)-(int64_t)pid;
    for (struct uproc *up = ux_all; up; up = up->next_all) {
        if (UFENCE(up) != f || !up->p || (pid != -1 && up->sa[0].flags != g)) continue;
        if (up == t->up) { self = pid != -1; continue; }
        if (!proc_kill(proc_pid(up->p), sig)) n++;
    }
    if (self && !proc_kill(proc_pid(t->p), sig)) n++;
    return n ? 0 : -ESRCH;
}

static long fence_setpgid(struct uthread *t, struct fence *f)
{
    int pid = (int)UARG0(t) ? (int)UARG0(t) : proc_pid(t->p), g = (int)UARG1(t) ? (int)UARG1(t) : pid, ok = g == pid;
    struct uproc *who = fence_up(pid);
    if (!who || UFENCE(who) != f) return proc_kill(pid, 0) ? -ESRCH : -EPERM;
    for (struct uproc *up = ux_all; up; up = up->next_all) if (UFENCE(up) == f && up->sa[0].flags == (uint64_t)g) ok = 1;
    if (!ok || g < 0) return -EPERM;
    int r = p_setpgid(pid, g);
    if (!r) who->sa[0].flags = (uint64_t)g;
    return r;
}

/* ------------------------------------------------------------ devices */
static long fence_ioctl(struct fence *f, int fd, uint32_t req)
{
    char b[24];
    int kind = proc_fd_kind(fd);
    if (!kind) return -EBADF;
    if (req == 0x541B || req == 0x5421 || req == 0x5450 || req == 0x5451) return NEED;     /* FIONREAD FIONBIO FIONCLEX FIOCLEX */
    if (kind == 4) {
        if (req == 0x5411 || req == 0x8905) return NEED;                /* SIOCOUTQ, SIOCATMARK */
        return (req & 0xFF00) == 0x8900 ? fence_no_nr(f, -EPERM, NO_DEVICE, req, 1) : -ENOTTY;    /* the network cards */
    }
    if (kind == 3) {
        switch (req) {
        case 0x5401: case 0x5402: case 0x5403: case 0x5404: case 0x802C542A: case 0x402C542B: case 0x402C542C: case 0x402C542D:
        case 0x5413: case 0x540F: return NEED;                          /* its modes, its size, who is in front */
        }
        return fence_no_nr(f, -EPERM, NO_DEVICE, req, 1);
    }
    if (kind == 1 && !proc_fd_path(fd, b, sizeof b) && !strcmp(b, SND_DEV)) {
        switch (req) {
        case SNDIO_INFO: case SNDIO_STREAM: case SNDIO_WRITE: case SNDIO_POS: case SNDIO_STOP: case SNDIO_FLAGS: case SNDIO_EVENT:
            return NEED;
        case 0x5401: return -ENOTTY;
        }
        return fence_no_nr(f, -EPERM, NO_DEVICE, req, 1);
    }
    if (kind == 1 && FGPU(f) && !proc_fd_path(fd, b, sizeof b)) {         /* gpu-unified: a render node, a dma-buf */
        uint32_t n = req & 0xFF, ty = req >> 8 & 0xFF;
        if (fence_render(b)) return ty == 'd' && fence_drm(n) ? NEED : req == 0x5401 ? -ENOTTY : fence_no_nr(f, -EACCES, NO_DEVICE, req, 1);
        if (fence_dri_share(b)) return (ty == 'b' && n <= 3) || (ty == '>' && (n == 3 || n == 4)) ? NEED : -ENOTTY;    /* DMA_BUF_IOCTL_*, SYNC_IOC_MERGE, _FILE_INFO */
    }
    int alsa = kind == 1 && FBIG(f) && !proc_fd_path(fd, b, sizeof b) ? fence_alsa(b) : 0;
    uint32_t nr = req & 0xFF, type = req >> 8 & 0xFF;
    if (alsa == 1 && type == 'U') {                                     /* controls: looking only.  No lock, no value, no other card's power */
        switch (nr) {
        case 0x00: case 0x01: case 0x10: case 0x11: case 0x12: case 0x16: case 0x1A: case 0x20: case 0x30: case 0x31: case 0x32: case 0x40: case 0xD1: return NEED;
        }
        return fence_no_nr(f, -EPERM, NO_DEVICE, req, 1);
    }
    if (alsa > 1 && type == 'A' && (nr < 0x50 || nr == 0x50 + (uint32_t)(alsa == 3))) return NEED;      /* its own stream, 50 writes and 51 reads; not tying it to another one */
    if (kind == 1 && FBIG(f) && !proc_fd_path(fd, b, sizeof b) && fence_cam(b))
        return type == 'V' && fence_v4l(nr) ? NEED : type == 'V' && (nr == 28 || nr == 72 || nr == 73) ? -EINVAL : req == 0x5401 ? -ENOTTY : fence_no_nr(f, -EPERM, NO_DEVICE, req, 1);
    if (alsa) return req == 0x5401 ? -ENOTTY : fence_no_nr(f, -EPERM, NO_DEVICE, req, 1);
    return -ENOTTY;
}

/* ------------------------------------------------------------ sockets */
/* the app that a new socket counts for (usock.kernel): the pid of the process that walked in, 0 = no fenced one */
static int fence_owner(void)
{
    struct uthread *t = fences ? ux_cur() : 0;
    return t && FENCED(t) ? UFENCE(t->up)->pid : 0;
}
/* may it have that many pipes and sockets more? */
static int fence_links(struct fence *f, int more, int socks)
{
    void *o;
    for (int i = 0; i < PROC_FD_LIMIT; i++) {
        int k = proc_fd_kind(i);
        if (k == 2 || (k == 4 && proc_fd_ops(i, &o) == &sock_ops)) more++;
    }
    for (struct usock *s = socks ? all_socks : 0; s; s = s->next_all) if (s->kernel == f->pid) socks++;     /* the desktop's ends have none */
    return FBIG(f) ? more <= BIG_LINKS && socks <= BIG_SOCKS : more <= FENCE_LINKS && socks <= FENCE_SOCKS;
}
static int fence_net(struct fence *f)
{
    int own = 0, all = 0;
    for (struct usock *s = all_socks; s; s = s->next_all) if (s->kernel && is_inet(s)) { all++; own += s->kernel == f->pid; }
    return FBIG(f) ? own < BIG_NET : own < FENCE_NET && all < FENCE_NET_ALL;
}
/* the network's sockets are few, and one that was closed keeps its place until the other side has said so too */
static int fence_net_full(void)
{
    if (mod_symbol("netp_sock_grows")) return 0;                 /* socks-grow: net.ko makes more when they are taken */
    int (*used)(void) = (int (*)(void))mod_symbol("netp_sock_count");
    return used && used() >= FENCE_NET_USED;
}
/* a connection to the internet that a program waits for: another task makes it.  A new version of linux.ko waits until
 * nobody is inside and wakes everybody ten times a second: after a while of that it is as if a signal had come (the
 * connection goes on, poll tells) */
static long fence_connecting(struct usock *s)
{
    for (int woken = 0; s->conn_task; ) {
        int r = ux_wait(&s->q, 0);
        if (r == -EINTR || r == -EAGAIN) return -EINTR;
        if (s->conn_task && ++woken > 15) return -EINTR;
    }
    if (s->state == ST_CONNECTED) return 0;
    int e = s->err ? s->err : ECONNREFUSED;
    s->err = 0;
    return -e;
}
static int fence_watches(int pid)
{
    struct uproc *up = pid > 0 ? fence_up(pid) : 0;
    return up && !up->exiting && !UFENCE(up) && up->sa[0].mask == (uint64_t)pid;
}
static int fence_public(uint32_t a)
{
    static const uint32_t no[][2] = {
        { 0x00000000, 8 }, { 0x0A000000, 8 }, { 0x64400000, 10 }, { 0x7F000000, 8 }, { 0xA9FE0000, 16 }, { 0xAC100000, 12 },
        { 0xC0000000, 24 }, { 0xC0000200, 24 }, { 0xC0A80000, 16 }, { 0xC6120000, 15 }, { 0xC6336400, 24 }, { 0xCB007100, 24 },
        { 0xE0000000, 3 } };
    for (unsigned i = 0; i < sizeof no / sizeof no[0]; i++) if (!((a ^ no[i][0]) >> (32 - no[i][1]))) return 0;
    for (int i = 0; i < net_if_count(); i++) {                          /* and not its own network, whatever numbers that has */
        struct net_ifinfo in;
        if (!net_if_info(i, &in) && in.configured && (a == in.addr || (in.netmask && !((a ^ in.addr) & in.netmask)))) return 0;
    }
    return 1;
}
static int fence_resolver(uint32_t a)
{
    struct net_ifinfo in;
    for (int i = 0; a && i < net_if_count(); i++)
        if (!net_if_info(i, &in) && in.configured && (in.dns[0] == a || in.dns[1] == a)) return 1;
    return 0;
}

/* every address a fenced program hands over: bind (how 1: it asks for any name), connect, sendto, sendmsg */
static int fence_addr(struct uthread *t, struct usock *s, const struct saddr *a, int bind, long how)
{
    struct fence *f = UFENCE(t->up);
    char b[160];
    if (s->family == AF_UNIX) {
        if (!bind && !a->kind) return 0;
        ksnprintf(b, sizeof b, "%s%.107s", a->kind == 2 ? "@" : "", how == 1 ? "" : a->name);
        if (FBIG(f) && bind && a->kind == 1 && a->name[0] == '/' && fence_use(t)) {     /* a socket in its own folder, under its real name; its own processes may connect */
            char *p = kmalloc(VFS_PATH_MAX);
            int ok = 0;
            if (p && !p_abspath(a->name, p, VFS_PATH_MAX) && !fence_real(p, 1, 0) && !strcmp(p, a->name))
                for (int i = 0; i < 3; i++) ok |= f->dir[i] && fence_below(p, f->dir[i]) == 1;
            kmfree(p);
            if (ok) return 0;
        }
        if (bind) return (int)fence_no(f, -EACCES, NO_LISTEN, b);
        struct usock *l = unix_lookup(a, 0);
        if (FBIG(f) && l && fence_kin(f, l->kernel)) return 0;
        if ((f->flags & DVFP_WAYLAND) && s->type != SOCK_DGRAM) {
            if (l && l->state == ST_LISTEN && fence_watches(l->pid)) return 0;
            if (!l && a->kind == 1 && fence_below(a->name, "/run/user")) return -ECONNREFUSED;       /* dv-compositor starts again */
        }
        return (int)fence_no(f, -EACCES, NO_CONNECT, b);
    }
    if (bind) {
        if (a->kind == 3 && (ip_any(a->ip) || FBIG(f)) && !a->port) return 0;
        if (a->kind == 3 && (f->flags & DVFP_NET)) return 0;     /* net-all: a program on the network may also listen on a port */
        ksnprintf(b, sizeof b, "port %u", a->port);
        return (int)fence_no(f, -EACCES, NO_LISTEN, b);
    }
    if (!a->kind) return 0;
    if (!ip_mapped(a->ip) && !ip_any(a->ip) && !ip_is_loop6(a->ip) && (a->ip[0] & 0xE0) == 0x20) return -ENETUNREACH;   /* no such network here */
    /* net-all ("all my apps have to be allowed to use networking", "same deal with linux apps"):  Without DVFP_NET nothing changes: no
     * network at all */
    if (f->flags & DVFP_NET) return s->ns < 0 && fence_net_full() ? -ENOBUFS : 0;
    uint32_t v4 = ip_mapped(a->ip) ? ip_v4(a->ip) : 0;
    if ((f->flags & DVFP_NET) && v4 && (fence_public(v4) || (a->port == 53 && fence_resolver(v4))))
        return s->ns < 0 && fence_net_full() ? -ENOBUFS : 0;
    if (ip_mapped(a->ip)) {
        char ip[20];
        net_format_ip(v4, ip, sizeof ip);
        ksnprintf(b, sizeof b, "%s port %u", ip, a->port);
    } else ksnprintf(b, sizeof b, "this computer or its network, port %u", a->port);
    return (int)fence_no(f, -EACCES, NO_CONNECT, b);
}

/* two programs' sockets are about to be joined: 1 = no.  The other side asks DVF_ASK about the pid it finds in s.  That
 * is the one of the process that walked in: it lives as long as anybody does who can have this socket, so its number
 * cannot be another program's by then */
static int fence_net_here(struct usock *l)                    /* net-all: the listener is a fenced program's that may use the network */
{
    for (struct fence *f = l->kernel ? fences : 0; f; f = f->next) if (f->pid == l->kernel) return (f->flags & DVFP_NET) != 0;
    return 0;
}
static int fence_apart(struct usock *s, struct usock *l)
{
    struct uthread *t = fences ? ux_cur() : 0;
    if (is_inet(s) && (t && FENCED(t) ? (UFENCE(t->up)->flags & DVFP_NET) && (!l->kernel || fence_net_here(l)) : fence_net_here(l))) return 0;
                                                                 /* net-all: over the network (TCP/UDP, also to this computer) a program on the network meets any
                                                                  * program outside and any other one on the network; files' sockets (AF_UNIX) stay apart */
    if (!t || !FENCED(t)) return fences && l->kernel != 0;              /* nobody outside talks to a large program's own sockets */
    if (s->family == AF_UNIX && FWIDE(UFENCE(t->up)) && fence_kin(UFENCE(t->up), l->kernel)) return 0;      /* the name was judged by fence_addr */
    if (s->family != AF_UNIX || !(UFENCE(t->up)->flags & DVFP_WAYLAND) || !fence_watches(l->pid)) return 1;
    s->pid = UFENCE(t->up)->pid;
    return 0;
}
/* gpu-unified: an open file of the program that runs is a card's dma-buf (or sync_file) */
static int fence_dri_file(struct pfile *f)
{
    char b[40];
    int is = 0;
    for (int i = 0; i < PROC_FD_LIMIT && !is; i++) {
        struct pfile *g = proc_fd_get(i);
        is = g == f && proc_pfile_kind(f) == 1 && !proc_fd_path(i, b, sizeof b) && fence_dri_share(b);
        if (g) proc_pfile_put(g);
    }
    return is;
}
/* open files go to dv-compositor only (a window's memory, a clipboard pipe): in flight they are in no table */
static int fence_may_pass(struct usock *s, struct pfile **fds, int n)
{
    struct uthread *t = ux_cur();
    void *o;
    if (FBIG(UFENCE(t->up)) && s->peer && s->family == AF_UNIX && fence_kin(UFENCE(t->up), s->peer->kernel)) return 1;     /* among its own processes */
    int ok = s->peer && s->family == AF_UNIX && fence_watches(s->peer_pid);
    for (int i = 0; i < n && ok; i++) {                                 /* a socket in a socket in a socket: closing the first closes all, each inside the other */
        const struct kobj_ops *ops = proc_pfile_ops(fds[i], &o);
        if (ops == &sock_ops || ops == &epoll_ops) ok = 0;
        else if (proc_pfile_kind(fds[i]) == 1 && !(FGPU(UFENCE(t->up)) && fence_dri_file(fds[i]))) ok = 0;   /* nor a file: who maps it there asks nobody.  A card's dma-buf, a window's picture (gpu-unified), may go */
    }
    if (ok) return 1;
    const char *what = "a file", *to = !s->peer ? "over a socket without a peer" : s->family != AF_UNIX ? "over a network socket" :
                       fence_watches(s->peer_pid) ? "to the desktop" : "to a program outside";
    for (int i = 0; i < n; i++) {                                       /* chrome-fix: what, and to whom */
        const struct kobj_ops *ops = proc_pfile_ops(fds[i], &o);
        if (ops == &sock_ops) what = "a socket";
        else if (ops == &epoll_ops) what = "an epoll";
    }
    char b[96];
    ksnprintf(b, sizeof b, "%s %s", what, to);
    fence_no(UFENCE(t->up), -EPERM, NO_PASS, b);
    return 0;
}
/* a memory file that comes in is another program's, often every program's (the keymap): for reading only */
static int fence_got_fd(struct usock *s, int fd, int cloexec)
{
    if (FBIG(UFENCE(ux_cur()->up)) && !fence_watches(s->peer_pid)) return fd;     /* from one of its own */
    if (proc_fd_ops(fd, 0) != &memfd_ops) return fd;
    int n = (int)ux_fd_reopen(fd, O_RDONLY, cloexec);
    p_close(fd);
    return n;
}

/* ------------------------------------------------------------ epoll and timers */
/* one more file for an epoll: 1 = no.  Every file that closes anywhere is looked for in all of them, and an epoll in an
 * epoll in an epoll is looked through by a function that calls itself */
static int fence_crowd(struct epoll *ep, struct pfile *f)
{
    void *in = 0, *o;
    int n = 0;
    if (proc_pfile_ops(f, &in) == &epoll_ops)
        for (struct epitem *i = all_items; i; i = i->gnext)
            if (proc_pfile_ops(i->f, &o) == &epoll_ops && (o == ep || i->ep == in)) return 1;
    for (int i = 0; i < PROC_FD_LIMIT; i++) {
        struct epoll *e = proc_fd_obj(i, &epoll_ops);
        if (e) n += e->n;
    }
    return n >= FENCE_EPOLL;
}
/* a timerfd wants one of the core's timers: 1 = it gets one, else its reader looks at the clock itself (tfd_slow) */
static int fence_timer(int fenced)
{
    if (!fenced) return 1;
    if (fence_ktimers >= FENCE_TIMERS) return 0;
    fence_ktimers++;
    return 1;
}
static void fence_timer_back(int fenced) { if (fenced && fence_ktimers > 0) fence_ktimers--; }

/* ------------------------------------------------------------ the calls */
/* on an AP, without the kernel lock: only what looks at the program itself */
static int fence_fast(struct uthread *t)
{
    switch (t->regs.rax) {
    case 202: case 229: case 96: case 201: case 35: case 230: case 39: case 186: case 110: case 24: case 14: case 102: 
    case 104: case 107: case 108: case 218: case 158: return 1;
    case 228: return (int)UARG0(t) >= 0;                                /* below 0: another process's time */
    /* what these answer without the kernel's lock is about a socket or an eventfd that the program has, and the old way judged it (ln_note, ask_note) */
    case 0: case 1: case 7: case 44: case 45: case 46: return fence_lane(t);
    case 232: case 281: case 271: return fence_lane(t);                 /* smp-linux: waits on its pipes, sockets and eventfds (ux_lane_poll.c) */
    }
    return 0;
}
/* smp-linux: Discord and Chrome (DVFP_BIG: never what a model wrote) took the kernel's lock for every wait, send and
 * receive between their own processes.  Their calls 0, 1, 7, 44-46, 232, 281 and 271 go through fence_call unchanged (NEED), so the lanes
 * judge the same fds the old way judged; still it is more code that such a program can reach without the lock, so only on request:
 * "2" into /proc/lanes (ln_big), "1" is as before */
static int fence_lane(struct uthread *t) { const struct fence *f = UFENCE(t->up); return ln_big && FBIG(f); }

/* the open file that a call is about: it stays open until the call is over, as on Linux.  Without that a thread that waits
 * in a call holds on to memory that is no longer there once another one has closed the file */
static struct pfile *fence_pin(struct uthread *t, long nr)
{
    switch (nr) {
    case 0: case 1: case 5: case 8: case 16: case 17: case 18: case 19: case 20: case 32: case 33: case 42: case 43: case 44:
    case 45: case 46: case 47: case 48: case 49: case 50: case 51: case 52: case 54: case 55: case 72: case 73: case 74: case 75:
    case 77: case 81: case 91: case 93: case 138: case 187: case 217: case 221: case 232: case 233: case 254: case 255: case 280:
    case 281: case 285: case 286: case 287: case 288: case 289: case 292: case 295: case 296: case 299: case 306: case 307: case 441:
        return proc_fd_get((int)UARG0(t));
    case 9: return UARG3(t) & MAP_ANONYMOUS ? 0 : proc_fd_get((int)UARG4(t));
    }
    return 0;
}

/* NEED: the call goes its way (a path in it meets fence_path, an address fence_addr); anything else is its answer */
static long fence_call(struct uthread *t, long nr, struct pfile **pin)
{
    struct fence *f = UFENCE(t->up);
    uint64_t a0 = UARG0(t), a1 = UARG1(t), a2 = UARG2(t);
    int fd = (int)a0;
    *pin = fence_pin(t, nr);
    if (nr == 5 || (nr == 8 && a2 > 1) || (nr == 262 && (UARG3(t) & AT_EMPTY_PATH)) || (nr == 332 && (a2 & AT_EMPTY_PATH))) {
        long r = fence_look(f, fd);
        if (r) return r;
    }
    switch (nr) {
    /* reading, writing, looking */
    case 0: case 1: case 2: case 3: case 4: case 5: case 6: case 7: case 8: case 17: case 18: case 19: case 20: case 21:
    case 23: case 32: case 33: case 72: case 73: case 74: case 75: case 79: case 80: case 81: case 83: case 85: case 86:
    case 89: case 90: case 92: case 93: case 94: case 132: case 137: case 138: case 217: case 221: case 187:
    case 235: case 257: case 258: case 260: case 262: case 265: case 267: case 268: case 269: case 270: case 271:
    case 91: case 280: case 285: case 292: case 295: case 296: case 332: case 436: case 439:
    /* memory that only gets less, locks, time, itself */
    case 14: case 24: case 26: case 27: case 35: case 39: case 96: case 97: case 99: case 98: case 100: case 102:
    case 104: case 107: case 108: case 110: case 140: case 141: case 142: case 143: case 144: case 145: case 146: case 147:
    case 157: case 158: case 160: case 186: case 201: case 202: case 203: case 204: case 218: case 229: case 230: case 237:
    case 238: case 239: case 273: case 302: case 309: case 312: case 318: case 324: case 334:
    case 188: case 189: case 190: case 191: case 192: case 193: case 194: case 195: case 196: case 197: case 198: case 199:
    /* signals to handle, processes to start and wait for (ux_clone, ux_execve ask again) */
    case 13: case 15: case 34: case 127: case 130: case 131: case 56: case 57: case 58: case 59: case 60: case 61: case 231:
    case 247: case 434: case 435: case 63: case 95: case 105: case 106: case 111: case 113: case 114: case 115: case 117:
    case 118: case 119: case 120: case 121: case 124: case 251: case 252:
    /* epoll, eventfd, timerfd, signalfd, memfd, inotify (which sees nothing) */
    case 213: case 232: case 233: case 253: case 254: case 255: case 281: case 282: case 283: case 284: case 286: case 287:
    case 289: case 290: case 291: case 294: case 319: case 441:
    /* sockets it has */
    case 42: case 43: case 44: case 45: case 46: case 47: case 48: case 49: case 51: case 52: case 54: case 55: case 288: case 299:
    case 307:
        return NEED;
    case 9: return fence_mmap(t, f);
    case 11: return fence_unmap(t);
    case 28: return fence_discard(t);
    case 10: return fence_protect(t, f);
    case 12: return a0 > t->up->mm->brk && a0 < MMAP_TOP && fence_mem(f, a0 - t->up->mm->brk + PAGE_SIZE, 0) ? (long)t->up->mm->brk : NEED;
    case 25: return fence_remap(t, f);
    case 16: return fence_ioctl(f, fd, (uint32_t)a1);
    case 22: case 293: return fence_links(f, 2, 0) ? NEED : -EMFILE;
    case 53: return fence_links(f, 2, 2) ? NEED : -EMFILE;
    case 41:
        if (a0 == AF_INET || a0 == AF_INET6) {
            if (!(f->flags & DVFP_NET)) return fence_no(f, -EACCES, NO_NET, 0);
            if (((a1 & 15) != SOCK_STREAM && (a1 & 15) != SOCK_DGRAM) || a2 == 1 || a2 == 58) {
                char b[64];
                ksnprintf(b, sizeof b, "socket family %d type %d protocol %d", (int)a0, (int)(a1 & 15), (int)a2);
                return fence_no(f, -EPERM, NO_CALL, b);
            }
            if (!fence_net(f)) return -EMFILE;
        }
        return fence_links(f, 1, 1) ? NEED : -EMFILE;
    case 50: {
        struct usock *s = proc_fd_obj(fd, &sock_ops);
        return FBIG(f) && s && s->family == AF_UNIX ? NEED : fence_no(f, -EACCES, NO_LISTEN, 0); }
    case 88: case 266: return !FBIG(f) ? NEED : fence_symlink(t, f, a0, nr == 88 ? AT_FDCWD : (long)(int)a1, nr == 88 ? a1 : a2);     /* NEED: fence_path says no */
    case 125: case 126: return FBIG(f) ? NEED : -ENOSYS;                /* capget, capset: Chromium's helpers give their rights away */
    case 40: return -EINVAL;                    /* sendfile: programs read and write then.  (Into a full pipe it waits, and no
                                                 * new version of linux.ko gets in; so do preadv2 and pwritev2: not there) */
    case 62: case 200: case 234: return fence_kill(t, f, nr);
    case 109: return fence_setpgid(t, f);
    case 112: {
        int r = p_setsid();
        if (r > 0) t->up->sa[0].flags = (uint64_t)r;
        return r; }
    case 228: {                                                         /* another process's clock */
        struct uproc *up = (int)a0 < 0 ? fence_up(~((int)a0 >> 3)) : t->up;
        return (int)a0 < 0 && ((int)a0 >> 3) != -1 && (!up || UFENCE(up) != f) ? -EINVAL : NEED; }
    case 76: return fence_truncate(t, f, -1, a0, a1);
    case 77: return proc_fd_ops(fd, 0) == &memfd_ops ? NEED : fence_truncate(t, f, fd, 0, a1);
    case 84: return fence_unlink(t, f, AT_FDCWD, a0, 1);
    case 87: return fence_unlink(t, f, AT_FDCWD, a0, 0);
    case 263: return fence_unlink(t, f, (long)(int)a0, a1, (a2 & AT_REMOVEDIR) != 0);
    case 82: return fence_rename(t, f, AT_FDCWD, a0, AT_FDCWD, a1, 0);
    case 264: case 316: return fence_rename(t, f, (long)(int)a0, a1, (long)(int)a2, UARG3(t), nr == 316 ? (uint32_t)UARG4(t) : 0);
    case 162: return 0;                                                 /* sync: the disk's time is everybody's */
    case 306: return proc_fd_kind(fd) ? 0 : -EBADF;
    case 1024: {                                                        /* dv_spawn starts a process without the mark */
        char p[200];
        if (ustr_in(t->up->mm, p, a0, sizeof p, 1) < 0) p[0] = 0;
        return fence_no(f, -EPERM, NO_START, p); }
    /* ptrace, pivot_root, chroot, acct, settimeofday, mount, umount, swapon, swapoff, reboot, host and domain name, I/O ports,
     * modules, clock_settime, kexec, unshare, perf, open_by_handle_at, setns, process_vm_*, bpf, mknod, the fence */
    case 101: case 133: case 155: case 159: case 161: case 163: case 164: case 165: case 166: case 167: case 168: case 169:
    case 170: case 171: case 172: case 173: case 174: case 175: case 176: case 227: case 246: case 259: case 272: case 298:
    case 304: case 305: case 308: case 310: case 311: case 313: case 320: case 321: case DV_SYS_FENCE:
        return fence_no_nr(f, -EPERM, NO_CALL, nr, 0);
    }
    return fence_no_nr(f, -ENOSYS, NO_CALL, nr, 0);                     /* chrome-fix: one that has no rule here, said by its number too */
}

/* ------------------------------------------------------------ walking in */
static int fence_folder(const char *in, char **out)
{
    if (!*in) return 0;
    if (*in != '/') return -EINVAL;
    char *b = kmalloc(VFS_PATH_MAX);
    if (!b) return -ENOMEM;
    struct vfs_stat st;
    int r = p_abspath(in, b, VFS_PATH_MAX);
    if (!r) r = fence_real(b, 1, 0);
    if (!r) r = vfs_stat(b, &st);
    if (!r && !S_ISDIR(st.mode)) r = -ENOTDIR;
    if (!r && (!strchr(b + 1, '/') || (!strncmp(b, "/home/", 6) && !strchr(b + 6, '/')))) r = -EINVAL;     /* a whole home, a whole /var */
    for (int i = 0; !r && fence_sys_dirs[i]; i++) if (fence_below(b, fence_sys_dirs[i])) r = -EINVAL;
    if (!r && !(*out = kstrdup(b))) r = -ENOMEM;
    kmfree(b);
    return r;
}

static int fence_asker(const char *exe)                    /* who asks says the kernel: the file that this process was started from */
{
    char *me = kmalloc(VFS_PATH_MAX);
    int is = me && ux_own_who(me, VFS_PATH_MAX) == 1 && !strcmp(me, exe);
    kmfree(me);
    return is;
}
static long fence_fill(struct fence *f, const struct dvf_policy *p)
{
    char *b;
    int r = 0;
    if (p->size != sizeof *p || (p->flags & ~127u) || p->mem_mb > (1u << 20) || p->nproc > 4096 || p->disk_mb > (1u << 20)) return -EINVAL;
    if ((p->flags & DVFP_GPU) && !(p->flags & DVFP_BIG)) return -EPERM;           /* gpu-unified: the card for known makers' programs only */
    if (!memchr(p->project, 0, sizeof p->project) || !memchr(p->data, 0, sizeof p->data) || !memchr(p->tmp, 0, sizeof p->tmp)) return -EINVAL;
    if ((p->flags & DVFP_BIG) && !fence_asker(FENCE_BIG_BY) && !fence_asker(FENCE_BIG_BY2) && !fence_asker(FENCE_BIG_BY3) && !fence_asker(FENCE_BIG_BY4))
        return -EPERM;
    f->ver = FENCE_VER;
    f->size = sizeof *f;
    f->flags = p->flags;
    f->mem = (uint64_t)(p->mem_mb ? p->mem_mb : DVF_MEM_MB) << 20;
    f->disk = (uint64_t)(p->disk_mb ? p->disk_mb : DVF_DISK_MB) << 20;
    f->nproc = (int)(p->nproc ? p->nproc : DVF_NPROC);
    f->out_room = 8192;
    if ((r = fence_folder(p->project, &f->dir[0])) || (r = fence_folder(p->data, &f->dir[1])) || (r = fence_folder(p->tmp, &f->dir[2]))) return r;
    if (!(b = kmalloc(VFS_PATH_MAX))) return -ENOMEM;
    for (int i = 0; i < 4 && !r; i++) {
        if (!memchr(p->exec[i], 0, sizeof p->exec[i]) || (p->exec[i][0] && p->exec[i][0] != '/')) r = -EINVAL;
        if (r || !p->exec[i][0]) continue;
        if (!(r = p_abspath(p->exec[i], b, VFS_PATH_MAX)) && !(r = fence_real(b, 1, 0)) && !(f->exec[i] = kstrdup(b))) r = -ENOMEM;
    }
    for (int i = 0; i < 3 && !r; i++) {                                 /* 0, 1, 2 stay: nothing that is a file of the system's */
        int k = proc_fd_kind(i);
        if (k == 4 || (k == 3 && !(f->flags & DVFP_TTY))) r = -EBADF;
        if (k == 1 && (proc_fd_path(i, b, VFS_PATH_MAX) || (strcmp(b, "/dev/null") && strcmp(b, "/dev/applog") && strcmp(b, "/dev/wlapplog")))) r = -EBADF;
    }
    if (!r && p->report_fd != -1) {
        if (p->report_fd < 3 || proc_fd_kind(p->report_fd) != 2 || (proc_fd_getflags(p->report_fd) & O_ACCMODE) != O_WRONLY) r = -EBADF;
        else f->rep = proc_fd_get(p->report_fd);
    }
    if (!r && !(r = p_getcwd(b, VFS_PATH_MAX))) {                       /* it starts in a folder of its own */
        int in = 0;
        for (int i = 0; i < 3; i++) in |= f->dir[i] && fence_below(b, f->dir[i]);
        const char *d = f->dir[0] ? f->dir[0] : f->dir[1] ? f->dir[1] : f->dir[2] ? f->dir[2] : "/";
        if (!in) r = p_chdir(d);
    }
    kmfree(b);
    return r;
}

static long fence_enter(struct uthread *t, uint64_t upol)
{
    struct uproc *up = t->up;
    if (clock_ms() < fence_not_before) return -EAGAIN;
    struct vfs_stat root, ram;
    if (vfs_stat("/", &root)) return -EIO;
    fence_ram = !vfs_stat("/tmp", &ram) && ram.dev != root.dev ? ram.dev : ~0u;
    if (up->nthreads > 1 || up->mm->users > 1) return -EBUSY;
    struct dvf_policy *p = kmalloc(sizeof *p);
    struct fence *f = kzalloc(sizeof *f);
    long r = !p || !f ? -ENOMEM : ucopy_in(up->mm, p, upol, 4, 1) ? -EFAULT : p->size != sizeof *p ? -EINVAL :
             ucopy_in(up->mm, p, upol, sizeof *p, 1) ? -EFAULT : fence_fill(f, p);
    if (!r && (up->nthreads > 1 || up->mm->users > 1)) r = -EBUSY;      /* fence_fill may have slept */
    if (r) { kmfree(p); if (f) fence_free(f); return r; }
    for (int i = 3; i < PROC_FD_LIMIT; i++) if (proc_fd_kind(i)) proc_fd_cloexec(i, 1);
    f->pid = proc_pid(t->p);
    f->leader = up;
    f->refs = 1;
    f->next = fences;
    fences = f;
    up->sa[0].flags = (uint64_t)p_getpgrp();
    up->sa[0].restorer = up->sa[0].mask = 0;
    up->sa[0].handler = (uint64_t)(uintptr_t)f;
    klog(KLOG_INFO, "fence: pid %d is inside%s", f->pid, f->flags & DVFP_NET ? ", with the internet" : "");
    kmfree(p);
    return 0;
}

static long fence_sys(struct uthread *t)
{
    int pid = (int)UARG1(t);
    switch ((int)UARG0(t)) {
    case DVF_ENTER: return fence_enter(t, UARG1(t));
    case DVF_ASK: {
        struct uproc *up = fence_up(pid);
        return up ? UFENCE(up) != 0 : pid <= 0 || proc_kill(pid, 0) != 0; }     /* no Linux program: not fenced, or gone */
    case DVF_WHO: {
        struct uproc *up = fence_up(pid);
        return up && UFENCE(up) ? UFENCE(up)->pid : 0; }
    case DVF_WATCH: t->up->sa[0].mask = (uint64_t)proc_pid(t->p); return 0;
    }
    return -EINVAL;
}

/* ------------------------------------------------------------ a new version of linux.ko */
/* The next version may be one from before the fence, and any version finishes the calls that wait at its gate before it
 * looks at a signal.  So all fenced programs are held still while one version replaces the other:
 *  - SIGKILL is pending, and no thread enters user mode with that; those that are there are fetched out first;
 *  - a call that waits gets a number that no version has (the upper half of rax; the core takes the lower one when it
 *    lets a call run again), and rip points nowhere (a thread on its way to user mode on CPU 0 looks at no signal).
 * A version that knows this fence takes all of it back before anything can run, and the programs notice nothing.  With any
 * other one they end, and the last call of each thread says ENOSYS.  After a crash nobody has held them: init does it then,
 * and they end too, so the call that crashed is never made twice.
 * sa[0].mask: 1 it is held, 2 the same, and somebody had killed it before; a parked thread's kick is 2 when it is ours. */
#define FENCE_CALL (0x8F3C0000ull << 32)
#define FENCE_STILL (1ull << 63)
static uint64_t fence_shut[64];                   /* a struct fence that lets nothing through; its own size, so it never holds up an update */
_Static_assert(sizeof(struct fence) <= sizeof fence_shut, "fence_shut");

/* threads that are in user mode on another CPU, or on their way there */
static int fence_running(int fetch)
{
    int n = 0;
    for (struct uproc *up = ux_all; up; up = up->next_all) {
        if (!UFENCE(up) || !up->p) continue;
        for (struct uthread *t = up->threads; t; t = t->next) {
            if (t->where != T_AP || __atomic_load_n(&t->parked, __ATOMIC_ACQUIRE)) continue;
            n++;
            if (fetch) sched_kick(t);
        }
    }
    return n;
}

/* the caller has the kernel lock, the gate is shut, and nothing here gives up the CPU: until the next version's init
 * only user mode on other CPUs goes on */
static void fence_hold(void)
{
    int n = 0, out;
    uint64_t t0 = clock_us(), last = t0;
#ifdef FENCE_NOHOLD                               /* a test build: what gets out when they are only killed */
    for (struct uproc *up = ux_all; up; up = up->next_all) if (UFENCE(up) && up->p) proc_kill(proc_pid(up->p), SIGKILL);
    return;
#endif
    for (struct uproc *up = ux_all; up; up = up->next_all) {
        if (!UFENCE(up) || !up->p) continue;
        uint32_t *pend = proc_sigpend_ptr(up->p);
        if (!up->sa[0].mask) up->sa[0].mask = *pend & (1u << SIGKILL) ? 2 : 1;
        __atomic_or_fetch(pend, 1u << SIGKILL, __ATOMIC_SEQ_CST);
        for (struct uthread *t = up->threads; t; t = t->next) {
            int had = t->kick;
            if (t->where == T_CPU0) continue;
            sched_kick(t);                        /* a parked one stays: an older version wakes it when the gate opens */
            if (t->parked && !had) t->kick = 2;
        }
        n++;
    }
    if (!n) return;
    while ((out = fence_running(0)) && clock_us() - t0 < 2000000) {
        if (clock_us() - last >= 1000) { fence_running(1); last = clock_us(); }     /* it was just entering, and the kick missed it */
        __asm__ volatile ("pause");
    }
    for (struct uproc *up = ux_all; up; up = up->next_all) {
        if (!UFENCE(up) || !up->p) continue;
        for (struct uthread *t = up->threads; t; t = t->next) {
            if (t->parked) continue;
            t->regs.rip |= FENCE_STILL;
            if (t->regs.vec == UV_SYSCALL && !(t->regs.rax >> 32)) t->regs.rax |= FENCE_CALL;
        }
    }
    klog(out ? KLOG_ERR : KLOG_INFO, "fence: %d program%s held in %llu us%s", n, n == 1 ? "" : "s", (unsigned long long)(clock_us() - t0),
         out ? ", but a CPU does not answer" : "");
}
static void fence_release(struct uproc *up)
{
    if (!up->sa[0].mask) return;
    for (struct uthread *t = up->threads; t; t = t->next) {
        if (t->parked) {
            if (t->kick == 2) t->kick = 0;
            continue;
        }
        t->regs.rip &= ~FENCE_STILL;
        if (t->regs.rax >> 32 == FENCE_CALL >> 32) t->regs.rax = (uint32_t)t->regs.rax;
    }
    if (up->sa[0].mask == 1 && up->p) __atomic_and_fetch(proc_sigpend_ptr(up->p), ~(1u << SIGKILL), __ATOMIC_SEQ_CST);
    up->sa[0].mask = 0;
}

/* the first thing init does */
static void fence_back(struct module *self)
{
    int why = mod_live_reason(self), had = fence_here, ends = 0;
    fence_here = FENCE_VER;
    if (why == 2) fence_lock.locked = 0;
    if (had != FENCE_VER) { fences = 0; fence_mfs = 0; }                /* there was none, or one that this version cannot read */
    ((struct fence *)fence_shut)->refs = 1 << 30;
    ((struct fence *)fence_shut)->logged = ~0u;
    for (struct uproc *up = ux_all; up; up = up->next_all) {
        if (!UFENCE(up)) continue;
        if (had == FENCE_VER && why != 2) { fence_release(up); continue; }
        if (had != FENCE_VER) up->sa[0].handler = (uint64_t)(uintptr_t)fence_shut;
        ends++;
    }
    if (ends) fence_hold();
    if (why && !had) fence_not_before = clock_ms() + FENCE_WAIT_MS;     /* the one before may come back (module.c: 60 s) */
    if (why == 2 && ends) fence_not_before = clock_ms() + FENCE_CRASH_MS;
}
