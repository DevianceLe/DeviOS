/* names.h -- the OS's own names, now and before the rename to DeviOS.
 *
 * The project was "Deviance OS" up to Build 100 (round 4, id 2d06b3d169).     rename-devios: keep
 * tools/rename-devios.py renames the tree to DeviOS; the NOW_ names below
 * follow it, the OLD_ names keep the older builds' (each line carries the
 * script's keep marker).  Before the script has run, NOW_ and OLD_ are the
 * same strings and NAMES_MOVED is 0, so every compatibility path is a no-op.
 *
 * Where the OLD_ names are still used (for one release, then they go):
 *   - reading what an older tool or build wrote: the release file, the
 *     auto-install flag, the cmdline file, the source tar, the update key,
 *     QEMU's fw_cfg command line (debug.c kfwcfg_read);
 *   - the old command names, as aliases of the update and rebuild commands. */
#ifndef NAMES_H
#define NAMES_H

#define NOW_ETC_DIR      "/etc/devios"
#define NOW_RELEASE      "/etc/devios-release"
#define NOW_VAR_DIR      "/var/lib/devios"
#define NOW_CACHE_DIR    "/var/cache/devios-update"
#define NOW_SRC_TAR      "/usr/src/devios.tar"
#define NOW_SOUNDS_DIR   "/usr/share/sounds/devios"
#define NOW_FWCFG_PREFIX "opt/devios/"
#define NOW_UPDATE_CMD   "devios-update"
#define NOW_REBUILD_CMD  "devios-rebuild"

#define OLD_ETC_DIR      "/etc/deviance"                /* rename-devios: keep */
#define OLD_RELEASE      "/etc/deviance-release"        /* rename-devios: keep */
#define OLD_VAR_DIR      "/var/lib/deviance"            /* rename-devios: keep */
#define OLD_CACHE_DIR    "/var/cache/deviance-update"   /* rename-devios: keep */
#define OLD_SRC_TAR      "/usr/src/deviance.tar"        /* rename-devios: keep */
#define OLD_SOUNDS_DIR   "/usr/share/sounds/deviance"   /* rename-devios: keep */
#define OLD_FWCFG_PREFIX "opt/deviance/"                /* rename-devios: keep */
#define OLD_UPDATE_CMD   "deviance-update"              /* rename-devios: keep */
#define OLD_REBUILD_CMD  "deviance-rebuild"             /* rename-devios: keep */

#define NAMES_MOVED      (strcmp(NOW_ETC_DIR, OLD_ETC_DIR) != 0)

#endif /* NAMES_H */
