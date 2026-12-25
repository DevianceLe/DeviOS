/* wldemo.c -- a Wayland demo client written by hand for DeviOS.
 *
 * What it is
 *   /usr/bin/wldemo in the OS: one xdg_toplevel window ("Wayland demo", app_id
 *   "wldemo", 480x320, min 160x120) showing an animated gradient, a ring at
 *   the pointer, an "fps N" overlay, and a right-click popup menu (Palette /
 *   Speed / Quit), all drawn with integer maths and its own 5x7 bitmap font.
 *   No libwayland, no wayland-scanner, no libc: the wire protocol, the opcode
 *   and signature tables and the raw Linux system calls are all in this file.
 *   It links only with compiler/runtime.c built -DRT_ABI_LINUX (_start, main's
 *   arguments, rt_write, rt_exit, mem*), so it is a static ELF64 at 0x400000
 *   on Linux system calls and the same binary also runs on the PC's Linux.
 *   Written in the OS compiler's dialect (docs/c-dialect.md):
 *   no floating point, no VLAs, asm constraints a/b only.
 *
 * Build on the PC
 *   apps/wldemo/build-pc.sh [OUTDIR]
 *   builds OUTDIR/wldemo.hostcc with compiler/hostcc (the OS compiler) and
 *   OUTDIR/wldemo.gcc with gcc, both with the Makefile's PCFLAGS -DRT_ABI_LINUX.
 *
 * Build in the OS (its own cc and ld; PCFLAGS as in the Makefile)
 *   cc $(PCFLAGS) -DRT_ABI_LINUX -c compiler/runtime.c -o runtime.o
 *   cc $(PCFLAGS) -DRT_ABI_LINUX -c apps/wldemo/wldemo.c -o wldemo.o
 *   ld -static -e _start wldemo.o runtime.o -o wldemo
 *
 * Run
 *   wldemo [-t SECONDS]        -t: exit 0 after that many seconds
 *   Socket: $XDG_RUNTIME_DIR/$WAYLAND_DISPLAY (WAYLAND_DISPLAY defaults to
 *   wayland-0; an absolute WAYLAND_DISPLAY is used as is).  Without
 *   XDG_RUNTIME_DIR it tries /run/user/1000/, then /run/user/0/.
 *   Mouse: left click = next palette; right click = popup menu at the pointer.
 *   Keys (evdev codes): Esc or q quit (Esc closes an open menu first), space
 *   pauses, m opens the menu at the window centre; in the menu Up/Down/Enter.
 *
 * stdout, one line each (the test harness greps these):
 *   wldemo: connected <path>        wldemo: globals ok
 *   wldemo: configure WxH           wldemo: first frame
 *   wldemo: fps N (every second)    wldemo: pointer enter
 *   wldemo: button N (press, evdev) wldemo: key N (press, evdev)
 *   wldemo: popup open              wldemo: popup item N (0 Palette, 1 Speed, 2 Quit)
 *   wldemo: popup done (closed, by popup_done or by us)
 *   wldemo: exit N
 * plus informational lines (bind, seat, output, keymap, decoration, ...) and
 * "wldemo: error: ..." before every exit 1.
 *
 * Globals: wl_compositor (bound at v4 for damage_buffer; less works with
 * damage), wl_shm v1, xdg_wm_base up to v6 are required; wl_seat up to v5,
 * zxdg_decoration_manager_v1 v1 and wl_output up to v4 are optional. */

typedef unsigned int u32;
typedef unsigned long u64;

/* compiler/runtime.c (the compiler/rt.h calls this file uses) */
int   main(int argc, char **argv);
long  rt_write(int fd, const void *buf, unsigned long n);
void  rt_exit(int code);
unsigned long rt_strlen(const char *s);
void *rt_memcpy(void *d, const void *s, unsigned long n);
void *rt_memset(void *d, int c, unsigned long n);
int   rt_memcmp(const void *a, const void *b, unsigned long n);
void *memmove(void *d, const void *s, unsigned long n);

/* ------------------------------------------------------------------ */
/* Linux x86-64 system calls */
#define NR_CLOSE           3
#define NR_POLL            7
#define NR_MMAP            9
#define NR_MUNMAP         11
#define NR_SOCKET         41
#define NR_CONNECT        42
#define NR_SENDMSG        46
#define NR_RECVMSG        47
#define NR_FTRUNCATE      77
#define NR_CLOCK_GETTIME 228
#define NR_MEMFD_CREATE  319

#define E_INTR    4
#define E_AGAIN  11
#define E_INVAL  22
#define E_PIPE   32
#define E_CONNRESET 104

#define AF_UNIX          1
#define SOCK_STREAM      1
#define SOCK_CLOEXEC     0x80000
#define SOL_SOCKET       1
#define SCM_RIGHTS       1
#define MSG_CTRUNC       0x8
#define MSG_DONTWAIT     0x40
#define MSG_NOSIGNAL     0x4000
#define MSG_CMSG_CLOEXEC 0x40000000
#define POLLIN           0x1
#define POLLOUT          0x4
#define POLLERR          0x8
#define POLLHUP          0x10
#define POLLNVAL         0x20
#define PROT_RW          3
#define MAP_SHARED       1
#define MFD_CLOEXEC      1
#define CLOCK_MONOTONIC  1

struct iovec_    { void *base; u64 len; };
struct msghdr_   { void *name; u32 namelen, pad0; struct iovec_ *iov; u64 iovlen;
                   void *control; u64 controllen; int flags, pad1; };
struct pollfd_   { int fd; short events, revents; };
struct timespec_ { long sec, nsec; };
struct sockaddr_un_ { unsigned short family; char path[108]; };

/* Six arguments through an array in rbx: the dialect has no constraints for
 * r10/r8/r9, so the template loads every argument register itself. */
static long sys6(long nr, const long *a)
{
    long ret = nr;
    __asm__ volatile ("movq (%%rbx), %%rdi\n\t"
                      "movq 8(%%rbx), %%rsi\n\t"
                      "movq 16(%%rbx), %%rdx\n\t"
                      "movq 24(%%rbx), %%r10\n\t"
                      "movq 32(%%rbx), %%r8\n\t"
                      "movq 40(%%rbx), %%r9\n\t"
                      "syscall"
                      : "+a"(ret)
                      : "b"(a)
                      : "rdi", "rsi", "rdx", "rcx", "r11", "r10", "r8", "r9", "memory", "cc");
    return ret;
}

static long sc(long nr, long a0, long a1, long a2, long a3, long a4, long a5)
{
    long a[6];
    a[0] = a0; a[1] = a1; a[2] = a2; a[3] = a3; a[4] = a4; a[5] = a5;
    return sys6(nr, a);
}

static void close_fd(int fd) { if (fd >= 0) sc(NR_CLOSE, fd, 0, 0, 0, 0, 0); }

static long now_ms(void)
{
    struct timespec_ t;
    t.sec = 0;
    t.nsec = 0;
    sc(NR_CLOCK_GETTIME, CLOCK_MONOTONIC, (long)&t, 0, 0, 0, 0);
    return t.sec * 1000 + t.nsec / 1000000;
}

/* ------------------------------------------------------------------ */
/* output: whole lines, one write each */
static char lb[512];
static int lbn;

static void L(const char *s) { while (*s && lbn < 500) lb[lbn++] = *s++; }

static void Ln(long v)
{
    char t[24];
    int i = 23;
    unsigned long u = v < 0 ? 0ul - (unsigned long)v : (unsigned long)v;
    t[i] = 0;
    do { t[--i] = (char)('0' + u % 10); u /= 10; } while (u && i > 1);
    if (v < 0) t[--i] = '-';
    L(t + i);
}

static void Lend(void)
{
    lb[lbn++] = '\n';
    rt_write(1, lb, (unsigned long)lbn);
    lbn = 0;
}

static void say(const char *s) { L(s); Lend(); }

