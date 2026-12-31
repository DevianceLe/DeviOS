/* pr_core.c -- dv-print's thinking without the network or a screen (package print, docs/printing.md): IPP messages, a printer's
 * answers, one-shot mDNS, printers.conf, the PDFs DeviOS makes itself and PWG raster.  pr_core.h says what each part is. */
#include "pr_core.h"
#ifdef PR_HOST_TEST
#include <stdarg.h>
#define kvsnprintf vsnprintf
size_t strlcpy(char *d, const char *s, size_t cap)
{
    size_t n = strlen(s);
    if (cap) { size_t k = n < cap - 1 ? n : cap - 1; memcpy(d, s, k); d[k] = 0; }
    return n;
}
size_t strlcat(char *d, const char *s, size_t cap)
{
    size_t l = strnlen(d, cap);
    return l == cap ? cap + strlen(s) : l + strlcpy(d + l, s, cap - l);
}
#endif

/* ------------------------------------------------------------ a growing buffer */
void pb_put(struct pb *b, const void *d, size_t n)
{
    if (b->bad) return;
    if (b->n + n + 1 > b->cap) {
        size_t c = b->cap ? b->cap : 4096;
        while (c < b->n + n + 1) c *= 2;
        uint8_t *x = krealloc(b->d, c);
        if (!x) { b->bad = 1; return; }
        b->d = x; b->cap = c;
    }
    memcpy(b->d + b->n, d, n);
    b->n += n;
    b->d[b->n] = 0;
}
void pb_u8(struct pb *b, unsigned v) { uint8_t c = (uint8_t)v; pb_put(b, &c, 1); }
void pb_be16(struct pb *b, unsigned v) { uint8_t c[2] = { (uint8_t)(v >> 8), (uint8_t)v }; pb_put(b, c, 2); }
void pb_be32(struct pb *b, uint32_t v) { uint8_t c[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v }; pb_put(b, c, 4); }
void pb_str(struct pb *b, const char *s) { pb_put(b, s, strlen(s)); }
void pb_fmt(struct pb *b, const char *fmt, ...)
{
    char t[1024];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    int n = kvsnprintf(t, sizeof t, fmt, ap);
    __builtin_va_end(ap);
    if (n < 0) return;
    pb_put(b, t, (size_t)n < sizeof t ? (size_t)n : sizeof t - 1);
}
void pb_free(struct pb *b) { kmfree(b->d); b->d = 0; b->n = b->cap = 0; b->bad = 0; }

/* ------------------------------------------------------------ IPP */
void ipp_begin(struct pb *b, int op, int reqid, const char *printer_uri)
{
    pb_u8(b, 2); pb_u8(b, 0);
    pb_be16(b, (unsigned)op);
    pb_be32(b, (uint32_t)reqid);
    pb_u8(b, IPP_G_OP);
    ipp_str(b, IPP_T_CHARSET, "attributes-charset", "utf-8");
    ipp_str(b, IPP_T_LANGUAGE, "attributes-natural-language", "en");
    if (printer_uri) ipp_str(b, IPP_T_URI, "printer-uri", printer_uri);
}
void ipp_group(struct pb *b, int tag) { pb_u8(b, (unsigned)tag); }
static void ipp_name(struct pb *b, int tag, const char *name)
{
    size_t n = name ? strlen(name) : 0;
    pb_u8(b, (unsigned)tag);
    pb_be16(b, (unsigned)n);
    if (n) pb_put(b, name, n);
}
void ipp_str(struct pb *b, int tag, const char *name, const char *v)
{
    size_t n = strlen(v);
    if (n > 1023) n = 1023;
    ipp_name(b, tag, name);
    pb_be16(b, (unsigned)n);
    pb_put(b, v, n);
}
void ipp_int(struct pb *b, int tag, const char *name, int v)
{
    ipp_name(b, tag, name);
    if (tag == IPP_T_BOOLEAN) { pb_be16(b, 1); pb_u8(b, v ? 1 : 0); }
    else { pb_be16(b, 4); pb_be32(b, (uint32_t)v); }
}
void ipp_range(struct pb *b, const char *name, int lo, int hi)
{
    ipp_name(b, IPP_T_RANGE, name);
    pb_be16(b, 8); pb_be32(b, (uint32_t)lo); pb_be32(b, (uint32_t)hi);
}
void ipp_end(struct pb *b) { pb_u8(b, IPP_G_END); }

int ipp_parse(const uint8_t *d, size_t n, struct ipp_msg *m)
{
    memset(m, 0, sizeof *m);
    if (n < 9) return -1;
    m->version = d[0] << 8 | d[1];
    m->status = d[2] << 8 | d[3];
    m->reqid = (int)((uint32_t)d[4] << 24 | (uint32_t)d[5] << 16 | (uint32_t)d[6] << 8 | d[7]);
    size_t i = 8;
    int group = 0, gno = 0, depth = 0, cap = 0;
    const char *last = 0;
    int lastn = 0;
    while (i < n) {
        int tag = d[i++];
        if (tag == IPP_G_END) { m->data = i; return 0; }
        if (tag < 0x10) { group = tag; gno++; continue; }
        if (tag == 0x7F) { if (i + 4 > n) break; tag = (int)((uint32_t)d[i] << 24 | (uint32_t)d[i + 1] << 16 | d[i + 2] << 8 | d[i + 3]); i += 4; }
        if (i + 2 > n) break;
        int nl = d[i] << 8 | d[i + 1];
        i += 2;
        if (i + (size_t)nl + 2 > n) break;
        const char *name = (const char *)d + i;
        i += (size_t)nl;
        int vl = d[i] << 8 | d[i + 1];
        i += 2;
        if (i + (size_t)vl > n) break;
        if (m->n == cap) {
            int c = cap ? cap * 2 : 64;
            struct ipp_attr *x = krealloc(m->a, (size_t)c * sizeof *x);
            if (!x) { ipp_free(m); return -1; }
            m->a = x; cap = c;
        }
        struct ipp_attr *a = &m->a[m->n++];
        a->group = (uint8_t)group; a->gno = gno; a->tag = (uint8_t)tag; a->v = d + i; a->vlen = vl;
        if (tag == IPP_T_ENDCOL) depth--;
        a->depth = depth < 0 ? 0 : depth;
        if (nl) { a->name = name; a->nlen = nl; if (!a->depth) { last = name; lastn = nl; } }
        else if (!a->depth) { a->name = last; a->nlen = 0; (void)lastn; }
        else a->name = 0;
        if (tag == IPP_T_BEGCOL) depth++;
        i += (size_t)vl;
    }
    ipp_free(m);
    return -1;
}
void ipp_free(struct ipp_msg *m) { kmfree(m->a); m->a = 0; m->n = 0; }

