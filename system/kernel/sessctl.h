/* sessctl.h -- /dev/dvsessctl, the link between the kernel's
 * session relay (kernel/addons/desk/sessrelay.c) and the ring-3 session manager
 * dv-session (user/session/, package pkg-session).
 *
 * dv-session decides: the app manifests' launch rules, restarts in place
 * with ghosts, crash loops and their offer, the session record and its
 * restore, the `app`, `dv-open` and `xdg-open` commands, the boot jobs and
 * browser.open=.  The kernel keeps the mechanism: it spawns the processes
 * dv-session asks for (from its main loop, so an app is never dv-session's
 * child and outlives it), watches every app process and reports its end,
 * relays the session clients of the transports (Wayland clients through
 * /dev/wm, pixel clients through /dev/dvsession) both ways, claims a ghost
 * for a client from the keys dv-session made claimable, keeps the fd store
 * and /dev/applog, and works the compositor's windows (devwm) for it.
 * When dv-session is missing or down the kernel still starts apps (no
 * restarts, no ghosts, no record) and closes a dead app's windows.
 * A restarted dv-session gets the kernel's state again (HELLO's replay).
 *
 * Records both ways: [u32 op][u32 len][payload], little endian, like
 * netctl.h.  read() returns whole records (blocks up to 250 ms, O_NONBLOCK
 * not at all); write() takes any number of whole records.  One daemon: the
 * first open; others get -EBUSY.  The ioctls are synchronous. */
#ifndef SESSCTL_H
#define SESSCTL_H
#include <stdint.h>

#define SESSCTL_PATH   "/dev/dvsessctl"
#define SESSCTL_PROTO  1
#define SESS_DAEMON    "/usr/bin/dv-session"
#define SESS_DAEMON_PREV "/var/lib/dvpkg/previous/pkg-session/files/usr/bin/dv-session"
#define SESS_SOCK      "/run/dv-session.sock"   /* dv-session's own socket: the app / dv-open commands */
#define SESSCTL_MAXREC 40000

/* ---- kernel -> dv-session */
#define SE_HELLO      1    /* struct se_hello; then the replay: SE_PROC, SE_CLIENT, SE_TOPREC, SE_RESTORE */
#define SE_PROC       2    /* struct se_proc: an app process the kernel watches (replay, or started without dv-session) */
#define SE_SPAWNED    3    /* struct se_spawned: CQ_SPAWN's answer */
#define SE_EXIT       4    /* struct se_exit */
#define SE_LAUNCH     5    /* struct se_launch: session_launch (Start menu, kdisp, devshell, the updater) */
#define SE_CLIENT     6    /* struct se_client: a transport's client identified (sess_identify) */
#define SE_CLGONE     7    /* u32 client */
#define SE_TOP        8    /* struct se_top: a toplevel was created (claimed: the kernel gave it the ghost) */
#define SE_MAPPED     9    /* struct se_top (handle) */
#define SE_SHOWN      10   /* struct se_top (claimed: the ghost crossfaded into it now) */
#define SE_TOPGONE    11   /* struct se_top */
#define SE_READY      12   /* u32 client, u32 serial */
#define SE_APP        13   /* struct se_app */
#define SE_PREPARE    14   /* u32 token, u32 reason (SESS_WHY_*): answer CQ_ANSWER with the number of apps asked */
#define SE_RECORD     15   /* u32 token: answer CQ_RECORD */
#define SE_RESTORE    16   /* the session record (JSON) to bring back */
#define SE_ENDALL     17   /* the kernel sent SIGTERM to every app (shutdown, core swap) */
#define SE_GHBTN      18   /* u32 token, i32 button (-1: the placeholder was closed) */
#define SE_STATE      19   /* struct se_state: the desktop is up, the Wayland socket listens */
#define SE_TOPREC     20   /* struct se_top: replay of a toplevel the kernel knows (key, handle) */
#define SE_GHOST      21   /* u32 token, u32 handle (0: not opened): CQ_GHOST's answer */
#define SE_ROLLED     22   /* struct se_rolled: CQ_ROLLBACK's answer */

