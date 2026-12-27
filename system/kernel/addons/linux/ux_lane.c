/* ux_lane.c -- the calls of ux_lane.h: send, recv, eventfd and poll on the thread's own CPU, without the kernel's lock.
 * Each answers, parks the thread (UX_PARKED) or says NEED; then the thread's kernel task does the whole call the old way,
 * so nothing may have happened yet when a NEED is given. */
#define LN_MAX  262144u                                 /* a send: at most so much, copied before the lock is taken */
#define LN_HOLD 65536u                                  /* a recv: at most so much, copied with the lock held; the rest is a short answer */
#define LN_IOV  8

/* the old way has just used fd: what is it?  (kernel's lock held; nothing may wait between the look and the entry) */
static void ln_note(struct uthread *t, int fd)
{
    if (fd < 0 || !ln_on || FENCED(t) || CAGED(t)) return;
    void *o = 0;
    const struct kobj_ops *ops = proc_fd_ops(fd, &o);
    int kind = 0;
    if (ops == &sock_ops) {
        struct usock *s = o;
        if (s->type == SOCK_STREAM && s->state == ST_CONNECTED && s->peer && !s->icmp && !s->kernel) kind = 1;
    } else if (ops == &eventfd_ops) kind = 2;
    if (!kind) return;
    int nonblock = (proc_fd_getflags(fd) & O_NONBLOCK) != 0;
    struct lane *l = ln_at(t->up, fd);
    if (l->up == t->up && l->fd == fd && l->o == o && l->kind == kind && l->nonblock == nonblock) return;
    ln_get();
    l->up = t->up;
    l->fd = fd;
    l->kind = (uint8_t)kind;
    l->nonblock = (uint8_t)nonblock;
    l->o = o;
    ln_put();
}

/* ln_lock is held */
static struct lane *ln_find(struct uthread *t, int fd)
{
    struct lane *l = ln_at(t->up, fd);
    return l->o && l->up == t->up && l->fd == fd ? l : 0;
}
/* does a kernel task wait for o?  Only the old way can wake it */
static int ln_ktask(const void *o)
{
    for (struct lnw *w = lnw_head; w; w = w->next) if (w->o == o) return 1;
    uint64_t b = kpoll_bit(o);
    for (struct kpw *w = kpw_head; w; w = w->next) {
        const struct kpset *ks = w->set;
        if (ks->mask & b) return 1;
        for (int i = 0; i < ks->n; i++) if (ks->o[i] == o) return 1;
    }
    return 0;
}
/* o has changed: what kpoll_kick_obj does, for those that no kernel task has to be woken for */
static struct uthread *ln_kick(const void *o)
{
    __atomic_add_fetch(&kgen, 1, __ATOMIC_SEQ_CST);
    ln_last[ln_hash(o)] = ++ln_seq;
    ln_kq = 1;
    return ln_collect(o);
}

