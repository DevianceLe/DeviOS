/* sw_upd.h -- what the updater offers its window, Settings and the daemon.
 *
 * struct upd_status (kernel/update.h) and the DVU_ numbers (kernel/devupd.h) stay as they are, size and meaning: the
 * kernel keeps that struct, and an older dv-software may read it after "Go back".  Everything new is in the files
 * below /var/lib/dvpkg, one value a line; an older dv-software ignores them, a newer one must do without them.
 *
 * Every function may be called from any mode of dv-software (window, daemon, command) and never blocks, unless it says
 * so.  Owner of the code: sw_hold.c, sw_check.c, sw_back.c, update.c, pkg.c: the engine; sw_progs.c, apk.c: programs. */
#ifndef SW_UPD_H
#define SW_UPD_H
#include <stdint.h>
#include <stddef.h>

/* ---- the engine ---- */

/* 1: something runs now that a restart by itself would cut off: a download, a copy, sound that plays, a command in a
 * Terminal, a program that keeps the processors busy, a full screen.  why: one plain sentence ("Music is playing.") */
int  sw_hold(char *why, size_t cap);
/* the restart by itself: 0 none is near, else the seconds until it (the notice is on the screen; input calls it off) */
int  sw_restart_in(void);
int  sw_restart_auto(void);                    /* 1: it restarts by itself when nobody uses the computer; 0: only when told */
void sw_restart_notice(const char *build);    /* restart-hold: "Restart to finish the update", once a build; never the window */

/* 1: the core that runs is new and in its first minute (pkg.c): the next release waits until it has shown that it works */
int  upd_core_trial(void);

/* 1: the last look at the update server got no answer.  The state (upd_status) stays what it was before that look.
 * tried: when it last tried (UNIX time) */
int  sw_away(int64_t *tried);

/* automatic updates wait until then (update.conf, "pause=<UNIX time>"); "Update now" works all the same */
int64_t sw_pause_get(void);                    /* 0: no pause */
int  sw_pause_set(int64_t until);              /* 0: go on now; 0 or -errno */

/* the builds this computer can go back to, newest first */
struct sw_build {
    char id[32];
    int  number;                               /* Build N, 0: none known */
    int64_t when;                              /* when it was installed here, 0: never */
    int  restart;                              /* 1: going there needs a restart */
    int  kept;                                 /* 1: this computer still has it (nothing to download) */
    uint64_t bytes;                            /* to download, 0: not known */
    int  point;                                /* Build N.point (the same kernel as N), 0: none */
};
int  sw_builds(struct sw_build *v, int max);   /* BLOCKS (asks the feed what it still has): from a task only */
int  sw_build_go(const char *id);              /* the daemon does it; progress as with every update; 0 or -errno */

/* DeviOS's own files against the signed list of the installed build */
struct sw_check {
    int running, pct;
    int files, broken, mended;                 /* of the last run */
    int64_t when;                              /* its end, 0: never */
    int ok;                                    /* 1: everything is as it should be now */
    char text[240];                            /* one or two plain sentences on how it ended */
};
int  sw_check_start(int repair);               /* in the background; 0 or -errno (-EBUSY: an update runs) */
void sw_check_get(struct sw_check *c);

/* ---- programs from the Catalog ---- */
struct sw_prog_new {
    char name[64], human[64];                  /* "gimp", "GIMP" */
    char from[40], to[40];                     /* its own versions, "3.0.4" (no -r0) */
    uint64_t bytes;                            /* to download with what it needs */
};
/* what the owner added and what has a newer version, as of the last look; libs: how many libraries are newer besides */
int  sw_progs_new(struct sw_prog_new *v, int max, uint64_t *bytes, int *libs);
int64_t sw_progs_checked(void);                /* the last look, 0: never */
int  sw_progs_update(const char *name);        /* one, or all of them with 0; the daemon does it; 0 or -errno */
int  sw_progs_auto(void);                      /* 1: they are installed by themselves; 0 (the default): only told */
int  sw_progs_auto_set(int on);
/* the daemon calls it between runs: at most once a day, only when the owner added programs and automatic updates are on
 * and not paused; it says so with one notice when something new came */
void sw_progs_daily(void);
#endif
