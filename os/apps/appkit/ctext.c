/* ctext.c -- definitions in a source text (ctext.h).  It goes by braces: what stands outside of all of them is a
 * declaration, and one that goes on with a { after a ) is a function.  A } at the margin ends everything, so that an #if
 * with half a function in each branch does no harm beyond that function. */
#include "klib.h"
#include "ctext.h"

static int idc(int c) { return k_isalnum(c) || c == '_'; }
int c_word(const char *at, const char *begin, const char *word, size_t wl)
{
    return !strncmp(at, word, wl) && !idc((unsigned char)at[wl]) && (at == begin || !idc((unsigned char)at[-1]));
}
int c_line(const char *t, const char *at) { int l = 1; for (; t < at; t++) l += *t == '\n'; return l; }
const char *c_goto(const char *t, size_t n, int line)
{
    const char *e = t + n;
    for (; line > 1; line--) { t = memchr(t, '\n', (size_t)(e - t)); if (!t || ++t >= e) return 0; }
    return t;
}

static int ends(const char *f, const char *x) { size_t a = strlen(f), b = strlen(x); return a > b && !strcmp(f + a - b, x); }

struct st { int (*fn)(void *, const struct cdef *); void *arg; };
static int give(struct st *s, int line, int end, char kind, const char *name, int nl, const char *sig, int sl)
{
    struct cdef d = { line, end, kind, name, nl, sig, sl };
    while (d.slen && k_isspace((unsigned char)sig[d.slen - 1])) d.slen--;
    return s->fn(s->arg, &d);
}

/* a declaration from a to z (not its { or ;): what it is and its name */
static char what(const char *a, const char *z, int body, const char **name, int *nl)
{
    const char *p, *par = 0, *eq = 0;
    int d = 0;
    *name = 0;
    for (p = a; p < z; p++) {
        if (*p == '"' || *p == '\'') { char q = *p; for (p++; p < z && *p != q; p++) if (*p == '\\') p++; continue; }
        if (*p == '/' && p + 1 < z && p[1] == '*') { while (p + 1 < z && !(p[0] == '*' && p[1] == '/')) p++; p++; continue; }
        if (*p == '/' && p + 1 < z && p[1] == '/') { while (p < z && *p != '\n') p++; continue; }
        if (*p == '=' && !d) { eq = p; break; }
        if (*p == '(' && !d++ && !par) {
            const char *e = p;
            while (e > a && k_isspace((unsigned char)e[-1])) e--;
            if (e > a && idc((unsigned char)e[-1]) && !(e - a >= 13 && !strncmp(e - 13, "__attribute__", 13))) par = p;
        }
        if (*p == ')') d--;
    }
    const char *e = par ? par : eq ? eq : z;
    int type = !strncmp(a, "struct", 6) || !strncmp(a, "union", 5) || !strncmp(a, "enum", 4) || !strncmp(a, "typedef", 7);
    if (type && body && !par && !eq) {
        const char *b = a;
        if (!strncmp(b, "typedef", 7)) for (b += 7; b < z && k_isspace((unsigned char)*b); ) b++;
        while (b < z && idc((unsigned char)*b)) b++;
        while (b < z && k_isspace((unsigned char)*b)) b++;
        for (p = b; p < z && idc((unsigned char)*p); ) p++;
        *name = p > b ? b : a;
        *nl = (int)(p > b ? p - b : 4);
        return 't';
    }
    for (;;) {                                               /* name[3][4] = */
        while (e > a && k_isspace((unsigned char)e[-1])) e--;
        if (e > a && e[-1] == ']') { while (e > a && *--e != '[') { } continue; }
        break;
    }
    const char *b = e;
    while (b > a && idc((unsigned char)b[-1])) b--;
    if (b == e || k_isdigit((unsigned char)*b)) return 0;
    *name = b;
    *nl = (int)(e - b);
    if (par) return body ? 'f' : 'p';
    if (!strncmp(a, "extern", 6)) return 'p';
    return b > a ? type && !strncmp(a, "typedef", 7) ? 't' : 'v' : 0;
}

