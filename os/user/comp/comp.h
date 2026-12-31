/* comp.h -- dv-compositor's own interfaces (user/comp/).
 *
 * dv-compositor is the window manager, the compositor and the Wayland server
 * as a ring-3 program.  wm.c, wm_stats.c, wl_server.c and wl_keymap.c are
 * the kernel's old files built for ring 3 (with the toolkit, -DUI_BACKEND_WAYLAND
 * -DDV_COMPOSITOR); comp_sys.c gives them the kernel calls they used (the
 * screen, sockets, memfds, the session) over system calls and /dev/wm;
 * comp_main.c is the program: its loop, /dev/wm's events, the window list
 * the kernel mirrors; comp_shell.c is dv-shell's window half. */
#ifndef COMP_H
#define COMP_H
#include <stdint.h>
#include <stddef.h>
#include "dvsys.h"

struct ui_window;
struct input_event;
struct input_key;

/* comp_main.c */
extern int comp_wm_fd, comp_fb_fd;
void comp_send(uint32_t op, const void *p, uint32_t len);      /* a request to the kernel (/dev/wm) */
void comp_send2(uint32_t op, const void *a, uint32_t alen, const void *b, uint32_t blen);
void comp_wins_dirty(void);                                      /* the window list changed */
uint32_t comp_ext_handle(struct ui_window *w);                  /* the handle the kernel knows (its own for its windows) */
void *comp_int_handle(uint32_t h);                              /* a kernel-side handle -> ours (0: none) */
void comp_set_class(void *h, const char *app_id);               /* a Wayland window's app id (icons in the kernel) */
int  comp_prog_name(void *h, char *b, size_t cap);              /* Name= of that window's program (its .desktop file); 0: none */
void *comp_buf_map(int id, size_t bytes);                       /* a kernel buffer (devwm.h), mapped */
void comp_buf_unmap(void *p, size_t bytes);
int  comp_suspended(void);

/* comp_sys.c */
void comp_sys_init(void);
int  comp_fb_init(void);                                         /* /dev/fb: the back buffer */
void comp_present_flush(void);
void comp_cursor(int shape);                                     /* FBIO_CURSOR */
void comp_input_key_mods(uint16_t mods);
void comp_sess_event(const uint8_t *p, uint32_t len);            /* WME_SESS */
int  comp_sys_poll_fds(struct dv_pollfd *p, int max);           /* the Wayland sockets */
void comp_band_init(void);                                       /* the compose helpers (threads) */
/* multimon: the outputs set up again when the heads or outputs.conf change (programs stay); 1 when they did */
int  comp_outputs_reload(const char *why);
void comp_outputs_tick(void);                                    /* once a second from the loop */
int  comp_outputs_wait_ms(void);                                 /* the loop's longest wait while heads are on their way, or -1 */
void comp_relayout(int was_w, int was_h);                        /* comp_main.c: everything that follows the canvas's size */
void wm_relayout(void);                                          /* wm.c: the wallpaper's memory, windows on a gap, the pointer */
void gxa_relayout(void);                                         /* comp_gxa.c: the engine's scene is no longer the canvas */
void *gxa_scene_canvas(int w, int h);                            /* comp_gxa.c: a canvas of several screens the engine reaches, or 0 */
int  gxa_scene_release(void *p);                                 /* 1: p was that canvas (given back) */
int  comp_canvas_own(void);                                      /* comp_sys.c: 1 with several screens (the canvas is not the core's back buffer) */
void *comp_canvas_move(void *p);                                 /* the canvas copied to p and used from now on; the old one returned */
struct ui_theme;
void comp_theme_request(const struct ui_theme *t);               /* WMQ_THEME: the kernel sets and saves it */
struct image;
int  comp_wallgen(uint32_t accent, struct image *img, char *name, size_t cap);   /* machine-color: the built-in picture (comp_wallgen.c) */
struct usock;
struct pfile;
struct memfd;
int  usock_fd(struct usock *s);
/* the kernel's memfd calls, over mmap of the client's fd */
struct memfd *memfd_of(struct pfile *f);
uint64_t memfd_size(struct memfd *m);
const void *memfd_ptr(struct memfd *m, uint64_t off, uint64_t n);
int  memfd_read(struct memfd *m, uint64_t off, void *dst, uint64_t n);
struct memfd *memfd_unmapped(struct pfile *f);                   /* a fenced client's; only for memfd_size and memfd_rows */
void memfd_rows(struct memfd *m, uint64_t off, uint64_t step, void *dst, uint64_t dstep, uint64_t len, int rows);
int  usock_writer(struct usock *s);                              /* the process that wrote what usock_recv returned last; 0: not known */
struct pfile *memfd_kernel(const char *name, const void *data, size_t n);
struct pfile *memfd_rw(const char *name, size_t n, void **map);   /* screen-share: a memfd we write and a client reads; *map: ours */
extern uint64_t comp_presents;                                   /* screen-share: frames presented (comp_sys.c counts, wl_cast.h looks) */
void proc_pfile_get(struct pfile *f);
void proc_pfile_put(struct pfile *f);

