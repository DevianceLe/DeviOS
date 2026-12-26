/* browser_cmd.c -- the curl and wget commands (proc.h programs; stage 8: built into dv-software,
 * ring 3).  The command line's browser.open= is dv-session's now; nothing here is the
 * kernel's. */
#include "browser.h"
#include "proc.h"
#include "vfs.h"
#include "task.h"
#include "debug.h"
#include "clock.h"
#include "ui.h"
#include "session.h"
#include "devwm.h"

#ifdef UPD_RING3
/* curl and wget are dv-software's (package app-software,
 * /usr/bin/curl and /usr/bin/wget), with the fetcher and TLS in ring 3 */
/* ------------------------------------------------------------ shared bits */
static int fetch_err_code(int e, const char *url)
{
    /* curl's exit codes for the common cases */
    if (e == -ENOENT && strncasecmp(url, "file:", 5)) return 6;
    if (e == -ENOENT) return 37;
    if (e == -ECONNREFUSED || e == -ENETUNREACH || e == -EHOSTUNREACH || e == -ECONNRESET) return 7;
    if (e == -ETIMEDOUT) return 28;
    if (e == -EPROTONOSUPPORT) return 1;
    if (e == -ELOOP) return 47;
    if (e == -EFBIG) return 63;
    if (e == -1003 || e == -1004 || e == -1005 || e == -1006) return 60;
    if (e <= -1000 && e > -1100) return 35;
    if (e == -EINVAL) return 3;
    return 56;
}

static const char *base_name(const char *url, char *out, size_t cap)
{
    struct br_url *u = kmalloc(sizeof *u);
    out[0] = 0;
    if (u && !br_url_parse(url, u)) {
        const char *s = strrchr(u->path, '/');
        s = s ? s + 1 : u->path;
        strlcpy(out, s, cap);
        br_pct_decode(out);
        for (char *p = out; *p; p++) if (*p == '/' || *p < 32) *p = '_';
    }
    kmfree(u);
    if (!out[0]) strlcpy(out, "index.html", cap);
    return out;
}

static int write_out(const char *prog, const char *path, const void *data, size_t len)
{
    if (!path || !strcmp(path, "-")) {
        const uint8_t *p = data;
        size_t off = 0;
        while (off < len) {
            size_t n = len - off > 65536 ? 65536 : len - off;
            ssize_t w = p_write(1, p + off, n);
            if (w < 0) { p_dprintf(2, "%s: (23) writing the output: %s\n", prog, kstrerror((int)w)); return (int)w; }
            off += (size_t)w;
            if (p_signal_pending()) return -EINTR;
        }
        return 0;
    }
    int fd = p_open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) { p_dprintf(2, "%s: %s: %s\n", prog, path, kstrerror(fd)); return fd; }
    ssize_t w = len ? p_write(fd, data, len) : 0;
    int c = p_close(fd);
    if (w < 0 || (size_t)w != len || c < 0) {
        int e = w < 0 ? (int)w : c < 0 ? c : -ENOSPC;
        p_dprintf(2, "%s: %s: %s\n", prog, path, kstrerror(e));
        return e;
    }
    return 0;
}

/* the body is written as it arrives (http.c hands it over in
 * 1 MiB pieces), so a download is not held in memory and has no ceiling (what
 * is kept in memory stops at BR_MAX_BODY, 16 MiB).  also to the
 * standard output, where `curl -s URL | wc -c` of 40 MB gave nothing. */
struct body_out {
    int fd, err;                /* fd -1: path is made with the first byte, as curl does it */
    const char *path;
    const struct br_resp *r;    /* with only_ok: the body of an error page is not wanted */
    int only_ok;
    uint64_t n;
};
static int body_open(struct body_out *f)
{
    if (f->fd < 0 && f->path) { f->fd = p_open(f->path, O_WRONLY | O_CREAT | O_TRUNC, 0644); if (f->fd < 0) f->err = f->fd; }
    return f->fd < 0 ? f->err : 0;
}
static int body_sink(void *arg, const void *d, size_t n)
{
    struct body_out *f = arg;
    if (f->only_ok && f->r->status >= 400) return -ECANCELED;
    if (body_open(f)) return f->err;
    for (size_t o = 0; o < n;) {
        size_t k = n - o > 65536 ? 65536 : n - o;
        ssize_t w = p_write(f->fd, (const char *)d + o, k);
        if (w <= 0) return f->err = w < 0 ? (int)w : -ENOSPC;
        o += (size_t)w;
        f->n += (size_t)w;
        if (p_signal_pending()) return -EINTR;
    }
    return 0;
}

