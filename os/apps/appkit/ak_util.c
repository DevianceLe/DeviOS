/* ak_util.c -- text, files and child processes (appkit.h) */
#include "appkit.h"

int out_broken, not_started, fence_waits;
volatile int stop_asked;

static int said_keep;
static char *said_buf;
static size_t said_n, said_cap;
static void vsay(const char *pre, const char *fmt, va_list ap)
{
    char b[2048];
    int n = (int)strlcpy(b, pre, sizeof b);
    n += kvsnprintf(b + n, sizeof b - 1 - (size_t)n, fmt, ap);
    if (n > (int)sizeof b - 2) n = (int)sizeof b - 2;
    for (int i = 0; i < n; i++) if ((unsigned char)b[i] < 32 && b[i] != '\t') b[i] = ' ';
    b[n++] = '\n';
    if (said_keep) {                                     /* a copy as well (said_copy) */
        if (said_n + (size_t)n + 1 > said_cap) {
            size_t c = (said_n + (size_t)n + 1) * 2;
            char *m = krealloc(said_buf, c);
            if (m) { said_buf = m; said_cap = c; }
        }
        if (said_n + (size_t)n + 1 <= said_cap) { memcpy(said_buf + said_n, b, (size_t)n); said_n += (size_t)n; said_buf[said_n] = 0; }
    }
    if (!out_broken && dv_write(1, b, (size_t)n) < 0) out_broken = 1;
}
void said_copy(int on) { said_keep = on; if (on) { said_n = 0; if (said_buf) said_buf[0] = 0; } }
const char *said_text(size_t *n) { if (n) *n = said_n; return said_buf ? said_buf : ""; }
void say(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsay("", fmt, ap);
    va_end(ap);
}
int fail(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsay("result failed ", fmt, ap);
    va_end(ap);
    return 1;
}

const char *env_or(const char *name, const char *dflt) { const char *v = dv_getenv(name); return v && *v ? v : dflt; }
static const char *join(const char *a, const char *b)
{
    static char s[8][P_MAX];
    static int k;
    char *o = s[k++ & 7];
    ksnprintf(o, P_MAX, "%s%s", a, b);
    return o;
}
const char *kit(const char *rel) { return join(env_or("APPKIT_LIB", "/usr/lib/appkit/"), rel); }
const char *root(const char *path) { return join(env_or("APPKIT_ROOT", ""), path); }

char *rd(const char *path, size_t *len)
{
    void *d;
    size_t n;
    if (vfs_read_all(path, &d, &n, 16 * 1024 * 1024)) return 0;
    if (len) *len = n;
    return d;
}

int wr(const char *path, const void *data, size_t len, int mode)
{
    char tmp[P_MAX + 8];
    ksnprintf(tmp, sizeof tmp, "%s.new", path);
    dv_unlink(tmp);
    int e = vfs_write_all(tmp, data, len);
    if (!e) e = (int)dv_syscall(90, (long)tmp, mode, 0, 0, 0, 0);
    if (!e) e = dv_rename(tmp, path);
    if (e) dv_unlink(tmp);
    return e;
}

int copy_file(const char *from, const char *to, int mode)
{
    size_t n;
    char *d = is_file(from) ? rd(from, &n) : 0;          /* not through a link: that would be somebody else's file */
    if (!d) return -ENOENT;
    int e = wr(to, d, n, mode);
    kmfree(d);
    return e;
}

/* In a program vfs_realpath() and getcwd only tidy the text and follow no link, so this goes from folder to folder */
int real_path(const char *path, char *out, size_t cap)
{
    char todo[P_MAX], ln[P_MAX], rest[P_MAX], *s = todo;
    struct vfs_stat st;
    size_t n = 0;
    int e, hops = 0;
    if (path[0] != '/' || strlcpy(todo, path, sizeof todo) >= sizeof todo) return -ENAMETOOLONG;
    out[0] = 0;
    for (;;) {
        while (*s == '/') s++;
        size_t l = 0, was = n;
        while (s[l] && s[l] != '/') l++;
        if (!l) break;
        if (l == 1 && s[0] == '.') { s++; continue; }
        if (l == 2 && s[0] == '.' && s[1] == '.') { while (n && out[--n] != '/'); out[n] = 0; s += 2; continue; }
        if (n + l + 2 > cap) return -ENAMETOOLONG;
        out[n++] = '/';
        memcpy(out + n, s, l);
        out[n += l] = 0;
        s += l;
        if ((e = vfs_lstat(out, &st))) return e;
        if ((st.mode & S_IFMT) != S_IFLNK) continue;
        long k = dv_syscall(89, (long)out, (long)ln, sizeof ln - 1, 0, 0, 0);
        if (k <= 0) return k < 0 ? (int)k : -ENOENT;
        ln[k] = 0;
        if (++hops > 16) return -ELOOP;
        strlcpy(rest, s, sizeof rest);
        if (ksnprintf(todo, sizeof todo, "%s%s", ln, rest) >= (int)sizeof todo) return -ENAMETOOLONG;
        s = todo;
        n = ln[0] == '/' ? 0 : was;
        out[n] = 0;
    }
    if (!n) strlcpy(out, "/", cap);
    return 0;
}
/* 1: path is there, is no link and leads through none.  A project that came from elsewhere can bring links among its builds; what is
 * emptied, copied, put back or shown to the app there would be the owner's */
