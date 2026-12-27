/* installmod.h -- between the core (install.c) and the module install.ko (install_mod.c).
 * The core and install.ko come from one release (core.id); a change here needs no version. */
#ifndef INSTALLMOD_H
#define INSTALLMOD_H
#include <stddef.h>
#include <stdint.h>
#include "blk.h"

struct install_ops {
    void (*screen)(void);           /* desktop_run, installer mode: start dv-install and its screen */
    int  (*go_live_pending)(void);  /* deskhook.c: dv-install asked to enter the drive */
    int  (*go_live)(void);          /* the root switch; 0, or -errno and a restart is on its way */
};
void install_ops_set(const struct install_ops *o);

int install_active(void);
const char *install_note(void);     /* the line under the install screen */
/* the main loop's calls (deskhook.c) */
void install_screen(void);
int  install_go_live_pending(void);
int  install_go_live(void);         /* 0: the system runs from the drive now, installer mode is over */
/* the boot code on d, each part read back; a null part stays as it is (install.c) */
int install_write_boot(blk_dev *d, const uint8_t *mbr, size_t lm, const uint8_t *st2, size_t ls,
                       const uint8_t *ker, size_t lk, char *why, size_t wcap);

#endif
