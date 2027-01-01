/* http.c -- fetching for the browser, curl and wget: http: and https:
 * (HTTP/1.1 GET/HEAD, and for curl any method with a body, its own headers and a time limit (BR_FETCH_REQ); Content-Length, chunked and close-delimited bodies,
 * gzip/deflate, up to 5 redirects, timeouts, cancel), file: (with folder
 * listings), data: and about:.  The transport is br_net: net.h + tls.h in
 * the OS, sockets + OpenSSL in the host harness. */
#include "browser.h"
#include "vfs.h"
#include "task.h"
#include "clock.h"
#ifndef BR_HOST
#include "net.h"
#include "tls.h"
#endif

#define UA "DeviOSBrowser/0.3"
#define HDR_MAX (64 * 1024)
#define TLS_E_FIRST (-1000)

/* ----------------------------------------------------------- messages */
const char *br_strerror(int err)
{
    if (err > 0) err = -err;
    switch (err) {
    case -1000: return "the secure connection failed (bad handshake)";
    case -1001: return "the server refused the secure connection";
    case -1002: return "the server's security settings are not supported";
    case -1003: return "the server's certificate is not trusted";
    case -1004: return "the server's certificate has expired or is not yet valid";
    case -1005: return "the server's certificate is for another name";
    case -1006: return "the server's certificate is damaged";
    case -1007: return "the secure connection was tampered with";
    case -1008: return "the secure connection was closed";
    case -ENOENT: return "no such file or server";
    case -ETIMEDOUT: return "it took too long to answer";
    case -ECONNREFUSED: return "the connection was refused";
    case -ECONNRESET: return "the connection was reset";
    case -ENETUNREACH: return "the network is not available";
    case -EHOSTUNREACH: return "the server is unreachable";
    case -ELOOP: return "too many redirects";
    case -EFBIG: return "the page is too big";
    case -EINTR: return "stopped";
    case -EPROTO: return "the server's answer made no sense";
    case -EPROTONOSUPPORT: return "that kind of address is not supported";
    }
    return kstrerror(err);
}

/* ------------------------------------------------------ OS transport */
#ifndef BR_HOST
struct br_conn { net_sock s; tls_conn *t; };

static int os_connect(struct br_conn **out, const char *host, int port, int tls, int verify, uint32_t timeout_ms,
                      char *why, size_t whycap)
{
    uint32_t ip;
    int e;
    *out = 0;
    /* just after boot DHCP may still be going: wait for it (only when there
     * is an interface with a link, and at most 8 s) */
    int link = 0;
    for (int i = 0; i < net_if_count(); i++) {
        struct net_ifinfo inf;
        if (net_if_info(i, &inf) == 0 && inf.link_up) link = 1;
    }
    if (!link || net_wait_configured(timeout_ms < 8000 ? timeout_ms : 8000)) {
        ksnprintf(why, whycap, "%s", br_strerror(-ENETUNREACH));
        return -ENETUNREACH;
    }
    if (net_parse_ip(host, &ip) != 0) {
        e = net_resolve(host, &ip, 1, timeout_ms);
        if (e <= 0) {
            if (!e) e = -ENOENT;
            ksnprintf(why, whycap, "can't find the server (%s)", e == -ENOENT ? "no such name" : br_strerror(e));
            return e;
        }
    }
    net_sock s = net_socket(NET_TCP);
    if (s < 0) { ksnprintf(why, whycap, "%s", br_strerror(s)); return s; }
    e = net_connect(s, ip, (uint16_t)port, timeout_ms);
    if (e < 0) {
        net_close(s);
        ksnprintf(why, whycap, "%s", br_strerror(e));
        return e;
    }
    struct br_conn *c = kzalloc(sizeof *c);
    if (!c) { net_close(s); return -ENOMEM; }
    c->s = s;
    if (tls) {
        int err = 0;
        c->t = tls_connect(s, host, verify ? TLS_VERIFY_PEER : TLS_VERIFY_NONE, timeout_ms, &err);
        if (!c->t) {
            net_close(s);
            kmfree(c);
            if (!err) err = TLS_E_FIRST;
            ksnprintf(why, whycap, "%s", br_strerror(err));
            return err;
        }
    }
    *out = c;
    return 0;
}

static long os_read(struct br_conn *c, void *buf, size_t n, uint32_t timeout_ms)
{
    return c->t ? tls_read(c->t, buf, n, timeout_ms) : net_recv(c->s, buf, n, 0, timeout_ms);
}

static long os_write(struct br_conn *c, const void *buf, size_t n)
{
    return c->t ? tls_write(c->t, buf, n) : net_send(c->s, buf, n, 0);
}

static void os_close(struct br_conn *c)
{
    if (!c) return;
    if (c->t) tls_close(c->t);
    net_close(c->s);
    kmfree(c);
}

