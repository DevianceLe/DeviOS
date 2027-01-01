/* cmd_text.c -- text commands: head tail wc sort uniq cut paste tr grep
 * sed tee xargs seq yes expr rev fold nl od hexdump xxd base64 sha256sum
 * diff cmp comm more; and the helpers every command uses. */
#include "r3apps.h"
#include "tls.h"
#include "dvsh.h"

/* -------------------------------------------------------------- helpers */
int cmd_getopt(struct cmd_opt *o, int argc, char **argv, const char *spec)
{
    if (!o->ind) { o->ind = 1; o->pos = 0; }
    o->arg = 0;
    if (!o->pos) {
        if (o->ind >= argc || argv[o->ind][0] != '-' || !argv[o->ind][1]) return -1;
        if (!strcmp(argv[o->ind], "--")) { o->ind++; return -1; }
        if (argv[o->ind][1] == '-') return -1;       /* long options: the command's own business */
        o->pos = 1;
    }
    const char *a = argv[o->ind];
    char c = a[o->pos++];
    const char *s = strchr(spec, c);
    o->opt = c;
    if (!s || c == ':') {
        p_dprintf(2, "%s: invalid option -- '%c'\n", argv[0], c);
        if (!a[o->pos]) { o->ind++; o->pos = 0; }
        return '?';
    }
    if (s[1] == ':') {
        if (a[o->pos]) o->arg = a + o->pos;
        else if (o->ind + 1 < argc) o->arg = argv[++o->ind];
        else { p_dprintf(2, "%s: option requires an argument -- '%c'\n", argv[0], c); o->ind++; o->pos = 0; return '?'; }
        o->ind++;
        o->pos = 0;
        return c;
    }
    if (!a[o->pos]) { o->ind++; o->pos = 0; }
    return c;
}
int cmd_open_in(const char *prog, const char *path)
{
    if (!strcmp(path, "-")) return 0;
    int fd = p_open(path, O_RDONLY, 0);
    if (fd < 0) { cmd_err(prog, path, fd); return -1; }
    struct vfs_stat st;
    if (!p_fstat(fd, &st) && S_ISDIR(st.mode)) { p_dprintf(2, "%s: %s: Is a directory\n", prog, path); p_close(fd); return -1; }
    return fd;
}
int cmd_slurp(int fd, char **buf, size_t *len)
{
    size_t cap = 65536, n = 0;
    char *b = kmalloc(cap);
    if (!b) return -ENOMEM;
    for (;;) {
        if (n + 65536 > cap) {
            char *nb = krealloc(b, cap * 2);
            if (!nb) { kmfree(b); return -ENOMEM; }
            b = nb;
            cap *= 2;
        }
        ssize_t r = p_read(fd, b + n, cap - n - 1);
        if (r == -EINTR) { kmfree(b); return -EINTR; }
        if (r <= 0) break;
        n += (size_t)r;
    }
    b[n] = 0;
    *buf = b;
    *len = n;
    return 0;
}
void cmd_human(uint64_t v, char *out)
{
    static const char units[] = "KMGTPE";
    if (v < 1024) { ksnprintf(out, 16, "%llu", (unsigned long long)v); return; }
    int u = -1;
    uint64_t whole = v, rem = 0;
    while (whole >= 1024 && u < 5) { rem = whole % 1024; whole /= 1024; u++; }
    if (whole < 10) {
        uint64_t tenths = (rem * 10 + 1023) / 1024;   /* round up, like GNU */
        if (tenths >= 10) { whole++; tenths = 0; }
        if (whole < 10) { ksnprintf(out, 16, "%llu.%llu%c", (unsigned long long)whole, (unsigned long long)tenths, units[u]); return; }
    } else if (rem) whole++;
    if (whole >= 1024 && u < 5) { whole = 1; u++; ksnprintf(out, 16, "1.0%c", units[u]); return; }
    ksnprintf(out, 16, "%llu%c", (unsigned long long)whole, units[u]);
}
int cmd_intr(void) { int s = p_signal_pending(); return s ? 128 + s : 0; }

/* split a buffer into lines (in place); returns the count */
struct lines { char **v; int *len; int n, cap; };
static void lines_add(struct lines *l, char *s, int len)
{
    if (l->n >= l->cap) {
        int nc = l->cap ? l->cap * 2 : 1024;
        char **nv = krealloc(l->v, sizeof(char *) * (size_t)nc);
        int *nl = krealloc(l->len, sizeof(int) * (size_t)nc);
        if (!nv || !nl) { if (nv) l->v = nv; if (nl) l->len = nl; return; }
        l->v = nv; l->len = nl; l->cap = nc;
    }
    l->v[l->n] = s;
    l->len[l->n++] = len;
}
static void lines_split(struct lines *l, char *buf, size_t n)
{
    size_t s = 0;
    for (size_t i = 0; i < n; i++)
        if (buf[i] == '\n') { buf[i] = 0; lines_add(l, buf + s, (int)(i - s)); s = i + 1; }
    if (s < n) lines_add(l, buf + s, (int)(n - s));
}
static void lines_free(struct lines *l) { kmfree(l->v); kmfree(l->len); l->v = 0; l->len = 0; l->n = l->cap = 0; }
/* all input of the operands (or stdin) as one buffer */
static int slurp_files(const char *prog, int argc, char **argv, int i, char **buf, size_t *len)
{
    struct sbuf all = {0};
    int rc = 0;
    if (i >= argc) {
        if (cmd_slurp(0, buf, len)) return 130;
        return 0;
    }
    for (; i < argc; i++) {
        int fd = cmd_open_in(prog, argv[i]);
        if (fd < 0) { rc = 1; continue; }
        char *b;
        size_t n;
        if (cmd_slurp(fd, &b, &n)) { if (fd) p_close(fd); kmfree(all.s); return 130; }
        sb_add(&all, b, (int)n);
        kmfree(b);
        if (fd) p_close(fd);
    }
    *len = (size_t)all.n;
    *buf = sb_take(&all);
    return rc;
}
static long num_arg(const char *prog, const char *s, int *bad)
{
    char *e;
    long v = kstrtol(s, &e, 10);
    if (*e || e == s) { p_dprintf(2, "%s: invalid number: '%s'\n", prog, s); *bad = 1; }
    return v;
}

/* --------------------------------------------------------- head and tail */
static int head_tail(int argc, char **argv, int tail)
{
    const char *prog = tail ? "tail" : "head";
    long n = 10;
    int bytes = 0, bad = 0, from = 0, quiet = 0;
    struct cmd_opt o = {0};
    /* -NUM */
    if (argc > 1 && argv[1][0] == '-' && k_isdigit((uint8_t)argv[1][1])) { n = num_arg(prog, argv[1] + 1, &bad); o.ind = 2; }
    int c;
    while ((c = cmd_getopt(&o, argc, argv, "n:c:qv")) != -1) {
        if (c == 'n' || c == 'c') {
            const char *a = o.arg;
            if (*a == '+' && tail) { from = 1; a++; }
            n = num_arg(prog, a, &bad);
            bytes = c == 'c';
        } else if (c == 'q') quiet = 1;
        else if (c != 'v') return 1;
    }
    if (bad) return 1;
    int nfiles = argc - o.ind, rc = 0;
    if (!nfiles) { static char *dash[] = { "-", 0 }; argv = dash; argc = 1; o.ind = 0; nfiles = 1; }
    struct bw w = { .fd = 1 };
    for (int i = o.ind; i < argc; i++) {
        int fd = cmd_open_in(prog, argv[i]);
        if (fd < 0) { rc = 1; continue; }
        if (nfiles > 1 && !quiet) bw_printf(&w, "%s==> %s <==\n", i > o.ind ? "\n" : "", strcmp(argv[i], "-") ? argv[i] : "standard input");
        if (!tail) {
            char buf[8192];
            long left = n;
            while (left > 0) {
                ssize_t r = p_read(fd, buf, sizeof buf);
                if (r <= 0) { if (r == -EINTR) { bw_flush(&w); return 130; } break; }
                if (bytes) { long k = r < left ? r : left; bw_put(&w, buf, (size_t)k); left -= k; continue; }
                ssize_t k = 0;
                while (k < r && left > 0) { if (buf[k++] == '\n') left--; }
                bw_put(&w, buf, (size_t)k);
            }
        } else {
            char *b;
            size_t len;
            if (cmd_slurp(fd, &b, &len)) { bw_flush(&w); return 130; }
            size_t start;
            if (bytes) start = from ? (n > 0 ? (size_t)(n - 1) : 0) : (len > (size_t)n ? len - (size_t)n : 0);
            else if (from) {
                start = 0;
                for (long k = 1; k < n && start < len; start++) if (b[start] == '\n') k++;
            } else {
                start = len;
                long k = 0;
                if (start && b[start - 1] == '\n') start--;
                while (start > 0) { if (b[start - 1] == '\n' && ++k >= n) break; start--; }
                if (n == 0) start = len;
            }
            if (start < len) bw_put(&w, b + start, len - start);
            kmfree(b);
        }
        if (fd) p_close(fd);
    }
    bw_flush(&w);
    return rc;
}
static int head_main(int argc, char **argv) { return head_tail(argc, argv, 0); }
static int tail_main(int argc, char **argv) { return head_tail(argc, argv, 1); }

/* ------------------------------------------------------------------ wc */
static int wc_main(int argc, char **argv)
{
    int fl = 0, fw = 0, fc = 0, fm = 0, c;
    struct cmd_opt o = {0};
    while ((c = cmd_getopt(&o, argc, argv, "lwcm")) != -1) {
        if (c == 'l') fl = 1; else if (c == 'w') fw = 1; else if (c == 'c') fc = 1; else if (c == 'm') fm = 1; else return 1;
    }
    if (!fl && !fw && !fc && !fm) fl = fw = fc = 1;
    int nf = argc - o.ind, rc = 0;
    uint64_t tot[4] = {0}, (*res)[4] = kzalloc(sizeof(uint64_t[4]) * (size_t)(nf ? nf : 1));
    int width = 1, nonreg = 0;
    uint64_t sizesum = 0;
    int *ok = kzalloc(sizeof(int) * (size_t)(nf ? nf : 1));
    for (int k = 0; k < (nf ? nf : 1); k++) {
        const char *name = nf ? argv[o.ind + k] : "-";
        int fd = cmd_open_in("wc", name);
        if (fd < 0) { rc = 1; continue; }
        struct vfs_stat st;
        if (!p_fstat(fd, &st) && S_ISREG(st.mode)) sizesum += st.size; else nonreg = 1;
        char buf[16384];
        int inword = 0;
        for (;;) {
            ssize_t r = p_read(fd, buf, sizeof buf);
            if (r == -EINTR) return 130;
            if (r <= 0) break;
            for (ssize_t i = 0; i < r; i++) {
                uint8_t ch = (uint8_t)buf[i];
                if (ch == '\n') res[k][0]++;
                if (k_isspace(ch)) inword = 0;
                else if (!inword) { inword = 1; res[k][1]++; }
                if ((ch & 0xC0) != 0x80) res[k][3]++;
            }
            res[k][2] += (uint64_t)r;
        }
        if (fd) p_close(fd);
        ok[k] = 1;
        for (int q = 0; q < 4; q++) tot[q] += res[k][q];
    }
    int ncounts = fl + fw + fc + fm;
    if (ncounts == 1 && nf <= 1) width = 1;
    else if (nonreg) width = 7;
    else { for (uint64_t v = sizesum; v >= 10; v /= 10) width++; }
    struct bw w = { .fd = 1 };
    for (int k = 0; k <= (nf > 1 ? nf : 0); k++) {
        uint64_t *v = k < (nf ? nf : 1) ? res[k] : tot;
        if (k < (nf ? nf : 1) && !ok[k]) continue;
        int first = 1;
        uint64_t vals[4] = { v[0], v[1], v[3], v[2] };
        int on[4] = { fl, fw, fm, fc };
        for (int q = 0; q < 4; q++) if (on[q]) { bw_printf(&w, first ? "%*llu" : " %*llu", width, (unsigned long long)vals[q]); first = 0; }
        if (nf) bw_printf(&w, " %s", k < nf ? argv[o.ind + k] : "total");
        bw_ch(&w, '\n');
    }
    bw_flush(&w);
    kmfree(res);
    kmfree(ok);
    return rc;
}