/* the socket this call may send on, and to whom; 0: the old way */
static struct usock *ln_dest(struct uthread *t, int fd, struct lane **lp)
{
    struct lane *l = *lp = ln_find(t, fd);
    if (!l || l->kind != 1) return 0;
    struct usock *s = l->o, *r = s->peer;
    if (!r || s->state != ST_CONNECTED || s->shut_wr || s->peer_gone || s->err || r->shut_rd || r->passcred || ln_ktask(r)) return 0;
    return r;
}
static long ln_send(struct uthread *t, int fd, const uint64_t *iov, int cnt, int flags)
{
    if (flags & ~(0x40 | 0x4000 | 0x8000)) return NEED;                 /* DONTWAIT, NOSIGNAL, MORE */
    uint64_t n = 0;
    for (int i = 0; i < cnt; i++) { if (iov[2 * i + 1] > LN_MAX) return NEED; n += iov[2 * i + 1]; }
    if (!n) return NEED;
    struct lane *l;
    ln_get();
    struct usock *r = ln_dest(t, fd, &l);
    int room = r ? queue_room(r) : 0, nonblock = r && (l->nonblock || (flags & 0x40));
    ln_put();
    if (!r) return NEED;
    if (room <= 0) return nonblock ? -EAGAIN : NEED;
    if (!nonblock && (n > (uint64_t)room || n > LN_MAX)) return NEED;    /* who is ready to wait gets it from the old way */
    if (n > (uint64_t)room) n = (uint64_t)room;
    if (n > LN_MAX) n = LN_MAX;
    struct umsg *m = msg_new((uint32_t)n);
    if (!m) return NEED;
    uint64_t at = 0;
    for (int i = 0; i < cnt && at < n; i++) {
        uint64_t c = iov[2 * i + 1] < n - at ? iov[2 * i + 1] : n - at;
        if (c && ucopy_in(MM(t), m->data + at, iov[2 * i], (size_t)c, 0)) { kmfree(m); return NEED; }
        at += c;
    }
    struct uthread *w = 0;
    ln_get();
    r = ln_dest(t, fd, &l);
    if (r && queue_room(r) >= (int)n) { q_add(r, m); w = ln_kick(r); }
    else r = 0;
    ln_put();
    if (!r) { kmfree(m); return NEED; }
    ln_run(w);
    ln_did[0]++;
    return (long)n;
}

static long ln_recv(struct uthread *t, long nr, int fd, uint64_t ubuf, uint64_t n, int flags)
{
    if (!n || (flags & ~(0x40 | 0x4000 | MSG_WAITALL))) return NEED;
    if (n > LN_HOLD) {
        if (flags & MSG_WAITALL) return NEED;                           /* all or nothing: no short answer */
        n = LN_HOLD;
    }
    long done = 0, res = 0;
    struct umsg *gone = 0;
    struct uthread *w = 0;
    ln_get();
    struct lane *l = ln_find(t, fd);
    struct usock *s = l && l->kind == 1 ? l->o : 0, *p = s ? s->peer : 0;
    if (!p || s->state != ST_CONNECTED || s->passcred || s->err || s->shut_rd) res = NEED;
    else if (!s->rq) {
        if (s->peer_eof) res = NEED;
        else if (l->nonblock || (flags & 0x40)) { res = -EAGAIN; ln_did[2]++; }
        else if (s->rcvtimeo_ms) res = NEED;
        else {
            const void *o = s;
            res = ln_park(t, &o, 1, 0, nr) ? UX_PARKED : NEED;
        }
    } else if ((flags & MSG_WAITALL) && s->rq_bytes < n && !l->nonblock) res = NEED;
    else {
        uint32_t cap0 = s->rcvbuf * 2 > UNIX_BUF ? s->rcvbuf * 2 : UNIX_BUF;
        int tight = queue_room(s) < (int)(cap0 / 2);            /* the sender may be short of room: it hears about it */
        if (tight && ln_ktask(p)) res = NEED;
        while (!res && s->rq && (uint64_t)done < n) {
            struct umsg *m = s->rq;
            if (m->nfds) { if (!done) res = NEED; break; }
            uint32_t c = m->len - m->off;
            if (c > n - (uint64_t)done) c = (uint32_t)(n - (uint64_t)done);
            if (ucopy_out(MM(t), ubuf + (uint64_t)done, m->data + m->off, c, 0)) { if (!done) res = NEED; break; }   /* nothing is taken yet */
            done += c;
            m->off += c;
            s->rq_bytes -= c;
            if (m->off < m->len) break;
            s->rq = m->next;
            if (!s->rq) s->rq_tail = 0;
            s->rq_n--;
            m->next = gone;
            gone = m;
        }
        if (done) {
            res = done;
            s->seq_out++;
            p->seq_out++;
            if (tight) w = ln_kick(p);
        }
    }
    ln_put();
    if (res == UX_PARKED) return res;                           /* t may run elsewhere already */
    while (gone) { struct umsg *x = gone->next; kmfree(gone); gone = x; }
    ln_run(w);
    if (done) ln_did[1]++;
    return res;
}

