/* dvtar.c -- DeviOS's tar: checks and unpacks upstream source tarballs
 * (.tar, .tar.gz, .tar.xz) inside the OS, and writes plain ustar archives.
 *
 *   dvtar -x -f FILE [-C DIR] [--sha256 HEX] [--strip-components N] [-v]
 *   dvtar -t -f FILE [--sha256 HEX] [-v]
 *   dvtar --sha256 HEX -f FILE            (only check)
 *   dvtar -c -f OUT.tar [-C DIR] [-v] PATH...
 *
 * The input's kind comes from its first bytes (gzip 1f 8b, xz fd 37 7a 58 5a
 * 00, else tar).  --sha256 reads the whole file first and refuses (exit 2) on
 * a mismatch, before anything is written.  Errors: one line "dvtar: ...",
 * exit 1.
 *
 * Extraction: ustar (with the prefix field), GNU long names ('L', 'K'), pax
 * 'x' headers (path, linkpath, size, mtime; 'g' is ignored), directories,
 * regular files with their mode (the umask applies, as with tar), mtimes,
 * symlinks and hard links (copied when the file system has none).  Absolute
 * paths and ".." components are refused.  Symlinks are made last, after every
 * file, so nothing is ever written through a link the archive itself made.
 * An existing file is replaced (unlinked first, never written through). */
#include "dvtar.h"

#define PATHMAX 4096

static const char *g_input = "";
static int g_verbose;
static int g_mode;                  /* 'x', 't', 'c', or 0 (check only) */
static long g_strip;
static const char *g_dir;           /* -C, or 0 */

/* ------------------------------------------------------------------ */
/* small helpers */
void dv_copy(void *d, const void *s, u64 n)
{
    u8 *a = (u8 *)d;
    const u8 *b = (const u8 *)s;
    while (n >= 8) {
        a[0] = b[0]; a[1] = b[1]; a[2] = b[2]; a[3] = b[3];
        a[4] = b[4]; a[5] = b[5]; a[6] = b[6]; a[7] = b[7];
        a += 8; b += 8; n -= 8;
    }
    while (n-- > 0) *a++ = *b++;
}

void dv_move(void *d, const void *s, u64 n)
{
    u8 *a = (u8 *)d;
    const u8 *b = (const u8 *)s;
    if (a <= b) { while (n-- > 0) *a++ = *b++; }
    else { while (n > 0) { n--; a[n] = b[n]; } }
}

void dv_zero(void *d, u64 n)
{
    u8 *a = (u8 *)d;
    while (n-- > 0) *a++ = 0;
}

static u64 str_len(const char *s) { u64 n = 0; while (s[n]) n++; return n; }
static int str_eq(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }

static char *str_dup(const char *s)
{
    u64 n = str_len(s) + 1;
    char *d = (char *)rt_alloc(n);
    if (!d) dv_fail("out of memory", 0);
    dv_copy(d, s, n);
    return d;
}

/* ------------------------------------------------------------------ */
/* stdout (buffered) and errors */
static char obuf[16384];
static u64 olen;

static void out_flush(void) { if (olen) rt_write(1, obuf, olen); olen = 0; }
static void out_ch(char c) { if (olen == sizeof(obuf)) out_flush(); obuf[olen++] = c; }
static void out_str(const char *s) { while (*s) out_ch(*s++); }
static void out_dec(u64 v)
{
    char b[24];
    int i = 23;
    b[i] = 0;
    do { b[--i] = (char)('0' + v % 10); v /= 10; } while (v);
    out_str(b + i);
}

static const char *errno_text(long e)
{
    switch (-e) {
    case 1: return "operation not permitted";
    case 2: return "no such file or directory";
    case 5: return "I/O error";
    case 12: return "out of memory";
    case 13: return "permission denied";
    case 17: return "file exists";
    case 18: return "cross-device link";
    case 20: return "not a directory";
    case 21: return "is a directory";
    case 28: return "no space left on the device";
    case 30: return "read-only file system";
    case 31: return "too many links";
    case 36: return "file name too long";
    case 38: return "not implemented";
    case 39: return "directory not empty";
    case 40: return "too many levels of symbolic links";
    }
    return 0;
}

static void err_errno(long e)
{
    const char *t = errno_text(e);
    if (t) { rt_puts(2, " ("); rt_puts(2, t); rt_puts(2, ")"); }
    else if (e) { rt_puts(2, " (error "); rt_putnum(2, e); rt_puts(2, ")"); }
}

_Noreturn void dv_fail(const char *what, const char *more)
{
    out_flush();
    rt_puts(2, "dvtar: ");
    if (g_input[0]) { rt_puts(2, g_input); rt_puts(2, ": "); }
    rt_puts(2, what);
    if (more) rt_puts(2, more);
    rt_puts(2, "\n");
    rt_exit(1);
    for (;;) { }
}

_Noreturn void dv_failx(const char *what, u64 v)
{
    char b[20];
    int i = 19;
    b[i] = 0;
    do { b[--i] = "0123456789abcdef"[v & 15]; v >>= 4; } while (v);
    dv_fail(what, b + i);
}

/* "dvtar: PATH: WHAT (errno text)", exit 1 */
static void fail_path(const char *what, const char *path, long e)
{
    out_flush();
    rt_puts(2, "dvtar: ");
    rt_puts(2, path);
    rt_puts(2, ": ");
    rt_puts(2, what);
    err_errno(e);
    rt_puts(2, "\n");
    rt_exit(1);
}

static void note(const char *what, const char *more)
{
    out_flush();
    rt_puts(2, "dvtar: ");
    rt_puts(2, what);
    if (more) rt_puts(2, more);
    rt_puts(2, "\n");
}

static void usage(int code)
{
    rt_puts(code ? 2 : 1,
        "usage: dvtar -x -f FILE [-C DIR] [--sha256 HEX] [--strip-components N] [-v]\n"
        "       dvtar -t -f FILE [--sha256 HEX] [-v]\n"
        "       dvtar --sha256 HEX -f FILE\n"
        "       dvtar -c -f OUT.tar [-C DIR] [-v] PATH...\n"
        "FILE may be a .tar, .tar.gz or .tar.xz (found from its first bytes); '-' is stdin.\n");
    rt_exit(code);
}

/* ------------------------------------------------------------------ */
/* input */
void in_init(struct inbuf *in, int fd)
{
    in->fd = fd;
    in->eof = 0;
    in->pos = in->len = in->base = 0;
    in->buf = (u8 *)rt_alloc(DV_IN_CAP + DV_IN_SLACK);
    if (!in->buf) dv_fail("out of memory", 0);
}

