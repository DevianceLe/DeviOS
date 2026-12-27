/* sh_builtin.c -- the shell's built-in commands, test/[, echo and printf
 * (also registered as /bin programs), and sh_register. */
#include "sh.h"

static int bi_colon(struct sh *sh, int argc, char **argv) { (void)sh; (void)argc; (void)argv; return 0; }
static int bi_false(struct sh *sh, int argc, char **argv) { (void)sh; (void)argc; (void)argv; return 1; }

/* ------------------------------------------------------------------ echo */
static int put_escape(struct bw *w, const char *s, int *stop)
{
    /* dash/XSI echo escapes; returns chars consumed after the backslash */
    switch (s[0]) {
    case 'a': bw_ch(w, 7); return 1;
    case 'b': bw_ch(w, 8); return 1;
    case 'c': *stop = 1; return 1;
    case 'e': bw_ch(w, 27); return 1;
    case 'f': bw_ch(w, 12); return 1;
    case 'n': bw_ch(w, '\n'); return 1;
    case 'r': bw_ch(w, '\r'); return 1;
    case 't': bw_ch(w, '\t'); return 1;
    case 'v': bw_ch(w, 11); return 1;
    case '\\': bw_ch(w, '\\'); return 1;
    case '0': {
        int v = 0, k = 1;
        while (k < 4 && s[k] >= '0' && s[k] <= '7') v = v * 8 + (s[k++] - '0');
        bw_ch(w, (char)v);
        return k; }
    }
    bw_ch(w, '\\');
    return 0;
}
int sh_echo(int argc, char **argv)
{
    /* bash/GNU/BusyBox echo: options -n -e -E (combinable, e.g. -ne); escapes
     * only with -e */
    struct bw w = { .fd = 1 };
    int i = 1, nl = 1, esc = 0, stop = 0;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        const char *o = argv[i] + 1;
        while (*o == 'n' || *o == 'e' || *o == 'E') o++;
        if (*o) break;
        for (o = argv[i] + 1; *o; o++) { if (*o == 'n') nl = 0; else if (*o == 'e') esc = 1; else esc = 0; }
    }
    int first = i;
    for (; i < argc && !stop; i++) {
        if (i > first) bw_ch(&w, ' ');
        for (const char *s = argv[i]; *s && !stop; s++) {
            if (esc && *s == '\\' && s[1]) { s += put_escape(&w, s + 1, &stop); continue; }
            bw_ch(&w, *s);
        }
    }
    if (nl && !stop) bw_ch(&w, '\n');
    return bw_flush(&w) ? 1 : 0;
}
static int bi_echo(struct sh *sh, int argc, char **argv) { (void)sh; return sh_echo(argc, argv); }

/* ---------------------------------------------------------------- printf */
static int pf_err;
static long long pf_num(const char *s, const char *prog)
{
    if (!s) return 0;
    if (s[0] == '\'' || s[0] == '"') { uint32_t cp; return s[1] ? (utf8_decode(s + 1, strlen(s + 1), &cp) > 0 ? (long long)cp : (uint8_t)s[1]) : 0; }
    char *e;
    long long v = kstrtoll(s, &e, 0);
    if (*e || e == s) { p_dprintf(2, "%s: %s: %s\n", prog, s, e == s ? "expected numeric value" : "value not completely converted"); pf_err = 1; }
    return v;
}
/* %f etc. without floating point: parse the decimal into a scaled integer */
static void pf_fixed(struct bw *w, const char *s, int prec, const char *flags, int width)
{
    if (prec < 0) prec = 6;
    if (prec > 9) prec = 9;
    int neg = 0;
    while (*s == ' ') s++;
    if (*s == '-') { neg = 1; s++; } else if (*s == '+') s++;
    unsigned long long ip = 0, fp = 0, scale = 1;
    for (int i = 0; i < prec; i++) scale *= 10;
    while (k_isdigit((uint8_t)*s)) ip = ip * 10 + (unsigned)(*s++ - '0');
    int roundup = 0;
    if (*s == '.') {
        s++;
        unsigned long long m = scale / 10;
        int k = 0;
        while (k_isdigit((uint8_t)*s)) {
            if (k < prec) { fp += (unsigned)(*s - '0') * m; m /= 10; }
            else if (k == prec) roundup = *s >= '5';
            k++;
            s++;
        }
    }
    if (roundup) { fp++; if (fp >= scale) { fp = 0; ip++; } }
    char t[64];
    int n;
    if (prec) n = ksnprintf(t, sizeof t, "%s%s%llu.%0*llu", neg ? "-" : strchr(flags, '+') ? "+" : "", "", ip, prec, fp);
    else n = ksnprintf(t, sizeof t, "%s%llu", neg ? "-" : "", ip);
    int pad = width - n;
    if (!strchr(flags, '-')) while (pad-- > 0) bw_ch(w, strchr(flags, '0') ? '0' : ' ');
    bw_str(w, t);
    if (strchr(flags, '-')) while (pad-- > 0) bw_ch(w, ' ');
}
int sh_printf(int argc, char **argv)
{
    if (argc < 2) { p_dprintf(2, "printf: usage: printf format [arg ...]\n"); return 2; }
    struct bw w = { .fd = 1 };
    const char *fmt = argv[1];
    int ai = 2, stop = 0;
    pf_err = 0;
    do {
        int used = 0;
        for (const char *f = fmt; *f && !stop; f++) {
            if (*f == '\\') { if (f[1]) f += put_escape(&w, f + 1, &stop); else bw_ch(&w, '\\'); continue; }
            if (*f != '%') { bw_ch(&w, *f); continue; }
            if (f[1] == '%') { bw_ch(&w, '%'); f++; continue; }
            char spec[32];
            int sl = 0;
            spec[sl++] = '%';
            f++;
            char flags[8];
            int fl = 0;
            while (*f && strchr("-+ #0", *f)) { if (fl < 7) flags[fl++] = *f; if (sl < 20) spec[sl++] = *f; f++; }
            flags[fl] = 0;
            int width = 0, prec = -1;
            if (*f == '*') { width = (int)pf_num(ai < argc ? argv[ai++] : 0, "printf"); used = 1; f++; sl += ksnprintf(spec + sl, sizeof spec - (size_t)sl, "%d", width); }
            else while (k_isdigit((uint8_t)*f)) { width = width * 10 + (*f - '0'); if (sl < 24) spec[sl++] = *f; f++; }
            if (*f == '.') {
                f++;
                prec = 0;
                if (*f == '*') { prec = (int)pf_num(ai < argc ? argv[ai++] : 0, "printf"); used = 1; f++; }
                else while (k_isdigit((uint8_t)*f)) prec = prec * 10 + (*f++ - '0');
                sl += ksnprintf(spec + sl, sizeof spec - (size_t)sl, ".%d", prec);
            }
            while (*f == 'l' || *f == 'h' || *f == 'j' || *f == 'z' || *f == 't' || *f == 'L') f++;
            char c = *f;
            if (!c) { p_dprintf(2, "printf: %%: invalid directive\n"); bw_flush(&w); return 1; }
            const char *arg = ai < argc ? argv[ai++] : 0;
            if (arg) used = 1;
            char out[512];
            switch (c) {
            case 'd': case 'i': {
                spec[sl++] = 'l'; spec[sl++] = 'l'; spec[sl++] = 'd'; spec[sl] = 0;
                ksnprintf(out, sizeof out, spec, pf_num(arg, "printf"));
                bw_str(&w, out);
                break; }
            case 'u': case 'x': case 'X': case 'o': {
                spec[sl++] = 'l'; spec[sl++] = 'l'; spec[sl++] = c; spec[sl] = 0;
                ksnprintf(out, sizeof out, spec, (unsigned long long)pf_num(arg, "printf"));
                bw_str(&w, out);
                break; }
            case 'c':
                spec[sl++] = 'c'; spec[sl] = 0;
                if (arg && *arg) { ksnprintf(out, sizeof out, spec, arg[0]); bw_str(&w, out); }
                else if (width > 1) { for (int k = 1; k < width; k++) bw_ch(&w, ' '); }
                break;
            case 's': case 'b': {
                const char *s = arg ? arg : "";
                struct bw tmp = { .fd = -1 };
                char *conv = 0;
                if (c == 'b') {
                    struct sbuf b = {0};
                    for (const char *q = s; *q && !stop; q++) {
                        if (*q == '\\' && q[1]) {
                            struct bw one = { .fd = -1 };
                            int k;
                            if (q[1] == '0' || (q[1] >= '1' && q[1] <= '7')) {
                                int v = 0; k = q[1] == '0' ? 2 : 1; int lim = k + 3;
                                while (k < lim && q[k] >= '0' && q[k] <= '7') v = v * 8 + (q[k++] - '0');
                                sb_ch(&b, (char)v);
                                q += k - 1;
                                continue;
                            }
                            k = put_escape(&one, q + 1, &stop);
                            sb_add(&b, one.buf, one.n);
                            q += k;
                            continue;
                        }
                        sb_ch(&b, *q);
                    }
                    conv = sb_take(&b);
                    s = conv;
                }
                (void)tmp;
                int len = (int)strlen(s);
                if (prec >= 0 && prec < len) len = prec;
                int pad = width - len;
                int left = strchr(flags, '-') != 0;
                if (!left) while (pad-- > 0) bw_ch(&w, ' ');
                bw_put(&w, s, (size_t)len);
                if (left) while (pad-- > 0) bw_ch(&w, ' ');
                kmfree(conv);
                break; }
            case 'f': case 'F': case 'e': case 'g': case 'G': case 'E':
                pf_fixed(&w, arg ? arg : "0", prec, flags, width);
                break;
            default:
                p_dprintf(2, "printf: %%%c: invalid directive\n", c);
                bw_flush(&w);
                return 1;
            }
        }
        if (!used) break;
    } while (ai < argc && !stop);
    bw_flush(&w);
    return pf_err;
}
static int bi_printf(struct sh *sh, int argc, char **argv) { (void)sh; return sh_printf(argc, argv); }

