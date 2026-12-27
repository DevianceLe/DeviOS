/* update_mod.c -- THE MODULE update (update.ko, package mod-update): writing updates, out
 * of the core.  updmod.h has the design; one translation unit:
 *   bootslot.c   the two kernel slots: writing a new core, arming its one try, confirming it
 *   bootonce.c   "restart into Windows once": the request devios.efi reads at its next start
 *   bootarea.c   the MBR's boot code, stage 2 and the kernel at LBA 17 (also for the installer)
 *   coreswap.c   the old core's half of the quick core swap
 *   devupd.c     /dev/dvupdate, /dev/dvulog, the updater daemon's start and watch
 *
 * MOD_F_LIVE: a new version takes over with the running one's data, so the daemon's open file, the lock and a try
 * that waits for its confirmation go on.  The device nodes are the add-on's (vfs_synth_node_mod): a crash in a call is
 * its own, and the next version takes them over, open files too.
 * Exports (install.ko): install_write_boot, bootslot_wants_extra, bootslot_put_extra, bootslot_adopt, update_root_switched. */
#include "module.h"
#include "modlive.h"
#include "updmod.h"
#include "devupd.h"
#include "ptext.h"

#ifndef UPDKO_VERSION
#define UPDKO_VERSION "1.0"             /* test builds: -DUPDKO_VERSION='"1.1"' */
#endif

static struct module *upd_self;         /* only for what this version starts itself */

#include "bootslot.c"
#include "bootonce.c"
#include "bootarea.c"
#include "coreswap.c"
#include "devupd.c"

static const struct upd_ops upd_ko_ops = {
    .version = UPDMOD_VERSION, .size = sizeof(struct upd_ops),
    .request = devupd_request, .enter = op_enter, .leave = op_leave, .status = op_status, .shutdown = slot_shutdown,
    .rollback = op_rollback, .patches = op_patches,
};

static struct ptext_file bs_file, cs_file;

static int um_init(struct module *self)
{
    int how = mod_live_reason(self);
    upd_self = self;
    int rc = upd_ops_register(self, &upd_ko_ops);
    if (rc) return rc;
    if (how == 2) {                     /* after a crash: nobody is inside any more */
        busy = 0;
        cs_busy = 0;
    }
    /* filled in here: these are data, which an earlier version may have had */
    bs_file.path = "/proc/bootslot";
    bs_file.text = bs_text;
    bs_file.cmd = bs_cmd;
    cs_file.path = "/proc/coreswap";
    cs_file.text = cs_text;
    cs_file.cmd = cs_cmd;
    bs_file.own_task = cs_file.own_task = 1;
    ptext_add(&bs_file, self);
    ptext_add(&cs_file, self);
    rc = devupd_start(self, how);
    if (!rc && !upd_started) {
        upd_started = 1;
        bootslot_start();
    }
    return rc;
}

static void um_exit(struct module *self, int handover)
{
    (void)self;
    if (handover) return;               /* a reload: the next version takes over */
    vfs_synth_remove(DVUPD_PATH);
    vfs_synth_remove("/dev/dvulog");
}

/* modunload: never; the updater's open file and the slots' state are in it */
static int um_busy(struct module *self, int reload, char *msg, int cap)
{
    (void)self;
    if (reload) return 0;
    strlcpy(msg, "the updater runs in it (modreload update swaps in another version)", (size_t)cap);
    return -EBUSY;
}
static const struct mod_hook um_hooks[] = { { "busy", (const void *)um_busy }, { 0, 0 } };

MOD_EXPORT(install_write_boot)
MOD_EXPORT(bootslot_wants_extra)      /* nvme.ko beside the kernel */
MOD_EXPORT(bootslot_put_extra)
MOD_EXPORT(bootslot_adopt)
MOD_EXPORT(update_root_switched)

MOD_INFO_BEGIN("update", UPDKO_VERSION, "Writing updates: the boot area, the kernel slots, the core swap")
    .flags = MOD_F_LIVE,
    .state_version = 1,
    .init = um_init,
    .exit = um_exit,
    .hooks = um_hooks,
MOD_INFO_END