static void in_fill(struct inbuf *in)
{
    long r;
    if (in->pos > 0) {
        u64 rest = in->len - in->pos;
        dv_move(in->buf, in->buf + in->pos, rest);
        in->base += in->pos;
        in->len = rest;
        in->pos = 0;
    }
    if (in->eof || in->len == DV_IN_CAP) return;
    r = rt_read(in->fd, in->buf + in->len, DV_IN_CAP - in->len);
    if (r < 0) dv_fail("read error", 0);
    if (r == 0) in->eof = 1;
    in->len += (u64)r;
}

u64 in_need(struct inbuf *in, u64 n)
{
    while (in->len - in->pos < n && !in->eof) in_fill(in);
    return in->len - in->pos < n ? in->len - in->pos : n;
}

int in_byte(struct inbuf *in)
{
    if (in->pos < in->len) return in->buf[in->pos++];
    if (in_need(in, 1) < 1) return -1;
    return in->buf[in->pos++];
}

u64 in_offset(struct inbuf *in) { return in->base + in->pos; }

/* ------------------------------------------------------------------ */
/* paths */

/* name -> out: relative, no empty or "." parts, the first strip parts gone.
 * 0, 1 when nothing is left, -1 for an absolute path or a ".." part. */
static int clean_path(const char *name, char *out, long strip)
{
    u64 o = 0;
    long comp = 0;
    const char *p = name;
    if (*p == '/') return -1;
    while (*p) {
        const char *s = p;
        u64 n;
        while (*p && *p != '/') p++;
        n = (u64)(p - s);
        if (*p == '/') p++;
        if (n == 0 || (n == 1 && s[0] == '.')) continue;
        if (n == 2 && s[0] == '.' && s[1] == '.') return -1;
        if (comp++ < strip) continue;
        if (o + n + 2 > PATHMAX) dv_fail("path too long: ", name);
        if (o) out[o++] = '/';
        dv_copy(out + o, s, n);
        o += n;
    }
    out[o] = 0;
    return o ? 0 : 1;
}

/* -C DIR + "/" + rel */
static void full_path(const char *rel, char *out)
{
    u64 o = 0, n;
    if (g_dir && g_dir[0]) {
        n = str_len(g_dir);
        if (n + 2 > PATHMAX) dv_fail("path too long: ", g_dir);
        dv_copy(out, g_dir, n);
        o = n;
        if (out[o - 1] != '/') out[o++] = '/';
    }
    n = str_len(rel);
    if (o + n + 1 > PATHMAX) dv_fail("path too long: ", rel);
    dv_copy(out + o, rel, n + 1);
}

static int is_dir(const char *path)
{
    struct rt_stat st;
    return rt_lstat(path, &st) == 0 && (st.mode & RT_S_IFMT) == RT_S_IFDIR;
}

static int mkdir_p(char *path, int mode);

/* the directories above path (path is restored) */
static int mkdir_parent(char *path)
{
    u64 i = str_len(path);
    int r;
    while (i > 0 && path[i - 1] != '/') i--;
    if (i <= 1) return -2;
    path[i - 1] = 0;
    r = mkdir_p(path, 0777);
    path[i - 1] = '/';
    return r;
}

static int mkdir_p(char *path, int mode)
{
    int r = rt_mkdir(path, mode);
    if (r == -2) {
        if (mkdir_parent(path) < 0) return r;
        r = rt_mkdir(path, mode);
    }
    if (r == -17) r = 0;           /* there already (a directory, or what -C names) */
    return r;
}

/* ------------------------------------------------------------------ */
/* the tar reader */
enum { T_HDR, T_DATA, T_META, T_END };

struct symlnk { char *path, *rel, *target; int dead; struct symlnk *next; };
struct dirrec { char *path; int mode; long mtime; struct dirrec *next; };

static struct {
    int state;
    u8 hdr[512];
    u64 hlen;
    u64 left, pad;                  /* data bytes, then padding, still to come */
    int fd;                         /* T_DATA: the file being written, or -1 */
    int metatype;                   /* T_META: 'L', 'K', 'x' or 'g' */
    u8 *meta;
    u64 metacap, metalen;
    char xname[PATHMAX], xlink[PATHMAX];
    int have_xname, have_xlink;
    long xsize, xmtime;             /* -1: none */
    int zeros;                      /* zero blocks in a row */
    char path[PATHMAX];             /* the entry being extracted */
    long mtime;
    u64 entries;
    struct symlnk *syms, *symtail;
    struct dirrec *dirs, *dirtail;
} T;

static int oct_field(const u8 *f, int n, u64 *v)
{
    int i = 0;
    u64 x = 0;
    if (f[0] & 0x80) {              /* GNU base-256 (big values) */
        if (f[0] != 0x80) return -1;
        for (i = 1; i < n; i++) {
            if (x >> 56) return -1;
            x = (x << 8) | f[i];
        }
        *v = x;
        return 0;
    }
    while (i < n && f[i] == ' ') i++;
    while (i < n && f[i] >= '0' && f[i] <= '7') {
        if (x >> 60) return -1;
        x = x * 8 + (u64)(f[i] - '0');
        i++;
    }
    if (i < n && f[i] != ' ' && f[i] != 0) return -1;
    *v = x;
    return 0;
}

static void field_copy(char *out, const u8 *f, int n)
{
    int i;
    for (i = 0; i < n && f[i]; i++) out[i] = (char)f[i];
    out[i] = 0;
}

static void set_name(char *dst, const u8 *src, u64 n)
{
    u64 i;
    for (i = 0; i < n && src[i]; i++) {
        if (i + 1 >= PATHMAX) dv_fail("tar: a name is too long", 0);
        dst[i] = (char)src[i];
    }
    dst[i] = 0;
}

static void list_entry(int type, const char *name, const char *link, u64 size, u64 mode)
{
    if (g_verbose) {
        char m[11];
        const char *rwx = "rwxrwxrwx";
        int i;
        m[0] = type == '5' ? 'd' : type == '2' ? 'l' : type == '1' ? 'h' : type == '3' ? 'c' :
               type == '4' ? 'b' : type == '6' ? 'p' : '-';
        for (i = 0; i < 9; i++) m[1 + i] = (mode & (256u >> i)) ? rwx[i] : '-';
        m[10] = 0;
        out_str(m);
        out_ch(' ');
        out_dec(size);
        out_ch(' ');
    }
    out_str(name);
    if (g_verbose && type == '2') { out_str(" -> "); out_str(link); }
    if (g_verbose && type == '1') { out_str(" link to "); out_str(link); }
    out_ch('\n');
}

