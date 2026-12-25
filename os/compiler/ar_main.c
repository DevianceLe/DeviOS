/* ar_main.c -- the OS's archiver (/usr/bin/ar in the OS, compiler/hostar on
 * the PC).  The archives are GNU ar's, byte for byte as `ar rcsD` writes
 * them:
 *
 *   ar {r|q|d|t|x|p|s}[cvsSuDUo] ARCHIVE [MEMBER...]     (a leading - is fine)
 *   ranlib ARCHIVE...                                  (when called ranlib)
 *
 *   r  replace members of the same name, append the others   q  append
 *   d  delete   t  list (v: with modes and sizes)   x  extract   p  print
 *   s  (re)write the symbol index; alone it is ranlib
 *   c  no "creating" message   v  verbose   S  no index   D U u o  accepted
 *
 * Format: "!<arch>\n"; 60-byte member headers (name/ date uid gid mode size
 * `\n); the GNU symbol index "/" (big-endian count, member offsets, names)
 * whenever a member is an object (also for `ar rc`, as GNU ar does), the
 * long-name table "//" for names over 15 characters ("/N" in the header).
 * New members get date 0, uid 0, gid 0, mode 644 (deterministic, GNU ar's
 * D); members kept from the old archive keep their header fields.
 *
 * Written in the toolchain's C (compiler/asld.h: the aio_* calls only). */
#include "asld.h"

typedef struct Mem Mem;
struct Mem {
    char *name;
    u8   *data;
    u64   size;
    char  fields[33];     /* date uid gid mode as in the old header (32 chars), or "" for a new member */
};

static Mem *mems;
static int nmems, capmems;
static const char *prog = "ar";

static void fail(const char *a, const char *b, const char *c)
{
    out_str(2, prog);
    out_str(2, ": ");
    out_str(2, a);
    out_str(2, b);
    out_str(2, c);
    out_str(2, "\n");
    aio_exit(1);
}

static Mem *mem_add(void)
{
    if (nmems == capmems) {
        int nc = capmems ? capmems * 2 : 64;
        mems = (Mem *)xgrow(mems, sizeof(Mem) * (u64)capmems, sizeof(Mem) * (u64)nc);
        capmems = nc;
    }
    xmemset(&mems[nmems], 0, sizeof(Mem));
    return &mems[nmems++];
}


static u64 dec(const u8 *p, int n)
{
    u64 v = 0;
    int i;
    for (i = 0; i < n && p[i] == ' '; i++) {}
    for (; i < n && p[i] >= '0' && p[i] <= '9'; i++) v = v * 10 + (u64)(p[i] - '0');
    return v;
}

/* ------------------------------------------------------------------ */
/* reading an archive */
static void read_archive(const char *path, u8 *d, u64 len)
{
    u64 pos = 8;
    const char *longnames = 0;
    u64 longlen = 0;
    if (len < 8 || xmemcmp(d, "!<arch>\n", 8)) {
        if (len >= 8 && !xmemcmp(d, "!<thin>\n", 8)) fail(path, ": thin archives are not supported", "");
        fail(path, ": file format not recognized", "");
    }
    while (pos + 60 <= len) {
        const u8 *h = d + pos;
        u64 size = dec(h + 48, 10), body = pos + 60;
        Mem *m;
        if (h[58] != '`' || h[59] != '\n' || body + size > len) fail(path, ": malformed archive", "");
        if (h[0] == '/' && (h[1] == ' ' || !xmemcmp(h, "/SYM64/ ", 8))) { pos = body + size + (size & 1); continue; }
        if (h[0] == '/' && h[1] == '/') {
            longnames = (const char *)d + body;
            longlen = size;
            pos = body + size + (size & 1);
            continue;
        }
        if (!xmemcmp(h, "__.SYMDEF", 9)) { pos = body + size + (size & 1); continue; }
        m = mem_add();
        if (h[0] == '/' && h[1] >= '0' && h[1] <= '9') {
            u64 lo = dec(h + 1, 15), e;
            if (!longnames || lo >= longlen) fail(path, ": bad long member name", "");
            e = lo;
            while (e < longlen && longnames[e] != '\n' && !(longnames[e] == '/' && (e + 1 >= longlen || longnames[e + 1] == '\n'))) e++;
            m->name = xstrndup(longnames + lo, e - lo);
        } else {
            int e = 0;
            while (e < 16 && h[e] != '/' && h[e] != ' ') e++;
            m->name = xstrndup((const char *)h, (u64)e);
        }
        m->data = d + body;
        m->size = size;
        xmemcpy(m->fields, h + 16, 32);
        m->fields[32] = 0;
        pos = body + size + (size & 1);
    }
}