/* ---------------------------------------------------------------- sort */
struct sortkey { int f1, c1, f2, c2; int num, rev, fold; };
static struct { char sep; int nkeys; struct sortkey k[4]; int num, rev, fold, uniq; } so;
static void field_span(const char *s, int len, int f, int c, int end, int *out)
{
    /* the start (or end) of field f (1-based), char c */
    int i = 0;
    if (f <= 0) { *out = end ? len : 0; return; }
    for (int k = 1; k < f; k++) {
        if (so.sep) { while (i < len && s[i] != so.sep) i++; if (i < len) i++; else { *out = len; return; } }
        else { while (i < len && (s[i] == ' ' || s[i] == '\t')) i++; while (i < len && s[i] != ' ' && s[i] != '\t') i++; }
    }
    if (!end) {
        if (!so.sep && c <= 0) { }
        if (c > 0) { if (!so.sep) while (i < len && (s[i] == ' ' || s[i] == '\t')) i++; i += c - 1; }
        *out = i < len ? i : len;
        return;
    }
    if (c > 0) { if (!so.sep) while (i < len && (s[i] == ' ' || s[i] == '\t')) i++; i += c; *out = i < len ? i : len; return; }
    if (so.sep) while (i < len && s[i] != so.sep) i++;
    else { while (i < len && (s[i] == ' ' || s[i] == '\t')) i++; while (i < len && s[i] != ' ' && s[i] != '\t') i++; }
    *out = i;
}
static int numcmp(const char *a, int al, const char *b, int bl)
{
    /* compare leading numbers (GNU -n: blanks, sign, digits, one decimal point) */
    int ai = 0, bi = 0;
    while (ai < al && (a[ai] == ' ' || a[ai] == '\t')) ai++;
    while (bi < bl && (b[bi] == ' ' || b[bi] == '\t')) bi++;
    int an = ai < al && a[ai] == '-', bn = bi < bl && b[bi] == '-';
    if (an) ai++;
    if (bn) bi++;
    int as = ai, bs = bi;
    while (ai < al && k_isdigit((uint8_t)a[ai])) ai++;
    while (bi < bl && k_isdigit((uint8_t)b[bi])) bi++;
    while (as < ai && a[as] == '0') as++;
    while (bs < bi && b[bs] == '0') bs++;
    int aint = ai - as, bint = bi - bs;
    int afz = 1, bfz = 1;                       /* fraction all zero? */
    int afs = ai < al && a[ai] == '.' ? ai + 1 : ai, afe = afs;
    if (afs > ai) while (afe < al && k_isdigit((uint8_t)a[afe])) { if (a[afe] != '0') afz = 0; afe++; }
    int bfs = bi < bl && b[bi] == '.' ? bi + 1 : bi, bfe = bfs;
    if (bfs > bi) while (bfe < bl && k_isdigit((uint8_t)b[bfe])) { if (b[bfe] != '0') bfz = 0; bfe++; }
    int azero = !aint && afz, bzero = !bint && bfz;
    if (azero) an = 0;
    if (bzero) bn = 0;
    if (an != bn) return an ? -1 : 1;
    int r;
    if (aint != bint) r = aint < bint ? -1 : 1;
    else {
        r = memcmp(a + as, b + bs, (size_t)aint);
        if (!r) {
            for (int k = 0; !r; k++) {
                int ca = afs + k < afe ? a[afs + k] : '0', cb = bfs + k < bfe ? b[bfs + k] : '0';
                if (afs + k >= afe && bfs + k >= bfe) break;
                r = ca - cb;
            }
        }
        r = r < 0 ? -1 : r > 0;
    }
    return an ? -r : r;
}
static int str_cmp(const char *a, int al, const char *b, int bl, int fold)
{
    int n = al < bl ? al : bl;
    for (int i = 0; i < n; i++) {
        int x = (uint8_t)a[i], y = (uint8_t)b[i];
        if (fold) { x = k_toupper(x); y = k_toupper(y); }
        if (x != y) return x - y;
    }
    return al - bl;
}
struct sline { const char *s; int len; };
static int key_cmp(const struct sline *x, const struct sline *y)
{
    for (int k = 0; k < so.nkeys; k++) {
        struct sortkey *K = &so.k[k];
        int as, ae, bs, be;
        field_span(x->s, x->len, K->f1, K->c1, 0, &as);
        field_span(x->s, x->len, K->f2, K->c2, 1, &ae);
        field_span(y->s, y->len, K->f1, K->c1, 0, &bs);
        field_span(y->s, y->len, K->f2, K->c2, 1, &be);
        if (ae < as) ae = as;
        if (be < bs) be = bs;
        int r = K->num ? numcmp(x->s + as, ae - as, y->s + bs, be - bs) : str_cmp(x->s + as, ae - as, y->s + bs, be - bs, K->fold);
        if (r) return K->rev ? -r : r;
    }
    if (!so.nkeys) {
        int r = so.num ? numcmp(x->s, x->len, y->s, y->len) : str_cmp(x->s, x->len, y->s, y->len, so.fold);
        if (r) return so.rev ? -r : r;
    }
    return 0;
}
static int sort_cmp(const void *a, const void *b)
{
    const struct sline *x = a, *y = b;
    int r = key_cmp(x, y);
    if (r || so.uniq) return r;
    r = str_cmp(x->s, x->len, y->s, y->len, 0);         /* GNU's last-resort comparison */
    return so.rev ? -r : r;
}
static int parse_key(const char *s, struct sortkey *k)
{
    char *e;
    memset(k, 0, sizeof *k);
    k->f1 = (int)kstrtol(s, &e, 10);
    if (*e == '.') k->c1 = (int)kstrtol(e + 1, &e, 10);
    while (*e && *e != ',') { if (*e == 'n') k->num = 1; else if (*e == 'r') k->rev = 1; else if (*e == 'f') k->fold = 1; else if (*e != 'b') return -1; e++; }
    if (*e == ',') {
        k->f2 = (int)kstrtol(e + 1, &e, 10);
        if (*e == '.') k->c2 = (int)kstrtol(e + 1, &e, 10);
        while (*e) { if (*e == 'n') k->num = 1; else if (*e == 'r') k->rev = 1; else if (*e == 'f') k->fold = 1; else if (*e != 'b') return -1; e++; }
    }
    return k->f1 > 0 ? 0 : -1;
}
static int sort_main(int argc, char **argv)
{
    memset(&so, 0, sizeof so);
    struct cmd_opt o = {0};
    int c;
    const char *outp = 0;
    while ((c = cmd_getopt(&o, argc, argv, "rnufbst:k:o:")) != -1) {
        switch (c) {
        case 'r': so.rev = 1; break;
        case 'n': so.num = 1; break;
        case 'u': so.uniq = 1; break;
        case 'f': so.fold = 1; break;
        case 'b': case 's': break;
        case 't': so.sep = o.arg[0]; break;
        case 'o': outp = o.arg; break;
        case 'k':
            if (so.nkeys >= 4 || parse_key(o.arg, &so.k[so.nkeys])) { p_dprintf(2, "sort: invalid key: '%s'\n", o.arg); return 2; }
            so.nkeys++;
            break;
        default: return 2;
        }
    }
    for (int k = 0; k < so.nkeys; k++) {
        struct sortkey *K = &so.k[k];
        if (!K->num && !K->rev && !K->fold) { K->num = so.num; K->rev = so.rev; K->fold = so.fold; }
    }
    char *buf;
    size_t len;
    __typeof__(so) my = so;
    int rc = slurp_files("sort", argc, argv, o.ind, &buf, &len);
    if (rc == 130) return 130;
    struct lines l = {0};
    lines_split(&l, buf, len);
    struct sline *v = kmalloc(sizeof *v * (size_t)(l.n + 1));
    for (int i = 0; i < l.n; i++) { v[i].s = l.v[i]; v[i].len = l.len[i]; }
    /* `so` is shared by every sort process: another sort in the same
     * pipeline may have changed it while this one waited for input */
    so = my;
    kqsort(v, (size_t)l.n, sizeof *v, sort_cmp);
    int fd = 1;
    if (outp) { fd = p_open(outp, O_WRONLY | O_CREAT | O_TRUNC, 0666); if (fd < 0) { cmd_err("sort", outp, fd); return 2; } }
    struct bw w = { .fd = fd };
    for (int i = 0; i < l.n; i++) {
        if (my.uniq && i) { so = my; if (!key_cmp(&v[i - 1], &v[i])) continue; }
        bw_put(&w, v[i].s, (size_t)v[i].len);
        bw_ch(&w, '\n');
    }
    bw_flush(&w);
    if (outp) p_close(fd);
    kmfree(v);
    lines_free(&l);
    kmfree(buf);
    return rc ? 2 : 0;
}

/* ---------------------------------------------------------------- uniq */
static int uniq_main(int argc, char **argv)
{
    int cnt = 0, dup = 0, uni = 0, ic = 0, c;
    struct cmd_opt o = {0};
    while ((c = cmd_getopt(&o, argc, argv, "cdui")) != -1) {
        if (c == 'c') cnt = 1; else if (c == 'd') dup = 1; else if (c == 'u') uni = 1; else if (c == 'i') ic = 1; else return 1;
    }
    int fd = o.ind < argc ? cmd_open_in("uniq", argv[o.ind]) : 0;
    if (fd < 0) return 1;
    struct lr r;
    lr_init(&r, fd);
    struct bw w = { .fd = 1 };
    char *prev = 0;
    int plen = 0, n = 0;
    long l;
    for (;;) {
        l = lr_get(&r, 0);
        int same = l >= 0 && prev && plen == l && !str_cmp(prev, plen, r.line, (int)l, ic);
        if (same) { n++; continue; }
        if (prev && (!(dup || uni) || (dup && n > 1) || (uni && n == 1))) {
            if (cnt) bw_printf(&w, "%7d ", n);
            bw_put(&w, prev, (size_t)plen);
            bw_ch(&w, '\n');
        }
        if (l < 0) break;
        kmfree(prev);
        prev = kstrndup(r.line, (size_t)l);
        plen = (int)l;
        n = 1;
        if (cmd_intr()) break;
    }
    bw_flush(&w);
    kmfree(prev);
    lr_free(&r);
    if (fd) p_close(fd);
    return 0;
}

/* ----------------------------------------------------------- cut, paste */
struct range { int lo, hi; };
static int parse_list(const char *s, struct range *r, int max)
{
    int n = 0;
    while (*s && n < max) {
        char *e;
        int lo = 1, hi;
        if (*s == '-') { lo = 1; } else { lo = (int)kstrtol(s, &e, 10); if (e == s || lo < 1) return -1; s = e; }
        if (*s == '-') {
            s++;
            if (k_isdigit((uint8_t)*s)) { hi = (int)kstrtol(s, &e, 10); s = e; } else hi = 1 << 30;
        } else hi = lo;
        if (hi < lo) return -1;
        r[n].lo = lo;
        r[n++].hi = hi;
        if (*s == ',') s++;
        else if (*s) return -1;
    }
    return n;
}
static int in_list(struct range *r, int n, int k)
{
    for (int i = 0; i < n; i++) if (k >= r[i].lo && k <= r[i].hi) return 1;
    return 0;
}
static int cut_main(int argc, char **argv)
{
    struct range rg[32];
    int nr = -1, fields = 0, only = 0, c;
    char delim = '\t';
    struct cmd_opt o = {0};
    while ((c = cmd_getopt(&o, argc, argv, "d:f:c:b:s")) != -1) {
        if (c == 'd') delim = o.arg[0];
        else if (c == 'f' || c == 'c' || c == 'b') { fields = c == 'f'; nr = parse_list(o.arg, rg, 32); if (nr < 0) { p_dprintf(2, "cut: invalid field range\n"); return 1; } }
        else if (c == 's') only = 1;
        else return 1;
    }
    if (nr < 0) { p_dprintf(2, "cut: you must specify a list of bytes, characters, or fields\n"); return 1; }
    int rc = 0, nf = argc - o.ind;
    struct bw w = { .fd = 1 };
    for (int k = 0; k < (nf ? nf : 1); k++) {
        int fd = cmd_open_in("cut", nf ? argv[o.ind + k] : "-");
        if (fd < 0) { rc = 1; continue; }
        struct lr r;
        lr_init(&r, fd);
        long l;
        while ((l = lr_get(&r, 0)) >= 0) {
            const char *s = r.line;
            if (!fields) {
                for (int i = 0; i < l; i++) if (in_list(rg, nr, i + 1)) bw_ch(&w, s[i]);
            } else {
                if (!memchr(s, delim, (size_t)l)) { if (!only) bw_put(&w, s, (size_t)l); else continue; }
                else {
                    int f = 1, first = 1, st = 0;
                    for (int i = 0; i <= l; i++) {
                        if (i == l || s[i] == delim) {
                            if (in_list(rg, nr, f)) { if (!first) bw_ch(&w, delim); bw_put(&w, s + st, (size_t)(i - st)); first = 0; }
                            f++;
                            st = i + 1;
                        }
                    }
                }
            }
            bw_ch(&w, '\n');
        }
        lr_free(&r);
        if (fd) p_close(fd);
    }
    bw_flush(&w);
    return rc;
}
static int paste_main(int argc, char **argv)
{
    const char *delims = "\t";
    int serial = 0, c;
    struct cmd_opt o = {0};
    while ((c = cmd_getopt(&o, argc, argv, "d:s")) != -1) {
        if (c == 'd') delims = o.arg; else if (c == 's') serial = 1; else return 1;
    }
    int nf = argc - o.ind;
    if (nf <= 0) { static char *d[] = { "-" }; argv = d - 0; o.ind = 0; nf = 1; argv = d; }
    struct lr *r = kzalloc(sizeof *r * (size_t)nf);
    int *fds = kzalloc(sizeof(int) * (size_t)nf), dl = (int)strlen(delims);
    for (int i = 0; i < nf; i++) { fds[i] = cmd_open_in("paste", argv[o.ind + i]); if (fds[i] < 0) return 1; lr_init(&r[i], fds[i]); }
    struct bw w = { .fd = 1 };
    if (serial) {
        for (int i = 0; i < nf; i++) {
            long l;
            int k = 0;
            while ((l = lr_get(&r[i], 0)) >= 0) {
                if (k && dl) bw_ch(&w, delims[(k - 1) % dl]);
                bw_put(&w, r[i].line, (size_t)l);
                k++;
            }
            bw_ch(&w, '\n');
        }
    } else {
        for (;;) {
            int any = 0;
            for (int i = 0; i < nf; i++) {
                long l = lr_get(&r[i], 0);
                if (l >= 0) any = 1;
                if (i && dl) bw_ch(&w, delims[(i - 1) % dl]);
                if (l > 0) bw_put(&w, r[i].line, (size_t)l);
            }
            if (!any) { w.n -= nf - 1 > 0 && dl ? nf - 1 : 0; break; }
            bw_ch(&w, '\n');
        }
    }
    bw_flush(&w);
    for (int i = 0; i < nf; i++) { lr_free(&r[i]); if (fds[i]) p_close(fds[i]); }
    kmfree(r);
    kmfree(fds);
    return 0;
}