/* ---- dv-session -> kernel */
#define CQ_HELLO      101  /* u32 proto */
#define CQ_SPAWN      102  /* struct cq_spawn, then argv strings, "", envp strings, "" (NUL-terminated each) */
#define CQ_KILL       103  /* i32 pid, i32 sig: only a process the kernel watches */
#define CQ_WOP        104  /* struct wm_wop (devwm.h); WMW_PLACEHOLD: b is dv-session's token (SE_GHBTN) */
#define CQ_CLOP       105  /* struct cq_clop: an op to a client (sess_client_ops) */
#define CQ_CLAIM      106  /* struct cq_claim: a ghost key a new instance may claim (add 1) or no longer (add 0) */
#define CQ_NOTIFY     107  /* struct cq_notify */
#define CQ_SOUND      108  /* i32 SOUND_EV_* */
#define CQ_ANSWER     109  /* u32 token, i32 value */
#define CQ_RECORD     110  /* u32 token, then the record's bytes */
#define CQ_PENDING    111  /* i32: apps that have not answered prepare yet (session_pending) */
#define CQ_OPEN       112  /* u32 kind (1 url, 2 path), char text[]: ui_open_url / ui_open_path */
#define CQ_GHOST      113  /* struct cq_ghost: a placeholder window in the compositor (SE_GHOST answers) */
#define CQ_LOG        114  /* text: one kernel log line (KLOG_INFO) */
#define CQ_ROLLBACK   115  /* u32 token, char pkg[64]: the package's previous version (pkg_rollback) */

/* ---- ioctls (VFS_IOC_LINUX request numbers) */
#define SESSIO_WINS   0x44565301u   /* out: struct sess_wins, every window of the compositor (devwm's
                                       mirror, ghosts included) in opening order; what the caller put in
                                       is ignored (the first dv-session sent the handles it wanted) */

struct se_hello  { uint32_t proto, desktop_up, wl_up, restore; };
#define SPF_KERNEL   1     /* the kernel started it itself (no dv-session then) */
#define SPF_ADOPTED  2     /* it identified without being launched (started by hand) */
struct se_proc   { int32_t pid; uint32_t flags; char id[48]; };
struct se_spawned{ uint32_t token; int32_t pid; };
struct se_exit   { int32_t pid; int32_t status; uint32_t by_kernel; };   /* status: wait status; by_kernel: SIGTERM/KILL from session_end_all */
struct se_launch { char id[48]; char arg[256]; uint32_t has_arg; };
struct se_client { uint32_t client; int32_t pid; char app[48]; };
struct se_top    { uint32_t client, top, handle, claimed; int32_t cw, ch; char key[64]; };
#define SA_UPDATE    1     /* from, to */
#define SA_CLOSE     2
#define SA_QUIT      3
#define SA_CHANGED   4
struct se_app    { uint32_t op; char id[48]; char from[24]; char to[24]; };
struct se_state  { uint32_t desktop_up, wl_up; };
struct se_rolled { uint32_t token; int32_t rc; char from[24]; char to[24]; };

struct cq_spawn  { uint32_t token; char id[48]; char cwd[64]; };
#define CO_PREPARE   1     /* a: serial, s: reason */
#define CO_OPEN      2     /* s: argument */
#define CO_ASSIGN    3     /* top, s: key, a: restored */
#define CO_CONFIGURE 4     /* top, a, b */
#define CO_CLOSE     5     /* top */
struct cq_clop   { uint32_t client, op, top; int32_t a, b; char s[256]; };
struct cq_claim  { uint32_t add, handle; char key[64]; char app[48]; };
struct cq_notify { char title[64]; char body[160]; int32_t icon; };
struct cq_ghost  { uint32_t token; int32_t x, y, cw, ch, max; char title[64]; char app[48]; };

#define SESS_WIN_MAX 32
struct sess_wrec {
    uint32_t h;
    int32_t x, y, cw, ch;
    int32_t rx, ry, rw, rh;      /* the frame before maximising */
    uint32_t flags;              /* UI_WIN_* */
    int32_t max, min, focused, ghost, closing, z, top;
    uint32_t seq;
    char app[48];                /* the registry's app id for a window the kernel made (ghosts, dvsession) */
    char title[64];
};
struct sess_wins { uint32_t n; struct sess_wrec w[SESS_WIN_MAX]; };

#endif /* SESSCTL_H */
