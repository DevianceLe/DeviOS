/* ux_lock.c -- locks of files (part of linux.ko, linux_mod.c includes it).
 *
 * fcntl's F_OFD_SETLK, F_OFD_SETLKW and F_OFD_GETLK.  A lock belongs to an open file (struct pfile: what dup and fork
 * share), for a range of the file's bytes, and goes with the last descriptor of it (kobj_file_gone), so also with a program that
 * dies.  QEMU keeps two of itself from one image with these.
 * a process's own locks (F_SETLK, F_SETLKW, F_GETLK; the F_*64 numbers are the same on x86-64) and flock(), as Linux
 * has them (docs/locks.md).  Until then every one was granted and F_GETLK said "nobody": two Firefoxes took one profile
 * (.parentlock), and each moved the other's cookie database aside as damaged.
 * All of it runs in tasks on CPU 0 and does not sleep between a look and its change, so it needs no lock of its own. */
#ifndef ENOLCK
#define ENOLCK 37
#endif
#define FLK_MAX  4096                   /* of the whole system */
#define FLK_FILE 256                    /* of one open file */
#define FLK_END  0x7fffffffffffffffll

struct flk { struct flk *next; struct pfile *f; uint64_t ino, a, b; uint32_t dev; int wr; };       /* bytes a to b - 1 */
static struct flk *flk_all;
static int flk_n;

/* the other two kinds, in their own list (flk_all keeps its form: a swap of linux.ko adopts it).  PLK_POSIX: the
 * owner is the process (struct uproc), its locks go when it closes any descriptor of the file (plk_closing), execs past a
 * close-on-exec one (plk_exec) and at its end (plk_up_gone); a child of fork has none.  PLK_FLOCK: the owner is the open file
 * (struct pfile), the whole file, goes with the last descriptor (flk_gone).  POSIX and OFD locks meet each other; flock() meets
 * only flock(), as on Linux.  The kind PLK_OFD only asks (lk_block): those stay in flk_all */
#define PLK_MAX   4096                  /* of the whole system */
#define PLK_FILE  256                   /* of one owner on one file */
#define PLK_OFD   0
#define PLK_POSIX 1
#define PLK_FLOCK 2
struct plk { struct plk *next; const void *own; uint64_t ino, a, b; uint32_t dev; int16_t kind, wr; int32_t pid; };
static struct plk *plk_all;
static int plk_n;
struct lk_who { uint64_t a, b; int wr, pid; };

