/* uchr.c -- character devices served by ring-3 programs
 * (protocol and rules: uchr.h).  The sound daemon dv-sound serves the ALSA
 * card (/dev/snd/controlC0, pcmC0D0p) and /dev/snd/dvsnd through it: its only
 * user, so it is part of the module sound (sound_mod.c).
 *
 * Everything runs under the kernel lock in the caller's task (synthetic
 * device ops, like every device).  A program's request is a record on the
 * server's queue plus a struct ucreq on the waiting task's stack; the
 * server's UCHR_REPLY fills it and wakes that task.  A task that stops
 * waiting (a signal, the timeout, the server gone) unlinks its ucreq first,
 * so a late answer finds nothing. */
#include "uchr.h"
#include "vfs.h"
#include "klib.h"
#include "debug.h"
#include "task.h"
#include "clock.h"
#include "proc.h"
#include "r3apps.h"
#include "uproc.h"

#define QMAX      512                /* records waiting for a server (UCM_CLOSE always fits) */

struct ucsrv;
struct ucnode {
    char path[64];
    uint32_t mode, rdev;
    struct ucsrv *srv;               /* 0: no server now */
};
struct ucmsg {
    struct ucmsg *next;
    struct uchr_msg m;               /* then m.len bytes */
};
struct ucsrv {
    int pid;
    uint32_t wait_ms;
    struct ucmsg *qh, *qt;
    int qn;
    struct waitq q;
};
struct ucfile {
    int used, dead;
    uint32_t fid;
    int node, pid, flags;
    struct ucsrv *srv;
    uint32_t mask;
    uint64_t buf_pa, buf_np;
};
struct ucreq {
    struct ucreq *next;
    uint32_t fid, seq;
    struct mm *mm;                   /* the program's (RDMEM/WRMEM) */
    int done;
    int64_t result;
    uint8_t *out;                    /* the answer's data (UCHR_MAXDATA) */
    uint32_t outlen;
    struct waitq q;
};

static struct module *uc_self;       /* the nodes are the module's */
static struct ucnode nodes[UCHR_NODES];
static struct ucfile files[UCHR_FILES];
static struct ucreq *pending;
static uint32_t next_fid = 1, next_seq = 1;

/* ------------------------------------------------------------ the queue */
static int uq_push(struct ucsrv *s, uint32_t type, struct ucfile *f, uint32_t seq, uint32_t req, uint64_t arg,
                  const void *data, uint32_t len)
{
    if (!s) return -ENODEV;
    if (type != UCM_CLOSE && type != UCM_CANCEL && s->qn >= QMAX) return -EAGAIN;
    struct ucmsg *m = kmalloc(sizeof *m + len);
    if (!m) return -ENOMEM;
    memset(m, 0, sizeof *m);
    m->m.type = type;
    m->m.fid = f->fid;
    m->m.seq = seq;
    m->m.node = (uint32_t)f->node;
    m->m.req = req;
    m->m.len = len;
    m->m.pid = f->pid;
    m->m.flags = f->flags;
    m->m.arg = arg;
    if (len) memcpy(m + 1, data, len);
    if (s->qt) s->qt->next = m;
    else s->qh = m;
    s->qt = m;
    s->qn++;
    waitq_wake_all(&s->q);
    return 0;
}

static struct ucreq *req_find(uint32_t fid, uint32_t seq)
{
    for (struct ucreq *r = pending; r; r = r->next)
        if (r->fid == fid && r->seq == seq) return r;
    return 0;
}

static void req_unlink(struct ucreq *r)
{
    for (struct ucreq **pp = &pending; *pp; pp = &(*pp)->next)
        if (*pp == r) { *pp = r->next; return; }
}