/* ------------------------------------------------------------------ */
/* the symbol index: each object member's defined global, weak and common
 * symbols, in member order and symbol-table order (BFD's armap) */
typedef struct Sym Sym;
struct Sym {
    const char *name;
    int mem;
};

static Sym *syms;
static int nsyms, capsyms;

static void sym_add(const char *name, int mem)
{
    if (nsyms == capsyms) {
        int nc = capsyms ? capsyms * 2 : 256;
        syms = (Sym *)xgrow(syms, sizeof(Sym) * (u64)capsyms, sizeof(Sym) * (u64)nc);
        capsyms = nc;
    }
    syms[nsyms].name = name;
    syms[nsyms].mem = mem;
    nsyms++;
}

static int is_object(Mem *m)
{
    return m->size >= 52 && m->data[0] == 0x7f && m->data[1] == 'E' && m->data[2] == 'L' && m->data[3] == 'F' &&
           (m->data[4] == 1 || m->data[4] == 2) && m->data[5] == 1;
}

static void index_member(int mi)
{
    Mem *m = &mems[mi];
    const u8 *d = m->data;
    int c64 = d[4] == 2, shent = c64 ? 64 : 40, syment = c64 ? 24 : 16;
    u64 shoff, shnum, i;
    if (c64) { shoff = get_le(d + 40, 8); shnum = get_le(d + 60, 2); }
    else { shoff = get_le(d + 32, 4); shnum = get_le(d + 48, 2); }
    if (shoff + shnum * (u64)shent > m->size) return;
    for (i = 0; i < shnum; i++) {
        const u8 *h = d + shoff + i * (u64)shent;
        u64 off, size, link, n, k, stroff;
        if (get_le(h + 4, 4) != 2) continue;          /* SHT_SYMTAB */
        off = c64 ? get_le(h + 24, 8) : get_le(h + 16, 4);
        size = c64 ? get_le(h + 32, 8) : get_le(h + 20, 4);
        if (c64) link = get_le(h + 40, 4);
        else link = get_le(h + 24, 4);
        if (off + size > m->size || link >= shnum) return;
        {
            const u8 *lh = d + shoff + link * (u64)shent;
            stroff = c64 ? get_le(lh + 24, 8) : get_le(lh + 16, 4);
        }
        n = size / (u64)syment;
        for (k = 1; k < n; k++) {
            const u8 *e = d + off + k * (u64)syment;
            int info = c64 ? e[4] : e[12], bind = info >> 4;
            u64 shndx = c64 ? get_le(e + 6, 2) : get_le(e + 14, 2);
            if (shndx == 0) continue;
            if (bind != 1 && bind != 2 && bind != 10 && shndx != 0xfff2) continue;
            if (stroff + get_le(e, 4) >= m->size) continue;
            sym_add((const char *)d + stroff + get_le(e, 4), mi);
        }
        return;
    }
}

/* ------------------------------------------------------------------ */
/* writing */
static void field(Buf *b, const char *s, int width)
{
    int n = (int)xstrlen(s);
    buf_put(b, s, (u64)n);
    if (n < width) buf_fill(b, ' ', (u64)(width - n));
}

static void header(Buf *b, const char *name, const char *fields, u64 size)
{
    char num[24];
    field(b, name, 16);
    if (fields) buf_put(b, fields, 32);
    else {
        field(b, "0", 12);
        field(b, "0", 6);
        field(b, "0", 6);
        field(b, "644", 8);
    }
    fmt_u64(num, size);
    field(b, num, 10);
    buf_str(b, "`\n");
}

