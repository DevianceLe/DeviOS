/* sh_exec.c -- the shell's state (variables, functions, aliases), the
 * executor (simple commands, redirections, pipelines, lists, compound
 * commands, subshells as processes, job control) and sh_main. */
#include "sh.h"
#include <stdarg.h>

/* ------------------------------------------------------------ variables */
int sh_valid_name(const char *s, int len)
{
    if (len <= 0 || !(k_isalpha((uint8_t)s[0]) || s[0] == '_')) return 0;
    for (int i = 1; i < len; i++) if (!(k_isalnum((uint8_t)s[i]) || s[i] == '_')) return 0;
    return 1;
}
struct sh_var *sh_findvar(struct sh *sh, const char *name)
{
    for (struct sh_var *v = sh->vars; v; v = v->next) if (!strcmp(v->name, name)) return v;
    return 0;
}
const char *sh_getvar(struct sh *sh, const char *name)
{
    struct sh_var *v = sh_findvar(sh, name);
    return v ? v->val : 0;
}
int sh_setvar(struct sh *sh, const char *name, const char *val, int flags)
{
    struct sh_var *v = sh_findvar(sh, name);
    if (v && (v->flags & V_READONLY) && val) return -1;
    if (!v) {
        v = kzalloc(sizeof *v);
        if (!v) return -2;
        v->name = kstrdup(name);
        v->next = sh->vars;
        sh->vars = v;
    }
    if (val) {
        char *nv = kstrdup(val);
        kmfree(v->val);
        v->val = nv;
    }
    v->flags |= flags;
    if (sh->opts & 0x100) v->flags |= V_EXPORT;          /* set -a */
    return 0;
}
int sh_unsetvar(struct sh *sh, const char *name)
{
    for (struct sh_var **pp = &sh->vars; *pp; pp = &(*pp)->next) {
        struct sh_var *v = *pp;
        if (strcmp(v->name, name)) continue;
        if (v->flags & V_READONLY) return -1;
        *pp = v->next;
        kmfree(v->name);
        kmfree(v->val);
        kmfree(v);
        return 0;
    }
    return 0;
}
void sh_local(struct sh *sh, const char *name)
{
    for (struct sh_local *l = sh->locals; l && l->depth == sh->func_depth; l = l->next)
        if (!strcmp(l->name, name)) return;
    struct sh_local *l = kzalloc(sizeof *l);
    struct sh_var *v = sh_findvar(sh, name);
    l->name = kstrdup(name);
    l->depth = sh->func_depth;
    if (v) { l->had = 1; l->val = v->val ? kstrdup(v->val) : 0; l->flags = v->flags; }
    l->next = sh->locals;
    sh->locals = l;
}
static void pop_locals(struct sh *sh)
{
    while (sh->locals && sh->locals->depth >= sh->func_depth) {
        struct sh_local *l = sh->locals;
        sh->locals = l->next;
        struct sh_var *v = sh_findvar(sh, l->name);
        if (v) v->flags &= ~V_READONLY;
        if (l->had) {
            sh_unsetvar(sh, l->name);
            sh_setvar(sh, l->name, l->val, 0);
            v = sh_findvar(sh, l->name);
            if (v) { v->flags = l->flags; if (!l->val) { kmfree(v->val); v->val = 0; } }
        } else sh_unsetvar(sh, l->name);
        kmfree(l->name);
        kmfree(l->val);
        kmfree(l);
    }
}
void sh_free_strv(char **v)
{
    if (!v) return;
    for (char **s = v; *s; s++) kmfree(*s);
    kmfree(v);
}
char **sh_build_env(struct sh *sh, char **extra, int nextra)
{
    int n = 0;
    for (struct sh_var *v = sh->vars; v; v = v->next) if ((v->flags & V_EXPORT) && v->val) n++;
    char **e = kmalloc(sizeof(char *) * (size_t)(n + nextra + 1));
    if (!e) return 0;
    int k = 0;
    for (int i = 0; i < nextra; i++) e[k++] = kstrdup(extra[i]);
    for (struct sh_var *v = sh->vars; v; v = v->next) {
        if (!(v->flags & V_EXPORT) || !v->val) continue;
        size_t nl = strlen(v->name);
        int dup = 0;
        for (int i = 0; i < nextra; i++) if (!strncmp(extra[i], v->name, nl) && extra[i][nl] == '=') dup = 1;
        if (dup) continue;
        size_t vl = strlen(v->val);
        char *s = kmalloc(nl + vl + 2);
        memcpy(s, v->name, nl);
        s[nl] = '=';
        memcpy(s + nl + 1, v->val, vl + 1);
        e[k++] = s;
    }
    e[k] = 0;
    return e;
}
struct sh_func *sh_findfunc(struct sh *sh, const char *name)
{
    for (struct sh_func *f = sh->funcs; f; f = f->next) if (!strcmp(f->name, name)) return f;
    return 0;
}
struct sh_alias *sh_findalias(struct sh *sh, const char *name)
{
    for (struct sh_alias *a = sh->aliases; a; a = a->next) if (!strcmp(a->name, name)) return a;
    return 0;
}
void sh_set_pos(struct sh *sh, int argc, char **argv)
{
    char **np = kmalloc(sizeof(char *) * (size_t)(argc + 1));
    for (int i = 0; i < argc; i++) np[i] = kstrdup(argv[i]);
    np[argc] = 0;
    for (int i = 0; i < sh->npos; i++) kmfree(sh->pos[i]);
    kmfree(sh->pos);
    sh->pos = np;
    sh->npos = argc;
}
struct sh *sh_clone(struct sh *sh)
{
    struct sh *c = kzalloc(sizeof *c);
    if (!c) return 0;
    struct sh_var **vp = &c->vars;
    for (struct sh_var *v = sh->vars; v; v = v->next) {
        struct sh_var *n = kzalloc(sizeof *n);
        n->name = kstrdup(v->name);
        n->val = v->val ? kstrdup(v->val) : 0;
        n->flags = v->flags;
        *vp = n;
        vp = &n->next;
    }
    struct sh_func **fp = &c->funcs;
    for (struct sh_func *f = sh->funcs; f; f = f->next) {
        struct sh_func *n = kzalloc(sizeof *n);
        n->name = kstrdup(f->name);
        n->body = sh_node_dup(f->body);
        *fp = n;
        fp = &n->next;
    }
    for (struct sh_alias *a = sh->aliases; a; a = a->next) {
        struct sh_alias *n = kzalloc(sizeof *n);
        n->name = kstrdup(a->name);
        n->val = kstrdup(a->val);
        n->next = c->aliases;
        c->aliases = n;
    }
    c->arg0 = kstrdup(sh->arg0);
    sh_set_pos(c, sh->npos, sh->pos);
    c->opts = sh->opts & ~OPT_M;
    c->status = sh->status;
    c->lastbg = sh->lastbg;
    c->lineno = sh->lineno;
    c->subshell = 1;
    c->pgid = sh->pgid;
    c->pid = sh->pid;
    c->tty_fd = -1;
    c->func_depth = sh->func_depth;
    c->loop_depth = sh->loop_depth;
    for (int i = 0; i < 32; i++)                      /* ignored signals stay ignored */
        if (sh->traps[i] && !sh->traps[i][0]) c->traps[i] = kstrdup("");
    return c;
}
void sh_free(struct sh *sh)
{
    if (!sh) return;
    for (struct sh_var *v = sh->vars, *n; v; v = n) { n = v->next; kmfree(v->name); kmfree(v->val); kmfree(v); }
    for (struct sh_func *f = sh->funcs, *n; f; f = n) { n = f->next; kmfree(f->name); sh_node_free(f->body); kmfree(f); }
    for (struct sh_alias *a = sh->aliases, *n; a; a = n) { n = a->next; kmfree(a->name); kmfree(a->val); kmfree(a); }
    for (struct sh_local *l = sh->locals, *n; l; l = n) { n = l->next; kmfree(l->name); kmfree(l->val); kmfree(l); }
    for (int i = 0; i < sh->npos; i++) kmfree(sh->pos[i]);
    kmfree(sh->pos);
    kmfree(sh->arg0);
    for (int i = 0; i < 32; i++) kmfree(sh->traps[i]);
    for (int i = 0; i < sh->nhist; i++) kmfree(sh->hist[i]);
    kmfree(sh->hist);
    kmfree(sh->hist_file);
    kmfree(sh);
}

