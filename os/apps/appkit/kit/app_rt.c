/* app_rt.c -- what libapp.a adds to the toolkit: the start of an app, its data folder, a report
 * when it crashes, and the C functions of app.h on libdvsys (app_kit.c has the kit's own functions).  Compiled
 * without -mgeneral-regs-only (floating point); no libc header anywhere. */
#include "app.h"
#include "dvsys.h"
#include "clock.h"
#include "vfs.h"
#include "app_int.h"

/* `appkit build` writes these into .builds/tmp/app_meta.c */
extern const char app_kit_id[], app_kit_name[];
void app_kit_end(void);                          /* the first code address after the app's own code */
int app_main(int argc, char **argv);             /* the app's main (-Dmain=app_main) */

/* ------------------------------------------------------------------ start, crash report */
__asm__(".text\n.globl app_kit_sigret\napp_kit_sigret:\n\tmovq $15, %rax\n\tsyscall\n");
void app_kit_sigret(void);
void _start(void);
struct ksa { void (*fn)(int, void *, void *); unsigned long flags; void (*restorer)(void); unsigned long mask; };
static char altstack[32768] __attribute__((aligned(16)));

static char *hexw(char *o, unsigned long v)
{
    int s = 60;
    while (s && !(v >> s & 15)) s -= 4;
    *o++ = ' ';
    for (; s >= 0; s -= 4) *o++ = "0123456789abcdef"[v >> s & 15];
    return o;
}

/* "appkit: crash SIGNAL ADDRESS RIP RETURN..." on stderr: appkit run turns it into names.  Signal 3 is appkit asking
 * an app that does not answer where it is: it goes on after the line */
static void on_crash(int sig, void *info, void *uc)
{
    static char b[400];
    const unsigned long *g = (const unsigned long *)((char *)uc + 40);
    char *o = b;
    unsigned long bp = g[10], sp = g[15], lo = 0x400000, hi = 0x400000 + (64ul << 20);
    const char *h = "appkit: crash";
    while (*h) *o++ = *h++;
    o = hexw(o, (unsigned long)sig);
    o = hexw(o, *(const unsigned long *)((char *)info + 16));
    o = hexw(o, g[16]);
    for (int i = 0; i < 12 && bp >= sp && !(bp & 7) && bp - sp < (8ul << 20); i++) {
        const unsigned long *f = (const unsigned long *)bp;
        if (f[1] < lo || f[1] >= hi) break;
        o = hexw(o, f[1]);
        if (f[0] <= bp) break;
        bp = f[0];
    }
    *o++ = '\n';
    dv_write(2, b, (size_t)(o - b));
}

int main(int argc, char **argv)
{
    static const int sigs[] = { 4, 6, 7, 8, 11 };
    struct { void *sp; int flags, pad; unsigned long size; } ss = { altstack, 0, 0, sizeof altstack };
    struct ksa sa = { on_crash, 0x04000000ul | 0x08000000ul | 0x80000000ul | 4, app_kit_sigret, 0 };  /* RESTORER ONSTACK RESETHAND SIGINFO */
    app_kit_looking = dv_getenv("APPKIT_LOOK") != 0;
    const char *was = app_kit_looking ? dv_getenv("APPKIT_LOOK_WAS") : 0;          /* started again in a look: its time goes on */
    if (was && !strncmp(was, "ahead ", 6)) app_kit_ahead = kstrtol(was + 6, 0, 10);
    dv_syscall(131, (long)&ss, 0, 0, 0, 0, 0);
    for (int i = 0; i < 5; i++) dv_syscall(13, sigs[i], (long)&sa, 0, 8, 0, 0);
    sa.flags &= 0x7FFFFFFFul;
    if (dv_getenv("APPKIT")) dv_syscall(13, 3, (long)&sa, 0, 8, 0, 0);
    exit(app_main(argc, argv));
}

/* ------------------------------------------------------------------ the kit */
/* the data folder: ~/.local/share/<id>, the same for a trial run and the app in the Start menu */
const char *app_file(const char *name)
{
    static char p[4][400];
    static int k;
    char *o = p[k++ & 3];
    const char *h = dv_getenv("HOME");
    struct vfs_stat st;
    if (!name) name = "";
    if (name[0] == '/') { strlcpy(o, name, sizeof p[0]); return o; }
    ksnprintf(o, sizeof p[0], "%s/.local/share/%s", h && *h ? h : "/home/user", app_kit_id);
    if (vfs_stat(o, &st)) vfs_mkdir_p(o, 0755);          /* appkit has made it; the folders above it are not the app's business */
    strlcat(o, "/", sizeof p[0]);
    strlcat(o, name, sizeof p[0]);
    return o;
}

