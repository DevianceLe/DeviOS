/* wl_server.c -- the Wayland server in the window
 * manager.  Ring-3 programs (Linux ELF programs, libdvui apps) connect to
 * /run/user/1000/wayland-0 or /run/user/0/wayland-0; each xdg_toplevel is
 * an ordinary wm.c window with the DeviOS frame, each xdg_popup a menu layer.
 *
 * MODEL
 *  - it runs in dv-compositor (ring 3), in its one loop
 *    (comp_main.c): wl_step accepts clients, reads their requests (usock_*
 *    over real sockets, comp_sys.c), dispatches them and flushes the events;
 *    the loop sleeps in poll() on the sockets (wl_poll_fds).  The window
 *    handlers (top_event) post events the same way.  Nothing here blocks.
 *  - The session manager is the kernel's (session.c): sess_* go there
 *    through /dev/wm (comp_sys.c), its calls come back as WME_SESS.
 *  - Buffers are copied at commit time (only the damaged rows) into the
 *    surface's own pixels, and released at once: clients need 2 buffers.
 *  - Frame callbacks are answered at most once per display frame (60 Hz)
 *    after the window drew the commit (or at once when nothing shows it).
 *  - The message tables (signatures) are written here by hand from the
 *    protocol XML: one string per request, one char per argument
 *    (i int, u uint, f fixed, s string, o object, n new_id, a array, h fd,
 *    '?' before a nullable one).
 *
 * MARKERS  wl: listening ...   wl: client N pid P   wl: toplevel "<t>" app <id> map WxH
 *          wl: popup N WxH at x,y   wl: popup done N   wl: client N gone (...)
 *          wl: error client N object ID code C: <message>
 *          (the windows log wm: open / ui: content like every other window) */
#include "ui_priv.h"
#include "wl.h"
#include "input.h"
#include "comp.h"
#include "comp_out.h"   /* multimon */
#include "lock.h"
#include "comp_sess.h"
#include "devwm.h"
#include "devshell.h"
#include "utf8cut.h"    /* titles cut at a character, not inside one */

/* the session manager's side of dv_session_v1
 * (sess_identify, sess_toplevel*, sess_ready, sess_keep_fd ...). */
#include "session.h"

/* wl_keymap.c */
extern const char wl_keymap_us[];
extern const unsigned wl_keymap_us_len;
int wl_hid_to_evdev(uint16_t hid);

#define WL_INCAP   16384
#define WL_GO_US   10000          /* microseconds a client gets in one go: then the others, the mouse and the
                                   * picture have their turn (a program that sends without a pause held up all for seconds) */
#define WL_OUTCAP  (256 * 1024)
#define WL_FDS     28
#define WL_IDMAX   65536u
#define WL_TOPS    64
#define WL_POPS    32
#define WL_ARGS    12
#define WL_SRVIDS  64
#define WL_SRVID0  0xFF000000u

#define ROLE_NONE    0
#define ROLE_XDG     1
#define ROLE_SUB     2
#define ROLE_CURSOR  3
#define ROLE_DND     4          /* a drag's icon (wl_dnd.h) */

struct wlc;
struct wlo;
struct wla {
    uint32_t u;                 /* i, u, f, o and n ids */
    const char *s;
    struct wlo *o;
    const void *ap; uint32_t an;
    struct pfile *f;            /* h: the handler sets it to 0 when it keeps it */
};
struct wli {
    const char *name;
    int nreq;
    const char *const *req;
    void (*dispatch)(struct wlc *c, struct wlo *o, int op, struct wla *a);
    void (*destroy)(struct wlo *o);
};
struct wlo {
    uint32_t id, uid;
    int ver;
    const struct wli *ifc;
    struct wlc *c;
    void *data;
    struct wlo *next;           /* the client's pointers / keyboards / outputs / dv_sessions, or a callback list */
};
struct wlc {
    int used, idx, pid, acct;                         /* acct: the session on the screen when it connected */
    struct usock *s;
    uint8_t in[WL_INCAP];
    int inlen;
    struct pfile *fdq[WL_FDS * 2];
    int nfdq;
    uint8_t *out;
    int outlen;
    struct pfile *ofd[WL_FDS];
    int nofd;
    struct wlo **objs;
    uint32_t nobjs;
    struct wlo *sobj[WL_SRVIDS];   /* ids the server hands out (0xFF000000 on) */
    int dead, closing;
    struct wlo *pointers, *keyboards, *outputs, *sessions;
    char app_id[64];
    uint32_t commits, frames, keys;
    int deco;                   /* bound a decoration manager */
    int kdedecos;               /* org_kde_kwin_server_decoration objects alive */
    uint32_t press_serial;      /* deco-csd: the serial of the last button press it was sent (xdg_toplevel.move/resize) */
    struct sess_client *sess;   /* the client, after identify */
    int nkeys;                  /* dv_session keys handed out */
    uint64_t held;              /* since when its next commit waits for the GPU (wl_dmabuf.c), 0 */
    uint64_t nudge;             /* its picture came after a hang: ask for a fresh one then (hang_nudge), 0 */
    int nudged;
    int clipctl, scrctl;        /* it runs dv-rcclip: may have ext-data-control; dv-builder: dv_screen_v1 (wl_clip.h) */
    int tasksctl;               /* it runs dv-tasks: may have dv_tasks_v1 (wl_tasks.h) */
    uint64_t pinged;            /* when it was sent the ping it has not answered (wl_tasks.h), 0 */
    uint64_t alive_t;           /* notresp: since when a click, key or close of the person waits for its pong (wl_tasks.h), 0 */
    int silent;                 /* notresp: "Not responding" said for that wait */
    /* wl_fence.h */
    int fenced, who;            /* made by a fenced program; the last other process that wrote to it */
    int64_t go;                 /* when this go began */
    int late;                   /* requests wait: its time in this go, or the fenced ones' together, is used up */
    int npools;                 /* fenced: pieces of picture memory it has with us */
    uint64_t input_ms, paste_ms;   /* when a click or key, a Ctrl+V or Shift+Insert went to its window */
    uint64_t show_ms;           /* discord-one: its starter asked that its window be shown (show_fence): one it shows soon may come to the front */
    uint64_t link_ms;           /* the click or key that has opened a web address already */
    uint64_t act_ms, full_ms, esc_ms;   /* the last click or key but Esc; the one that has filled the screen already; Esc is down since */
    int starter;                /* fenced, and a package's own (fence_known): the program that started it, */
    char known[48], kname[64], kpic[64];   /* the entry's id, name and picture; "": no package's */
};

/* ------------------------------------------------------------ surfaces */
struct wbuf_pool { int refs; struct pfile *f; struct memfd *m; int32_t size; int dma; struct wlc *fc; };   /* dma: a dma-buf (wl_dmabuf.c); fc: the fenced client it counts for */
struct wbuf { struct wlo *o; struct wbuf_pool *pool; int32_t off, w, h, stride; uint32_t fmt; };
struct wxs;
#define WR_MAX 64
struct wregion { int n; struct ui_rect r[WR_MAX]; };      /* a wl_region, its rectangles disjoint (wl_input.h) */
struct wsurf {
    struct wlo *o;
    int vchanged;               /* viewport / geometry changed since the last commit */
    /* pending */
    int p_attach, p_null;
    uint32_t p_bid, p_buid;
    struct ui_rect p_dmg, p_bdmg;
    int p_hasdmg, p_hasbdmg;
    struct wlo *p_frames;
    int p_scale;                /* 0 = unchanged */
    /* current */
    uint32_t *px;               /* bw x bh premultiplied ARGB */
    int bw, bh, alpha, has;
    int fmt_a;                  /* the buffer's format has alpha; alpha: and it counts (surf_solid) */
    struct wregion op, p_op;    /* the opaque region, surface-local */
    int p_hasop;
    int opaque;                 /* every pixel of px has alpha 255 (or the format has none) */
    uint8_t *tm;                /* per 32x32 tile of px, 1 = every pixel opaque (tmw x tmh) */
    int tmw, tmh;
    int scale;
    int vp_w, vp_h;             /* wp_viewport destination, 0 = none */
    int vs_x, vs_y, vs_w, vs_h; /* its source in the buffer (24.8 fixed), vs_w 0 = all of it */
    struct wlo *frames;
    int painted;
    uint64_t commit_ms;
    /* role */
    int role;
    struct wxs *xs;
    struct wsurf *parent, *subs, *sib;
    int sx, sy;
    struct wlo *subo, *vpo;     /* its wl_subsurface and wp_viewport objects */
    struct wlo *fso;            /* scaling: its wp_fractional_scale_v1 */
};
struct wpos { int w, h; struct ui_rect ar; uint32_t anchor, gravity, cadj; int ox, oy; };
struct wtop;
struct wpop;
struct wxs {
    struct wlo *o;
    struct wsurf *s;
    struct wtop *top;
    struct wpop *pop;
    uint32_t serial;
    int initial_done;
    struct ui_rect geom;
    int geom_set;
    uint32_t acked;             /* the last configure the client acknowledged */
};
struct wtop {
    int used;
    struct wlo *o;
    struct wxs *xs;
    ui_window *win;
    char title[64], app_id[64];
    int min_w, min_h, max_w, max_h;
    ui_window *parent;
    int self_resize, active, mapped_once;
    int key_sent;
    int sess_asked;             /* sess_toplevel called */
    ui_window *ghost;           /* the session's ghost window this toplevel takes over */
    int want_w, want_h;         /* the first configure's size (a ghost's) */
    int orphan;                 /* the client is gone: the window keeps its last picture */
    int xdeco;                  /* has a zxdg_toplevel_decoration */
    int xmode;                  /* deco-csd: the mode it asked for there: 0 none (unset), 1 client-side, 2 server-side */
    int csd;                    /* deco-csd: it draws its own title bar: its window has no DeviOS frame */
    uint64_t title_ms;          /* sweep3: when its title was last logged; title_due: a newer one waits (title_tick) */
    int title_due;
    uint32_t *opx;
    int ow, oh;
    int fs;                     /* the client asked for the whole screen */
    uint32_t fs_serial;         /* the configure a change of fs sent: older sizes do not count */
    int nudge_h;                /* hang_nudge's: the height to go back to, 0 */
    int waits;                  /* a fenced client's: too many opened just now, it opens later (fence_tick) */
    uint64_t refocus_ms;        /* activate_again took the focus from it; it gets it back at this time (refocus_tick) */
};
struct wpop {
    int used;
    struct wlo *o;
    struct wxs *xs;
    struct wxs *parent;
    struct wpos pos;
    struct ui_layer *L;
    int x, y;                   /* screen position of the window geometry's origin */
    int grab;
    uint64_t shown_ms;          /* when its layer first showed (a fenced client's popup takes no press before 300 ms) */
};

static struct wlc clients[WLC_MAX];
static struct wtop tops[WL_TOPS];
static struct wpop pops[WL_POPS];
static struct usock *lsock[2];
static struct pfile *keymap_f;
static uint32_t serial_n = 1, uid_n = 1;
static int wl_debug;
static struct wsurf *ptr_focus, *kbd_focus;
static uint32_t last_mods_dep = 0xFFFFFFFF, last_mods_lock;
static uint8_t swallow_btn;
static uint64_t frame_t0;
static int wl_up;

static uint32_t next_serial(void) { return serial_n++; }
static uint32_t now32(void) { return (uint32_t)clock_ms(); }

/* ------------------------------------------------------------ interface tables */
static void d_display(struct wlc *, struct wlo *, int, struct wla *);
static void d_registry(struct wlc *, struct wlo *, int, struct wla *);
#define OUT_GLOBAL 1000u                                  /* multimon: wl_output globals of outputs 1.. */
static void d_compositor(struct wlc *, struct wlo *, int, struct wla *);
static void d_surface(struct wlc *, struct wlo *, int, struct wla *);
static void d_region(struct wlc *, struct wlo *, int, struct wla *);
static void d_subcomp(struct wlc *, struct wlo *, int, struct wla *);
static void d_subsurf(struct wlc *, struct wlo *, int, struct wla *);
static void d_shm(struct wlc *, struct wlo *, int, struct wla *);
static void d_pool(struct wlc *, struct wlo *, int, struct wla *);
static void d_buffer(struct wlc *, struct wlo *, int, struct wla *);
static void d_output(struct wlc *, struct wlo *, int, struct wla *);
static void d_seat(struct wlc *, struct wlo *, int, struct wla *);
static void d_pointer(struct wlc *, struct wlo *, int, struct wla *);
static void d_release0(struct wlc *, struct wlo *, int, struct wla *);
static void d_wmbase(struct wlc *, struct wlo *, int, struct wla *);
static void d_positioner(struct wlc *, struct wlo *, int, struct wla *);
static void d_xsurf(struct wlc *, struct wlo *, int, struct wla *);
static void d_toplevel(struct wlc *, struct wlo *, int, struct wla *);
static void d_popup(struct wlc *, struct wlo *, int, struct wla *);
static void d_decomgr(struct wlc *, struct wlo *, int, struct wla *);
static void d_deco(struct wlc *, struct wlo *, int, struct wla *);
static void d_ddm(struct wlc *, struct wlo *, int, struct wla *);
static void d_dsource(struct wlc *, struct wlo *, int, struct wla *);
static void d_ddevice(struct wlc *, struct wlo *, int, struct wla *);
static void d_viewporter(struct wlc *, struct wlo *, int, struct wla *);
static void d_viewport(struct wlc *, struct wlo *, int, struct wla *);
static void d_fsmgr(struct wlc *, struct wlo *, int, struct wla *);      /* scaling: wp_fractional_scale_v1 */
static void d_fscale(struct wlc *, struct wlo *, int, struct wla *);
static void d_session(struct wlc *, struct wlo *, int, struct wla *);
static void d_shell(struct wlc *, struct wlo *, int, struct wla *);
static void d_kdemgr(struct wlc *, struct wlo *, int, struct wla *);
static void d_kdedeco(struct wlc *, struct wlo *, int, struct wla *);
static void d_shapemgr(struct wlc *, struct wlo *, int, struct wla *);
static void d_shapedev(struct wlc *, struct wlo *, int, struct wla *);
static void d_dmabuf(struct wlc *, struct wlo *, int, struct wla *);       /* wl_dmabuf.c */
static void d_dmaparams(struct wlc *, struct wlo *, int, struct wla *);
static void d_dmafeedback(struct wlc *, struct wlo *, int, struct wla *);

static void x_surface(struct wlo *);
static void x_subsurf(struct wlo *);
static void x_pool(struct wlo *);
static void x_buffer(struct wlo *);
static void x_listed(struct wlo *);
static void x_positioner(struct wlo *);
static void x_xsurf(struct wlo *);
static void x_toplevel(struct wlo *);
static void x_popup(struct wlo *);
static void x_viewport(struct wlo *);
static void x_fscale(struct wlo *);
static void x_kfree(struct wlo *);
static void x_dmaparams(struct wlo *);
static void x_dsource(struct wlo *);
static void x_ddevice(struct wlo *);

#define N(a) ((int)(sizeof(a) / sizeof((a)[0])))
static const char *const r_display[] = { "n", "n" };
static const char *const r_registry[] = { "usun" };
static const char *const r_compositor[] = { "n", "n" };
static const char *const r_surface[] = { "", "?oii", "iiii", "n", "?o", "?o", "", "i", "i", "iiii", "ii" };
static const char *const r_region[] = { "", "iiii", "iiii" };
static const char *const r_subcomp[] = { "", "noo" };
static const char *const r_subsurf[] = { "", "ii", "o", "o", "", "" };
static const char *const r_shm[] = { "nhi", "" };
static const char *const r_pool[] = { "niiiiu", "", "i" };
static const char *const r_buffer[] = { "" };
static const char *const r_output[] = { "" };
static const char *const r_seat[] = { "n", "n", "n", "" };
static const char *const r_pointer[] = { "u?oii", "" };
static const char *const r_one[] = { "" };
static const char *const r_wmbase[] = { "", "n", "no", "u" };
static const char *const r_positioner[] = { "", "ii", "iiii", "u", "u", "u", "ii", "", "ii", "u" };
static const char *const r_xsurf[] = { "", "n", "n?oo", "iiii", "u" };
static const char *const r_toplevel[] = { "", "?o", "s", "s", "ouii", "ou", "ouu", "ii", "ii", "", "", "?o", "", "" };
static const char *const r_popup[] = { "", "ou", "ou" };
static const char *const r_decomgr[] = { "", "no" };
static const char *const r_deco[] = { "", "u", "" };
static const char *const r_ddm[] = { "n", "no" };
static const char *const r_dsource[] = { "s", "", "u" };
static const char *const r_ddevice[] = { "?oo?ou", "?ou", "" };
static const char *const r_viewporter[] = { "", "no" };
static const char *const r_viewport[] = { "", "ffff", "ii" };
static const char *const r_fsmgr[] = { "", "no" };
static const char *const r_session[] = { "s", "os", "u", "sh", "sss", "ss", "", "" };     /* 6, version 2: 7, version 3: show_fence (discord-one) */
static const char *const r_shell[] = { "s", "s", "", "s" };
static const char *const r_kdemgr[] = { "no" };
static const char *const r_kdedeco[] = { "", "u" };
static const char *const r_shapemgr[] = { "", "no", "no" };
static const char *const r_shapedev[] = { "", "uu" };
static const char *const r_dmabuf[] = { "", "n", "n", "no" };
static const char *const r_dmaparams[] = { "", "huuuuu", "iiuu", "niiuu" };

static const struct wli I_display = { "wl_display", N(r_display), r_display, d_display, 0 };
static const struct wli I_registry = { "wl_registry", N(r_registry), r_registry, d_registry, 0 };
static const struct wli I_callback = { "wl_callback", 0, 0, 0, 0 };
static const struct wli I_compositor = { "wl_compositor", N(r_compositor), r_compositor, d_compositor, 0 };
static const struct wli I_surface = { "wl_surface", N(r_surface), r_surface, d_surface, x_surface };
static const struct wli I_region = { "wl_region", N(r_region), r_region, d_region, x_kfree };
static const struct wli I_subcomp = { "wl_subcompositor", N(r_subcomp), r_subcomp, d_subcomp, 0 };
static const struct wli I_subsurf = { "wl_subsurface", N(r_subsurf), r_subsurf, d_subsurf, x_subsurf };
static const struct wli I_shm = { "wl_shm", N(r_shm), r_shm, d_shm, 0 };
static const struct wli I_pool = { "wl_shm_pool", N(r_pool), r_pool, d_pool, x_pool };
static const struct wli I_buffer = { "wl_buffer", N(r_buffer), r_buffer, d_buffer, x_buffer };
static const struct wli I_output = { "wl_output", N(r_output), r_output, d_output, x_listed };
static const struct wli I_seat = { "wl_seat", N(r_seat), r_seat, d_seat, 0 };
static const struct wli I_pointer = { "wl_pointer", N(r_pointer), r_pointer, d_pointer, x_listed };
static const struct wli I_keyboard = { "wl_keyboard", N(r_one), r_one, d_release0, x_listed };
static const struct wli I_touch = { "wl_touch", N(r_one), r_one, d_release0, 0 };
static const struct wli I_wmbase = { "xdg_wm_base", N(r_wmbase), r_wmbase, d_wmbase, 0 };
static const struct wli I_positioner = { "xdg_positioner", N(r_positioner), r_positioner, d_positioner, x_positioner };
static const struct wli I_xsurf = { "xdg_surface", N(r_xsurf), r_xsurf, d_xsurf, x_xsurf };
static const struct wli I_toplevel = { "xdg_toplevel", N(r_toplevel), r_toplevel, d_toplevel, x_toplevel };
static const struct wli I_popup = { "xdg_popup", N(r_popup), r_popup, d_popup, x_popup };
static const struct wli I_decomgr = { "zxdg_decoration_manager_v1", N(r_decomgr), r_decomgr, d_decomgr, 0 };
static const struct wli I_deco = { "zxdg_toplevel_decoration_v1", N(r_deco), r_deco, d_deco, 0 };
static const struct wli I_ddm = { "wl_data_device_manager", N(r_ddm), r_ddm, d_ddm, 0 };
static const struct wli I_dsource = { "wl_data_source", N(r_dsource), r_dsource, d_dsource, x_dsource };
static const struct wli I_ddevice = { "wl_data_device", N(r_ddevice), r_ddevice, d_ddevice, x_ddevice };
static const struct wli I_viewporter = { "wp_viewporter", N(r_viewporter), r_viewporter, d_viewporter, 0 };
static const struct wli I_viewport = { "wp_viewport", N(r_viewport), r_viewport, d_viewport, x_viewport };
static const struct wli I_fsmgr = { "wp_fractional_scale_manager_v1", N(r_fsmgr), r_fsmgr, d_fsmgr, 0 };
static const struct wli I_fscale = { "wp_fractional_scale_v1", N(r_one), r_one, d_fscale, x_fscale };
static const struct wli I_session = { "dv_session_v1", N(r_session), r_session, d_session, x_listed };
static const struct wli I_shell = { "dv_shell_v1", N(r_shell), r_shell, d_shell, 0 };
static const struct wli I_kdemgr = { "org_kde_kwin_server_decoration_manager", N(r_kdemgr), r_kdemgr, d_kdemgr, 0 };
static const struct wli I_kdedeco = { "org_kde_kwin_server_decoration", N(r_kdedeco), r_kdedeco, d_kdedeco, 0 };
static const struct wli I_shapemgr = { "wp_cursor_shape_manager_v1", N(r_shapemgr), r_shapemgr, d_shapemgr, 0 };
static const struct wli I_shapedev = { "wp_cursor_shape_device_v1", N(r_shapedev), r_shapedev, d_shapedev, 0 };
static const struct wli I_dmabuf = { "zwp_linux_dmabuf_v1", N(r_dmabuf), r_dmabuf, d_dmabuf, 0 };
static const struct wli I_dmaparams = { "zwp_linux_buffer_params_v1", N(r_dmaparams), r_dmaparams, d_dmaparams, x_dmaparams };
static const struct wli I_dmafeedback = { "zwp_linux_dmabuf_feedback_v1", N(r_one), r_one, d_dmafeedback, 0 };

