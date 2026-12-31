/* ux_event.c -- waking pollers, epoll, eventfd,
 * timerfd and signalfd for Linux programs (kobj.h objects).  Part of linux.ko
 *  (linux_mod.c); proc.c reaches kobj_file_gone and
 * kpoll_kick_obj through uxcore.c (uxc_file_gone, uxc_kick_obj).
 *
 * WAKE-UPS.  Objects call kpoll_kick() whenever their readiness may have
 * changed; poll/select/epoll_wait re-check everything they watch and sleep
 * again (kpoll_wait).  CPU 0 is cooperative, so "check, then wait for a kick
 * newer than the check" cannot lose one.  Files and terminals cannot kick:
 * a waiter that watches one re-checks every KPOLL_SLOW_MS.
 *
 * EPOLL.  An interest item names (fd, open file); it lives until EPOLL_CTL_DEL
 * or until the open file's last reference goes (kobj_file_gone).  Level-
 * triggered items are reported while ready (and move to the back of the list
 * after a report, so a small maxevents sees every item in turn); edge-
 * triggered ones when they become ready or when new input / new room arrives
 * (the open file's sequence numbers, proc_pfile_seq).  EPOLLONESHOT disables
 * an item after its report until EPOLL_CTL_MOD.
 *
 * Everything runs on CPU 0 in the calling thread's K task. */
#include "uproc.h"
#include "linux_int.h"
#include "kobj.h"
#include "proc.h"
#include "r3apps.h"
#include "ux_int.h"
#include "clock.h"
#include "debug.h"

#define KPOLL_SLOW_MS 5

/* ------------------------------------------------------------ kicks */
static struct waitq kq;
static uint64_t kicks_n;                                /* kernel's lock: changes made the old way (struct ksnap) */
static uint32_t kgen;

/* waiters that say what they watch (a mask of kpoll_bit) sleep on
 * their own queue and wake only for kicks of those objects; one global queue
 * woke every poller in the system (the compositor and each Firefox thread) for
 * each pipe or eventfd write anywhere, ~700 needless wake-ups a second */
struct kpw { struct kpw *next; const struct kpset *set; struct waitq q; int hit; };
static struct kpw *kpw_head;
uint64_t kpoll_targeted, kpoll_all;           /* kicks of each sort (/proc/cpustat) */
uint64_t kpw_early, kpw_hit, kpw_other;       /* masked waits: gen moved before, woken by a kick, other */

static uint64_t kpoll_bit(const void *obj)
{
    uint64_t x = ((uint64_t)(uintptr_t)obj >> 4) * 0x9E3779B97F4A7C15ull;
    return 1ull << (x >> 58);
}
void kpoll_kick(void)
{
    __atomic_add_fetch(&kgen, 1, __ATOMIC_SEQ_CST);     /* ux_lane.c moves it too, without the kernel's lock */
    kicks_n++;
    kpoll_all++;
    waitq_wake_all(&kq);
    for (struct kpw *w = kpw_head; w; w = w->next) { w->hit = 1; waitq_wake_all(&w->q); }
    ln_wake(0);
}
void kpoll_kick_obj(const void *obj)
{
    uint64_t b = kpoll_bit(obj);
    __atomic_add_fetch(&kgen, 1, __ATOMIC_SEQ_CST);
    kicks_n++;
    kpoll_targeted++;
    waitq_wake_all(&kq);
    for (struct kpw *w = kpw_head; w; w = w->next) {
        const struct kpset *ks = w->set;
        int m = (ks->mask & b) != 0;
        for (int i = 0; i < ks->n && !m; i++) m = ks->o[i] == obj;
        if (m) { w->hit = 1; waitq_wake_all(&w->q); }
    }
    ln_wake(obj);
}
static void ln_kq_wake(void) { ln_kq = 0; waitq_wake_all(&kq); }       /* the main loop: a lane moved kgen */
uint32_t kpoll_gen(void) { return kgen; }
int kpoll_wait(uint32_t gen, uint32_t ms)
{
    if (kgen != gen) return 0;
    int r = proc_block(&kq, ms);
    return r == -EINTR ? -EINTR : r == -ETIMEDOUT ? -ETIMEDOUT : 0;
}
void kpset_add(struct kpset *s, const void *obj)
{
    if (!obj) return;
    if (obj == KPOLL_ANY) { s->mask = ~0ull; return; }
    for (int i = 0; i < s->n; i++) if (s->o[i] == obj) return;
    if (s->n < KPSET_N) s->o[s->n++] = obj;
    else s->mask |= kpoll_bit(obj);
}
/* What a poll loop takes before it looks at its files.  kgen moves with every change on the computer.  The old way makes a
 * change only while the waiter does not run (both hold the kernel's lock), a lane at any moment and a million times a
 * second: whoever compared kgen looked again and again with the kernel's lock held (the compositor for 999 ms).  So the
 * old way's changes count as before, and those of the lanes only when they are about one of the files waited for. */