static int name_is(const struct ipp_attr *a, const char *name, int nl)
{
    if (!a->name) return 0;
    const char *e = a->name;
    int l = a->nlen;
    if (!l) {                       /* an additional value: its name is the one before; compare up to the length of name */
        return 0;
    }
    return l == nl && !memcmp(e, name, (size_t)nl);
}
const struct ipp_attr *ipp_find(const struct ipp_msg *m, int group, const char *name, int from)
{
    int nl = (int)strlen(name);
    for (int i = from < 0 ? 0 : from; i < m->n; i++) {
        const struct ipp_attr *a = &m->a[i];
        if (a->depth || (group && a->group != group)) continue;
        if (name_is(a, name, nl)) return a;
    }
    return 0;
}
int ipp_aint(const struct ipp_attr *a)
{
    if (!a) return 0;
    if (a->vlen == 1) return a->v[0];
    if (a->vlen >= 4) return (int)((uint32_t)a->v[0] << 24 | (uint32_t)a->v[1] << 16 | (uint32_t)a->v[2] << 8 | a->v[3]);
    return 0;
}
int ipp_astr(const struct ipp_attr *a, char *out, size_t cap)
{
    if (!cap) return 0;
    out[0] = 0;
    if (!a) return 0;
    const uint8_t *v = a->v;
    int n = a->vlen;
    if (a->tag == IPP_T_TEXTLANG || a->tag == IPP_T_NAMELANG) {         /* language length, language, text length, text */
        if (n < 4) return 0;
        int ll = v[0] << 8 | v[1];
        if (2 + ll + 2 > n) return 0;
        int tl = v[2 + ll] << 8 | v[3 + ll];
        v += 4 + ll;
        n = tl < n - 4 - ll ? tl : n - 4 - ll;
    }
    if (a->tag == IPP_T_INTEGER || a->tag == IPP_T_ENUM) return ksnprintf(out, cap, "%d", ipp_aint(a));
    if (a->tag == IPP_T_BOOLEAN) return ksnprintf(out, cap, "%s", ipp_aint(a) ? "true" : "false");
    if ((size_t)n >= cap) n = (int)cap - 1;
    for (int i = 0; i < n; i++) out[i] = v[i] < 0x20 ? ' ' : (char)v[i];
    out[n] = 0;
    return n;
}
int ipp_values(const struct ipp_msg *m, int i, char *out, size_t cap, char sep)
{
    int k = 0;
    if (cap) out[0] = 0;
    if (i < 0 || i >= m->n) return 0;
    for (int j = i; j < m->n; j++) {
        const struct ipp_attr *a = &m->a[j];
        if (a->depth) continue;
        if (j > i && a->nlen) break;
        if (a->tag == IPP_T_BEGCOL || a->tag == IPP_T_ENDCOL) { k++; continue; }
        char v[256];
        ipp_astr(a, v, sizeof v);
        size_t l = strlen(out);
        if (k && l + 1 < cap) { out[l] = sep; out[l + 1] = 0; }
        strlcat(out, v, cap);
        k++;
    }
    return k;
}
const char *ipp_status_text(int s)
{
    static const struct { int s; const char *t; } t[] = {
        { 0x0000, "successful-ok" }, { 0x0001, "successful-ok-ignored-or-substituted-attributes" }, { 0x0002, "successful-ok-conflicting-attributes" },
        { 0x0400, "client-error-bad-request" }, { 0x0401, "client-error-forbidden" }, { 0x0402, "client-error-not-authenticated" },
        { 0x0403, "client-error-not-authorized" }, { 0x0404, "client-error-not-possible" }, { 0x0405, "client-error-timeout" },
        { 0x0406, "client-error-not-found" }, { 0x0407, "client-error-gone" }, { 0x0408, "client-error-request-entity-too-large" },
        { 0x040A, "client-error-document-format-not-supported" }, { 0x040B, "client-error-attributes-or-values-not-supported" },
        { 0x040C, "client-error-uri-scheme-not-supported" }, { 0x040E, "client-error-conflicting-attributes" },
        { 0x0500, "server-error-internal-error" }, { 0x0501, "server-error-operation-not-supported" },
        { 0x0502, "server-error-service-unavailable" }, { 0x0503, "server-error-version-not-supported" }, { 0x0504, "server-error-device-error" },
        { 0x0505, "server-error-temporary-error" }, { 0x0506, "server-error-not-accepting-jobs" }, { 0x0507, "server-error-busy" },
        { 0x0508, "server-error-job-canceled" } };
    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) if (t[i].s == s) return t[i].t;
    return s < 0x0100 ? "successful" : s < 0x0500 ? "client-error" : "server-error";
}
const char *ipp_state_text(int st) { return st == 3 ? "idle" : st == 4 ? "printing" : st == 5 ? "stopped" : "unknown"; }
const char *ipp_job_state_text(int st)
{
    static const char *const t[] = { "pending", "held", "processing", "stopped", "canceled", "aborted", "completed" };
    return st >= 3 && st <= 9 ? t[st - 3] : "unknown";
}

/* ------------------------------------------------------------ a printer's answers */
static int is(const char *a, const char *b) { return !strcmp(a, b); }
static void add_word(char *list, size_t cap, const char *w)
{
    if (!*w) return;
    if (*list) strlcat(list, " ", cap);
    strlcat(list, w, cap);
}
int pr_caps_takes(const struct pr_caps *c, const char *mime)
{
    size_t l = strlen(mime);
    for (const char *p = c->formats; (p = strstr(p, mime)); p += l)
        if ((p == c->formats || p[-1] == ' ') && (p[l] == ' ' || !p[l])) return 1;
    return 0;
}
void pr_caps_read(const struct ipp_msg *m, struct pr_caps *c)
{
    memset(c, 0, sizeof *c);
    c->copies_max = 1;
    char cur[64] = "", v[256];
    int k = 0;
    for (int i = 0; i < m->n; i++) {
        const struct ipp_attr *a = &m->a[i];
        if (a->depth || a->tag == IPP_T_ENDCOL) continue;
        if (a->nlen) { int l = a->nlen < 63 ? a->nlen : 63; memcpy(cur, a->name, (size_t)l); cur[l] = 0; k = 0; }
        else k++;
        if (a->tag == IPP_T_BEGCOL) continue;
        ipp_astr(a, v, sizeof v);
        if (is(cur, "printer-name") && !k) strlcpy(c->name, v, sizeof c->name);
        else if (is(cur, "printer-make-and-model") && !k) strlcpy(c->model, v, sizeof c->model);
        else if (is(cur, "printer-info") && !k) strlcpy(c->info, v, sizeof c->info);
        else if (is(cur, "printer-location") && !k) strlcpy(c->location, v, sizeof c->location);
        else if (is(cur, "printer-state-message") && !k) strlcpy(c->message, v, sizeof c->message);
        else if (is(cur, "printer-state")) c->state = ipp_aint(a);
        else if (is(cur, "printer-state-reasons")) add_word(c->reasons, sizeof c->reasons, v);
        else if (is(cur, "document-format-supported")) add_word(c->formats, sizeof c->formats, v);
        else if (is(cur, "print-color-mode-supported")) { if (is(v, "color")) c->color = 1; }
        else if (is(cur, "sides-supported")) { if (!strncmp(v, "two-sided", 9)) c->duplex = 1; }
        else if (is(cur, "page-ranges-supported")) c->page_ranges = ipp_aint(a);
        else if (is(cur, "copies-supported") && a->tag == IPP_T_RANGE && a->vlen == 8)
            c->copies_max = (int)((uint32_t)a->v[4] << 24 | (uint32_t)a->v[5] << 16 | (uint32_t)a->v[6] << 8 | a->v[7]);
        else if (is(cur, "queued-job-count")) c->jobs = ipp_aint(a);
        else if (is(cur, "media-default") && !k) strlcpy(c->media_default, v, sizeof c->media_default);
        else if (is(cur, "media-supported")) add_word(c->media, sizeof c->media, v);
        else if (is(cur, "sides-default") && !k) strlcpy(c->sides_default, v, sizeof c->sides_default);
        else if (is(cur, "print-color-mode-default") && !k) strlcpy(c->color_default, v, sizeof c->color_default);
        else if (is(cur, "pwg-raster-document-resolution-supported") && a->tag == IPP_T_RESOLUTION && a->vlen == 9 && c->nres < PR_RES) {
            int x = (int)((uint32_t)a->v[0] << 24 | (uint32_t)a->v[1] << 16 | (uint32_t)a->v[2] << 8 | a->v[3]);
            if (a->v[8] == 4) x = x * 254 / 100;           /* dots per cm */
            if (x > 0) c->res[c->nres++] = x;
        }
        else if (is(cur, "pwg-raster-document-type-supported")) add_word(c->pwg_types, sizeof c->pwg_types, v);
        else if (is(cur, "pwg-raster-document-sheet-back") && !k) strlcpy(c->sheet_back, v, sizeof c->sheet_back);
        else if (!strncmp(cur, "marker-", 7) && k < PR_MARKERS) {
            struct pr_marker *mk = &c->mk[k];
            const char *f = cur + 7;
            if (is(f, "names")) strlcpy(mk->name, v, sizeof mk->name);
            else if (is(f, "colors")) strlcpy(mk->color, v, sizeof mk->color);
            else if (is(f, "types")) strlcpy(mk->type, v, sizeof mk->type);
            else if (is(f, "levels")) mk->level = ipp_aint(a);
            else if (is(f, "low-levels")) mk->low = ipp_aint(a);
            else if (is(f, "high-levels")) mk->high = ipp_aint(a);
            else continue;
            if (k + 1 > c->nmk) c->nmk = k + 1;
        }
    }
    if (!c->reasons[0]) strlcpy(c->reasons, "none", sizeof c->reasons);
    c->pdf = pr_caps_takes(c, "application/pdf");
    c->pwg = pr_caps_takes(c, "image/pwg-raster");
    c->pclm = pr_caps_takes(c, "application/PCLm");
    c->urf = pr_caps_takes(c, "image/urf");
    c->jpeg = pr_caps_takes(c, "image/jpeg");
    c->png = pr_caps_takes(c, "image/png");
    c->text = pr_caps_takes(c, "text/plain");
    if (c->copies_max < 1) c->copies_max = 1;
}
int pr_jobs_read(const struct ipp_msg *m, struct pr_job *j, int max)
{
    int n = 0, gno = -1;
    char v[128];
    for (int i = 0; i < m->n; i++) {
        const struct ipp_attr *a = &m->a[i];
        if (a->group != IPP_G_JOB || a->depth || !a->nlen) continue;
        if (a->gno != gno) {
            if (n == max) break;
            gno = a->gno;
            memset(&j[n++], 0, sizeof *j);
        }
        struct pr_job *x = &j[n - 1];
        char nm[48];
        int l = a->nlen < 47 ? a->nlen : 47;
        memcpy(nm, a->name, (size_t)l); nm[l] = 0;
        ipp_astr(a, v, sizeof v);
        if (is(nm, "job-id")) x->id = ipp_aint(a);
        else if (is(nm, "job-state")) x->state = ipp_aint(a);
        else if (is(nm, "job-name")) strlcpy(x->name, v, sizeof x->name);
        else if (is(nm, "job-originating-user-name")) strlcpy(x->user, v, sizeof x->user);
        else if (is(nm, "job-state-reasons")) strlcpy(x->reasons, v, sizeof x->reasons);
        else if (is(nm, "job-impressions-completed") || is(nm, "job-media-sheets-completed")) { if (ipp_aint(a) > x->pages) x->pages = ipp_aint(a); }
    }
    return n;
}