static void bind_output(struct wlc *c, struct wlo *o);
static void bind_seat(struct wlc *c, struct wlo *o);
static void bind_shm(struct wlc *c, struct wlo *o);
static void bind_kdemgr(struct wlc *c, struct wlo *o);
static void bind_dmabuf(struct wlc *c, struct wlo *o);
static int dmabuf_there(void);
static int dmabuf_hold(struct wlc *c, struct wsurf *s);
static void bind_deco(struct wlc *c, struct wlo *o) { (void)o; c->deco = 1; }
static void bind_session(struct wlc *c, struct wlo *o) { o->next = c->sessions; c->sessions = o; }
static void bind_cast(struct wlc *c, struct wlo *o);        /* wl_cast.h */

/* wl_input.h: for games */
extern const struct wli I_relmgr, I_conmgr, I_inhmgr;
extern const struct wli I_dcmgr, I_scr;                      /* wl_clip.h: for dv-rcclip, for dv-builder only (global_there) */
extern const struct wli I_tasks;                             /* wl_tasks.h: for dv-tasks only */
extern const struct wli I_cast;                              /* wl_cast.h: screen-share, for fenced programs only */
extern const struct wli I_tray;                              /* wl_tray.h: programs' icons in the taskbar's tray */
static int cap_conf(int now);

struct wlg { const struct wli *ifc; int version; void (*bind)(struct wlc *c, struct wlo *o); };
static const struct wlg globals[] = {
    { &I_compositor, 5, 0 },
    { &I_subcomp, 1, 0 },
    { &I_shm, 1, bind_shm },
    { &I_output, 4, bind_output },
    { &I_seat, 7, bind_seat },
    { &I_wmbase, 5, 0 },
    { &I_decomgr, 1, bind_deco },
    { &I_ddm, 3, 0 },
    { &I_viewporter, 1, 0 },
    { &I_session, 3, bind_session },                    /* 2: activate_again; 3: show_fence */
    { &I_shell, 1, 0 },
    { &I_kdemgr, 1, bind_kdemgr },
    { &I_shapemgr, 1, 0 },
    { &I_dmabuf, 4, bind_dmabuf },
    { &I_relmgr, 1, 0 },
    { &I_conmgr, 1, 0 },
    { &I_inhmgr, 1, 0 },
    { &I_dcmgr, 1, 0 },
    { &I_scr, 1, 0 },
    { &I_tasks, 1, 0 },
    { &I_fsmgr, 1, 0 },                                   /* scaling: announced only while the scale is not 100 */
    { &I_cast, 1, bind_cast },                                    /* screen-share: fenced clients only (wl_cast.h) */
    { &I_tray, 1, 0 },                                    /* tray icons (dvtray.h) */
};

#include "wl_fence.h"

/* ------------------------------------------------------------ message counts */
/* requests in and events out by interface and opcode, for the cpu0 report:
 * what a client and the compositor are saying to each other while CPU 0 is busy */
static struct { const char *name; uint16_t op, ev; uint32_t n; } wst[48];
static uint32_t wst_flush, wst_reads, wst_loops, wst_work, wst_tmo, wst_kick;
static void wst_add(const char *name, int op, int ev)
{
    for (int i = 0; i < 48; i++) {
        if (wst[i].name == name && wst[i].op == op && wst[i].ev == ev) { wst[i].n++; return; }
        if (!wst[i].name) { wst[i].name = name; wst[i].op = (uint16_t)op; wst[i].ev = (uint16_t)ev; wst[i].n = 1; return; }
    }
}
/* "wl: in wl_surface.6 812, ... out wl_callback.0 300 ...; sends N reads N" (top 12), then cleared */
int wl_stats_text(char *b, int cap)
{
    int l = 0, used[48] = { 0 };
    for (int k = 0; k < 12 && l < cap - 48; k++) {
        int best = -1;
        for (int i = 0; i < 48; i++)
            if (wst[i].name && !used[i] && (best < 0 || wst[i].n > wst[best].n)) best = i;
        if (best < 0) break;
        used[best] = 1;
        l += ksnprintf(b + l, (size_t)(cap - l), " %s %s.%u %u", wst[best].ev ? "out" : "in",
                       wst[best].name, wst[best].op, wst[best].n);
    }
    l += ksnprintf(b + l, (size_t)(cap - l), "; sends %u reads %u; loop %u: work %u, timer %u, woken %u",
                   wst_flush, wst_reads, wst_loops, wst_work, wst_tmo, wst_kick);
    memset(wst, 0, sizeof wst);
    wst_flush = wst_reads = wst_loops = wst_work = wst_tmo = wst_kick = 0;
    return l;
}

/* ------------------------------------------------------------ events out */
static void wl_error(struct wlc *c, uint32_t id, uint32_t code, const char *msg);
static struct wlo *obj_get(struct wlc *c, uint32_t id);

/* sig: u i f (uint32_t), s (const char *, 0 = null), o n (uint32_t id),
 * a (const void *, uint32_t bytes), h (struct pfile *, referenced here) */
static void post(struct wlc *c, uint32_t id, int op, const char *sig, ...)
{
    if (!c->used || c->closing || c->dead == 2) return;
    __builtin_va_list ap;
    __builtin_va_start(ap, sig);
    uint8_t msg[1024];
    int n = 8;
    for (const char *p = sig; *p; p++) {
        uint32_t v;
        const char *s;
        const void *ar;
        struct pfile *f;
        switch (*p) {
        case 's':
            s = __builtin_va_arg(ap, const char *);
            if (!s && n + 4 <= (int)sizeof msg) { v = 0; memcpy(msg + n, &v, 4); n += 4; break; }
            v = s ? (uint32_t)strlen(s) + 1 : sizeof msg;
            if (n + 4 + (int)((v + 3) & ~3u) > (int)sizeof msg) { __builtin_va_end(ap); return; }
            memcpy(msg + n, &v, 4);
            memset(msg + n + 4 + ((v - 1) & ~3u), 0, 4);
            memcpy(msg + n + 4, s, v);
            n += 4 + (int)((v + 3) & ~3u);
            break;
        case 'a':
            ar = __builtin_va_arg(ap, const void *);
            v = __builtin_va_arg(ap, uint32_t);
            if (n + 4 + (int)((v + 3) & ~3u) > (int)sizeof msg) { __builtin_va_end(ap); return; }
            memcpy(msg + n, &v, 4);
            if (v) { memset(msg + n + 4 + ((v - 1) & ~3u), 0, 4); memcpy(msg + n + 4, ar, v); }
            n += 4 + (int)((v + 3) & ~3u);
            break;
        case 'h':
            f = __builtin_va_arg(ap, struct pfile *);
            if (c->nofd < WL_FDS && f) { proc_pfile_get(f); c->ofd[c->nofd++] = f; }
            break;
        default:
            v = __builtin_va_arg(ap, uint32_t);
            if (n + 4 > (int)sizeof msg) { __builtin_va_end(ap); return; }
            memcpy(msg + n, &v, 4);
            n += 4;
            break;
        }
    }
    __builtin_va_end(ap);
    uint32_t h0 = id, h1 = ((uint32_t)n << 16) | (uint32_t)op;
    memcpy(msg, &h0, 4);
    memcpy(msg + 4, &h1, 4);
    if (c->outlen + n > WL_OUTCAP) {
        if (!c->dead) klog(KLOG_WARN, "wl: client %d does not read its events: disconnected", c->idx);
        c->dead = 2;
        return;
    }
    memcpy(c->out + c->outlen, msg, (size_t)n);
    c->outlen += n;
    struct wlo *to = obj_get(c, id);
    wst_add(to ? to->ifc->name : "?", op, 1);
}

static void flush(struct wlc *c)
{
    while (c->used && c->outlen && c->dead != 2) {
        int room = usock_room(c->s);
        if (room <= 0) return;
        int n = c->outlen < room ? c->outlen : room;
        long r = usock_send(c->s, c->out, (size_t)n, c->ofd, c->nofd);
        if (r == -EAGAIN) return;
        if (r <= 0) { c->dead = 2; return; }
        n = (int)r;                                       /* a socket takes part of it */
        wst_flush++;
        for (int i = 0; i < c->nofd; i++) proc_pfile_put(c->ofd[i]);
        c->nofd = 0;
        memmove(c->out, c->out + n, (size_t)(c->outlen - n));
        c->outlen -= n;
    }
}

static void wl_error(struct wlc *c, uint32_t id, uint32_t code, const char *msg)
{
    if (c->dead) return;
    klog(KLOG_WARN, "wl: error client %d object %u code %u: %s", c->idx, id, code, msg);
    post(c, 1, 0, "ous", id, code, msg);
    c->dead = 1;
}

/* ------------------------------------------------------------ objects */
static struct wlo *obj_get(struct wlc *c, uint32_t id)
{
    if (id >= WL_SRVID0) return id - WL_SRVID0 < WL_SRVIDS ? c->sobj[id - WL_SRVID0] : 0;
    return id && id < c->nobjs ? c->objs[id] : 0;
}

static struct wlo *obj_new(struct wlc *c, uint32_t id, const struct wli *ifc, int ver, void *data)
{
    if (!id || id >= (c->fenced ? FC_IDS : WL_IDMAX)) { wl_error(c, 1, 0, "new id out of range"); return 0; }
    if (id >= c->nobjs) {
        uint32_t n = c->nobjs ? c->nobjs : 64;
        while (n <= id) n *= 2;
        struct wlo **t = kzalloc(n * sizeof *t);
        if (!t) { wl_error(c, 1, 2, "out of memory"); return 0; }
        if (c->objs) { memcpy(t, c->objs, c->nobjs * sizeof *t); kmfree(c->objs); }
        c->objs = t;
        c->nobjs = n;
    }
    if (c->objs[id]) { wl_error(c, 1, 0, "new id in use"); return 0; }
    struct wlo *o = kzalloc(sizeof *o);
    if (!o) { wl_error(c, 1, 2, "out of memory"); return 0; }
    o->id = id;
    o->uid = uid_n++;
    o->ifc = ifc;
    o->ver = ver;
    o->c = c;
    o->data = data;
    c->objs[id] = o;
    return o;
}

/* an object the server makes (a wl_data_offer); 0: too many alive */
static struct wlo *obj_new_srv(struct wlc *c, const struct wli *ifc, int ver, void *data)
{
    for (uint32_t i = 0; i < WL_SRVIDS; i++) {
        if (c->sobj[i]) continue;
        struct wlo *o = kzalloc(sizeof *o);
        if (!o) return 0;
        o->id = WL_SRVID0 + i;
        o->uid = uid_n++;
        o->ifc = ifc;
        o->ver = ver;
        o->c = c;
        o->data = data;
        c->sobj[i] = o;
        return o;
    }
    return 0;
}

static void obj_destroy(struct wlo *o)
{
    struct wlc *c = o->c;
    if (o->ifc->destroy) o->ifc->destroy(o);
    if (o->id < c->nobjs && c->objs[o->id] == o) c->objs[o->id] = 0;
    if (o->id >= WL_SRVID0) c->sobj[o->id - WL_SRVID0] = 0;
    else post(c, 1, 1, "u", o->id);                      /* wl_display.delete_id */
    kmfree(o);
}

static void list_unlink(struct wlo **head, struct wlo *o)
{
    for (struct wlo **p = head; *p; p = &(*p)->next)
        if (*p == o) { *p = o->next; return; }
}
static void x_listed(struct wlo *o)
{
    struct wlc *c = o->c;
    list_unlink(&c->pointers, o);
    list_unlink(&c->keyboards, o);
    list_unlink(&c->outputs, o);
    list_unlink(&c->sessions, o);
}
static void x_kfree(struct wlo *o) { kmfree(o->data); o->data = 0; }

/* ------------------------------------------------------------ requests in */
static int parse(struct wlc *c, const char *sig, const uint8_t *p, int len, struct wla *a, int *na, int *fdi)
{
    int n = 0, off = 0, nullable = 0;
    for (const char *s = sig; *s; s++) {
        if (*s == '?') { nullable = 1; continue; }
        if (n >= WL_ARGS) return -1;
        struct wla *x = &a[n++];
        memset(x, 0, sizeof *x);
        if (*s == 'h') {
            if (*fdi >= c->nfdq) { wl_error(c, 1, 1, "missing fd"); return -1; }
            x->f = c->fdq[(*fdi)++];
            nullable = 0;
            continue;
        }
        if (off + 4 > len) { wl_error(c, 1, 1, "message too short"); return -1; }
        uint32_t v;
        memcpy(&v, p + off, 4);
        off += 4;
        x->u = v;
        if (*s == 's' || *s == 'a') {
            uint32_t pad = (v + 3) & ~3u;
            if (v > (uint32_t)(len - off) || pad > (uint32_t)(len - off)) { wl_error(c, 1, 1, "bad length"); return -1; }
            if (*s == 's') {
                if (!v) { if (!nullable) { wl_error(c, 1, 1, "null string"); return -1; } x->s = 0; }
                else {
                    if (p[off + v - 1]) { wl_error(c, 1, 1, "string not terminated"); return -1; }
                    x->s = (const char *)p + off;
                }
            } else { x->ap = p + off; x->an = v; }
            off += (int)pad;
        } else if (*s == 'o') {
            if (!v) { if (!nullable) { wl_error(c, 1, 1, "null object"); return -1; } }
            else if (!(x->o = obj_get(c, v))) { wl_error(c, v, 0, "unknown object"); return -1; }
        } else if (*s == 'n') {
            if (!v || v >= 0xFF000000u || obj_get(c, v)) { wl_error(c, 1, 0, "bad new id"); return -1; }
        }
        nullable = 0;
    }
    *na = n;
    return 0;
}

static void dispatch_all(struct wlc *c)
{
    int pos = 0;
    int64_t t0 = (int64_t)clock_us(), left = c->fenced ? fence_time() : c->go + WL_GO_US - t0;
    while (!c->dead && c->inlen - pos >= 8) {
        uint32_t id, h1;
        memcpy(&id, c->in + pos, 4);
        memcpy(&h1, c->in + pos + 4, 4);
        int size = (int)(h1 >> 16), op = (int)(h1 & 0xFFFF);
        if (size < 8 || (size & 3) || size > 4096) { wl_error(c, 1, 1, "bad message size"); break; }
        if (c->inlen - pos < size) break;
        if ((int64_t)clock_us() - t0 >= left) { c->late = 1; break; }     /* the rest of the desktop is next */
        struct wlo *o = obj_get(c, id);
        if (!o) { wl_error(c, id, 0, "unknown object"); break; }
        if (op >= o->ifc->nreq || !o->ifc->dispatch) { wl_error(c, id, 1, "bad opcode"); break; }
        if (o->ifc == &I_surface && op == 6 && dmabuf_hold(c, o->data)) break;     /* the GPU still draws the picture */
        struct wla a[WL_ARGS];
        int na = 0, fdi = 0;
        if (parse(c, o->ifc->req[op], c->in + pos + 8, size - 8, a, &na, &fdi)) break;
        if (wl_debug) klog(KLOG_INFO, "wl: c%d %s@%u.%d", c->idx, o->ifc->name, id, op);
        wst_add(o->ifc->name, op, 0);
        o->ifc->dispatch(c, o, op, a);
        for (int i = 0; i < na; i++) if (a[i].f) proc_pfile_put(a[i].f);
        memmove(c->fdq, c->fdq + fdi, (size_t)(c->nfdq - fdi) * sizeof c->fdq[0]);
        c->nfdq -= fdi;
        pos += size;
    }
    if (pos) { memmove(c->in, c->in + pos, (size_t)(c->inlen - pos)); c->inlen -= pos; }
    if (c->fenced) fence_us -= (int64_t)clock_us() - t0;
}

/* ------------------------------------------------------------ display scale (branch scaling)
 * The compositor works in screen pixels; what a client sees is LOGICAL (surface) pixels: screen pixels * 100 / the
 * session's scale (ui_scale(), percent).  Everything here stays in screen pixels: a client's sizes and places are
 * converted where they come in (window geometry, min/max size, subsurface places, viewport destinations, popup
 * placement, regions, pointer hints), ours where they go out (configure sizes, popup places, pointer positions).
 * A surface's size on the screen is its logical size (viewport destination, else buffer / buffer_scale) times the
 * scale; a buffer of exactly that size is copied 1:1 (Firefox, GTK 4, Qt 6 with wp_fractional_scale_v1 and the
 * viewporter, our own toolkit apps, buffer_scale 2 at 200 %), any other is scaled (paint_scaled, pop_draw: the
 * fallback for programs that know no scale).  At 100 every conversion is the number itself and nothing new is
 * announced. */
static int wsc = 100;                                     /* the scale the clients were told, percent */
static int sp(int v)                                      /* logical -> screen pixels, rounded half away from 0 */
{
    if (wsc == 100) return v;
    int64_t t = (int64_t)v * wsc;
    return (int)(t >= 0 ? (t + 50) / 100 : -((-t + 50) / 100));
}
static int ls(int v)                                      /* screen -> logical pixels, rounded */
{
    if (wsc == 100) return v;
    int64_t t = (int64_t)v * 100;
    return (int)(t >= 0 ? (t + wsc / 2) / wsc : -((-t + wsc / 2) / wsc));
}
static uint32_t lfix(int v)                               /* screen pixels -> wl_fixed logical (fractions kept) */
{
    return wsc == 100 ? (uint32_t)(v * 256) : (uint32_t)(int32_t)((int64_t)v * 25600 / wsc);
}
static void region_sp(struct wregion *g)                  /* a region from a client, in screen pixels */
{
    if (wsc == 100) return;
    for (int i = 0; i < g->n; i++) {
        int x0 = sp(g->r[i].x), y0 = sp(g->r[i].y), x1 = sp(g->r[i].x + g->r[i].w), y1 = sp(g->r[i].y + g->r[i].h);
        g->r[i] = (struct ui_rect){ x0, y0, x1 - x0, y1 - y0 };
    }
}

/* ------------------------------------------------------------ helpers */
static struct wsurf *surf_of(struct wlo *o) { return o && o->ifc == &I_surface ? o->data : 0; }
/* a surface's size on the screen (vp_w, vp_h are kept in screen pixels) */
static int surf_lw(struct wsurf *s) { return s->vp_w ? s->vp_w : s->vs_w ? sp((s->vs_w + 255) >> 8) : sp(s->bw / (s->scale > 0 ? s->scale : 1)); }
static int surf_lh(struct wsurf *s) { return s->vp_h ? s->vp_h : s->vs_w ? sp((s->vs_h + 255) >> 8) : sp(s->bh / (s->scale > 0 ? s->scale : 1)); }
static struct wsurf *surf_root(struct wsurf *s)
{
    int guard = 0;
    while (s->parent && guard++ < 64) s = s->parent;
    return s;
}
/* the root surface's position of s (sum of subsurface offsets) */
static void surf_offset(struct wsurf *s, int *x, int *y)
{
    *x = 0; *y = 0;
    int guard = 0;
    while (s->parent && guard++ < 64) { *x += s->sx; *y += s->sy; s = s->parent; }
}
static struct wtop *top_of_win(ui_window *w)
{
    for (int i = 0; i < WL_TOPS; i++) if (tops[i].used && tops[i].win == w) return &tops[i];
    return 0;
}

/* the surface position of a window's content origin: its window geometry, less the
 * black borders of a client whose picture is smaller than the screen it fills */
static void top_off(struct wtop *t, int *gx, int *gy)
{
    struct wxs *xs = t->xs;
    struct wsurf *s = xs ? xs->s : 0;
    struct ui_window *w = t->win ? wm_win(t->win) : 0;
    *gx = xs && xs->geom_set ? xs->geom.x : 0;
    *gy = xs && xs->geom_set ? xs->geom.y : 0;
    if (!s || !w || !(w->flags & UI_WIN_FULLSCREEN)) return;
    int sw = xs->geom_set ? xs->geom.w : surf_lw(s), sh = xs->geom_set ? xs->geom.h : surf_lh(s);
    if (sw < w->cw) *gx -= (w->cw - sw) / 2;
    if (sh < w->ch) *gy -= (w->ch - sh) / 2;
}

