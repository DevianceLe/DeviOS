/* mkhdrs.c -- DeviOS: musl's generated headers, made in the OS.
 *
 *   mkhdrs MUSLSRC OBJ VERSION
 *
 * What musl's Makefile does with sed and printf (there is no POSIX sed script
 * runner in dvmake), byte for byte:
 *   OBJ/include/bits/alltypes.h  tools/mkalltypes.sed over
 *                                arch/x86_64/bits/alltypes.h.in + include/alltypes.h.in
 *   OBJ/include/bits/syscall.h   arch/x86_64/bits/syscall.h.in, then its lines with
 *                                __NR_ (first one) changed to SYS_
 *   OBJ/src/internal/version.h   #define VERSION "<VERSION>"
 * The directories must exist.  Plain C of the toolchain dialect, on compiler/rt.h. */
#include "rt.h"

static char *buf;
static unsigned long blen, bcap;

static void put(const char *s, unsigned long n)
{
    if (blen + n + 1 > bcap) {
        unsigned long nc = bcap ? bcap * 2 : 65536;
        while (nc < blen + n + 1) nc *= 2;
        char *b = (char *)rt_alloc(nc);
        if (!b) { rt_puts(2, "mkhdrs: out of memory\n"); rt_exit(1); }
        if (blen) rt_memcpy(b, buf, blen);
        buf = b;
        bcap = nc;
    }
    rt_memcpy(buf + blen, s, n);
    blen += n;
}

static void puts_(const char *s) { put(s, rt_strlen(s)); }

static char *path3(const char *a, const char *b)
{
    unsigned long la = rt_strlen(a), lb = rt_strlen(b);
    char *p = (char *)rt_alloc(la + lb + 2);
    if (!p) { rt_puts(2, "mkhdrs: out of memory\n"); rt_exit(1); }
    rt_memcpy(p, a, la);
    p[la] = '/';
    rt_memcpy(p + la + 1, b, lb);
    return p;
}

static char *slurp(const char *path, unsigned long *len)
{
    char *d = 0;
    if (rt_read_all(path, &d, len)) { rt_puts(2, "mkhdrs: cannot read "); rt_puts(2, path); rt_puts(2, "\n"); rt_exit(1); }
    return d;
}

static void spit(const char *path)
{
    if (rt_write_all(path, buf, blen)) { rt_puts(2, "mkhdrs: cannot write "); rt_puts(2, path); rt_puts(2, "\n"); rt_exit(1); }
    blen = 0;
}

static int starts(const char *s, unsigned long n, const char *p)
{
    unsigned long i = 0;
    while (p[i]) { if (i >= n || s[i] != p[i]) return 0; i++; }
    return 1;
}

/* one line of alltypes.h.in (without its newline), as mkalltypes.sed rewrites it */
static void alltypes_line(const char *l, unsigned long n)
{
    const char *kw = 0, *pre = 0;
    unsigned long k = 0;
    if (starts(l, n, "TYPEDEF")) { kw = "typedef"; pre = ""; k = 7; }
    else if (starts(l, n, "STRUCT")) { kw = "struct"; pre = "struct_"; k = 6; }
    else if (starts(l, n, "UNION")) { kw = "union"; pre = "union_"; k = 5; }
    if (!kw || n == 0 || l[n - 1] != ';') { put(l, n); put("\n", 1); return; }
    const char *name, *body;
    unsigned long namelen, bodylen;
    if (kw[0] == 't') {
        /* TYPEDEF \(.*\) \([^ ]*\);  -- greedy: the name is after the last blank */
        if (n < 9 || l[7] != ' ') { put(l, n); put("\n", 1); return; }
        unsigned long e = n - 1, s = e;
        while (s > 8 && l[s - 1] != ' ') s--;
        if (s <= 8) { put(l, n); put("\n", 1); return; }
        name = l + s; namelen = e - s;
        body = l + 8; bodylen = (s - 1) - 8;
    } else {
        /* STRUCT * \([^ ]*\) \(.*\);  -- blanks, a name, a blank, the body */
        unsigned long i = k;
        while (i < n && l[i] == ' ') i++;
        unsigned long s = i;
        while (i < n && l[i] != ' ') i++;
        if (i >= n || i == s) { put(l, n); put("\n", 1); return; }
        name = l + s; namelen = i - s;
        body = l + i + 1; bodylen = (n - 1) - (i + 1);
    }
    puts_("#if defined(__NEED_"); puts_(pre); put(name, namelen);
    puts_(") && !defined(__DEFINED_"); puts_(pre); put(name, namelen); puts_(")\n");
    puts_(kw); puts_(" ");
    if (kw[0] == 't') { put(body, bodylen); puts_(" "); put(name, namelen); }
    else { put(name, namelen); puts_(" "); put(body, bodylen); }
    puts_(";\n#define __DEFINED_"); puts_(pre); put(name, namelen); puts_("\n#endif\n\n");
}

static void alltypes(const char *path)
{
    unsigned long n, i = 0;
    char *d = slurp(path, &n);
    while (i < n) {
        unsigned long s = i;
        while (i < n && d[i] != '\n') i++;
        alltypes_line(d + s, i - s);
        if (i < n) i++;
    }
}

int main(int argc, char **argv)
{
    if (argc != 4) { rt_puts(2, "usage: mkhdrs MUSLSRC OBJ VERSION\n"); return 1; }
    const char *src = argv[1], *obj = argv[2];
    unsigned long n, i;

    alltypes(path3(src, "arch/x86_64/bits/alltypes.h.in"));
    alltypes(path3(src, "include/alltypes.h.in"));
    spit(path3(obj, "include/bits/alltypes.h"));

    char *d = slurp(path3(src, "arch/x86_64/bits/syscall.h.in"), &n);
    put(d, n);
    i = 0;
    while (i < n) {
        unsigned long s = i, j;
        while (i < n && d[i] != '\n') i++;
        for (j = s; j + 5 <= i; j++) if (starts(d + j, i - j, "__NR_")) break;
        if (j + 5 <= i) {
            put(d + s, j - s);
            puts_("SYS_");
            put(d + j + 5, i - (j + 5));
            puts_("\n");
        }
        if (i < n) i++;
    }
    spit(path3(obj, "include/bits/syscall.h"));

    puts_("#define VERSION \""); puts_(argv[3]); puts_("\"\n");
    spit(path3(obj, "src/internal/version.h"));
    return 0;
}
