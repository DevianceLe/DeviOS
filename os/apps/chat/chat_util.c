/* chat_util.c -- growing text and JSON for the chat (chat.h). */
#include "chat.h"

static int sb_room(struct sb *s, int n)
{
    if (s->bad || n < 0 || s->n > 0x30000000 - n) { s->bad = 1; return -1; }
    if (s->n + n + 1 <= s->cap) return 0;
    int c = s->cap ? s->cap : 64;
    while (c < s->n + n + 1) c *= 2;
    char *p = krealloc(s->p, (size_t)c);
    if (!p) { s->bad = 1; return -1; }
    s->p = p;
    s->cap = c;
    return 0;
}

void sb_put(struct sb *s, const char *d, int n)
{
    if (n < 0) n = (int)strlen(d);
    if (sb_room(s, n)) return;
    memcpy(s->p + s->n, d, (size_t)n);
    s->n += n;
    s->p[s->n] = 0;
}

void sb_fmt(struct sb *s, const char *fmt, ...)
{
    char b[1024];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    int n = kvsnprintf(b, sizeof b, fmt, ap);
    __builtin_va_end(ap);
    sb_put(s, b, n < (int)sizeof b ? n : (int)sizeof b - 1);
}

void sb_free(struct sb *s)
{
    kmfree(s->p);
    memset(s, 0, sizeof *s);
}

void sb_json(struct sb *s, const char *d, int n)
{
    if (n < 0) n = (int)strlen(d);
    for (int i = 0; i < n; ) {
        int k = i;                                       /* a run that needs nothing */
        while (k < n && (uint8_t)d[k] >= 0x20 && (uint8_t)d[k] < 0x7F && d[k] != '"' && d[k] != '\\') k++;
        if (k > i) { sb_put(s, d + i, k - i); i = k; continue; }
        uint8_t c = (uint8_t)d[i];
        if (c == '"') sb_put(s, "\\\"", 2);
        else if (c == '\\') sb_put(s, "\\\\", 2);
        else if (c == '\n') sb_put(s, "\\n", 2);
        else if (c == '\r') sb_put(s, "\\r", 2);
        else if (c == '\t') sb_put(s, "\\t", 2);
        else if (c < 0x80) sb_fmt(s, "\\u%04x", c);
        else {
            uint32_t cp;
            int l = utf8_decode(d + i, (size_t)(n - i), &cp);
            if (l > 1) sb_put(s, d + i, l);
            else { sb_put(s, "\xEF\xBF\xBD", 3); l = 1; }
            i += l;
            continue;
        }
        i++;
    }
}

/* ------------------------------------------------------------ reading JSON */
static const char *ws(const char *p, const char *e)
{
    while (p < e && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
    return p;
}

static const char *skip_str(const char *p, const char *e)
{
    for (p++; p < e; p++) {
        if (*p == '\\') { p++; continue; }
        if (*p == '"') return p + 1;
    }
    return 0;
}

const char *js_skip(const char *p, const char *e)
{
    p = ws(p, e);
    if (p >= e) return 0;
    if (*p == '"') return skip_str(p, e);
    if (*p == '{' || *p == '[') {
        int depth = 0;
        while (p < e) {
            if (*p == '"') { if (!(p = skip_str(p, e))) return 0; continue; }
            if (*p == '{' || *p == '[') depth++;
            if ((*p == '}' || *p == ']') && !--depth) return p + 1;
            p++;
        }
        return 0;
    }
    const char *q = p;
    while (p < e && *p != ',' && *p != '}' && *p != ']' && !k_isspace((uint8_t)*p)) p++;
    return p > q ? p : 0;
}

const char *js_get(const char *p, const char *e, const char *key)
{
    int kl = (int)strlen(key);
    if (!p) return 0;
    p = ws(p, e);
    if (p >= e || *p != '{') return 0;
    p = ws(p + 1, e);
    while (p < e && *p == '"') {
        const char *k = p + 1, *a = skip_str(p, e);
        if (!a) return 0;
        p = ws(a, e);
        if (p >= e || *p != ':') return 0;
        p = ws(p + 1, e);
        if (a - 1 - k == kl && !memcmp(k, key, (size_t)kl)) return p < e ? p : 0;
        if (!(p = js_skip(p, e))) return 0;
        p = ws(p, e);
        if (p < e && *p == ',') p = ws(p + 1, e);
    }
    return 0;
}

const char *js_at(const char *p, const char *e, int i)
{
    if (!p) return 0;
    p = ws(p, e);
    if (p >= e || *p != '[') return 0;
    p = ws(p + 1, e);
    for (; p && p < e && *p != ']'; i--) {
        if (!i) return p;
        if (!(p = js_skip(p, e))) return 0;
        p = ws(p, e);
        if (p < e && *p == ',') p = ws(p + 1, e);
    }
    return 0;
}

static int hex4(const char *p, const char *e, uint32_t *v)
{
    *v = 0;
    if (e - p < 4) return -1;
    for (int i = 0; i < 4; i++) {
        int c = k_tolower((uint8_t)p[i]);
        if (!k_isxdigit(c)) return -1;
        *v = *v * 16 + (uint32_t)(c <= '9' ? c - '0' : c - 'a' + 10);
    }
    return 0;
}

int js_str(const char *p, const char *e, struct sb *out)
{
    if (!p || (p = ws(p, e)) >= e || *p != '"') return -1;
    for (p++; p < e && *p != '"'; ) {
        const char *q = p;
        while (q < e && *q != '"' && *q != '\\') q++;
        if (q > p) { sb_put(out, p, (int)(q - p)); p = q; continue; }
        if (++p >= e) return -1;
        char c = *p++;
        if (c == 'u') {
            uint32_t v, lo;
            char u[4];
            if (hex4(p, e, &v)) return -1;
            p += 4;
            if (v >= 0xD800 && v < 0xDC00 && e - p >= 6 && p[0] == '\\' && p[1] == 'u' && !hex4(p + 2, e, &lo) &&
                lo >= 0xDC00 && lo < 0xE000) {
                v = 0x10000 + ((v - 0xD800) << 10) + (lo - 0xDC00);
                p += 6;
            } else if (v >= 0xD800 && v < 0xE000) v = 0xFFFD;
            if (v) sb_put(out, u, utf8_encode(v, u));
            continue;
        }
        c = c == 'n' ? '\n' : c == 't' ? '\t' : c == 'r' ? '\r' : c == 'b' ? '\b' : c == 'f' ? '\f' : c;
        sb_put(out, &c, 1);
    }
    return p < e ? 0 : -1;
}

long js_int(const char *p, const char *e, long dflt)
{
    char b[24];
    int n = 0;
    if (!p) return dflt;
    p = ws(p, e);
    if (p < e && *p == '"') p++;                         /* models write "50" for 50 */
    while (p < e && n < 20 && (k_isdigit((uint8_t)*p) || (!n && *p == '-'))) b[n++] = *p++;
    b[n] = 0;
    return n && b[n - 1] != '-' ? kstrtol(b, 0, 10) : dflt;
}
