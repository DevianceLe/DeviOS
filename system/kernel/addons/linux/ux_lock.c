/* ux_lock.c -- fcntl's F_OFD_SETLK, F_OFD_SETLKW and F_OFD_GETLK (part of linux.ko, linux_mod.c includes it).
 *
 * A lock belongs to an open file (struct pfile: what dup and fork share), for a range of the file's bytes, and goes with the last descriptor of it
 * (kobj_file_gone), so also with a program that dies.  QEMU keeps two of itself from one image with these.
 * Not here: a process's own locks (F_SETLK) and flock().  They are granted as before (do_fcntl says why): no program of DeviOS's shares files that way.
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

static void flk_free(struct flk **pp) { struct flk *l = *pp; *pp = l->next; kmfree(l); flk_n--; }
/* the last descriptor of f is gone (ux_event.c calls it) */
static void flk_gone(struct pfile *f)
{
    for (struct flk **pp = &flk_all; *pp;) if ((*pp)->f == f) flk_free(pp); else pp = &(*pp)->next;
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
static struct flk *flk_other(const struct flk *w)       /* somebody else's lock that w cannot be beside */
{
    for (struct flk *l = flk_all; l; l = l->next)
        if (l->f != w->f && l->ino == w->ino && l->dev == w->dev && l->a < w->b && w->a < l->b && (l->wr || w->wr)) return l;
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
static long flk_fcntl(struct uthread *t, int fd, int cmd, uint64_t arg)
{
    struct { int16_t type, whence; int32_t pad; int64_t start, len; int32_t pid, pad2; } u;     /* struct flock */
    struct vfs_stat st;
    struct flk w;
    vfs_file *vf = p_file(fd);
    if (!vf) return proc_fd_kind(fd) ? -EINVAL : -EBADF;
    if (ucopy_in(MM(t), &u, arg, sizeof u, 1)) return -EFAULT;
    if (u.pid || u.type < 0 || u.type > 2 || u.whence < 0 || u.whence > 2) return -EINVAL;
    int r = vfs_fstat(vf, &st);
    if (r) return r;
    int64_t base = u.whence == 1 ? p_lseek(fd, 0, 1) : u.whence == 2 ? (int64_t)st.size : 0;
    if (base < 0) base = 0;
    if (u.start > FLK_END - base || base + u.start < 0) return -EINVAL;
    int64_t a = base + u.start, b = FLK_END;
    if (u.len > 0) { if (u.len <= FLK_END - a) b = a + u.len; }
    else if (u.len < 0) { if (u.len < -a) return -EINVAL; b = a; a += u.len; }
    int acc = proc_fd_getflags(fd) & O_ACCMODE;
    if (cmd != 36 && ((u.type == 0 && acc == O_WRONLY) || (u.type == 1 && acc == O_RDONLY))) return -EBADF;
    struct pfile *f = proc_fd_get(fd);                  /* it stays while this call waits */
    if (!f) return -EBADF;
    memset(&w, 0, sizeof w);
    w.f = f; w.ino = st.ino; w.dev = st.dev; w.a = (uint64_t)a; w.b = (uint64_t)b; w.wr = u.type == 1;
    long res = 0;
    if (cmd == 36) {                                    /* F_OFD_GETLK: who is in the way */
        struct flk *l = u.type == 2 ? 0 : flk_other(&w);
        u.type = !l ? 2 : l->wr ? 1 : 0;
        if (l) { u.whence = 0; u.start = (int64_t)l->a; u.len = l->b == (uint64_t)FLK_END ? 0 : (int64_t)(l->b - l->a); u.pid = -1; }
        res = ucopy_out(MM(t), arg, &u, sizeof u, 1) ? -EFAULT : 0;
    } else {
        while (u.type != 2 && flk_other(&w) && !res) res = cmd == 37 ? -EAGAIN : p_sleep_ms(10);
        if (!res) res = flk_put(&w, u.type == 2);
    }
    proc_pfile_put(f);
    return res;
}