static void ksnap_take(struct ksnap *sn) { sn->kicks = kicks_n; sn->lanes = ln_seq; }
/* ln_lock is held: has a lane changed something in ks since? */
static int ksnap_moved(const struct ksnap *sn, const struct kpset *ks)
{
    if (ln_seq == sn->lanes) return 0;
    for (int i = 0; i < ks->n; i++) if (ln_last[ln_hash(ks->o[i])] > sn->lanes) return 1;
    if (ks->mask) for (unsigned h = 0; h < 256; h++) if ((ks->mask >> (h >> 2) & 1) && ln_last[h] > sn->lanes) return 1;    /* kpoll_bit is ln_hash's upper six bits */
    return 0;
}
/* `at`: the wait ends then (clock_ns, 0 = no limit); ms is the same for the core, whose own look comes with the tick */
static int ksnap_wait(const struct ksnap *sn, uint32_t ms, uint64_t at, const struct kpset *ks)
{
    struct due d;
    if (kicks_n != sn->kicks) { kpw_early++; return 0; }
    if (ks->mask == ~0ull) {                            /* any change: the main loop tells of the lanes' (ln_kq), and one it told of too early is seen soon */
        if (ln_seq != sn->lanes && (!ms || ms > KPOLL_SLOW_MS)) ms = KPOLL_SLOW_MS;
        if (at) due_add(&d, &kq, at);
        int r = proc_block(&kq, ms);
        if (at) due_del(&d);
        return r == -EINTR ? -EINTR : r == -ETIMEDOUT ? -ETIMEDOUT : 0;
    }
    struct kpw w;
    memset(&w, 0, sizeof w);
    w.set = ks;
    ln_get();                                           /* a lane looks at the list, then changes the object */
    int early = ksnap_moved(sn, ks);
    if (!early) { w.next = kpw_head; kpw_head = &w; }
    ln_put();
    if (early) { kpw_early++; task_yield(); return 0; }  /* a file that never rests: the others get their turn in between */
    if (at) due_add(&d, &w.q, at);
    int r = proc_block(&w.q, ms);
    if (at) due_del(&d);
    ln_get();
    for (struct kpw **p = &kpw_head; *p; p = &(*p)->next)
        if (*p == &w) { *p = w.next; break; }
    ln_put();
    if (w.hit) kpw_hit++; else if (r != -ETIMEDOUT) kpw_other++;
    return r == -EINTR ? -EINTR : r == -ETIMEDOUT ? -ETIMEDOUT : 0;
}

/* a pending signal or the end of the process: poll loops stop */
int ux_wait_interrupted(struct uthread *t)
{
    uint64_t pend = (t->sigpend | (uint64_t)(*proc_sigpend_ptr(t->p) >> 1)) & ~t->sigmask;
    return pend || ux_should_stop();
}

/* wait for a change after sn, at most until deadline (clock_ns, 0 = none); slow: a
 * watched fd cannot kick.  0 go on, -EINTR */
static int ksnap_sleep(struct uthread *t, const struct ksnap *sn, uint64_t deadline, int slow, const struct kpset *ks)
{
    uint32_t ms = 0;
    if (deadline) {
        uint64_t now = clock_ns();
        if (now >= deadline) return 0;
        uint64_t left = (deadline - now + 999999) / 1000000;
        ms = left > 3600000 ? 3600000 : (uint32_t)left;
    }
    if (slow && (!ms || ms > KPOLL_SLOW_MS)) ms = KPOLL_SLOW_MS;
    if (sig_for_thread(t)) return -EINTR;               /* it came before the wait began: nobody would wake us for it */
    int r = ksnap_wait(sn, ms, deadline, ks);
    if (r == -EINTR || ux_wait_interrupted(t)) return -EINTR;
    return 0;
}

/* a signal mask for the duration of a call (ppoll, pselect6, epoll_pwait):
 * the old one comes back when the thread returns to user mode, after any
 * handler the new mask let through (as sigsuspend) */
int ux_temp_sigmask(struct uthread *t, uint64_t umask, uint64_t size)
{
    if (!umask) return 0;
    if (size != 8) return -EINVAL;
    uint64_t m;
    if (ucopy_in(t->up->mm, &m, umask, 8, 1)) return -EFAULT;
    if (!t->has_saved_mask) {
        t->saved_mask = t->sigmask;
        t->has_saved_mask = 1;
    }
    t->sigmask = m & ~((1ull << 8) | (1ull << 18));       /* SIGKILL, SIGSTOP */
    return 0;
}

/* ------------------------------------------------------------ epoll */
#define EPOLLIN      0x001u
#define EPOLLOUT     0x004u
#define EPOLLERR     0x008u
#define EPOLLHUP     0x010u
#define EPOLLRDHUP   0x2000u
#define EPOLLEXCLUSIVE (1u << 28)
#define EPOLLWAKEUP  (1u << 29)
#define EPOLLONESHOT (1u << 30)
#define EPOLLET      (1u << 31)
#define EP_MAX_ITEMS 4096

struct epoll;
struct epitem {
    struct epoll *ep;
    struct pfile *f;                      /* weak: kobj_file_gone drops the item */
    int fd;
    uint32_t events;
    uint64_t data;
    int disabled;                         /* EPOLLONESHOT fired */
    uint32_t last_ready, seq_in, seq_out; /* EPOLLET */
    int fresh;                            /* added/modified: report what is ready now */
    struct epitem *next;                  /* in ep, report order */
    struct epitem *gnext;                 /* every item (kobj_file_gone) */
};
struct epoll {
    struct epitem *items;
    int n;
};
static struct epitem *all_items;
const struct kobj_ops epoll_ops;