/* a later entry for the same path wins over a symlink still to be made */
static void cancel_symlink(const char *path)
{
    struct symlnk *s;
    for (s = T.syms; s; s = s->next)
        if (!s->dead && str_eq(s->path, path)) s->dead = 1;
}

static int create_file(char *path, u64 mode)
{
    int fd = -1, tries;
    for (tries = 0; tries < 4; tries++) {
        fd = rt_open_mode(path, RT_O_NEW, (long)(mode & 0777));
        if (fd >= 0) return fd;
        if (fd == -17) {
            int r;
            if (is_dir(path)) fail_path("cannot replace a directory with a file", path, 0);
            r = rt_unlink(path);
            if (r < 0) fail_path("cannot replace the file there", path, r);
        } else if (fd == -2) {
            if (mkdir_parent(path) < 0) break;
        } else {
            break;
        }
    }
    fail_path("cannot create", path, fd);
    return -1;
}

static void file_done(void)
{
    if (T.fd >= 0) {
        int r = rt_close(T.fd);
        T.fd = -1;
        if (r < 0) fail_path("write error", T.path, r);
        rt_set_mtime(T.path, T.mtime);
    }
}

static void extract_dir(char *path, u64 mode, long mtime)
{
    struct dirrec *d;
    int r = rt_mkdir(path, (int)((mode & 0777) | 0700));
    if (r == -2) {
        if (mkdir_parent(path) == 0) r = rt_mkdir(path, (int)((mode & 0777) | 0700));
    }
    if (r == -17 && !is_dir(path)) {
        struct rt_stat st;
        if (rt_lstat(path, &st) == 0 && (st.mode & RT_S_IFMT) != RT_S_IFLNK) {
            rt_unlink(path);
            r = rt_mkdir(path, (int)((mode & 0777) | 0700));
        } else {
            r = 0;                  /* a symlink that was there before: use it */
        }
    }
    if (r < 0 && r != -17) fail_path("cannot create the directory", path, r);
    d = (struct dirrec *)rt_alloc(sizeof(struct dirrec));
    if (!d) dv_fail("out of memory", 0);
    d->path = str_dup(path);
    d->mode = (mode & 0700) == 0700 ? -1 : (int)(mode & 07777);
    d->mtime = mtime;
    if (T.dirtail) T.dirtail->next = d; else T.dirs = d;
    T.dirtail = d;
}

static void defer_symlink(const char *path, const char *rel, const char *target)
{
    struct symlnk *s = (struct symlnk *)rt_alloc(sizeof(struct symlnk));
    if (!s) dv_fail("out of memory", 0);
    s->path = str_dup(path);
    s->rel = str_dup(rel);
    s->target = str_dup(target);
    if (T.symtail) T.symtail->next = s; else T.syms = s;
    T.symtail = s;
}

/* no hard links (or symlinks) here: copy the target's bytes.  One buffer for
 * every copy: the OS's rt_free keeps the memory */
static u8 *copy_buf;

static void copy_file(const char *from, char *to, long mtime)
{
    struct rt_stat st;
    int in, out;
    u8 *buf;
    long r = rt_lstat(from, &st);
    if (r < 0 || (st.mode & RT_S_IFMT) != RT_S_IFREG) fail_path("link target is not a file", from, r);
    in = rt_open(from, RT_O_RDONLY);
    if (in < 0) fail_path("cannot read", from, in);
    out = create_file(to, st.mode);
    if (!copy_buf) copy_buf = (u8 *)rt_alloc(65536);
    buf = copy_buf;
    if (!buf) dv_fail("out of memory", 0);
    for (;;) {
        r = rt_read(in, buf, 65536);
        if (r < 0) fail_path("read error", from, r);
        if (r == 0) break;
        if (rt_write(out, buf, (u64)r) != r) fail_path("write error", to, 0);
    }
    rt_close(in);
    if (rt_close(out) < 0) fail_path("write error", to, 0);
    rt_set_mtime(to, mtime);
}

static void extract_hardlink(char *path, const char *link, long mtime)
{
    char rel[PATHMAX], target[PATHMAX];
    int tries, r = 0;
    int c = clean_path(link, rel, g_strip);
    if (c < 0) dv_fail("refusing an unsafe hard link target (absolute or with ..): ", link);
    if (c > 0) { note("skipping a hard link whose target is stripped away: ", link); return; }
    full_path(rel, target);
    for (tries = 0; tries < 4; tries++) {
        r = rt_link(target, path);
        if (r == 0) return;
        if (r == -17) {
            if (is_dir(path)) fail_path("cannot replace a directory with a hard link", path, 0);
            r = rt_unlink(path);
            if (r < 0) fail_path("cannot replace the file there", path, r);
        } else if (r == -2) {
            if (tries > 0 || mkdir_parent(path) < 0) fail_path("hard link target is missing", target, r);
        } else {
            break;
        }
    }
    /* the file system has no hard links (or refuses this one) */
    copy_file(target, path, mtime);
    if (g_verbose) { note("no hard link here, copied the bytes: ", path); }
}

static void tar_entry(int type, const char *name, const char *link, u64 size, u64 mode, long mtime)
{
    char rel[PATHMAX];
    int c, isdir = type == '5' || type == 'D';
    int nodata = type == '2' || type == '3' || type == '4' || type == '5' || type == '6';
    u64 n = str_len(name);
    if ((type == '0' || type == 0) && n > 0 && name[n - 1] == '/') isdir = 1;   /* old tars */
    T.left = nodata ? 0 : size;
    T.pad = nodata ? 0 : ((512 - (size & 511)) & 511);
    T.fd = -1;
    T.entries++;
    if (g_mode == 't') {
        list_entry(isdir ? '5' : type, name, link, size, mode);
    } else {
        c = clean_path(name, rel, g_strip);
        if (c < 0) dv_fail("refusing an unsafe path (absolute or with ..): ", name);
        if (c == 0) {
            full_path(rel, T.path);
            T.mtime = mtime;
            cancel_symlink(T.path);
            if (g_verbose) { out_str(name); out_ch('\n'); }
            if (isdir) {
                extract_dir(T.path, mode, mtime);
            } else if (type == '2') {
                defer_symlink(T.path, rel, link);
            } else if (type == '1') {
                extract_hardlink(T.path, link, mtime);
            } else if (type == '3' || type == '4' || type == '6') {
                note("skipping a device or FIFO: ", name);
            } else if (type == 'V') {
                /* a GNU volume label */
            } else if (type == 'M' || type == 'S') {
                dv_fail("tar: GNU multi-volume and old sparse entries are not supported: ", name);
            } else {
                T.fd = create_file(T.path, mode);
                if (T.left == 0) file_done();
            }
        }
    }
    T.state = (T.left || T.pad) ? T_DATA : T_HDR;
}