/* ------------------------------------------------------------------ tr */
static int tr_expand(const char *s, uint8_t *out, int max)
{
    int n = 0;
    while (*s && n < max) {
        int c;
        if (s[0] == '[' && s[1] == ':') {
            const char *e = strstr(s + 2, ":]");
            if (e) {
                int nl = (int)(e - s - 2);
                for (int ch = 0; ch < 256 && n < max; ch++) {
                    int m = 0;
                    if (nl == 5 && !memcmp(s + 2, "upper", 5)) m = k_isupper(ch);
                    else if (nl == 5 && !memcmp(s + 2, "lower", 5)) m = k_islower(ch);
                    else if (nl == 5 && !memcmp(s + 2, "alpha", 5)) m = k_isalpha(ch);
                    else if (nl == 5 && !memcmp(s + 2, "digit", 5)) m = k_isdigit(ch);
                    else if (nl == 5 && !memcmp(s + 2, "alnum", 5)) m = k_isalnum(ch);
                    else if (nl == 5 && !memcmp(s + 2, "space", 5)) m = k_isspace(ch);
                    else if (nl == 5 && !memcmp(s + 2, "blank", 5)) m = ch == ' ' || ch == '\t';
                    else if (nl == 5 && !memcmp(s + 2, "punct", 5)) m = ch > 32 && ch < 127 && !k_isalnum(ch);
                    else if (nl == 5 && !memcmp(s + 2, "print", 5)) m = ch >= 32 && ch < 127;
                    else if (nl == 5 && !memcmp(s + 2, "cntrl", 5)) m = ch < 32 || ch == 127;
                    else if (nl == 6 && !memcmp(s + 2, "xdigit", 6)) m = k_isxdigit(ch);
                    if (m) out[n++] = (uint8_t)ch;
                }
                s = e + 2;
                continue;
            }
        }
        if (*s == '\\' && s[1]) {
            s++;
            switch (*s) {
            case 'n': c = '\n'; break; case 't': c = '\t'; break; case 'r': c = '\r'; break;
            case '\\': c = '\\'; break; case 'a': c = 7; break; case 'b': c = 8; break; case 'f': c = 12; break; case 'v': c = 11; break;
            default:
                if (*s >= '0' && *s <= '7') { c = 0; for (int k = 0; k < 3 && *s >= '0' && *s <= '7'; k++) c = c * 8 + (*s++ - '0'); s--; }
                else c = (uint8_t)*s;
            }
            s++;
        } else c = (uint8_t)*s++;
        if (*s == '-' && s[1]) {
            int hi = (uint8_t)s[1];
            const char *ns = s + 2;
            if (s[1] == '\\' && s[2]) { hi = s[2] == 'n' ? '\n' : (uint8_t)s[2]; ns = s + 3; }
            for (int ch = c; ch <= hi && n < max; ch++) out[n++] = (uint8_t)ch;
            s = ns;
            continue;
        }
        out[n++] = (uint8_t)c;
    }
    return n;
}
static int tr_main(int argc, char **argv)
{
    int del = 0, sq = 0, comp = 0, c;
    struct cmd_opt o = {0};
    while ((c = cmd_getopt(&o, argc, argv, "dscC")) != -1) {
        if (c == 'd') del = 1; else if (c == 's') sq = 1; else if (c == 'c' || c == 'C') comp = 1; else return 1;
    }
    int na = argc - o.ind;
    if (na < 1 || (!del && !sq && na < 2)) { p_dprintf(2, "tr: missing operand\n"); return 1; }
    uint8_t s1[512], s2[512], map[256], in1[256] = {0}, insq[256] = {0};
    int n1 = tr_expand(argv[o.ind], s1, 512), n2 = na > 1 ? tr_expand(argv[o.ind + 1], s2, 512) : 0;
    for (int i = 0; i < n1; i++) in1[s1[i]] = 1;
    if (comp) { for (int ch = 0; ch < 256; ch++) in1[ch] = !in1[ch]; n1 = 0; for (int ch = 0; ch < 256; ch++) if (in1[ch]) s1[n1++] = (uint8_t)ch; }
    for (int ch = 0; ch < 256; ch++) map[ch] = (uint8_t)ch;
    int translate = !del && n2 > 0;
    if (translate) for (int i = 0; i < n1; i++) map[s1[i]] = s2[i < n2 ? i : n2 - 1];
    if (sq) { if (del || translate) { for (int i = 0; i < n2; i++) insq[s2[i]] = 1; } else for (int i = 0; i < n1; i++) insq[s1[i]] = 1; }
    if (del && sq && n2 == 0) { }
    struct bw w = { .fd = 1 };
    char buf[8192];
    int last = -1;
    for (;;) {
        ssize_t r = p_read(0, buf, sizeof buf);
        if (r == -EINTR) return 130;
        if (r <= 0) break;
        for (ssize_t i = 0; i < r; i++) {
            uint8_t ch = (uint8_t)buf[i];
            if (del && in1[ch]) continue;
            ch = map[ch];
            if (sq && insq[ch] && last == ch) continue;
            last = ch;
            bw_ch(&w, (char)ch);
        }
    }
    bw_flush(&w);
    return 0;
}

/* ---------------------------------------------------------------- grep */
/* -A, -B, -C: the lines after and before a match, "--" between groups that do not touch */
static long g_after, g_before;
static int g_ctx;                                      /* one of them was given (GNU: -A0 separates the groups too) */
static struct { char *s; long l; } g_ring[64];         /* the last lines that were not printed */
static long g_shown;                                   /* the last line printed of this file */
static int g_any;                                      /* a group was printed (of any file) */
static void grep_line(struct bw *w, const char *name, int num, long no, char sep, const char *s, long l)
{
    if (name) bw_printf(w, "%s%c", name, sep);
    if (num) bw_printf(w, "%ld%c", no, sep);
    bw_put(w, s, (size_t)l);
    bw_ch(w, '\n');
    g_shown = no;
}
/* before the matching line `no`: "--" and the lines kept for -B */
static void grep_before(struct bw *w, const char *name, int num, long no)
{
    long from = no - g_before;
    if (from <= g_shown) from = g_shown + 1;
    if (g_any && g_ctx && from > g_shown + (g_shown ? 1 : 0)) bw_put(w, "--\n", 3);
    g_any = 1;
    for (long k = from; k < no; k++) if (g_ring[k & 63].s) grep_line(w, name, num, k, '-', g_ring[k & 63].s, g_ring[k & 63].l);
}
static void grep_keep(long no, const char *s, long l)
{
    if (!g_before) return;
    kmfree(g_ring[no & 63].s);
    g_ring[no & 63].s = kstrndup(s, (size_t)l);
    g_ring[no & 63].l = l;
}
/* the matcher gave up on a line (too deep for the stack): say so, and the status is 2 as for an error */
static int grep_deep(const char *name, long lineno)
{
    p_dprintf(2, "grep: %s: line %ld: the pattern is too complex for this line\n", name, lineno);
    return 2;
}
static int grep_file(int fd, const char *name, struct regex **rx, int nrx, int flags, int show_name, struct bw *w, int *matched)
{
    int inv = flags & 1, num = flags & 2, cnt = flags & 4, lst = flags & 8, only = flags & 16, quiet = flags & 32, word = flags & 64, lmiss = flags & 128;
    struct lr r;
    lr_init(&r, fd);
    long l, lineno = 0, count = 0, tail = 0, deep = 0;
    g_shown = 0;
    rx_too_deep();
    while ((l = lr_get(&r, 0)) >= 0) {
        lineno++;
        if ((lineno & 255) == 0 && cmd_intr()) { lr_free(&r); return 130; }
        int hit = 0, from = 0;
        struct rx_match mt[1];
        int printed = 0;
        for (;;) {
            int any = 0;
            struct rx_match best = { -1, -1 };
            for (int k = 0; k < nrx; k++) {
                int st = from;
                while (st <= l && rx_exec(rx[k], r.line, (int)l, st, 0, mt, 1)) {
                    if (word) {
                        int a = mt[0].so > 0 && (k_isalnum((uint8_t)r.line[mt[0].so - 1]) || r.line[mt[0].so - 1] == '_');
                        int b = mt[0].eo < l && (k_isalnum((uint8_t)r.line[mt[0].eo]) || r.line[mt[0].eo] == '_');
                        if (a || b || mt[0].eo == mt[0].so) { st = mt[0].so + 1; continue; }
                    }
                    any = 1;
                    if (best.so < 0 || mt[0].so < best.so || (mt[0].so == best.so && mt[0].eo > best.eo)) best = mt[0];
                    break;
                }
            }
            if (!any) break;
            hit = 1;
            if (!only || inv || quiet || lst || cnt) break;
            if (best.eo > best.so) {
                if (show_name) bw_printf(w, "%s:", name);
                if (num) bw_printf(w, "%ld:", lineno);
                bw_put(w, r.line + best.so, (size_t)(best.eo - best.so));
                bw_ch(w, '\n');
                printed = 1;
            }
            from = best.eo > best.so ? best.eo : best.so + 1;
            if (from > l) break;
        }
        (void)printed;
        if (rx_too_deep() && !deep) deep = lineno;
        if (hit == inv) {
            if (tail > 0 && !quiet && !lst && !cnt && !only) { tail--; grep_line(w, show_name ? name : 0, num, lineno, '-', r.line, l); }
            else grep_keep(lineno, r.line, l);
            continue;
        }
        count++;
        *matched = 1;
        if (quiet) { lr_free(&r); return deep ? grep_deep(name, deep) : 0; }
        if (lst) break;
        if (cnt || only) continue;
        grep_before(w, show_name ? name : 0, num, lineno);
        grep_line(w, show_name ? name : 0, num, lineno, ':', r.line, l);
        tail = g_after;
    }
    lr_free(&r);
    if (cnt) { if (show_name) bw_printf(w, "%s:", name); bw_printf(w, "%ld\n", count); }
    if (lst && count) bw_printf(w, "%s\n", name);
    if (lmiss && !count) bw_printf(w, "%s\n", name);
    return deep ? grep_deep(name, deep) : 0;
}
static int grep_tree(const char *path, struct regex **rx, int nrx, int flags, int show_name, struct bw *w, int *matched, int top)
{
    struct vfs_stat st;
    if (p_stat(path, &st)) { p_dprintf(2, "grep: %s: No such file or directory\n", path); return 2; }
    if (S_ISDIR(st.mode)) {
        if (!(flags & 256)) { if (top) p_dprintf(2, "grep: %s: Is a directory\n", path); return top ? 2 : 0; }
        char abs[VFS_PATH_MAX];
        if (p_abspath(path, abs, sizeof abs)) return 2;
        int e;
        vfs_file *d = vfs_open(abs, O_RDONLY | O_DIRECTORY, 0, &e);
        if (!d) return 2;
        struct vfs_dirent de;
        int rc = 0;
        while (vfs_readdir(d, &de) == 1) {
            if (!strcmp(de.name, ".") || !strcmp(de.name, "..")) continue;
            char sub[VFS_PATH_MAX];
            ksnprintf(sub, sizeof sub, "%s%s%s", path, path[strlen(path) - 1] == '/' ? "" : "/", de.name);
            int r = grep_tree(sub, rx, nrx, flags, show_name, w, matched, 0);
            if (r == 130) { vfs_close(d); return 130; }
            if (r) rc = r;
        }
        vfs_close(d);
        return rc;
    }
    int fd = p_open(path, O_RDONLY, 0);
    if (fd < 0) { cmd_err("grep", path, fd); return 2; }
    int r = grep_file(fd, path, rx, nrx, flags, show_name, w, matched);
    p_close(fd);
    return r;
}
static char *fixed_to_bre(const char *s)
{
    struct sbuf b = {0};
    for (; *s; s++) { if (strchr("\\.[]*^$", *s)) sb_ch(&b, '\\'); sb_ch(&b, *s); }
    return sb_take(&b);
}
static int grep_main(int argc, char **argv)
{
    int flags = 0, ere = 0, fixed = 0, icase = 0, H = -1, c, nonames = 0, nosmsg = 0;
    const char *pats[16];
    int npat = 0;
    struct cmd_opt o = {0};
    while ((c = cmd_getopt(&o, argc, argv, "ivnclLrREFwoqHhse:A:B:C:")) != -1) {
        switch (c) {
        case 'i': icase = 1; break;
        case 'v': flags |= 1; break;
        case 'n': flags |= 2; break;
        case 'c': flags |= 4; break;
        case 'l': flags |= 8; break;
        case 'L': flags |= 128; break;
        case 'o': flags |= 16; break;
        case 'q': flags |= 32; break;
        case 'w': flags |= 64; break;
        case 'r': case 'R': flags |= 256; break;
        case 'E': ere = 1; break;
        case 'F': fixed = 1; break;
        case 'H': H = 1; break;
        case 'h': nonames = 1; break;
        case 's': nosmsg = 1; break;
        case 'e': if (npat < 16) pats[npat++] = o.arg; break;
        case 'A': case 'B': case 'C': {
            char *end;
            long n = kstrtol(o.arg, &end, 10);
            if (*end || end == o.arg || n < 0) { p_dprintf(2, "grep: %s: invalid context length argument\n", o.arg); return 2; }
            g_ctx = 1;
            if (c != 'B') g_after = n;
            if (c != 'A') g_before = n > 63 ? 63 : n;
            break;
        }
        default: return 2;
        }
    }
    (void)nosmsg;
    if (!npat) {
        if (o.ind >= argc) { p_dprintf(2, "Usage: grep [OPTION]... PATTERNS [FILE]...\n"); return 2; }
        pats[npat++] = argv[o.ind++];
    }
    struct regex *rx[64];
    int nrx = 0;
    for (int i = 0; i < npat; i++) {
        /* a pattern with newlines is several patterns */
        const char *s = pats[i];
        for (;;) {
            const char *e = strchr(s, '\n');
            char *one = e ? kstrndup(s, (size_t)(e - s)) : kstrdup(s);
            char *p = fixed ? fixed_to_bre(one) : kstrdup(one);
            kmfree(one);
            if (nrx < 64 && rx_compile(&rx[nrx], p, (ere && !fixed ? RX_EXTENDED : 0) | (icase ? RX_ICASE : 0) | ((flags & 16) ? 0 : RX_NOSUB))) {
                p_dprintf(2, "grep: %s\n", rx_error());
                kmfree(p);
                return 2;
            }
            nrx++;
            kmfree(p);
            if (!e) break;
            s = e + 1;
        }
    }
    int nf = argc - o.ind;
    int show = H == 1 || ((nf > 1 || (flags & 256)) && !nonames);
    if (nonames) show = 0;
    int matched = 0, rc = 0;
    struct bw w = { .fd = 1 };
    if (!nf) {
        if (flags & 256) rc = grep_tree(".", rx, nrx, flags, !nonames, &w, &matched, 1);
        else rc = grep_file(0, "(standard input)", rx, nrx, flags, show, &w, &matched);
    } else {
        for (int i = o.ind; i < argc; i++) {
            int r;
            if (!strcmp(argv[i], "-")) r = grep_file(0, "(standard input)", rx, nrx, flags, show, &w, &matched);
            else r = grep_tree(argv[i], rx, nrx, flags, show, &w, &matched, 1);
            if (r == 130) { rc = 130; break; }
            if (r) rc = r;
            if (matched && (flags & 32)) break;
        }
    }
    bw_flush(&w);
    for (int i = 0; i < nrx; i++) rx_free(rx[i]);
    if (rc == 130) return 130;
    if (matched && (flags & 32)) return 0;
    return rc ? 2 : matched ? 0 : 1;
}