static void item_unlink(struct epitem *it)
{
    struct epoll *ep = it->ep;
    ln_get();                                           /* smp-linux: an epoll_wait without the kernel's lock walks ep->items */
    for (struct epitem **pp = &ep->items; *pp; pp = &(*pp)->next)
        if (*pp == it) { *pp = it->next; break; }
    ln_put();
    for (struct epitem **pp = &all_items; *pp; pp = &(*pp)->gnext)
        if (*pp == it) { *pp = it->gnext; break; }
    ep->n--;
    kmfree(it);
}

void kobj_file_gone(struct pfile *f)
{
    if (ln_on && proc_pfile_kind(f) == 2) ln_drop_obj(f);  /* smp-linux: a pipe's end that a lane of poll names (ux_lane_poll.c); off: none does */
    if (pcmf_n) pcm_gone(proc_pfile_vfs(f));    /* ux_pcm.c */
    if (flk_n || plk_n) flk_gone(f);            /* ux_lock.c */
    for (struct epitem *it = all_items, *nx; it; it = nx) {
        nx = it->gnext;
        if (it->f == f) item_unlink(it);
    }
}

static int ep_scan(struct epoll *ep, uint8_t *out, int max, int *slow);
static int ep_poll(void *o)
{
    int slow = 0;
    return ep_scan((struct epoll *)o, 0, 1, &slow) > 0 ? KP_IN | KP_RDNORM : 0;
}
static int ep_slow(void *o)
{
    for (struct epitem *it = ((struct epoll *)o)->items; it; it = it->next)
        if (proc_pfile_slow(it->f)) return 1;
    return 0;
}
static void ep_release(void *o)
{
    struct epoll *ep = o;
    ln_drop_obj(ep);                                    /* smp-linux: no lane names it, and none is in the middle of a call on it */
    while (ep->items) item_unlink(ep->items);
    kmfree(ep);
}
static int ep_stat(void *o, struct vfs_stat *st) { (void)o; st->mode = 0600; return 0; }
const struct kobj_ops epoll_ops = {
    .name = "anon_inode:[eventpoll]", .kind = KO_EPOLL,
    .poll = ep_poll, .stat = ep_stat, .release = ep_release, .slow = ep_slow,
};

/* one pass: report up to max ready items into out (12-byte epoll_events);
 * out 0 = only count (nested epoll's poll: no state changes) */
static int ep_scan(struct epoll *ep, uint8_t *out, int max, int *slow)
{
    int n = 0;
    struct epitem *moved = 0, **mtail = &moved;
    for (struct epitem **pp = &ep->items; *pp && n < max; ) {
        struct epitem *it = *pp;
        if (proc_pfile_slow(it->f)) *slow = 1;
        if (it->disabled) { pp = &it->next; continue; }
        uint32_t r = (uint32_t)pcm_poll(proc_pfile_vfs(it->f), proc_pfile_poll(it->f));
        uint32_t want = (it->events & ~(EPOLLET | EPOLLONESHOT | EPOLLEXCLUSIVE | EPOLLWAKEUP)) | EPOLLERR | EPOLLHUP;
        uint32_t ready = r & want;
        int report = ready != 0;
        uint32_t sin = 0, sout = 0;
        if (it->events & EPOLLET) {
            sin = proc_pfile_seq(it->f, 0);
            sout = proc_pfile_seq(it->f, 1);
            uint32_t edge = ready & ~it->last_ready;
            if ((ready & (EPOLLIN | EPOLLRDHUP)) && sin != it->seq_in) edge |= ready & (EPOLLIN | EPOLLRDHUP);
            if ((ready & EPOLLOUT) && sout != it->seq_out) edge |= EPOLLOUT;
            report = it->fresh ? ready != 0 : edge != 0;
            if (out) { it->last_ready = ready; it->seq_in = sin; it->seq_out = sout; if (!ready) it->fresh = 0; }
        }
        if (!report) { pp = &it->next; continue; }
        if (!out) { n++; pp = &it->next; continue; }
        uint8_t *e = out + 12 * n;
        memcpy(e, &ready, 4);
        memcpy(e + 4, &it->data, 8);
        n++;
        it->fresh = 0;
        if (it->events & EPOLLONESHOT) it->disabled = 1;
        /* level-triggered: to the back, so the next call starts with the others */
        *pp = it->next;
        it->next = 0;
        *mtail = it;
        mtail = &it->next;
    }
    if (moved) {
        struct epitem **pp = &ep->items;
        while (*pp) pp = &(*pp)->next;
        *pp = moved;
    }
    return n;
}

/* does epoll `in` (or an epoll it watches) watch `target`? depth-limited */
static int ep_reaches(struct epoll *in, struct epoll *target, int depth)
{
    if (in == target) return 1;
    if (depth > 5) return 1;
    for (struct epitem *it = in->items; it; it = it->next) {
        void *o = 0;
        if (proc_pfile_ops(it->f, &o) == &epoll_ops && ep_reaches((struct epoll *)o, target, depth + 1)) return 1;
    }
    return 0;
}

