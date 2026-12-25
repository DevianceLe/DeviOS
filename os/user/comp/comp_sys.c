/* comp_sys.c -- the kernel calls dv-compositor's files (wm.c,
 * wl_server.c, the toolkit) were written against, over system calls and
 * the kernel's devices.
 *
 *  - The screen: the kernel's back buffer, mmap of /dev/fb (offset 0); a
 *    frame's rectangles go to the screen in one FBIO_PRESENTV (the kernel
 *    copies or flips them with the display driver, its copy engine
 *    included, as it did for its own compositor).  The pointer's shape:
 *    FBIO_CURSOR (the kernel draws and moves it).
 *  - smp_run: the bands of a big frame on helper threads (one per CPU but
 *    ours, at most 3).
 *  - usock_*: the Wayland sockets, real AF_UNIX sockets (nonblocking, fds
 *    with SCM_RIGHTS); a struct pfile is a counted fd.
 *  - memfd_*: a client's shm pool, mapped from its fd (again when it grows).
 *  - sess_*: the kernel's session manager through WMIO_SESS; its calls back
 *    arrive as WME_SESS (comp_sess_event).
 *  - The old kernel desktop's calls (taskbar_*, start_menu_*, the worker
 *    CPU, modules): dv-shell or nothing. */
#include "ui_priv.h"
#include "devshell.h"
#include "devwm.h"
#include "session.h"
#include "wl.h"
#include "input.h"
#include "comp.h"

/* ------------------------------------------------------------------ the screen */
int vga_w, vga_h;
static uint32_t *bb;
static struct fbio_rects pv;
static int batching;
static int cur_shape = -2;

int comp_fb_init(void)
{
    comp_fb_fd = dv_open("/dev/fb", 2 | DV_O_CLOEXEC, 0);
    if (comp_fb_fd < 0) { klog(KLOG_ERR, "comp: no /dev/fb (%d)", comp_fb_fd); return -1; }
    struct fbio_size sz;
    if (dv_syscall(16, comp_fb_fd, FBIO_GETSIZE, (long)&sz, 0, 0, 0) < 0) { klog(KLOG_ERR, "comp: FBIO_GETSIZE failed"); return -1; }
    vga_w = sz.w;
    vga_h = sz.h;
    long r = dv_syscall(16, comp_fb_fd, FBIO_ACQUIRE, 1, 0, 0, 0);
    if (r < 0) { klog(KLOG_ERR, "comp: /dev/fb is taken (%ld)", r); return -1; }
    size_t bytes = ((size_t)sz.stride * (size_t)sz.h * 4 + 4095) & ~(size_t)4095;
    void *p = dv_mmap(0, bytes, DV_PROT_READ | DV_PROT_WRITE, DV_MAP_SHARED, comp_fb_fd, 0);
    if (p == DV_MAP_FAILED || ((long)p < 0 && (long)p > -4096)) { klog(KLOG_ERR, "comp: mmap /dev/fb failed"); return -1; }
    bb = p;
    if (sz.stride != sz.w) klog(KLOG_WARN, "comp: back buffer stride %d for width %d", sz.stride, sz.w);
    return 0;
}

uint32_t *vga_backbuf_rw(void) { return bb; }
const uint32_t *vga_backbuf(void) { return bb; }
int vga_driver_in_module(void) { return 0; }

void comp_present_flush(void)
{
    if (!pv.n) return;
    dv_syscall(16, comp_fb_fd, FBIO_PRESENTV, (long)&pv, 0, 0, 0);
    pv.n = 0;
}

int vga_present_begin(void) { batching = 1; pv.n = 0; return 1; }
void vga_present_end(void) { batching = 0; comp_present_flush(); }

void vga_present_rect(int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0) return;
    if (pv.n == FB_RECTS_MAX) comp_present_flush();
    pv.r[pv.n++] = (struct fbio_rect){ x, y, w, h };
    if (!batching) comp_present_flush();
}

void comp_cursor(int shape)
{
    if (shape == cur_shape) return;
    cur_shape = shape;
    dv_syscall(16, comp_fb_fd, FBIO_CURSOR, shape, 0, 0, 0);
}