int app_load(const char *name, char *buf, size_t cap)
{
    size_t n = 0;
    if (!buf || !cap) return 0;
    int fd = dv_open(app_kit_find(name), DV_O_CLOEXEC, 0);
    while (fd >= 0 && n + 1 < cap) {
        long r = dv_read(fd, buf + n, cap - 1 - n);
        if (r <= 0) break;
        n += (size_t)r;
    }
    if (fd >= 0) dv_close(fd);
    buf[n] = 0;
    return (int)n;
}

int app_save(const char *name, const char *text)
{
    char tmp[420];
    const char *p = app_file(name);
    ksnprintf(tmp, sizeof tmp, "%s.new", p);
    int e = vfs_write_all(tmp, text ? text : "", text ? strlen(text) : 0);
    if (!e) e = dv_rename(tmp, p);
    return e;
}

/* app_ms and time tick together: app_ms() % 1000 is the part of the second that time() shows.  Else a second hand made of both
 * jumps back and forth.  app_ms never goes back, also when the computer's clock is set. */
uint64_t app_ms(void)
{
    static int part = -1;
    if (part < 0) part = (int)((clock_time_ms() % 1000 + 1000 - clock_ms() % 1000) % 1000);
    return app_kit_ms() + (uint64_t)part;
}

static unsigned long rnd;
int rand(void)                                           /* each look at the app gets the same numbers: the steps can count on them */
{
    if (!rnd) rnd = app_kit_looking ? 20251 : dv_mono_ns() | 1;
    rnd = rnd * 6364136223846793005ul + 1442695040888963407ul;
    return (int)(rnd >> 33);
}
void srand(unsigned seed) { if (!app_kit_looking) rnd = (unsigned long)seed * 2 + 1; }
int app_random(int n) { return n > 0 ? (int)(((unsigned long)rand() * (unsigned long)n) >> 31) : 0; }

/* ------------------------------------------------------------------ memory, strings */
void *malloc(size_t n) { return kmalloc(n ? n : 1); }
void *calloc(size_t n, size_t size) { return size && n > SIZE_MAX / size ? 0 : kzalloc(n * size + 1); }
void *realloc(void *p, size_t n) { return krealloc(p, n ? n : 1); }
void free(void *p) { kmfree(p); }
char *strdup(const char *s) { return kstrdup(s); }
char *strcpy(char *d, const char *s) { memcpy(d, s, strlen(s) + 1); return d; }
char *strcat(char *d, const char *s) { strcpy(d + strlen(d), s); return d; }
char *strncpy(char *d, const char *s, size_t n)
{
    size_t i = 0;
    for (; i < n && s[i]; i++) d[i] = s[i];
    for (; i < n; i++) d[i] = 0;
    return d;
}
char *strncat(char *d, const char *s, size_t n)
{
    char *o = d + strlen(d);
    while (n-- && *s) *o++ = *s++;
    *o = 0;
    return d;
}
size_t strspn(const char *s, const char *set) { size_t n = 0; while (s[n] && strchr(set, s[n])) n++; return n; }
size_t strcspn(const char *s, const char *set) { size_t n = 0; while (s[n] && !strchr(set, s[n])) n++; return n; }
char *strpbrk(const char *s, const char *set) { s += strcspn(s, set); return *s ? (char *)s : 0; }
char *strtok_r(char *s, const char *sep, char **next)
{
    if (!s) s = *next;
    if (!s) return 0;
    s += strspn(s, sep);
    if (!*s) { *next = 0; return 0; }
    char *e = s + strcspn(s, sep);
    *next = *e ? e + 1 : 0;
    *e = 0;
    return s;
}
char *strtok(char *s, const char *sep) { static char *next; return strtok_r(s, sep, &next); }
long strtol(const char *s, char **end, int base) { return kstrtol(s, end, base); }
unsigned long strtoul(const char *s, char **end, int base) { return kstrtoul(s, end, base); }
int atoi(const char *s) { return (int)kstrtol(s, 0, 10); }
long atol(const char *s) { return kstrtol(s, 0, 10); }
double atof(const char *s) { return strtod(s, 0); }
int abs(int v) { return v < 0 ? -v : v; }
long labs(long v) { return v < 0 ? -v : v; }
void qsort(void *base, size_t n, size_t size, int (*cmp)(const void *, const void *)) { kqsort(base, n, size, cmp); }
int isdigit(int c) { return k_isdigit(c); }
int isxdigit(int c) { return k_isxdigit(c); }
int isalpha(int c) { return k_isalpha(c); }
int isalnum(int c) { return k_isalnum(c); }
int isspace(int c) { return k_isspace(c); }
int isupper(int c) { return k_isupper(c); }
int islower(int c) { return k_islower(c); }
int isprint(int c) { return k_isprint(c); }
int ispunct(int c) { return k_isprint(c) && c != ' ' && !k_isalnum(c); }
int toupper(int c) { return k_toupper(c); }
int tolower(int c) { return k_tolower(c); }