void sh_err(struct sh *sh, const char *fmt, ...)
{
    char msg[320];
    va_list ap;
    va_start(ap, fmt);
    kvsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    p_dprintf(2, "%s: %d: %s\n", sh->arg0 ? sh->arg0 : "sh", sh->lineno, msg);
}
static const char *errtext(int e)
{
    if (e == -ENOENT) return "No such file";
    if (e == -ENOTDIR) return "Not a directory";
    return kstrerror(e);
}

/* ------------------------------------------------------------- processes */
int sh_status_of(int w)
{
    if (PROC_WIFEXITED(w)) return PROC_WEXITSTATUS(w);
    if (PROC_WIFSTOPPED(w)) return 128 + ((w >> 8) & 0x7F);
    return 128 + PROC_WTERMSIG(w);
}
struct sub { struct sh *sh; struct sh_node *node; char *src; int tty_bg; };
static void sub_free(void *a)
{
    struct sub *s = a;
    sh_free(s->sh);
    sh_node_free(s->node);
    kmfree(s->src);
    kmfree(s);
}
static int sub_main(void *a)
{
    struct sub *s = a;
    struct sh *sh = s->sh;
    struct sh_node *n = s->node;
    while (n && n->type == N_PIPE && n->nkids == 1 && !n->bang) n = n->kids[0];
    if (n && n->type == N_SUBSHELL) n->type = N_GROUP;      /* `( ... ) &`: this process is the subshell; one more would live on after `kill $!` */
    if (s->src) sh_run_string(sh, s->src, (int)strlen(s->src), sh->lineno);
    else sh_exec(sh, s->node);
    sh_exit(sh, sh->status);
}
static int spawn_sub(struct sh *sh, struct sh_node *n, const char *src, const struct proc_spawn_opts *o)
{
    struct sub *s = kzalloc(sizeof *s);
    if (!s) return -ENOMEM;
    s->sh = sh_clone(sh);
    s->node = n ? sh_node_dup(n) : 0;
    s->src = src ? kstrdup(src) : 0;
    return proc_spawn_fn("sh", sub_main, s, sub_free, o);
}
int sh_cmdsub(struct sh *sh, const char *src, char **out)
{
    int fds[2];
    *out = 0;
    int e = p_pipe(fds);
    if (e) { sh_err(sh, "pipe: %s", kstrerror(e)); return -1; }
    proc_fd_cloexec(fds[0], 1);
    proc_fd_cloexec(fds[1], 1);
    struct proc_spawn_opts o = { .fd_in = -1, .fd_out = fds[1], .fd_err = -1 };
    int pid = spawn_sub(sh, 0, src, &o);
    p_close(fds[1]);
    if (pid < 0) { p_close(fds[0]); sh_err(sh, "cannot fork"); return -1; }
    struct sbuf b = {0};
    char buf[4096];
    for (;;) {
        ssize_t n = p_read(fds[0], buf, sizeof buf);
        if (n == -EINTR) { if (p_signal_pending()) continue; continue; }
        if (n <= 0) break;
        sb_add(&b, buf, (int)n);
    }
    p_close(fds[0]);
    int st = 0;
    while (proc_wait(pid, &st, 0) == -EINTR) { }
    sh->cmdsub_status = sh_status_of(st);
    *out = sb_take(&b);
    return 0;
}