/* ------------------------------------------------------------------ test */
struct tst { char **a; int n, i; const char *name; int err; };
static int t_expr(struct tst *t);
static int t_unary(const char *op, const char *arg)
{
    struct vfs_stat st;
    if (!strcmp(op, "-n")) return arg[0] != 0;
    if (!strcmp(op, "-z")) return arg[0] == 0;
    if (!strcmp(op, "-t")) { long fd = kstrtol(arg, 0, 10); return p_isatty((int)fd); }
    if (!strcmp(op, "-h") || !strcmp(op, "-L")) return !p_lstat(arg, &st) && S_ISLNK(st.mode);
    if (p_stat(arg, &st)) return 0;
    switch (op[1]) {
    case 'e': return 1;
    case 'f': return S_ISREG(st.mode);
    case 'd': return S_ISDIR(st.mode);
    case 'b': return S_ISBLK(st.mode);
    case 'c': return S_ISCHR(st.mode);
    case 'p': return S_ISFIFO(st.mode);
    case 'S': return (st.mode & S_IFMT) == S_IFSOCK;
    case 's': return st.size > 0;
    case 'r': return (st.mode & 0444) != 0;
    case 'w': return (st.mode & 0222) != 0;
    case 'x': return (st.mode & 0111) != 0;
    case 'u': return (st.mode & 04000) != 0;
    case 'g': return (st.mode & 02000) != 0;
    case 'k': return (st.mode & 01000) != 0;
    case 'O': case 'G': return 1;
    }
    return 0;
}
static int is_unary_op(const char *s)
{
    return s[0] == '-' && s[1] && !s[2] && strchr("nztebcdfghkLprsSuwxOG", s[1]);
}
static int is_binary_op(const char *s)
{
    static const char *const ops[] = { "=", "!=", "==", "<", ">", "-eq", "-ne", "-lt", "-le", "-gt", "-ge", "-nt", "-ot", "-ef", 0 };
    for (int i = 0; ops[i]; i++) if (!strcmp(s, ops[i])) return 1;
    return 0;
}
static long long t_int(struct tst *t, const char *s)
{
    char *e;
    const char *p = s;
    while (*p == ' ' || *p == '\t') p++;
    long long v = kstrtoll(p, &e, 10);
    while (*e == ' ' || *e == '\t') e++;
    if (*e || e == p) { p_dprintf(2, "%s: %s: Illegal number\n", t->name, s); t->err = 1; }   /* dash: "sh: 1: test: Illegal number: x" */
    return v;
}
static int t_binary(struct tst *t, const char *a, const char *op, const char *b)
{
    if (!strcmp(op, "=") || !strcmp(op, "==")) return !strcmp(a, b);
    if (!strcmp(op, "!=")) return strcmp(a, b) != 0;
    if (!strcmp(op, "<")) return strcmp(a, b) < 0;
    if (!strcmp(op, ">")) return strcmp(a, b) > 0;
    if (op[1] == 'n' || op[1] == 'o' || (op[1] == 'e' && op[2] == 'f')) {
        struct vfs_stat sa, sb;
        int ea = p_stat(a, &sa), eb = p_stat(b, &sb);
        if (!strcmp(op, "-nt")) return !ea && (eb || sa.mtime > sb.mtime);
        if (!strcmp(op, "-ot")) return !eb && (ea || sa.mtime < sb.mtime);
        if (!strcmp(op, "-ef")) return !ea && !eb && sa.ino == sb.ino && sa.dev == sb.dev;
    }
    long long x = t_int(t, a), y = t_int(t, b);
    if (!strcmp(op, "-eq")) return x == y;
    if (!strcmp(op, "-ne")) return x != y;
    if (!strcmp(op, "-lt")) return x < y;
    if (!strcmp(op, "-le")) return x <= y;
    if (!strcmp(op, "-gt")) return x > y;
    if (!strcmp(op, "-ge")) return x >= y;
    return 0;
}
static int t_primary(struct tst *t)
{
    if (t->i >= t->n) { p_dprintf(2, "%s: argument expected\n", t->name); t->err = 1; return 0; }
    const char *a = t->a[t->i];
    if (!strcmp(a, "!")) { t->i++; return !t_primary(t); }
    if (!strcmp(a, "(") ) {
        t->i++;
        int r = t_expr(t);
        if (t->i >= t->n || strcmp(t->a[t->i], ")")) { p_dprintf(2, "%s: closing paren expected\n", t->name); t->err = 1; return 0; }
        t->i++;
        return r;
    }
    if (t->i + 2 < t->n + 0 && is_binary_op(t->a[t->i + 1])) {
        int r = t_binary(t, a, t->a[t->i + 1], t->a[t->i + 2]);
        t->i += 3;
        return r;
    }
    if (t->i + 2 == t->n && is_binary_op(t->a[t->i + 1])) {
        p_dprintf(2, "%s: argument expected\n", t->name); t->err = 1; return 0;
    }
    if (is_unary_op(a) && t->i + 1 < t->n) {
        int r = t_unary(a, t->a[t->i + 1]);
        t->i += 2;
        return r;
    }
    t->i++;
    return a[0] != 0;
}
static int t_and(struct tst *t)
{
    int r = t_primary(t);
    while (t->i < t->n && !strcmp(t->a[t->i], "-a")) { t->i++; int s = t_primary(t); r = r && s; }
    return r;
}
static int t_expr(struct tst *t)
{
    int r = t_and(t);
    while (t->i < t->n && !strcmp(t->a[t->i], "-o")) { t->i++; int s = t_and(t); r = r || s; }
    return r;
}
int sh_test(int argc, char **argv, const char *name)
{
    struct tst t = { .a = argv + 1, .n = argc - 1, .name = name };
    if (!strcmp(name, "[")) {
        if (argc < 2 || strcmp(argv[argc - 1], "]")) { p_dprintf(2, "[: missing ]\n"); return 2; }
        t.n--;
    }
    int n = t.n, r;
    char **a = t.a;
    /* POSIX: decide by the number of arguments */
    if (n == 0) return 1;
    if (n == 1) return a[0][0] ? 0 : 1;
    if (n == 2) {
        if (!strcmp(a[0], "!")) return a[1][0] ? 1 : 0;
        if (is_unary_op(a[0])) return t_unary(a[0], a[1]) ? 0 : 1;
        p_dprintf(2, "%s: %s: unexpected operator\n", name, a[0]);
        return 2;
    }
    if (n == 3 && is_binary_op(a[1])) { r = t_binary(&t, a[0], a[1], a[2]); return t.err ? 2 : !r; }
    if (n == 3 && !strcmp(a[0], "!")) { r = t_unary(a[1], a[2]); if (!is_unary_op(a[1])) r = a[2][0] != 0 && 0; }
    r = t_expr(&t);
    if (!t.err && t.i < t.n) { p_dprintf(2, "%s: %s: unexpected operator\n", name, t.a[t.i]); return 2; }
    return t.err ? 2 : !r;
}
static int bi_test(struct sh *sh, int argc, char **argv) { (void)sh; return sh_test(argc, argv, argv[0]); }

