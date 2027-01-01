/* ux_lane.c -- the calls of ux_lane.h: send, recv, eventfd and poll on the thread's own CPU, without the kernel's lock.
 * Each answers, parks the thread (UX_PARKED) or says NEED; then the thread's kernel task does the whole call the old way,
 * so nothing may have happened yet when a NEED is given. */
#define LN_MAX  262144u                                 /* a send: at most so much, copied before the lock is taken */
#define LN_HOLD 65536u                                  /* a recv: at most so much, copied with the lock held; the rest is a short answer */
#define LN_IOV  8

/* the old way has just used fd: what is it?  (kernel's lock held; nothing may wait between the look and the entry) */
static void ln_note(struct uthread *t, int fd)
{
    if (fd < 0 || !ln_on || (FENCED(t) && !fence_lane(t)) || CAGED(t)) return;
    void *o = 0;
    const struct kobj_ops *ops = proc_fd_ops(fd, &o);
    int kind = 0, ns = -1;
    if (ops == &sock_ops) {
        struct usock *s = o;
        if (s->type == SOCK_STREAM && s->state == ST_CONNECTED && s->peer && !s->icmp && !s->kernel) kind = 1;
        else if (s->type == SOCK_STREAM && s->state == ST_CONNECTED && !s->peer && s->ns >= 0 && !s->icmp && !s->conn_task && ln_nf) {
            kind = LN_TCP;                                  /* smp-net: TCP to another computer */
            ns = s->ns;
        }
    } else if (ops == &eventfd_ops) kind = 2;
    else if (ops == &epoll_ops) kind = 4;                               /* smp-linux */
    else if (!ops) {                                                    /* smp-linux: a pipe's end, for poll */
        struct pfile *f = proc_fd_get(fd);
        if (f && proc_pfile_kind(f) == 2) { kind = 3; o = f; }
        if (f) proc_pfile_put(f);                                       /* the fd keeps its own reference */
    }
    if (!kind) return;
    int nonblock = (proc_fd_getflags(fd) & O_NONBLOCK) != 0;
    struct lane *l = ln_at(t->up, fd);
    if (l->up == t->up && l->fd == fd && l->o == o && l->kind == kind && l->nonblock == nonblock && (kind != LN_TCP || ln_tcp[l - lanes].ns == ns))
        return;
    uint64_t id = 0;
    if (kind == LN_TCP) {                                   /* which connection: before ln_lock (netfast.h's order) */
        const struct netp_fast *f = ln_nf_get();
        if (!f) return;
        id = f->ident(ns);
        ln_nf_put();
        if (!id) return;
    }
    ln_get();
    l->up = t->up;
    l->fd = fd;
    l->kind = (uint8_t)kind;
    l->nonblock = (uint8_t)nonblock;
    l->o = o;
    ln_tcp[l - lanes].ns = ns;
    ln_tcp[l - lanes].id = id;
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

/* ------------------------------------------------------------ p1-ipc: wake-ups handed on (ux_lane.h) */
/* ln_lock is held: is there room for one more?  (A call that would need it and finds none goes the old way.) */
static int ln_dq_room(void) { return ln_dqn < LN_DQ; }
/* ln_lock is held, o has changed and a kernel task waits for it: CPU 0 wakes it.  1: the list was empty (the caller sends
 * CPU 0 its IPI after letting go of ln_lock: ln_dq_call) */
static int ln_defer(const void *o, int kind)
{
    for (int i = 0; i < ln_dqn; i++) if (ln_dq[i].o == o) return 0;
    if (ln_dqn >= LN_DQ) return 0;                      /* (the caller looked with ln_dq_room: not reached) */
    ln_dq[ln_dqn].o = o;
    ln_dq[ln_dqn].kind = (uint8_t)kind;
    ln_did3[5]++;
    return ln_dqn++ == 0;
}
static void ln_dq_call(int first) { if (first) { ln_did3[6]++; tm_need(clock_ns()); } }
static void ln_dq_drop(const void *o)                    /* ln_lock is held: o is about to be freed */
{
    for (int i = 0; i < ln_dqn; i++)
        if (ln_dq[i].o == o) { ln_dq[i] = ln_dq[ln_dqn - 1]; ln_dqn--; return; }
}
/* the kernel's lock is held (CPU 0's pk_timeouts; ln_set): the old way's wake-up for each object handed on.  Objects are only
 * freed with the kernel's lock, after ln_drop_obj took them out, so those taken here live until this is over */
static void ln_dq_run(void)
{
    struct ln_dqe q[LN_DQ];
    ln_get();
    int n = ln_dqn;
    if (n > 0) memcpy(q, ln_dq, (size_t)n * sizeof q[0]);
    ln_dqn = 0;
    ln_put();
    for (int i = 0; i < n; i++) {
        if (q[i].kind == 1) wake((struct usock *)q[i].o);
        else if (q[i].kind == 2) efd_changed((struct eventfd *)q[i].o);
        else if (q[i].kind == 3 && ln_pipe_wake) ln_pipe_wake((struct pfile *)q[i].o);
        ln_did3[7]++;
    }
}

/* the socket this call may send on, and to whom; 0: the old way.  *kt: a kernel task waits for r (the caller hands its
 * wake-up on: ln_defer) */
static struct usock *ln_dest(struct uthread *t, int fd, struct lane **lp, int *kt)
{
    struct lane *l = *lp = ln_find(t, fd);
    *kt = 0;
    if (!l || l->kind != 1) return 0;
    struct usock *s = l->o, *r = s->peer;
    if (!r || s->state != ST_CONNECTED || s->shut_wr || s->peer_gone || s->err || r->shut_rd || r->passcred) return 0;
    if (!ln_so_free(t, s)) { ln_sod[2]++; return 0; }        /* smp-net 3: another thread's send call is in the middle of s */
    if ((*kt = ln_ktask(r)) && !ln_dq_room()) return 0;     /* p1-ipc: was always the old way */
    return r;
}
static long ln_send(struct uthread *t, int fd, const uint64_t *iov, int cnt, int flags)
{
    if (flags & ~(0x40 | 0x4000 | 0x8000)) return NEED;                 /* DONTWAIT, NOSIGNAL, MORE */
    uint64_t n = 0;
    for (int i = 0; i < cnt; i++) { if (iov[2 * i + 1] > LN_MAX) return NEED; n += iov[2 * i + 1]; }
    if (!n) return NEED;
    struct lane *l;
    int kt = 0, first = 0;
    ln_get();
    struct usock *r = ln_dest(t, fd, &l, &kt);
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
    r = ln_dest(t, fd, &l, &kt);
    if (r && queue_room(r) >= (int)n) { q_add(r, m); w = ln_kick(r); if (kt) first = ln_defer(r, 1); }
    else r = 0;
    ln_put();
    if (!r) { kmfree(m); return NEED; }
    ln_run(w);
    ln_dq_call(first);
    ln_did[0]++;
    return (long)n;
}

/* c bytes from src to the call's pieces, at offset at of them all (ucopy_out without waiting): 0, or -1 */
static int ln_iov_out(struct uthread *t, const uint64_t *iov, int cnt, uint64_t at, const void *src, uint64_t c)
{
    const uint8_t *p = src;
    for (int i = 0; i < cnt && c; i++) {
        uint64_t len = iov[2 * i + 1];
        if (at >= len) { at -= len; continue; }
        uint64_t k = len - at < c ? len - at : c;
        if (ucopy_out(MM(t), iov[2 * i] + at, p, (size_t)k, 0)) return -1;
        p += k;
        c -= k;
        at = 0;
    }
    return c ? -1 : 0;
}
/* recvmsg's msghdr at uhdr: msg_flags and msg_controllen 0 (no control data comes here).  flags first: the program never
 * reads it before the answer, so when controllen cannot be written the old way still finds the header as it was given */
static int ln_hdr_zero(struct uthread *t, uint64_t uhdr)
{
    uint64_t z = 0;
    return ucopy_out(MM(t), uhdr + 48, &z, 4, 0) || ucopy_out(MM(t), uhdr + 40, &z, 8, 0) ? -1 : 0;
}
static long ln_recv_v(struct uthread *t, long nr, int fd, const uint64_t *iov, int cnt, int flags, uint64_t uhdr);
static long ln_recv(struct uthread *t, long nr, int fd, uint64_t ubuf, uint64_t n, int flags)
{
    uint64_t one[2] = { ubuf, n };
    return ln_recv_v(t, nr, fd, one, 1, flags, 0);
}
/* recv, read, recvmsg (p1-ipc: cnt pieces; MSG_CMSG_CLOEXEC means nothing when no files come).  uhdr: recvmsg's msghdr,
 * whose controllen and flags are written 0 only together with the first bytes taken: a NEED must leave the program's
 * header untouched, or the old way would find no place for the files of the message it then delivers */
static long ln_recv_v(struct uthread *t, long nr, int fd, const uint64_t *iov, int cnt, int flags, uint64_t uhdr)
{
    uint64_t n = 0;
    for (int i = 0; i < cnt; i++) n += iov[2 * i + 1];
    if (!n || (flags & ~(0x40 | 0x4000 | MSG_WAITALL | 0x40000000))) return NEED;
    if (n > LN_HOLD) {
        if (flags & MSG_WAITALL) return NEED;                           /* all or nothing: no short answer */
        n = LN_HOLD;
    }
    long done = 0, res = 0;
    struct umsg *gone = 0;
    struct uthread *w = 0;
    int first = 0;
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
        int pk = tight && ln_ktask(p);                          /* p1-ipc: its kernel task waits: the wake-up is handed on */
        if (pk && !ln_dq_room()) res = NEED;
        while (!res && s->rq && (uint64_t)done < n) {
            struct umsg *m = s->rq;
            if (m->nfds) { if (!done) res = NEED; break; }
            uint32_t c = m->len - m->off;
            if (c > n - (uint64_t)done) c = (uint32_t)(n - (uint64_t)done);
            if (ln_iov_out(t, iov, cnt, (uint64_t)done, m->data + m->off, c)) { if (!done) res = NEED; break; }   /* nothing is taken yet */
            if (!done && uhdr && ln_hdr_zero(t, uhdr)) { res = NEED; break; }                                       /* nor here */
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
            if (pk) first = ln_defer(p, 1);
        }
    }
    ln_put();
    if (res == UX_PARKED) return res;                           /* t may run elsewhere already */
    while (gone) { struct umsg *x = gone->next; kmfree(gone); gone = x; }
    ln_run(w);
    ln_dq_call(first);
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
    int kt = 0, first = 0;
    ln_get();
    struct lane *l = ln_find(t, fd);
    struct eventfd *e = l && l->kind == 2 ? l->o : 0;
    if (e) kt = ln_ktask(e);                                    /* p1-ipc: a kernel task waits for it: the wake-up is handed on */
    if (!e || (kt && !ln_dq_room())) res = NEED;
    else if (nr == 1) {
        if (EFD_MAX - e->count < v) res = NEED;
        else { e->count += v; e->seq_in++; w = ln_kick(e); if (kt) first = ln_defer(e, 2); }
    } else if (!e->count) {
        const void *o = e;
        res = l->nonblock ? -EAGAIN : ln_park(t, &o, 1, 0, nr) ? UX_PARKED : NEED;
    } else {
        v = e->sem ? 1 : e->count;
        if (ucopy_out(MM(t), ubuf, &v, 8, 0)) res = NEED;
        else { (void)efd_take(e); w = ln_kick(e); if (kt) first = ln_defer(e, 2); }
    }
    ln_put();
    if (res == UX_PARKED) return res;
    ln_run(w);
    ln_dq_call(first);
    ln_did[3]++;
    return res;
}