static long sys_epoll_create(int flags, int legacy_size)
{
    if (legacy_size >= 0 ? legacy_size <= 0 : (flags & ~02000000)) return -EINVAL;
    struct epoll *ep = kzalloc(sizeof *ep);
    if (!ep) return -ENOMEM;
    int fd = proc_fd_new_obj(&epoll_ops, ep, O_RDWR, (flags & 02000000) != 0);
    if (fd < 0) kmfree(ep);
    return fd;
}

static long sys_epoll_ctl(struct uthread *t, int epfd, int op, int fd, uint64_t uev)
{
    struct epoll *ep = proc_fd_obj(epfd, &epoll_ops);
    if (!ep) return proc_fd_kind(epfd) ? -EINVAL : -EBADF;
    uint32_t events = 0;
    uint64_t data = 0;
    if (op != 2) {
        uint8_t e[12];
        if (ucopy_in(t->up->mm, e, uev, 12, 1)) return -EFAULT;
        memcpy(&events, e, 4);
        memcpy(&data, e + 4, 8);
    }
    struct pfile *f = proc_fd_get(fd);
    if (!f) return -EBADF;
    long r = 0;
    void *o = 0;
    struct epitem *it = ep->items;
    while (it && !(it->f == f && it->fd == fd)) it = it->next;
    if (op < 1 || op > 3) r = -EINVAL;
    else if (fd == epfd) r = -EINVAL;
    else if (proc_pfile_kind(f) == 1) r = -EPERM;                     /* regular files and directories */
    else if (op == 1) {
        if (it) r = -EEXIST;
        else if (proc_pfile_ops(f, &o) == &epoll_ops && ep_reaches((struct epoll *)o, ep, 0)) r = -ELOOP;
        else if (proc_pfile_ops(f, &o) == &memfd_ops) r = -EPERM;
        else if (ep->n >= EP_MAX_ITEMS || (FENCED(t) && fence_crowd(ep, f))) r = -ENOSPC;
        else if (!(it = kzalloc(sizeof *it))) r = -ENOMEM;
        else {
            it->ep = ep;
            it->f = f;
            it->fd = fd;
            it->events = events;
            it->data = data;
            it->fresh = 1;
            struct epitem **pp = &ep->items;
            ln_get();                                   /* smp-linux */
            while (*pp) pp = &(*pp)->next;
            *pp = it;
            ln_put();
            it->gnext = all_items;
            all_items = it;
            ep->n++;
        }
    } else if (!it) r = -ENOENT;
    else if (op == 2) item_unlink(it);
    else {
        if ((events & EPOLLEXCLUSIVE) || (it->events & EPOLLEXCLUSIVE)) r = -EINVAL;
        else {
            ln_get();                                   /* smp-linux */
            it->events = events;
            it->data = data;
            it->disabled = 0;
            it->fresh = 1;
            it->last_ready = 0;
            ln_put();
        }
    }
    proc_pfile_put(f);                                /* the item's reference is weak */
    /* nested epolls and waiters re-check: those of ep watch it, nested ones and poll on an epoll watch ~0 (proc_pfile_kobj).  smp-linux:
     * not kpoll_kick, which woke every wait without the kernel's lock on the computer, each MOD of a one-shot item */
    if (!r) kpoll_kick_obj(ep);
    return r;
}

static long sys_epoll_wait(struct uthread *t, int epfd, uint64_t uev, int max, int64_t timeout_ns)
{
    struct epoll *ep = proc_fd_obj(epfd, &epoll_ops);
    if (!ep) return proc_fd_kind(epfd) ? -EINVAL : -EBADF;
    if (max <= 0 || max > 65536) return -EINVAL;
    int cap = max > 256 ? 256 : max;
    uint8_t *k = kmalloc((size_t)cap * 12);
    if (!k) return -ENOMEM;
    uint64_t deadline = until(timeout_ns);
    long res;
    for (;;) {
        struct ksnap sn;
        ksnap_take(&sn);
        int slow = 0;
        int lb = ln_on;                                 /* smp-linux: the scan moves items and writes their state */
        if (lb) { ln_get(); ln_ep_busy++; ln_put(); }
        int n = ep_scan(ep, k, cap, &slow);
        if (lb) { ln_get(); ln_ep_busy--; ln_put(); }
        if (n) { res = n; break; }
        if (timeout_ns == 0 || (deadline && clock_ns() >= deadline)) { res = 0; break; }
        struct kpset ks = { 0 };                    /* its items (and epoll_ctl on it) */
        kpset_add(&ks, ep);
        for (struct epitem *it = ep->items; it && ks.mask != ~0ull; it = it->next) kpset_add(&ks, ux_pfile_kobj(it->f));
        if (ksnap_sleep(t, &sn, deadline, slow, &ks)) { res = -EINTR; break; }
        if (!proc_fd_obj(epfd, &epoll_ops)) { res = -EBADF; break; }
    }
    if (res > 0 && ucopy_out(t->up->mm, uev, k, (size_t)res * 12, 1)) res = -EFAULT;
    kmfree(k);
    return res;
}

