/* cmdutil.c -- the commands' small helpers (r3apps.h: out_str, cmd_err,
 * lr_* line reader, bw_* buffered writer) for the ring-3 dvsh; a copy of
 * kernel/proc.c's, which the kernel's own commands keep using. */
#include "r3apps.h"
#include <stdarg.h>

int out_str(int fd, const char *s) { return (int)p_write(fd, s, strlen(s)); }
void cmd_err(const char *prog, const char *what, int err)
{
    if (what) p_dprintf(2, "%s: %s: %s\n", prog, what, kstrerror(err));
    else p_dprintf(2, "%s: %s\n", prog, kstrerror(err));
}
int cmd_usage_err(const char *prog, const char *msg)
{
    p_dprintf(2, "%s: %s\nTry '%s --help' for more information.\n", prog, msg, prog);
    return 2;
}
void lr_init(struct lr *r, int fd) { memset(r, 0, sizeof *r); r->fd = fd; }
long lr_get(struct lr *r, int *had_nl)
{
    size_t l = 0;
    if (had_nl) *had_nl = 0;
    for (;;) {
        if (r->pos >= r->len) {
            if (r->eof) break;
            if (!r->buf) { r->cap = 16384; r->buf = kmalloc(r->cap); if (!r->buf) return -1; }
            ssize_t n = p_read(r->fd, r->buf, r->cap);
            if (n <= 0) { r->eof = 1; break; }
            r->len = (size_t)n;
            r->pos = 0;
        }
        char *s = r->buf + r->pos, *e = memchr(s, '\n', r->len - r->pos);
        size_t take = e ? (size_t)(e - s) : r->len - r->pos;
        if (l + take + 1 > r->lcap) {
            size_t nc = r->lcap ? r->lcap : 256;
            while (nc < l + take + 1) nc *= 2;
            char *nl = krealloc(r->line, nc);
            if (!nl) return -1;
            r->line = nl;
            r->lcap = nc;
        }
        memcpy(r->line + l, s, take);
        l += take;
        r->pos += take;
        if (e) { r->pos++; if (had_nl) *had_nl = 1; r->line[l] = 0; return (long)l; }
    }
    if (!l) return -1;
    r->line[l] = 0;
    return (long)l;
}
void lr_free(struct lr *r) { kmfree(r->buf); kmfree(r->line); r->buf = r->line = 0; }
int bw_flush(struct bw *w)
{
    if (w->n && !w->err) {
        ssize_t r = p_write(w->fd, w->buf, (size_t)w->n);
        if (r < 0) w->err = (int)r;
    }
    w->n = 0;
    return w->err;
}
void bw_put(struct bw *w, const void *s, size_t n)
{
    const char *c = s;
    while (n) {
        if (w->n == (int)sizeof w->buf) bw_flush(w);
        size_t k = sizeof w->buf - (size_t)w->n;
        if (k > n) k = n;
        memcpy(w->buf + w->n, c, k);
        w->n += (int)k;
        c += k;
        n -= k;
    }
}
void bw_str(struct bw *w, const char *s) { bw_put(w, s, strlen(s)); }
void bw_ch(struct bw *w, char c) { if (w->n == (int)sizeof w->buf) bw_flush(w); w->buf[w->n++] = c; }
void bw_printf(struct bw *w, const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int n = kvsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    bw_put(w, buf, (size_t)(n < (int)sizeof buf ? n : (int)sizeof buf - 1));
}