static double p10(int e)
{
    double r = 1, b = 10;
    int n = e < 0 ? -e : e;
    for (; n; n >>= 1, b *= b) if (n & 1) r *= b;
    return e < 0 ? 1 / r : r;
}

double strtod(const char *s, char **end)
{
    const char *p = s;
    int neg = 0, any = 0, e = 0;
    double v = 0;
    while (k_isspace(*p)) p++;
    if (*p == '-' || *p == '+') neg = *p++ == '-';
    for (; k_isdigit(*p); p++, any = 1) v = v * 10 + (*p - '0');
    if (*p == '.') for (p++; k_isdigit(*p); p++, any = 1, e--) v = v * 10 + (*p - '0');
    if (!any) { if (end) *end = (char *)s; return 0; }
    if ((*p == 'e' || *p == 'E') && (k_isdigit(p[1]) || ((p[1] == '-' || p[1] == '+') && k_isdigit(p[2])))) {
        char *q;
        e += (int)kstrtol(p + 1, &q, 10);
        p = q;
    }
    if (end) *end = (char *)p;
    v = e < 0 ? v / p10(-e) : v * p10(e);
    return neg ? -v : v;
}

/* ------------------------------------------------------------------ printf */
struct sink { char *b; size_t cap, n; };
static void sputc(struct sink *k, char c) { if (k->n + 1 < k->cap) k->b[k->n] = c; k->n++; }

/* v >= 0 with prec digits after the point */
static int fmt_fixed(char *o, double v, int prec)
{
    char t[40];
    int n = 0, k = 0;
    double half = 0.5 / p10(prec);
    v += half;
    int big = 0;
    while (v >= 1e18) { v /= 10; big++; }
    unsigned long ip = (unsigned long)v;
    double f = v - (double)ip;
    do t[k++] = (char)('0' + ip % 10); while (ip /= 10);
    while (k) o[n++] = t[--k];
    while (big-- && n < 330) o[n++] = '0';
    if (prec) o[n++] = '.';
    for (int i = 0; i < prec; i++) {
        f *= 10;
        int d = (int)f;
        if (d > 9) d = 9;
        o[n++] = (char)('0' + d);
        f -= d;
    }
    return n;
}

static int fmt_exp(char *o, double v, int prec, int strip)
{
    int e = 0, n;
    if (v > 0) {
        while (v >= 10) { v /= 10; e++; }
        while (v < 1) { v *= 10; e--; }
        if (v + 0.5 / p10(prec) >= 10) { v /= 10; e++; }
    }
    n = fmt_fixed(o, v, prec);
    if (strip && prec) { while (o[n - 1] == '0') n--; if (o[n - 1] == '.') n--; }
    return n + ksnprintf(o + n, 8, "e%c%02d", e < 0 ? '-' : '+', e < 0 ? -e : e);
}

