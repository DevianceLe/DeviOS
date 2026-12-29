/* ux_lane_poll.c -- smp-linux: poll, ppoll, epoll_wait and epoll_pwait on the thread's own CPU, without the
 * kernel's lock (ux_lane.h says how lanes work; this file is included right after ux_lane.c).
 *
 * Before: a lane answered a poll only when every fd was a local stream socket or an eventfd, and epoll_wait always went the old
 * way, so a program that waits with epoll (Chromium, Electron, Python's asyncio, libevent, Go) took the kernel's lock for every
 * wait and every wake-up.  On the test PC (8 CPUs, 3 pairs of threads passing a message back and forth): sockets with poll 191,000
 * round trips a second, the same sockets with epoll 10,000, pipes with poll or epoll 3,700.
 *
 * What a wait may look at here: the read or write end of a pipe (the core's struct pipe, read only: proc_pfile_poll), a local
 * stream socket that is connected (us_poll_bits, as ln_poll), an eventfd.  Anything else (a socket of the network, a file, a
 * terminal, a timerfd, another epoll) and the call goes the old way: those call into other add-ons or kick nobody.  Each of the
 * three kicks its own object whenever its state may have changed (pipe_read/pipe_write: uxc_kick_obj(pipe), sockets and eventfds
 * kpoll_kick_obj or ln_kick), and the kick takes ln_lock, so a wait that looked at it with ln_lock held and parks before letting go
 * cannot miss the change.
 *
 * epoll: only items that are level-triggered are reported here, and only when all that are ready fit into the answer (the old way
 * moves a reported item to the back, so that a small maxevents sees all in turn; that changes the list).  A ready item with
 * EPOLLET or EPOLLONESHOT, or more ready items than fit, and the call goes the old way, which keeps their state.  An edge-triggered
 * item that is not ready changes nothing in the old way that matters later: its sequence numbers decide the next edge. */

/* the state of a pipe's end, a stream socket or an eventfd (ln_lock held); *ko the object whose kick wakes a wait for it.
 * -1: not one of those, or one that cannot be looked at here */
static int ln_pf_poll(struct pfile *f, const void **ko)
{
    if (proc_pfile_kind(f) == 2) {                          /* a pipe: the core changes it with the kernel's lock, then kicks */
        *ko = proc_pfile_kobj(f);
        return proc_pfile_poll(f);
    }
    void *o = 0;
    const struct kobj_ops *ops = proc_pfile_ops(f, &o);
    if (ops == &eventfd_ops) { *ko = o; return efd_poll(o); }
    if (ops == &sock_ops) {
        struct usock *s = o;
        if (s->family != AF_UNIX || s->ns >= 0 || s->type != SOCK_STREAM || s->state != ST_CONNECTED || !s->peer || s->icmp || s->kernel) return -1;
        *ko = s;
        return us_poll_bits(s);
    }
    return -1;
}
/* a lane of poll's (ln_lock held): its state, or -1 */
static int ln_lane_poll(const struct lane *l, const void **ko)
{
    if (l->kind == 1) {
        if (!((struct usock *)l->o)->peer) return -1;
        *ko = l->o;
        return us_poll_bits(l->o);
    }
    if (l->kind == 2) { *ko = l->o; return efd_poll(l->o); }
    if (l->kind == 3) return ln_pf_poll(l->o, ko);
    return -1;
}

