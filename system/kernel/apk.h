/* The `apk` command, and what Software's Catalog page calls. apk.c. */
#ifndef APK_H
#define APK_H
#include <stdint.h>
#include <stddef.h>

/* registers the `apk` command once (pkg_init at boot, and the updater's
 * next check after a live core patch brought this code in) */
void apk_init(void);
/* a DeviOS package's "apk:NAME" dependency (pkg.c, once the package is in):
 * NAME joins /etc/apk/world and is installed in the background as soon as no
 * update runs; retried at each update check until it is in */
void apk_want(const char *name);

/* ---------------------------------------------------- Software's Catalog page */
struct apk_row {
    char name[64];
    char ver[48];                      /* the catalog's version ("" when only installed) */
    char inst[48];                     /* the installed version, "" when not installed */
    char desc[120];
    uint64_t size, isize;              /* download and installed bytes */
    int repo;                          /* 0 main, 1 community, ... */
    int world;
};
/* the catalog's state in one line: "Alpine v3.25: 28,643 packages, checked 12 min ago" */
void apk_ui_summary(char *out, size_t cap);
/* rows matching q (name or description, any case; "" = the installed ones):
 * installed first, then by name.  Returns the rows written (*total counts
 * all), or -EBUSY while an operation runs. */
int apk_ui_search(const char *q, struct apk_row *rows, int max, int *total);
#define APK_UI_REFRESH 1
#define APK_UI_ADD     2
#define APK_UI_DEL     3
#define APK_UI_UPGRADE 4
/* start an operation in its own task: 0, or -EBUSY while one runs */
int apk_ui_start(int op, const char *name);
/* the running or last operation: 1 running, 0 idle; line = its last line */
int apk_ui_state(char *line, size_t cap);
/* a counter that moves whenever the catalog or the installed set changes */
uint32_t apk_ui_gen(void);

#endif