/* ------------------------------------------------------------ cd and co */
static int bi_cd(struct sh *sh, int argc, char **argv)
{
    int i = 1, print = 0;
    while (i < argc && (!strcmp(argv[i], "-L") || !strcmp(argv[i], "-P"))) i++;
    const char *dir = i < argc ? argv[i] : sh_getvar(sh, "HOME");
    if (!dir) { sh_err(sh, "cd: HOME not set"); return 1; }
    if (!strcmp(dir, "-")) { dir = sh_getvar(sh, "OLDPWD"); print = 1; if (!dir) { sh_err(sh, "cd: OLDPWD not set"); return 1; } }
    char old[VFS_PATH_MAX], target[VFS_PATH_MAX * 2];
    p_getcwd(old, sizeof old);
    int e = -ENOENT;
    const char *cdpath = sh_getvar(sh, "CDPATH");
    if (dir[0] != '/' && dir[0] != '.' && cdpath && *cdpath) {
        for (const char *s = cdpath; ; ) {
            const char *c = strchr(s, ':');
            int l = c ? (int)(c - s) : (int)strlen(s);
            if (l) ksnprintf(target, sizeof target, "%.*s/%s", l, s, dir);
            else ksnprintf(target, sizeof target, "%s", dir);
            if (!(e = p_chdir(target))) { print = l > 0; break; }
            if (!c) break;
            s = c + 1;
        }
    }
    if (e) e = p_chdir(dir);
    if (e) { sh_err(sh, "cd: can't cd to %s", dir); return 2; }
    char cwd[VFS_PATH_MAX];
    p_getcwd(cwd, sizeof cwd);
    sh_setvar(sh, "OLDPWD", old, V_EXPORT);
    sh_setvar(sh, "PWD", cwd, V_EXPORT);
    if (print) p_printf("%s\n", cwd);
    return 0;
}
static int bi_pwd(struct sh *sh, int argc, char **argv)
{
    (void)sh; (void)argc; (void)argv;
    char cwd[VFS_PATH_MAX];
    p_getcwd(cwd, sizeof cwd);
    p_printf("%s\n", cwd);
    return 0;
}
/* 'quoted' for set/export -p output */
static void put_quoted(struct bw *w, const char *s)
{
    int plain = *s != 0;
    for (const char *q = s; *q; q++) if (!(k_isalnum((uint8_t)*q) || strchr("_/.-+,:@%", *q))) plain = 0;
    if (plain) { bw_str(w, s); return; }
    bw_ch(w, '\'');
    for (; *s; s++) { if (*s == '\'') bw_str(w, "'\\''"); else bw_ch(w, *s); }
    bw_ch(w, '\'');
}
static int var_cmp(const void *a, const void *b) { return strcmp((*(struct sh_var *const *)a)->name, (*(struct sh_var *const *)b)->name); }
static void list_vars(struct sh *sh, int need, const char *prefix)
{
    int n = 0;
    for (struct sh_var *v = sh->vars; v; v = v->next) n++;
    struct sh_var **a = kmalloc(sizeof(*a) * (size_t)(n + 1));
    n = 0;
    for (struct sh_var *v = sh->vars; v; v = v->next) if (!need || (v->flags & need)) a[n++] = v;
    kqsort(a, (size_t)n, sizeof(*a), var_cmp);
    struct bw w = { .fd = 1 };
    for (int i = 0; i < n; i++) {
        if (prefix) bw_str(&w, prefix);
        bw_str(&w, a[i]->name);
        if (a[i]->val) { bw_ch(&w, '='); put_quoted(&w, a[i]->val); }
        bw_ch(&w, '\n');
    }
    bw_flush(&w);
    kmfree(a);
}
static int export_like(struct sh *sh, int argc, char **argv, int flag, const char *what)
{
    int i = 1;
    if (i < argc && !strcmp(argv[i], "-p")) i++;
    if (i >= argc) { list_vars(sh, flag, flag == V_EXPORT ? "export " : "readonly "); return 0; }
    int rc = 0;
    for (; i < argc; i++) {
        char *eq = strchr(argv[i], '=');
        int nl = eq ? (int)(eq - argv[i]) : (int)strlen(argv[i]);
        if (!sh_valid_name(argv[i], nl)) { sh_err(sh, "%s: %s: bad variable name", what, argv[i]); rc = 2; if (!sh->interactive) sh_exit(sh, 2); continue; }
        char name[128];
        if (nl >= (int)sizeof name) nl = sizeof name - 1;
        memcpy(name, argv[i], (size_t)nl);
        name[nl] = 0;
        if (sh_setvar(sh, name, eq ? eq + 1 : 0, flag) < 0) { sh_err(sh, "%s: is read only", name); rc = 2; if (!sh->interactive) sh_exit(sh, 2); }
    }
    return rc;
}
static int bi_export(struct sh *sh, int argc, char **argv) { return export_like(sh, argc, argv, V_EXPORT, "export"); }
static int bi_readonly(struct sh *sh, int argc, char **argv) { return export_like(sh, argc, argv, V_READONLY, "readonly"); }
static int bi_local(struct sh *sh, int argc, char **argv)
{
    if (!sh->func_depth) { sh_err(sh, "local: not in a function"); return 2; }
    for (int i = 1; i < argc; i++) {
        char *eq = strchr(argv[i], '=');
        if (eq) *eq = 0;
        sh_local(sh, argv[i]);
        if (eq) { sh_setvar(sh, argv[i], eq + 1, 0); *eq = '='; }
    }
    return 0;
}
static int bi_unset(struct sh *sh, int argc, char **argv)
{
    int i = 1, funcs = 0;
    for (; i < argc && argv[i][0] == '-'; i++) {
        if (!strcmp(argv[i], "-f")) funcs = 1;
        else if (!strcmp(argv[i], "-v")) funcs = 0;
        else break;
    }
    int rc = 0;
    for (; i < argc; i++) {
        if (funcs) {
            for (struct sh_func **pp = &sh->funcs; *pp; pp = &(*pp)->next)
                if (!strcmp((*pp)->name, argv[i])) {
                    struct sh_func *f = *pp;
                    *pp = f->next;
                    kmfree(f->name); sh_node_free(f->body); kmfree(f);
                    break;
                }
            continue;
        }
        if (sh_unsetvar(sh, argv[i]) < 0) { sh_err(sh, "unset: %s: is read only", argv[i]); rc = 2; }
    }
    return rc;
}
static int bi_set(struct sh *sh, int argc, char **argv)
{
    if (argc == 1) { list_vars(sh, 0, 0); return 0; }
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--")) { i++; sh_set_pos(sh, argc - i, argv + i); return 0; }
        if (!strcmp(a, "-")) { sh->opts &= ~(OPT_X | OPT_V); i++; break; }
        if ((a[0] != '-' && a[0] != '+') || !a[1]) break;
        if (!strcmp(a + 1, "o")) {
            if (i + 1 >= argc) {
                static const char *const names[] = { "errexit", "noglob", "monitor", "noclobber", "noexec", "nounset", "verbose", "xtrace", 0 };
                static const int bits[] = { OPT_E, OPT_F, OPT_M, OPT_C, OPT_N, OPT_U, OPT_V, OPT_X };
                for (int k = 0; names[k]; k++) p_printf("%-16s%s\n", names[k], sh->opts & bits[k] ? "on" : "off");
                return 0;
            }
            if (sh_set_named(sh, argv[++i], a[0] == '-')) { sh_err(sh, "set: Illegal option -o %s", argv[i]); return 2; }
            continue;
        }
        int bad = sh_set_flags(sh, a);
        if (bad) { sh_err(sh, "set: Illegal option %c%c", a[0], bad); if (!sh->interactive) sh_exit(sh, 2); return 2; }
    }
    if (i < argc) sh_set_pos(sh, argc - i, argv + i);
    return 0;
}
static int bi_shift(struct sh *sh, int argc, char **argv)
{
    long n = argc > 1 ? kstrtol(argv[1], 0, 10) : 1;
    if (n < 0 || n > sh->npos) { sh_err(sh, "shift: can't shift that many"); if (!sh->interactive) sh_exit(sh, 2); return 2; }
    for (int i = 0; i < n; i++) kmfree(sh->pos[i]);
    memmove(sh->pos, sh->pos + n, sizeof(char *) * (size_t)(sh->npos - n + 1));
    sh->npos -= (int)n;
    return 0;
}
static int bi_exit(struct sh *sh, int argc, char **argv)
{
    int st = argc > 1 ? (int)kstrtol(argv[1], 0, 10) : sh->status;
    if (argc > 1) {
        char *e;
        kstrtol(argv[1], &e, 10);
        if (*e || !*argv[1]) { sh_err(sh, "exit: Illegal number: %s", argv[1]); st = 2; }
    }
    sh_exit(sh, st);
}
static int bi_return(struct sh *sh, int argc, char **argv)
{
    int st = argc > 1 ? (int)kstrtol(argv[1], 0, 10) : sh->status;
    sh->ctl = CTL_RETURN;
    sh->status = st & 0xFF;
    return st & 0xFF;
}
static int bi_break(struct sh *sh, int argc, char **argv)
{
    long n = argc > 1 ? kstrtol(argv[1], 0, 10) : 1;
    if (n < 1) { sh_err(sh, "%s: Illegal number: %s", argv[0], argv[1]); return 2; }
    if (!sh->loop_depth) return 0;
    if (n > sh->loop_depth) n = sh->loop_depth;
    sh->ctl = argv[0][0] == 'b' ? CTL_BREAK : CTL_CONTINUE;
    sh->ctl_n = (int)n;
    return 0;
}
static int find_in_path(struct sh *sh, const char *name, char *out, size_t cap)
{
    const char *path = sh_getvar(sh, "PATH");
    if (!path) path = "/bin:/usr/bin";
    for (const char *s = path; ; ) {
        const char *c = strchr(s, ':');
        int l = c ? (int)(c - s) : (int)strlen(s);
        char cand[VFS_PATH_MAX];
        ksnprintf(cand, sizeof cand, "%.*s/%s", l ? l : 1, l ? s : ".", name);
        struct vfs_stat st;
        if (!p_stat(cand, &st) && S_ISREG(st.mode)) { strlcpy(out, cand, cap); return 0; }
        if (!c) break;
        s = c + 1;
    }
    return -1;
}
static int bi_dot(struct sh *sh, int argc, char **argv)
{
    if (argc < 2) { sh_err(sh, ".: filename argument required"); return 2; }
    char path[VFS_PATH_MAX];
    if (!strchr(argv[1], '/') && !find_in_path(sh, argv[1], path, sizeof path)) { }
    else strlcpy(path, argv[1], sizeof path);
    char **savepos = 0;
    int savenpos = 0;
    if (argc > 2) { savepos = sh->pos; savenpos = sh->npos; sh->pos = 0; sh->npos = 0; sh_set_pos(sh, argc - 2, argv + 2); }
    sh->in_dot++;
    int r = sh_run_file(sh, path, 1);
    sh->in_dot--;
    if (sh->ctl == CTL_RETURN) sh->ctl = CTL_NONE;
    if (argc > 2) {
        for (int i = 0; i < sh->npos; i++) kmfree(sh->pos[i]);
        kmfree(sh->pos);
        sh->pos = savepos;
        sh->npos = savenpos;
    }
    if (r < 0) { if (!sh->interactive) sh_exit(sh, 2); return 2; }
    return sh->status;
}
static int bi_eval(struct sh *sh, int argc, char **argv)
{
    struct sbuf b = {0};
    for (int i = 1; i < argc; i++) { if (i > 1) sb_ch(&b, ' '); sb_str(&b, argv[i]); }
    if (!b.s) return 0;
    sh->status = 0;
    int r = sh_run_string(sh, b.s, b.n, sh->lineno);
    kmfree(b.s);
    return r;
}
static int bi_exec(struct sh *sh, int argc, char **argv)
{
    if (argc < 2) return 0;
    char **envp = sh_build_env(sh, 0, 0);
    struct proc_spawn_opts o = { .fd_in = -1, .fd_out = -1, .fd_err = -1 };
    int pid = proc_spawn(argv[1], argv + 1, envp, &o);
    sh_free_strv(envp);
    if (pid < 0) {
        sh_err(sh, "exec: %s: %s", argv[1], pid == -ENOENT ? "not found" : "Permission denied");
        sh_exit(sh, pid == -ENOENT ? 127 : 126);
    }
    /* the new program takes over: the shell keeps no files open for it */
    for (int fd = 0; fd < PROC_FD_MAX; fd++) p_close(fd);
    int st = 0;
    while (proc_wait(pid, &st, 0) == -EINTR) { }
    sh->traps[0] = 0;
    p_exit(sh_status_of(st));
}
static int bi_read(struct sh *sh, int argc, char **argv)
{
    int raw = 0, i = 1;
    const char *prompt = 0;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        if (!strcmp(argv[i], "--")) { i++; break; }
        for (const char *s = argv[i] + 1; *s; s++) {
            if (*s == 'r') raw = 1;
            else if (*s == 'p' && i + 1 < argc) { prompt = argv[++i]; break; }
            else { sh_err(sh, "read: Illegal option -%c", *s); return 2; }
        }
    }
    if (prompt && p_isatty(0)) out_str(2, prompt);
    struct sbuf line = {0};
    struct sbuf qmask = {0};              /* 1 = escaped (not a delimiter) */
    int got_nl = 0, kind = proc_fd_kind(0);
    char buf[256];
    for (;;) {
        ssize_t n;
        if (kind == 1) {                  /* a file: read a block, seek back after the line */
            n = p_read(0, buf, sizeof buf);
            if (n <= 0) break;
            int k = 0, done = 0;
            for (; k < n; k++) {
                char c = buf[k];
                if (!raw && c == '\\' && k + 1 < n) {
                    k++;
                    if (buf[k] == '\n') continue;
                    sb_ch(&line, buf[k]); sb_ch(&qmask, 1);
                    continue;
                }
                if (c == '\n') { got_nl = 1; done = 1; k++; break; }
                sb_ch(&line, c); sb_ch(&qmask, 0);
            }
            if (k < n) p_lseek(0, k - n, SEEK_CUR);
            if (done) break;
            continue;
        }
        char c;
        n = p_read(0, &c, 1);
        if (n == -EINTR) { if (p_signal_pending()) { kmfree(line.s); kmfree(qmask.s); return 130; } continue; }
        if (n <= 0) break;
        if (!raw && c == '\\') {
            char d;
            if (p_read(0, &d, 1) != 1) break;
            if (d == '\n') continue;
            sb_ch(&line, d); sb_ch(&qmask, 1);
            continue;
        }
        if (c == '\n') { got_nl = 1; break; }
        sb_ch(&line, c); sb_ch(&qmask, 0);
    }
    const char *ifs = sh_getvar(sh, "IFS");
    if (!ifs) ifs = " \t\n";
    char *s = line.s ? line.s : (char *)"";
    char *q = qmask.s;
    int len = line.n, pos = 0;
    int nvars = argc - i;
    if (nvars <= 0) { static char *reply[] = { "REPLY", 0 }; argv = reply - i; nvars = 1; argv = reply; i = 0; }