/* ------------------------------------------------------------ p1-ipc: pipes (kind 3), through the core's proc_pipe_lane */
struct ln_pcp { struct uthread *t; uint64_t u; int wr; };
static int ln_pcopy(void *ctx, char *p, size_t c, size_t off)   /* the core's copy: never waits for a page */
{
    struct ln_pcp *x = ctx;
    if (x->wr) return ucopy_in(MM(x->t), p, x->u + off, c, 0) ? -1 : 0;
    return ucopy_out(MM(x->t), x->u + off, p, c, 0) ? -1 : 0;
}
/* the core's functions, if it has them (a core of before: none, pipes go the old way); at linux.ko's start.  A core that gets
 * them by a live patch keeps its pipes the old way until the restart anyway (pipe_lane_ok in proc.c), so no later look */
static void ln_pipe_find(void)
{
    if (ln_pipe_lane) return;
    ln_pipe_wake = (void (*)(struct pfile *))mod_symbol("proc_pipe_wake");
    if (ln_pipe_wake) ln_pipe_lane = (ln_pipe_fn)mod_symbol("proc_pipe_lane");
}
/* read (nr 0) or write (1) of n bytes at ubuf on a pipe's end */
static long ln_pipe(struct uthread *t, long nr, int fd, uint64_t ubuf, uint64_t n)
{
    ln_pipe_fn fn = ln_pipe_lane;
    if (!fn || !n) return NEED;
    if (FENCED(t) && n > FENCE_ONCE) return NEED;               /* the fence cuts what it writes into pieces: the old way's */
    if (n > LN_HOLD) {
        if (nr) return NEED;                                    /* a write that may wait between its parts */
        n = LN_HOLD;                                            /* a read: what is there, at most so much */
    }
    struct ln_pcp x = { t, ubuf, nr == 1 };
    struct uthread *w = 0;
    long res;
    int kw = 0, first = 0;
    ln_get();
    struct lane *l = ln_find(t, fd);
    struct pfile *f = l && l->kind == 3 ? l->o : 0;
    const void *ko = f ? proc_pfile_kobj(f) : 0;               /* the core's pipe: what waits and kicks name */
    int room = ln_dq_room(), kt = ko ? ln_ktask(ko) : 0;
    if (!ko || (kt && !room)) res = NEED;
    else {
        res = fn(f, nr == 1, (size_t)n, nr == 1 && !l->nonblock, ln_pcopy, &x, room, &kw);
        if (res > 0) {
            w = ln_kick(ko);
            if (kt || kw) first = ln_defer(f, 3);
        } else if (res == -EAGAIN) {
            ln_did3[2]++;
            if (!l->nonblock) res = ln_park(t, &ko, 1, 0, nr) ? UX_PARKED : NEED;
        } else if (res < 0) res = NEED;                         /* -ENOSYS: the old way */
    }
    ln_put();
    if (res == UX_PARKED) { ln_did3[3]++; return res; }
    ln_run(w);
    ln_dq_call(first);
    if (res == NEED) ln_did3[4]++;
    else if (res >= 0) ln_did3[nr == 1]++;
    return res;
}