/* wl_server.c */
void wl_server_start(void);
int  wl_step(uint32_t *wait_ms);                                 /* accept, read, dispatch, flush; 1: did work */
int  wl_poll_fds(struct dv_pollfd *p, int max);
/* Wayland connections at once.  It was 32: a new app was turned away ("wl: too many clients") and
 * closed at once.  Only the connected ones are polled (wl_poll_fds), so room that is not used costs nothing. */
#define WLC_MAX    128
int  wl_stats_text(char *b, int cap);
int  wl_log_ok(void);                                            /* wl_fence.h: 0: a fenced client's doing, and it has filled its share of the log */
void cast_tick(void);                                            /* wl_cast.h (screen-share): pictures for the streams, after a compose */
int  cast_wait_ms(void);                                         /* ... the loop's longest wait while one is due, or -1 */

/* wl_input.h: pointer locks, the client's pointer picture, side buttons, held keys */
struct ui_rect;
int  wl_pointer_event(const struct input_event *ie, int *x, int *y);   /* 1: a locked pointer's */
int  wl_pointer_locked(void);
void wl_side_buttons(struct ui_window *w, int x, int y, uint8_t changed, uint8_t down);
int  wl_cursor_of(struct ui_window *w);                          /* a kernel picture, -1 hidden, -2 not a client's */
void wl_key_state(const struct input_key *k);
void wl_key_sync(void);
int  wl_own_f1(struct ui_window *w);
void wl_input_suspend(void);                                     /* the rescue screen came */
void comp_ptr_put(void);                                         /* the kernel's pointer goes to wm_pointer()'s place */
int  comp_ptr_moving(void);                                      /* ... and is not there yet */
void comp_active(void);                                          /* somebody watches: the idle time starts again */

/* comp_shell.c */
void comp_shell_state(uint32_t state, uint32_t proto);           /* WME_SHELL */
void comp_shell_req(const uint8_t *p, uint32_t len);             /* WME_SHREQ */
void comp_shell_tick(void);
void comp_shell_screen(void);                                    /* the shell's screen: the primary output's size (multimon) */
void wm_refit_max(void);                                         /* wm.c, multimon-taskbar: maximised windows fill their work area again */
uint32_t comp_shell_deco_rev(struct ui_window *w);
void comp_shell_rescale(void);                                   /* a new display scale: title bars made again, all redrawn */
void comp_shell_ev(uint32_t op, const void *p, uint32_t len);   /* an event for dv-shell (WMQ_SHEV), while one is there */
/* wl_tray.h: programs' tray icons (dvtray.h) */
void comp_tray_shell(int up);                                    /* the shell came (its items again) or went */
void comp_tray_click(uint32_t id, int how, uint32_t cmd, int x, int y);   /* the owner clicked one (SH_WOP_TRAY) */