/* ------------------------------------------------------------ addresses */
int pr_uri_parse(const char *uri, struct pr_uri *u)
{
    memset(u, 0, sizeof *u);
    const char *p;
    if (!strncmp(uri, "ipp://", 6)) { p = uri + 6; u->port = 631; }
    else if (!strncmp(uri, "ipps://", 7)) { p = uri + 7; u->port = 631; u->tls = 1; }
    else if (!strncmp(uri, "http://", 7)) { p = uri + 7; u->port = 80; }
    else if (!strncmp(uri, "https://", 8)) { p = uri + 8; u->port = 443; u->tls = 1; }
    else return -1;
    size_t h = 0;
    while (p[h] && p[h] != ':' && p[h] != '/' && p[h] != '?') h++;
    if (!h || h >= sizeof u->host) return -1;
    memcpy(u->host, p, h); u->host[h] = 0;
    for (size_t i = 0; i < h; i++) if (!(k_isalnum(u->host[i]) || u->host[i] == '.' || u->host[i] == '-' || u->host[i] == '_')) return -1;
    p += h;
    if (*p == ':') {
        long port = kstrtol(p + 1, 0, 10);
        if (port <= 0 || port > 65535) return -1;
        u->port = (int)port;
        p++;
        while (k_isdigit(*p)) p++;
    }
    if (*p && *p != '/') return -1;
    strlcpy(u->path, *p ? p : "/ipp/print", sizeof u->path);
    for (const char *c = u->path; *c; c++) if ((unsigned char)*c <= ' ' || *c == '"') return -1;
    return 0;
}
static long num1000(const char *s, const char **end)     /* "8.5" -> 8500 */
{
    long v = 0, f = 0, d = 1000;
    while (k_isdigit(*s)) v = v * 10 + (*s++ - '0');
    if (*s == '.') { s++; while (k_isdigit(*s)) { if (d > 1) { d /= 10; f += (*s - '0') * d; } s++; } }
    *end = s;
    return v * 1000 + f;
}
int pr_media_size(const char *media, int *w, int *h)
{
    const char *u = strrchr(media, '_');
    if (!u) return -1;
    const char *e;
    long a = num1000(u + 1, &e);
    if (*e != 'x' || e == u + 1) return -1;
    long b = num1000(e + 1, &e);
    if (!a || !b) return -1;
    if (!strcmp(e, "mm")) { *w = (int)(a / 10); *h = (int)(b / 10); }
    else if (!strcmp(e, "in")) { *w = (int)(a * 254 / 100); *h = (int)(b * 254 / 100); }
    else return -1;
    return 0;
}