/* send a request for f and wait for its answer: the result (out: the data) */
static int64_t ask(struct ucfile *f, uint32_t type, uint32_t req, uint64_t arg, const void *in, uint32_t inlen,
                   struct mm *mm, uint8_t *out, uint32_t *outlen)
{
    if (task_in_main()) return -EAGAIN;          /* the kernel's main loop never waits for a program */
    struct ucreq r;
    memset(&r, 0, sizeof r);
    r.fid = f->fid;
    r.seq = next_seq++;
    r.mm = mm;
    r.out = out;
    int e = uq_push(f->srv, type, f, r.seq, req, arg, in, inlen);
    if (e) return e;
    r.next = pending;
    pending = &r;
    uint64_t end = clock_ms() + UCHR_TIMEOUT_S * 1000ull;
    int64_t res;
    for (;;) {
        if (r.done) { res = r.result; break; }
        if (f->dead || !f->srv) { res = -ENODEV; break; }
        if (clock_ms() >= end) {
            klog(KLOG_WARN, "uchr: %s: request %08x of pid %d got no answer in %d s", nodes[f->node].path, req, f->pid,
                 UCHR_TIMEOUT_S);
            res = -ETIMEDOUT;
            break;
        }
        int w = proc_block(&r.q, 200);
        if (r.done) { res = r.result; break; }
        if (w == -EINTR || w == -EAGAIN) { res = w == -EINTR ? -EINTR : -EIO; break; }
    }
    req_unlink(&r);
    if (!r.done && !f->dead && f->srv)
        uq_push(f->srv, UCM_CANCEL, f, r.seq, req, 0, 0, 0);
    if (outlen) *outlen = r.done ? r.outlen : 0;
    return res;
}

/* ------------------------------------------------------------ program files */
static void buf_free(struct ucfile *f)
{
    for (uint64_t i = 0; i < f->buf_np; i++) pm_free(f->buf_pa + (i << 12));
    f->buf_pa = f->buf_np = 0;
}

static void *uf_open(void *ctx, int flags, int *err)
{
    struct ucnode *n = ctx;
    if (!n->srv) { *err = -ENODEV; return 0; }
    struct ucfile *f = 0;
    for (int i = 0; i < UCHR_FILES; i++) if (!files[i].used) { f = &files[i]; break; }
    if (!f) { *err = -ENFILE; return 0; }
    memset(f, 0, sizeof *f);
    f->used = 1;
    f->fid = next_fid++;
    if (!next_fid) next_fid = 1;
    f->node = (int)(n - nodes);
    f->pid = proc_self();
    f->flags = flags;
    f->srv = n->srv;
    int64_t r = ask(f, UCM_OPEN, 0, 0, 0, 0, 0, 0, 0);
    if (r < 0) {
        f->used = 0;
        *err = (int)r;
        return 0;
    }
    return f;
}

static void uf_close(void *ctx)
{
    struct ucfile *f = ctx;
    if (!f) return;
    if (!f->dead && f->srv) uq_push(f->srv, UCM_CLOSE, f, 0, 0, 0, 0, 0);
    buf_free(f);
    f->used = 0;
}

static int uf_poll(void *ctx)
{
    struct ucfile *f = ctx;
    if (f->dead || !f->srv) return 0x8 | VFS_POLLHUP;      /* POLLERR | POLLHUP */
    return (int)f->mask;
}