static void flk_free(struct flk **pp) { struct flk *l = *pp; *pp = l->next; kmfree(l); flk_n--; }
static void plk_free(struct plk **pp) { struct plk *l = *pp; *pp = l->next; kmfree(l); plk_n--; }
/* the last descriptor of f is gone (ux_event.c calls it): its OFD locks and its flock() */
static void flk_gone(struct pfile *f)
{
    for (struct flk **pp = &flk_all; *pp;) if ((*pp)->f == f) flk_free(pp); else pp = &(*pp)->next;
    for (struct plk **pp = &plk_all; *pp;) if ((*pp)->kind == PLK_FLOCK && (*pp)->own == f) plk_free(pp); else pp = &(*pp)->next;
}
static struct flk *flk_new(const struct flk *l, uint64_t a, uint64_t b)
{
    struct flk *n = flk_n < FLK_MAX ? kmalloc(sizeof *n) : 0;
    if (!n) return 0;
    *n = *l;
    n->a = a;
    n->b = b;
    n->next = flk_all;
    flk_all = n;
    flk_n++;
    return n;
}
static struct plk *plk_new(const struct plk *l, uint64_t a, uint64_t b)
{
    struct plk *n = plk_n < PLK_MAX ? kmalloc(sizeof *n) : 0;
    if (!n) return 0;
    *n = *l;
    n->a = a;
    n->b = b;
    n->next = plk_all;
    plk_all = n;
    plk_n++;
    return n;
}
static int plk_same(const struct plk *l, const struct plk *w) { return l->kind == w->kind && l->own == w->own && l->ino == w->ino && l->dev == w->dev; }
/* a process's lock whose owner ended without plk_up_gone (no such way is known: a guard) */
static int plk_alive(const struct plk *l)
{
    if (l->kind != PLK_POSIX) return 1;
    for (const struct uproc *u = ux_all; u; u = u->next_all)
        if (u == l->own) return u->p && proc_pid(u->p) == l->pid;
    return 0;
}
/* somebody else's lock that w cannot be beside: its range, kind and process (-1: an open file's) */
static int lk_block(const struct plk *w, struct lk_who *who)
{
    if (w->kind != PLK_FLOCK)
        for (struct flk *l = flk_all; l; l = l->next)
            if ((const void *)l->f != w->own && l->ino == w->ino && l->dev == w->dev && l->a < w->b && w->a < l->b && (l->wr || w->wr)) {
                if (who) { who->a = l->a; who->b = l->b; who->wr = l->wr; who->pid = -1; }
                return 1;
            }
    int kind = w->kind == PLK_FLOCK ? PLK_FLOCK : PLK_POSIX;
    for (struct plk **pp = &plk_all; *pp;) {
        struct plk *l = *pp;
        if (l->kind == kind && l->own != w->own && l->ino == w->ino && l->dev == w->dev && l->a < w->b && w->a < l->b && (l->wr || w->wr)) {
            if (!plk_alive(l)) { plk_free(pp); continue; }
            if (who) { who->a = l->a; who->b = l->b; who->wr = l->wr; who->pid = l->kind == PLK_POSIX ? l->pid : -1; }
            return 1;
        }
        pp = &l->next;
    }
    return 0;
}
/* F_SETLKW, F_OFD_SETLKW, flock() without LOCK_NB: wait until nobody is in the way.  Every 200 ms the call goes out to the gate and
 * runs again (-EINTR with call_restarts in linux.c), so that a wait without end never holds up a swap of linux.ko (fcntl and flock
 * are not among the core's calls that a swap interrupts); a signal ends it with -EINTR, run again with SA_RESTART as on Linux.
 * Not here: Linux's EDEADLK (two processes that wait for each other's lock wait for ever) */
