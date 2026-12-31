/* t_sample.c -- the numbers: a thread that reads the kernel's files once a second.  The UI thread gets a whole
 * snapshot at a time (two of them, handed over with ui_post).
 *
 *   processes          /proc/procs; a program's processor time and threads /proc/PID/stat (all its threads), its
 *                      file /proc/PID/exe, its memory Pss + Swap of /proc/PID/smaps_rollup (every 5 s)
 *   processors, memory /proc/stat, /proc/meminfo
 *   network            /proc/net/dev
 *   disks              /proc/disks, /proc/mounts and statfs (every 10 s)
 *   heat, fans         /sys/class/hwmon/hwmon0 (every fanN with its label), the fans' mode /proc/sensors
 *   graphics           Radeon: GRBM_STATUS through /dev/dri/renderD128, ten looks a second, as radeontop does;
 *                      Intel: the frames of /proc/intelgfx
 *   services           /proc/svc (linux.ko) when it is there
 *   programs, windows  the session manager's list */
#include "tasks.h"

static struct snap S[2];
struct snap *now = &S[0];
static volatile int taken = 1, wake;           /* taken: the UI thread has the last one */
static void (*applied_cb)(void);
static char txt[80 * 1024];
static uint64_t cpu_last[MAXC][2];

long rd_file(const char *path, char *b, size_t cap)
{
    int fd = dv_open(path, DV_O_CLOEXEC, 0);
    size_t n = 0;
    b[0] = 0;
    if (fd < 0) return fd;
    while (n + 1 < cap) {
        long r = dv_read(fd, b + n, cap - 1 - n);
        if (r == -EINTR) continue;
        if (r <= 0) break;
        n += (size_t)r;
        if (!strncmp(path, "/proc/", 6)) break;     /* some are made anew for each read: a second one would add the end of a longer text */
    }
    b[n] = 0;
    dv_close(fd);
    return (long)n;
}

static uint64_t num(char **q) { return (uint64_t)kstrtoull(*q, q, 10); }
static char *word(char **q, char *o, size_t cap)
{
    size_t k = 0;
    while (**q == ' ' || **q == '\t') (*q)++;
    for (; **q && **q != ' ' && **q != '\t' && **q != '\n'; (*q)++) if (k + 1 < cap) o[k++] = **q;
    o[k] = 0;
    return o;
}
static uint32_t per_s(uint64_t a, uint64_t b, uint64_t ms) { return b > a && ms ? (uint32_t)KCLAMP((b - a) * 1000 / ms, 0, 0xFFFFFFFFu) : 0; }

static int cpu_share(uint64_t a, uint64_t b, uint64_t ms, int ncpu)          /* 1/1000 of the whole computer */
{
    uint64_t all = ms * (uint64_t)ncpu;
    return b > a && all ? (int)KMIN(((b - a) * 1000 + all / 2) / all, 1000) : 0;
}

static struct proc *find(struct snap *s, int pid, int from)       /* both lists are in nearly the same order */
{
    for (int i = 0; i < s->n; i++) {
        struct proc *p = &s->p[(i + from) % s->n];
        if (p->pid == pid) return p;
    }
    return 0;
}

/* /proc/PID/stat: the times of all its threads (fields 14 and 15, 1/100 s) and how many threads (field 20) */
static void stat_of(struct proc *p)
{
    char path[40], b[512];
    ksnprintf(path, sizeof path, "/proc/%d/stat", p->pid);
    if (rd_file(path, b, sizeof b) <= 0) return;
    char *q = strrchr(b, ')');
    if (!q) return;
    q++;
    for (int f = 3; f < 14 && *q; f++) { while (*q == ' ') q++; while (*q && *q != ' ') q++; }
    uint64_t ut = num(&q), st = num(&q);
    for (int f = 16; f < 20 && *q; f++) { while (*q == ' ') q++; while (*q && *q != ' ') q++; }
    int th = (int)num(&q);
    p->cpu = (ut + st) * 10;
    if (th > 0) p->threads = th;
}

/* smaps_rollup goes over every page a program has in RAM, with the kernel's lock:  A program with more than this in RAM
 * shows its RSS (its pages are its own, mostly) */