/* ------------------------------------------------------------ eventfd */
#define EFD_SEMAPHORE 1
#define EFD_NONBLOCK  04000
#define EFD_CLOEXEC   02000000
#define EFD_MAX       0xfffffffffffffffeull
struct eventfd {
    uint64_t count;
    int sem;
    uint32_t seq_in, seq_out;
    struct waitq q;
};
const struct kobj_ops eventfd_ops;
/* kvm.ko takes the interrupts that a program gives a guest through eventfds */
static int (*volatile efd_hook)(void *obj);
void ux_set_efd_hook(int (*fn)(void *obj));
void ux_set_efd_hook(int (*fn)(void *obj)) { efd_hook = fn; }
static void efd_changed(struct eventfd *e) { waitq_wake_all(&e->q); kpoll_kick_obj(e); }
/* takes the count (0: nothing there); ln_lock */
static uint64_t efd_take(struct eventfd *e)
{
    uint64_t v = e->sem && e->count ? 1 : e->count;
    e->count -= v;
    if (v) e->seq_out++;
    return v;
}
static ssize_t efd_read(void *o, void *buf, size_t n, int ff)
{
    struct eventfd *e = o;
    if (n < 8) return -EINVAL;
    struct lnw w;
    uint64_t v;
    int r = 0;
    lnw_add(&w, e);
    for (;;) {
        ln_get();
        v = efd_take(e);
        ln_put();
        if (v) break;
        if (ff & O_NONBLOCK) { r = -EAGAIN; break; }
        r = ux_wait(&e->q, 0);
        if (r == -EINTR || r == -EAGAIN) break;
    }
    lnw_del(&w);
    if (!v) return r;
    memcpy(buf, &v, 8);
    efd_changed(e);
    return 8;
}
static ssize_t efd_write(void *o, const void *buf, size_t n, int ff)
{
    struct eventfd *e = o;
    if (n < 8) return -EINVAL;
    uint64_t v;
    memcpy(&v, buf, 8);
    if (v == 0xffffffffffffffffull) return -EINVAL;
    int (*hook)(void *) = efd_hook;
    if (hook && v && EFD_MAX - e->count >= v && hook(e)) return 8;
    struct lnw w;
    int r = 0, ok;
    lnw_add(&w, e);
    for (;;) {
        ln_get();
        ok = EFD_MAX - e->count >= v;
        if (ok) { e->count += v; if (v) e->seq_in++; }
        ln_put();
        if (ok) break;
        if (ff & O_NONBLOCK) { r = -EAGAIN; break; }
        r = ux_wait(&e->q, 0);
        if (r == -EINTR || r == -EAGAIN) break;
    }
    lnw_del(&w);
    if (!ok) return r;
    efd_changed(e);
    return 8;
}
static int efd_poll(void *o)
{
    struct eventfd *e = o;
    return (e->count ? KP_IN | KP_RDNORM : 0) | (e->count < EFD_MAX ? KP_OUT | KP_WRNORM : 0);
}
static uint32_t efd_seq(void *o, int out) { struct eventfd *e = o; return out ? e->seq_out : e->seq_in; }
static void efd_release(void *o) { ln_drop_obj(o); kmfree(o); }
const struct kobj_ops eventfd_ops = {
    .name = "anon_inode:[eventfd]", .kind = KO_EVENTFD,
    .read = efd_read, .write = efd_write, .poll = efd_poll, .release = efd_release, .seq = efd_seq,
};

static long sys_eventfd(uint32_t initval, int flags)
{
    if (flags & ~(EFD_SEMAPHORE | EFD_NONBLOCK | EFD_CLOEXEC)) return -EINVAL;
    struct eventfd *e = kzalloc(sizeof *e);
    if (!e) return -ENOMEM;
    e->count = initval;
    e->sem = (flags & EFD_SEMAPHORE) != 0;
    int fd = proc_fd_new_obj(&eventfd_ops, e, O_RDWR | (flags & EFD_NONBLOCK), (flags & EFD_CLOEXEC) != 0);
    if (fd < 0) kmfree(e);
    return fd;
}

/* ------------------------------------------------------------ inotify */
/* A minimal inotify: the fd works (poll, read, close) and add_watch hands out
 * watch numbers, but no event is ever reported (DeviOS's file systems do not
 * tell anyone about changes yet).  glib's file monitors (GTK, Firefox) take it
 * as a working inotify instead of logging ENOSYS and falling back. */