static void pax_parse(void)
{
    const u8 *m = T.meta;
    u64 n = T.metalen, i = 0;
    while (i < n) {
        u64 len = 0, j = i, k, v;
        while (j < n && m[j] >= '0' && m[j] <= '9') {
            len = len * 10 + (u64)(m[j] - '0');
            if (len > n) break;
            j++;
        }
        if (j >= n || m[j] != ' ' || len == 0 || len > n - i || m[i + len - 1] != '\n')
            dv_fail("tar: bad pax extended header", 0);
        j++;
        k = j;
        while (k < i + len - 1 && m[k] != '=') k++;
        if (k >= i + len - 1) dv_fail("tar: bad pax record", 0);
        v = k + 1;
        if (k - j == 4 && m[j] == 'p' && m[j + 1] == 'a' && m[j + 2] == 't' && m[j + 3] == 'h') {
            set_name(T.xname, m + v, i + len - 1 - v);
            T.have_xname = 1;
        } else if (k - j == 8 && m[j] == 'l' && m[j + 1] == 'i' && m[j + 2] == 'n' && m[j + 3] == 'k' &&
                   m[j + 4] == 'p' && m[j + 5] == 'a' && m[j + 6] == 't' && m[j + 7] == 'h') {
            set_name(T.xlink, m + v, i + len - 1 - v);
            T.have_xlink = 1;
        } else if ((k - j == 4 && m[j] == 's' && m[j + 1] == 'i' && m[j + 2] == 'z' && m[j + 3] == 'e') ||
                   (k - j == 5 && m[j] == 'm' && m[j + 1] == 't' && m[j + 2] == 'i' && m[j + 3] == 'm' &&
                    m[j + 4] == 'e')) {
            u64 x = 0, q = v;
            while (q < i + len - 1 && m[q] >= '0' && m[q] <= '9') {
                if (x >> 58) dv_fail("tar: bad pax number", 0);
                x = x * 10 + (u64)(m[q] - '0');
                q++;
            }
            if (q == v) {
                /* empty or negative: ignore */
            } else if (m[j] == 's') {
                if (q != i + len - 1) dv_fail("tar: bad pax size", 0);
                T.xsize = (long)x;
            } else {
                T.xmtime = (long)x;
            }
        }
        i += len;
    }
}

static void meta_done(void)
{
    T.meta[T.metalen] = 0;
    if (T.metatype == 'L') {
        set_name(T.xname, T.meta, T.metalen);
        T.have_xname = 1;
    } else if (T.metatype == 'K') {
        set_name(T.xlink, T.meta, T.metalen);
        T.have_xlink = 1;
    } else if (T.metatype == 'x') {
        pax_parse();
    }
    /* 'g': global pax records (git's commit id): nothing dvtar needs */
}

static void start_meta(int type, u64 size)
{
    if (size > (16ul << 20)) dv_fail("tar: an extended header is too large", 0);
    if (T.metacap < size + 1) {
        u64 cap = size + 1 < 65536 ? 65536 : size + 1;
        T.meta = (u8 *)rt_alloc(cap);
        if (!T.meta) dv_fail("out of memory", 0);
        T.metacap = cap;
    }
    T.metatype = type;
    T.metalen = 0;
    T.left = size;
    T.pad = (512 - (size & 511)) & 511;
    if (size == 0) meta_done();
    else T.state = T_META;
}

static void tar_header(void)
{
    const u8 *h = T.hdr;
    u64 sum, us = 0, size, mode = 0, mt = 0;
    long ss = 0;
    int i, type;
    char name[PATHMAX], link[PATHMAX];
    for (i = 0; i < 512 && !h[i]; i++) { }
    if (i == 512) {
        if (++T.zeros >= 2) T.state = T_END;
        return;
    }
    T.zeros = 0;
    if (oct_field(h + 148, 8, &sum) < 0) {
        if (T.entries == 0) dv_fail("not a tar archive (nor gzip or xz)", 0);
        dv_fail("tar: bad header (corrupt archive)", 0);
    }
    for (i = 0; i < 512; i++) {
        int c = (i >= 148 && i < 156) ? ' ' : h[i];
        us += (u64)c;
        ss += (signed char)c;
    }
    if (sum != us && (long)sum != ss) {
        if (T.entries == 0) dv_fail("not a tar archive (nor gzip or xz)", 0);
        dv_fail("tar: header checksum mismatch (corrupt archive)", 0);
    }
    type = h[156];
    if (oct_field(h + 124, 12, &size) < 0) dv_fail("tar: bad size field", 0);
    if (type == 'L' || type == 'K' || type == 'x' || type == 'g') {
        T.entries++;
        start_meta(type, size);
        return;
    }
    if (T.xsize >= 0) size = (u64)T.xsize;
    oct_field(h + 100, 8, &mode);
    oct_field(h + 136, 12, &mt);
    if (T.xmtime >= 0) mt = (u64)T.xmtime;
    if (T.have_xname) {
        u64 n = str_len(T.xname);
        dv_copy(name, T.xname, n + 1);
    } else if (h[257] == 'u' && h[258] == 's' && h[259] == 't' && h[260] == 'a' && h[261] == 'r' &&
               h[262] == 0 && h[345] != 0) {
        /* POSIX ustar: prefix "/" name */
        field_copy(name, h + 345, 155);
        i = (int)str_len(name);
        name[i++] = '/';
        field_copy(name + i, h, 100);
    } else {
        field_copy(name, h, 100);
    }
    if (T.have_xlink) {
        u64 n = str_len(T.xlink);
        dv_copy(link, T.xlink, n + 1);
    } else {
        field_copy(link, h + 157, 100);
    }
    tar_entry(type, name, link, size, mode, (long)mt);
    T.have_xname = T.have_xlink = 0;
    T.xsize = T.xmtime = -1;
}

