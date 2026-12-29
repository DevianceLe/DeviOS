/* pw_loop.c -- screen-share, libpipewire-0.3.so.0 for Discord (pw.h): pw_loop and its sources, pw_main_loop, and a pw_thread_loop
 * that says no.  One poll() over the sources' fds, a pipe that another thread may wake it with, timers kept here (no timerfd). */
#include "pw.h"

enum { NR_read = 0, NR_write = 1, NR_poll = 7, NR_pipe2 = 293, NR_eventfd2 = 290 };
enum { E_NOTSUP = 95, E_INVAL = 22, E_TIMEDOUT = 110 };
#define MAX_POLL 64

int pwi_busy;

/* ------------------------------------------------------------ what is freed after the pass */
struct zomb { void *p; void (*fr)(void *p); };
static struct zomb zombs[128];
static int nzomb;
static volatile int zlk;
void pwi_later(void *p, void (*fr)(void *p))
{
    struct zomb *zomb = pwi_here(zombs);
    pwi_lock(&zlk);
    if (nzomb < (int)(sizeof zombs / sizeof zombs[0])) { zomb[nzomb].p = p; zomb[nzomb].fr = fr; nzomb++; p = 0; }
    pwi_unlock(&zlk);
    if (p) pwi_log("too much to free later: kept");      /* a leak, never a use after free */
}
void pwi_reap(void)
{
    struct zomb *zomb = pwi_here(zombs);
    while (nzomb) {
        pwi_lock(&zlk);
        void *p = zomb[nzomb - 1].p;
        void (*fr)(void *) = zomb[nzomb - 1].fr;
        nzomb--;
        pwi_unlock(&zlk);
        fr(p);
    }
}

/* ------------------------------------------------------------ sources */
static struct spa_loop_utils_methods m_utils;
static struct spa_loop_control_methods m_control;
static struct spa_loop_methods m_loop;
static uint32_t m_system[32];                           /* spa_system_methods: version 0 and functions (below) */

static struct pwi_src *src_new(struct pwi_loop *l, int kind, int fd, uint32_t mask, void *f, void *d)
{
    struct pwi_src *s = pwi_alloc(sizeof *s);
    if (!s) return 0;
    s->s.loop = l->pub.loop;
    s->s.data = d;
    s->s.fd = fd;
    s->s.mask = mask;
    s->kind = kind;
    s->f = f;
    s->d = d;
    s->l = l;
    s->on = 1;
    pwi_lock(&l->lk);
    s->next = l->srcs;
    l->srcs = s;
    pwi_unlock(&l->lk);
    return s;
}
static void src_free(struct pwi_src *s)
{
    if (s->close_fd) pwi_close(s->s.fd);
    pwi_free(s);
}
static void src_sweep(struct pwi_loop *l)               /* the dead ones off the list (no pass runs) */
{
    pwi_lock(&l->lk);
    struct pwi_src **pp = &l->srcs, *dead = 0;
    while (*pp) {
        struct pwi_src *s = *pp;
        if (s->dead) { *pp = s->next; s->next = dead; dead = s; }
        else pp = &s->next;
    }
    pwi_unlock(&l->lk);
    while (dead) { struct pwi_src *n = dead->next; src_free(dead); dead = n; }
}
void pwi_src_drop(struct pwi_src *s)
{
    if (!s || s->dead) return;
    s->dead = 1;
    if (!pwi_busy) src_sweep(s->l);
}
void pwi_wake(struct pwi_loop *l) { uint8_t b = 1; pwi_sys(NR_write, l->wake[1], (long)&b, 1, 0, 0, 0); }