/* ----------------------------------------------------------------- sed */
struct saddr { int type; long line; struct regex *rx; };  /* 0 none, 1 line, 2 $, 3 regex */
struct scmd {
    struct saddr a1, a2;
    int neg, active;
    char cmd;
    struct regex *rx;
    char *repl, *text;
    int gflag, pflag, nth, wfd;
    uint8_t ymap[256];
    int jump;                      /* '{': index of the matching '}' */
};
struct sedp { struct scmd *c; int n, cap; int ere; };
static const char *sed_regex(struct sedp *sp, const char *s, char delim, struct regex **out, int *icase_flag)
{
    struct sbuf b = {0};
    while (*s && *s != delim) {
        if (*s == '\\' && s[1]) {
            if (s[1] == delim) { sb_ch(&b, delim); s += 2; continue; }
            if (s[1] == 'n') { sb_ch(&b, '\n'); s += 2; continue; }
            sb_ch(&b, *s++);
        }
        sb_ch(&b, *s++);
    }
    if (*s != delim) { kmfree(b.s); return 0; }
    char *pat = sb_take(&b);
    if (!*pat) { kmfree(pat); *out = 0; return s + 1; }    /* empty: the last regex */
    int fl = (sp->ere ? RX_EXTENDED : 0) | (icase_flag && *icase_flag ? RX_ICASE : 0);
    if (rx_compile(out, pat, fl)) { kmfree(pat); return 0; }
    kmfree(pat);
    return s + 1;
}
static const char *sed_addr(struct sedp *sp, const char *s, struct saddr *a)
{
    if (k_isdigit((uint8_t)*s)) { a->type = 1; a->line = kstrtol(s, (char **)&s, 10); return s; }
    if (*s == '$') { a->type = 2; return s + 1; }
    if (*s == '/' || *s == '\\') {
        char d = '/';
        if (*s == '\\') { d = s[1]; s++; }
        a->type = 3;
        return sed_regex(sp, s + 1, d, &a->rx, 0);
    }
    return s;
}
static int sed_compile(struct sedp *sp, const char *s)
{
    int depth_stack[16], depth = 0;
    while (*s) {
        while (*s == ' ' || *s == '\t' || *s == '\n' || *s == ';') s++;
        if (!*s) break;
        if (sp->n >= sp->cap) { sp->cap = sp->cap ? sp->cap * 2 : 16; sp->c = krealloc(sp->c, sizeof(struct scmd) * (size_t)sp->cap); }
        struct scmd *c = &sp->c[sp->n];
        memset(c, 0, sizeof *c);
        s = sed_addr(sp, s, &c->a1);
        if (!s) return -1;
        if (c->a1.type && *s == ',') { s = sed_addr(sp, s + 1, &c->a2); if (!s || !c->a2.type) return -1; }
        while (*s == ' ') s++;
        if (*s == '!') { c->neg = 1; s++; while (*s == ' ') s++; }
        c->cmd = *s++;
        switch (c->cmd) {
        case '{': if (depth < 16) depth_stack[depth++] = sp->n; break;
        case '}': if (!depth) return -1; sp->c[depth_stack[--depth]].jump = sp->n; break;
        case 'p': case 'd': case 'q': case '=': case 'n': case 'N': case 'D': case 'P': case 'h': case 'H': case 'g': case 'G': case 'x': break;
        case 'a': case 'i': case 'c': {
            while (*s == ' ') s++;
            if (*s == '\\') { s++; if (*s == '\n') s++; }
            const char *e = s;
            struct sbuf t = {0};
            while (*e && *e != '\n') { if (*e == '\\' && e[1]) e++; sb_ch(&t, *e++); }
            c->text = sb_take(&t);
            s = e;
            break; }
        case 's': {
            char d = *s++;
            int icase = 0;
            const char *p = s;
            /* find flags first (after the replacement) to know about I */
            s = sed_regex(sp, p, d, &c->rx, &icase);
            if (!s) return -1;
            struct sbuf r = {0};
            while (*s && *s != d) {
                if (*s == '\\' && s[1]) { if (s[1] == d) { sb_ch(&r, d); s += 2; continue; } if (s[1] == 'n') { sb_ch(&r, '\n'); s += 2; continue; } sb_ch(&r, *s++); }
                sb_ch(&r, *s++);
            }
            if (*s != d) { kmfree(r.s); return -1; }
            s++;
            c->repl = sb_take(&r);
            for (;;) {
                if (*s == 'g') c->gflag = 1;
                else if (*s == 'p') c->pflag = 1;
                else if (*s == 'i' || *s == 'I') icase = 1;
                else if (k_isdigit((uint8_t)*s)) { c->nth = (int)kstrtol(s, (char **)&s, 10); continue; }
                else break;
                s++;
            }
            if (icase && c->rx) {        /* recompile case-insensitively */
                rx_free(c->rx);
                c->rx = 0;
                const char *q = sed_regex(sp, p, d, &c->rx, &icase);
                (void)q;
            }
            break; }
        case 'y': {
            char d = *s++;
            uint8_t a[256], b[256];
            int na = 0, nb = 0;
            while (*s && *s != d && na < 256) { if (*s == '\\' && s[1]) s++; a[na++] = (uint8_t)*s++; }
            if (*s++ != d) return -1;
            while (*s && *s != d && nb < 256) { if (*s == '\\' && s[1]) s++; b[nb++] = (uint8_t)*s++; }
            if (*s++ != d || na != nb) return -1;
            for (int k = 0; k < 256; k++) c->ymap[k] = (uint8_t)k;
            for (int k = 0; k < na; k++) c->ymap[a[k]] = b[k];
            break; }
        default:
            return -1;
        }
        sp->n++;
        while (*s == ' ' || *s == '\t') s++;
        if (*s == '}' || c->cmd == '{') continue;           /* {N;P} needs no ; after the { */
        if (*s && *s != ';' && *s != '\n') return -1;
    }
    return depth ? -1 : 0;
}
static int sed_match_addr(struct saddr *a, long line, int last, const char *ps, int pl, struct regex **lastrx)
{
    if (a->type == 1) return line == a->line;
    if (a->type == 2) return last;
    if (a->type == 3) {
        struct regex *r = a->rx ? a->rx : *lastrx;
        if (a->rx) *lastrx = a->rx;
        return r && rx_exec(r, ps, pl, 0, 0, 0, 0);
    }
    return 1;
}
static void sed_sub(struct scmd *c, struct sbuf *ps, struct regex **lastrx, int *did)
{
    struct regex *rx = c->rx ? c->rx : *lastrx;
    if (!rx) return;
    if (c->rx) *lastrx = c->rx;
    struct sbuf out = {0};
    int pos = 0, n = 0, len = ps->n;
    const char *s = ps->s ? ps->s : "";
    struct rx_match m[10];
    while (pos <= len && rx_exec(rx, s, len, pos, 0, m, 10)) {
        n++;
        if (c->nth && n < c->nth) {
            int e = m[0].eo > m[0].so ? m[0].eo : m[0].so + 1;
            sb_add(&out, s + pos, (e > len ? len : e) - pos);
            pos = e;
            continue;
        }
        sb_add(&out, s + pos, m[0].so - pos);
        for (const char *r = c->repl; *r; r++) {
            if (*r == '&') sb_add(&out, s + m[0].so, m[0].eo - m[0].so);
            else if (*r == '\\' && r[1] >= '1' && r[1] <= '9') {
                int g = r[1] - '0';
                if (m[g].so >= 0) sb_add(&out, s + m[g].so, m[g].eo - m[g].so);
                r++;
            } else if (*r == '\\' && r[1]) { r++; sb_ch(&out, *r == 'n' ? '\n' : *r == 't' ? '\t' : *r); }
            else sb_ch(&out, *r);
        }
        *did = 1;
        if (m[0].eo == m[0].so) {
            if (m[0].so < len) sb_ch(&out, s[m[0].so]);
            pos = m[0].so + 1;
        } else pos = m[0].eo;
        if (!c->gflag) break;
    }
    if (!*did) { kmfree(out.s); return; }
    if (pos < len) sb_add(&out, s + pos, len - pos);
    kmfree(ps->s);
    *ps = out;
    if (!ps->s) { ps->s = kzalloc(1); ps->n = 0; ps->cap = 1; }
}
static long sed_deep;               /* the first line the matcher gave up on (too deep for the stack) */
static int sed_deep_rc(int rc)
{
    if (!sed_deep) return rc;
    p_dprintf(2, "sed: line %ld: the regular expression is too complex for this line\n", sed_deep);
    return rc ? rc : 4;
}
static int sed_run(struct sedp *sp, int quiet, int fd, struct bw *w, long *lineno, int lastfile)
{
    struct lr r;
    lr_init(&r, fd);
    struct sbuf ps = {0}, hs = {0};
    struct regex *lastrx = 0;
    long l;
    int had_nl, quit = 0;
    l = lr_get(&r, &had_nl);
    long nl = -1;
    int again = 0;                                      /* D left lines behind: the next round reads nothing */
    while (l >= 0 && !quit) {
        if (rx_too_deep() && !sed_deep) sed_deep = *lineno;
        if (!again) {
            ps.n = 0;
            sb_add(&ps, r.line, (int)l);
            if (!ps.s) { sb_ch(&ps, 0); ps.n = 0; }
            (*lineno)++;
            nl = lr_get(&r, &had_nl);
        }
        again = 0;
        int last = nl < 0 && lastfile;
        struct sbuf append = {0};
        int deleted = 0, did = 0;
        for (int i = 0; i < sp->n; i++) {
            struct scmd *c = &sp->c[i];
            int sel;
            if (!c->a1.type) sel = 1;
            else if (!c->a2.type) sel = sed_match_addr(&c->a1, *lineno, last, ps.s, ps.n, &lastrx);
            else {
                if (!c->active) {
                    sel = sed_match_addr(&c->a1, *lineno, last, ps.s, ps.n, &lastrx);
                    if (sel) {
                        c->active = 1;
                        if (c->a2.type == 1 && c->a2.line <= *lineno) c->active = 0;
                    }
                } else {
                    sel = 1;
                    if (c->a2.type == 1 ? *lineno >= c->a2.line : sed_match_addr(&c->a2, *lineno, last, ps.s, ps.n, &lastrx)) c->active = 0;
                }
            }
            if (c->neg) sel = !sel;
            if (c->cmd == '}') continue;
            if (!sel) { if (c->cmd == '{') i = c->jump; continue; }
            switch (c->cmd) {
            case '{': break;
            case 'p': bw_put(w, ps.s, (size_t)ps.n); bw_ch(w, '\n'); break;
            case 'P': { char *e = memchr(ps.s, '\n', (size_t)ps.n); bw_put(w, ps.s, e ? (size_t)(e - ps.s) : (size_t)ps.n); bw_ch(w, '\n'); break; }
            case 'd': deleted = 1; i = sp->n; break;
            case 'q': quit = 1; i = sp->n; break;
            case '=': bw_printf(w, "%ld\n", *lineno); break;
            case 's': sed_sub(c, &ps, &lastrx, &did); if (did && c->pflag) { bw_put(w, ps.s, (size_t)ps.n); bw_ch(w, '\n'); } break;
            case 'y': for (int k = 0; k < ps.n; k++) ps.s[k] = (char)c->ymap[(uint8_t)ps.s[k]]; break;
            case 'a': sb_str(&append, c->text); sb_ch(&append, '\n'); break;
            case 'i': bw_str(w, c->text); bw_ch(w, '\n'); break;
            case 'c':
                if (!c->a2.type || !c->active) { bw_str(w, c->text); bw_ch(w, '\n'); }
                deleted = 1; i = sp->n; break;
            case 'h': hs.n = 0; sb_add(&hs, ps.s, ps.n); break;
            case 'H': sb_ch(&hs, '\n'); sb_add(&hs, ps.s, ps.n); break;
            case 'g': ps.n = 0; sb_add(&ps, hs.s ? hs.s : "", hs.n); break;
            case 'G': sb_ch(&ps, '\n'); sb_add(&ps, hs.s ? hs.s : "", hs.n); break;
            case 'x': { struct sbuf t = ps; ps = hs; hs = t; if (!ps.s) sb_add(&ps, "", 0); break; }
            case 'n': case 'N':
                if (nl < 0) { if (c->cmd == 'N') { } i = sp->n; break; }
                if (c->cmd == 'n') { if (!quiet) { bw_put(w, ps.s, (size_t)ps.n); bw_ch(w, '\n'); } ps.n = 0; }
                else sb_ch(&ps, '\n');
                sb_add(&ps, r.line, (int)nl);
                (*lineno)++;
                nl = lr_get(&r, &had_nl);
                last = nl < 0 && lastfile;
                break;
            case 'D': {
                char *e = memchr(ps.s, '\n', (size_t)ps.n);
                if (e) { int k = (int)(e - ps.s) + 1; ps.n -= k; memmove(ps.s, e + 1, (size_t)ps.n); again = 1; }
                deleted = 1; i = sp->n; break; }
            }
        }
        if (!deleted && !quiet) { bw_put(w, ps.s, (size_t)ps.n); if (nl >= 0 || had_nl || quit) bw_ch(w, '\n'); else bw_ch(w, '\n'); }
        if (append.s) { bw_put(w, append.s, (size_t)append.n); kmfree(append.s); }
        if (!again) l = nl;
        if (cmd_intr()) { quit = 2; break; }
    }
    kmfree(ps.s);
    kmfree(hs.s);
    lr_free(&r);
    if (rx_too_deep() && !sed_deep) sed_deep = *lineno;
    return quit;
}
static int sed_main(int argc, char **argv)
{
    struct sedp sp = {0};
    int quiet = 0, inplace = 0, c, have = 0;
    struct sbuf script = {0};
    struct cmd_opt o = {0};
    while ((c = cmd_getopt(&o, argc, argv, "ne:f:iEr")) != -1) {
        switch (c) {
        case 'n': quiet = 1; break;
        case 'i': inplace = 1; break;
        case 'E': case 'r': sp.ere = 1; break;
        case 'e': if (have) sb_ch(&script, '\n'); sb_str(&script, o.arg); have = 1; break;
        case 'f': {
            char *b; size_t n;
            int fd = cmd_open_in("sed", o.arg);
            if (fd < 0 || cmd_slurp(fd, &b, &n)) return 1;
            if (have) sb_ch(&script, '\n');
            sb_add(&script, b, (int)n);
            kmfree(b);
            p_close(fd);
            have = 1;
            break; }
        default: return 1;
        }
    }
    if (!have) {
        if (o.ind >= argc) { p_dprintf(2, "Usage: sed [OPTION]... {script} [input-file]...\n"); return 1; }
        sb_str(&script, argv[o.ind++]);
    }
    if (sed_compile(&sp, script.s ? script.s : "")) { p_dprintf(2, "sed: -e expression #1: invalid script\n"); return 1; }
    kmfree(script.s);
    long lineno = 0;
    int rc = 0;
    sed_deep = 0;
    rx_too_deep();
    if (o.ind >= argc) {
        struct bw w = { .fd = 1 };
        if (sed_run(&sp, quiet, 0, &w, &lineno, 1) == 2) rc = 130;
        bw_flush(&w);
        return sed_deep_rc(rc);
    }
    struct bw w = { .fd = 1 };
    for (int i = o.ind; i < argc; i++) {
        int fd = cmd_open_in("sed", argv[i]);
        if (fd < 0) { rc = 2; continue; }
        if (inplace) {
            char tmp[VFS_PATH_MAX];
            ksnprintf(tmp, sizeof tmp, "%s.sedtmp", argv[i]);
            int out = p_open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (out < 0) { cmd_err("sed", tmp, out); p_close(fd); rc = 4; continue; }
            struct bw wi = { .fd = out };
            lineno = 0;
            sed_deep = 0;
            sed_run(&sp, quiet, fd, &wi, &lineno, 1);
            bw_flush(&wi);
            p_close(out);
            p_close(fd);
            char a[VFS_PATH_MAX], b[VFS_PATH_MAX];
            if (sed_deep) {                     /* a line went unedited: the file stays as it was */
                rc = sed_deep_rc(rc);
                sed_deep = 0;
                if (!p_abspath(tmp, a, sizeof a)) vfs_unlink(a);
                continue;
            }
            if (!p_abspath(tmp, a, sizeof a) && !p_abspath(argv[i], b, sizeof b)) vfs_rename(a, b);
            continue;
        }
        int q = sed_run(&sp, quiet, fd, &w, &lineno, i == argc - 1);
        if (fd) p_close(fd);
        if (q) { if (q == 2) rc = 130; break; }
    }
    bw_flush(&w);
    return sed_deep_rc(rc);
}