/* ------------------------------------------------------------ mDNS */
static int put_name(uint8_t *o, int cap, int at, const char *name)
{
    char lab[64];
    const char *p = name;
    while (*p) {
        int l = 0;
        while (*p && *p != '.') {
            if (*p == '\\' && p[1]) p++;
            if (l < 63) lab[l++] = *p;
            p++;
        }
        if (*p == '.') p++;
        if (!l) continue;
        if (at + 1 + l >= cap) return -1;
        o[at++] = (uint8_t)l;
        memcpy(o + at, lab, (size_t)l);
        at += l;
    }
    if (at + 1 > cap) return -1;
    o[at++] = 0;
    return at;
}
int mdns_query(uint8_t *o, int cap, uint16_t id, const char *const *names, const int *types, int n)
{
    if (cap < 12) return -1;
    memset(o, 0, 12);
    o[0] = (uint8_t)(id >> 8); o[1] = (uint8_t)id;
    o[5] = (uint8_t)n;
    int at = 12;
    for (int i = 0; i < n; i++) {
        at = put_name(o, cap, at, names[i]);
        if (at < 0 || at + 4 > cap) return -1;
        o[at++] = (uint8_t)(types[i] >> 8); o[at++] = (uint8_t)types[i];
        o[at++] = 0x80; o[at++] = 1;                                    /* QU, class IN */
    }
    return at;
}
/* the name at o into out (labels joined by '.', a '.' inside a label as "\."); the offset after it, -1 broken */
static int get_name(const uint8_t *p, int len, int o, char *out, int cap)
{
    int end = -1, jumps = 0, w = 0;
    out[0] = 0;
    for (;;) {
        if (o >= len) return -1;
        int l = p[o];
        if (!l) { o++; break; }
        if ((l & 0xC0) == 0xC0) {
            if (o + 1 >= len || ++jumps > 20) return -1;
            if (end < 0) end = o + 2;
            o = (l & 0x3F) << 8 | p[o + 1];
            continue;
        }
        if (l > 63 || o + 1 + l > len) return -1;
        if (w && w < cap - 1) out[w++] = '.';
        for (int i = 0; i < l; i++) {
            char c = (char)p[o + 1 + i];
            if (c == '.' || c == '\\') { if (w < cap - 1) out[w++] = '\\'; }
            if (w < cap - 1) out[w++] = c ? c : ' ';
        }
        out[w] = 0;
        o += 1 + l;
    }
    return end >= 0 ? end : o;
}
int mdns_parse(const uint8_t *p, int len, struct mdns_rr *rr, int max)
{
    if (len < 12) return -1;
    if (!(p[2] & 0x80)) return 0;                                       /* a question, not an answer */
    int qd = p[4] << 8 | p[5], an = p[6] << 8 | p[7], ns = p[8] << 8 | p[9], ar = p[10] << 8 | p[11];
    int o = 12, n = 0;
    char tmp[256];
    for (int i = 0; i < qd; i++) {
        o = get_name(p, len, o, tmp, sizeof tmp);
        if (o < 0 || o + 4 > len) return -1;
        o += 4;
    }
    for (int i = 0; i < an + ns + ar; i++) {
        struct mdns_rr r;
        memset(&r, 0, sizeof r);
        o = get_name(p, len, o, r.name, sizeof r.name);
        if (o < 0 || o + 10 > len) return n ? n : -1;
        r.type = p[o] << 8 | p[o + 1];
        r.ttl = (uint32_t)p[o + 4] << 24 | (uint32_t)p[o + 5] << 16 | (uint32_t)p[o + 6] << 8 | p[o + 7];
        int rl = p[o + 8] << 8 | p[o + 9];
        o += 10;
        if (o + rl > len) return n ? n : -1;
        int keep = 1;
        if (r.type == MDNS_PTR) keep = get_name(p, len, o, r.target, sizeof r.target) >= 0;
        else if (r.type == MDNS_SRV && rl >= 7) { r.port = p[o + 4] << 8 | p[o + 5]; keep = get_name(p, len, o + 6, r.target, sizeof r.target) >= 0; }
        else if (r.type == MDNS_A && rl == 4) r.addr = (uint32_t)p[o] << 24 | (uint32_t)p[o + 1] << 16 | (uint32_t)p[o + 2] << 8 | p[o + 3];
        else if (r.type == MDNS_TXT) {
            int w = 0;
            for (int t = o; t < o + rl; ) {
                int sl = p[t++];
                if (t + sl > o + rl) break;
                if (sl && w + sl + 2 < (int)sizeof r.txt) {
                    if (w) r.txt[w++] = '\n';
                    for (int k = 0; k < sl; k++) r.txt[w++] = p[t + k] == '\n' ? ' ' : (char)p[t + k];
                    r.txt[w] = 0;
                    r.txtn++;
                }
                t += sl;
            }
        } else keep = 0;
        o += rl;
        if (keep && n < max) rr[n++] = r;
    }
    return n;
}
int mdns_txt(const char *txt, const char *key, char *out, size_t cap)
{
    size_t kl = strlen(key);
    for (const char *l = txt; l && *l; ) {
        const char *e = strchr(l, '\n');
        size_t ll = e ? (size_t)(e - l) : strlen(l);
        if (ll > kl && l[kl] == '=' && !strncasecmp(l, key, kl)) {
            size_t vl = ll - kl - 1;
            if (vl >= cap) vl = cap - 1;
            memcpy(out, l + kl + 1, vl); out[vl] = 0;
            return 1;
        }
        l = e ? e + 1 : 0;
    }
    return 0;
}
static int name_eq(const char *a, const char *b) { return !strcasecmp(a, b); }
static int ends_with(const char *s, const char *t)
{
    size_t a = strlen(s), b = strlen(t);
    return a > b && s[a - b - 1] == '.' && !strcasecmp(s + a - b, t);
}
static void instance_label(const char *inst, char *out, size_t cap)
{
    size_t w = 0;
    for (const char *p = inst; *p && w + 1 < cap; p++) {
        if (*p == '\\' && p[1]) { out[w++] = *++p; continue; }
        if (*p == '.') break;
        out[w++] = *p;
    }
    out[w] = 0;
}
int mdns_printers(const struct mdns_rr *rr, int n, struct pr_found *out, int max)
{
    int nf = 0;
    for (int pass = 0; pass < 2; pass++)                            /* ipp first: plain IPP is preferred when both are there */
        for (int i = 0; i < n; i++) {
            const struct mdns_rr *r = &rr[i];
            const char *svc = pass ? "_ipps._tcp.local" : "_ipp._tcp.local";
            if (r->type != MDNS_PTR || !name_eq(r->name, svc) || !ends_with(r->target, svc)) continue;
            char label[128];
            instance_label(r->target, label, sizeof label);
            int dup = 0;
            for (int k = 0; k < nf; k++) if (!strcmp(out[k].instance, label)) dup = 1;
            if (dup || nf == max) continue;
            struct pr_found *f = &out[nf];
            memset(f, 0, sizeof *f);
            strlcpy(f->instance, label, sizeof f->instance);
            f->tls = pass;
            strlcpy(f->rp, "ipp/print", sizeof f->rp);
            for (int k = 0; k < n; k++) {
                const struct mdns_rr *s = &rr[k];
                if (!name_eq(s->name, r->target)) continue;
                if (s->type == MDNS_SRV) { strlcpy(f->host, s->target, sizeof f->host); f->port = s->port; }
                if (s->type == MDNS_TXT) {
                    char v[96];
                    if (mdns_txt(s->txt, "rp", v, sizeof v)) strlcpy(f->rp, v, sizeof f->rp);
                    if (mdns_txt(s->txt, "ty", v, sizeof v)) strlcpy(f->model, v, sizeof f->model);
                    mdns_txt(s->txt, "pdl", f->pdl, sizeof f->pdl);
                    if (mdns_txt(s->txt, "Color", v, sizeof v)) f->color = v[0] == 'T' || v[0] == 't';
                    if (mdns_txt(s->txt, "Duplex", v, sizeof v)) f->duplex = v[0] == 'T' || v[0] == 't';
                }
            }
            if (f->host[0])
                for (int k = 0; k < n; k++)
                    if (rr[k].type == MDNS_A && name_eq(rr[k].name, f->host)) { f->addr = rr[k].addr; break; }
            if (!f->model[0]) strlcpy(f->model, label, sizeof f->model);
            nf++;
        }
    return nf;
}
int mdns_missing(const struct pr_found *f, int nf, const struct mdns_rr *rr, int n, char names[][256], int *types, int max)
{
    int q = 0;
    (void)rr; (void)n;
    for (int i = 0; i < nf && q + 2 <= max; i++) {
        if (!f[i].host[0]) {
            char inst[256], *w = inst;
            for (const char *p = f[i].instance; *p && w < inst + 200; p++) { if (*p == '.' || *p == '\\') *w++ = '\\'; *w++ = *p; }
            *w = 0;
            strlcpy(names[q], inst, 200);
            strlcat(names[q], f[i].tls ? "._ipps._tcp.local" : "._ipp._tcp.local", 256);
            types[q++] = MDNS_SRV;
            strlcpy(names[q], names[q - 1], 256);
            types[q++] = MDNS_TXT;
        } else if (!f[i].addr) {
            strlcpy(names[q], f[i].host, 256);
            types[q++] = MDNS_A;
        }
    }
    return q;
}