static struct spa_source *u_add_io(void *o, int fd, uint32_t mask, int close, void (*f)(void *, int, uint32_t), void *d)
{
    struct pwi_src *s = src_new(o, SRC_IO, fd, mask, (void *)f, d);
    if (s) s->close_fd = close;
    pwi_log("loop add_io fd %d mask %x", fd, mask);
    return s ? &s->s : 0;
}
static int u_update_io(void *o, struct spa_source *s, uint32_t mask) { (void)o; s->mask = mask; pwi_wake(o); return 0; }
static struct spa_source *u_add_idle(void *o, int on, void (*f)(void *), void *d)
{
    struct pwi_src *s = src_new(o, SRC_IDLE, -1, 0, (void *)f, d);
    if (s) s->on = on;
    return s ? &s->s : 0;
}
static int u_enable_idle(void *o, struct spa_source *s, int on) { ((struct pwi_src *)s)->on = on; if (on) pwi_wake(o); return 0; }
static struct spa_source *u_add_event(void *o, void (*f)(void *, uint64_t), void *d)
{
    struct pwi_src *s = src_new(o, SRC_EVENT, -1, 0, (void *)f, d);
    return s ? &s->s : 0;
}
static int u_signal_event(void *o, struct spa_source *src)
{
    struct pwi_loop *l = o;
    pwi_lock(&l->lk);
    ((struct pwi_src *)src)->count++;
    pwi_unlock(&l->lk);
    pwi_wake(l);
    return 0;
}
static struct spa_source *u_add_timer(void *o, void (*f)(void *, uint64_t), void *d)
{
    struct pwi_src *s = src_new(o, SRC_TIMER, -1, 0, (void *)f, d);
    if (s) s->on = 0;
    return s ? &s->s : 0;
}
static uint64_t ts_ns(const void *t) { const int64_t *v = t; return t ? (uint64_t)v[0] * 1000000000ull + (uint64_t)v[1] : 0; }
static int u_update_timer(void *o, struct spa_source *src, const void *value, const void *interval, int absolute)
{
    struct pwi_src *s = (struct pwi_src *)src;
    uint64_t v = ts_ns(value);
    s->every = ts_ns(interval);
    s->on = v || s->every;
    s->due = !v ? pwi_now_ns() + s->every : absolute ? v : pwi_now_ns() + v;
    pwi_wake(o);
    return 0;
}
static struct spa_source *u_add_signal(void *o, int sig, void (*f)(void *, int), void *d)
{
    pwi_log("loop add_signal %d: never comes", sig);    /* the program keeps its own signals */
    struct pwi_src *s = src_new(o, SRC_SIGNAL, -1, 0, (void *)f, d);
    if (s) s->on = 0;
    return s ? &s->s : 0;
}
static void u_destroy_source(void *o, struct spa_source *s) { (void)o; pwi_src_drop((struct pwi_src *)s); }

struct pwi_src *pwi_ours_add(struct pwi_loop *l, int fd, void *d) { return src_new(l, SRC_OURS, fd, 1, 0, d); }
void pwi_ours_mask(struct pwi_src *s, uint32_t mask) { if (s && s->s.mask != mask) { s->s.mask = mask; pwi_wake(s->l); } }
void pwi_ours_off(struct pwi_src *s) { if (s) { s->s.fd = -1; pwi_wake(s->l); } }

