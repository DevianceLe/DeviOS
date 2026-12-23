/* pkg.h -- packages (modular contract v1.1, sections 4 and 5).
 *
 *           one-level rollback, install and remove, the `pkg` command;
 *           kernel/update.c fetches and checks the signed feed;
 *           kernel/update_app.c is the Software app).
 * Hooks:    update.c's update_init() calls pkg_init().
 *
 * Everything that touches the feed or the disk blocks: call it from a task
 * (a command's process, the Software app's worker task), never from an
 * event handler.  One operation runs at a time with the updater's own
 * (-EBUSY otherwise). */
#ifndef PKG_H
#define PKG_H
#include <stdint.h>
#include <stddef.h>

/* one package as the Software app shows it */
struct pkg_info {
    char name[48];
    char version[16];        /* in the applied release ("" if it is not there) */
    char inst_version[16];   /* installed ("" = not installed) */
    char kind[12];           /* core core-patch module app program lib data meta */
    char section[16];        /* Apps Drivers Commands Data System */
    char summary[96];
    char app_id[32];         /* kind app */
    int  installed, required, dflt;
    int  removed;
    int  bad;                /* its version failed: updates skip it */
    int  nfiles;
    uint64_t bytes;
    int  number;             /* the DeviOS Build that made version (the feed says), 0: not known */
    int  inst_number;        /* the same for inst_version */
};
/* every package of the applied release, then installed ones it lacks;
 * *out is kmalloc'd (kmfree); the count, or -errno */
int  pkg_list_all(struct pkg_info **out);
/* the same from memory (kept current after every change): for event handlers */
int  pkg_list_snapshot(struct pkg_info **out);

int  pkg_installed(const char *name, char *ver, size_t cap);   /* 1 installed (ver = its version), 0 not */
int  pkg_app_hidden(const char *app_id);    /* 1: its package was removed */
int  pkg_core_pending(char *rel, size_t cap);   /* 1: a new core waits for a restart */

/* operations (blocking; 0 or -errno; log "pkg: ..."); out_fd >= 0: lines there */
int  pkg_install(const char *const *names, int n, int out_fd);
int  pkg_remove(const char *const *names, int n, int out_fd);
/* from/to get the versions ("r3", "r2"; "none") */
int  pkg_rollback(const char *name, char *from_ver, char *to_ver, size_t cap);

/* the same in a worker task (the Software app's buttons) */
#define PKG_OP_INSTALL  1
#define PKG_OP_REMOVE   2
#define PKG_OP_ROLLBACK 3
void pkg_spawn(int op, const char *name);
int  pkg_busy(void);
uint32_t pkg_gen(void);      /* bumped whenever the package database changed */
const char *pkg_last_error(void);

void pkg_init(void);         /* update_init(): the command, hidden apps, "core: running" */

#endif /* PKG_H */
