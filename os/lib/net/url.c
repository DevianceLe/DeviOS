/* url.c -- URLs for the browser: parsing, RFC 3986 reference resolution
 * (with remove_dot_segments), formatting, percent-decoding and the address
 * bar's guesses.  No IDNA.  Portable. */
#include "browser.h"

static int lc(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

static void copy(char *d, size_t cap, const char *s, size_t n)
{
    if (!cap) return;
    if (n >= cap) n = cap - 1;
    memcpy(d, s, n);
    d[n] = 0;
}

int br_url_default_port(const char *scheme)
{
    if (!strcmp(scheme, "http")) return 80;
    if (!strcmp(scheme, "https")) return 443;
    return 0;
}

/* trim surrounding spaces/controls and drop tabs and newlines inside (WHATWG) */
static size_t clean(const char *s, char *out, size_t cap)
{
    size_t n = strlen(s), a = 0, k = 0;
    while (a < n && (unsigned char)s[a] <= ' ') a++;
    while (n > a && (unsigned char)s[n - 1] <= ' ') n--;
    for (size_t i = a; i < n && k + 1 < cap; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '\t' || c == '\n' || c == '\r') continue;
        if (c == ' ' || c >= 0x80 || c < ' ') {       /* encode spaces and raw bytes */
            static const char H[] = "0123456789ABCDEF";
            if (k + 4 > cap) break;
            out[k++] = '%';
            out[k++] = H[c >> 4];
            out[k++] = H[c & 15];
            continue;
        }
        if (c == '\\') c = '/';
        out[k++] = (char)c;
    }
    out[k] = 0;
    return k;
}

int br_url_parse(const char *in, struct br_url *u)
{
    char *buf = kmalloc(BR_URL_MAX * 3);
    if (!buf) return -ENOMEM;
    memset(u, 0, sizeof *u);
    clean(in, buf, BR_URL_MAX * 3);
    const char *s = buf, *p = s;
    /* scheme */
    while (*p && (k_isalnum(*p) || *p == '+' || *p == '-' || *p == '.')) p++;
    if (*p != ':' || p == s || !k_isalpha(*s) || p - s >= (long)sizeof u->scheme) { kmfree(buf); return -EINVAL; }
    for (size_t i = 0; i < (size_t)(p - s); i++) u->scheme[i] = (char)lc(s[i]);
    p++;
    const char *rest = p;
    if (p[0] == '/' && p[1] == '/') {
        u->hier = 1;
        p += 2;
        const char *a = p;
        while (*p && *p != '/' && *p != '?' && *p != '#') p++;
        /* authority a..p: [userinfo@]host[:port] */
        const char *at = 0;
        for (const char *q = a; q < p; q++) if (*q == '@') at = q;
        if (at) a = at + 1;
        const char *hend = p, *colon = 0;
        if (*a == '[') {                               /* IPv6 literal: kept as is */
            const char *rb = a;
            while (rb < p && *rb != ']') rb++;
            if (rb < p && rb + 1 < p && rb[1] == ':') colon = rb + 1;
            hend = colon ? colon : p;
        } else {
            for (const char *q = a; q < p; q++) if (*q == ':') { colon = q; break; }
            if (colon) hend = colon;
        }
        if ((size_t)(hend - a) >= sizeof u->host) { kmfree(buf); return -EINVAL; }
        for (size_t i = 0; i < (size_t)(hend - a); i++) u->host[i] = (char)lc(a[i]);
        if (colon) {
            long port = 0;
            const char *q = colon + 1;
            if (q < p) {
                for (; q < p; q++) {
                    if (!k_isdigit(*q)) { kmfree(buf); return -EINVAL; }
                    port = port * 10 + (*q - '0');
                    if (port > 65535) { kmfree(buf); return -EINVAL; }
                }
                u->port = (int)port;
            }
        }
        if (u->port == br_url_default_port(u->scheme)) u->port = 0;
        rest = p;
    }
    /* path, query, fragment */
    const char *q = rest;
    while (*q && *q != '?' && *q != '#') q++;
    if (u->hier && (q == rest || rest[0] != '/')) {
        u->path[0] = '/';
        copy(u->path + 1, sizeof u->path - 1, rest, (size_t)(q - rest));
    } else copy(u->path, sizeof u->path, rest, (size_t)(q - rest));
    if (*q == '?') {
        const char *e = ++q;
        while (*e && *e != '#') e++;
        u->has_query = 1;
        copy(u->query, sizeof u->query, q, (size_t)(e - q));
        q = e;
    }
    if (*q == '#') {
        u->has_frag = 1;
        copy(u->frag, sizeof u->frag, q + 1, strlen(q + 1));
    }
    if ((!strcmp(u->scheme, "http") || !strcmp(u->scheme, "https")) && (!u->hier || !u->host[0])) {
        kmfree(buf);
        return -EINVAL;
    }
    kmfree(buf);
    return 0;
}

int br_url_format(const struct br_url *u, char *out, size_t cap, int with_frag)
{
    int n;
    if (u->hier) {
        if (u->port) n = ksnprintf(out, cap, "%s://%s:%d%s", u->scheme, u->host, u->port, u->path);
        else n = ksnprintf(out, cap, "%s://%s%s", u->scheme, u->host, u->path);
    } else n = ksnprintf(out, cap, "%s:%s", u->scheme, u->path);
    if (u->has_query && n >= 0 && (size_t)n < cap) n += ksnprintf(out + n, cap - (size_t)n, "?%s", u->query);
    if (with_frag && u->has_frag && n >= 0 && (size_t)n < cap) n += ksnprintf(out + n, cap - (size_t)n, "#%s", u->frag);
    return (n < 0 || (size_t)n >= cap) ? -ENAMETOOLONG : 0;
}