/* ----------------------------------------------------------------- jobs */
int sh_job_finished(const struct sh_job *j)              /* a background job that ended and was not asked about yet */
{
    if (!j->used || j->fg || !j->npids) return 0;
    for (int i = 0; i < j->npids; i++) if (!j->done[i]) return 0;
    return 1;
}
void sh_job_drop(struct sh *sh, struct sh_job *j)       /* `wait $!` still knows how the last one ended */
{
    int k = j->npids - 1;
    if (k >= 0 && j->done[k] && j->pids[k] == sh->lastbg) { sh->lastbg_st = j->st[k]; sh->lastbg_done = 1; }
    j->used = 0;
}
static struct sh_job *job_new(struct sh *sh, int pgid, const char *cmd)
{
    struct sh_job *j = 0;
    for (int i = 0; i < JOB_MAX && !j; i++) if (!sh->jobs[i].used) j = &sh->jobs[i];
    if (!j) {                                           /* full: the place of the one that has been finished longest */
        sh_check_jobs(sh, 0);
        for (int i = 0; i < JOB_MAX; i++)
            if (sh_job_finished(&sh->jobs[i]) && (!j || (int)(sh->jobs[i].seq - j->seq) < 0)) j = &sh->jobs[i];
    }
    if (!j) return 0;
    if (j->used) sh_job_drop(sh, j);
    memset(j, 0, sizeof *j);
    j->used = 1;
    j->id = (int)(j - sh->jobs) + 1;
    j->seq = ++sh->job_seq;
    j->pgid = pgid;
    strlcpy(j->cmd, cmd ? cmd : "", sizeof j->cmd);
    return j;
}
static void job_add_pid(struct sh_job *j, int pid) { if (j && j->npids < 16) { j->pids[j->npids++] = pid; } }
static int job_done(struct sh_job *j)
{
    for (int i = 0; i < j->npids; i++) if (!j->done[i]) return 0;
    return 1;
}
static void cmd_text(struct sh_node *n, char *buf, size_t cap);
void sh_job_report(struct sh *sh, struct sh_job *j, int force)
{
    (void)force;
    int st = j->npids ? j->st[j->npids - 1] : 0;
    const char *what;
    char t[48];
    if (j->stopped) what = "Stopped";
    else if (PROC_WIFSIGNALED(st)) what = proc_sigdesc(PROC_WTERMSIG(st));
    else if (PROC_WEXITSTATUS(st)) { ksnprintf(t, sizeof t, "Done(%d)", PROC_WEXITSTATUS(st)); what = t; }
    else what = "Done";
    (void)sh;
    p_dprintf(2, "[%d] + %-24s %s\n", j->id, what, j->cmd);
}
/* wait for a job in the foreground: its status, or -1 if it stopped */
int sh_wait_job(struct sh *sh, struct sh_job *j)
{
    int jc = (sh->opts & OPT_M) && sh->tty_fd >= 0;
    if (jc) p_tcsetpgrp(sh->tty_fd, j->pgid);
    for (int i = 0; i < j->npids; i++) {
        while (!j->done[i]) {
            int st;
            int r = proc_wait(j->pids[i], &st, jc ? PROC_WUNTRACED : 0);
            if (r == -EINTR) { sh_run_traps(sh); continue; }
            if (r < 0) { j->done[i] = 1; j->st[i] = 127 << 8; break; }
            if (PROC_WIFSTOPPED(st)) { j->stopped = 1; break; }
            j->done[i] = 1;
            j->st[i] = st;
        }
        if (j->stopped) break;
    }
    if (jc) p_tcsetpgrp(sh->tty_fd, sh->pgid);
    if (j->stopped) {
        p_dprintf(2, "\n");
        sh_job_report(sh, j, 1);
        return 128 + SIGTSTP;
    }
    int st = j->st[j->npids - 1];
    if (PROC_WIFSIGNALED(st)) {
        int sig = PROC_WTERMSIG(st);
        if (sig == SIGINT) { if (sh->interactive) p_dprintf(2, "\n"); }
        else if (sig != SIGPIPE) p_dprintf(2, "%s\n", proc_sigdesc(sig));
    }
    sh_job_drop(sh, j);
    return sh_status_of(st);
}
void sh_check_jobs(struct sh *sh, int report)
{
    for (int i = 0; i < JOB_MAX; i++) {
        struct sh_job *j = &sh->jobs[i];
        if (!j->used || j->fg) continue;
        for (int k = 0; k < j->npids; k++) {
            if (j->done[k]) continue;
            int st;
            int r = proc_wait(j->pids[k], &st, PROC_WNOHANG | PROC_WUNTRACED);
            if (r == j->pids[k]) {
                if (PROC_WIFSTOPPED(st)) { if (!j->stopped) { j->stopped = 1; j->notified = 0; } }
                else { j->done[k] = 1; j->st[k] = st; }
            } else if (r < 0) { j->done[k] = 1; j->st[k] = 127 << 8; }
        }
        if (job_done(j)) {
            if (report && sh->interactive) { sh_job_report(sh, j, 0); sh_job_drop(sh, j); }
        } else if (j->stopped && !j->notified && report && sh->interactive) {
            sh_job_report(sh, j, 0);
            j->notified = 1;
        }
    }
}
struct sh_job *sh_find_job(struct sh *sh, const char *spec)
{
    struct sh_job *best = 0;
    int cur = !spec || !strcmp(spec, "%%") || !strcmp(spec, "%+") || !strcmp(spec, "%"), num = !cur && spec[0] == '%' && k_isdigit((uint8_t)spec[1]);
    long n = num ? kstrtol(spec + 1, 0, 10) : cur || spec[0] == '%' ? 0 : kstrtol(spec, 0, 10);
    for (int i = 0; i < JOB_MAX; i++) {                 /* one that still runs before a finished one, then the newest (process numbers come round again) */
        struct sh_job *j = &sh->jobs[i];
        int hit = j->used && (cur || (num ? j->id == n : spec[0] == '%' && !strncmp(j->cmd, spec + 1, strlen(spec + 1))));
        if (j->used && !cur && spec[0] != '%') for (int k = 0; k < j->npids; k++) hit |= j->pids[k] == n;
        if (!hit) continue;
        int fj = sh_job_finished(j), fb = best && sh_job_finished(best);
        if (!best || fj < fb || (fj == fb && (int)(j->seq - best->seq) > 0)) best = j;
    }
    return best;
}

/* --------------------------------------------------------- redirections */
struct rsave { int fd, saved; };
#define RSAVE_MAX 16
static int hd_fd(struct sh *sh, struct sh_redir *r)
{
    char *body = 0;
    if (r->quoted) body = kstrdup(r->body ? r->body : "");
    else if (sh_expand_str(sh, r->body ? r->body : "", EXP_HEREDOC, &body) < 0) return -1;
    size_t n = strlen(body);
    int fd;
    if (n < 60000) {
        int fds[2];
        if (p_pipe(fds)) { kmfree(body); return -1; }
        p_write(fds[1], body, n);
        p_close(fds[1]);
        fd = fds[0];
    } else {
        char path[48];
        ksnprintf(path, sizeof path, "/tmp/.sh-hd-%d-%d", p_getpid(), sh->hd_seq++);
        fd = p_open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
        if (fd >= 0) {
            p_write(fd, body, n);
            p_lseek(fd, 0, SEEK_SET);
            char abs[VFS_PATH_MAX];
            if (!p_abspath(path, abs, sizeof abs)) vfs_unlink(abs);
        }
    }
    kmfree(body);
    return fd;
}
static void restore_redirs(struct rsave *sv, int n)
{
    for (int i = n - 1; i >= 0; i--) {
        if (sv[i].saved >= 0) { p_dup2(sv[i].saved, sv[i].fd); p_close(sv[i].saved); }
        else p_close(sv[i].fd);
    }
}
/* apply; sv 0 = permanent (exec).  0, or -1 after the error message */
static int apply_redirs(struct sh *sh, struct sh_redir *r, struct rsave *sv, int *nsv)
{
    for (; r; r = r->next) {
        int fd = -1;
        char *word = 0;
        if (r->type != R_HEREDOC) {
            if (sh_expand_str(sh, r->word, 0, &word) < 0) goto fail;
        }
        switch (r->type) {
        case R_IN: case R_OUT: case R_APPEND: case R_CLOBBER: case R_RDWR: {
            int fl = r->type == R_IN ? O_RDONLY : r->type == R_RDWR ? O_RDWR | O_CREAT :
                     r->type == R_APPEND ? O_WRONLY | O_CREAT | O_APPEND : O_WRONLY | O_CREAT | O_TRUNC;
            if (r->type == R_OUT && (sh->opts & OPT_C)) {
                struct vfs_stat st;
                if (!p_stat(word, &st) && S_ISREG(st.mode)) { sh_err(sh, "cannot create %s: File exists", word); kmfree(word); goto fail; }
            }
            fd = p_open(word, fl, 0666);
            if (fd < 0) {
                if (r->type == R_IN) sh_err(sh, "cannot open %s: %s", word, errtext(fd));
                else sh_err(sh, "cannot create %s: %s", word, fd == -ENOENT ? "Directory nonexistent" : errtext(fd));
                kmfree(word);
                goto fail;
            }
            break; }
        case R_DUPIN: case R_DUPOUT:
            if (!strcmp(word, "-")) { fd = -2; break; }
            {
                char *e;
                long n = kstrtol(word, &e, 10);
                if (*e || !*word || n < 0 || n >= PROC_FD_MAX) { sh_err(sh, "Syntax error: Bad fd number"); kmfree(word); goto fail; }
                if (n == r->fd) { kmfree(word); continue; }
                if (proc_fd_kind((int)n) == 0) { sh_err(sh, "%ld: Bad file descriptor", n); kmfree(word); goto fail; }
                fd = p_dup((int)n);
            }
            break;
        case R_HEREDOC:
            fd = hd_fd(sh, r);
            if (fd < 0) goto fail;
            break;
        }
        kmfree(word);
        if (sv) {
            if (*nsv >= RSAVE_MAX) { if (fd >= 0) p_close(fd); continue; }
            int saved = proc_fd_kind(r->fd) ? proc_fd_dupfrom(r->fd, 10) : -1;
            if (saved >= 0) proc_fd_cloexec(saved, 1);
            sv[*nsv].fd = r->fd;
            sv[*nsv].saved = saved;
            (*nsv)++;
        }
        if (fd == -2) p_close(r->fd);
        else if (fd != r->fd) { p_dup2(fd, r->fd); p_close(fd); }
    }
    return 0;
fail:
    if (sv) { restore_redirs(sv, *nsv); *nsv = 0; }
    return -1;
}