int no_link(const char *path) { char r[P_MAX]; return !real_path(path, r, sizeof r) && !strcmp(path, r); }
int real_dir(const char *path, char *out, size_t cap) { int e = real_path(path, out, cap); return e ? e : is_dir(out) ? 0 : -ENOTDIR; }
int is_dir(const char *path) { struct vfs_stat st; return !vfs_stat(path, &st) && S_ISDIR(st.mode); }
int is_file(const char *path) { struct vfs_stat st; return !vfs_lstat(path, &st) && (st.mode & S_IFMT) == S_IFREG; }

const char *data_dir(const char *id)
{
    static char d[P_MAX];
    ksnprintf(d, sizeof d, "%s/.local/share/my-%s", env_or("HOME", "/home/user"), id);
    return d;
}

static int by_name(const void *a, const void *b) { return strcmp(a, b); }
int list_dir(const char *path, char (*names)[64], int max)
{
    int err, n = 0;
    vfs_file *d = vfs_open(path, O_RDONLY, 0, &err);
    struct vfs_dirent de;
    if (!d) return 0;
    while (n < max && vfs_readdir(d, &de) > 0)
        if (de.name[0] != '.' && strlen(de.name) < 64) strlcpy(names[n++], de.name, 64);
    vfs_close(d);
    kqsort(names, (size_t)n, 64, by_name);
    return n;
}

/* our own folders only, dot files too; links are taken away and not followed, path itself neither */
void rm_tree(const char *path)
{
    struct vfs_stat st;
    struct vfs_dirent de;
    char (*v)[256], f[P_MAX];
    int err, n, gone;
    if (vfs_lstat(path, &st)) return;
    if (!S_ISDIR(st.mode)) { dv_unlink(path); return; }
    if (!(v = kmalloc(64 * 256))) return;
    do {                                                 /* 64 at a time, until none is left or none goes */
        vfs_file *d = vfs_open(path, O_RDONLY, 0, &err);
        n = gone = 0;
        while (d && n < 64 && vfs_readdir(d, &de) > 0) if (strcmp(de.name, ".") && strcmp(de.name, "..")) strlcpy(v[n++], de.name, 256);
        if (d) vfs_close(d);
        for (int i = 0; i < n; i++) {
            if (ksnprintf(f, sizeof f, "%s/%s", path, v[i]) >= (int)sizeof f || vfs_lstat(f, &st)) continue;
            if (S_ISDIR(st.mode)) rm_tree(f);
            else dv_unlink(f);
            gone += vfs_lstat(f, &st) != 0;
        }
    } while (gone);
    kmfree(v);
    vfs_rmdir(path);
}

int child_wait(int pid, int nohang, int *status)
{
    int st = 0;
    long r;
    do r = dv_syscall(61, pid, (long)&st, nohang ? 1 : 0, 0, 0, 0); while (r == -EINTR && !stop_asked);
    if (r == pid && status) *status = st;
    return r == pid || r == -ECHILD;
}

#define FENCE_NEW_S 95                                  /* right after an update brought the fence nothing starts for 90 s (docs/fence.md) */
/* The child says through a third pipe why it could not become the program; that one closes when it has.  fence 2: it waits
 * for the fence, for as long as somebody waits for it */