/* ------------------------------------------------------------------ input state */
static uint16_t mods;
void comp_input_key_mods(uint16_t m) { mods = m; }
uint16_t input_mods(void) { return mods; }

/* ------------------------------------------------------------------ smp_run: helper threads */
#define BAND_MAX 4
static int nband = 1;
static void (*band_fn)(int, int, void *);
static void *band_arg;
static volatile int band_go[BAND_MAX], band_done;

static void band_thread(void *a)
{
    int i = (int)(uintptr_t)a;
    for (;;) {
        while (!__atomic_load_n(&band_go[i], __ATOMIC_ACQUIRE)) dv_futex_wait(&band_go[i], 0, -1);
        __atomic_store_n(&band_go[i], 0, __ATOMIC_RELAXED);
        band_fn(i, nband, band_arg);
        if (__atomic_add_fetch(&band_done, 1, __ATOMIC_ACQ_REL) == nband - 1) dv_futex_wake(&band_done, 1);
    }
}

void comp_band_init(void)
{
    int n = dv_ncpus();
    int want = (int)kcmdline_int("comp.bands", n > 1 ? (n - 1 < BAND_MAX - 1 ? n - 1 : BAND_MAX - 1) + 1 : 1);
    if (want > BAND_MAX) want = BAND_MAX;
    nband = 1;
    for (int i = 1; i < want; i++) {
        if (dv_thread_spawn(band_thread, (void *)(uintptr_t)i, 256 * 1024) < 0) break;
        nband = i + 1;
    }
    klog(KLOG_INFO, "comp: %d compose band%s (%d cpus)", nband, nband == 1 ? "" : "s", n);
}

void smp_run(void (*fn)(int part, int parts, void *arg), void *arg)
{
    if (nband <= 1) { fn(0, 1, arg); return; }
    band_fn = fn;
    band_arg = arg;
    __atomic_store_n(&band_done, 0, __ATOMIC_RELEASE);
    for (int i = 1; i < nband; i++) { __atomic_store_n(&band_go[i], 1, __ATOMIC_RELEASE); dv_futex_wake(&band_go[i], 1); }
    fn(0, nband, arg);
    for (;;) {
        int d = __atomic_load_n(&band_done, __ATOMIC_ACQUIRE);
        if (d >= nband - 1) break;
        dv_futex_wait(&band_done, d, 100);
    }
}

/* ------------------------------------------------------------------ the old kernel desktop's calls */
int install_active(void) { return 0; }
void wm_worker_wait(void) { }
int wm_worker_busy(void) { return 0; }
int wm_worker_post(void) { return 0; }
int wm_worker_running(void) { return 0; }
int wm_worker_self(void) { return 0; }
int wm_worker_pct(uint64_t el) { (void)el; return 0; }
void taskbar_update(void) { comp_wins_dirty(); }
void taskbar_tick(void) { }
int taskbar_mouse(const struct input_event *ev, int x, int y) { (void)ev; return devshell_mouse(ev, x, y); }
void taskbar_button_rect(struct ui_window *w, struct ui_rect *r) { devshell_button_rect(w, r); }
int taskbar_hit(int x, int y) { return devshell_hit(x, y); }
void start_menu_toggle(void) { devshell_start(1); }
int start_menu_open(void) { return devshell_start_open(); }
void start_menu_close(void) { devshell_start(0); }
int start_menu_key(const struct input_key *k) { return devshell_key(k); }
int start_menu_mouse(const struct input_event *ev, int x, int y) { (void)ev; (void)x; (void)y; return 0; }
struct ui_layer *taskbar_layer;
int update_toast_click(struct ui_layer *l, int x, int y) { (void)l; (void)x; (void)y; return 0; }
struct module;
long mod_call(struct module *m, const void *fn, long a, long b, long c, long d)
{
    (void)m; (void)fn; (void)a; (void)b; (void)c; (void)d;
    return 0;
}
int mod_on_gone(void (*fn)(struct module *m, int handover)) { (void)fn; return 0; }