static int streq(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static void quit(int code);
static void fatal(const char *what, long v);

/* ------------------------------------------------------------------ */
/* the protocol tables.  Request opcodes: */
#define WL_DISPLAY_SYNC                0
#define WL_DISPLAY_GET_REGISTRY        1
#define WL_REGISTRY_BIND               0
#define WL_COMPOSITOR_CREATE_SURFACE   0
#define WL_SHM_CREATE_POOL             0
#define WL_SHM_POOL_CREATE_BUFFER      0
#define WL_SHM_POOL_DESTROY            1
#define WL_BUFFER_DESTROY              0
#define WL_SURFACE_DESTROY             0
#define WL_SURFACE_ATTACH              1
#define WL_SURFACE_DAMAGE              2
#define WL_SURFACE_FRAME               3
#define WL_SURFACE_COMMIT              6
#define WL_SURFACE_DAMAGE_BUFFER       9   /* since 4 */
#define WL_SEAT_GET_POINTER            0
#define WL_SEAT_GET_KEYBOARD           1
#define WL_POINTER_SET_CURSOR          0
#define WL_POINTER_RELEASE             1   /* since 3 */
#define WL_KEYBOARD_RELEASE            0   /* since 3 */
#define WL_OUTPUT_RELEASE              0   /* since 3 */
#define XDG_WM_BASE_CREATE_POSITIONER  1
#define XDG_WM_BASE_GET_XDG_SURFACE    2
#define XDG_WM_BASE_PONG               3
#define XDG_POSITIONER_DESTROY         0
#define XDG_POSITIONER_SET_SIZE        1
#define XDG_POSITIONER_SET_ANCHOR_RECT 2
#define XDG_POSITIONER_SET_ANCHOR      3
#define XDG_POSITIONER_SET_GRAVITY     4
#define XDG_POSITIONER_SET_CONSTRAINT_ADJUSTMENT 5
#define XDG_SURFACE_DESTROY            0
#define XDG_SURFACE_GET_TOPLEVEL       1
#define XDG_SURFACE_GET_POPUP          2
#define XDG_SURFACE_ACK_CONFIGURE      4
#define XDG_TOPLEVEL_SET_TITLE         2
#define XDG_TOPLEVEL_SET_APP_ID        3
#define XDG_TOPLEVEL_SET_MIN_SIZE      8
#define XDG_POPUP_DESTROY              0
#define XDG_POPUP_GRAB                 1
#define ZXDG_DECO_MGR_GET_TOPLEVEL_DECORATION 1
#define ZXDG_DECO_SET_MODE             1

#define SHM_FORMAT_XRGB8888 1
#define POS_ANCHOR_TOP_LEFT 5
#define POS_GRAVITY_BOTTOM_RIGHT 8
#define POS_ADJUST_SLIDE_FLIP 15            /* slide_x | slide_y | flip_x | flip_y */
#define DECO_MODE_SERVER_SIDE 2

/* object types; events are checked against their signatures before they are
 * handled: u uint, i int, f fixed, o object, s string, a array, h fd (no
 * bytes: it comes in SCM_RIGHTS) */
enum {
    T_NONE, T_DISPLAY, T_REGISTRY, T_SYNC_CB, T_FRAME_CB, T_COMPOSITOR, T_SHM, T_SHM_POOL,
    T_BUFFER, T_SURFACE, T_SEAT, T_POINTER, T_KEYBOARD, T_OUTPUT, T_WM_BASE, T_POSITIONER,
    T_XDG_SURFACE, T_TOPLEVEL, T_POPUP, T_DECO_MGR, T_DECO, T_SESSION, T_COUNT
};

static const char *const sig_display[]  = { "ous", "u" };            /* error, delete_id */
static const char *const sig_registry[] = { "usu", "u" };            /* global, global_remove */
static const char *const sig_callback[] = { "u" };                   /* done */
static const char *const sig_shm[]      = { "u" };                   /* format */
static const char *const sig_buffer[]   = { "" };                    /* release */
static const char *const sig_surface[]  = { "o", "o", "i", "u" };    /* enter, leave, preferred_buffer_scale/transform */
static const char *const sig_seat[]     = { "u", "s" };              /* capabilities, name */
static const char *const sig_pointer[]  = { "uoff", "uo", "uff", "uuuu", "uuf", "", "u", "uu", "ui",
                                           "ui", "uu", "ff" };      /* enter leave motion button axis frame ... */
static const char *const sig_keyboard[] = { "uhu", "uoa", "uo", "uuuu", "uuuuu", "ii" }; /* keymap enter leave key modifiers repeat_info */
static const char *const sig_output[]   = { "iiiiissi", "uiii", "", "i", "s", "s" };     /* geometry mode done scale name description */
static const char *const sig_wm_base[]  = { "u" };                   /* ping */
static const char *const sig_xdg_surf[] = { "u" };                   /* configure */
static const char *const sig_toplevel[] = { "iia", "", "ii", "a" };  /* configure close configure_bounds wm_capabilities */
static const char *const sig_popup[]    = { "iiii", "", "u" };       /* configure popup_done repositioned */
static const char *const sig_deco[]     = { "u" };                   /* configure */
static const char *const sig_session[]  = { "os", "us", "sh", "s", "uuu" };  /* dv_session_v1: assign_key prepare kept_fd open theme */

struct otype { const char *name; const char *const *ev; int nev; };
static const struct otype types[T_COUNT] = {
    { "?", 0, 0 },
    { "wl_display", sig_display, 2 },
    { "wl_registry", sig_registry, 2 },
    { "wl_callback", sig_callback, 1 },
    { "wl_callback", sig_callback, 1 },
    { "wl_compositor", 0, 0 },
    { "wl_shm", sig_shm, 1 },
    { "wl_shm_pool", 0, 0 },
    { "wl_buffer", sig_buffer, 1 },
    { "wl_surface", sig_surface, 4 },
    { "wl_seat", sig_seat, 2 },
    { "wl_pointer", sig_pointer, 12 },
    { "wl_keyboard", sig_keyboard, 6 },
    { "wl_output", sig_output, 6 },
    { "xdg_wm_base", sig_wm_base, 1 },
    { "xdg_positioner", 0, 0 },
    { "xdg_surface", sig_xdg_surf, 1 },
    { "xdg_toplevel", sig_toplevel, 4 },
    { "xdg_popup", sig_popup, 3 },
    { "zxdg_decoration_manager_v1", 0, 0 },
    { "zxdg_toplevel_decoration_v1", sig_deco, 1 },
    { "dv_session_v1", sig_session, 5 },
};

/* ------------------------------------------------------------------ */
/* object ids: 1 is wl_display; an id is reused only after delete_id */
#define MAXOBJ 4096
static unsigned char objtype[MAXOBJ], objlive[MAXOBJ];
static u32 freeids[MAXOBJ];
static int nfree;
static u32 next_id = 2;

static u32 new_obj(int type)
{
    u32 id;
    if (nfree > 0) {
        id = freeids[--nfree];
    } else {
        if (next_id >= MAXOBJ) fatal("out of object ids (no delete_id from the compositor?)", (long)next_id);
        id = next_id++;
    }
    objtype[id] = (unsigned char)type;
    objlive[id] = 1;
    return id;
}

/* destroyed on our side: its events are still parsed (fds!) but dropped */
static void forget(u32 id) { if (id < MAXOBJ) objlive[id] = 0; }

static void release_id(u32 id)                       /* wl_display.delete_id */
{
    if (id < 2 || id >= MAXOBJ || objtype[id] == T_NONE) return;
    objtype[id] = T_NONE;
    objlive[id] = 0;
    freeids[nfree++] = id;
}

/* ------------------------------------------------------------------ */
/* outgoing: messages are built in mb[], queued in obuf with their fds, and
 * flushed with sendmsg (fds as SCM_RIGHTS, with the first bytes they go out
 * with, so never after the message that needs them) */
#define OUT_CAP 8192
#define MAX_OUT_FDS 28
static int sock = -1;
static unsigned char obuf[OUT_CAP];
static int olen;
static int ofds[MAX_OUT_FDS], nofds;
static int close_later[8], nclose_later;             /* fds to close once sent */
static long send_err;

struct cmsg_out { u64 len; int level, type; int fds[MAX_OUT_FDS]; };

/* 0: all sent, 1: the socket is full, -1: error (send_err) */
static int flush_some(void)
{
    while (olen > 0) {
        struct iovec_ iov;
        struct msghdr_ m;
        struct cmsg_out c;
        long r;
        int k;
        iov.base = obuf;
        iov.len = (u64)olen;
        rt_memset(&m, 0, sizeof m);
        m.iov = &iov;
        m.iovlen = 1;
        if (nofds > 0) {
            rt_memset(&c, 0, sizeof c);
            c.len = 16 + 4 * (u64)nofds;
            c.level = SOL_SOCKET;
            c.type = SCM_RIGHTS;
            for (k = 0; k < nofds; k++) c.fds[k] = ofds[k];
            m.control = &c;
            m.controllen = (c.len + 7) & ~7ul;
        }
        r = sc(NR_SENDMSG, sock, (long)&m, MSG_DONTWAIT | MSG_NOSIGNAL, 0, 0, 0);
        if (r == -E_INTR) continue;
        if (r == -E_AGAIN) return 1;
        if (r <= 0) { send_err = r; return -1; }
        if (nofds > 0) {                              /* the fds went with these bytes */
            nofds = 0;
            for (k = 0; k < nclose_later; k++) close_fd(close_later[k]);
            nclose_later = 0;
        }
        if (r < olen) memmove(obuf, obuf + r, (unsigned long)(olen - r));
        olen -= (int)r;
    }
    return 0;
}

static int poll_sock(int events, int timeout_ms)
{
    struct pollfd_ p;
    long r;
    p.fd = sock;
    p.events = (short)events;
    p.revents = 0;
    r = sc(NR_POLL, (long)&p, 1, timeout_ms, 0, 0, 0);
    if (r < 0 && r != -E_INTR) fatal("poll failed", r);
    return r > 0 ? p.revents : 0;
}

static void send_failed(void)
{
    if (send_err == -E_PIPE || send_err == -E_CONNRESET) fatal("the compositor closed the connection", 0);
    fatal("sending to the compositor failed", send_err);
}

static void flush_all(void)
{
    long deadline = now_ms() + 5000;
    for (;;) {
        int r = flush_some();
        if (r < 0) send_failed();
        if (r == 0) return;
        if (now_ms() > deadline) fatal("the compositor stopped reading for 5 s", 0);
        poll_sock(POLLOUT, 100);
    }
}

static void close_after_send(int fd)
{
    int i;
    for (i = 0; i < nofds; i++) {
        if (ofds[i] == fd) {
            if (nclose_later < 8) { close_later[nclose_later++] = fd; return; }
            flush_all();
            break;
        }
    }
    close_fd(fd);
}

static u32 mb[256];
static int mbn;
static u32 mb_op;

static void msg_begin(u32 id, u32 op) { mb[0] = id; mbn = 2; mb_op = op; }
static void put_u(u32 v) { mb[mbn++] = v; }
static void put_i(int v) { mb[mbn++] = (u32)v; }

static void put_s(const char *s)                     /* short strings only (< 512 bytes) */
{
    u32 n = (u32)rt_strlen(s) + 1, w = (n + 3) / 4;
    mb[mbn + (int)w - 1] = 0;                        /* the padding */
    put_u(n);
    rt_memcpy(&mb[mbn], s, n);
    mbn += (int)w;
}

static void put_fd(int fd)
{
    if (nofds >= MAX_OUT_FDS) flush_all();
    ofds[nofds++] = fd;
}

static void msg_end(void)
{
    int n = mbn * 4;
    mb[1] = ((u32)n << 16) | mb_op;
    if (olen + n > OUT_CAP) flush_all();
    rt_memcpy(obuf + olen, mb, (unsigned long)n);
    olen += n;
}

static void msg0(u32 id, u32 op) { msg_begin(id, op); msg_end(); }
static void msg1(u32 id, u32 op, u32 a) { msg_begin(id, op); put_u(a); msg_end(); }

/* ------------------------------------------------------------------ */
/* incoming: bytes in ibuf, fds in ifds (in the order they arrived) */
#define IN_CAP 16384
#define MAX_IN_FDS 32
static u32 ibuf[IN_CAP / 4];
static int ilen;
static int ifds[MAX_IN_FDS], nifds;

struct args { const u32 *w; int n, i; int fd[4], nfd, fdi; };

static int pop_in_fd(void)
{
    int fd, i;
    if (nifds == 0) return -1;
    fd = ifds[0];
    for (i = 1; i < nifds; i++) ifds[i - 1] = ifds[i];
    nifds--;
    return fd;
}

/* does the payload match the signature?  Takes the message's fds. */
static int sig_ok(const char *sig, const u32 *w, int n, struct args *a)
{
    int i = 0;
    a->w = w; a->n = n; a->i = 0; a->nfd = 0; a->fdi = 0;
    for (; *sig; sig++) {
        if (*sig == 'h') {
            int fd = pop_in_fd();
            if (fd < 0) say("wldemo: warning: an event's fd is missing");
            if (a->nfd < 4) a->fd[a->nfd++] = fd;
            else close_fd(fd);
            continue;
        }
        if (i >= n) return 0;
        if (*sig == 's' || *sig == 'a') {
            u32 len = w[i++], words;
            if (len > (u32)(n - i) * 4) return 0;
            words = (len + 3) / 4;
            if (*sig == 's' && len > 0 && ((const char *)(w + i))[len - 1] != 0) return 0;
            i += (int)words;
        } else {
            i++;
        }
    }
    return i == n;
}

static u32 a_u(struct args *a) { return a->i < a->n ? a->w[a->i++] : 0; }
static int a_i(struct args *a) { return (int)a_u(a); }

static const char *a_s(struct args *a)
{
    u32 len = a_u(a);
    const char *s = (const char *)(a->w + a->i);
    a->i += (int)((len + 3) / 4);
    return len ? s : "";
}

static void a_skip_array(struct args *a) { u32 len = a_u(a); a->i += (int)((len + 3) / 4); }

static int a_fd(struct args *a) { return a->fdi < a->nfd ? a->fd[a->fdi++] : -1; }

/* ------------------------------------------------------------------ */
/* the client's state */
#define DEF_W 480
#define DEF_H 320
#define MIN_W 160
#define MIN_H 120
#define MAX_DIM 4096
#define NBUF 3
#define MENU_W 160
#define MENU_H 96
#define MENU_ITEM_H 32
#define MENU_ITEMS 3

#define KEY_ESC      1
#define KEY_Q       16
#define KEY_ENTER   28
#define KEY_M       50
#define KEY_SPACE   57
#define KEY_KPENTER 96
#define KEY_UP     103
#define KEY_DOWN   108
#define BTN_LEFT  0x110
#define BTN_RIGHT 0x111

static u32 registry, compositor, shm, seat, wm_base, deco_mgr;
static u32 session;                                  /* dv_session_v1, when DV_APP_ID or -s names the app */
static const char *app_id;
static const char *get_env(const char *name);
static u32 comp_ver, seat_ver, wm_ver, seat_name;
static u32 outputs[4], out_ver[4], out_name[4];
static int nout;
static u32 sync_cb;
static int sync_done;

static u32 surface, xsurface, toplevel, deco;
static int win_w = DEF_W, win_h = DEF_H, pend_w, pend_h;
static int configured, force_draw, dirty, frame_pending, first_frame;
static long frames, fps_t0, fps_shown;
static int paused, speed = 1, palette;
static long anim_ms;

static u32 pointer, keyboard, ptr_focus;
static int ptr_x, ptr_y;

static int pop_open, pop_configured, pop_dirty, pop_hover = -1;
static u32 pop_surface, pop_xsurface, pop_popup;

/* a wl_shm pool on a memfd with n buffers of w x h XRGB8888 */
struct bufset { int fd; unsigned char *map; long size; u32 pool; int w, h, n; u32 id[NBUF]; int busy[NBUF]; };
static struct bufset mainbs, popbs;                  /* fd = -1 set in main */

/* ------------------------------------------------------------------ */
/* drawing.  The font: 5x7 cells, bit 4 is the left column (own design). */
struct glyph { char c; unsigned char row[7]; };
static const struct glyph font[] = {
    { '0', { 0b01110, 0b10001, 0b10011, 0b10101, 0b11001, 0b10001, 0b01110 } },
    { '1', { 0b00100, 0b01100, 0b00100, 0b00100, 0b00100, 0b00100, 0b01110 } },
    { '2', { 0b01110, 0b10001, 0b00001, 0b00010, 0b00100, 0b01000, 0b11111 } },
    { '3', { 0b11110, 0b00001, 0b00001, 0b01110, 0b00001, 0b00001, 0b11110 } },
    { '4', { 0b00010, 0b00110, 0b01010, 0b10010, 0b11111, 0b00010, 0b00010 } },
    { '5', { 0b11111, 0b10000, 0b11110, 0b00001, 0b00001, 0b10001, 0b01110 } },
    { '6', { 0b00110, 0b01000, 0b10000, 0b11110, 0b10001, 0b10001, 0b01110 } },
    { '7', { 0b11111, 0b00001, 0b00010, 0b00100, 0b00100, 0b01000, 0b01000 } },
    { '8', { 0b01110, 0b10001, 0b10001, 0b01110, 0b10001, 0b10001, 0b01110 } },
    { '9', { 0b01110, 0b10001, 0b10001, 0b01111, 0b00001, 0b00010, 0b01100 } },
    { 'a', { 0b00000, 0b00000, 0b01110, 0b00001, 0b01111, 0b10001, 0b01111 } },
    { 'd', { 0b00001, 0b00001, 0b01111, 0b10001, 0b10001, 0b10001, 0b01111 } },
    { 'e', { 0b00000, 0b00000, 0b01110, 0b10001, 0b11111, 0b10000, 0b01110 } },
    { 'f', { 0b00110, 0b01000, 0b11110, 0b01000, 0b01000, 0b01000, 0b01000 } },
    { 'i', { 0b00100, 0b00000, 0b01100, 0b00100, 0b00100, 0b00100, 0b01110 } },
    { 'l', { 0b01100, 0b00100, 0b00100, 0b00100, 0b00100, 0b00100, 0b01110 } },
    { 'p', { 0b00000, 0b00000, 0b11110, 0b10001, 0b11110, 0b10000, 0b10000 } },
    { 's', { 0b00000, 0b00000, 0b01111, 0b10000, 0b01110, 0b00001, 0b11110 } },
    { 't', { 0b01000, 0b01000, 0b11110, 0b01000, 0b01000, 0b01001, 0b00110 } },
    { 'u', { 0b00000, 0b00000, 0b10001, 0b10001, 0b10001, 0b10011, 0b01101 } },
    { 'x', { 0b00000, 0b00000, 0b10001, 0b01010, 0b00100, 0b01010, 0b10001 } },
    { 'P', { 0b11110, 0b10001, 0b10001, 0b11110, 0b10000, 0b10000, 0b10000 } },
    { 'Q', { 0b01110, 0b10001, 0b10001, 0b10001, 0b10101, 0b10010, 0b01101 } },
    { 'S', { 0b01111, 0b10000, 0b10000, 0b01110, 0b00001, 0b00001, 0b11110 } },
};
#define NGLYPH ((int)(sizeof font / sizeof font[0]))

/* palettes: four colour stops each, cycled through a 256-entry table */
#define NPAL 4
static const u32 palettes[NPAL][4] = {
    { 0xff5e3a, 0xffc94d, 0x34c6b8, 0x5a3aa0 },     /* ember */
    { 0x0c1e52, 0x1f80aa, 0x7fe8dc, 0x2b50a2 },     /* tide */
    { 0x1b4433, 0x52b888, 0xd9f4dd, 0x76a22f },     /* moss */
    { 0xff00a2, 0x00e4ff, 0xf5ff00, 0x7800ff },     /* neon */
};
static u32 lut[256];
static int colx[MAX_DIM], coly[MAX_DIM];

static void build_lut(int p)
{
    int s, k;
    for (s = 0; s < 4; s++) {
        u32 a = palettes[p][s], b = palettes[p][(s + 1) & 3];
        int ar = (int)(a >> 16 & 255), ag = (int)(a >> 8 & 255), ab = (int)(a & 255);
        int br = (int)(b >> 16 & 255), bg = (int)(b >> 8 & 255), bb = (int)(b & 255);
        for (k = 0; k < 64; k++) {
            int r = ar + (br - ar) * k / 64, g = ag + (bg - ag) * k / 64, bl = ab + (bb - ab) * k / 64;
            lut[s * 64 + k] = (u32)(r << 16 | g << 8 | bl);
        }
    }
}

static int tri(int v)                                /* a triangle wave, period 512, 0..255 */
{
    v &= 511;
    return v < 256 ? v : 511 - v;
}

static void fill(u32 *px, int w, int h, int x, int y, int rw, int rh, u32 c)
{
    int i, j;
    if (x < 0) { rw += x; x = 0; }
    if (y < 0) { rh += y; y = 0; }
    if (x + rw > w) rw = w - x;
    if (y + rh > h) rh = h - y;
    for (j = 0; j < rh; j++) {
        u32 *row = px + (long)(y + j) * w + x;
        for (i = 0; i < rw; i++) row[i] = c;
    }
}

static void shade(u32 *px, int w, int h, int x, int y, int rw, int rh)   /* darken by half */
{
    int i, j;
    if (x < 0) { rw += x; x = 0; }
    if (y < 0) { rh += y; y = 0; }
    if (x + rw > w) rw = w - x;
    if (y + rh > h) rh = h - y;
    for (j = 0; j < rh; j++) {
        u32 *row = px + (long)(y + j) * w + x;
        for (i = 0; i < rw; i++) row[i] = (row[i] >> 1) & 0x7f7f7f;
    }
}

static const unsigned char *glyph_rows(char c)
{
    int i;
    for (i = 0; i < NGLYPH; i++) if (font[i].c == c) return font[i].row;
    return 0;
}

static int text_w(const char *s, int scale) { return (int)rt_strlen(s) * 6 * scale - scale; }

static void draw_text(u32 *px, int w, int h, int x, int y, int scale, u32 col, const char *s)
{
    for (; *s; s++, x += 6 * scale) {
        const unsigned char *g = glyph_rows(*s);
        int r, c;
        if (!g) continue;                            /* a space, or a character the font lacks */
        for (r = 0; r < 7; r++)
            for (c = 0; c < 5; c++)
                if (g[r] & (0x10 >> c)) fill(px, w, h, x + c * scale, y + r * scale, scale, scale, col);
    }
}

static void draw_marker(u32 *px, int w, int h, int cx, int cy)   /* a ring with a dot */
{
    int dx, dy;
    for (dy = -10; dy <= 10; dy++) {
        int y = cy + dy;
        if (y < 0 || y >= h) continue;
        for (dx = -10; dx <= 10; dx++) {
            int x = cx + dx, d = dx * dx + dy * dy;
            u32 c;
            if (x < 0 || x >= w) continue;
            if (d >= 42 && d <= 72) c = 0xffffff;
            else if ((d >= 30 && d < 42) || (d > 72 && d <= 92)) c = 0x101010;
            else if (d <= 2) c = 0xffffff;
            else continue;
            px[(long)y * w + x] = c;
        }
    }
}

static int put_num(char *t, int k, long v)           /* decimal into t at k */
{
    char d[24];
    int n = 0;
    if (v < 0) { t[k++] = '-'; v = -v; }
    do { d[n++] = (char)('0' + v % 10); v /= 10; } while (v && n < 20);
    while (n > 0) t[k++] = d[--n];
    t[k] = 0;
    return k;
}

static int put_str(char *t, int k, const char *s)
{
    while (*s) t[k++] = *s++;
    t[k] = 0;
    return k;
}

static void render_main(u32 *px, int w, int h)
{
    int p = (int)((anim_ms / 6) & 0xfffff), x, y, cyc = p / 3;
    char t[48];
    int k;
    for (x = 0; x < w; x++) colx[x] = tri(x * 2 + p);           /* a wave drifting left */
    for (y = 0; y < h; y++) coly[y] = tri(y * 3 - p / 2);       /* and one drifting down */
    for (y = 0; y < h; y++) {
        u32 *row = px + (long)y * w;
        int cy = coly[y] + cyc * 2;                             /* the palette cycles too */
        for (x = 0; x < w; x++) row[x] = lut[((colx[x] + cy) >> 1) & 255];
    }
    k = put_str(t, 0, "fps ");
    k = put_num(t, k, fps_shown);
    if (speed != 1) { k = put_str(t, k, " x"); k = put_num(t, k, speed); }
    shade(px, w, h, 4, 4, text_w(t, 2) + 8, 22);
    draw_text(px, w, h, 8, 8, 2, 0xffffff, t);
    if (paused) {
        shade(px, w, h, 4, 30, text_w("paused", 2) + 8, 22);
        draw_text(px, w, h, 8, 34, 2, 0xffe080, "paused");
    }
    if (surface && ptr_focus == surface) draw_marker(px, w, h, ptr_x, ptr_y);
}

static const char *const menu_items[MENU_ITEMS] = { "Palette", "Speed", "Quit" };

static void render_popup(u32 *px, int w, int h)
{
    int i;
    char t[16];
    fill(px, w, h, 0, 0, w, h, 0x1c2030);
    for (i = 0; i < MENU_ITEMS; i++) {
        int y = i * MENU_ITEM_H;
        u32 fg = i == pop_hover ? 0xffffff : 0xc8d0e0;
        if (i == pop_hover) fill(px, w, h, 2, y + 2, w - 4, MENU_ITEM_H - 4, 0x3a6ea5);
        draw_text(px, w, h, 12, y + 9, 2, fg, menu_items[i]);
        t[0] = 0;
        if (i == 0) put_num(t, 0, palette + 1);
        if (i == 1) put_num(t, put_str(t, 0, "x"), speed);
        if (t[0]) draw_text(px, w, h, w - 12 - text_w(t, 2), y + 9, 2, 0x8a96b0, t);
    }
    fill(px, w, h, 0, 0, w, 1, 0x8a96b0);
    fill(px, w, h, 0, h - 1, w, 1, 0x8a96b0);
    fill(px, w, h, 0, 0, 1, h, 0x8a96b0);
    fill(px, w, h, w - 1, 0, 1, h, 0x8a96b0);
    if (pop_surface && ptr_focus == pop_surface) draw_marker(px, w, h, ptr_x, ptr_y);
}

/* ------------------------------------------------------------------ */
/* shm buffers */
static void bs_free(struct bufset *b)
{
    int i;
    for (i = 0; i < b->n; i++) {
        if (b->id[i]) { msg0(b->id[i], WL_BUFFER_DESTROY); forget(b->id[i]); }
        b->id[i] = 0;
        b->busy[i] = 0;
    }
    if (b->pool) { msg0(b->pool, WL_SHM_POOL_DESTROY); forget(b->pool); b->pool = 0; }
    if (b->map) { sc(NR_MUNMAP, (long)b->map, b->size, 0, 0, 0, 0); b->map = 0; }
    if (b->fd >= 0) { close_after_send(b->fd); b->fd = -1; }
    b->n = 0;
    b->w = 0;
    b->h = 0;
}

/* a new pool every time: old buffers are destroyed at once (allowed, their
 * storage is never reused), so a resize never waits for a release */
static void bs_alloc(struct bufset *b, int w, int h, int n)
{
    long stride = (long)w * 4, size = stride * h * n, r;
    int fd, i;
    fd = (int)sc(NR_MEMFD_CREATE, (long)"wldemo-shm", MFD_CLOEXEC, 0, 0, 0, 0);
    if (fd < 0) fatal("memfd_create failed", fd);
    r = sc(NR_FTRUNCATE, fd, size, 0, 0, 0, 0);
    if (r < 0) fatal("ftruncate failed", r);
    r = sc(NR_MMAP, 0, size, PROT_RW, MAP_SHARED, fd, 0);
    if ((unsigned long)r > (unsigned long)-4096l) fatal("mmap failed", r);
    b->fd = fd;
    b->map = (unsigned char *)r;
    b->size = size;
    b->w = w;
    b->h = h;
    b->n = n;
    b->pool = new_obj(T_SHM_POOL);
    msg_begin(shm, WL_SHM_CREATE_POOL);
    put_u(b->pool);
    put_fd(fd);
    put_i((int)size);
    msg_end();
    for (i = 0; i < n; i++) {
        b->id[i] = new_obj(T_BUFFER);
        b->busy[i] = 0;
        msg_begin(b->pool, WL_SHM_POOL_CREATE_BUFFER);
        put_u(b->id[i]);
        put_i((int)(i * stride * h));
        put_i(w);
        put_i(h);
        put_i((int)stride);
        put_u(SHM_FORMAT_XRGB8888);
        msg_end();
    }
}

static int bs_pick(struct bufset *b)
{
    int i;
    for (i = 0; i < b->n; i++) if (!b->busy[i]) return i;
    return -1;
}

static u32 *bs_pixels(struct bufset *b, int i) { return (u32 *)(b->map + (long)i * b->w * 4 * b->h); }

static int bs_release(struct bufset *b, u32 id)
{
    int i;
    for (i = 0; i < b->n; i++) if (b->id[i] == id) { b->busy[i] = 0; return 1; }
    return 0;
}

static void commit_buffer(u32 surf, u32 buf, int w, int h, int want_frame)
{
    msg_begin(surf, WL_SURFACE_ATTACH); put_u(buf); put_i(0); put_i(0); msg_end();
    msg_begin(surf, comp_ver >= 4 ? WL_SURFACE_DAMAGE_BUFFER : WL_SURFACE_DAMAGE);
    put_i(0); put_i(0); put_i(w); put_i(h);
    msg_end();
    if (want_frame) {
        u32 cb = new_obj(T_FRAME_CB);
        msg1(surf, WL_SURFACE_FRAME, cb);
        frame_pending = 1;
    }
    msg0(surf, WL_SURFACE_COMMIT);
}

static void draw_frame(void)
{
    int i;
    if (!mainbs.pool || mainbs.w != win_w || mainbs.h != win_h) {
        bs_free(&mainbs);
        bs_alloc(&mainbs, win_w, win_h, NBUF);
    }
    i = bs_pick(&mainbs);
    if (i < 0) return;                               /* every buffer is busy: wait for a release */
    render_main(bs_pixels(&mainbs, i), win_w, win_h);
    commit_buffer(surface, mainbs.id[i], win_w, win_h, 1);
    mainbs.busy[i] = 1;
    force_draw = 0;
    dirty = 0;
    frames++;
    if (!first_frame) {
        first_frame = 1;
        fps_t0 = now_ms();
        say("wldemo: first frame");
    }
}

static void draw_popup(void)
{
    int i;
    if (!popbs.pool) bs_alloc(&popbs, MENU_W, MENU_H, 2);
    i = bs_pick(&popbs);
    if (i < 0) return;
    render_popup(bs_pixels(&popbs, i), MENU_W, MENU_H);
    commit_buffer(pop_surface, popbs.id[i], MENU_W, MENU_H, 0);
    popbs.busy[i] = 1;
    pop_dirty = 0;
}

/* ------------------------------------------------------------------ */
/* the window and the popup menu */
static void create_window(void)
{
    surface = new_obj(T_SURFACE);
    msg1(compositor, WL_COMPOSITOR_CREATE_SURFACE, surface);
    xsurface = new_obj(T_XDG_SURFACE);
    msg_begin(wm_base, XDG_WM_BASE_GET_XDG_SURFACE); put_u(xsurface); put_u(surface); msg_end();
    toplevel = new_obj(T_TOPLEVEL);
    msg1(xsurface, XDG_SURFACE_GET_TOPLEVEL, toplevel);
    msg_begin(toplevel, XDG_TOPLEVEL_SET_TITLE); put_s("Wayland demo"); msg_end();
    msg_begin(toplevel, XDG_TOPLEVEL_SET_APP_ID); put_s(app_id ? app_id : "wldemo"); msg_end();
    if (session) {                                   /* a restored window names its key: DV_RESTORE's first */
        const char *r = get_env("DV_RESTORE");
        char key[64];
        int k = 0;
        while (r && r[k] && r[k] != ',' && k < 63) { key[k] = r[k]; k++; }
        key[k] = 0;
        if (k) { msg_begin(session, 1); put_u(toplevel); put_s(key); msg_end(); L("wldemo: restore key "); L(key); Lend(); }
    }
    msg_begin(toplevel, XDG_TOPLEVEL_SET_MIN_SIZE); put_i(MIN_W); put_i(MIN_H); msg_end();
    if (deco_mgr) {                                  /* before the first commit */
        deco = new_obj(T_DECO);
        msg_begin(deco_mgr, ZXDG_DECO_MGR_GET_TOPLEVEL_DECORATION); put_u(deco); put_u(toplevel); msg_end();
        msg1(deco, ZXDG_DECO_SET_MODE, DECO_MODE_SERVER_SIDE);
    }
    msg0(surface, WL_SURFACE_COMMIT);                /* no buffer: asks for the first configure */
}

static void open_popup(int x, int y, u32 serial)
{
    u32 pos;
    if (pop_open || !seat || !configured) return;
    if (x < 0) x = 0;
    if (x > win_w - 1) x = win_w - 1;
    if (y < 0) y = 0;
    if (y > win_h - 1) y = win_h - 1;
    pop_surface = new_obj(T_SURFACE);
    msg1(compositor, WL_COMPOSITOR_CREATE_SURFACE, pop_surface);
    pop_xsurface = new_obj(T_XDG_SURFACE);
    msg_begin(wm_base, XDG_WM_BASE_GET_XDG_SURFACE); put_u(pop_xsurface); put_u(pop_surface); msg_end();
    pos = new_obj(T_POSITIONER);
    msg1(wm_base, XDG_WM_BASE_CREATE_POSITIONER, pos);
    msg_begin(pos, XDG_POSITIONER_SET_SIZE); put_i(MENU_W); put_i(MENU_H); msg_end();
    msg_begin(pos, XDG_POSITIONER_SET_ANCHOR_RECT); put_i(x); put_i(y); put_i(1); put_i(1); msg_end();
    msg1(pos, XDG_POSITIONER_SET_ANCHOR, POS_ANCHOR_TOP_LEFT);
    msg1(pos, XDG_POSITIONER_SET_GRAVITY, POS_GRAVITY_BOTTOM_RIGHT);
    msg1(pos, XDG_POSITIONER_SET_CONSTRAINT_ADJUSTMENT, POS_ADJUST_SLIDE_FLIP);
    pop_popup = new_obj(T_POPUP);
    msg_begin(pop_xsurface, XDG_SURFACE_GET_POPUP); put_u(pop_popup); put_u(xsurface); put_u(pos); msg_end();
    msg0(pos, XDG_POSITIONER_DESTROY);
    forget(pos);
    msg_begin(pop_popup, XDG_POPUP_GRAB); put_u(seat); put_u(serial); msg_end();   /* before the first commit */
    msg0(pop_surface, WL_SURFACE_COMMIT);
    pop_open = 1;
    pop_configured = 0;
    pop_dirty = 1;
    pop_hover = -1;
    L("wldemo: popup open"); Lend();
}

static void close_popup(void)
{
    if (!pop_open) return;
    msg0(pop_popup, XDG_POPUP_DESTROY);              /* role object, then xdg_surface, then wl_surface */
    forget(pop_popup);
    msg0(pop_xsurface, XDG_SURFACE_DESTROY);
    forget(pop_xsurface);
    msg0(pop_surface, WL_SURFACE_DESTROY);
    forget(pop_surface);
    bs_free(&popbs);
    if (ptr_focus == pop_surface) ptr_focus = 0;
    pop_popup = pop_xsurface = pop_surface = 0;
    pop_open = 0;
    pop_configured = 0;
    pop_hover = -1;
    dirty = 1;
    say("wldemo: popup done");
}

static void pick_item(int it)
{
    L("wldemo: popup item "); Ln(it); Lend();
    close_popup();
    if (it == 0) {
        palette = (palette + 1) % NPAL;
        build_lut(palette);
    } else if (it == 1) {
        speed = speed == 1 ? 2 : speed == 2 ? 4 : 1;
    } else if (it == 2) {
        quit(0);
    }
    dirty = 1;
}

static int item_at(int x, int y)
{
    if (x < 0 || x >= MENU_W || y < 0 || y >= MENU_H) return -1;
    return y / MENU_ITEM_H;
}

static void pointer_moved(void)
{
    if (surface && ptr_focus == surface) dirty = 1;
    if (pop_open && ptr_focus == pop_surface) {
        pop_hover = item_at(ptr_x, ptr_y);
        pop_dirty = 1;
    }
}

static void on_button(u32 serial, u32 button)
{
    if (pop_open) {                                  /* a click picks an item or closes the menu */
        int it = ptr_focus == pop_surface ? item_at(ptr_x, ptr_y) : -1;
        if (it >= 0) pick_item(it);
        else close_popup();
        return;
    }
    if (!surface || ptr_focus != surface) return;
    if (button == BTN_LEFT) {
        palette = (palette + 1) % NPAL;
        build_lut(palette);
        dirty = 1;
    } else if (button == BTN_RIGHT) {
        open_popup(ptr_x, ptr_y, serial);
    }
}

static void on_key(u32 serial, u32 key)
{
    if (key == KEY_Q) quit(0);
    if (pop_open) {
        if (key == KEY_ESC) close_popup();
        else if (key == KEY_UP) { pop_hover = pop_hover <= 0 ? MENU_ITEMS - 1 : pop_hover - 1; pop_dirty = 1; }
        else if (key == KEY_DOWN) { pop_hover = pop_hover < 0 || pop_hover >= MENU_ITEMS - 1 ? 0 : pop_hover + 1; pop_dirty = 1; }
        else if ((key == KEY_ENTER || key == KEY_KPENTER) && pop_hover >= 0) pick_item(pop_hover);
        return;
    }
    if (key == KEY_ESC) quit(0);
    else if (key == KEY_SPACE) { paused = !paused; dirty = 1; }
    else if (key == KEY_M) open_popup(win_w / 2, win_h / 2, serial);
}

/* ------------------------------------------------------------------ */
/* events */
static u32 umin(u32 a, u32 b) { return a < b ? a : b; }

static u32 bind_global(u32 name, const char *ifc, u32 ver, int type)
{
    u32 id = new_obj(type);
    msg_begin(registry, WL_REGISTRY_BIND);           /* untyped new_id: interface, version, id */
    put_u(name);
    put_s(ifc);
    put_u(ver);
    put_u(id);
    msg_end();
    L("wldemo: bind "); L(ifc); L(" v"); Ln(ver); Lend();
    return id;
}

static void on_global(u32 name, const char *ifc, u32 ver)
{
    if (ver == 0) return;
    if (streq(ifc, "wl_compositor") && !compositor) {
        comp_ver = umin(ver, 4);
        compositor = bind_global(name, ifc, comp_ver, T_COMPOSITOR);
    } else if (streq(ifc, "wl_shm") && !shm) {
        shm = bind_global(name, ifc, 1, T_SHM);
    } else if (streq(ifc, "wl_seat") && !seat) {
        seat_ver = umin(ver, 5);
        seat_name = name;
        seat = bind_global(name, ifc, seat_ver, T_SEAT);
    } else if (streq(ifc, "xdg_wm_base") && !wm_base) {
        wm_ver = umin(ver, 6);
        wm_base = bind_global(name, ifc, wm_ver, T_WM_BASE);
    } else if (streq(ifc, "dv_session_v1") && !session && app_id) {
        session = bind_global(name, ifc, 1, T_SESSION);
    } else if (streq(ifc, "zxdg_decoration_manager_v1") && !deco_mgr) {
        deco_mgr = bind_global(name, ifc, 1, T_DECO_MGR);
    } else if (streq(ifc, "wl_output") && nout < 4) {
        out_ver[nout] = umin(ver, 4);
        out_name[nout] = name;
        outputs[nout] = bind_global(name, ifc, out_ver[nout], T_OUTPUT);
        nout++;
    }
}

static void on_global_remove(u32 name)
{
    int i;
    L("wldemo: global_remove "); Ln(name); Lend();
    for (i = 0; i < nout; i++) {
        if (out_name[i] != name) continue;
        if (out_ver[i] >= 3) msg0(outputs[i], WL_OUTPUT_RELEASE);
        forget(outputs[i]);
        outputs[i] = outputs[nout - 1];
        out_ver[i] = out_ver[nout - 1];
        out_name[i] = out_name[nout - 1];
        nout--;
        return;
    }
    if (name == seat_name && seat) say("wldemo: the seat is gone");
}

static void ev_seat(u32 op, struct args *a)
{
    if (op == 0) {
        u32 caps = a_u(a);
        L("wldemo: seat caps "); Ln(caps); Lend();
        if ((caps & 1) && !pointer) {
            pointer = new_obj(T_POINTER);
            msg1(seat, WL_SEAT_GET_POINTER, pointer);
        } else if (!(caps & 1) && pointer) {
            if (seat_ver >= 3) msg0(pointer, WL_POINTER_RELEASE);
            forget(pointer);
            pointer = 0;
            ptr_focus = 0;
        }
        if ((caps & 2) && !keyboard) {
            keyboard = new_obj(T_KEYBOARD);
            msg1(seat, WL_SEAT_GET_KEYBOARD, keyboard);
        } else if (!(caps & 2) && keyboard) {
            if (seat_ver >= 3) msg0(keyboard, WL_KEYBOARD_RELEASE);
            forget(keyboard);
            keyboard = 0;
        }
    } else if (op == 1) {
        L("wldemo: seat "); L(a_s(a)); Lend();
    }
}

static void ev_pointer(u32 op, struct args *a)
{
    u32 serial, surf, button, state;
    if (op == 0) {                                   /* enter */
        serial = a_u(a);
        ptr_focus = a_u(a);
        ptr_x = a_i(a) >> 8;
        ptr_y = a_i(a) >> 8;
        msg_begin(pointer, WL_POINTER_SET_CURSOR);   /* hide it: we draw our own ring */
        put_u(serial); put_u(0); put_i(0); put_i(0);
        msg_end();
        say("wldemo: pointer enter");
        pointer_moved();
    } else if (op == 1) {                            /* leave */
        a_u(a);
        surf = a_u(a);
        if (surf == ptr_focus) ptr_focus = 0;
        if (surf == surface) dirty = 1;
        if (pop_open && surf == pop_surface) pop_dirty = 1;
    } else if (op == 2) {                            /* motion */
        a_u(a);
        ptr_x = a_i(a) >> 8;
        ptr_y = a_i(a) >> 8;
        pointer_moved();
    } else if (op == 3) {                            /* button */
        serial = a_u(a);
        a_u(a);
        button = a_u(a);
        state = a_u(a);
        if (state == 1) {
            L("wldemo: button "); Ln(button); Lend();
            on_button(serial, button);
        }
    }
}

static void ev_keyboard(u32 op, struct args *a)
{
    if (op == 0) {                                   /* keymap: not parsed, evdev codes are enough */
        u32 fmt = a_u(a), size = a_u(a);
        close_fd(a_fd(a));
        L("wldemo: keymap format "); Ln(fmt); L(" size "); Ln(size); Lend();
    } else if (op == 3) {                            /* key */
        u32 serial = a_u(a), key, state;
        a_u(a);
        key = a_u(a);
        state = a_u(a);
        if (state == 1) {
            L("wldemo: key "); Ln(key); Lend();
            on_key(serial, key);
        }
    }
}

static void ev_output(u32 op, struct args *a)
{
    if (op == 1) {                                   /* mode */
        u32 flags = a_u(a);
        int w = a_i(a), h = a_i(a), r = a_i(a);
        if (flags & 1) { L("wldemo: output "); Ln(w); L("x"); Ln(h); L(" @ "); Ln(r / 1000); L(" Hz"); Lend(); }
    } else if (op == 4) {
        L("wldemo: output name "); L(a_s(a)); Lend();
    }
}

static void ev_xdg_surface(u32 id, struct args *a)
{
    u32 serial = a_u(a);
    if (id == xsurface) {
        if (pend_w > 0) win_w = pend_w > MAX_DIM ? MAX_DIM : pend_w;
        if (pend_h > 0) win_h = pend_h > MAX_DIM ? MAX_DIM : pend_h;
        pend_w = 0;
        pend_h = 0;
        msg1(xsurface, XDG_SURFACE_ACK_CONFIGURE, serial);
        L("wldemo: configure "); Ln(win_w); L("x"); Ln(win_h); Lend();
        configured = 1;
        force_draw = 1;                              /* answer with a buffer now */
    } else if (pop_open && id == pop_xsurface) {
        msg1(pop_xsurface, XDG_SURFACE_ACK_CONFIGURE, serial);
        pop_configured = 1;
        pop_dirty = 1;
    }
}

static void dispatch(int t, u32 id, u32 op, struct args *a)
{
    switch (t) {
    case T_DISPLAY:
        if (op == 0) {
            u32 obj = a_u(a), code = a_u(a);
            const char *m = a_s(a);
            L("wldemo: error: protocol error on ");
            L(obj < MAXOBJ ? types[objtype[obj]].name : "object"); L("@"); Ln(obj);
            L(" code "); Ln(code); L(": "); L(m); Lend();
            quit(1);
        }
        release_id(a_u(a));                          /* delete_id */
        break;
    case T_REGISTRY:
        if (op == 0) {
            u32 name = a_u(a);
            const char *ifc = a_s(a);
            on_global(name, ifc, a_u(a));
        } else {
            on_global_remove(a_u(a));
        }
        break;
    case T_SYNC_CB:
        if (id == sync_cb) sync_done = 1;
        forget(id);
        break;
    case T_FRAME_CB:
        frame_pending = 0;
        forget(id);
        break;
    case T_BUFFER:
        if (!bs_release(&mainbs, id)) bs_release(&popbs, id);
        break;
    case T_SEAT: ev_seat(op, a); break;
    case T_POINTER: ev_pointer(op, a); break;
    case T_KEYBOARD: ev_keyboard(op, a); break;
    case T_OUTPUT: ev_output(op, a); break;
    case T_WM_BASE:
        msg1(wm_base, XDG_WM_BASE_PONG, a_u(a));     /* ping */
        break;
    case T_XDG_SURFACE: ev_xdg_surface(id, a); break;
    case T_TOPLEVEL:
        if (op == 0) {                               /* configure: applied at xdg_surface.configure */
            pend_w = a_i(a);
            pend_h = a_i(a);
            a_skip_array(a);
        } else if (op == 1) {
            say("wldemo: close");
            quit(0);
        }
        break;
    case T_POPUP:
        if (op == 0) {
            int x = a_i(a), y = a_i(a), w = a_i(a), h = a_i(a);
            L("wldemo: popup configure "); Ln(x); L(","); Ln(y); L(" "); Ln(w); L("x"); Ln(h); Lend();
        } else if (op == 1) {
            close_popup();                           /* popup_done */
        }
        break;
    case T_DECO:
        L("wldemo: decoration "); L(a_u(a) == DECO_MODE_SERVER_SIDE ? "server_side" : "client_side"); Lend();
        break;
    case T_SESSION:
        if (op == 0) { a_u(a); L("wldemo: session key "); L(a_s(a)); Lend(); }
        else if (op == 1) {                          /* prepare: nothing to save, ready at once */
            u32 ser = a_u(a);
            L("wldemo: prepare "); Ln(ser); L(" "); L(a_s(a)); Lend();
            msg1(session, 2, ser);
        } else if (op == 2) { a_s(a); close_fd(a_fd(a)); }
        else if (op == 3) { L("wldemo: open "); L(a_s(a)); Lend(); }
        break;
    default:
        break;
    }
}

static void handle(u32 id, u32 op, const u32 *w, int n)
{
    int t = id < MAXOBJ ? objtype[id] : T_NONE, k;
    struct args a;
    if (t == T_NONE) return;                         /* not an object of ours */
    if ((int)op >= types[t].nev) return;             /* newer than the version we bound */
    if (!sig_ok(types[t].ev[op], w, n, &a)) {
        L("wldemo: error: malformed event "); L(types[t].name); L("@"); Ln(id); L(" opcode "); Ln(op); Lend();
        quit(1);
    }
    if (objlive[id]) dispatch(t, id, op, &a);
    for (k = a.fdi; k < a.nfd; k++) close_fd(a.fd[k]);   /* fds nobody took */
}

static void read_events(void)
{
    struct iovec_ iov;
    struct msghdr_ m;
    u64 cbuf[32];
    unsigned char *c = (unsigned char *)cbuf;
    u64 off = 0;
    long r;
    int done = 0;
    if (ilen >= IN_CAP) fatal("an incoming message is too large", ilen);
    iov.base = (unsigned char *)ibuf + ilen;
    iov.len = (u64)(IN_CAP - ilen);
    rt_memset(&m, 0, sizeof m);
    m.iov = &iov;
    m.iovlen = 1;
    m.control = cbuf;
    m.controllen = sizeof cbuf;
    r = sc(NR_RECVMSG, sock, (long)&m, MSG_DONTWAIT | MSG_CMSG_CLOEXEC, 0, 0, 0);
    if (r == -E_AGAIN || r == -E_INTR) return;
    if (r == 0) fatal("the compositor closed the connection", 0);
    if (r == -E_CONNRESET) fatal("the compositor closed the connection", 0);
    if (r < 0) fatal("receiving from the compositor failed", r);
    while (off + 16 <= m.controllen) {               /* SCM_RIGHTS: queue the fds in order */
        u64 clen;
        int lvl, typ;
        rt_memcpy(&clen, c + off, 8);
        rt_memcpy(&lvl, c + off + 8, 4);
        rt_memcpy(&typ, c + off + 12, 4);
        if (clen < 16 || off + clen > m.controllen) break;
        if (lvl == SOL_SOCKET && typ == SCM_RIGHTS) {
            u64 j;
            for (j = 16; j + 4 <= clen; j += 4) {
                int fd;
                rt_memcpy(&fd, c + off + j, 4);
                if (nifds < MAX_IN_FDS) ifds[nifds++] = fd;
                else close_fd(fd);
            }
        }
        off += (clen + 7) & ~7ul;
    }
    if (m.flags & MSG_CTRUNC) say("wldemo: warning: some received fds were dropped");
    ilen += (int)r;
    while (ilen - done >= 8) {                       /* every complete message */
        const u32 *h = ibuf + done / 4;
        int size = (int)(h[1] >> 16);
        if (size < 8 || (size & 3)) fatal("bad message size from the compositor", size);
        if (ilen - done < size) break;
        handle(h[0], h[1] & 0xffff, h + 2, (size - 8) / 4);
        done += size;
    }
    if (done > 0) {
        if (ilen > done) memmove(ibuf, (unsigned char *)ibuf + done, (unsigned long)(ilen - done));
        ilen -= done;
    }
}

/* flush, then wait at most timeout_ms for the socket and read what came */
static void pump(int timeout_ms)
{
    int f = flush_some(), rev;
    if (f < 0) send_failed();
    rev = poll_sock(POLLIN | (f ? POLLOUT : 0), timeout_ms);
    if (rev & POLLNVAL) fatal("the socket is not open", 0);
    if (rev & (POLLIN | POLLHUP | POLLERR)) read_events();
}

static void roundtrip(void)
{
    long deadline = now_ms() + 10000;
    sync_cb = new_obj(T_SYNC_CB);
    sync_done = 0;
    msg1(1, WL_DISPLAY_SYNC, sync_cb);
    while (!sync_done) {
        if (now_ms() > deadline) fatal("no answer from the compositor in 10 s", 0);
        pump(250);
    }
}

/* ------------------------------------------------------------------ */
/* the environment and the socket */
static char **envp;

/* runtime.c hands main a copy of argv, so envp is found on the initial stack:
 * argc, argv[0..argc-1], NULL, envp...  It lies between this frame and the
 * argv[0] string; the highest word pair (argc, argv[0]) there is it. */
static char **find_envp(char **argv)
{
    long probe = 0;
    char *a0 = argv ? argv[0] : 0;
    unsigned long lo = (unsigned long)&probe, hi = (unsigned long)a0, p;
    if (!a0 || hi <= lo + 16 || hi - lo > (8ul << 20)) return 0;
    for (p = (hi - 16) & ~7ul; p >= lo; p -= 8) {
        const long *q = (const long *)p;
        if (q[1] == (long)a0 && q[0] >= 1 && q[0] < 100000) {
            unsigned long end = p + 8 * ((unsigned long)q[0] + 2);
            if (end <= hi && q[q[0] + 1] == 0) return (char **)end;
        }
    }
    return 0;
}

static const char *get_env(const char *name)
{
    unsigned long n = rt_strlen(name);
    int i;
    if (!envp) return 0;
    for (i = 0; envp[i] && i < 100000; i++)
        if (!rt_memcmp(envp[i], name, n) && envp[i][n] == '=') return envp[i] + n + 1;
    return 0;
}

static char sockpath[256];

static void join_path(const char *dir, const char *name)
{
    int k = 0;
    while (*dir && k < 200) sockpath[k++] = *dir++;
    if (k > 0 && sockpath[k - 1] != '/') sockpath[k++] = '/';
    while (*name && k < 250) sockpath[k++] = *name++;
    sockpath[k] = 0;
}

static int try_connect(const char *path)
{
    struct sockaddr_un_ sa;
    unsigned long n = rt_strlen(path);
    long fd, r;
    if (n == 0 || n >= 108) return -36;              /* ENAMETOOLONG */
    fd = sc(NR_SOCKET, AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, 0, 0, 0);
    if (fd == -E_INVAL) fd = sc(NR_SOCKET, AF_UNIX, SOCK_STREAM, 0, 0, 0, 0);
    if (fd < 0) return (int)fd;
    rt_memset(&sa, 0, sizeof sa);
    sa.family = AF_UNIX;
    rt_memcpy(sa.path, path, n);
    do r = sc(NR_CONNECT, fd, (long)&sa, (long)(2 + n + 1), 0, 0, 0); while (r == -E_INTR);
    if (r < 0) { close_fd((int)fd); return (int)r; }
    return (int)fd;
}

static void connect_display(void)
{
    const char *wd = get_env("WAYLAND_DISPLAY"), *xdg = get_env("XDG_RUNTIME_DIR");
    const char *fallback[2];
    int fd = -1, k;
    fallback[0] = "/run/user/1000";
    fallback[1] = "/run/user/0";
    if (!wd || !*wd) wd = "wayland-0";
    if (wd[0] == '/') {
        join_path("", wd);
        fd = try_connect(sockpath);
    } else if (xdg && *xdg) {
        join_path(xdg, wd);
        fd = try_connect(sockpath);
    } else {
        for (k = 0; k < 2 && fd < 0; k++) {
            join_path(fallback[k], wd);
            fd = try_connect(sockpath);
        }
    }
    if (fd < 0) {
        L("wldemo: error: cannot connect to "); L(sockpath); L(" ("); Ln(fd); L(")"); Lend();
        quit(1);
    }
    sock = fd;
    L("wldemo: connected "); L(sockpath); Lend();
}

/* ------------------------------------------------------------------ */
static int quitting;

static void quit(int code)
{
    if (!quitting) {
        quitting = 1;
        if (sock >= 0) flush_some();                 /* best effort */
        L("wldemo: exit "); Ln(code); Lend();
    }
    rt_exit(code);
    for (;;) { }
}

static void fatal(const char *what, long v)
{
    lbn = 0;
    L("wldemo: error: "); L(what);
    if (v) { L(" ("); Ln(v); L(")"); }
    Lend();
    quit(1);
}

static long parse_num(const char *s)
{
    long v = 0;
    if (!*s) return -1;
    for (; *s; s++) {
        if (*s < '0' || *s > '9' || v > 100000000) return -1;
        v = v * 10 + (*s - '0');
    }
    return v;
}

int main(int argc, char **argv)
{
    long limit_s = 0, start, exit_at = 0, last;
    int i;
    for (i = 1; i < argc; i++) {
        if (streq(argv[i], "-t") && i + 1 < argc && parse_num(argv[i + 1]) >= 0) {
            limit_s = parse_num(argv[++i]);
        } else if (streq(argv[i], "-s") && i + 1 < argc) {
            app_id = argv[++i];
        } else {
            say("usage: wldemo [-t SECONDS] [-s APP_ID]");
            return streq(argv[i], "-h") || streq(argv[i], "--help") ? 0 : 2;
        }
    }
    mainbs.fd = -1;
    popbs.fd = -1;
    envp = find_envp(argv);
    if (!app_id) app_id = get_env("DV_APP_ID");      /* started by the session manager */
    objtype[1] = T_DISPLAY;
    objlive[1] = 1;
    connect_display();

    registry = new_obj(T_REGISTRY);
    msg1(1, WL_DISPLAY_GET_REGISTRY, registry);
    roundtrip();
    if (!compositor) fatal("the compositor has no wl_compositor", 0);
    if (!shm) fatal("the compositor has no wl_shm", 0);
    if (!wm_base) fatal("the compositor has no xdg_wm_base", 0);
    say("wldemo: globals ok");
    if (session) { msg_begin(session, 0); put_s(app_id); msg_end(); L("wldemo: identify "); L(app_id); Lend(); }

    build_lut(palette);
    create_window();
    start = now_ms();
    last = start;
    if (limit_s > 0) exit_at = start + limit_s * 1000;
    for (;;) {
        long now = now_ms(), timeout;
        if (exit_at && now >= exit_at) { say("wldemo: time limit reached"); quit(0); }
        if (!configured && now - start > 10000) fatal("no configure from the compositor in 10 s", 0);
        if (!paused) anim_ms += (now - last) * speed;
        last = now;
        if (first_frame && now - fps_t0 >= 1000) {
            fps_shown = frames * 1000 / (now - fps_t0);
            L("wldemo: fps "); Ln(fps_shown); Lend();
            frames = 0;
            fps_t0 = now;
            dirty = 1;                               /* the overlay shows the new number */
        }
        if (configured && (force_draw || (!frame_pending && (!paused || dirty)))) draw_frame();
        if (pop_open && pop_configured && pop_dirty) draw_popup();
        timeout = first_frame ? 1000 - (now - fps_t0) : 250;
        if (exit_at && exit_at - now < timeout) timeout = exit_at - now;
        if (timeout < 0) timeout = 0;
        if (timeout > 1000) timeout = 1000;
        pump((int)timeout);
    }
    return 0;
}
