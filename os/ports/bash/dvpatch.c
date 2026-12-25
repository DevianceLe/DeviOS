/* dvpatch.c -- apply context diffs (`diff -c`, the format of GNU bash's official
 * patches: "apply with patch -p0") to a source tree, in DeviOS itself.
 *
 *     dvpatch [-d TREE] PATCHFILE...
 *
 * The C twin of ports/bash/ctxpatch.py, with the same strict rules: every hunk
 * must match the file exactly (its old lines and context, whitespace included)
 * at its stated line or within 50 lines of it; a patch file is applied whole or
 * not at all; a path that is absolute or has a ".." component is refused.
 * Prints one line per patch file: "NAME: file file ...".  Exit status 0, or 1
 * with a message on stderr.  Plain C (stdio, stdlib, string) for musl.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FUZZ 50

struct lines { char **v; long n, cap; int trailing_nl; };

static void die(const char *a, const char *b)
{
    fprintf(stderr, "dvpatch: %s%s%s\n", a, b ? ": " : "", b ? b : "");
    exit(1);
}

static void push(struct lines *l, char *s)
{
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 256;
        l->v = realloc(l->v, (size_t)l->cap * sizeof *l->v);
        if (!l->v) die("out of memory", 0);
    }
    l->v[l->n++] = s;
}

/* the whole file, split at '\n' (the buffer is kept: the lines point into it) */
static int read_lines(const char *path, struct lines *l)
{
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    size_t cap = 65536, len = 0, k;
    char *buf = malloc(cap + 1);
    if (!buf) die("out of memory", 0);
    while ((k = fread(buf + len, 1, cap - len, f)) > 0) {
        len += k;
        if (len == cap) {
            cap *= 2;
            buf = realloc(buf, cap + 1);
            if (!buf) die("out of memory", 0);
        }
    }
    fclose(f);
    buf[len] = 0;
    memset(l, 0, sizeof *l);
    l->trailing_nl = len > 0 && buf[len - 1] == '\n';
    if (l->trailing_nl) buf[--len] = 0;
    char *s = buf;
    if (len == 0 && !l->trailing_nl) return 0;
    for (;;) {
        char *e = strchr(s, '\n');
        if (e) *e = 0;
        push(l, s);
        if (!e) break;
        s = e + 1;
    }
    return 0;
}

/* "*** 12,15 ****" / "--- 12,15 ----": 1 and the range */
static int range(const char *s, const char *lead, const char *tail, long *a, long *b)
{
    size_t n = strlen(lead);
    if (strncmp(s, lead, n)) return 0;
    char *e;
    *a = strtol(s + n, &e, 10);
    if (e == s + n) return 0;
    *b = *a;
    if (*e == ',') {
        char *f;
        *b = strtol(e + 1, &f, 10);
        if (f == e + 1) return 0;
        e = f;
    }
    return !strcmp(e, tail);
}

static int is_body(const char *s)
{
    return (s[0] == ' ' || s[0] == '!' || s[0] == '+' || s[0] == '-') && s[1] == ' ';
}
static const char *body(const char *s) { return s[0] && s[1] ? s + 2 : ""; }

struct file_result { char *path; struct lines out; };

