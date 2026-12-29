/* sw.h -- dv-software, the updater and the Software app in ring 3.
 * The kernel-API names update.c, pkg.c and apk.c call are in sw_kapi.c; the
 * ones that need the kernel go through /dev/dvupdate (kernel/devupd.h). */
#ifndef SW_H
#define SW_H
#include <stdint.h>
#include <stddef.h>
#include "devupd.h"

/* what this process is */
#define SW_CLI    0       /* devios-update, pkg, apk */
#define SW_DAEMON 1       /* dv-software --daemon: started by the kernel */
#define SW_GUI    2       /* the Software window (app id `update`) */
extern int sw_mode;

/* one request to the kernel: rc (< 0 -errno), the answer's payload in *out
 * (malloc'd, NUL-terminated, the caller frees it) when out is given */
long sw_req(uint32_t op, const void *p, size_t n, void **out, size_t *on);
long sw_req2(uint32_t op, const void *a, size_t an, const void *b, size_t bn, void **out, size_t *on);
int  sw_there(void);          /* 0: this start has no /dev/dvupdate (update.ko did not load) */
int  sw_lock(void);           /* the kernel's updater lock: 0, -EBUSY */
void sw_unlock(void);
void sw_log_line(const char *s);

/* the status the kernel keeps for every process (update.c's st) */
struct upd_status;
int  sw_status_get(struct upd_status *out);     /* 0, 1: nobody set it yet */
void sw_status_set(const struct upd_status *s);
int  sw_daemon_request(const char *line);       /* 0, -ESRCH: no daemon */
int  sw_info(struct dvupd_info *in);           /* 0 and the kernel's facts */
uint64_t sw_idle_ms(void);                     /* since the last key or mouse input */

/* the CLI programs update.c, pkg.c, apk.c register (proc_register) */
struct proc_prog;
const struct proc_prog *sw_prog(const char *name);

/* update.c (UPD_RING3) */
int  upd_ring3_daemon(int argc, char **argv);   /* the daemon's main */
void upd_pull(void);                            /* st from the kernel's copy */
void upd_ring3_init(void);                      /* state_init, pkg_init, apk_init, the commands */
void sw_rerun(int op, const char *to, const char *url, int automatic);   /* the updater went first: exec the new one */
void sw_daemon_idle(void);                      /* the daemon between runs: exec a new dv-software */
void sw_flush_deferred(void);                   /* Software's own restart, after its run */
void sw_set_err_fd(int fd);

/* the desktop calls that go to the kernel */
void sw_notify(const char *title, const char *body, int icon);
int  sw_app_hidden(const char *id, int hidden);
void sw_offer(void);

/* sw_hist.c: plain English, the history, the offer, what waits, cancel */
void sw_plain(int rc, const char *why, char *out, size_t cap);    /* "headline\nsentence" */
void sw_plain_split(const char *err, char *head, size_t hc, char *text, size_t tc);
void sw_clean(char *s, size_t cap);                               /* no "Unknown error N" */
void sw_human(const char *summary, const char *name, char *out, size_t cap);   /* "Firefox" */
const char *sw_human_rest(const char *summary);                                /* "the web browser (...)" */

#define SWH_KEEP 40
struct sw_hist {                /* /var/lib/dvpkg/history.txt, one line each */
    int64_t when;               /* UNIX time */
    char kind;                  /* 'u' an update, 'b' went back */
    char from[32], to[32];      /* build ids */
    int  from_n, to_n;          /* their numbers (Build N), 0: none */
    int  restart;               /* 0 none, 1 needed, 2 needed but it finished without one */
    int  by_auto;               /* 1 automatic, 0 the owner */
    uint64_t bytes;             /* downloaded */
    char parts[400];            /* what changed: human names, '\x1f' between */
    char notes[900];            /* the build's notes as titles, '\x1f' between */
};
int  sw_hist_load(struct sw_hist *v, int max);                    /* newest first */
int  sw_hist_add(const struct sw_hist *h);                        /* 1: it is new */
void sw_hist_set_restart(const char *to, int restart);
int  sw_back_target(const char *installed, char *to, size_t cap, int *restart);   /* 1: Go back can reach to */

#define SWO_MAX 64
struct sw_offer_part { char act; char name[48], human[64], summary[96]; uint64_t bytes; };
struct sw_offer {               /* /var/lib/dvpkg/offer.txt: the update on offer */
    char build[32];
    int  restart;               /* 0 none, 1 the core changes (restart), 2 the compositor changes (maybe) */
    uint64_t bytes;
    int  live;                  /* 1: the core changes while the computer runs */
    char why[96];               /* restart 1: why the core cannot change while it runs, in words ("") */
    int  n;
    struct sw_offer_part p[SWO_MAX];
};
int  sw_offer_load(struct sw_offer *o);
void sw_offer_write(const char *text);
void sw_offer_drop(void);

struct sw_wait {                /* /var/lib/dvpkg/waiting.txt: why an installed update is not finished */
    char kind;                  /* 'c' a new core, 'a' an app (the compositor) under open programs, 'm' a driver in use,
                                   'x' a boot driver of the core's image, same core (id "xfs") */
    char id[48], from[24], to[24], pkg[48], what[96];
};
int  sw_wait_load(char *build, size_t bcap, struct sw_wait *v, int max);
void sw_wait_write(const char *build, const struct sw_wait *v, int n);

/* /var/lib/dvpkg/now.txt: what runs when it is not an update to a newer build (pkg.c, pkg_now_write) */
int  sw_now_load(char *what, size_t cap, char *parts, size_t pcap);   /* "+Firefox and what it needs"; "name\tbytes" lines; 1: there is one */

int  sw_cancelled(const char *build);          /* 1: its download was cancelled: automatic mode leaves it, after a restart too */
void sw_cancelled_set(const char *build);      /* 0: none */
void sw_cancel_ask(void);
void sw_cancel_clear(void);
int  sw_cancel_asked(void);

struct sw_openapp { char id[32], name[48]; int windows; };
int  sw_open_apps(struct sw_openapp *v, int max);
int  sw_unsaved(char *who, size_t cap);                 /* 1: a window has something that is not saved; its program */
int  sw_app_launch(const char *id);
int  sw_app_quit(const char *id);
int  sw_app_unsaved(const char *id);           /* auto-update: 1: that program has work that is not saved (its toolkit, or a title;
                                                * Terminal: a command runs in one of its windows) */
int  sw_term_cmd_runs(void);                   /* term-hold: 1: a command, not the shell, is in the foreground of a Terminal window */
int  sw_app_running(const char *id);           /* auto-update: 1: a process of it runs */
/* auto-update (sw_hold.c): an updated program restarts at once, unless it has unsaved work: then right after that is saved */
int  sw_apps_now(void);                        /* 1: "Restart apps right away after an update" (update.conf apps=now, the default) */
int  sw_apps_restart(const char *id, const char *from, const char *to);  /* 0 restarted (or not running), 1 waits for unsaved work, < 0 the session's answer */
void sw_apps_run_begin(void);                  /* a run of the installer: the counts start at 0 */
void sw_apps_run_end(void);                    /* "update: restarted N programs (M waited for unsaved work)" */
void sw_apps_tick(void);                       /* the daemon, each second: the ones that waited, once they are saved */

#endif /* SW_H */