static long lk_wait(const struct plk *w, int nb)
{
    for (int i = 0; lk_block(w, 0); i++) {
        if (nb) return -EAGAIN;
        if (i >= 20 || ux_should_stop()) return -EINTR;
        long r = p_sleep_ms(10);
        if (r) return r;
    }
    return 0;
}
/* w's range is f's no more, or anew as w says */
static int flk_put(const struct flk *w, int unlock)
{
    int mine = 0;
    struct flk *add = 0, *rest = 0;
    for (struct flk *l = flk_all; l; l = l->next) mine += l->f == w->f;
    if (mine + 2 > FLK_FILE && !unlock) return -ENOLCK;
    for (struct flk *l = flk_all; l; l = l->next)       /* one that goes on at both sides becomes two: that needs memory, so it comes first */
        if (l->f == w->f && l->a < w->a && l->b > w->b) { if (!(rest = flk_new(l, w->b, l->b))) return -ENOLCK; l->b = w->a; break; }
    if (!unlock && !(add = flk_new(w, w->a, w->b))) return -ENOLCK;
    for (struct flk **pp = &flk_all; *pp;) {
        struct flk *l = *pp;
        if (l != add && l != rest && l->f == w->f && l->a < w->b && w->a < l->b) {
            if (l->a < w->a) l->b = w->a;
            else if (l->b > w->b) l->a = w->b;
            else { flk_free(pp); continue; }
        }
        pp = &l->next;
    }
    return 0;
}
/* the same for a process's locks: they also merge with their own kind beside them (Linux's ranges, F_GETLK shows them so) */
static int plk_put(const struct plk *w, int unlock)
{
    int mine = 0;
    struct plk *add = 0, *rest = 0, *cut = 0;
    for (struct plk *l = plk_all; l; l = l->next)
        if (plk_same(l, w)) {
            mine++;
            if (!unlock && l->wr == w->wr && l->a <= w->a && l->b >= w->b) return 0;    /* it has that already */
        }
    if (mine + 2 > PLK_FILE && !unlock) return -ENOLCK;
    for (struct plk *l = plk_all; l; l = l->next)       /* one of the other type on both sides becomes two: the memory first */
        if (plk_same(l, w) && l->a < w->a && l->b > w->b) { if (!(rest = plk_new(l, w->b, l->b))) return -ENOLCK; l->b = w->a; cut = l; break; }
    uint64_t a = w->a, b = w->b;
    if (!unlock) {
        for (struct plk *l = plk_all; l; l = l->next)
            if (l != rest && plk_same(l, w) && l->wr == w->wr && l->a <= b && a <= l->b) { if (l->a < a) a = l->a; if (l->b > b) b = l->b; }
        if (!(add = plk_new(w, a, b))) {
            if (rest) { cut->b = rest->b; plk_free(&plk_all); }     /* rest is the newest */
            return -ENOLCK;
        }
    }
    for (struct plk **pp = &plk_all; *pp;) {
        struct plk *l = *pp;
        if (l != add && l != rest && plk_same(l, w) && l->a < b && a < l->b) {
            if (l->a < a) l->b = a;
            else if (l->b > b) l->a = b;
            else { plk_free(pp); continue; }
        }
        pp = &l->next;
    }
    return 0;
}
/* a process's locks on one file go (dev 0, ino 0: all of them) */
static void plk_drop(const void *own, uint32_t dev, uint64_t ino, int all)
{
    for (struct plk **pp = &plk_all; *pp;)
        if ((*pp)->kind == PLK_POSIX && (*pp)->own == own && (all || ((*pp)->ino == ino && (*pp)->dev == dev))) plk_free(pp);
        else pp = &(*pp)->next;
}
static int plk_has(const void *own)
{
    for (struct plk *l = plk_all; l; l = l->next) if (l->kind == PLK_POSIX && l->own == own) return 1;
    return 0;
}
/* the process closes fd (close, dup2 and dup3 over it, close_range): its locks on that file go, as on Linux */
static void plk_closing(struct uthread *t, int fd)
{
    if (!plk_n || !plk_has(t->up)) return;
    struct vfs_stat st;
    vfs_file *vf = p_file(fd);
    if (vf && !vfs_fstat(vf, &st)) plk_drop(t->up, st.dev, st.ino, 0);
}
/* exec closes the close-on-exec descriptors (proc_exec_reset): the same for each */
static void plk_exec(struct uthread *t)
{
    if (!plk_n || !plk_has(t->up)) return;
    for (int fd = 0; fd < PROC_FD_LIMIT; fd++)
        if (proc_fd_getcloexec(fd) > 0) plk_closing(t, fd);
}
/* the process ends (up_free) */
static void plk_up_gone(const struct uproc *up) { if (plk_n) plk_drop(up, 0, 0, 1); }