/* ------------------------------------------------------------ one pass */
int pwi_iterate(struct pwi_loop *l, int timeout)
{
    struct { int fd; short ev, rev; } pf[MAX_POLL];
    struct pwi_src *who[MAX_POLL];
    int n = 0, did = 0;
    uint64_t now = pwi_now_ns();
    pwi_busy++;
    pf[n].fd = l->wake[0]; pf[n].ev = 1; pf[n].rev = 0; who[n++] = 0;
    pwi_lock(&l->lk);
    for (struct pwi_src *s = l->srcs; s; s = s->next) {
        if (s->dead) continue;
        if ((s->kind == SRC_IDLE && s->on) || (s->kind == SRC_EVENT && s->count) || (s->kind == SRC_OURS && pwi_core_work(s->d))) timeout = 0;
        if (s->kind == SRC_TIMER && s->on) {
            int64_t ms = s->due > now ? (int64_t)((s->due - now + 999999) / 1000000) : 0;
            if (timeout < 0 || ms < timeout) timeout = (int)ms;
        }
        if ((s->kind == SRC_IO || s->kind == SRC_OURS) && s->s.fd >= 0 && n < MAX_POLL) {
            pf[n].fd = s->s.fd; pf[n].ev = (short)(s->s.mask & 0x1F); pf[n].rev = 0; who[n++] = s;
        }
    }
    pwi_unlock(&l->lk);
    long r = pwi_sys(NR_poll, (long)pf, n, timeout, 0, 0, 0);
    if (r > 0 && pf[0].rev) { uint8_t b[64]; while (pwi_sys(NR_read, l->wake[0], (long)b, sizeof b, 0, 0, 0) == (long)sizeof b) { } }
    for (int i = 1; r > 0 && i < n; i++) {
        struct pwi_src *s = who[i];
        if (!pf[i].rev || s->dead) continue;
        s->s.rmask = (uint32_t)pf[i].rev;
        did++;
        if (s->kind == SRC_OURS) pwi_core_ready(l, s->d, s->s.fd, s->s.rmask);
        else ((void (*)(void *, int, uint32_t))s->f)(s->d, s->s.fd, s->s.rmask);
    }
    now = pwi_now_ns();
    for (struct pwi_src *s = l->srcs; s; s = s->next) {  /* new ones go to the front: this sees those that were there */
        if (s->dead) continue;
        if (s->kind == SRC_EVENT && s->count) {
            pwi_lock(&l->lk);
            uint64_t c = s->count;
            s->count = 0;
            pwi_unlock(&l->lk);
            did++;
            ((void (*)(void *, uint64_t))s->f)(s->d, c);
        } else if (s->kind == SRC_TIMER && s->on && s->due <= now) {
            if (s->every) { s->due += s->every; if (s->due <= now) s->due = now + s->every; }
            else s->on = 0;
            did++;
            ((void (*)(void *, uint64_t))s->f)(s->d, 1);
        } else if (s->kind == SRC_IDLE && s->on) {
            did++;
            ((void (*)(void *))s->f)(s->d);
        } else if (s->kind == SRC_OURS && pwi_core_work(s->d)) {
            did++;
            pwi_core_ready(l, s->d, s->s.fd, 0);
        }
    }
    pwi_busy--;
    if (!pwi_busy) { src_sweep(l); pwi_reap(); }
    return did;
}

static int c_get_fd(void *o) { (void)o; return -E_NOTSUP; }
static void c_add_hook(void *o, struct spa_hook *h, const void *hooks, void *d) { (void)o; (void)hooks; (void)d; h->link.next = h->link.prev = &h->link; }
static void c_enter(void *o) { (void)o; }
static void c_leave(void *o) { (void)o; }
static int c_iterate(void *o, int timeout) { return pwi_iterate(o, timeout); }
static int c_check(void *o) { (void)o; return 1; }
static int l_source(void *o, struct spa_source *s) { (void)o; (void)s; return -E_NOTSUP; }
static int l_invoke(void *o, int (*f)(void *, int, uint32_t, const void *, size_t, void *), uint32_t seq, const void *data, size_t size,
                    int block, void *ud)
{
    (void)block;
    struct pwi_loop *l = o;
    return f ? f(l->pub.loop, 0, seq, data, size, ud) : 0;   /* we are in the loop's thread, as far as anybody can tell */
}
/* spa_system: what a program may call through pw_loop's system; the rest is not here */
static long s_read(void *o, int fd, void *b, size_t n) { (void)o; return pwi_sys(NR_read, fd, (long)b, (long)n, 0, 0, 0); }
static long s_write(void *o, int fd, const void *b, size_t n) { (void)o; return pwi_sys(NR_write, fd, (long)b, (long)n, 0, 0, 0); }
static int s_none(void *o) { (void)o; return -E_NOTSUP; }
static int s_close(void *o, int fd) { (void)o; return pwi_close(fd); }
static int s_clock(void *o, int id, void *ts) { (void)o; return (int)pwi_sys(228, id, (long)ts, 0, 0, 0, 0); }
static int s_eventfd(void *o, int flags) { (void)o; return (int)pwi_sys(NR_eventfd2, 0, flags & 3 ? 04000 | 02000000 : 02000000, 0, 0, 0, 0); }
static int s_evwrite(void *o, int fd, uint64_t c) { (void)o; return pwi_sys(NR_write, fd, (long)&c, 8, 0, 0, 0) == 8 ? 0 : -1; }
static int s_evread(void *o, int fd, uint64_t *c) { (void)o; return pwi_sys(NR_read, fd, (long)c, 8, 0, 0, 0) == 8 ? 0 : -1; }

