/* app_json.c -- one value out of a JSON text by its path ("current.temperature_2m", "results[0].name"), and app_url.
 * A file of its own: an app that uses these does not get app_net.c with TLS. */
#include "app.h"
#include "dvsys.h"

static const char *ws(const char *p) { while (k_isspace(*p)) p++; return p; }
static const char *past_string(const char *p)            /* p at the opening ": behind the closing one */
{
    for (p++; *p && *p != '"'; p++) if (*p == '\\' && p[1]) p++;
    return *p ? p + 1 : p;
}
static const char *past(const char *p)                   /* behind the value that begins at p */
{
    int depth = 0;
    if (*p == '"') return past_string(p);
    if (*p != '{' && *p != '[') return p + strcspn(p, ",]} \t\r\n");
    while (*p) {
        if (*p == '"') { p = past_string(p); continue; }
        if (*p == '{' || *p == '[') depth++;
        else if ((*p == '}' || *p == ']') && !--depth) return p + 1;
        p++;
    }
    return p;
}

/* the value at path, 0: there is none; *in is the value that was reached before it went wrong, *left what was left of the path */
static const char *find(const char *p, const char *path, const char **in, const char **left)
{
    p = ws(p);
    for (;;) {
        *in = p;
        *left = path;
        if (*path == '.') path++;
        if (!*path) return *p ? p : 0;
        if (*path == '[') {
            char *e;
            long n = kstrtol(path + 1, &e, 10);
            if (*e != ']' || n < 0 || *p != '[') return 0;
            for (p = ws(p + 1); n > 0 && *p && *p != ']'; n--) if (*(p = ws(past(p))) == ',') p = ws(p + 1);
            if (!*p || *p == ']') return 0;
            path = e + 1;
        } else {
            size_t l = strcspn(path, ".[");
            if (*p != '{') return 0;
            for (p = ws(p + 1); ; p = ws(p + 1)) {
                if (*p != '"') return 0;
                const char *k = p + 1;
                p = past_string(p);
                int it = (size_t)(p - k) == l + 1 && !memcmp(k, path, l);
                p = ws(p);
                if (*p != ':') return 0;
                p = ws(p + 1);
                if (it) break;
                p = ws(past(p));
                if (*p != ',') return 0;
            }
            path += l;
        }
    }
}

static void missing(const char *text, const char *path, const char *in, const char *left)      /* in a trial: what is there instead, each path once */
{
    static char told[12][80], b[300];
    static int n;
    size_t at = (size_t)(left - path);
    if (!dv_getenv("APPKIT") || n == 12) return;
    for (int i = 0; i < n; i++) if (!strncmp(told[i], path, 79)) return;
    strlcpy(told[n++], path, 80);
    b[0] = 0;
    if (*in == '{') {
        for (const char *p = ws(in + 1); *p == '"' && strlen(b) < 240; ) {
            const char *k = p;
            p = past_string(p);
            ksnprintf(b + strlen(b), sizeof b - strlen(b), "%s%.*s", b[0] ? ", " : "", (int)KMIN((long)(p - k - 2), 40), k + 1);
            if (*(p = ws(p)) != ':') break;
            if (*(p = ws(past(ws(p + 1)))) != ',') break;
            p = ws(p + 1);
        }
        fprintf(stderr, "app_json: there is no \"%s\"; %.*s has: %s\n", path, at ? (int)at : 8, at ? path : "the text", b);
    } else if (*in == '[') fprintf(stderr, "app_json: there is no \"%s\"; %.*s is a list with %d entries: [0] is the first\n", path, at ? (int)at : 8, at ? path : "the text", app_json_count(in, ""));
    else fprintf(stderr, "app_json: there is no \"%s\"%s\n", path, *text ? "" : ": the text is empty");
}

static unsigned hex4(const char *s)
{
    unsigned v = 0;
    for (int i = 0; i < 4; i++) { if (!k_isxdigit(s[i])) return 0xFFFD; v = v * 16 + (unsigned)(k_isdigit(s[i]) ? s[i] - '0' : k_tolower(s[i]) - 'a' + 10); }
    return v;
}

