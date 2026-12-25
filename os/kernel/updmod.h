/* updmod.h -- writing updates is the add-on update.ko; this is the core's side of it.
 *
 * update.ko (update_mod.c, package mod-update) has everything an update needs of the kernel: /dev/dvupdate and the
 * updater daemon's start (devupd.c), the boot area (bootarea.c), the two kernel slots with the confirmation of a
 * new core (bootslot.c), the jump into a new core (coreswap.c).  The core keeps what a start needs:
 *   updhook.c    the functions the core and other add-ons call by name; each hands over to update.ko through the
 *                table below, or answers "nothing to wait for", "no such device" while there is none;
 *   handover.c   the new core's half of a core swap: it runs before any add-on is there;
 *   trywd.c, recovery.c, modtrust.c: the watch over a new core's try, Recovery's decision, the add-ons' signatures.
 *
 * module.c loads update.ko right after net.ko.  When the installed file does not load (an update that was cut off, a
 * damaged file, a bad version), the copy that Recovery keeps is used, so the machine can still take the update that
 * puts it right.  One that loads but crashes four times in ten minutes gives way as well: to that copy, then to the file
 * the last update replaced (other_version).  The kept copies are renewed only in a start without such trouble, once the
 * updater has checked in (dv-recovery --keep).  With no version left, DeviOS starts and works without updates and says
 * so; and then nothing confirms a new core's try, so the next start is the previous core's again.
 *
 * It is a live module (modlive.h): a new version takes over with the running one's data, 5 s after the update that
 * brought it (its own call has to end first); the daemon keeps its open file.  One whose data changed shape waits for
 * the next start (in the place of one that crashed it starts at once, with a daemon of its own).  RAISE state_version
 * (update_mod.c) when a struct it keeps changes without changing the size of a variable (struct duc, struct act).
 *
 * UPDMOD_VERSION: raise it when struct upd_ops changes; an update.ko and a core that differ refuse each other. */
#ifndef UPDMOD_H
#define UPDMOD_H
#include <stdint.h>
#include <stddef.h>
#include "module.h"
#include "update.h"

#define UPDMOD_VERSION 1

struct upd_ops {
    uint32_t version, size;
    void (*request)(const char *line);                  /* one request for the updater daemon (devupd.h) */
    int  (*enter)(void);                                /* power-off takes the updater's lock: 0, or -EBUSY */
    void (*leave)(void);
    void (*status)(struct upd_status *out);
    void (*shutdown)(void);                             /* a clean restart or power-off: a new core confirms itself */
    int  (*rollback)(const char *pkg, char *from, char *to, size_t cap);
    int  (*patches)(const char *base, const char *effective, const char *patches_json);
};
int  upd_ops_register(struct module *self, const struct upd_ops *ops);
extern int upd_started;     /* update.ko did this start's part (which slot it came from): not again when it loads anew; then the daemon's pid */

void updhook_init(void);    /* kern.c */
void bootslot_shutdown(void);   /* power.c: before a restart or power-off */
void handover_init(void);   /* kern.c (handover.c) */
#endif