/* ------------------------------------------------------------------ toolkit hooks (UI_BACKEND_WAYLAND) */
static void wr32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

int ui_backend_launch(const char *id, const char *arg)
{
    uint8_t b[308];
    memset(b, 0, sizeof b);
    if (!id || !*id) {                               /* a path or URL: the kernel picks the app */
        if (!arg) return -EINVAL;
        uint8_t o[516];
        memset(o, 0, sizeof o);
        wr32(o, strstr(arg, "://") ? 1 : 2);
        strlcpy((char *)o + 4, arg, 512);
        comp_send(WMQ_OPEN, o, sizeof o);
        return 0;
    }
    strlcpy((char *)b, id, 48);
    if (arg) { strlcpy((char *)b + 48, arg, 256); wr32(b + 304, 1); }
    comp_send(WMQ_LAUNCH, b, sizeof b);
    return 0;
}

void ui_notify(const char *title, const char *body, int icon)
{
    uint8_t b[228];
    memset(b, 0, sizeof b);
    strlcpy((char *)b, title ? title : "", 64);
    strlcpy((char *)b + 64, body ? body : "", 160);
    wr32(b + 224, (uint32_t)(icon > 0 && icon < UI_ICON_DYN ? icon : UI_ICON_INFO));
    comp_send(WMQ_NOTIFY, b, sizeof b);
}
void ui_toast_tick(void) { }

void comp_theme_request(const struct ui_theme *t) { comp_send(WMQ_THEME, t, sizeof *t); }

/* ------------------------------------------------------------------ pfile: a counted fd */
struct memfd { void *map; size_t len; int fd; };
struct pfile { int fd; int refs; struct memfd m; int has_m; };

static struct pfile *pf_new(int fd)
{
    struct pfile *f = kzalloc(sizeof *f);
    if (!f) { dv_close(fd); return 0; }
    f->fd = fd;
    f->refs = 1;
    return f;
}

void proc_pfile_get(struct pfile *f) { if (f) f->refs++; }
void proc_pfile_put(struct pfile *f)
{
    if (!f || --f->refs > 0) return;
    if (f->has_m && f->m.map) dv_munmap(f->m.map, f->m.len);
    dv_close(f->fd);
    kmfree(f);
}

/* ------------------------------------------------------------------ memfd */
struct lstat_ { uint64_t dev, ino, nlink; uint32_t mode, uid, gid, pad; uint64_t rdev; int64_t size, blksize, blocks; uint64_t t[6]; long r[3]; };
static int64_t fd_size(int fd)
{
    struct lstat_ st;
    memset(&st, 0, sizeof st);
    long r = dv_syscall(5, fd, (long)&st, 0, 0, 0, 0);    /* fstat */
    return r < 0 ? r : st.size;
}

static int m_map(struct memfd *m, uint64_t need)
{
    int64_t sz = fd_size(m->fd);
    if (sz <= 0 || (uint64_t)sz < need) return -EINVAL;
    size_t len = ((size_t)sz + 4095) & ~(size_t)4095;
    if (m->map && len == m->len) return 0;
    void *p = dv_mmap(0, len, DV_PROT_READ, DV_MAP_SHARED, m->fd, 0);
    if (p == DV_MAP_FAILED || ((long)p < 0 && (long)p > -4096)) return -ENOMEM;
    if (m->map) dv_munmap(m->map, m->len);
    m->map = p;
    m->len = len;
    return 0;
}

struct memfd *memfd_of(struct pfile *f)
{
    if (!f) return 0;
    if (!f->has_m) {
        f->m.fd = f->fd;
        if (m_map(&f->m, 1)) return 0;
        f->has_m = 1;
    }
    return &f->m;
}

/* a dma-buf's first need bytes (fstat says 0 for it; the driver refuses a mapping past its end) */
struct memfd *memfd_of_dmabuf(struct pfile *f, uint64_t need)
{
    if (!f || f->has_m || !need) return 0;
    size_t len = ((size_t)need + 4095) & ~(size_t)4095;
    void *p = dv_mmap(0, len, DV_PROT_READ, DV_MAP_SHARED, f->fd, 0);
    if (p == DV_MAP_FAILED || ((long)p < 0 && (long)p > -4096)) return 0;
    f->m.fd = f->fd;
    f->m.map = p;
    f->m.len = len;
    f->has_m = 1;
    return &f->m;
}