static void write_archive(const char *path, int armap)
{
    Buf out, lnames;
    u64 *lnoff, idxsize = 0, strsize = 0, pos;
    u64 *moff;
    int i, anyobj = 0;
    char num[24];
    xmemset(&out, 0, sizeof(out));
    xmemset(&lnames, 0, sizeof(lnames));
    nsyms = 0;
    lnoff = (u64 *)xalloc(8 * (u64)(nmems + 1));
    moff = (u64 *)xalloc(8 * (u64)(nmems + 1));
    for (i = 0; i < nmems; i++) {
        if (is_object(&mems[i])) {
            anyobj = 1;
            if (armap) index_member(i);
        }
        if (xstrlen(mems[i].name) > 15) {
            lnoff[i] = lnames.len;
            buf_str(&lnames, mems[i].name);
            buf_str(&lnames, "/\n");
        }
    }
    if (lnames.len & 1) buf_byte(&lnames, '\n');
    if (armap && anyobj) {
        for (i = 0; i < nsyms; i++) strsize += xstrlen(syms[i].name) + 1;
        idxsize = 4 + 4 * (u64)nsyms + strsize;
        if (idxsize & 1) idxsize++;
    }
    /* member offsets */
    pos = 8;
    if (armap && anyobj) pos += 60 + idxsize;
    if (lnames.len) pos += 60 + lnames.len;
    for (i = 0; i < nmems; i++) {
        moff[i] = pos;
        pos += 60 + mems[i].size + (mems[i].size & 1);
    }
    buf_reserve(&out, pos);
    buf_str(&out, "!<arch>\n");
    if (armap && anyobj) {
        u64 start;
        field(&out, "/", 16);
        field(&out, "0", 12);
        field(&out, "0", 6);
        field(&out, "0", 6);
        field(&out, "0", 8);
        fmt_u64(num, idxsize);
        field(&out, num, 10);
        buf_str(&out, "`\n");
        start = out.len;
        buf_byte(&out, (int)((u64)nsyms >> 24) & 255);
        buf_byte(&out, (int)((u64)nsyms >> 16) & 255);
        buf_byte(&out, (int)((u64)nsyms >> 8) & 255);
        buf_byte(&out, (int)nsyms & 255);
        for (i = 0; i < nsyms; i++) {
            u64 o = moff[syms[i].mem];
            if (o > 0xffffffffu) fail(path, ": archive too big for a 32-bit index", "");
            buf_byte(&out, (int)(o >> 24) & 255);
            buf_byte(&out, (int)(o >> 16) & 255);
            buf_byte(&out, (int)(o >> 8) & 255);
            buf_byte(&out, (int)o & 255);
        }
        for (i = 0; i < nsyms; i++) buf_put(&out, syms[i].name, xstrlen(syms[i].name) + 1);
        while (out.len - start < idxsize) buf_byte(&out, 0);
    }
    if (lnames.len) {
        field(&out, "//", 48);
        fmt_u64(num, lnames.len);
        field(&out, num, 10);
        buf_str(&out, "`\n");
        buf_put(&out, lnames.p, lnames.len);
    }
    for (i = 0; i < nmems; i++) {
        Mem *m = &mems[i];
        char nm[40];
        if (xstrlen(m->name) > 15) {
            nm[0] = '/';
            fmt_u64(nm + 1, lnoff[i]);
        } else {
            u64 l = xstrlen(m->name);
            xmemcpy(nm, m->name, l);
            nm[l] = '/';
            nm[l + 1] = 0;
        }
        header(&out, nm, m->fields[0] ? m->fields : 0, m->size);
        buf_put(&out, m->data, m->size);
        if (m->size & 1) buf_byte(&out, '\n');
    }
    if (write_file(path, out.p, out.len) != 0) fail("cannot write ", path, "");
}

/* ------------------------------------------------------------------ */
static int find_mem(const char *name)
{
    int i;
    for (i = 0; i < nmems; i++) if (!xstrcmp(mems[i].name, name)) return i;
    return -1;
}

static void usage(void)
{
    out_str(2, "usage: ar {r|q|d|t|x|p|s}[cvsSuDUo] ARCHIVE [MEMBER...]\n"
               "       ranlib ARCHIVE...\n");
    aio_exit(2);
}