static int uf_ioctl(void *ctx, uint32_t req, void *arg)
{
    struct ucfile *f = ctx;
    if (req == VFS_IOC_MMAP) {
        struct vfs_mmap *m = arg;
        uint64_t n = (m->len + 4095) >> 12;
        if (m->off != 0 || f->dead || !f->buf_np || !n || n > f->buf_np) { m->err = -ENXIO; return 0; }
        m->pages = kmalloc((size_t)n * 8);
        if (!m->pages) { m->err = -ENOMEM; return 0; }
        for (uint64_t i = 0; i < n; i++) m->pages[i] = f->buf_pa + (i << 12);
        return 0;
    }
    if (req != VFS_IOC_LINUX) return -ENOTTY;
    struct vfs_linux_ioctl *li = arg;
    if (f->dead || !f->srv) return -ENODEV;
    uint32_t dir = li->req >> 30, sz = (li->req >> 16) & 0x3FFF;
    if (dir && sz > UCHR_MAXDATA) return -EINVAL;
    uint8_t *b = kmalloc(UCHR_MAXDATA);
    if (!b) return -ENOMEM;
    uint32_t inlen = 0, outlen = 0;
    /* in for either direction (ALSA reads some _IOR arguments, e.g. CHANNEL_INFO's
     * channel); an argument that is not a pointer (PAUSE's int) arrives as arg alone */
    if (dir && sz && li->req != 0x40044145u) {                 /* SNDRV_PCM_IOCTL_PAUSE: its int is the value, never copied */
        int ce = ucopy_in(li->mm, b, li->arg, sz, 1);
        if (!ce) inlen = sz;
        else klog(KLOG_DEBUG, "uchr: req %08x arg %llx: copy-in %d", li->req, (unsigned long long)li->arg, ce);
    }
    int64_t r = ask(f, UCM_IOCTL, li->req, li->arg, b, inlen, li->mm, b, &outlen);
    if (r >= 0 && (dir & 2) && sz && outlen) {
        if (ucopy_out(li->mm, li->arg, b, outlen < sz ? outlen : sz, 1)) r = -EFAULT;
    }
    kmfree(b);
    return (int)r;
}

static const struct vfs_node_ops uf_ops = {
    .ioctl = uf_ioctl, .poll = uf_poll, .close = uf_close, .open_priv = uf_open,
};

/* ------------------------------------------------------------ the server's file */
static struct ucfile *srv_file(struct ucsrv *s, uint32_t fid)
{
    for (int i = 0; i < UCHR_FILES; i++)
        if (files[i].used && files[i].fid == fid && files[i].srv == s && !files[i].dead) return &files[i];
    return 0;
}

static void *us_open(void *ctx, int flags, int *err)
{
    (void)ctx; (void)flags;
    struct ucsrv *s = kzalloc(sizeof *s);
    if (!s) { *err = -ENOMEM; return 0; }
    s->pid = proc_self();
    s->wait_ms = 1000;
    return s;
}

static void us_close(void *ctx)
{
    struct ucsrv *s = ctx;
    int cut = 0;
    for (int i = 0; i < UCHR_NODES; i++) if (nodes[i].srv == s) nodes[i].srv = 0;
    for (int i = 0; i < UCHR_FILES; i++)
        if (files[i].used && files[i].srv == s) { files[i].dead = 1; files[i].srv = 0; cut++; }
    for (struct ucreq *r = pending; r; r = r->next)      /* their waits see dead and end */
        waitq_wake_all(&r->q);
    while (s->qh) { struct ucmsg *m = s->qh; s->qh = m->next; kmfree(m); }
    waitq_wake_all(&s->q);
    if (s->pid > 0) klog(KLOG_INFO, "uchr: server pid %d gone (%d file%s cut off)", s->pid, cut, cut == 1 ? "" : "s");
    kmfree(s);
}

/* idle-wake: sound.c queued a record for the mixer on /dev/snd/dvhw (an event sound, a setting, the ring), which
 * dv-sound reads between its waits here: the wait of that pid's server ends at once (-EAGAIN), and a record that came while it
 * was not waiting ends its next wait before it begins (uc_kicked_pid), so it is never missed for a whole wait.  At file level
 * with names of their own (MOD_F_LIVE: small-core.md) */
static int uc_kicked_pid;
static void uchr_wake(int pid)
{
    if (pid <= 0) return;
    uc_kicked_pid = pid;
    for (int i = 0; i < UCHR_NODES; i++)
        if (nodes[i].srv && nodes[i].srv->pid == pid) { waitq_wake_all(&nodes[i].srv->q); return; }
}

