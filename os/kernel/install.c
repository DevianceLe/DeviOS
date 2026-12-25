/* install.c -- the core's side of the installer.
 *
 * The installer is the ring-3 program /usr/bin/dv-install (package
 * pkg-install) on /dev/install, whose kernel half is the module install.ko
 * (install_mod.c, package mod-install).  Only a boot medium that carries
 * /etc/devios/autoinstall loads it; that boot is in installer mode
 * (install_active()): desktop_run calls install_screen instead of starting
 * the desktop.  Without install.ko the screen says so ("install: failed
 * ..."), and the desktop never comes up over a medium that installs.
 *
 * What stays in the core: installer mode, and the calls desktop_run makes
 * into install.ko.  The boot area's writer (install_write_boot, for the
 * installer and the updater) is bootarea.c in the add-on update.ko, which
 * install.ko brings with it. */
#include "disk_int.h"
#include "debug.h"
#include "names.h"         /* the names before DeviOS: an older tool's media */
#include "module.h"
#include "installmod.h"

#define FLAG "/etc/devios/autoinstall"
#define OLD_FLAG OLD_ETC_DIR "/autoinstall"     /* names.h: media an older release tool made */

/* the release tool looks for this in kernel.bin: without it a build is not published */
__attribute__((used)) static const char has_installer[] = "install: done build ";

static int active;              /* installer mode: the boot medium carries the flag */
static const struct install_ops *ops;           /* install.ko */
static char why_not[160] = "The installer is running.";        /* under the install screen */

/* installer mode: kdisp.c and rescue.c show the install screen instead of the desktop */
int install_active(void) { return active; }
void install_ops_set(const struct install_ops *o) { ops = o; }
const char *install_note(void) { return why_not; }
void install_screen(void) { if (ops) ops->screen(); }
int install_go_live_pending(void) { return ops && ops->go_live_pending(); }

int install_go_live(void)
{
    int rc = ops ? ops->go_live() : -ENODEV;
    if (!rc) active = 0;
    return rc;
}

void install_init(void)
{
    struct vfs_stat st;
    if (vfs_root_kind() != VFS_ROOT_MEDIA || (vfs_stat(FLAG, &st) && (!NAMES_MOVED || vfs_stat(OLD_FLAG, &st)))) return;
    active = 1;                 /* installer mode, even with a bad flag (dv-install says why): never the desktop */
    klog(KLOG_NOTICE, "install: installer mode (the screen replaces the desktop)");
    char msg[120];
    if (mod_load("install", 0, msg, sizeof msg)) {
        klog(KLOG_ERR, "install: failed the add-on install.ko: %s", msg);
        ksnprintf(why_not, sizeof why_not, "Installation failed: %s. Restart the computer to try again.", msg);
    }
}