/* ---------------------------------------------------- tee, xargs, seq, yes */
static int tee_main(int argc, char **argv)
{
    int app = 0, c;
    struct cmd_opt o = {0};
    while ((c = cmd_getopt(&o, argc, argv, "ai")) != -1) { if (c == 'a') app = 1; else if (c != 'i') return 1; }
    int fds[16], n = 0, rc = 0;
    for (int i = o.ind; i < argc && n < 16; i++) {
        int fd = p_open(argv[i], O_WRONLY | O_CREAT | (app ? O_APPEND : O_TRUNC), 0666);
        if (fd < 0) { cmd_err("tee", argv[i], fd); rc = 1; continue; }
        fds[n++] = fd;
    }
    char buf[8192];
    for (;;) {
        ssize_t r = p_read(0, buf, sizeof buf);
        if (r == -EINTR) return 130;
        if (r <= 0) break;
        p_write(1, buf, (size_t)r);
        for (int i = 0; i < n; i++) p_write(fds[i], buf, (size_t)r);
    }
    for (int i = 0; i < n; i++) p_close(fds[i]);
    return rc;
}
static int xargs_run(char **cmd, int ncmd, char **items, int nitems, const char *repl)
{
    int total = ncmd + nitems + 1;
    char **av = kmalloc(sizeof(char *) * (size_t)(total + 1));
    int k = 0;
    char *subst[64];
    int ns = 0;
    for (int i = 0; i < ncmd; i++) {
        if (repl && nitems) {
            const char *p = strstr(cmd[i], repl);
            if (p) {
                struct sbuf b = {0};
                const char *s = cmd[i];
                size_t rl = strlen(repl);
                while ((p = strstr(s, repl))) { sb_add(&b, s, (int)(p - s)); sb_str(&b, items[0]); s = p + rl; }
                sb_str(&b, s);
                av[k++] = subst[ns < 64 ? ns++ : 63] = sb_take(&b);
                continue;
            }
        }
        av[k++] = cmd[i];
    }
    if (!repl) for (int i = 0; i < nitems; i++) av[k++] = items[i];
    av[k] = 0;
    int pid = proc_spawn(av[0], av, 0, 0);
    int st = 0;
    if (pid < 0) { p_dprintf(2, "xargs: %s: %s\n", av[0], pid == -ENOENT ? "No such file or directory" : kstrerror(pid)); st = pid == -ENOENT ? 127 : 126; }
    else { while (proc_wait(pid, &st, 0) == -EINTR) { } st = PROC_WIFEXITED(st) ? PROC_WEXITSTATUS(st) : 128 + PROC_WTERMSIG(st); }
    for (int i = 0; i < ns; i++) kmfree(subst[i]);
    kmfree(av);
    return st;
}
static int xargs_main(int argc, char **argv)
{
    int maxn = 0, zero = 0, c;
    const char *repl = 0;
    struct cmd_opt o = {0};
    while ((c = cmd_getopt(&o, argc, argv, "n:0I:rt")) != -1) {
        if (c == 'n') maxn = (int)kstrtol(o.arg, 0, 10);
        else if (c == '0') zero = 1;
        else if (c == 'I') { repl = o.arg; maxn = 1; }
        else if (c != 'r' && c != 't') return 1;
    }
    char *defcmd[] = { "echo" };
    char **cmd = o.ind < argc ? argv + o.ind : defcmd;
    int ncmd = o.ind < argc ? argc - o.ind : 1;
    char *buf;
    size_t len;
    if (cmd_slurp(0, &buf, &len)) return 130;
    /* split into items */
    char **items = 0;
    int ni = 0, cap = 0;
    size_t i = 0;
    while (i < len) {
        struct sbuf b = {0};
        if (zero) { size_t s = i; while (i < len && buf[i]) i++; sb_add(&b, buf + s, (int)(i - s)); i++; }
        else if (repl) { size_t s = i; while (i < len && buf[i] != '\n') i++; sb_add(&b, buf + s, (int)(i - s)); i++; if (!b.n) { kmfree(b.s); continue; } }
        else {
            while (i < len && k_isspace((uint8_t)buf[i])) i++;
            if (i >= len) break;
            char q = 0;
            while (i < len && (q || !k_isspace((uint8_t)buf[i]))) {
                char ch = buf[i++];
                if (q) { if (ch == q) q = 0; else sb_ch(&b, ch); }
                else if (ch == '\'' || ch == '"') q = ch;
                else if (ch == '\\' && i < len) sb_ch(&b, buf[i++]);
                else sb_ch(&b, ch);
            }
        }
        if (ni >= cap) { cap = cap ? cap * 2 : 64; items = krealloc(items, sizeof(char *) * (size_t)cap); }
        items[ni++] = sb_take(&b);
    }
    int rc = 0;
    if (!ni && !repl) rc = xargs_run(cmd, ncmd, 0, 0, 0);
    for (int s = 0; s < ni; ) {
        int k = maxn > 0 ? (ni - s < maxn ? ni - s : maxn) : ni - s;
        int r = xargs_run(cmd, ncmd, items + s, k, repl);
        if (r) rc = r == 127 || r == 126 ? r : 123;
        if (r == 127 || r == 126 || cmd_intr()) break;
        s += k;
    }
    for (int k = 0; k < ni; k++) kmfree(items[k]);
    kmfree(items);
    kmfree(buf);
    return rc;
}
static int seq_main(int argc, char **argv)
{
    const char *sep = "\n";
    int c, wflag = 0;
    struct cmd_opt o = {0};
    while (o.ind < argc || !o.ind) {
        if (o.ind && o.ind < argc && argv[o.ind][0] == '-' && k_isdigit((uint8_t)argv[o.ind][1])) break;
        c = cmd_getopt(&o, argc, argv, "s:w");
        if (c == -1) break;
        if (c == 's') sep = o.arg; else if (c == 'w') wflag = 1; else return 1;
    }
    if (!o.ind) o.ind = 1;
    int na = argc - o.ind, bad = 0;
    if (na < 1 || na > 3) { p_dprintf(2, "seq: missing operand\n"); return 1; }
    long long first = 1, inc = 1, last;
    last = num_arg("seq", argv[argc - 1], &bad);
    if (na >= 2) first = num_arg("seq", argv[o.ind], &bad);
    if (na == 3) inc = num_arg("seq", argv[o.ind + 1], &bad);
    if (bad) return 1;
    if (!inc) { p_dprintf(2, "seq: invalid Zero increment value: '0'\n"); return 1; }
    int width = 0;
    if (wflag) { char t[24]; int a = ksnprintf(t, sizeof t, "%lld", first), b = ksnprintf(t, sizeof t, "%lld", last); width = a > b ? a : b; }
    struct bw w = { .fd = 1 };
    long long n = 0;
    for (long long v = first; inc > 0 ? v <= last : v >= last; v += inc) {
        if (n++) bw_str(&w, sep);
        if (width) bw_printf(&w, "%0*lld", width, v); else bw_printf(&w, "%lld", v);
        if ((n & 4095) == 0 && (w.err || cmd_intr())) break;
    }
    if (n) bw_ch(&w, '\n');
    bw_flush(&w);
    return 0;
}
static int yes_main(int argc, char **argv)
{
    struct sbuf one = {0};
    if (argc < 2) sb_str(&one, "y");
    for (int i = 1; i < argc; i++) { if (i > 1) sb_ch(&one, ' '); sb_str(&one, argv[i]); }
    sb_ch(&one, '\n');
    char *buf = kmalloc(16384);
    int n = 0;
    while (n + one.n <= 16384) { memcpy(buf + n, one.s, (size_t)one.n); n += one.n; }
    for (;;) {
        ssize_t r = p_write(1, buf, (size_t)n);
        if (r < 0) break;
        int s = cmd_intr();
        if (s) { kmfree(buf); kmfree(one.s); return s; }
    }
    kmfree(buf);
    kmfree(one.s);
    return 1;
}