static const struct br_net_ops os_net = { os_connect, os_read, os_write, os_close };
const struct br_net_ops *br_net = &os_net;
#endif

/* ------------------------------------------------------------ helpers */
static int ieq(const char *a, const char *b) { return !strcasecmp(a, b); }

static void set_reason(struct br_resp *r, const char *s) { strlcpy(r->reason, s, sizeof r->reason); }

/* "text/html; charset=UTF-8" -> ctype "text/html", charset "utf-8" */
static void parse_ctype(const char *v, struct br_resp *r)
{
    size_t n = 0;
    while (*v == ' ') v++;
    while (v[n] && v[n] != ';' && v[n] != ' ' && n + 1 < sizeof r->ctype) { r->ctype[n] = (char)k_tolower((unsigned char)v[n]); n++; }
    r->ctype[n] = 0;
    const char *cs = strstr(v, "charset=");
    if (!cs) cs = strstr(v, "Charset=");
    if (cs) {
        cs += 8;
        if (*cs == '"') cs++;
        n = 0;
        while (cs[n] && cs[n] != ';' && cs[n] != '"' && cs[n] != ' ' && n + 1 < sizeof r->charset) {
            r->charset[n] = (char)k_tolower((unsigned char)cs[n]);
            n++;
        }
        r->charset[n] = 0;
    }
}

static const char *ext_type(const char *path)
{
    const char *dot = strrchr(path, '.');
    const char *sl = strrchr(path, '/');
    if (!dot || (sl && dot < sl)) return "";
    static const char *const map[][2] = {
        { ".html", "text/html" }, { ".htm", "text/html" }, { ".xhtml", "text/html" }, { ".css", "text/css" },
        { ".txt", "text/plain" }, { ".md", "text/plain" }, { ".c", "text/plain" }, { ".h", "text/plain" },
        { ".asm", "text/plain" }, { ".sh", "text/plain" }, { ".conf", "text/plain" }, { ".log", "text/plain" },
        { ".js", "text/plain" }, { ".json", "text/plain" }, { ".py", "text/plain" }, { ".mk", "text/plain" },
        { ".png", "image/png" }, { ".jpg", "image/jpeg" }, { ".jpeg", "image/jpeg" }, { ".gif", "image/gif" },
        { ".bmp", "image/bmp" },
    };
    for (size_t i = 0; i < KARRAY_SIZE(map); i++) if (ieq(dot, map[i][0])) return map[i][1];
    return "";
}

static int looks_text(const uint8_t *p, size_t n)
{
    if (n > 512) n = 512;
    for (size_t i = 0; i < n; i++) if (p[i] == 0) return 0;
    return 1;
}

/* ---------------------------------------------------------- file: */
static void html_esc(struct br_buf *b, const char *s)
{
    for (; *s; s++) {
        if (*s == '<') br_buf_puts(b, "&lt;");
        else if (*s == '>') br_buf_puts(b, "&gt;");
        else if (*s == '&') br_buf_puts(b, "&amp;");
        else if (*s == '"') br_buf_puts(b, "&quot;");
        else br_buf_putc(b, *s);
    }
}

static int fetch_dir(const char *path, struct br_resp *r)
{
    int err = 0;
    vfs_file *d = vfs_open(path, O_DIRECTORY, 0, &err);
    if (!d) return err ? err : -ENOENT;
    struct br_buf b = { 0 };
    br_buf_puts(&b, "<!DOCTYPE html><html><head><meta charset=utf-8><title>");
    html_esc(&b, path);
    br_buf_puts(&b, "</title><style>body{font-family:sans-serif;margin:16px 24px}a{text-decoration:none}"
                    "li{margin:3px 0}</style></head><body><h2>Index of ");
    html_esc(&b, path);
    br_buf_puts(&b, "</h2><ul>");
    size_t pl = strlen(path);
    if (pl > 1) br_buf_puts(&b, "<li><a href=\"../\">..</a></li>");
    struct vfs_dirent *de = kmalloc(sizeof *de);
    int count = 0;
    while (de && count < 2000 && vfs_readdir(d, de) > 0) {
        if (!strcmp(de->name, ".") || !strcmp(de->name, "..")) continue;
        br_buf_puts(&b, "<li><a href=\"");
        html_esc(&b, de->name);
        if (de->type == VFS_DT_DIR) br_buf_putc(&b, '/');
        br_buf_puts(&b, "\">");
        html_esc(&b, de->name);
        if (de->type == VFS_DT_DIR) br_buf_putc(&b, '/');
        br_buf_puts(&b, "</a></li>");
        count++;
    }
    kmfree(de);
    vfs_close(d);
    br_buf_puts(&b, "</ul></body></html>");
    if (b.oom) { br_buf_free(&b); return -ENOMEM; }
    r->body = (uint8_t *)b.p;
    r->len = b.len;
    strlcpy(r->ctype, "text/html", sizeof r->ctype);
    strlcpy(r->charset, "utf-8", sizeof r->charset);
    return 0;
}

