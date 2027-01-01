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
/* DeviOS's own curl ("lets have our own curl version"): the options scripts, docs and coding agents
 * use, over lib/net's fetcher (BR_FETCH_REQ: any method, a body, headers, a time limit).  One URL a call; no proxies, cookie
 * files, resume or HTTP/2 (HTTP/1.1 always). */
#define CURL_VERSION "8.11.1"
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

/* -v: what goes and what comes, each line marked as curl marks it */
static void curl_trace(void *arg, char dir, const char *t, size_t n)
{
    (void)arg;
    for (size_t i = 0; i < n; ) {
        size_t j = i;
        while (j < n && t[j] != '\n') j++;
        size_t k = j;
        if (k > i && t[k - 1] == '\r') k--;
        p_dprintf(2, "%c %.*s\n", dir, (int)(k - i), t + i);
        i = j + 1;
    }
}

/* a file (or - the standard input) whole; 0 or -errno */
static int curl_slurp(const char *path, struct br_buf *b)
{
    int fd = strcmp(path, "-") ? p_open(path, O_RDONLY, 0) : 0;
    if (fd < 0) return fd;
    char *t = kmalloc(65536);
    if (!t) { if (fd) p_close(fd); return -ENOMEM; }
    int e = 0;
    for (;;) {
        ssize_t n = p_read(fd, t, 65536);
        if (n < 0) { e = (int)n; break; }
        if (!n) break;
        br_buf_put(b, t, (size_t)n);
    }
    kmfree(t);
    if (fd) p_close(fd);
    return e ? e : b->oom ? -ENOMEM : 0;
}

static void curl_urlenc(struct br_buf *b, const char *s, size_t n)
{
    static const char hx[] = "0123456789ABCDEF";
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' || c == '~')
            br_buf_putc(b, (char)c);
        else { br_buf_putc(b, '%'); br_buf_putc(b, hx[c >> 4]); br_buf_putc(b, hx[c & 15]); }
    }
}

static void curl_b64(struct br_buf *b, const char *s, size_t n)
{
    static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)(unsigned char)s[i] << 16 | (i + 1 < n ? (uint32_t)(unsigned char)s[i + 1] << 8 : 0) |
                     (i + 2 < n ? (unsigned char)s[i + 2] : 0);
        br_buf_putc(b, t[v >> 18 & 63]); br_buf_putc(b, t[v >> 12 & 63]);
        br_buf_putc(b, i + 1 < n ? t[v >> 6 & 63] : '=');
        br_buf_putc(b, i + 2 < n ? t[v & 63] : '=');
    }
}

/* "15", "0.5", "2.25": milliseconds, or -1 */
static long curl_secs(const char *s)
{
    long ms = 0, frac = 0, div = 1;
    int any = 0;
    for (; *s >= '0' && *s <= '9'; s++) { ms = ms * 10 + (*s - '0'); any = 1; if (ms > 100000000) return -1; }
    if (*s == '.') for (s++; *s >= '0' && *s <= '9'; s++) { if (div < 1000) { frac = frac * 10 + (*s - '0'); div *= 10; } any = 1; }
    if (*s || !any) return -1;
    return ms * 1000 + frac * 1000 / div;
}

/* is header `name` among the -H lines? */
static int curl_hdr_has(const struct br_buf *h, const char *name)
{
    size_t n = strlen(name);
    for (const char *l = h->p; l && l < h->p + h->len; ) {
        if (!strncasecmp(l, name, n) && (l[n] == ':' || l[n] == ';')) return 1;
        const char *e = memchr(l, '\n', (size_t)(h->p + h->len - l));
        if (!e) break;
        l = e + 1;
    }
    return 0;
}