/* ------------------------------------------------------------ seat events */
/* wl_input.h, wl_clip.h */
static void cursor_reset(void);
static uint32_t keys_enter(uint32_t *v, uint32_t max);
static int key_news(const struct input_key *k);
static void key_fresh(const struct input_key *k, int back);
static void clip_tell(struct wlc *c);
static int dnd_mouse(int x, int y, uint8_t pressed, uint8_t released, int moved);     /* dnd: wl_dnd.h */
static void dnd_key(const struct input_key *k);
static void dnd_suspend(void);
static void dnd_offset(struct wsurf *s, int x, int y);
static void dnd_commit(struct wsurf *s);
static void dnd_surface_gone(struct wsurf *s);
static void dnd_start(struct wlc *c, struct wlo *dev, struct wla *a);
static void dnd_source_gone(struct wlo *o);
static void dnd_device_gone(struct wlo *o);
static void con_update(void);
static void con_commit(struct wsurf *s);
static void con_surface_gone(struct wsurf *s);
static void inh_tick(void);
static uint8_t btn_held;                                  /* INPUT_BTN_* that btn_client saw go down */
static struct wlc *btn_client;
static uint32_t mods_dep(uint16_t m)
{
    uint32_t r = 0;
    if (m & MOD_SHIFT) r |= 0x01;
    if (m & MOD_CTRL) r |= 0x04;
    if (m & MOD_LALT) r |= 0x08;
    if (m & MOD_GUI) r |= 0x40;
    if (m & MOD_RALT) r |= 0x80;
    return r;
}
static uint32_t mods_lock(uint16_t m) { return ((m & MOD_CAPS) ? 0x02 : 0) | ((m & MOD_NUM) ? 0x10 : 0); }

static void ptr_frame(struct wlc *c)
{
    for (struct wlo *p = c->pointers; p; p = p->next) if (p->ver >= 5) post(c, p->id, 5, "");
}
static void ptr_leave(void)
{
    struct wsurf *s = ptr_focus;
    ptr_focus = 0;
    if (!s) return;
    struct wlc *c = s->o->c;
    uint32_t ser = next_serial();
    for (struct wlo *p = c->pointers; p; p = p->next) post(c, p->id, 1, "uo", ser, s->o->id);
    ptr_frame(c);
    flush(c);
}
/* pointer at surface-local (x, y) of s: enter or motion */
static void ptr_move(struct wsurf *s, int x, int y)
{
    if (lock_is_on) return;                                /* the lock */
    if (ptr_focus != s) {
        ptr_leave();
        ptr_focus = s;
        cursor_reset();
        struct wlc *c = s->o->c;
        uint32_t ser = next_serial();
        for (struct wlo *p = c->pointers; p; p = p->next) post(c, p->id, 0, "uoff", ser, s->o->id, lfix(x), lfix(y));
        ptr_frame(c);
        flush(c);
        return;
    }
    struct wlc *c = s->o->c;
    for (struct wlo *p = c->pointers; p; p = p->next) post(c, p->id, 2, "uff", now32(), lfix(x), lfix(y));
    ptr_frame(c);
    flush(c);
}
static void ptr_button(struct wsurf *s, int bit, int down)
{
    struct wlc *c = s->o->c;
    uint32_t b = bit == INPUT_BTN_LEFT ? 0x110 : bit == INPUT_BTN_RIGHT ? 0x111 :
                 bit == 8 ? 0x113 : bit == 16 ? 0x114 : 0x112;              /* BTN_LEFT.. BTN_SIDE, BTN_EXTRA */
    if (btn_client != c) { btn_client = c; btn_held = 0; }
    if (down) btn_held |= (uint8_t)bit;
    else btn_held &= (uint8_t)~bit;
    if (down) c->input_ms = c->act_ms = clock_ms();
    uint32_t ser = next_serial();
    if (down) c->press_serial = ser;                      /* deco-csd: a move or resize names this press */
    for (struct wlo *p = c->pointers; p; p = p->next) post(c, p->id, 3, "uuuu", ser, now32(), b, (uint32_t)down);
    ptr_frame(c);
    flush(c);
}
static void ptr_wheel(struct wsurf *s, int dy, int dx)
{
    struct wlc *c = s->o->c;
    for (struct wlo *p = c->pointers; p; p = p->next) {
        if (p->ver >= 5) post(c, p->id, 6, "u", 0u);                            /* axis_source wheel */
        if (dy) {
            if (p->ver >= 5 && p->ver < 8) post(c, p->id, 8, "ui", 0u, (uint32_t)-dy);
            post(c, p->id, 4, "uuf", now32(), 0u, (uint32_t)(-dy * 10 * 256));
        }
        if (dx) {
            if (p->ver >= 5 && p->ver < 8) post(c, p->id, 8, "ui", 1u, (uint32_t)dx);
            post(c, p->id, 4, "uuf", now32(), 1u, (uint32_t)(dx * 10 * 256));
        }
    }
    ptr_frame(c);
    flush(c);
}

static void kbd_send_mods(struct wlc *c, uint16_t m, int force)
{
    uint32_t d = mods_dep(m), l = mods_lock(m);
    if (!force && d == last_mods_dep && l == last_mods_lock) return;
    last_mods_dep = d;
    last_mods_lock = l;
    uint32_t ser = next_serial();
    for (struct wlo *k = c->keyboards; k; k = k->next) post(c, k->id, 4, "uuuuu", ser, d, 0u, l, 0u);
}
static void kbd_leave(void)
{
    struct wsurf *s = kbd_focus;
    kbd_focus = 0;
    if (!s) return;
    struct wlc *c = s->o->c;
    uint32_t ser = next_serial();
    for (struct wlo *k = c->keyboards; k; k = k->next) post(c, k->id, 2, "uo", ser, s->o->id);
    flush(c);
}
static void kbd_enter(struct wsurf *s)
{
    if (kbd_focus == s || lock_is_on) return;              /* the lock */
    kbd_leave();
    kbd_focus = s;
    struct wlc *c = s->o->c;
    uint32_t ser = next_serial();
    uint32_t held[32], nh = keys_enter(held, 32);
    clip_tell(c);
    for (struct wlo *k = c->keyboards; k; k = k->next) post(c, k->id, 1, "uoa", ser, s->o->id, (const void *)held, nh * 4);
    kbd_send_mods(c, input_mods(), 1);
    flush(c);
}
static void kbd_key(struct wsurf *s, const struct input_key *k)
{
    if (k->repeat) return;                                /* clients repeat keys themselves */
    int code = wl_hid_to_evdev(k->code);
    if (!code) return;
    if (kbd_focus != s) { key_fresh(k, 0); kbd_enter(s); key_fresh(k, 1); }
    if (!key_news(k)) return;
    struct wlc *c = s->o->c;
    uint32_t ser = next_serial();
    c->keys++;
    fence_key(c, k);
    for (struct wlo *kb = c->keyboards; kb; kb = kb->next) post(c, kb->id, 3, "uuuu", ser, now32(), (uint32_t)code, (uint32_t)(k->down ? 1 : 0));
    kbd_send_mods(c, k->mods, 0);
    flush(c);
}

/* ------------------------------------------------------------ painting */
/* n pixels, each (v & and) | or; returns the AND of the pixels read.  Eight at a time in 64-bit words:
 * a full-screen GL window goes through this twice a frame */
static uint32_t px_copy(uint32_t *d, const uint32_t *s, int n, uint32_t and, uint32_t or)
{
    uint64_t a = (uint64_t)and << 32 | and, o = (uint64_t)or << 32 | or, all = ~0ull;
    while (n >= 8) {
        const uint64_t *q = (const uint64_t *)(const void *)s;
        uint64_t *e = (uint64_t *)(void *)d;
        uint64_t v0 = q[0], v1 = q[1], v2 = q[2], v3 = q[3];
        e[0] = (v0 & a) | o; e[1] = (v1 & a) | o; e[2] = (v2 & a) | o; e[3] = (v3 & a) | o;
        all &= v0 & v1 & v2 & v3;
        s += 8; d += 8; n -= 8;
    }
    uint32_t r = (uint32_t)all & (uint32_t)(all >> 32);
    for (; n > 0; n--, s++, d++) { r &= *s; *d = (*s & and) | or; }
    return r;
}
uint64_t wl_copy_us;                            /* time copying client buffers at commit */
/* a premultiplied ARGB pixel over an opaque one (alpha 0: unchanged), as the per-pixel loop below */
static uint32_t blend_pm(uint32_t o, uint32_t v)
{
    uint32_t a = v >> 24;
    if (a == 255) return v & 0xFFFFFFu;
    if (!a) return o;
    uint32_t ia = 255 - a;
    uint32_t r = ((v >> 16) & 255) + (((o >> 16) & 255) * ia + 127) / 255;
    uint32_t gg = ((v >> 8) & 255) + (((o >> 8) & 255) * ia + 127) / 255;
    uint32_t b = (v & 255) + ((o & 255) * ia + 127) / 255;
    return (r > 255 ? 255 : r) << 16 | (gg > 255 ? 255 : gg) << 8 | (b > 255 ? 255 : b);
}
static void copy_span(uint32_t *d, const uint32_t *src, int n) { px_copy(d, src, n, 0xFFFFFFu, 0); }
static void blend_span(uint32_t *d, const uint32_t *src, int n)   /* four at a time: opaque copied, clear skipped */
{
    int x = 0;
    for (; x + 4 <= n; x += 4) {
        uint32_t v0 = src[x], v1 = src[x + 1], v2 = src[x + 2], v3 = src[x + 3];
        uint32_t all = v0 & v1 & v2 & v3, any = v0 | v1 | v2 | v3;
        if ((all >> 24) == 255) {
            d[x] = v0 & 0xFFFFFFu; d[x + 1] = v1 & 0xFFFFFFu; d[x + 2] = v2 & 0xFFFFFFu; d[x + 3] = v3 & 0xFFFFFFu;
        } else if (any >> 24) {
            d[x] = blend_pm(d[x], v0); d[x + 1] = blend_pm(d[x + 1], v1);
            d[x + 2] = blend_pm(d[x + 2], v2); d[x + 3] = blend_pm(d[x + 3], v3);
        }
    }
    for (; x < n; x++) d[x] = blend_pm(d[x], src[x]);
}
uint64_t wl_px_fast, wl_px_slow;                /* pixels painted by the opaque row copy / per pixel */
/* a surface the viewport scales (or crops), nearest pixel; a row that repeats is copied */
#define SCALE_MAX 8192
static void paint_scaled(struct wsurf *s, uint32_t *px, int stride, int tx, int ty, int lw, int lh, int xa, int xb, int ya, int yb)
{
    static uint16_t map[SCALE_MAX];                       /* screen column - xa -> buffer column */
    int n = xb - xa, opaque = s->opaque || !s->alpha, last = -1;
    if (n > SCALE_MAX) n = SCALE_MAX;
    int64_t sx0 = s->vs_x, sy0 = s->vs_y, sw = s->vs_w ? s->vs_w : (int64_t)s->bw << 8, sh = s->vs_w ? s->vs_h : (int64_t)s->bh << 8;
    for (int x = 0; x < n; x++) {
        int64_t v = (sx0 + (xa + x - tx) * sw / lw) >> 8;
        map[x] = (uint16_t)(v < s->bw ? v : s->bw - 1);
    }
    for (int y = ya; y < yb; y++) {
        int64_t v = (sy0 + (y - ty) * sh / lh) >> 8;
        int sy = v < s->bh ? (int)v : s->bh - 1;
        const uint32_t *src = s->px + (size_t)sy * (size_t)s->bw;
        uint32_t *d = px + (size_t)y * (size_t)stride + (size_t)xa;
        if (opaque && sy == last) { memcpy(d, d - stride, (size_t)n * 4); continue; }
        if (opaque) for (int x = 0; x < n; x++) d[x] = src[map[x]] & 0xFFFFFFu;
        else for (int x = 0; x < n; x++) d[x] = blend_pm(d[x], src[map[x]]);
        last = sy;
    }
}
static void paint_surf(struct wsurf *s, ui_gc *g, int ox, int oy, int depth)
{
    if (s->has && s->px) {
        int stride, x0, y0;
        struct ui_rect cl;
        uint32_t *px = ui_gc_pixels(g, &stride, &x0, &y0, &cl);
        int lw = surf_lw(s), lh = surf_lh(s);
        int tx = x0 + ox, ty = y0 + oy;
        int xa = cl.x > tx ? cl.x : tx, xb = cl.x + cl.w < tx + lw ? cl.x + cl.w : tx + lw;
        int ya = cl.y > ty ? cl.y : ty, yb = cl.y + cl.h < ty + lh ? cl.y + cl.h : ty + lh;
        int same = lw == s->bw && lh == s->bh &&
                   (!s->vs_w || (!s->vs_x && !s->vs_y && s->vs_w == s->bw << 8 && s->vs_h == s->bh << 8));
        if (same && (s->opaque || !s->alpha)) {           /* opaque, 1:1: a plain row copy */
            for (int y = ya; y < yb; y++) {
                const uint32_t *src = s->px + (size_t)(y - ty) * (size_t)s->bw + (size_t)(xa - tx);
                uint32_t *d = px + (size_t)y * (size_t)stride + (size_t)xa;
                copy_span(d, src, xb - xa);
            }
            if (yb > ya && xb > xa) wl_px_fast += (uint64_t)(yb - ya) * (uint64_t)(xb - xa);
            ya = yb;                                      /* done */
        }
        if (yb > ya && xb > xa) wl_px_slow += (uint64_t)(yb - ya) * (uint64_t)(xb - xa);   /* (minus the opaque tiles) */
        if (same) {                                       /* 1:1 with alpha: opaque tiles copied, the rest blended */
            for (int y = ya; y < yb; y++) {
                int sy = y - ty;
                const uint8_t *tmr = s->tm && sy / 32 < s->tmh ? s->tm + (size_t)(sy / 32) * (size_t)s->tmw : 0;
                const uint32_t *srow = s->px + (size_t)sy * (size_t)s->bw;
                uint32_t *drow = px + (size_t)y * (size_t)stride;
                for (int sx = xa - tx, se = xb - tx; sx < se; ) {
                    int e = (sx / 32 + 1) * 32;
                    if (e > se) e = se;
                    if (tmr && tmr[sx / 32]) { copy_span(drow + sx + tx, srow + sx, e - sx); wl_px_fast += (uint64_t)(e - sx); }
                    else blend_span(drow + sx + tx, srow + sx, e - sx);
                    sx = e;
                }
            }
            ya = yb;
        }
        if (yb > ya && xb > xa) paint_scaled(s, px, stride, tx, ty, lw, lh, xa, xb, ya, yb);
    }
    s->painted = 1;
    if (depth < 16)
        for (struct wsurf *c = s->subs; c; c = c->sib) paint_surf(c, g, ox + c->sx, oy + c->sy, depth + 1);
}

/* ------------------------------------------------------------ toplevel windows */
static void top_configure(struct wtop *t, int w, int h)
{
    struct wxs *xs = t->xs;
    if (!xs) return;
    struct wlc *c = t->o->c;
    uint32_t st[4];
    int n = 0;
    struct ui_window *w0 = t->win ? wm_win(t->win) : 0;
    if (w0 && w0->maximized) st[n++] = 1;
    if (t->fs) st[n++] = 2;                               /* fullscreen */
    if (t->active) st[n++] = 4;
    post(c, t->o->id, 0, "iia", ls(w), ls(h), (const void *)st, (uint32_t)(n * 4));   /* a window size: logical */
    xs->serial = next_serial();
    post(c, xs->o->id, 0, "u", xs->serial);
    flush(c);
}

/* ------------------------------------------------------------ session hooks */
static struct wtop *top_by_id(struct wlc *c, uint32_t id)
{
    struct wlo *o = obj_get(c, id);
    return o && o->ifc == &I_toplevel ? o->data : 0;
}
static void so_prepare(void *ctx, uint32_t serial, const char *reason)
{
    struct wlc *c = ctx;
    if (!c->used) return;
    for (struct wlo *d = c->sessions; d; d = d->next) post(c, d->id, 1, "us", serial, reason);
    flush(c);
}
static void so_open(void *ctx, const char *arg)
{
    struct wlc *c = ctx;
    if (!c->used) return;
    for (struct wlo *d = c->sessions; d; d = d->next) post(c, d->id, 3, "s", arg ? arg : "");
    flush(c);
}
static void so_kept_fd(void *ctx, const char *name, void *ref)
{
    struct wlc *c = ctx;
    if (c->used && c->sessions) { post(c, c->sessions->id, 2, "sh", name, (struct pfile *)ref); flush(c); }
    if (ref) proc_pfile_put(ref);                     /* post took its own reference */
}
static void so_assign_key(void *ctx, uint32_t toplevel, const char *key, int restored)
{
    struct wlc *c = ctx;
    struct wtop *t = c->used ? top_by_id(c, toplevel) : 0;
    (void)restored;
    if (!t) return;
    t->key_sent = 1;
    for (struct wlo *d = c->sessions; d; d = d->next) post(c, d->id, 0, "os", toplevel, key);
    flush(c);
}
static void top_configure(struct wtop *t, int w, int h);
static void so_configure(void *ctx, uint32_t toplevel, int cw, int ch)
{
    struct wlc *c = ctx;
    struct wtop *t = c->used ? top_by_id(c, toplevel) : 0;
    if (!t) return;
    if (!t->xs || !t->xs->initial_done) { t->want_w = cw; t->want_h = ch; }
    else top_configure(t, cw, ch);
}
static void so_close(void *ctx, uint32_t toplevel)
{
    struct wlc *c = ctx;
    struct wtop *t = c->used ? top_by_id(c, toplevel) : 0;
    if (!t || !t->o) return;
    post(c, t->o->id, 1, "");
    flush(c);
}
static const struct sess_client_ops sess_ops = { so_prepare, so_open, so_kept_fd, so_assign_key, so_configure, so_close };

/* ask the session about a new toplevel (once): it may hand us a ghost window */
static void top_sess(struct wtop *t, const char *key)
{
    struct wlc *c = t->o->c;
    if (!c->sess || t->sess_asked) return;
    t->sess_asked = 1;
    ui_window *win = 0;
    int cw = 0, ch = 0;
    if (sess_toplevel(c->sess, t->o->id, key, &win, &cw, &ch) == 1 && win) {
        t->ghost = win;
        if (!t->want_w) { t->want_w = cw; t->want_h = ch; }
    }
}

static void paint_surf(struct wsurf *s, ui_gc *g, int ox, int oy, int depth);
/* the client is gone (or dropped the toplevel) while the session keeps its
 * window: keep the last picture until the window goes or is taken over */
static void top_orphan(struct wtop *t)
{
    struct ui_window *w = t->win ? wm_win(t->win) : 0;
    struct wsurf *s = t->xs ? t->xs->s : 0;
    if (w && s && w->cw > 0 && w->ch > 0) {
        uint32_t *px = kmalloc((size_t)w->cw * (size_t)w->ch * 4);
        if (px) {
            ui_gc g;
            gfx_gc_init(&g, px, w->cw, w->cw, w->ch, 0);
            ui_fill(&g, 0, 0, w->cw, w->ch, ui_color_of(UI_C_WINDOW));
            int gx = t->xs->geom_set ? t->xs->geom.x : 0, gy = t->xs->geom_set ? t->xs->geom.y : 0;
            paint_surf(s, &g, -gx, -gy, 0);
            t->opx = px;
            t->ow = w->cw;
            t->oh = w->ch;
        }
    }
    if (s && ptr_focus == s) ptr_focus = 0;
    if (s && kbd_focus == s) kbd_focus = 0;
    if (t->xs) t->xs->top = 0;
    t->xs = 0;
    if (t->o) t->o->data = 0;
    t->o = 0;
    t->orphan = 1;
    if (!w) { kmfree(t->opx); t->opx = 0; t->win = 0; t->orphan = 0; t->used = 0; }
}
static void top_free_orphan(struct wtop *t)
{
    kmfree(t->opx);
    t->opx = 0;
    t->orphan = 0;
    t->win = 0;
    t->used = 0;
}
/* orphans whose window went away while a ghost handler owned it */
static void orphans_reap(void)
{
    for (int i = 0; i < WL_TOPS; i++)
        if (tops[i].used && tops[i].orphan && (!tops[i].win || !ui_window_alive(tops[i].win))) top_free_orphan(&tops[i]);
}
static int orphan_event(struct wtop *t, const struct ui_event *ev)
{
    if (ev->type == UI_EV_PAINT) ui_fill(ev->paint.gc, ev->paint.x, ev->paint.y, ev->paint.w, ev->paint.h,
                                         ui_color_of(UI_C_WINDOW));   /* UI_WIN_SELF_FILL */
    if (ev->type == UI_EV_PAINT && t->opx) {
        int stride, x0, y0;
        struct ui_rect cl;
        uint32_t *px = ui_gc_pixels(ev->paint.gc, &stride, &x0, &y0, &cl);
        for (int y = cl.y; y < cl.y + cl.h; y++) {
            int sy = y - y0;
            if (sy < 0 || sy >= t->oh) continue;
            for (int x = cl.x; x < cl.x + cl.w; x++) {
                int sx = x - x0;
                if (sx >= 0 && sx < t->ow) px[(size_t)y * (size_t)stride + (size_t)x] = t->opx[(size_t)sy * (size_t)t->ow + (size_t)sx] & 0xFFFFFF;
            }
        }
        return 1;
    }
    if (ev->type == UI_EV_CLOSE) return 0;
    if (ev->type == UI_EV_DESTROY) { top_free_orphan(t); return 1; }
    return ev->type != UI_EV_RESIZE && ev->type != UI_EV_THEME;
}