int c_defs(const char *file, const char *t, size_t n, int (*fn)(void *arg, const struct cdef *d), void *arg)
{
    struct st s = { fn, arg };
    const char *e = t + n, *p = t, *a = 0;
    int line = 1, aline = 0, depth = 0, r = 0;
    if (!ends(file, ".c") && !ends(file, ".h")) {            /* a label, or a variable of a .mk, at the margin */
        int as = ends(file, ".asm");
        for (; p < e; line++) {
            const char *z = memchr(p, '\n', (size_t)(e - p)), *q = p;
            if (!z) z = e;
            while (q < z && (idc((unsigned char)*q) || *q == '.')) q++;
            if (q > p && as ? *q == ':' || (z - p > 8 && !strncmp(p, "%macro ", 7)) : q > p) {
                const char *o = q;
                while (o < z && (*o == ' ' || *o == '+' || *o == ':' || *o == '?')) o++;
                if ((as || (o < z && *o == '=')) && (r = give(&s, line, line, as ? 'f' : 'v', p, (int)(q - p), p, (int)KMIN(z - p, 160)))) return r;
            }
            p = z + 1;
        }
        return 0;
    }
    struct { const char *a, *z, *name; int line, nl; char k; } open = { 0 };
    int margin = 1;
    for (; p < e; p++) {
        char c = *p;
        if (c == '\n') { line++; margin = 1; continue; }
        if (margin && c == '#') {
            const char *q = p + 1, *z;
            int l0 = line;
            while (*q == ' ') q++;
            if (!strncmp(q, "define", 6) && k_isspace((unsigned char)q[6])) {
                for (q += 6; *q == ' ' || *q == '\t'; ) q++;
                for (z = q; idc((unsigned char)*z); ) z++;
                const char *l = memchr(p, '\n', (size_t)(e - p));
                if (z > q && (r = give(&s, line, line, 'd', q, (int)(z - q), p, (int)KMIN((l ? l : e) - p, 160)))) return r;
            }
            while (p < e && *p != '\n') { if (*p == '\\' && p + 1 < e && p[1] == '\n') { line++; p++; } p++; }
            (void)l0;
            p--;
            continue;
        }
        if (c == '}' && depth > 1 && (p == t || p[-1] == '\n')) depth = 1;
        if (!k_isspace((unsigned char)c)) margin = 0;
        if (c == '/' && p + 1 < e && p[1] == '*') { for (p += 2; p + 1 < e && !(p[0] == '*' && p[1] == '/'); p++) line += *p == '\n'; p++; continue; }
        if (c == '/' && p + 1 < e && p[1] == '/') { while (p + 1 < e && p[1] != '\n') p++; continue; }
        if (!depth && !a && !k_isspace((unsigned char)c) && c != ';' && c != '}') { a = p; aline = line; }
        if (c == '"' || c == '\'') { for (p++; p < e && *p != c && *p != '\n'; p++) if (*p == '\\' && p + 1 < e) { p++; line += *p == '\n'; } if (p < e && *p == '\n') p--; continue; }
        if (c == '{') {
            if (!depth++ && a) {
                open.k = what(a, p, 1, &open.name, &open.nl);
                open.a = a; open.z = p; open.line = aline;
                if (!open.k) a = 0;
            }
        } else if (c == '}') {
            if (depth && !--depth && open.k) {
                if (open.k == 'f') { if ((r = give(&s, open.line, line, 'f', open.name, open.nl, open.a, (int)(open.z - open.a)))) return r; a = 0; open.k = 0; }
            }
        } else if (c == ';' && !depth) {
            if (open.k) { if ((r = give(&s, open.line, line, open.k, open.name, open.nl, open.a, (int)(open.z - open.a)))) return r; }
            else if (a) {
                const char *name;
                int nl;
                char k = what(a, p, 0, &name, &nl);
                if (k && (r = give(&s, aline, line, k, name, nl, a, (int)(p - a)))) return r;
            }
            a = 0;
            open.k = 0;
        }
    }
    return 0;
}
