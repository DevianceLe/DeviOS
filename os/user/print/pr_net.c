/* pr_net.c -- dv-print's network side (package print, docs/printing.md): IPP over HTTP/1.1 to the printer (ipps through lib/net's
 * TLS, without checking the certificate: printers make their own), the jobs, and one-shot mDNS questions to find printers.
 *
 * mDNS: DeviOS's network stack sends to a group (net_mcast.h) but does not take frames sent to one (ip_input keeps only its own
 * address and broadcasts), so dv-print asks the way RFC 6762 section 6.7 calls "legacy unicast". */
#include "print.h"
#include "tls.h"

#define CONNECT_MS 6000
#define REPLY_MS   120000                       /* a printer may take its time with a big document */
#define RESP_MAX   (4u << 20)

struct conn { net_sock s; tls_conn *t; };

static int resolve_local(const char *host, uint32_t *addr);
static int resolve(const char *host, uint32_t *addr)
{
    if (!net_parse_ip(host, addr)) return 0;
    size_t l = strlen(host);
    if (l > 6 && !strcasecmp(host + l - 6, ".local")) return resolve_local(host, addr);
    uint32_t a[4];
    int n = net_resolve(host, a, 4, 5000);
    if (n > 0) { *addr = a[0]; return 0; }
    return n < 0 ? n : -EHOSTUNREACH;
}
static int c_open(struct conn *c, const struct pr_uri *u, char *err, size_t ecap)
{
    uint32_t addr;
    c->s = -1; c->t = 0;
    int r = resolve(u->host, &addr);
    if (r) { ksnprintf(err, ecap, "its address %s could not be found", u->host); return r; }
    c->s = net_socket(NET_TCP);
    if (c->s < 0) { ksnprintf(err, ecap, "no network socket (%s)", kstrerror(c->s)); return c->s; }
    r = net_connect(c->s, addr, (uint16_t)u->port, CONNECT_MS);
    if (r) { ksnprintf(err, ecap, "it does not answer (%s)", kstrerror(r)); net_close(c->s); c->s = -1; return r; }
    if (u->tls) {
        int e = 0;
        c->t = tls_connect(c->s, 0, 0 /* TLS_VERIFY_NONE: a printer's certificate is its own */, CONNECT_MS, &e);
        if (!c->t) { ksnprintf(err, ecap, "no secure connection (%s)", tls_strerror(e)); net_close(c->s); c->s = -1; return e ? e : -EPROTO; }
    }
    return 0;
}
static int c_write(struct conn *c, const void *d, size_t n)
{
    ssize_t r = c->t ? tls_write(c->t, d, n) : net_send(c->s, d, n, 0);
    return r == (ssize_t)n ? 0 : r < 0 ? (int)r : -EIO;
}
static ssize_t c_read(struct conn *c, void *d, size_t n, uint32_t ms)
{
    return c->t ? tls_read(c->t, d, n, ms) : net_recv(c->s, d, n, 0, ms);
}
static void c_close(struct conn *c)
{
    if (c->t) tls_close(c->t);
    if (c->s >= 0) net_close(c->s);
    c->t = 0; c->s = -1;
}

/* the body of a chunked reply, when all of it came: 1 (out has it), 0 not yet, -1 broken */
static int unchunk(const uint8_t *d, size_t n, struct pb *out)
{
    size_t i = 0;
    out->n = 0;
    for (;;) {
        size_t len = 0, j = i;
        int digits = 0;
        while (j < n && k_isxdigit(d[j])) { len = len * 16 + (size_t)(k_isdigit(d[j]) ? d[j] - '0' : (d[j] | 32) - 'a' + 10); j++; digits++; }
        while (j < n && d[j] != '\n') j++;                  /* chunk extensions */
        if (j >= n) return 0;
        if (!digits || len > RESP_MAX) return -1;
        j++;
        if (!len) return 1;
        if (j + len + 2 > n) return 0;
        pb_put(out, d + j, len);
        i = j + len + 2;
    }
}
static const char *find_hdr(const char *h, const char *name)
{
    size_t l = strlen(name);
    for (const char *p = h; (p = strchr(p, '\n')); ) {
        p++;
        if (!strncasecmp(p, name, l) && p[l] == ':') { p += l + 1; while (*p == ' ') p++; return p; }
    }
    return 0;
}