void sink_write(const u8 *p, u64 n)
{
    while (n > 0) {
        u64 k;
        switch (T.state) {
        case T_HDR:
            k = 512 - T.hlen;
            if (k > n) k = n;
            dv_copy(T.hdr + T.hlen, p, k);
            T.hlen += k;
            p += k;
            n -= k;
            if (T.hlen == 512) {
                T.hlen = 0;
                tar_header();
            }
            break;
        case T_DATA:
            if (T.left) {
                k = T.left < n ? T.left : n;
                if (T.fd >= 0) {
                    long w = rt_write(T.fd, p, k);
                    if (w < 0 || (u64)w != k) fail_path("write error", T.path, w < 0 ? w : -28);
                }
                T.left -= k;
                p += k;
                n -= k;
                if (!T.left) file_done();
            } else {
                k = T.pad < n ? T.pad : n;
                T.pad -= k;
                p += k;
                n -= k;
            }
            if (!T.left && !T.pad) T.state = T_HDR;
            break;
        case T_META:
            if (T.left) {
                k = T.left < n ? T.left : n;
                dv_copy(T.meta + T.metalen, p, k);
                T.metalen += k;
                T.left -= k;
            } else {
                k = T.pad < n ? T.pad : n;
                T.pad -= k;
            }
            p += k;
            n -= k;
            if (!T.left && !T.pad) {
                meta_done();
                T.state = T_HDR;
            }
            break;
        default:                    /* T_END: what follows the end blocks is ignored */
            return;
        }
    }
}

static void tar_init(void)
{
    T.state = T_HDR;
    T.fd = -1;
    T.xsize = T.xmtime = -1;
}

static void tar_end_of_input(void)
{
    if (T.state == T_END) return;
    if (T.state == T_HDR && T.hlen == 0) {
        if (g_verbose && T.entries) note("the archive has no end-of-archive blocks", 0);
        return;
    }
    dv_fail("unexpected end of the archive (truncated)", 0);
}

/* ---- a file system without symlinks (DeviOS today: EPERM): the target's bytes instead */

/* a symlink at rel (inside the extraction root) to target -> out, the path the
 * target names inside the root: 0, or -1 when it is absolute, leaves the root or is the root */
static int link_resolve(const char *rel, const char *target, char *out)
{
    u64 o = str_len(rel);
    const char *p = target;
    if (*p == '/') return -1;
    while (o > 0 && rel[o - 1] != '/') o--;
    if (o > 0) o--;                 /* the symlink's directory, without its '/' */
    dv_copy(out, rel, o);
    out[o] = 0;
    while (*p) {
        const char *c = p;
        u64 n;
        while (*p && *p != '/') p++;
        n = (u64)(p - c);
        if (*p == '/') p++;
        if (n == 0 || (n == 1 && c[0] == '.')) continue;
        if (n == 2 && c[0] == '.' && c[1] == '.') {
            if (o == 0) return -1;
            while (o > 0 && out[o - 1] != '/') o--;
            if (o > 0) o--;
            out[o] = 0;
            continue;
        }
        if (o + n + 2 > PATHMAX) return -1;
        if (o) out[o++] = '/';
        dv_copy(out + o, c, n);
        o += n;
        out[o] = 0;
    }
    return o ? 0 : -1;
}

/* a is dir or below it */
static int path_within(const char *a, const char *dir)
{
    u64 n = str_len(dir);
    u64 i;
    for (i = 0; i < n; i++) if (a[i] != dir[i]) return 0;
    return a[n] == 0 || a[n] == '/';
}

/* from (a file or a directory tree) -> to, modes and times kept: an extracted
 * directory's own mode and time come from the archive (they are set last) */
static void copy_tree(const char *from, char *to, int depth)
{
    struct rt_stat st;
    struct dirrec *d;
    char *names = 0, *cf, *ct;
    u64 cap = 16384, i, fl, tl;
    long r = rt_lstat(from, &st), used;
    if (r < 0) fail_path("cannot read", from, r);
    if ((st.mode & RT_S_IFMT) == RT_S_IFREG) { copy_file(from, to, st.mtime); return; }
    if ((st.mode & RT_S_IFMT) != RT_S_IFDIR || depth > 64) { note("not copied (not a file or a directory): ", from); return; }
    for (d = T.dirs; d; d = d->next)
        if (str_eq(d->path, from)) {
            if (d->mode >= 0) st.mode = (st.mode & ~07777u) | (u32)d->mode;
            st.mtime = d->mtime;
        }
    r = mkdir_p(to, (int)(st.mode & 0777) | 0700);
    if (r < 0) fail_path("cannot create the directory", to, r);
    for (;;) {
        names = (char *)rt_alloc(cap);
        if (!names) dv_fail("out of memory", 0);
        used = rt_dir_names(from, names, cap);
        if (used != -34) break;
        cap *= 4;
    }
    if (used < 0) fail_path("cannot list", from, used);
    fl = str_len(from);
    tl = str_len(to);
    cf = (char *)rt_alloc(PATHMAX);
    ct = (char *)rt_alloc(PATHMAX);
    if (!cf || !ct) dv_fail("out of memory", 0);
    for (i = 0; i < (u64)used; ) {
        u64 n = str_len(names + i);
        if (fl + n + 2 > PATHMAX || tl + n + 2 > PATHMAX) fail_path("path too long", from, 0);
        dv_copy(cf, from, fl); cf[fl] = '/'; dv_copy(cf + fl + 1, names + i, n + 1);
        dv_copy(ct, to, tl); ct[tl] = '/'; dv_copy(ct + tl + 1, names + i, n + 1);
        copy_tree(cf, ct, depth + 1);
        i += n + 1;
    }
    rt_free(ct);
    rt_free(cf);
    rt_free(names);
    rt_chmod(to, (int)(st.mode & 07777));
    rt_set_mtime(to, st.mtime);
}

/* the symlinks the file system refused, as copies of their targets.  A link to a
 * directory waits until the links inside that directory are done, so chains come
 * out whole; when nothing else moves (dangling links inside, cycles) it goes anyway. */
static void copy_symlinks(void)
{
    struct symlnk *s, *o;
    char *want = (char *)rt_alloc(PATHMAX), *from = (char *)rt_alloc(PATHMAX);
    int progress, force = 0;
    if (!want || !from) dv_fail("out of memory", 0);
    for (;;) {
        progress = 0;
        for (s = T.syms; s; s = s->next) {
            struct rt_stat st;
            int wait = 0;
            if (s->dead != 2) continue;
            /* as with symlinks: an archive that put a directory where its symlink goes
             * (lnk -> elsewhere, then lnk/file) is refused, not merged */
            if (is_dir(s->path)) fail_path("cannot make a symlink: a directory is in the way", s->path, 0);
            if (link_resolve(s->rel, s->target, want) < 0 || path_within(s->rel, want)) {
                note("no symlinks here, and this one leaves the archive or contains itself: skipped ", s->path);
                s->dead = 1;
                continue;
            }
            full_path(want, from);
            if (rt_lstat(from, &st) < 0) continue;              /* perhaps a later symlink makes it */
            if ((st.mode & RT_S_IFMT) == RT_S_IFDIR && !force) {
                for (o = T.syms; o; o = o->next)
                    if (o != s && o->dead == 2 && path_within(o->rel, want)) wait = 1;
                if (wait) continue;
            }
            if (rt_lstat(s->path, &st) == 0) rt_unlink(s->path);  /* a file an earlier entry left */
            copy_tree(from, s->path, 0);
            if (g_verbose) note("no symlinks here, copied the target's bytes: ", s->path);
            s->dead = 1;
            progress = 1;
        }
        if (progress) force = 0;
        else if (!force) force = 1;
        else break;
    }
    for (s = T.syms; s; s = s->next)
        if (s->dead == 2) note("no symlinks here, and this one's target is missing: skipped ", s->path);
}