#define ISWS(k) (!(q && q[k]) && strchr(ifs, s[k]) && (s[k] == ' ' || s[k] == '\t' || s[k] == '\n'))
#define ISIFS(k) (!(q && q[k]) && s[k] && strchr(ifs, s[k]))
    while (pos < len && ISWS(pos)) pos++;
    for (int v = 0; v < nvars; v++) {
        struct sbuf val = {0};
        if (v == nvars - 1) {
            int end = len;
            while (end > pos && ISWS(end - 1)) end--;
            for (int k = pos; k < end; k++) sb_ch(&val, s[k]);
            pos = len;
        } else {
            while (pos < len && !ISIFS(pos)) sb_ch(&val, s[pos++]);
            if (pos < len) {
                while (pos < len && ISWS(pos)) pos++;
                if (pos < len && ISIFS(pos) && !ISWS(pos)) { pos++; while (pos < len && ISWS(pos)) pos++; }
            }
        }
        char *vs = sb_take(&val);
        if (sh_setvar(sh, argv[i + v], vs, 0) < 0) { sh_err(sh, "read: %s: is read only", argv[i + v]); }
        kmfree(vs);
    }
#undef ISWS
#undef ISIFS
    int eof = !got_nl;
    kmfree(line.s);
    kmfree(qmask.s);
    return eof ? 1 : 0;
}
static int bi_alias(struct sh *sh, int argc, char **argv)
{
    if (argc == 1) {
        for (struct sh_alias *a = sh->aliases; a; a = a->next) {
            struct bw w = { .fd = 1 };
            bw_str(&w, a->name); bw_ch(&w, '='); put_quoted(&w, a->val); bw_ch(&w, '\n');
            bw_flush(&w);
        }
        return 0;
    }
    int rc = 0;
    for (int i = 1; i < argc; i++) {
        char *eq = strchr(argv[i], '=');
        if (!eq) {
            struct sh_alias *a = sh_findalias(sh, argv[i]);
            if (a) { struct bw w = { .fd = 1 }; bw_str(&w, a->name); bw_ch(&w, '='); put_quoted(&w, a->val); bw_ch(&w, '\n'); bw_flush(&w); }
            else { sh_err(sh, "alias: %s not found", argv[i]); rc = 1; }
            continue;
        }
        *eq = 0;
        struct sh_alias *a = sh_findalias(sh, argv[i]);
        if (!a) { a = kzalloc(sizeof *a); a->name = kstrdup(argv[i]); a->next = sh->aliases; sh->aliases = a; }
        else kmfree(a->val);
        a->val = kstrdup(eq + 1);
        *eq = '=';
    }
    return rc;
}
static int bi_unalias(struct sh *sh, int argc, char **argv)
{
    int rc = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-a")) {
            while (sh->aliases) { struct sh_alias *a = sh->aliases; sh->aliases = a->next; kmfree(a->name); kmfree(a->val); kmfree(a); }
            continue;
        }
        int found = 0;
        for (struct sh_alias **pp = &sh->aliases; *pp; pp = &(*pp)->next)
            if (!strcmp((*pp)->name, argv[i])) { struct sh_alias *a = *pp; *pp = a->next; kmfree(a->name); kmfree(a->val); kmfree(a); found = 1; break; }
        if (!found) { sh_err(sh, "unalias: %s not found", argv[i]); rc = 1; }
    }
    return rc;
}
static const char *const keywords[] = { "if", "then", "else", "elif", "fi", "do", "done", "case", "esac", "while", "until",
                                        "for", "in", "{", "}", "!", 0 };