#define SINK_STAGE (1u << 20)      /* the pieces a sink gets */

/* a body in memory (a folder's listing) to a BR_FETCH_SINK caller's fn */
static int sink_mem(const struct br_fetch_opts *o, struct br_resp *r)
{
    if (!r->len) return 0;
    if (r->len > (o->max_body ? o->max_body : BR_MAX_BODY)) return -EFBIG;
    const struct br_fetch_sink *s = (const struct br_fetch_sink *)o;
    return s->fn(s->arg, r->body, r->len);
}

static int fetch_file(const struct br_url *u, const struct br_fetch_opts *o, struct br_resp *r)
{
    char *path = kmalloc(BR_URL_MAX);
    if (!path) return -ENOMEM;
    strlcpy(path, u->path, BR_URL_MAX);
    br_pct_decode(path);
    if (!path[0]) strlcpy(path, "/", BR_URL_MAX);
    struct vfs_stat st;
    int e = vfs_stat(path, &st);
    if (e == 0 && S_ISDIR(st.mode)) {
        e = fetch_dir(path, r);
        if (!e && o && (o->flags & BR_FETCH_SINK)) e = sink_mem(o, r);
    } else if (e == 0 && o && (o->flags & BR_FETCH_SINK)) {      /* in pieces, however big it is */
        vfs_file *f = vfs_open(path, O_RDONLY, 0, &e);
        size_t cap = SINK_STAGE, max = o->max_body ? o->max_body : BR_MAX_BODY;
        uint8_t *b = f ? kmalloc(cap) : 0;
        if (f && !b) e = -ENOMEM;
        for (ssize_t n; b && !e && (n = vfs_read(f, b, cap)) != 0;) {
            if (n < 0) e = (int)n;
            else if (r->len + (size_t)n > max) e = -EFBIG;
            else if (!(e = ((const struct br_fetch_sink *)o)->fn(((const struct br_fetch_sink *)o)->arg, b, (size_t)n))) r->len += (size_t)n;
        }
        if (f) vfs_close(f);
        kmfree(b);
        strlcpy(r->ctype, *ext_type(path) ? ext_type(path) : "application/octet-stream", sizeof r->ctype);
        if (!e && !(r->body = kzalloc(1))) e = -ENOMEM;
    } else {
        void *data = 0;
        size_t len = 0;
        e = vfs_read_all(path, &data, &len, o && o->max_body ? o->max_body : BR_MAX_BODY);
        if (!e) {
            uint8_t *b = krealloc(data, len + 1);
            if (!b) { kmfree(data); e = -ENOMEM; }
            else {
                b[len] = 0;
                r->body = b;
                r->len = len;
                const char *t = ext_type(path);
                if (!*t) t = looks_text(b, len) ? "text/plain" : "application/octet-stream";
                strlcpy(r->ctype, t, sizeof r->ctype);
            }
        }
    }
    kmfree(path);
    if (e) { set_reason(r, br_strerror(e)); return e; }
    r->status = 200;
    set_reason(r, "OK");
    return 0;
}

/* ---------------------------------------------------------- data: */
static int b64v(int c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
}

static int fetch_data(const char *url, struct br_resp *r)
{
    const char *p = url + 5;
    const char *comma = strchr(p, ',');
    if (!comma) return -EINVAL;
    char meta[128];
    size_t ml = (size_t)(comma - p) < sizeof meta - 1 ? (size_t)(comma - p) : sizeof meta - 1;
    memcpy(meta, p, ml);
    meta[ml] = 0;
    int b64 = 0;
    char *semi = strstr(meta, ";base64");
    if (semi) { b64 = 1; *semi = 0; }
    parse_ctype(meta[0] ? meta : "text/plain", r);
    const char *d = comma + 1;
    size_t n = strlen(d);
    uint8_t *out = kmalloc(n + 1);
    if (!out) return -ENOMEM;
    size_t k = 0;
    if (b64) {
        uint32_t acc = 0;
        int bits = 0;
        for (size_t i = 0; i < n; i++) {
            int v = b64v((unsigned char)d[i]);
            if (v < 0) {
                if (d[i] == '%' && i + 2 < n) i += 2;      /* %3D padding */
                continue;
            }
            acc = acc << 6 | (uint32_t)v;
            bits += 6;
            if (bits >= 8) { bits -= 8; out[k++] = (uint8_t)(acc >> bits); }
        }
    } else {
        memcpy(out, d, n);
        out[n] = 0;
        k = br_pct_decode((char *)out);
    }
    out[k] = 0;
    r->body = out;
    r->len = k;
    r->status = 200;
    set_reason(r, "OK");
    return 0;
}