/* one IPP request (and the document at docpath after it) to uri; resp gets the reply's IPP message.  0, -errno */
static int ipp_call(const char *uri, struct pb *req, const char *docpath, struct pb *resp, pr_progress cb, void *arg, char *err, size_t ecap)
{
    struct pr_uri u;
    char e2[2];
    if (!err) { err = e2; ecap = sizeof e2; }
    err[0] = 0;
    if (pr_uri_parse(uri, &u)) { ksnprintf(err, ecap, "that is not a printer's address (ipp://HOST/ipp/print)"); return -EINVAL; }
    if (req->bad) { ksnprintf(err, ecap, "out of memory"); return -ENOMEM; }
    uint64_t dlen = 0;
    int fd = -1;
    if (docpath) {
        struct vfs_stat st;
        if (vfs_stat(docpath, &st)) { ksnprintf(err, ecap, "the document went missing"); return -ENOENT; }
        dlen = st.size;
        fd = dv_open(docpath, DV_O_CLOEXEC, 0);
        if (fd < 0) { ksnprintf(err, ecap, "the document can't be read"); return fd; }
    }
    struct conn c;
    int r = c_open(&c, &u, err, ecap);
    if (r) { if (fd >= 0) dv_close(fd); return r; }
    char h[512];
    int hl = ksnprintf(h, sizeof h, "POST %s HTTP/1.1\r\nHost: %s:%d\r\nContent-Type: application/ipp\r\nContent-Length: %lu\r\n"
                       "User-Agent: DeviOS dv-print/1\r\nConnection: close\r\n\r\n", u.path, u.host, u.port, (unsigned long)(req->n + dlen));
    r = c_write(&c, h, (size_t)hl);
    if (!r) r = c_write(&c, req->d, req->n);
    if (!r && fd >= 0) {
        uint8_t *buf = kmalloc(65536);
        uint64_t sent = 0;
        int last = -1;
        if (!buf) r = -ENOMEM;
        while (!r && sent < dlen) {
            long n = dv_read(fd, buf, 65536);
            if (n <= 0) { r = n < 0 ? (int)n : -EIO; break; }
            r = c_write(&c, buf, (size_t)n);
            sent += (uint64_t)n;
            int pm = (int)(sent * 1000 / (dlen ? dlen : 1));
            if (cb && pm / 50 != last) { last = pm / 50; cb(arg, pm, "Sending"); }
        }
        kmfree(buf);
    }
    if (fd >= 0) dv_close(fd);
    if (r) { ksnprintf(err, ecap, "sending stopped (%s)", kstrerror(r)); c_close(&c); return r; }
    /* the reply */
    struct pb in = { 0 };
    uint8_t buf[8192];
    size_t body = 0;
    long clen = -1;
    int chunked = 0, status = 0, done = 0;
    while (!done) {
        ssize_t n = c_read(&c, buf, sizeof buf, REPLY_MS);
        if (n < 0) { r = (int)n; break; }
        if (n == 0) break;
        pb_put(&in, buf, (size_t)n);
        if (in.bad || in.n > RESP_MAX) { r = -E2BIG; break; }
        while (!body) {
            const char *s = (const char *)in.d, *e = strstr(s, "\r\n\r\n");
            if (!e) break;
            status = (int)kstrtol(s + 9, 0, 10);
            if (status == 100) {                                 /* "Continue": the real one follows */
                size_t skip = (size_t)(e + 4 - s);
                memmove(in.d, in.d + skip, in.n - skip + 1);
                in.n -= skip;
                continue;
            }
            body = (size_t)(e + 4 - s);
            ((char *)in.d)[body - 2] = 0;                       /* the headers end here, for find_hdr */
            const char *v = find_hdr(s, "Content-Length");
            if (v) clen = kstrtol(v, 0, 10);
            v = find_hdr(s, "Transfer-Encoding");
            if (v && !strncasecmp(v, "chunked", 7)) chunked = 1;
        }
        if (!body) continue;
        if (chunked) { int k = unchunk(in.d + body, in.n - body, resp); if (k) { done = 1; if (k < 0) r = -EPROTO; } }
        else if (clen >= 0 && in.n - body >= (size_t)clen) done = 1;
    }
    c_close(&c);
    if (!body) {
        kmfree(in.d);
        ksnprintf(err, ecap, "no answer (%s)", r ? kstrerror(r) : "it closed the connection");
        return r ? r : -EPROTO;
    }
    if (!chunked) { resp->n = 0; pb_put(resp, in.d + body, clen >= 0 && (size_t)clen < in.n - body ? (size_t)clen : in.n - body); }
    kmfree(in.d);
    if (status != 200) {
        if (status == 401) ksnprintf(err, ecap, "it asks for a password (dv-print can't give one yet)");
        else if (status == 426) ksnprintf(err, ecap, "it wants a secure connection: add it as ipps://");
        else if (status == 404) ksnprintf(err, ecap, "no printer at that path (HTTP 404); most printers use /ipp/print");
        else ksnprintf(err, ecap, "it answered HTTP %d", status);
        return -EPROTO;
    }
    if (r && !resp->n) { ksnprintf(err, ecap, "the answer broke off (%s)", kstrerror(r)); return r; }
    return 0;
}
/* the message's status: 0 for an ok one, else -EPROTO with the printer's words in err */
static int ipp_ok(const struct ipp_msg *m, char *err, size_t ecap)
{
    if (m->status < 0x0100) return 0;
    char msg[160];
    ipp_astr(ipp_find(m, IPP_G_OP, "status-message", 0), msg, sizeof msg);
    ksnprintf(err, ecap, "the printer said %s%s%s", ipp_status_text(m->status), msg[0] ? ": " : "", msg);
    return -EPROTO;
}
static int reqid(void) { static int id; return ++id; }