int child_start(struct child *c, char *const argv[], char *const envp[], const char *cwd, struct dvf_policy *f, int in)
{
    static char *const none[] = { "PATH=/usr/bin:/bin", "HOME=/", 0 };      /* without a HOME Python looks into /etc/passwd */
    struct { int fence, e; } why = { 0, 0 };
    int p[2], r[2], s[2], e, me = (int)dv_syscall(39, 0, 0, 0, 0, 0, 0);
    if ((e = dv_pipe2(p, DV_O_CLOEXEC)) < 0) return not_started = 1, fail("%s cannot be started: %s", argv[0], kstrerror(e));
    if ((e = dv_pipe2(r, DV_O_CLOEXEC)) < 0) { dv_close(p[0]); dv_close(p[1]); return not_started = 1, fail("%s cannot be started: %s", argv[0], kstrerror(e)); }
    if ((e = dv_pipe2(s, DV_O_CLOEXEC)) < 0) s[0] = s[1] = -1;
    int pid = s[0] < 0 ? e : (int)dv_syscall(57, 0, 0, 0, 0, 0, 0);
    if (!pid) {
        if (in < 0) in = dv_open("/dev/null", 0, 0);
        dv_syscall(109, 0, 0, 0, 0, 0, 0);                  /* its own process group */
        dv_syscall(33, in, 0, 0, 0, 0, 0);
        dv_syscall(33, p[1], 1, 0, 0, 0, 0);
        dv_syscall(33, p[1], 2, 0, 0, 0, 0);
        if (cwd) dv_syscall(80, (long)cwd, 0, 0, 0, 0, 0);
        if (f) f->report_fd = r[1];
        for (int i = 0; f && (why.e = fence_enter(f)) == -EAGAIN && fence_waits && i < FENCE_NEW_S && dv_syscall(110, 0, 0, 0, 0, 0, 0) == me; i++) {
            why.fence = 2;
            if (!i) dv_write(s[1], &why, sizeof why);
            dv_sleep_ms(1000);
        }
        why.fence = why.e != 0;
        if (!why.e) why.e = (int)dv_syscall(59, (long)argv[0], (long)argv, (long)(envp ? envp : none), 0, 0, 0);
        dv_write(s[1], &why, sizeof why);
        dv_exit_group(127);
    }
    dv_close(p[1]);
    dv_close(r[1]);
    if (s[1] >= 0) dv_close(s[1]);
    long n = 0;
    while (pid > 0) {
        n = dv_read(s[0], &why, sizeof why);
        if (n == (long)sizeof why && why.fence == 2) say("note the fence around apps was just renewed: this waits until it is ready");
        else if (n != -EINTR) break;
        else if (stop_asked) { dv_kill(pid, 9); why.fence = 0; why.e = -EINTR; n = sizeof why; break; }
    }
    if (s[0] >= 0) dv_close(s[0]);
    if (pid > 0 && n != (long)sizeof why) {
        dv_syscall(72, r[0], 4 /* F_SETFL */, 04000 /* O_NONBLOCK */, 0, 0, 0);
        c->pid = pid;
        c->fd = p[0];
        c->rep = r[0];
        return 0;
    }
    dv_close(p[0]);
    dv_close(r[0]);
    if (pid > 0) child_wait(pid, 0, 0);
    not_started = 1;
    if (why.fence) return fail("nothing was started: %s", fence_why(why.e));
    return fail("%s cannot be started: %s", argv[0], kstrerror(pid < 0 ? pid : why.e));
}

void lines_add(struct lines *l, const char *s, size_t n, void (*fn)(void *arg, char *line), void *arg)
{
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '\n' || l->n == sizeof l->b - 1) { l->b[l->n] = 0; l->n = 0; fn(arg, l->b); if (s[i] == '\n') continue; }
        l->b[l->n++] = s[i];
    }
}
void lines_end(struct lines *l, void (*fn)(void *arg, char *line), void *arg)
{
    if (!l->n) return;
    l->b[l->n] = 0;
    l->n = 0;
    fn(arg, l->b);
}

static void report(void *arg, char *l) { (void)arg; fence_line(l); }
void child_reports(struct child *c, struct lines *l)
{
    char b[1024];
    long r;
    while (c->rep >= 0 && (r = dv_read(c->rep, b, sizeof b)) > 0) lines_add(l, b, (size_t)r, report, 0);
}

int run_collect(char *const argv[], const char *cwd, struct dvf_policy *f, char **out)
{
    struct child c;
    struct lines rep = { { 0 }, 0 };
    size_t n = 0, cap = 16384;
    char *b = kmalloc(cap + 1);
    int st = 0;
    *out = 0;
    if (!b || child_start(&c, argv, 0, cwd, f, -1)) { kmfree(b); return 127; }
    for (;;) {
        char t[4096];
        long r = dv_read(c.fd, t, sizeof t);
        if (r == -EINTR && !stop_asked) continue;
        if (r <= 0) break;
        if (n + (size_t)r > cap && cap < 256 * 1024) { char *m = krealloc(b, cap * 2 + 1); if (m) { b = m; cap *= 2; } }
        if (n + (size_t)r > cap) r = (long)(cap - n);       /* the first 256 KB say enough */
        memcpy(b + n, t, (size_t)r);
        n += (size_t)r;
    }
    dv_close(c.fd);
    if (stop_asked) dv_kill(-c.pid, 9);
    child_wait(c.pid, 0, &st);
    child_reports(&c, &rep);
    dv_close(c.rep);
    b[n] = 0;
    *out = b;
    return st & 127 ? 128 + (st & 127) : st >> 8 & 255;
}

__asm__(".text\n.globl ak_sigret\nak_sigret:\n\tmovq $15, %rax\n\tsyscall\n");
void ak_sigret(void);
static void on_stop(int sig) { (void)sig; stop_asked = 1; }
void catch_stop(void)
{
    struct { void (*fn)(int); unsigned long flags; void (*rest)(void); unsigned long mask; } sa = { on_stop, 0x04000000, ak_sigret, 0 };
    dv_syscall(13, 15, (long)&sa, 0, 8, 0, 0);
    dv_syscall(13, 2, (long)&sa, 0, 8, 0, 0);
    dv_syscall(13, 1, (long)&sa, 0, 8, 0, 0);
    sa.fn = (void (*)(int))1;                               /* SIGPIPE: ignored, writes say EPIPE */
    dv_syscall(13, 13, (long)&sa, 0, 8, 0, 0);
}