int pfile_fd(const struct pfile *f) { return f->fd; }      /* wl_dmabuf.c polls a dma-buf */

uint64_t memfd_size(struct memfd *m)
{
    int64_t sz = fd_size(m->fd);
    return sz > 0 ? (uint64_t)sz : 0;
}

/* an ordinary client's pictures are read where they lie, and it can make their memory shorter while we read.
 * That read (a bus error) then finds zeros and we go on; every other fault ends this program as before. */
static volatile uint64_t rd_lo, rd_hi;                        /* what memfd_ptr gave out last; only the main thread reads there */
__asm__(".globl comp_restorer\ncomp_restorer:\n\tmovl $15, %eax\n\tsyscall\n");
void comp_restorer(void);
static void bus_action(uint64_t handler)
{
    uint64_t sa[4] = { handler, 0x04000004u, (uint64_t)(uintptr_t)comp_restorer, 0 };   /* SA_RESTORER | SA_SIGINFO */
    dv_syscall(13, 7, (long)sa, 0, 8, 0, 0);                  /* rt_sigaction(SIGBUS) */
}
static void on_bus(int sig, const uint64_t *info, void *uc)
{
    (void)sig; (void)uc;
    uint64_t at = info[2], lo = rd_lo, hi = rd_hi;            /* si_addr */
    if (at >= lo && at < hi && dv_syscall(9, (long)lo, (long)(hi - lo), DV_PROT_READ, 0x32, -1, 0) == (long)lo) return;   /* PRIVATE FIXED ANONYMOUS */
    bus_action(0);
}

const void *memfd_ptr(struct memfd *m, uint64_t off, uint64_t n)
{
    if (off + n > m->len && m_map(m, off + n)) return 0;     /* the pool grew: map it again */
    if (off + n > m->len) return 0;
    rd_lo = (uint64_t)(uintptr_t)m->map;
    rd_hi = rd_lo + m->len;
    return (const uint8_t *)m->map + off;
}

int memfd_read(struct memfd *m, uint64_t off, void *dst, uint64_t n)
{
    const void *p = memfd_ptr(m, off, n);
    if (!p) return -EFAULT;
    memcpy(dst, p, (size_t)n);
    return 0;
}

/* for a fenced client's pictures: a memfd and nothing else (a file could make us wait for the drive), read by
 * calls and never mapped: its owner can make it shorter at any time, and a mapping read past its end would end this program */
struct memfd *memfd_unmapped(struct pfile *f)
{
    if (!f || dv_fcntl(f->fd, 1034, 0) < 0) return 0;    /* F_GET_SEALS: only a memfd has an answer */
    f->m.fd = f->fd;
    return &f->m;
}
/* rows of len bytes, step bytes from one to the next in the memfd (step >= len) and dstep in dst; what is not there is zeros.
 * Many rows in one call: a call costs some 50 us whatever it brings, and with one for each row a picture of 1600x900 took 50 ms */
void memfd_rows(struct memfd *m, uint64_t off, uint64_t step, void *dst, uint64_t dstep, uint64_t len, int rows)
{
    static struct { void *p; uint64_t n; } v[512];
    static uint8_t skip[32768];                           /* what lies between two rows goes here */
    uint8_t *d = dst;
    uint64_t gap = step - len, last = len;
    if (rows <= 0 || !len) return;
    if (!gap && dstep == len) {                           /* nothing between them, here nor there: pieces of 64 KB, the most the kernel gives at once */
        uint64_t all = len * (uint64_t)rows;
        step = dstep = len = 65536;
        rows = (int)((all + 65535) / 65536);
        last = all - (uint64_t)(rows - 1) * 65536;
    }
    for (int y = 0; y < rows; ) {
        int n = 0, y0 = y;
        uint64_t want = 0;
        do {
            v[n].p = d + (uint64_t)y * dstep;
            v[n].n = y == rows - 1 ? last : len;
            want += v[n++].n;
            y++;
            if (!gap || y == rows) continue;
            if (gap > sizeof skip || n == 511) break;
            v[n].p = skip;
            v[n++].n = gap;
            want += gap;
        } while (y < rows && n < 512);
        long r = dv_syscall(295, m->fd, (long)v, n, (long)(off + (uint64_t)y0 * step), 0, 0);   /* preadv */
        if (r == (long)want) continue;
        for (int k = y0 + (r > 0 ? (int)((uint64_t)r / step) : 0); k < y; k++) memset(d + (uint64_t)k * dstep, 0, k == rows - 1 ? last : len);
    }
}