static int describe(struct sh *sh, const char *name, int mode)   /* mode 0 type, 1 command -v, 2 command -V */
{
    for (int k = 0; keywords[k]; k++) if (!strcmp(name, keywords[k])) {
        if (mode == 1) p_printf("%s\n", name); else p_printf("%s is a shell keyword\n", name);
        return 0;
    }
    struct sh_alias *a = sh_findalias(sh, name);
    if (a) { if (mode == 1) p_printf("alias %s='%s'\n", name, a->val); else p_printf("%s is an alias for %s\n", name, a->val); return 0; }
    if (sh_findfunc(sh, name)) { if (mode == 1) p_printf("%s\n", name); else p_printf("%s is a function\n", name); return 0; }
    const struct sh_builtin *b = sh_find_builtin(name);
    if (b) {
        if (mode == 1) p_printf("%s\n", name);
        else p_printf("%s is a %sshell builtin\n", name, b->flags & BI_SPECIAL ? "special " : "");
        return 0;
    }
    char path[VFS_PATH_MAX];
    if (strchr(name, '/')) {
        struct vfs_stat st;
        if (!p_stat(name, &st)) { if (mode == 1) p_printf("%s\n", name); else p_printf("%s is %s\n", name, name); return 0; }
    } else if (!find_in_path(sh, name, path, sizeof path)) {
        if (mode == 1) p_printf("%s\n", path); else p_printf("%s is %s\n", name, path);
        return 0;
    }
    if (mode != 1) p_printf("%s: not found\n", name);
    return 127;
}
static int bi_type(struct sh *sh, int argc, char **argv)
{
    int rc = 0;
    for (int i = 1; i < argc; i++) if (describe(sh, argv[i], 0)) rc = 1;
    return rc;
}
static int bi_command(struct sh *sh, int argc, char **argv)
{
    int i = 1, mode = 0;
    for (; i < argc && argv[i][0] == '-'; i++) {
        if (!strcmp(argv[i], "-v")) mode = 1;
        else if (!strcmp(argv[i], "-V")) mode = 2;
        else if (!strcmp(argv[i], "-p")) { }
        else if (!strcmp(argv[i], "--")) { i++; break; }
        else break;
    }
    if (i >= argc) return 0;
    if (mode) {
        int rc = 0;
        for (; i < argc; i++) if (describe(sh, argv[i], mode)) rc = 127;
        return rc;
    }
    const struct sh_builtin *b = sh_find_builtin(argv[i]);
    if (b) return b->fn(sh, argc - i, argv + i);
    char **envp = sh_build_env(sh, 0, 0);
    struct proc_spawn_opts o = { .fd_in = -1, .fd_out = -1, .fd_err = -1 };
    int pid = proc_spawn(argv[i], argv + i, envp, &o);
    sh_free_strv(envp);
    if (pid < 0) {
        if (pid == -ENOENT) { sh_err(sh, "%s: not found", argv[i]); return 127; }
        sh_err(sh, "%s: Permission denied", argv[i]);
        return 126;
    }
    int st = 0;
    while (proc_wait(pid, &st, 0) == -EINTR) { }
    return sh_status_of(st);
}
static int bi_hash(struct sh *sh, int argc, char **argv) { (void)sh; (void)argc; (void)argv; return 0; }
static int bi_jobs(struct sh *sh, int argc, char **argv)
{
    int pids_only = argc > 1 && !strcmp(argv[1], "-p");
    sh_check_jobs(sh, 0);
    for (int i = 0; i < JOB_MAX; i++) {
        struct sh_job *j = &sh->jobs[i];
        if (!j->used || j->fg) continue;
        if (pids_only) { if (!sh_job_finished(j)) p_printf("%d\n", j->pids[0]); continue; }
        if (sh_job_finished(j)) {                           /* said once, then forgotten */
            int s = j->st[j->npids - 1];
            char t[48];
            if (PROC_WIFSIGNALED(s)) strlcpy(t, proc_sigdesc(PROC_WTERMSIG(s)), sizeof t);
            else if (PROC_WEXITSTATUS(s)) ksnprintf(t, sizeof t, "Done(%d)", PROC_WEXITSTATUS(s));
            else strlcpy(t, "Done", sizeof t);
            p_printf("[%d] + %-24s %s\n", j->id, t, j->cmd);
            sh_job_drop(sh, j);
            continue;
        }
        p_printf("[%d] %c %-24s %s\n", j->id, '+', j->stopped ? "Stopped" : "Running", j->cmd);
    }
    return 0;
}
static int bi_fg(struct sh *sh, int argc, char **argv)
{
    struct sh_job *j = sh_find_job(sh, argc > 1 ? argv[1] : 0);
    if (!j) { sh_err(sh, "%s: %s: no such job", argv[0], argc > 1 ? argv[1] : "current"); return 2; }
    if (sh_job_finished(j)) { sh_err(sh, "%s: job has terminated", argv[0]); sh_job_drop(sh, j); return 1; }
    int fg = argv[0][0] == 'f';
    if (fg) p_printf("%s\n", j->cmd);
    else p_printf("[%d] %s &\n", j->id, j->cmd);
    proc_kill(-j->pgid, SIGCONT);
    j->stopped = 0;
    j->notified = 0;
    if (!fg) return 0;
    j->fg = 1;
    int st = sh_wait_job(sh, j);
    if (j->stopped) j->fg = 0;
    return st;
}
static int bi_wait(struct sh *sh, int argc, char **argv)
{
    int st = 0;
    if (argc == 1) {
        for (int i = 0; i < JOB_MAX; i++) {
            struct sh_job *j = &sh->jobs[i];
            if (!j->used || j->fg) continue;
            for (int k = 0; k < j->npids; k++)
                while (!j->done[k]) {
                    int w;
                    int r = proc_wait(j->pids[k], &w, 0);
                    if (r == -EINTR) { sh_run_traps(sh); if (sh->ctl) return 128 + SIGINT; continue; }
                    j->done[k] = 1;
                    if (r > 0) j->st[k] = w;
                }
            sh_job_drop(sh, j);
        }
        return 0;
    }
    for (int i = 1; i < argc; i++) {
        struct sh_job *j = sh_find_job(sh, argv[i]);
        /* `cmd & wait $!` when the job ended (and was dropped) in between */
        if (!j && sh->lastbg_done && kstrtol(argv[i], 0, 10) == sh->lastbg) { st = sh_status_of(sh->lastbg_st); continue; }
        if (!j) { st = 127; continue; }
        for (int k = 0; k < j->npids; k++)
            while (!j->done[k]) {
                int w;
                int r = proc_wait(j->pids[k], &w, 0);
                if (r == -EINTR) { sh_run_traps(sh); continue; }
                j->done[k] = 1;
                j->st[k] = r > 0 ? w : 127 << 8;
            }
        st = sh_status_of(j->st[j->npids - 1]);
        sh_job_drop(sh, j);
    }
    return st;
}
static int kill_main(struct sh *sh, int argc, char **argv)
{
    int sig = SIGTERM, i = 1;
    if (i < argc && !strcmp(argv[i], "-l")) {
        if (i + 1 < argc) {
            long n = kstrtol(argv[i + 1], 0, 10);
            if (n > 128) n -= 128;
            p_printf("%s\n", proc_signame((int)n));
            return 0;
        }
        for (int s = 1; s < 32; s++) p_printf("%s%c", proc_signame(s), s % 8 && s != 31 ? ' ' : '\n');
        return 0;
    }
    if (i < argc && !strcmp(argv[i], "-s") && i + 1 < argc) { sig = proc_signum(argv[i + 1]); i += 2; }
    else if (i < argc && !strcmp(argv[i], "-n") && i + 1 < argc) { sig = proc_signum(argv[i + 1]); i += 2; }
    else if (i < argc && argv[i][0] == '-' && argv[i][1] && strcmp(argv[i], "--")) { sig = proc_signum(argv[i] + 1); i++; }
    if (i < argc && !strcmp(argv[i], "--")) i++;
    if (sig < 0) { p_dprintf(2, "kill: invalid signal\n"); return 2; }
    if (i >= argc) { p_dprintf(2, "kill: usage: kill [-s sigspec | -signum] pid | jobspec ...\n"); return 2; }
    int rc = 0;
    for (; i < argc; i++) {
        int target;
        if (argv[i][0] == '%') {
            struct sh_job *j = sh ? sh_find_job(sh, argv[i]) : 0;
            if (!j) { p_dprintf(2, "kill: %s: no such job\n", argv[i]); rc = 1; continue; }
            if (sh && j->pgid == sh->pgid) {            /* no job control (a script): the job is in our own group */
                for (int k = 0; k < j->npids; k++) if (!j->done[k]) proc_kill(j->pids[k], sig);
                continue;
            }
            if (sh_job_finished(j)) { p_dprintf(2, "kill: %s: No such process\n", argv[i]); rc = 1; continue; }
            target = -j->pgid;
        } else {
            char *e;
            target = (int)kstrtol(argv[i], &e, 10);
            if (*e || !*argv[i]) { p_dprintf(2, "kill: %s: arguments must be process or job IDs\n", argv[i]); rc = 1; continue; }
        }
        int r = proc_kill(target, sig);
        if (r) { p_dprintf(2, "kill: (%d) - %s\n", target, r == -ESRCH ? "No such process" : kstrerror(r)); rc = 1; }
        if (sh && target < 0 && sig != SIGCONT && sig) { }
    }
    return rc;
}
static int bi_kill(struct sh *sh, int argc, char **argv) { return kill_main(sh, argc, argv); }
static int bi_trap(struct sh *sh, int argc, char **argv)
{
    if (argc == 1) {
        for (int s = 0; s < 32; s++) {
            if (!sh->traps[s]) continue;
            struct bw w = { .fd = 1 };
            bw_str(&w, "trap -- ");
            put_quoted(&w, sh->traps[s]);
            bw_printf(&w, " %s\n", s ? proc_signame(s) : "EXIT");
            bw_flush(&w);
        }
        return 0;
    }
    int i = 1;
    if (!strcmp(argv[i], "--")) i++;
    const char *action = argv[i];
    int reset = 0;
    char *e;
    kstrtol(action, &e, 10);
    if (*action && !*e) reset = 1;          /* "trap 2 3": reset those; "trap '' 2": ignore it */
    else { i++; if (!strcmp(action, "-")) reset = 1; }
    int rc = 0;
    for (; i < argc; i++) {
        int s = !strcmp(argv[i], "EXIT") || !strcmp(argv[i], "0") ? 0 : proc_signum(argv[i]);
        if (s < 0 || s == SIGKILL || s == SIGSTOP) { sh_err(sh, "trap: %s: bad trap", argv[i]); rc = 1; continue; }
        kmfree(sh->traps[s]);
        sh->traps[s] = reset ? 0 : kstrdup(action);
        if (!s) continue;
        int interactive_ign = sh->interactive && (s == SIGINT || s == SIGQUIT || s == SIGTSTP || s == SIGTERM);
        if (reset) proc_signal(s, interactive_ign ? PROC_SIG_IGN : PROC_SIG_DFL);
        else proc_signal(s, action[0] ? PROC_SIG_CATCH : PROC_SIG_IGN);
    }
    return rc;
}
static int bi_umask(struct sh *sh, int argc, char **argv)
{
    (void)sh;
    uint32_t m = p_umask(0);
    p_umask(m);
    int sym = argc > 1 && !strcmp(argv[1], "-S");
    if (argc == 1 || (sym && argc == 2)) {
        if (sym) {
            uint32_t a = ~m & 0777;
            char t[32];
            int o = 0;
            for (int k = 0; k < 3; k++) {
                uint32_t b = a >> (6 - 3 * k) & 7;
                t[o++] = "ugo"[k]; t[o++] = '=';
                if (b & 4) t[o++] = 'r';
                if (b & 2) t[o++] = 'w';
                if (b & 1) t[o++] = 'x';
                if (k < 2) t[o++] = ',';
            }
            t[o] = 0;
            p_printf("%s\n", t);
        } else p_printf("%04o\n", m);
        return 0;
    }
    char *e;
    long v = kstrtol(argv[argc - 1], &e, 8);
    if (*e) { sh_err(sh, "umask: Illegal mode: %s", argv[argc - 1]); return 2; }
    p_umask((uint32_t)v);
    return 0;
}
static int bi_times(struct sh *sh, int argc, char **argv)
{
    (void)sh; (void)argc; (void)argv;
    p_printf("0m0.000000s 0m0.000000s\n0m0.000000s 0m0.000000s\n");
    return 0;
}
static int bi_ulimit(struct sh *sh, int argc, char **argv) { (void)sh; (void)argc; (void)argv; p_printf("unlimited\n"); return 0; }
static int bi_getopts(struct sh *sh, int argc, char **argv)
{
    if (argc < 3) { sh_err(sh, "getopts: usage: getopts optstring var [arg...]"); return 2; }
    const char *opts = argv[1], *var = argv[2];
    char **args = argc > 3 ? argv + 3 : sh->pos;
    int nargs = argc > 3 ? argc - 3 : sh->npos;
    const char *oi = sh_getvar(sh, "OPTIND");
    int optind = oi ? (int)kstrtol(oi, 0, 10) : 1;
    struct sh_var *pv = sh_findvar(sh, "OPTPOS_");
    int pos = pv && pv->val ? (int)kstrtol(pv->val, 0, 10) : 1;
    char t[16];
    if (optind < 1) optind = 1;
    if (optind > nargs || args[optind - 1][0] != '-' || !args[optind - 1][1] || !strcmp(args[optind - 1], "--")) {
        if (optind <= nargs && !strcmp(args[optind - 1], "--")) optind++;
        ksnprintf(t, sizeof t, "%d", optind);
        sh_setvar(sh, "OPTIND", t, 0);
        sh_setvar(sh, var, "?", 0);
        sh_unsetvar(sh, "OPTPOS_");
        return 1;
    }
    const char *a = args[optind - 1];
    if (pos >= (int)strlen(a)) pos = 1;
    char c = a[pos];
    const char *o = strchr(opts, c);
    int silent = opts[0] == ':';
    char cs[2] = { c, 0 };
    pos++;
    int next = !a[pos];
    if (!o || c == ':') {
        if (silent) { sh_setvar(sh, "OPTARG", cs, 0); }
        else { p_dprintf(2, "%s: illegal option -- %c\n", sh->arg0, c); sh_unsetvar(sh, "OPTARG"); }
        sh_setvar(sh, var, "?", 0);
    } else if (o[1] == ':') {
        if (!next) { sh_setvar(sh, "OPTARG", a + pos, 0); next = 1; }
        else if (optind < nargs) { sh_setvar(sh, "OPTARG", args[optind], 0); optind++; }
        else {
            if (silent) { sh_setvar(sh, var, ":", 0); sh_setvar(sh, "OPTARG", cs, 0); }
            else { p_dprintf(2, "%s: option requires an argument -- %c\n", sh->arg0, c); sh_setvar(sh, var, "?", 0); }
            optind++;
            ksnprintf(t, sizeof t, "%d", optind);
            sh_setvar(sh, "OPTIND", t, 0);
            sh_unsetvar(sh, "OPTPOS_");
            return 0;
        }
        sh_setvar(sh, var, cs, 0);
        pos = 1;
        next = 1;
    } else {
        sh_setvar(sh, var, cs, 0);
        sh_unsetvar(sh, "OPTARG");
    }
    if (next) { optind++; pos = 1; }
    ksnprintf(t, sizeof t, "%d", optind);
    sh_setvar(sh, "OPTIND", t, 0);
    ksnprintf(t, sizeof t, "%d", pos);
    sh_setvar(sh, "OPTPOS_", t, 0);
    return 0;
}
static int bi_history(struct sh *sh, int argc, char **argv)
{
    (void)argc; (void)argv;
    struct bw w = { .fd = 1 };
    for (int i = 0; i < sh->nhist; i++) bw_printf(&w, "%5d  %s\n", sh->hist_base + i, sh->hist[i]);
    bw_flush(&w);
    return 0;
}
static int bi_help(struct sh *sh, int argc, char **argv);
static int bi_let(struct sh *sh, int argc, char **argv)
{
    long long v = 0;
    for (int i = 1; i < argc; i++) if (sh_arith(sh, argv[i], &v)) return 2;
    return v == 0;
}