/* epoll_wait (232) and epoll_pwait without a signal mask (281) */
static long ln_epoll(struct uthread *t, long nr, int epfd, uint64_t uev, int max, int timeout_ms)
{
    uint8_t k[12 * LN_EPEV];
    const void *o[LN_BIG_O];
    if (max <= 0) return NEED;
    int cap = max < LN_EPEV ? max : LN_EPEV, n = 0, no = 0, many = 0, why = -1;
    long res = 0;
    ln_get();
    struct lane *l = ln_find(t, epfd);
    struct epoll *ep = l && l->kind == 4 ? l->o : 0;
    if (!ep) res = NEED;
    else if (ln_ep_busy) { res = NEED; why = 3; }
    else if (ep->n > LN_EPITEMS) { res = NEED; why = 5; }  /* the walk holds ln_lock: a big set is the old way's */
    else {
        o[no++] = ep;                                       /* epoll_ctl on it kicks it */
        for (struct epitem *it = ep->items; it; it = it->next) {
            if (it->disabled) continue;
            const void *ko = 0;
            int m = ln_pf_poll(it->f, &ko);
            if (m < 0) { res = NEED; why = 4; break; }
            uint32_t ready = (uint32_t)m & ((it->events & ~(EPOLLET | EPOLLONESHOT | EPOLLEXCLUSIVE | EPOLLWAKEUP)) | EPOLLERR | EPOLLHUP);
            if (ready) {
                if ((it->events & (EPOLLET | EPOLLONESHOT)) || n == cap) { res = NEED; why = 6; break; }
                memcpy(k + 12 * n, &ready, 4);
                memcpy(k + 12 * n + 4, &it->data, 8);
                n++;
                continue;
            }
            int seen = 0;
            for (int i = 0; i < no && !seen; i++) seen = o[i] == ko;
            if (seen) continue;
            if (no < LN_BIG_O) o[no++] = ko;
            else many = 1;
        }
        if (res != NEED) res = n;
        if (res == 0 && timeout_ms) {
            uint64_t now = clock_ns(), dl;
            if (!ln_again(t, nr, &dl)) dl = timeout_ms > 0 ? now + (uint64_t)timeout_ms * 1000000 : 0;
            if (dl && now >= dl) res = 0;
            else if (many) { res = NEED; why = 5; }
            else if (ln_park(t, o, no, dl, nr)) res = UX_PARKED;
            else res = NEED;                                /* a signal waits: the old way sees it */
        }
    }
    ln_put();
    if (why >= 0) ln_did2[why]++;
    if (res == UX_PARKED) { ln_did2[1]++; return res; }
    if (res >= 0) {
        if (res && ucopy_out(MM(t), uev, k, (size_t)res * 12, 0)) return NEED;   /* nothing was changed: the old way does it again */
        uint64_t dl;
        (void)ln_again(t, nr, &dl);                         /* done: the next wait begins anew */
        ln_did2[0]++;
    }
    return res;
}

/* ppoll (271) without a signal mask: poll with a timespec */
static long ln_ppoll(struct uthread *t)
{
    int64_t ns = -1;
    if (UARG3(t)) return NEED;                              /* a signal mask for the wait: the old way */
    if (UARG2(t)) {
        int64_t v[2];
        if (ucopy_in(MM(t), v, UARG2(t), 16, 0)) return NEED;
        ns = ts_ns(v[0], v[1]);                             /* -1: too long to count, no limit */
    }
    long r = ln_poll(t, 271, UARG0(t), UARG1(t), ns);
    if (r != NEED) ln_did2[2]++;
    return r;
}

/* the kernel's lock is held: what fd is, for ln_kk: 0 a pipe, 1 a local socket, 2 a socket of the network, 3 an eventfd, 4 a file,
 * a device or a terminal, 5 anything else (a timerfd, an epoll ...) or no fd */
static const char *const ln_kk_what[3] = { "read", "write", "ioctl" };
static int ln_kk_kind(int fd)
{
    struct pfile *f = fd >= 0 ? proc_fd_get(fd) : 0;
    if (!f) return 5;
    int k = proc_pfile_kind(f), r = 5;
    void *o = 0;
    if (k == 2) r = 0;
    else if (k == 1 || k == 3) r = 4;
    else if (k == 4) {
        const struct kobj_ops *ops = proc_pfile_ops(f, &o);
        r = ops == &sock_ops ? (((struct usock *)o)->family == AF_UNIX ? 1 : 2) : ops == &eventfd_ops ? 3 : 5;
    }
    proc_pfile_put(f);
    return r;
}

/* /proc/cpustat's lines (counted since the start) */
static int ln_poll_text(char *b, size_t cap)
{
    int l = ksnprintf(b, cap, "without the lock, waits: epoll %llu parked %llu ppoll %llu; epoll the old way: busy %llu kind %llu many %llu ready %llu\n",
                      (unsigned long long)ln_did2[0], (unsigned long long)ln_did2[1], (unsigned long long)ln_did2[2],
                      (unsigned long long)ln_did2[3], (unsigned long long)ln_did2[4], (unsigned long long)ln_did2[5],
                      (unsigned long long)ln_did2[6]);
    l += ksnprintf(b + l, cap - (size_t)l, "the old way by fd (pipe, local socket, network socket, eventfd, file, device or terminal, other):");
    for (int i = 0; i < 3; i++)
        l += ksnprintf(b + l, cap - (size_t)l, " %s %llu %llu %llu %llu %llu %llu;", ln_kk_what[i], (unsigned long long)ln_kk[i][0], (unsigned long long)ln_kk[i][1],
                       (unsigned long long)ln_kk[i][2], (unsigned long long)ln_kk[i][3], (unsigned long long)ln_kk[i][4], (unsigned long long)ln_kk[i][5]);
    l += ksnprintf(b + l, cap - (size_t)l, "\n");
    return l;
}