struct pfile *memfd_kernel(const char *name, const void *data, size_t n)
{
    int fd = dv_shm_create(name, n);
    if (fd < 0) return 0;
    const uint8_t *p = data;
    size_t k = 0;
    while (k < n) {
        long r = dv_syscall(18, fd, (long)(p + k), (long)(n - k), (long)k, 0, 0);   /* pwrite64 */
        if (r <= 0) break;
        k += (size_t)r;
    }
    return pf_new(fd);
}

/* ------------------------------------------------------------------ usock: the Wayland sockets */
struct usock { int fd; int listening; int who; };         /* who: the process that wrote what was read last */

int usock_fd(struct usock *s) { return s ? s->fd : -1; }
int usock_writer(struct usock *s) { return s->who; }

struct usock *usock_listen_unix(const char *path, int backlog, int *err)
{
    int fd = dv_socket(DV_AF_UNIX, DV_SOCK_STREAM | DV_SOCK_NONBLOCK | DV_SOCK_CLOEXEC, 0);
    if (fd < 0) { *err = fd; return 0; }
    struct dv_sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.family = DV_AF_UNIX;
    strlcpy(a.path, path, sizeof a.path);
    dv_unlink(path);                                  /* a stale name */
    long r = dv_syscall(49, fd, (long)&a, (long)(2 + strlen(path) + 1), 0, 0, 0);
    if (r >= 0) r = dv_syscall(50, fd, backlog, 0, 0, 0, 0);
    if (r < 0) { dv_close(fd); *err = (int)r; return 0; }
    int on = 1;                                       /* SO_PASSCRED, for every connection made here: what is read says who wrote it */
    dv_syscall(54, fd, 1, 16, (long)&on, sizeof on, 0);
    struct usock *s = kzalloc(sizeof *s);
    if (!s) { dv_close(fd); *err = -ENOMEM; return 0; }
    s->fd = fd;
    s->listening = 1;
    return s;
}

struct usock *usock_accept(struct usock *l)
{
    int fd = (int)dv_syscall(288, l->fd, 0, 0, DV_SOCK_NONBLOCK | DV_SOCK_CLOEXEC, 0, 0);
    if (fd < 0) return 0;
    struct usock *s = kzalloc(sizeof *s);
    if (!s) { dv_close(fd); return 0; }
    s->fd = fd;
    return s;
}

long usock_recv(struct usock *s, void *buf, size_t n, struct pfile **fds, int *nfds, int max)
{
    struct dv_iovec iov = { buf, n };
    uint64_t cbuf[(2 * sizeof(struct dv_cmsghdr) + 16 + 4 * 32 + 7) / 8 + 1];       /* the writer, the files */
    struct dv_msghdr m;
    memset(&m, 0, sizeof m);
    m.iov = &iov;
    m.iovlen = 1;
    m.control = cbuf;
    m.controllen = sizeof cbuf;
    *nfds = 0;
    s->who = 0;
    long r = dv_recvmsg(s->fd, &m, DV_MSG_DONTWAIT | DV_MSG_CMSG_CLOEXEC);
    if (r < 0) return r == -11 ? -EAGAIN : r;
    if (m.controllen >= sizeof(struct dv_cmsghdr)) {
        const uint8_t *cp = (const uint8_t *)cbuf, *end = cp + m.controllen;
        while (cp + sizeof(struct dv_cmsghdr) <= end) {
            const struct dv_cmsghdr *h = (const void *)cp;
            if (h->len < sizeof *h || cp + h->len > end) break;
            if (h->level == DV_SOL_SOCKET && h->type == 2 && h->len >= sizeof *h + 4) s->who = *(const int *)(cp + sizeof *h);   /* SCM_CREDENTIALS */
            if (h->level == DV_SOL_SOCKET && h->type == DV_SCM_RIGHTS) {
                const int *fp = (const int *)(cp + sizeof *h);
                int k = (int)((h->len - sizeof *h) / 4);
                for (int i = 0; i < k; i++) {
                    if (*nfds < max) { struct pfile *f = pf_new(fp[i]); if (f) fds[(*nfds)++] = f; }
                    else dv_close(fp[i]);
                }
            }
            cp += (h->len + 7) & ~(size_t)7;
        }
    }
    return r;
}

