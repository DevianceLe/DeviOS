/* debdata.h -- what the Linux programs that run with Debian's libraries of package lib-debian (Discord, Google Chrome) need besides libraries, in one
 * place, DEB_DATA (/usr/lib/dv-debian): fonts.conf and fonts/ (FONTCONFIG_FILE), schemas/gschemas.compiled (GSETTINGS_SCHEMA_DIR), xkb/ (XKB_CONFIG_ROOT).
 *
 * A DeviOS without alpine-base (cin's the test PC) has none of them in the usual places.  Without the keyboard's data GTK ends the program within a
 * second or two (it compiles a keymap by name before the desktop's comes, libxkbcommon has no context: SEGV, status 191, docs/chrome.md); without fonts
 * Chromium draws no text at all and GTK's own dialogs crash; without the schemas GTK's file chooser ends the program.  The starters (dv-chrome,
 * dv-discord) take
 * DEB_DATA's.  Until lib-debian has them (an update puts lib-debian in before the apps, but a lib-debian that failed leaves the apps as they were),
 * `older` (app-chrome's own copies before notresp, in /usr/lib/dv-chrome) is taken; for the keyboard's data alpine-base's after that.  0: none is there
 * (the variable is then better left out: alpine-base's /etc/fonts and schemas are found without it). */
#ifndef DEBDATA_H
#define DEBDATA_H
#include "klib.h"
#include "vfs.h"

#define DEB_DATA "/usr/lib/dv-debian"

/* "VAR=DIR/NAME" for the first DIR of dirs[] with DIR/NAME/PROBE ("" for NAME itself), or 0 */
static inline const char *deb_pick(char *e, size_t cap, const char *var, const char *const *dirs, int n, const char *name, const char *probe)
{
    char p[160];
    struct vfs_stat st;
    for (int i = 0; i < n; i++) {
        if (!dirs[i] || strlen(dirs[i]) > 100) continue;
        ksnprintf(p, sizeof p, "%s/%s%s", dirs[i], name, probe);
        if (!vfs_stat(p, &st)) { ksnprintf(e, cap, "%s=%s/%s", var, dirs[i], name); return e; }
    }
    return 0;
}
static inline const char *deb_xkb_env(const char *older)          /* XKB_CONFIG_ROOT; never 0 (DEB_DATA's when none is there) */
{
    static char e[160];
    const char *dirs[3] = { DEB_DATA, older, "/usr/share/X11" };
    const char *r = deb_pick(e, sizeof e, "XKB_CONFIG_ROOT", dirs, 3, "xkb", "/rules/evdev");
    return r ? r : "XKB_CONFIG_ROOT=" DEB_DATA "/xkb";
}
static inline const char *deb_fonts_env(const char *older)        /* FONTCONFIG_FILE, or 0 */
{
    static char e[160];
    const char *dirs[2] = { DEB_DATA, older };
    return deb_pick(e, sizeof e, "FONTCONFIG_FILE", dirs, 2, "fonts.conf", "");
}
static inline const char *deb_schemas_env(const char *older)      /* GSETTINGS_SCHEMA_DIR, or 0 */
{
    static char e[160];
    const char *dirs[2] = { DEB_DATA, older };
    return deb_pick(e, sizeof e, "GSETTINGS_SCHEMA_DIR", dirs, 2, "schemas", "/gschemas.compiled");
}
#endif
