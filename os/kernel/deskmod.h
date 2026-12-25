/* deskmod.h -- the desktop's links as the module desktop.ko, and the core's side of it.
 *
 * desktop.ko (desk_mod.c, package mod-desktop) is what the ring-3 desktop talks to and what keeps it
 * running: the starter and watcher of dv-compositor and dv-shell with the hand-over from the boot intro
 * (kdisp.c), the pointer (kcursor.c), /dev/fb, /dev/input, /dev/wm, /dev/shell, /dev/dvsession and
 * dv-session's channel (devfb, devin, devwm, devshell, session_dev, sessrelay), the list of apps and the
 * theme (ui_app, kui), and the update notification's text (update_progress, update_notes).
 *
 * The core keeps deskhook.c: the main loop (desktop_run), and the names other parts call, each handing
 * over to desktop.ko through the table below.  Every round of the loop calls pass().  With no desktop.ko
 * the loop shows the rescue screen (its shell works: `modload desktop` starts the desktop then), a
 * notification goes to the log and the rest answers "there is none" (0 or -ENOSYS).
 *
 * It is a live module (modlive.h): a new version takes over while the desktop runs, with the running
 * one's data; the device files dv-compositor and dv-shell have open stay (vfs.c).  A crash in it ends the
 * call that crashed; it starts again a second later with the same data, and the windows stay.  RAISE
 * state_version (desk_mod.c) when a struct it keeps between calls changes without changing the size of a
 * variable: such a version waits for the next start.
 *
 * DESKMOD_VERSION: raise it when struct desk_ops changes; a module and a core that differ refuse each
 * other.  An update brings the core and its modules together. */
#ifndef DESKMOD_H
#define DESKMOD_H
#include <stdint.h>
#include <stddef.h>
#include "module.h"

#define DESKMOD_VERSION 1

struct ui_window;
struct upr_view;

struct desk_ops {
    uint32_t version, size;
    int  (*pass)(void);                      /* task 0, every round of the loop: > 0 go on at once, else it may sleep */
    /* who has the screen */
    void (*present_enable)(int on);
    void (*after_present)(int x, int y, int w, int h);
    int  (*in_recovery)(void);
    void (*rescue_done)(void);
    void (*restart)(void);
    int  (*comp_up)(void);
    int  (*wl_clients)(void);
    int  (*wl_stats)(char *b, int cap);
    struct ui_window *(*window)(int i);
    /* apps and notifications */
    void (*notify)(const char *title, const char *body, int icon);
    void (*badge)(int badge);
    int  (*launch)(const char *id, const char *arg);
    int  (*open_path)(const char *path);
    int  (*set_hidden)(const char *id, int hidden);
    int  (*app_name)(int pid, char *b, int cap);
    void (*progress)(int stage, uint64_t done, uint64_t total, const char *label);
    void (*progress_view)(struct upr_view *v);
    /* the session (session.h) */
    int  (*sess_launch)(const char *id, const char *arg);
    int  (*sess_restart)(const char *id, const char *from, const char *to);
    int  (*sess_close)(const char *id, char *why, int cap);
    void (*sess_apps_changed)(void);
    int  (*sess_prepare_all)(int reason);
    int  (*sess_pending)(void);
    int  (*sess_record)(char *b, size_t cap);
    int  (*sess_restore)(const char *b, size_t len);
    void (*sess_end_all)(void);
};

/* desktop.ko's init: ops (a const object of the module) from now on; 0 or -EPROTO */
int  desk_ops_register(struct module *self, const struct desk_ops *ops);

/* the screen, shared by the loop, the intro's full-screen views and desktop.ko */
extern int desk_live;                        /* the boot intro is over: someone presents */
extern int desk_gate;                        /* 0: a full-screen view of intro.c has the screen (wm_present_enable) */
extern int desk_stand_in;                    /* the rescue screen is there for want of a desktop: desktop.ko takes it away */
void desk_rescue_live(void);                 /* the rescue screen, already shown, takes over from the intro */

/* linux.ko's and others' calls (deskhook.c) */
int  desk_app_name(int pid, char *b, int cap);       /* the app a process belongs to: 1, or 0 */
int  desk_open_path(const char *path);               /* a file or folder in its app */
#endif /* DESKMOD_H */
