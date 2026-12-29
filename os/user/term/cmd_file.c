/* cmd_file.c -- file commands: ls cat cp mv rm mkdir rmdir touch ln
 * basename dirname realpath readlink stat file chmod du df mount umount
 * sync find pwd. */
#include "r3apps.h"
#include "clock.h"

static const char *month[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
static void mode_str(uint32_t m, char *o)
{
    o[0] = S_ISDIR(m) ? 'd' : S_ISLNK(m) ? 'l' : S_ISCHR(m) ? 'c' : S_ISBLK(m) ? 'b' : S_ISFIFO(m) ? 'p' : (m & S_IFMT) == S_IFSOCK ? 's' : '-';
    const char *rwx = "rwxrwxrwx";
    for (int i = 0; i < 9; i++) o[1 + i] = (m >> (8 - i)) & 1 ? rwx[i] : '-';
    if (m & 04000) o[3] = o[3] == 'x' ? 's' : 'S';
    if (m & 02000) o[6] = o[6] == 'x' ? 's' : 'S';
    if (m & 01000) o[9] = o[9] == 'x' ? 't' : 'T';
    o[10] = 0;
}
static const char *uname_of(uint32_t id) { return id == 0 ? "root" : id == 1000 ? "user" : "?"; }
static int join(char *out, size_t cap, const char *dir, const char *name)
{
    size_t l = strlen(dir);
    return ksnprintf(out, cap, "%s%s%s", dir, l && dir[l - 1] == '/' ? "" : "/", name) >= (int)cap ? -ENAMETOOLONG : 0;
}
static const char *base_of(const char *p)
{
    const char *s = p + strlen(p);
    while (s > p && s[-1] == '/') s--;
    const char *b = s;
    while (b > p && b[-1] != '/') b--;
    return b;
}

/* ------------------------------------------------------------------ ls */
struct lent { char *name; struct vfs_stat st; char *link; };
static struct { int l, a, A, h, R, one, d, t, S, r, F, color, i, cols, tty; } lo;
static int ls_cmp(const void *x, const void *y)
{
    const struct lent *a = x, *b = y;
    int r = 0;
    if (lo.t) r = a->st.mtime > b->st.mtime ? -1 : a->st.mtime < b->st.mtime;
    else if (lo.S) r = a->st.size > b->st.size ? -1 : a->st.size < b->st.size;
    if (!r) r = strcmp(a->name, b->name);
    return lo.r ? -r : r;
}
static void ls_name(struct bw *w, struct lent *e)
{
    uint32_t m = e->st.mode;
    const char *col = 0;
    if (lo.color) col = S_ISDIR(m) ? "01;34" : S_ISLNK(m) ? "01;36" : S_ISCHR(m) || S_ISBLK(m) ? "40;33;01" : S_ISFIFO(m) ? "40;33" : (m & 0111) ? "01;32" : 0;
    if (col) bw_printf(w, "\033[%sm", col);
    bw_str(w, e->name);
    if (col) bw_str(w, "\033[0m");
    if (lo.F) {
        char c = S_ISDIR(m) ? '/' : S_ISLNK(m) ? '@' : S_ISFIFO(m) ? '|' : (m & 0111) ? '*' : 0;
        if (c) bw_ch(w, c);
    }
}
static int ls_namelen(struct lent *e)
{
    uint32_t m = e->st.mode;
    int l = 0;
    for (const char *s = e->name; *s; s++) if (((uint8_t)*s & 0xC0) != 0x80) l++;
    return l + (lo.F && (S_ISDIR(m) || S_ISLNK(m) || S_ISFIFO(m) || (m & 0111)));
}
static void ls_print(struct bw *w, struct lent *v, int n, int total_line)
{
    if (lo.l) {
        int wl = 1, wu = 1, wg = 1, ws = 1;
        uint64_t blocks = 0;
        char t[32];
        for (int i = 0; i < n; i++) {
            int k = ksnprintf(t, sizeof t, "%u", v[i].st.nlink); if (k > wl) wl = k;
            k = (int)strlen(uname_of(v[i].st.uid)); if (k > wu) wu = k;
            k = (int)strlen(uname_of(v[i].st.gid)); if (k > wg) wg = k;
            if (lo.h) cmd_human(v[i].st.size, t); else ksnprintf(t, sizeof t, "%llu", (unsigned long long)v[i].st.size);
            if (S_ISCHR(v[i].st.mode) || S_ISBLK(v[i].st.mode)) ksnprintf(t, sizeof t, "%u, %u", v[i].st.rdev >> 8, v[i].st.rdev & 255);
            k = (int)strlen(t); if (k > ws) ws = k;
            blocks += v[i].st.blocks;
        }
        if (total_line) {
            if (lo.h) { cmd_human(blocks * 512, t); bw_printf(w, "total %s\n", t); }
            else bw_printf(w, "total %llu\n", (unsigned long long)(blocks / 2));
        }
        int64_t now = clock_time();
        for (int i = 0; i < n; i++) {
            char m[12];
            mode_str(v[i].st.mode, m);
            struct clock_tm tm;
            clock_localtime(v[i].st.mtime, &tm);
            if (lo.h) cmd_human(v[i].st.size, t); else ksnprintf(t, sizeof t, "%llu", (unsigned long long)v[i].st.size);
            if (S_ISCHR(v[i].st.mode) || S_ISBLK(v[i].st.mode)) ksnprintf(t, sizeof t, "%u, %u", v[i].st.rdev >> 8, v[i].st.rdev & 255);
            bw_printf(w, "%s %*u %-*s %-*s %*s %s %2d ", m, wl, v[i].st.nlink, wu, uname_of(v[i].st.uid), wg, uname_of(v[i].st.gid), ws, t,
                      month[(tm.mon + 11) % 12], tm.mday);
            if (v[i].st.mtime > now - 15552000 && v[i].st.mtime <= now + 3600) bw_printf(w, "%02d:%02d ", tm.hour, tm.min);
            else bw_printf(w, " %d ", tm.year);
            ls_name(w, &v[i]);
            if (v[i].link) bw_printf(w, " -> %s", v[i].link);
            bw_ch(w, '\n');
        }
        return;
    }
    if (lo.one || !lo.tty) {
        for (int i = 0; i < n; i++) { ls_name(w, &v[i]); bw_ch(w, '\n'); }
        return;
    }
    /* columns, filled top to bottom (GNU style: 2 spaces between) */
    if (n <= 0) return;
    int best_cols = 1, *wd = kmalloc(sizeof(int) * (size_t)(n + 1));
    for (int c = n; c >= 1; c--) {
        int rows = (n + c - 1) / c, total = 0;
        if (c > 1 && (rows - 1) * c >= n && c != 1) { }
        for (int col = 0; col < c; col++) {
            int mx = 0;
            for (int r = 0; r < rows; r++) { int i = col * rows + r; if (i < n) { int l = ls_namelen(&v[i]); if (l > mx) mx = l; } }
            wd[col] = mx;
            total += mx + (col < c - 1 ? 2 : 0);
        }
        if (total <= lo.cols) { best_cols = c; break; }
    }
    int rows = (n + best_cols - 1) / best_cols;
    int cols = (n + rows - 1) / rows;
    for (int col = 0; col < cols; col++) {
        int mx = 0;
        for (int r = 0; r < rows; r++) { int i = col * rows + r; if (i < n) { int l = ls_namelen(&v[i]); if (l > mx) mx = l; } }
        wd[col] = mx;
    }
    for (int r = 0; r < rows; r++) {
        for (int col = 0; col < cols; col++) {
            int i = col * rows + r;
            if (i >= n) continue;
            ls_name(w, &v[i]);
            int nexti = (col + 1) * rows + r;
            if (nexti < n) for (int k = ls_namelen(&v[i]); k < wd[col] + 2; k++) bw_ch(w, ' ');
        }
        bw_ch(w, '\n');
    }
    kmfree(wd);
}
static void lent_fill(struct lent *e, const char *path, const char *name)
{
    e->name = kstrdup(name);
    e->link = 0;
    if (p_lstat(path, &e->st)) memset(&e->st, 0, sizeof e->st);
    if (S_ISLNK(e->st.mode) && lo.l) {
        char t[VFS_PATH_MAX], abs[VFS_PATH_MAX];
        ssize_t k = p_abspath(path, abs, sizeof abs) ? -1 : vfs_readlink(abs, t, sizeof t - 1);
        if (k >= 0) { t[k] = 0; e->link = kstrdup(t); }
    } else if (S_ISLNK(e->st.mode) && !lo.l && lo.F) {
        struct vfs_stat s2;
        if (!p_stat(path, &s2) && S_ISDIR(s2.mode)) { }
    }
}
static void lent_free(struct lent *v, int n) { for (int i = 0; i < n; i++) { kmfree(v[i].name); kmfree(v[i].link); } kmfree(v); }
static int ls_dir(struct bw *w, const char *path, int header, int *first)
{
    char abs[VFS_PATH_MAX];
    int e;
    if ((e = p_abspath(path, abs, sizeof abs))) return e;
    vfs_file *d = vfs_open(abs, O_RDONLY | O_DIRECTORY, 0, &e);
    if (!d) { p_dprintf(2, "ls: cannot open directory '%s': %s\n", path, kstrerror(e)); return e; }
    int n = 0, cap = 64;
    struct lent *v = kmalloc(sizeof *v * (size_t)cap);
    struct vfs_dirent de;
    int dots = 0;
    while (vfs_readdir(d, &de) == 1) {
        if (de.name[0] == '.' && !lo.a && !lo.A) continue;
        if (lo.A && (!strcmp(de.name, ".") || !strcmp(de.name, ".."))) continue;
        if (!strcmp(de.name, ".") || !strcmp(de.name, "..")) dots++;
        if (n >= cap) { cap *= 2; v = krealloc(v, sizeof *v * (size_t)cap); }
        char full[VFS_PATH_MAX];
        join(full, sizeof full, path, de.name);
        lent_fill(&v[n++], full, de.name);
    }
    /* ring 3's readdir (libdvsys) leaves out "." and ".."; -a shows them */
    for (int k = 0; lo.a && !lo.A && !dots && k < 2; k++) {
        const char *dn = k ? ".." : ".";
        if (n >= cap) { cap *= 2; v = krealloc(v, sizeof *v * (size_t)cap); }
        char full[VFS_PATH_MAX];
        join(full, sizeof full, path, dn);
        lent_fill(&v[n++], full, dn);
    }
    vfs_close(d);
    kqsort(v, (size_t)n, sizeof *v, ls_cmp);
    if (header) bw_printf(w, "%s%s:\n", *first ? "" : "\n", path);
    *first = 0;
    ls_print(w, v, n, 1);
    int rc = 0;
    if (lo.R) {
        for (int i = 0; i < n; i++) {
            if (!S_ISDIR(v[i].st.mode) || !strcmp(v[i].name, ".") || !strcmp(v[i].name, "..")) continue;
            char full[VFS_PATH_MAX];
            join(full, sizeof full, path, v[i].name);
            if (ls_dir(w, full, 1, first)) rc = 1;
            if (cmd_intr()) break;
        }
    }
    lent_free(v, n);
    return rc;
}
static int ls_main(int argc, char **argv)
{
    memset(&lo, 0, sizeof lo);
    struct cmd_opt o = {0};
    int c;
    while ((c = cmd_getopt(&o, argc, argv, "laAhR1dtSrFiC")) != -1) {
        switch (c) {
        case 'l': lo.l = 1; break; case 'a': lo.a = 1; break; case 'A': lo.A = 1; break; case 'h': lo.h = 1; break;
        case 'R': lo.R = 1; break; case '1': lo.one = 1; break; case 'd': lo.d = 1; break; case 't': lo.t = 1; break;
        case 'S': lo.S = 1; break; case 'r': lo.r = 1; break; case 'F': lo.F = 1; break; case 'i': break; case 'C': lo.tty = 2; break;
        default: return 2;
        }
    }
    for (int i = o.ind; i < argc; i++) if (!strncmp(argv[i], "--color", 7)) { argv[i] = 0; }
    lo.tty = lo.tty || p_isatty(1);
    lo.color = p_isatty(1);
    int rows;
    lo.cols = 80;
    if (p_winsize(1, &rows, &lo.cols) || lo.cols < 1) lo.cols = 80;
    struct bw w = { .fd = 1 };
    int n = 0, rc = 0;
    char **ops = kmalloc(sizeof(char *) * (size_t)(argc + 1));
    for (int i = o.ind; i < argc; i++) if (argv[i]) ops[n++] = argv[i];
    if (!n) ops[n++] = ".";
    /* files first, then directories */
    struct lent *files = kmalloc(sizeof *files * (size_t)n), *dirs = kmalloc(sizeof *dirs * (size_t)n);
    int nfi = 0, nd = 0;
    for (int i = 0; i < n; i++) {
        struct vfs_stat st;
        int e = p_stat(ops[i], &st);
        if (e && p_lstat(ops[i], &st)) { p_dprintf(2, "ls: cannot access '%s': %s\n", ops[i], kstrerror(e)); rc = 2; continue; }
        if (S_ISDIR(st.mode) && !lo.d) { dirs[nd].name = kstrdup(ops[i]); dirs[nd].link = 0; dirs[nd].st = st; nd++; }
        else lent_fill(&files[nfi++], ops[i], ops[i]);
    }
    kqsort(files, (size_t)nfi, sizeof *files, ls_cmp);
    kqsort(dirs, (size_t)nd, sizeof *dirs, ls_cmp);
    if (nfi) ls_print(&w, files, nfi, 0);
    int first = !nfi;
    for (int i = 0; i < nd; i++) {
        if (ls_dir(&w, dirs[i].name, n > 1 || lo.R, &first)) rc = rc ? rc : 1;
        if (!nfi && i == 0) first = 0;
    }
    bw_flush(&w);
    lent_free(files, nfi);
    lent_free(dirs, nd);
    kmfree(ops);
    return rc;
}

/* ----------------------------------------------------------------- cat */
static int cat_main(int argc, char **argv)
{
    int num = 0, c, rc = 0;
    struct cmd_opt o = {0};
    while ((c = cmd_getopt(&o, argc, argv, "nuA")) != -1) { if (c == 'n') num = 1; else if (c != 'u' && c != 'A') return 1; }
    int nf = argc - o.ind;
    long line = 0;
    int bol = 1;
    char *buf = kmalloc(65536);
    for (int k = 0; k < (nf ? nf : 1); k++) {
        int fd = cmd_open_in("cat", nf ? argv[o.ind + k] : "-");
        if (fd < 0) { rc = 1; continue; }
        for (;;) {
            ssize_t r = p_read(fd, buf, 65536);
            if (r == -EINTR) { kmfree(buf); return cmd_intr() ? cmd_intr() : 130; }
            if (r <= 0) { if (r < 0) { cmd_err("cat", nf ? argv[o.ind + k] : "-", (int)r); rc = 1; } break; }
            if (!num) { if (p_write(1, buf, (size_t)r) < 0) { kmfree(buf); return 1; } continue; }
            struct bw w = { .fd = 1 };
            for (ssize_t i = 0; i < r; i++) {
                if (bol) { bw_printf(&w, "%6ld\t", ++line); bol = 0; }
                bw_ch(&w, buf[i]);
                if (buf[i] == '\n') bol = 1;
            }
            bw_flush(&w);
        }
        if (fd) p_close(fd);
    }
    kmfree(buf);
    return rc;
}

/* ------------------------------------------------------- cp, mv, rm ... */
static int ask(const char *fmt, const char *a)
{
    p_dprintf(2, fmt, a);
    char c = 'n', d;
    if (p_read(0, &c, 1) <= 0) return 0;
    d = c;
    while (d != '\n' && p_read(0, &d, 1) == 1) { }
    return c == 'y' || c == 'Y';
}
static int all_zero(const char *b, size_t n)
{
    const uint64_t *q = (const uint64_t *)b;
    for (size_t i = 0; i < n / 8; i++) if (q[i]) return 0;
    for (size_t i = n / 8 * 8; i < n; i++) if (b[i]) return 0;
    return 1;
}
static int write_all(int out, const char *b, size_t n)
{
    for (size_t k = 0; k < n; ) {                         /* a full disk takes a part, and says so only at the next try */
        ssize_t w = p_write(out, b + k, n - k);
        if (w > 0) k += (size_t)w;
        else return w ? (int)w : -ENOSPC;
    }
    return 0;
}
/* storage: big files (a virtual machine's 74 GB disk image) between drives: 1 MiB at a time, and a sparse source
 * (fewer blocks than its size) stays sparse: its zero pieces of 64 KiB are skipped, not written (as GNU cp's --sparse=auto) */
#define CP_BUF  (1u << 20)
#define CP_HOLE 65536u
static int copy_file(const char *src, const char *dst, const struct vfs_stat *st, int preserve)
{
    int in = p_open(src, O_RDONLY, 0);
    if (in < 0) return in;
    int out = p_open(dst, O_WRONLY | O_CREAT | O_TRUNC, st->mode & 0777);
    if (out < 0) { p_close(in); return out; }
    size_t cap = CP_BUF;
    char *buf = kmalloc(cap);
    if (!buf) buf = kmalloc(cap = CP_HOLE);
    int e = buf ? 0 : -ENOMEM, sparse = S_ISREG(st->mode) && st->blocks * 512 < st->size;
    uint64_t hole = 0;
    while (!e) {
        ssize_t r = p_read(in, buf, cap);
        if (r < 0) { e = (int)r; break; }
        if (!r) break;
        for (size_t k = 0; k < (size_t)r && !e; ) {
            size_t n = (size_t)r - k < CP_HOLE ? (size_t)r - k : CP_HOLE;
            if (sparse && all_zero(buf + k, n)) { hole += n; k += n; continue; }
            if (hole) {
                if (p_lseek(out, (int64_t)hole, 1) < 0) { e = -EIO; break; }      /* SEEK_CUR: a hole in the copy */
                hole = 0;
            }
            e = write_all(out, buf + k, n);
            k += n;
        }
    }
    if (!e && hole) {                                     /* it ends in zeros: its last byte is written, so the size is right */
        if (p_lseek(out, (int64_t)hole - 1, 1) < 0) e = -EIO;
        else e = write_all(out, "", 1);
    }
    kmfree(buf);
    p_close(in);
    int ce = p_close(out);
    if (!e && ce < 0) e = ce;
    char abs[VFS_PATH_MAX];
    if (!e && preserve && !p_abspath(dst, abs, sizeof abs)) { vfs_chmod(abs, st->mode & 07777); vfs_utime(abs, st->mtime); }
    return e;
}
struct cpo { int r, i, f, v, p, n, l; };      /* l (mv): a link stays a link, and what can't be copied is an error */
static int cp_one(const char *src, const char *dst, struct cpo *o)
{
    struct vfs_stat st, dt;
    int e;
    if (o->l && !p_lstat(src, &st) && S_ISLNK(st.mode)) {
        char sabs[VFS_PATH_MAX], dabs[VFS_PATH_MAX], to[VFS_PATH_MAX];
        p_abspath(src, sabs, sizeof sabs);
        p_abspath(dst, dabs, sizeof dabs);
        ssize_t k = vfs_readlink(sabs, to, sizeof to - 1);
        if (k >= 0) { to[k] = 0; if (!p_lstat(dst, &dt) && !S_ISDIR(dt.mode)) vfs_unlink(dabs); k = vfs_symlink(to, dabs); }
        if (k < 0) { p_dprintf(2, "cp: cannot create symbolic link '%s': %s\n", dst, kstrerror((int)k)); return 1; }
        return 0;
    }
    e = p_stat(src, &st);
    if (e) { p_dprintf(2, "cp: cannot stat '%s': %s\n", src, kstrerror(e)); return 1; }
    if (S_ISDIR(st.mode)) {
        if (!o->r) { p_dprintf(2, "cp: -r not specified; omitting directory '%s'\n", src); return 1; }
        char sabs[VFS_PATH_MAX], dabs[VFS_PATH_MAX];
        p_abspath(src, sabs, sizeof sabs);
        p_abspath(dst, dabs, sizeof dabs);
        size_t sl = strlen(sabs);
        if (!strncmp(dabs, sabs, sl) && (dabs[sl] == '/' || !dabs[sl])) { p_dprintf(2, "cp: cannot copy a directory, '%s', into itself, '%s'\n", src, dst); return 1; }
        if (p_stat(dst, &dt)) {
            if ((e = vfs_mkdir(dabs, st.mode & 0777))) { p_dprintf(2, "cp: cannot create directory '%s': %s\n", dst, kstrerror(e)); return 1; }
            if (o->v) p_printf("'%s' -> '%s'\n", src, dst);
        }
        int err;
        vfs_file *d = vfs_open(sabs, O_RDONLY | O_DIRECTORY, 0, &err);
        if (!d) return 1;
        struct vfs_dirent de;
        int rc = 0, k;
        while ((k = vfs_readdir(d, &de)) == 1) {
            if (!strcmp(de.name, ".") || !strcmp(de.name, "..")) continue;
            char s2[VFS_PATH_MAX], d2[VFS_PATH_MAX];
            join(s2, sizeof s2, src, de.name);
            join(d2, sizeof d2, dst, de.name);
            rc |= cp_one(s2, d2, o);
        }
        vfs_close(d);
        if (k < 0) { p_dprintf(2, "cp: cannot read all of the directory '%s': %s\n", src, kstrerror(k)); rc = 1; }
        if (o->p) { vfs_chmod(dabs, st.mode & 07777); vfs_utime(dabs, st.mtime); }
        return rc;
    }
    if (o->l && !S_ISREG(st.mode)) { p_dprintf(2, "cp: cannot copy '%s': not a regular file\n", src); return 1; }
    if (!p_stat(dst, &dt)) {
        if (dt.ino == st.ino && dt.dev == st.dev) { p_dprintf(2, "cp: '%s' and '%s' are the same file\n", src, dst); return 1; }
        if (o->n) return 0;
        if (o->i && !ask("cp: overwrite '%s'? ", dst)) return 0;
    }
    e = copy_file(src, dst, &st, o->p);
    if (e) { p_dprintf(2, "cp: cannot create regular file '%s': %s\n", dst, kstrerror(e)); return 1; }
    if (o->v) p_printf("'%s' -> '%s'\n", src, dst);
    return 0;
}
static int rm_one(const char *path, int rec, int force, int inter, int verbose);
static int cp_mv(int argc, char **argv, int mv)
{
    struct cpo co = {0};
    struct cmd_opt o = {0};
    int c;
    while ((c = cmd_getopt(&o, argc, argv, mv ? "ifvn" : "rRifvpan")) != -1) {
        switch (c) {
        case 'r': case 'R': co.r = 1; break;
        case 'a': co.r = co.p = 1; break;
        case 'i': co.i = 1; co.n = 0; break;
        case 'f': co.i = 0; co.f = 1; break;
        case 'n': co.n = 1; co.i = 0; break;
        case 'v': co.v = 1; break;
        case 'p': co.p = 1; break;
        default: return 1;
        }
    }
    int n = argc - o.ind;
    const char *prog = mv ? "mv" : "cp";
    if (n < 1) { p_dprintf(2, "%s: missing file operand\n", prog); return 1; }
    if (n < 2) { p_dprintf(2, "%s: missing destination file operand after '%s'\n", prog, argv[o.ind]); return 1; }
    const char *dest = argv[argc - 1];
    struct vfs_stat dt;
    int dir = !p_stat(dest, &dt) && S_ISDIR(dt.mode);
    if (n > 2 && !dir) { p_dprintf(2, "%s: target '%s' is not a directory\n", prog, dest); return 1; }
    int rc = 0;
    for (int i = o.ind; i < argc - 1; i++) {
        char target[VFS_PATH_MAX];
        if (dir) join(target, sizeof target, dest, base_of(argv[i]));
        else strlcpy(target, dest, sizeof target);
        if (!mv) { rc |= cp_one(argv[i], target, &co); continue; }
        struct vfs_stat st, tt;
        int e = p_lstat(argv[i], &st);
        if (e) { p_dprintf(2, "mv: cannot stat '%s': %s\n", argv[i], kstrerror(e)); rc = 1; continue; }
        if (!p_stat(target, &tt)) {
            if (co.n) continue;
            if (co.i && !ask("mv: overwrite '%s'? ", target)) continue;
        }
        char a[VFS_PATH_MAX], b[VFS_PATH_MAX];
        p_abspath(argv[i], a, sizeof a);
        p_abspath(target, b, sizeof b);
        e = vfs_rename(a, b);
        if (e == -EXDEV) {
            /* another file system: copy all of it, and remove it here only when every part of it has arrived */
            struct cpo all = { .r = 1, .p = 1, .l = 1 };
            struct vfs_stat lt;
            e = 0;
            if (!p_lstat(target, &lt)) {                /* like a rename: a folder takes only an empty folder's place, a file a file's */
                if (S_ISDIR(st.mode)) e = S_ISDIR(lt.mode) ? vfs_rmdir(b) : -ENOTDIR;
                else if (S_ISDIR(lt.mode)) e = -EISDIR;
                else if (S_ISLNK(lt.mode)) e = vfs_unlink(b);
            }
            if (!e && cp_one(argv[i], target, &all)) { p_dprintf(2, "mv: '%s' stays where it is: the copy in '%s' is not complete\n", argv[i], target); rc = 1; continue; }
            if (!e && rm_one(argv[i], 1, 0, 0, 0)) { rc = 1; continue; }
        }
        if (e) { p_dprintf(2, "mv: cannot move '%s' to '%s': %s\n", argv[i], target, kstrerror(e)); rc = 1; continue; }
        if (co.v) p_printf("renamed '%s' -> '%s'\n", argv[i], target);
    }
    return rc;
}
static int cp_main(int argc, char **argv) { return cp_mv(argc, argv, 0); }
static int mv_main(int argc, char **argv) { return cp_mv(argc, argv, 1); }
static int rm_one(const char *path, int rec, int force, int inter, int verbose)
{
    struct vfs_stat st;
    char abs[VFS_PATH_MAX];
    int e = p_lstat(path, &st);
    if (e) { if (force) return 0; p_dprintf(2, "rm: cannot remove '%s': %s\n", path, kstrerror(e)); return 1; }
    p_abspath(path, abs, sizeof abs);
    if (!strcmp(abs, "/")) { p_dprintf(2, "rm: it is dangerous to operate recursively on '/'\n"); return 1; }
    if (S_ISDIR(st.mode)) {
        if (!rec) { p_dprintf(2, "rm: cannot remove '%s': Is a directory\n", path); return 1; }
        if (inter && !ask("rm: descend into directory '%s'? ", path)) return 0;
        int err, rc = 0;
        for (;;) {                       /* re-open after each removal: simple and safe */
            vfs_file *d = vfs_open(abs, O_RDONLY | O_DIRECTORY, 0, &err);
            if (!d) break;
            struct vfs_dirent de;
            char child[VFS_PATH_MAX] = "";
            while (vfs_readdir(d, &de) == 1) {
                if (!strcmp(de.name, ".") || !strcmp(de.name, "..")) continue;
                join(child, sizeof child, path, de.name);
                break;
            }
            vfs_close(d);
            if (!child[0]) break;
            int r = rm_one(child, rec, force, inter, verbose);
            rc |= r;
            if (r) break;
        }
        if (inter && !ask("rm: remove directory '%s'? ", path)) return rc;
        e = vfs_rmdir(abs);
        if (e) { p_dprintf(2, "rm: cannot remove '%s': %s\n", path, kstrerror(e)); return 1; }
        if (verbose) p_printf("removed directory '%s'\n", path);
        return rc;
    }
    if (inter && !ask("rm: remove regular file '%s'? ", path)) return 0;
    e = vfs_unlink(abs);
    if (e) { p_dprintf(2, "rm: cannot remove '%s': %s\n", path, kstrerror(e)); return 1; }
    if (verbose) p_printf("removed '%s'\n", path);
    return 0;
}
static int rm_main(int argc, char **argv)
{
    int r = 0, f = 0, i = 0, v = 0, c;
    struct cmd_opt o = {0};
    while ((c = cmd_getopt(&o, argc, argv, "rRfiv")) != -1) {
        if (c == 'r' || c == 'R') r = 1; else if (c == 'f') { f = 1; i = 0; } else if (c == 'i') { i = 1; f = 0; } else if (c == 'v') v = 1; else return 1;
    }
    if (o.ind >= argc) { if (f) return 0; p_dprintf(2, "rm: missing operand\n"); return 1; }
    int rc = 0;
    for (int k = o.ind; k < argc; k++) rc |= rm_one(argv[k], r, f, i, v);
    return rc;
}
static int mkdir_main(int argc, char **argv)
{
    int p = 0, v = 0, c;
    uint32_t mode = 0777;
    struct cmd_opt o = {0};
    while ((c = cmd_getopt(&o, argc, argv, "pvm:")) != -1) {
        if (c == 'p') p = 1; else if (c == 'v') v = 1; else if (c == 'm') mode = (uint32_t)kstrtoul(o.arg, 0, 8); else return 1;
    }
    if (o.ind >= argc) { p_dprintf(2, "mkdir: missing operand\n"); return 1; }
    int rc = 0;
    for (int k = o.ind; k < argc; k++) {
        char abs[VFS_PATH_MAX];
        p_abspath(argv[k], abs, sizeof abs);
        if (p) {
            /* create each missing component, reporting it with -v */
            char part[VFS_PATH_MAX];
            const char *s = argv[k];
            size_t len = strlen(s);
            for (size_t i = 1; i <= len; i++) {
                if (i < len && s[i] != '/') continue;
                memcpy(part, s, i);
                part[i] = 0;
                struct vfs_stat st;
                if (!p_stat(part, &st)) {
                    if (!S_ISDIR(st.mode)) { p_dprintf(2, "mkdir: cannot create directory '%s': Not a directory\n", argv[k]); rc = 1; break; }
                    continue;
                }
                char pa[VFS_PATH_MAX];
                p_abspath(part, pa, sizeof pa);
                int e = vfs_mkdir(pa, mode & ~p_umask(p_umask(0)));
                if (e && e != -EEXIST) { p_dprintf(2, "mkdir: cannot create directory '%s': %s\n", part, kstrerror(e)); rc = 1; break; }
                if (v) p_printf("mkdir: created directory '%s'\n", part);
            }
            continue;
        }
        int e = vfs_mkdir(abs, mode & ~p_umask(p_umask(0)));
        if (e) { p_dprintf(2, "mkdir: cannot create directory '%s': %s\n", argv[k], kstrerror(e)); rc = 1; }
        else if (v) p_printf("mkdir: created directory '%s'\n", argv[k]);
    }
    return rc;
}
static int rmdir_main(int argc, char **argv)
{
    int rc = 0, k = 1, par = 0;
    if (k < argc && !strcmp(argv[k], "-p")) { par = 1; k++; }
    if (k >= argc) { p_dprintf(2, "rmdir: missing operand\n"); return 1; }
    for (; k < argc; k++) {
        char abs[VFS_PATH_MAX];
        p_abspath(argv[k], abs, sizeof abs);
        int e = vfs_rmdir(abs);
        if (e) { p_dprintf(2, "rmdir: failed to remove '%s': %s\n", argv[k], kstrerror(e)); rc = 1; continue; }
        if (par) {
            char *s;
            while ((s = strrchr(abs, '/')) && s != abs) { *s = 0; if (vfs_rmdir(abs)) break; }
        }
    }
    return rc;
}
static int touch_main(int argc, char **argv)
{
    int nocreate = 0, c, rc = 0;
    struct cmd_opt o = {0};
    while ((c = cmd_getopt(&o, argc, argv, "cam")) != -1) { if (c == 'c') nocreate = 1; else if (c != 'a' && c != 'm') return 1; }
    if (o.ind >= argc) { p_dprintf(2, "touch: missing file operand\n"); return 1; }
    for (int k = o.ind; k < argc; k++) {
        struct vfs_stat st;
        char abs[VFS_PATH_MAX];
        p_abspath(argv[k], abs, sizeof abs);
        if (p_stat(argv[k], &st)) {
            if (nocreate) continue;
            int fd = p_open(argv[k], O_WRONLY | O_CREAT, 0666);
            if (fd < 0) { p_dprintf(2, "touch: cannot touch '%s': %s\n", argv[k], kstrerror(fd)); rc = 1; continue; }
            p_close(fd);
        } else vfs_utime(abs, clock_time());
    }
    return rc;
}
static int ln_main(int argc, char **argv)
{
    int sym = 0, force = 0, c;
    struct cmd_opt o = {0};
    while ((c = cmd_getopt(&o, argc, argv, "sfv")) != -1) { if (c == 's') sym = 1; else if (c == 'f') force = 1; else if (c != 'v') return 1; }
    if (argc - o.ind < 1) { p_dprintf(2, "ln: missing file operand\n"); return 1; }
    const char *target = argv[o.ind];
    char link[VFS_PATH_MAX];
    if (argc - o.ind >= 2) strlcpy(link, argv[o.ind + 1], sizeof link);
    else strlcpy(link, base_of(target), sizeof link);
    struct vfs_stat st;
    if (!p_stat(link, &st) && S_ISDIR(st.mode)) { char t[VFS_PATH_MAX]; join(t, sizeof t, link, base_of(target)); strlcpy(link, t, sizeof link); }
    char abs[VFS_PATH_MAX];
    p_abspath(link, abs, sizeof abs);
    if (force) vfs_unlink(abs);
    if (!sym) { p_dprintf(2, "ln: failed to create hard link '%s' => '%s': Operation not permitted\n", link, target); return 1; }
    int e = vfs_symlink(target, abs);
    if (e) { p_dprintf(2, "ln: failed to create symbolic link '%s': %s\n", link, kstrerror(e)); return 1; }
    return 0;
}
static int basename_main(int argc, char **argv)
{
    if (argc < 2) { p_dprintf(2, "basename: missing operand\n"); return 1; }
    char t[VFS_PATH_MAX];
    strlcpy(t, argv[1], sizeof t);
    size_t l = strlen(t);
    while (l > 1 && t[l - 1] == '/') t[--l] = 0;
    char *b = strrchr(t, '/');
    b = b && b[1] ? b + 1 : (l == 1 && t[0] == '/' ? t : b ? b + 1 : t);
    if (argc > 2) { size_t bl = strlen(b), sl = strlen(argv[2]); if (sl < bl && !strcmp(b + bl - sl, argv[2])) b[bl - sl] = 0; }
    p_printf("%s\n", b);
    return 0;
}
static int dirname_main(int argc, char **argv)
{
    if (argc < 2) { p_dprintf(2, "dirname: missing operand\n"); return 1; }
    char t[VFS_PATH_MAX];
    strlcpy(t, argv[1], sizeof t);
    size_t l = strlen(t);
    while (l > 1 && t[l - 1] == '/') t[--l] = 0;
    char *s = strrchr(t, '/');
    if (!s) strlcpy(t, ".", sizeof t);
    else { while (s > t && s[-1] == '/') s--; if (s == t) s++; *s = 0; }
    p_printf("%s\n", t);
    return 0;
}
static int realpath_main(int argc, char **argv)
{
    int rc = 0, k = 1;
    if (k < argc && argv[k][0] == '-' && argv[k][1]) k++;
    if (k >= argc) { p_dprintf(2, "%s: missing operand\n", argv[0]); return 1; }
    int is_readlink = !strcmp(argv[0], "readlink");
    int canon = !is_readlink || k == 2;
    for (; k < argc; k++) {
        char abs[VFS_PATH_MAX], out[VFS_PATH_MAX];
        p_abspath(argv[k], abs, sizeof abs);
        if (!canon) {
            ssize_t n = vfs_readlink(abs, out, sizeof out - 1);
            if (n < 0) { rc = 1; continue; }
            out[n] = 0;
            p_printf("%s\n", out);
            continue;
        }
        int e = vfs_realpath(abs, out, sizeof out);
        if (e) { if (!is_readlink) p_dprintf(2, "realpath: %s: %s\n", argv[k], kstrerror(e)); rc = 1; continue; }
        p_printf("%s\n", out);
    }
    return rc;
}
static void fmt_time(char *out, int64_t t)
{
    struct clock_tm tm;
    clock_localtime(t, &tm);
    char z[16];
    clock_strftime(z, sizeof z, "%z", &tm);
    ksnprintf(out, 64, "%04d-%02d-%02d %02d:%02d:%02d.000000000 %s", tm.year, tm.mon, tm.mday, tm.hour, tm.min, tm.sec, z);
}
static const char *stat_type(uint32_t m, uint64_t size)
{
    return S_ISREG(m) ? (size ? "regular file" : "regular empty file") : S_ISDIR(m) ? "directory" : S_ISLNK(m) ? "symbolic link" :
           S_ISCHR(m) ? "character special file" : S_ISBLK(m) ? "block special file" : S_ISFIFO(m) ? "fifo" : "socket";
}
/* wg-laptop: GNU's -c FORMAT and --printf=FORMAT (scripts ask `stat -c %a FILE`; wg-quick `stat -c '0%#a'`) */
static void stat_fmt(const char *f, const char *name, const struct vfs_stat *st, int esc)
{
    char o[1024], t[64];
    size_t n = 0;
    for (; *f && n < sizeof o - 80; f++) {
        if (esc && *f == '\\' && f[1]) {
            f++;
            o[n++] = *f == 'n' ? '\n' : *f == 't' ? '\t' : *f == 'r' ? '\r' : *f == '0' ? 0 : *f;
            continue;
        }
        if (*f != '%' || !f[1]) { o[n++] = *f; continue; }
        int alt = 0;
        while (f[1] == '#') { alt = 1; f++; }
        f++;
        const char *s = 0;
        switch (*f) {
        case '%': s = "%"; break;
        case 'a': ksnprintf(t, sizeof t, alt ? "%#o" : "%o", st->mode & 07777); s = t; break;
        case 'A': mode_str(st->mode, t); s = t; break;
        case 'b': ksnprintf(t, sizeof t, "%llu", (unsigned long long)st->blocks); s = t; break;
        case 'B': s = "512"; break;
        case 'd': ksnprintf(t, sizeof t, "%u", (unsigned)st->dev); s = t; break;
        case 'D': ksnprintf(t, sizeof t, "%x", (unsigned)st->dev); s = t; break;
        case 'f': ksnprintf(t, sizeof t, "%x", st->mode); s = t; break;
        case 'F': s = stat_type(st->mode, st->size); break;
        case 'g': ksnprintf(t, sizeof t, "%u", st->gid); s = t; break;
        case 'G': s = uname_of(st->gid); break;
        case 'h': ksnprintf(t, sizeof t, "%u", st->nlink ? st->nlink : 1); s = t; break;
        case 'i': ksnprintf(t, sizeof t, "%llu", (unsigned long long)st->ino); s = t; break;
        case 'n': s = name; break;
        case 'N': ksnprintf(t, sizeof t, "'%s'", name); s = t; break;
        case 'o': ksnprintf(t, sizeof t, "%u", st->blksize ? st->blksize : 4096); s = t; break;
        case 's': ksnprintf(t, sizeof t, "%llu", (unsigned long long)st->size); s = t; break;
        case 't': ksnprintf(t, sizeof t, "%x", (unsigned)(st->rdev >> 8)); s = t; break;
        case 'T': ksnprintf(t, sizeof t, "%x", (unsigned)(st->rdev & 255)); s = t; break;
        case 'u': ksnprintf(t, sizeof t, "%u", st->uid); s = t; break;
        case 'U': s = uname_of(st->uid); break;
        case 'w': s = "-"; break;
        case 'W': s = "0"; break;
        case 'x': fmt_time(t, st->atime); s = t; break;
        case 'y': fmt_time(t, st->mtime); s = t; break;
        case 'z': fmt_time(t, st->ctime); s = t; break;
        case 'X': ksnprintf(t, sizeof t, "%lld", (long long)st->atime); s = t; break;
        case 'Y': ksnprintf(t, sizeof t, "%lld", (long long)st->mtime); s = t; break;
        case 'Z': ksnprintf(t, sizeof t, "%lld", (long long)st->ctime); s = t; break;
        default: t[0] = '?'; t[1] = 0; s = t; break;
        }
        while (*s && n < sizeof o - 80) o[n++] = *s++;
    }
    if (!esc) o[n++] = '\n';
    o[n] = 0;
    p_printf("%s", o);
}
static int stat_main(int argc, char **argv)
{
    int rc = 0, follow = 0, esc = 0, files = 0;
    const char *fmt = 0;
    for (int k = 1; k < argc; k++) {
        const char *a = argv[k];
        if (!strcmp(a, "-L") || !strcmp(a, "--dereference")) { follow = 1; argv[k] = 0; }
        else if ((!strcmp(a, "-c") || !strcmp(a, "--format")) && k + 1 < argc) { fmt = argv[k + 1]; esc = 0; argv[k] = argv[k + 1] = 0; k++; }
        else if (!strncmp(a, "--format=", 9)) { fmt = a + 9; esc = 0; argv[k] = 0; }
        else if (!strncmp(a, "--printf=", 9)) { fmt = a + 9; esc = 1; argv[k] = 0; }
        else if (!strcmp(a, "--printf") && k + 1 < argc) { fmt = argv[k + 1]; esc = 1; argv[k] = argv[k + 1] = 0; k++; }
        else if (!strncmp(a, "-c", 2) && a[2]) { fmt = a + 2; esc = 0; argv[k] = 0; }
        else files++;
    }
    if (!files) { p_dprintf(2, "stat: missing operand\n"); return 1; }
    for (int k = 1; k < argc; k++) {
        if (!argv[k]) continue;
        struct vfs_stat st;
        int e = follow ? p_stat(argv[k], &st) : p_lstat(argv[k], &st);
        if (e) { p_dprintf(2, "stat: cannot statx '%s': %s\n", argv[k], kstrerror(e)); rc = 1; continue; }
        if (fmt) { stat_fmt(fmt, argv[k], &st, esc); continue; }
        char m[12], a[64], mo[64], ch[64];
        mode_str(st.mode, m);
        const char *type = stat_type(st.mode, st.size);
        fmt_time(a, st.atime); fmt_time(mo, st.mtime); fmt_time(ch, st.ctime);
        p_printf("  File: %s\n  Size: %-15llu Blocks: %-10llu IO Block: %-6u %s\nDevice: %u,%u\tInode: %-11llu Links: %u\n"
                 "Access: (%04o/%s)  Uid: (%5u/%8s)   Gid: (%5u/%8s)\nAccess: %s\nModify: %s\nChange: %s\n Birth: -\n",
                 argv[k], (unsigned long long)st.size, (unsigned long long)st.blocks, st.blksize ? st.blksize : 4096, type,
                 st.dev >> 8, st.dev & 255, (unsigned long long)st.ino, st.nlink, st.mode & 07777, m,
                 st.uid, uname_of(st.uid), st.gid, uname_of(st.gid), a, mo, ch);
    }
    return rc;
}
static int file_main(int argc, char **argv)
{
    int rc = 0;
    if (argc < 2) { p_dprintf(2, "Usage: file FILE...\n"); return 1; }
    for (int k = 1; k < argc; k++) {
        struct vfs_stat st;
        const char *t;
        char buf[512], lt[VFS_PATH_MAX + 32];
        if (p_lstat(argv[k], &st)) { p_printf("%s: cannot open `%s' (No such file or directory)\n", argv[k], argv[k]); continue; }
        if (S_ISDIR(st.mode)) t = "directory";
        else if (S_ISLNK(st.mode)) {
            char abs[VFS_PATH_MAX], l[VFS_PATH_MAX];
            p_abspath(argv[k], abs, sizeof abs);
            ssize_t n = vfs_readlink(abs, l, sizeof l - 1);
            l[n > 0 ? n : 0] = 0;
            ksnprintf(lt, sizeof lt, "symbolic link to %s", l);
            t = lt;
        } else if (S_ISCHR(st.mode)) t = "character special";
        else if (S_ISFIFO(st.mode)) t = "fifo (named pipe)";
        else if (!st.size) t = "empty";
        else {
            int fd = p_open(argv[k], O_RDONLY, 0);
            ssize_t n = fd >= 0 ? p_read(fd, buf, sizeof buf) : 0;
            if (fd >= 0) p_close(fd);
            int bin = 0, utf = 0;
            for (ssize_t i = 0; i < n; i++) {
                uint8_t c = (uint8_t)buf[i];
                if (!c || (c < 32 && c != '\n' && c != '\t' && c != '\r' && c != 27 && c != 12 && c != 8)) bin = 1;
                if (c >= 0x80) utf = 1;
            }
            if (n >= 4 && !memcmp(buf, "\177ELF", 4)) t = "ELF executable";
            else if (n >= 8 && !memcmp(buf, "\x89PNG", 4)) t = "PNG image data";
            else if (n >= 2 && !memcmp(buf, "BM", 2)) t = "PC bitmap";
            else if (n >= 3 && !memcmp(buf, "\xff\xd8\xff", 3)) t = "JPEG image data";
            else if (n >= 4 && !memcmp(buf, "RIFF", 4)) t = "RIFF (little-endian) data";
            else if (n >= 9 && !memcmp(buf, "#!native ", 9)) t = "DeviOS native program";
            else if (bin) t = strlen(argv[k]) > 4 && !strcmp(argv[k] + strlen(argv[k]) - 4, ".bin") ? "DeviOS i386 flat executable" : "data";
            else if (n >= 2 && buf[0] == '#' && buf[1] == '!') t = strstr(buf, "sh") ? (utf ? "POSIX shell script, Unicode text executable" : "POSIX shell script, ASCII text executable") : "script text executable";
            else t = utf ? "Unicode text, UTF-8 text" : "ASCII text";
        }
        p_printf("%s: %s\n", argv[k], t);
    }
    return rc;
}
static int chmod_apply(const char *spec, uint32_t old, uint32_t *out)
{
    char *e;
    if (k_isdigit((uint8_t)*spec)) { uint32_t m = (uint32_t)kstrtoul(spec, &e, 8); if (*e) return -1; *out = m; return 0; }
    uint32_t m = old & 07777;
    const char *s = spec;
    while (*s) {
        uint32_t who = 0;
        while (*s && strchr("ugoa", *s)) { who |= *s == 'u' ? 04700 : *s == 'g' ? 02070 : *s == 'o' ? 01007 : 07777; s++; }
        int all = !who;
        if (!who) who = 07777;
        while (*s == '+' || *s == '-' || *s == '=') {
            char op = *s++;
            uint32_t bits = 0;
            while (*s && strchr("rwxXst", *s)) {
                if (*s == 'r') bits |= 0444; else if (*s == 'w') bits |= 0222; else if (*s == 'x') bits |= 0111;
                else if (*s == 'X') { if (S_ISDIR(old) || (old & 0111)) bits |= 0111; }
                else if (*s == 's') bits |= 06000; else if (*s == 't') bits |= 01000;
                s++;
            }
            bits &= who;
            if (all && op != '=') bits &= ~p_umask(p_umask(0)) | 07000;
            if (op == '+') m |= bits; else if (op == '-') m &= ~bits; else m = (m & ~who) | bits;
        }
        if (*s == ',') s++;
        else if (*s) return -1;
    }
    *out = m;
    return 0;
}
static int chmod_rec(const char *path, const char *spec, int rec, int verbose)
{
    struct vfs_stat st;
    char abs[VFS_PATH_MAX];
    int e = p_stat(path, &st);
    if (e) { p_dprintf(2, "chmod: cannot access '%s': %s\n", path, kstrerror(e)); return 1; }
    uint32_t m;
    if (chmod_apply(spec, st.mode, &m)) { p_dprintf(2, "chmod: invalid mode: '%s'\n", spec); return 1; }
    p_abspath(path, abs, sizeof abs);
    e = vfs_chmod(abs, m);
    if (e) { p_dprintf(2, "chmod: changing permissions of '%s': %s\n", path, kstrerror(e)); return 1; }
    if (verbose) p_printf("mode of '%s' changed to %04o\n", path, m);
    int rc = 0;
    if (rec && S_ISDIR(st.mode)) {
        int err;
        vfs_file *d = vfs_open(abs, O_RDONLY | O_DIRECTORY, 0, &err);
        struct vfs_dirent de;
        while (d && vfs_readdir(d, &de) == 1) {
            if (!strcmp(de.name, ".") || !strcmp(de.name, "..")) continue;
            char sub[VFS_PATH_MAX];
            join(sub, sizeof sub, path, de.name);
            rc |= chmod_rec(sub, spec, rec, verbose);
        }
        if (d) vfs_close(d);
    }
    return rc;
}
static int chmod_main(int argc, char **argv)
{
    int rec = 0, v = 0, k = 1;
    while (k < argc && argv[k][0] == '-' && (argv[k][1] == 'R' || argv[k][1] == 'v')) { if (argv[k][1] == 'R') rec = 1; else v = 1; k++; }
    if (argc - k < 2) { p_dprintf(2, "chmod: missing operand\n"); return 1; }
    int rc = 0;
    for (int i = k + 1; i < argc; i++) rc |= chmod_rec(argv[i], argv[k], rec, v);
    return rc;
}

/* ------------------------------------------------------------ du, df */
static uint64_t du_walk(struct bw *w, const char *path, int summary, int human, int depth, int all)
{
    struct vfs_stat st;
    if (p_lstat(path, &st)) { p_dprintf(2, "du: cannot access '%s': No such file or directory\n", path); return 0; }
    uint64_t total = st.blocks ? st.blocks * 512 : (st.size + 4095) / 4096 * 4096;
    if (S_ISDIR(st.mode)) {
        char abs[VFS_PATH_MAX];
        int err;
        p_abspath(path, abs, sizeof abs);
        vfs_file *d = vfs_open(abs, O_RDONLY | O_DIRECTORY, 0, &err);
        struct vfs_dirent de;
        while (d && vfs_readdir(d, &de) == 1) {
            if (!strcmp(de.name, ".") || !strcmp(de.name, "..")) continue;
            char sub[VFS_PATH_MAX];
            join(sub, sizeof sub, path, de.name);
            total += du_walk(w, sub, summary, human, depth + 1, all);
        }
        if (d) vfs_close(d);
    } else if (!all && depth) return total;
    if (!summary || !depth) {
        char t[24];
        if (human) cmd_human(total, t); else ksnprintf(t, sizeof t, "%llu", (unsigned long long)((total + 1023) / 1024));
        bw_printf(w, "%s\t%s\n", t, path);
    }
    return total;
}
static int du_main(int argc, char **argv)
{
    int s = 0, h = 0, a = 0, c;
    struct cmd_opt o = {0};
    while ((c = cmd_getopt(&o, argc, argv, "shak")) != -1) { if (c == 's') s = 1; else if (c == 'h') h = 1; else if (c == 'a') a = 1; else if (c != 'k') return 1; }
    struct bw w = { .fd = 1 };
    if (o.ind >= argc) du_walk(&w, ".", s, h, 0, a);
    for (int k = o.ind; k < argc; k++) du_walk(&w, argv[k], s, h, 0, a);
    bw_flush(&w);
    return 0;
}
static int df_main(int argc, char **argv)
{
    int h = argc > 1 && !strcmp(argv[1], "-h");
    struct vfs_mountinfo m[16];
    int n = vfs_mounts(m, 16);
    struct bw w = { .fd = 1 };
    bw_printf(&w, h ? "%-14s %5s %5s %5s %4s %s\n" : "%-14s %10s %9s %9s %4s %s\n", "Filesystem", h ? "Size" : "1K-blocks", "Used", h ? "Avail" : "Available", "Use%", "Mounted on");
    for (int i = 0; i < n; i++) {
        struct vfs_statfs sf;
        if (vfs_statfs(m[i].target, &sf)) continue;
        uint64_t tot = sf.blocks * sf.bsize, fr = sf.bavail * sf.bsize, used = tot - sf.bfree * sf.bsize;
        int pct = tot ? (int)((used * 100 + tot - 1) / tot) : 0;
        char p[8];
        if (tot) ksnprintf(p, sizeof p, "%d%%", pct); else strlcpy(p, "-", sizeof p);
        if (h) {
            char a[16], b[16], c2[16];
            cmd_human(tot, a); cmd_human(used, b); cmd_human(fr, c2);
            bw_printf(&w, "%-14s %5s %5s %5s %4s %s\n", m[i].source, a, b, c2, p, m[i].target);
        } else bw_printf(&w, "%-14s %10llu %9llu %9llu %4s %s\n", m[i].source, (unsigned long long)(tot / 1024), (unsigned long long)(used / 1024),
                         (unsigned long long)(fr / 1024), p, m[i].target);
    }
    bw_flush(&w);
    return 0;
}
static int mount_main(int argc, char **argv)
{
    if (argc == 1) {
        struct vfs_mountinfo m[16];
        int n = vfs_mounts(m, 16);
        for (int i = 0; i < n; i++) p_printf("%s on %s type %s (%s)\n", m[i].source, m[i].target, m[i].fstype, m[i].flags & VFS_MNT_RDONLY ? "ro" : "rw");
        return 0;
    }
    const char *type = 0;
    int k = 1, ro = 0;
    for (; k < argc && argv[k][0] == '-'; k++) {
        if (!strcmp(argv[k], "-t") && k + 1 < argc) type = argv[++k];
        else if (!strcmp(argv[k], "-r")) ro = 1;
        else if (!strcmp(argv[k], "-o") && k + 1 < argc) { if (strstr(argv[++k], "ro")) ro = 1; }
    }
    if (argc - k < 2) { p_dprintf(2, "mount: bad usage\n"); return 1; }
    char tgt[VFS_PATH_MAX];
    p_abspath(argv[k + 1], tgt, sizeof tgt);
    /* a read-write mount of a disk asks the write gate (blk.c: a
     * removable disk, or a QEMU disk named in blk.scratch=); refused, it mounts read-only
     * instead of reporting rw and refusing every write.  the kernel asks the
     * gate (/proc/devctl "mount": -EROFS) */
    int e = vfs_mount(argv[k], tgt, type ? type : "auto", ro ? VFS_MNT_RDONLY : 0);
    if (e == -EROFS && !ro) {
        p_dprintf(2, "mount: %s: writes are not allowed on this disk: mounted read-only\n", argv[k]);
        e = vfs_mount(argv[k], tgt, type ? type : "auto", VFS_MNT_RDONLY);
    }
    if (e) { p_dprintf(2, "mount: %s: %s\n", tgt, kstrerror(e)); return 32; }
    return 0;
}
static int umount_main(int argc, char **argv)
{
    if (argc < 2) { p_dprintf(2, "umount: bad usage\n"); return 1; }
    char tgt[VFS_PATH_MAX];
    p_abspath(argv[argc - 1], tgt, sizeof tgt);
    int e = vfs_umount(tgt);
    if (e) { p_dprintf(2, "umount: %s: %s\n", tgt, kstrerror(e)); return 32; }
    return 0;
}
static int sync_main(int argc, char **argv) { (void)argc; (void)argv; vfs_sync(); return 0; }
static int pwd_main(int argc, char **argv) { (void)argc; (void)argv; char t[VFS_PATH_MAX]; p_getcwd(t, sizeof t); p_printf("%s\n", t); return 0; }

/* ---------------------------------------------------------------- find */
enum { F_NAME = 1, F_INAME, F_TYPE, F_SIZE, F_NEWER, F_EXEC, F_PRINT, F_NOT, F_OR, F_AND, F_TRUE, F_LP, F_RP, F_DELETE };
struct fexpr { int op; const char *arg; char **cmd; int ncmd; int64_t num; int cmpm; int64_t mt; };
struct fctx { struct fexpr *e; int n, inside_first, xdev; uint64_t dev; int maxd, mind; int printed_any; int rc; };
static int f_eval(struct fctx *c, int *i, const char *path, struct vfs_stat *st);
static int f_prim(struct fctx *c, int *i, const char *path, struct vfs_stat *st)
{
    struct fexpr *e = &c->e[*i];
    (*i)++;
    switch (e->op) {
    case F_NOT: return !f_prim(c, i, path, st);
    case F_LP: { int r = f_eval(c, i, path, st); if (*i < c->n && c->e[*i].op == F_RP) (*i)++; return r; }
    case F_NAME: case F_INAME: return !sh_fnmatch(e->arg, base_of(path), e->op == F_INAME ? FNM_CASEFOLD : 0);
    case F_TYPE: {
        char t = e->arg[0];
        uint32_t m = st->mode;
        return (t == 'f' && S_ISREG(m)) || (t == 'd' && S_ISDIR(m)) || (t == 'l' && S_ISLNK(m)) || (t == 'c' && S_ISCHR(m)) ||
               (t == 'b' && S_ISBLK(m)) || (t == 'p' && S_ISFIFO(m)); }
    case F_SIZE: {
        int64_t units = (int64_t)st->size;
        char u = e->arg[strlen(e->arg) - 1];
        int64_t div = u == 'c' ? 1 : u == 'k' ? 1024 : u == 'M' ? 1048576 : u == 'G' ? 1073741824 : 512;
        units = (units + div - 1) / div;
        return e->cmpm < 0 ? units < e->num : e->cmpm > 0 ? units > e->num : units == e->num; }
    case F_NEWER: return st->mtime > e->mt;
    case F_PRINT: p_printf("%s\n", path); c->printed_any = 1; return 1;
    case F_DELETE: { 
        char abs[VFS_PATH_MAX];
        p_abspath(path, abs, sizeof abs);
        c->printed_any = 1;
        if (!strcmp(path, ".")) return 1;
        int e2 = S_ISDIR(st->mode) ? vfs_rmdir(abs) : vfs_unlink(abs);
        if (e2) { p_dprintf(2, "find: cannot delete '%s': %s\n", path, kstrerror(e2)); c->rc = 1; }
        return !e2; }
    case F_EXEC: {
        c->printed_any = 1;
        char **av = kmalloc(sizeof(char *) * (size_t)(e->ncmd + 1));
        char *subs[16];
        int ns = 0;
        for (int k = 0; k < e->ncmd; k++) {
            if (strstr(e->cmd[k], "{}")) {
                struct sbuf b = {0};
                const char *s = e->cmd[k], *p;
                while ((p = strstr(s, "{}"))) { sb_add(&b, s, (int)(p - s)); sb_str(&b, path); s = p + 2; }
                sb_str(&b, s);
                av[k] = sb_take(&b);
                if (ns < 16) subs[ns++] = av[k];
            } else av[k] = e->cmd[k];
        }
        av[e->ncmd] = 0;
        int st2 = 1, pid = proc_spawn(av[0], av, 0, 0);
        if (pid < 0) p_dprintf(2, "find: '%s': %s\n", av[0], kstrerror(pid));
        else { while (proc_wait(pid, &st2, 0) == -EINTR) { } }
        for (int k = 0; k < ns; k++) kmfree(subs[k]);
        kmfree(av);
        return pid > 0 && st2 == 0; }
    }
    return 1;
}
static int f_and(struct fctx *c, int *i, const char *path, struct vfs_stat *st)
{
    int r = f_prim(c, i, path, st);
    while (*i < c->n && c->e[*i].op != F_OR && c->e[*i].op != F_RP) {
        if (c->e[*i].op == F_AND) (*i)++;
        if (!r) { /* skip the next primary without evaluating */
            int depth = 0;
            do {
                if (c->e[*i].op == F_NOT) { (*i)++; continue; }
                if (c->e[*i].op == F_LP) depth++;
                if (c->e[*i].op == F_RP) depth--;
                (*i)++;
            } while (*i < c->n && depth > 0);
            continue;
        }
        r = f_prim(c, i, path, st);
    }
    return r;
}
static int f_eval(struct fctx *c, int *i, const char *path, struct vfs_stat *st)
{
    int r = f_and(c, i, path, st);
    while (*i < c->n && c->e[*i].op == F_OR) {
        (*i)++;
        if (r) {
            int depth = 0;
            while (*i < c->n && (depth > 0 || (c->e[*i].op != F_OR && c->e[*i].op != F_RP))) {
                if (c->e[*i].op == F_LP) depth++;
                if (c->e[*i].op == F_RP) depth--;
                (*i)++;
            }
            continue;
        }
        r = f_and(c, i, path, st);
    }
    return r;
}
static void f_test(struct fctx *c, const char *path, int depth, struct vfs_stat *st)
{
    if (depth < c->mind) return;
    int i = 0, saved = c->printed_any;
    c->printed_any = 0;
    int r = c->n ? f_eval(c, &i, path, st) : 1;
    if (r && !c->printed_any) p_printf("%s\n", path);
    c->printed_any = saved;
}
static void f_walk(struct fctx *c, const char *path, int depth)
{
    struct vfs_stat st;
    if (p_lstat(path, &st)) { p_dprintf(2, "find: '%s': No such file or directory\n", path); c->rc = 1; return; }
    if (!depth) c->dev = st.dev;
    if (!c->inside_first) f_test(c, path, depth, &st);
    if (S_ISDIR(st.mode) && (c->maxd < 0 || depth < c->maxd) && !(c->xdev && st.dev != c->dev)) {
        char abs[VFS_PATH_MAX];
        int err;
        p_abspath(path, abs, sizeof abs);
        vfs_file *d = vfs_open(abs, O_RDONLY | O_DIRECTORY, 0, &err);
        struct vfs_dirent de;
        struct sbuf names = {0};                        /* all of them first: the folder may change under us (-delete, -exec rm) */
        while (d && vfs_readdir(d, &de) == 1)
            if (strcmp(de.name, ".") && strcmp(de.name, "..")) sb_add(&names, de.name, (int)strlen(de.name) + 1);
        if (d) vfs_close(d);
        for (int k = 0; k < names.n && !p_signal_pending(); k += (int)strlen(names.s + k) + 1) {
            char sub[VFS_PATH_MAX];
            join(sub, sizeof sub, path, names.s + k);
            f_walk(c, sub, depth + 1);
        }
        kmfree(names.s);
    }
    if (c->inside_first && !p_signal_pending()) f_test(c, path, depth, &st);
}
static int find_main(int argc, char **argv)
{
    int k = 1;
    char *paths[32];
    int np = 0;
    while (k < argc && argv[k][0] != '-' && strcmp(argv[k], "!") && strcmp(argv[k], "(") && np < 32) paths[np++] = argv[k++];
    if (!np) paths[np++] = ".";
    struct fctx c = { .maxd = -1, .mind = 0 };
    c.e = kzalloc(sizeof(struct fexpr) * (size_t)(argc + 1));
    int has_action = 0;
    for (; k < argc; k++) {
        const char *a = argv[k];
        struct fexpr *e = &c.e[c.n];
        if (!strcmp(a, "-maxdepth") && k + 1 < argc) { c.maxd = (int)kstrtol(argv[++k], 0, 10); continue; }
        if (!strcmp(a, "-mindepth") && k + 1 < argc) { c.mind = (int)kstrtol(argv[++k], 0, 10); continue; }
        if (!strcmp(a, "-name") || !strcmp(a, "-iname") || !strcmp(a, "-type") || !strcmp(a, "-size") || !strcmp(a, "-newer")) {
            if (k + 1 >= argc) { p_dprintf(2, "find: missing argument to '%s'\n", a); return 1; }
            e->op = a[1] == 'n' ? (a[2] == 'a' ? F_NAME : F_NEWER) : a[1] == 'i' ? F_INAME : a[1] == 't' ? F_TYPE : F_SIZE;
            e->arg = argv[++k];
            if (e->op == F_SIZE) {
                const char *s = e->arg;
                if (*s == '+') { e->cmpm = 1; s++; } else if (*s == '-') { e->cmpm = -1; s++; }
                e->num = kstrtoll(s, 0, 10);
            }
            if (e->op == F_NEWER) { struct vfs_stat st; if (p_stat(e->arg, &st)) { p_dprintf(2, "find: '%s': No such file or directory\n", e->arg); return 1; } e->mt = st.mtime; }
        } else if (!strcmp(a, "-print")) { e->op = F_PRINT; has_action = 1; }
        else if (!strcmp(a, "-delete")) { e->op = F_DELETE; has_action = 1; c.inside_first = 1; }
        else if (!strcmp(a, "-exec")) {
            e->op = F_EXEC;
            e->cmd = argv + k + 1;
            int j = k + 1;
            while (j < argc && strcmp(argv[j], ";") && strcmp(argv[j], "+")) j++;
            if (j >= argc) { p_dprintf(2, "find: missing argument to '-exec'\n"); return 1; }
            e->ncmd = j - k - 1;
            k = j;
            has_action = 1;
        }
        else if (!strcmp(a, "!") || !strcmp(a, "-not")) e->op = F_NOT;
        else if (!strcmp(a, "-o") || !strcmp(a, "-or")) e->op = F_OR;
        else if (!strcmp(a, "-a") || !strcmp(a, "-and")) e->op = F_AND;
        else if (!strcmp(a, "(")) e->op = F_LP;
        else if (!strcmp(a, ")")) e->op = F_RP;
        else if (!strcmp(a, "-depth")) { c.inside_first = 1; continue; }
        else if (!strcmp(a, "-xdev") || !strcmp(a, "-mount")) { c.xdev = 1; continue; }
        else if (!strcmp(a, "-print0")) continue;
        else { p_dprintf(2, "find: unknown predicate '%s'\n", a); return 1; }
        c.n++;
    }
    (void)has_action;
    for (int i = 0; i < np; i++) f_walk(&c, paths[i], 0);
    kmfree(c.e);
    return c.rc;
}

static const struct proc_prog file_progs[] = {
    { "ls", ls_main, "list directory contents", "Usage: ls [-laAhR1dtSrF] [FILE]...\n" },
    { "cat", cat_main, "concatenate files to standard output", "Usage: cat [-n] [FILE]...\n" },
    { "cp", cp_main, "copy files and directories", "Usage: cp [-rifvpn] SOURCE... DEST\n" },
    { "mv", mv_main, "move (rename) files", "Usage: mv [-ifvn] SOURCE... DEST\n" },
    { "rm", rm_main, "remove files or directories", "Usage: rm [-rfiv] FILE...\n" },
    { "mkdir", mkdir_main, "make directories", "Usage: mkdir [-pv] [-m MODE] DIR...\n" },
    { "rmdir", rmdir_main, "remove empty directories", "Usage: rmdir [-p] DIR...\n" },
    { "touch", touch_main, "change file timestamps or create files", "Usage: touch [-c] FILE...\n" },
    { "ln", ln_main, "make links between files", "Usage: ln -s [-f] TARGET [LINK]\n" },
    { "basename", basename_main, "strip directory and suffix", "Usage: basename NAME [SUFFIX]\n" },
    { "dirname", dirname_main, "strip the last component", "Usage: dirname NAME\n" },
    { "realpath", realpath_main, "print the resolved path", 0 },
    { "readlink", realpath_main, "print a symbolic link's target", "Usage: readlink [-f] FILE...\n" },
    { "stat", stat_main, "display file status", 0 },
    { "file", file_main, "determine file type", 0 },
    { "chmod", chmod_main, "change file mode bits", "Usage: chmod [-Rv] MODE FILE...\n" },
    { "du", du_main, "estimate file space usage", "Usage: du [-sha] [FILE]...\n" },
    { "df", df_main, "report file system space usage", "Usage: df [-h]\n" },
    { "mount", mount_main, "mount a file system, or list mounts", "Usage: mount [-t TYPE] [-r] SOURCE DIR\n" },
    { "umount", umount_main, "unmount a file system", 0 },
    { "sync", sync_main, "flush file system buffers", 0 },
    { "pwd", pwd_main, "print the working directory", 0 },
    { "find", find_main, "search for files", "Usage: find [PATH]... [-maxdepth N] [-mindepth N] [EXPRESSION]\n"
      "  -name PAT -iname PAT -type [fdlcbp] -size [+-]N[ckMG] -newer FILE -print -delete -exec CMD {} \\; ! -o -a ( )\n" },
};
void cmd_file_register(void)
{
    for (unsigned i = 0; i < sizeof file_progs / sizeof file_progs[0]; i++) proc_register(&file_progs[i]);
}
