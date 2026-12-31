/* ux_trace.c -- where the time of a program's system calls goes (part of linux.c).
 *
 * /proc/calltrace.  Write "on" (every program) or "on PID", later "off".  Read: one line for each thread and call (how
 * often, how long), then single calls; "show FROM COUNT" chooses which of them (counted from the start of the recording).
 * It records until TRC_N lines are full, then stops by itself.  Off, it costs one look at a variable for each call.
 *
 * For each call three moments (clock_ns):
 *   in    the program's CPU came out of user mode
 *   k     the thread's kernel task starts on it with the kernel's lock held ("-": the CPU did it alone)
 *   out   the call is done
 * and "back": from out to the same thread's next call, which is the way back to user mode and the program's own time.
 * Page faults that need the kernel's task are there too (call "fault"; its first number is the address). Its result is then
 * -100001 (parked) and its "back" is the wait; the woken thread runs the call again (a second line, mostly with the answer at
 * once).
 *
 * A thread that asks the same again and gets the same answer without the lock makes one line with a count.
 * No call's data is recorded, only its first three numbers: no text, no file names. */
#define TRC_N   20000
#define TRC_SUM 96
struct trc { uint64_t in, k, out, last, a[3]; int64_t ret; int tid, pid; int16_t nr; uint8_t cpu_in, cpu_k; uint32_t again; };
static volatile int trc_on;                             /* 0 off, -1 every program, else a pid */
static struct trc *trc_buf;
static volatile uint32_t trc_n;
static uint32_t trc_from, trc_count = 200;
static uint64_t trc_missed;
static struct trc_thr { int tid; int32_t last; uint64_t in; uint8_t cpu; } trc_thr[512];

static int trc_mine(struct uthread *t)
{
    int on = trc_on;
    return on && (on < 0 || proc_pid(t->p) == on);
}
static struct trc *trc_new(struct uthread *t, int nr)
{
    uint32_t i = __atomic_fetch_add(&trc_n, 1, __ATOMIC_ACQ_REL);
    if (i >= TRC_N) { trc_n = TRC_N; trc_on = 0; trc_missed++; return 0; }
    struct trc *e = &trc_buf[i];
    memset(e, 0, sizeof *e);
    e->tid = t->tid;
    e->pid = proc_pid(t->p);
    e->nr = (int16_t)nr;
    struct trc_thr *h = &trc_thr[(unsigned)t->tid & 511];
    h->tid = t->tid;
    h->last = (int32_t)i;
    return e;
}
/* an AP, no lock: the call came in at in and gave r (NEED: the kernel task goes on with it) */
static void trc_fast(struct uthread *t, long nr, uint64_t in, uint64_t a0, uint64_t a1, uint64_t a2, long r)
{
    struct trc_thr *h = &trc_thr[(unsigned)t->tid & 511];
    if (r == NEED) {
        h->tid = t->tid;
        h->in = in;
        h->cpu = (uint8_t)smp_cpu_index();
        return;
    }
    uint64_t now = clock_ns();
    if (h->tid == t->tid && h->last >= 0) {
        struct trc *p = &trc_buf[h->last];
        if (p->tid == t->tid && p->nr == nr && !p->k && p->ret == r && p->a[0] == a0) { p->again++; p->last = now; h->in = 0; return; }
    }
    struct trc *e = trc_new(t, (int)nr);
    if (!e) return;
    h->in = 0;
    e->in = in;
    e->out = e->last = now;
    e->a[0] = a0; e->a[1] = a1; e->a[2] = a2;
    e->ret = r;
    e->cpu_in = (uint8_t)smp_cpu_index();
}
/* a call that may park the thread: its line stands before the call is done (ret UX_PARKED: "back" is the wait too) */
static struct trc *trc_park(struct uthread *t, long nr, uint64_t in, uint64_t a0, uint64_t a1, uint64_t a2)
{
    struct trc *e = trc_new(t, (int)nr);
    if (!e) return 0;
    e->in = e->out = e->last = in;
    e->a[0] = a0; e->a[1] = a1; e->a[2] = a2;
    e->cpu_in = (uint8_t)smp_cpu_index();
    return e;
}
/* the thread's kernel task, with the lock: before and after the call */
static void trc_k(struct uthread *t, int nr, uint64_t k, const uint64_t *a, int64_t ret)
{
    struct trc_thr *h = &trc_thr[(unsigned)t->tid & 511];
    uint64_t in = h->tid == t->tid ? h->in : 0;
    int cpu = h->cpu;
    struct trc *e = trc_new(t, nr);
    if (!e) return;
    h->in = 0;
    e->in = in ? in : k;                                /* a fault: the way in is not known */
    e->k = k;
    e->out = e->last = clock_ns();
    memcpy(e->a, a, sizeof e->a);
    e->ret = ret;
    e->cpu_in = in ? (uint8_t)cpu : 255;
    e->cpu_k = (uint8_t)smp_cpu_index();
}

