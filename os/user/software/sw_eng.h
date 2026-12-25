/* sw_eng.h -- what the parts of the updater share among themselves (update.c, pkg.c, sw_hist.c,
 * sw_hold.c, sw_back.c, sw_check.c).  What it offers the window, Settings and the daemon is sw_upd.h.
 *
 * dv-recovery is built from update.c, pkg.c and sw_hist.c too, without the other three: rec_pkg.c has empty
 * stand-ins for what those would do there (REC_IN_SOFTWARE says that it is part of dv-software). */
#ifndef SW_ENG_H
#define SW_ENG_H
#include <stdint.h>
#include <stddef.h>
#include "update_int.h"

#define D_ENG "/var/lib/dvpkg"                 /* every file of the updater's own that is new is below it */

/* ---- update.c: the settings file, one line at a time; every other line stays as it is */
int  upd_conf_get(const char *key, char *out, size_t cap);     /* 1: update.conf has that line */
int  upd_conf_set(const char *key, const char *val);           /* val 0: the line goes */
int  upd_restart_auto(void);                                   /* restart=auto (the default) */
long upd_knob(const char *key, long dflt);                     /* a number from the command line ("update.idle_s") */
int  upd_net_err(int rc);                                      /* 1: rc says that nobody answered */

/* ---- sw_hist.c */
void sw_notes_keep(const char *build, const char *notes);      /* D_ENG/notes/<build>.txt */
void sw_hist_failed(const char *from, int from_n, const char *to, int to_n, const char *err, int by_auto);

/* ---- sw_hold.c */
void sw_away_set(int away);                    /* the look at the server got no answer (1), or it did (0) */
void sw_hold_init(void);                       /* the daemon starts: no countdown runs */
/* once a second, from the daemon between two runs.  wait: a restart waits; offered, idle: ms since it was offered and
 * since the last input; 1: restart now (the notice was there for a minute, nobody came, nothing began) */
int  sw_restart_tick(int wait, uint64_t offered, uint64_t idle, const char *label);

/* ---- sw_back.c: a run that a power cut stopped goes on (the journal), and going back to any build */
int  sw_jr_open(void);                         /* 1: a run stopped halfway; nothing else may be installed before it is finished */
int  sw_jr_run(void);                          /* finish it (or take it back); the caller holds the lock.  0 or -errno */
int  sw_jr_begin(struct uctx *c);              /* every file is here, nothing is changed yet */
int  sw_jr_room(int on);                       /* a few MB kept for the lists while files are written (1), given back for them (0) */
int  sw_jr_step(int step);                     /* 1: files are being written; 2: all are, and the lists, but the updater itself */
void sw_jr_end(void);
void sw_jr_close(int rc);                      /* the run is over: a failed one that has changed files stays open */
void sw_jr_fallback(const char *from, const char *to);       /* the core of `from` did not start: all goes back to `to` */

int  sw_core_in(const char *path);             /* 1: the core that runs now is the one in this kernel file; -1: not known */
int  sw_core_version(void);                    /* the release that made the running core (186 for r186), 0: not known */
#define SLOT_CONFIRMED 1                       /* the kernel file at path is in the slot that every start takes */
#define SLOT_ARMED     2                       /* ... in the one that the next start tries once */
#define SLOT_TRYING    4                       /* ... in the one that this start is trying */
#define SLOT_OTHER     8                       /* another kernel waits for its first start */
int  sw_slot_of(const char *path);
int  sw_slot_failed(const char *build);        /* 0: the kernel says that this build's core did not start, and it did */
int  sw_core_patched(void);                    /* 1: it has live patches in it; only a restart takes them out again */

int  sw_kept_build(char *id, size_t cap);      /* 1: the build previous/ holds, with its signed manifest */
int  sw_kept_manifest(struct uctx *c);         /* 1: that is c->target, and c->m is its manifest: no server needed */
int  sw_kept_has(struct uctx *c, const struct ufile *f);      /* 1: previous/ has this very file */
void sw_kept_seed(struct uctx *c);             /* the files previous/ has go to the downloads, before previous/ is made anew */

int  sw_back_look(struct uctx *c, const char *inst_built);    /* after the target's manifest: c->back, the newest build; or -errno */
void sw_back_done(struct uctx *c);             /* the target is installed: what the automatic mode leaves from now on */
int  sw_stay_leaves(const struct uman *m);     /* 1: the owner chose an older build when this one was there already */
int  sw_went_back(void);                       /* 1: the installed build is one the owner went back to */
void sw_back_plain(const struct uctx *c, int rc, char *out, size_t cap);      /* sw_plain for a run that goes back */
/* packages the owner had added and an older build does not have: they come back with the build that has them */
int  sw_again_has(const char *name);
void sw_again_set(const char *name, int on);
int  sw_builds_print(void);                    /* devios-update --builds */

/* ---- sw_check.c (it has user/recovery/rec_pkg.c and pkg.c in it) */
extern int upd_gentle;                         /* update.c: 1: reading files rests twice as long as it works */
int  sw_check_main(int repair);                /* `dv-software --files 0|1`: the process that does it */
int  sw_check_print(int repair);               /* devios-update --check-files [--repair] */
void sw_check_daemon(int repair);              /* the daemon starts that process */
int  sw_check_busy(void);                      /* ... and 1 while it runs */

/* ---- sw_main.c */
void sw_rerun_over(void);                      /* the run that this daemon was started for is over */

/* ---- update.c */
int  upd_run_to(const char *id, int out);      /* install that build, older or newer */
void upd_history(struct uctx *c, const char *from, int from_n, uint64_t bytes, int automatic);
#endif