static ssize_t us_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)off;
    struct ucsrv *s = ctx;
    if (!s->qh) {
        if (flags & O_NONBLOCK) return -EAGAIN;
        if (uc_kicked_pid > 0 && uc_kicked_pid == s->pid) { uc_kicked_pid = 0; return -EAGAIN; }    /* idle-wake: one came meanwhile */
        int r = proc_block(&s->q, s->wait_ms);
        if (uc_kicked_pid > 0 && uc_kicked_pid == s->pid) uc_kicked_pid = 0;
        if (r == -EINTR) return -EINTR;
        if (!s->qh) return -EAGAIN;
    }
    size_t k = 0;
    while (s->qh) {
        struct ucmsg *m = s->qh;
        size_t need = (sizeof m->m + m->m.len + 7) & ~(size_t)7;
        if (k + need > n) break;
        memcpy((uint8_t *)buf + k, &m->m, sizeof m->m + m->m.len);
        k += need;
        s->qh = m->next;
        if (!s->qh) s->qt = 0;
        s->qn--;
        kmfree(m);
    }
    return k ? (ssize_t)k : -EINVAL;               /* EINVAL: the buffer cannot hold the next record */
}

static int us_poll(void *ctx)
{
    struct ucsrv *s = ctx;
    return VFS_POLLOUT | (s->qh ? VFS_POLLIN : 0);
}

/* the program's memory <-> the server's, for request (fid, seq) */
static int us_mem(struct ucsrv *s, struct mm *smm, const struct uchr_mem *q, int to_prog)
{
    struct ucreq *r = req_find(q->fid, q->seq);
    if (!r || !srv_file(s, q->fid) || !r->mm) return -ENOENT;
    if (q->len > (16u << 20)) return -EINVAL;
    uint8_t *b = kmalloc(4096);
    if (!b) return -ENOMEM;
    struct mm *pm = r->mm;
    pm->users++;                                    /* held while a copy may block */
    int e = 0;
    for (uint64_t done = 0; done < q->len && !e; ) {
        size_t c = q->len - done > 4096 ? 4096 : (size_t)(q->len - done);
        if (to_prog) {
            if (ucopy_in(smm, b, q->buf + done, c, 1) || ucopy_out(pm, q->addr + done, b, c, 1)) e = -EFAULT;
        } else {
            if (ucopy_in(pm, b, q->addr + done, c, 1) || ucopy_out(smm, q->buf + done, b, c, 1)) e = -EFAULT;
        }
        done += c;
    }
    mm_put(pm);
    kmfree(b);
    return e;
}

static int path_ok(const char *p)
{
    if (strncmp(p, "/dev/", 5) || !p[5] || strstr(p, "..") || strstr(p, "//")) return 0;
    return strcmp(p, UCHR_DEV) != 0;
}

static int us_create(struct ucsrv *s, const struct uchr_create *c)
{
    char path[64];
    memcpy(path, c->path, sizeof path);
    path[63] = 0;
    if (!path_ok(path)) return -EINVAL;
    int fr = -1;
    for (int i = 0; i < UCHR_NODES; i++) {
        if (nodes[i].path[0] && !strcmp(nodes[i].path, path)) {
            if (nodes[i].srv && nodes[i].srv != s) return -EBUSY;
            nodes[i].srv = s;                       /* a restarted server takes its node back */
            klog(KLOG_INFO, "uchr: pid %d serves %s again", s->pid, path);
            return i;
        }
        if (!nodes[i].path[0] && fr < 0) fr = i;
    }
    if (fr < 0) return -ENOSPC;
    struct ucnode *n = &nodes[fr];
    strlcpy(n->path, path, sizeof n->path);
    n->mode = S_IFCHR | (c->mode & 0777);
    n->rdev = c->rdev;
    int e = vfs_synth_node_mod(path, n->mode, n->rdev, &uf_ops, n, uc_self);
    if (e) { n->path[0] = 0; return e; }
    n->srv = s;
    klog(KLOG_INFO, "uchr: pid %d serves %s", s->pid, path);
    return fr;
}