/* a toplevel's surfaces painted on the compositor's worker CPU (wm_paint_defer); the surface tree
 * and pixels it reads are replaced or freed only after wm_worker_wait() (surf_commit, x_surface, sub_unlink) */
static void top_dpaint(struct wm_dpaint *op)
{
    paint_surf((struct wsurf *)op->p, &op->g, op->a, op->b, 0);
}

static void alive_want(struct wlc *c);                    /* wl_tasks.h */
/* What UI_EV_FOCUS and UI_EV_BLUR tell the client (top_event below): activated or not, the keyboard, a configure */
static void top_activated(struct wtop *t, int on)
{
    struct wsurf *s = t->xs ? t->xs->s : 0;
    t->active = on;
    if (on && s) kbd_enter(s);
    else if (!on && s && kbd_focus == s) kbd_leave();
    if (t->win) { int cw, ch; ui_window_size(t->win, &cw, &ch); top_configure(t, cw, ch); }
}

/* dv_session_v1.activate_again (request 6, version 2).  A package's starter asks that the windows of its own fence that have the focus
 * lose it and get it back once, as when the owner clicks another window and comes back: BLUR now, FOCUS REFOCUS_MS later if the window still has
 * the focus then.  Nothing for any other window: only from a client outside the fence whose pid is the starter of a fenced
 * client (fence_known: the parent of the process that walked in, /usr/bin/dv-ID with its entry), only that client's toplevels, only one that the
 * desktop has focused now, once at a time.  The focus itself (wm) does not move; a click elsewhere meanwhile simply wins */
#define REFOCUS_MS 500
static void activate_again(struct wlc *c)
{
    int n = 0;
    if (c->fenced || c->pid <= 1) return;
    for (int i = 0; i < WL_TOPS; i++) {
        struct wtop *t = &tops[i];
        struct wlc *o = t->used && t->o ? t->o->c : 0;
        if (!o || !o->used || o->closing || !o->fenced || !o->known[0] || o->starter != c->pid || !t->win || !t->active || t->refocus_ms) continue;
        struct ui_window *w = wm_win(t->win);
        if (!w || wm_focused() != w) continue;
        top_activated(t, 0);
        flush(o);
        t->refocus_ms = clock_ms() + REFOCUS_MS;
        n++;
    }
    klog(KLOG_INFO, "wl: client %d asked to activate its fence's windows again: %d", c->idx, n);
}
/* discord-one: dv_session_v1.show_fence (request 7, version 3).  A package's starter that the owner started once more (Discord's from the Start menu,
 * a discord:// link) asks that its program's window be shown, as a left click on its tray icon does (comp_tray_click): its window that is there comes
 * to the front, a minimised one too; and a window that the program shows within FC_SHOW_MS (Discord's, hidden in the tray, which the starter has it
 * show) may come to the front (fence_ahead).  It counts as no click: no web link, no paste, no menu grab for it.  The same checks as activate_again:
 * only from a client outside the fence whose pid is the starter of a package's fenced client (fence_known), only that fence's windows, a dialog never */
static void show_fence(struct wlc *c)
{
    int n = 0, shown = 0;
    if (c->fenced || c->pid <= 1) return;
    uint64_t now = clock_ms();
    for (int i = 0; i < WLC_MAX; i++) {
        struct wlc *o = &clients[i];
        if (!o->used || o->closing || !o->fenced || !o->known[0] || o->starter != c->pid) continue;
        o->show_ms = now;
        n++;
    }
    for (int i = 0; i < WL_TOPS && n && !shown; i++) {
        struct wtop *t = &tops[i];
        struct wlc *o = t->used && t->o ? t->o->c : 0;
        if (!o || !o->used || o->closing || !o->fenced || !o->known[0] || o->starter != c->pid || !t->win || t->parent) continue;
        struct ui_window *u = wm_win(t->win);
        if (!u || (u->flags & UI_WIN_DIALOG)) continue;
        ui_window_focus(t->win);                          /* restores a minimised one (comp_shell.c's SHQ_ACTIVATE does the same) */
        shown = 1;
    }
    klog(KLOG_INFO, "wl: client %d asked to show its fence's window: %d clients, %s", c->idx, n, shown ? "one came to the front" : "none open now");
}

/* the FOCUS that activate_again owes; ms until the next one, 1000 when none waits */
static uint32_t refocus_tick(void)
{
    uint64_t now = clock_ms(), next = 1000;
    for (int i = 0; i < WL_TOPS; i++) {
        struct wtop *t = &tops[i];
        if (!t->refocus_ms) continue;
        if (!t->used || !t->o || !t->o->c->used || t->o->c->closing) { t->refocus_ms = 0; continue; }
        if (now < t->refocus_ms) { if (t->refocus_ms - now < next) next = t->refocus_ms - now; continue; }
        t->refocus_ms = 0;
        struct ui_window *w = t->win ? wm_win(t->win) : 0;
        if (w && wm_focused() == w && !t->active) { top_activated(t, 1); flush(t->o->c); }
    }
    return (uint32_t)next;
}

static int top_event(const struct ui_event *ev)
{
    struct wtop *t = top_of_win(ev->win);
    if (!t) return 0;
    if (t->orphan) return orphan_event(t, ev);
    struct wsurf *s = t->xs ? t->xs->s : 0;
    int gx, gy;
    top_off(t, &gx, &gy);
    switch (ev->type) {
    case UI_EV_PAINT: {
        /* wm.c leaves the background to this window (UI_WIN_SELF_FILL): fill it unless the
         * client's opaque surface covers the whole content at 1:1 */
        struct ui_window *ww = wm_win(ev->win);
        int cover = 0;
        if (s && s->has && s->px && (s->opaque || !s->alpha) && surf_lw(s) == s->bw && surf_lh(s) == s->bh && ww)
            cover = gx >= 0 && gy >= 0 && s->bw - gx >= ww->cw && s->bh - gy >= ww->ch;
        if (!cover) ui_fill(ev->paint.gc, ev->paint.x, ev->paint.y, ev->paint.w, ev->paint.h,
                            t->fs ? UI_HEX(0) : ui_color_of(UI_C_WINDOW));   /* black round a small picture */
        if (ww) ww->flags |= UI_WIN_SELF_FILL;
        if (s) {
            struct wm_dpaint *op = wm_paint_defer(top_dpaint, ev->paint.gc);   /* on the worker CPU */
            if (op) { op->p = s; op->a = -gx; op->b = -gy; }
            else paint_surf(s, ev->paint.gc, -gx, -gy, 0);
        }
        return 1;
    }
    case UI_EV_MOUSE_MOVE:
        if (s) ptr_move(s, ev->mouse.x + gx, ev->mouse.y + gy);
        return 1;
    case UI_EV_MOUSE_DOWN:
    case UI_EV_MOUSE_UP:
        if (!s) return 1;
        if (ev->type == UI_EV_MOUSE_DOWN) alive_want(s->o->c);
        if (ptr_focus != s) ptr_move(s, ev->mouse.x + gx, ev->mouse.y + gy);
        ptr_button(s, ev->mouse.button, ev->type == UI_EV_MOUSE_DOWN);
        return 1;
    case UI_EV_WHEEL:
        if (!s) return 1;
        if (ptr_focus != s) ptr_move(s, ev->wheel.x + gx, ev->wheel.y + gy);
        ptr_wheel(s, ev->wheel.dy, ev->wheel.dx);
        return 1;
    case UI_EV_MOUSE_LEAVE:
        if (s && ptr_focus == s) ptr_leave();
        return 1;
    case UI_EV_KEY:
        if (s && ev->key.down && !ev->key.repeat) alive_want(s->o->c);
        if (s) kbd_key(s, &ev->key);
        return 1;
    case UI_EV_FOCUS:
        t->active = 1;
        if (s) kbd_enter(s);
        if (t->win) { int cw, ch; ui_window_size(t->win, &cw, &ch); top_configure(t, cw, ch); }
        return 1;
    case UI_EV_BLUR:
        t->active = 0;
        if (s && kbd_focus == s) kbd_leave();
        if (t->win) { int cw, ch; ui_window_size(t->win, &cw, &ch); top_configure(t, cw, ch); }
        return 1;
    case UI_EV_RESIZE:
        if (!t->self_resize) top_configure(t, ev->resize.w, ev->resize.h);
        return 1;
    case UI_EV_CLOSE:
        if (!t->o) return 0;
        alive_want(t->o->c);
        post(t->o->c, t->o->id, 1, "");
        flush(t->o->c);
        return 1;
    case UI_EV_THEME: {
        struct ui_theme th;
        ui_theme_get(&th);
        if (t->o)
            for (struct wlo *d = t->o->c->sessions; d; d = d->next)
                post(t->o->c, d->id, 4, "uuu", (uint32_t)th.dark, th.accent & 0xFFFFFF, (uint32_t)th.animations);
        if (t->o) flush(t->o->c);
        return 1;
    }
    case UI_EV_DESTROY:
        if (s && ptr_focus == s) ptr_focus = 0;
        if (s && kbd_focus == s) kbd_focus = 0;
        t->win = 0;
        if (!t->o) t->used = 0;
        return 1;
    }
    return 0;
}

/* a Linux program's window titles are its user's data (chat names, page titles) and the
 * log goes to the log: only DeviOS's own apps (dv_session clients) have theirs logged */
static const char *log_title(struct wlc *c, const char *title, char *b, size_t cap)
{
    static int all = -1;                                  /* cmdline wl.log_titles=1: every title (tests) */
    if (all < 0) all = (int)kcmdline_int("wl.log_titles", 0);
    if ((c->app_id[0] && !c->fenced) || all) return title;
    int n = 0;
    for (const unsigned char *q = (const unsigned char *)title; *q; q++) n += (*q & 0xC0) != 0x80;
    ksnprintf(b, cap, "title (%d chars)", n);
    return b;
}

/* ------------------------------------------------------------ deco-csd: who draws the title bar
 * xdg-decoration's rule: a toplevel without a zxdg_toplevel_decoration is client-side.  So a window has no DeviOS frame
 * when its program draws a title bar of its own:
 * zxdg's server_side or unset_mode, and a program with an org_kde_kwin_server_decoration (GTK: Firefox), keep the DeviOS
 * frame as before.  A change after the map (a decoration made, dropped or switched) shows at the toplevel's next
 * commit, as the protocol says.  The command line's wl.csd: 1 (the default) as said; 2 only windows without a
 * decoration object (zxdg is answered server-side as before); 0 the DeviOS frame on every window, as before. */
static int csd_level(void)
{
    static int lv = -1;
    if (lv < 0) { lv = (int)kcmdline_int("wl.csd", 1); if (lv < 0 || lv > 2) lv = 1; }
    return lv;
}
static int top_wants_csd(struct wtop *t)
{
    int lv = csd_level();
    if (!lv || !t->o) return 0;
    if (t->xdeco) return lv == 1 && t->xmode == 1;
    return t->o->c->kdedecos == 0;
}
/* the one line at the map: which it is (its app id only, never its title) */
static void top_deco_log(struct wtop *t)
{
    const char *app = t->app_id[0] ? t->app_id : "-";
    if (t->csd) klog(KLOG_INFO, "wl: deco app %s: client-side, no DeviOS frame (%s)", app, t->xdeco ? "xdg asks client-side" : "no decoration object");
    else klog(KLOG_INFO, "wl: deco app %s: %s", app, t->xdeco ? "xdg decoration, server-side"
              : t->o->c->kdedecos ? "kde decoration, server-side" : "no decoration object, the DeviOS frame (wl.csd=0)");
}
/* after the map: the window follows what the program wants now */
static void top_frame(struct wtop *t)
{
    int want = top_wants_csd(t);
    if (want == t->csd || !t->win || wm_frame_set(t->win, !want)) return;
    t->csd = want;
    klog(KLOG_INFO, "wl: deco app %s: %s now", t->app_id[0] ? t->app_id : "-",
         want ? "client-side, no DeviOS frame" : "server-side, the DeviOS frame");
}

static void top_map(struct wtop *t)
{
    struct wsurf *s = t->xs->s;
    struct wlc *c = t->o->c;
    if ((t->waits = c->fenced && !fence_opens())) return;
    int w = t->xs->geom_set ? t->xs->geom.w : surf_lw(s), h = t->xs->geom_set ? t->xs->geom.h : surf_lh(s);
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    struct ui_window_desc d;
    memset(&d, 0, sizeof d);
    d.title = t->title[0] ? t->title : t->app_id[0] ? t->app_id : "Program";
    d.x = UI_POS_CASCADE; d.y = UI_POS_CASCADE;
    d.w = w; d.h = h;
    d.min_w = t->min_w; d.min_h = t->min_h;
    d.flags = (t->min_w && t->min_w == t->max_w && t->min_h == t->max_h) ? 0 : UI_WIN_RESIZABLE;
    if (!c->app_id[0] || c->fenced) d.flags |= UI_WIN_PRIVATE_TITLE;
    char lt[32];
    const char *pic = pic_id(c, t->app_id);
    d.icon = UI_ICON_PROGRAM;
    if (pic_icon(c, pic) > 0) d.icon = pic_icon(c, pic);   /* the app's own */
    d.on_event = top_event;
    if (t->fs) d.flags |= UI_WIN_FULLSCREEN;              /* it opens over the whole screen */
    if ((t->csd = top_wants_csd(t)) != 0) d.flags |= UI_WIN_NO_FRAME;   /* deco-csd: its own title bar */
    struct ui_window *pw = t->parent ? wm_win(t->parent) : 0;
    if (pw) {
        struct ui_rect r;
        wm_frame_rect(pw, &r);
        d.x = r.x + (r.w - w) / 2;
        d.y = r.y + (r.h - h - (t->csd ? 0 : UI_TITLE_H)) / 2;
        if (d.x < 0) d.x = 0;
        if (d.y < 0) d.y = 0;
        d.owner = t->parent;
    }
    if (t->ghost && c->sess && wm_win(t->ghost)) {
        /* the session's ghost of this window: it crossfades into the client's first frame */
        for (int i = 0; i < WL_TOPS; i++)
            if (tops[i].used && tops[i].orphan && tops[i].win == t->ghost) top_free_orphan(&tops[i]);
        t->win = t->ghost;
        t->ghost = 0;
        if (sess_toplevel_shown(c->sess, t->o->id, top_event, 0) == 1) {
            wm_ghost_claim(t->win, top_event, 0);         /* the kernel said yes; the window is ours */
            wm_frame_set(t->win, !t->csd);                /* deco-csd: the ghost had the frame of the last one */
            t->mapped_once = 1;
            if (t->title[0]) ui_window_set_title(t->win, t->title);
            int cw, ch;
            ui_window_size(t->win, &cw, &ch);
            if (cw != w || ch != h) { t->self_resize = 1; ui_window_resize(t->win, w, h); t->self_resize = 0; }
            ui_window_invalidate(t->win, 0, 0, -1, -1);
            if ((!c->app_id[0] || c->fenced) && wm_win(t->win)) wm_win(t->win)->flags |= UI_WIN_PRIVATE_TITLE;
            klog(KLOG_INFO, "wl: toplevel \"%s\" app %s took over its ghost %dx%d", log_title(c, d.title, lt, sizeof lt),
                 t->app_id[0] ? t->app_id : "-", w, h);
            top_deco_log(t);
            for (struct wlo *o = c->outputs; o; o = o->next) post(c, s->o->id, 0, "o", o->id);
            if (wm_win(t->win) && wm_focused() == wm_win(t->win)) {      /* it had the keyboard all the time: no FOCUS event comes */
                t->active = 1;
                kbd_enter(s);
                top_configure(t, w, h);
            }
            flush(c);
            return;
        }
        if (wm_win(t->win)) wm_win(t->win)->flags &= ~UI_WIN_SELF_FILL;
        t->win = 0;                                       /* not claimable any more: a window of our own */
    }
    t->self_resize = 1;
    wm_open_behind = c->fenced && !fence_ahead(c);
    csess_creating = c->acct;                             /* the session its program connected in (comp_sess.c) */
    t->win = ui_window_open(&d);
    csess_creating = 0;
    wm_open_behind = 0;
    t->self_resize = 0;
    if (!t->win) { klog(KLOG_WARN, "wl: toplevel \"%s\": no window (out of memory)", log_title(c, d.title, lt, sizeof lt)); return; }
    if (c->sess) sess_toplevel_mapped(c->sess, t->o->id, t->win);
    comp_set_class(t->win, pic);                          /* its icon in the kernel's taskbar list */
    t->mapped_once = 1;
    klog(KLOG_INFO, "wl: toplevel \"%s\" app %s map %dx%d", log_title(c, d.title, lt, sizeof lt),
         t->app_id[0] ? t->app_id : "-", w, h);
    top_deco_log(t);                                      /* deco-csd */
    for (struct wlo *o = c->outputs; o; o = o->next) post(c, s->o->id, 0, "o", o->id);   /* wl_surface.enter */
    if (c->sessions && !c->sess && !t->key_sent && c->app_id[0]) {   /* no session manager: keys of our own */
        char key[96];
        ksnprintf(key, sizeof key, "%s/%d", c->app_id, ++c->nkeys);
        for (struct wlo *d2 = c->sessions; d2; d2 = d2->next) post(c, d2->id, 0, "os", t->o->id, key);
        t->key_sent = 1;
    }
    struct ui_window *ww = wm_win(t->win);
    if (ww && wm_focused() == ww) {                       /* opened focused: the FOCUS event came before t->win was set */
        t->active = 1;
        kbd_enter(s);
        top_configure(t, w, h);
    }
    flush(c);
}

static void top_unmap(struct wtop *t)
{
    ui_window *w = t->win;
    if (w && wm_win(w)) wm_win(w)->flags &= ~UI_WIN_SELF_FILL;   /* wm.c fills it again */
    t->win = 0;
    struct wsurf *s = t->xs ? t->xs->s : 0;
    if (s && ptr_focus == s) ptr_focus = 0;
    if (s && kbd_focus == s) kbd_focus = 0;
    if (w) ui_window_close(w);
}

/* the window shows the new commit: grow or shrink it to the client's size */
static void top_commit(struct wtop *t, struct ui_rect *dmg, int full, int quiet)
{
    struct wxs *xs = t->xs;
    struct wsurf *s = xs->s;
    if (!s->has) { if (t->win) top_unmap(t); xs->initial_done = 0; return; }
    if (!t->win) { top_map(t); return; }
    struct ui_window *w = wm_win(t->win);
    if (!w) return;
    top_frame(t);                                         /* deco-csd: a decoration made, dropped or switched since */
    int lw = xs->geom_set ? xs->geom.w : surf_lw(s), lh = xs->geom_set ? xs->geom.h : surf_lh(s);
    if (t->fs_serial && (int32_t)(xs->acked - t->fs_serial) >= 0) t->fs_serial = 0;
    if (!w->maximized && !(w->flags & UI_WIN_FULLSCREEN) && !t->fs_serial && lw > 0 && lh > 0 && (lw != w->cw || lh != w->ch)) {
        t->self_resize = 1;
        ui_window_resize(t->win, lw, lh);
        t->self_resize = 0;
        full = 1;
    }
    if (full || (!dmg && !quiet)) ui_window_invalidate(t->win, 0, 0, -1, -1);
    else if (dmg) {
        int gx, gy;
        top_off(t, &gx, &gy);
        ui_window_invalidate(t->win, dmg->x - gx, dmg->y - gy, dmg->w, dmg->h);
    }
}