struct curl_out {
    struct body_out bo;
    int include, head_done;     /* -i: the headers before the body */
};
static int curl_sink(void *arg, const void *d, size_t n)
{
    struct curl_out *c = arg;
    if (c->include && !c->head_done && c->bo.r->headers && !(c->bo.only_ok && c->bo.r->status >= 400)) {
        c->head_done = 1;
        if (body_open(&c->bo)) return c->bo.err;
        const char *h = c->bo.r->headers;
        if (p_write(c->bo.fd, h, strlen(h)) < 0 || p_write(c->bo.fd, "\r\n", 2) < 0) return c->bo.err = -EIO;
    }
    return body_sink(&c->bo, d, n);
}

static void curl_write_out(const char *fmt, const struct br_resp *r, uint64_t down, uint64_t up, const char *method, const char *url)
{
    struct br_buf o = { 0 };
    char t[64];
    for (const char *p = fmt; *p; p++) {
        if (*p == '\\' && p[1]) {
            p++;
            br_buf_putc(&o, *p == 'n' ? '\n' : *p == 't' ? '\t' : *p == 'r' ? '\r' : *p);
        } else if (*p == '%' && p[1] == '%') { br_buf_putc(&o, '%'); p++; }
        else if (*p == '%' && p[1] == '{') {
            const char *e = strchr(p + 2, '}');
            if (!e) { br_buf_puts(&o, p); break; }
            size_t n = (size_t)(e - (p + 2));
            const char *v = p + 2;
            t[0] = 0;
#define WO(name) (n == sizeof(name) - 1 && !strncmp(v, name, n))
            if (WO("http_code") || WO("response_code")) ksnprintf(t, sizeof t, "%03d", r->status);
            else if (WO("size_download")) ksnprintf(t, sizeof t, "%llu", (unsigned long long)down);
            else if (WO("size_upload")) ksnprintf(t, sizeof t, "%llu", (unsigned long long)up);
            else if (WO("size_header")) ksnprintf(t, sizeof t, "%lu", (unsigned long)(r->headers ? strlen(r->headers) + 2 : 0));
            else if (WO("time_total")) ksnprintf(t, sizeof t, "%u.%06u", r->ms / 1000, (r->ms % 1000) * 1000);
            else if (WO("time_starttransfer")) ksnprintf(t, sizeof t, "%u.%06u", r->ttfb_ms / 1000, (r->ttfb_ms % 1000) * 1000);
            else if (WO("num_redirects")) ksnprintf(t, sizeof t, "%d", r->redirects);
            else if (WO("url_effective")) br_buf_puts(&o, r->url[0] ? r->url : url);
            else if (WO("url")) br_buf_puts(&o, url);
            else if (WO("content_type")) { if (r->ctype[0]) { br_buf_puts(&o, r->ctype); if (r->charset[0]) { br_buf_puts(&o, "; charset="); br_buf_puts(&o, r->charset); } } }
            else if (WO("method")) br_buf_puts(&o, method);
            else if (WO("scheme")) { const char *c = strstr(r->url[0] ? r->url : url, "://"); if (c) br_buf_put(&o, r->url[0] ? r->url : url, (size_t)(c - (r->url[0] ? r->url : url))); }
            else p_dprintf(2, "curl: unknown --write-out variable: '%.*s'\n", (int)n, v);
#undef WO
            br_buf_puts(&o, t);
            p = e;
        } else br_buf_putc(&o, *p);
    }
    if (o.len) p_write(1, o.p, o.len);
    br_buf_free(&o);
}