/* --------------------------------------------------------- the executor */
static void xtrace(struct sh *sh, char **argv, int argc, char **assigns, int na)
{
    const char *ps4 = sh_getvar(sh, "PS4");
    struct sbuf b = {0};
    sb_str(&b, ps4 ? ps4 : "+ ");
    for (int i = 0; i < na; i++) { sb_str(&b, assigns[i]); sb_ch(&b, ' '); }
    for (int i = 0; i < argc; i++) { if (i) sb_ch(&b, ' '); sb_str(&b, argv[i]); }
    sb_ch(&b, '\n');
    p_write(2, b.s, (size_t)b.n);
    kmfree(b.s);
}
/* the expanded NAME=value strings */
static int expand_assigns(struct sh *sh, struct sh_node *n, char ***out)
{
    char **v = kzalloc(sizeof(char *) * (size_t)(n->nassigns + 1));
    for (int i = 0; i < n->nassigns; i++) {
        char *eq = strchr(n->assigns[i], '=');
        char *val;
        if (sh_expand_str(sh, eq + 1, EXP_ASSIGN, &val) < 0) { sh_free_strv(v); return -1; }
        size_t nl = (size_t)(eq - n->assigns[i]), vl = strlen(val);
        v[i] = kmalloc(nl + vl + 2);
        memcpy(v[i], n->assigns[i], nl + 1);
        memcpy(v[i] + nl + 1, val, vl + 1);
        kmfree(val);
    }
    *out = v;
    return 0;
}
static int set_assigns(struct sh *sh, char **a, int n, int flags)
{
    for (int i = 0; i < n; i++) {
        char *eq = strchr(a[i], '=');
        *eq = 0;
        int r = sh_setvar(sh, a[i], eq + 1, flags);
        if (r < 0) { sh_err(sh, "%s: is read only", a[i]); *eq = '='; return -1; }
        *eq = '=';
    }
    return 0;
}
static int is_special_builtin(const struct sh_builtin *b) { return b && (b->flags & BI_SPECIAL); }

static int fatal_error(struct sh *sh, int status)
{
    if (!sh->interactive) sh_exit(sh, status);
    return status;
}
static int run_function(struct sh *sh, struct sh_func *f, int argc, char **argv)
{
    char **savepos = sh->pos;
    int savenpos = sh->npos;
    sh->pos = 0;
    sh->npos = 0;
    sh_set_pos(sh, argc - 1, argv + 1);
    struct sh_node *body = sh_node_dup(f->body);   /* the function may redefine itself */
    sh->func_depth++;
    int save_loop = sh->loop_depth;
    sh->loop_depth = 0;
    sh_exec(sh, body);
    sh->loop_depth = save_loop;
    if (sh->ctl == CTL_RETURN) sh->ctl = CTL_NONE;
    pop_locals(sh);
    sh->func_depth--;
    sh_node_free(body);
    for (int i = 0; i < sh->npos; i++) kmfree(sh->pos[i]);
    kmfree(sh->pos);
    sh->pos = savepos;
    sh->npos = savenpos;
    return sh->status;
}
/* An external command: spawn it in the foreground (or as part of a job).
 * Returns the status (-1 + *pid when job is given: the caller waits). */
static int run_external(struct sh *sh, int argc, char **argv, char **envp, const struct proc_spawn_opts *o, int *pidout)
{
    (void)argc;
    int pid = proc_spawn(argv[0], argv, envp, o);
    if (pid < 0) {
        if (pid == -ENOENT) { sh_err(sh, "%s: not found", argv[0]); return 127; }
        if (pid == -EACCES || pid == -ENOEXEC || pid == -EISDIR) { sh_err(sh, "%s: Permission denied", argv[0]); return 126; }
        sh_err(sh, "%s: %s", argv[0], kstrerror(pid));
        return 126;
    }
    *pidout = pid;
    return -1;
}
static char *cmd_line_of(char **argv, int argc)
{
    struct sbuf b = {0};
    for (int i = 0; i < argc; i++) { if (i) sb_ch(&b, ' '); sb_str(&b, argv[i]); }
    return sb_take(&b);
}
static int exec_simple(struct sh *sh, struct sh_node *n)
{
    char **argv = 0, **asg = 0;
    sh->lineno = n->lineno;
    sh->cmdsub_status = 0;
    int argc = sh_expand_words(sh, n->words, n->nwords, &argv);
    if (argc < 0) return fatal_error(sh, 2);
    if (expand_assigns(sh, n, &asg) < 0) { sh_free_strv(argv); return fatal_error(sh, 2); }
    if (sh->opts & OPT_X) xtrace(sh, argv, argc, asg, n->nassigns);
    int status = 0;
    struct rsave sv[RSAVE_MAX];
    int nsv = 0;
    if (argc == 0) {
        if (apply_redirs(sh, n->redir, sv, &nsv)) { status = 2; goto out; }
        restore_redirs(sv, nsv);
        if (set_assigns(sh, asg, n->nassigns, 0)) { status = fatal_error(sh, 2); goto out; }
        status = sh->cmdsub_status;
        goto out;
    }
    const struct sh_builtin *bi = sh_find_builtin(argv[0]);
    struct sh_func *fn = (is_special_builtin(bi)) ? 0 : sh_findfunc(sh, argv[0]);
    if (is_special_builtin(bi)) {
        if (set_assigns(sh, asg, n->nassigns, 0)) { status = fatal_error(sh, 2); goto out; }
        int perm = !strcmp(argv[0], "exec") && argc == 1;
        if (apply_redirs(sh, n->redir, perm ? 0 : sv, &nsv)) { status = fatal_error(sh, 2); goto out; }
        status = bi->fn(sh, argc, argv);
        restore_redirs(sv, nsv);
        goto out;
    }
    if (fn || bi) {
        /* temporary assignments */
        struct sh_local *saved = 0;
        int save_depth = sh->func_depth;
        if (n->nassigns) {
            sh->func_depth = 1000 + save_depth;     /* a private scope for the saved values */
            for (int i = 0; i < n->nassigns; i++) {
                char *eq = strchr(asg[i], '=');
                *eq = 0;
                sh_local(sh, asg[i]);
                *eq = '=';
            }
            saved = sh->locals;
            sh->func_depth = save_depth;
            if (set_assigns(sh, asg, n->nassigns, V_EXPORT)) { status = 1; }
        }
        (void)saved;
        if (apply_redirs(sh, n->redir, sv, &nsv)) status = fatal_error(sh, 2);
        else {
            status = fn ? run_function(sh, fn, argc, argv) : bi->fn(sh, argc, argv);
            restore_redirs(sv, nsv);
        }
        if (n->nassigns) {
            int d = sh->func_depth;
            sh->func_depth = 1000 + save_depth;
            pop_locals(sh);
            sh->func_depth = d;
        }
        goto out;
    }
    /* external */
    if (apply_redirs(sh, n->redir, sv, &nsv)) { status = 2; goto out; }
    {
        char **envp = sh_build_env(sh, asg, n->nassigns);
        int jc = (sh->opts & OPT_M) && !sh->subshell;
        struct proc_spawn_opts o = { .fd_in = -1, .fd_out = -1, .fd_err = -1, .pgid = jc ? -1 : 0 };
        int pid = 0;
        status = run_external(sh, argc, argv, envp, &o, &pid);
        sh_free_strv(envp);
        if (status < 0) {
            char *cl = cmd_line_of(argv, argc);
            struct sh_job *j = job_new(sh, jc ? pid : sh->pgid, cl);
            kmfree(cl);
            if (!j) { int st; proc_wait(pid, &st, 0); status = sh_status_of(st); }
            else { j->fg = 1; job_add_pid(j, pid); status = sh_wait_job(sh, j); if (j->stopped) j->fg = 0; }
        }
        restore_redirs(sv, nsv);
    }
out:
    sh_free_strv(argv);
    sh_free_strv(asg);
    return status;
}