/* ---------------------------------------------------------------- expr */
struct ex { char **a; int n, i, err; };
static char *ex_or(struct ex *e);
static int ex_isint(const char *s, long long *v)
{
    char *end;
    if (!*s) return 0;
    *v = kstrtoll(s, &end, 10);
    return !*end && (k_isdigit((uint8_t)s[0]) || ((s[0] == '-' || s[0] == '+') && k_isdigit((uint8_t)s[1])));
}
static char *ex_num(long long v) { char t[24]; ksnprintf(t, sizeof t, "%lld", v); return kstrdup(t); }
static int ex_true(const char *s) { long long v; return *s && !(ex_isint(s, &v) && v == 0); }
static char *ex_primary(struct ex *e)
{
    if (e->i >= e->n) { e->err = 1; return kstrdup(""); }
    const char *t = e->a[e->i++];
    if (!strcmp(t, "(")) {
        char *v = ex_or(e);
        if (e->i >= e->n || strcmp(e->a[e->i], ")")) { e->err = 1; return v; }
        e->i++;
        return v;
    }
    if (!strcmp(t, "length") && e->i < e->n) return ex_num((long long)strlen(e->a[e->i++]));
    if (!strcmp(t, "substr") && e->i + 2 < e->n + 0 + 1 && e->i + 2 <= e->n - 1 + 1) {
        const char *s = e->a[e->i++];
        long long p = kstrtoll(e->a[e->i++], 0, 10), l = kstrtoll(e->a[e->i++], 0, 10);
        long long sl = (long long)strlen(s);
        if (p < 1 || p > sl || l < 1) return kstrdup("");
        if (p - 1 + l > sl) l = sl - p + 1;
        return kstrndup(s + p - 1, (size_t)l);
    }
    if (!strcmp(t, "index") && e->i + 1 < e->n + 1) {
        const char *s = e->a[e->i++], *cs = e->a[e->i++];
        for (int k = 0; s[k]; k++) if (strchr(cs, s[k])) return ex_num(k + 1);
        return ex_num(0);
    }
    if (!strcmp(t, "match") && e->i + 1 < e->n + 1) { e->i--; e->a[e->i] = (char *)":"; e->i--; }
    return kstrdup(t);
}
static char *ex_match(struct ex *e)
{
    char *l = ex_primary(e);
    while (e->i < e->n && !strcmp(e->a[e->i], ":")) {
        e->i++;
        char *r = ex_primary(e);
        struct regex *rx;
        char *res;
        struct sbuf pat = {0};
        sb_ch(&pat, '^');
        sb_str(&pat, r);
        char *ps = sb_take(&pat);
        if (rx_compile(&rx, ps, 0)) { p_dprintf(2, "expr: %s\n", rx_error()); e->err = 2; res = kstrdup(""); }
        else {
            struct rx_match m[2];
            rx_too_deep();
            int hit = rx_exec(rx, l, (int)strlen(l), 0, 0, m, 2);
            if (rx_too_deep()) { p_dprintf(2, "expr: the regular expression is too complex for this string\n"); e->err = 2; }
            if (hit) {
                if (m[1].so >= 0 && strstr(r, "\\(")) res = kstrndup(l + m[1].so, (size_t)(m[1].eo - m[1].so));
                else res = ex_num(m[0].eo - m[0].so);
            } else res = strstr(r, "\\(") ? kstrdup("") : ex_num(0);
            rx_free(rx);
        }
        kmfree(ps);
        kmfree(l);
        kmfree(r);
        l = res;
    }
    return l;
}
static char *ex_mul(struct ex *e)
{
    char *l = ex_match(e);
    while (e->i < e->n && (!strcmp(e->a[e->i], "*") || !strcmp(e->a[e->i], "/") || !strcmp(e->a[e->i], "%"))) {
        char op = e->a[e->i++][0];
        char *r = ex_match(e);
        long long a, b;
        if (!ex_isint(l, &a) || !ex_isint(r, &b)) { p_dprintf(2, "expr: non-integer argument\n"); e->err = 2; }
        else if (op != '*' && !b) { p_dprintf(2, "expr: division by zero\n"); e->err = 2; }
        else { kmfree(l); l = ex_num(op == '*' ? a * b : op == '/' ? a / b : a % b); }
        kmfree(r);
    }
    return l;
}
static char *ex_add(struct ex *e)
{
    char *l = ex_mul(e);
    while (e->i < e->n && (!strcmp(e->a[e->i], "+") || !strcmp(e->a[e->i], "-"))) {
        char op = e->a[e->i++][0];
        char *r = ex_mul(e);
        long long a, b;
        if (!ex_isint(l, &a) || !ex_isint(r, &b)) { p_dprintf(2, "expr: non-integer argument\n"); e->err = 2; }
        else { kmfree(l); l = ex_num(op == '+' ? a + b : a - b); }
        kmfree(r);
    }
    return l;
}
static char *ex_cmp(struct ex *e)
{
    char *l = ex_add(e);
    static const char *const ops[] = { "<", "<=", "=", "==", "!=", ">=", ">", 0 };
    for (;;) {
        int k;
        if (e->i >= e->n) break;
        for (k = 0; ops[k] && strcmp(e->a[e->i], ops[k]); k++) { }
        if (!ops[k]) break;
        e->i++;
        char *r = ex_add(e);
        long long a, b;
        int c = ex_isint(l, &a) && ex_isint(r, &b) ? (a < b ? -1 : a > b) : strcmp(l, r);
        int res = k == 0 ? c < 0 : k == 1 ? c <= 0 : k <= 3 ? c == 0 : k == 4 ? c != 0 : k == 5 ? c >= 0 : c > 0;
        kmfree(l);
        kmfree(r);
        l = ex_num(res);
    }
    return l;
}
static char *ex_and(struct ex *e)
{
    char *l = ex_cmp(e);
    while (e->i < e->n && !strcmp(e->a[e->i], "&")) {
        e->i++;
        char *r = ex_cmp(e);
        if (!ex_true(l) || !ex_true(r)) { kmfree(l); l = ex_num(0); }
        kmfree(r);
    }
    return l;
}
static char *ex_or(struct ex *e)
{
    char *l = ex_and(e);
    while (e->i < e->n && !strcmp(e->a[e->i], "|")) {
        e->i++;
        char *r = ex_and(e);
        if (ex_true(l)) kmfree(r);
        else if (ex_true(r)) { kmfree(l); l = r; }
        else { kmfree(l); kmfree(r); l = ex_num(0); }
    }
    return l;
}
static int expr_main(int argc, char **argv)
{
    struct ex e = { .a = argv + 1, .n = argc - 1 };
    if (e.n < 1) { p_dprintf(2, "expr: missing operand\n"); return 2; }
    char *v = ex_or(&e);
    if (!e.err && e.i < e.n) { p_dprintf(2, "expr: syntax error: unexpected argument '%s'\n", e.a[e.i]); e.err = 2; }
    if (e.err) { if (e.err == 1) p_dprintf(2, "expr: syntax error\n"); kmfree(v); return 2; }
    p_printf("%s\n", v);
    int rc = ex_true(v) ? 0 : 1;
    kmfree(v);
    return rc;
}

/* ------------------------------------------------------ rev, fold, nl */
static int linewise(int argc, char **argv, int which, int width, int skipopts)
{
    int rc = 0, nf = argc - skipopts;
    struct bw w = { .fd = 1 };
    long n = 0;
    for (int k = 0; k < (nf > 0 ? nf : 1); k++) {
        int fd = cmd_open_in(argv[0], nf > 0 ? argv[skipopts + k] : "-");
        if (fd < 0) { rc = 1; continue; }
        struct lr r;
        lr_init(&r, fd);
        long l;
        int had;
        while ((l = lr_get(&r, &had)) >= 0) {
            if (which == 0) {                /* rev (UTF-8 aware) */
                int e = (int)l;
                while (e > 0) {
                    int s = e - 1;
                    while (s > 0 && ((uint8_t)r.line[s] & 0xC0) == 0x80) s--;
                    bw_put(&w, r.line + s, (size_t)(e - s));
                    e = s;
                }
            } else if (which == 1) {         /* nl: number non-empty lines */
                if (l) bw_printf(&w, "%6ld\t", ++n);
                else bw_str(&w, "       ");   /* GNU: width + separator as spaces */
                bw_put(&w, r.line, (size_t)l);
            } else {                         /* fold -w width */
                int col = 0, st = 0;
                for (int i = 0; i < l; i++) {
                    if (col >= width) {
                        int brk = i;
                        if (which == 3) { int j = i; while (j > st && r.line[j - 1] != ' ') j--; if (j > st) brk = j; }
                        bw_put(&w, r.line + st, (size_t)(brk - st));
                        bw_ch(&w, '\n');
                        col = i - brk;
                        st = brk;
                    }
                    if (((uint8_t)r.line[i] & 0xC0) != 0x80) col++;
                }
                bw_put(&w, r.line + st, (size_t)(l - st));
            }
            if (had) bw_ch(&w, '\n');
        }
        lr_free(&r);
        if (fd) p_close(fd);
    }
    bw_flush(&w);
    return rc;
}
static int rev_main(int argc, char **argv) { return linewise(argc, argv, 0, 0, 1); }
static int nl_main(int argc, char **argv) { return linewise(argc, argv, 1, 0, 1); }
static int fold_main(int argc, char **argv)
{
    int width = 80, sp = 0, c;
    struct cmd_opt o = {0};
    while ((c = cmd_getopt(&o, argc, argv, "w:sb")) != -1) {
        if (c == 'w') width = (int)kstrtol(o.arg, 0, 10); else if (c == 's') sp = 1; else if (c != 'b') return 1;
    }
    if (width < 1) width = 1;
    return linewise(argc, argv, sp ? 3 : 2, width, o.ind);
}

/* --------------------------------------------------- od, hexdump, base64 */
static int dump_main(int argc, char **argv, int mode)   /* 0 od, 1 hexdump/xxd */
{
    int c, fmt = mode ? 'C' : 'o';
    struct cmd_opt o = {0};
    while ((c = cmd_getopt(&o, argc, argv, "cxCAvob")) != -1) {
        if (c == 'c' || c == 'x' || c == 'C' || c == 'o' || c == 'b') fmt = c;
        else if (c == 'A' || c == 'v') { if (c == 'A' && o.ind < argc) o.ind++; }
        else return 1;
    }
    char *buf;
    size_t len;
    int rc = slurp_files(argv[0], argc, argv, o.ind, &buf, &len);
    if (rc == 130) return 130;
    struct bw w = { .fd = 1 };
    int xxd = !strcmp(argv[0], "xxd");
    for (size_t off = 0; off < len; off += 16) {
        size_t n = len - off < 16 ? len - off : 16;
        const uint8_t *p = (const uint8_t *)buf + off;
        if (mode && (fmt == 'C' || xxd)) {
            if (xxd) {
                bw_printf(&w, "%08llx:", (unsigned long long)off);
                for (size_t i = 0; i < 16; i++) { if (!(i & 1)) bw_ch(&w, ' '); if (i < n) bw_printf(&w, "%02x", p[i]); else bw_str(&w, "  "); }
                bw_str(&w, "  ");
            } else {
                bw_printf(&w, "%08llx  ", (unsigned long long)off);
                for (size_t i = 0; i < 16; i++) { if (i < n) bw_printf(&w, "%02x ", p[i]); else bw_str(&w, "   "); if (i == 7) bw_ch(&w, ' '); }
                bw_str(&w, " |");
            }
            for (size_t i = 0; i < n; i++) bw_ch(&w, p[i] >= 32 && p[i] < 127 ? (char)p[i] : '.');
            bw_str(&w, xxd ? "\n" : "|\n");
            continue;
        }
        bw_printf(&w, "%07llo", (unsigned long long)off);
        if (fmt == 'c') {
            for (size_t i = 0; i < n; i++) {
                uint8_t ch = p[i];
                const char *esc = ch == 0 ? "\\0" : ch == 7 ? "\\a" : ch == 8 ? "\\b" : ch == 9 ? "\\t" : ch == 10 ? "\\n" : ch == 11 ? "\\v" : ch == 12 ? "\\f" : ch == 13 ? "\\r" : 0;
                if (esc) bw_printf(&w, "  %s", esc);
                else if (ch >= 32 && ch < 127) bw_printf(&w, "   %c", ch);
                else bw_printf(&w, " %03o", ch);
            }
        } else if (fmt == 'x') {
            for (size_t i = 0; i < n; i += 2) bw_printf(&w, " %04x", p[i] | (i + 1 < n ? p[i + 1] << 8 : 0));
        } else if (fmt == 'b') {
            for (size_t i = 0; i < n; i++) bw_printf(&w, " %03o", p[i]);
        } else {
            for (size_t i = 0; i < n; i += 2) bw_printf(&w, " %06o", p[i] | (i + 1 < n ? p[i + 1] << 8 : 0));
        }
        bw_ch(&w, '\n');
    }
    if (mode && !xxd) { if (len) bw_printf(&w, "%08llx\n", (unsigned long long)len); }
    else if (!mode) bw_printf(&w, "%07llo\n", (unsigned long long)len);
    bw_flush(&w);
    kmfree(buf);
    return rc;
}
/* unix-tools: od as GNU's takes it, when one of its options is there (-t -A -j -N -w -d -s -i -l, --format= ...): -t TYPE
 * (a c d o u x; sizes 1 2 4 8 or C S I L; z adds the characters), -A d|o|x|n, -j SKIP, -N COUNT, -w[N], -v, and the old
 * letters (-b -c -o -x) among them.  The same output as GNU's od 9, lines that repeat folded into
 * "*" unless -v.  Without those options od is the one above, as before (it folds nothing). */
