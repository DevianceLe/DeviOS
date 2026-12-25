/* session.h -- the session manager's calls for the kernel.
 *
 * the session manager is the ring-3 program dv-session
 * (user/session/, package pkg-session).  The kernel's half is
 * kernel/addons/desk/sessrelay.c: these calls, carried to dv-session over
 * /dev/dvsessctl (sessctl.h), and the mechanism it keeps (spawning apps from
 * the main loop, watching them end, the transports' clients, claiming a
 * ghost, the fd store, /dev/applog).  Without dv-session the kernel still
 * starts apps (Exec=, the single-instance rule) and closes a dead app's
 * windows; restarts in place, crash recovery and the record need it.
 *
 * Users: kdisp (the compositor), devshell (dv-shell, the Start menu through
 * ui_app_launch), devsnd (dv-sound), devwm (Wayland clients: the sess_*
 * client calls), session_dev (/dev/dvsession), devupd (the updater),
 * power.c and coreswap.c (prepare, record, end, restore).
 *
 * WHAT dv-session DOES (unchanged from the in-kernel session manager)
 *  - Launches a manifest's Exec= (3.5) with WAYLAND_DISPLAY,
 *    XDG_RUNTIME_DIR, DV_APP_ID and DV_RESTORE, applying X-DeviOS-Instance.
 *  - Restarts an app in place (3.6): prepare -> ready (2 s) -> SIGTERM ->
 *    SIGKILL (2 s) -> the new instance with DV_RESTORE; the windows stay as
 *    ghosts, the new toplevel with the same key takes the ghost's place; a
 *    ghost not claimed in 10 s becomes "X did not come back" with Reopen.
 *  - Crashes relaunch with the last saved state; 3 in 10 minutes
 *    (session.crash_window_s, session.crash_max) offer Reopen and Use the
 *    previous version.
 *  - Keeps the session record (/var/lib/devios/session.json).
 *
 * CLIENT PROTOCOL STATE (the side)
 *  - DV_APP_ID=<id>; DV_RESTORE=<key>[,<key>...] when windows are restored.
 *  - A window key is "<app id>/<n>".  State files:
 *    /var/lib/devios/session/<app id>/<key's n>.state.
 *  - prepare(serial, reason) -> write state, park fds (keep_fd) -> ready(serial).
 *
 * MARKERS (dv-session's lines reach the kernel log as they are)
 *   app: launch <id> pid <n>
 *   app: restart <id> <old> -> <new> windows <n> restored <k> in <ms> ms
 *   app: crash <id> status <n>
 *   app: crash-loop <id> <n> crashes in <s> s: offering the previous version
 *   app: ghost "<key>" <updating|restarting|placeholder>
 *   app: claim "<key>" pid <n>          (the kernel)
 *   session: saved <n> apps <k> windows
 *   session: dv-session is up (pid N, protocol P)   (the kernel) */
#ifndef SESSION_H
#define SESSION_H
#include <stdint.h>
#include <stddef.h>
#include "ui.h"

/* X-DeviOS-Instance */
#define SESS_INST_WINDOW 0     /* one process, many windows (default) */
#define SESS_INST_SINGLE 1     /* one process, one main window */
#define SESS_INST_MULTI  2     /* each launch its own process */
/* X-DeviOS-Restore */
#define SESS_RESTORE_STATE    0   /* default: windows by key + state files */
#define SESS_RESTORE_RELAUNCH 1   /* relaunch; the app restores itself (Chromium) */
#define SESS_RESTORE_NONE     2

/* prepare reasons (dv_session_v1 prepare.reason) */
#define SESS_WHY_UPDATE    1      /* "update" */
#define SESS_WHY_CORESWAP  2      /* "core-swap" */
#define SESS_WHY_LOGOUT    3      /* "logout" */
#define SESS_WHY_RESTART   4      /* "update" too on the wire: an explicit restart */

/* ------------------------------------------------- start-up (kdisp.c) */
void session_init(int crashed);       /* every instance of desktop.ko: /dev/dvsessctl, the transports' device files, the poller */
void session_start(void);             /* once: the apps' manifests; dv-session starts */
int  session_app_name(int pid, char *b, int cap);   /* the app a process belongs to: 1, or 0 */
void session_desktop_up(void);        /* the desktop is up (dv-session: session.restore=, the boot jobs) */

/* ------------------------------------------- launching (ui_app.c, 3.5) */
/* The registry entry `id` is a manifest app: launch it as a process,
 * applying its instance rule.  0, -ENOENT, -errno from proc_spawn. */
int  session_launch(const char *id, const char *arg);
void session_kill(const char *id);          /* SIGKILL to the app's processes, now */
/* 1 when id comes from a manifest whose program exists (so ui_app_launch
 * hands it here), else 0. */
int  session_is_program(const char *id);

/* -------------------------------------------------- the updater */
/* After an `app` package's files were replaced: restart every running
 * instance in place (3.6).  Asynchronous: returns at once (0, or -ENOENT for
 * an app the session does not know); the restart logs `app: restart ...`
 * when it is done.  Not running: re-reads the manifest only. */
int  session_app_update(const char *app_id, const char *old_ver, const char *new_ver);
/* session_app_close: before an app package is removed; its processes end
 * (prepare -> ready -> SIGTERM) and its windows close; 0 = closed. */
int  session_app_restart(const char *app_id, const char *from, const char *to);
int  session_app_close(const char *app_id, char *why, int cap);
/* The manifests changed (install, remove): re-read them, rebuild the Start
 * menu (dv_shell_v1.app_list_changed does the same). */