/* ------------------------------------------------------------ printers.conf */
static void trim(char *s)
{
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r')) s[--n] = 0;
    size_t i = 0;
    while (s[i] == ' ' || s[i] == '\t') i++;
    if (i) memmove(s, s + i, n - i + 1);
}
void pr_conf_parse(const char *text, struct pr_conf *c)
{
    memset(c, 0, sizeof *c);
    struct pr_conf_printer *p = 0;
    for (const char *l = text; l && *l; ) {
        const char *e = strchr(l, '\n');
        size_t n = e ? (size_t)(e - l) : strlen(l);
        char line[300];
        if (n >= sizeof line) n = sizeof line - 1;
        memcpy(line, l, n); line[n] = 0;
        trim(line);
        l = e ? e + 1 : 0;
        if (!line[0] || line[0] == '#') continue;
        if (line[0] == '[') {
            char *r = strchr(line, ']');
            if (!r) continue;
            *r = 0;
            p = c->n < PR_MAX ? &c->p[c->n++] : 0;
            if (p) { memset(p, 0, sizeof *p); strlcpy(p->name, line + 1, sizeof p->name); trim(p->name); }
            continue;
        }
        char *q = strchr(line, '=');
        if (!q) continue;
        *q++ = 0;
        trim(line); trim(q);
        if (!p) { if (!strcmp(line, "default")) strlcpy(c->dflt, q, sizeof c->dflt); continue; }
        if (!strcmp(line, "uri")) strlcpy(p->uri, q, sizeof p->uri);
        else if (!strcmp(line, "info")) strlcpy(p->info, q, sizeof p->info);
        else if (!strcmp(line, "media")) strlcpy(p->media, q, sizeof p->media);
        else if (!strcmp(line, "sides")) strlcpy(p->sides, q, sizeof p->sides);
        else if (!strcmp(line, "mono")) p->mono = q[0] == '1' || q[0] == 'y';
    }
    for (int i = 0; i < c->n; )                     /* a printer without an address is no printer */
        if (!c->p[i].name[0] || !c->p[i].uri[0]) { memmove(&c->p[i], &c->p[i + 1], (size_t)(c->n - i - 1) * sizeof c->p[0]); c->n--; }
        else i++;
}
void pr_conf_format(const struct pr_conf *c, struct pb *o)
{
    pb_str(o, "# printers.conf -- the printers of this computer (dv-print, Settings > Printers; docs/printing.md)\n");
    if (c->dflt[0]) pb_fmt(o, "default=%s\n", c->dflt);
    for (int i = 0; i < c->n; i++) {
        const struct pr_conf_printer *p = &c->p[i];
        pb_fmt(o, "\n[%s]\nuri=%s\n", p->name, p->uri);
        if (p->info[0]) pb_fmt(o, "info=%s\n", p->info);
        if (p->media[0]) pb_fmt(o, "media=%s\n", p->media);
        if (p->sides[0]) pb_fmt(o, "sides=%s\n", p->sides);
        if (p->mono) pb_str(o, "mono=1\n");
    }
}
int pr_conf_find(const struct pr_conf *c, const char *name)
{
    for (int i = 0; i < c->n; i++) if (!strcasecmp(c->p[i].name, name)) return i;
    return -1;
}
void pr_name_from(const char *words, char *out, size_t cap)
{
    size_t w = 0;
    int skip = 0, dash = 0;
    for (const char *p = words; *p && w + 2 < cap && w < 40; p++) {
        if (*p == '[' || *p == '(') { skip++; continue; }
        if (*p == ']' || *p == ')') { if (skip) skip--; continue; }
        if (skip) continue;
        if (k_isalnum(*p) || *p == '_') { if (dash && w) out[w++] = '-'; dash = 0; out[w++] = *p; }
        else dash = 1;
    }
    out[w] = 0;
    if (!w) strlcpy(out, "printer", cap);
}

/* ------------------------------------------------------------ documents */
int doc_kind(const uint8_t *h, size_t n)
{
    if (n >= 5 && !memcmp(h, "%PDF-", 5)) return DOC_PDF;
    if (n >= 8 && !memcmp(h, "\x89PNG\r\n\x1a\n", 8)) return DOC_PNG;
    if (n >= 3 && h[0] == 0xFF && h[1] == 0xD8 && h[2] == 0xFF) return DOC_JPEG;
    if (n >= 4 && !memcmp(h, "RaS2", 4)) return DOC_PWG;
    if ((n >= 4 && !memcmp(h, "GIF8", 4)) || (n >= 2 && h[0] == 'B' && h[1] == 'M')) return DOC_IMAGE;
    if ((n >= 2 && h[0] == '%' && h[1] == '!') || (n >= 1 && h[0] == 0x1B)) return DOC_UNKNOWN;   /* PostScript, PCL: not text to list */
    if (!n) return DOC_TEXT;
    size_t bad = 0;
    for (size_t i = 0; i < n; i++) {
        uint8_t c = h[i];
        if (!c) return DOC_UNKNOWN;
        if (c < 0x20 && c != '\n' && c != '\r' && c != '\t' && c != '\f' && c != 0x1B) bad++;
        else if (c >= 0x80) {                                               /* UTF-8: a lead byte and its followers */
            int k = c >= 0xF0 && c < 0xF8 ? 3 : c >= 0xE0 ? 2 : c >= 0xC2 && c < 0xE0 ? 1 : -1;
            if (k < 0) { bad++; continue; }
            for (int j = 1; j <= k && i + 1 < n; j++, i++) if ((h[i + 1] & 0xC0) != 0x80) { bad++; break; }
        }
    }
    return bad * 50 > n ? DOC_UNKNOWN : DOC_TEXT;
}
const char *doc_mime(int k)
{
    return k == DOC_PDF ? "application/pdf" : k == DOC_TEXT ? "text/plain" : k == DOC_JPEG ? "image/jpeg" : k == DOC_PNG ? "image/png" :
           k == DOC_PWG ? "image/pwg-raster" : "application/octet-stream";
}