static long ln_event(struct uthread *t, long nr, int fd, uint64_t ubuf, uint64_t n)
{
    uint64_t v = 0;
    if (n < 8) return NEED;
    if (nr == 1) {
        if (ucopy_in(MM(t), &v, ubuf, 8, 0) || !v || v == ~0ull || (efd_hook && ln_kvm)) return NEED;
    } else if (ucopy_in(MM(t), &v, ubuf, 8, 0) || ucopy_out(MM(t), ubuf, &v, 8, 0)) return NEED;   /* the place for the answer is there and may be written */
    long res = 8;
    struct uthread *w = 0;
    ln_get();
    struct lane *l = ln_find(t, fd);
    struct eventfd *e = l && l->kind == 2 ? l->o : 0;
    if (!e || ln_ktask(e)) res = NEED;
    else if (nr == 1) {
        if (EFD_MAX - e->count < v) res = NEED;
        else { e->count += v; e->seq_in++; w = ln_kick(e); }
    } else if (!e->count) {
        const void *o = e;
        res = l->nonblock ? -EAGAIN : ln_park(t, &o, 1, 0, nr) ? UX_PARKED : NEED;
    } else {
        v = e->sem ? 1 : e->count;
        if (ucopy_out(MM(t), ubuf, &v, 8, 0)) res = NEED;
        else { (void)efd_take(e); w = ln_kick(e); }
    }
    ln_put();
    if (res == UX_PARKED) return res;
    ln_run(w);
    ln_did[3]++;
    return res;
}

static long ln_poll(struct uthread *t, uint64_t ufds, uint64_t nfds, int timeout_ms)
{
    uint8_t k[8 * LN_FDS];
    const void *o[LN_FDS];
    if (!nfds || nfds > LN_FDS || ucopy_in(MM(t), k, ufds, nfds * 8, 0)) return NEED;
    int n = 0, no = 0, miss = 0;
    ln_get();
    for (uint64_t i = 0; i < nfds && !miss; i++) {
        int fd, m = 0;
        int16_t ev, rev;
        memcpy(&fd, k + 8 * i, 4);
        memcpy(&ev, k + 8 * i + 4, 2);
        if (fd >= 0) {
            struct lane *l = ln_find(t, fd);
            if (!l || (l->kind == 1 && !((struct usock *)l->o)->peer)) { miss = 1; break; }      /* the other end is gone: rare */
            m = l->kind == 1 ? us_poll_bits(l->o) : efd_poll(l->o);
            o[no++] = l->o;
        }
        rev = (int16_t)(m & ((uint16_t)ev | 0x18));
        memcpy(k + 8 * i + 6, &rev, 2);
        if (rev) n++;
    }
    long res = n;
    if (miss || !no) res = NEED;
    else if (!n && timeout_ms) {
        uint64_t now = clock_ns(), dl;
        if (!ln_again(t, 7, &dl)) dl = timeout_ms > 0 ? now + (uint64_t)timeout_ms * 1000000 : 0;
        if (dl && now >= dl) res = 0;
        else if (ln_park(t, o, no, dl, 7)) res = UX_PARKED;
        else res = NEED;                                        /* a signal waits: the old way sees it */
    }
    ln_put();
    if (res == UX_PARKED) return res;
    if (res >= 0) {
        if (ucopy_out(MM(t), ufds, k, nfds * 8, 0)) return NEED;
        uint64_t dl;
        (void)ln_again(t, 7, &dl);                              /* done: the next poll begins anew */
        ln_did[4]++;
    }
    return res;
}