static int us_ioctl(void *ctx, uint32_t req, void *arg)
{
    struct ucsrv *s = ctx;
    if (req == VFS_IOC_MMAP) {
        struct vfs_mmap *m = arg;
        struct ucfile *f = srv_file(s, (uint32_t)(m->off >> UCHR_BUF_SHIFT));
        uint64_t n = (m->len + 4095) >> 12;
        if (!f || (m->off & ((1ull << UCHR_BUF_SHIFT) - 1)) || !f->buf_np || !n || n > f->buf_np) { m->err = -ENXIO; return 0; }
        m->pages = kmalloc((size_t)n * 8);
        if (!m->pages) { m->err = -ENOMEM; return 0; }
        for (uint64_t i = 0; i < n; i++) m->pages[i] = f->buf_pa + (i << 12);
        return 0;
    }
    if (req != VFS_IOC_LINUX) return -ENOTTY;
    struct vfs_linux_ioctl *li = arg;
    switch (li->req) {
    case UCHR_CREATE: {
        struct uchr_create c;
        if (ucopy_in(li->mm, &c, li->arg, sizeof c, 1)) return -EFAULT;
        return us_create(s, &c);
    }
    case UCHR_REPLY: {
        struct uchr_reply q;
        if (ucopy_in(li->mm, &q, li->arg, sizeof q, 1)) return -EFAULT;
        if (!req_find(q.fid, q.seq) || !srv_file(s, q.fid)) return 0;   /* gone: the program stopped waiting */
        uint32_t n = q.len > UCHR_MAXDATA ? UCHR_MAXDATA : q.len;
        uint8_t *t = 0;
        if (n) {                                    /* copy first: a blocking copy may outlive the request */
            if (!(t = kmalloc(n))) return -ENOMEM;
            if (ucopy_in(li->mm, t, q.data, n, 1)) { kmfree(t); return -EFAULT; }
        }
        struct ucreq *r = req_find(q.fid, q.seq);
        if (!r) { kmfree(t); return 0; }
        if (n && r->out) memcpy(r->out, t, n);
        kmfree(t);
        r->outlen = r->out ? n : 0;
        r->result = q.result;
        r->done = 1;
        waitq_wake_all(&r->q);
        return 0;
    }
    case UCHR_RDMEM: case UCHR_WRMEM: {
        struct uchr_mem q;
        if (ucopy_in(li->mm, &q, li->arg, sizeof q, 1)) return -EFAULT;
        return us_mem(s, li->mm, &q, li->req == UCHR_WRMEM);
    }
    case UCHR_POLL: {
        struct uchr_poll q;
        if (ucopy_in(li->mm, &q, li->arg, sizeof q, 1)) return -EFAULT;
        struct ucfile *f = srv_file(s, q.fid);
        if (!f) return -ENOENT;
        f->mask = q.mask & 0x3F;
        return 0;
    }
    case UCHR_SHBUF: {
        struct uchr_buf q;
        if (ucopy_in(li->mm, &q, li->arg, sizeof q, 1)) return -EFAULT;
        struct ucfile *f = srv_file(s, q.fid);
        if (!f) return -ENOENT;
        if (!q.bytes || q.bytes > (1ull << UCHR_BUF_SHIFT)) return -EINVAL;
        uint64_t np = (q.bytes + 4095) >> 12, pa = pm_alloc_row(np);
        if (!pa) return -ENOMEM;
        buf_free(f);                                /* mappings keep their own references */
        f->buf_pa = pa;
        f->buf_np = np;
        return 0;
    }
    case UCHR_WAIT:
        if (li->arg < 1 || li->arg > 60000) return -EINVAL;
        s->wait_ms = (uint32_t)li->arg;
        return 0;
    }
    return -ENOTTY;
}

static const struct vfs_node_ops us_ops = {
    .read = us_read, .ioctl = us_ioctl, .poll = us_poll, .close = us_close, .open_priv = us_open,
};

/* sound_mod.c, at every start of the module: the nodes a server made before are this instance's now */
static void uchr_start(struct module *self)
{
    uc_self = self;
    for (int i = 0; i < UCHR_NODES; i++)
        if (nodes[i].path[0]) vfs_synth_node_mod(nodes[i].path, nodes[i].mode, nodes[i].rdev, &uf_ops, &nodes[i], self);
}