#define BIG_KB (2u << 20)
static void procs(struct snap *s, struct snap *o, uint64_t ms, int slow)
{
    char w[24], path[64];
    s->n = 0;
    if (rd_file("/proc/procs", txt, sizeof txt) <= 0) return;
    for (char *l = txt, *e; l && *l && s->n < MAXP; l = e ? e + 1 : 0) {
        struct proc *p = &s->p[s->n];
        if ((e = strchr(l, '\n'))) *e = 0;
        char *q = l;
        memset(p, 0, sizeof *p);
        p->pid = (int)num(&q);
        p->ppid = (int)num(&q);
        num(&q);
        p->state = word(&q, w, sizeof w)[0];
        p->ring3 = (int)num(&q);
        p->start = num(&q);
        p->cpu = num(&q);
        p->rss = p->mem = (uint32_t)num(&q);
        word(&q, w, sizeof w);
        word(&q, p->name, sizeof p->name);
        if (*q == '\t') strlcpy(p->cmd, q + 1, sizeof p->cmd);
        p->inst = -1;
        p->threads = 1;
        if (p->pid > 0 && p->state != 'Z') s->n++;
    }
    for (int i = 0; i < s->n; i++) {
        struct proc *p = &s->p[i], *was = o->n ? find(o, p->pid, i) : 0;
        if (was && was->start != p->start) was = 0;
        if (p->ring3) stat_of(p);
        if (was) {
            memcpy(p->exe, was->exe, sizeof p->exe);
            memcpy(p->role, was->role, sizeof p->role);
            p->mem = was->mem;
            p->cpu_pm = cpu_share(was->cpu, p->cpu, ms, s->ncpu);
        }
        if (!p->ring3 || (was && !slow && !strcmp(was->name, p->name))) continue;
        ksnprintf(path, sizeof path, "/proc/%d/exe", p->pid);
        long n = dv_syscall(89, (long)path, (long)p->exe, sizeof p->exe - 1, 0, 0, 0);       /* readlink */
        p->exe[n > 0 ? n : 0] = 0;
        ksnprintf(path, sizeof path, "/proc/%d/task/%d/comm", p->pid, p->pid);
        char c[64];
        rd_file(path, c, sizeof c);
        if (strchr(c, '\n')) *strchr(c, '\n') = 0;
        strlcpy(p->role, strncmp(c, p->name, 15) ? c : "", sizeof p->role);
        if (p->rss > BIG_KB) { p->mem = p->rss; continue; }   /* see BIG_KB */
        char sm[768];
        ksnprintf(path, sizeof path, "/proc/%d/smaps_rollup", p->pid);
        rd_file(path, sm, sizeof sm);
        char *a = strstr(sm, "\nPss:"), *b = strstr(sm, "\nSwap:");
        if (a) p->mem = (uint32_t)(kstrtoull(a + 5, 0, 10) + (b ? kstrtoull(b + 6, 0, 10) : 0));
        else p->mem = p->rss;
    }
}

static void cpus(struct snap *s)
{
    s->ncpu = 0;
    rd_file("/proc/stat", txt, 8192);
    uint64_t tb = 0, ta = 0;
    for (char *l = txt; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : 0) {
        if (strncmp(l, "cpu", 3) || l[3] < '0' || l[3] > '9') continue;
        char *q = l + 3;
        int c = (int)num(&q);
        if (c >= MAXC) break;
        uint64_t u = num(&q), n = num(&q), sy = num(&q), id = num(&q), busy = u + n + sy, all = busy + id;
        uint64_t db = busy > cpu_last[c][0] ? busy - cpu_last[c][0] : 0, da = all > cpu_last[c][1] ? all - cpu_last[c][1] : 0;
        s->cpus[c] = !s->first && da ? (int)KCLAMP(db * 1000 / da, 0, 1000) : 0;
        if (!s->first) { tb += db; ta += da; }
        cpu_last[c][0] = busy;
        cpu_last[c][1] = all;
        s->ncpu = c + 1;
    }
    s->cpu_pm = ta ? (int)KCLAMP(tb * 1000 / ta, 0, 1000) : 0;
    if (!s->ncpu) s->ncpu = 1;
}