struct trc_sum { int tid, pid, nr; uint32_t n, again, moved; uint64_t way, in_k, body, back, body_max, way_max; uint32_t nback; };
static int trc_text(char *b, size_t cap)
{
    uint32_t n = trc_n > TRC_N ? TRC_N : trc_n;
    int l = ksnprintf(b, cap, "calltrace: %s, %u of %u lines, %llu not recorded; us; ways: \"alone\" = no lock, else kernel task with the lock\n",
                      trc_on ? "on" : "off", n, TRC_N, (unsigned long long)trc_missed);
    if (!trc_buf || !n) return l;
    struct trc_sum *s = kzalloc(TRC_SUM * sizeof *s);
    int32_t *next = kmalloc(n * sizeof *next);          /* the same thread's next line */
    if (!s || !next) { kmfree(s); kmfree(next); return l; }
    struct { int tid; int32_t i; } *at = kzalloc(512 * sizeof *at);
    if (!at) { kmfree(s); kmfree(next); return l; }
    for (int32_t i = (int32_t)n - 1; i >= 0; i--) {
        unsigned h = (unsigned)trc_buf[i].tid & 511;
        next[i] = at[h].tid == trc_buf[i].tid && at[h].tid ? at[h].i : -1;
        at[h].tid = trc_buf[i].tid;
        at[h].i = i;
    }
    kmfree(at);
    int ns = 0;
    for (uint32_t i = 0; i < n; i++) {
        struct trc *e = &trc_buf[i];
        int j = 0;
        while (j < ns && !(s[j].tid == e->tid && s[j].nr == e->nr)) j++;
        if (j == ns) { if (ns == TRC_SUM) continue; ns++; s[j].tid = e->tid; s[j].pid = e->pid; s[j].nr = e->nr; }
        s[j].n++;
        s[j].again += e->again;
        if (e->k) {
            uint64_t w = e->k - e->in, bo = e->out - e->k;
            s[j].in_k += w;
            s[j].body += bo;
            s[j].moved++;
            if (w > s[j].way_max) s[j].way_max = w;
            if (bo > s[j].body_max) s[j].body_max = bo;
        } else {
            uint64_t bo = e->out - e->in;
            s[j].way += bo;
            if (bo > s[j].body_max) s[j].body_max = bo;
        }
        if (next[i] >= 0 && trc_buf[next[i]].in > e->last) { s[j].back += trc_buf[next[i]].in - e->last; s[j].nback++; }
    }
    l += ksnprintf(b + l, cap - (size_t)l, "  pid   tid  call   lines    again   alone  avg |  locked  way-in  (max)    call  (max) | back\n");
    for (int j = 0; j < ns && (size_t)l + 160 < cap; j++) {
        uint32_t al = s[j].n - s[j].moved, mo = s[j].moved;
#define US(x, d) (unsigned long long)((d) ? (x) / (d) / 1000 : 0), (unsigned)((d) ? (x) / (d) % 1000 / 10 : 0)
        l += ksnprintf(b + l, cap - (size_t)l, "%5d %5d %5d %7u %8u %7u %llu.%02u | %6u %llu.%02u (%llu) %llu.%02u (%llu) | %llu.%02u\n",
                       s[j].pid, s[j].tid, s[j].nr, s[j].n, s[j].again, al, US(s[j].way, al), mo, US(s[j].in_k, mo),
                       (unsigned long long)(s[j].way_max / 1000), US(s[j].body, mo), (unsigned long long)(s[j].body_max / 1000),
                       US(s[j].back, s[j].nback));
    }
    uint64_t t0 = trc_buf[0].in;
    l += ksnprintf(b + l, cap - (size_t)l, "line at_us tid call(a0,a1,a2)=ret cpu way-in call back\n");
    for (uint32_t i = trc_from; i < n && i - trc_from < trc_count && (size_t)l + 200 < cap; i++) {
        struct trc *e = &trc_buf[i];
        uint64_t back = next[i] >= 0 && trc_buf[next[i]].in > e->last ? trc_buf[next[i]].in - e->last : 0;
        l += ksnprintf(b + l, cap - (size_t)l, "%u %llu.%01u %d ", i, (unsigned long long)((e->in - t0) / 1000),
                       (unsigned)((e->in - t0) % 1000 / 100), e->tid);
        if (e->nr == -14) l += ksnprintf(b + l, cap - (size_t)l, "fault(%llx)=%lld", (unsigned long long)e->a[0], (long long)e->ret);
        else l += ksnprintf(b + l, cap - (size_t)l, "%d(%llx,%llx,%llx)=%lld", e->nr, (unsigned long long)e->a[0],
                            (unsigned long long)e->a[1], (unsigned long long)e->a[2], (long long)e->ret);
        if (e->k) l += ksnprintf(b + l, cap - (size_t)l, " %d>%d %llu.%02u %llu.%02u", e->cpu_in == 255 ? -1 : e->cpu_in, e->cpu_k,
                                 US(e->k - e->in, 1), US(e->out - e->k, 1));
        else l += ksnprintf(b + l, cap - (size_t)l, " %d alone %llu.%02u", e->cpu_in, US(e->out - e->in, 1));
        if (e->again) l += ksnprintf(b + l, cap - (size_t)l, " x%u for %llu", e->again + 1, (unsigned long long)((e->last - e->in) / 1000));
        l += ksnprintf(b + l, cap - (size_t)l, " back %llu.%02u\n", US(back, 1));
    }
#undef US
    kmfree(next);
    kmfree(s);
    return l;
}
static ssize_t trc_read(void *ctx, void *buf, size_t n, uint64_t off, int f)
{
    (void)ctx; (void)f;
    size_t cap = 65536;
    char *b = kmalloc(cap);
    if (!b) return -ENOMEM;
    size_t l = (size_t)trc_text(b, cap);
    if (l > cap - 1) l = cap - 1;
    size_t r = off < l ? (l - off < n ? l - (size_t)off : n) : 0;
    if (r) memcpy(buf, b + off, r);
    kmfree(b);
    return (ssize_t)r;
}
static ssize_t trc_write(void *ctx, const void *buf, size_t n, uint64_t off, int f)
{
    (void)ctx; (void)off; (void)f;
    char c[48], *e = c;
    size_t m = n < sizeof c - 1 ? n : sizeof c - 1;
    memcpy(c, buf, m);
    c[m] = 0;
    if (!strncmp(c, "on", 2)) {
        long pid = c[2] == ' ' ? kstrtol(c + 3, 0, 10) : 0;
        trc_on = 0;
        if (!trc_buf && !(trc_buf = kmalloc(TRC_N * sizeof *trc_buf))) return -ENOMEM;
        for (int i = 0; i < 512; i++) { trc_thr[i].tid = 0; trc_thr[i].last = -1; trc_thr[i].in = 0; }
        trc_n = 0;
        trc_missed = 0;
        trc_from = 0;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        trc_on = pid > 0 ? (int)pid : -1;
    } else if (!strncmp(c, "off", 3)) trc_on = 0;
    else if (!strncmp(c, "show ", 5)) {
        trc_from = (uint32_t)kstrtoul(c + 5, &e, 10);
        trc_count = *e == ' ' ? (uint32_t)kstrtoul(e + 1, 0, 10) : 200;
    } else return -EINVAL;
    return (ssize_t)n;
}
static const struct vfs_node_ops trc_ops = { .read = trc_read, .write = trc_write };