void pwi_tables_loop(void)
{
    m_utils.version = 0;
    m_utils.add_io = (void *)u_add_io;
    m_utils.update_io = u_update_io;
    m_utils.add_idle = (void *)u_add_idle;
    m_utils.enable_idle = (void *)u_enable_idle;
    m_utils.add_event = (void *)u_add_event;
    m_utils.signal_event = u_signal_event;
    m_utils.add_timer = (void *)u_add_timer;
    m_utils.update_timer = (void *)u_update_timer;
    m_utils.add_signal = (void *)u_add_signal;
    m_utils.destroy_source = u_destroy_source;
    m_control.version = 1;
    m_control.get_fd = c_get_fd;
    m_control.add_hook = c_add_hook;
    m_control.enter = c_enter;
    m_control.leave = c_leave;
    m_control.iterate = c_iterate;
    m_control.check = c_check;
    m_loop.version = 0;
    m_loop.add_source = l_source;
    m_loop.update_source = l_source;
    m_loop.remove_source = l_source;
    m_loop.invoke = (void *)l_invoke;
    /* spa_system_methods: version, read, write, ioctl, close, clock_gettime, clock_getres, pollfd_create, _add, _mod, _del, _wait,
     * timerfd_create, _settime, _gettime, _read, eventfd_create, _write, _read, signalfd_create, _read */
    void **t = pwi_here(m_system + 2);
    pwi_set(m_system, 0, sizeof m_system);
    t[0] = (void *)s_read; t[1] = (void *)s_write; t[2] = (void *)s_none; t[3] = (void *)s_close; t[4] = (void *)s_clock; t[5] = (void *)s_none;
    for (int i = 6; i < 15; i++) t[i] = (void *)s_none;
    t[15] = (void *)s_eventfd; t[16] = (void *)s_evwrite; t[17] = (void *)s_evread; t[18] = (void *)s_none; t[19] = (void *)s_none;
}

struct pwi_loop *pwi_loop_new(void)
{
    pw_tables();
    struct pwi_loop *l = pwi_alloc(sizeof *l);
    if (!l) return 0;
    int p[2];
    if (pwi_sys(NR_pipe2, (long)p, 04000 | 02000000, 0, 0, 0, 0) < 0) { pwi_free(l); return 0; }     /* non-blocking, close on exec */
    l->wake[0] = p[0];
    l->wake[1] = p[1];
    l->pub.system = &l->system;
    l->pub.loop = &l->loop;
    l->pub.control = &l->control;
    l->pub.utils = &l->utils;
    l->pub.name = "data-loop.0";
    l->system.type = "Spa:Pointer:Interface:System";
    l->system.cb.funcs = m_system;
    l->system.cb.data = l;
    l->loop.type = "Spa:Pointer:Interface:Loop";
    l->loop.cb.funcs = &m_loop;
    l->loop.cb.data = l;
    l->control.type = "Spa:Pointer:Interface:LoopControl";
    l->control.version = 1;
    l->control.cb.funcs = &m_control;
    l->control.cb.data = l;
    l->utils.type = "Spa:Pointer:Interface:LoopUtils";
    l->utils.cb.funcs = &m_utils;
    l->utils.cb.data = l;
    return l;
}
void pwi_loop_free(struct pwi_loop *l)
{
    if (!l) return;
    for (struct pwi_src *s = l->srcs; s; s = s->next) s->dead = 1;
    src_sweep(l);
    pwi_close(l->wake[0]);
    pwi_close(l->wake[1]);
    pwi_free(l);
}