struct od_spec { char t; int size, z, fw; };
static int od_wants_gnu(int argc, char **argv)
{
    for (int i = 1; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (!strcmp(argv[i], "--")) return 0;
        if (argv[i][1] == '-') return 1;
        for (const char *q = argv[i] + 1; *q; q++) if (strchr("tAjNwdsil", *q)) return 1;
    }
    return 0;
}
static int od_type(struct od_spec *v, int *n, const char *t)
{
    static const char wid[4][4] = { { 4, 6, 11, 20 }, { 3, 6, 11, 22 }, { 3, 5, 10, 20 }, { 2, 4, 8, 16 } };   /* d o u x */
    while (*t) {
        struct od_spec x = { *t++, 1, 0, 3 };
        if (*n >= 16 || !strchr("acdoux", x.t)) return -1;
        if (strchr("doux", x.t)) {
            x.size = 4;
            if (*t >= '0' && *t <= '9') x.size = (int)kstrtoul(t, (char **)&t, 10);
            else if (*t == 'C') { x.size = 1; t++; } else if (*t == 'S') { x.size = 2; t++; }
            else if (*t == 'I') { x.size = 4; t++; } else if (*t == 'L') { x.size = 8; t++; }
            if (x.size != 1 && x.size != 2 && x.size != 4 && x.size != 8) return -1;
            x.fw = wid[strchr("doux", x.t) - "doux"][x.size == 1 ? 0 : x.size == 2 ? 1 : x.size == 4 ? 2 : 3];
        }
        if (*t == 'z') { x.z = 1; t++; }
        v[(*n)++] = x;
    }
    return 0;
}
static int od_num(const char *s, uint64_t *out)
{
    char *e;
    uint64_t v = kstrtoull(s, &e, 0);
    if (e == s) return -1;
    if (*e == 'b') { v *= 512; e++; } else if (*e == 'k' || *e == 'K') { v <<= 10; e++; } else if (*e == 'm' || *e == 'M') { v <<= 20; e++; }
    if (*e) return -1;
    *out = v;
    return 0;
}
static void od_field(struct bw *w, const struct od_spec *x, const uint8_t *p, int width)
{
    static const char *const nm[33] = { "nul", "soh", "stx", "etx", "eot", "enq", "ack", "bel", "bs", "ht", "nl", "vt", "ff", "cr",
                                        "so", "si", "dle", "dc1", "dc2", "dc3", "dc4", "nak", "syn", "etb", "can", "em", "sub",
                                        "esc", "fs", "gs", "rs", "us", "sp" };
    char t[32];
    uint64_t v = 0;
    for (int i = x->size - 1; i >= 0; i--) v = v << 8 | p[i];
    if (x->t == 'a') {
        uint8_t c = p[0] & 0x7F;
        if (c <= 32) strlcpy(t, nm[c], sizeof t);
        else if (c == 127) strlcpy(t, "del", sizeof t);
        else { t[0] = (char)c; t[1] = 0; }
    } else if (x->t == 'c') {
        uint8_t c = p[0];
        const char *esc = c == 0 ? "\\0" : c == 7 ? "\\a" : c == 8 ? "\\b" : c == 9 ? "\\t" : c == 10 ? "\\n" : c == 11 ? "\\v" : c == 12 ? "\\f" : c == 13 ? "\\r" : 0;
        if (esc) strlcpy(t, esc, sizeof t);
        else if (c >= 32 && c < 127) { t[0] = (char)c; t[1] = 0; }
        else ksnprintf(t, sizeof t, "%03o", c);
    } else if (x->t == 'x') ksnprintf(t, sizeof t, "%.*llx", x->fw, (unsigned long long)v);
    else if (x->t == 'o') ksnprintf(t, sizeof t, "%.*llo", x->fw, (unsigned long long)v);
    else if (x->t == 'u') ksnprintf(t, sizeof t, "%llu", (unsigned long long)v);
    else {
        int64_t sv = x->size == 8 ? (int64_t)v : (v >> (8 * x->size - 1)) & 1 ? (int64_t)v - ((int64_t)1 << (8 * x->size)) : (int64_t)v;
        ksnprintf(t, sizeof t, "%lld", (long long)sv);
    }
    bw_printf(w, "%*s", width, t);
}
static int od_gnu(int argc, char **argv)
{
    struct od_spec sp[16];
    int ns = 0, i, bad = 0, all = 0;
    char radix = 'o';
    uint64_t skip = 0, count = ~(uint64_t)0, width = 16;
    for (i = 1; i < argc && !bad; i++) {
        const char *a = argv[i];
        if (a[0] != '-' || !a[1]) break;
        if (!strcmp(a, "--")) { i++; break; }
        if (a[1] == '-') {
            const char *v = strchr(a, '=');
            size_t l = v ? (size_t)(v - a) : strlen(a);
            if (v) v++;
            if (l == 15 && !strncmp(a, "--address-radix", l) && v && strchr("doxn", v[0]) && v[0] && !v[1]) radix = v[0];
            else if (l == 8 && !strncmp(a, "--format", l) && v) bad = od_type(sp, &ns, v);
            else if (l == 12 && !strncmp(a, "--skip-bytes", l) && v) bad = od_num(v, &skip);
            else if (l == 12 && !strncmp(a, "--read-bytes", l) && v) bad = od_num(v, &count);
            else if (l == 7 && !strncmp(a, "--width", l)) bad = v ? od_num(v, &width) : (width = 32, 0);
            else if (!strcmp(a, "--output-duplicates")) all = 1;
            else { p_dprintf(2, "od: unrecognized option '%s'\n", a); return 1; }
            continue;
        }
        for (int k = 1; a[k] && !bad; k++) {
            char c = a[k];
            if (strchr("AtjNw", c)) {
                const char *v = a[k + 1] ? a + k + 1 : c != 'w' && i + 1 < argc ? argv[++i] : 0;
                if (!v && c != 'w') { p_dprintf(2, "od: option requires an argument -- '%c'\n", c); return 1; }
                if (c == 'A') { if (!strchr("doxn", v[0]) || !v[0] || v[1]) bad = -1; else radix = v[0]; }
                else if (c == 't') bad = od_type(sp, &ns, v);
                else if (c == 'j') bad = od_num(v, &skip);
                else if (c == 'N') bad = od_num(v, &count);
                else bad = v ? od_num(v, &width) : (width = 32, 0);
                break;
            }
            const char *old = c == 'b' ? "o1" : c == 'c' ? "c" : c == 'd' ? "u2" : c == 'o' ? "o2" : c == 's' ? "d2" : c == 'i' ? "d4" :
                              c == 'l' ? "d8" : c == 'x' ? "x2" : 0;
            if (old) bad = od_type(sp, &ns, old);
            else if (c == 'v') all = 1;
            else { p_dprintf(2, "od: invalid option -- '%c'\n", c); return 1; }
        }
    }
    if (bad) { p_dprintf(2, "od: invalid argument in %s\nUsage: od [-A d|o|x|n] [-t a|c|d|o|u|x[1248][z]]... [-j SKIP] [-N COUNT] [-w[N]] [-v] [FILE]...\n", argv[i - 1]); return 1; }
    if (!ns) od_type(sp, &ns, "o2");
    for (int k = 0; k < ns; k++) if (!width || width > 4096 || width % (uint64_t)sp[k].size) { p_dprintf(2, "od: the width must be a multiple of %d\n", sp[k].size); return 1; }
    char *buf;
    size_t len;
    int rc = slurp_files("od", argc, argv, i, &buf, &len);
    if (rc == 130) return 130;
    if (skip && skip >= len) { p_dprintf(2, "od: cannot skip past end of combined input\n"); kmfree(buf); return 1; }
    size_t from = skip < len ? (size_t)skip : len, to = count < len - from ? from + (size_t)count : len;
    int star = 0;
    int bw_ = (int)width, wpb = 0, aw = radix == 'x' ? 6 : radix == 'n' ? 0 : 7;
    for (int k = 0; k < ns; k++) if ((sp[k].fw + 1) * (bw_ / sp[k].size) > wpb) wpb = (sp[k].fw + 1) * (bw_ / sp[k].size);
    struct bw w = { .fd = 1 };
    uint8_t blk[4096 + 8];
    for (size_t off = from; off < to; off += (size_t)bw_) {
        int n = to - off < (size_t)bw_ ? (int)(to - off) : bw_;
        if (!all && off > from && n == bw_ && !memcmp(buf + off, buf + off - bw_, (size_t)bw_)) {   /* as the line before */
            if (!star) bw_str(&w, "*\n");
            star = 1;
            continue;
        }
        star = 0;
        memset(blk, 0, sizeof blk);
        memcpy(blk, buf + off, (size_t)n);
        for (int k = 0; k < ns; k++) {
            const struct od_spec *x = &sp[k];
            int fields = bw_ / x->size, used = (n + x->size - 1) / x->size, pad = wpb - (x->fw + 1) * fields, left = pad;
            if (!k && radix == 'o') bw_printf(&w, "%07llo", (unsigned long long)off);
            else if (!k && radix == 'd') bw_printf(&w, "%07llu", (unsigned long long)off);
            else if (!k && radix == 'x') bw_printf(&w, "%06llx", (unsigned long long)off);
            else bw_printf(&w, "%*s", aw, "");
            for (int f = 0; f < used; f++) {
                int next = pad * (fields - f - 1) / fields;
                od_field(&w, x, blk + f * x->size, x->fw + 1 + left - next);
                left = next;
            }
            if (x->z) {
                bw_printf(&w, "%*s  >", (fields - used) * (x->fw + 1) + pad * (fields - used) / fields, "");
                for (int b = 0; b < n; b++) bw_ch(&w, blk[b] >= 32 && blk[b] < 127 ? (char)blk[b] : '.');
                bw_ch(&w, '<');
            }
            bw_ch(&w, '\n');
        }
    }
    if (radix == 'o') bw_printf(&w, "%07llo\n", (unsigned long long)to);
    else if (radix == 'd') bw_printf(&w, "%07llu\n", (unsigned long long)to);
    else if (radix == 'x') bw_printf(&w, "%06llx\n", (unsigned long long)to);
    bw_flush(&w);
    kmfree(buf);
    return rc;
}
static int od_main(int argc, char **argv) { return od_wants_gnu(argc, argv) ? od_gnu(argc, argv) : dump_main(argc, argv, 0); }
static int hexdump_main(int argc, char **argv) { return dump_main(argc, argv, 1); }
static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static int base64_main(int argc, char **argv)
{
    int dec = 0, c, wrap = 76;
    struct cmd_opt o = {0};
    while ((c = cmd_getopt(&o, argc, argv, "dw:i")) != -1) {
        if (c == 'd') dec = 1; else if (c == 'w') wrap = (int)kstrtol(o.arg, 0, 10); else if (c != 'i') return 1;
    }
    char *buf;
    size_t len;
    int rc = slurp_files("base64", argc, argv, o.ind, &buf, &len);
    if (rc == 130) return 130;
    struct bw w = { .fd = 1 };
    if (dec) {
        uint32_t acc = 0;
        int bits = 0;
        for (size_t i = 0; i < len; i++) {
            const char *p = buf[i] ? strchr(b64, buf[i]) : 0;
            if (buf[i] == '=') break;
            if (!p) { if (k_isspace((uint8_t)buf[i])) continue; bw_flush(&w); p_dprintf(2, "base64: invalid input\n"); kmfree(buf); return 1; }
            acc = acc << 6 | (uint32_t)(p - b64);
            bits += 6;
            if (bits >= 8) { bits -= 8; bw_ch(&w, (char)(acc >> bits)); }
        }
    } else {
        int col = 0;
        for (size_t i = 0; i < len; i += 3) {
            uint32_t v = (uint32_t)(uint8_t)buf[i] << 16 | (i + 1 < len ? (uint32_t)(uint8_t)buf[i + 1] << 8 : 0) | (i + 2 < len ? (uint8_t)buf[i + 2] : 0);
            char q[4] = { b64[v >> 18], b64[v >> 12 & 63], i + 1 < len ? b64[v >> 6 & 63] : '=', i + 2 < len ? b64[v & 63] : '=' };
            for (int k = 0; k < 4; k++) { bw_ch(&w, q[k]); if (wrap && ++col == wrap) { bw_ch(&w, '\n'); col = 0; } }
        }
        if (col || !len) { if (len) bw_ch(&w, '\n'); }
    }
    bw_flush(&w);
    kmfree(buf);
    return rc;
}
static int sha256sum_main(int argc, char **argv)
{
    int rc = 0, nf = argc - 1;
    for (int k = 0; k < (nf ? nf : 1); k++) {
        const char *name = nf ? argv[1 + k] : "-";
        int fd = cmd_open_in("sha256sum", name);
        if (fd < 0) { rc = 1; continue; }
        struct sha256_ctx ctx;
        sha256_init(&ctx);
        size_t cap = 1u << 20;                            /* storage: 1 MiB reads, for disk images of many GB */
        char small[8192], *buf = kmalloc(cap);
        if (!buf) { buf = small; cap = sizeof small; }
        int stop = 0, bad = 0;
        for (;;) {
            ssize_t r = p_read(fd, buf, cap);
            if (r == -EINTR) { stop = 1; break; }
            if (r <= 0) { if (r < 0) { p_dprintf(2, "sha256sum: %s: %s\n", name, kstrerror((int)r)); rc = bad = 1; } break; }
            sha256_update(&ctx, buf, (size_t)r);
        }
        if (buf != small) kmfree(buf);
        if (stop) return 130;
        if (bad) { if (fd) p_close(fd); continue; }       /* a read error: no sum of half a file */
        uint8_t h[32];
        sha256_final(&ctx, h);
        char hex[65];
        for (int i = 0; i < 32; i++) ksnprintf(hex + 2 * i, 3, "%02x", h[i]);
        p_printf("%s  %s\n", hex, name);
        if (fd) p_close(fd);
    }
    return rc;
}