long usock_send(struct usock *s, const void *buf, size_t n, struct pfile **fds, int nfds)
{
    struct dv_iovec iov = { (void *)buf, n };
    uint64_t cbuf[(sizeof(struct dv_cmsghdr) + 4 * 32 + 7) / 8 + 1];
    struct dv_msghdr m;
    memset(&m, 0, sizeof m);
    m.iov = &iov;
    m.iovlen = 1;
    if (nfds > 0) {
        if (nfds > 32) nfds = 32;
        struct dv_cmsghdr *h = (void *)cbuf;
        h->len = sizeof *h + 4 * (size_t)nfds;
        h->level = DV_SOL_SOCKET;
        h->type = DV_SCM_RIGHTS;
        int *fp = (int *)((uint8_t *)cbuf + sizeof *h);
        for (int i = 0; i < nfds; i++) fp[i] = fds[i]->fd;
        m.control = cbuf;
        m.controllen = (h->len + 7) & ~(size_t)7;
    }
    long r = dv_sendmsg(s->fd, &m, DV_MSG_DONTWAIT | DV_MSG_NOSIGNAL);
    if (r == -11) return -EAGAIN;
    return r < 0 ? -EPIPE : r;
}

int usock_room(struct usock *s) { (void)s; return 1 << 20; }   /* the socket says how much it took */
int usock_poll(struct usock *s) { (void)s; return 0; }
int usock_peer_pid(struct usock *s)
{
    struct { int pid, uid, gid; } cr = { 0, 0, 0 };
    uint32_t len = sizeof cr;
    if (dv_syscall(55, s->fd, 1, 17, (long)&cr, (long)&len, 0) < 0) return 0;   /* SO_PEERCRED */
    return cr.pid;
}
void usock_close(struct usock *s)
{
    if (!s) return;
    dv_close(s->fd);
    kmfree(s);
}

/* ------------------------------------------------------------------ the session (kernel/session.c through /dev/wm) */
#define CL_MAX 32
static struct { int used; uint32_t idx; const struct sess_client_ops *ops; void *ctx; } cls[CL_MAX];

static long sess_io(struct wmio_sess *q) { return dv_syscall(16, comp_wm_fd, WMIO_SESS, (long)q, 0, 0, 0); }
static int cl_of(struct sess_client *c) { return (int)(uintptr_t)c - 1; }

struct sess_client *sess_identify(int pid, const char *app_id, const struct sess_client_ops *ops, void *ctx)
{
    struct wmio_sess q;
    memset(&q, 0, sizeof q);
    q.op = WMI_IDENTIFY;
    q.a = pid;
    strlcpy(q.s, app_id ? app_id : "", sizeof q.s);
    long r = sess_io(&q);
    if (r < 0 || r >= CL_MAX) return 0;
    cls[r].used = 1;
    cls[r].idx = (uint32_t)r;
    cls[r].ops = ops;
    cls[r].ctx = ctx;
    return (struct sess_client *)(uintptr_t)(r + 1);
}