/* F_GETLK, F_SETLK, F_SETLKW (5, 6, 7) and F_OFD_GETLK, F_OFD_SETLK, F_OFD_SETLKW (36, 37, 38) */
static long flk_fcntl(struct uthread *t, int fd, int cmd, uint64_t arg)
{
    struct { int16_t type, whence; int32_t pad; int64_t start, len; int32_t pid, pad2; } u;     /* struct flock */
    struct vfs_stat st;
    int ofd = cmd >= 36, get = cmd == 5 || cmd == 36, nb = cmd == 6 || cmd == 37;
    vfs_file *vf = p_file(fd);
    if (!vf && (ofd || !proc_fd_kind(fd))) return proc_fd_kind(fd) ? -EINVAL : -EBADF;
    if (ucopy_in(MM(t), &u, arg, sizeof u, 1)) return -EFAULT;
    if ((ofd && u.pid) || u.type < 0 || u.type > 2 || u.whence < 0 || u.whence > 2 || (get && u.type == 2)) return -EINVAL;
    int r = vf ? vfs_fstat(vf, &st) : 0;
    if (r) return r;
    if (!ofd && (!vf || !st.ino)) {                     /* a pipe, a socket, a file without a number: granted, as */
        if (!get) return 0;
        u.type = 2;
        return ucopy_out(MM(t), arg, &u, sizeof u, 1) ? -EFAULT : 0;
    }
    int64_t base = u.whence == 1 ? p_lseek(fd, 0, 1) : u.whence == 2 ? (int64_t)st.size : 0;
    if (base < 0) base = 0;
    if (u.start > FLK_END - base || base + u.start < 0) return -EINVAL;
    int64_t a = base + u.start, b = FLK_END;
    if (u.len > 0) { if (u.len <= FLK_END - a) b = a + u.len; }
    else if (u.len < 0) { if (u.len < -a) return -EINVAL; b = a; a += u.len; }
    int acc = proc_fd_getflags(fd) & O_ACCMODE;
    if (!get && ((u.type == 0 && acc == O_WRONLY) || (u.type == 1 && acc == O_RDONLY))) return -EBADF;
    struct pfile *f = proc_fd_get(fd);                  /* it stays while this call waits */
    if (!f) return -EBADF;
    struct plk w;
    memset(&w, 0, sizeof w);
    w.kind = ofd ? PLK_OFD : PLK_POSIX;
    w.own = ofd ? (const void *)f : (const void *)t->up;
    w.pid = proc_pid(t->p);
    w.ino = st.ino; w.dev = st.dev; w.a = (uint64_t)a; w.b = (uint64_t)b; w.wr = u.type == 1;
    long res = 0;
    if (get) {                                          /* who is in the way: never the caller's own locks */
        struct lk_who who;
        int in = lk_block(&w, &who);
        u.type = !in ? 2 : who.wr ? 1 : 0;
        if (in) { u.whence = 0; u.start = (int64_t)who.a; u.len = who.b == (uint64_t)FLK_END ? 0 : (int64_t)(who.b - who.a); u.pid = who.pid; }
        res = ucopy_out(MM(t), arg, &u, sizeof u, 1) ? -EFAULT : 0;
    } else {
        if (u.type != 2) res = lk_wait(&w, nb);
        if (!res && ofd) {
            struct flk o;
            memset(&o, 0, sizeof o);
            o.f = f; o.ino = w.ino; o.dev = w.dev; o.a = w.a; o.b = w.b; o.wr = w.wr;
            res = flk_put(&o, u.type == 2);
        } else if (!res) res = plk_put(&w, u.type == 2);
    }
    proc_pfile_put(f);
    return res;
}

/* flock(fd, LOCK_SH 1 | LOCK_EX 2 | LOCK_UN 8, LOCK_NB 4) */
static long flk_flock(struct uthread *t, int fd, int op)
{
    struct vfs_stat st;
    vfs_file *vf = p_file(fd);
    if (!vf) return proc_fd_kind(fd) ? 0 : -EBADF;      /* a pipe or a socket: granted, as before */
    int nb = op & 4;
    op &= ~4;
    if (op != 1 && op != 2 && op != 8) return -EINVAL;
    int r = vfs_fstat(vf, &st);
    if (r) return r;
    if (!st.ino) return 0;
    struct pfile *f = proc_fd_get(fd);
    if (!f) return -EBADF;
    struct plk w;
    memset(&w, 0, sizeof w);
    w.kind = PLK_FLOCK; w.own = f; w.pid = proc_pid(t->p);
    w.ino = st.ino; w.dev = st.dev; w.a = 0; w.b = (uint64_t)FLK_END; w.wr = op == 2;
    long res = 0;
    struct plk **pp = &plk_all;
    while (*pp && !plk_same(*pp, &w)) pp = &(*pp)->next;
    if (op == 8) { if (*pp) plk_free(pp); }
    else if (!*pp || (*pp)->wr != w.wr) {
        if (*pp) plk_free(pp);                          /* a change of type lets the old one go first, as Linux does */
        res = lk_wait(&w, nb);
        if (!res && !plk_new(&w, w.a, w.b)) res = -ENOLCK;
    }
    proc_pfile_put(f);
    return res;
}