/* Is n a simple command running an external program (no shell state
 * needed)?  Then a pipeline spawns it directly. */
static int direct_external(struct sh *sh, struct sh_node *n, char ***argvp, int *argcp)
{
    if (n->type != N_CMD || n->nassigns || n->redir || !n->nwords) return 0;
    char **argv;
    int argc = sh_expand_words(sh, n->words, n->nwords, &argv);
    if (argc <= 0) { sh_free_strv(argv); return 0; }
    if (sh_find_builtin(argv[0]) || sh_findfunc(sh, argv[0])) { sh_free_strv(argv); return 0; }
    *argvp = argv;
    *argcp = argc;
    return 1;
}
static void cmd_text(struct sh_node *n, char *buf, size_t cap)
{
    buf[0] = 0;
    if (!n) return;
    if (n->type == N_CMD) {
        size_t o = 0;
        for (int i = 0; i < n->nwords && o + 2 < cap; i++) {
            if (i) buf[o++] = ' ';
            o += strlcpy(buf + o, n->words[i], cap - o);
            if (o >= cap) o = cap - 1;
        }
        buf[o] = 0;
    } else if (n->type == N_PIPE) {
        size_t o = 0;
        for (int i = 0; i < n->nkids && o + 4 < cap; i++) {
            if (i) o += strlcpy(buf + o, " | ", cap - o);
            if (o >= cap) break;
            cmd_text(n->kids[i], buf + o, cap - o);
            o += strlen(buf + o);
        }
    } else strlcpy(buf, n->type == N_SUBSHELL ? "( ... )" : n->type == N_GROUP ? "{ ... }" : "...", cap);
}
static int exec_pipeline(struct sh *sh, struct sh_node *n, int bg)
{
    int jc = (sh->opts & OPT_M) && !sh->subshell;
    int prev = -1, pgid = 0;
    char text[128];
    cmd_text(n, text, sizeof text);
    struct sh_job *j = job_new(sh, 0, text);
    if (!j) { sh_err(sh, "too many jobs"); return 1; }
    j->fg = !bg;
    for (int i = 0; i < n->nkids; i++) {
        int fds[2] = { -1, -1 };
        if (i < n->nkids - 1) {
            if (p_pipe(fds)) { sh_err(sh, "Cannot create pipe"); break; }
            proc_fd_cloexec(fds[0], 1);
            proc_fd_cloexec(fds[1], 1);
        }
        int in = prev;
        if (i == 0 && bg && !jc && !sh->interactive) {
            in = p_open("/dev/null", O_RDONLY, 0);
            if (in >= 0) proc_fd_cloexec(in, 1);
        }
        struct proc_spawn_opts o = { .fd_in = in, .fd_out = fds[1], .fd_err = -1, .pgid = jc ? (pgid ? pgid : -1) : 0 };
        char **argv;
        int argc, pid;
        if (direct_external(sh, n->kids[i], &argv, &argc)) {
            if (sh->opts & OPT_X) xtrace(sh, argv, argc, 0, 0);
            char **envp = sh_build_env(sh, 0, 0);
            int st = run_external(sh, argc, argv, envp, &o, &pid);
            sh_free_strv(envp);
            sh_free_strv(argv);
            if (st >= 0) pid = -1;
        } else {
            pid = spawn_sub(sh, n->kids[i], 0, &o);
        }
        if (i == 0 && bg && !jc && !sh->interactive && in >= 0) p_close(in);
        if (prev >= 0) p_close(prev);
        if (fds[1] >= 0) p_close(fds[1]);
        prev = fds[0];
        if (pid > 0) {
            if (!pgid) pgid = jc ? pid : sh->pgid;
            job_add_pid(j, pid);
        } else if (i == n->nkids - 1) {
            /* the last command failed to start: its status is 127/126 */
            j->st[j->npids] = 127 << 8;
            j->pids[j->npids] = 0;
            j->done[j->npids] = 1;
            j->npids++;
        }
    }
    if (prev >= 0) p_close(prev);
    j->pgid = pgid ? pgid : sh->pgid;
    if (!j->npids) { j->used = 0; return 127; }
    if (bg) {
        sh->lastbg = j->pids[j->npids - 1];
        sh->lastbg_done = 0;
        if (sh->interactive && !sh->subshell) p_dprintf(2, "[%d] %d\n", j->id, sh->lastbg);
        return 0;
    }
    int st = sh_wait_job(sh, j);
    if (j->stopped) j->fg = 0;
    return st;
}
static int exec_async(struct sh *sh, struct sh_node *a)
{
    if (a->type == N_PIPE && !a->bang) return exec_pipeline(sh, a, 1);
    struct sh_node pipe1 = { .type = N_PIPE, .lineno = a->lineno, .kids = &a, .nkids = 1 };
    return exec_pipeline(sh, &pipe1, 1);
}

static int case_match(struct sh *sh, const char *word, struct sh_node *item)
{
    for (int i = 0; i < item->nwords; i++) {
        char *pat;
        if (sh_expand_str(sh, item->words[i], EXP_PATTERN, &pat) < 0) return -1;
        int m = !sh_fnmatch(pat, word, 0);
        kmfree(pat);
        if (m) return 1;
    }
    return 0;
}
static int loop_ctl(struct sh *sh)
{
    /* after a body: 1 = leave the loop */
    if (sh->ctl == CTL_BREAK) {
        if (--sh->ctl_n <= 0) sh->ctl = CTL_NONE;
        return 1;
    }
    if (sh->ctl == CTL_CONTINUE) {
        if (--sh->ctl_n <= 0) { sh->ctl = CTL_NONE; return 0; }
        return 1;
    }
    return sh->ctl != CTL_NONE;
}
static void check_errexit(struct sh *sh, struct sh_node *n)
{
    if ((sh->opts & OPT_E) && sh->status && !sh->cond_depth && sh->ctl == CTL_NONE && !(n->type == N_PIPE && n->bang))
        sh_exit(sh, sh->status);
}
/* A function, eval, source or $(...) that calls itself without end: before
 * the stack runs out (SIGSEGV), say so and unwind to the top.  The command
 * line (or the script: a shell that is not interactive ends) stops there
 * with status 2; an interactive shell goes on with the next line. */