/* /proc/lanes: 1 or 0 written switches; read, the state and how many calls went which way since the start */
static void ln_set(int on)
{
    ln_on = on;
    if (!on) { ln_drop_up(0); ln_wake(0); }
}
static ssize_t lnf_read(void *ctx, void *buf, size_t n, uint64_t off, int f)
{
    char b[200];
    (void)ctx; (void)f;
    size_t l = (size_t)ksnprintf(b, sizeof b, "%d\nsent %llu received %llu empty %llu eventfd %llu polls %llu parked %llu woken %llu old way %llu\n", ln_on,
                                 (unsigned long long)ln_did[0], (unsigned long long)ln_did[1], (unsigned long long)ln_did[2], (unsigned long long)ln_did[3],
                                 (unsigned long long)ln_did[4], (unsigned long long)ln_did[5], (unsigned long long)ln_did[6], (unsigned long long)ln_did[7]);
    size_t r = off < l ? (l - off < n ? l - (size_t)off : n) : 0;
    if (r) memcpy(buf, b + off, r);
    return (ssize_t)r;
}
static ssize_t lnf_write(void *ctx, const void *buf, size_t n, uint64_t off, int f)
{
    const char *c = buf;
    (void)ctx; (void)off; (void)f;
    if (!n || (c[0] != '0' && c[0] != '1') || (n > 1 && c[1] != '\n')) return -EINVAL;
    ln_set(c[0] == '1');
    klog(KLOG_INFO, "linux: local sockets without the kernel's lock: %s", ln_on ? "on" : "off");
    return (ssize_t)n;
}
static const struct vfs_node_ops lnf_ops = { .read = lnf_read, .write = lnf_write };
static void ln_init(void)
{
    if (!ln_asked) { ln_asked = 1; ln_set(kcmdline_int("linux.lanes", 0) != 0); }       /* once: a new linux.ko keeps what is set */
    vfs_synth_node("/proc/lanes", S_IFREG | 0600, 0, &lnf_ops, 0);
}

static long ln_do(struct uthread *t, long nr)
{
    int fd = (int)UARG0(t);
    uint64_t one[2] = { UARG1(t), UARG2(t) };
    switch (nr) {
    case 7: return ln_poll(t, UARG0(t), UARG1(t), (int)UARG2(t));
    case 45: return UARG4(t) ? NEED : ln_recv(t, nr, fd, one[0], one[1], (int)UARG3(t));      /* the sender's address wanted */
    case 44: return UARG4(t) ? NEED : ln_send(t, fd, one, 1, (int)UARG3(t));
    case 0: case 1: {
        struct lane *l = ln_at(t->up, fd);                      /* most reads are files: a look without the lock */
        if (l->up != t->up || l->fd != fd || !l->o) return NEED;
        if (l->kind == 2) return ln_event(t, nr, fd, one[0], one[1]);
        return nr ? ln_send(t, fd, one, 1, 0) : ln_recv(t, nr, fd, one[0], one[1], 0); }
    case 46: {
        uint64_t h[7], iov[2 * LN_IOV];
        struct lane *l = ln_at(t->up, fd);
        if (l->up != t->up || l->fd != fd || l->kind != 1) return NEED;
        if (ucopy_in(MM(t), h, UARG1(t), 56, 0) || h[0] || h[5] || !h[3] || h[3] > LN_IOV) return NEED;   /* a name, files, many pieces */
        if (ucopy_in(MM(t), iov, h[2], (size_t)h[3] * 16, 0)) return NEED;
        return ln_send(t, fd, iov, (int)h[3], (int)UARG2(t)); }
    }
    return NEED;
}
static long ln_fast(struct uthread *t, long nr)
{
    if (nr != 7 && ln_mine(t)) t->pk_uaddr = 0;                 /* it is back from ln_park: no signal may take the mark for "still there" */
    if (!ln_on || FENCED(t) || CAGED(t)) return NEED;
    long r = ln_do(t, nr);
    if (r == NEED) ln_did[7]++;
    return r;
}