/* ---------------------------------------------------- diff, cmp, comm */
static int read_lines_of(const char *prog, const char *path, char **buf, struct lines *l)
{
    int fd = cmd_open_in(prog, path);
    if (fd < 0) return -1;
    size_t len;
    if (cmd_slurp(fd, buf, &len)) { if (fd) p_close(fd); return -1; }
    if (fd) p_close(fd);
    lines_split(l, *buf, len);
    return 0;
}
static int leq(struct lines *a, int i, struct lines *b, int j)
{
    return a->len[i] == b->len[j] && !memcmp(a->v[i], b->v[j], (size_t)a->len[i]);
}
/* Myers' O(ND) diff: an edit script as a sequence of (op, ai, bj) */
struct edit { char op; int a, b; };
static int myers(struct lines *A, struct lines *B, struct edit **out)
{
    int n = A->n, m = B->n, max = n + m;
    int off = max + 1;
    int *v = kzalloc(sizeof(int) * (size_t)(2 * max + 3));
    int **trace = kzalloc(sizeof(int *) * (size_t)(max + 2));
    int d, found = 0;
    for (d = 0; d <= max; d++) {
        trace[d] = kmalloc(sizeof(int) * (size_t)(2 * max + 3));
        memcpy(trace[d], v, sizeof(int) * (size_t)(2 * max + 3));
        for (int k = -d; k <= d; k += 2) {
            int x = (k == -d || (k != d && v[off + k - 1] < v[off + k + 1])) ? v[off + k + 1] : v[off + k - 1] + 1;
            int y = x - k;
            while (x < n && y < m && leq(A, x, B, y)) { x++; y++; }
            v[off + k] = x;
            if (x >= n && y >= m) { found = 1; break; }
        }
        if (found) break;
        if ((d & 63) == 63) task_yield();
    }
    /* backtrack */
    int cap = n + m + 1, ne = 0;
    struct edit *e = kmalloc(sizeof *e * (size_t)cap);
    int x = n, y = m;
    for (int dd = d; dd > 0; dd--) {
        int *vv = trace[dd];
        int k = x - y;
        int pk = (k == -dd || (k != dd && vv[off + k - 1] < vv[off + k + 1])) ? k + 1 : k - 1;
        int px = vv[off + pk], py = px - pk;
        while (x > px && y > py) { e[ne++] = (struct edit){ '=', x - 1, y - 1 }; x--; y--; }
        if (x == px) e[ne++] = (struct edit){ '+', x, y - 1 }, y--;
        else e[ne++] = (struct edit){ '-', x - 1, y }, x--;
    }
    while (x > 0 && y > 0) { e[ne++] = (struct edit){ '=', x - 1, y - 1 }; x--; y--; }
    for (int i = 0; i <= d && i <= max; i++) kmfree(trace[i]);
    kmfree(trace);
    kmfree(v);
    for (int i = 0; i < ne / 2; i++) { struct edit t = e[i]; e[i] = e[ne - 1 - i]; e[ne - 1 - i] = t; }
    *out = e;
    return ne;
}
static void range_str(char *t, int start, int count)   /* unified "start,count" */
{
    if (count == 1) ksnprintf(t, 24, "%d", start);
    else ksnprintf(t, 24, "%d,%d", count ? start : start - 1, count);
}
static int diff_main(int argc, char **argv)
{
    int uni = 0, ctx = 3, c, brief = 0;
    struct cmd_opt o = {0};
    while ((c = cmd_getopt(&o, argc, argv, "uU:q")) != -1) {
        if (c == 'u') uni = 1; else if (c == 'U') { uni = 1; ctx = (int)kstrtol(o.arg, 0, 10); } else if (c == 'q') brief = 1; else return 2;
    }
    if (argc - o.ind != 2) { p_dprintf(2, "diff: missing operand\n"); return 2; }
    char *ba = 0, *bb = 0;
    struct lines A = {0}, B = {0};
    if (read_lines_of("diff", argv[o.ind], &ba, &A) || read_lines_of("diff", argv[o.ind + 1], &bb, &B)) return 2;
    struct edit *e;
    int ne = myers(&A, &B, &e), differ = 0;
    for (int i = 0; i < ne; i++) if (e[i].op != '=') differ = 1;
    struct bw w = { .fd = 1 };
    if (differ && brief) bw_printf(&w, "Files %s and %s differ\n", argv[o.ind], argv[o.ind + 1]);
    else if (differ && uni) {
        bw_printf(&w, "--- %s\n+++ %s\n", argv[o.ind], argv[o.ind + 1]);
        int i = 0;
        while (i < ne) {
            while (i < ne && e[i].op == '=') i++;
            if (i >= ne) break;
            int s = i - ctx < 0 ? 0 : i - ctx, end = i;
            /* extend the hunk while changes are within 2*ctx */
            for (;;) {
                while (end < ne && e[end].op != '=') end++;
                int k = end;
                while (k < ne && e[k].op == '=' && k - end < 2 * ctx) k++;
                if (k < ne && e[k].op != '=' ) { end = k; continue; }
                break;
            }
            int stop = end + ctx > ne ? ne : end + ctx;
            int a0 = -1, b0 = -1, ac = 0, bcn = 0;
            for (int k = s; k < stop; k++) {
                if (e[k].op != '+') { if (a0 < 0) a0 = e[k].a; ac++; }
                if (e[k].op != '-') { if (b0 < 0) b0 = e[k].b; bcn++; }
            }
            if (a0 < 0) { a0 = s < ne ? (e[s].op == '+' ? e[s].a : e[s].a) : A.n; }
            if (b0 < 0) { b0 = e[s].op == '-' ? e[s].b : e[s].b; }
            char ra[24], rb[24];
            range_str(ra, a0 + 1, ac);
            range_str(rb, b0 + 1, bcn);
            bw_printf(&w, "@@ -%s +%s @@\n", ra, rb);
            for (int k = s; k < stop; k++) {
                if (e[k].op == '=') { bw_ch(&w, ' '); bw_put(&w, A.v[e[k].a], (size_t)A.len[e[k].a]); }
                else if (e[k].op == '-') { bw_ch(&w, '-'); bw_put(&w, A.v[e[k].a], (size_t)A.len[e[k].a]); }
                else { bw_ch(&w, '+'); bw_put(&w, B.v[e[k].b], (size_t)B.len[e[k].b]); }
                bw_ch(&w, '\n');
            }
            i = stop;
        }
    } else if (differ) {
        int i = 0;
        while (i < ne) {
            if (e[i].op == '=') { i++; continue; }
            int s = i, nd = 0, na = 0;
            while (i < ne && e[i].op != '=') { if (e[i].op == '-') nd++; else na++; i++; }
            int a1 = -1, b1 = -1;
            for (int k = s; k < i; k++) { if (e[k].op == '-' && a1 < 0) a1 = e[k].a; if (e[k].op == '+' && b1 < 0) b1 = e[k].b; }
            int abefore = a1 >= 0 ? a1 : e[s].a, bbefore = b1 >= 0 ? b1 : e[s].b;
            char ra[24], rb[24];
            if (nd) { if (nd == 1) ksnprintf(ra, sizeof ra, "%d", a1 + 1); else ksnprintf(ra, sizeof ra, "%d,%d", a1 + 1, a1 + nd); }
            else ksnprintf(ra, sizeof ra, "%d", abefore);
            if (na) { if (na == 1) ksnprintf(rb, sizeof rb, "%d", b1 + 1); else ksnprintf(rb, sizeof rb, "%d,%d", b1 + 1, b1 + na); }
            else ksnprintf(rb, sizeof rb, "%d", bbefore);
            bw_printf(&w, "%s%c%s\n", ra, nd && na ? 'c' : nd ? 'd' : 'a', rb);
            for (int k = s; k < i; k++) if (e[k].op == '-') { bw_str(&w, "< "); bw_put(&w, A.v[e[k].a], (size_t)A.len[e[k].a]); bw_ch(&w, '\n'); }
            if (nd && na) bw_str(&w, "---\n");
            for (int k = s; k < i; k++) if (e[k].op == '+') { bw_str(&w, "> "); bw_put(&w, B.v[e[k].b], (size_t)B.len[e[k].b]); bw_ch(&w, '\n'); }
        }
    }
    bw_flush(&w);
    kmfree(e);
    lines_free(&A); lines_free(&B);
    kmfree(ba); kmfree(bb);
    return differ;
}
static int cmp_main(int argc, char **argv)
{
    int silent = 0, c;
    struct cmd_opt o = {0};
    while ((c = cmd_getopt(&o, argc, argv, "s")) != -1) { if (c == 's') silent = 1; else return 2; }
    if (argc - o.ind < 2) { p_dprintf(2, "cmp: missing operand\n"); return 2; }
    char *a, *b;
    size_t al, bl;
    int fa = cmd_open_in("cmp", argv[o.ind]), fb = cmd_open_in("cmp", argv[o.ind + 1]);
    if (fa < 0 || fb < 0 || cmd_slurp(fa, &a, &al) || cmd_slurp(fb, &b, &bl)) return 2;
    size_t n = al < bl ? al : bl, line = 1;
    for (size_t i = 0; i < n; i++) {
        if (a[i] != b[i]) {
            if (!silent) p_printf("%s %s differ: char %llu, line %llu\n", argv[o.ind], argv[o.ind + 1], (unsigned long long)i + 1, (unsigned long long)line);
            return 1;
        }
        if (a[i] == '\n') line++;
    }
    if (al != bl) { if (!silent) p_dprintf(2, "cmp: EOF on %s after byte %llu\n", al < bl ? argv[o.ind] : argv[o.ind + 1], (unsigned long long)n); return 1; }
    return 0;
}
static int comm_main(int argc, char **argv)
{
    int s1 = 0, s2 = 0, s3 = 0, c;
    struct cmd_opt o = {0};
    while ((c = cmd_getopt(&o, argc, argv, "123")) != -1) { if (c == '1') s1 = 1; else if (c == '2') s2 = 1; else if (c == '3') s3 = 1; else return 1; }
    if (argc - o.ind != 2) { p_dprintf(2, "comm: missing operand\n"); return 1; }
    char *ba, *bb;
    struct lines A = {0}, B = {0};
    if (read_lines_of("comm", argv[o.ind], &ba, &A) || read_lines_of("comm", argv[o.ind + 1], &bb, &B)) return 1;
    struct bw w = { .fd = 1 };
    int i = 0, j = 0;
    while (i < A.n || j < B.n) {
        int r = i >= A.n ? 1 : j >= B.n ? -1 : str_cmp(A.v[i], A.len[i], B.v[j], B.len[j], 0);
        if (r < 0) { if (!s1) { bw_put(&w, A.v[i], (size_t)A.len[i]); bw_ch(&w, '\n'); } i++; }
        else if (r > 0) { if (!s2) { if (!s1) bw_ch(&w, '\t'); bw_put(&w, B.v[j], (size_t)B.len[j]); bw_ch(&w, '\n'); } j++; }
        else { if (!s3) { if (!s1) bw_ch(&w, '\t'); if (!s2) bw_ch(&w, '\t'); bw_put(&w, A.v[i], (size_t)A.len[i]); bw_ch(&w, '\n'); } i++; j++; }
    }
    bw_flush(&w);
    return 0;
}
static int more_main(int argc, char **argv)
{
    char *buf;
    size_t len;
    int rc = slurp_files("more", argc, argv, 1, &buf, &len);
    if (rc == 130) return 130;
    int rows = 24, cols = 80;
    if (!p_isatty(1) || p_winsize(1, &rows, &cols)) { p_write(1, buf, len); kmfree(buf); return rc; }
    int tty = p_open_tty();
    struct p_termios save, raw;
    if (tty >= 0 && !p_tcgetattr(tty, &save)) { raw = save; raw.flags &= ~(uint32_t)(P_ICANON | P_ECHO); raw.vmin = 1; p_tcsetattr(tty, &raw); }
    size_t pos = 0;
    int page = rows - 1;
    while (pos < len) {
        int shown = 0;
        while (pos < len && shown < page) {
            char *e = memchr(buf + pos, '\n', len - pos);
            size_t l = e ? (size_t)(e - buf - (long)pos) + 1 : len - pos;
            p_write(1, buf + pos, l);
            pos += l;
            shown++;
        }
        if (pos >= len) break;
        p_dprintf(1, "\033[7m--More--(%d%%)\033[0m", (int)(pos * 100 / len));
        char k = 'q';
        if (tty < 0 || p_read(tty, &k, 1) <= 0) k = 'q';
        p_write(1, "\r\033[K", 4);
        if (k == 'q' || k == 'Q') break;
        page = k == '\n' || k == '\r' ? 1 : rows - 1;
    }
    if (tty >= 0) { p_tcsetattr(tty, &save); p_close(tty); }
    kmfree(buf);
    return rc;
}

static const struct proc_prog text_progs[] = {
    { "head", head_main, "output the first part of files", "Usage: head [-n N] [-c N] [FILE]...\n" },
    { "tail", tail_main, "output the last part of files", "Usage: tail [-n [+]N] [-c [+]N] [FILE]...\n" },
    { "wc", wc_main, "count lines, words and bytes", "Usage: wc [-lwcm] [FILE]...\n" },
    { "sort", sort_main, "sort lines of text", "Usage: sort [-rnuf] [-t SEP] [-k F1[,F2]] [-o FILE] [FILE]...\n" },
    { "uniq", uniq_main, "report or omit repeated lines", "Usage: uniq [-cdui] [INPUT]\n" },
    { "cut", cut_main, "remove sections from each line", "Usage: cut -f LIST [-d DELIM] [-s] | -c LIST [FILE]...\n" },
    { "paste", paste_main, "merge lines of files", "Usage: paste [-s] [-d LIST] [FILE]...\n" },
    { "tr", tr_main, "translate or delete characters", "Usage: tr [-cds] SET1 [SET2]\n" },
    { "grep", grep_main, "print lines that match patterns", "Usage: grep [-ivnclLrEFwoqHhs] [-A N] [-B N] [-C N] [-e PATTERN] PATTERN [FILE]...\n" },
    { "sed", sed_main, "stream editor", "Usage: sed [-n] [-E] [-i] [-e script] [script] [FILE]...\nCommands: s/re/rep/[gpNI] p d q = a i c y h H g G x n N { }\n" },
    { "tee", tee_main, "copy input to files and output", "Usage: tee [-a] [FILE]...\n" },
    { "xargs", xargs_main, "build command lines from input", "Usage: xargs [-0] [-n N] [-I REPL] [COMMAND [ARG]...]\n" },
    { "seq", seq_main, "print a sequence of numbers", "Usage: seq [-s SEP] [-w] [FIRST [INCREMENT]] LAST\n" },
    { "yes", yes_main, "output a string repeatedly", "Usage: yes [STRING]...\n" },
    { "expr", expr_main, "evaluate expressions", "Usage: expr EXPRESSION\n" },
    { "rev", rev_main, "reverse lines characterwise", 0 },
    { "fold", fold_main, "wrap lines to a width", "Usage: fold [-s] [-w WIDTH] [FILE]...\n" },
    { "nl", nl_main, "number lines", 0 },
    { "od", od_main, "dump files in octal and other formats", "Usage: od [-c | -x | -o | -b] [FILE]...\n"
      "       od [-A d|o|x|n] [-t a|c|d|o|u|x[1248][z]]... [-j SKIP] [-N COUNT] [-w[N]] [-v] [FILE]...\n" },
    { "hexdump", hexdump_main, "display file contents in hexadecimal", "Usage: hexdump [-C] [FILE]...\n" },
    { "xxd", hexdump_main, "make a hex dump", 0 },
    { "base64", base64_main, "base64 encode/decode", "Usage: base64 [-d] [-w COLS] [FILE]\n" },
    { "sha256sum", sha256sum_main, "compute SHA-256 checksums", 0 },
    { "diff", diff_main, "compare files line by line", "Usage: diff [-u] [-q] FILE1 FILE2\n" },
    { "cmp", cmp_main, "compare two files byte by byte", 0 },
    { "comm", comm_main, "compare two sorted files", "Usage: comm [-123] FILE1 FILE2\n" },
    { "more", more_main, "a pager", 0 },
};
void cmd_text_register(void)
{
    for (unsigned i = 0; i < sizeof text_progs / sizeof text_progs[0]; i++) proc_register(&text_progs[i]);
}