/* poll (nr 7) and ppoll (271, no signal mask): timeout_ns < 0 no limit, 0 none */
static long ln_poll(struct uthread *t, long nr, uint64_t ufds, uint64_t nfds, int64_t timeout_ns)
{
    uint8_t k[8 * LN_POLLMAX];
    const void *o[LN_POLLMAX];
    int tm[LN_POLLMAX], tns[LN_FDS], tev[LN_FDS], nt = 0;      /* smp-net: TCP lanes (at most LN_FDS), net.ko's bits asked before ln_lock (netfast.h) */
    int p0 = 0;                                                 /* engine-poll0: a TCP lane answered by nf_empty */
    uint64_t tid[LN_FDS];
    struct usock *ts[LN_FDS];
    const struct netp_fast *f = 0;
    if (!nfds || nfds > LN_POLLMAX || ucopy_in(MM(t), k, ufds, nfds * 8, 0)) return NEED;     /* smp-linux: was LN_FDS */
    for (uint64_t i = 0; i < nfds; i++) {
        int fd, nb;
        int16_t ev;
        memcpy(&fd, k + 8 * i, 4);
        memcpy(&ev, k + 8 * i + 4, 2);
        tm[i] = -1;
        struct lane *l = fd >= 0 ? ln_at(t->up, fd) : 0;       /* a look without the lock; ln_tcp_lane looks again with it */
        if (!l || l->up != t->up || l->fd != fd || l->kind != LN_TCP) continue;
        if (nt == LN_FDS || !(ts[nt] = ln_tcp_lane(t, fd, 2, &tns[nt], &tid[nt], &nb)) || (!f && !(f = ln_nf_get()))) { if (f) ln_nf_put(); return NEED; }
        if (timeout_ns)                                     /* (engine-poll0: one that does not wait never parks) */
            __atomic_store_n(&ln_tpark[(unsigned)tns[nt] & 1023], clock_ns(), __ATOMIC_SEQ_CST);  /* it may park: a kick must look */
        int m = f->poll(tns[nt], tid[nt]);
        /* engine-poll0: a connection off the fast way (a VPN in use, a card off the fast list, SO_MARK) has no
         * poll without the lock, so each poll(..., 0) of it took the old way:  A poll that does not wait
         * and asks only to read takes net.ko's look without any lock instead (nf_empty, as recv's "nothing yet"): nothing
         * to read, no end, no error is an empty answer for that socket.  Anything else, or a poll that may wait: the old way */
        if (m == NF_BUSY && !timeout_ns && !((uint16_t)ev & ~LN_PIN) && f->empty(tns[nt], tid[nt])) { m = 0; p0 = 1; ln_p0[0]++; }
        if (m == NF_BUSY || m < 0) { ln_nf_put(); return NEED; }
        tev[nt] = (uint16_t)ev | 0x18;
        tm[i] = nt++;
        tm[i] |= m << 8;
    }
    int n = 0, no = 0, miss = 0;
    ln_get();
    for (uint64_t i = 0; i < nfds && !miss; i++) {
        int fd, m = 0;
        int16_t ev, rev;
        memcpy(&fd, k + 8 * i, 4);
        memcpy(&ev, k + 8 * i + 4, 2);
        if (fd >= 0) {
            struct lane *l = ln_find(t, fd);
            if (!l) { miss = 1; break; }
            if (l->kind == LN_TCP || tm[i] >= 0) {              /* smp-net: TCP, still the lane that was asked about */
                int j = tm[i] & 0xFF;
                if (tm[i] < 0 || l->kind != LN_TCP || l->o != ts[j] || ln_tcp[l - lanes].ns != tns[j] || ln_tcp[l - lanes].id != tid[j]) { miss = 1; break; }
                m = ln_tbits(ts[j], tm[i] >> 8);
                o[no++] = LN_NSKEY(tns[j]);
            } else {
                const void *ko = 0;
                if ((m = ln_lane_poll(l, &ko)) < 0) { miss = 1; break; }      /* the other end is gone, an epoll: rare */
                o[no++] = ko;
            }
        }
        rev = (int16_t)(m & ((uint16_t)ev | 0x18));
        memcpy(k + 8 * i + 6, &rev, 2);
        if (rev) n++;
    }
    long res = n;
    if (miss || !no) res = NEED;
    else if (!n && timeout_ns) {
        uint64_t now = clock_ns(), dl;
        if (!ln_again(t, nr, &dl)) dl = timeout_ns > 0 ? now + (uint64_t)timeout_ns : 0;
        if (dl && now >= dl) res = 0;
        else if (ln_park(t, o, no, dl, nr)) res = UX_PARKED;
        else res = NEED;                                        /* a signal waits: the old way sees it */
    }
    ln_put();
    if (res == UX_PARKED) {
        for (int j = 0; j < nt; j++) {                          /* what came for a TCP lane before t was parked (t may run already) */
            int m = f->poll(tns[j], tid[j]);
            if (m == NF_BUSY || m < 0 || (ln_tbits(0, m) & tev[j])) { ln_wake(LN_NSKEY(tns[j])); break; }
        }
        if (f) ln_nf_put();
        return res;
    }
    if (f) ln_nf_put();
    if (res >= 0) {
        if (ucopy_out(MM(t), ufds, k, nfds * 8, 0)) return NEED;
        uint64_t dl;
        (void)ln_again(t, nr, &dl);                             /* done: the next poll begins anew */
        ln_did[4]++;
        ln_p0[1] += (uint64_t)p0;
    }
    return res;
}

/* /proc/lanes: 1 or 0 written switches; read, the state and how many calls went which way since the start */
static void ln_set(int on)
{
    int big = on == 2;                                  /* smp-linux: and the large fenced programs (fence_lane) */
    if (!on || big != ln_big) { ln_drop_up(0); ln_wake(0); ln_dq_run(); }    /* first: with ln_on 0 no lane is left (kobj_file_gone counts on it) */
    ln_big = big;
    ln_on = on != 0;
}
static ssize_t lnf_read(void *ctx, void *buf, size_t n, uint64_t off, int f)
{
    char b[3200];                                       /* ten lines of up to 20-digit counts */
    (void)ctx; (void)f;
    size_t l = (size_t)ksnprintf(b, sizeof b, "%d\nsent %llu received %llu empty %llu eventfd %llu polls %llu parked %llu woken %llu old way %llu\n"
                                 "tcp (%s): sent %llu received %llu empty %llu parked %llu kicks %llu old way %llu\n"
                                 "calls CPU 0 nearly skipped, run again: %llu; timed waits an AP ended, CPU 0 late: %llu\n"
                                 "pipes (%s): read %llu written %llu empty or full %llu parked %llu old way %llu; "
                                 "wake-ups handed on %llu, CPU 0 called %llu, woken %llu\n"
                                 "futex_waitv: parked %llu old way %llu woken %llu timed out %llu value differed %llu\n"
                                 "tcp sends over 32 KB in pieces: calls %llu pieces %llu bytes %llu; the rest by the old way %llu, "
                                 "non-blocking ended short %llu, ended short with no place to hand over %llu\n"
                                 "one send at a time a socket: old-way sends that waited %llu, non-blocking turned away %llu, "
                                 "lane sends sent the old way %llu, table full %llu, left by a call %llu\n"
                                 "tcp polls that do not wait, off the fast way: sockets found empty without a lock %llu, polls answered so %llu\n"
                                 "tcp sends that waited for room on the lane: waits %llu, pieces sent after one %llu, waits that ran out %llu\n"
                                 "tcp reads in more than one piece: calls %llu, pieces after the first %llu; waitall over 32 KB on the lane %llu; "
                                 "reads that waited for another reader %llu\n",
                                 ln_on ? 1 + ln_big : 0,
                                 (unsigned long long)ln_did[0], (unsigned long long)ln_did[1], (unsigned long long)ln_did[2], (unsigned long long)ln_did[3],
                                 (unsigned long long)ln_did[4], (unsigned long long)ln_did[5], (unsigned long long)ln_did[6], (unsigned long long)ln_did[7],
                                 ln_nf ? "net.ko's fast way" : "none", (unsigned long long)ln_tdid[0], (unsigned long long)ln_tdid[1],
                                 (unsigned long long)ln_tdid[2], (unsigned long long)ln_tdid[3], (unsigned long long)ln_tdid[4], (unsigned long long)ln_tdid[5],
                                 (unsigned long long)pk_lost, (unsigned long long)pk_ap_ended,
                                 ln_pipe_lane ? "the core's" : "none", (unsigned long long)ln_did3[0], (unsigned long long)ln_did3[1],
                                 (unsigned long long)ln_did3[2], (unsigned long long)ln_did3[3], (unsigned long long)ln_did3[4],
                                 (unsigned long long)ln_did3[5], (unsigned long long)ln_did3[6], (unsigned long long)ln_did3[7],
                                 (unsigned long long)fwv_did[0], (unsigned long long)fwv_did[1], (unsigned long long)fwv_did[2],
                                 (unsigned long long)fwv_did[3], (unsigned long long)fwv_did[4],    /* wine-sync (linux.c) */
                                 (unsigned long long)ln_tsp[0], (unsigned long long)ln_tsp[1], (unsigned long long)ln_tsp[2],
                                 (unsigned long long)ln_tsp[3], (unsigned long long)ln_tsp[4], (unsigned long long)ln_tsp[5],   /* smp-net 2 */
                                 (unsigned long long)ln_sod[0], (unsigned long long)ln_sod[1], (unsigned long long)ln_sod[2],
                                 (unsigned long long)ln_sod[3], (unsigned long long)ln_sod[4],    /* smp-net 3 */
                                 (unsigned long long)ln_p0[0], (unsigned long long)ln_p0[1],      /* engine-poll0 */
                                 (unsigned long long)ln_tw[0], (unsigned long long)ln_tw[1], (unsigned long long)ln_tw[2],     /* net-10g */
                                 (unsigned long long)ln_trn[0], (unsigned long long)ln_trn[1], (unsigned long long)ln_trn[2], (unsigned long long)ln_trn[3]);
    size_t r = off < l ? (l - off < n ? l - (size_t)off : n) : 0;
    if (r) memcpy(buf, b + off, r);
    return (ssize_t)r;
}
static ssize_t lnf_write(void *ctx, const void *buf, size_t n, uint64_t off, int f)
{
    const char *c = buf;
    (void)ctx; (void)off; (void)f;
    if (!n || (c[0] != '0' && c[0] != '1' && c[0] != '2') || (n > 1 && c[1] != '\n')) return -EINVAL;
    ln_set(c[0] - '0');
    klog(KLOG_INFO, "linux: local sockets without the kernel's lock: %s", !ln_on ? "off" : ln_big ? "on, large fenced programs too" : "on");
    return (ssize_t)n;
}
static const struct vfs_node_ops lnf_ops = { .read = lnf_read, .write = lnf_write };
static void ln_init(void)
{
    if (!ln_asked) { int v = (int)kcmdline_int("linux.lanes", 0); ln_asked = 1; ln_set(v == 2 ? 2 : v != 0); }   /* once: a new linux.ko keeps what is set */
    vfs_synth_node("/proc/lanes", S_IFREG | 0600, 0, &lnf_ops, 0);
    ln_pipe_find();                                     /* p1-ipc: the core's pipes, if it has them */
    ux_set_netfast((const struct netp_fast *)mod_symbol(NETFAST_SYMBOL));      /* smp-net: this version's kick, or none */
    mod_on_gone(ln_nf_gone);
}

