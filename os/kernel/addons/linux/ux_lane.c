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

/* poll (nr 7) and ppoll (271, no signal mask): timeout_ns < 0 no limit, 0 none */
static long ln_poll(struct uthread *t, long nr, uint64_t ufds, uint64_t nfds, int64_t timeout_ns)
{
    uint8_t k[8 * LN_POLLMAX];
    const void *o[LN_POLLMAX];
    int tm[LN_POLLMAX], tns[LN_FDS], tev[LN_FDS], nt = 0;      /* smp-net: TCP lanes (at most LN_FDS), net.ko's bits asked before ln_lock (netfast.h) */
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
        __atomic_store_n(&ln_tpark[(unsigned)tns[nt] & 1023], clock_ns(), __ATOMIC_SEQ_CST);  /* it may park: a kick must look */
        int m = f->poll(tns[nt], tid[nt]);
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
    }
    return res;
}

/* /proc/lanes: 1 or 0 written switches; read, the state and how many calls went which way since the start */
static void ln_set(int on)
{
    int big = on == 2;                                  /* smp-linux: and the large fenced programs (fence_lane) */
    if (!on || big != ln_big) { ln_drop_up(0); ln_wake(0); }    /* first: with ln_on 0 no lane is left (kobj_file_gone counts on it) */
    ln_big = big;
    ln_on = on != 0;
}
static ssize_t lnf_read(void *ctx, void *buf, size_t n, uint64_t off, int f)
{
    char b[640];                                        /* three lines of up to 20-digit counts */
    (void)ctx; (void)f;
    size_t l = (size_t)ksnprintf(b, sizeof b, "%d\nsent %llu received %llu empty %llu eventfd %llu polls %llu parked %llu woken %llu old way %llu\n"
                                 "tcp (%s): sent %llu received %llu empty %llu parked %llu kicks %llu old way %llu\n"
                                 "calls CPU 0 nearly skipped, run again: %llu\n", ln_on ? 1 + ln_big : 0,
                                 (unsigned long long)ln_did[0], (unsigned long long)ln_did[1], (unsigned long long)ln_did[2], (unsigned long long)ln_did[3],
                                 (unsigned long long)ln_did[4], (unsigned long long)ln_did[5], (unsigned long long)ln_did[6], (unsigned long long)ln_did[7],
                                 ln_nf ? "net.ko's fast way" : "none", (unsigned long long)ln_tdid[0], (unsigned long long)ln_tdid[1],
                                 (unsigned long long)ln_tdid[2], (unsigned long long)ln_tdid[3], (unsigned long long)ln_tdid[4], (unsigned long long)ln_tdid[5],
                                 (unsigned long long)pk_lost);                                  /* bots-lost (linux.c) */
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
/* recv, read, recvmsg (umsg: its msghdr, whose msg_flags is written) into cnt pieces */
static long ln_trecv_v(struct uthread *t, long nr, int fd, const uint64_t *iov, int cnt, int flags, uint64_t umsg)
{
    int ns = -1, nb = 0;
    uint64_t id = 0, n = 0;
    if (flags & ~(0x40 | 0x100 | 0x4000)) return NEED;                  /* DONTWAIT, WAITALL, NOSIGNAL; PEEK, OOB ...: the old way */
    for (int i = 0; i < cnt; i++) n += iov[2 * i + 1];
    int all = (flags & 0x100) != 0;
    if (!n || (all && n > LN_TBUF)) return NEED;
    uint64_t want = n;                                          /* asked for: less taken may leave more there (the re-arm below) */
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
    uint64_t left = n;
    for (int i = 0; i < cnt && left; i++) {                     /* a page to bring in: the old way may wait for it */
        uint64_t l = iov[2 * i + 1] < left ? iov[2 * i + 1] : left;
        if (l && ln_uprobe(t, iov[2 * i], l)) return NEED;
        left -= l;
    }
    const struct netp_fast *f = ln_nf_get();
    if (!f) return NEED;
    uint8_t *b = ln_tbuf[smp_cpu_index() & (SMP_MAX_CPUS - 1)];
    long r = f->recv(ns, id, b, (size_t)n, all);
    if (r == -EAGAIN && f->rx_now()) r = f->recv(ns, id, b, (size_t)n, all);       /* it may stand in the card's ring */
    if (r > 0) {
        ln_nf_put();
        uint64_t at = 0;
        for (int i = 0; i < cnt && at < (uint64_t)r; i++) {     /* (taken from the socket: a bad buffer now is -EFAULT, as Linux) */
            uint64_t l = iov[2 * i + 1] < (uint64_t)r - at ? iov[2 * i + 1] : (uint64_t)r - at;
            if (l && ucopy_out(MM(t), iov[2 * i], b + at, (size_t)l, 0)) return -EFAULT;
            at += l;
        }
        if (umsg) { uint32_t z = 0; if (ucopy_out(MM(t), umsg + 48, &z, 4, 0)) return -EFAULT; }      /* msg_flags */
        if ((uint64_t)r < want) ln_trearm(t, fd, s, NET_POLLIN);
        ln_tdid[1]++;
        return r;
    }
    if (r != -EAGAIN) { ln_nf_put(); ln_tdid[5]++; return NEED; }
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
static long ln_tsend(struct uthread *t, int fd, const uint64_t *iov, int cnt, int flags)
{
    int ns = -1, nb = 0;
    uint64_t id = 0, n = 0;
    if (flags & ~(0x40 | 0x4000 | 0x8000)) return NEED;                 /* DONTWAIT, NOSIGNAL, MORE */
    for (int i = 0; i < cnt; i++) { if (iov[2 * i + 1] > LN_TBUF) return NEED; n += iov[2 * i + 1]; }
    if (!n || n > LN_TBUF) return NEED;
    struct usock *s = ln_tcp_lane(t, fd, 0, &ns, &id, &nb);
    if (!s) return NEED;
    nb |= (flags & 0x40) != 0;
    uint8_t *b = ln_tbuf[smp_cpu_index() & (SMP_MAX_CPUS - 1)];
    uint64_t at = 0;
    for (int i = 0; i < cnt; i++) {
        if (iov[2 * i + 1] && ucopy_in(MM(t), b + at, iov[2 * i], (size_t)iov[2 * i + 1], 0)) return NEED;
        at += iov[2 * i + 1];
    }
    const struct netp_fast *f = ln_nf_get();
    if (!f) return NEED;
    long r = f->send(ns, id, b, (size_t)n, !nb);
    ln_nf_put();
    if (r > 0) {
        if ((uint64_t)r < n) ln_trearm(t, fd, s, NET_POLLOUT);  /* a part (non-blocking): the room is gone, POLLOUT's edge is to come */
        ln_tdid[0]++;
        return r;
    }
    if (r == -EAGAIN) {
        ln_trearm(t, fd, s, NET_POLLOUT);
        if (nb) return -EAGAIN;
    }
    ln_tdid[5]++;
    return NEED;                                                /* room to wait for, or anything else: the old way */
}

static long ln_do(struct uthread *t, long nr)
{
    int fd = (int)UARG0(t);
    uint64_t one[2] = { UARG1(t), UARG2(t) };
    switch (nr) {
    case 7: return ln_poll(t, 7, UARG0(t), UARG1(t), (int)UARG2(t) < 0 ? -1 : (int64_t)(int)UARG2(t) * 1000000);
    case 271: return ln_ppoll(t);                               /* smp-linux */
    case 232: case 281: return nr == 281 && UARG4(t) ? NEED : ln_epoll(t, nr, fd, UARG1(t), (int)UARG2(t), (int)UARG3(t));   /* a signal mask: the old way */
    case 45: case 44: {
        if (UARG4(t)) return NEED;                              /* the sender's address wanted, or given */
        struct lane *l = ln_at(t->up, fd);
        int tcp = l->up == t->up && l->fd == fd && l->kind == LN_TCP;
        if (nr == 45) return tcp ? ln_trecv(t, nr, fd, one[0], one[1], (int)UARG3(t)) : ln_recv(t, nr, fd, one[0], one[1], (int)UARG3(t));
        return tcp ? ln_tsend(t, fd, one, 1, (int)UARG3(t)) : ln_send(t, fd, one, 1, (int)UARG3(t)); }
    case 0: case 1: {
        struct lane *l = ln_at(t->up, fd);                      /* most reads are files: a look without the lock */
        if (l->up != t->up || l->fd != fd || !l->o) return NEED;
        if (l->kind == LN_TCP) return nr ? ln_tsend(t, fd, one, 1, 0) : ln_trecv(t, nr, fd, one[0], one[1], 0);    /* smp-net */
        if (l->kind > 2) return NEED;                           /* smp-linux: a pipe or an epoll: the old way */
        if (l->kind == 2) return ln_event(t, nr, fd, one[0], one[1]);
        return nr ? ln_send(t, fd, one, 1, 0) : ln_recv(t, nr, fd, one[0], one[1], 0); }
    case 47: {                                                  /* recvmsg: TCP lanes only, no name, no control data */
        uint64_t h[7], iov[2 * LN_IOV];
        struct lane *l = ln_at(t->up, fd);
        if (l->up != t->up || l->fd != fd || l->kind != LN_TCP) return NEED;
        if (ucopy_in(MM(t), h, UARG1(t), 56, 0) || h[0] || h[4] || h[5] || !h[3] || h[3] > LN_IOV) return NEED;
        if (ucopy_in(MM(t), iov, h[2], (size_t)h[3] * 16, 0)) return NEED;
        return ln_trecv_v(t, nr, fd, iov, (int)h[3], (int)UARG2(t), UARG1(t)); }
    case 46: {
        uint64_t h[7], iov[2 * LN_IOV];
        struct lane *l = ln_at(t->up, fd);
        if (l->up != t->up || l->fd != fd || (l->kind != 1 && l->kind != LN_TCP)) return NEED;
        if (ucopy_in(MM(t), h, UARG1(t), 56, 0) || h[0] || h[5] || !h[3] || h[3] > LN_IOV) return NEED;   /* a name, files, many pieces */
        if (ucopy_in(MM(t), iov, h[2], (size_t)h[3] * 16, 0)) return NEED;
        return l->kind == LN_TCP ? ln_tsend(t, fd, iov, (int)h[3], (int)UARG2(t)) : ln_send(t, fd, iov, (int)h[3], (int)UARG2(t)); }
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
