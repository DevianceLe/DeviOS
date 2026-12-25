/* modlive.h -- LIVE modules (module.c).
 *
 * A module whose mod_info.flags has MOD_F_LIVE keeps its data across
 * versions: the Linux program layer (linux.ko), whose statics (the process
 * list, futex queues, the file page cache, the vDSO pages) belong to running
 * programs.
 *
 *  - ADOPTION.  A new version is linked against the running version's data:
 *    each writable section (.data.X, .bss.X: one per variable with
 *    -fdata-sections, gcc and the OS's cc alike) that the running version
 *    has too, with the same size, is used where it is; the new file's copy
 *    is ignored.  A named const object (.rodata.X holding the object X, e.g.
 *    an ops table whose address identifies a kind of file) keeps its address
 *    too and gets the new contents.  New variables start from the file.  A
 *    variable whose size changed, or a new mod_info.state_version (raise it
 *    when a struct the module keeps in memory changes), makes the version
 *    INCOMPATIBLE: it waits until the module is idle (busy() == 0) and loads
 *    then with fresh data.
 *  - IMAGES ARE KEPT.  An instance that ran is never freed: open files, hooks
 *    and kernel objects may still point at its code or strings, and that code
 *    stays correct because the data is shared.
 *  - DEVICE FILES OUTLAST A VERSION (vfs.c). A node made with
 *    vfs_synth_node_mod stays, with the files that have it open: the next
 *    version's init registers the same path and takes it over.  Between a
 *    crash and the restart a second later its calls wait (3 s at most, then
 *    -ENODEV until the module is loaded again).
 *  - QUIESCE.  Around a reload, a rollback and a restart after a crash the
 *    core's quiesce() / resume() run (mod_live_register): nobody inside the
 *    module while one instance replaces the other.
 *  - CRASHES.  The owner of the gate (uxcore.c) recovers the thread and calls
 *    mod_live_crashed(); module.c rolls back (a crash within 60 s of a reload)
 *    or restarts the same version after 1 s, both with the same data; the
 *    next init sees mod_live_reason() == 2 and resets its locks.
 *
 * Provider:  Users: uxcore.c, linux_mod.c. */
#ifndef MODLIVE_H
#define MODLIVE_H
#include <stdint.h>
#include <stddef.h>
#include "module.h"

#define MOD_F_LIVE 0x0004                /* mod_info.flags (0x0002: the MOD_F_CORESYMS) */

struct mod_live_ops {
    /* stop new entries, get everyone out; 0, or -EBUSY with msg (the entries are let go again) */
    int  (*quiesce)(char *msg, int cap, int crash);
    void (*resume)(void);                /* after the new instance started (or none could) */
    int  (*busy)(char *msg, int cap);    /* > 0: users that hold its state (unload refused) */
};
int  mod_live_register(const char *name, const struct mod_live_ops *ops);
/* in init: 0 a first load (fresh data), 1 a reload that adopted the data, 2 the same after a crash */
int  mod_live_reason(const struct module *self);
/* 0 not a live module, 1 it runs, 2 it crashed and its next instance is on its way */
int  mod_live_state(const struct module *m);
/* the caller recovered a thread from a crash inside m: mark it dead (module.c rolls back or restarts it) */
void mod_live_crashed(struct module *m, const char *why);
/* "linux:sys_futex+0x12" for an address inside a module, else the core's symbol */
void mod_addr_format(uint64_t a, char *buf, int cap);
int  mod_has_code(uint64_t a);                       /* a lies in a loaded module (or an older instance's image) */

#endif /* MODLIVE_H */