/* ------------------------------------------------------------ popups */
static void pos_place(const struct wpos *p, uint32_t anchor, uint32_t gravity, int *x, int *y)
{
    int ax, ay;
    if (anchor == 3 || anchor == 5 || anchor == 6) ax = p->ar.x;
    else if (anchor == 4 || anchor == 7 || anchor == 8) ax = p->ar.x + p->ar.w;
    else ax = p->ar.x + p->ar.w / 2;
    if (anchor == 1 || anchor == 5 || anchor == 7) ay = p->ar.y;
    else if (anchor == 2 || anchor == 6 || anchor == 8) ay = p->ar.y + p->ar.h;
    else ay = p->ar.y + p->ar.h / 2;
    if (gravity == 3 || gravity == 5 || gravity == 6) ax -= p->w;
    else if (!(gravity == 4 || gravity == 7 || gravity == 8)) ax -= p->w / 2;
    if (gravity == 1 || gravity == 5 || gravity == 7) ay -= p->h;
    else if (!(gravity == 2 || gravity == 6 || gravity == 8)) ay -= p->h / 2;
    *x = ax + p->ox;
    *y = ay + p->oy;
}
static uint32_t flip_x(uint32_t e)
{
    static const uint8_t m[9] = { 0, 1, 2, 4, 3, 7, 8, 5, 6 };
    return e < 9 ? m[e] : e;
}
static uint32_t flip_y(uint32_t e)
{
    static const uint8_t m[9] = { 0, 2, 1, 3, 4, 6, 5, 8, 7 };
    return e < 9 ? m[e] : e;
}
/* the screen position of a surface's window-geometry origin, or -1 */
static int xs_screen(struct wxs *xs, int *x, int *y)
{
    if (!xs) return -1;
    if (xs->top) {
        struct ui_window *w = xs->top->win ? wm_win(xs->top->win) : 0;
        if (!w) return -1;
        struct ui_rect r;
        wm_content_rect(w, &r);
        int gx, gy;
        top_off(xs->top, &gx, &gy);
        *x = r.x + (xs->geom_set ? xs->geom.x : 0) - gx;
        *y = r.y + (xs->geom_set ? xs->geom.y : 0) - gy;
        return 0;
    }
    if (xs->pop && xs->pop->L) { *x = xs->pop->x; *y = xs->pop->y; return 0; }
    return -1;
}
/* place the popup on the screen: its position relative to the parent's geometry */
static void pop_place(struct wpop *p, int *rx, int *ry)
{
    int px = 0, py = 0;
    xs_screen(p->parent, &px, &py);
    uint32_t an = p->pos.anchor, gr = p->pos.gravity;
    int x, y, sw = wm_screen_w(), sh = wm_work_h();
    int pw = sp(p->pos.w), ph = sp(p->pos.h);             /* the positioner is the client's: logical */
    pos_place(&p->pos, an, gr, &x, &y);
    x = sp(x); y = sp(y);
    if ((px + x < 0 || px + x + pw > sw) && (p->pos.cadj & 4)) {
        int x2, y2;
        pos_place(&p->pos, flip_x(an), flip_x(gr), &x2, &y2);
        x2 = sp(x2);
        if (px + x2 >= 0 && px + x2 + pw <= sw) { an = flip_x(an); gr = flip_x(gr); x = x2; }
    }
    if ((py + y < 0 || py + y + ph > sh) && (p->pos.cadj & 8)) {
        int x2, y2;
        pos_place(&p->pos, flip_y(an), flip_y(gr), &x2, &y2);
        y2 = sp(y2);
        if (py + y2 >= 0 && py + y2 + ph <= sh) y = y2;
    }
    if (p->pos.cadj & 1) {
        if (px + x + pw > sw) x = sw - pw - px;
        if (px + x < 0) x = -px;
    }
    if (p->pos.cadj & 2) {
        if (py + y + ph > sh) y = sh - ph - py;
        if (py + y < 0) y = -py;
    }
    *rx = x; *ry = y;
    p->x = px + x;
    p->y = py + y;
}

static void pop_done(struct wpop *p)
{
    if (!p->used || !p->o) return;
    klog(KLOG_INFO, "wl: popup done %u", p->o->id);
    if (p->L) { wm_layer_free(p->L); p->L = 0; }
    struct wsurf *s = p->xs ? p->xs->s : 0;
    if (s && ptr_focus == s) ptr_leave();
    post(p->o->c, p->o->id, 1, "");
    p->grab = 0;
    flush(p->o->c);
}

/* s and its subsurfaces over what is in the layer, both premultiplied (Firefox draws a menu in a
 * subsurface, its popup's own surface is empty) */
static void pop_draw(struct wsurf *s, struct ui_layer *L, int ox, int oy, int depth)
{
    if (s->has && s->px) {
        int lw = surf_lw(s), lh = surf_lh(s);
        for (int y = oy < 0 ? -oy : 0; y < lh && y + oy < L->ph; y++) {
            const uint32_t *row = s->px + (size_t)(lh == s->bh ? y : y * s->bh / lh) * (size_t)s->bw;
            uint32_t *d = L->px + (size_t)(y + oy) * (size_t)L->pw;
            for (int x = ox < 0 ? -ox : 0; x < lw && x + ox < L->pw; x++) {
                uint32_t v = row[lw == s->bw ? x : x * s->bw / lw];
                uint32_t a = s->alpha ? v >> 24 : 255, o = d[x + ox];
                if (a == 255) d[x + ox] = v | 0xFF000000u;
                else if (a) d[x + ox] = (a + (o >> 24) * (255 - a) / 255) << 24 | blend_pm(o, v);
            }
        }
    }
    s->painted = 1;
    if (depth < 16)
        for (struct wsurf *c = s->subs; c; c = c->sib) pop_draw(c, L, ox + c->sx, oy + c->sy, depth + 1);
}
/* the popup's surfaces into its layer (straight alpha) */
static void pop_show(struct wpop *p)
{
    struct wsurf *s = p->xs ? p->xs->s : 0;
    if (!s || !s->px) return;
    int gx = p->xs->geom_set ? p->xs->geom.x : 0, gy = p->xs->geom_set ? p->xs->geom.y : 0;
    int lw = surf_lw(s), lh = surf_lh(s);
    int sx = p->x - gx, sy = p->y - gy;
    if (lw > 2 * wm_screen_w() || lh > 2 * vga_h) return;    /* no menu is that large */
    if (p->o->c->fenced) {
        if (!fence_popup(p, &sx, &sy, lw, lh)) { pop_done(p); return; }
        p->x = sx + gx;
        p->y = sy + gy;
    }
    if (!p->L) {
        p->L = wm_layer_new(LK_MENU, sx, sy, lw, lh, 1);
        if (!p->L) return;
        p->L->shadow = GFX_SH_NONE;
        p->L->radius = 0;
        p->L->owner = 0;
        p->shown_ms = clock_ms();
        klog(KLOG_INFO, "wl: popup %u %dx%d at %d,%d", p->o->id, lw, lh, p->x, p->y);
    } else {
        if (p->L->w != lw || p->L->h != lh) wm_layer_resize(p->L, lw, lh);
        wm_layer_move(p->L, sx, sy);
    }
    struct ui_layer *L = p->L;
    wm_worker_wait();                                     /* the worker may be composing this layer */
    memset(L->px, 0, (size_t)L->pw * (size_t)L->ph * 4);
    pop_draw(s, L, 0, 0, 0);
    for (size_t i = 0, n = (size_t)L->pw * (size_t)L->ph; i < n; i++) {
        uint32_t v = L->px[i], a = v >> 24;
        if (a && a != 255) {
            uint32_t rr = ((v >> 16) & 255) * 255 / a, gg = ((v >> 8) & 255) * 255 / a, b = (v & 255) * 255 / a;
            L->px[i] = a << 24 | (rr > 255 ? 255 : rr) << 16 | (gg > 255 ? 255 : gg) << 8 | (b > 255 ? 255 : b);
        }
    }
    wm_layer_show(L, 1);
    wm_layer_raise(L);
    wm_layer_damage(L);
}

static struct wpop *pop_at(int x, int y)
{
    struct ui_layer *l = wm_layer_at(x, y);
    if (!l) return 0;
    for (int i = 0; i < WL_POPS; i++) if (pops[i].used && pops[i].L == l && pops[i].xs && pops[i].xs->s) return &pops[i];
    return 0;
}
static struct wpop *pop_grabbing(void)
{
    struct wpop *best = 0;
    for (int i = 0; i < WL_POPS; i++)
        if (pops[i].used && pops[i].grab && pops[i].L && pops[i].o && pops[i].xs && (!best || pops[i].o->uid > best->o->uid)) best = &pops[i];
    return best;
}

/* the pointer's event to popup p's surface */
static void pop_send(struct wpop *p, int x, int y, uint8_t pressed, uint8_t released, int wheel, int hwheel, int moved)
{
    struct wsurf *s = p->xs->s;
    int gx = p->xs->geom_set ? p->xs->geom.x : 0, gy = p->xs->geom_set ? p->xs->geom.y : 0;
    int lx = x - p->x + gx, ly = y - p->y + gy;
    if (moved || ptr_focus != s) ptr_move(s, lx, ly);
    for (int b = 0; b < 3; b++) {
        uint8_t bit = (uint8_t)(1 << b);
        if (pressed & bit) ptr_button(s, bit, 1);
        if (released & bit) ptr_button(s, bit, 0);
    }
    if (wheel || hwheel) ptr_wheel(s, wheel, hwheel);
}

/* a popup without a grab is a surface like any other.  Firefox's menus are such popups (on Wayland it maps
 * them as xdg_popup and asks for no grab), and no pointer event went to them: wm.c found a menu layer and no window under
 * the pointer, so an item never lit up or took a click, and a right click on the menu opened the desktop's own menu.
 * Now the pointer over such a popup goes to it, and a press there holds the pointer, as a press on a window does, until
 * its last button is up.  A press that began elsewhere (the right click that opened the menu) stays wm.c's until its
 * release.  Closing the menu on a click elsewhere is the program's part, as everywhere without a grab. */
static struct wpop *plain_pop;           /* the popup without a grab that took a press */
static uint8_t plain_btn;                /* the buttons it holds */
static uint8_t wm_btn;                   /* buttons pressed where wm.c took them */

static int pop_plain_mouse(int x, int y, uint8_t pressed, uint8_t released, int wheel, int hwheel, int moved)
{
    if (wm_btn) {
        wm_btn = (uint8_t)((wm_btn | pressed) & ~released);
        return 0;
    }
    struct wpop *p;
    if (plain_btn) {
        p = plain_pop;
        if (p && (!p->used || !p->L || !p->o || !p->xs || !p->xs->s)) p = plain_pop = 0;      /* gone while held */
        if (!p) { plain_btn = (uint8_t)((plain_btn | pressed) & ~released); return 1; }     /* the rest of that click too */
    } else {
        p = lock_is_on ? 0 : pop_at(x, y);              /* the lock */
        if (p && pressed) {
            if (start_menu_open() || ui_menu_open_any() || devshell_grab()) p = 0;   /* wm.c closes those first */
            else if (p->o->c->fenced && clock_ms() - p->shown_ms < 300) p = 0;   /* nothing pops up under a click to take it */
        }
    }
    if (!p) {
        if (moved && ptr_focus && ptr_focus->xs && ptr_focus->xs->pop && !ptr_focus->xs->pop->grab)
            ptr_leave();                                  /* off the menu: wm.c enters a window there, if there is one */
        wm_btn = (uint8_t)(pressed & ~released);
        return 0;
    }
    pop_send(p, x, y, pressed, released, wheel, hwheel, moved);
    plain_pop = p;
    plain_btn = (uint8_t)((plain_btn | pressed) & ~released);
    return 1;
}

/* wm.c: every pointer event first; 1 = taken (a popup grab is active, or the pointer is on a popup without one) */
int wl_grab_mouse(int x, int y, uint8_t pressed, uint8_t released, int wheel, int hwheel, int moved)
{
    if (dnd_mouse(x, y, pressed, released, moved)) return 1;      /* dnd: a drag has the pointer (wl_dnd.h) */
    struct wpop *g = pop_grabbing();
    if (!g) {
        if (swallow_btn && released) { swallow_btn &= (uint8_t)~released; return 1; }
        return pop_plain_mouse(x, y, pressed, released, wheel, hwheel, moved);
    }
    wm_btn = plain_btn = 0;                               /* a grab takes every button from here */
    plain_pop = 0;
    struct wpop *p = pop_at(x, y);
    if (p && p->o->c != g->o->c) p = 0;
    if (!p) {
        if (pressed) {
            /* a press outside: dismiss every grabbing popup of the client, topmost first */
            for (int k = 0; k < WL_POPS; k++) {
                struct wpop *t = pop_grabbing();
                if (!t) break;
                t->o->c->input_ms = t->o->c->act_ms = 0;  /* a fenced client may not take the next click too */
                pop_done(t);
            }
            swallow_btn |= pressed;
            wm_set_capture_none();
            return 1;
        }
        if (swallow_btn & released) { wm_set_capture_none(); swallow_btn &= (uint8_t)~released; return 1; }
        /* the window that took the press gets its release too (wm.c).  It used to be lost when the press had opened a
         * list: the program thought the button was still down, and the next click anywhere in it opened the same list again. */
        return 0;
    }
    pop_send(p, x, y, pressed, released, wheel, hwheel, moved);
    if (released) wm_set_capture_none();
    return 1;
}

#include "wl_input.h"
#include "wl_clip.h"
#include "wl_dnd.h"
#include "wl_tasks.h"
#include "wl_cast.h"
#include "wl_tray.h"

/* ------------------------------------------------------------ commits */
/* returns 1 when every copied pixel is opaque (alpha 255, or a format without alpha) */
static int buf_copy_rect(struct wsurf *s, struct wbuf *b, struct ui_rect r)
{
    struct memfd *m = b->pool->m;
    int here = b->pool->fc != 0 && !b->pool->dma;         /* a fenced client's: all rows are read first, never where they lie (a dma-buf cannot shrink) */
    if (here) memfd_rows(m, (uint64_t)b->off + (uint64_t)r.y * (uint64_t)b->stride + (uint64_t)r.x * 4, (uint64_t)b->stride,
                         s->px + (size_t)r.y * (size_t)s->bw + (size_t)r.x, (uint64_t)s->bw * 4, (uint64_t)r.w * 4, r.h);
    uint32_t all = 0xFF000000u;
    for (int y = r.y; y < r.y + r.h; y++) {
        uint64_t off = (uint64_t)b->off + (uint64_t)y * (uint64_t)b->stride + (uint64_t)r.x * 4;
        uint32_t *d = s->px + (size_t)y * (size_t)s->bw + (size_t)r.x;
        size_t n = (size_t)r.w * 4;
        const uint32_t *p = here ? d : memfd_ptr(m, off, n);
        if (b->fmt == 1) {                                /* XRGB: copy and make opaque */
            if (p) px_copy(d, p, r.w, 0xFFFFFFFFu, 0xFF000000u);
            else {
                if (memfd_read(m, off, d, n)) memset(d, 0, n);
                for (int x = 0; x < r.w; x++) d[x] |= 0xFF000000u;
            }
            continue;
        }
        if (p) {                                          /* ARGB: copy and note whether any alpha < 255 */
            all &= px_copy(d, p, r.w, 0xFFFFFFFFu, 0);
        } else {
            if (memfd_read(m, off, d, n)) memset(d, 0, n);
            for (int x = 0; x < r.w; x++) all &= d[x];
        }
    }
    return b->fmt == 1 || (all & 0xFF000000u) == 0xFF000000u;
}

static int rect_clip(struct ui_rect *r, int w, int h)
{
    if (r->x < 0) { r->w += r->x; r->x = 0; }
    if (r->y < 0) { r->h += r->y; r->y = 0; }
    if (r->x + r->w > w) r->w = w - r->x;
    if (r->y + r->h > h) r->h = h - r->y;
    return r->w > 0 && r->h > 0;
}
/* a number from a client that places or sizes something: none here is larger than this, and sums of a few such
 * numbers stay numbers (a damage of INT_MAX, 0, 1, 1 used to be written far outside the picture) */
static int near0(int v) { return v > 0x4000 ? 0x4000 : v < -0x4000 ? -0x4000 : v; }
static void rect_union(struct ui_rect *a, int *has, int x, int y, int w, int h)
{
    if (w <= 0 || h <= 0) return;
    if (w > 0x4000) w = 0x4000;
    if (h > 0x4000) h = 0x4000;
    x = near0(x);
    y = near0(y);
    if (!*has) { a->x = x; a->y = y; a->w = w; a->h = h; *has = 1; return; }
    int x1 = a->x + a->w > x + w ? a->x + a->w : x + w, y1 = a->y + a->h > y + h ? a->y + a->h : y + h;
    if (x < a->x) a->x = x;
    if (y < a->y) a->y = y;
    a->w = x1 - a->x;
    a->h = y1 - a->y;
}

/* the opaque-tile mask of the tiles rect r touches (all_op: r is known all opaque) */
static void tiles_update(struct wsurf *s, struct ui_rect r, int all_op)
{
    if (!s->tm) return;
    int c0 = r.x / 32, c1 = (r.x + r.w - 1) / 32, r0 = r.y / 32, r1 = (r.y + r.h - 1) / 32;
    for (int tr = r0; tr <= r1 && tr < s->tmh; tr++)
        for (int tc = c0; tc <= c1 && tc < s->tmw; tc++) {
            int x0 = tc * 32, y0 = tr * 32, x1 = x0 + 32 > s->bw ? s->bw : x0 + 32, y1 = y0 + 32 > s->bh ? s->bh : y0 + 32;
            if (all_op && x0 >= r.x && y0 >= r.y && x1 <= r.x + r.w && y1 <= r.y + r.h) { s->tm[tr * s->tmw + tc] = 1; continue; }
            uint32_t all = 0xFF000000u;
            for (int y = y0; y < y1 && (all >> 24) == 255; y++) {
                const uint32_t *p = s->px + (size_t)y * (size_t)s->bw;
                for (int x = x0; x < x1; x++) all &= p[x];
            }
            s->tm[tr * s->tmw + tc] = (all >> 24) == 255;
        }
}

uint32_t wl_commits_total;                      /* every client's commits (wm.statlog) */

/* the opaque region covers the whole surface: its pixels' alpha means nothing.  Games ask for that (GLFW)
 * and leave alpha 0 in what they draw: Minecraft's world was see-through */
static int surf_solid(struct wsurf *s)
{
    int lw = surf_lw(s), lh = surf_lh(s);
    int64_t left = (int64_t)lw * lh;
    for (int i = 0; i < s->op.n && left > 0; i++) {
        struct ui_rect r = s->op.r[i];
        if (rect_clip(&r, lw, lh)) left -= (int64_t)r.w * r.h;
    }
    return s->has && left <= 0;
}

static void surf_commit(struct wsurf *s)
{
    struct wlc *c = s->o->c;
    c->commits++;
    wl_commits_total++;
    if (cons) con_commit(s);
    /* a commit with no new buffer and nothing else changed (Firefox
     * commits only to get its next frame callback, 60 times a second) repaints
     * nothing: it used to invalidate the whole window, and CPU 0 composed
     * 1280x972 pixels per frame for nothing (99% busy on the test laptop) */
    int quiet = !s->p_attach && !s->vchanged && (!s->p_scale || s->p_scale == s->scale);
    s->vchanged = 0;
    if (s->p_scale) { s->scale = s->p_scale; s->p_scale = 0; }
    int full = 0, newbuf = 0;
    struct ui_rect bd = { 0, 0, 0, 0 };
    if (s->p_attach) {
        s->p_attach = 0;
        if (s->p_null) {
            wm_worker_wait();                             /* the worker may be painting it */
            kmfree(s->px);
            kmfree(s->tm);
            s->tm = 0;
            s->px = 0;
            s->has = 0;
            s->bw = s->bh = 0;
        } else {
            struct wlo *bo = obj_get(c, s->p_bid);
            if (bo && bo->uid == s->p_buid && bo->ifc == &I_buffer) {
                struct wbuf *b = bo->data;
                if (b->w != s->bw || b->h != s->bh || !s->px) {
                    if (c->fenced && fence_memory(s, b->w, b->h)) { wl_error(c, 1, 2, "too much picture memory"); return; }
                    uint32_t *np = kmalloc((size_t)b->w * (size_t)b->h * 4);
                    if (!np) { wl_error(c, 1, 2, "out of memory for a surface"); return; }
                    int tw = (b->w + 31) / 32, th = (b->h + 31) / 32;
                    uint8_t *ntm = kmalloc((size_t)tw * (size_t)th);
                    if (ntm) memset(ntm, 0, (size_t)tw * (size_t)th);
                    wm_worker_wait();                     /* the worker may be painting the old one */
                    kmfree(s->px);
                    kmfree(s->tm);
                    s->tm = ntm;
                    s->tmw = tw;
                    s->tmh = th;
                    s->px = np;
                    s->bw = b->w;
                    s->bh = b->h;
                    s->opaque = 0;
                    full = 1;
                }
                s->fmt_a = b->fmt == 0;
                int has = 0;
                if (full) { bd.x = 0; bd.y = 0; bd.w = s->bw; bd.h = s->bh; has = 1; }
                else {
                    if (s->p_hasbdmg) rect_union(&bd, &has, s->p_bdmg.x, s->p_bdmg.y, s->p_bdmg.w, s->p_bdmg.h);
                    if (s->p_hasdmg) {
                        int sc = s->scale > 0 ? s->scale : 1;
                        if (s->vp_w || s->vp_h) { bd.x = 0; bd.y = 0; bd.w = s->bw; bd.h = s->bh; has = 1; }
                        else rect_union(&bd, &has, s->p_dmg.x * sc, s->p_dmg.y * sc, s->p_dmg.w * sc, s->p_dmg.h * sc);
                    }
                }
                if (has && rect_clip(&bd, s->bw, s->bh)) {
                    wm_worker_wait();             /* not under the worker's paint of this frame */
                    uint64_t ct = clock_us();
                    int op = buf_copy_rect(s, b, bd);
                    wl_copy_us += clock_us() - ct;
                    int whole = bd.x == 0 && bd.y == 0 && bd.w == s->bw && bd.h == s->bh;
                    s->opaque = whole ? op : s->opaque && op;
                    tiles_update(s, bd, b->fmt == 1 || op);
                } else bd.w = bd.h = 0;
                s->has = 1;
                newbuf = 1;
                post(c, bo->id, 0, "");                          /* wl_buffer.release: copied */
            }
        }
    }
    s->p_hasdmg = s->p_hasbdmg = 0;
    if (s->p_hasop) { s->op = s->p_op; s->p_hasop = 0; }
    int alpha = s->fmt_a && !surf_solid(s), turned = alpha != s->alpha;
    if (turned) {                                         /* every pixel looks different, damaged or not */
        wm_worker_wait();
        s->alpha = alpha;
        full = 1;
    }
    /* frame callbacks wait for the next display frame */
    if (s->p_frames) {
        struct wlo **tail = &s->frames;
        while (*tail) tail = &(*tail)->next;
        *tail = s->p_frames;
        s->p_frames = 0;
    }
    if (s == cur_surf) cursor_look();                     /* the pointer's own picture */
    if (s->role == ROLE_DND) dnd_commit(s);               /* dnd: a drag's icon */
    s->painted = !newbuf;
    s->commit_ms = clock_ms();
    struct wsurf *root = surf_root(s);
    if (root->role == ROLE_XDG && root->xs) {
        struct wxs *xs = root->xs;
        if (root == s && !xs->initial_done && (xs->top || xs->pop)) {
            xs->initial_done = 1;
            if (xs->top) {
                struct wlc *cc = xs->top->o->c;
                if (xs->top->o->ver >= 4)
                    post(cc, xs->top->o->id, 2, "ii", ls(wm_screen_w()), ls(wm_work_h() - (top_wants_csd(xs->top) ? 0 : UI_TITLE_H)));
                if (xs->top->o->ver >= 5) { uint32_t caps[3] = { 2, 3, 4 }; post(cc, xs->top->o->id, 3, "a", (const void *)caps, 12u); }
                top_sess(xs->top, 0);
                if (xs->top->fs) { int ow, oh; wm_out_size(0, 0, &ow, &oh); top_configure(xs->top, ow, oh); }   /* multimon: the primary */
                else top_configure(xs->top, xs->top->want_w, xs->top->want_h);
            } else {
                int x, y;
                pop_place(xs->pop, &x, &y);
                post(c, xs->pop->o->id, 0, "iiii", ls(x), ls(y), xs->pop->pos.w, xs->pop->pos.h);
                xs->serial = next_serial();
                post(c, xs->o->id, 0, "u", xs->serial);
            }
            if (!s->has) { flush(c); return; }
        }
        if (xs->top && xs->top->used) {
            struct ui_rect d = bd;
            int ox, oy;
            surf_offset(s, &ox, &oy);
            int sc = s->scale > 0 ? s->scale : 1;
            if (wsc == 100 || !s->bw || !s->bh) {
                d.x = d.x / sc + ox; d.y = d.y / sc + oy; d.w = (d.w + sc - 1) / sc + 1; d.h = (d.h + sc - 1) / sc + 1;
            } else {                                      /* buffer -> screen pixels: the surface's size on the screen over the buffer's */
                int64_t lw = surf_lw(s), lh = surf_lh(s);
                int x0 = (int)(d.x * lw / s->bw), y0 = (int)(d.y * lh / s->bh);
                int x1 = (int)(((int64_t)(d.x + d.w) * lw + s->bw - 1) / s->bw), y1 = (int)(((int64_t)(d.y + d.h) * lh + s->bh - 1) / s->bh);
                d.x = x0 + ox; d.y = y0 + oy; d.w = x1 - x0 + 1; d.h = y1 - y0 + 1;
            }
            if (root == s) top_commit(xs->top, newbuf ? &d : 0, full || (!quiet && (s->vp_w || s->vp_h)), quiet);
            else if (xs->top->win && newbuf && !turned) {
                int gx, gy;
                top_off(xs->top, &gx, &gy);
                ui_window_invalidate(xs->top->win, d.x - gx, d.y - gy, d.w, d.h);
            }
            else if (xs->top->win && (turned || !quiet)) ui_window_invalidate(xs->top->win, 0, 0, -1, -1);
        } else if (xs->pop && xs->pop->used) {
            if (root->has && xs->pop->o) pop_show(xs->pop);
            else if (root == s && xs->pop->L) { wm_layer_free(xs->pop->L); xs->pop->L = 0; }
        }
    }
    flush(c);
}