/* "rw-r--r-- 0/0   1280 Jan  1 00:00 1970 name" (ar tv, in UTC) */
static void list_verbose(Mem *m)
{
    static const char *mon[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    char num[24], line[200];
    u64 mode = 0644, uid = 0, gid = 0, date = 0, days, secs, y, mo, d, era, doe, yoe, doy, mp;
    int i, n = 0;
    const char *s;
    if (m->fields[0]) {
        const char *f = m->fields;
        date = dec((const u8 *)f, 12);
        uid = dec((const u8 *)f + 12, 6);
        gid = dec((const u8 *)f + 18, 6);
        mode = 0;
        for (i = 24; i < 32 && f[i] >= '0' && f[i] <= '7'; i++) mode = mode * 8 + (u64)(f[i] - '0');
    }
    for (i = 8; i >= 0; i--) line[n++] = (mode >> i) & 1 ? "xwr"[i % 3] : '-';
    line[n++] = ' ';
    fmt_u64(num, uid);
    for (s = num; *s; s++) line[n++] = *s;
    line[n++] = '/';
    fmt_u64(num, gid);
    for (s = num; *s; s++) line[n++] = *s;
    fmt_u64(num, m->size);
    for (i = (int)xstrlen(num); i < 7; i++) line[n++] = ' ';
    for (s = num; *s; s++) line[n++] = *s;
    line[n++] = ' ';
    /* the civil date of a day count (Howard Hinnant's algorithm, integers only) */
    days = date / 86400 + 719468;
    secs = date % 86400;
    era = days / 146097;
    doe = days - era * 146097;
    yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    y = yoe + era * 400;
    doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    mo = mp < 10 ? mp + 3 : mp - 9;
    if (mo <= 2) y++;
    for (s = mon[mo - 1]; *s; s++) line[n++] = *s;
    line[n++] = ' ';
    line[n++] = d < 10 ? ' ' : (char)('0' + d / 10);
    line[n++] = (char)('0' + d % 10);
    line[n++] = ' ';
    line[n++] = (char)('0' + secs / 36000);
    line[n++] = (char)('0' + secs / 3600 % 10);
    line[n++] = ':';
    line[n++] = (char)('0' + secs % 3600 / 600);
    line[n++] = (char)('0' + secs % 600 / 60);
    line[n++] = ' ';
    fmt_u64(num, y);
    for (s = num; *s; s++) line[n++] = *s;
    line[n++] = ' ';
    line[n] = 0;
    out_str(1, line);
    out_str(1, m->name);
    out_str(1, "\n");
}

static int ranlib_main(int argc, char **argv)
{
    int i;
    if (argc < 2) usage();
    for (i = 1; i < argc; i++) {
        u64 len;
        u8 *d = (u8 *)read_file(argv[i], &len);
        if (!d) fail(argv[i], ": No such file or directory", "");
        nmems = 0;
        read_archive(argv[i], d, len);
        write_archive(argv[i], 1);
    }
    return 0;
}

int main(int argc, char **argv)
{
    char keys[64];
    int nk = 0, argi = 1, i, op = 0, armap = 1, verbose = 0, create_msg = 1, changed = 0;
    const char *archive;
    u8 *old;
    u64 oldlen = 0;
    if (argc >= 1 && !xstrcmp(asld_basename(argv[0]), "ranlib")) {
        prog = "ranlib";
        return ranlib_main(argc, argv);
    }
    /* the key letters: the first argument (a leading - allowed), and any
     * more -letters before the archive; --options are ignored */
    while (argi < argc) {
        const char *a = argv[argi];
        if (!xstrcmp(a, "--version") || !xstrcmp(a, "-V")) {
            out_str(1, "GNU ar compatible: DeviOS ar\n");
            aio_exit(0);
        }
        if (a[0] == '-' && a[1] == '-') {
            if ((!xstrcmp(a, "--plugin") || !xstrcmp(a, "--target") || !xstrcmp(a, "--output")) && argi + 1 < argc) argi++;
            argi++;
            continue;
        }
        if (nk && a[0] != '-') break;
        if (a[0] == '-') a++;
        while (*a && nk < 62) keys[nk++] = *a++;
        argi++;
    }
    keys[nk] = 0;
    if (!nk || argi >= argc) usage();
    archive = argv[argi++];
    for (i = 0; i < nk; i++) {
        char c = keys[i];
        if (c == 'r' || c == 'q' || c == 'd' || c == 't' || c == 'x' || c == 'p' || c == 'm') {
            if (op && op != c) fail("two different operation options specified", "", "");
            op = c;
        } else if (c == 's') armap = 2;
        else if (c == 'S') armap = 0;
        else if (c == 'c') create_msg = 0;
        else if (c == 'v') verbose = 1;
        else if (c == 'D' || c == 'U' || c == 'u' || c == 'o' || c == 'f' || c == 'P' || c == 'l') { }
        else if (c == 'V') { out_str(1, "GNU ar compatible: DeviOS ar\n"); aio_exit(0); }
        else {
            char k[2];
            k[0] = c;
            k[1] = 0;
            fail("unsupported option -- ", k, "");
        }
    }
    if (!op && armap != 2) fail("no operation specified", "", "");
    if (op == 'm') fail("m (move) is not supported", "", "");
    old = (u8 *)read_file(archive, &oldlen);
    if (old) read_archive(archive, old, oldlen);
    else if (op != 'r' && op != 'q') fail(archive, ": No such file or directory", "");
    else if (create_msg) { out_str(2, prog); out_str(2, ": creating "); out_str(2, archive); out_str(2, "\n"); }

    if (!op) {                                   /* s alone: ranlib */
        write_archive(archive, 1);
        return 0;
    }
    if (op == 'r' || op == 'q') {
        int nold = nmems;
        for (; argi < argc; argi++) {
            const char *path = argv[argi];
            const char *name = asld_basename(path);
            u64 len;
            u8 *d = (u8 *)read_file(path, &len);
            int at = -1, k;
            if (!d) fail(path, ": No such file or directory", "");
            if (op == 'r')
                for (k = 0; k < nold; k++) if (!xstrcmp(mems[k].name, name)) { at = k; break; }
            if (at >= 0) {
                mems[at].data = d;
                mems[at].size = len;
                mems[at].fields[0] = 0;
                if (verbose) { out_str(1, "r - "); out_str(1, path); out_str(1, "\n"); }
            } else {
                Mem *m = mem_add();
                m->name = xstrdup(name);
                m->data = d;
                m->size = len;
                if (verbose) { out_str(1, "a - "); out_str(1, path); out_str(1, "\n"); }
            }
        }
        write_archive(archive, armap);
        return 0;
    }
    if (op == 'd') {
        for (; argi < argc; argi++) {
            int at = find_mem(asld_basename(argv[argi]));
            if (at < 0) {
                if (verbose) { out_str(1, "No member named `"); out_str(1, argv[argi]); out_str(1, "'\n"); }
                continue;
            }
            if (verbose) { out_str(1, "d - "); out_str(1, argv[argi]); out_str(1, "\n"); }
            for (i = at; i + 1 < nmems; i++) mems[i] = mems[i + 1];
            nmems--;
            changed = 1;
        }
        if (changed || armap == 2) write_archive(archive, armap);
        return 0;
    }
    /* t, x, p: every member, or the ones named */
    {
        int named = argi < argc, status = 0, k;
        char *done = (char *)xalloc((u64)(argc + 1));
        for (i = 0; i < nmems; i++) {
            Mem *m = &mems[i];
            if (named) {
                for (k = argi; k < argc; k++) if (!done[k] && !xstrcmp(asld_basename(argv[k]), m->name)) break;
                if (k == argc) continue;
                done[k] = 1;
            }
            if (op == 't') {
                if (verbose) list_verbose(m);
                else { out_str(1, m->name); out_str(1, "\n"); }
            } else if (op == 'p') {
                if (verbose) { out_str(1, "\n<"); out_str(1, m->name); out_str(1, ">\n\n"); }
                aio_write(1, m->data, (long)m->size);
            } else {
                if (verbose) { out_str(1, "x - "); out_str(1, m->name); out_str(1, "\n"); }
                if (write_file(m->name, m->data, m->size) != 0) { out_str(2, prog); out_str(2, ": cannot write "); out_str(2, m->name); out_str(2, "\n"); status = 1; }
            }
        }
        for (k = argi; k < argc; k++)
            if (!done[k]) { out_str(2, "no entry "); out_str(2, argv[k]); out_str(2, " in archive\n"); status = 1; }
        if (armap == 2 && op != 'p') write_archive(archive, 1);
        return status;
    }
}
