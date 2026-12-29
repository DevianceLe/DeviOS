/* apk.h -- Alpine's packages as DeviOS's catalog of programs (docs/packages-alpine.md; apk.c, apk_put.c).
 * The `apk` command, and what the daemon's queue (user/software/sw_progs.c) and Software's Programs page call. */
#ifndef APK_H
#define APK_H
#include <stdint.h>
#include <stddef.h>

struct apk_pkg;                                   /* apk_fmt.h: a record of the catalog, or of what is installed */

/* registers the `apk` command; in the daemon also starts what looks after the programs (sw_progs.c) */
void apk_init(void);
/* a DeviOS package's "apk:NAME" dependency (pkg.c, once the package is in): NAME joins /etc/apk/world, and the daemon
 * installs it as soon as it can; tried again until it is in */
void apk_want(const char *name);
int  apk_wanted(void);                            /* 1: such a NAME is not in yet (APK_FIX brings it) */
/* how many of the owner's programs use libraries that DeviOS's part NAME brings ("alpine-base"): it must not go before
 * they do.  who: the names of the first ones.  Reads files, no network */
int  apk_needs_part(const char *part, char *who, size_t cap);

/* ---- one operation: everything it needs is fetched and checked first, then it goes in as a whole ---- */
enum { APK_ADD = 1, APK_DEL, APK_UP, APK_FIX };   /* UP without a name: every package.  FIX: what world lists is missing */
int  apk_op(int op, const char *name);            /* BLOCKS.  0, or -errno; the caller holds apk_enter() */
/* after a failure: one plain sentence for the window (the log and the command have the details) */
void apk_op_words(char *out, size_t cap);
/* one process at a time changes the programs: 0, or -EBUSY.  A process that died leaves nothing behind */
int  apk_enter(void);
void apk_leave(void);
/* a change that was cut off (power, a crash) is finished, or thrown away when it had not begun to install */
int  apk_recover(void);                           /* 0: nothing is open now, or -errno */
int  apk_unfinished(void);                        /* 1: apk_recover has something to do.  Cheap */
/* DeviOS's own files have changed (an update, going back, a part that went) since the programs were last made to go with
 * them.  apk_rebase: the lists that hide DeviOS's are made again, and what a program used of DeviOS and is gone comes
 * from the catalog; miss: how much the catalog does not have (newer versions may need something else).  -EFBIG: that
 * would be a lot, nothing was fetched; another error: try again later.  The caller holds apk_enter() */
int  apk_base_new(void);                          /* 1: apk_rebase has something to look at.  Cheap */
int  apk_rebase(int *miss);

/* how far it is; called from the operation itself */
enum { APK_PH_LOOK, APK_PH_FETCH, APK_PH_UNPACK, APK_PH_PUT };
extern void (*apk_on_progress)(int phase, uint64_t done, uint64_t total, const char *name);
extern int  (*apk_on_cancel)(void);               /* 1: stop.  Not asked any more once files are put in place */
extern int  apk_polite;                           /* 1: a download gives way to what other programs fetch */
uint64_t apk_net_rx(void);                        /* bytes this computer received since it started */

/* ---- the catalog ---- */
int     apk_cat_fetch(void);                      /* BLOCKS.  The server's newest, verified; what fails keeps its old copy */
int64_t apk_cat_when(void);                       /* when it was last the server's newest, 0: there is none here */
uint32_t apk_cat_gen(void);                       /* moves when it or the installed set changed, by any process.  Cheap */

/* ---- what the page and the daily look want to know; from a task, not from an event handler ---- */
/* every package once: the catalog's newest record of each name, then what is installed and not in the catalog.
 * inst: the installed version, "" none; asked: the owner asked for it.  fn returns nonzero to stop */
int  apk_each(int (*fn)(void *arg, const struct apk_pkg *p, const char *inst, int asked), void *arg);

struct apk_plan {
    int rc;                                       /* 0: it can be done */
    char why[200];                                /* else one plain sentence */
    int nadd, nup, ndel;                          /* packages, the program itself too */
    uint64_t fetch, disk, freed;                  /* bytes still to download; more on the disk, or less */
    char with[400];                               /* what comes (or goes) besides it: "gegl, babl, libheif" */
    int nwith;
    char stays[64];                               /* DEL: it stays, because this program needs it */
};
int  apk_plan(int op, const char *name, struct apk_plan *p);      /* what an operation would do; no network */

/* what each of these programs would fetch with all it needs, so that a list can show it: a quick look, without asking
 * what else changes (apk_plan does).  fetch, disk: 0 for one that can't be told.  Returns 0 or -errno */
int  apk_sizes(const char *const *names, int n, uint64_t *fetch, uint64_t *disk);

struct apk_new { char name[64], from[48], to[48]; uint64_t bytes; };
/* the owner's programs with a newer version, the bytes with all they need; all: everything that is newer; libs: how
 * many packages besides the programs.  Returns how many programs there are (max of them in v), or -errno */
int  apk_news(struct apk_new *v, int max, uint64_t *all, int *libs);
/* 1: a program of that package runs now */
int  apk_runs(const char *name);
/* the installed files of a package that end in suffix ("/share/applications/" ... ".desktop"): the first one */
int  apk_file_of(const char *name, const char *dir, const char *suffix, char *out, size_t cap);
/* is a package of the catalog something that DeviOS has?  human: what it is called there ("Firefox"), or the command */
enum {
    APK_TWIN_HERE = 1,    /* the very same program (same files) is a part of DeviOS and installed: adding it brings nothing */
    APK_TWIN_CMD,         /* DeviOS has a command of that name, which stays */
    APK_TWIN_COPY,        /* another copy of a program of DeviOS's that is installed (firefox-esr) */
    APK_TWIN_OFFER,       /* the very same program is a part of DeviOS that is not installed: that one is updated with DeviOS */
};
int  apk_twin(const struct apk_pkg *p, char *human, size_t cap);
const char *apk_twin_part(const char *name);                    /* "firefox": DeviOS's part with that program ("app-firefox"), or 0 */
const char *apk_twin_name(const char *part, int k);             /* and back: the k-th name of DeviOS's part in the catalog, or 0 */
#endif
