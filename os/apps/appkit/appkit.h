/* appkit.h -- /usr/bin/appkit, the program that turns a project folder into a running app and
 * puts finished apps into the Start menu.  A static ring-3 program on libdvsys; DeviBuilder runs it and reads
 * its lines (docs/appkit.md has the format).
 *   appkit.c    the commands, projects, kept builds          ak_util.c   text, files, child processes
 *   ak_build.c  compiling and linking, errors as lines       ak_check.c  the kit's functions: hints, checks, lookup
 *   ak_run.c    starting an app and reporting how it ended   ak_start.c  Add to Start, Remove, the icon
 *   ak_fence.c  the fence around all of them, `open`         ak_look.c   `look`: the app plays steps and shows itself
 *   ak_icon.c   icon.txt, an icon written as text            ak_test.c   tests.txt, the project's saved tests, after every build */
#ifndef APPKIT_H
#define APPKIT_H
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include "klib.h"
#include "vfs.h"
#include "clock.h"
#include "dvsys.h"
#include "fence.h"

#define PROJECTS "/home/user/Projects"
#define MADE "/var/lib/appkit/made"
#define APPS "/var/lib/appkit/apps"
#define P_MAX 512
#define STATE_ENV "DV_STATE_DIR=.window"   /* what the toolkit keeps of a window lies in the folder the app starts in, its data folder */
#define SRC_MAX 48                         /* files of one project */
#define FILE_MAX (1024 * 1024)
#define KEEP_BUILDS 10
#define STEPS_MAX 60

struct project {
    char dir[P_MAX];                       /* real path */
    char id[40];                           /* the folder's name: a-z 0-9 - , 24 at most */
    char name[64], comment[120], icon[8], color[12], category[24];
    int  python;                           /* main.py instead of *.c */
    int  last;                             /* the newest good build in use, 0: none */
};

/* ak_util.c */
extern int out_broken;                     /* the reader of our lines went away */
void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));   /* one line; control characters become spaces */
int  fail(const char *fmt, ...) __attribute__((format(printf, 1, 2)));  /* "result failed ..."; returns 1 */
void said_copy(int on);                     /* 1: from now on every line said is kept too (and what was kept is dropped) */
const char *said_text(size_t *n);           /* what was kept */
const char *env_or(const char *name, const char *dflt);
const char *kit(const char *rel);          /* a path in /usr/lib/appkit */
const char *root(const char *path);        /* a system path ($APPKIT_ROOT in tests) */
char *rd(const char *path, size_t *len);   /* the file's text (0: none), kmalloc'd */
int  wr(const char *path, const void *data, size_t len, int mode);   /* a new file beside it, then rename */
int  copy_file(const char *from, const char *to, int mode);
int  is_dir(const char *path);
int  real_path(const char *path, char *out, size_t cap);    /* without links, or -errno */
int no_link(const char *path);                           /* 1: it is there, and no part of it is a link */
int  real_dir(const char *path, char *out, size_t cap);     /* the same for a folder */
const char *data_dir(const char *id);      /* where the app my-ID keeps its files */
int  is_file(const char *path);            /* a regular file, not a link */
void rm_tree(const char *path);
int  list_dir(const char *path, char (*names)[64], int max);   /* sorted, no dot files; the count */
/* a child process behind the fence f; its output comes through fd, what the fence refused through rep; in: its input, -1 none */
struct child { int pid, fd, rep; };
extern int not_started;                    /* a program did not start; why was said as the result */
extern int fence_waits;                    /* a fence that is not ready yet is waited for: building and looking; a click on an app is answered at once */
int  child_start(struct child *c, char *const argv[], char *const envp[], const char *cwd, struct dvf_policy *f, int in);   /* 0, or 1 after saying why not.
                                                                 * f 0: no fence, for an app the owner let out of it (app_outside) only */