int pr_attrs(const char *uri, struct pr_caps *c, char *err, size_t ecap)
{
    struct pb q = { 0 }, a = { 0 };
    char e2[2];
    if (!err) { err = e2; ecap = sizeof e2; }
    ipp_begin(&q, IPP_GET_PRINTER_ATTRIBUTES, reqid(), uri);
    ipp_str(&q, IPP_T_NAME, "requesting-user-name", "devios");
    ipp_str(&q, IPP_T_KEYWORD, "requested-attributes", "all");
    ipp_end(&q);
    int r = ipp_call(uri, &q, 0, &a, 0, 0, err, ecap);
    pb_free(&q);
    if (!r) {
        struct ipp_msg m;
        if (ipp_parse(a.d, a.n, &m)) { ksnprintf(err, ecap, "its answer is not IPP"); r = -EPROTO; }
        else { r = ipp_ok(&m, err, ecap); if (!r) pr_caps_read(&m, c); ipp_free(&m); }
    }
    pb_free(&a);
    return r;
}

int pr_send(const char *uri, const char *path, const char *mime, const char *jobname, const struct pr_opts *o,
            const struct pr_caps *c, int raster_pages, pr_progress cb, void *arg, int *job, char *err, size_t ecap)
{
    struct pb q = { 0 }, a = { 0 };
    ipp_begin(&q, IPP_PRINT_JOB, reqid(), uri);
    ipp_str(&q, IPP_T_NAME, "requesting-user-name", "devios");
    ipp_str(&q, IPP_T_NAME, "job-name", jobname && jobname[0] ? jobname : "DeviOS document");
    ipp_str(&q, IPP_T_MIME, "document-format", mime);
    ipp_group(&q, IPP_G_JOB);
    if (o->copies > 1) ipp_int(&q, IPP_T_INTEGER, "copies", o->copies > c->copies_max ? c->copies_max : o->copies);
    if (c->duplex && o->sides) ipp_str(&q, IPP_T_KEYWORD, "sides", o->sides == 1 ? "one-sided" : o->sides == 2 ? "two-sided-long-edge" : "two-sided-short-edge");
    if (c->color) ipp_str(&q, IPP_T_KEYWORD, "print-color-mode", o->mono ? "monochrome" : "color");
    if (o->media[0]) ipp_str(&q, IPP_T_KEYWORD, "media", o->media);
    if (!raster_pages && o->pages[0] && !strcmp(mime, "application/pdf")) {          /* only when the printer said it can (pr_doc.c) */
        int first = 1;
        for (const char *p = o->pages; *p; ) {
            char *e;
            long lo = kstrtol(p, &e, 10), hi = lo;
            if (e == p) break;
            p = e;
            if (*p == '-') { p++; hi = k_isdigit(*p) ? kstrtol(p, &e, 10) : 0x7FFFFFFF; p = e > p ? e : p; }
            ipp_range(&q, first ? "page-ranges" : 0, (int)lo, (int)hi);
            first = 0;
            while (*p == ',' || *p == ' ') p++;
        }
    }
    if (!strncmp(mime, "image/jpeg", 10) || !strncmp(mime, "image/png", 9)) ipp_str(&q, IPP_T_KEYWORD, "print-scaling", "fit");
    ipp_end(&q);
    int r = ipp_call(uri, &q, path, &a, cb, arg, err, ecap);
    pb_free(&q);
    if (!r) {
        struct ipp_msg m;
        if (ipp_parse(a.d, a.n, &m)) { ksnprintf(err, ecap, "its answer is not IPP"); r = -EPROTO; }
        else {
            r = ipp_ok(&m, err, ecap);
            if (!r) *job = ipp_aint(ipp_find(&m, IPP_G_JOB, "job-id", 0));
            ipp_free(&m);
        }
    }
    pb_free(&a);
    return r;
}