static int too_deep(struct sh *sh)
{
    sh_err(sh, "maximum nesting level exceeded (a function, eval, source or $(...) that calls itself?)");
    sh->status = 2;
    sh->ctl = CTL_ABORT;
    return 2;
}
int sh_exec(struct sh *sh, struct sh_node *n)
{
    if (!n || sh->ctl != CTL_NONE) return sh->status;
    if (p_stack_left() < SH_STACK_RESERVE) return too_deep(sh);
    int st = 0;
    struct rsave sv[RSAVE_MAX];
    int nsv = 0;
    if (p_signal_pending() && sh->trap_running == 0) sh_run_traps(sh);
    if (sh->opts & OPT_N) return 0;
    switch (n->type) {
    case N_CMD:
        st = exec_simple(sh, n);
        sh->status = st;
        check_errexit(sh, n);
        return st;
    case N_PIPE:
        if (n->nkids == 1 && !n->bang) { st = sh_exec(sh, n->kids[0]); break; }
        if (n->nkids == 1) {
            sh->cond_depth++;
            sh_exec(sh, n->kids[0]);
            sh->cond_depth--;
            st = !sh->status;
            sh->status = st;
            return st;
        }
        st = exec_pipeline(sh, n, 0);
        if (n->bang) st = !st;
        sh->status = st;
        check_errexit(sh, n);
        return st;
    case N_TIME: {
        uint64_t t0 = clock_ms();
        st = sh_exec(sh, n->a);
        uint64_t ms = clock_ms() - t0;
        p_dprintf(2, "\nreal\t%llum%llu.%03llus\nuser\t0m0.000s\nsys\t0m0.000s\n",
                  (unsigned long long)(ms / 60000), (unsigned long long)(ms / 1000 % 60), (unsigned long long)(ms % 1000));
        break; }
    case N_AND: case N_OR:
        sh->cond_depth++;
        sh_exec(sh, n->a);
        sh->cond_depth--;
        if (sh->ctl != CTL_NONE) return sh->status;
        if ((n->type == N_AND) == (sh->status == 0)) return sh_exec(sh, n->b);
        return sh->status;
    case N_SEQ:
        sh_exec(sh, n->a);
        if (sh->ctl != CTL_NONE) return sh->status;
        return sh_exec(sh, n->b);
    case N_ASYNC:
        st = exec_async(sh, n->a);
        break;
    case N_SUBSHELL: {
        struct proc_spawn_opts o = { .fd_in = -1, .fd_out = -1, .fd_err = -1 };
        if (apply_redirs(sh, n->redir, sv, &nsv)) { st = 2; break; }
        int pid = spawn_sub(sh, n->a, 0, &o);
        restore_redirs(sv, nsv);
        if (pid < 0) { st = 2; break; }
        struct sh_job *j = job_new(sh, sh->pgid, "( ... )");
        if (j) { j->fg = 1; job_add_pid(j, pid); st = sh_wait_job(sh, j); }
        else { int w; proc_wait(pid, &w, 0); st = sh_status_of(w); }
        sh->status = st;
        check_errexit(sh, n);
        return st; }
    case N_GROUP:
        if (apply_redirs(sh, n->redir, sv, &nsv)) { st = 2; break; }
        st = sh_exec(sh, n->a);
        restore_redirs(sv, nsv);
        return st;
    case N_IF:
        if (apply_redirs(sh, n->redir, sv, &nsv)) { st = 2; break; }
        sh->cond_depth++;
        sh_exec(sh, n->a);
        sh->cond_depth--;
        if (sh->ctl == CTL_NONE) {
            if (sh->status == 0) st = sh_exec(sh, n->b);
            else if (n->c) st = sh_exec(sh, n->c);
            else st = 0;
        } else st = sh->status;
        restore_redirs(sv, nsv);
        break;
    case N_WHILE: case N_UNTIL:
        if (apply_redirs(sh, n->redir, sv, &nsv)) { st = 2; break; }
        sh->loop_depth++;
        st = 0;
        for (;;) {
            sh->cond_depth++;
            sh_exec(sh, n->a);
            sh->cond_depth--;
            if (sh->ctl != CTL_NONE) { if (loop_ctl(sh)) break; continue; }
            if ((sh->status == 0) != (n->type == N_WHILE)) break;
            st = sh_exec(sh, n->b);
            st = sh->status;
            if (sh->ctl != CTL_NONE && loop_ctl(sh)) break;
            task_yield();
        }
        sh->loop_depth--;
        restore_redirs(sv, nsv);
        break;
    case N_FOR: {
        if (apply_redirs(sh, n->redir, sv, &nsv)) { st = 2; break; }
        char **items;
        int ni;
        sh->lineno = n->lineno;
        if (n->nwords < 0) {
            items = kmalloc(sizeof(char *) * (size_t)(sh->npos + 1));
            for (int i = 0; i < sh->npos; i++) items[i] = kstrdup(sh->pos[i]);
            items[sh->npos] = 0;
            ni = sh->npos;
        } else {
            ni = sh_expand_words(sh, n->words, n->nwords, &items);
            if (ni < 0) { restore_redirs(sv, nsv); st = fatal_error(sh, 2); break; }
        }
        sh->loop_depth++;
        st = 0;
        for (int i = 0; i < ni; i++) {
            if (sh_setvar(sh, n->name, items[i], 0) < 0) { sh_err(sh, "%s: is read only", n->name); st = fatal_error(sh, 2); break; }
            sh_exec(sh, n->a);
            st = sh->status;
            if (sh->ctl != CTL_NONE && loop_ctl(sh)) break;
        }
        sh->loop_depth--;
        sh_free_strv(items);
        restore_redirs(sv, nsv);
        break; }
    case N_CASE: {
        if (apply_redirs(sh, n->redir, sv, &nsv)) { st = 2; break; }
        char *word;
        sh->lineno = n->lineno;
        if (sh_expand_str(sh, n->words[0], 0, &word) < 0) { restore_redirs(sv, nsv); st = fatal_error(sh, 2); break; }
        st = 0;
        for (int i = 0; i < n->nkids; i++) {
            int m = case_match(sh, word, n->kids[i]);
            if (m < 0) { st = fatal_error(sh, 2); break; }
            if (m) { st = n->kids[i]->a ? sh_exec(sh, n->kids[i]->a) : 0; break; }
        }
        kmfree(word);
        restore_redirs(sv, nsv);
        break; }
    case N_FUNC: {
        struct sh_func *f = sh_findfunc(sh, n->name);
        if (!f) {
            f = kzalloc(sizeof *f);
            f->name = kstrdup(n->name);
            f->next = sh->funcs;
            sh->funcs = f;
        } else sh_node_free(f->body);
        f->body = sh_node_dup(n->a);
        st = 0;
        break; }
    default:
        st = 0;
    }
    sh->status = st;
    return st;
}