static uint64_t field(const char *t, const char *key)
{
    const char *p = strstr(t, key);
    return p ? kstrtoull(p + strlen(key), 0, 10) : 0;
}
static void memory(struct snap *s)
{
    rd_file("/proc/meminfo", txt, 4096);
    s->mem_total = field(txt, "MemTotal:");
    s->mem_free = field(txt, "MemAvailable:");
    if (!s->mem_free) s->mem_free = field(txt, "MemFree:");
    s->swap_total = field(txt, "SwapTotal:");
    s->swap_free = field(txt, "SwapFree:");
}

/* /proc/net/dev: "  NAME: RXBYTES RXPACKETS ... TXBYTES ..." (the 1st and the 9th number) */
static void network(struct snap *s, struct snap *o, uint64_t ms)
{
    s->nnic = 0;
    s->rx_bps = s->tx_bps = 0;
    if (rd_file("/proc/net/dev", txt, 8192) <= 0) return;
    for (char *l = txt; l && *l && s->nnic < MAXN; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : 0) {
        char *c = strchr(l, ':'), *e = strchr(l, '\n');
        if (!c || (e && c > e)) continue;
        struct nic *n = &s->nic[s->nnic];
        char *q = l;
        while (*q == ' ') q++;
        size_t k = (size_t)(c - q) < sizeof n->name - 1 ? (size_t)(c - q) : sizeof n->name - 1;
        memcpy(n->name, q, k);
        n->name[k] = 0;
        if (!strcmp(n->name, "lo")) continue;
        q = c + 1;
        n->rx = num(&q);
        for (int f = 0; f < 7; f++) num(&q);
        n->tx = num(&q);
        n->rx_bps = n->tx_bps = 0;
        for (int i = 0; i < o->nnic && !s->first; i++)
            if (!strcmp(o->nic[i].name, n->name)) { n->rx_bps = per_s(o->nic[i].rx, n->rx, ms); n->tx_bps = per_s(o->nic[i].tx, n->tx, ms); }
        s->rx_bps += n->rx_bps;
        s->tx_bps += n->tx_bps;
        s->nnic++;
    }
}

/* the disks: /proc/disks "NAME disk|part MAJOR MINOR REMOVABLE SECTORS READONLY [MOUNTPOINT]", what is mounted of each */
struct kstatfs { long type, bsize; uint64_t blocks, bfree, bavail, files, ffree; long fsid[2]; long namelen, frsize, flags, spare[4]; };
static void disks(struct snap *s)
{
    char nm[16], kind[8], mp[64];
    s->ndisk = 0;
    if (rd_file("/proc/disks", txt, 8192) <= 0) return;
    for (char *l = txt; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : 0) {
        char *q = l;
        word(&q, nm, sizeof nm);
        word(&q, kind, sizeof kind);
        if (strcmp(kind, "disk") && strcmp(kind, "part")) continue;
        num(&q); num(&q);
        int rem = (int)num(&q);
        uint64_t sec = num(&q);
        int ro = (int)num(&q);
        word(&q, mp, sizeof mp);
        if (!strcmp(kind, "disk")) {
            if (s->ndisk >= MAXD || !sec || !strncmp(nm, "ram", 3)) continue;
            struct disk *d = &s->disk[s->ndisk++];
            memset(d, 0, sizeof *d);
            strlcpy(d->name, nm, sizeof d->name);
            d->size_kb = sec / 2;
            d->removable = rem;
            d->readonly = ro;
        }
        struct disk *d = 0;                                /* the partition's disk: the longest name it starts with */
        for (int i = 0; i < s->ndisk; i++)
            if (!strncmp(nm, s->disk[i].name, strlen(s->disk[i].name)) && (!d || strlen(s->disk[i].name) > strlen(d->name))) d = &s->disk[i];
        struct kstatfs f;
        memset(&f, 0, sizeof f);
        if (!d || mp[0] != '/' || dv_syscall(137, (long)mp, (long)&f, 0, 0, 0, 0) < 0 || !f.blocks) continue;
        uint64_t bs = (uint64_t)(f.frsize ? f.frsize : f.bsize);
        d->total_kb += f.blocks * bs / 1024;
        d->used_kb += (f.blocks - f.bfree) * bs / 1024;
        if (!d->mount[0] || !strcmp(mp, "/")) strlcpy(d->mount, mp, sizeof d->mount);
    }
}

