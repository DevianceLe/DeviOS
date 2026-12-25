/* update_progress.h -- what an update installs and how
 * far it is, for the update notification (one toast, updated in place) and
 * the Software Update window.
 *
 * The updater calls update_progress() at each step.  The updater is update.c
 * and pkg.c, built into the core (the fallback) and as the module updater.ko.  Both call it through
 * upr() below: in the core it is the function itself; in a module it is looked up by name
 * (mod_symbol) at each call, so a new updater.ko still loads and runs on a core without it (the
 * updater goes first, before the core patch that adds it).
 *
 *   stage         done / total                 label
 *   UPR_BEGIN     build number (0: none) / 0   "<build id>\n<note>\n<note>..." (the release's notes)
 *   UPR_DOWNLOAD  bytes so far / bytes         0
 *   UPR_INSTALL   files so far / files         the file or package (may be 0)
 *   UPR_CORE      0 / 0                        what is done ("Applying the core patch"), 0: that
 *   UPR_DONE      0 / 1 restart to finish,     the build id
 *                 0 / 0 no restart needed
 *   UPR_FAILED    0 / 0                        why
 *
 * A run starts with UPR_BEGIN and ends with UPR_DONE or UPR_FAILED; steps
 * outside a run are ignored (package installs from the Software pages).
 * UPR_DONE with a restart may come again (the restart is offered again): it
 * shows the notification again.  The core speeds the download (bytes/s) from
 * the calls themselves; the label strings are copied, never kept.
 * Markers: "update-progress: <stage> ...", "update-toast: ...". */
#ifndef UPDATE_PROGRESS_H
#define UPDATE_PROGRESS_H
#include <stdint.h>
#include <stddef.h>

#define UPR_BEGIN    1
#define UPR_DOWNLOAD 2
#define UPR_INSTALL  3
#define UPR_CORE     4
#define UPR_DONE     5
#define UPR_FAILED   6

void update_progress(int stage, uint64_t done, uint64_t total, const char *label);

#ifdef MODULE
#include "module.h"
static inline void upr(int stage, uint64_t done, uint64_t total, const char *label)
{
    void (*f)(int, uint64_t, uint64_t, const char *) =
        (void (*)(int, uint64_t, uint64_t, const char *))(uintptr_t)mod_symbol("update_progress");
    if (f) f(stage, done, total, label);
}
#else
#define upr update_progress
#endif

struct ui_layer;
/* the core's side (update_progress.c, in desktop.ko): for the Software Update
 * window, the taskbar, the window manager and the toasts */
struct upr_view {
    uint32_t gen;               /* bumped on every change */
    int  stage;                 /* UPR_*, 0: no run yet */
    int  permille;              /* the bar, 0..1000; -1: no figure (the core step) */
    int  restart;               /* UPR_DONE: 1 restart to finish */
    char build[48];             /* "Build 111", or "build cd91760ea2" */
    char text[120];             /* "Downloading 12.3 of 48.0 MB · 2.1 MB/s" */
    int  ntitles, nmore;        /* what's in it: up to 3 titles, and nmore more */
    char titles[3][120];
};
void update_progress_view(struct upr_view *v);
/* the release notes as short titles: merges' summaries when there are merges,
 * else every note; cut at ';', without "Merge <branch> (<commit>): " */
int  update_notes_titles(const char *notes, char out[][120], int max, int *nmore);
void update_toast_tick(void);                   /* ui_toast_tick: show, repaint, hide */
int  update_toast_height(void);                 /* 0, or its height: the other toasts go above it */
int  update_toast_click(struct ui_layer *l, int x, int y);   /* wm: 1 if it was this toast's */
int  update_toast_reopen(void);                 /* the tray: 1 if it opened the dismissed toast */
#endif