/* the browser edition: `poweroff` works also after `rm -rf /*` has taken /usr/bin (its README's game); reboot(2) as
 * user/sys/power.c, the kernel's safe shutdown */
long dv_syscall(long nr, long a, long b, long c, long d, long e, long f);
static int bi_poweroff(struct sh *sh, int argc, char **argv)
{
    (void)sh; (void)argc; (void)argv;
    return dv_syscall(169, 0xfee1deadL, 672274793L, 0x4321FEDCL, 0, 0, 0) != 0;
}

static const struct sh_builtin builtins[] = {
    { ".", bi_dot, BI_SPECIAL }, { ":", bi_colon, BI_SPECIAL }, { "[", bi_test, 0 }, { "alias", bi_alias, 0 },
    { "bg", bi_fg, 0 }, { "break", bi_break, BI_SPECIAL }, { "cd", bi_cd, 0 }, { "command", bi_command, 0 },
    { "continue", bi_break, BI_SPECIAL }, { "echo", bi_echo, 0 }, { "eval", bi_eval, BI_SPECIAL },
    { "exec", bi_exec, BI_SPECIAL }, { "exit", bi_exit, BI_SPECIAL }, { "export", bi_export, BI_SPECIAL },
    { "false", bi_false, 0 }, { "fg", bi_fg, 0 }, { "getopts", bi_getopts, 0 }, { "hash", bi_hash, 0 },
    { "help", bi_help, 0 }, { "history", bi_history, 0 }, { "jobs", bi_jobs, 0 }, { "kill", bi_kill, 0 },
    { "let", bi_let, 0 }, { "local", bi_local, 0 },
    { "poweroff", bi_poweroff, 0 },
    { "printf", bi_printf, 0 }, { "pwd", bi_pwd, 0 },
    { "read", bi_read, 0 }, { "readonly", bi_readonly, BI_SPECIAL }, { "return", bi_return, BI_SPECIAL },
    { "set", bi_set, BI_SPECIAL }, { "shift", bi_shift, BI_SPECIAL }, { "source", bi_dot, BI_SPECIAL },
    { "test", bi_test, 0 }, { "times", bi_times, BI_SPECIAL }, { "trap", bi_trap, BI_SPECIAL },
    { "true", bi_colon, 0 }, { "type", bi_type, 0 }, { "ulimit", bi_ulimit, 0 }, { "umask", bi_umask, 0 },
    { "unalias", bi_unalias, 0 }, { "unset", bi_unset, BI_SPECIAL }, { "wait", bi_wait, 0 },
};
#define NBUILTINS ((int)(sizeof builtins / sizeof builtins[0]))
const struct sh_builtin *sh_find_builtin(const char *name)
{
    int lo = 0, hi = NBUILTINS - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2, c = strcmp(name, builtins[mid].name);
        if (!c) return &builtins[mid];
        if (c < 0) hi = mid - 1; else lo = mid + 1;
    }
    return 0;
}
int sh_builtin_count(void) { return NBUILTINS; }
const struct sh_builtin *sh_builtin_at(int i) { return i >= 0 && i < NBUILTINS ? &builtins[i] : 0; }
static int bi_help(struct sh *sh, int argc, char **argv)
{
    (void)sh; (void)argc; (void)argv;
    struct bw w = { .fd = 1 };
    bw_str(&w, "DeviOS sh, a POSIX shell.  Built-in commands:\n");
    for (int i = 0; i < NBUILTINS; i++) bw_printf(&w, "%-10s%s", builtins[i].name, i % 7 == 6 ? "\n" : "");
    bw_str(&w, "\n\nPrograms in /bin (`ls /bin`, `man NAME`, `NAME --help`):\n");
    int n = proc_prog_count();
    for (int i = 0; i < n; i++) {
        const struct proc_prog *p = proc_prog_at(i);
        bw_printf(&w, "  %-10s %s\n", p->name, p->summary ? p->summary : "");
    }
    struct vfs_stat st;
    if (!p_stat("/usr/bin/cc", &st)) {        /*  the compilers, in the package devtools */
        bw_str(&w, "\nYour own programs:\n  cc         C: cc hello.c -o hello, then ./hello\n");
        if (!p_stat("/usr/bin/c++", &st)) bw_str(&w, "  c++        C++: c++ hello.cpp -o hello, then ./hello\n");
    }
    bw_flush(&w);
    return 0;
}