/* RFC 3986 5.2.4, in place (the output never overtakes the input) */
static void remove_dots(char *path)
{
    char *in = path, *out = path, *end = path + strlen(path);
    while (in < end) {
        size_t left = (size_t)(end - in);
        if (left >= 3 && !strncmp(in, "../", 3)) in += 3;
        else if (left >= 2 && !strncmp(in, "./", 2)) in += 2;
        else if (left >= 3 && !strncmp(in, "/./", 3)) in += 2;
        else if (left == 2 && !strncmp(in, "/.", 2)) { in[1] = '/'; in += 1; }
        else if (left >= 4 && !strncmp(in, "/../", 4)) {
            in += 3;
            while (out > path && *--out != '/') { }
        } else if (left == 3 && !strncmp(in, "/..", 3)) {
            in[2] = '/';
            in += 2;
            while (out > path && *--out != '/') { }
        } else if ((left == 1 && in[0] == '.') || (left == 2 && !strncmp(in, "..", 2))) {
            in = end;
        } else {
            if (*in == '/') *out++ = *in++;
            while (in < end && *in != '/') *out++ = *in++;
        }
    }
    *out = 0;
}

int br_url_resolve(const char *base, const char *ref, char *out, size_t cap)
{
    struct br_url *b = kmalloc(sizeof *b * 2);
    char *tmp = kmalloc(BR_URL_MAX * 3);
    int e = 0;
    if (!b || !tmp) { kmfree(b); kmfree(tmp); return -ENOMEM; }
    struct br_url *r = b + 1;
    clean(ref, tmp, BR_URL_MAX * 3);
    /* an absolute reference? */
    if (br_url_parse(tmp, r) == 0) {
        remove_dots(r->path);
        e = br_url_format(r, out, cap, 1);
        goto done;
    }
    if ((e = br_url_parse(base, b))) goto done;
    memset(r, 0, sizeof *r);
    strlcpy(r->scheme, b->scheme, sizeof r->scheme);
    r->hier = b->hier;
    const char *s = tmp;
    if (s[0] == '/' && s[1] == '/') {
        /* network-path reference */
        char *t2 = kmalloc(BR_URL_MAX * 3);
        if (!t2) { e = -ENOMEM; goto done; }
        ksnprintf(t2, BR_URL_MAX * 3, "%s:%s", b->scheme, s);
        e = br_url_parse(t2, r);
        kmfree(t2);
        if (!e) { remove_dots(r->path); e = br_url_format(r, out, cap, 1); }
        goto done;
    }
    strlcpy(r->host, b->host, sizeof r->host);
    r->port = b->port;
    const char *q = s;
    while (*q && *q != '?' && *q != '#') q++;
    size_t plen = (size_t)(q - s);
    if (!plen) {
        strlcpy(r->path, b->path, sizeof r->path);
        if (*q == '?') { /* query below */ }
        else { r->has_query = b->has_query; strlcpy(r->query, b->query, sizeof r->query); }
    } else if (s[0] == '/') {
        copy(r->path, sizeof r->path, s, plen);
    } else {
        /* merge: base path without its last segment + ref path */
        size_t bl = strlen(b->path);
        while (bl > 0 && b->path[bl - 1] != '/') bl--;
        if (!b->hier && !bl) {
            e = -EINVAL;                                  /* relative to an opaque URL */
            goto done;
        }
        if (bl + plen + 1 >= sizeof r->path) { e = -ENAMETOOLONG; goto done; }
        if (!bl && b->hier) { r->path[0] = '/'; bl = 1; memcpy(r->path + 1, s, plen); r->path[1 + plen] = 0; }
        else { memcpy(r->path, b->path, bl); memcpy(r->path + bl, s, plen); r->path[bl + plen] = 0; }
    }
    remove_dots(r->path);
    if (*q == '?') {
        const char *e2 = ++q;
        while (*e2 && *e2 != '#') e2++;
        r->has_query = 1;
        copy(r->query, sizeof r->query, q, (size_t)(e2 - q));
        q = e2;
    }
    if (*q == '#') { r->has_frag = 1; copy(r->frag, sizeof r->frag, q + 1, strlen(q + 1)); }
    e = br_url_format(r, out, cap, 1);
done:
    kmfree(b);
    kmfree(tmp);
    return e;
}

static int hexv(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    c = lc(c);
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

size_t br_pct_decode(char *s)
{
    char *o = s, *i = s;
    while (*i) {
        if (*i == '%' && hexv(i[1]) >= 0 && hexv(i[2]) >= 0) {
            *o++ = (char)(hexv(i[1]) << 4 | hexv(i[2]));
            i += 3;
        } else *o++ = *i++;
    }
    *o = 0;
    return (size_t)(o - s);
}

void br_url_fixup(const char *typed, char *out, size_t cap)
{
    char *t = kmalloc(BR_URL_MAX);
    struct br_url *u = kmalloc(sizeof *u);
    if (!t || !u) { kmfree(t); kmfree(u); strlcpy(out, typed, cap); return; }
    clean(typed, t, BR_URL_MAX);
    if (t[0] == '/') ksnprintf(out, cap, "file://%s", t);
    else if (br_url_parse(t, u) == 0 && (u->hier || !strcmp(u->scheme, "about") || !strcmp(u->scheme, "data")))
        strlcpy(out, t, cap);
    else ksnprintf(out, cap, "http://%s", t);
    kmfree(t);
    kmfree(u);
}
