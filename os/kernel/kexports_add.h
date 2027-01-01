/* kexports_add.h -- the core's ADDITIVE exports:
 * symbols a module may link against that were added after the module ABI's
 * base (kexports.c, whose hash is KABI_HASH).  They are not in the hash, so a
 * live patch can add them: the running core takes them with no restart.
 *
 * THE RULES:
 *  - kexports.c and the headers it includes are the base ABI.  Changing them
 *    changes KABI_HASH: every module is rebuilt, and the core needs a restart.
 *  - A new export goes in kexports_add.c's table (KXA) and its declaration
 *    here, never in a header kexports.c includes.  Its types must be in the
 *    base ABI already, or declared here (new types only, appended).
 *  - An entry, once released, is never removed or changed: a loaded module
 *    may use it.  Removing or changing one waits for the next base ABI (a
 *    release that needs a restart anyway); kexports_add.c then starts empty.
 *  - A module built against core + patches carries the base KABI_HASH and
 *    loads in any core with that hash that has every symbol it uses.  A core
 *    without one refuses it at load: "module: FAILED <name>: needs <sym>,
 *    which this core does not export yet (a newer core or core patch adds
 *    it)".
 *  - How a patch adds them: dvpatch sees kexports_add()'s table change, so
 *    the patch replaces kexports_add() and carries the new table and any new
 *    function it names.  module.c's lookup calls kexports_add() each time.
 *
 * Provider:  Users: module.c (the lookup), modules. */
#ifndef KEXPORTS_ADD_H
#define KEXPORTS_ADD_H
#include <stdint.h>
#include <stddef.h>

struct kexport;
/* the additive exports, oldest first, ended by { 0, 0 } */
const struct kexport *kexports_add(void);

/* ---- the additive exports' declarations, oldest first ---- */
int lptest_export_probe(int x);          /* the live-patch tests only (cores built with LPTEST_V=2 or more) */
/* the sensors module's fan control (fanguard.c) and its settings file */
void fanguard_beat(uint32_t restore_cmd, uint32_t fan_mask);
int  vfs_write_all(const char *path, const void *data, size_t len);
/* smp_run (smp.h), backlight_get/set (vga.h), vfs_open, vfs_write, vfs_close,
 * vfs_mkdir_p (vfs.h): declared in those headers already */
/* the updater's progress (update_progress.h; updater.ko finds it with mod_symbol) */
void update_progress(int stage, uint64_t done, uint64_t total, const char *label);
#include <stddef.h>
#include <stdint.h>
int xfs_check_disk(uint32_t *checked, char *why, size_t cap);   /* the updater package (xfs.c) */
int blk_booted_from_disk(void);                                /* the updater package (disk_int.h) */
/* updater-archive repo: the updater package (updater.ko) links against these so it
 * can start instead of falling back to the core's own updater.  apk_init/apk_want
 * (apk.h) and vfs_pread (vfs.h): declared in those headers already. */

/* the ath10k module's supplicant: crypto_hmac_init/update/final, crypto_sha1_desc,
 * crypto_wipe, crypto_memneq (crypto.h), rng_bytes (tls.h), net_format_ip (net.h): declared there already */

/* every update is a new build: debug_build_reload (debug.h: declared there already) */

/* irq_request, irq_free (irq.h: declared there already) */

/* mod_info.flags bit (module.h's flags; defined here so KABI_HASH stays):
 * the module may also link against every GLOBAL symbol of the core's own symbol table (ksyms), after
 * the exports.  For the self-test modules (selftest*.ko) only: they are built from the same tree as
 * the core and test its insides.  A driver must use the exports. */
#define MOD_F_CORESYMS 0x0002

/* power management's core side (powerd.c): the daemon's events, the thermal failsafe */
int  thermal_sample(int mc);
int  thermal_throttled(void);

/* proc_block (r3apps.h) and proc_self (proc.h) for the ath10k module's /dev/wifi;
 * the USB driver modules (usb-hid, usb-storage, uvcvideo) and vfat: their usb.h, blk.h, input.h
 * and vfs.h functions are declared in those headers already */

/* p1-ipc: pipes without the kernel's lock (proc.c; linux.ko's lane finds them with mod_symbol, so it still
 * loads in a core without them and leaves pipes to the old way there) */
struct pfile;
long proc_pipe_lane(struct pfile *f, int wr, size_t n, int all, int (*copy)(void *ctx, char *p, size_t c, size_t off), void *ctx,
                    int kw_ok, int *kw);
void proc_pipe_wake(struct pfile *f);

/* kgdb: the kernel debugger (kgdb.ko): kdb_provide, kdb_park, kdb_bps, kdb_bp_restore, task_dbg (kdbhook.h) and task_list
 * (task.h): declared there already */

#endif /* KEXPORTS_ADD_H */
