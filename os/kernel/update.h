/* update.h -- DeviOS updates itself from the PC's update
 * feed (docs/update-contract.md).
 *
 * Provider: kernel/update.c: the core, the devios-update
 *           command and automatic mode; kernel/update_app.c: the Software
 *           Update app and its tray icon.
 * Hooks:    kern.c calls update_init() after install_init();
 *           taskbar.c shows the tray icon (taskbar_set_update_badge,
 *           update_tray_paint); install.c provides install_update_boot().
 *
 * Every function that talks to the feed or the disk blocks: call it from a
 * task (the command's process, the app's worker task, the auto task), never
 * from an event handler.  One operation runs at a time (-EBUSY otherwise). */
#ifndef UPDATE_H
#define UPDATE_H
#include <stdint.h>
#include <stddef.h>

/* what the updater is doing (struct upd_status.state) */
#define UPD_IDLE      0     /* nothing checked yet */
#define UPD_CHECKING  1
#define UPD_UPTODATE  2
#define UPD_AVAILABLE 3
#define UPD_FETCHING  4
#define UPD_APPLYING  5
#define UPD_RESTART   6     /* applied; a restart finishes it (new kernel or boot code) */
#define UPD_FAILED    7
#define UPD_NETBOOT   8     /* netboot media: nothing is installed */
#define UPD_BUILDING  9     /* from source */

struct upd_status {
    uint32_t gen;               /* bumped on every change */
    int  state;                 /* UPD_* */
    int  installed;             /* 1 on an installed system (XFS root on the boot disk) */
    char build[32];             /* the installed build */
    char built[24];             /* its build date ("2026-12-10 10:49:31"), "" if unknown */
    char latest[32];            /* the feed's newest build, "" before a check */
    char latest_built[24];
    char skip[32];              /* a build rolled back from (automatic mode leaves it) */
    int  nfiles;                /* files to fetch for latest */
    uint64_t bytes;             /* and their bytes */
    int  restart;               /* 1: an applied update waits for a restart */
    char restart_build[32];     /* ... into this build */
    int  pct;                   /* progress of the running stage, 0..100 */
    char stage[96];             /* "Downloading 3 of 7 files" */
    char error[160];            /* the last failure */
    char url[160];              /* the feed in use */
    int  auto_on;               /* automatic mode */
    int64_t checked;            /* UNIX time of the last check, 0 = never */
    int  nnotes;
    char notes[2048];           /* the latest build's notes, '\n' between them; dv-software keeps them to 2036 bytes: the last 12 carry Build 289.1's point (buildnum.h) */
    /* a package-aware feed */
    int  pkg_mode;              /* the last check found a package feed */
    uint64_t release;           /* its release number (r<N>) */
    int  core_pending;          /* a new core is installed and waits for the owner's restart */
    char core_running[16];      /* "r142" */
    int  npkg_changed;          /* packages the available update changes */
    int  number;                /* the installed build's number (DeviOS Build 101), 0: none */
    int  latest_number;         /* the feed's newest build's number, 0: none or not checked */
};
void upd_get_status(struct upd_status *out);

/* operations (blocking; 0 or -errno; failures also log "update: FAILED ...") */
#define UPD_OP_CHECK    1
#define UPD_OP_APPLY    2     /* check, then fetch and apply the latest */
#define UPD_OP_ROLLBACK 3
#define UPD_OP_SOURCE   4     /* from source (devios-rebuild) */
int  upd_run(int op, int out_fd);            /* out_fd >= 0: progress lines there (the command) */
void upd_spawn(int op);                      /* the same in a worker task (the app's buttons) */
void upd_restart(void);                      /* "update: restarting into <id>", then reboot */
int  upd_set_auto(int on);                   /* saves /etc/devios/update.conf */
void upd_restart_later(void);                /* the restart prompt's "Later": offered again later */
int upd_can_rebuild(void);                   /* devios-rebuild is installed */

void update_init(void);                      /* kern.c, after install_init() */

/* update_app.c */
void update_app_register(void);
void update_app_refresh(void);               /* the status changed */
void update_app_offer(void);                 /* task 0: open the app on its restart prompt, unless open */
struct ui_gc;
void update_tray_paint(struct ui_gc *g, int x, int y, int w, int h, int badge);

/* 0 none, 1 an update is available or being
 * installed, 2 restart to finish */
void taskbar_set_update_badge(int badge);

/* write new boot code (the MBR's first 440
 * bytes), stage 2 and kernel to the disk this installed system booted from,
 * the same way the installer does.  A null part is left as it is on the
 * disk.  0, or -errno with a reason in why. */
long install_boot_room(void);
int install_update_boot(const void *mbr, size_t lm, const void *st2, size_t ls,
                        const void *ker, size_t lk, char *why, size_t wcap);
/* with kernel slots (bootslot.h) the new core goes to a slot
 * and install_update_bootcode writes only the boot code that changed (the
 * MBR's first 440 bytes, stage 2); install_boot_compare reads the drive's
 * boot area back against the given parts (null parts skipped; the kernel at
 * LBA 17): 0 the same, else -errno and why. */
int install_update_bootcode(const void *mbr, size_t lm, const void *st2, size_t ls, char *why, size_t wcap);
int install_boot_compare(const void *mbr, size_t lm, const void *st2, size_t ls, const void *ker, size_t lk,
                         char *why, size_t wcap);

/* modular-contract 2.7, 2.9.  May the module file at path
 * (its bytes: data, len) load?  1 = yes: boot media (the modules came with
 * the kernel), or on an installed drive its SHA-256 is listed for that path
 * in the installed build's signed manifest (installed.json + .sig, checked
 * against the update key); without a signed manifest yet (a drive the
 * installer wrote and no update since), in the installer's list
 * update-files.txt.  0 = no, why says so. */
int upd_module_trusted(const char *path, const void *data, size_t len, char *why, size_t cap);
/* a module of a kept set (module.c, MOD_DIR "core-<id>"): trusted when the set's own signed
 * manifest (dir/installed.json, .sig) or the installed one lists canon (its MOD_DIR KABI_HASH path) */
int upd_module_trusted_kept(const char *dir, const char *canon, const void *data, size_t len, char *why, size_t cap);

#endif /* UPDATE_H */
