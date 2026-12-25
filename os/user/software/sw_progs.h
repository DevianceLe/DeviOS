/* sw_progs.h -- the programs from Alpine's catalog between Software's window, the daemon and the process
 * that does the work (sw_progs.c).  The part that Updates, Settings and the daemon use is in sw_upd.h. */
#ifndef SW_PROGS_H
#define SW_PROGS_H
#include <stdint.h>
#include <stddef.h>
#include "apk.h"

/* ---- the window: never block ---- */
int  sw_progs_ask(int op, const char *name);      /* APK_ADD, APK_DEL, APK_UP: the daemon does it, one after the other; 0 or -errno */
void sw_progs_cancel(const char *name);           /* while it waits or fetches; once files are put in place it is finished */
int  sw_progs_catalog(void);                      /* the catalog, from the server; 0 or -errno */

enum { SP_WAITS = 1, SP_LOOKS, SP_FETCHES, SP_UNPACKS, SP_PUTS, SP_DONE, SP_FAILED };
struct sw_prog_run {
    char name[64];                                /* "": the catalog; "@libs": what only supports the programs */
    int op, state;                                /* APK_*, 0 the catalog; SP_* */
    uint64_t done, total;                         /* SP_FETCHES: bytes; else how far, 0 of 0: not known */
    int64_t when;                                 /* SP_DONE, SP_FAILED: its end */
    char text[240];                               /* SP_FAILED: why, one plain sentence */
};
int  sw_progs_runs(struct sw_prog_run *v, int max);     /* what waits, what runs, and how the last ones ended */
void sw_progs_seen(const char *name);             /* how it ended was read: forget it */
void sw_progs_watch(void);                        /* the page is on the screen: no notices about what one can see there */

/* ---- names ---- */
/* what a program is for: the headings of the page, in this order (sw_names.c) */
enum { SK_PICS, SK_OFFICE, SK_NET, SK_MEDIA, SK_GAMES, SK_LEARN, SK_TOOLS, SK_CODE, SK_TERM, SK_N };
/* what people call a package of the catalog, one plain line on it, and its kind; every pointer may be 0.  Returns its
 * place among its kind (1 is the first), 0: it is not one of the well-known ones */
int  sw_name_known(const char *pkg, const char **human, const char **line, int *kind);
void sw_progs_human(const char *pkg, char *out, size_t cap);    /* always something: "GIMP", "HexChat"; a command or a library as it is typed */

/* ---- the daemon and its worker; apk.c calls them ---- */
void sw_progs_start(void);                        /* the daemon: a small thread that starts the worker when there is work */
/* before the daemon becomes the new dv-software (the kernel replaces no program that has a second thread): that thread ends.  -1: there
 * was none; else the worker that runs, 0: none.  Its number goes along in the environment, so that the new daemon waits for it */
int sw_progs_stop(void);
#define SW_PROGS_ENV "DV_PROGS_WORKER"
int  sw_progs_worker(void);                       /* `dv-software apk --worker`: does what waits, then ends */
void sw_progs_news(void);                         /* after a change: which programs have a newer version, for everybody to read */
#endif