/* ------------------------------------------------------------ frame clock */
static uint64_t next_frame_ms;
uint64_t wl_cb_n, wl_cb_lat_ms;
/* frame callbacks go out on the 60 Hz ticks only (16.67 ms apart from frame_t0) */
static int frames_tick(void)
{
    uint64_t now = clock_ms();
    int pending = 0;
    int due = now >= next_frame_ms;
    if (due) next_frame_ms = frame_t0 + ((now - frame_t0) * 3 / 50 + 1) * 50 / 3;
    for (int i = 0; i < WLC_MAX; i++) {
        struct wlc *c = &clients[i];
        if (!c->used || c->dead) continue;
        int sent = 0;
        for (uint32_t id = 1; id < c->nobjs; id++) {
            struct wlo *o = c->objs[id];
            if (!o || o->ifc != &I_surface) continue;
            struct wsurf *s = o->data;
            if (!s->frames) continue;
            /* shown by the window, or nothing will show it soon */
            struct wsurf *root = surf_root(s);
            int visible = root->role == ROLE_XDG && root->xs &&
                          ((root->xs->top && root->xs->top->win) || (root->xs->pop && root->xs->pop->L));
            if (due && (s->painted || !visible || now - s->commit_ms >= 100)) {
                wl_cb_n++;                                /* commit -> callback (wm's 30 s summary) */
                wl_cb_lat_ms += now - s->commit_ms;
                while (s->frames) {
                    struct wlo *cb = s->frames;
                    s->frames = cb->next;
                    post(c, cb->id, 0, "u", (uint32_t)now);
                    obj_destroy(cb);
                    c->frames++;
                }
                sent = 1;
            } else pending = 1;
        }
        if (sent) flush(c);
    }
    return pending;
}

/* ------------------------------------------------------------ wl_display, wl_registry */
static int global_there(struct wlc *c, const struct wlg *g)
{
    if (g->ifc == &I_cast) return c->fenced;              /* screen-share: what our own programs need they read from /dev/fb */
    if (g->ifc == &I_tray) return !c->fenced || c->known[0];          /* a package's own, not DeviBuilder's apps (wl_tray.h) */
    if (c->fenced) return fence_global(g->ifc);
    return g->ifc == &I_dmabuf ? dmabuf_there() : g->ifc == &I_dcmgr ? c->clipctl : g->ifc == &I_scr ? c->scrctl : g->ifc == &I_tasks ? c->tasksctl :
           g->ifc == &I_fsmgr ? wsc != 100 : 1;
}
static void d_display(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    (void)o;
    if (op == 0) {                                        /* sync */
        struct wlo *cb = obj_new(c, a[0].u, &I_callback, 1, 0);
        if (!cb) return;
        post(c, cb->id, 0, "u", serial_n);
        obj_destroy(cb);
    } else {                                              /* get_registry */
        struct wlo *r = obj_new(c, a[0].u, &I_registry, 1, 0);
        if (!r) return;
        for (int i = 0; i < N(globals); i++) if (global_there(c, &globals[i])) post(c, r->id, 0, "usu", (uint32_t)(i + 1), globals[i].ifc->name, (uint32_t)globals[i].version);
        for (int i = 1; i < comp_nout; i++) post(c, r->id, 0, "usu", (uint32_t)(OUT_GLOBAL + i), "wl_output", 4u);   /* multimon: the other outputs */
    }
}

static void d_registry(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    (void)o; (void)op;
    uint32_t name = a[0].u, ver = a[2].u;
    if (name > OUT_GLOBAL && name < OUT_GLOBAL + (uint32_t)comp_nout) {     /* multimon: output name - OUT_GLOBAL */
        if (strcmp(a[1].s ? a[1].s : "", "wl_output")) { wl_error(c, o->id, 0, "bind: wrong interface"); return; }
        if (!ver || ver > 4) { wl_error(c, o->id, 0, "bind: bad version"); return; }
        struct wlo *n = obj_new(c, a[3].u, &I_output, (int)ver, (void *)(uintptr_t)(name - OUT_GLOBAL + 1));
        if (n) bind_output(c, n);
        return;
    }
    if (!name || name > (uint32_t)N(globals)) { wl_error(c, o->id, 0, "bind: no such global"); return; }
    const struct wlg *g = &globals[name - 1];
    if (!global_there(c, g)) { wl_error(c, o->id, 0, "bind: no such global"); return; }
    if (strcmp(a[1].s ? a[1].s : "", g->ifc->name)) { wl_error(c, o->id, 0, "bind: wrong interface"); return; }
    if (!ver || ver > (uint32_t)g->version) { wl_error(c, o->id, 0, "bind: bad version"); return; }
    struct wlo *n = obj_new(c, a[3].u, g->ifc, (int)ver, 0);
    if (n && g->bind) g->bind(c, n);
}

/* ------------------------------------------------------------ compositor, surface, region */
static void d_compositor(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    if (op == 0) {
        struct wsurf *s = kzalloc(sizeof *s);
        if (!s) { wl_error(c, 1, 2, "out of memory"); return; }
        s->scale = 1;
        struct wlo *n = obj_new(c, a[0].u, &I_surface, o->ver, s);
        if (!n) { kmfree(s); return; }
        s->o = n;
    } else {
        struct wregion *r = kzalloc(sizeof *r);
        if (!r) { wl_error(c, 1, 2, "out of memory"); return; }
        if (!obj_new(c, a[0].u, &I_region, 1, r)) kmfree(r);
    }
}

static void sub_unlink(struct wsurf *s)
{
    if (!s->parent) return;
    wm_worker_wait();                                     /* the worker may be walking the tree */
    for (struct wsurf **p = &s->parent->subs; *p; p = &(*p)->sib)
        if (*p == s) { *p = s->sib; break; }
    s->parent = 0;
    s->sib = 0;
}

static void x_surface(struct wlo *o)
{
    struct wsurf *s = o->data;
    if (!s) return;
    dnd_surface_gone(s);
    con_surface_gone(s);
    if (ptr_focus == s) ptr_focus = 0;
    if (kbd_focus == s) kbd_focus = 0;
    while (s->p_frames) { struct wlo *cb = s->p_frames; s->p_frames = cb->next; obj_destroy(cb); }
    while (s->frames) { struct wlo *cb = s->frames; s->frames = cb->next; obj_destroy(cb); }
    wm_worker_wait();                                     /* not while the worker paints this surface */
    /* children lose their parent; the parent forgets us */
    while (s->subs) { struct wsurf *ch = s->subs; s->subs = ch->sib; ch->parent = 0; ch->sib = 0; }
    struct wsurf *par = s->parent;
    sub_unlink(s);
    if (par) { struct wsurf *r = surf_root(par); if (r->xs && r->xs->top && r->xs->top->win) ui_window_invalidate(r->xs->top->win, 0, 0, -1, -1); }
    if (s->xs) s->xs->s = 0;
    if (s->subo) s->subo->data = 0;
    if (s->vpo) s->vpo->data = 0;
    if (s->fso) s->fso->data = 0;
    kmfree(s->px);
    kmfree(s->tm);
    kmfree(s);
    o->data = 0;
}

static void d_surface(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    struct wsurf *s = o->data;
    switch (op) {
    case 0: obj_destroy(o); return;
    case 1:                                               /* attach */
        s->p_attach = 1;
        s->p_null = !a[0].o;
        if (a[0].o && a[0].o->ifc != &I_buffer) { wl_error(c, o->id, 0, "attach: not a wl_buffer"); return; }
        s->p_bid = a[0].o ? a[0].o->id : 0;
        s->p_buid = a[0].o ? a[0].o->uid : 0;
        if (s->role == ROLE_DND) dnd_offset(s, (int)a[1].u, (int)a[2].u);     /* dnd: moves a drag's icon */
        return;
    case 2: rect_union(&s->p_dmg, &s->p_hasdmg, (int)a[0].u, (int)a[1].u, (int)a[2].u, (int)a[3].u); return;
    case 3: {                                             /* frame */
        struct wlo *cb = obj_new(c, a[0].u, &I_callback, 1, 0);
        if (!cb) return;
        struct wlo **t = &s->p_frames;
        while (*t) t = &(*t)->next;
        *t = cb;
        return;
    }
    case 4:                                               /* opaque region: a copy, the client may destroy its own (surf_solid) */
        if (a[0].o && a[0].o->ifc != &I_region) { wl_error(c, o->id, 0, "set_opaque_region: not a wl_region"); return; }
        if (a[0].o) { s->p_op = *(struct wregion *)a[0].o->data; region_sp(&s->p_op); }
        else s->p_op.n = 0;
        s->p_hasop = 1;
        return;
    case 5: return;                                       /* input region: not used */
    case 6: surf_commit(s); return;
    case 7: return;                                       /* buffer transform: normal only */
    case 8:
        if ((int)a[0].u < 1) { wl_error(c, o->id, 0, "invalid scale"); return; }
        s->p_scale = (int)a[0].u > 64 ? 64 : (int)a[0].u;
        return;
    case 9: rect_union(&s->p_bdmg, &s->p_hasbdmg, (int)a[0].u, (int)a[1].u, (int)a[2].u, (int)a[3].u); return;
    case 10:                                              /* offset: only a drag's icon moves by it */
        if (s->role == ROLE_DND) dnd_offset(s, (int)a[0].u, (int)a[1].u);
        return;
    }
}

/* ------------------------------------------------------------ subsurfaces */
static void d_subcomp(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    if (op == 0) { obj_destroy(o); return; }
    struct wsurf *s = surf_of(a[1].o), *p = surf_of(a[2].o);
    if (!s || !p) { wl_error(c, o->id, 0, "get_subsurface: not a surface"); return; }
    if (s == p || s->role != ROLE_NONE || surf_root(p) == s) { wl_error(c, o->id, s == p ? 1 : 0, "get_subsurface: bad surface"); return; }
    struct wlo *n = obj_new(c, a[0].u, &I_subsurf, 1, s);
    if (!n) return;
    s->subo = n;
    s->role = ROLE_SUB;
    wm_worker_wait();                                     /* the tree changes */
    s->parent = p;
    struct wsurf **t = &p->subs;
    while (*t) t = &(*t)->sib;
    *t = s;
}
static void x_subsurf(struct wlo *o)
{
    struct wsurf *s = o->data;                            /* 0 when the surface went first */
    if (s) {
        struct wsurf *r = s->parent ? surf_root(s->parent) : 0;
        sub_unlink(s);
        s->role = ROLE_NONE;
        s->subo = 0;
        if (r && r->xs && r->xs->top && r->xs->top->win) ui_window_invalidate(r->xs->top->win, 0, 0, -1, -1);
    }
    o->data = 0;
}
static void d_subsurf(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    (void)c;
    struct wsurf *s = o->data;
    if (op == 0) { obj_destroy(o); return; }
    if (!s) return;
    if (op == 1) {
        s->sx = sp((int)a[0].u);                          /* kept in screen pixels */
        s->sy = sp((int)a[1].u);
        struct wsurf *r = surf_root(s);
        if (r->xs && r->xs->top && r->xs->top->win) ui_window_invalidate(r->xs->top->win, 0, 0, -1, -1);
    }
}

/* ------------------------------------------------------------ shm */
static void bind_shm(struct wlc *c, struct wlo *o)
{
    post(c, o->id, 0, "u", 0u);                           /* ARGB8888 */
    post(c, o->id, 0, "u", 1u);                           /* XRGB8888 */
}
static void pool_put(struct wbuf_pool *p)
{
    if (!p || --p->refs > 0) return;
    if (p->fc) p->fc->npools--;
    proc_pfile_put(p->f);
    kmfree(p);
}
static void d_shm(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    if (op == 1) { obj_destroy(o); return; }
    struct memfd *m = c->fenced ? memfd_unmapped(a[1].f) : memfd_of(a[1].f);
    int32_t size = (int32_t)a[2].u;
    if (c->fenced && fence_pools(c)) { wl_error(c, 1, 2, "too many pools"); return; }
    if (!m) { wl_error(c, o->id, 2, "create_pool: the fd is not a memfd or /dev/shm object"); return; }
    if (size <= 0 || (uint64_t)size > memfd_size(m)) { wl_error(c, o->id, 2, "create_pool: bad size"); return; }
    struct wbuf_pool *p = kzalloc(sizeof *p);
    if (!p) { wl_error(c, 1, 2, "out of memory"); return; }
    p->refs = 1;
    p->f = a[1].f;
    a[1].f = 0;
    p->m = m;
    p->size = size;
    if (c->fenced) { p->fc = c; c->npools++; }
    if (!obj_new(c, a[0].u, &I_pool, 1, p)) pool_put(p);
}
static void x_pool(struct wlo *o) { pool_put(o->data); o->data = 0; }
static void d_pool(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    struct wbuf_pool *p = o->data;
    if (op == 1) { obj_destroy(o); return; }
    if (op == 2) {
        int32_t sz = (int32_t)a[0].u;
        if (sz < p->size || (uint64_t)sz > memfd_size(p->m)) { wl_error(c, o->id, 2, "resize: bad size"); return; }
        p->size = sz;
        return;
    }
    int32_t off = (int32_t)a[1].u, w = (int32_t)a[2].u, h = (int32_t)a[3].u, st = (int32_t)a[4].u;
    uint32_t fmt = a[5].u;
    if (fmt > 1) { wl_error(c, o->id, 0, "create_buffer: format not offered"); return; }
    if (w <= 0 || h <= 0 || w > 8192 || h > 8192 || st < w * 4 || off < 0 ||
        (int64_t)off + (int64_t)(h - 1) * st + (int64_t)w * 4 > p->size) {
        wl_error(c, o->id, 1, "create_buffer: outside the pool");
        return;
    }
    if (c->fenced && fence_size(w, h)) { wl_error(c, 1, 2, "create_buffer: far larger than the screen"); return; }
    if (c->fenced && st - w * 4 > 4096) { wl_error(c, 1, 2, "create_buffer: its rows lie too far apart"); return; }   /* memfd_rows reads what is between them */
    struct wbuf *b = kzalloc(sizeof *b);
    if (!b) { wl_error(c, 1, 2, "out of memory"); return; }
    b->pool = p;
    p->refs++;
    b->off = off; b->w = w; b->h = h; b->stride = st; b->fmt = fmt;
    struct wlo *n = obj_new(c, a[0].u, &I_buffer, 1, b);
    if (!n) { pool_put(p); kmfree(b); return; }
    b->o = n;
}
static void x_buffer(struct wlo *o)
{
    struct wbuf *b = o->data;
    if (!b) return;
    pool_put(b->pool);
    kmfree(b);
    o->data = 0;
}
static void d_buffer(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    (void)c; (void)op; (void)a;
    obj_destroy(o);
}

#include "wl_dmabuf.c"          /* zwp_linux_dmabuf_v1 */

/* ------------------------------------------------------------ output */
/* multimon: output 0 is the old global, the others are OUT_GLOBAL + i (o->data = i + 1); each says its place in the
 * desktop, size and name.  With one output: the screen at 0,0, "DV-1", as before. */
static void bind_output(struct wlc *c, struct wlo *o)
{
    int i = o->data ? (int)(uintptr_t)o->data - 1 : 0;
    if (i < 0 || i >= comp_nout) i = 0;
    const struct comp_out *out = &comp_outs[i];
    int w = comp_nout > 1 ? out->w : wm_screen_w(), h = comp_nout > 1 ? out->h : vga_h;
    int mw = out->mm_w ? out->mm_w : w * 254 / 960, mh = out->mm_h ? out->mm_h : h * 254 / 960;
    o->next = c->outputs;
    c->outputs = o;
    post(c, o->id, 0, "iiiiissi", out->x, out->y, mw, mh, 0, "DeviOS", "Display", 0);
    post(c, o->id, 1, "uiii", 3u, w, h, out->mhz ? out->mhz : 60000);
    if (o->ver >= 2) post(c, o->id, 3, "i", (wsc + 99) / 100);   /* scaling: 2 above 100 % (integer clients draw larger) */
    if (o->ver >= 4) { post(c, o->id, 4, "s", comp_nout > 1 ? out->name : "DV-1"); post(c, o->id, 5, "s", "DeviOS display"); }
    if (o->ver >= 2) post(c, o->id, 2, "");
}
static void d_output(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    (void)c; (void)op; (void)a;
    obj_destroy(o);
}

/* ------------------------------------------------------------ seat */
static void bind_seat(struct wlc *c, struct wlo *o)
{
    post(c, o->id, 0, "u", 3u);                           /* pointer | keyboard */
    if (o->ver >= 2) post(c, o->id, 1, "s", "seat0");
}
static void d_seat(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    if (op == 3) { obj_destroy(o); return; }
    if (op == 0) {
        struct wlo *p = obj_new(c, a[0].u, &I_pointer, o->ver, 0);
        if (!p) return;
        p->next = c->pointers;
        c->pointers = p;
    } else if (op == 1) {
        struct wlo *k = obj_new(c, a[0].u, &I_keyboard, o->ver, 0);
        if (!k) return;
        k->next = c->keyboards;
        c->keyboards = k;
        /* everybody has the same open file and could write in it: a fenced client gets one of its own */
        struct pfile *kf = c->fenced ? memfd_kernel("xkb-keymap", wl_keymap_us, wl_keymap_us_len) : keymap_f;
        if (kf) post(c, k->id, 0, "uhu", 1u, kf, (uint32_t)wl_keymap_us_len);
        else post(c, k->id, 0, "uhu", 0u, kf, 0u);
        if (c->fenced) proc_pfile_put(kf);
        if (k->ver >= 4) post(c, k->id, 5, "ii", 30, 500);
        if (kbd_focus && kbd_focus->o->c == c)
        {
            uint32_t held[32], nh = keys_enter(held, 32), d = mods_dep(input_mods()), l = mods_lock(input_mods());
            post(c, k->id, 1, "uoa", next_serial(), kbd_focus->o->id, (const void *)held, nh * 4);
            post(c, k->id, 4, "uuuuu", next_serial(), d, 0u, l, 0u);
        }
    } else {
        obj_new(c, a[0].u, &I_touch, o->ver, 0);
    }
}
static void d_release0(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    (void)c; (void)op; (void)a;
    obj_destroy(o);
}