static long simple(struct sess_client *c, uint32_t op, uint32_t top, int a, const char *s, const char *t, const char *u)
{
    struct wmio_sess q;
    memset(&q, 0, sizeof q);
    q.op = op;
    q.client = (uint32_t)cl_of(c);
    q.top = top;
    q.a = a;
    if (s) strlcpy(q.s, s, sizeof q.s);
    if (t) strlcpy(q.t, t, sizeof q.t);
    if (u) strlcpy(q.u, u, sizeof q.u);
    return sess_io(&q);
}

void sess_client_gone(struct sess_client *c)
{
    int i = cl_of(c);
    simple(c, WMI_CLGONE, 0, 0, 0, 0, 0);
    if (i >= 0 && i < CL_MAX) cls[i].used = 0;
}

int sess_toplevel(struct sess_client *c, uint32_t toplevel, const char *key, ui_window **win, int *cw, int *ch)
{
    struct wmio_sess q;
    memset(&q, 0, sizeof q);
    q.op = WMI_TOPLEVEL;
    q.client = (uint32_t)cl_of(c);
    q.top = toplevel;
    if (key) strlcpy(q.s, key, sizeof q.s);
    long r = sess_io(&q);
    *win = 0;
    if (r == 1 && q.a) {
        *win = comp_int_handle((uint32_t)q.a);     /* the ghost: ours, or one the kernel opened */
        *cw = q.b;
        *ch = q.c;
        if (!*win) r = 0;
    }
    return (int)r;
}

void sess_toplevel_mapped(struct sess_client *c, uint32_t toplevel, ui_window *win)
{
    simple(c, WMI_MAPPED, toplevel, (int)(uint32_t)(uintptr_t)win, 0, 0, 0);
    comp_wins_dirty();
}

int sess_toplevel_shown(struct sess_client *c, uint32_t toplevel, ui_handler on_event, void *user)
{
    (void)on_event; (void)user;                    /* the caller claims the ghost when this says 1 */
    return (int)simple(c, WMI_SHOWN, toplevel, 0, 0, 0, 0);
}

void sess_toplevel_gone(struct sess_client *c, uint32_t toplevel) { simple(c, WMI_GONE, toplevel, 0, 0, 0, 0); }
void sess_ready(struct sess_client *c, uint32_t serial) { simple(c, WMI_READY, 0, (int)serial, 0, 0, 0); }

void sess_keep_fd(struct sess_client *c, const char *name, void *ref)
{
    struct pfile *f = ref;
    simple(c, WMI_KEEP_FD, 0, f ? f->fd : -1, name, 0, 0);     /* the kernel takes its own reference */
    if (f) proc_pfile_put(f);
}

void sess_notify(struct sess_client *c, const char *title, const char *body, const char *icon)
{
    simple(c, WMI_NOTIFY, 0, 0, title, body, icon);
}

void sess_widget(struct sess_client *c, const char *icon, const char *label) { simple(c, WMI_WIDGET, 0, 0, icon, label, 0); }

/* WME_SESS: u32 client, op, top, i32 a, b, char s[256] */
void comp_sess_event(const uint8_t *p, uint32_t len)
{
    if (len < 20 + 256) return;
    uint32_t i = rd32(p), op = rd32(p + 4), top = rd32(p + 8);
    int a = (int)rd32(p + 12), b = (int)rd32(p + 16);
    char s[256];
    memcpy(s, p + 20, sizeof s);
    s[255] = 0;
    if (i >= CL_MAX || !cls[i].used) {
        if (op == WMS_KEPT_FD && a >= 0) dv_close(a);
        return;
    }
    const struct sess_client_ops *o = cls[i].ops;
    void *ctx = cls[i].ctx;
    switch (op) {
    case WMS_PREPARE: o->prepare(ctx, (uint32_t)a, s); break;
    case WMS_OPEN: o->open(ctx, s); break;
    case WMS_KEPT_FD: o->kept_fd(ctx, s, a >= 0 ? pf_new(a) : 0); break;
    case WMS_ASSIGN: o->assign_key(ctx, top, s, a); break;
    case WMS_CONFIGURE: o->configure(ctx, top, a, b); break;
    case WMS_CLOSE: o->close(ctx, top); break;
    }
}

void comp_sys_init(void) { bus_action((uint64_t)(uintptr_t)on_bus); }
