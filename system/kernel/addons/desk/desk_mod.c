/* desk_mod.c -- THE MODULE desktop (desktop.ko, package mod-desktop): what the ring-3 desktop
 * talks to, out of the core.  deskmod.h has the design; one translation unit:
 *   ui_app.c, kui.c     the list of apps, the theme, notifications
 *   kcursor.c           the pointer
 *   devfb.c, devin.c    /dev/fb (dv-compositor's screen) and /dev/input
 *   devwm.c             /dev/wm: dv-compositor
 *   devshell.c          /dev/shell: dv-shell
 *   session_dev.c       /dev/dvsession: the apps' side of the session
 *   sessrelay.c         /dev/dvsessctl: dv-session, the session manager
 *   update_progress.c, update_notes.c   the text of the update notification
 *   kdisp.c             the desktop's start, its first frame, its restarts; the main loop's part
 *
 * MOD_F_LIVE: a new version takes over while the desktop runs, with the running one's data.  RAISE
 * state_version when a struct kept between calls (struct shc, wmc, dvc, dcl, sess_client, ui_app_rec,
 * mrec ...) changes without changing the size of a variable.  So that a new version finds every variable
 * by its name: variables are at file level, each name once in all these files, none inside a function. */
#include "module.h"
#include "modlive.h"
#include "klib.h"
#include "debug.h"
#include "task.h"
#include "vfs.h"
#include "input.h"

#define DESK_KO 1                       /* update_progress.h: the core's side of it is in this module */
#include "deskmod.h"

#ifndef DESKKO_VERSION
#define DESKKO_VERSION "1.0"            /* test builds: -DDESKKO_VERSION='"1.1"' */
#endif

static struct module *desk_self;

/* what the files below register belongs to this instance: module.c drops it with the instance, the next
 * one registers its own (device files: vfs.c keeps them, open files included, for the next instance) */
static void desk_poller(const char *name, int (*fn)(void *), void *arg)
{
    int r = mod_poller_add(desk_self, fn, arg);
    if (r) klog(KLOG_ERR, "desktop: poller %s has no room and never runs (%d)", name, r);
}
static void desk_node(const char *path, uint32_t mode, uint32_t rdev, const struct vfs_node_ops *ops, void *ctx)
{
    int r = vfs_synth_node_mod(path, mode, rdev, ops, ctx, desk_self);
    if (r) klog(KLOG_ERR, "desktop: no %s: %s", path, kstrerror(r));
}
#define kloop_add(name, fn, arg) desk_poller((name), (fn), (arg))
#define vfs_synth_node(path, mode, rdev, ops, ctx) desk_node((path), (mode), (rdev), (ops), (ctx))
#define input_add_filter(fn, arg) input_add_filter_mod((fn), (arg), desk_self)

#include "ui_app.c"
#include "kui.c"
#include "kcursor.c"
#include "devfb.c"
#include "devin.c"
#include "devwm.c"
#include "devshell.c"
#include "session_dev.c"
#include "sessrelay.c"
#include "update_progress.c"
#include "update_notes.c"
#include "kdisp.c"

static const struct desk_ops desk_ko_ops = {
    .version = DESKMOD_VERSION, .size = sizeof(struct desk_ops),
    .pass = kdisp_pass,
    .present_enable = wm_present_enable, .after_present = kcursor_after_present,
    .in_recovery = kdisp_in_recovery, .rescue_done = kdisp_rescue_done, .restart = kdisp_desktop_restart,
    .comp_up = devwm_live, .wl_clients = devwm_wl_clients, .wl_stats = wl_stats_text, .window = wm_win_by_index,
    .notify = ui_notify, .badge = taskbar_set_update_badge, .launch = ui_app_launch, .open_path = apps_open_path,
    .set_hidden = ui_app_set_hidden, .app_name = session_app_name,
    .progress = update_progress, .progress_view = update_progress_view,
    .sess_launch = session_launch, .sess_restart = session_app_restart, .sess_close = session_app_close,
    .sess_apps_changed = session_apps_changed, .sess_prepare_all = session_prepare_all,
    .sess_pending = session_pending, .sess_record = session_record, .sess_restore = session_restore_record,
    .sess_end_all = session_end_all,
};

static int desk_init(struct module *self)
{
    int crashed = mod_live_reason(self) == 2;
    desk_self = self;
    int rc = desk_ops_register(self, &desk_ko_ops);
    if (rc) return rc;
    if (crashed && (seq & 1)) seq++;         /* update_progress.c: the crashed call was writing */
    session_init(crashed);
    return 0;
}

/* a reload: the next version takes over; an unload is refused while the desktop runs (deskhook.c) */
static void desk_exit(struct module *self, int handover) { (void)self; (void)handover; }

MOD_INFO_BEGIN("desktop", DESKKO_VERSION, "The desktop's links: screen, pointer, windows, apps, session")
    .flags = MOD_F_LIVE,
    .state_version = 1,
    .init = desk_init,
    .exit = desk_exit,
MOD_INFO_END