/* ------------------------------------------------------------ smp-net: kind 5 (LN_TCP), TCP to another computer (netfast.h) */
static const struct netp_fast *ln_nf_get(void)
{
    __atomic_add_fetch(&ln_nf_in, 1, __ATOMIC_SEQ_CST);
    const struct netp_fast *f = ln_nf;
    if (!f) __atomic_sub_fetch(&ln_nf_in, 1, __ATOMIC_SEQ_CST);
    return f;
}
static void ln_nf_put(void)                             /* (never below 0: a restart's reset may come between) */
{
    int v = __atomic_load_n(&ln_nf_in, __ATOMIC_RELAXED);
    while (v > 0 && !__atomic_compare_exchange_n(&ln_nf_in, &v, v - 1, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED)) { }
}
/* net.ko, with its lock: something changed for socket ns */
static void ln_nf_kick(int ns)
{
    __atomic_add_fetch(&ln_tkick[(unsigned)ns & 1023], 1, __ATOMIC_RELEASE);        /* net-10g: a send waiting for room looks */
    uint64_t at = __atomic_load_n(&ln_tpark[(unsigned)ns & 1023], __ATOMIC_SEQ_CST);
    if (!at || (int64_t)(clock_ns() - at) > (int64_t)(2 * LN_LOOK_NS)) return;       /* (signed: another CPU's clock wrote at) */
    if (!__atomic_load_n(&ln_parked, __ATOMIC_SEQ_CST) && !__atomic_load_n(&ln_bparked, __ATOMIC_SEQ_CST)) return;   /* smp-linux's big waits too */
    ln_tdid[4]++;
    ln_wake(LN_NSKEY(ns));
}
static void ln_tcp_drop(void)                           /* every TCP lane, and its waiting threads look again */
{
    ln_get();
    for (int i = 0; i < LN_N; i++) if (lanes[i].kind == LN_TCP) memset(&lanes[i], 0, sizeof lanes[i]);
    ln_put();
    ln_wake(0);
}
/* the calls into the table before this have ended (a thread's call holds it for microseconds; a crashed one never lets go) */
static void ln_nf_drain(void)
{
    for (uint64_t t0 = clock_ns(); __atomic_load_n(&ln_nf_in, __ATOMIC_ACQUIRE);) {
        if (clock_ns() - t0 > 100000000ull) { klog(KLOG_WARN, "linux: a call into net.ko's fast way did not end"); __atomic_store_n(&ln_nf_in, 0, __ATOMIC_RELEASE); break; }
        __asm__ volatile ("pause");
    }
}
/* net.ko hands its table over at its start (a new version: its own), 0 when it goes; linux.ko's start fetches it, its end
 * takes its kick back (tell: net.ko's code is there to be told) */
static void ln_nf_set(const struct netp_fast *f, int tell)
{
    if (f && (f->version != NETFAST_VERSION || f->size < sizeof *f)) f = 0;
    const struct netp_fast *old = ln_nf;
    if (!f) ln_tcp_drop();
    ln_nf = f;
    ln_nf_drain();
    if (f) { f->kick_set(ln_nf_kick); return; }
    if (old && tell) old->kick_set(0);
    ln_tcp_drop();
}
void ux_set_netfast(const struct netp_fast *f);
void ux_set_netfast(const struct netp_fast *f) { ln_nf_set(f, 0); }
static void ln_nf_gone(struct module *m, int handover)  /* net.ko went without its exit (a crash): its next start hands it again */
{
    const char *nm = m ? mod_name(m) : 0;                   /* (by name: mod_find may not see it any more) */
    if (!handover && ln_nf && nm && !strcmp(nm, "net")) ln_nf_set(0, 0);
}
static void ln_nf_end(void) { if (ln_nf) ln_nf_set(0, 1); }    /* linux.ko goes for good (uxm_mod_exit) */
/* the socket's watcher (net_watch) must see the edge again: what net_recv_bytes' ns_rearm does, with ln_lock */
static void ln_trearm(struct uthread *t, int fd, const struct usock *s, int bit)
{
    if (!(__atomic_load_n(&s->ns_last, __ATOMIC_ACQUIRE) & bit)) return;      /* clear already: nothing for net_watch to see */
    ln_get();
    struct lane *l = ln_find(t, fd);
    if (l && l->o == s && l->kind == LN_TCP) { __atomic_and_fetch(&((struct usock *)l->o)->ns_last, ~bit, __ATOMIC_SEQ_CST); ln_tcp_eats++; }
    ln_put();
}
/* the lane of fd if it may take this call now (mode 0 send, 1 receive, 2 poll): its socket, net.ko socket, connection; 0: the old way */
static struct usock *ln_tcp_lane(struct uthread *t, int fd, int mode, int *ns, uint64_t *id, int *nonblock)
{
    struct usock *s = 0;
    ln_get();
    struct lane *l = ln_find(t, fd);
    if (l && l->kind == LN_TCP) {
        struct usock *u = l->o;
        int ok = u->state == ST_CONNECTED && !u->peer && !u->err && !u->rq && !ln_ktask(u);
        if (mode == 1) ok = ok && !u->shut_rd && !u->rcvtimeo_ms;
        else if (mode == 0) ok = ok && !u->shut_wr && !u->peer_gone && !u->sndtimeo_ms;
        if (ok && mode == 0 && !ln_so_get(t, u, 0)) { ok = 0; ln_sod[2]++; }    /* smp-net 3: the send's mark (ln_tsend gives it back) */
        if (ok) { s = u; *ns = ln_tcp[l - lanes].ns; *id = ln_tcp[l - lanes].id; *nonblock = l->nonblock; }
    }
    ln_put();
    return s;
}
/* can n bytes at a be written without waiting?  One byte of each page read and written back */
static int ln_uprobe(struct uthread *t, uint64_t a, uint64_t n)
{
    for (uint64_t p = a & ~0xFFFull; p < a + n; p += 4096) {
        uint64_t at = p < a ? a : p;
        uint8_t c;
        if (ucopy_in(MM(t), &c, at, 1, 0) || ucopy_out(MM(t), at, &c, 1, 0)) return -1;
    }
    return 0;
}
/* net-10g: c bytes of the call's pieces from offset at on: probe them (0, or -1: a page not in), or copy b out to them */
static int ln_iov_go(struct uthread *t, const uint64_t *iov, int cnt, uint64_t at, const uint8_t *b, uint64_t c)
{
    for (int i = 0; i < cnt && c; i++) {
        uint64_t len = iov[2 * i + 1];
        if (at >= len) { at -= len; continue; }
        uint64_t k = len - at < c ? len - at : c;
        if (b ? ucopy_out(MM(t), iov[2 * i] + at, b, (size_t)k, 0) != 0 : ln_uprobe(t, iov[2 * i] + at, k) != 0) return -1;
        if (b) b += k;
        c -= k;
        at = 0;
    }
    return 0;
}
/* net-10g: the mark of the socket's lane reader (ln_trd): take it, waiting while another reader holds it.  0 once it is
 * taken, -1 after LN_TRD_NS (the old way does the call) */