static const char curl_help[] =
    "Usage: curl [options...] <url>\n"
    " -X, --request <method>      the method (GET, POST, PUT, DELETE, PATCH, HEAD ...)\n"
    " -d, --data <data>           send data (POST); @file reads it (newlines dropped), several are joined with &\n"
    "     --data-raw <data>       the same without @;  --data-binary <data>: @file exactly as it is\n"
    "     --data-urlencode <data> name=value, =value, value, name@file: the value URL-encoded\n"
    "     --json <data>           send JSON (POST, its Content-Type and Accept); @file reads it\n"
    " -F, --form <name=content>   multipart/form-data: name=value, name=@file (a file), name=<file (its text)\n"
    " -G, --get                   put the -d data into the URL's query and GET\n"
    " -T, --upload-file <file>    PUT a file (- the standard input)\n"
    " -H, --header <header>       \"Name: value\" (\"Name:\" removes ours, \"Name;\" sends it empty)\n"
    " -A, --user-agent <name>     -e, --referer <URL>     -b, --cookie <name=value>     -r, --range <range>\n"
    " -u, --user <user:password>  Basic authentication;  --oauth2-bearer <token>\n"
    " -o, --output <file>         write the body to a file;  -O, --remote-name: the URL's file name\n"
    " -D, --dump-header <file>    write the response's headers to a file (- the standard output)\n"
    " -i, --include               the response's headers before the body\n"
    " -I, --head                  the headers only (HEAD)\n"
    " -L, --location              follow redirects;  --max-redirs <n>\n"
    " -m, --max-time <seconds>    the whole transfer's limit (exit 28);  --connect-timeout <seconds>\n"
    " -f, --fail                  exit 22 on HTTP errors, no body;  --fail-with-body: with the body\n"
    " -k, --insecure              don't check the server's certificate\n"
    " -s, --silent                no progress or errors;  -S, --show-error: errors even with -s\n"
    " -v, --verbose               the request and the response's headers on the error output\n"
    " -w, --write-out <format>    after the transfer: %{http_code} %{size_download} %{time_total} %{url_effective}\n"
    "                             %{content_type} %{num_redirects} %{time_starttransfer} %{method} ... \\n\n"
    "     --compressed            ask for gzip/deflate and unpack it\n"
    " -V, --version               -h, --help\n"
    "DeviOS's own curl: HTTP/1.1, http https file data; no proxies, cookie files or resume.\n";