static void heat(struct snap *s)
{
    char b[2048], p[48];
    s->temp_mc = rd_file("/sys/class/hwmon/hwmon0/temp1_input", b, sizeof b) > 0 ? (int)kstrtol(b, 0, 10) : -1;
    s->nfan = 0;
    for (int i = 1; i <= 8 && s->nfan < MAXF; i++) {    /* a board's fans need not start at fan1 (the second test PC: fan2,
                                                         * fan4, fan5) */
        ksnprintf(p, sizeof p, "/sys/class/hwmon/hwmon0/fan%d_input", i);
        if (rd_file(p, b, sizeof b) <= 0 || b[0] < '0' || b[0] > '9') continue;   /* none, or no reading now */
        int k = s->nfan++;
        s->fan[k].rpm = (int)kstrtol(b, 0, 10);
        ksnprintf(p, sizeof p, "/sys/class/hwmon/hwmon0/fan%d_label", i);
        if (rd_file(p, b, sizeof b) > 1) { char *e = strchr(b, '\n'); if (e) *e = 0; strlcpy(s->fan[k].name, b, sizeof s->fan[k].name); }
        else ksnprintf(s->fan[k].name, sizeof s->fan[k].name, "Fan %d", i);
    }
    s->fan_rpm = s->nfan ? s->fan[0].rpm : -1;
    s->fan_mode[0] = 0;
    if (rd_file("/proc/sensors", b, sizeof b) <= 0) return;
    char *q = strstr(b, "\n@fan ");
    if (q) { q += 6; word(&q, s->fan_mode, sizeof s->fan_mode); }
    else if (s->nfan && (q = strstr(b, "\nFans: the board's own"))) strlcpy(s->fan_mode, "the board's own", sizeof s->fan_mode);
}

/* ------------------------------------------------------------ the graphics card */
static int gfd = -1, g_look, g_busy, g_kind = -1;
static uint64_t g_flips, g_flips_t;
struct drm_info { uint64_t ret; uint32_t size, query, a, b, c, d; };
static int drm_info(uint32_t query, uint32_t a, uint32_t b, void *out, uint32_t n)
{
    struct drm_info i = { (uint64_t)(uintptr_t)out, n, query, a, b, 0xFFFFFFFFu, 0 };
    memset(out, 0, n);
    return (int)dv_syscall(16, gfd, 0x40206445, (long)&i, 0, 0, 0);        /* DRM_IOCTL_AMDGPU_INFO */
}
static void gpu_look(void)
{
    uint32_t v = 0;
    if (gfd < 0) return;
    if (drm_info(0x15, 0x2004, 1, &v, 4) < 0) { dv_close(gfd); gfd = -1; return; }   /* READ_MMR_REG GRBM_STATUS */
    g_look++;
    g_busy += v >> 31;
}
static int exists(const char *p) { int fd = dv_open(p, DV_O_CLOEXEC, 0); if (fd >= 0) dv_close(fd); return fd >= 0; }

static void gpu(struct snap *s, int slow)
{
    struct gpu *g = &s->gpu;
    memset(g, 0, sizeof *g);
    g->busy_pm = g->temp_c = g->watts = g->fps = -1;
    if (g_kind < 0 || slow) {
        g_kind = exists("/proc/amdgpu") ? G_RADEON : G_NONE;
        if (g_kind == G_NONE && rd_file("/proc/intelgfx", txt, 256) > 0 && strncmp(txt, "no Intel", 8)) g_kind = G_INTEL;
    }
    g->kind = g_kind;
    if (g_kind == G_RADEON) {
        strlcpy(g->name, "Radeon graphics", sizeof g->name);
        if (gfd < 0 && slow) gfd = dv_open("/dev/dri/renderD128", 2 | DV_O_CLOEXEC, 0);
        if (gfd < 0) return;
        if (!g_look) gpu_look();
        if (gfd < 0) return;
        g->busy_pm = g_look ? g_busy * 1000 / g_look : 0;
        g_look = g_busy = 0;
        uint64_t m[12];
        if (drm_info(0x19, 0, 0, m, sizeof m) >= 0) {                       /* MEMORY: VRAM and GTT */
            g->mem_kb = (m[2] + m[10]) >> 10;
            g->mem_total_kb = (m[0] + m[8]) >> 10;
        }
    } else if (g_kind == G_INTEL) {
        strlcpy(g->name, "Intel graphics", sizeof g->name);
        uint64_t t = clock_ms(), f = 0;
        if (rd_file("/proc/intelgfx", txt, 8192) <= 0) return;
        char *q = strstr(txt, "\nflips ");
        if (q) { q += 7; f = num(&q); }
        q = strstr(txt, "frames ");
        if (q && strstr(txt, "\nblitter 1")) { q += 7; f += num(&q); }   /* the blitter's frames, when it draws */
        if (g_flips_t && t > g_flips_t && f >= g_flips) g->fps = (int)((f - g_flips) * 1000 / (t - g_flips_t));
        g_flips = f;
        g_flips_t = t;
    }
}