/* ------------------------------------------------------------------- curl */
struct curl_prog { int tty; uint64_t last; };
static void curl_progress(void *arg, size_t got, size_t total)
{
    struct curl_prog *c = arg;
    uint64_t now = clock_ms();
    if (now - c->last < 250) return;
    c->last = now;
    if (total) p_dprintf(2, "\r  %3u%%  %8lu of %lu bytes", (unsigned)(got * 100 / total), (unsigned long)got, (unsigned long)total);
    else p_dprintf(2, "\r  %8lu bytes", (unsigned long)got);
}

static int curl_main(int argc, char **argv)
{
    int silent = 0, head = 0, follow = 0, insecure = 0, fail = 0, verbose = 0, show_err = 0;
    const char *out = 0, *url = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (a[0] == '-' && a[1] && a[1] != '-') {
            for (int k = 1; a[k]; k++) {
                switch (a[k]) {
                case 's': silent = 1; break;
                case 'S': show_err = 1; break;
                case 'I': head = 1; break;
                case 'L': follow = 1; break;
                case 'k': insecure = 1; break;
                case 'f': fail = 1; break;
                case 'v': verbose = 1; break;
                case 'o':
                    if (a[k + 1]) out = a + k + 1;
                    else if (i + 1 < argc) out = argv[++i];
                    else { p_dprintf(2, "curl: option -o: requires parameter\n"); return 2; }
                    k = (int)strlen(a) - 1;
                    break;
                case 'd': case 'F': case 'T': case 'X': case 'H':
                    p_dprintf(2, "curl: option -%c: this curl only fetches, it cannot send data or headers\n", a[k]);
                    return 2;
                default:
                    p_dprintf(2, "curl: option -%c: is unknown\ncurl: try 'curl --help' for more information\n", a[k]);
                    return 2;
                }
            }
        } else if (!strcmp(a, "--silent")) silent = 1;
        else if (!strcmp(a, "--head")) head = 1;
        else if (!strcmp(a, "--location")) follow = 1;
        else if (!strcmp(a, "--insecure")) insecure = 1;
        else if (!strcmp(a, "--fail")) fail = 1;
        else if (!strcmp(a, "--output") && i + 1 < argc) out = argv[++i];
        else if (!strncmp(a, "--data", 6) || !strcmp(a, "--json") || !strcmp(a, "--form") || !strcmp(a, "--header") || !strcmp(a, "--request")) {
            p_dprintf(2, "curl: option %s: this curl only fetches, it cannot send data or headers\n", a);
            return 2;
        }
        else if (a[0] == '-' && a[1] == '-') { p_dprintf(2, "curl: option %s: is unknown\n", a); return 2; }
        else if (!url) url = a;
        else { p_dprintf(2, "curl: only one URL at a time\n"); return 2; }
    }
    if (!url) { p_dprintf(2, "curl: no URL specified\ncurl: try 'curl --help' for more information\n"); return 2; }
    char *full = kmalloc(BR_URL_MAX);
    if (!full) return 1;
    if (!strstr(url, "://") && strncasecmp(url, "about:", 6) && strncasecmp(url, "data:", 5))
        ksnprintf(full, BR_URL_MAX, "http://%s", url);
    else strlcpy(full, url, BR_URL_MAX);

    struct curl_prog cp = { p_isatty(2), clock_ms() };
    struct br_resp *r = kzalloc(sizeof *r);
    if (!r) { kmfree(full); return 1; }
    int to_file = out && strcmp(out, "-");
    struct body_out bo = { to_file ? -1 : 1, 0, to_file ? out : 0, r, fail, 0 };
    struct br_fetch_sink sk;
    struct br_fetch_opts *o = &sk.o;
    memset(&sk, 0, sizeof sk);
    o->flags = (head ? BR_FETCH_HEAD : BR_FETCH_SINK | BR_FETCH_RAWBODY) | (follow ? 0 : BR_FETCH_NOREDIR) | (insecure ? BR_FETCH_INSECURE : 0);
    o->max_body = (size_t)1 << 40;
    sk.fn = body_sink;
    sk.arg = &bo;
    if (!silent && out && cp.tty) { o->progress = curl_progress; o->progress_arg = &cp; }
    if (verbose) p_dprintf(2, "* fetching %s\n", full);
    int e = br_fetch(full, o, r);
    int rc = 0, say = !silent || show_err;
    if (o->progress) p_dprintf(2, "\r%40s\r", "");
    if (!e && !head && !bo.n && r->len) e = body_sink(&bo, r->body, r->len);      /* data: and about: come in one piece */
    if (!e && !head && !(fail && r->status >= 400)) e = body_open(&bo);          /* an empty body: an empty file */
    if (to_file && bo.fd >= 0) { int c = p_close(bo.fd); if (!e && c < 0) e = bo.err = c; }
    if (verbose && r->headers) p_dprintf(2, "%s", r->headers);
    if (fail && !head && r->status >= 400) {
        rc = 22;
        if (say) p_dprintf(2, "curl: (22) The requested URL returned error: %d\n", r->status);
        goto done;
    }
    if (bo.err) {
        rc = 23;
        if (say) p_dprintf(2, "curl: (23) writing %s: %s\n", to_file ? out : "the output", kstrerror(bo.err));
        goto done;
    }
    if (e) {
        rc = fetch_err_code(e, full);
        if (say && bo.n) p_dprintf(2, "curl: (%d) %s: %s, after %lu bytes\n", rc, full, r->reason[0] ? r->reason : br_strerror(e), (unsigned long)bo.n);
        else if (say) p_dprintf(2, "curl: (%d) %s: %s\n", rc, full, r->reason[0] ? r->reason : br_strerror(e));
        goto done;
    }
    if (head) {
        if (r->headers) e = write_out("curl", out, r->headers, strlen(r->headers));
        else {
            char h[160];
            int n = ksnprintf(h, sizeof h, "Content-Length: %lu\r\nContent-Type: %s\r\n", (unsigned long)r->len,
                              r->ctype[0] ? r->ctype : "application/octet-stream");
            e = write_out("curl", out, h, (size_t)n);
        }
        if (!e) e = write_out("curl", out, "\r\n", 2);
        if (e) rc = 23;
        else if (fail && r->status >= 400) rc = 22;
        goto done;
    }
    if (!silent && out) p_dprintf(2, "curl: %lu bytes saved to %s (%d, %u ms)\n", (unsigned long)bo.n, out, r->status, r->ms);