/* after the last entry: the symlinks, then the directories' modes and times */
static void tar_finish(void)
{
    struct symlnk *s;
    struct dirrec *d;
    int copies = 0;
    for (s = T.syms; s; s = s->next) {
        int tries, r = 0;
        if (s->dead) continue;
        for (tries = 0; tries < 4; tries++) {
            r = rt_symlink(s->target, s->path);
            if (r == 0) break;
            if (r == -17) {
                if (is_dir(s->path)) fail_path("cannot make a symlink: a directory is in the way", s->path, 0);
                r = rt_unlink(s->path);
                if (r < 0) break;
            } else if (r == -2) {
                if (mkdir_parent(s->path) < 0) break;
            } else {
                break;
            }
        }
        if (r == -1 || r == -38 || r == -95) {          /* EPERM, ENOSYS, EOPNOTSUPP: no symlinks */
            s->dead = 2;
            copies = 1;
            continue;
        }
        if (r < 0) fail_path("cannot make the symlink", s->path, r);
    }
    if (copies) copy_symlinks();
    for (d = T.dirs; d; d = d->next) {
        if (d->mode >= 0) rt_chmod(d->path, d->mode);
        rt_set_mtime(d->path, d->mtime);
    }
}

/* ------------------------------------------------------------------ */
/* --sha256 */
static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void check_sha256(const char *path, const char *hex)
{
    u8 want[32], got[32];
    char gothex[65];
    struct sha256 s;
    u8 *buf;
    int fd, i;
    if (str_len(hex) != 64) { g_input = ""; dv_fail("--sha256 needs 64 hex digits", 0); }
    for (i = 0; i < 32; i++) {
        int a = hexval(hex[2 * i]), b = hexval(hex[2 * i + 1]);
        if (a < 0 || b < 0) { g_input = ""; dv_fail("--sha256 needs 64 hex digits", 0); }
        want[i] = (u8)(a * 16 + b);
    }
    if (str_eq(path, "-")) dv_fail("--sha256 cannot check standard input", 0);
    fd = rt_open(path, RT_O_RDONLY);
    if (fd < 0) fail_path("cannot open", path, fd);
    buf = (u8 *)rt_alloc(DV_IN_CAP);
    if (!buf) dv_fail("out of memory", 0);
    sha256_init(&s);
    for (;;) {
        long r = rt_read(fd, buf, DV_IN_CAP);
        if (r < 0) fail_path("read error", path, r);
        if (r == 0) break;
        sha256_update(&s, buf, (u64)r);
    }
    rt_close(fd);
    sha256_final(&s, got);
    for (i = 0; i < 32; i++) {
        gothex[2 * i] = "0123456789abcdef"[got[i] >> 4];
        gothex[2 * i + 1] = "0123456789abcdef"[got[i] & 15];
    }
    gothex[64] = 0;
    for (i = 0; i < 32; i++) {
        if (got[i] != want[i]) {
            out_flush();
            rt_puts(2, "dvtar: ");
            rt_puts(2, path);
            rt_puts(2, ": SHA-256 mismatch: expected ");
            rt_puts(2, hex);
            rt_puts(2, ", the file has ");
            rt_puts(2, gothex);
            rt_puts(2, "\n");
            rt_exit(2);
        }
    }
    if (g_verbose && g_mode == 0) { out_str(path); out_str(": SHA-256 ok\n"); }
}

/* ------------------------------------------------------------------ */
/* reading an archive (-x, -t) */
static void read_archive(const char *path)
{
    struct inbuf in;
    u64 got;
    int fd;
    const u8 *m;
    if (str_eq(path, "-")) fd = 0;
    else {
        fd = rt_open(path, RT_O_RDONLY);
        if (fd < 0) fail_path("cannot open", path, fd);
    }
    in_init(&in, fd);
    tar_init();
    got = in_need(&in, 6);
    m = in.buf + in.pos;
    if (got >= 2 && m[0] == 0x1f && m[1] == 0x8b) {
        gz_decode(&in);
    } else if (got >= 6 && m[0] == 0xFD && m[1] == '7' && m[2] == 'z' && m[3] == 'X' && m[4] == 'Z' && m[5] == 0) {
        xz_decode(&in);
    } else if (got >= 3 && m[0] == 'B' && m[1] == 'Z' && m[2] == 'h') {
        dv_fail("bzip2 is not supported (gzip, xz and plain tar are)", 0);
    } else if (got >= 4 && m[0] == 0x28 && m[1] == 0xB5 && m[2] == 0x2F && m[3] == 0xFD) {
        dv_fail("zstd is not supported (gzip, xz and plain tar are)", 0);
    } else {
        while ((got = in_need(&in, DV_IN_CAP)) > 0 && T.state != T_END) {
            sink_write(in.buf + in.pos, got);
            in.pos += got;
        }
    }
    if (fd != 0) rt_close(fd);
    tar_end_of_input();
}

/* ------------------------------------------------------------------ */
/* writing an archive (-c): plain ustar, pax 'x' records for long names */
static int c_fd;
static u8 *c_buf;
static u64 c_len, c_total;
static const char *c_out;

static void c_flush(void)
{
    if (c_len && rt_write(c_fd, c_buf, c_len) != (long)c_len) fail_path("write error", c_out, 0);
    c_len = 0;
}

static void c_write(const u8 *p, u64 n)
{
    c_total += n;
    while (n > 0) {
        u64 k = 65536 - c_len;
        if (k > n) k = n;
        dv_copy(c_buf + c_len, p, k);
        c_len += k;
        p += k;
        n -= k;
        if (c_len == 65536) c_flush();
    }
}

static void c_pad(void)
{
    u8 z[512];
    u64 n = (512 - (c_total & 511)) & 511;
    dv_zero(z, sizeof(z));
    if (n) c_write(z, n);
}

