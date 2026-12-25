/* src_find.c -- finding the place in 500,000 lines (src.h).  The texts are read as one file (.kit/all, the originals), and only what the
 * owner changed from the tree: a disk that turns would take half a minute for a thousand files.  What is the desktop's comes first,
 * then the kernel, then the tools; and when there is too much, it says where most of it is instead of cutting it off silently. */
#include "src.h"

struct hit { int e, line; uint32_t off; int rank; };
static struct hit *hv;
static int nh, ch_, *per;

static int rank_of(const char *f)
{
    static const char *const first[] = { "user/", "apps/", "kernel/", "lib/", "mk/", "pkg/", "tools/", "compiler/", "test/", 0 };
    int i = 0;
    while (first[i] && strncmp(f, first[i], strlen(first[i]))) i++;
    if (!strncmp(f, "user/include/", 13) || !strncmp(f, "apps/appkit/examples", 20)) i = 5;
    return i * 2 + (strstr(f, ".c") == 0);
}
static void hit(int e, int line, uint32_t off, int rank)
{
    if (nh == ch_) { struct hit *m = krealloc(hv, (size_t)(ch_ = ch_ * 2 + 512) * sizeof *m); if (!m) return; hv = m; }
    hv[nh++] = (struct hit){ e, line, off, rank };
    per[e]++;
}
static int by_hit(const void *a, const void *b)
{
    const struct hit *x = a, *y = b;
    return x->rank != y->rank ? x->rank - y->rank : x->e != y->e ? strcmp(ents[x->e].name, ents[y->e].name) : x->line - y->line;
}

static const char *all;
static const char *text_of(int e, size_t *n, char **mine)
{
    *mine = 0;
    if (ents[e].changed) return *mine = src_text(e, n);
    *n = ents[e].size;
    return all + ents[e].off;
}
static int in_case(const char *p, const char *w, size_t l) { for (size_t i = 0; i < l; i++) if (k_tolower((uint8_t)p[i]) != k_tolower((uint8_t)w[i])) return 0; return 1; }

/* the words of a line search, a blank between them: all of them have to be in the line */
struct words { char b[200], *w[8]; size_t l[8]; int n; };
static void split(struct words *w, const char *s)
{
    strlcpy(w->b, s, sizeof w->b);
    w->n = 0;
    for (char *p = w->b; *p && w->n < 8; ) {
        while (*p == ' ') p++;
        if (!*p) break;
        w->w[w->n] = p;
        while (*p && *p != ' ') p++;
        w->l[w->n] = (size_t)(p - w->w[w->n]);
        w->n++;
        if (*p) *p++ = 0;
    }
}
static int has(const char *a, const char *z, const char *w, size_t l)
{
    char c = (char)k_tolower((uint8_t)*w), d = (char)k_toupper((uint8_t)*w);
    for (; a + l <= z; a++) if ((*a == c || *a == d) && in_case(a, w, l)) return 1;
    return 0;
}

static const char *want_name;
static size_t want_len;
struct dfa { int e, protos; const char *t; };
static int on_def(void *arg, const struct cdef *d)
{
    struct dfa *a = arg;
    if ((size_t)d->nlen != want_len || strncmp(d->name, want_name, want_len)) return 0;
    if (d->kind == 'p' && !a->protos) return 0;
    hit(a->e, d->line, (uint32_t)(d->sig - a->t), rank_of(ents[a->e].name) + (d->kind == 'p' ? 100 : 0));
    return 0;
}

struct fna { int line; char *o; size_t cap; };
static int on_fn(void *arg, const struct cdef *d)
{
    struct fna *a = arg;
    if (d->kind != 'f' || a->line <= d->line || a->line > d->end) return 0;
    ksnprintf(a->o, a->cap, "%.*s", KMIN(d->nlen, 60), d->name);
    return 1;
}

static int looks_text(const char *f)
{
    static const char *const not[] = { ".png", ".bin", ".dvf", ".dvi", ".gz", ".xz", ".o", ".a", ".ttf", ".wav", ".patch", 0 };
    size_t n = strlen(f);
    for (int i = 0; not[i]; i++) { size_t l = strlen(not[i]); if (n > l && !strcmp(f + n - l, not[i])) return 0; }
    return strncmp(f, "ports/", 6) != 0;
}