static size_t copy(const char *p, char *out, size_t cap) /* the value at p as text */
{
    const char *e = past(p);
    size_t n = 0;
    if (*p != '"') { n = KMIN((size_t)(e - p), cap - 1); memcpy(out, p, n); out[n] = 0; return n; }
    for (p++; *p && *p != '"'; ) {
        unsigned c = (unsigned char)*p++;
        char u[4];
        size_t l = 1;
        if (c >= 0xC0) while ((*p & 0xC0) == 0x80 && l < 4) { u[l++] = *p++; }                   /* a character is not cut in two */
        else if (c == '\\' && *p) {
            c = (unsigned char)*p++;
            if (c == 'u' && strnlen(p, 4) == 4) {
                c = hex4(p);
                p += 4;
                if (c >> 10 == 0x36 && p[0] == '\\' && p[1] == 'u' && strnlen(p + 2, 4) == 4) { c = 0x10000 + ((c & 0x3FF) << 10) + (hex4(p + 2) & 0x3FF); p += 6; }
                if (!c) continue;
                if (c >= 0x10000) { u[0] = (char)(0xF0 | c >> 18); u[1] = (char)(0x80 | (c >> 12 & 63)); u[2] = (char)(0x80 | (c >> 6 & 63)); u[3] = (char)(0x80 | (c & 63)); l = 4; }
                else if (c >= 0x800) { u[0] = (char)(0xE0 | c >> 12); u[1] = (char)(0x80 | (c >> 6 & 63)); u[2] = (char)(0x80 | (c & 63)); l = 3; }
                else if (c >= 0x80) { u[0] = (char)(0xC0 | c >> 6); u[1] = (char)(0x80 | (c & 63)); l = 2; }
                if (l > 1) c = (unsigned char)u[0];
            } else c = c == 'n' ? '\n' : c == 't' ? '\t' : c == 'r' || c == 'b' || c == 'f' ? ' ' : c;
        }
        u[0] = (char)c;
        if (n + l >= cap) break;
        memcpy(out + n, u, l);
        n += l;
    }
    out[n] = 0;
    return n;
}

int app_json(const char *text, const char *path, char *out, size_t cap)
{
    const char *in, *left, *p = find(text ? text : "", path ? path : "", &in, &left);
    if (out && cap) out[0] = 0;
    if (!p) { missing(text ? text : "", path ? path : "", in, left); return 0; }
    if (!strncmp(p, "null", 4)) return 0;
    if (out && cap) copy(p, out, cap);
    return 1;
}

double app_json_num(const char *text, const char *path, double otherwise)
{
    char b[64], *e;
    if (!app_json(text, path, b, sizeof b)) return otherwise;
    if (!strcmp(b, "true")) return 1;
    if (!strcmp(b, "false")) return 0;
    double v = strtod(b, &e);
    return e == b ? otherwise : v;
}

int app_json_count(const char *text, const char *path)
{
    const char *in, *left, *p = find(text ? text : "", path ? path : "", &in, &left);
    int n = 0;
    if (!p || (*p != '[' && *p != '{')) return 0;
    for (p = ws(p + 1); *p && *p != ']' && *p != '}'; n++) {
        while (*p && *p != ',' && *p != ']' && *p != '}') p = *p == ':' ? ws(p + 1) : ws(past(p));      /* "key" : value */
        if (*p == ',') p = ws(p + 1);
    }
    return n;
}

char *app_url(char *out, size_t cap, const char *text)
{
    static const char H[] = "0123456789ABCDEF";
    size_t n = 0;
    if (!out || !cap) return out;
    for (const char *s = text ? text : ""; *s; s++) {
        unsigned char c = (unsigned char)*s;
        int plain = k_isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~';
        if (n + (plain ? 1 : 3) >= cap) break;
        if (plain) out[n++] = (char)c;
        else { out[n++] = '%'; out[n++] = H[c >> 4]; out[n++] = H[c & 15]; }
    }
    out[n] = 0;
    return out;
}