/* ------------------------------------------------------------ HTTP */
struct rd {
    struct br_conn *c;
    uint64_t deadline;         /* BR_FETCH_REQ's time limit (clock_ms), 0 none */
    uint8_t buf[8192];
    int pos, len, eof;
    int err;
    uint8_t *stage;            /* a sink's body, gathered (SINK_STAGE bytes) */
    size_t slen;
};
/* a BR_FETCH_SINK body goes to the sink in
 * 1 MiB pieces, not in the 8 KiB reads it arrives in.  The updater's sink
 * writes a file: on the test laptop's XFS each write call costs its space
 * allocation, data and inode writes, ~1200 disk writes per MB at 8 KiB
 * (measured in QEMU: 19211 writes for 15.7 MB), which held a download from
 * the PC to ~1 MB/s on the test laptop's hard disk.  Everything gathered is
 * handed over before fetch_http returns, error or not, so r->len (what the
 * sink took) stays exact for a Range resume. */

static int rd_fill(struct rd *d)
{
    if (d->eof) return 0;
#ifndef BR_HOST
    if (task_stop_requested()) { d->err = -EINTR; return -EINTR; }
#endif
    uint32_t tmo = BR_TIMEOUT_MS;
    if (d->deadline) {
        uint64_t now = clock_ms();
        if (now >= d->deadline) { d->err = -ETIMEDOUT; return -ETIMEDOUT; }
        if (d->deadline - now < tmo) tmo = (uint32_t)(d->deadline - now);
    }
    long n = br_net->read(d->c, d->buf, sizeof d->buf, tmo);
    if (n < 0) { d->err = (int)n; return (int)n; }
    if (n == 0) { d->eof = 1; return 0; }
    d->pos = 0;
    d->len = (int)n;
    return (int)n;
}

/* one line without CRLF into out (cap); 1 ok, 0 eof, <0 error, -EPROTO too long */
static int rd_line(struct rd *d, char *out, size_t cap)
{
    size_t k = 0;
    for (;;) {
        if (d->pos >= d->len) {
            int e = rd_fill(d);
            if (e < 0) return e;
            if (e == 0) { out[k] = 0; return k ? 1 : 0; }
        }
        char ch = (char)d->buf[d->pos++];
        if (ch == '\n') { if (k && out[k - 1] == '\r') k--; out[k] = 0; return 1; }
        if (k + 1 >= cap) continue;          /* an over-long line: keep its start, drop the rest */
        out[k++] = ch;
    }
}

/* the body so far: what the sink took plus what waits in the stage */
static size_t got(const struct rd *d, const struct br_buf *b) { return b->len + d->slen; }

/* the gathered bytes to the sink */
static int stage_flush(struct rd *d, struct br_buf *b, const struct br_fetch_opts *o)
{
    if (!d->slen || !o || !(o->flags & BR_FETCH_SINK)) return 0;
    const struct br_fetch_sink *s = (const struct br_fetch_sink *)o;
    size_t n = d->slen;
    d->slen = 0;
    int e = s->fn(s->arg, d->stage, n);
    if (!e) b->len += n;
    return e;
}

static int put_body(struct rd *d, struct br_buf *b, const void *p, size_t n, size_t max, const struct br_fetch_opts *o, size_t total)
{
    if (got(d, b) + n > max) return -EFBIG;
    if (o && (o->flags & BR_FETCH_SINK)) {         /* streamed, nothing kept */
        const struct br_fetch_sink *s = (const struct br_fetch_sink *)o;
        if (!d->stage && n) d->stage = kmalloc(SINK_STAGE);
        if (!d->stage) {                           /* no memory for the stage: straight through */
            int e = n ? s->fn(s->arg, p, n) : 0;
            if (e) return e;
            b->len += n;
        } else {
            for (const uint8_t *q = p; n;) {
                size_t k = SINK_STAGE - d->slen < n ? SINK_STAGE - d->slen : n;
                memcpy(d->stage + d->slen, q, k);
                d->slen += k; q += k; n -= k;
                if (d->slen == SINK_STAGE) { int e = stage_flush(d, b, o); if (e) return e; }
            }
        }
        if (o->progress) o->progress(o->progress_arg, got(d, b), total);
        return 0;
    } else {
        br_buf_put(b, p, n);
        if (b->oom) return -ENOMEM;
    }
    if (o && o->progress) o->progress(o->progress_arg, b->len, total);
    return 0;
}

static int rd_body_n(struct rd *d, struct br_buf *b, size_t n, size_t max, const struct br_fetch_opts *o, size_t total)
{
    while (n) {
        if (d->pos >= d->len) {
            int e = rd_fill(d);
            if (e < 0) return e;
            if (e == 0) return -EPROTO;          /* closed early */
        }
        size_t take = (size_t)(d->len - d->pos);
        if (take > n) take = n;
        /* never cross the caller's ceiling: a sink that asked for less than
         * the body gets exactly max bytes and then -EFBIG, so a Range resume
         * can pick up where the stream stopped instead of refetching whole */
        if (take > max - got(d, b)) take = max - got(d, b);
        if (!take) return -EFBIG;
        int e = put_body(d, b, d->buf + d->pos, take, max, o, total);
        if (e) return e;
        d->pos += (int)take;
        n -= take;
    }
    return 0;
}

