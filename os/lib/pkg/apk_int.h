/* apk_int.h -- what apk.c (the catalog, which packages a change needs, the `apk` command) and
 * apk_put.c (fetching, checking, and putting a change in place as a whole) share.  No other file includes it. */
#ifndef APK_INT_H
#define APK_INT_H
#include <stdint.h>
#include <stddef.h>
#include "apk.h"
#include "apk_fmt.h"
#include "klib.h"
#include "vfs.h"

#define A_ROOT     "/var/lib/dvpkg/alpine"
#define A_INST     A_ROOT "/installed"            /* one record a package (apk's own format) */
#define A_STAGE    A_ROOT "/stage"                /* a change that is being unpacked; nothing outside has changed yet */
#define A_JOURNAL  A_ROOT "/journal"              /* a change that is being put in place: it is always finished */
#define A_PENDING  A_ROOT "/pending"              /* a DeviOS package wants something of the world that is not in yet */
#define A_WORLD    "/etc/apk/world"
#define A_CACHE    "/var/cache/dvpkg/alpine"
#define A_NREPO    4

/* an installed package */
struct apk_inst {
    char *text;                                   /* its record, '\n' -> NUL */
    size_t len;
    struct apk_pkg h;
    int keep;                                     /* the change being planned still wants it */
    int nr;                                       /* its own files (R:), without those that are DeviOS's (X:) */
    int again;                                    /* DeviOS no longer has a file this one left out: it comes again */
};

/* the file lines of a record: fn(kind 'F' folder, 'R' file, 'X' left out: DeviOS's, path, "Q1..." or "") */
typedef int (*apk_file_fn)(void *arg, int kind, const char *path, const char *sum);
int  apk_inst_files(const struct apk_inst *x, apk_file_fn fn, void *arg);
int  apk_inst_owns(const char *const *paths, int n, uint8_t *hit);    /* pkg verify --strays: which an installed Alpine package has */

/* one package of a change */
struct apk_chg {
    const struct apk_pkg *p;                      /* what comes; 0: old goes */
    struct apk_inst *old;                         /* what is there now; 0: nothing */
    int oldlibs;                                  /* the old version's libraries stay beside the new ones: a program needs them */
    /* apk_put.c */
    uint64_t data_off;                            /* its data member, in the fetched file */
    char hash[65];                                /* and that member's signed SHA-256 */
    char *repl;                                   /* "replaces" */
};

/* the lines of the command (and the log: a_line is the last one); the sentence for the window (the first one said
 * in a change stays: it knows best what went wrong) */
void apk_say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void apk_words(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#define say   apk_say
#define words apk_words
int  apk_cancelled(void);                         /* the owner pressed Cancel */
void apk_progress(int phase, uint64_t done, uint64_t total, const char *name);

void session_apps_changed(void);                  /* the Start menu: programs came or went (user/software/sw_kapi.c) */

/* apk.c, for apk_put.c */
int  apk_repo_url(int r, int k, char *out, size_t cap);   /* the k-th place to ask for repository r: 0, -ENOENT no more */
int  apk_fetch(const char *url, size_t max, uint8_t **body, size_t *len);   /* into memory */
const char *apk_repo_name(int r);

/* apk_put.c */
int  apk_owns_load(void);                         /* DeviOS's own files, read again: 0, or -errno: nothing may be installed */
void apk_owns_free(void);
int  apk_owned(const char *path);                 /* 1: a file of DeviOS (also through a linked folder) */
int  apk_has_lib(const char *name, size_t n);     /* DeviOS brings this shared library ("libssl.so.3") */
int  apk_cached(const struct apk_pkg *p, uint64_t *part);   /* 1: fetched already; *part: what is there of it */
int  apk_get(struct apk_chg *v, int n);           /* room, fetch, check: nothing is installed yet.  0 or -errno */
/* the change goes in as a whole, or not at all; world: the new /etc/apk/world.  The caller holds the updater's lock. */
int  apk_put(struct apk_chg *v, int n, struct apk_inst *iv, int in, const char *world, size_t wlen);
int  apk_put_pending(void);                       /* 1: a change was cut off */
int  apk_put_recover(void);                       /* finish it, or throw away what never started.  0 or -errno */
/* apk_after.c: lists that have to be made again after a change (settings schemas, kinds of files) */
int  apk_after_note(const char *journal, size_t n);      /* before the change begins */
int  apk_after_base(void);                        /* DeviOS's own files are others now: note what of ours is old */
int  apk_after_pending(void);
void apk_after_run(void);
void apk_chg_free(struct apk_chg *v, int n);

#endif
