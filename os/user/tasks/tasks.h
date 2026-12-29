/* tasks.h -- dv-tasks, the Task Manager (package app-tasks, docs/task-manager.md).
 *
 *   tasks.c      the window, its pages, ending programs, main
 *   t_sample.c   a thread that reads /proc once a second into a struct snap
 *   t_link.c     the compositor (dv_tasks_v1: windows, who answers, close), the session manager, the .desktop files
 *   t_progs.c    the Programs page and the table of DeviOS's own parts
 *   t_perf.c     the Performance page and its history
 *   t_start.c    the pages "Starts by itself" and "Services"
 *
 * All tables are static: with no memory left the program still lists and ends programs.  Nothing here changes the
 * kernel: the numbers come from what /proc already has (docs/task-manager.md says which file gives which). */
#ifndef TASKS_H
#define TASKS_H
#include "ui.h"
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "vfs.h"
#include "dvsys.h"

#define MAXP     256                     /* processes (/proc/procs gives no more) */
#define MAXC     64                      /* processors */
#define MAXW     64                      /* windows */
#define MAXM     128                     /* programs with a .desktop file */
#define MAXI     32                      /* programs the session manager runs */
#define MAXD     8                       /* disks */
#define MAXN     6                       /* network interfaces */
#define MAXS     16                      /* services */
#define TICK_MS  1000
#define DASH     "\xE2\x80\x93"
#define DOTS     "\xE2\x80\xA6"

/* ------------------------------------------------------------ t_sample.c */
struct proc {
    int pid, ppid, ring3, threads;
    char state;
    uint64_t start, cpu;                 /* ms: when it started, the processor time of all its threads */
    uint32_t rss, mem;                   /* KB; mem: its share (shared pages divided), rss when that is not known */
    char name[32], cmd[96], exe[96], role[20];
    int cpu_pm;                          /* of the whole computer, 1/1000 */
    int inst;                            /* index in snap.inst, -1 */
};
struct inst { char id[48]; int pid; };
#define MAXF 6
struct disk { char name[16], mount[48]; uint64_t size_kb, used_kb, total_kb; int removable, readonly; };
struct nic { char name[16]; uint64_t rx, tx; uint32_t rx_bps, tx_bps; };
enum { G_NONE, G_RADEON, G_INTEL, G_NVIDIA };
struct gpu {
    int kind;
    char name[64];
    int busy_pm;                         /* -1: not known */
    uint64_t mem_kb, mem_total_kb;       /* 0: not known */
    int temp_c, watts, fps;              /* -1: not known */
};
struct snap {
    int n, ncpu, first;                  /* first: there are no rates yet */
    struct proc p[MAXP];
    struct inst inst[MAXI];
    int ninst, session;                  /* session: dv-session answered */
    struct { char app[48]; int ghost; } swin[MAXW];      /* the session's windows, for a compositor without dv_tasks_v1 */
    int nswin;
    int cpu_pm, cpus[MAXC];
    uint64_t mem_total, mem_free, swap_total, swap_free;      /* KB */
    struct disk disk[MAXD];
    int ndisk;
    struct nic nic[MAXN];
    int nnic;
    uint32_t rx_bps, tx_bps;             /* all interfaces but lo */
    int temp_mc, fan_rpm;                /* -1: no such sensor; fan_rpm: the first fan's */
    char fan_mode[32];
    int nfan;                            /* every fan the sensors add-on shows (hwmon0 fanN), its name (its label, else "Fan N") */
    struct { char name[24]; int rpm; } fan[MAXF];
    struct gpu gpu;
    int have_svc;                        /* /proc/svc is there: services can be stopped and started */
    struct { char name[24]; int pid, starts; char state[12]; } sv[MAXS];
    int nsv;
};
extern struct snap *now;                 /* the newest one; the UI thread's */
void sample_start(void (*applied)(void));
void sample_soon(void);                  /* do not wait for the next tick */
long rd_file(const char *path, char *b, size_t cap);   /* NUL-terminated; -errno */

