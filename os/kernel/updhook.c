/* updhook.c -- the core's side of the add-on update.ko (updmod.h has the design).  Each
 * function here is a name the core or another add-on calls; update.ko does the work.  With no update.ko there is
 * nothing to wait for, no new core to confirm and nobody to tell. */
#include "klib.h"
#include "debug.h"
#include "update.h"
#include "update_int.h"
#include "trywd.h"
#include "updmod.h"
#include "modlive.h"
#include "ptext.h"

static const struct upd_ops *ops;
int upd_started;

/* the daemon's open file, the lock and the slots' state live in it: a version with other data waits for the next start */
static int up_busy(char *msg, int cap) { strlcpy(msg, "the updater runs in it", (size_t)cap); return ops != 0; }
static const struct mod_live_ops up_live = { 0, 0, up_busy };

/* it crashed or left: nobody calls it until it registers again */
static void up_gone(struct module *m, int handover)
{
    if (!handover && !strcmp(mod_name(m), "update")) ops = 0;
}

int upd_ops_register(struct module *self, const struct upd_ops *o)
{
    static int hooked;
    if (o->version != UPDMOD_VERSION || o->size != sizeof *o) {
        klog(KLOG_ERR, "update: update.ko speaks version %u to this core's %u: not used", o->version, UPDMOD_VERSION);
        return -EPROTO;
    }
    if (!hooked) hooked = mod_on_gone(up_gone) == 0;
    ops = o;
    return mod_live_register(mod_name(self), &up_live);
}

/* into update.ko, guarded: a fault there ends the add-on (it starts again by itself), not its caller */
static long up(const void *fn, const void *a, const void *b, const void *c, size_t d)
{
    return mod_call(mod_find("update"), fn, (long)(uintptr_t)a, (long)(uintptr_t)b, (long)(uintptr_t)c, (long)d);
}
#define UP(op, a, b, c, d) up((const void *)(uintptr_t)ops->op, a, b, c, d)

/* net.ko: the network came back after a link drop: the updater checks at once */
void update_net_back(void) { if (ops) UP(request, "kick", 0, 0, 0); }
/* power.c: an update that is being installed ends before the power goes */
int  upd_enter(void) { return ops ? (int)UP(enter, 0, 0, 0, 0) == -EBUSY ? -EBUSY : 0 : 0; }
void upd_leave(void) { if (ops) UP(leave, 0, 0, 0, 0); }
void upd_get_status(struct upd_status *out)
{
    memset(out, 0, sizeof *out);
    if (ops) UP(status, out, 0, 0, 0);
}
/* power.c, before anything is synced */
void bootslot_shutdown(void)
{
    trywd_off("a clean shutdown");
    if (ops) UP(shutdown, 0, 0, 0, 0);
}
/* the session's "Use the previous version" after an app kept crashing */
int pkg_rollback(const char *pkg, char *from, char *to, size_t cap) { return ops ? (int)UP(rollback, pkg, from, to, cap) : -ENODEV; }
/* livepatch.c: the live patches changed */
int pkg_state_core(const char *base, const char *effective, const char *json) { return ops ? (int)UP(patches, base, effective, json, 0) : 0; }

/* /proc/cmdline: the command line as the kernel has it (the boot, fw_cfg, /etc/devios/cmdline): ring-3 programs
 * read it here (libdvsys's kcmdline: update.url, update.auto, shell=, ...), as on Linux */
static void cmdline_text(struct ptext *t) { ptext_printf(t, "%s\n", kcmdline()); }
static struct ptext_file cmdline_file = { "/proc/cmdline", cmdline_text, 0, 0, 0 };
void updhook_init(void) { ptext_add(&cmdline_file, 0); }