struct pw_loop *pw_loop_new(const struct spa_dict *props) { (void)props; struct pwi_loop *l = pwi_loop_new(); return l ? &l->pub : 0; }
void pw_loop_destroy(struct pw_loop *l) { if (pwi_busy) pwi_later(l, (void (*)(void *))pwi_loop_free); else pwi_loop_free((struct pwi_loop *)l); }

/* ------------------------------------------------------------ pw_main_loop: Discord's capturer runs it on its own thread */
struct pwi_main { struct pwi_loop *l; volatile int run; };
void *pw_main_loop_new(const struct spa_dict *props)
{
    (void)props;
    struct pwi_main *m = pwi_alloc(sizeof *m);
    if (m && !(m->l = pwi_loop_new())) { pwi_free(m); m = 0; }
    pwi_log("pw_main_loop_new %p", m);
    return m;
}
struct pw_loop *pw_main_loop_get_loop(void *mm) { struct pwi_main *m = mm; return m ? &m->l->pub : 0; }
int pw_main_loop_run(void *mm)
{
    struct pwi_main *m = mm;
    if (!m) return -E_INVAL;
    pwi_log("pw_main_loop_run");
    m->run = 1;
    while (m->run) pwi_iterate(m->l, -1);
    pwi_log("pw_main_loop_run: quit");
    return 0;
}
int pw_main_loop_quit(void *mm)
{
    struct pwi_main *m = mm;
    if (!m) return -E_INVAL;
    m->run = 0;
    pwi_wake(m->l);
    return 0;
}
static void main_free(void *mm) { struct pwi_main *m = mm; pwi_loop_free(m->l); pwi_free(m); }
void pw_main_loop_destroy(void *mm) { if (!mm) return; if (pwi_busy) pwi_later(mm, main_free); else main_free(mm); }

/* ------------------------------------------------------------ pw_thread_loop: not here (nothing in this library starts a thread) */
void *pw_thread_loop_new(const char *name, const struct spa_dict *props) { (void)name; (void)props; pwi_log("pw_thread_loop_new: not here"); return 0; }
void pw_thread_loop_destroy(void *t) { (void)t; }
int pw_thread_loop_start(void *t) { (void)t; return -E_NOTSUP; }
void pw_thread_loop_stop(void *t) { (void)t; }
void pw_thread_loop_lock(void *t) { (void)t; }
void pw_thread_loop_unlock(void *t) { (void)t; }
struct pw_loop *pw_thread_loop_get_loop(void *t) { (void)t; return 0; }
void pw_thread_loop_signal(void *t, int accept) { (void)t; (void)accept; }
void pw_thread_loop_wait(void *t) { (void)t; }
int pw_thread_loop_timed_wait(void *t, int secs) { (void)t; (void)secs; return -E_TIMEDOUT; }
int pw_thread_loop_timed_wait_full(void *t, const void *abstime) { (void)t; (void)abstime; return -E_TIMEDOUT; }
int pw_thread_loop_get_time(void *t, void *abstime, int64_t timeout) { (void)t; (void)abstime; (void)timeout; return -E_NOTSUP; }
void pw_thread_loop_accept(void *t) { (void)t; }
int pw_thread_loop_in_thread(void *t) { (void)t; return 0; }