/* ------------------------------------------------------------ the services (/proc/svc: "NAME PID STATE STARTS") */
static void services(struct snap *s)
{
    s->nsv = 0;
    s->have_svc = rd_file("/proc/svc", txt, 4096) > 0;
    for (char *l = txt; s->have_svc && l && *l && s->nsv < MAXS; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : 0) {
        char *q = l;
        word(&q, s->sv[s->nsv].name, sizeof s->sv[0].name);
        s->sv[s->nsv].pid = (int)num(&q);
        word(&q, s->sv[s->nsv].state, sizeof s->sv[0].state);
        s->sv[s->nsv].starts = (int)num(&q);
        if (s->sv[s->nsv].name[0]) s->nsv++;
    }
}

/* ------------------------------------------------------------ the session manager: its programs and windows */
static void session(struct snap *s)
{
    static const char *const av[1] = { "list" };
    static char o[24 * 1024];
    s->ninst = s->nswin = 0;
    s->session = session_cmd(av, 1, o, sizeof o) == 0;
    if (!s->session) return;
    for (char *l = o; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : 0) {
        char *q, w[64];
        if (!strncmp(l, "window ", 7) && s->nswin < MAXW) {     /* "window KEY APP ghost N" */
            q = l + 7;
            word(&q, w, sizeof w);
            word(&q, s->swin[s->nswin].app, sizeof s->swin[0].app);
            word(&q, w, sizeof w);
            s->swin[s->nswin++].ghost = (int)num(&q);
            continue;
        }
        if (strncmp(l, "running ", 8) || s->ninst >= MAXI) continue;
        struct inst *i = &s->inst[s->ninst];
        q = l + 8;
        word(&q, i->id, sizeof i->id);
        word(&q, w, sizeof w);
        i->pid = (int)num(&q);
        struct proc *p = s->n ? find(s, i->pid, 0) : 0;
        if (p) p->inst = s->ninst++;
    }
}

static void hand_over(void *arg)
{
    now = arg;
    applied_cb();
    taken = 1;
    dv_futex_wake(&taken, 1);
}

static void nap(int ms)                        /* the Radeon is looked at meanwhile */
{
    for (int t = 0; t < ms && !wake; ) {
        int step = gfd >= 0 ? 100 : ms - t;
        dv_futex_wait(&wake, 0, step);
        gpu_look();
        t += step;
    }
    wake = 0;
}

static void sampler(void *arg)
{
    (void)arg;
    uint64_t t_last = 0;
    for (uint64_t k = 0;; k++) {
        while (!taken) dv_futex_wait(&taken, 0, 1000);
        struct snap *s = now == &S[0] ? &S[1] : &S[0], *o = now;
        uint64_t t = clock_ms(), ms = t - t_last;
        t_last = t;
        s->first = !k;
        cpus(s);
        memory(s);
        procs(s, o, k ? ms : 0, k % 5 == 0);
        network(s, o, ms);
        if (k % 10 == 0) disks(s);
        else { memcpy(s->disk, o->disk, sizeof s->disk); s->ndisk = o->ndisk; }
        heat(s);
        gpu(s, k % 10 == 0);
        services(s);
        session(s);
        taken = 0;
        ui_post(hand_over, s);
        uint64_t took = clock_ms() - t;
        nap(k ? (int)(took < TICK_MS - 100 ? TICK_MS - took : 100) : 300);
    }
}

void sample_soon(void) { wake = 1; dv_futex_wake(&wake, 1); }
void sample_start(void (*applied)(void))
{
    applied_cb = applied;
    if (dv_thread_spawn(sampler, 0, 128 * 1024) < 0) klog(KLOG_ERR, "tasks: no thread for the numbers");
}