#define KO_INOTIFY 7
struct inotify {
    int next_wd;
    struct waitq q;
};
const struct kobj_ops inotify_ops;
static ssize_t ino_read(void *o, void *buf, size_t n, int ff)
{
    struct inotify *in = o;
    (void)buf;
    (void)n;                                    /* ino-read0: Linux says EINVAL only for an event that does not fit, and none ever comes */
    for (;;) {                                  /* nothing ever arrives: wait until a signal */
        if (ff & O_NONBLOCK) return -EAGAIN;
        int r = ux_wait(&in->q, 0);
        if (r == -EINTR || r == -EAGAIN) return r;
    }
}
static int ino_poll(void *o) { (void)o; return 0; }
static uint32_t ino_seq(void *o, int out) { (void)o; (void)out; return 0; }
static void ino_release(void *o) { kmfree(o); }
const struct kobj_ops inotify_ops = {
    .name = "anon_inode:inotify", .kind = KO_INOTIFY,
    .read = ino_read, .poll = ino_poll, .release = ino_release, .seq = ino_seq,
};
/* What a wait on f names (kobj.h): the core's answer, but an inotify its own object.  The core gives a kind it does not know
 * KPOLL_ANY ("wake me for any kick"), and since nothing ever arrives on an inotify, its waiters (Chromium's and GLib's file
 * watchers: Discord, Firefox, Electron programs) were woken by every kick on the computer and looked again on CPU 0: "Discord
 * tid 79: system call 7 (...
 * NOTE-poll-wakeups).  Nothing kicks it: they sleep until their timeout, a signal or another of their files, as on Linux while
 * no file changes.  Once inotify reports events, whatever queues one kicks this object. */
const void *ux_pfile_kobj(struct pfile *f)
{
    void *o = 0;
    if (f && proc_pfile_ops(f, &o) == &inotify_ops && o) return o;
    return proc_pfile_kobj(f);
}
const void *ux_fd_kobj(int fd)
{
    void *o = 0;
    if (proc_fd_ops(fd, &o) == &inotify_ops && o) return o;
    return proc_fd_kobj(fd);
}

static long sys_inotify_init(int flags)
{
    if (flags & ~(O_NONBLOCK | EFD_CLOEXEC)) return -EINVAL;
    struct inotify *in = kzalloc(sizeof *in);
    if (!in) return -ENOMEM;
    in->next_wd = 1;
    int fd = proc_fd_new_obj(&inotify_ops, in, O_RDONLY | (flags & O_NONBLOCK), (flags & EFD_CLOEXEC) != 0);
    if (fd < 0) kmfree(in);
    return fd;
}

static long sys_inotify_add_watch(int fd, uint32_t mask)
{
    struct inotify *in = proc_fd_obj(fd, &inotify_ops);
    if (!in) return -EBADF;
    if (!(mask & 0xFFFu)) return -EINVAL;       /* no event asked for */
    return in->next_wd++;
}

/* ------------------------------------------------------------ timerfd */
#define TFD_TIMER_ABSTIME 1
#define TFD_TIMER_CANCEL_ON_SET 2
struct timerfd {
    int clock;                            /* 0 REALTIME, 1 MONOTONIC (and the others like it); + 2: a fenced program's */
    uint64_t interval;                    /* ns */
    uint64_t next;                        /* monotonic ns of the next expiry, 0 = disarmed */
    uint64_t ticks;                       /* expirations not read yet */
    int ktid;                             /* the ktimer that kicks at `next` */
    uint32_t seq;
    struct waitq q;
};
const struct kobj_ops timerfd_ops;

static void tfd_fire(void *arg)
{
    struct timerfd *tf = arg;
    tf->ktid = 0;
    fence_timer_back(tf->clock & 2);
    waitq_wake_all(&tf->q);
    kpoll_kick_obj(tf);
}
/* bring ticks up to date and make sure a ktimer will kick at the next expiry */
static void tfd_update(struct timerfd *tf)
{
    uint64_t now = clock_ns();
    if (tf->next && now >= tf->next) {
        uint64_t n = 1;
        if (tf->interval) {
            n += (now - tf->next) / tf->interval;
            tf->next += n * tf->interval;
        } else {
            tf->next = 0;
        }
        tf->ticks += n;
        tf->seq++;
    }
    if (tf->next && !tf->ktid && fence_timer(tf->clock & 2)) {
        uint64_t ms = (tf->next - now + 999999) / 1000000;
        tf->ktid = ktimer_start(ms ? (uint32_t)(ms > 0x7fffffff ? 0x7fffffff : ms) : 1, tfd_fire, tf);
    }
}
static void tfd_disarm(struct timerfd *tf)
{
    if (tf->ktid) { ktimer_cancel(tf->ktid); fence_timer_back(tf->clock & 2); }
    tf->ktid = 0;
    tf->next = 0;
}
static int tfd_slow(void *o) { struct timerfd *tf = o; return tf->next && tf->ktid <= 0; }     /* it got no timer: look again and again */
static ssize_t tfd_read(void *o, void *buf, size_t n, int ff)
{
    struct timerfd *tf = o;
    if (n < 8) return -EINVAL;
    for (;;) {
        tfd_update(tf);
        if (tf->ticks) break;
        if (ff & O_NONBLOCK) return -EAGAIN;
        int r = ux_wait(&tf->q, tfd_slow(tf) ? KPOLL_SLOW_MS : 0);
        if (r == -EINTR || r == -EAGAIN) return r;
    }
    memcpy(buf, &tf->ticks, 8);
    tf->ticks = 0;
    return 8;
}
static int tfd_poll(void *o)
{
    struct timerfd *tf = o;
    tfd_update(tf);
    return tf->ticks ? KP_IN | KP_RDNORM : 0;
}
static uint32_t tfd_seq(void *o, int out) { return out ? 0 : ((struct timerfd *)o)->seq; }
static void tfd_release(void *o) { tfd_disarm(o); kmfree(o); }
const struct kobj_ops timerfd_ops = {
    .name = "anon_inode:[timerfd]", .kind = KO_TIMERFD,
    .read = tfd_read, .poll = tfd_poll, .release = tfd_release, .seq = tfd_seq, .slow = tfd_slow,
};

