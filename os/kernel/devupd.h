/* devupd.h -- /dev/dvupdate, the
 * kernel side of the ring-3 updater dv-software (package app-software).
 *
 * The updater (update.c, update_app.c, pkg.c, apk.c, apk_fmt.c) runs in
 * ring 3; the kernel keeps only what needs kernel space: the boot area and
 * the kernel slots, the core swap, live patches, modules, the session (app
 * restarts, the Start menu), the tray icon and the update notification, the
 * power-off lock, and the log.  This device is how the updater asks for them.
 *
 * The protocol: a request is a dvupd_hdr {op, len} and len bytes, written in
 * one write() or several (the kernel collects them per open file); its answer
 * is read() at once: a dvupd_rep {rc, len} and len bytes.  Strings in a
 * payload are NUL-terminated, one after the other.  Requests that change the
 * desktop (the session, the tray, notifications) run on the main loop soon
 * after; their rc is 0 when they were queued.
 *
 * One update operation at a time across all processes: DVU_LOCK takes the
 * updater's lock (power-off waits for it); it goes with the file (close, or
 * the process ending, lets it go).
 *
 * The daemon: `dv-software --daemon`, started by the kernel at boot and
 * started again when it ends (devupd.c).  DVU_DAEMON registers it; DVU_CHECKIN
 * says it is up (the kernel's new core confirms itself only after that, so a
 * core whose updater cannot run goes back to the old core at the next start);
 * DVU_EVENTS hands it what others asked for (a check from the Software
 * window, "Later", a failed core try, the network coming back ...). */
#ifndef DEVUPD_H
#define DEVUPD_H
#include <stdint.h>
#include <stddef.h>

#define DVUPD_PATH     "/dev/dvupdate"
#define DVUPD_VERSION  1
#define DVUPD_MAX      (16u << 20)     /* the largest request: a core (15 MiB) and the boot code */

struct dvupd_hdr { uint32_t op, len; };
struct dvupd_rep { int32_t rc; uint32_t len; };

enum {
    DVU_LOG = 1,          /* text: each line goes to the kernel log as it is (its markers) */
    DVU_LOCK,             /* -> 0, or -EBUSY (the holder's pid in the payload as text) */
    DVU_UNLOCK,
    DVU_STATUS_SET,       /* struct upd_status: the kernel's copy (its gen is the kernel's) */
    DVU_STATUS_GET,       /* -> struct upd_status; rc 1 when nobody set it yet */
    DVU_DAEMON,           /* this file is the daemon's; payload: its version */
    DVU_CHECKIN,          /* the daemon is up */
    DVU_EVENTS,           /* -> the queued requests for the daemon, one per line */
    DVU_REQUEST,          /* text: one request for the daemon; -ESRCH when no daemon runs */
    DVU_PROGRESS,         /* int32 stage, uint64 done, uint64 total, label: the update notification */
    DVU_PROGRESS_VIEW,    /* -> struct upr_view */
    DVU_BADGE,            /* int32: the tray icon (0 none, 1 an update, 2 restart to finish) */
    DVU_NOTIFY,           /* int32 icon, title, body */
    DVU_OFFER,            /* open Software on its restart prompt */
    DVU_RESTART,          /* build: "update: restarting into <build>", the core swap or a restart */
    DVU_POWER,            /* int32: 0 power off, 1 restart (power_request) */
    DVU_INFO,             /* -> struct dvupd_info */
    DVU_BUILD_RELOAD,     /* debug_build_reload */
    DVU_BOOT_ROOM,        /* -> rc: install_boot_room */
    DVU_BOOT_WRITE,       /* uint64 lm, ls, lk, the three images -> rc, why: install_update_boot */
    DVU_BOOT_CODE,        /* uint64 lm, ls, the two images -> rc, why: install_update_bootcode */
    DVU_BOOT_COMPARE,     /* uint64 lm, ls, lk, the three images -> rc, why: install_boot_compare */
    DVU_SLOT_USABLE,      /* -> rc, why: bootslot_usable */
    DVU_SLOT_WRITE,       /* build, the image -> rc, why: bootslot_write_core_id */
    DVU_SLOT_ARMED,       /* the image -> rc, why: bootslot_check_armed */
    DVU_SLOT_DISARM,      /* -> rc, why */
    DVU_CORESWAP,         /* path, to -> rc: coreswap_request */
    DVU_LP_APPLY,         /* int32 trusted, path -> rc, why: livepatch_apply_path */
    DVU_LP_EFFECTIVE,     /* -> text: livepatch_effective */
    DVU_LP_SET_BASE,      /* rel: livepatch_set_base */
    DVU_MOD_UPDATE,       /* path -> rc: mod_update_hook */
    DVU_MOD_UNLOAD,       /* name -> rc, msg: mod_unload */
    DVU_APP_RESTART,      /* id, from, to: session_app_restart */
    DVU_APP_CLOSE,        /* id: session_app_close */
    DVU_APPS_CHANGED,     /* session_apps_changed */
    DVU_APP_HIDDEN,       /* int32 hidden, id: ui_app_set_hidden */
    DVU_XFS_CHECK,        /* -> rc, uint32 checked, why: xfs_check_disk */
    DVU_FWCFG,            /* name -> the bytes (rc: their length): kfwcfg_read */
    DVU_SYNC,             /* vfs_sync */
    DVU_LAUNCH,           /* id, arg: session_launch */
    DVU_SYMLINK,          /* target, path -> rc: vfs_symlink (the Linux calls have no symlink) */
    DVU_LP_STATE,         /* -> base, effective, patches (JSON): the live patches, for pkg.c's state.json */
    /* the owner's own builds (apps/keeper/own.h has the rules) */
    DVU_OWN_ALLOW,        /* struct own_allow -> rc, why: one file more on the kernel's second list; only from the keeper as DeviOS shipped it */
    DVU_OWN_DROP,         /* int32 set (0: every one), path ("": every one) -> rc: entries go; any root program */
    DVU_OWN_LIST,         /* -> the entries; rc how many */
    DVU_OWN_CONFIRM,      /* -> rc, why: the running core "own-N" is kept; the same asker as ALLOW */
    DVU_MAX_OP
};

/* DVU_INFO */
struct dvupd_info {
    int32_t  version;            /* DVUPD_VERSION */
    int32_t  root_kind;          /* vfs_root_kind() */
    int32_t  booted_from_disk;   /* blk_booted_from_disk() */
    uint32_t blk_trouble;        /* blk_trouble() */
    int32_t  build_number;       /* the running core's (debug_build_number) */
    int32_t  net_up;             /* an interface is configured (DHCP or static) */
    uint32_t gateway;            /* its gateway, host order; 0: none */
    uint32_t pad;
    uint64_t arena_free;         /* mem_arena_free() */
    uint64_t idle_ms;            /* since the last key or mouse input */
    char     build_id[32];       /* the running core's (debug_build_id) */
};

/* the kernel's side: devupd.c in the add-on update.ko (updmod.h has what the rest of the kernel calls) */
int  devupd_daemon_up(void);         /* 1 once the daemon checked in this boot (bootslot.c) */
void devupd_request(const char *line);   /* queue a request for the daemon */
void upd_core_try_failed(const char *build);     /* bootslot.c: "try-failed BUILD" for the daemon */
void upd_core_confirmed(const char *build);      /* bootslot.c: "confirmed BUILD" */

#endif /* DEVUPD_H */