/* ------------------------------------------------------------ xdg_wm_base and friends */
static void d_wmbase(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    switch (op) {
    case 0: obj_destroy(o); return;
    case 1: {
        struct wpos *p = kzalloc(sizeof *p);
        if (!p) { wl_error(c, 1, 2, "out of memory"); return; }
        if (!obj_new(c, a[0].u, &I_positioner, o->ver, p)) kmfree(p);
        return;
    }
    case 2: {
        struct wsurf *s = surf_of(a[1].o);
        if (!s) { wl_error(c, o->id, 2, "get_xdg_surface: not a surface"); return; }
        if (s->role != ROLE_NONE || s->xs || s->has) { wl_error(c, o->id, 0, "get_xdg_surface: surface has a role or a buffer"); return; }
        struct wxs *xs = kzalloc(sizeof *xs);
        if (!xs) { wl_error(c, 1, 2, "out of memory"); return; }
        struct wlo *n = obj_new(c, a[0].u, &I_xsurf, o->ver, xs);
        if (!n) { kmfree(xs); return; }
        xs->o = n;
        xs->s = s;
        s->xs = xs;
        s->role = ROLE_XDG;
        return;
    }
    case 3: alive_pong(c); return;                        /* pong */
    }
}
static void x_positioner(struct wlo *o) { kmfree(o->data); o->data = 0; }
static void d_positioner(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    struct wpos *p = o->data;
    switch (op) {
    case 0: obj_destroy(o); return;
    case 1:
        if ((int)a[0].u <= 0 || (int)a[1].u <= 0) { wl_error(c, o->id, 0, "set_size: not positive"); return; }
        p->w = near0((int)a[0].u); p->h = near0((int)a[1].u); return;
    case 2:
        if ((int)a[2].u < 0 || (int)a[3].u < 0) { wl_error(c, o->id, 0, "set_anchor_rect: negative size"); return; }
        p->ar.x = near0((int)a[0].u); p->ar.y = near0((int)a[1].u); p->ar.w = near0((int)a[2].u); p->ar.h = near0((int)a[3].u); return;
    case 3: p->anchor = a[0].u; return;
    case 4: p->gravity = a[0].u; return;
    case 5: p->cadj = a[0].u; return;
    case 6: p->ox = near0((int)a[0].u); p->oy = near0((int)a[1].u); return;
    default: return;                                      /* reactive, parent size, parent configure */
    }
}
static void x_xsurf(struct wlo *o)
{
    struct wxs *xs = o->data;
    if (!xs) return;
    if (xs->top) xs->top->xs = 0;
    if (xs->pop) {
        if (xs->pop->L) { wm_layer_free(xs->pop->L); xs->pop->L = 0; }
        xs->pop->grab = 0;
        xs->pop->xs = 0;
    }
    if (xs->s) { xs->s->xs = 0; xs->s->role = ROLE_NONE; }
    /* popups whose parent this was lose it */
    for (int i = 0; i < WL_POPS; i++) if (pops[i].used && pops[i].parent == xs) pops[i].parent = 0;
    kmfree(xs);
    o->data = 0;
}
static void d_xsurf(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    struct wxs *xs = o->data;
    switch (op) {
    case 0:
        if (xs && (xs->top || xs->pop)) { wl_error(c, o->id, 1, "xdg_surface destroyed before its role object"); return; }
        obj_destroy(o);
        return;
    case 1: {
        if (xs->top || xs->pop) { wl_error(c, o->id, 1, "get_toplevel: already has a role"); return; }
        struct wtop *t = 0;
        for (int i = 0; i < WL_TOPS; i++) if (!tops[i].used) { t = &tops[i]; break; }
        if (!t || (c->fenced && fence_windows(c))) { wl_error(c, 1, 2, "too many toplevels"); return; }
        memset(t, 0, sizeof *t);
        struct wlo *n = obj_new(c, a[0].u, &I_toplevel, o->ver, t);
        if (!n) return;
        t->used = 1;
        t->o = n;
        t->xs = xs;
        xs->top = t;
        if (c->fenced) fence_id(c, t->app_id, sizeof t->app_id, c->app_id);
        if (c->known[0]) strlcpy(t->title, c->kname, sizeof t->title);
        return;
    }
    case 2: {
        if (xs->top || xs->pop) { wl_error(c, o->id, 1, "get_popup: already has a role"); return; }
        struct wxs *par = a[1].o && a[1].o->ifc == &I_xsurf ? a[1].o->data : 0;
        if (!a[2].o || a[2].o->ifc != &I_positioner) { wl_error(c, o->id, 0, "get_popup: not a positioner"); return; }
        struct wpos *pos = a[2].o->data;
        if (!pos->w || !pos->h) { wl_error(c, o->id, 2, "get_popup: incomplete positioner"); return; }
        struct wpop *p = 0;
        for (int i = 0; i < WL_POPS; i++) if (!pops[i].used) { p = &pops[i]; break; }
        if (!p || (c->fenced && fence_popups(c))) { wl_error(c, 1, 2, "too many popups"); return; }
        memset(p, 0, sizeof *p);
        struct wlo *n = obj_new(c, a[0].u, &I_popup, o->ver, p);
        if (!n) return;
        p->used = 1;
        p->o = n;
        p->xs = xs;
        p->parent = par;
        p->pos = *pos;                                    /* the client may destroy the positioner now */
        xs->pop = p;
        return;
    }
    case 3:
        for (int i = 0; i < 4; i++) a[i].u = (uint32_t)near0((int)a[i].u);
        if ((int)a[2].u <= 0 || (int)a[3].u <= 0) { wl_error(c, o->id, 2, "set_window_geometry: not positive"); return; }
        if (wsc != 100) {                                 /* kept in screen pixels */
            int gx = sp((int)a[0].u), gy = sp((int)a[1].u), gw = sp((int)a[2].u), gh = sp((int)a[3].u);
            a[0].u = (uint32_t)gx; a[1].u = (uint32_t)gy; a[2].u = (uint32_t)(gw > 0 ? gw : 1); a[3].u = (uint32_t)(gh > 0 ? gh : 1);
        }
        if (!xs->geom_set || xs->geom.x != (int)a[0].u || xs->geom.y != (int)a[1].u || xs->geom.w != (int)a[2].u ||
            xs->geom.h != (int)a[3].u) {
            if (xs->s) xs->s->vchanged = 1;
        }
        xs->geom.x = (int)a[0].u; xs->geom.y = (int)a[1].u; xs->geom.w = (int)a[2].u; xs->geom.h = (int)a[3].u;
        xs->geom_set = 1;
        return;
    case 4: xs->acked = a[0].u; return;                   /* ack_configure */
    }
}

static void x_toplevel(struct wlo *o)
{
    struct wtop *t = o->data;
    if (!t) return;
    struct wlc *c = o->c;
    if (c->sess && t->sess_asked && t->win) {
        uint32_t id = o->id;
        top_orphan(t);                                    /* keeps the picture; the session closes or ghosts it */
        sess_toplevel_gone(c->sess, id);
        o->data = 0;
        return;
    }
    if (c->sess && t->sess_asked) sess_toplevel_gone(c->sess, o->id);
    if (t->xs) t->xs->top = 0;
    t->xs = 0;
    t->o = 0;
    if (t->win) top_unmap(t);
    t->used = 0;
    o->data = 0;
}
/* the whole screen, and back to the size and place from before */
static void top_fullscreen(struct wtop *t, int on)
{
    if (t->fs == on) {                                    /* a client may wait for an answer to its request */
        if (t->win) { int cw, ch; ui_window_size(t->win, &cw, &ch); top_configure(t, cw, ch); }
        return;
    }
    t->fs = on;
    if (!t->win) {
        int ow, oh;
        wm_out_size(0, 0, &ow, &oh);                      /* multimon: it opens on the primary */
        if (t->xs && t->xs->initial_done) top_configure(t, on ? ow : 0, on ? oh : 0);
        return;
    }
    int known = wm_fullscreen(t->win, on);                /* its RESIZE event sends the configure */
    if (known == 0) top_configure(t, 0, 0);               /* it opened fullscreen: the client picks a size */
    if (t->xs && known > 0) t->fs_serial = t->xs->serial;
    klog(KLOG_INFO, "wl: fullscreen %s app %s", on ? "on" : "off", t->app_id[0] ? t->app_id : "-");
}
/* deco-csd: xdg_toplevel.move / resize: a program's own title bar or edge was pressed.  Only for the press that is still
 * down on its window: the serial is that press's or a later one of ours, wm_begin_grab checks the rest (the left button
 * down, the press on this window's content, not fullscreen).  The pointer leaves the program's surface for the drag, as
 * the protocol says; it enters again with the next motion after the button is up. */
static void top_grab(struct wlc *c, struct wtop *t, uint32_t serial, int resize, uint32_t edges)
{
    if (!t->win || !c->press_serial || (int32_t)(serial - c->press_serial) < 0 || (int32_t)(serial_n - serial) <= 0) {
        if (wl_debug) klog(KLOG_INFO, "wl: client %d: %s refused (serial %u, its press %u)", c->idx, resize ? "resize" : "move", serial, c->press_serial);
        return;
    }
    int e = 0;                                            /* xdg's top 1, bottom 2, left 4, right 8 -> wm.c's left 1, right 2, top 4, bottom 8 */
    if (resize) e = (edges & 1 ? 4 : 0) | (edges & 2 ? 8 : 0) | (edges & 4 ? 1 : 0) | (edges & 8 ? 2 : 0);
    if (wm_begin_grab(t->win, resize ? 2 : 1, e)) {
        if (wl_debug) klog(KLOG_INFO, "wl: client %d: %s refused (no press held on its window)", c->idx, resize ? "resize" : "move");
        return;
    }
    if (ptr_focus && ptr_focus->o->c == c) ptr_leave();
    if (btn_client == c) btn_held = 0;                    /* it gets no release for that press */
}
static void d_toplevel(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    struct wtop *t = o->data;
    switch (op) {
    case 0: obj_destroy(o); return;
    case 1: {
        struct wtop *p = a[0].o && a[0].o->ifc == &I_toplevel ? a[0].o->data : 0;
        t->parent = p ? p->win : 0;
        return;
    }
    case 2: {
        if (c->known[0]) return;                                  /* the taskbar shows the package's name, not what it says */
        char nt[sizeof t->title];
        utf8_cpy(nt, a[0].s, sizeof nt);                          /* a long title cut at a character, not inside one (utf8cut.h) */
        if (strcmp(t->title, nt)) {                               /* page loads show in the log */
            uint64_t now = clock_ms();
            if (!t->title_ms || now - t->title_ms >= 5000) {      /* sweep3: a title that changes every second (a spinner) */
                char lt[32];                                      /* waits: the newest goes 5 s after it (title_tick) */
                klog(KLOG_INFO, "wl: title \"%.60s\" app %s", log_title(c, a[0].s, lt, sizeof lt), t->app_id[0] ? t->app_id : "-");
                t->title_ms = now;
                t->title_due = 0;
            } else t->title_due = 1;
        }
        memcpy(t->title, nt, sizeof t->title);
        if (t->win) ui_window_set_title(t->win, t->title);
        return;
    }
    case 3: {
        if (c->fenced) fence_id(c, t->app_id, sizeof t->app_id, c->app_id[0] ? c->app_id : a[0].s);
        else strlcpy(t->app_id, a[0].s, sizeof t->app_id);
        if (!t->win) return;
        const char *pic = pic_id(c, t->app_id);
        comp_set_class(t->win, pic);
        comp_wins_dirty();
        if (wm_win(t->win) && pic_icon(c, pic) > 0) {  /* set after the map */
            wm_win(t->win)->icon = pic_icon(c, pic);
            ui_window_invalidate(t->win, 0, 0, -1, -1);
            taskbar_update();
        }
        return;
    }
    case 4: return;                                       /* show_window_menu */
    case 5: case 6: top_grab(c, t, a[1].u, op == 6, op == 6 ? a[2].u : 0); return;   /* deco-csd: move / resize */
    case 7: t->max_w = sp(near0((int)a[0].u)); t->max_h = sp(near0((int)a[1].u)); return;
    case 8: t->min_w = sp(near0((int)a[0].u)); t->min_h = sp(near0((int)a[1].u)); return;
    case 9: if (t->win) ui_window_maximize(t->win, 1); return;   /* under a fullscreen window: for when it ends */
    case 10: if (t->win) ui_window_maximize(t->win, 0); return;
    case 11: case 12:
        if (!c->fenced || t->fs) top_fullscreen(t, op == 11);
        else if (op == 11 && fence_full(c, t)) { top_fullscreen(t, 1); fence_full_says(c, t); }
        else if (t->win) ui_window_maximize(t->win, op == 11);
        else if (op == 11) { t->want_w = wm_screen_w(); t->want_h = wm_work_h() - (top_wants_csd(t) ? 0 : UI_TITLE_H); }
        return;
    case 13: { struct ui_window *w = t->win ? wm_win(t->win) : 0; if (w) wm_minimize(w); return; }
    }
}

static void x_popup(struct wlo *o)
{
    struct wpop *p = o->data;
    if (!p) return;
    if (p->L) { wm_layer_free(p->L); p->L = 0; }
    if (plain_pop == p) plain_pop = 0;                    /* its slot may be a new popup before the click's release */
    struct wsurf *s = p->xs ? p->xs->s : 0;
    if (s && ptr_focus == s) ptr_focus = 0;
    if (p->xs) p->xs->pop = 0;
    for (int i = 0; i < WL_POPS; i++) if (pops[i].used && pops[i].parent && pops[i].parent == p->xs && &pops[i] != p) pops[i].parent = 0;
    p->used = 0;
    p->o = 0;
    o->data = 0;
}
static void d_popup(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    struct wpop *p = o->data;
    switch (op) {
    case 0: obj_destroy(o); return;
    case 1: p->grab = !c->fenced || fence_used(c); return;
    case 2:
        if (!a[0].o || a[0].o->ifc != &I_positioner) { wl_error(c, o->id, 0, "reposition: not a positioner"); return; }
        p->pos = *(struct wpos *)a[0].o->data;
        if (p->xs && p->xs->initial_done) {
            int x, y;
            pop_place(p, &x, &y);
            post(c, o->id, 2, "u", a[1].u);
            post(c, o->id, 0, "iiii", ls(x), ls(y), p->pos.w, p->pos.h);
            p->xs->serial = next_serial();
            post(c, p->xs->o->id, 0, "u", p->xs->serial);
        }
        return;
    }
}

/* ------------------------------------------------------------ decorations */
/* deco-csd: the DeviOS frame (wm.c) is a toplevel's title bar unless its program draws its own (top_wants_csd).
 * zxdg_toplevel_decoration: server-side until the client asks; set_mode(client_side) is answered client-side (wl.csd=0
 * or 2: server-side), set_mode(server_side) and unset_mode server-side.  org_kde_kwin_server_decoration always answers
 * server-side (d_kdedeco).  The log says what was asked and answered, once per change of mind ("wl: deco ..."), and
 * which it is at the map. */
static const char *deco_mode(uint32_t m) { return m == 1 ? "client-side" : m == 2 ? "server-side" : "?"; }
static const char *deco_app(struct wlc *c) { return c->app_id[0] ? c->app_id : "-"; }
/* o->data: the toplevel's object id (low 32 bits), what it asked for last (bits 32-39: 0 nothing yet, mode + 1, 0xff
 * unset_mode) and the mode we said last (bits 40-47) */
#define DECO_ASKED(d) ((uint32_t)((d) >> 32) & 0xff)
#define DECO_SAID(d)  ((uint32_t)((d) >> 40) & 0xff)
static void d_decomgr(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    if (op == 0) { obj_destroy(o); return; }
    struct wtop *t = a[1].o && a[1].o->ifc == &I_toplevel ? a[1].o->data : 0;
    uint64_t d = (uint64_t)(a[1].o ? a[1].o->id : 0) | (uint64_t)2 << 40;
    struct wlo *n = obj_new(c, a[0].u, &I_deco, 1, (void *)(uintptr_t)d);
    if (t) { t->xdeco = 1; t->xmode = 0; }
    if (n) post(c, n->id, 0, "u", 2u);                    /* server_side until it asks */
}
static void d_deco(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    uint64_t d = (uint64_t)(uintptr_t)o->data;
    struct wtop *t = top_by_id(c, (uint32_t)d);
    if (op == 0) {                                        /* client-side from its next commit (top_frame) */
        if (t) { t->xdeco = 0; t->xmode = 0; }
        if (t && t->win) klog(KLOG_INFO, "wl: deco client %d app %s: xdg decoration dropped", c->idx, deco_app(c));
        obj_destroy(o);
        return;
    }
    uint32_t m = op == 1 ? a[0].u : 0, ask = op == 1 ? (m & 0x7f) + 1 : 0xff;
    uint32_t say = op == 1 && m == 1 && csd_level() == 1 ? 1u : 2u;
    if (t) t->xmode = op == 1 && (m == 1 || m == 2) ? (int)m : 0;
    if (DECO_ASKED(d) != ask)                             /* log a change of mind only */
        klog(KLOG_INFO, "wl: deco client %d app %s: xdg %s%s, we say %s", c->idx, deco_app(c),
             op == 1 ? "asks " : "unset", op == 1 ? deco_mode(m) : "", deco_mode(say));
    int changed = DECO_SAID(d) != say;
    o->data = (void *)(uintptr_t)((d & 0xffffffffull) | (uint64_t)ask << 32 | (uint64_t)say << 40);
    post(c, o->id, 0, "u", say);
    /* deco-csd: a new mode for a window that is configured already: an xdg_surface.configure for the client to ack, as
     * the protocol says; its next commit brings the frame along (top_frame).  Only on a change: a client that asks again
     * gets the same answer and nothing more, so no request/event ping-pong */
    if (changed && t && t->xs && t->xs->initial_done) {
        int cw = t->want_w, ch = t->want_h;
        if (t->win) ui_window_size(t->win, &cw, &ch);
        top_configure(t, cw, ch);
    }
}
static void bind_kdemgr(struct wlc *c, struct wlo *o)
{
    c->deco = 1;
    post(c, o->id, 0, "u", 2u);                           /* default mode: Server */
}
/* o->data holds the mode last sent (low byte) and, the
 * mode last asked for (second byte, for the log).  The server always answers
 * "server" -- the DeviOS frame is the one title bar.  The guard posts only when
 * the mode actually changes: always re-answering on every request made GTK ask
 * again at once, a request/event ping-pong that kept Firefox's main thread and
 * CPU 0 busy for ever (and starved its input on the test laptop).  With the guard, a
 * client that keeps asking for client-side gets no new event and stays server. */
static void d_kdemgr(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    (void)o; (void)op;
    struct wlo *n = obj_new(c, a[0].u, &I_kdedeco, 1, (void *)(uintptr_t)2);
    if (n) { c->kdedecos++; post(c, n->id, 0, "u", 2u); }
}
static void d_kdedeco(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    uintptr_t d = (uintptr_t)o->data;
    if (op == 0) { if (c->kdedecos > 0) c->kdedecos--; obj_destroy(o); return; }
    uint32_t ask = a[0].u & 0xff;
    if (((d >> 8) & 0xff) != ask + 1) {
        d = (d & 0xff) | ((uintptr_t)(ask + 1) << 8);
        o->data = (void *)d;
        klog(KLOG_INFO, "wl: deco client %d app %s: kde asks %s, we say server-side", c->idx, deco_app(c), deco_mode(ask));
    }
    uint32_t m = 2u;                     /* always server-side: the DeviOS frame is the one title bar */
    if ((d & 0xff) == m) return;
    o->data = (void *)((d & ~(uintptr_t)0xff) | m);
    post(c, o->id, 0, "u", m);
}

