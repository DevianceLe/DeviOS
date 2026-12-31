/* act_int.h -- between the files of apps/actions (actions.h). */
#ifndef ACT_INT_H
#define ACT_INT_H
#include "actions.h"
#include "debug.h"
#include "clock.h"
#include "vfs.h"
#include "tls.h"

#define ACT_PATH 1024
#ifndef DV_CC
#define DV_CC "/usr/bin/cc"                             /* DeviOS's own compiler (package devtools; musl-dev for the C library): try_program */
#endif
#ifndef DV_LIBC
#define DV_LIBC "/usr/lib/libc.a"                       /* musl-dev's */
#endif
enum { K_PROG = 1, K_WRITE, K_DELETE, K_BACK, K_CLEAN, K_PUT, K_START, K_TRY, K_JOB };    /* K_START: K_PROG, then what became of the program;
                                                     K_TRY: data (C) compiled and run behind the fence in dir; K_JOB: a boot job (path) ended and started again */

struct was { int there; uint32_t mode; uint64_t ino, size; int64_t mtime, ctime; };    /* a file when the card was made */
struct script { char path[ACT_PATH]; uint8_t sha[32]; };

struct plan {                                       /* what will run; not changed after the card is made */
    int kind;
    struct sb argv;                                 /* K_PROG: the arguments, a NUL after each; argv[0] is the full path */
    int argc;
    char dir[ACT_PATH];                             /* K_PROG: the folder it starts in */
    char path[ACT_PATH];                            /* the file, links followed */
    char copy[ACT_PATH];                            /* where its old content goes, "" nowhere; K_BACK: also `from` */
    char from[ACT_PATH];                            /* K_BACK: the copy that is put back */
    uint8_t from_sha[32];
    struct was was;
    struct sb data;                                 /* the bytes to write */
    struct sb list;                                 /* K_CLEAN: "ino size mtime path\0" each */
    int pid;                                        /* the process it ends, and when that one started */
    uint64_t pid_start;
    struct script script[4];                        /* script files the command runs, as they were */
    int nscript;
    int limit_s;
};

struct card {
    int id, state;
    struct sb title, what, exact, undo, yes, past;  /* past: "Installed the program ..." for the talk */
    int strong;
    int head;                                       /* so many bytes of `exact` are the action itself, a file's text follows; 0: all */
    struct plan p;
    uint8_t token[16], seal[32];
    int shown, spent, full;                         /* full: it ran without a question, in Full mode */
    int ask;                                        /* 1: the owner is asked with this card in Full mode too (act_go refuses it) */
    int fenced;                                     /* 1: it runs behind the fence and changes nothing (try_program): no card (act_free) */
    uint64_t made_ms, shown_ms;
    int pid, code, lost;                            /* the run */
    uint64_t t0, stop_ms, t1;                       /* t1: it ended */
    char file[ACT_PATH];                            /* its output while it runs */
    struct sb out;
    struct sb why;                                  /* why it did not start */
};

struct card *card_new(void);                        /* 0: too many wait */
void card_free(struct card *c);
struct card *card_of(int id);
void act_seal(const struct card *c, uint8_t out[32]);
void hist(const struct card *c, const char *word);

/* act_never.c; what its lists call a place or a program, where act_full.c has to tell them apart */
#define KEYS "it belongs to the package and update keys"
#define SELF "it belongs to DeviBuilder's own check and its records"
#define WHO  "it decides who may sign in or use this computer from another one"
#define DISK "it writes to disks or partitions"
#define INST_FILE "it belongs to the installer"
const char *never_place(const char *path);                           /* the lists' words for a place, 0: it is on none */
const char *never_listed(const char *base);                          /* the same for a program */
int  act_resolve(const char *path, char *out, int cap);              /* links followed, "." and ".." gone: 0 or -errno */
const char *never_touch(const char *path);                           /* not even read: 0 fine, else what it is */
const char *never_write(const char *path, int below);                /* not written; below: nor may it hold such a place */
const char *never_program(const char *base);                         /* a program that is never started */
const char *never_in_text(const char *p, int n, int how);            /* a path or program of these in a longer text; how 0: read, 1: written, 2: a script's */
const char *place_says(const char *path);                            /* what the card must say when this file is changed, 0: nothing */
int  place_starts(const char *path, int below);                      /* 1: DeviOS uses this file of the owner's by itself; below: also a folder it lies in */
int  act_made(const char *real);                                     /* 1: the model or its apps write there without a question */
int  act_unread(const char *path);                                   /* 1: a program that no package brought */
int  act_homemade(const char *path);                                 /* 1: one of these two */
int  tree_secret(const char *dir);                                   /* 1: something private is in it, or it is too large to tell */
int  file_was(const char *path, struct was *w);                      /* 0 or -errno; not there is 0 */
int  file_sha(const char *path, uint64_t max, uint8_t out[32]);

/* act_full.c: Full mode, and what stays shut in it: 0, or why */
const char *full_path(const char *path);
const char *full_program(const char *base);
const char *full_text(const char *p, int n, const char *dir, int depth);     /* a command that starts in dir; depth 0 */
int  full_name(const char *n);                                       /* 1: this package or program stays shut */

/* act_shell.c */
int  glob_match(const char *pattern, const char *name);
int  shell_check(struct card *c, const char *cmd, int n, const char *dir, struct sb *notes, struct sb *why);

/* act_run.c */
int  run_start(struct card *c);                     /* 0 or -errno */
int  run_recheck(struct card *c, struct sb *why);   /* is everything still as the card says? */
void run_tick(struct card *c);
void run_clean_list(struct card *c, const char *dir, int days, int depth, int *files, uint64_t *bytes);
int  proc_was(int pid, char *name, int cap, uint64_t *start, int *user);
#endif