done:
    br_resp_free(r);
    kmfree(r);
    kmfree(full);
    return rc;
}

/* ------------------------------------------------------------------- wget */
struct wget_prog { int on; const char *name; uint64_t last; };
static void wget_progress(void *arg, size_t got, size_t total)
{
    struct wget_prog *w = arg;
    uint64_t now = clock_ms();
    if (!w->on || (now - w->last < 200 && got != total)) return;
    w->last = now;
    char bar[32];
    int pct = total ? (int)(got * 100 / total) : 0, fill = total ? pct * 20 / 100 : (int)((now / 100) % 20);
    for (int i = 0; i < 20; i++) bar[i] = total ? (i < fill ? '=' : i == fill ? '>' : ' ') : (i == fill ? '=' : ' ');
    bar[20] = 0;
    if (total) p_dprintf(2, "\r%-20.20s %3d%%[%s] %7luK", w->name, pct, bar, (unsigned long)(got >> 10));
    else p_dprintf(2, "\r%-20.20s     [%s] %7luK", w->name, bar, (unsigned long)(got >> 10));
}

static int wget_main(int argc, char **argv)
{
    int quiet = 0, insecure = 0;
    const char *out = 0, *url = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "-q") || !strcmp(a, "--quiet")) quiet = 1;
        else if (!strcmp(a, "--no-check-certificate")) insecure = 1;
        else if (!strcmp(a, "-O") && i + 1 < argc) out = argv[++i];
        else if (!strncmp(a, "-O", 2) && a[2]) out = a + 2;
        else if (!strncmp(a, "--output-document=", 18)) out = a + 18;
        else if (a[0] == '-' && a[1]) { p_dprintf(2, "wget: invalid option -- '%s'\nUsage: wget [-q] [-O file] URL\n", a + 1); return 2; }
        else if (!url) url = a;
        else { p_dprintf(2, "wget: only one URL at a time\n"); return 2; }
    }
    if (!url) { p_dprintf(2, "wget: missing URL\nUsage: wget [-q] [-O file] URL\n"); return 2; }
    char *full = kmalloc(BR_URL_MAX);
    if (!full) return 1;
    if (!strstr(url, "://")) ksnprintf(full, BR_URL_MAX, "http://%s", url);
    else strlcpy(full, url, BR_URL_MAX);
    char name[128];
    if (!out) out = base_name(full, name, sizeof name);
    int to_stdout = !strcmp(out, "-");
    if (!quiet) p_dprintf(2, "--%lus--  %s\n", (unsigned long)(clock_ms() / 1000), full);
    struct wget_prog wp = { !quiet && p_isatty(2), out, 0 };
    struct br_fetch_sink sk;
    struct br_fetch_opts *op = &sk.o;
    struct body_out wf = { -1, 0, 0, 0, 0, 0 };
    memset(&sk, 0, sizeof sk);
    op->flags = insecure ? BR_FETCH_INSECURE : 0;
    op->progress = wget_progress;
    op->progress_arg = &wp;
    wf.fd = to_stdout ? 1 : p_open(out, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (wf.fd < 0) { p_dprintf(2, "wget: %s: %s\n", out, kstrerror(wf.fd)); kmfree(full); return 3; }
    op->flags |= BR_FETCH_SINK | BR_FETCH_RAWBODY;
    op->max_body = (size_t)1 << 40;
    sk.fn = body_sink;
    sk.arg = &wf;
    struct br_resp *r = kzalloc(sizeof *r);
    if (!r) { if (!to_stdout) p_close(wf.fd); kmfree(full); return 1; }
    wf.r = r;
    wf.only_ok = to_stdout;
    int e = br_fetch(full, op, r), rc = 0;
    if (!e && !wf.n && r->len) e = body_sink(&wf, r->body, r->len); /* data: comes in one piece */
    if (r->status >= 400 && e == -ECANCELED) e = 0;                 /* the error page itself is not wanted on the output */
    {
        int c = to_stdout ? 0 : p_close(wf.fd);
        if (wf.err || (!e && c < 0)) {
            p_dprintf(2, "wget: %s: %s\n", out, kstrerror(wf.err ? wf.err : c));
            rc = 3;
            goto done;
        }
    }
    if (wp.on) p_dprintf(2, "\n");
    if (e) {
        if (!quiet) p_dprintf(2, "wget: %s: %s\n", full, r->reason[0] ? r->reason : br_strerror(e));
        rc = e == -ENOENT || e == -ENETUNREACH || e == -ECONNREFUSED || e == -ETIMEDOUT || e == -EHOSTUNREACH ? 4 :
             e <= -1000 ? 5 : 1;
        goto done;
    }
    if (!quiet) {
        if (r->redirects) p_dprintf(2, "Location: %s [following]\n", r->url);
        p_dprintf(2, "Request sent, awaiting response... %d %s\n", r->status, r->reason);
    }
    if (r->status >= 400) {
        if (!quiet) p_dprintf(2, "%lus ERROR %d: %s.\n", (unsigned long)(clock_ms() / 1000), r->status, r->reason);
        rc = 8;
        goto done;
    }
    if (!quiet) {
        p_dprintf(2, "Length: %lu [%s]\n", (unsigned long)r->len, r->ctype[0] ? r->ctype : "application/octet-stream");
        if (!to_stdout) p_dprintf(2, "Saving to: '%s'\n", out);
    }
    if (!quiet && !to_stdout) p_dprintf(2, "'%s' saved [%lu/%lu] in %u ms\n", out, (unsigned long)r->len, (unsigned long)r->len, r->ms);
done:
    br_resp_free(r);
    kmfree(r);
    kmfree(full);
    return rc;
}

static const struct proc_prog curl_prog = {
    "curl", curl_main, "transfer a URL (http, https, file)",
    "Usage: curl [-s] [-S] [-I] [-L] [-f] [-k] [-v] [-o file] URL\n"
    "  -s  silent: no progress and no error messages (-S: errors anyway)\n"
    "  -I  fetch the headers only (HEAD)\n"
    "  -L  follow redirects\n"
    "  -f  fail (exit 22) on HTTP errors\n"
    "  -k  don't check the server's certificate\n"
    "  -o  write to a file instead of the standard output\n",
};
static const struct proc_prog wget_prog = {
    "wget", wget_main, "download a file over http, https or file",
    "Usage: wget [-q] [-O file] [--no-check-certificate] URL\n"
    "  -O file  save as file (- for the standard output); default: the URL's name\n"
    "  -q       quiet\n",
};

/* the self-tests "browser" and "browser-net" left with curl and wget:
 * `curl -s file:///usr/share/www/index.html | wc -c` and `curl -sI https://example.com/`
 * in a terminal do the same */
void br_cmd_init(void)
{
    proc_register(&curl_prog);
    proc_register(&wget_prog);
}
#endif