int pr_job(const char *uri, int id, struct pr_job *j)
{
    struct pb q = { 0 }, a = { 0 };
    ipp_begin(&q, IPP_GET_JOB_ATTRIBUTES, reqid(), uri);
    ipp_int(&q, IPP_T_INTEGER, "job-id", id);
    ipp_str(&q, IPP_T_NAME, "requesting-user-name", "devios");
    ipp_str(&q, IPP_T_KEYWORD, "requested-attributes", "job-id");
    ipp_str(&q, IPP_T_KEYWORD, 0, "job-state");
    ipp_str(&q, IPP_T_KEYWORD, 0, "job-state-reasons");
    ipp_str(&q, IPP_T_KEYWORD, 0, "job-impressions-completed");
    ipp_end(&q);
    int r = ipp_call(uri, &q, 0, &a, 0, 0, 0, 0);
    pb_free(&q);
    if (!r) {
        struct ipp_msg m;
        if (ipp_parse(a.d, a.n, &m)) r = -EPROTO;
        else { r = m.status < 0x0100 && pr_jobs_read(&m, j, 1) == 1 ? 0 : -ENOENT; ipp_free(&m); }
    }
    pb_free(&a);
    return r;
}

int pr_jobs(const char *uri, struct pr_job *j, int max)
{
    struct pb q = { 0 }, a = { 0 };
    ipp_begin(&q, IPP_GET_JOBS, reqid(), uri);
    ipp_str(&q, IPP_T_NAME, "requesting-user-name", "devios");
    ipp_str(&q, IPP_T_KEYWORD, "which-jobs", "not-completed");
    ipp_str(&q, IPP_T_KEYWORD, "requested-attributes", "job-id");
    static const char *const ra[] = { "job-state", "job-name", "job-state-reasons", "job-originating-user-name", "job-impressions-completed" };
    for (int i = 0; i < 5; i++) ipp_str(&q, IPP_T_KEYWORD, 0, ra[i]);
    ipp_end(&q);
    int r = ipp_call(uri, &q, 0, &a, 0, 0, 0, 0);
    pb_free(&q);
    if (!r) {
        struct ipp_msg m;
        if (ipp_parse(a.d, a.n, &m)) r = -EPROTO;
        else { r = m.status < 0x0100 ? pr_jobs_read(&m, j, max) : -EPROTO; ipp_free(&m); }
    }
    pb_free(&a);
    return r;
}

int pr_cancel(const char *uri, int id, char *err, size_t ecap)
{
    struct pb q = { 0 }, a = { 0 };
    ipp_begin(&q, IPP_CANCEL_JOB, reqid(), uri);
    ipp_int(&q, IPP_T_INTEGER, "job-id", id);
    ipp_str(&q, IPP_T_NAME, "requesting-user-name", "devios");
    ipp_end(&q);
    int r = ipp_call(uri, &q, 0, &a, 0, 0, err, ecap);
    pb_free(&q);
    if (!r) {
        struct ipp_msg m;
        if (ipp_parse(a.d, a.n, &m)) { ksnprintf(err, ecap, "its answer is not IPP"); r = -EPROTO; }
        else { r = ipp_ok(&m, err, ecap); ipp_free(&m); }
    }
    pb_free(&a);
    return r;
}

