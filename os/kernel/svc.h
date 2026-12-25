/* svc.h -- the kernel keeps its ring-3 daemons running
 * (svc.c).  One small supervisor for programs the core needs but does not
 * contain: dv-session (sessrelay.c), dv-power (powerd.c), dv-sound (sound.c);
 * others may move onto it (netd.c, devupd.c have their own today).
 *
 * A daemon is started from the kernel's main loop (never a child of any
 * process), at once or once the desktop is up ("wm: desktop up"), with
 * stdin /dev/null and its output where the definition says (/dev/kmsg: its
 * lines are kernel log lines as they are; /dev/applog: "app <name>: ...").
 * When it ends it starts again after 1 s, doubling to 60 s (back to 1 s
 * after a minute's run).  Three failed ends within 10 minutes start the
 * previous version when the package manager kept one.  A missing program is
 * said once ("<log>: <exe> is missing (package <pkg>): <what is lost>") and
 * looked for again every 30 s.  <off>=0 on the command line keeps it off.
 * A live update: when the program file changes while it runs (a package
 * update), it is ended (SIGTERM, SIGKILL after 3 s) and the new one starts;
 * its kernel side gives it its state again.
 * Markers: "<log>: <name> started (pid N)", "<log>: <name> restarted (pid N,
 * try K)", "<log>: <name> (pid N) ended (status S)", "<log>: <name> updated:
 * restarting it". */
#ifndef SVC_H
#define SVC_H

struct svc;
struct svc_def {
    const char *name;            /* "dv-session" */
    const char *log;             /* the log prefix ("session") */
    const char *exe;             /* "/usr/bin/dv-session" */
    const char *prev;            /* the package's previous version, or 0 */
    const char *arg;             /* argv[1] ("--daemon"), or 0 */
    const char *pkg;             /* "pkg-session" (the missing message) */
    const char *missing;         /* what is lost without it (plain English) */
    const char *off;             /* command line key that turns it off with =0 ("session.daemon"), or 0 */
    const char *out;             /* stdout and stderr: "/dev/kmsg", "/dev/applog" */
    int after_desktop;           /* 1: not before "wm: desktop up" */
};
/* the table and these calls are the core's (deskhook.c), so a daemon may be asked for before
 * svc.c is there; svc.c (in linux.ko) starts and watches what is in it. */
#define SVC_MAX 8
struct svc { struct svc_def d; int used, pid; };
extern struct svc svc_tab[SVC_MAX];
struct svc *svc_add(const struct svc_def *d);   /* 0 when the table is full */
int  svc_pid(struct svc *s);                    /* the running daemon's pid, 0 */
void svc_kill(struct svc *s, const char *why);  /* end it (SIGKILL); it starts again at once */
void svc_init(void);                            /* svc.c: linux.ko's init */

#endif /* SVC_H */