int src_find(const char *kind, const char *word, const char *below, int max)
{
    size_t an, wl = strlen(word), bl = strlen(below);
    int k = !strcmp(kind, "text") ? 1 : !strcmp(kind, "name") ? 2 : !strcmp(kind, "defined") ? 3 : !strcmp(kind, "used") ? 4 : 0, loose = 0, files = 0;
    size_t nowhere = 0;
    struct words w;
    if (!k) return fail("find text, name, defined or used");
    if (wl < 2 || wl > 150) return fail("the word is too %s", wl < 2 ? "short" : "long");
    while (bl && below[bl - 1] == '/') bl--;
    if (bl == 1 && below[0] == '.') bl = 0;
    max = KCLAMP(max, 1, 400);
    per = kzalloc((size_t)(nents + 1) * sizeof *per);
    if (k != 2 && !(all = src_all(&an))) return fail("the source cannot be read");
    if (bl) {
        int any = 0;
        for (int i = 0; i < nents && !any; i++) any = !strncmp(ents[i].name, below, bl) && (!ents[i].name[bl] || ents[i].name[bl] == '/');
        if (!any) { say("note there is no folder or file %s: this is from everywhere", below); bl = 0; }
    }
    split(&w, word);
    want_name = word;
    want_len = wl;
again:
    for (int i = 0; i < nents; i++) {
        const char *f = ents[i].name, *t, *z, *b;
        char *mine;
        size_t n;
        if (!ents[i].src || ents[i].dir || (bl && (strncmp(f, below, bl) || (f[bl] && f[bl] != '/')))) continue;
        if (k == 2) {
            int ok = 1;
            for (int q = 0; q < w.n; q++) ok &= has(f, f + strlen(f), w.w[q], w.l[q]);
            if (ok) hit(i, 0, 0, rank_of(f));
            continue;
        }
        if (!looks_text(f) || !(t = text_of(i, &n, &mine))) continue;
        z = t + n;
        if (k == 3) {
            struct dfa a = { i, loose, t };
            if (has(t, z, word, wl)) c_defs(f, t, n, on_def, &a);
        } else {
            /* lines: with the text as it stands; loose: with all of its words */
            int line = 1;
            const char *at = t;
            for (const char *p = t; p < z; ) {
                if (!loose) {                                /* on to the next place */
                    char c = (char)k_tolower((uint8_t)*word), d = (char)k_toupper((uint8_t)*word);
                    while (p + wl <= z && !((*p == c || *p == d) && in_case(p, word, wl) && (k != 4 || (!strncmp(p, word, wl) && c_word(p, t, word, wl))))) p++;
                    if (p + wl > z) break;
                    for (; at < p; at++) line += *at == '\n';
                    b = p;
                    while (b > t && b[-1] != '\n') b--;
                    hit(i, line, (uint32_t)(b - t), rank_of(f));
                    if (!(p = memchr(p, '\n', (size_t)(z - p)))) break;
                    p++;
                } else {
                    const char *e = memchr(p, '\n', (size_t)(z - p));
                    int ok = 1;
                    if (!e) e = z;
                    for (int q = 0; q < w.n && ok; q++) ok = has(p, e, w.w[q], w.l[q]);
                    if (ok) hit(i, line, (uint32_t)(p - t), rank_of(f));
                    line++;
                    p = e + 1;
                }
            }
        }
        kmfree(mine);
    }
    if (!nh && bl) {                                         /* or it is looked for in one file after the other */
        nowhere = bl;
        bl = 0;
        goto again;
    }
    if (nowhere && nh) { say("note it is not in %.*s; this is where it stands:", (int)nowhere, below); nowhere = 0; }
    if (!nh && !loose && (k == 3 || (k == 1 && w.n > 1))) { loose = 1; goto again; }
    if (!nh && k == 3) { k = 4; loose = 0; say("note nothing with a definition of its own has that name; every place where it stands (an enum has it in its list):"); goto again; }
    if (loose && nh) say(k == 3 ? "note only declared, its body is not in the source:" : "note not in one piece; lines with all of these words:");
    kqsort(hv, (size_t)nh, sizeof *hv, by_hit);
    for (int i = 0; i < nents; i++) files += per[i] > 0;
    /* no file takes all the room when there are many */
    int each = nh > max && files > 1 ? KMAX(max / KMIN(files, 12), 3) : max, out = 0;
    int *given = kzalloc((size_t)(nents + 1) * sizeof *given);
    for (int i = 0; i < nh && out < max; i++) {
        struct hit *h = &hv[i];
        const char *f = ents[h->e].name;
        if (k == 2) { say("%s", f); out++; continue; }
        if (given[h->e]++ >= each) { if (given[h->e] == each + 1) say("%s: and %d more in this file", f, per[h->e] - each); continue; }
        char *mine, in[70] = "";
        size_t n;
        const char *t = text_of(h->e, &n, &mine), *s = t + h->off, *e = memchr(s, '\n', n - h->off);
        size_t l = e ? (size_t)(e - s) : n - h->off;
        while (l && (*s == ' ' || *s == '\t')) s++, l--;
        if (k == 4 || k == 1) { struct fna a = { h->line, in, sizeof in }; c_defs(f, t, n, on_fn, &a); }
        say("%s:%d:%s%s%s %.*s", f, h->line, in[0] ? " in " : "", in, in[0] ? "():" : "", (int)KMIN(l, 200u), s);
        kmfree(mine);
        out++;
    }
    if (nh > out && k != 2) {                                /* all of them by file, so that nobody has to walk through the folders */
        char b[1500];
        size_t n = 0;
        int in_ = 0;
        for (int i = 0; i < nh && n < sizeof b - 200; i++) {
            if (!per[hv[i].e]) continue;
            n += (size_t)ksnprintf(b + n, sizeof b - n, "%s%s %d", n ? ", " : "", ents[hv[i].e].name, per[hv[i].e]);
            per[hv[i].e] = 0;
            in_++;
        }
        say("note all files with it, and how often: %s%s", b, in_ < files ? ", and more" : "");
    }
    if (nh > out && k != 2) say("note %d places in %d files, %d shown: for the rest name one of these files as the folder, or take a longer word", nh, files, out);
    else if (nh > out) say("note %d files, %d shown", nh, out);
    say("result ok found=%d", nh);
    return 0;
}

static const char *otext;
static int on_out(void *arg, const struct cdef *d)
{
    char b[170];
    size_t n = 0;
    (void)arg;
    if (d->kind == 'p') return 0;
    for (int i = 0; i < d->slen && n < sizeof b - 1; i++) {
        char c = d->sig[i] == '\n' || d->sig[i] == '\t' ? ' ' : d->sig[i];
        if (c == ' ' && n && b[n - 1] == ' ') continue;
        b[n++] = c;
    }
    b[n] = 0;
    if (d->end > d->line) say("%d-%d %s", d->line, d->end, b);
    else say("%d %s", d->line, b);
    return 0;
}
int src_outline(const char *name)
{
    size_t n;
    char *t = src_text(ent_find(name), &n);
    if (!t) return fail("there is no file %s in the source", name);
    otext = t;
    c_defs(name, t, n, on_out, 0);
    say("result ok lines=%d", c_line(t, t + n));
    return 0;
}
