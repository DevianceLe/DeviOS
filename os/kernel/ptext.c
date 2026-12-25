/* ptext.c -- text files and command files in /proc (ptext.h).  Provider. */
#include "klib.h"
#include "vfs.h"
#include "task.h"
#include "module.h"
#include "ptext.h"

struct ptext {
    struct ptext_file *f;
    char *b;
    size_t n, cap;
    uint64_t base;                      /* the file position the text starts at: after the command written last */
    int made, rc;                       /* the text is there; the command's result, told where the text ends */
    int running, closed;                /* own_task: cmd() is at work; the file was closed meanwhile */
    char *line;
};

void ptext_printf(struct ptext *t, const char *fmt, ...)
{
    for (int again = 0; again < 2; again++) {
        size_t room = t->cap - t->n;
        __builtin_va_list ap;
        __builtin_va_start(ap, fmt);
        int l = kvsnprintf(t->b + t->n, room, fmt, ap);
        __builtin_va_end(ap);
        if ((size_t)l < room) { t->n += (size_t)l; return; }
        size_t cap = t->cap * 2 + (size_t)l + 512;
        char *b = krealloc(t->b, cap);
        if (!b) return;                 /* no memory: the text ends here */
        t->b = b;
        t->cap = cap;
    }
}

int ptext_words(char *line, char **word, int max)
{
    int n = 0;
    while (n < max && *line) {
        word[n++] = line;
        char *e = n < max ? strchr(line, ' ') : 0;
        if (e) *e++ = 0;
        line = e ? e : line + strlen(line);
    }
    for (int i = n; i < max; i++) word[i] = line;
    return n;
}

static void *pt_open(void *ctx, int flags, int *err)
{
    (void)flags;
    struct ptext *t = kzalloc(sizeof *t);
    if (!t) { *err = -ENOMEM; return 0; }
    t->f = ctx;
    return t;
}
static void pt_close(void *ctx)
{
    struct ptext *t = ctx;
    if (t->running) { t->closed = 1; return; }       /* pt_task frees it */
    kmfree(t->line);
    kmfree(t->b);
    kmfree(t);
}
static ssize_t pt_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)flags;
    struct ptext *t = ctx;
    if (t->running) return -EAGAIN;
    if (!t->made) {
        t->made = 1;
        if (t->f->text) t->f->text(t);
    }
    if (off < t->base || off - t->base >= t->n) return t->rc;
    off -= t->base;
    if (n > t->n - off) n = t->n - (size_t)off;
    memcpy(buf, t->b + off, n);
    return (ssize_t)n;
}
static void pt_task(void *arg)
{
    struct ptext *t = arg;
    int rc = (int)mod_call(t->f->owner, (const void *)(uintptr_t)t->f->cmd, (long)(uintptr_t)t, (long)(uintptr_t)t->line, 0, 0);
    t->rc = rc == -EAGAIN || rc == -EINTR ? -EBUSY : rc > 0 ? 0 : rc;
    t->running = 0;
    if (t->closed) pt_close(t);
}
static ssize_t pt_write(void *ctx, const void *buf, size_t n, uint64_t off, int flags)
{
    (void)flags;
    struct ptext *t = ctx;
    if (!t->f->cmd) return -EINVAL;
    if (t->running) return -EBUSY;
    if (n > 1023) return -E2BIG;
    kmfree(t->line);
    t->line = kmalloc(n + 1);
    if (!t->line) return -ENOMEM;
    memcpy(t->line, buf, n);
    t->line[n] = 0;
    if (n && t->line[n - 1] == '\n') t->line[n - 1] = 0;
    t->n = 0;
    t->made = 1;
    t->rc = 0;
    int rc;
    if (t->f->own_task) {
        t->running = 1;
        rc = task_spawn("command", pt_task, t, 0);
        if (rc < 0) t->running = 0;
    } else rc = t->f->cmd(t, t->line);
    t->base = rc < 0 ? off : off + n;
    return rc < 0 ? rc : (ssize_t)n;
}
static const struct vfs_node_ops pt_ops = { .open_priv = pt_open, .close = pt_close, .read = pt_read, .write = pt_write };

int ptext_add(struct ptext_file *f, struct module *owner)
{
    f->owner = owner;
    return vfs_synth_node_mod(f->path, S_IFREG | (f->cmd ? 0644 : 0444), 0, &pt_ops, f, owner);
}