static void put_oct(u8 *f, int width, u64 v)
{
    int i;
    for (i = width - 2; i >= 0; i--) { f[i] = (u8)('0' + (v & 7)); v >>= 3; }
    f[width - 1] = 0;
}

static void put_str(u8 *f, const char *s, u64 n)
{
    u64 i;
    for (i = 0; i < n && s[i]; i++) f[i] = (u8)s[i];
}

static void c_block(u8 *h, int type)
{
    u64 sum = 0;
    int i;
    h[156] = (u8)type;
    put_str(h + 257, "ustar", 6);
    h[263] = '0';
    h[264] = '0';
    for (i = 148; i < 156; i++) h[i] = ' ';
    for (i = 0; i < 512; i++) sum += h[i];
    put_oct(h + 148, 7, sum);
    h[155] = ' ';
    c_write(h, 512);
}

/* one "LEN key=value\n" record into rec (cap bytes) at *n */
static void pax_rec(char *rec, u64 *n, u64 cap, const char *key, const char *val)
{
    u64 kl = str_len(key), vl = str_len(val), body = kl + vl + 3, len = body + 1, d, t;
    char digits[24];
    int nd, i;
    for (;;) {                      /* the length counts its own digits */
        nd = 0;
        t = len;
        do { nd++; t /= 10; } while (t);
        if (body + (u64)nd == len) break;
        len = body + (u64)nd;
    }
    if (*n + len > cap) dv_fail("-c: a name is too long", 0);
    t = len;
    for (i = nd - 1; i >= 0; i--) { digits[i] = (char)('0' + t % 10); t /= 10; }
    for (i = 0; i < nd; i++) rec[(*n)++] = digits[i];
    rec[(*n)++] = ' ';
    for (d = 0; d < kl; d++) rec[(*n)++] = key[d];
    rec[(*n)++] = '=';
    for (d = 0; d < vl; d++) rec[(*n)++] = val[d];
    rec[(*n)++] = '\n';
}

static void c_header(const char *name, int type, u64 mode, u64 size, long mtime, const char *link)
{
    u8 h[512];
    char rec[2 * PATHMAX + 128];
    u64 nl = str_len(name), rn = 0, i;
    int split = -1;
    dv_zero(h, sizeof(h));
    if (nl > 100) {
        for (i = nl - 1; i > 0; i--) {
            if (name[i] == '/' && i <= 155 && nl - i - 1 <= 100 && nl - i - 1 > 0) { split = (int)i; break; }
        }
        if (split < 0) pax_rec(rec, &rn, sizeof(rec), "path", name);
    }
    if (link && str_len(link) > 100) pax_rec(rec, &rn, sizeof(rec), "linkpath", link);
    if (size >= (1ul << 33)) {
        char num[24];
        u64 v = size;
        int k = 23;
        num[k] = 0;
        do { num[--k] = (char)('0' + v % 10); v /= 10; } while (v);
        pax_rec(rec, &rn, sizeof(rec), "size", num + k);
    }
    if (rn) {
        u8 x[512];
        dv_zero(x, sizeof(x));
        put_str(x, "././@PaxHeader", 100);
        put_oct(x + 100, 8, 0644);
        put_oct(x + 108, 8, 0);
        put_oct(x + 116, 8, 0);
        put_oct(x + 124, 12, rn);
        put_oct(x + 136, 12, mtime < 0 ? 0 : (u64)mtime);
        c_block(x, 'x');
        c_write((const u8 *)rec, rn);
        c_pad();
    }
    if (split >= 0) {
        put_str(h + 345, name, (u64)split);
        put_str(h, name + split + 1, 100);
    } else {
        put_str(h, name, 100);
    }
    put_oct(h + 100, 8, mode & 07777);
    put_oct(h + 108, 8, 0);
    put_oct(h + 116, 8, 0);
    put_oct(h + 124, 12, size >= (1ul << 33) ? 0 : size);
    put_oct(h + 136, 12, mtime < 0 ? 0 : (u64)mtime);
    if (link) put_str(h + 157, link, 100);
    put_oct(h + 329, 8, 0);
    put_oct(h + 337, 8, 0);
    c_block(h, type);
}

static int name_less(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return (u8)*a < (u8)*b;
}

/* full: the file on disk; name: its name in the archive ("" for -C's own
 * directory: only its contents go in) */
static void c_add(char *full, char *name)
{
    struct rt_stat st;
    long r = rt_lstat(full, &st);
    u64 fl = str_len(full), nl = str_len(name);
    u32 t;
    if (r < 0) fail_path("cannot read", full, r);
    t = st.mode & RT_S_IFMT;
    if (t == RT_S_IFDIR) {
        char *names = 0, **list;
        u64 cap = 65536, cnt = 0, i, j;
        long used;
        if (nl) {
            if (nl + 2 > PATHMAX) fail_path("path too long", full, 0);
            name[nl] = '/';
            name[nl + 1] = 0;
            c_header(name, '5', st.mode, 0, st.mtime, 0);
            if (g_verbose) { out_str(name); out_ch('\n'); }
            name[nl] = 0;
        }
        for (;;) {
            names = (char *)rt_alloc(cap);
            if (!names) dv_fail("out of memory", 0);
            used = rt_dir_names(full, names, cap);
            if (used != -34) break;
            cap *= 4;
        }
        if (used < 0) fail_path("cannot list", full, used);
        for (i = 0; i < (u64)used; i++) if (!names[i]) cnt++;
        list = (char **)rt_alloc((cnt + 1) * sizeof(char *));
        if (!list) dv_fail("out of memory", 0);
        for (i = 0, j = 0; j < cnt; j++) {
            list[j] = names + i;
            i += str_len(names + i) + 1;
        }
        for (i = 1; i < cnt; i++) {          /* sorted, so the archive is the same each time */
            char *v = list[i];
            j = i;
            while (j > 0 && name_less(v, list[j - 1])) { list[j] = list[j - 1]; j--; }
            list[j] = v;
        }
        for (i = 0; i < cnt; i++) {
            u64 cl = str_len(list[i]);
            if (fl + cl + 2 > PATHMAX || nl + cl + 3 > PATHMAX) fail_path("path too long", full, 0);
            full[fl] = '/';
            dv_copy(full + fl + 1, list[i], cl + 1);
            if (nl) { name[nl] = '/'; dv_copy(name + nl + 1, list[i], cl + 1); }
            else dv_copy(name, list[i], cl + 1);
            c_add(full, name);
            full[fl] = 0;
            name[nl] = 0;
        }
    } else if (t == RT_S_IFREG) {
        int fd;
        u64 left = (u64)st.size;
        u8 *buf;
        if (!nl) fail_path("not a directory", full, 0);
        fd = rt_open(full, RT_O_RDONLY);
        if (fd < 0) fail_path("cannot read", full, fd);
        c_header(name, '0', st.mode, (u64)st.size, st.mtime, 0);
        if (g_verbose) { out_str(name); out_ch('\n'); }
        buf = (u8 *)rt_alloc(DV_IN_CAP);
        if (!buf) dv_fail("out of memory", 0);
        while (left > 0) {
            u64 k = left < DV_IN_CAP ? left : DV_IN_CAP;
            r = rt_read(fd, buf, k);
            if (r < 0) fail_path("read error", full, r);
            if ((u64)r != k) fail_path("the file shrank while it was read", full, 0);
            c_write(buf, k);
            left -= k;
        }
        rt_close(fd);
        rt_free(buf);
        c_pad();
    } else if (t == RT_S_IFLNK) {
        char target[PATHMAX];
        r = rt_readlink(full, target, PATHMAX);
        if (r < 0 || r >= PATHMAX) fail_path("cannot read the symlink", full, r < 0 ? r : 0);
        target[r] = 0;
        if (!nl) fail_path("not a directory", full, 0);
        c_header(name, '2', st.mode, 0, st.mtime, target);
        if (g_verbose) { out_str(name); out_ch('\n'); }
    } else {
        note("skipping (not a file, directory or symlink): ", full);
    }
}

