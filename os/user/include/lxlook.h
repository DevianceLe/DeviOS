/* lxlook.h -- the desktop's light or dark for the Linux programs (Settings > Appearance > Theme: theme= in /etc/devios/ui.conf, where the
 * account's own look is put at its sign-in).  They know nothing of ui.conf, and DeviOS has no session bus, so no xdg-desktop-portal tells them
 * either (org.freedesktop.appearance color-scheme).  What they take instead, when they start:
 *   GTK 3 (Firefox, Thunderbird; GTK_THEME=Adwaita:dark. The dark Adwaita
 *       is built into libgtk-3, Alpine's and lib-debian's: no theme file is read, so the fence has nothing new to let through.  Chromium and
 *       Electron take light or dark from GTK's window colour.
 *   Chromium and Electron: --force-dark-mode as well, their own colours and prefers-color-scheme dark (the dark look a page offers).  Never
 *       WebContentsForceDark: pages stay as their makers drew them.
 * A program keeps the look it started with: a change in Settings reaches it when it starts again.  Dusk when there is no file, as
 * ui_theme_init (kernel/ui_app.c) has it; Lilac sets nothing, GTK's and Chromium's own default is light. */
#ifndef LXLOOK_H
#define LXLOOK_H
#include "klib.h"
#include "vfs.h"

#define LX_GTK_DARK       "GTK_THEME=Adwaita:dark"
#define LX_CHROMIUM_DARK  "--force-dark-mode"

/* 1: Dusk (dark), 0: Lilac (light); theme= read as ui_theme_init reads it (any other word is dark) */
static inline int lx_look_dark(void)
{
    char *d = 0;
    size_t n = 0;
    int dark = 1;
    if (vfs_read_all("/etc/devios/ui.conf", (void **)&d, &n, 4096) || !d) return 1;
    for (char *l = d; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : 0)
        if (!strncmp(l, "theme=", 6)) dark = strncmp(l + 6, "lilac", 5) || (l[11] && l[11] != '\n');
    kmfree(d);
    return dark;
}

#endif