void session_apps_changed(void);
/* The package manager's rollback, called by "Use the previous version". The package's previous
 * files and manifest come back, the newer version is skipped by later updates, the app restarts.
 * Fills the versions (before and after).  0 or -errno. */
int  pkg_rollback(const char *pkg, char *from_ver, char *to_ver, size_t cap);

/* ------------------------------------------ 5.5, 5.6 */
/* The SESSION record: the same JSON as /var/lib/devios/session.json.
 * Returns the length (it may be >= cap: call again with a bigger buffer),
 * or -errno.  ho_save_SESSION writes these bytes as they are. */
int  session_record(char *buf, size_t cap);
/* ho_adopt_SESSION / layer 4: relaunch every app in the record with its
 * restore keys and put each window back at its geometry. 0 or -EINVAL. */
int  session_restore_record(const char *buf, size_t len);
/* Layer 4 step 2: send prepare(reason) to every app and ghost its windows.
 * Returns the number of apps asked; session_pending() counts those that
 * have not answered ready (each is given 2 s, then counted as done). */
int  session_prepare_all(int reason);
int  session_pending(void);
/* End every app process (SIGTERM, SIGKILL after 2 s).  Call it after
 * session_pending() reached 0; session_pending() then counts the processes
 * still alive. */
void session_end_all(void);

/* ---------------------------------- the client side (the server)
 * One struct sess_client per connected app process.  The transport (the
 * stub device today, dv_session_v1 tomorrow) fills ops to deliver events;
 * the session calls them from the main loop.  Every string is UTF-8. */
struct sess_client;
struct sess_client_ops {
    void (*prepare)(void *ctx, uint32_t serial, const char *reason);    /* "update", "core-swap", "logout" */
    void (*open)(void *ctx, const char *argument);                       /* a second launch's argument */
    /* a file the previous instance parked: the transport owns ref now and hands
     * it to the process (the stub installs it with proc_fd_install; a socket
     * server sends it with SCM_RIGHTS), or drops it with proc_fd_unref */
    void (*kept_fd)(void *ctx, const char *name, void *ref);
    void (*assign_key)(void *ctx, uint32_t toplevel, const char *key, int restored);
    void (*configure)(void *ctx, uint32_t toplevel, int cw, int ch);    /* the content size it must draw */
    void (*close)(void *ctx, uint32_t toplevel);                        /* the user asked to close it */
};
/* A process said identify(app_id).  The session checks it against the
 * process it launched (or adopts a process started by hand), hands over the
 * files held for this app (ops->kept_fd) and returns the client, or 0 (the
 * id does not match the process the session launched, or has no manifest). */
struct sess_client *sess_identify(int pid, const char *app_id, const struct sess_client_ops *ops, void *ctx);
/* The client's connection is gone (the process may live on).  Its windows
 * stay on screen as they are: when the process ends, the session ghosts them
 * (a crash: "Restarting...") or closes them (a normal exit).  The transport
 * keeps painting them until it gets their DESTROY or they become ghosts. */
void sess_client_gone(struct sess_client *c);
/* A toplevel was created (toplevel_key: key or 0 for a new window).  When
 * key names a ghost of this app, the window takes the ghost's place: *win is
 * the ghost's window (its size in *cw, *ch) and the call returns 1; otherwise
 * the transport opens its own window (*win = 0) and calls sess_toplevel_mapped.
 * The assigned key comes back through ops->assign_key. */
int  sess_toplevel(struct sess_client *c, uint32_t toplevel, const char *key, ui_window **win, int *cw, int *ch);
void sess_toplevel_mapped(struct sess_client *c, uint32_t toplevel, ui_window *win);
/* The toplevel's first frame arrived.  A claimed ghost crossfades into it
 * now: on_event/user become the window's handler and the call returns 1. */
int  sess_toplevel_shown(struct sess_client *c, uint32_t toplevel, ui_handler on_event, void *user);
/* The client destroyed the toplevel: the session closes its window (unless
 * the app is restarting: then the ghost stays for the next instance). */
void sess_toplevel_gone(struct sess_client *c, uint32_t toplevel);
/* ready(serial) */
void sess_ready(struct sess_client *c, uint32_t serial);
/* keep_fd(name, fd): ref is the process's open file (proc_fd_ref); the store
 * owns it from now on.  ref 0 drops the name. */
void sess_keep_fd(struct sess_client *c, const char *name, void *ref);
/* notify(title, body, icon) */
void sess_notify(struct sess_client *c, const char *title, const char *body, const char *icon);
/* widget(icon, label): put a button in the taskbar's left piece immediately
 * right of Start for this client's app; clicking it launches/focuses the app.
 * The button goes away when the client's process ends. */
void sess_widget(struct sess_client *c, const char *icon, const char *label);
/* the taskbar's widget click: tell the app that registered the widget (so it can
 * slide its panel up or down).  0 when no client of that app is connected. */
int dvsession_widget_click(const char *app);
const char *sess_client_app(struct sess_client *c);
int  sess_client_pid(struct sess_client *c);

/* --------------------------------------- proc.c additions (the fd store) */
void *proc_fd_ref(int fd);            /* the current process's open file at fd, with a reference; 0 */
int   proc_fd_install(void *ref);     /* into the current process: the new fd (the ref moves), -errno */
void  proc_fd_unref(void *ref);
/* proc_spawn with files for fds 0-2 that the caller does not have open
 * (io[i] a path, or 0 = inherit): apps get /dev/null and /dev/applog. */
struct proc_spawn_opts;
int   proc_spawn_io(const char *path, char *const argv[], char *const envp[], const struct proc_spawn_opts *opt,
                    const char *const io[3]);

#endif /* SESSION_H */