static int curl_main(int argc, char **argv)
{
    int silent = 0, head = 0, follow = 0, insecure = 0, fail = 0, fail_body = 0, verbose = 0, show_err = 0, include = 0;
    int get = 0, compressed = 0, remote_name = 0, max_redirs = 0, json = 0, data_n = 0;
    long max_ms = 0, conn_ms = 0;
    const char *out = 0, *url = 0, *method = 0, *upload = 0, *dump = 0, *wout = 0;
    struct br_buf hdr = { 0 }, data = { 0 }, form = { 0 }, auth = { 0 };
    char bnd[40];
    int rc = 0;
    ksnprintf(bnd, sizeof bnd, "------------------------DeviOS%08x", (unsigned)(clock_ms() * 2654435761u));
    for (int i = 1; i < argc && !rc; i++) {
        const char *a = argv[i], *v = 0;
        char opt[48];
        /* one option at a time: a short one (several may share a -), or a long one; v its value when it takes one */
        static const char takes[] = "XdHmoAueFTDwbr";
        if (a[0] == '-' && a[1] && a[1] != '-') {
            for (int k = 1; a[k] && !rc; k++) {
                char c = a[k];
                if (strchr(takes, c)) {
                    if (a[k + 1]) v = a + k + 1;
                    else if (i + 1 < argc) v = argv[++i];
                    else { p_dprintf(2, "curl: option -%c: requires parameter\ncurl: try 'curl --help' for more information\n", c); rc = 2; break; }
                    ksnprintf(opt, sizeof opt, "-%c", c);
                    goto with_value;
                }
                switch (c) {
                case 's': silent = 1; break;
                case 'S': show_err = 1; break;
                case 'I': head = 1; break;
                case 'i': include = 1; break;
                case 'L': follow = 1; break;
                case 'k': insecure = 1; break;
                case 'f': fail = 1; break;
                case 'v': verbose = 1; break;
                case 'G': get = 1; break;
                case 'O': remote_name = 1; break;
                case 'N': case '#': case 'q': case '4': break;          /* no buffer, progress bar, no .curlrc, IPv4: as it is */
                case 'h': p_write(1, curl_help, sizeof curl_help - 1); goto done;
                case 'V': p_dprintf(1, "curl " CURL_VERSION " (DeviOS) DeviOS's own curl\nProtocols: data file http https\nFeatures: HTTPS-proxy-no Largefile libz SSL\n"); goto done;
                default:
                    p_dprintf(2, "curl: option -%c: is unknown\ncurl: try 'curl --help' for more information\n", c);
                    rc = 2;
                }
            }
            continue;
        }
        if (a[0] != '-' || !a[1]) {
            if (!url) url = a;
            else { p_dprintf(2, "curl: only one URL at a time\n"); rc = 2; }
            continue;
        }
        /* long options */
        {
            static const char *const flag_opts[] = { "--silent", "--head", "--location", "--location-trusted", "--insecure", "--fail",
                "--fail-with-body", "--verbose", "--show-error", "--include", "--get", "--compressed", "--remote-name", "--help",
                "--version", "--no-buffer", "--progress-bar", "--no-progress-meter", "--http1.1", "--http1.0", "--ipv4", "--basic",
                "--tlsv1.2", "--tlsv1.3", "--globoff", "--disable", 0 };
            static const char *const val_opts[] = { "--request", "--data", "--data-raw", "--data-binary", "--data-ascii",
                "--data-urlencode", "--json", "--header", "--max-time", "--connect-timeout", "--output", "--user-agent", "--user",
                "--referer", "--cookie", "--write-out", "--form", "--form-string", "--upload-file", "--dump-header", "--max-redirs",
                "--url", "--range", "--oauth2-bearer", 0 };
            int f = -1, w = -1;
            for (int j = 0; flag_opts[j]; j++) if (!strcmp(a, flag_opts[j])) f = j;
            for (int j = 0; val_opts[j]; j++) if (!strcmp(a, val_opts[j])) w = j;
            if (f >= 0) {
                if (!strcmp(a, "--silent")) silent = 1;
                else if (!strcmp(a, "--head")) head = 1;
                else if (!strcmp(a, "--location") || !strcmp(a, "--location-trusted")) follow = 1;
                else if (!strcmp(a, "--insecure")) insecure = 1;
                else if (!strcmp(a, "--fail")) fail = 1;
                else if (!strcmp(a, "--fail-with-body")) fail_body = 1;
                else if (!strcmp(a, "--verbose")) verbose = 1;
                else if (!strcmp(a, "--show-error")) show_err = 1;
                else if (!strcmp(a, "--include")) include = 1;
                else if (!strcmp(a, "--get")) get = 1;
                else if (!strcmp(a, "--compressed")) compressed = 1;
                else if (!strcmp(a, "--remote-name")) remote_name = 1;
                else if (!strcmp(a, "--help")) { p_write(1, curl_help, sizeof curl_help - 1); goto done; }
                else if (!strcmp(a, "--version")) { p_dprintf(1, "curl " CURL_VERSION " (DeviOS) DeviOS's own curl\nProtocols: data file http https\n"); goto done; }
                continue;
            }
            if (w < 0) {
                if (!strcmp(a, "--proxy") || !strcmp(a, "--cacert") || !strcmp(a, "--capath") || !strcmp(a, "--cookie-jar") ||
                    !strcmp(a, "--continue-at") || !strcmp(a, "--http2") || !strcmp(a, "--digest") || !strcmp(a, "--ntlm"))
                    p_dprintf(2, "curl: option %s: not in DeviOS's curl\n", a);
                else p_dprintf(2, "curl: option %s: is unknown\ncurl: try 'curl --help' for more information\n", a);
                rc = 2;
                continue;
            }
            if (i + 1 >= argc) { p_dprintf(2, "curl: option %s: requires parameter\n", a); rc = 2; continue; }
            v = argv[++i];
            strlcpy(opt, a, sizeof opt);
        }
with_value:
        if (!strcmp(opt, "-X") || !strcmp(opt, "--request")) method = v;
        else if (!strcmp(opt, "-H") || !strcmp(opt, "--header")) {
            if (strchr(v, '\r') || strchr(v, '\n')) { p_dprintf(2, "curl: a header has a line break in it\n"); rc = 2; }
            else { br_buf_puts(&hdr, v); br_buf_puts(&hdr, "\r\n"); }
        } else if (!strcmp(opt, "-d") || !strcmp(opt, "--data") || !strcmp(opt, "--data-ascii") || !strcmp(opt, "--data-raw") ||
                   !strcmp(opt, "--data-binary") || !strcmp(opt, "--json") || !strcmp(opt, "--data-urlencode")) {
            int raw = !strcmp(opt, "--data-raw"), bin = !strcmp(opt, "--data-binary") || !strcmp(opt, "--json");
            if (!strcmp(opt, "--json")) json = 1;
            if (data_n++ && !json) br_buf_putc(&data, '&');
            if (!strcmp(opt, "--data-urlencode")) {
                const char *eq = strchr(v, '='), *at = strchr(v, '@');
                if (at && (!eq || at < eq)) {                          /* name@file */
                    struct br_buf f = { 0 };
                    if (curl_slurp(at + 1, &f)) { p_dprintf(2, "curl: can't read %s\n", at + 1); rc = 26; br_buf_free(&f); continue; }
                    if (at > v) { br_buf_put(&data, v, (size_t)(at - v)); br_buf_putc(&data, '='); }
                    curl_urlenc(&data, f.p ? f.p : "", f.len);
                    br_buf_free(&f);
                } else if (eq) {
                    if (eq > v) { br_buf_put(&data, v, (size_t)(eq - v)); br_buf_putc(&data, '='); }
                    curl_urlenc(&data, eq + 1, strlen(eq + 1));
                } else curl_urlenc(&data, v, strlen(v));
            } else if (!raw && v[0] == '@') {
                struct br_buf f = { 0 };
                if (curl_slurp(v + 1, &f)) { p_dprintf(2, "curl: can't read %s\n", v + 1); rc = 26; br_buf_free(&f); continue; }
                for (size_t k = 0; k < f.len; k++) if (bin || (f.p[k] != '\r' && f.p[k] != '\n')) br_buf_putc(&data, f.p[k]);
                br_buf_free(&f);
            } else br_buf_puts(&data, v);
        } else if (!strcmp(opt, "-F") || !strcmp(opt, "--form") || !strcmp(opt, "--form-string")) {
            const char *eq = strchr(v, '=');
            if (!eq || eq == v) { p_dprintf(2, "curl: -F wants name=content\n"); rc = 2; continue; }
            int str = !strcmp(opt, "--form-string");
            br_buf_puts(&form, "--"); br_buf_puts(&form, bnd);
            br_buf_puts(&form, "\r\nContent-Disposition: form-data; name=\"");
            br_buf_put(&form, v, (size_t)(eq - v));
            br_buf_putc(&form, '"');
            if (!str && (eq[1] == '@' || eq[1] == '<')) {
                const char *path = eq + 2;
                char pth[256];
                strlcpy(pth, path, sizeof pth);
                char *semi = strchr(pth, ';');                         /* ;type=... ;filename=... are not read */
                if (semi) *semi = 0;
                struct br_buf f = { 0 };
                if (curl_slurp(pth, &f)) { p_dprintf(2, "curl: can't read %s\n", pth); rc = 26; br_buf_free(&f); continue; }
                if (eq[1] == '@') {
                    const char *bn = strrchr(pth, '/');
                    br_buf_puts(&form, "; filename=\"");
                    br_buf_puts(&form, bn ? bn + 1 : !strcmp(pth, "-") ? "-" : pth);
                    br_buf_puts(&form, "\"\r\nContent-Type: application/octet-stream");
                }
                br_buf_puts(&form, "\r\n\r\n");
                br_buf_put(&form, f.p ? f.p : "", f.len);
                br_buf_free(&f);
            } else {
                br_buf_puts(&form, "\r\n\r\n");
                br_buf_puts(&form, eq + 1);
            }
            br_buf_puts(&form, "\r\n");
        } else if (!strcmp(opt, "-m") || !strcmp(opt, "--max-time")) {
            if ((max_ms = curl_secs(v)) < 0) { p_dprintf(2, "curl: option %s: expected a number of seconds\n", opt); rc = 2; }
        } else if (!strcmp(opt, "--connect-timeout")) {
            if ((conn_ms = curl_secs(v)) < 0) { p_dprintf(2, "curl: option %s: expected a number of seconds\n", opt); rc = 2; }
        } else if (!strcmp(opt, "-o") || !strcmp(opt, "--output")) out = v;
        else if (!strcmp(opt, "-A") || !strcmp(opt, "--user-agent")) { br_buf_puts(&hdr, "User-Agent: "); br_buf_puts(&hdr, v); br_buf_puts(&hdr, "\r\n"); }
        else if (!strcmp(opt, "-e") || !strcmp(opt, "--referer")) { br_buf_puts(&hdr, "Referer: "); br_buf_puts(&hdr, v); br_buf_puts(&hdr, "\r\n"); }
        else if (!strcmp(opt, "-r") || !strcmp(opt, "--range")) { br_buf_puts(&hdr, "Range: bytes="); br_buf_puts(&hdr, v); br_buf_puts(&hdr, "\r\n"); }
        else if (!strcmp(opt, "-b") || !strcmp(opt, "--cookie")) {
            if (!strchr(v, '=')) { p_dprintf(2, "curl: -b %s: cookie files are not in DeviOS's curl (give name=value)\n", v); rc = 2; }
            else { br_buf_puts(&hdr, "Cookie: "); br_buf_puts(&hdr, v); br_buf_puts(&hdr, "\r\n"); }
        } else if (!strcmp(opt, "-u") || !strcmp(opt, "--user")) {
            br_buf_free(&auth);
            br_buf_puts(&auth, "Basic ");
            char up[512];
            ksnprintf(up, sizeof up, strchr(v, ':') ? "%s" : "%s:", v);
            curl_b64(&auth, up, strlen(up));
            memset(up, 0, sizeof up);
        } else if (!strcmp(opt, "--oauth2-bearer")) { br_buf_free(&auth); br_buf_puts(&auth, "Bearer "); br_buf_puts(&auth, v); }
        else if (!strcmp(opt, "-T") || !strcmp(opt, "--upload-file")) upload = v;
        else if (!strcmp(opt, "-D") || !strcmp(opt, "--dump-header")) dump = v;
        else if (!strcmp(opt, "-w") || !strcmp(opt, "--write-out")) wout = v;
        else if (!strcmp(opt, "--max-redirs")) { long n = kstrtol(v, 0, 10); max_redirs = n < 0 ? 50 : n == 0 ? -1 : (int)n; }
        else if (!strcmp(opt, "--url")) { if (!url) url = v; else { p_dprintf(2, "curl: only one URL at a time\n"); rc = 2; } }
    }
    if (rc) goto done;
    if (!url) { p_dprintf(2, "curl: no URL specified\ncurl: try 'curl --help' for more information\n"); rc = 2; goto done; }
    if (hdr.oom || data.oom || form.oom || auth.oom) { rc = 27; goto done; }

    char *full = kmalloc(BR_URL_MAX);
    if (!full) { rc = 27; goto done; }
    if (!strstr(url, "://") && strncasecmp(url, "about:", 6) && strncasecmp(url, "data:", 5))
        ksnprintf(full, BR_URL_MAX, "http://%s", url);
    else strlcpy(full, url, BR_URL_MAX);

    /* what is sent: -G puts the data into the query; -T a file (PUT), -F a form, -d/--json data (POST) */
    struct br_buf body = { 0 };
    const char *meth = method;
    int has_body = 0;
    if (get && data_n) {
        size_t l = strlen(full);
        ksnprintf(full + l, BR_URL_MAX - l, "%s%.*s", strchr(full, '?') ? "&" : "?", (int)data.len, data.p ? data.p : "");
        data_n = 0;
    }
    if (upload) {
        if (curl_slurp(upload, &body)) { p_dprintf(2, "curl: can't read %s\n", upload); rc = 26; goto done2; }
        size_t l = strlen(full);
        if (l && full[l - 1] == '/' && strcmp(upload, "-")) { const char *bn = strrchr(upload, '/'); strlcat(full, bn ? bn + 1 : upload, BR_URL_MAX); }
        if (!meth) meth = "PUT";
        has_body = 1;
    } else if (form.len) {
        br_buf_put(&body, form.p, form.len);
        br_buf_puts(&body, "--"); br_buf_puts(&body, bnd); br_buf_puts(&body, "--\r\n");
        if (!curl_hdr_has(&hdr, "Content-Type")) { br_buf_puts(&hdr, "Content-Type: multipart/form-data; boundary="); br_buf_puts(&hdr, bnd); br_buf_puts(&hdr, "\r\n"); }
        if (!meth) meth = "POST";
        has_body = 1;
    } else if (data_n) {
        br_buf_put(&body, data.p ? data.p : "", data.len);
        if (!curl_hdr_has(&hdr, "Content-Type"))
            br_buf_puts(&hdr, json ? "Content-Type: application/json\r\n" : "Content-Type: application/x-www-form-urlencoded\r\n");
        if (json && !curl_hdr_has(&hdr, "Accept")) br_buf_puts(&hdr, "Accept: application/json\r\n");
        if (!meth) meth = "POST";
        has_body = 1;
    }
    if (head && !meth) meth = "HEAD";
    if (!meth) meth = "GET";
    if (!strcasecmp(meth, "HEAD")) head = 1;
    /* curl's own headers, unless -H said otherwise */
    if (!curl_hdr_has(&hdr, "User-Agent")) br_buf_puts(&hdr, "User-Agent: curl/" CURL_VERSION "\r\n");
    if (!curl_hdr_has(&hdr, "Accept")) br_buf_puts(&hdr, "Accept: */*\r\n");
    if (!curl_hdr_has(&hdr, "Accept-Language")) br_buf_puts(&hdr, "Accept-Language:\r\n");
    if (hdr.oom || body.oom) { rc = 27; goto done2; }

    if (remote_name && !out) {
        static char rn[256];
        out = base_name(full, rn, sizeof rn);
    }
    int to_file = out && strcmp(out, "-");
    struct curl_prog cp = { p_isatty(2), clock_ms() };
    struct br_resp *r = kzalloc(sizeof *r);
    if (!r) { rc = 27; goto done2; }
    struct br_req rq;
    memset(&rq, 0, sizeof rq);
    rq.method = meth;
    rq.body = has_body ? (body.p ? body.p : "") : 0;
    rq.body_len = has_body ? body.len : 0;
    rq.headers = hdr.p;
    rq.auth = auth.len ? auth.p : 0;
    rq.timeout_ms = (uint32_t)max_ms;
    rq.connect_ms = (uint32_t)conn_ms;
    rq.max_redirs = max_redirs;
    if (verbose) { rq.trace = curl_trace; rq.trace_arg = 0; }
    struct curl_out co;
    memset(&co, 0, sizeof co);
    co.bo.fd = to_file ? -1 : 1; co.bo.path = to_file ? out : 0; co.bo.r = r; co.bo.only_ok = fail && !fail_body;
    co.include = include;
    struct br_fetch_sink sk;
    struct br_fetch_opts *o = &sk.o;
    memset(&sk, 0, sizeof sk);
    o->flags = BR_FETCH_REQ | (head ? BR_FETCH_HEAD : compressed ? 0 : BR_FETCH_SINK | BR_FETCH_RAWBODY) |
               (follow ? 0 : BR_FETCH_NOREDIR) | (insecure ? BR_FETCH_INSECURE : 0);
    o->req = &rq;
    o->max_body = compressed ? (size_t)1 << 30 : (size_t)1 << 40;
    sk.fn = curl_sink;
    sk.arg = &co;
    if (!silent && out && cp.tty) { o->progress = curl_progress; o->progress_arg = &cp; }
    int e = br_fetch(full, o, r);
    int say = !silent || show_err;
    if (o->progress) p_dprintf(2, "\r%40s\r", "");
    struct body_out *bo = &co.bo;
    int failed = (fail || fail_body) && r->status >= 400;
    if (!e && !head && !bo->n && r->len && !(fail && !fail_body && failed)) e = curl_sink(&co, r->body, r->len);   /* data:, about:, --compressed */
    if (!e && include && !head && !co.head_done && r->headers && !(fail && !fail_body && failed)) {
        co.head_done = 1;
        if (!body_open(bo)) { p_write(bo->fd, r->headers, strlen(r->headers)); p_write(bo->fd, "\r\n", 2); }
    }
    if (!e && !head && !(fail && !fail_body && failed)) e = body_open(bo);          /* an empty body: an empty file */
    if (e == -ECANCELED && failed) e = 0;
    if (dump && r->headers) {
        struct br_buf hd = { 0 };
        br_buf_puts(&hd, r->headers);
        br_buf_puts(&hd, "\r\n");
        write_out("curl", dump, hd.p, hd.len);
        br_buf_free(&hd);
    }
    if (to_file && bo->fd >= 0) { int c = p_close(bo->fd); if (!e && c < 0) e = bo->err = c; }
    if (failed) {
        rc = 22;
        if (say) p_dprintf(2, "curl: (22) The requested URL returned error: %d\n", r->status);
    } else if (bo->err) {
        rc = 23;
        if (say) p_dprintf(2, "curl: (23) writing %s: %s\n", to_file ? out : "the output", kstrerror(bo->err));
    } else if (e) {
        rc = fetch_err_code(e, full);
        if (say && bo->n) p_dprintf(2, "curl: (%d) %s: %s, after %lu bytes\n", rc, full, r->reason[0] ? r->reason : br_strerror(e), (unsigned long)bo->n);
        else if (say) p_dprintf(2, "curl: (%d) %s: %s\n", rc, full, r->reason[0] ? r->reason : br_strerror(e));
    } else if (head) {
        if (r->headers) e = write_out("curl", out, r->headers, strlen(r->headers));
        else {
            char h[160];
            int n = ksnprintf(h, sizeof h, "Content-Length: %lu\r\nContent-Type: %s\r\n", (unsigned long)r->len,
                              r->ctype[0] ? r->ctype : "application/octet-stream");
            e = write_out("curl", out, h, (size_t)n);
        }
        if (!e) e = write_out("curl", out, "\r\n", 2);
        if (e) rc = 23;
    } else if (!silent && to_file) p_dprintf(2, "curl: %lu bytes saved to %s (%d, %u ms)\n", (unsigned long)bo->n, out, r->status, r->ms);
    if (wout) curl_write_out(wout, r, bo->n, rq.body_len, meth, full);
    br_resp_free(r);
    kmfree(r);
done2:
    br_buf_free(&body);
    kmfree(full);
done:
    if (auth.p) memset(auth.p, 0, auth.cap);
    br_buf_free(&hdr); br_buf_free(&data); br_buf_free(&form); br_buf_free(&auth);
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
    "curl", curl_main, "transfer a URL (http, https, file, data): DeviOS's own curl",
    curl_help,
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