static long sys_timerfd_create(int clock, int flags)
{
    if (clock != 0 && clock != 1 && clock != 7 && clock != 8 && clock != 9) return -EINVAL;
    if (flags & ~(EFD_NONBLOCK | EFD_CLOEXEC)) return -EINVAL;
    struct timerfd *tf = kzalloc(sizeof *tf);
    if (!tf) return -ENOMEM;
    tf->clock = ((clock == 0 || clock == 8) ? 0 : 1) | (fence_hides() ? 2 : 0);
    int fd = proc_fd_new_obj(&timerfd_ops, tf, O_RDWR | (flags & EFD_NONBLOCK), (flags & EFD_CLOEXEC) != 0);
    if (fd < 0) kmfree(tf);
    return fd;
}

static void its_put(uint8_t *k, uint64_t interval, uint64_t value)
{
    int64_t v[4];
    v[0] = (int64_t)(interval / 1000000000ull);
    v[1] = (int64_t)(interval % 1000000000ull);
    v[2] = (int64_t)(value / 1000000000ull);
    v[3] = (int64_t)(value % 1000000000ull);
    memcpy(k, v, 32);
}
static void tfd_get(struct timerfd *tf, uint8_t *k)
{
    tfd_update(tf);
    uint64_t now = clock_ns();
    uint64_t left = tf->next ? (tf->next > now ? tf->next - now : 1) : 0;
    its_put(k, tf->interval, left);
}

static long sys_timerfd_settime(struct uthread *t, int fd, int flags, uint64_t unew, uint64_t uold)
{
    struct timerfd *tf = proc_fd_obj(fd, &timerfd_ops);
    if (!tf) return proc_fd_kind(fd) ? -EINVAL : -EBADF;
    if (flags & ~(TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET)) return -EINVAL;
    int64_t v[4];
    if (ucopy_in(t->up->mm, v, unew, 32, 1)) return -EFAULT;
    for (int i = 0; i < 4; i++)
        if (v[i] < 0 || ((i & 1) && v[i] >= 1000000000)) return -EINVAL;
    if (uold) {
        uint8_t k[32];
        tfd_get(tf, k);
        if (ucopy_out(t->up->mm, uold, k, 32, 1)) return -EFAULT;
    }
    tfd_disarm(tf);
    tf->ticks = 0;
    tf->interval = (uint64_t)v[0] * 1000000000ull + (uint64_t)v[1];
    uint64_t val = (uint64_t)v[2] * 1000000000ull + (uint64_t)v[3];
    if (val) {
        uint64_t now = clock_ns();
        if (flags & TFD_TIMER_ABSTIME) {
            uint64_t cnow = !(tf->clock & 1) ? ux_real_ns() : now;
            /* in the past: the overruns since then count at once (as Linux) */
            tf->next = val > cnow ? now + (val - cnow) : (cnow - val < now ? now - (cnow - val) : 1);
        } else {
            tf->next = now + val;
        }
        if (!tf->next) tf->next = 1;
        tfd_update(tf);
    }
    tf->seq++;
    kpoll_kick_obj(tf);
    return 0;
}

static long sys_timerfd_gettime(struct uthread *t, int fd, uint64_t ucur)
{
    struct timerfd *tf = proc_fd_obj(fd, &timerfd_ops);
    if (!tf) return proc_fd_kind(fd) ? -EINVAL : -EBADF;
    uint8_t k[32];
    tfd_get(tf, k);
    return ucopy_out(t->up->mm, ucur, k, 32, 1) ? -EFAULT : 0;
}

/* ------------------------------------------------------------ signalfd */
struct signalfd {
    uint64_t mask;                        /* bit s-1 */
    uint32_t seq;
};
const struct kobj_ops signalfd_ops;

/* the lowest signal in mask pending for the current thread (thread-directed
 * first, then the process's); dequeued with take */