static int fmt_double(char *o, double v, char c, int prec)
{
    if (v != v) { memcpy(o, "nan", 3); return 3; }
    if (v > 1.7976931348623157e308) { memcpy(o, "inf", 3); return 3; }
    if (prec < 0) prec = 6;
    if (prec > 30) prec = 30;
    if (c == 'f') return fmt_fixed(o, v, prec);
    if (c == 'e') return fmt_exp(o, v, prec, 0);
    if (!prec) prec = 1;
    if (v != 0 && (v < 1e-4 || v >= p10(prec) - 0.5)) return fmt_exp(o, v, prec - 1, 1);
    int d = 1;
    for (double x = v; x >= 10; x /= 10) d++;
    if (v != 0) for (double x = v; x < 1; x *= 10) d--;
    int n = fmt_fixed(o, v, prec - d);
    if (prec - d > 0) { while (o[n - 1] == '0') n--; if (o[n - 1] == '.') n--; }
    return n;
}

int vsnprintf(char *buf, size_t cap, const char *fmt, va_list ap)
{
    if (cap > (size_t)1 << 31) cap = 0;          /* n += snprintf(b + n, sizeof b - n, ...) went past the end: no more is written */
    struct sink k = { buf, cap, 0 };
    char t[420];
    for (const char *p = fmt; *p; p++) {
        if (*p != '%') { sputc(&k, *p); continue; }
        int left = 0, zero = 0, plus = 0, space = 0, alt = 0, width = 0, prec = -1, l = 0;
        for (p++;; p++) {
            if (*p == '-') left = 1;
            else if (*p == '0') zero = 1;
            else if (*p == '+') plus = 1;
            else if (*p == ' ') space = 1;
            else if (*p == '#') alt = 1;
            else break;
        }
        if (*p == '*') { width = va_arg(ap, int); if (width < 0) { left = 1; width = -width; } p++; }
        else while (k_isdigit(*p)) width = width * 10 + (*p++ - '0');
        if (*p == '.') {
            prec = 0;
            p++;
            if (*p == '*') { prec = va_arg(ap, int); p++; }
            else while (k_isdigit(*p)) prec = prec * 10 + (*p++ - '0');
        }
        for (;; p++) {
            if (*p == 'l' || *p == 'z' || *p == 'j' || *p == 't') l++;
            else if (*p == 'h') l--;
            else break;
        }
        char c = *p;
        const char *s = t, *pre = "";
        int n = 0;
        if (!c) break;
        if (c == '%') { sputc(&k, '%'); continue; }
        if (c == 'c') { t[0] = (char)va_arg(ap, int); n = 1; zero = 0; }
        else if (c == 's') {
            s = va_arg(ap, const char *);
            if (!s) s = "(null)";
            n = prec >= 0 ? (int)strnlen(s, (size_t)prec) : (int)strlen(s);
            zero = 0;
        } else if (c == 'f' || c == 'F' || c == 'e' || c == 'E' || c == 'g' || c == 'G') {
            double v = va_arg(ap, double);
            if (v < 0) { pre = "-"; v = -v; }
            else pre = plus ? "+" : space ? " " : "";
            n = fmt_double(t, v, c < 'a' ? (char)(c + 32) : c, prec);
        } else if (c == 'd' || c == 'i' || c == 'u' || c == 'x' || c == 'X' || c == 'o' || c == 'p') {
            unsigned long v;
            int sg = c == 'd' || c == 'i';
            if (c == 'p') { v = (unsigned long)va_arg(ap, void *); alt = 1; c = 'x'; }
            else if (l > 0) v = va_arg(ap, unsigned long);
            else if (sg) v = (unsigned long)(long)va_arg(ap, int);
            else v = va_arg(ap, unsigned);
            if (l == -1) v = sg ? (unsigned long)(long)(short)v : (unsigned short)v;
            if (l == -2) v = sg ? (unsigned long)(long)(signed char)v : (unsigned char)v;
            if (sg && (long)v < 0) { pre = "-"; v = 0 - v; }
            else if (sg) pre = plus ? "+" : space ? " " : "";
            unsigned b = c == 'x' || c == 'X' ? 16 : c == 'o' ? 8 : 10;
            if (alt && b == 16 && v) pre = c == 'x' ? "0x" : "0X";
            const char *dg = c == 'X' ? "0123456789ABCDEF" : "0123456789abcdef";
            char *e = t + 200, *o = e;
            if (v || prec) do *--o = dg[v % b]; while (v /= b);
            while (e - o < prec && o > t) *--o = '0';
            if (prec >= 0) zero = 0;
            s = o;
            n = (int)(e - o);
        } else { sputc(&k, '%'); sputc(&k, c); continue; }
        int pl = (int)strlen(pre), pad = width - n - pl;
        if (!left && !zero) while (pad-- > 0) sputc(&k, ' ');
        while (*pre) sputc(&k, *pre++);
        if (!left && zero) while (pad-- > 0) sputc(&k, '0');
        for (int i = 0; i < n; i++) sputc(&k, s[i]);
        if (left) while (pad-- > 0) sputc(&k, ' ');
    }
    if (cap) buf[k.n < cap ? k.n : cap - 1] = 0;
    return (int)k.n;
}