static int create_archive(const char *out, char **paths, int npaths)
{
    char full[PATHMAX], name[PATHMAX], rel[PATHMAX];
    u8 z[512];
    int i;
    if (npaths == 0) { g_input = ""; dv_fail("-c needs at least one PATH", 0); }
    c_out = out;
    c_buf = (u8 *)rt_alloc(65536);
    if (!c_buf) dv_fail("out of memory", 0);
    c_fd = str_eq(out, "-") ? 1 : rt_open(out, RT_O_WRITE);
    if (c_fd < 0) fail_path("cannot create", out, c_fd);
    for (i = 0; i < npaths; i++) {
        int c = clean_path(paths[i], rel, 0);
        if (c < 0) { g_input = ""; dv_fail("-c takes relative paths without ..: ", paths[i]); }
        if (c > 0) rel[0] = 0;
        full_path(c > 0 ? "." : rel, full);
        dv_copy(name, rel, str_len(rel) + 1);
        c_add(full, name);
    }
    dv_zero(z, sizeof(z));
    c_write(z, 512);
    c_write(z, 512);
    while (c_total % 10240) c_write(z, 512);
    c_flush();
    if (c_fd != 1 && rt_close(c_fd) < 0) fail_path("write error", out, 0);
    return 0;
}

/* ------------------------------------------------------------------ */
static long parse_num(const char *s)
{
    long v = 0;
    if (!*s) usage(1);
    while (*s) {
        if (*s < '0' || *s > '9' || v > 100000) usage(1);
        v = v * 10 + (*s++ - '0');
    }
    return v;
}

static int starts(const char *s, const char *p)
{
    while (*p) if (*s++ != *p++) return 0;
    return 1;
}

int main(int argc, char **argv)
{
    const char *file = 0, *sha = 0;
    char **paths;
    int npaths = 0, i, want = 0;     /* want: -f / -C values still to take, in order */
    char wants[8];
    paths = (char **)rt_alloc((unsigned long)(argc + 1) * sizeof(char *));
    if (!paths) dv_fail("out of memory", 0);
    for (i = 1; i < argc; i++) {
        char *a = argv[i];
        if (want) {
            int k;
            if (wants[0] == 'f') file = a; else g_dir = a;
            for (k = 1; k < want; k++) wants[k - 1] = wants[k];
            want--;
            continue;
        }
        if (str_eq(a, "--help") || str_eq(a, "-h")) usage(0);
        if (str_eq(a, "--")) { for (i++; i < argc; i++) paths[npaths++] = argv[i]; break; }
        if (str_eq(a, "--sha256")) { if (++i >= argc) usage(1); sha = argv[i]; continue; }
        if (starts(a, "--sha256=")) { sha = a + 9; continue; }
        if (str_eq(a, "--strip-components")) { if (++i >= argc) usage(1); g_strip = parse_num(argv[i]); continue; }
        if (starts(a, "--strip-components=")) { g_strip = parse_num(a + 19); continue; }
        if (str_eq(a, "--verbose")) { g_verbose = 1; continue; }
        if (starts(a, "--")) usage(1);
        if ((a[0] == '-' && a[1]) || (i == 1 && a[0] && a[0] != '-')) {
            /* a cluster of one-letter options (tar's old style too: "xvf FILE") */
            char *p = a[0] == '-' ? a + 1 : a;
            for (; *p; p++) {
                if (*p == 'x' || *p == 't' || *p == 'c') {
                    if (g_mode && g_mode != *p) usage(1);
                    g_mode = *p;
                } else if (*p == 'v') {
                    g_verbose = 1;
                } else if (*p == 'z' || *p == 'J' || *p == 'a') {
                    /* the kind of compression is found from the data */
                } else if (*p == 'f' || *p == 'C') {
                    if (p[1] && a[0] == '-' && p == a + 1 && want == 0) {
                        /* -fFILE, -CDIR */
                        if (*p == 'f') file = p + 1; else g_dir = p + 1;
                        break;
                    }
                    if (want >= 8) usage(1);
                    wants[want++] = *p;
                } else {
                    usage(1);
                }
            }
            continue;
        }
        paths[npaths++] = a;
    }
    if (want || !file) usage(1);
    if (g_mode != 'c' && npaths) usage(1);
    if (g_mode == 'c') {
        if (sha) usage(1);
        return create_archive(file, paths, npaths);
    }
    if (!g_mode && !sha) usage(1);
    g_input = file;
    if (sha) check_sha256(file, sha);
    if (g_mode) {
        if (g_mode == 'x' && g_dir && g_dir[0]) {
            char d[PATHMAX];
            u64 n = str_len(g_dir);
            int r;
            if (n + 1 > PATHMAX) dv_fail("path too long: ", g_dir);
            dv_copy(d, g_dir, n + 1);
            r = mkdir_p(d, 0777);
            if (r < 0) fail_path("cannot create the directory", g_dir, r);
        }
        read_archive(file);
        if (g_mode == 'x') tar_finish();
    }
    out_flush();
    return 0;
}
