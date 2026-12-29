/* rec.h -- dv-recovery, the Recovery screen and its repairs
 * (docs/recovery.md).  rec_pkg.c: what is installed, going back,
 * check and repair, the kept set; rec_ops.c: settings, the crash report, the
 * start flag; rec_ui.c: the screen; rec_main.c: the start and the commands. */
#ifndef REC_H
#define REC_H
#include <stdint.h>
#include <stddef.h>

#define REC_DIR "/var/lib/devios/recovery"

/* how a long step reports: pct 0..100, or -1 for no number; text: what it does now */
typedef void (*rec_prog)(int pct, const char *text);

struct rec_back {
    int  can;                 /* 1: there is a version to go to */
    int  forward;             /* 1: it is the newer one a "go back" left */
    char id[32];
    int  number;              /* DeviOS Build N, 0: not known */
    char built[24];
    int  point;               /* Build N.point (the same kernel as N), 0: none */
};
#define REC_BROKEN_MAX 200
struct rec_check {
    char build[32];
    int  number, files;       /* files looked at */
    int  nbroken, nshown;
    char broken[REC_BROKEN_MAX][112];
    int  settings;            /* settings files the owner changed: left alone */
    int  own;                 /* the owner's own builds (apps/keeper/own.h), kept or on trial: left alone */
    int  db;                  /* parts of the package list that are damaged */
    int  list_from;           /* 0 the installed list, else it was damaged: 1 the package copy, 2 the kept one, 3 the feed */
    char why[200];
};

/* rec_pkg.c */
void rec_installed(char *id, size_t cap, int *number);
int  rec_installed_point(void);                                      /* the release file's point=, 0: none */
void rec_back_info(struct rec_back *b);
int  rec_go_back(rec_prog p, char *why, size_t cap);
int  rec_check_run(struct rec_check *r, rec_prog p);                 /* 0, or -errno (r->why) */
int  rec_repair_run(struct rec_check *r, rec_prog p, int *fixed);    /* after a check: 0 all good now */
int  rec_own(char *names, size_t cap);                               /* 1: there are own changes of the owner's; their names, a line each */
int  rec_keep(int wait);                                             /* the kept set, after a good start */

/* rec_undo.c: "Undo all DeviBuilder changes to DeviOS" (undo-all; the words: apps/keeper/own.h) */
#include "own.h"
#define REC_UNDO_PARTS 200
struct rec_undo {
    int  nparts;
    struct { char path[160]; int kind; } part[REC_UNDO_PARTS];   /* programs and add-ons that go back */
    int  core;                /* the kernel's core is DeviBuilder's (runs, or waits for the next start): a restart */
    int  window;              /* DeviBuilder's own window is a changed one */
    int  damaged;             /* the record is damaged: DeviOS's signed list decides */
    int  changes;             /* changes by name that are in */
    int  model;               /* a part in MODEL (rec_undo.c) is among the parts: it ends the running model */
    char model_names[200];
    int  restart;             /* a restart is needed for some of it */
    int  conf_bad;            /* the settings' baseline cannot be read */
    struct own_conf conf;     /* the settings files that go back */
};
int  rec_undo_look(struct rec_undo *u);                              /* how many things go back; 0 nothing; -errno */
void rec_undo_words(const struct rec_undo *u, char *out, size_t cap);   /* the plain list for the question */
int  rec_undo_run(int end_model, rec_prog p, char *why, size_t cap); /* 0 done, 1 done and a restart is needed, 2 nothing to undo; -EBUSY: the model needs its own yes */
int  rec_undone(char *when, size_t cap);                             /* 1: the copy of an undo is there (dv-builder --undo-back) */

/* rec_ops.c */
#define REC_SET_LOOK    0
#define REC_SET_SESSION 1
#define REC_SET_NET     2
int  rec_reset(int what, char *why, size_t cap);                     /* 1: there was nothing to reset */
void rec_cards(void);                                                /* network cards that the kernel's list for Recovery does not know yet */
int  rec_want(const char *mode);                                     /* the next start: "recovery" or "safe" */
void rec_what_wrong(char *out, size_t cap);                          /* plain words, lines */
char *rec_log(size_t *n);                                            /* the log: the crash report's, then this start's */
int  rec_proc(const char *key, char *out, size_t cap);               /* a word of /proc/recovery */

/* rec_drive.c: the drive itself (ext4: e2fsck) */
#define REC_DRIVE_LINES 40
struct rec_drive {
    char dev[32];
    int  found;               /* a check: there is damage */
    int  mended, restart;     /* a repair changed something; the drive takes no writing until the restart */
    int  quiet;               /* what it says may name files: not into the log */
    int  nsaid;               /* what e2fsck said, the count of files last */
    char said[REC_DRIVE_LINES][160], why[200];
};
int  rec_drive_on(char *dev, size_t dcap, char *fs, size_t fcap);    /* 1: the root is a drive that can be checked; what it is in any case */
int  rec_drive_run(struct rec_drive *r, int repair, rec_prog p);     /* 0, or -errno (r->why) */
#define REC_TOOLS "/tmp/.drive-check/"                               /* the programs for the drive, in memory */
int  rec_drive_copy(void);                                           /* e2fsck into REC_TOOLS */
int  rec_copy_prog(const char *from, const char *to);
int  rec_fsck(struct rec_drive *r, int repair, rec_prog p);          /* e2fsck itself on r->dev: its exit status */
int  rec_run(const char *const *av, void (*line)(void *a, char *l), void *a);
int  rec_root(char *dev, size_t dcap, char *fs, size_t fcap, int *ro);   /* what "/" is: 1: a drive */
int  rec_ctl(const char *s);                                         /* a word to /proc/devctl */

/* rec_move.c: this drive from XFS to ext4 (docs/ext4-root.md, section 5) */
int  rec_move_ask(char *why, size_t cap);                            /* dv-recovery next ext4: 0, or -errno and why */
const char *rec_move_files(void);                                    /* files that have to move first, "  NAME" lines */
void rec_move_forget(void);                                          /* the next start does not do it */
int  rec_move_wanted(const char *came);                              /* 1: this start does it; the request is gone then.  2: a run that broke off is brought to an end */
int  rec_move_run(int broken, rec_prog p);                           /* 0: ext4 now, or -1: XFS as before (rec_move_why); then restart */
const char *rec_move_why(void);
int  rec_move_text(char *out, size_t cap);                           /* the page's text; the number of the step */
int  rec_move_left(void);                                            /* not 0: the drive could not be made XFS again, or is not to be written */
void rec_move_told(void);                                            /* after a start: how it went, into the log and REC_DIR/move-ext4.txt */

/* rec_keeplog.c */
void rec_keep_log(const char *why);                                 /* this session's log into REC_DIR/log.txt, by a process of its own */

/* rec_ui.c */
int  rec_screen(const char *why);                                    /* the exit status */
#endif