/* ------------------------------------------------------ running sources */
static void syntax_error(struct sh *sh, struct sh_parser *p)
{
    int save = sh->lineno;
    sh->lineno = p->lineno;
    sh_err(sh, "Syntax error: %s", p->errmsg);
    sh->lineno = save;
}
int sh_run_string(struct sh *sh, const char *src, int len, int lineno)
{
    struct sh_parser p;
    sh_parser_init(&p, sh, src, len, lineno);
    for (;;) {
        struct sh_node *n;
        int r = sh_parse_next(&p, &n);
        if (r == 0) break;
        if (r < 0) {
            syntax_error(sh, &p);
            sh->status = 2;
            sh_parser_free(&p);
            if (!sh->interactive) sh_exit(sh, 2);
            return 2;
        }
        if (sh->opts & OPT_V) p_write(2, src, (size_t)len);
        sh_exec(sh, n);
        sh_node_free(n);
        if (sh->ctl == CTL_EXIT) break;
        if ((sh->ctl == CTL_BREAK || sh->ctl == CTL_CONTINUE) && !sh->loop_depth) sh->ctl = CTL_NONE;
        if (sh->ctl == CTL_RETURN && !sh->func_depth && !sh->in_dot) sh->ctl = CTL_NONE;
        if (sh->ctl != CTL_NONE) break;
        sh_check_jobs(sh, 0);
    }
    sh_parser_free(&p);
    return sh->status;
}
int sh_run_file(struct sh *sh, const char *path, int must_exist)
{
    char abs[VFS_PATH_MAX];
    char *data;
    size_t n;
    int e = p_abspath(path, abs, sizeof abs);
    if (!e) e = vfs_read_all(abs, (void **)&data, &n, 64u << 20);
    if (e) {
        if (must_exist) { sh_err(sh, "cannot open %s: %s", path, errtext(e)); return -1; }
        return 0;
    }
    int save = sh->lineno;
    sh_run_string(sh, data, (int)n, 1);
    sh->lineno = save;
    kmfree(data);
    return sh->status;
}

void sh_run_traps(struct sh *sh)
{
    int s;
    while ((s = proc_sig_take()) > 0) {
        if (s < 32 && sh->traps[s] && sh->traps[s][0]) {
            int save = sh->status, savectl = sh->ctl;
            sh->trap_running++;
            sh->ctl = CTL_NONE;
            sh_run_string(sh, sh->traps[s], (int)strlen(sh->traps[s]), sh->lineno);
            sh->trap_running--;
            if (sh->ctl == CTL_NONE) sh->ctl = savectl;
            sh->status = save;
        }
    }
}
void sh_exit(struct sh *sh, int status)
{
    if (sh->traps[0] && sh->traps[0][0] && !sh->exiting) {
        sh->exiting = 1;
        char *t = sh->traps[0];
        sh->traps[0] = 0;
        sh->ctl = CTL_NONE;
        sh->status = status;
        sh_run_string(sh, t, (int)strlen(t), sh->lineno);
        kmfree(t);
        if (sh->ctl == CTL_EXIT) status = sh->status;
    }
    if (!sh->subshell) {
        for (int i = 0; i < JOB_MAX; i++)        /* the terminal is going: hang up our jobs */
            if (sh->jobs[i].used && sh->interactive) proc_kill(-sh->jobs[i].pgid, SIGHUP), proc_kill(-sh->jobs[i].pgid, SIGCONT);
    }
    p_exit(status & 0xFF);
}

/* ------------------------------------------------------------------ main */
void sh_prompt(struct sh *sh, const char *ps, char *out, size_t cap)
{
    struct sbuf b = {0};
    for (const char *s = ps; *s; s++) {
        if (*s != '\\' || !s[1]) { sb_ch(&b, *s); continue; }
        s++;
        char t[VFS_PATH_MAX];
        switch (*s) {
        case 'u': { const char *u = sh_getvar(sh, "USER"); sb_str(&b, u ? u : "user"); break; }
        case 'h': case 'H': {
            char *h; size_t n;
            if (!vfs_read_all("/etc/hostname", (void **)&h, &n, 256)) {
                for (size_t i = 0; i < n; i++) if (h[i] == '\n' || (*s == 'h' && h[i] == '.')) { h[i] = 0; break; }
                sb_str(&b, h);
                kmfree(h);
            } else sb_str(&b, "devios");
            break; }
        case 'w': case 'W': {
            p_getcwd(t, sizeof t);
            const char *home = sh_getvar(sh, "HOME");
            size_t hl = home ? strlen(home) : 0;
            if (*s == 'W') { const char *sl = strrchr(t, '/'); sb_str(&b, !strcmp(t, "/") ? "/" : home && !strcmp(t, home) ? "~" : sl + 1); }
            else if (hl > 1 && !strncmp(t, home, hl) && (t[hl] == '/' || !t[hl])) { sb_ch(&b, '~'); sb_str(&b, t + hl); }
            else sb_str(&b, t);
            break; }
        case '$': sb_ch(&b, '$'); break;
        case 'n': sb_ch(&b, '\n'); break;
        case 'e': sb_ch(&b, 27); break;
        case '[': case ']': break;
        case '\\': sb_ch(&b, '\\'); break;
        default: sb_ch(&b, '\\'); sb_ch(&b, *s);
        }
    }
    char *s = sb_take(&b), *x = 0;
    if (sh_expand_str(sh, s, EXP_HEREDOC, &x) == 0) { strlcpy(out, x, cap); kmfree(x); }
    else strlcpy(out, s, cap);
    kmfree(s);
}
static int set_option(struct sh *sh, const char *name, int on)
{
    static const struct { const char *n; int bit; } o[] = {
        { "errexit", OPT_E }, { "nounset", OPT_U }, { "xtrace", OPT_X }, { "noglob", OPT_F }, { "verbose", OPT_V },
        { "noclobber", OPT_C }, { "noexec", OPT_N }, { "monitor", OPT_M }, { "allexport", 0x100 }, { 0, 0 } };
    for (int i = 0; o[i].n; i++) if (!strcmp(o[i].n, name)) { if (on) sh->opts |= o[i].bit; else sh->opts &= ~o[i].bit; return 0; }
    return -1;
}
int sh_set_flags(struct sh *sh, const char *arg)
{
    int on = arg[0] == '-';
    for (const char *s = arg + 1; *s; s++) {
        int bit = 0;
        switch (*s) {
        case 'e': bit = OPT_E; break; case 'u': bit = OPT_U; break; case 'x': bit = OPT_X; break;
        case 'f': bit = OPT_F; break; case 'v': bit = OPT_V; break; case 'C': bit = OPT_C; break;
        case 'n': bit = OPT_N; break; case 'm': bit = OPT_M; break; case 'a': bit = 0x100; break;
        case 'i': case 's': case 'l': continue;
        default: return *s;
        }
        if (on) sh->opts |= bit; else sh->opts &= ~bit;
    }
    return 0;
}
int sh_set_named(struct sh *sh, const char *name, int on) { return set_option(sh, name, on); }