static int rd_body_close(struct rd *d, struct br_buf *b, size_t max, const struct br_fetch_opts *o)
{
    for (;;) {
        if (d->pos < d->len) {
            int e = put_body(d, b, d->buf + d->pos, (size_t)(d->len - d->pos), max, o, 0);
            if (e) return e;
            d->pos = d->len;
        }
        int e = rd_fill(d);
        if (e < 0) return got(d, b) && !(o && (o->flags & BR_FETCH_SINK)) ? 0 : e;     /* a reset after data: a page keeps what came, a download is not whole */
        if (e == 0) return 0;
    }
}

static int rd_body_chunked(struct rd *d, struct br_buf *b, size_t max, const struct br_fetch_opts *o)
{
    char line[256];
    for (;;) {
        int e = rd_line(d, line, sizeof line);
        if (e <= 0) return e ? e : -EPROTO;
        char *end;
        unsigned long n = kstrtoul(line, &end, 16);
        if (end == line) return -EPROTO;
        if (n == 0) {
            /* trailers */
            while ((e = rd_line(d, line, sizeof line)) > 0 && line[0]) { }
            return 0;
        }
        if (n > max) return -EFBIG;
        e = rd_body_n(d, b, n, max, o, 0);
        if (e) return e;
        e = rd_line(d, line, sizeof line);
        if (e < 0) return e;
    }
}

static int is_redirect(int st) { return st == 301 || st == 302 || st == 303 || st == 307 || st == 308; }

/* BR_FETCH_REQ: is header `name` among the caller's lines (hl, "Name: value\r\n" each)? */
static int req_has(const char *hl, const char *name)
{
    size_t n = strlen(name);
    for (const char *l = hl; l && *l; ) {
        if (!strncasecmp(l, name, n) && (l[n] == ':' || l[n] == ';')) return 1;
        const char *e = strchr(l, '\n');
        if (!e) break;
        l = e + 1;
    }
    return 0;
}

/* the caller's header lines into the request: "Name:" alone only removed ours, "Name;" goes empty; foreign: Authorization
 * and Cookie stay back (a redirect to another host) */
static void req_put_headers(struct br_buf *q, const char *hl, int foreign)
{
    for (const char *l = hl; l && *l; ) {
        const char *e = strchr(l, '\n'), *end = e ? e : l + strlen(l);
        const char *c = end;
        while (c > l && (c[-1] == '\r' || c[-1] == ' ' || c[-1] == '\t')) c--;
        size_t len = (size_t)(c - l);
        const char *colon = memchr(l, ':', len), *semi = memchr(l, ';', len);
        int skip = !len || (foreign && (!strncasecmp(l, "authorization:", 14) || !strncasecmp(l, "cookie:", 7)));
        if (!skip && colon) {
            const char *v = colon + 1;
            while (v < c && (*v == ' ' || *v == '\t')) v++;
            if (v < c) { br_buf_put(q, l, len); br_buf_puts(q, "\r\n"); }
        } else if (!skip && semi && semi + 1 == c) {
            br_buf_put(q, l, (size_t)(semi - l));
            br_buf_puts(q, ":\r\n");
        }
        if (!e) break;
        l = e + 1;
    }
}