/* PDF: objects 1 the catalog, 2 the pages, 3-5 the fonts, then the pages' own; the page list is written last */
#define PDF_OBJS 16384
struct pdf { struct pb *o; uint32_t off[PDF_OBJS]; int next, kids[PDF_OBJS / 2], nkids; };
static void pdf_start(struct pdf *p, struct pb *o)
{
    memset(p, 0, sizeof *p);
    p->o = o;
    p->next = 6;
    pb_str(o, "%PDF-1.4\n%\xE2\xE3\xCF\xD3\n");
    p->off[1] = (uint32_t)o->n;
    pb_str(o, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    static const char *const f[] = { "Courier", "Helvetica", "Helvetica-Bold" };
    for (int i = 0; i < 3; i++) {
        p->off[3 + i] = (uint32_t)o->n;
        pb_fmt(o, "%d 0 obj\n<< /Type /Font /Subtype /Type1 /BaseFont /%s /Encoding /WinAnsiEncoding >>\nendobj\n", 3 + i, f[i]);
    }
}
static int pdf_obj(struct pdf *p)
{
    if (p->next >= PDF_OBJS) { p->o->bad = 1; return PDF_OBJS - 1; }
    p->off[p->next] = (uint32_t)p->o->n;
    pb_fmt(p->o, "%d 0 obj\n", p->next);
    return p->next++;
}
static void pdf_stream(struct pdf *p, const char *dict, const uint8_t *d, size_t n)
{
    pdf_obj(p);
    pb_fmt(p->o, "<< %s/Length %lu >>\nstream\n", dict, (unsigned long)n);
    pb_put(p->o, d, n);
    pb_str(p->o, "\nendstream\nendobj\n");
}
/* a page with the content c (and an image as /Im1 when img > 0) */
static void pdf_page(struct pdf *p, struct pb *c, int img, int wpt, int hpt)
{
    int cs = p->next;
    pdf_stream(p, "", c->d ? c->d : (const uint8_t *)"", c->n);
    int pg = pdf_obj(p);
    pb_fmt(p->o, "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 %d %d] /Contents %d 0 R\n   /Resources << /Font << /F1 3 0 R /F2 4 0 R /F3 5 0 R >>", wpt, hpt, cs);
    if (img > 0) pb_fmt(p->o, " /XObject << /Im1 %d 0 R >>", img);
    pb_str(p->o, " >> >>\nendobj\n");
    if (p->nkids < PDF_OBJS / 2) p->kids[p->nkids++] = pg;
    else p->o->bad = 1;                                       /* too many pages: no PDF rather than a cut one */
}
static int pdf_finish(struct pdf *p)
{
    struct pb *o = p->o;
    p->off[2] = (uint32_t)o->n;
    pb_str(o, "2 0 obj\n<< /Type /Pages /Kids [");
    for (int i = 0; i < p->nkids; i++) pb_fmt(o, "%s%d 0 R", i ? " " : "", p->kids[i]);
    pb_fmt(o, "] /Count %d >>\nendobj\n", p->nkids);
    uint32_t x = (uint32_t)o->n;
    pb_fmt(o, "xref\n0 %d\n0000000000 65535 f \n", p->next);
    for (int i = 1; i < p->next; i++) pb_fmt(o, "%010u 00000 n \n", p->off[i]);
    pb_fmt(o, "trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%u\n%%%%EOF\n", p->next, x);
    return o->bad ? -1 : p->nkids;
}
/* UTF-8 text as a PDF string in WinAnsi: ( ) \ escaped, other bytes as \ooo */
static void pdf_text_str(struct pb *c, const char *s, size_t n)
{
    pb_u8(c, '(');
    for (size_t i = 0; i < n; ) {
        uint8_t ch = (uint8_t)s[i];
        uint32_t cp = ch;
        int len = 1;
        if (ch >= 0xC0) {
            int k = ch >= 0xF0 ? 3 : ch >= 0xE0 ? 2 : 1;
            cp = ch & (0x3F >> k);
            for (int j = 1; j <= k; j++) cp = cp << 6 | (i + (size_t)j < n ? (uint8_t)s[i + (size_t)j] & 0x3F : 0);
            len = 1 + k;
        }
        i += (size_t)len;
        int b;
        if (cp < 0x80) b = (int)cp;
        else if (cp >= 0xA0 && cp <= 0xFF) b = (int)cp;
        else if (cp == 0x20AC) b = 0x80;
        else if (cp == 0x2018) b = 0x91; else if (cp == 0x2019) b = 0x92; else if (cp == 0x201C) b = 0x93; else if (cp == 0x201D) b = 0x94;
        else if (cp == 0x2022) b = 0x95; else if (cp == 0x2013) b = 0x96; else if (cp == 0x2014) b = 0x97; else if (cp == 0x2026) b = 0x85;
        else b = '?';
        if (b == '(' || b == ')' || b == '\\') { pb_u8(c, '\\'); pb_u8(c, (unsigned)b); }
        else if (b < 0x20 || b >= 0x7F) pb_fmt(c, "\\%03o", b);
        else pb_u8(c, (unsigned)b);
    }
    pb_u8(c, ')');
}
int pdf_text(struct pb *out, const char *t, size_t n, int wpt, int hpt)
{
    struct pdf *pp = kzalloc(sizeof *pp);
    if (!pp) return -1;
    pdf_start(pp, out);
    const int margin = 40, lh = 12;
    int cols = (wpt - 2 * margin) / 6, rows = (hpt - 2 * margin) / lh;
    if (cols < 20) cols = 20;
    if (rows < 10) rows = 10;
    struct pb c = { 0 };
    int row = 0;
    char line[512];
    size_t i = 0;
    int ended = 0;
    while (!ended) {
        int w = 0, col = 0, ff = 0;
        while (i < n && t[i] != '\n' && t[i] != '\f') {                 /* a line, cut at cols characters */
            uint8_t ch = (uint8_t)t[i];
            if (ch == '\r') { i++; continue; }
            if (ch == '\t') { int to = (col / 8 + 1) * 8; if (to > cols) break; while (col < to && w < 500) { line[w++] = ' '; col++; } i++; continue; }
            int len = ch >= 0xF0 ? 4 : ch >= 0xE0 ? 3 : ch >= 0xC0 ? 2 : 1;
            if (col >= cols || w + len >= 500) break;
            for (int k = 0; k < len && i < n; k++) line[w++] = ch < 0x20 ? ' ' : t[i++];
            col++;
        }
        if (i < n && t[i] == '\n') i++;
        else if (i < n && t[i] == '\f') { i++; ff = 1; }
        if (!row) { pb_fmt(&c, "BT /F1 10 Tf %d TL %d %d Td\n", lh, margin, hpt - margin - 10); }
        pdf_text_str(&c, line, (size_t)w);
        pb_str(&c, " Tj T*\n");
        row++;
        ended = i >= n;
        if (row >= rows || ff || ended) {
            pb_str(&c, "ET\n");
            pdf_page(pp, &c, 0, wpt, hpt);
            c.n = 0;
            row = 0;
        }
    }
    pb_free(&c);
    int r = pdf_finish(pp);
    kmfree(pp);
    return r;
}
/* where a picture of w x h goes on the page: fitted inside 18 pt margins, turned when that fits better (integers only: programs
 * are built with -mgeneral-regs-only) */
static void fit(struct pb *c, int w, int h, int wpt, int hpt)
{
    long aw = wpt - 36, ah = hpt - 36;
    int turn = (w > h) != (aw > ah) && w != h;
    long iw = turn ? h : w, ih = turn ? w : h, dw, dh;
    if (aw * ih <= ah * iw) { dw = aw; dh = ih * aw / iw; }
    else { dh = ah; dw = iw * ah / ih; }
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    long x = (wpt - dw) / 2, y = (hpt - dh) / 2;
    /* the cm matrix maps the unit square onto the picture */
    if (!turn) pb_fmt(c, "q %ld 0 0 %ld %ld %ld cm /Im1 Do Q\n", dw, dh, x, y);
    else pb_fmt(c, "q 0 %ld %ld 0 %ld %ld cm /Im1 Do Q\n", dh, -dw, x + dw, y);
}
int pdf_jpeg(struct pb *out, const uint8_t *j, size_t n, int wpt, int hpt)
{
    int w = 0, h = 0, comp = 0, adobe = 0;
    for (size_t i = 2; i + 9 < n; ) {
        if (j[i] != 0xFF) return -1;
        int mk = j[i + 1];
        if (mk == 0xFF) { i++; continue; }
        size_t l = (size_t)(j[i + 2] << 8 | j[i + 3]);
        if (mk == 0xEE && l >= 12 && !memcmp(j + i + 4, "Adobe", 5)) adobe = 1;
        if ((mk >= 0xC0 && mk <= 0xC3) || (mk >= 0xC5 && mk <= 0xC7) || (mk >= 0xC9 && mk <= 0xCB) || (mk >= 0xCD && mk <= 0xCF)) {
            if (mk != 0xC0 && mk != 0xC1 && mk != 0xC2) return -1;      /* lossless and arithmetic ones: PDF readers vary */
            h = j[i + 5] << 8 | j[i + 6];
            w = j[i + 7] << 8 | j[i + 8];
            comp = j[i + 9];
            break;
        }
        i += 2 + l;
    }
    if (w <= 0 || h <= 0 || (comp != 1 && comp != 3 && comp != 4)) return -1;
    struct pdf *pp = kzalloc(sizeof *pp);
    if (!pp) return -1;
    pdf_start(pp, out);
    char dict[200];
    ksnprintf(dict, sizeof dict, "/Type /XObject /Subtype /Image /Width %d /Height %d /ColorSpace /%s /BitsPerComponent 8 %s/Filter /DCTDecode ",
              w, h, comp == 1 ? "DeviceGray" : comp == 3 ? "DeviceRGB" : "DeviceCMYK", comp == 4 && adobe ? "/Decode [1 0 1 0 1 0 1 0] " : "");
    int img = pp->next;
    pdf_stream(pp, dict, j, n);
    struct pb c = { 0 };
    fit(&c, w, h, wpt, hpt);
    pdf_page(pp, &c, img, wpt, hpt);
    pb_free(&c);
    int r = pdf_finish(pp);
    kmfree(pp);
    return r;
}
int pdf_rgb(struct pb *out, const uint8_t *rgb, int w, int h, int wpt, int hpt)
{
    struct pdf *pp = kzalloc(sizeof *pp);
    if (!pp) return -1;
    pdf_start(pp, out);
    char dict[160];
    ksnprintf(dict, sizeof dict, "/Type /XObject /Subtype /Image /Width %d /Height %d /ColorSpace /DeviceRGB /BitsPerComponent 8 ", w, h);
    int img = pp->next;
    pdf_stream(pp, dict, rgb, (size_t)w * (size_t)h * 3);
    struct pb c = { 0 };
    fit(&c, w, h, wpt, hpt);
    pdf_page(pp, &c, img, wpt, hpt);
    pb_free(&c);
    int r = pdf_finish(pp);
    kmfree(pp);
    return r;
}
static void circle(struct pb *c, int x, int y, int r)
{
    int k = r * 5523 / 10000;
    pb_fmt(c, "%d %d m %d %d %d %d %d %d c %d %d %d %d %d %d c\n", x + r, y, x + r, y + k, x + k, y + r, x, y + r, x - k, y + r, x - r, y + k, x - r, y);
    pb_fmt(c, "%d %d %d %d %d %d c %d %d %d %d %d %d c\n", x - r, y - k, x - k, y - r, x, y - r, x + k, y - r, x + r, y - k, x + r, y);
}
static void text_at(struct pb *c, int font, int size, int x, int y, const char *s)
{
    pb_fmt(c, "BT /F%d %d Tf %d %d Td ", font, size, x, y);
    pdf_text_str(c, s, strlen(s));
    pb_str(c, " Tj ET\n");
}
/* DeviOS's own test page: a teal band with the name, waves, colour and grey steps, line widths, a circle, the printer's facts */
int pdf_testpage(struct pb *out, const struct pr_testinfo *t, int wpt, int hpt)
{
    struct pdf *p = kzalloc(sizeof *p);
    if (!p) return -1;
    pdf_start(p, out);
    struct pb c = { 0 };
    const int m = 36, W = wpt, H = hpt;
    char s[200];
    /* the frame half an inch inside the paper, with corner ticks */
    pb_fmt(&c, "0 0 0 RG 0.5 w %d %d %d %d re S\n", m, m, W - 2 * m, H - 2 * m);
    for (int i = 0; i < 4; i++) {
        int x = i & 1 ? W - m : m, y = i & 2 ? H - m : m, dx = i & 1 ? -1 : 1, dy = i & 2 ? -1 : 1;
        pb_fmt(&c, "1.5 w %d %d m %d %d l %d %d m %d %d l S\n", x, y + dy * 18, x, y, x, y, x + dx * 18, y);
    }
    /* the band */
    int bt = H - m - 6, bb = H - m - 92;
    pb_fmt(&c, "0.078 0.639 0.627 rg %d %d %d %d re f\n", m + 6, bb, W - 2 * m - 12, bt - bb);
    pb_fmt(&c, "0.051 0.45 0.44 rg %d %d %d 6 re f\n", m + 6, bb, W - 2 * m - 12);
    pb_str(&c, "1 1 1 rg\n");
    text_at(&c, 3, 34, m + 24, bt - 46, "DeviOS");
    text_at(&c, 2, 15, m + 24, bt - 70, "Printer test page");
    /* the emblem in the band: three rings stepping right */
    pb_str(&c, "1 1 1 RG 3 w\n");
    for (int i = 0; i < 3; i++) { circle(&c, W - m - 120 + i * 26, (bt + bb) / 2, 24 - i * 4); pb_str(&c, "S\n"); }
    /* waves */
    static const char *const wc[5] = { "0.078 0.639 0.627", "0.94 0.62 0.17", "0.47 0.33 0.73", "0.85 0.27 0.36", "0.2 0.55 0.85" };
    static const char *const ww[5] = { "1", "1.6", "2.2", "2.8", "3.4" };
    int wy = bb - 40;
    for (int k = 0; k < 5; k++) {
        int y = wy - k * 7, a = 10 + k * 2, x0 = m + 12, x1 = W - m - 12, step = (x1 - x0) / 6;
        pb_fmt(&c, "%s RG %s w %d %d m\n", wc[k], ww[k], x0, y);
        for (int i = 0; i < 6; i++) {
            int xa = x0 + i * step, sgn = (i + k) & 1 ? -1 : 1;
            pb_fmt(&c, "%d %d %d %d %d %d c\n", xa + step / 3, y + sgn * a, xa + 2 * step / 3, y + sgn * a, xa + step, y);
        }
        pb_str(&c, "S\n");
    }
    /* colours: C M Y K as the printer's inks, then R G B and teal */
    int cy = wy - 100, cw = (W - 2 * m - 24 - 7 * 8) / 8;
    static const char *const cn[8] = { "Cyan", "Magenta", "Yellow", "Black", "Red", "Green", "Blue", "Teal" };
    static const char *const cf[8] = { "1 0 0 0 k", "0 1 0 0 k", "0 0 1 0 k", "0 0 0 1 k", "1 0 0 rg", "0 0.7 0 rg", "0 0 1 rg", "0.078 0.639 0.627 rg" };
    pb_str(&c, "0 g\n");
    text_at(&c, 3, 11, m + 12, cy + 52, "Colours");
    for (int i = 0; i < 8; i++) {
        int x = m + 12 + i * (cw + 8);
        pb_fmt(&c, "%s %d %d %d 40 re f\n", cf[i], x, cy, cw);
        pb_str(&c, "0 g\n");
        text_at(&c, 2, 8, x, cy - 11, cn[i]);
    }
    /* grey steps */
    int gy = cy - 70, gw = (W - 2 * m - 24) / 11;
    text_at(&c, 3, 11, m + 12, gy + 36, "Grey steps (percent black)");
    for (int i = 0; i <= 10; i++) {
        int x = m + 12 + i * gw;
        pb_fmt(&c, "%d.%d g %d %d %d 24 re f\n", (10 - i) / 10, (10 - i) % 10, x, gy, gw);
        pb_str(&c, "0 g\n");
        ksnprintf(s, sizeof s, "%d", i * 10);
        text_at(&c, 2, 8, x + 2, gy - 10, s);
    }
    pb_fmt(&c, "0 G 0.5 w %d %d %d 24 re S\n", m + 12, gy, gw * 11);
    /* line widths and the circle */
    int ly = gy - 50;
    text_at(&c, 3, 11, m + 12, ly + 10, "Line widths");
    static const char *const lw[6] = { "0.25", "0.5", "1", "2", "4", "8" };
    for (int i = 0; i < 6; i++) {
        int y = ly - 14 - i * 16;
        pb_fmt(&c, "0 G %s w %d %d m %d %d l S\n", lw[i], m + 60, y, W / 2 - 10, y);
        ksnprintf(s, sizeof s, "%s pt", lw[i]);
        text_at(&c, 2, 8, m + 12, y - 3, s);
    }
    int rx = W - m - 100, ry = ly - 50;
    pb_str(&c, "0 G 1 w\n");
    circle(&c, rx, ry, 50);
    pb_fmt(&c, "S %d %d m %d %d l %d %d m %d %d l S\n", rx - 60, ry, rx + 60, ry, rx, ry - 60, rx, ry + 60);
    text_at(&c, 2, 8, rx - 40, ry - 68, "This should be round");
    /* the printer's facts */
    int fy = ly - 130;
    text_at(&c, 3, 12, m + 12, fy, "This printer");
    static const char *const k[8] = { "Name", "Model", "Address", "Takes", "Colour", "Two-sided", "Printed", "By" };
    const char *v[8] = { t->printer, t->model, t->uri, t->formats, t->color ? "yes" : "no", t->duplex ? "yes" : "no", t->when, t->build };
    for (int i = 0; i < 8; i++) {
        int y = fy - 18 - i * 15;
        text_at(&c, 3, 10, m + 12, y, k[i]);
        char cut[100];
        strlcpy(cut, v[i] && v[i][0] ? v[i] : "-", sizeof cut);
        text_at(&c, 2, 10, m + 90, y, cut);
    }
    /* small type */
    static const int sz[4] = { 6, 8, 10, 12 };
    int sy = m + 30;
    for (int i = 0; i < 4; i++) {
        ksnprintf(s, sizeof s, "%d pt: Sphinx of black quartz, judge my vow", sz[i]);
        text_at(&c, 2, sz[i], m + 12, sy, s);
        sy += sz[i] + 5;
    }
    pb_str(&c, "0.4 g\n");
    text_at(&c, 2, 8, m + 12, m + 12, "The thin frame is half an inch (12.7 mm) inside the paper's edge. Printed by DeviOS's own driverless printing.");
    pdf_page(p, &c, 0, wpt, hpt);
    pb_free(&c);
    int r = pdf_finish(p);
    kmfree(p);
    return r;
}
int pdf_pages(const uint8_t *d, size_t n)
{
    int k = 0;
    for (size_t i = 0; i + 10 < n; i++) {
        if (d[i] != '/' || memcmp(d + i, "/Type", 5)) continue;
        size_t j = i + 5;
        while (j < n && (d[j] == ' ' || d[j] == '\r' || d[j] == '\n')) j++;
        if (j + 5 < n && !memcmp(d + j, "/Page", 5) && !k_isalnum(d[j + 5])) k++;
    }
    return k;
}

/* ------------------------------------------------------------ PWG raster */
static void h32(uint8_t *h, int at, uint32_t v) { h[at] = (uint8_t)(v >> 24); h[at + 1] = (uint8_t)(v >> 16); h[at + 2] = (uint8_t)(v >> 8); h[at + 3] = (uint8_t)v; }
void pwg_header(uint8_t h[PWG_HDR], const struct pwg_page *p)
{
    memset(h, 0, PWG_HDR);
    memcpy(h, "PwgRaster", 9);                                  /* MediaClass */
    int bpp = p->gray ? 1 : 3;
    h32(h, 272, (uint32_t)(p->duplex ? 1 : 0));                 /* Duplex */
    h32(h, 276, (uint32_t)p->dpi); h32(h, 280, (uint32_t)p->dpi);   /* HWResolution */
    h32(h, 340, (uint32_t)(p->copies > 1 ? p->copies : 0));     /* NumCopies */
    h32(h, 352, (uint32_t)p->wpt); h32(h, 356, (uint32_t)p->hpt);   /* PageSize, points */
    h32(h, 368, (uint32_t)(p->tumble ? 1 : 0));                 /* Tumble */
    h32(h, 372, (uint32_t)p->w); h32(h, 376, (uint32_t)p->h);   /* Width, Height */
    h32(h, 384, 8);                                             /* BitsPerColor */
    h32(h, 388, (uint32_t)(8 * bpp));                           /* BitsPerPixel */
    h32(h, 392, (uint32_t)(p->w * bpp));                        /* BytesPerLine */
    h32(h, 396, 0);                                             /* ColorOrder: chunky */
    h32(h, 400, p->gray ? 18 : 19);                             /* ColorSpace: sGray, sRGB */
    h32(h, 420, (uint32_t)bpp);                                 /* NumColors */
    h32(h, 452, (uint32_t)p->total);                            /* TotalPageCount */
    h32(h, 456, (uint32_t)(p->cross < 0 ? -1 : 1));           /* CrossFeedTransform */
    h32(h, 460, (uint32_t)(p->feed < 0 ? -1 : 1));            /* FeedTransform */
    h32(h, 480, 0xFFFFFF);                                      /* AlternatePrimary */
    strlcpy((char *)h + 1732, p->media, 64);                    /* PageSizeName */
}
int pwg_encode_line(const uint8_t *L, int w, int bpp, uint8_t *o)
{
    int n = 0, i = 0;
#define PX(k) (L + (size_t)(k) * (size_t)bpp)
    while (i < w) {
        if (i + 1 < w && !memcmp(PX(i), PX(i + 1), (size_t)bpp)) {
            int c = 2;
            while (i + c < w && c < 128 && !memcmp(PX(i), PX(i + c), (size_t)bpp)) c++;
            o[n++] = (uint8_t)(c - 1);
            memcpy(o + n, PX(i), (size_t)bpp); n += bpp;
            i += c;
        } else {
            int c = 1;
            while (i + c < w && c < 128 && !(i + c + 1 < w && !memcmp(PX(i + c), PX(i + c + 1), (size_t)bpp))) c++;
            o[n++] = c == 1 ? 0 : (uint8_t)(257 - c);
            memcpy(o + n, PX(i), (size_t)c * (size_t)bpp); n += c * bpp;
            i += c;
        }
    }
#undef PX
    return n;
}
int pwg_decode_line(const uint8_t *in, int n, int w, int bpp, uint8_t *L)
{
    int i = 0, x = 0;
    while (x < w) {
        if (i >= n) return -1;
        int c = in[i++];
        if (c < 128) {
            int k = c + 1;
            if (i + bpp > n || x + k > w) return -1;
            for (int j = 0; j < k; j++) memcpy(L + (size_t)(x + j) * (size_t)bpp, in + i, (size_t)bpp);
            i += bpp; x += k;
        } else if (c > 128) {
            int k = 257 - c;
            if (i + k * bpp > n || x + k > w) return -1;
            memcpy(L + (size_t)x * (size_t)bpp, in + i, (size_t)k * (size_t)bpp);
            i += k * bpp; x += k;
        } else {                                                /* 128: the rest of the line is white */
            memset(L + (size_t)x * (size_t)bpp, 0xFF, (size_t)(w - x) * (size_t)bpp);
            x = w;
        }
    }
    return i;
}