/* apply one file's hunks (lines p[*i]...) to tree/path; fills r */
static void apply_file(const char *tree, const char *path, struct lines *pl, long *ip, struct file_result *r)
{
    if (path[0] == '/' || !strncmp(path, "../", 3) || strstr(path, "/../") || !strcmp(path, ".."))
        die("the path leaves the tree", path);
    size_t fl = strlen(tree) + strlen(path) + 2;
    r->path = malloc(fl);
    if (!r->path) die("out of memory", 0);
    snprintf(r->path, fl, "%s/%s", tree, path);
    struct lines cur;
    if (read_lines(r->path, &cur)) die("cannot read", r->path);
    long i = *ip, delta = 0;
    while (i < pl->n && !strncmp(pl->v[i], "***************", 15)) {
        long os, oe, ns, ne;
        i++;
        if (i >= pl->n || !range(pl->v[i], "*** ", " ****", &os, &oe)) die("bad hunk header in the patch for", path);
        i++;
        long o0 = i;
        while (i < pl->n && !range(pl->v[i], "--- ", " ----", &ns, &ne)) i++;
        if (i >= pl->n) die("a hunk without its new section in the patch for", path);
        long on = i - o0;
        i++;
        long want = ne >= ns ? ne - ns + 1 : 0, n0 = i, nn = 0;
        while (i < pl->n && nn < want && is_body(pl->v[i])) { i++; nn++; }
        if (on && oe - os + 1 != on) die("old section length mismatch in the patch for", path);
        /* the old and new line lists (one section may be left out) */
        struct lines a = { 0, 0, 0, 0 }, b = { 0, 0, 0, 0 };
        if (!on) {
            for (long k = 0; k < nn; k++) {
                if (pl->v[n0 + k][0] != '+') push(&a, (char *)body(pl->v[n0 + k]));
                push(&b, (char *)body(pl->v[n0 + k]));
            }
        } else if (!nn) {
            for (long k = 0; k < on; k++) {
                push(&a, (char *)body(pl->v[o0 + k]));
                if (pl->v[o0 + k][0] != '-') push(&b, (char *)body(pl->v[o0 + k]));
            }
        } else {
            for (long k = 0; k < on; k++) push(&a, (char *)body(pl->v[o0 + k]));
            for (long k = 0; k < nn; k++) push(&b, (char *)body(pl->v[n0 + k]));
        }
        long at = os - 1 + delta, pos = -1;
        for (long off = 0; off <= FUZZ && pos < 0; off++) {
            for (int side = 0; side < 2 && pos < 0; side++) {
                long c = side ? at + off : at - off;
                if (c < 0 || c > cur.n - a.n) continue;
                long k = 0;
                while (k < a.n && !strcmp(cur.v[c + k], a.v[k])) k++;
                if (k == a.n) pos = c;
            }
        }
        if (pos < 0) {
            char m[64];
            snprintf(m, sizeof m, "line %ld", os);
            fprintf(stderr, "dvpatch: %s: the hunk at %s does not match\n", path, m);
            exit(1);
        }
        struct lines nl = { 0, 0, 0, cur.trailing_nl };
        for (long k = 0; k < pos; k++) push(&nl, cur.v[k]);
        for (long k = 0; k < b.n; k++) push(&nl, b.v[k]);
        for (long k = pos + a.n; k < cur.n; k++) push(&nl, cur.v[k]);
        free(cur.v);
        cur = nl;
        delta += b.n - a.n + (pos - at);
        free(a.v);
        free(b.v);
    }
    *ip = i;
    r->out = cur;
}

int main(int argc, char **argv)
{
    const char *tree = ".";
    int k = 1;
    if (k + 1 < argc && !strcmp(argv[k], "-d")) { tree = argv[k + 1]; k += 2; }
    if (k >= argc) {
        fprintf(stderr, "usage: dvpatch [-d TREE] PATCHFILE...\n");
        return 2;
    }
    for (; k < argc; k++) {
        struct lines pl;
        if (read_lines(argv[k], &pl)) die("cannot read", argv[k]);
        struct file_result res[64];
        int nres = 0;
        for (long i = 0; i < pl.n;) {
            if (i + 1 < pl.n && !strncmp(pl.v[i], "*** ", 4) && !strncmp(pl.v[i + 1], "--- ", 4)) {
                long x, y;
                if (!range(pl.v[i], "*** ", " ****", &x, &y)) {
                    char path[1024];
                    const char *s = pl.v[i + 1] + 4;
                    size_t n = strcspn(s, " \t");
                    if (n == 0 || n >= sizeof path) die("bad file name in", argv[k]);
                    memcpy(path, s, n);
                    path[n] = 0;
                    if (nres == 64) die("too many files in", argv[k]);
                    i += 2;
                    apply_file(tree, path, &pl, &i, &res[nres++]);
                    continue;
                }
            }
            i++;
        }
        if (!nres) die("no context diff in", argv[k]);
        for (int r = 0; r < nres; r++) {                 /* all hunks matched: now write */
            FILE *f = fopen(res[r].path, "wb");
            if (!f) die("cannot write", res[r].path);
            for (long i = 0; i < res[r].out.n; i++) {
                fputs(res[r].out.v[i], f);
                if (i + 1 < res[r].out.n || res[r].out.trailing_nl) fputc('\n', f);
            }
            if (fclose(f)) die("cannot write", res[r].path);
        }
        const char *b = strrchr(argv[k], '/');
        printf("%s:", b ? b + 1 : argv[k]);
        for (int r = 0; r < nres; r++) printf(" %s", res[r].path + strlen(tree) + 1);
        printf("\n");
    }
    return 0;
}