int  app_outside(const char *id);                       /* 1: the owner let this app out of the fence (ak_fence.c, own.h) */
int  child_wait(int pid, int nohang, int *status);   /* 1 ended, 0 not yet */
int  run_collect(char *const argv[], const char *cwd, struct dvf_policy *f, char **out);   /* exit status (128+signal; 127: not started), the output */
struct lines { char b[1024]; size_t n; };            /* pieces to lines; a line longer than b comes in parts */
void lines_add(struct lines *l, const char *s, size_t n, void (*fn)(void *arg, char *line), void *arg);
void lines_end(struct lines *l, void (*fn)(void *arg, char *line), void *arg);
void child_reports(struct child *c, struct lines *l);       /* passes on what the fence refused until now */
extern volatile int stop_asked;            /* SIGTERM or SIGINT came */
void catch_stop(void);

/* appkit.c */
int  proj_open(struct project *p, const char *dir);   /* 0, or 1 after saying why not */
int  proj_files(const struct project *p, char (*names)[64]);
void proj_prog(const struct project *p, int build, char *out, size_t cap);   /* the program (or main.py) of a build */
int  id_ok(const char *id);

/* ak_check.c */
void idx_load(void);
const char *idx_decl(const char *name);              /* "int ui_run(void)" or 0 */
int  idx_internet(const char *word);
void idx_none(const char *word);                          /* says what is most like a word that nothing has in its name */
const char *idx_near(const char *name, const char *not);   /* the most similar name the kit has (but `not`), or 0 */
int  idx_find(const char *word, int max);            /* appkit lookup */
int  check_source(const char *file, const char *text);   /* mistakes the compiler lets through; the count */
void show_error(const char *file, const char *text, int line, const char *msg);

/* ak_fence.c */
void fence_init(struct dvf_policy *f, uint32_t flags, const char *project, const char *data);
void fence_program(struct dvf_policy *f, const char *path);
int  fence_enter(struct dvf_policy *f);
const char *fence_why(int e);                        /* one plain sentence, without a full stop */
void fence_line(const char *l);
void fence_note(int python);
int  net_allowed(const char *project);

/* ak_run.c, ak_look.c, ak_start.c */
struct trial { struct project *p; char prog[P_MAX], dir[P_MAX], name[80]; struct lines out, rep; int windows, most, said; char pyerr[300], pyat[120]; char *envp[16]; char env[6][P_MAX]; };
int  trial_open(struct trial *t, struct project *p, int build, const char *home, const char *id, int desktop);   /* 0, or 1 after saying why not */
void trial_line(struct trial *t, char *l);           /* a line the app printed */
int trial_mark(const char *l);                           /* a line of the toolkit, not of the app */
int  trial_end(struct trial *t, int status, int killed);
int  made_read(const char *id, char *name, size_t ncap, char *project, size_t pcap);     /* 1: there is a record */

/* ak_icon.c, ak_start.c: the icon */
struct image;
int  icon_text(const char *text, int size, struct image *out, int report, int *bad);   /* icon.txt as a picture; report: "warning icon.txt:N: ..." */
int  icon_check(const char *dir);
int  icon_text_file(const char *txt, const char *out, int size);   /* appkit icon --text: one text picture as a PNG; 0, or 1 after saying why not */                    /* says what of DIR/icon.txt cannot be drawn; the count */
int  icon_draw(const struct project *p, const char *src, int size, struct image *out);  /* icon.png, icon.txt, or the letters */
int  icon_file(const struct project *p, const char *src, int size, const char *out);    /* the same as a PNG file */
void proj_conf(struct project *p, const char *dir);  /* app.conf of any folder (appkit.c) */
extern const char icon_help[], tests_help[];         /* appkit lookup icon, appkit lookup tests */

/* the commands */
int cmd_build(struct project *p);
int cmd_run(struct project *p, int wait_ms, int build, int net);
extern const char *look_as;
int cmd_look(struct project *p, char *const *steps, int n, int net);
int cmd_open(const char *id, int terminal);
int cmd_add(struct project *p);
int cmd_remove(const char *id, int data);
int cmd_made(void);
int cmd_icon(struct project *p, const char *from, const char *out, int size);
int cmd_test(struct project *p, int only);
int tests_after_build(struct project *p);            /* tests.txt after a build that worked (ak_test.c); the count that failed */

#endif
