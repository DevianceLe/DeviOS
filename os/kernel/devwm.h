/* devwm.h -- /dev/wm, the link between the kernel and
 * dv-compositor (user/comp/), the ring-3 compositor and Wayland server.
 *
 * The compositor draws the whole desktop into the kernel's back buffer
 * (mmap of /dev/fb) and presents it with FBIO_PRESENTV; it reads every
 * input event from /dev/input (grabbed) and talks to the kernel here.
 *
 * Both directions are records: [op u32][len u32][payload], little endian.
 * write() takes requests (WMQ_*), read() gives events (WME_*) whole, poll()
 * says POLLIN while events wait.  Only one file may be the compositor (the
 * first WMQ_HELLO); others get -EBUSY.
 *
 * What still goes through the kernel and why:
 *  - dv-shell keeps /dev/shell.  The kernel answers its system requests
 *    (launch, power, volume, tray) and relays its window requests to the
 *    compositor (WME_SHREQ) and the compositor's events for it back
 *    (WMQ_SHEV): dv-shell is unchanged, and a shell restart never drops a
 *    Wayland client.
 *  - The session manager (session.c) stays in the kernel: it sees the
 *    compositor's windows through a mirror (WMQ_WINS) and works on them with
 *    window ops (WME_WOP).  Wayland clients reach it through WMIO_SESS.
 *  - /dev/dvsession programs (dv-chat) keep the kernel device: the kernel
 *    holds their pixels in buffers the compositor maps (WME_KWIN); their
 *    windows survive a compositor restart.
 *  - Buffers both sides map (dv-shell's layers and title bars, dvsession
 *    surfaces) are kernel pages: mmap(/dev/wm, id << WM_BUF_SHIFT).  They
 *    are not in a row (desk-scatter): nothing reads them by physical address. */
#ifndef DEVWM_H
#define DEVWM_H
#include <stdint.h>

#define WM_PROTO      1
#define WM_KID        0x20000000u    /* a window handle the kernel made (dvsession windows, ghosts it opened) */
#define WM_RESCUE_H   0x40000000u    /* a window of the kernel's rescue display (rescue.c) */
#define WM_BUF_SHIFT  26             /* mmap offset of buffer id N */
#define WM_BUF_MAX    192
#define WM_WIN_MAX    32

/* ---- requests (compositor -> kernel) */
#define WMQ_HELLO     1    /* u32 proto */
#define WMQ_LOG       2    /* text */
#define WMQ_LISTEN    3    /* the Wayland socket is up (the kernel runs wl.run / wl-autostart) */
#define WMQ_WINS      4    /* u32 opseq done, u32 n, n * struct wm_wrec */
#define WMQ_SHEV      5    /* u32 op (SHE_*), its payload: an event for dv-shell */
#define WMQ_KEV       6    /* struct wm_kev: input for a kernel-made window */
#define WMQ_GHBTN     7    /* u32 token, i32 button (-1: closed) */
#define WMQ_LAUNCH    8    /* id[48], arg[256], u32 has_arg */
#define WMQ_OPEN      9    /* u32 kind (1 url, 2 path), text[512] */
#define WMQ_NOTIFY    10   /* title[64], body[160], u32 icon */
#define WMQ_THEME     11   /* struct ui_theme (a Wayland Settings app set it) */
#define WMQ_STATS     12   /* text: the compositor's frame statistics (wl stats) */
#define WMQ_BUILD     13   /* F1 */
#define WMQ_KMAP      14   /* u32 kid, u32 handle: the compositor's window for a kernel-made one */
#define WMQ_HOTKEY    15   /* u32 key: 1 Ctrl+Alt+T, 2 Ctrl+Alt+E, 3 Ctrl+Alt+S */
#define WMQ_WLCOUNT   16   /* u32 n: Wayland clients connected now (the update policy) */