static int fetch_http(const struct br_url *u, const struct br_fetch_opts *o, struct br_resp *r, char *location,
                      size_t loccap, const struct br_req *rq, uint64_t deadline, int foreign)
{
    int flags = o ? o->flags : 0;
    const char *hl = rq ? rq->headers : 0;
    int head = (flags & BR_FETCH_HEAD) || (rq && rq->method && !strcasecmp(rq->method, "HEAD"));
    size_t max = o && o->max_body ? o->max_body : BR_MAX_BODY;
    int tls = !strcmp(u->scheme, "https");
    int port = u->port ? u->port : tls ? 443 : 80;
    uint32_t t0 = clock_ms();
    location[0] = 0;
    if (!br_net) { set_reason(r, "no network"); return -ENETUNREACH; }
    struct br_conn *c = 0;
    char why[96] = "";
    uint32_t ctmo = rq && rq->connect_ms ? rq->connect_ms : BR_TIMEOUT_MS;
    if (deadline) {
        if (t0 >= deadline) { set_reason(r, br_strerror(-ETIMEDOUT)); return -ETIMEDOUT; }
        if (deadline - t0 < ctmo) ctmo = (uint32_t)(deadline - t0);
    }
    if (rq && rq->trace) {
        char tb[300];
        int n = ksnprintf(tb, sizeof tb, "Connecting to %s port %d%s\n", u->host, port, tls ? " (TLS)" : "");
        rq->trace(rq->trace_arg, '*', tb, (size_t)n);
    }
    int e = br_net->connect(&c, u->host, port, tls, !(flags & BR_FETCH_INSECURE), ctmo, why, sizeof why);
    if (e) {
        if (e == -ETIMEDOUT && deadline && clock_ms() >= deadline) { set_reason(r, "the time limit (curl -m) ran out"); return e; }
        set_reason(r, why[0] ? why : br_strerror(e));
        return e;
    }
    /* the request */
    struct br_buf q = { 0 };
    if (rq && rq->method && rq->method[0]) { br_buf_puts(&q, rq->method); br_buf_putc(&q, ' '); }
    else br_buf_puts(&q, head ? "HEAD " : "GET ");
    br_buf_puts(&q, u->path[0] ? u->path : "/");
    if (u->has_query) { br_buf_putc(&q, '?'); br_buf_puts(&q, u->query); }
    br_buf_puts(&q, " HTTP/1.1\r\n");
    if (!req_has(hl, "Host")) {
        br_buf_puts(&q, "Host: ");
        br_buf_puts(&q, u->host);
        if (u->port) { char pb[12]; ksnprintf(pb, sizeof pb, ":%d", u->port); br_buf_puts(&q, pb); }
        br_buf_puts(&q, "\r\n");
    }
    if (!req_has(hl, "User-Agent")) br_buf_puts(&q, "User-Agent: " UA "\r\n");
    if (!req_has(hl, "Accept")) br_buf_puts(&q, "Accept: text/html,application/xhtml+xml,image/png,image/jpeg,image/gif,*/*;q=0.8\r\n");
    if (!req_has(hl, "Accept-Language")) br_buf_puts(&q, "Accept-Language: en\r\n");
    if (!(flags & BR_FETCH_RAWBODY) && !req_has(hl, "Accept-Encoding")) br_buf_puts(&q, "Accept-Encoding: gzip, deflate\r\n");
    if (rq) {
        if (rq->auth && !foreign && !req_has(hl, "Authorization")) { br_buf_puts(&q, "Authorization: "); br_buf_puts(&q, rq->auth); br_buf_puts(&q, "\r\n"); }
        req_put_headers(&q, hl, foreign);
        int wants = rq->body || (rq->method && (!strcasecmp(rq->method, "POST") || !strcasecmp(rq->method, "PUT") || !strcasecmp(rq->method, "PATCH")));
        if (wants && !req_has(hl, "Content-Length")) {
            char cl[40];
            ksnprintf(cl, sizeof cl, "Content-Length: %llu\r\n", (unsigned long long)(rq->body ? rq->body_len : 0));
            br_buf_puts(&q, cl);
        }
    }
    if ((flags & (BR_FETCH_RANGE | BR_FETCH_SINK)) == (BR_FETCH_RANGE | BR_FETCH_SINK)) {
        char rb[48];
        ksnprintf(rb, sizeof rb, "Range: bytes=%llu-\r\n", (unsigned long long)((const struct br_fetch_sink *)o)->from);
        br_buf_puts(&q, rb);
    }
    if (!req_has(hl, "Connection")) br_buf_puts(&q, "Connection: close\r\n");
    br_buf_puts(&q, "\r\n");
    if (q.oom) { br_net->close(c); return -ENOMEM; }
    if (rq && rq->trace) rq->trace(rq->trace_arg, '>', q.p, q.len);
    long w = br_net->write(c, q.p, q.len);
    br_buf_free(&q);
    /* the body, in pieces (a write may take less than it is given) */
    if (w >= 0 && rq && rq->body && rq->body_len) {
        const uint8_t *bp = rq->body;
        for (size_t off = 0; off < rq->body_len && w >= 0; ) {
            size_t k = rq->body_len - off > 65536 ? 65536 : rq->body_len - off;
            w = br_net->write(c, bp + off, k);
            if (w == 0) w = -EPIPE;
            if (w > 0) off += (size_t)w;
            if (w >= 0 && deadline && clock_ms() >= deadline) w = -ETIMEDOUT;
        }
    }
    if (w < 0) { br_net->close(c); set_reason(r, br_strerror((int)w)); return (int)w; }
    struct rd *d = kzalloc(sizeof *d);
    char *line = kmalloc(8192);
    struct br_buf hb = { 0 }, body = { 0 };
    if (!d || !line) { kmfree(d); kmfree(line); br_net->close(c); return -ENOMEM; }
    d->c = c;
    d->deadline = deadline;
    long clen = -1;
    int chunked = 0, gz = 0, defl = 0;
    /* status line (skipping 1xx) */
    for (;;) {
        e = rd_line(d, line, 8192);
        if (e <= 0) { e = e ? e : -EPROTO; set_reason(r, e == -EPROTO ? "the server closed the connection" : br_strerror(e)); goto out; }
        if (strncmp(line, "HTTP/", 5)) { e = -EPROTO; set_reason(r, "not an HTTP server"); goto out; }
        const char *sp = strchr(line, ' ');
        r->status = sp ? (int)kstrtol(sp + 1, 0, 10) : 0;
        const char *rs = sp ? strchr(sp + 1, ' ') : 0;
        set_reason(r, rs ? rs + 1 : "");
        if (!r->ttfb_ms) r->ttfb_ms = clock_ms() - t0;
        br_buf_free(&hb);
        br_buf_puts(&hb, line);
        br_buf_puts(&hb, "\r\n");
        /* headers */
        for (;;) {
            e = rd_line(d, line, 8192);
            if (e < 0) { set_reason(r, br_strerror(e)); goto out; }
            if (e == 0 || !line[0]) break;
            if (hb.len > HDR_MAX) { e = -EPROTO; set_reason(r, "headers too long"); goto out; }
            br_buf_puts(&hb, line);
            br_buf_puts(&hb, "\r\n");
            char *colon = strchr(line, ':');
            if (!colon) continue;
            *colon = 0;
            char *v = colon + 1;
            while (*v == ' ' || *v == '\t') v++;
            if (ieq(line, "content-length")) clen = kstrtol(v, 0, 10);
            else if (ieq(line, "transfer-encoding")) chunked = strstr(v, "chunked") || strstr(v, "Chunked");
            else if (ieq(line, "content-encoding")) { gz = strstr(v, "gzip") != 0; defl = strstr(v, "deflate") != 0; }
            else if (ieq(line, "content-type")) parse_ctype(v, r);
            else if (ieq(line, "location")) strlcpy(location, v, loccap);
        }
        if (r->status >= 100 && r->status < 200 && r->status != 101) { clen = -1; chunked = 0; continue; }
        break;
    }
    if (hb.oom) { e = -ENOMEM; goto out; }
    if (rq && rq->trace) rq->trace(rq->trace_arg, '<', hb.p, hb.len);
    r->headers = hb.p;
    hb.p = 0;
    if (head || r->status == 204 || r->status == 304) e = 0;
    else if (is_redirect(r->status) && location[0] && !(flags & BR_FETCH_NOREDIR)) e = 0;   /* body not needed */
    else if (chunked) e = rd_body_chunked(d, &body, max, o);
    else if (clen >= 0) {
        if ((size_t)clen <= max) {
            e = rd_body_n(d, &body, (size_t)clen, max, o, (size_t)clen);
        } else if (flags & BR_FETCH_SINK) {
            /* the sink asked for less than the body (a Range resume that was
               cut on purpose, or a server ignoring the Range): stream up to
               the ceiling, then report the overflow so the caller can resume
               from where the stream stopped instead of refetching whole */
            e = rd_body_n(d, &body, max, max, o, (size_t)clen);
            if (!e) e = -EFBIG;
        } else {
            e = -EFBIG;
        }
    }
    else e = rd_body_close(d, &body, max, o);
    {
        int fe = stage_flush(d, &body, o);          /* what was gathered, also after an error */
        if (!e) e = fe;
    }
    if (e == -ETIMEDOUT && deadline && clock_ms() >= deadline) { set_reason(r, "the time limit (curl -m) ran out"); goto out; }
    if (e) { set_reason(r, br_strerror(e)); goto out; }
    if ((gz || defl) && body.len && !(flags & BR_FETCH_RAWBODY)) {
        if (flags & BR_FETCH_SINK) { e = -EPROTO; set_reason(r, "a compressed body cannot be streamed"); goto out; }
        void *dec = 0;
        size_t dl = 0;
        int ie = gz ? inflate_gzip(body.p, body.len, &dec, &dl, max) : inflate_zlib(body.p, body.len, &dec, &dl, max);
        if (ie && defl) ie = inflate_raw(body.p, body.len, &dec, &dl, max);
        if (ie) { e = ie == -EFBIG ? -EFBIG : -EPROTO; set_reason(r, "the page's compression is damaged"); goto out; }
        br_buf_free(&body);
        uint8_t *b2 = krealloc(dec, dl + 1);
        if (!b2) { kmfree(dec); e = -ENOMEM; goto out; }
        b2[dl] = 0;
        r->body = b2;
        r->len = dl;
    } else if (flags & BR_FETCH_SINK) {
        if (!(r->body = kzalloc(1))) { e = -ENOMEM; goto out; }
        r->len = body.len;
    } else {
        if (!body.p) br_buf_put(&body, "", 0);
        if (body.oom) { e = -ENOMEM; goto out; }
        r->body = (uint8_t *)body.p;
        r->len = body.len;
        body.p = 0;
    }
    e = 0;
out:
    /* a streamed body that broke says how much the sink took, so
     * the caller resumes there (Range) instead of at byte 0 every time */
    if (e && (flags & BR_FETCH_SINK)) r->len = body.len;
    br_buf_free(&hb);
    br_buf_free(&body);
    kmfree(line);
    kmfree(d->stage);
    kmfree(d);
    br_net->close(c);
    r->ms = clock_ms() - t0;
    return e;
}

