/* recovery.h -- the core's part of the recovery mode (recovery.c;
 * the design is docs/recovery.md, the screen is user/recovery/). */
#ifndef RECOVERY_H
#define RECOVERY_H
void recovery_init(void);                    /* kern.c: after the root, before the driver modules */
int  recovery_wanted(void);                  /* 1: Recovery instead of the desktop (the key, asked for, failed starts) */
int  recovery_safe(void);                    /* 1: this is a safe start */
int  recovery_module_ok(const char *name);   /* 0: this start leaves the module out */
const char *recovery_kept_dir(void);         /* the kept module set to load from first, 0: none (not in Recovery) */
int  recovery_kept_path(const char *path);   /* path is in a kept set (module.c: its own signed manifest trusts it) */
const char *recovery_kept_files(void);       /* that set in any start, "" when there is none */
void recovery_keep_not(const char *name);    /* its copy of this add-on is in use: this start does not renew the set */
const char *recovery_caption(const char *build);   /* the boot screen's line, with the key */
void recovery_stage(const char *stage);      /* how far this start came (for "What went wrong") */
void recovery_worked(void);                  /* the desktop has worked for 10 s: the count goes to 0 */
/* kdisp.c: the program */
void recovery_begin(const char *why);        /* Recovery takes over (why: key, asked, failed, desktop) */
int  recovery_pid(void);
int  recovery_poll(int drawn);               /* REC_P_*; drawn: its first frame is on the screen */
void recovery_again(void);                   /* start the program again (the rescue shell ended) */
int  recovery_asked(void);                   /* the owner asked for it (F8, the menus), nothing failed */
void recovery_shown(void);                   /* its first frame is on the screen */
#define REC_P_RUNS  0
#define REC_P_SHELL 1                        /* it ended for the Terminal */
#define REC_P_FAILED 2                       /* neither the installed nor the kept program works */
#endif