/* ------------------------------------------------------------ mDNS */
static void mdns_dest(uint32_t *addr, uint16_t *port)
{
    *addr = 0xE00000FBu;                                        /* 224.0.0.251 */
    *port = 5353;
    const char *t = dv_getenv("DV_PRINT_MDNS");
    if (t && *t) {
        char h[40];
        strlcpy(h, t, sizeof h);
        char *c = strchr(h, ':');
        if (c) { *c = 0; *port = (uint16_t)kstrtol(c + 1, 0, 10); }
        net_parse_ip(h, addr);
    }
}
/* asks names (types) for ms, twice; the records of every answer into rr after the have already there: the new count */
static int mdns_ask(const char *const *names, const int *types, int nq, int ms, struct mdns_rr *rr, int max, int have)
{
    uint8_t *buf = kmalloc(9000);
    if (!buf) return have;
    net_sock s = net_socket(NET_UDP);
    if (s < 0) { kmfree(buf); return have; }
    net_bind(s, 0, 0);
    uint32_t da; uint16_t dp;
    mdns_dest(&da, &dp);
    int ql = mdns_query(buf, 1500, (uint16_t)(rng_u32() | 1), names, types, nq);
    uint16_t id = (uint16_t)(buf[0] << 8 | buf[1]);
    if (ql > 0) net_sendto(s, buf, (size_t)ql, da, dp);
    uint64_t start = clock_ms(), again = start + (uint64_t)ms / 3;
    int sent2 = 0;
    for (;;) {
        uint64_t now = clock_ms();
        if (now >= start + (uint64_t)ms) break;
        if (!sent2 && now >= again && ql > 0) {                 /* once more: a packet on Wi-Fi gets lost */
            mdns_query(buf, 1500, id, names, types, nq);
            net_sendto(s, buf, (size_t)ql, da, dp);
            sent2 = 1;
        }
        uint64_t until = sent2 ? start + (uint64_t)ms : again;
        uint32_t fa; uint16_t fp;
        ssize_t n = net_recvfrom(s, buf, 9000, 0, (uint32_t)(until > now ? until - now : 1), &fa, &fp);
        if (n == -ETIMEDOUT || n == -EAGAIN) continue;
        if (n < 12) { if (n < 0) dv_sleep_ms(20); continue; }
        int k = mdns_parse(buf, (int)n, rr + have, max - have);
        if (k > 0) have += k;
        if (have >= max) break;
    }
    net_close(s);
    kmfree(buf);
    return have;
}
static int resolve_local(const char *host, uint32_t *addr)
{
    struct mdns_rr *rr = kzalloc(16 * sizeof *rr);
    if (!rr) return -ENOMEM;
    const char *nm[1] = { host };
    int ty[1] = { MDNS_A };
    int n = mdns_ask(nm, ty, 1, 1500, rr, 16, 0), r = -EHOSTUNREACH;
    for (int i = 0; i < n; i++) if (rr[i].type == MDNS_A && !strcasecmp(rr[i].name, host)) { *addr = rr[i].addr; r = 0; break; }
    kmfree(rr);
    return r;
}
int pr_find(struct pr_found *f, int max, int ms)
{
    const int RR = 96;
    struct mdns_rr *rr = kzalloc((size_t)RR * sizeof *rr);
    if (!rr) return 0;
    const char *nm[2] = { "_ipp._tcp.local", "_ipps._tcp.local" };
    int ty[2] = { MDNS_PTR, MDNS_PTR };
    int n = mdns_ask(nm, ty, 2, ms, rr, RR, 0);
    int nf = mdns_printers(rr, n, f, max);
    char (*names)[256] = kmalloc(16 * 256);
    int types[16];
    int q = names ? mdns_missing(f, nf, rr, n, names, types, 16) : 0;
    if (q > 0) {                                                /* a responder that gave the PTR alone: its SRV, TXT, A */
        const char *np[16];
        for (int i = 0; i < q; i++) np[i] = names[i];
        n = mdns_ask(np, types, q, ms / 2 > 600 ? ms / 2 : 600, rr, RR, n);
        nf = mdns_printers(rr, n, f, max);
        q = mdns_missing(f, nf, rr, n, names, types, 16);
        if (q > 0) {
            for (int i = 0; i < q; i++) np[i] = names[i];
            n = mdns_ask(np, types, q, 600, rr, RR, n);
            nf = mdns_printers(rr, n, f, max);
        }
    }
    kmfree(names);
    kmfree(rr);
    int k = 0;                                                  /* only those with an address */
    for (int i = 0; i < nf; i++) if (f[i].addr && f[i].port) f[k++] = f[i];
    return k;
}
void pr_found_uri(const struct pr_found *f, char *uri, size_t cap)
{
    char ip[20];
    net_format_ip(f->addr, ip, sizeof ip);
    const char *rp = f->rp;
    while (*rp == '/') rp++;
    ksnprintf(uri, cap, "%s://%s:%d/%s", f->tls ? "ipps" : "ipp", ip, f->port, rp);
}
