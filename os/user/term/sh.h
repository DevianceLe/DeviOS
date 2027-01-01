/* sh.h -- the POSIX shell's internals (sh_parse.c, sh_expand.c, sh_exec.c,
 * sh_builtin.c, sh_edit.c).  Not a contract. */
#ifndef SH_H
#define SH_H
#include "r3apps.h"
#include "vfs.h"
#include "clock.h"
#include "debug.h"
#include "dvsh.h"

/* ------------------------------------------------------------- the tree */
enum { N_CMD = 1, N_PIPE, N_AND, N_OR, N_SEQ, N_ASYNC, N_SUBSHELL, N_GROUP, N_IF, N_WHILE, N_UNTIL,
       N_FOR, N_CASE, N_CASEITEM, N_FUNC, N_TIME };
enum { R_IN = 1, R_OUT, R_APPEND, R_CLOBBER, R_RDWR, R_DUPIN, R_DUPOUT, R_HEREDOC };
struct sh_redir {
    struct sh_redir *next;
    int type, fd;
    char *word;                      /* target (raw word) or here-doc delimiter */
    char *body;                      /* here-doc text */
    int quoted;                      /* here-doc delimiter was quoted: no expansion */
};
struct sh_node {
    int type, lineno;
    struct sh_node *a, *b, *c;
    char **words;                    /* raw words */
    int nwords;                      /* FOR: -1 = no "in" (the positional parameters) */
    char **assigns;
    int nassigns;
    struct sh_redir *redir;
    char *name;
    struct sh_node **kids;
    int nkids;
    int bang;
};
struct sh_node *sh_node_dup(const struct sh_node *n);
void sh_node_free(struct sh_node *n);

/* --------------------------------------------------------------- parser */
struct sh_tok { int type; char *text; int start; int ionum; };
struct sh_parser {
    struct sh_tok la;                /* one token of lookahead */
    int la_valid;
    char *src;                       /* the text (owned) */
    int len, pos;
    int lineno;
    struct sh *sh;                   /* aliases */
    int err;                         /* 1 syntax error, 2 incomplete input */
    char errmsg[160];
    struct sh_redir *hd_pending[16]; /* here-docs whose bodies follow the next newline */
    int nhd;
    int alias_depth;
};
void sh_parser_init(struct sh_parser *p, struct sh *sh, const char *src, int len, int lineno);
void sh_parser_free(struct sh_parser *p);
/* One complete command (up to a newline at the top level): 1 and *out,
 * 0 at the end of the input, -1 on a syntax error (p->errmsg). */
int  sh_parse_next(struct sh_parser *p, struct sh_node **out);

/* ---------------------------------------------------------------- state */
#define V_EXPORT   0x1
#define V_READONLY 0x2
struct sh_var {
    struct sh_var *next;
    char *name, *val;                /* val 0 = unset (declared only) */
    int flags;
};
struct sh_func {
    struct sh_func *next;
    char *name;
    struct sh_node *body;
};
struct sh_alias {
    struct sh_alias *next;
    char *name, *val;
};
struct sh_local {                    /* one saved variable of a function scope */
    struct sh_local *next;
    char *name, *val;
    int flags, had;
    int depth;
};
#define JOB_MAX 32
struct sh_job {
    int used, id, pgid;
    int pids[16], st[16], done[16];
    int npids;
    int stopped, notified, fg;
    unsigned seq;                    /* which was started first */
    char cmd[128];
};
enum { CTL_NONE, CTL_BREAK, CTL_CONTINUE, CTL_RETURN, CTL_EXIT,
       CTL_ABORT };                     /* nesting too deep for the stack: unwind to the top, as bash's FUNCNEST does */
#define OPT_E 0x01
#define OPT_U 0x02
#define OPT_X 0x04
#define OPT_F 0x08
#define OPT_V 0x10
#define OPT_C 0x20   /* noclobber */
#define OPT_N 0x40   /* noexec */
#define OPT_M 0x80   /* monitor (job control) */
struct sh {
    struct sh_var *vars;
    struct sh_func *funcs;
    struct sh_alias *aliases;
    struct sh_local *locals;
    char *arg0;
    char **pos;                      /* positional parameters $1.. */
    int npos;
    int opts;
    int interactive, login, subshell;
    int status;                      /* $? */
    int lastbg;                      /* $! */
    int lastbg_st, lastbg_done;      /* $!'s status once its job was dropped */
    int cmdsub_status;
    int lineno;
    int ctl, ctl_n;                  /* break/continue/return/exit in progress */
    int loop_depth, func_depth, cond_depth;
    char *traps[32];                 /* 0 = EXIT */
    int trap_running;
    struct sh_job jobs[JOB_MAX];     /* a finished background job stays until it was reported, waited for, or its place is needed */
    unsigned job_seq;
    int tty_fd;                      /* interactive: the terminal */
    int pgid;
    int pid;                         /* $$: the main shell's, in its subshells too */
    /* history (interactive) */
    char **hist;
    int nhist, hist_cap;
    int hist_base;                   /* number of the first entry */
    char *hist_file;
    int exiting;
    int hd_seq;
    int in_dot;
};