/* ------------------------------------------------------------ t_link.c */
struct win { uint32_t h; int pid; char app[64], title[64]; uint32_t st; };
#define WS_MIN    1
#define WS_FRONT  2
#define WS_SILENT 4
#define WS_GHOST  8
extern struct win wins[MAXW];
extern int nwins, comp_there;            /* comp_there: the compositor offers dv_tasks_v1 */
void comp_ask(void);                     /* the window list; wins[] follows */
void comp_close(uint32_t h);
void comp_show(uint32_t h);
int  session_cmd(const char *const *av, int n, char *out, size_t cap);   /* its exit status or -errno */
struct man { char id[48], name[64], icon[64], exec[96], wmclass[48], comment[128]; int nodisplay, autostart, ic; };
extern struct man mans[MAXM];
extern int nmans;
int  man_scan(void);                     /* 1: mans[] was made anew */
struct man *man_id(const char *id);      /* its id or its StartupWMClass */
struct man *man_exec(const char *exe);
int  man_icon(struct man *m);

/* ------------------------------------------------------------ t_progs.c */
enum { K_APP, K_BACK, K_SYS, K_N };
/* a part of DeviOS.  refuse: never ended from here; else it ends only after the warning `what`.  daemon: also on the
 * Services page: SV_KEPT the kernel keeps it running (kernel/addons/linux/svc.c), SV_NET the network add-on does
 * (netd.c), SV_JOB a boot job starts it once (/usr/share/devios/boot-jobs.d) */
enum { SV_NO, SV_KEPT, SV_NET, SV_JOB };
/* kids: what it starts belongs to it (else a program it starts is one of its own, as the session manager's are).
 * exe: the program's file name, or its whole path when it starts with '/' */
struct part { const char *exe, *name, *what; int refuse, daemon, kids; };
extern const struct part parts[];
extern const int nparts;
const struct part *part_of(const struct proc *p);
const struct part *part_by_exe(const char *exe);
struct group {
    int root, inst, kind;                /* root: the pid */
    uint64_t start;
    char name[64];
    int icon, nproc, threads, cpu_pm, silent, ghost, stopped;
    uint32_t mem;
    int nwin;
    const struct part *part;
};
extern struct group grp[MAXP];
extern int ngrp, gof[MAXP];              /* gof: process index -> group index */
void progs_build(ui_window *w);
void progs_group(void);                  /* grp[] from now and wins[] */
void progs_layout(int x, int y, int w, int h);
void progs_refresh(void);                /* rows again */
void progs_show(int on);
void progs_search(const char *t);
void progs_sel(int *root, int *pid, uint32_t *win);    /* pid: a single process, win: a window, else 0; root 0: nothing */
void progs_focus(void);
struct group *group_of(int root);
int  win_group(const struct win *w);     /* the index of the group its program is in, -1 */

/* ------------------------------------------------------------ t_perf.c */
void perf_build(ui_window *w);
void perf_layout(int x, int y, int w, int h);
void perf_show(int on);
void perf_focus(void);
void perf_push(void);                    /* the newest snapshot into the history */

/* ------------------------------------------------------------ t_start.c */
void start_build(ui_window *w);
void start_layout(int x, int y, int w, int h);
void start_show(int page);               /* 0 neither, 1 what starts by itself, 2 the services */
void start_refresh(void);
void start_focus(void);
void start_command(int cmd, int value);  /* the buttons and questions of the Services page */

/* ------------------------------------------------------------ tasks.c */
extern ui_window *W;
enum { C_TABS = 1, C_FIND, C_SHOW, C_END, C_KILL, C_ASK_PART, C_ASK_KILL, C_ASK_NOW,
       C_SV_START, C_SV_STOP, C_SV_RESTART, C_SV_ASK, C_CLOSEWIN };              /* C_ASK_*: + 16 * the question's number */
void sel_changed(void);
void end_selected(void);
void show_selected(void);
const char *end_state(int root);         /* "Closing..." or 0 */
void row_menu(ui_widget *cv, int cx, int cy);          /* at canvas-content coordinates */
void fmt_kb(char *b, size_t cap, uint64_t kb);
void fmt_rate(char *b, size_t cap, uint64_t bps);
void fmt_pm(char *b, size_t cap, int pm);
#endif