/* ---- events (kernel -> compositor) */
#define WME_HELLO     101  /* i32 w, h, u32 suspended, u32 live (the intro is over: draw at once) */
#define WME_THEME     102  /* struct ui_theme */
#define WME_WALLPAPER 103  /* path[256] ("" = the built-in) */
#define WME_SHELL     104  /* u32 state (0 gone, 1 hello, 2 ready), u32 proto */
#define WME_SHREQ     105  /* u32 op (SHQ_*), payload (SHQ_LAYER: + u32 buffer id) */
#define WME_KWIN      106  /* struct wm_kwin (+ op data) */
#define WME_WOP       107  /* struct wm_wop */
#define WME_SESS      108  /* u32 client, u32 op (WMS_*), u32 top, i32 a, b, char s[256] */
#define WME_SUSPEND   109  /* u32 on: the rescue display has the screen (no presents, no input) */
#define WME_STATS     110  /* unused: dv-compositor samples the corner text from /proc itself */

/* WME_KWIN ops */
#define WMK_OPEN      1    /* a: buffer, b/c: w, h, d: flags (bit 0 resizable, bit 1 hidden), e: ghost handle to claim (0) */
#define WMK_BUF       2    /* a: buffer, b/c: w, h */
#define WMK_DAMAGE    3    /* a b c d: x y w h */
#define WMK_TITLE     4    /* title */
#define WMK_CLOSE     5
#define WMK_SLIDE     6    /* a: show, b: x (-1 keep), c: ms */
struct wm_kwin {
    uint32_t kid, op;
    int32_t a, b, c, d, e;
    int32_t icon;
    char app[48];
    char title[64];
};

/* WME_WOP ops (on any window the mirror lists) */
#define WMW_FOCUS     1
#define WMW_CLOSE     2
#define WMW_MAXIMIZE  3    /* a: on */
#define WMW_MOVE      4    /* a, b */
#define WMW_RESIZE    5    /* a, b: content size */
#define WMW_MINIMIZE  6
#define WMW_GHOST     7    /* a: kind */
#define WMW_PLACEHOLD 8    /* a: buttons, b: token, text, btn[2] */
#define WMW_CLAIM     9    /* a: the kid that takes the ghost over */
#define WMW_OPENGHOST 10   /* handle: a new kid; a b c d: x y cw ch (UI_POS_* allowed), e: maximized, text: title, app */
struct wm_wop {
    uint32_t h, op, seq;
    int32_t a, b, c, d, e;
    char text[160];
    char btn[2][32];
    char app[48];
};

/* WMQ_KEV kinds: the compositor's window events for a kernel-made window */
#define WMV_MOUSE     1    /* a: x, b: y, c: kind (1 down 2 up 3 move 4 leave), d: button, e: buttons, f: mods, g: clicks */
#define WMV_WHEEL     2    /* a x, b y, c dy, d dx, f mods */
#define WMV_KEY       3    /* a code, b down, f mods, c ch */
#define WMV_FOCUS     4    /* a: 1 focus, 0 blur */
#define WMV_RESIZE    5    /* a, b: content size */
#define WMV_CLOSE     6    /* the close box */
#define WMV_GONE      7    /* the window is gone (closed, or its ghost was not claimed) */
struct wm_kev { uint32_t kid, kind; int32_t a, b, c, d, e, f, g; };

/* WME_SESS ops: the session manager's calls to a Wayland client */
#define WMS_PREPARE   1    /* a: serial, s: reason */
#define WMS_OPEN      2    /* s: argument */
#define WMS_KEPT_FD   3    /* a: the fd (installed in the compositor), s: name */
#define WMS_ASSIGN    4    /* top, s: key, a: restored */
#define WMS_CONFIGURE 5    /* top, a, b */
#define WMS_CLOSE     6    /* top */

/* the window list (WMQ_WINS) */
#define WMR_MAX       1
#define WMR_MIN       2
#define WMR_FOCUSED   4
#define WMR_CLOSING   8
#define WMR_HIDDEN    16   /* its layer is not shown (a panel slid down) */
struct wm_wrec {
    uint32_t h;
    int32_t x, y, cw, ch;
    int32_t rx, ry, rw, rh;    /* the frame before maximising */
    uint32_t flags;            /* UI_WIN_* */
    uint32_t st;               /* WMR_*, ghost kind << 8 */
    uint32_t seq;
    int32_t z, top, icon;
    int32_t min_w, min_h, mb_h, modal;
    uint32_t owner, deco_rev;
    char app[48];              /* the kernel's app id for a window the kernel made ("" for the compositor's own) */
    char cls[48];              /* a Wayland window's app id: its icon is looked up in the kernel's registry */
    char title[64];
};