static int sfd_pending(struct signalfd *s, int take, int *from)
{
    struct uthread *t = ux_cur();
    if (!t) return 0;
    uint64_t tp = t->sigpend & s->mask;
    if (tp) {
        int sig = __builtin_ctzll(tp) + 1;
        if (take) t->sigpend &= ~(1ull << (sig - 1));
        *from = -1;
        return sig;
    }
    uint32_t *pp = proc_sigpend_ptr(t->p);
    uint64_t ppend = (uint64_t)(*pp >> 1) & s->mask;
    if (ppend) {
        int sig = __builtin_ctzll(ppend) + 1;
        if (take) *pp &= ~(1u << sig);
        *from = sig < 32 ? t->up->si_from[sig] : 0;
        return sig;
    }
    return 0;
}
static ssize_t sfd_read(void *o, void *buf, size_t n, int ff)
{
    struct signalfd *s = o;
    if (n < 128) return -EINVAL;
    size_t done = 0;
    for (;;) {
        while (done + 128 <= n) {
            int from = 0;
            int sig = sfd_pending(s, 1, &from);
            if (!sig) break;
            uint8_t *k = (uint8_t *)buf + done;
            memset(k, 0, 128);
            uint32_t u = (uint32_t)sig;
            memcpy(k, &u, 4);
            int32_t code = from < 0 ? -6 : 0;              /* SI_TKILL / SI_USER */
            memcpy(k + 8, &code, 4);
            uint32_t pid = from > 0 ? (uint32_t)from : from < 0 ? (uint32_t)proc_pid(ux_cur()->p) : 0;
            memcpy(k + 12, &pid, 4);
            done += 128;
        }
        if (done) return (ssize_t)done;
        if (ff & O_NONBLOCK) return -EAGAIN;
        struct waitq q = { 0 };
        uint32_t gen = kpoll_gen();
        if (kpoll_wait(gen, 50) == -EINTR) return -EINTR;
        (void)q;
    }
}
static int sfd_poll(void *o)
{
    int from = 0;
    return sfd_pending((struct signalfd *)o, 0, &from) ? KP_IN | KP_RDNORM : 0;
}
static uint32_t sfd_seq(void *o, int out) { (void)o; return out ? 0 : kpoll_gen(); }
static void sfd_release(void *o) { kmfree(o); }
const struct kobj_ops signalfd_ops = {
    .name = "anon_inode:[signalfd]", .kind = KO_SIGNALFD,
    .read = sfd_read, .poll = sfd_poll, .release = sfd_release, .seq = sfd_seq,
};

static long sys_signalfd(struct uthread *t, int fd, uint64_t umask, uint64_t size, int flags)
{
    if (size != 8) return -EINVAL;
    if (flags & ~(EFD_NONBLOCK | EFD_CLOEXEC)) return -EINVAL;
    uint64_t m;
    if (ucopy_in(t->up->mm, &m, umask, 8, 1)) return -EFAULT;
    m &= ~((1ull << 8) | (1ull << 18));
    if (fd != -1) {
        struct signalfd *s = proc_fd_obj(fd, &signalfd_ops);
        if (!s) return proc_fd_kind(fd) ? -EINVAL : -EBADF;
        s->mask = m;
        kpoll_kick();
        return fd;
    }
    struct signalfd *s = kzalloc(sizeof *s);
    if (!s) return -ENOMEM;
    s->mask = m;
    int nfd = proc_fd_new_obj(&signalfd_ops, s, O_RDWR | (flags & EFD_NONBLOCK), (flags & EFD_CLOEXEC) != 0);
    if (nfd < 0) kmfree(s);
    return nfd;
}

/* ------------------------------------------------------------ dispatcher */
static int64_t ts_to_ns(struct uthread *t, uint64_t u)
{
    if (!u) return -1;
    int64_t v[2];
    if (ucopy_in(t->up->mm, v, u, 16, 1)) return -2;
    if (v[0] < 0 || v[1] < 0 || v[1] >= 1000000000) return -3;
    return ts_ns(v[0], v[1]);
}

long ux_sys_event(struct uthread *t, long nr)
{
    uint64_t a0 = UARG0(t), a1 = UARG1(t), a2 = UARG2(t), a3 = UARG3(t), a4 = UARG4(t), a5 = UARG5(t);
    switch (nr) {
    case 213: return sys_epoll_create(0, (int)a0);
    case 291: return sys_epoll_create((int)a0, -1);
    case 233: return sys_epoll_ctl(t, (int)a0, (int)a1, (int)a2, a3);
    case 232: return sys_epoll_wait(t, (int)a0, a1, (int)a2, ln_left(t, nr, ms_ns((int)a3)));
    case 281: {
        int r = ux_temp_sigmask(t, a4, a5);
        if (r) return r;
        return sys_epoll_wait(t, (int)a0, a1, (int)a2, ln_left(t, nr, ms_ns((int)a3))); }
    case 441: {
        int64_t ns = ts_to_ns(t, a3);
        if (ns == -2) return -EFAULT;
        if (ns == -3) return -EINVAL;
        int r = ux_temp_sigmask(t, a4, a5);
        if (r) return r;
        return sys_epoll_wait(t, (int)a0, a1, (int)a2, ns); }
    case 284: return sys_eventfd((uint32_t)a0, 0);
    case 290: return sys_eventfd((uint32_t)a0, (int)a1);
    case 283: return sys_timerfd_create((int)a0, (int)a1);
    case 286: return sys_timerfd_settime(t, (int)a0, (int)a1, a2, a3);
    case 287: return sys_timerfd_gettime(t, (int)a0, a1);
    case 282: return sys_signalfd(t, (int)a0, a1, a2, 0);
    case 289: return sys_signalfd(t, (int)a0, a1, a2, (int)a3);
    case 319: return ux_memfd_create(t, a0, (uint32_t)a1);
    case 253: return sys_inotify_init(0);
    case 294: return sys_inotify_init((int)a0);
    case 254: return sys_inotify_add_watch((int)a0, (uint32_t)a2);
    case 255: return proc_fd_obj((int)a0, &inotify_ops) ? 0 : -EBADF;   /* inotify_rm_watch */
    }
    return NEED_CPU0;
}