/* variables */
const char *sh_getvar(struct sh *sh, const char *name);
int  sh_setvar(struct sh *sh, const char *name, const char *val, int flags);  /* -1 read-only */
int  sh_unsetvar(struct sh *sh, const char *name);
struct sh_var *sh_findvar(struct sh *sh, const char *name);
int  sh_valid_name(const char *s, int len);
char **sh_build_env(struct sh *sh, char **extra, int nextra);
void sh_free_strv(char **v);
struct sh_func *sh_findfunc(struct sh *sh, const char *name);
struct sh_alias *sh_findalias(struct sh *sh, const char *name);
struct sh *sh_clone(struct sh *sh);
void sh_free(struct sh *sh);
void sh_set_pos(struct sh *sh, int argc, char **argv);
void sh_local(struct sh *sh, const char *name);

/* errors: "<arg0>: <line>: msg" on fd 2 */
void sh_err(struct sh *sh, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/* expansion */
#define EXP_FIELDS 0x1               /* split fields and glob (command words) */
#define EXP_ASSIGN 0x2               /* tilde after = and : */
#define EXP_PATTERN 0x4              /* keep quoting as backslashes (case patterns) */
#define EXP_HEREDOC 0x8              /* here-doc body: only $ ` \ expand */
#define EXP_NOTILDE 0x10
/* Expand words into fields (argv): returns the count, *out kmalloc'd array
 * of kmalloc'd strings (NULL-terminated), or -1 on an expansion error. */
int  sh_expand_words(struct sh *sh, char **words, int n, char ***out);
/* One word into one string (no splitting): 0 and *out, or -1. */
int  sh_expand_str(struct sh *sh, const char *word, int flags, char **out);
int  sh_arith(struct sh *sh, const char *expr, long long *out);   /* 0 / -1 */
int  sh_glob(const char *pat, char ***out, int *n);               /* matches (sorted) */

/* execution */
int  sh_run_string(struct sh *sh, const char *src, int len, int lineno);   /* parse + run all */
int  sh_exec(struct sh *sh, struct sh_node *n);
int  sh_run_file(struct sh *sh, const char *path, int must_exist);
int  sh_cmdsub(struct sh *sh, const char *src, char **out);
void sh_exit(struct sh *sh, int status) __attribute__((noreturn));
void sh_run_traps(struct sh *sh);
void sh_check_jobs(struct sh *sh, int report);
int  sh_wait_job(struct sh *sh, struct sh_job *j);
struct sh_job *sh_find_job(struct sh *sh, const char *spec);
int  sh_job_finished(const struct sh_job *j);
void sh_job_drop(struct sh *sh, struct sh_job *j);
int  sh_status_of(int wstatus);
void sh_job_report(struct sh *sh, struct sh_job *j, int force);

int  sh_set_flags(struct sh *sh, const char *arg);        /* "-ex" / "+x": 0 or the bad letter */
int  sh_set_named(struct sh *sh, const char *name, int on); /* -o name */

/* builtins */
typedef int (*sh_builtin_fn)(struct sh *sh, int argc, char **argv);
#define BI_SPECIAL 0x1
struct sh_builtin { const char *name; sh_builtin_fn fn; int flags; };
const struct sh_builtin *sh_find_builtin(const char *name);
int  sh_builtin_count(void);
const struct sh_builtin *sh_builtin_at(int i);
int  sh_test(int argc, char **argv, const char *name);   /* test / [ */
int  sh_printf(int argc, char **argv);                   /* printf (also /bin/printf) */
int  sh_echo(int argc, char **argv);

/* interactive line editing */
int  sh_readline(struct sh *sh, const char *prompt, char **out, int continuation);  /* len, -1 EOF, -2 ^C */
void sh_hist_add(struct sh *sh, const char *line);
void sh_hist_load(struct sh *sh);
void sh_prompt(struct sh *sh, const char *ps, char *out, size_t cap);

#endif