static void import_env(struct sh *sh)
{
    char **env = p_environ();
    for (int i = 0; env && env[i]; i++) {
        char *eq = strchr(env[i], '=');
        if (!eq) continue;
        char name[128];
        size_t nl = (size_t)(eq - env[i]);
        if (nl >= sizeof name || !sh_valid_name(env[i], (int)nl)) continue;
        memcpy(name, env[i], nl);
        name[nl] = 0;
        sh_setvar(sh, name, eq + 1, V_EXPORT);
    }
}
static void interactive_loop(struct sh *sh)
{
    sh->opts |= OPT_M;
    sh->pgid = p_getpid();
    p_setpgid(0, sh->pgid);
    if (sh->tty_fd >= 0) p_tcsetpgrp(sh->tty_fd, sh->pgid);
    proc_signal(SIGINT, PROC_SIG_IGN);
    proc_signal(SIGQUIT, PROC_SIG_IGN);
    proc_signal(SIGTSTP, PROC_SIG_IGN);
    proc_signal(SIGTERM, PROC_SIG_IGN);
    proc_sig_children_default(1u << SIGINT | 1u << SIGQUIT | 1u << SIGTSTP | 1u << SIGTERM);
    sh_hist_load(sh);
    int lineno = 1;
    for (;;) {
        sh_check_jobs(sh, 1);
        sh_run_traps(sh);
        char prompt[512];
        const char *ps1 = sh_getvar(sh, "PS1");
        sh_prompt(sh, ps1 ? ps1 : "$ ", prompt, sizeof prompt);
        struct sbuf src = {0};
        char *line;
        int r = sh_readline(sh, prompt, &line, 0);
        if (r == -1) { kmfree(src.s); p_write(2, "\n", 1); sh_exit(sh, sh->status); }
        if (r == -2) { sh->status = 130; continue; }
        sb_str(&src, line);
        sb_ch(&src, '\n');
        kmfree(line);
        /* more lines while the input is incomplete */
        for (;;) {
            struct sh_parser p;
            sh_parser_init(&p, sh, src.s, src.n, lineno);
            struct sh_node *n;
            int rr, incomplete = 0, bad = 0;
            while ((rr = sh_parse_next(&p, &n)) > 0) sh_node_free(n);
            if (rr < 0) { if (p.err == 2) incomplete = 1; else { bad = 1; syntax_error(sh, &p); } }
            sh_parser_free(&p);
            if (bad) { sh->status = 2; kmfree(src.s); src.s = 0; src.n = 0; break; }
            if (!incomplete) break;
            const char *ps2 = sh_getvar(sh, "PS2");
            sh_prompt(sh, ps2 ? ps2 : "> ", prompt, sizeof prompt);
            r = sh_readline(sh, prompt, &line, 1);
            if (r == -1) {
                sh_err(sh, "Syntax error: end of file unexpected");
                sh->status = 2;
                kmfree(src.s); src.s = 0; src.n = 0;
                break;
            }
            if (r == -2) { kmfree(src.s); src.s = 0; src.n = 0; sh->status = 130; break; }
            sb_str(&src, line);
            sb_ch(&src, '\n');
            kmfree(line);
        }
        if (!src.s) continue;
        char *h = kstrndup(src.s, (size_t)(src.n > 0 ? src.n - 1 : 0));
        sh_hist_add(sh, h);
        kmfree(h);
        if (sh->ctl == CTL_ABORT) sh->ctl = CTL_NONE;   /* left over from a profile */
        sh_run_string(sh, src.s, src.n, lineno);
        for (int i = 0; i < src.n; i++) if (src.s[i] == '\n') lineno++;
        kmfree(src.s);
        if (sh->ctl == CTL_EXIT) sh_exit(sh, sh->status);
        sh->ctl = CTL_NONE;
    }
}
int sh_main(int argc, char **argv)
{
    struct sh *sh = kzalloc(sizeof *sh);
    if (!sh) return 2;
    sh->tty_fd = -1;
    sh->pgid = p_getpgrp();
    sh->pid = p_getpid();
    import_env(sh);
    char cwd[VFS_PATH_MAX];
    p_getcwd(cwd, sizeof cwd);
    sh_setvar(sh, "PWD", cwd, V_EXPORT);
    if (!sh_getvar(sh, "PS2")) sh_setvar(sh, "PS2", "> ", 0);
    if (!sh_getvar(sh, "PS4")) sh_setvar(sh, "PS4", "+ ", 0);
    if (!sh_getvar(sh, "PATH")) sh_setvar(sh, "PATH", "/bin:/usr/bin", V_EXPORT);
    sh_setvar(sh, "OPTIND", "1", 0);
    char t[16];
    ksnprintf(t, sizeof t, "%d", p_getppid());
    sh_setvar(sh, "PPID", t, 0);
    sh_setvar(sh, "IFS", " \t\n", 0);
    sh->arg0 = kstrdup(argv[0] ? argv[0] : "sh");
    int i = 1, force_i = 0, read_stdin = 0;
    const char *cmd = 0;
    sh->login = argv[0] && argv[0][0] == '-';
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--") || !strcmp(a, "-")) { i++; break; }
        if ((a[0] != '-' && a[0] != '+') || !a[1]) break;
        if (!strcmp(a, "-o") || !strcmp(a, "+o")) {
            if (i + 1 < argc && set_option(sh, argv[i + 1], a[0] == '-')) { p_dprintf(2, "sh: Illegal option -o %s\n", argv[i + 1]); return 2; }
            i++;
            continue;
        }
        for (const char *s = a + 1; *s; s++) {
            if (*s == 'c') cmd = "";
            else if (*s == 'i') force_i = 1;
            else if (*s == 's') read_stdin = 1;
            else if (*s == 'l') sh->login = 1;
            else {
                char f[3] = { a[0], *s, 0 };
                if (sh_set_flags(sh, f)) { p_dprintf(2, "sh: Illegal option %s\n", f); return 2; }
            }
        }
    }
    if (cmd) {
        if (i >= argc) { p_dprintf(2, "sh: -c requires an argument\n"); return 2; }
        cmd = argv[i++];
        if (i < argc) { kmfree(sh->arg0); sh->arg0 = kstrdup(argv[i++]); }
        sh_set_pos(sh, argc - i, argv + i);
        sh_run_string(sh, cmd, (int)strlen(cmd), 1);
        sh_exit(sh, sh->status);
    }
    if (i < argc && !read_stdin) {
        kmfree(sh->arg0);
        sh->arg0 = kstrdup(argv[i]);
        sh_set_pos(sh, argc - i - 1, argv + i + 1);
        sh->lineno = 0;
        int r = sh_run_file(sh, argv[i], 1);
        if (r < 0) sh_exit(sh, 2);
        sh_exit(sh, sh->status);
    }
    sh_set_pos(sh, argc - i, argv + i);
    sh->interactive = force_i || (p_isatty(0) && p_isatty(2));
    if (sh->interactive) {
        sh->tty_fd = p_isatty(0) ? 0 : -1;
        if (!sh_getvar(sh, "PS1")) sh_setvar(sh, "PS1", "$ ", 0);
        if (sh->login) {
            sh_run_file(sh, "/etc/profile", 0);
            const char *home = sh_getvar(sh, "HOME");
            if (home) { char pf[VFS_PATH_MAX]; ksnprintf(pf, sizeof pf, "%s/.profile", home); sh_run_file(sh, pf, 0); }
        }
        const char *env = sh_getvar(sh, "ENV");
        if (env) { char *x; if (!sh_expand_str(sh, env, 0, &x)) { sh_run_file(sh, x, 0); kmfree(x); } }
        interactive_loop(sh);
    }
    /* commands from a pipe or file on stdin */
    struct sbuf src = {0};
    char buf[4096];
    for (;;) {
        ssize_t n = p_read(0, buf, sizeof buf);
        if (n == -EINTR) continue;
        if (n <= 0) break;
        sb_add(&src, buf, (int)n);
    }
    if (src.s) sh_run_string(sh, src.s, src.n, 1);
    kmfree(src.s);
    sh_exit(sh, sh->status);
}