/* ------------------------------------------------- /bin versions + sh */
static int prog_echo(int argc, char **argv) { return sh_echo(argc, argv); }
static int prog_printf(int argc, char **argv) { return sh_printf(argc, argv); }
static int prog_test(int argc, char **argv) { const char *b = strrchr(argv[0], '/'); return sh_test(argc, argv, b ? b + 1 : argv[0]); }
static int prog_true(int argc, char **argv) { (void)argc; (void)argv; return 0; }
static int prog_false(int argc, char **argv) { (void)argc; (void)argv; return 1; }
static int prog_kill(int argc, char **argv) { return kill_main(0, argc, argv); }
static const struct proc_prog sh_progs[] = {
    { "sh", sh_main, "the POSIX command shell", "Usage: sh [-eufvxCn] [-o option] [-c command [name [arg...]] | script [arg...]]\n"
      "A POSIX shell with line editing (arrows, Home/End, Ctrl-A/E/K/U/W),\nhistory (Up/Down, ~/.sh_history), Tab completion and job control.\n" },
    { "echo", prog_echo, "print arguments", "Usage: echo [-n] [string ...]\nEscapes: \\n \\t \\c \\\\ \\0nnn\n" },
    { "printf", prog_printf, "formatted output", "Usage: printf format [argument ...]\n" },
    { "test", prog_test, "evaluate a condition", "Usage: test expression\n       [ expression ]\n" },
    { "[", prog_test, "evaluate a condition", 0 },
    { "true", prog_true, "do nothing, successfully", 0 },
    { "false", prog_false, "do nothing, unsuccessfully", 0 },
    { "kill", prog_kill, "send a signal to processes", "Usage: kill [-s signal | -signal] pid ...\n       kill -l [exit-status]\n" },
};
void sh_register(void)
{
    for (unsigned i = 0; i < sizeof sh_progs / sizeof sh_progs[0]; i++) proc_register(&sh_progs[i]);
}