/* wm.c */
void wm_set_size(int w, int h);
void wm_clear_tick(void);                                         /* after each frame: what hides the window in use */
int  wm_was_clear(struct ui_window *w, int x, int y, int cw, int ch);     /* wl_clip.h, dv_screen_v1: for the last half second */
int  wm_fullscreen(struct ui_window *h, int on);                 /* 1 done, 0 done but no size from before, -1 nothing to do */
int  wm_pointer_in(struct ui_window *w);                         /* on w's content, with nothing being dragged */
int  wm_frame_set(struct ui_window *h, int on);                  /* deco-csd: the DeviOS frame on, or off (UI_WIN_NO_FRAME); 0 done */
int  wm_begin_grab(struct ui_window *h, int kind, int edges);    /* deco-csd: xdg_toplevel.move (1) / resize (2), 0 started */
extern int wm_open_behind;                                       /* 1: ui_window_open puts it under the window in use, which keeps the keyboard */
void wm_pointer_warp(int x, int y);
void wm_out_size(struct ui_window *h, int work, int *w, int *hh);   /* multimon: the size of the output h is on (0: the primary) */
void comp_kwin(const uint8_t *p, uint32_t len);                  /* WME_KWIN (comp_main.c) */
void comp_wop(const uint8_t *p, uint32_t len);                   /* WME_WOP (comp_main.c) */
int  wm_stats_rect(struct ui_rect *r);                           /* wm_stats.c: where the corner text is (0: none) */

/* comp_gxa.c: the scene's copies on the graphics chip (/dev/gfxaccel, kernel/gfxaccel.h) */
void gxa_init(void);                                             /* before wm_init: the pool for the wallpaper */
int  gxa_tick(void);                                             /* wm_tick: 1 when an engine came late */
int  gxa_ready(void);
void *gxa_alloc(size_t bytes);                                   /* pool memory the engine reaches, or 0 */
int  gxa_free(void *p);                                          /* 1: it was the pool's */
int  gxa_in_pool(const void *p, size_t bytes);
void gxa_begin(void);
int  gxa_add_copy(const uint32_t *src, int spitch, int sx, int sy, int dx, int dy, int w, int h);
int  gxa_run(void);                                              /* ops taken (a prefix), < 0 none */
int  gxa_sync(void);                                             /* < 0: draw the batch again with the CPU */
const char *gxa_engine(void);
extern int gxa_check_on, gxa_min_px;
extern uint64_t gxa_frames, gxa_rects, gxa_px, gxa_cpu_rects, gxa_refused, gxa_fails;

/* comp_ptr.c: the larger pointer an account asks for (docs/accounts.md "Simple desktop") */
int  comp_ptr_wanted(void);
extern int comp_ptr_force;                                       /* multimon: several outputs, ours always */
void comp_ptr_set(int x, int y, int shape);
void comp_ptr_off(void);
void comp_ptr_paint(uint32_t *bb, int stride, const struct ui_rect *r);
int  comp_ptr_hits(const struct ui_rect *r, struct ui_rect *t);
void comp_ptr_hold(int on);                                      /* screenshots: 1 out of the frames, 0 back */
int  comp_ptr_drawn(void);                                       /* remote screens: 1 while ours is in the frames */
int  comp_ptr_shape(int k, uint32_t *out, int *hot_x, int *hot_y);   /* remote screens: shape k's picture as shown now; its size */

/* comp_shot.c (screenshots, docs/screenshots.md): Print Screen; the picture is the next frame's, saved by a thread */
enum { SHOT_DESKTOP = 1, SHOT_SCREEN, SHOT_WINDOW };            /* every monitor, the pointer's, the window in use */
void comp_shot_take(int what);
void comp_shot_tick(void);                                       /* after wm_compose: the picture asked for, the toasts */
int  comp_shot_wait_ms(void);                                    /* the loop's longest wait while one is saved, or -1 */

extern int wm_ptr_shape;                                         /* wm.c: the pointer's shape now, -1 hidden */
#endif