static int ln_trd_get(int ns)
{
    volatile uint64_t *m = &ln_trd[(unsigned)ns & 1023];
    uint64_t t0 = 0;
    for (;;) {
        uint64_t v = __atomic_load_n(m, __ATOMIC_ACQUIRE);
        if (!v && __atomic_compare_exchange_n(m, &v, clock_ns() | 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return 0;
        if (!v) continue;
        uint64_t now = clock_ns();
        if ((int64_t)(now - v) > (int64_t)LN_TRD_OLD) {         /* (signed: another CPU's clock wrote it) nobody's any more */
            __atomic_compare_exchange_n(m, &v, 0, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
            continue;
        }
        if (!t0) { t0 = now; ln_trn[3]++; }
        if (now - t0 > LN_TRD_NS) return -1;
        for (int k = 0; k < 64; k++) __asm__ volatile ("pause");
    }
}
static void ln_trd_put(int ns) { __atomic_store_n(&ln_trd[(unsigned)ns & 1023], 0, __ATOMIC_RELEASE); }
/* recv, read, recvmsg (umsg: its msghdr, whose msg_flags is written) into cnt pieces */
static long ln_trecv_v(struct uthread *t, long nr, int fd, const uint64_t *iov, int cnt, int flags, uint64_t umsg)
{
    int ns = -1, nb = 0;
    uint64_t id = 0, n = 0;
    if (flags & ~(0x40 | 0x100 | 0x4000)) return NEED;                  /* DONTWAIT, WAITALL, NOSIGNAL; PEEK, OOB ...: the old way */
    for (int i = 0; i < cnt; i++) n += iov[2 * i + 1];
    int all = (flags & 0x100) != 0;
    if (!n || (all && n > LN_TRMAX)) return NEED;
    uint64_t want = n;                                          /* asked for: less taken may leave more there (the re-arm below) */
    uint64_t cap = n > LN_TRMAX ? LN_TRMAX : n;                 /* net-10g: what this call may take, in pieces of LN_TBUF */
    if (n > LN_TBUF) n = LN_TBUF;
    struct usock *s = ln_tcp_lane(t, fd, 1, &ns, &id, &nb);
    if (!s) return NEED;
    nb |= (flags & 0x40) != 0;
    if (nb) {
        all = 0;                                                /* as Linux: what is there */
        const struct netp_fast *f0 = ln_nf_get();               /* asked again and again: nothing there, without net.ko's lock */
        int none = f0 && f0->empty(ns, id);
        if (f0) ln_nf_put();
        if (none) { ln_trearm(t, fd, s, NET_POLLIN); ln_tdid[2]++; return -EAGAIN; }
    }
    int big = all && cap > LN_TBUF;                             /* net-10g: a WAITALL of more than one piece: all there now, or the old way */
    uint64_t left = big ? cap : n;
    for (int i = 0; i < cnt && left; i++) {                     /* a page to bring in: the old way may wait for it */
        uint64_t l = iov[2 * i + 1] < left ? iov[2 * i + 1] : left;
        if (l && ln_uprobe(t, iov[2 * i], l)) return NEED;
        left -= l;
    }
    int mk = cap > LN_TBUF;                                     /* net-10g: it may take more than one piece */
    if (ln_trd_get(ns)) return NEED;                            /* one reader of the socket at a time: a call's bytes in one run */
    const struct netp_fast *f = ln_nf_get();
    if (!f) { ln_trd_put(ns); return NEED; }
    if (big && f->will(ns, id, (size_t)cap) != 1) { ln_nf_put(); ln_trd_put(ns); return NEED; }
    uint8_t *b = ln_tbuf[smp_cpu_index() & (SMP_MAX_CPUS - 1)];
    long r = f->recv(ns, id, b, (size_t)n, big ? 0 : all);
    if (r == -EAGAIN && f->rx_now()) r = f->recv(ns, id, b, (size_t)n, big ? 0 : all);       /* it may stand in the card's ring */
    if (r > 0) {
        ln_nf_put();
        uint64_t got = (uint64_t)r;                             /* (taken from the socket: a bad buffer now is -EFAULT, as Linux) */
        int bad = ln_iov_go(t, iov, cnt, 0, b, got), more = 0;
        while (!bad && mk && got < cap && r == (long)n) {       /* net-10g: a full piece: the next one, while they come */
            n = cap - got < LN_TBUF ? cap - got : LN_TBUF;
            if (!big && ln_iov_go(t, iov, cnt, got, 0, n)) break;
            if (!(f = ln_nf_get())) break;
            r = f->recv(ns, id, b, (size_t)n, 0);
            ln_nf_put();
            if (r <= 0) break;
            bad = ln_iov_go(t, iov, cnt, got, b, (uint64_t)r);
            got += (uint64_t)r;
            more++;
        }
        ln_trd_put(ns);
        if (bad) return -EFAULT;
        if (more) { ln_trn[0]++; ln_trn[1] += (uint64_t)more; }
        if (big) ln_trn[2]++;
        if (umsg) { uint32_t z = 0; if (ucopy_out(MM(t), umsg + 48, &z, 4, 0)) return -EFAULT; }      /* msg_flags */
        if (got < want) ln_trearm(t, fd, s, NET_POLLIN);
        ln_tdid[1]++;
        return (long)got;
    }
    ln_trd_put(ns);
    if (r != -EAGAIN || big) { ln_nf_put(); ln_tdid[5]++; return NEED; }
    ln_trearm(t, fd, s, NET_POLLIN);
    if (nb) { ln_nf_put(); ln_tdid[2]++; return -EAGAIN; }
    const void *o = LN_NSKEY(ns);
    long res = NEED;
    __atomic_store_n(&ln_tpark[(unsigned)ns & 1023], clock_ns(), __ATOMIC_SEQ_CST);     /* before it can be found parked */
    ln_get();
    struct lane *l = ln_find(t, fd);
    if (l && l->o == s && l->kind == LN_TCP && ln_park(t, &o, 1, 0, nr)) res = UX_PARKED;
    ln_put();
    if (res == UX_PARKED) {                                     /* t may run elsewhere already: what came before it was parked */
        int m = all ? f->will(ns, id, (size_t)n) : f->poll(ns, id);     /* WAITALL: a part that is there wakes nobody */
        if (m == NF_BUSY || (all ? m != 0 : (m & (NET_POLLIN | NET_POLLERR | NET_POLLHUP)) != 0)) ln_wake(o);
        ln_tdid[3]++;
    }
    ln_nf_put();
    return res;
}
static long ln_trecv(struct uthread *t, long nr, int fd, uint64_t ubuf, uint64_t n, int flags)
{
    uint64_t one[2] = { ubuf, n };
    return ln_trecv_v(t, nr, fd, one, 1, flags, 0);
}
/* poll's bits of a TCP lane from net.ko's (us_poll_bits' for a socket with a connection); s 0: net.ko's alone (without
 * ln_lock the socket may be gone) */
static int ln_tbits(const struct usock *s, int n)
{
    int m = 0;
    if (n & NET_POLLIN) m |= KP_IN | KP_RDNORM;
    if (n & NET_POLLOUT) m |= KP_OUT | KP_WRNORM;
    if (n & NET_POLLERR) m |= KP_ERR;
    if (n & NET_POLLHUP) m |= KP_HUP | KP_IN | KP_RDHUP;
    if (s && s->err) m |= KP_ERR;
    if (s && s->shut_rd) m |= KP_RDHUP | KP_IN;
    return m;
}
/* c bytes of the call's pieces, from offset at of them all, into b (ucopy_in without waiting): 0, or -1 (a page not in) */
static int ln_iov_in(struct uthread *t, const uint64_t *iov, int cnt, uint64_t at, uint8_t *b, uint64_t c)
{
    for (int i = 0; i < cnt && c; i++) {
        uint64_t len = iov[2 * i + 1];
        if (at >= len) { at -= len; continue; }
        uint64_t k = len - at < c ? len - at : c;
        if (ucopy_in(MM(t), b, iov[2 * i] + at, (size_t)k, 0)) return -1;
        b += k;
        c -= k;
        at = 0;
    }
    return c ? -1 : 0;
}
/* net-10g: a blocking lane send's piece found no room (the kicks were k0 before it asked): wait for the socket's next kick, or
 * LN_TLOOK_NS, without any lock.  1: try the piece again; 0: LN_TWAIT_NS went by since the last piece (*w0) */
static int ln_troom(int ns, uint32_t k0, uint64_t *w0)
{
    uint64_t now = clock_ns();
    if (!*w0) { *w0 = now; ln_tw[0]++; }
    if (now - *w0 > LN_TWAIT_NS) { ln_tw[2]++; return 0; }
    const volatile uint32_t *k = &ln_tkick[(unsigned)ns & 1023];
    for (int i = 0; __atomic_load_n(k, __ATOMIC_ACQUIRE) == k0; i++) {
        __asm__ volatile ("pause");
        if ((i & 63) == 63 && clock_ns() - now > LN_TLOOK_NS) break;
    }
    return 1;
}
/* send, write, sendmsg (nr 44, 1, 46) on a TCP lane.  Up to LN_TBUF at once as before; more in pieces of LN_TPIECE, in order,
 * from this thread alone (smp-net 2).  Blocking: each piece whole or not at all (the room in the send ring).  Nothing went
 * yet: as before (the old way, or EAGAIN when it may not wait).  A part went: a non-blocking send whose ring is full ends
 * with what went (as Linux); any other stop hands the rest to the old way (ln_tc_put), so a blocking send ends with all
 * its bytes, or with fewer only where Linux's would (a signal while it waits, an error) */
static long ln_tsend(struct uthread *t, long nr, int fd, const uint64_t *iov, int cnt, int flags)
{
    int ns = -1, nb = 0;
    uint64_t id = 0, n = 0;
    if (flags & ~(0x40 | 0x4000 | 0x8000)) return NEED;                 /* DONTWAIT, NOSIGNAL, MORE */
    for (int i = 0; i < cnt; i++) { if (iov[2 * i + 1] > LN_TSMAX) return NEED; n += iov[2 * i + 1]; }
    if (!n || n > LN_TSMAX) return NEED;
    struct usock *s = ln_tcp_lane(t, fd, 0, &ns, &id, &nb);
    if (!s) return NEED;
    nb |= (flags & 0x40) != 0;
    uint8_t *b = ln_tbuf[smp_cpu_index() & (SMP_MAX_CPUS - 1)];
    uint64_t piece = n > LN_TBUF ? LN_TPIECE : n, done = 0, w0 = 0;
    long r = 0;
    int pieces = 0;
    while (done < n) {
        uint64_t c = n - done < piece ? n - done : piece;
        if (ln_iov_in(t, iov, cnt, done, b, c)) { r = NF_BUSY; break; }        /* a page to bring in: the old way may wait for it */
        for (;;) {                                              /* net-10g: no room, blocking: wait for it here (ln_troom) */
            const struct netp_fast *f = ln_nf_get();
            if (!f) { r = NF_BUSY; break; }
            uint32_t k0 = __atomic_load_n(&ln_tkick[(unsigned)ns & 1023], __ATOMIC_ACQUIRE);
            r = f->send(ns, id, b, (size_t)c, !nb);
            ln_nf_put();
            if (r != -EAGAIN || nb || !ln_troom(ns, k0, &w0)) break;
        }
        if (r <= 0) break;
        if (w0) { w0 = 0; ln_tw[1]++; }
        pieces++;
        done += (uint64_t)r;
        if ((uint64_t)r < c) break;                             /* a part of the piece (non-blocking): the ring is full */
    }
    if (n > LN_TBUF) {
        __atomic_add_fetch(&ln_tsp[0], 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&ln_tsp[1], (uint64_t)pieces, __ATOMIC_RELAXED);
        __atomic_add_fetch(&ln_tsp[2], done, __ATOMIC_RELAXED);
    }
    if (done && done < n && (!nb || r == NF_BUSY) && ln_tc_put(t, s, ns, nr, fd, done)) {   /* the rest: the old way, from done on */
        ln_trearm(t, fd, s, NET_POLLOUT);
        __atomic_add_fetch(&ln_tsp[3], 1, __ATOMIC_RELAXED);
        ln_tdid[5]++;
        return NEED;                                            /* (the mark stays t's: the old way's call gives it back) */
    }
    ln_so_put_ap(t, s);                                         /* smp-net 3: the send call ends here */
    if (done == n) { ln_tdid[0]++; return (long)n; }
    if (!done) {
        if (r == -EAGAIN) {
            ln_trearm(t, fd, s, NET_POLLOUT);
            if (nb) return -EAGAIN;
        }
        ln_tdid[5]++;
        return NEED;                                            /* room to wait for, or anything else: the old way, nothing went */
    }
    ln_trearm(t, fd, s, NET_POLLOUT);                           /* a part went: POLLOUT's edge is to come again */
    if (nb && r != NF_BUSY) {                                   /* non-blocking, the ring full: what went (as Linux) */
        if (n > LN_TBUF) __atomic_add_fetch(&ln_tsp[4], 1, __ATOMIC_RELAXED);
        ln_tdid[0]++;
        return (long)done;
    }
    __atomic_add_fetch(&ln_tsp[5], 1, __ATOMIC_RELAXED);        /* no place to say how far it came: what went (never expected) */
    ln_tdid[0]++;
    return (long)done;
}

/* ------------------------------------------------------------ smp-net 3: one send call at a time on a stream socket (ux_lane.h, ln_sos) */
/* a lane's send on s ends (an AP, without the kernel's lock): t's mark goes; one turned away meanwhile hears of it from CPU 0 */
static void ln_so_put_ap(struct uthread *t, struct usock *s)
{
    int first = 0;
    ln_get();
    int i = ln_son ? ln_so_at(s) : -1;
    if (i >= 0 && ln_so_mine(&ln_sos[i], t) && ln_so_rm(i)) {
        s->seq_out++;
        if (ln_dq_room()) first = ln_defer(s, 1);              /* (else its waiter looks again within 1 ms) */
    }
    ln_put();
    ln_dq_call(first);
}
/* the old way (the kernel's lock held): the same.  s is only touched when t's mark on it was there: a freed socket's went in
 * ln_drop_obj */
static void ln_so_leave(struct uthread *t, struct usock *s)
{
    int ref = 0;
    ln_get();
    int i = ln_son ? ln_so_at(s) : -1;
    if (i >= 0 && ln_so_mine(&ln_sos[i], t) && (ref = ln_so_rm(i))) s->seq_out++;
    ln_put();
    if (ref) wake(s);
}
/* t is in no call: its marks go (to their next, who looks again within 1 ms), and it is no one's next; how many marks */
static int ln_so_put_all(const struct uthread *t)
{
    int n = 0;
    ln_get();
    for (int i = 0; i < ln_son; i++) {
        struct ln_so *e = &ln_sos[i];
        if (ln_so_next(e, t)) { e->nt = 0; e->ntid = 0; }
        if (ln_so_mine(e, t)) { n++; if (!e->nt) ln_so_del(i--); else (void)ln_so_rm(i); }
    }
    ln_put();
    return n;
}
/* the old way: t stops waiting for s's mark without it (signal, time limit, the fd changed): no longer the next, and a mark
 * that came to it meanwhile goes on */
static void ln_so_quit(struct uthread *t, struct usock *s)
{
    int ref = 0;
    ln_get();
    int i = ln_son ? ln_so_at(s) : -1;
    if (i >= 0 && ln_so_next(&ln_sos[i], t)) { ln_sos[i].nt = 0; ln_sos[i].ntid = 0; }
    if (i >= 0 && ln_so_mine(&ln_sos[i], t) && (ref = ln_so_rm(i))) s->seq_out++;
    ln_put();
    if (ref) wake(s);
}
/* the old way's send calls on a stream socket (ux_syscall_body, after ln_tc_run): t takes the socket's mark for the whole
 * call, and waits while another thread's send call has it (1 ms looks, woken when it goes; the kernel's lock is free
 * meanwhile).  NEED: go on, *so the socket to give back after the call (0: none; also when the table is full, counted: a
 * wait for a place could tie sends on different sockets together); else the answer, nothing went: EAGAIN to one that may not
 * wait (POLLOUT's edge re-armed; it comes again when the mark goes) or whose time limit ran out, EINTR when a signal came */
static long ln_so_enter(struct uthread *t, long nr, struct usock **so)
{
    *so = 0;
    /* no call of t's is in the middle now (ln_tc_run had the one a lane handed over): a mark of t's is one that a call left
     * when linux.ko started again inside it */
    if (__atomic_load_n(&ln_son, __ATOMIC_ACQUIRE)) ln_sod[4] += (uint64_t)ln_so_put_all(t);
    if (nr != 1 && nr != 20 && nr != 40 && nr != 44 && nr != 46 && nr != 307) return NEED;   /* write, writev, sendfile, sendto, sendmsg, sendmmsg */
    int fd = (int)UARG0(t);
    int fl = nr == 44 || nr == 307 ? (int)UARG3(t) : nr == 46 ? (int)UARG2(t) : 0;
    uint64_t t0 = clock_ms();
    for (int waited = 0;;) {
        void *o = 0;
        if (proc_fd_ops(fd, &o) != &sock_ops || ((struct usock *)o)->type != SOCK_STREAM) return NEED;
        struct usock *s = o;
        int nonblock = (fl & MSG_DONTWAIT) || (proc_fd_getflags(fd) & O_NONBLOCK);
        ln_get();
        int ok = ln_so_get(t, s, !nonblock), full = !ok && ln_son >= LN_SO && ln_so_at(s) < 0;
        ln_put();
        if (ok) { *so = s; return NEED; }
        if (full) { ln_sod[3]++; return NEED; }
        if (nonblock) {                                         /* (made so while it waited: no longer the next) */
            if (waited) ln_so_quit(t, s);
            ln_sod[1]++;
            if (s->ns >= 0 && !s->peer) ns_rearm(s, NET_POLLOUT);
            return -EAGAIN;
        }
        if (!waited++) ln_sod[0]++;
        if (s->sndtimeo_ms && clock_ms() - t0 >= s->sndtimeo_ms) { ln_so_quit(t, s); return -EAGAIN; }
        struct pfile *pin = proc_fd_get(fd);                    /* s stays while t waits, whoever closes the fd */
        int w = ux_wait(&s->q, 1), stop = w == -EINTR || w == -EAGAIN;      /* (EAGAIN: a task that may not wait) */
        if (stop || proc_fd_ops(fd, &o) != &sock_ops || o != s) ln_so_quit(t, s);    /* closed or replaced: what is there now */
        if (pin) proc_pfile_put(pin);
        if (stop) return w;
    }
}

/* ------------------------------------------------------------ smp-net 2: the rest of a send the lane began (ux_lane.h, ln_tcs) */
static int ln_tc_said;                                  /* the log's one line for an unexpected entry */
static int ln_tc_find(const struct uthread *t)          /* ln_lock is held: t's entry, or -1 */
{
    for (int i = 0; i < LN_TC; i++) if (ln_tcs[i].t == t && ln_tcs[i].tid == t->tid) return i;
    return -1;
}
static int ln_tc_mine(struct uthread *t)
{
    ln_get();
    int r = ln_tc_find(t) >= 0;
    ln_put();
    return r;
}
/* the lane sent done bytes of t's call nr on fd (socket s, net.ko's ns) and stops: 1 if the old way is to end it, 0 no place */
static int ln_tc_put(struct uthread *t, struct usock *s, int ns, long nr, int fd, uint64_t done)
{
    ln_get();
    int i = ln_tc_find(t);
    if (i < 0) for (i = 0; i < LN_TC && ln_tcs[i].t; i++) { }
    if (i < LN_TC) {
        struct ln_tc *c = &ln_tcs[i];
        if (!c->t) ln_tcn++;
        c->t = t;
        c->tid = t->tid;
        c->s = s;
        c->ns = ns;
        c->nr = nr;
        c->fd = fd;
        c->a1 = UARG1(t);
        c->a2 = UARG2(t);
        c->done = done;
    }
    ln_put();
    return i < LN_TC;
}
static int ln_tc_take(struct uthread *t, struct ln_tc *out)    /* t's entry out of the table: 1, or 0 none */
{
    ln_get();
    int i = ln_tc_find(t);
    if (i >= 0) {
        *out = ln_tcs[i];
        memset(&ln_tcs[i], 0, sizeof ln_tcs[i]);
        ln_tcn--;
    }
    ln_put();
    return i >= 0;
}
static void ln_tc_drop(struct uthread *t)               /* the thread ends (ux_thread_end): its entry and its send marks */
{
    struct ln_tc c;
    if (__atomic_load_n(&ln_tcn, __ATOMIC_ACQUIRE)) (void)ln_tc_take(t, &c);
    if (__atomic_load_n(&ln_son, __ATOMIC_ACQUIRE)) (void)ln_so_put_all(t);
}
/* ux_check, a signal handler is about to run.  t stands on the syscall instruction of a send the lane began (bots-lost put
 * rip back, the call was to run again): it ends now with what went, as Linux's send ends before the handler.  A handler that
 * never returns would otherwise leave an entry that a later call with the same arguments took for its own */
static void ln_tc_sig(struct uthread *t)
{
    struct ln_tc c;
    if (!__atomic_load_n(&ln_tcn, __ATOMIC_ACQUIRE) || !ln_tc_take(t, &c)) return;
    if ((long)t->regs.rax == c.nr && (int)UARG0(t) == c.fd && UARG1(t) == c.a1 && UARG2(t) == c.a2) {
        t->regs.rax = c.done;
        t->regs.rip += 2;
    }
    ln_so_leave(t, c.s);                                /* smp-net 3: the call is over, its mark goes */
}
/* the old way (CPU 0, the kernel's lock; it may wait), before any other part looks at call nr: the rest of a send the lane
 * began, from where it stopped.  NEED: t has none.  The answer counts the lane's bytes too; an error after them is not told
 * (Linux: what went counts), nor is a socket that was closed or replaced meanwhile */
static long ln_tc_go(struct uthread *t, long nr, const struct ln_tc *cp);
static long ln_tc_run(struct uthread *t, long nr)
{
    struct ln_tc c;
    if ((nr != 1 && nr != 44 && nr != 46) || !__atomic_load_n(&ln_tcn, __ATOMIC_ACQUIRE) || !ln_tc_take(t, &c)) return NEED;
    long r = ln_tc_go(t, nr, &c);
    ln_so_leave(t, c.s);                                /* smp-net 3: the send call the lane began is over: its mark goes */
    return r;
}
static long ln_tc_go(struct uthread *t, long nr, const struct ln_tc *cp)
{
    struct ln_tc c = *cp;
    int fd = (int)UARG0(t);
    if (c.nr != nr || c.fd != fd || c.a1 != UARG1(t) || c.a2 != UARG2(t)) {
        if (!ln_tc_said++)
            klog(KLOG_WARN, "linux: pid %d: a send the lanes began was not the call that came (%ld, not %ld): %llu bytes it sent are not counted",
                 proc_pid(t->p), nr, c.nr, (unsigned long long)c.done);
        return NEED;
    }
    long err = 0;
    struct usock *s = sock_of(fd, &err);
    if (!s || s != c.s || s->ns != c.ns || s->peer) return (long)c.done;     /* closed or replaced meanwhile */
    uint64_t iov[2 * LN_IOV], total = 0;
    int cnt = 1, flags = 0;
    if (nr == 46) {
        uint64_t h[7];
        if (ucopy_in(MM(t), h, c.a1, 56, 1) || !h[3] || h[3] > LN_IOV || ucopy_in(MM(t), iov, h[2], (size_t)h[3] * 16, 1)) return (long)c.done;
        cnt = (int)h[3];
        flags = (int)c.a2;
    } else {
        iov[0] = c.a1;
        iov[1] = c.a2;
        flags = nr == 44 ? (int)UARG3(t) : 0;
    }
    for (int i = 0; i < cnt; i++) total += iov[2 * i + 1];
    int nonblock = (flags & 0x40) || (proc_fd_getflags(fd) & O_NONBLOCK);
    uint8_t *k = total > c.done ? kmalloc(PIECE) : 0;
    if (!k) return (long)c.done;
    struct pfile *pin = proc_fd_get(fd);                /* a send that waits keeps its socket when another thread closes the fd */
    uint64_t at = c.done;
    while (at < total) {
        size_t m = total - at > PIECE ? PIECE : (size_t)(total - at);
        if (iov_in(t, iov, (uint64_t)cnt, (size_t)at, k, m) != (long)m) break;
        long w = so_send(s, k, m, flags, nonblock, 0);
        if (w <= 0) break;
        at += (uint64_t)w;
        if ((size_t)w < m) break;
    }
    if (pin) proc_pfile_put(pin);
    kmfree(k);
    return (long)at;
}

static long ln_do(struct uthread *t, long nr)
{
    int fd = (int)UARG0(t);
    uint64_t one[2] = { UARG1(t), UARG2(t) };
    if ((nr == 1 || nr == 44 || nr == 46) && __atomic_load_n(&ln_tcn, __ATOMIC_ACQUIRE) && ln_tc_mine(t))
        return NEED;                                            /* smp-net 2: a send the lane began runs again: its rest is the old way's */
    switch (nr) {
    case 7: return ln_poll(t, 7, UARG0(t), UARG1(t), (int)UARG2(t) < 0 ? -1 : (int64_t)(int)UARG2(t) * 1000000);
    case 271: return ln_ppoll(t);                               /* smp-linux */
    case 232: case 281: return nr == 281 && UARG4(t) ? NEED : ln_epoll(t, nr, fd, UARG1(t), (int)UARG2(t), (int)UARG3(t));   /* a signal mask: the old way */
    case 45: case 44: {
        if (UARG4(t)) return NEED;                              /* the sender's address wanted, or given */
        struct lane *l = ln_at(t->up, fd);
        int tcp = l->up == t->up && l->fd == fd && l->kind == LN_TCP;
        if (nr == 45) return tcp ? ln_trecv(t, nr, fd, one[0], one[1], (int)UARG3(t)) : ln_recv(t, nr, fd, one[0], one[1], (int)UARG3(t));
        return tcp ? ln_tsend(t, nr, fd, one, 1, (int)UARG3(t)) : ln_send(t, fd, one, 1, (int)UARG3(t)); }
    case 0: case 1: {
        struct lane *l = ln_at(t->up, fd);                      /* most reads are files: a look without the lock */
        if (l->up != t->up || l->fd != fd || !l->o) return NEED;
        if (l->kind == LN_TCP) return nr ? ln_tsend(t, nr, fd, one, 1, 0) : ln_trecv(t, nr, fd, one[0], one[1], 0);    /* smp-net */
        if (l->kind == 3) return ln_pipe(t, nr, fd, one[0], one[1]);   /* p1-ipc */
        if (l->kind > 2) return NEED;                           /* smp-linux: an epoll: the old way */
        if (l->kind == 2) return ln_event(t, nr, fd, one[0], one[1]);
        return nr ? ln_send(t, fd, one, 1, 0) : ln_recv(t, nr, fd, one[0], one[1], 0); }
    case 47: {                                                  /* recvmsg: TCP lanes, no name, no control data; p1-ipc: local stream */
        uint64_t h[7], iov[2 * LN_IOV];
        struct lane *l = ln_at(t->up, fd);
        if (l->up != t->up || l->fd != fd || (l->kind != LN_TCP && l->kind != 1)) return NEED;
        if (ucopy_in(MM(t), h, UARG1(t), 56, 0) || h[0] || !h[3] || h[3] > LN_IOV) return NEED;
        if (l->kind == 1) {                                     /* p1-ipc: a place for files may be given: none come here */
            if (ucopy_in(MM(t), iov, h[2], (size_t)h[3] * 16, 0)) return NEED;
            return ln_recv_v(t, nr, fd, iov, (int)h[3], (int)UARG2(t), UARG1(t));   /* controllen, flags: 0 with the answer */
        }
        if (h[4] || h[5]) return NEED;
        if (ucopy_in(MM(t), iov, h[2], (size_t)h[3] * 16, 0)) return NEED;
        return ln_trecv_v(t, nr, fd, iov, (int)h[3], (int)UARG2(t), UARG1(t)); }
    case 46: {
        uint64_t h[7], iov[2 * LN_IOV];
        struct lane *l = ln_at(t->up, fd);
        if (l->up != t->up || l->fd != fd || (l->kind != 1 && l->kind != LN_TCP)) return NEED;
        if (ucopy_in(MM(t), h, UARG1(t), 56, 0) || h[0] || h[5] || !h[3] || h[3] > LN_IOV) return NEED;   /* a name, files, many pieces */
        if (ucopy_in(MM(t), iov, h[2], (size_t)h[3] * 16, 0)) return NEED;
        return l->kind == LN_TCP ? ln_tsend(t, nr, fd, iov, (int)h[3], (int)UARG2(t)) : ln_send(t, fd, iov, (int)h[3], (int)UARG2(t)); }
    }
    return NEED;
}
static long ln_fast(struct uthread *t, long nr)
{
    if (!ln_timed(nr) && ln_mine(t)) t->pk_uaddr = 0;           /* it is back from ln_park: no signal may take the mark for "still there" */
    if (!ln_on || (FENCED(t) && !fence_lane(t)) || CAGED(t)) return NEED;
    long r = ln_do(t, nr);
    if (r == NEED) ln_did[7]++;
    return r;
}