/* ---- ioctls (the Linux ABI's request numbers) */
#define WMIO_BUF      0x574D0001u   /* struct wmio_buf: kind 1 = a title bar for dv-shell (slot idx); bytes 0 frees */
#define WMIO_SESS     0x574D0002u   /* struct wmio_sess */
struct wmio_buf { uint32_t kind, idx; uint64_t bytes; uint32_t id, pad; };
#define WMI_IDENTIFY  1    /* a: pid, s: app id -> client (>= 0) */
#define WMI_TOPLEVEL  2    /* client, top, s: key -> 1 claimed (a: ghost handle, b/c: size), 0, -errno */
#define WMI_MAPPED    3    /* client, top, a: handle */
#define WMI_SHOWN     4    /* client, top -> 1: claim the ghost now */
#define WMI_GONE      5    /* client, top */
#define WMI_READY     6    /* client, a: serial */
#define WMI_KEEP_FD   7    /* client, a: fd (-1: none), s: name */
#define WMI_NOTIFY    8    /* client, s: title, t: body, u: icon */
#define WMI_WIDGET    9    /* client, s: icon, t: label */
#define WMI_CLGONE    10   /* client */
struct wmio_sess {
    uint32_t op, client, top;
    int32_t a, b, c;
    char s[64];
    char t[160];
    char u[16];
};

/* ---- the kernel's side (devwm.c) */
#ifndef UI_BACKEND_WAYLAND
struct ui_window;
void devwm_init(void);
int  devwm_live(void);                          /* a compositor is attached */
int  devwm_pid(void);
int  devwm_wl_listening(void);   /* the Wayland socket is up (WMQ_LISTEN) */
int  devwm_wl_clients(void);     /* Wayland programs connected to dv-compositor */
void devwm_tick(void);                          /* the kernel loop */
void devwm_suspend(int on);                     /* the rescue display takes the screen */
int  devwm_buf_new(uint64_t bytes);              /* id (> 0) or -errno; zeroed frames, not in a row (desk-scatter) */
void devwm_buf_free(int id);
int  devwm_buf_list(int id, uint64_t n, uint64_t **pages);   /* its first n frames, kmalloc'd (an mmap's list) */
int  devwm_buf_write(int id, uint64_t off, const void *src, uint64_t n);   /* the kernel's copies: 0 or -EINVAL */
int  devwm_buf_read(int id, uint64_t off, void *dst, uint64_t n);
/* dv-shell's window requests and its events */
void devwm_shell_state(int state, uint32_t proto);
void devwm_shell_req(uint32_t op, const void *p, uint32_t len, int buf);
/* the mirror (session.c) */
struct ui_window *devwm_win(uint32_t h);
struct ui_window *devwm_win_by_index(int i);
struct ui_window *devwm_focused(void);
int  devwm_z(struct ui_window *w);
uint32_t devwm_handle(struct ui_window *w);
int  devwm_top(struct ui_window *w);
void devwm_wop(uint32_t h, uint32_t op, int a, int b, int c, int d, int e, const char *text,
               const char *const *btn, int nbtn, const char *app);
uint32_t devwm_open_ghost(const char *title, const char *app, int x, int y, int cw, int ch, int maximized);
int  devwm_ghost_kind(uint32_t h);
int  devwm_owns(const struct ui_window *w);
int  devwm_deco_rev(struct ui_window *w);
int  devwm_hidden(struct ui_window *w);
void devwm_theme(void);                         /* the theme changed: to the compositor */
void devwm_wallpaper(const char *path);         /* the compositor decodes and shows it */
struct ui_event;
typedef int (*devwm_handler)(const struct ui_event *ev);
devwm_handler devwm_claim_fn(void);             /* sess_toplevel_shown's handler for a kernel-made window (user = kid) */
/* kernel-made windows (session_dev.c) */
typedef void (*devwm_kev_fn)(void *user, const struct wm_kev *ev);
uint32_t devwm_kwin_open(const char *app, const char *title, int icon, int w, int h, uint32_t flags, int buf,
                         uint32_t claim, devwm_kev_fn fn, void *user);
void devwm_kwin(uint32_t kid, uint32_t op, int a, int b, int c, int d, const char *title);
void devwm_kwin_user(uint32_t kid, devwm_kev_fn fn, void *user);
/* wl stats (linux.c) */
const char *devwm_stats(void);
#endif
#endif