/* ------------------------------------------------------------ fetch */
int br_fetch(const char *url, const struct br_fetch_opts *o, struct br_resp *r)
{
    memset(r, 0, sizeof *r);
    struct br_url *u = kmalloc(sizeof *u);
    char *cur = kmalloc(BR_URL_MAX), *loc = kmalloc(BR_URL_MAX);
    int e = 0;
    uint32_t t0 = clock_ms();
    /* BR_FETCH_REQ: a copy, as a redirect may turn it into a GET */
    struct br_req rq0, *rq = 0;
    char host0[sizeof u->host];
    uint64_t deadline = 0;
    int max_hops = 5;
    host0[0] = 0;
    if (o && (o->flags & BR_FETCH_REQ) && o->req) {
        rq0 = *o->req;
        rq = &rq0;
        if (rq->timeout_ms) deadline = clock_ms() + rq->timeout_ms;
        if (rq->max_redirs) max_hops = rq->max_redirs < 0 ? 0 : rq->max_redirs;
    }
    if (!u || !cur || !loc) { e = -ENOMEM; goto done; }
    strlcpy(cur, url, BR_URL_MAX);
    for (int hop = 0;; hop++) {
        strlcpy(r->url, cur, sizeof r->url);
        if (!strncasecmp(cur, "data:", 5)) { e = fetch_data(cur, r); break; }
        if (!strcasecmp(cur, "about:blank")) {
            r->body = kzalloc(1);
            r->status = 200;
            strlcpy(r->ctype, "text/html", sizeof r->ctype);
            e = r->body ? 0 : -ENOMEM;
            break;
        }
        if (!strcasecmp(cur, "about:home")) {
            br_url_parse("file:///usr/share/www/index.html", u);
            e = fetch_file(u, o, r);
            break;
        }
        if ((e = br_url_parse(cur, u))) { set_reason(r, "that address is not valid"); break; }
        if (!strcmp(u->scheme, "file")) { e = fetch_file(u, o, r); if (e) r->len = 0; break; }
        if (strcmp(u->scheme, "http") && strcmp(u->scheme, "https")) {
            e = -EPROTONOSUPPORT;
            ksnprintf(r->reason, sizeof r->reason, "%s: addresses are not supported", u->scheme);
            break;
        }
        if (!host0[0]) strlcpy(host0, u->host, sizeof host0);
        e = fetch_http(u, o, r, loc, BR_URL_MAX, rq, deadline, strcasecmp(u->host, host0) != 0);
        if (e) break;
        if (is_redirect(r->status) && loc[0] && !(o && (o->flags & BR_FETCH_NOREDIR))) {
            if (hop >= max_hops) { e = -ELOOP; set_reason(r, rq ? "too many redirects (curl --max-redirs)" : br_strerror(e)); break; }
            if (rq && rq->method && strcasecmp(rq->method, "HEAD") &&
                (r->status == 303 || ((r->status == 301 || r->status == 302) && !strcasecmp(rq->method, "POST")))) {
                rq->method = 0; rq->body = 0; rq->body_len = 0;                 /* on as a GET, without the body (as curl) */
            }
            char *nx = kmalloc(BR_URL_MAX);
            if (!nx) { e = -ENOMEM; break; }
            if (br_url_resolve(cur, loc, nx, BR_URL_MAX)) { kmfree(nx); break; }
            /* the fragment carries over when the new one has none */
            strlcpy(cur, nx, BR_URL_MAX);
            kmfree(nx);
            int st = r->status;
            (void)st;
            kmfree(r->body);
            kmfree(r->headers);
            r->body = 0;
            r->headers = 0;
            r->len = 0;
            r->ctype[0] = r->charset[0] = 0;
            r->redirects = hop + 1;
            continue;
        }
        break;
    }
    r->ms = clock_ms() - t0;
done:
    kmfree(u);
    kmfree(cur);
    kmfree(loc);
    if (e) {
        kmfree(r->body); kmfree(r->headers); r->body = 0; r->headers = 0;
        if (!(o && (o->flags & BR_FETCH_SINK))) r->len = 0;   /* a sink's r->len: the bytes it took (fetch_http) */
        if (!r->reason[0]) set_reason(r, br_strerror(e));
    }
    return e;
}

void br_resp_free(struct br_resp *r)
{
    kmfree(r->body);
    kmfree(r->headers);
    r->body = 0;
    r->headers = 0;
    r->len = 0;
}