/* ------------------------------------------------------------ viewporter */
static void d_viewporter(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    if (op == 0) { obj_destroy(o); return; }
    struct wsurf *s = surf_of(a[1].o);
    if (!s) { wl_error(c, o->id, 0, "get_viewport: not a surface"); return; }
    if (s->vpo) { wl_error(c, o->id, 0, "get_viewport: the surface has one"); return; }
    s->vpo = obj_new(c, a[0].u, &I_viewport, 1, s);
}
static void x_viewport(struct wlo *o)
{
    struct wsurf *s = o->data;                            /* 0 when the surface went first */
    if (s) {
        if (s->vp_w || s->vs_w) s->vchanged = 1;
        s->vp_w = s->vp_h = s->vs_w = 0;
        s->vpo = 0;
    }
    o->data = 0;
}
static void d_viewport(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    (void)c;
    struct wsurf *s = o->data;
    if (op == 0) { obj_destroy(o); return; }
    if (op == 1 && s) {                                   /* set_source */
        int x = (int)a[0].u, y = (int)a[1].u, w = (int)a[2].u, h = (int)a[3].u;
        int unset = x == -256 && y == -256 && w == -256 && h == -256;
        if (!unset && (x < 0 || y < 0 || w <= 0 || h <= 0)) { wl_error(c, o->id, 0, "set_source: bad rectangle"); return; }
        if (unset) x = y = w = h = 0;
        if (x > 0x400000) x = 0x400000;                   /* 24.8 fixed: near0's limit */
        if (y > 0x400000) y = 0x400000;
        if (w > 0x400000) w = 0x400000;
        if (h > 0x400000) h = 0x400000;
        if (s->vs_x != x || s->vs_y != y || s->vs_w != w || s->vs_h != h) s->vchanged = 1;
        s->vs_x = x; s->vs_y = y; s->vs_w = w; s->vs_h = h;
        return;
    }
    if (op == 2 && s) {
        int w = (int)a[0].u, h = (int)a[1].u;
        if (w == -1 && h == -1) { if (s->vp_w || s->vp_h) s->vchanged = 1; s->vp_w = s->vp_h = 0; return; }
        if (w <= 0 || h <= 0) { wl_error(c, o->id, 0, "set_destination: bad size"); return; }
        w = sp(near0(w));                                 /* kept in screen pixels */
        h = sp(near0(h));
        if (w < 1) w = 1;
        if (h < 1) h = 1;
        if (s->vp_w != w || s->vp_h != h) s->vchanged = 1;
        s->vp_w = w; s->vp_h = h;
    }
}

/* ------------------------------------------------------------ fractional scale (branch scaling) */
static uint32_t fs_value(void) { return (uint32_t)(wsc * 120 / 100); }    /* preferred_scale: 120ths */
static void d_fsmgr(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    if (op == 0) { obj_destroy(o); return; }
    struct wsurf *s = surf_of(a[1].o);
    if (!s) { wl_error(c, o->id, 0, "get_fractional_scale: not a surface"); return; }
    if (s->fso) { wl_error(c, o->id, 0, "get_fractional_scale: the surface has one"); return; }   /* fractional_scale_exists */
    s->fso = obj_new(c, a[0].u, &I_fscale, 1, s);
    if (s->fso) post(c, s->fso->id, 0, "u", fs_value());
}
static void x_fscale(struct wlo *o)
{
    struct wsurf *s = o->data;                            /* 0 when the surface went first */
    if (s) s->fso = 0;
    o->data = 0;
}
static void d_fscale(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    (void)c; (void)op; (void)a;
    obj_destroy(o);
}

/* the session's scale changed (Settings; comp_main.c reads the file): every client hears it, every window gets a
 * configure with its logical size at the new scale, so the window keeps its size on the screen.  What a client
 * placed earlier (geometry, viewport, subsurfaces) was converted at the old scale and holds until it sends it again;
 * programs draw anew on the configure, so that is at once for most */
static void scale_tick(void)
{
    int s = ui_scale();
    if (s < 100 || s > 200) s = 100;
    if (s == wsc) return;
    klog(KLOG_INFO, "wl: display scale %d%% (was %d%%)", s, wsc);
    wsc = s;
    for (int i = 0; i < WLC_MAX; i++) {
        struct wlc *c = &clients[i];
        if (!c->used || c->closing) continue;
        for (struct wlo *o = c->outputs; o; o = o->next)
            if (o->ver >= 2) { post(c, o->id, 3, "i", (wsc + 99) / 100); post(c, o->id, 2, ""); }
        for (uint32_t k = 0; k < c->nobjs; k++) {
            struct wlo *o = c->objs[k];
            if (o && o->ifc == &I_fscale && o->data) post(c, o->id, 0, "u", fs_value());
        }
    }
    for (int i = 0; i < WL_TOPS; i++) {
        struct wtop *t = &tops[i];
        if (!t->used || !t->o || t->orphan || !t->xs || !t->xs->initial_done) continue;
        if (t->win && wm_win(t->win)) { int cw, ch; ui_window_size(t->win, &cw, &ch); top_configure(t, cw, ch); }
    }
    for (int i = 0; i < WLC_MAX; i++) if (clients[i].used) flush(&clients[i]);
}

/* ------------------------------------------------------------ cursor shapes (the device: wl_input.h) */
static void d_shapemgr(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    if (op == 0) { obj_destroy(o); return; }
    obj_new(c, a[0].u, &I_shapedev, 1, 0);
}

/* ------------------------------------------------------------ DeviOS protocols */
static int icon_by_name(const char *n)
{
    if (!strcmp(n, "warning")) return UI_ICON_WARNING;
    if (!strcmp(n, "error")) return UI_ICON_ERROR;
    if (!strcmp(n, "question")) return UI_ICON_QUESTION;
    return UI_ICON_INFO;
}
static void d_session(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    if (fence_session(c, op, a, op == 4 ? icon_by_name(a[2].s) : 0)) return;
    switch (op) {
    case 0:
        if (c->app_id[0]) return;                         /* once */
        if (c->fenced) fence_id(c, c->app_id, sizeof c->app_id, a[0].s);
        else strlcpy(c->app_id, a[0].s, sizeof c->app_id);
        if (!c->fenced || (!c->known[0] && strcmp(c->app_id, "my-app") && fence_session_room(c->pid))) c->sess = sess_identify(c->pid, c->app_id, &sess_ops, c);
        klog(KLOG_INFO, "wl: client %d is app %s%s", c->idx, c->app_id, c->sess ? " (session)" : "");
        return;
    case 1: {                                             /* toplevel_key: a restored window names its key */
        struct wtop *t = a[0].o && a[0].o->ifc == &I_toplevel ? a[0].o->data : 0;
        if (!t) return;
        if (c->sess) top_sess(t, a[1].s);
        else t->key_sent = 1;
        return;
    }
    case 2: if (c->sess) sess_ready(c->sess, a[0].u); return;
    case 3:
        if (c->sess) { sess_keep_fd(c->sess, a[0].s, a[1].f); a[1].f = 0; }
        return;
    case 4: ui_notify(a[0].s, a[1].s, icon_by_name(a[2].s)); return;
    case 5:
        if (a[0].s[0]) ui_app_launch(a[0].s, a[1].s[0] ? a[1].s : 0);
        else if (strstr(a[1].s, "://")) ui_open_url(a[1].s);
        else if (a[1].s[0]) ui_open_path(a[1].s);
        return;
    case 6: activate_again(c); return;                   /* The kernel's taskbar widget had this number, never on the wire here */
    case 7: show_fence(c); return;                       /* discord-one (version 3) */
    }
    (void)o;
}
static void d_shell(struct wlc *c, struct wlo *o, int op, struct wla *a)
{
    (void)o;
    if (strcmp(c->app_id, "settings") && strcmp(c->app_id, "software")) {
        klog(KLOG_WARN, "wl: dv_shell_v1 request %d from app \"%s\" refused", op, c->app_id);
        return;
    }
    /* a change comes as several requests, one a field, and the kernel's answer to the first comes after the last:
     * each goes on from the one before, or the last would put the old values back */
    static struct ui_theme asked;
    static uint32_t asked_ms;
    static int asked_once;
    struct ui_theme th;
    if (asked_once && now32() - asked_ms < 500) th = asked;
    else ui_theme_get(&th);
    if (op == 0) { strlcpy(th.wallpaper, a[0].s, sizeof th.wallpaper); comp_theme_request(&th); }
    else if (op == 1) {
        /* appearance: one request carries every field, one a line ("theme=dusk\naccent=#E0457B\nanimations=1
         * [\nwallpaper=PATH]"); the old one-field forms ("dusk", "accent=#..") still work */
        const char *n = a[0].s;
        while (n && *n) {
            const char *e = n;
            while (*e && *e != '\n') e++;
            size_t len = (size_t)(e - n);
            if (!strncmp(n, "theme=", 6)) n += 6, len -= 6;
            if (len == 4 && !strncmp(n, "dusk", 4)) th.dark = 1;
            else if (len == 5 && !strncmp(n, "lilac", 5)) th.dark = 0;
            else if (len > 11 && !strncmp(n, "animations=", 11)) th.animations = n[11] == '1';
            else if (len >= 10 && !strncmp(n, "wallpaper=", 10)) {
                size_t k = len - 10 < sizeof th.wallpaper - 1 ? len - 10 : sizeof th.wallpaper - 1;
                memcpy(th.wallpaper, n + 10, k);
                th.wallpaper[k] = 0;
            } else if (len > 8 && !strncmp(n, "accent=#", 8)) {
                uint32_t v = 0;
                for (const char *p = n + 8; p < e; p++) {
                    int d = *p >= '0' && *p <= '9' ? *p - '0' : *p >= 'a' && *p <= 'f' ? *p - 'a' + 10 : *p >= 'A' && *p <= 'F' ? *p - 'A' + 10 : -1;
                    if (d < 0) break;
                    v = v << 4 | (uint32_t)d;
                }
                th.accent = UI_HEX(v & 0xFFFFFF);
            }
            n = *e ? e + 1 : e;
        }
        comp_theme_request(&th);                          /* the kernel sets and saves it, then tells us */
    }
    asked = th;
    asked_ms = now32();
    asked_once = 1;
}

/* ------------------------------------------------------------ clients */
static void client_gone(struct wlc *c, const char *why)
{
    flush(c);
    if (c->sess) {                                        /* the session manager keeps the windows */
        for (int i = 0; i < WL_TOPS; i++)
            if (tops[i].used && !tops[i].orphan && tops[i].o && tops[i].o->c == c && tops[i].win) top_orphan(&tops[i]);
        sess_client_gone(c->sess);
        c->sess = 0;
    }
    c->closing = 1;
    for (uint32_t id = 1; id < c->nobjs; id++)          /* callbacks are freed below with the rest */
        if (c->objs[id] && c->objs[id]->ifc == &I_surface && c->objs[id]->data) {
            struct wsurf *s = c->objs[id]->data;
            s->p_frames = s->frames = 0;
        }
    for (uint32_t id = c->nobjs; id-- > 1;) {
        struct wlo *o = c->objs[id];
        if (!o) continue;
        if (o->ifc->destroy) o->ifc->destroy(o);
        c->objs[id] = 0;
        kmfree(o);
    }
    for (int i = 0; i < WL_SRVIDS; i++) {                 /* offers: a drag's has its source to let go of (wl_dnd.h) */
        if (c->sobj[i] && c->sobj[i]->ifc->destroy) c->sobj[i]->ifc->destroy(c->sobj[i]);
        kmfree(c->sobj[i]);
    }
    kmfree(c->objs);
    for (int i = 0; i < c->nfdq; i++) proc_pfile_put(c->fdq[i]);
    for (int i = 0; i < c->nofd; i++) proc_pfile_put(c->ofd[i]);
    usock_close(c->s);
    kmfree(c->out);
    klog(KLOG_INFO, "wl: client %d gone (%s; %u commits, %u frames, %u keys)", c->idx, why, c->commits, c->frames, c->keys);
    memset(c, 0, sizeof *c);
}

static void client_new(struct usock *s)
{
    struct wlc *c = 0;
    int pid = usock_peer_pid(s), fenced = pid_fenced(pid);
    if (fenced && !fence_admit(pid)) {
        fence_serving = 1;
        klog(KLOG_WARN, "wl: pid %d is fenced and has too many connections", pid);
        fence_serving = 0;
        usock_close(s);
        return;
    }
    for (int i = 0; i < WLC_MAX; i++) if (!clients[i].used) { c = &clients[i]; c->idx = i; break; }
    if (!c) { klog(KLOG_WARN, "wl: too many clients"); usock_close(s); return; }
    int idx = c->idx;
    memset(c, 0, sizeof *c);
    c->idx = idx;
    c->out = kmalloc(WL_OUTCAP);
    if (!c->out) { usock_close(s); return; }
    c->used = 1;
    c->s = s;
    c->pid = pid;
    c->acct = csess_cur;
    c->fenced = fenced;
    struct wlo *d = obj_new(c, 1, &I_display, 1, 0);
    if (!d) { client_gone(c, "out of memory"); return; }
    c->clipctl = !fenced && client_is(c->pid, "/usr/bin/dv-rcclip");      /* screen-clip: the clipboard with the screen viewer */
    c->scrctl = !fenced && client_is(c->pid, "/usr/bin/dv-builder");
    c->tasksctl = !fenced && client_is(c->pid, "/usr/bin/dv-tasks");
    if (fenced) fence_known(c);
    fence_serving = fenced;
    klog(KLOG_INFO, "wl: client %d pid %d%s", c->idx, c->pid, c->known[0] ? " (fenced, a package's)" : fenced ? " (fenced)" : c->clipctl ? " (the chat: clipboard)" : c->scrctl ? " (DeviBuilder: the screen)" : "");
    fence_serving = 0;
}

static int client_pump(struct wlc *c)
{
    int work = 0;
    c->go = (int64_t)clock_us();
    if (c->held || c->late) {
        c->late = 0;
        dispatch_all(c);
        if (c->held || c->late) { flush(c); return 0; }
        work = 1;                                         /* the poll list made before this left the client out: go round again */
    }
    for (int round = 0; round < 64 && !c->dead; round++) {
        struct pfile *fds[WL_FDS];
        int nf = 0;
        long n = usock_recv(c->s, c->in + c->inlen, (size_t)(WL_INCAP - c->inlen), fds, &nf, WL_FDS);
        for (int i = 0; i < nf; i++) {
            if (c->nfdq < WL_FDS * 2) c->fdq[c->nfdq++] = fds[i];
            else { proc_pfile_put(fds[i]); wl_error(c, 1, 1, "too many fds"); }
        }
        if (n == -EAGAIN) break;
        if (n <= 0) { client_gone(c, "disconnected"); return 1; }
        int who = usock_writer(c->s);
        if (who && who != c->pid && who != c->who) {      /* another process speaks here (wl_fence.h) */
            if (!c->fenced && pid_fenced(who)) { client_gone(c, "a fenced program wrote to it"); return 1; }
            c->who = who;
        }
        if (c->fenced && fence_files()) wl_error(c, 1, 1, "too many fds");
        c->inlen += (int)n;
        wst_reads++;
        work = 1;
        dispatch_all(c);
        if (c->held || c->late) break;
    }
    flush(c);
    if (c->dead == 2 || (c->dead && !c->outlen)) { client_gone(c, c->dead == 2 ? "events not read" : "protocol error"); return 1; }
    return work;
}

/* ------------------------------------------------------------ the loop (comp_main.c's)
 * wl.run / wl-autostart and /dev/wlapplog are the kernel's now (devwm.c): it
 * starts them when we say we listen (WMQ_LISTEN). */
int wl_poll_fds(struct dv_pollfd *p, int max)
{
    int n = 0;
    for (int k = 0; k < 2 && n < max; k++)
        if (lsock[k]) { p[n].fd = usock_fd(lsock[k]); p[n].events = DV_POLLIN; p[n].revents = 0; n++; }
    for (int i = 0; i < WLC_MAX && n < max; i++)
        if (clients[i].used) {
            p[n].fd = usock_fd(clients[i].s);
            p[n].events = (clients[i].held || clients[i].late ? 0 : DV_POLLIN) | (clients[i].outlen ? DV_POLLOUT : 0);
            p[n].revents = 0;
            n++;
        }
    return n;
}

/* a program whose GPU work was lost makes its GL context anew and goes on, but nothing tells it that its
 * window is empty now (Firefox: black until the pointer meets its toolbar).  One line less of height and back makes it draw
 * everything once.  Returns the ms until the next step. */
static uint32_t hang_nudge(struct wlc *c)
{
    uint64_t now = clock_ms();
    if (now < c->nudge) return (uint32_t)(c->nudge - now);
    int n = 0, first = !c->nudged;
    for (int i = 0; i < WL_TOPS; i++) {
        struct wtop *t = &tops[i];
        int w, h;
        if (!t->used || !t->o || t->o->c != c || !t->win || t->orphan || !t->xs || !t->xs->initial_done) continue;
        ui_window_size(t->win, &w, &h);
        if (t->fs) wm_out_size(t->win, 0, &w, &h);        /* multimon: the output it is on */
        if (first) { t->nudge_h = h; top_configure(t, w, h - 1); n++; }
        else if (t->nudge_h) { top_configure(t, w, h == t->nudge_h - 1 ? t->nudge_h : h); t->nudge_h = 0; }     /* (or resized meanwhile) */
    }
    if (n) {
        klog(KLOG_INFO, "wl: client %d pid %d: asked to draw %d window%s again after the GPU's hang", c->idx, c->pid, n, n > 1 ? "s" : "");
        c->nudged = 1;
        c->nudge = now + 250;
        return 250;
    }
    c->nudge = 0;
    c->nudged = 0;
    return 1000;
}

/* sweep3: the titles that changed within 5 s of the last one logged, 5 s after the last logged, the newest (it counts
 * */
static void title_tick(void)
{
    static uint64_t next;
    uint64_t now = clock_ms();
    if (now < next) return;
    next = now + 500;
    for (int i = 0; i < WL_TOPS; i++) {
        struct wtop *t = &tops[i];
        if (!t->used || !t->title_due || now - t->title_ms < 5000) continue;
        t->title_due = 0;
        t->title_ms = now;
        if (!t->o || !t->o->c) continue;
        char lt[32];
        klog(KLOG_INFO, "wl: title \"%.60s\" app %s", log_title(t->o->c, t->title, lt, sizeof lt), t->app_id[0] ? t->app_id : "-");
    }
}

int wl_step(uint32_t *wait_ms)
{
    if (!wl_up) { *wait_ms = 1000; return 0; }
    int work = 0;
    fence_tick();
    tray_tick();
    title_tick();                                         /* sweep3 */
    scale_tick();
    for (int k = 0; k < 2; k++) {
        struct usock *ns;
        for (int n = 0; n < 8 && lsock[k] && (ns = usock_accept(lsock[k])); n++) { client_new(ns); work = 1; }     /* more: on the next pass */
    }
    static int first;                                     /* fenced clients share their time: each begins once */
    first = (first + 1) % WLC_MAX;
    for (int k = 0; k < WLC_MAX; k++) {
        struct wlc *c = &clients[(first + k) % WLC_MAX];
        if (!c->used) continue;
        fence_serving = c->fenced;
        work |= client_pump(c);
        fence_serving = 0;
    }
    alive_tick();                                         /* right after reading them all: a pong that came is seen */
    int pending = frames_tick();
    orphans_reap();
    con_update();
    inh_tick();
    uint32_t nms = refocus_tick();
    for (int i = 0; i < WLC_MAX; i++) if (clients[i].used && clients[i].nudge) { uint32_t d = hang_nudge(&clients[i]); if (d < nms) nms = d; }
    if (cur_hidden) wm_cursor_update();                   /* it shows while the Start menu is open */
    wst_loops++;
    if (work) wst_work++;
    /* the next 60 Hz tick while frame callbacks wait */
    uint64_t now = clock_ms();
    uint32_t ms = nms;
    if (pending) { uint32_t d = next_frame_ms > now ? (uint32_t)(next_frame_ms - now) : 1; if (d < ms) ms = d; }
    for (int i = 0; i < WLC_MAX; i++) if (clients[i].used && clients[i].outlen) { ms = ms < 5 ? ms : 5; break; }
    for (int i = 0; i < WLC_MAX; i++) if (clients[i].used && clients[i].late) { uint32_t d = clients[i].fenced ? fence_wait() : 0; ms = ms < d ? ms : d; }
    for (int i = 0; i < WLC_MAX; i++) if (clients[i].used && clients[i].held) { ms = 1; break; }
    *wait_ms = ms;
    /* the kernel's update policy needs every connection (WMQ_WLCOUNT) */
    static int told = -1;
    int ncl = 0;
    for (int i = 0; i < WLC_MAX; i++) ncl += clients[i].used && !clients[i].clipctl;     /* the chat only connects again after a restart */
    if (ncl != told) { uint32_t v = (uint32_t)ncl; told = ncl; comp_send(WMQ_WLCOUNT, &v, 4); }
    return work;
}

#ifndef WL_SOCK_USER                                      /* a test's own build listens elsewhere */
#define WL_SOCK_USER "/run/user/1000/wayland-0"
#define WL_SOCK_ROOT "/run/user/0/wayland-0"
#endif
void wl_server_start(void)
{
    if (wl_up) return;
    wl_debug = (int)kcmdline_int("wl.debug", 0);
    fence_watch();
    int e1 = 0, e2 = 0;
    lsock[0] = usock_listen_unix(WL_SOCK_USER, 32, &e1);
    lsock[1] = usock_listen_unix(WL_SOCK_ROOT, 32, &e2);
    keymap_f = memfd_kernel("xkb-keymap", wl_keymap_us, wl_keymap_us_len);
    if (!lsock[0] && !lsock[1]) { klog(KLOG_WARN, "wl: cannot listen (%d, %d)", e1, e2); return; }
    wl_up = 1;
    frame_t0 = clock_ms();
    klog(KLOG_INFO, "wl: listening " WL_SOCK_USER " (%d) " WL_SOCK_ROOT " (%d), keymap %u bytes",
         e1, e2, wl_keymap_us_len);
}