int snprintf(char *buf, size_t cap, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, cap, fmt, ap);
    va_end(ap);
    return n;
}
int sprintf(char *buf, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, 1u << 30, fmt, ap);
    va_end(ap);
    return n;
}

/* ------------------------------------------------------------------ files */
struct app_stream { int fd, wr, eof, n, pos; char b[4096]; };
static struct app_stream s_in = { 0, 0, 0, 0, 0, { 0 } }, s_out = { 1, 1, 0, 0, 0, { 0 } }, s_err = { 2, 1, 0, 0, 0, { 0 } };
FILE *const stdin = &s_in, *const stdout = &s_out, *const stderr = &s_err;

int fflush(FILE *f)
{
    if (!f) f = stdout;
    int o = 0;
    while (f->wr && o < f->n) {
        long r = dv_write(f->fd, f->b + o, (size_t)(f->n - o));
        if (r <= 0) { f->n = 0; return EOF; }
        o += (int)r;
    }
    if (f->wr) f->n = 0;
    return 0;
}
size_t fwrite(const void *p, size_t size, size_t n, FILE *f)
{
    const char *s = p;
    size_t left = size * n;
    int nl = 0;
    if (!f || !f->wr) return 0;
    while (left) {
        size_t k = sizeof f->b - (size_t)f->n;
        if (k > left) k = left;
        memcpy(f->b + f->n, s, k);
        nl |= f->fd <= 2 && memchr(s, '\n', k) != 0;
        f->n += (int)k;
        s += k;
        left -= k;
        if (f->n == (int)sizeof f->b && fflush(f)) return 0;
    }
    if (nl || f->fd == 2) fflush(f);             /* what the app prints is seen line by line */
    return n;
}
int fputs(const char *s, FILE *f) { size_t n = strlen(s); return fwrite(s, 1, n, f) == n ? 0 : EOF; }
int fputc(int c, FILE *f) { char b = (char)c; return fwrite(&b, 1, 1, f) == 1 ? (unsigned char)c : EOF; }
int puts(const char *s) { fputs(s, stdout); return fputc('\n', stdout); }
int putchar(int c) { return fputc(c, stdout); }
static int vfpr(FILE *f, const char *fmt, va_list ap)
{
    char b[1024], *m = b;
    va_list ap2;
    va_copy(ap2, ap);
    int n = vsnprintf(b, sizeof b, fmt, ap);
    if (n >= (int)sizeof b && (m = malloc((size_t)n + 1))) vsnprintf(m, (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    if (!m) return -1;
    fwrite(m, 1, (size_t)n, f);
    if (m != b) free(m);
    return n;
}
int printf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vfpr(stdout, fmt, ap);
    va_end(ap);
    return n;
}
int fprintf(FILE *f, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vfpr(f, fmt, ap);
    va_end(ap);
    return n;
}
FILE *fopen(const char *path, const char *mode)
{
    int wr = mode[0] == 'w' || mode[0] == 'a';
    int fl = mode[0] == 'w' ? DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC : mode[0] == 'a' ? DV_O_WRONLY | DV_O_CREAT | DV_O_APPEND : 0;
    int fd = dv_open(wr ? app_file(path) : app_kit_find(path), fl | DV_O_CLOEXEC, 0644);
    if (fd < 0) return 0;
    FILE *f = calloc(1, sizeof *f);
    if (!f) { dv_close(fd); return 0; }
    f->fd = fd;
    f->wr = wr;
    return f;
}
int fclose(FILE *f)
{
    if (!f) return EOF;
    int e = fflush(f);
    if (f->fd > 2) { dv_close(f->fd); free(f); }
    return e;
}
int fgetc(FILE *f)
{
    if (!f || f->wr) return EOF;
    if (f->pos >= f->n) {
        long r = dv_read(f->fd, f->b, sizeof f->b);
        f->pos = f->n = 0;
        if (r <= 0) { f->eof = 1; return EOF; }
        f->n = (int)r;
    }
    return (unsigned char)f->b[f->pos++];
}
char *fgets(char *buf, int cap, FILE *f)
{
    int n = 0, c = 0;
    while (n + 1 < cap && c != '\n' && (c = fgetc(f)) != EOF) buf[n++] = (char)c;
    if (n) buf[n] = 0;
    return n ? buf : 0;
}
size_t fread(void *p, size_t size, size_t n, FILE *f)
{
    char *o = p;
    size_t k = 0;
    int c;
    if (!size) return 0;
    while (k < size * n && (c = fgetc(f)) != EOF) o[k++] = (char)c;
    return k / size;
}
int fseek(FILE *f, long off, int whence)
{
    fflush(f);
    if (whence == SEEK_CUR && !f->wr) off -= f->n - f->pos;
    f->eof = 0;
    if (!f->wr) f->n = f->pos = 0;
    return dv_syscall(8, f->fd, off, whence, 0, 0, 0) < 0 ? -1 : 0;
}
long ftell(FILE *f)
{
    long r = dv_syscall(8, f->fd, 0, SEEK_CUR, 0, 0, 0);
    return f->wr ? r + f->n : r - (f->n - f->pos);
}
int feof(FILE *f) { return f->eof; }
int remove(const char *path) { return dv_unlink(app_file(path)) < 0 ? -1 : 0; }
int rename(const char *from, const char *to) { return dv_rename(app_file(from), app_file(to)) < 0 ? -1 : 0; }
void exit(int code) { fflush(stdout); app_kit_flush(); dv_exit_group(code); }
void abort(void)
{
    fflush(stdout);
    dv_kill(dv_getpid(), 6);
    dv_exit_group(134);
}

int sscanf(const char *s, const char *fmt, ...)
{
    const char *s0 = s;
    int got = 0;
    va_list ap;
    va_start(ap, fmt);
    for (const char *p = fmt; *p; p++) {
        if (k_isspace(*p)) { while (k_isspace(*s)) s++; continue; }
        if (*p != '%') { if (*s != *p) break; s++; continue; }
        p++;
        if (*p == '%') { if (*s != '%') break; s++; continue; }
        int skip = 0, width = 0, l = 0;
        if (*p == '*') { skip = 1; p++; }
        while (k_isdigit(*p)) width = width * 10 + (*p++ - '0');
        for (; *p == 'l' || *p == 'h' || *p == 'z'; p++) l += *p == 'h' ? -1 : 1;
        if (*p == 'n') { *va_arg(ap, int *) = (int)(s - s0); continue; }
        if (*p != 'c' && *p != '[') while (k_isspace(*s)) s++;
        if (!*s) { if (!got && !skip) got = EOF; break; }
        if (*p == 'd' || *p == 'i' || *p == 'u' || *p == 'x' || *p == 'f' || *p == 'g' || *p == 'e') {
            char t[64], *e;
            strlcpy(t, s, width && width < 63 ? (size_t)width + 1 : sizeof t);
            if (*p == 'f' || *p == 'g' || *p == 'e') {
                double v = strtod(t, &e);
                if (e == t) break;
                if (!skip) { if (l > 0) *va_arg(ap, double *) = v; else *va_arg(ap, float *) = (float)v; got++; }
            } else {
                long v = kstrtol(t, &e, *p == 'x' ? 16 : *p == 'i' ? 0 : 10);
                if (e == t) break;
                if (!skip) { if (l > 0) *va_arg(ap, long *) = v; else if (l < 0) *va_arg(ap, short *) = (short)v; else *va_arg(ap, int *) = (int)v; got++; }
            }
            s += e - t;
        } else if (*p == 's' || *p == 'c' || *p == '[') {
            char in[256], *o = skip ? 0 : va_arg(ap, char *);
            char kind = *p;
            int n = 0, max = width ? width : kind == 'c' ? 1 : 1 << 30;
            memset(in, kind == 'c', sizeof in);
            if (kind == 's') for (int i = 1; i < 256; i++) in[i] = !k_isspace(i);
            if (kind == '[') {
                int neg = p[1] == '^';
                if (neg) p++;
                memset(in, neg, sizeof in);
                const char *q = ++p;
                for (; *p && (*p != ']' || p == q); p++) {
                    if (p[1] == '-' && p[2] && p[2] != ']') { for (int i = (unsigned char)*p; i <= (unsigned char)p[2]; i++) in[i] = (char)!neg; p += 2; }
                    else in[(unsigned char)*p] = (char)!neg;
                }
            }
            for (; n < max && *s && in[(unsigned char)*s]; n++, s++) if (o) o[n] = *s;
            if (!n) break;
            if (o) { if (kind != 'c') o[n] = 0; got++; }
        } else break;
    }
    va_end(ap);
    return got;
}

/* ------------------------------------------------------------------ time */
time_t time(time_t *t)
{
    static int64_t start;                        /* what time() is when app_ms() is 0, in ms, a whole second */
    int64_t ms = (int64_t)app_ms(), s = (int64_t)clock_time_ms() + app_kit_ahead - ms;
    if (s - start > 700 || start - s > 700) start = (s + 500) / 1000 * 1000;      /* the first time, and when the clock was set */
    time_t v = (ms + start) / 1000;
    if (t) *t = v;
    return v;
}
static struct tm *to_tm(struct tm *r, const struct clock_tm *c)
{
    r->tm_sec = c->sec; r->tm_min = c->min; r->tm_hour = c->hour; r->tm_mday = c->mday; r->tm_mon = c->mon - 1;
    r->tm_year = c->year - 1900; r->tm_wday = c->wday; r->tm_yday = c->yday; r->tm_isdst = c->isdst;
    return r;
}
static void from_tm(struct clock_tm *c, const struct tm *tm)
{
    memset(c, 0, sizeof *c);
    c->sec = tm->tm_sec; c->min = tm->tm_min; c->hour = tm->tm_hour; c->mday = tm->tm_mday; c->mon = tm->tm_mon + 1;
    c->year = tm->tm_year + 1900; c->wday = tm->tm_wday; c->yday = tm->tm_yday; c->isdst = tm->tm_isdst;
}
struct tm *localtime(const time_t *t)
{
    static struct tm r;
    struct clock_tm c;
    clock_localtime(t ? *t : time(0), &c);
    return to_tm(&r, &c);
}
struct tm *gmtime(const time_t *t)
{
    static struct tm r;
    struct clock_tm c;
    clock_gmtime(t ? *t : time(0), &c);
    return to_tm(&r, &c);
}
time_t mktime(struct tm *tm)
{
    struct clock_tm c, l;
    from_tm(&c, tm);
    int m = c.mon - 1, y = m >= 0 ? m / 12 : -((11 - m) / 12);       /* month 13 is January of the next year */
    c.year += y;
    c.mon = m - y * 12 + 1;
    time_t rest = (time_t)(c.mday - 1) * 86400 + (time_t)c.hour * 3600 + (time_t)c.min * 60 + c.sec;
    c.mday = 1;
    c.hour = c.min = c.sec = 0;
    time_t t = clock_timegm(&c) + rest, u = t;
    for (int i = 0; i < 2; i++) { clock_localtime(u, &l); u = t - l.utcoff; }
    clock_localtime(u, &l);
    to_tm(tm, &l);
    return u;
}
double difftime(time_t a, time_t b) { return (double)(a - b); }
clock_t clock(void) { return (clock_t)(app_kit_ms() * 1000); }
size_t strftime(char *buf, size_t cap, const char *fmt, const struct tm *tm)
{
    struct clock_tm c;
    from_tm(&c, tm);
    return clock_strftime(buf, cap, fmt, &c);
}

/* ------------------------------------------------------------------ mathematics (good to about 1e-14) */
union db { double d; unsigned long u; };
double fabs(double x) { return x < 0 ? -x : x; }
double trunc(double x) { return fabs(x) < 4e15 ? (double)(long)x : x; }
double floor(double x) { double t = trunc(x); return t > x ? t - 1 : t; }
double ceil(double x) { double t = trunc(x); return t < x ? t + 1 : t; }
double round(double x) { return x < 0 ? -floor(-x + 0.5) : floor(x + 0.5); }
double fmod(double x, double y)
{
    double a = fabs(x), b = fabs(y);
    if (!(b > 0) || a != a) return 0;
    if (a / b < 4e15) a -= trunc(a / b) * b;
    else while (a >= b) { double c = b; while (c * 2 <= a) c *= 2; a -= c; }
    if (a < 0) a += b;
    return x < 0 ? -a : a;
}
double sqrt(double x)
{
    union db g;
    if (!(x > 0)) return x < 0 ? (x - x) / (x - x) : x;
    if (x > 1.7e308) return x;
    g.d = x;
    g.u = (g.u >> 1) + 0x1FF8000000000000ul;
    for (int i = 0; i < 5; i++) g.d = 0.5 * (g.d + x / g.d);
    return g.d;
}
double hypot(double x, double y) { return sqrt(x * x + y * y); }
static double ksin(double r) { double z = r * r; return r * (1 + z * (-1.0 / 6 + z * (1.0 / 120 + z * (-1.0 / 5040 + z * (1.0 / 362880 + z * (-1.0 / 39916800 + z * (1.0 / 6227020800.0 - z / 1307674368000.0))))))); }
static double kcos(double r) { double z = r * r; return 1 + z * (-0.5 + z * (1.0 / 24 + z * (-1.0 / 720 + z * (1.0 / 40320 + z * (-1.0 / 3628800 + z * (1.0 / 479001600.0 - z / 87178291200.0)))))); }
static double sc(double x, int q)
{
    double n = round(x / (M_PI / 2));
    double r = (x - n * 1.5707963267341256) - n * 6.0771005065061922e-11;
    int k = (int)((long)n + q) & 3;
    double v = k & 1 ? kcos(r) : ksin(r);
    return k & 2 ? -v : v;
}
double sin(double x) { return sc(x, 0); }
double cos(double x) { return sc(x, 1); }
double tan(double x) { return sin(x) / cos(x); }
double atan(double x)
{
    if (x < 0) return -atan(-x);
    if (x > 1) return M_PI / 2 - atan(1 / x);
    int h = 0;
    for (; h < 3; h++) x = x / (1 + sqrt(1 + x * x));
    double z = x * x, s = 0;
    for (int i = 17; i >= 1; i -= 2) s = 1.0 / i - z * s;
    return x * s * 8;
}
double atan2(double y, double x)
{
    if (x > 0) return atan(y / x);
    if (x < 0) return y < 0 ? atan(y / x) - M_PI : atan(y / x) + M_PI;
    return y > 0 ? M_PI / 2 : y < 0 ? -M_PI / 2 : 0;
}
double asin(double x) { return atan2(x, sqrt((1 - x) * (1 + x))); }
double acos(double x) { return atan2(sqrt((1 - x) * (1 + x)), x); }
double exp(double x)
{
    union db e;
    if (x > 709.7) return 1e308 * 1e10;
    if (x < -708) return 0;
    double n = round(x / 0.6931471805599453), r = (x - n * 0.693147180369123816490) - n * 1.90821492927058770002e-10, s = 1;
    for (int i = 14; i > 0; i--) s = 1 + s * r / i;
    e.u = (unsigned long)(1023 + (long)n) << 52;
    return s * e.d;
}
double log(double x)
{
    union db u;
    if (!(x > 0)) return x < 0 ? (x - x) / (x - x) : -1e308 * 1e10;
    if (x > 1.7976931348623157e308) return x;
    u.d = x;
    int e = (int)(u.u >> 52) - 1023;
    u.u = (u.u & 0xFFFFFFFFFFFFFul) | 0x3FF0000000000000ul;
    if (u.d > 1.4142135623730951) { u.d /= 2; e++; }
    double f = (u.d - 1) / (u.d + 1), z = f * f, s = 0;
    for (int i = 21; i >= 1; i -= 2) s = 1.0 / i + z * s;
    return e * 0.6931471805599453 + 2 * f * s;
}
double log10(double x) { return log(x) * 0.43429448190325182765; }
double pow(double x, double y)
{
    if (y == 0) return 1;
    if (y == trunc(y) && fabs(y) < 1024) {
        double r = 1, b = y < 0 ? 1 / x : x;
        for (long n = (long)fabs(y); n; n >>= 1, b *= b) if (n & 1) r *= b;
        return r;
    }
    if (x == 0) return 0;
    if (x < 0) return (x - x) / (x - x);
    return exp(y * log(x));
}
