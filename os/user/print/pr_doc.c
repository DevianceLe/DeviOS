/* pr_doc.c -- a file into what the printer takes (package print, docs/printing.md).
 *
 *   PDF            as it is when the printer takes application/pdf (pages it can't pick itself: `mutool merge` cuts them first)
 *   text           a PDF of DeviOS's own (Courier 10, pr_core.c), then as a PDF
 *   JPEG           as it is when the printer takes image/jpeg, else a PDF of DeviOS's own around it (fitted to the paper)
 *   PNG, GIF, BMP  as it is when the printer takes image/png (PNG), else the toolkit decodes it into a PDF of DeviOS's own
 *   test page      pr_core.c's PDF
 * A printer that takes no PDF gets PWG raster (image/pwg-raster, which every IPP Everywhere printer takes): MuPDF's mutool
 * (package mupdf-tools) draws each page at the printer's resolution into a picture, and dv-print writes it centred on the paper,
 * turned when the page lies the other way, made smaller when it does not fit, the back sides of two-sided printing turned the way
 * the printer asks (pwg-raster-document-sheet-back).  A printer that takes only PCLm gets mutool's own PCLm. */
#include "print.h"
#include "image.h"

#define NR_dup2   33
#define NR_fork   57
#define NR_execve 59
#define NR_wait4  61

/* ------------------------------------------------------------ files and programs */
int pr_tmpdir(char *out, size_t cap)
{
    const char *b = dv_getenv("XDG_RUNTIME_DIR");
    struct vfs_stat st;
    if (!b || !*b || vfs_stat(b, &st)) b = "/tmp";
    for (int i = 0; i < 20; i++) {
        ksnprintf(out, cap, "%s/dv-print-%d-%u", b, dv_getpid(), rng_u32() & 0xFFFFF);
        int r = vfs_mkdir(out, 0700);
        if (!r) return 0;
        if (r != -EEXIST) return r;
    }
    return -EEXIST;
}
void pr_rmtree(const char *dir)
{
    int err = 0;
    vfs_file *d = vfs_open(dir, O_RDONLY | O_DIRECTORY, 0, &err);
    if (d) {
        struct vfs_dirent e;
        char p[300];
        while (vfs_readdir(d, &e) > 0) {
            if (!strcmp(e.name, ".") || !strcmp(e.name, "..")) continue;
            ksnprintf(p, sizeof p, "%s/%s", dir, e.name);
            vfs_unlink(p);
        }
        vfs_close(d);
    }
    vfs_rmdir(dir);
}
/* runs av with stdout into outpath (0: nowhere), stderr into errpath; its exit status, or -errno */
static int run(char *const *av, const char *outpath, const char *errpath)
{
    long pid = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0);
    if (pid < 0) return (int)pid;
    if (!pid) {
        int nul = dv_open("/dev/null", 2, 0);
        int o = outpath ? dv_open(outpath, DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC, 0600) : nul;
        int e = errpath ? dv_open(errpath, DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC, 0600) : nul;
        if (nul >= 0) dv_syscall(NR_dup2, nul, 0, 0, 0, 0, 0);
        if (o >= 0) dv_syscall(NR_dup2, o, 1, 0, 0, 0, 0);
        if (e >= 0) dv_syscall(NR_dup2, e, 2, 0, 0, 0, 0);
        dv_syscall(NR_execve, (long)av[0], (long)av, (long)dv_environ, 0, 0, 0);
        dv_exit_group(127);
    }
    int st = 0, r;
    while ((r = (int)dv_syscall(NR_wait4, pid, (long)&st, 0, 0, 0, 0)) == -EINTR) { }
    if (r < 0) return r;
    return (st & 127) ? 128 + (st & 127) : (st >> 8 & 255);
}
/* mutool's last words (its stderr) as the reason */
static void mutool_said(const char *tmp, char *err, size_t ecap, const char *what)
{
    char p[300], *t = 0;
    size_t n = 0;
    ksnprintf(p, sizeof p, "%s/mutool.err", tmp);
    if (!vfs_read_all(p, (void **)&t, &n, 65536) && t && n) {
        while (n && (t[n - 1] == '\n' || t[n - 1] == '\r')) n--;
        t[n] = 0;
        char *l = strrchr(t, '\n');
        ksnprintf(err, ecap, "%s (mutool: %.120s)", what, l ? l + 1 : t);
    } else ksnprintf(err, ecap, "%s", what);
    kmfree(t);
}
static int write_file(const char *path, const void *d, size_t n)
{
    int fd = dv_open(path, DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC, 0600);
    if (fd < 0) return fd;
    size_t done = 0;
    while (done < n) {
        long w = dv_write(fd, (const char *)d + done, n - done);
        if (w <= 0) { dv_close(fd); return w < 0 ? (int)w : -EIO; }
        done += (size_t)w;
    }
    dv_close(fd);
    return 0;
}

/* ------------------------------------------------------------ pages */
static int mutool_pages(const char *mt, const char *src, const char *tmp)
{
    char out[300], er[300];
    ksnprintf(out, sizeof out, "%s/count.txt", tmp);
    ksnprintf(er, sizeof er, "%s/mutool.err", tmp);
    char *av[] = { (char *)mt, "show", (char *)src, "trailer/Root/Pages/Count", 0 };
    if (run(av, out, er)) return -1;
    char *t = 0;
    size_t n = 0;
    int k = -1;
    if (!vfs_read_all(out, (void **)&t, &n, 4096) && t) { t[n < 4095 ? n : 4095] = 0; k = (int)kstrtol(t, 0, 10); }
    kmfree(t);
    return k;
}
/* "1,3,5-7" (or "" all) of count pages into list: how many */
static int page_list(const char *sel, int count, int *list, int max)
{
    int n = 0;
    if (!sel || !*sel) { for (int i = 1; i <= count && n < max; i++) list[n++] = i; return n; }
    for (const char *p = sel; *p && n < max; ) {
        char *e;
        long lo = kstrtol(p, &e, 10), hi;
        if (e == p) return -1;
        p = e;
        hi = lo;
        if (*p == '-') { p++; hi = k_isdigit(*p) ? kstrtol(p, &e, 10) : count; if (k_isdigit(*p)) p = e; }
        if (lo < 1 || hi < lo) return -1;
        for (long i = lo; i <= hi && i <= count && n < max; i++) list[n++] = (int)i;
        while (*p == ',' || *p == ' ') p++;
    }
    return n;
}
int pr_pages_valid(const char *sel)
{
    int l[4];
    return !sel || !*sel || page_list(sel, 1 << 20, l, 4) > 0;
}

/* ------------------------------------------------------------ pictures in memory */
struct pic { int w, h, ch; uint8_t *px; };
static int read_pnm(const char *path, struct pic *p)
{
    uint8_t *d = 0;
    size_t n = 0;
    memset(p, 0, sizeof *p);
    int r = vfs_read_all(path, (void **)&d, &n, (size_t)1 << 30);
    if (r || !d) return r ? r : -EIO;
    if (n < 16 || d[0] != 'P' || (d[1] != '5' && d[1] != '6')) { kmfree(d); return -EINVAL; }
    p->ch = d[1] == '6' ? 3 : 1;
    size_t i = 2;
    int v[3], k = 0;
    while (k < 3 && i < n) {
        while (i < n && (d[i] == ' ' || d[i] == '\n' || d[i] == '\r' || d[i] == '\t')) i++;
        if (i < n && d[i] == '#') { while (i < n && d[i] != '\n') i++; continue; }
        int x = 0;
        while (i < n && k_isdigit(d[i])) x = x * 10 + (d[i++] - '0');
        v[k++] = x;
    }
    i++;
    p->w = v[0]; p->h = v[1];
    size_t need = (size_t)p->w * (size_t)p->h * (size_t)p->ch;
    if (k < 3 || v[2] != 255 || !p->w || !p->h || i + need > n) { kmfree(d); return -EINVAL; }
    memmove(d, d + i, need);
    p->px = d;
    return 0;
}
static int rotate_ccw(struct pic *p)
{
    uint8_t *o = kmalloc((size_t)p->w * (size_t)p->h * (size_t)p->ch);
    if (!o) return -ENOMEM;
    int W = p->h, H = p->w, c = p->ch;
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++)
            memcpy(o + ((size_t)y * W + x) * c, p->px + ((size_t)x * p->w + (p->w - 1 - y)) * c, (size_t)c);
    kmfree(p->px);
    p->px = o; p->w = W; p->h = H;
    return 0;
}
static int shrink(struct pic *p, int W, int H)
{
    int w2, h2;
    if ((long)p->w * H > (long)p->h * W) { w2 = W; h2 = (int)((long)p->h * W / p->w); }
    else { h2 = H; w2 = (int)((long)p->w * H / p->h); }
    if (w2 < 1) w2 = 1;
    if (h2 < 1) h2 = 1;
    int c = p->ch;
    uint8_t *o = kmalloc((size_t)w2 * (size_t)h2 * (size_t)c);
    if (!o) return -ENOMEM;
    for (int y = 0; y < h2; y++) {
        int y0 = (int)((long)y * p->h / h2), y1 = (int)((long)(y + 1) * p->h / h2);
        if (y1 <= y0) y1 = y0 + 1;
        for (int x = 0; x < w2; x++) {
            int x0 = (int)((long)x * p->w / w2), x1 = (int)((long)(x + 1) * p->w / w2);
            if (x1 <= x0) x1 = x0 + 1;
            for (int k = 0; k < c; k++) {
                unsigned long s = 0;
                for (int yy = y0; yy < y1; yy++)
                    for (int xx = x0; xx < x1; xx++) s += p->px[((size_t)yy * p->w + xx) * c + k];
                o[((size_t)y * w2 + x) * c + k] = (uint8_t)(s / (unsigned long)((y1 - y0) * (x1 - x0)));
            }
        }
    }
    kmfree(p->px);
    p->px = o; p->w = w2; p->h = h2;
    return 0;
}
static void mirror(struct pic *p, int cross, int feed)
{
    int c = p->ch;
    uint8_t t[4];
    if (cross)
        for (int y = 0; y < p->h; y++) {
            uint8_t *r = p->px + (size_t)y * p->w * c;
            for (int a = 0, b = p->w - 1; a < b; a++, b--) { memcpy(t, r + a * c, (size_t)c); memcpy(r + a * c, r + b * c, (size_t)c); memcpy(r + b * c, t, (size_t)c); }
        }
    if (feed)
        for (int a = 0, b = p->h - 1; a < b; a++, b--) {
            uint8_t *ra = p->px + (size_t)a * p->w * c, *rb = p->px + (size_t)b * p->w * c;
            for (int i = 0; i < p->w * c; i++) { uint8_t x = ra[i]; ra[i] = rb[i]; rb[i] = x; }
        }
}

/* ------------------------------------------------------------ PWG raster out */
struct wout { int fd, err; struct pb b; };
static void wput(struct wout *w, const void *d, size_t n)
{
    pb_put(&w->b, d, n);
    if (w->b.bad) { w->err = -ENOMEM; w->b.bad = 0; w->b.n = 0; }
    if (w->b.n >= 262144 || (!d && w->b.n)) {
        size_t done = 0;
        while (done < w->b.n && !w->err) {
            long r = dv_write(w->fd, w->b.d + done, w->b.n - done);
            if (r <= 0) w->err = r < 0 ? (int)r : -EIO;
            else done += (size_t)r;
        }
        w->b.n = 0;
    }
}
/* one page: the picture centred on W x H pixels of white, out channels (3 from a grey picture: each grey value thrice) */
static void pwg_put_page(struct wout *w, const struct pic *p, const struct pwg_page *pg)
{
    uint8_t h[PWG_HDR];
    pwg_header(h, pg);
    wput(w, h, PWG_HDR);
    int oc = pg->gray ? 1 : 3, W = pg->w, H = pg->h;
    int x0 = (W - p->w) / 2, y0 = (H - p->h) / 2;
    uint8_t *line = kmalloc((size_t)W * oc), *prev = kmalloc((size_t)W * oc), *enc = kmalloc((size_t)W * oc * 2 + 16);
    if (!line || !prev || !enc) { w->err = -ENOMEM; kmfree(line); kmfree(prev); kmfree(enc); return; }
    int rep = 0;
    for (int y = 0; y <= H; y++) {
        if (y < H) {
            memset(line, 0xFF, (size_t)W * oc);
            int sy = y - y0;
            if (sy >= 0 && sy < p->h) {
                const uint8_t *s = p->px + (size_t)sy * p->w * p->ch;
                uint8_t *d = line + (size_t)x0 * oc;
                if (p->ch == oc) memcpy(d, s, (size_t)p->w * oc);
                else if (oc == 3) for (int x = 0; x < p->w; x++) d[3 * x] = d[3 * x + 1] = d[3 * x + 2] = s[x];
                else for (int x = 0; x < p->w; x++) d[x] = (uint8_t)((s[3 * x] * 77 + s[3 * x + 1] * 150 + s[3 * x + 2] * 29) >> 8);
            }
            if (rep && rep < 256 && !memcmp(line, prev, (size_t)W * oc)) { rep++; continue; }
        }
        if (rep) {                                               /* the line before, rep times */
            uint8_t c = (uint8_t)(rep - 1);
            wput(w, &c, 1);
            wput(w, enc, (size_t)pwg_encode_line(prev, W, oc, enc));
        }
        if (y < H) { memcpy(prev, line, (size_t)W * oc); rep = 1; }
    }
    kmfree(line); kmfree(prev); kmfree(enc);
}
static int choose_dpi(const struct pr_caps *c)
{
    int best = 0;
    for (int i = 0; i < c->nres; i++) if (c->res[i] == 300) return 300;
    for (int i = 0; i < c->nres; i++) if (c->res[i] > 300 && (!best || c->res[i] < best)) best = c->res[i];
    for (int i = 0; !best && i < c->nres; i++) if (c->res[i] > best) best = c->res[i];
    return best ? best : 300;
}
static int has_word(const char *list, const char *w)
{
    size_t l = strlen(w);
    for (const char *p = list; (p = strstr(p, w)); p += l) if ((p == list || p[-1] == ' ') && (!p[l] || p[l] == ' ')) return 1;
    return 0;
}
/* src (a PDF) as PWG raster into out */
static int raster(const char *mt, const char *src, const struct pr_caps *c, const struct pr_opts *o, const char *media, int repeat,
                  const char *tmp, const char *out, int *pages, pr_progress cb, void *arg, char *err, size_t ecap)
{
    int count = mutool_pages(mt, src, tmp);
    if (count <= 0) { mutool_said(tmp, err, ecap, "MuPDF could not read the document"); return -EINVAL; }
    int *list = kmalloc(sizeof(int) * 10000);
    if (!list) return -ENOMEM;
    int n = page_list(o->pages, count, list, 10000);
    if (n <= 0) { kmfree(list); ksnprintf(err, ecap, "those pages are not in the document (it has %d)", count); return -EINVAL; }
    int dpi = choose_dpi(c), w100, h100;
    if (pr_media_size(media, &w100, &h100)) { w100 = 21000; h100 = 29700; }
    struct pwg_page pg;
    memset(&pg, 0, sizeof pg);
    pg.dpi = dpi;
    pg.w = (int)((long)w100 * dpi / 2540); pg.h = (int)((long)h100 * dpi / 2540);
    pg.wpt = (int)((long)w100 * 72 / 2540); pg.hpt = (int)((long)h100 * 72 / 2540);
    strlcpy(pg.media, media, sizeof pg.media);
    int want_gray = o->mono || !c->color;
    int can_gray = !c->pwg_types[0] || has_word(c->pwg_types, "sgray_8");
    int can_rgb = !c->pwg_types[0] || has_word(c->pwg_types, "srgb_8");
    pg.gray = want_gray ? can_gray : !can_rgb;
    pg.duplex = c->duplex && o->sides >= 2;
    pg.tumble = o->sides == 3;
    pg.total = n * repeat;
    struct wout w = { 0 };
    w.fd = dv_open(out, DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC, 0600);
    if (w.fd < 0) { kmfree(list); ksnprintf(err, ecap, "no room for the pages (%s)", kstrerror(w.fd)); return w.fd; }
    wput(&w, "RaS2", 4);
    char pnm[300], er[300], res[16], pno[16];
    ksnprintf(pnm, sizeof pnm, "%s/page.pnm", tmp);
    ksnprintf(er, sizeof er, "%s/mutool.err", tmp);
    ksnprintf(res, sizeof res, "%d", dpi);
    int r = 0, done = 0;
    for (int copy = 0; copy < repeat && !r; copy++)
        for (int i = 0; i < n && !r; i++, done++) {
            if (cb) cb(arg, done * 1000 / (n * repeat), "Preparing the pages");
            ksnprintf(pno, sizeof pno, "%d", list[i]);
            char *av[] = { (char *)mt, "draw", "-q", "-r", res, "-c", want_gray ? "gray" : "rgb", "-F", "pnm", "-o", pnm, (char *)src, pno, 0 };
            if (run(av, 0, er)) { mutool_said(tmp, err, ecap, "MuPDF could not draw a page"); r = -EIO; break; }
            struct pic p;
            r = read_pnm(pnm, &p);
            vfs_unlink(pnm);
            if (r) { ksnprintf(err, ecap, "MuPDF's page could not be read"); break; }
            if ((p.w > p.h) != (pg.w > pg.h) && p.w != p.h) r = rotate_ccw(&p);
            if (!r && (p.w > pg.w || p.h > pg.h)) r = shrink(&p, pg.w, pg.h);
            pg.cross = pg.feed = 1;
            if (!r && pg.duplex && (done & 1)) {                /* a back side */
                const char *sb = c->sheet_back;
                int cross = 0, feed = 0;
                if (!strcmp(sb, "flipped")) { if (pg.tumble) cross = 1; else feed = 1; }
                else if (!strcmp(sb, "manual-tumble")) { if (pg.tumble) cross = feed = 1; }
                else if (!strcmp(sb, "rotated")) { if (!pg.tumble) cross = feed = 1; }
                mirror(&p, cross, feed);
                pg.cross = cross ? -1 : 1;
                pg.feed = feed ? -1 : 1;
            }
            if (r) { ksnprintf(err, ecap, "out of memory for a page"); kmfree(p.px); break; }
            pwg_put_page(&w, &p, &pg);
            kmfree(p.px);
            if (w.err) { r = w.err; ksnprintf(err, ecap, "the pages could not be written (%s)", kstrerror(r)); }
        }
    wput(&w, 0, 0);
    if (!r && w.err) { r = w.err; ksnprintf(err, ecap, "the pages could not be written (%s)", kstrerror(r)); }
    dv_close(w.fd);
    pb_free(&w.b);
    kmfree(list);
    *pages = done;
    return r;
}

/* ------------------------------------------------------------ the whole step */
int pr_prepare(const char *file, const struct pr_testinfo *test, const struct pr_caps *c, const struct pr_opts *o,
               const char *tmp, char *out, size_t ocap, const char **mime, int *pages, pr_progress cb, void *arg, char *err, size_t ecap)
{
    char src[300];
    int kind;
    *pages = 0;
    const char *media = o->media[0] ? o->media : c->media_default[0] ? c->media_default : "iso_a4_210x297mm";
    int w100, h100;
    if (pr_media_size(media, &w100, &h100)) { w100 = 21000; h100 = 29700; }
    int wpt = (int)((long)w100 * 72 / 2540), hpt = (int)((long)h100 * 72 / 2540);
    const char *mt = pr_mutool();
    struct pb b = { 0 };
    if (test) {
        if (pdf_testpage(&b, test, wpt, hpt) <= 0) { pb_free(&b); ksnprintf(err, ecap, "out of memory"); return -ENOMEM; }
        ksnprintf(src, sizeof src, "%s/test.pdf", tmp);
        int r = write_file(src, b.d, b.n);
        pb_free(&b);
        if (r) { ksnprintf(err, ecap, "no room for the test page (%s)", kstrerror(r)); return r; }
        kind = DOC_PDF;
    } else {
        uint8_t head[4096];
        int fd = dv_open(file, DV_O_CLOEXEC, 0);
        if (fd < 0) { ksnprintf(err, ecap, "the file can't be read (%s)", kstrerror(fd)); return fd; }
        long hn = dv_read(fd, head, sizeof head);
        dv_close(fd);
        kind = doc_kind(head, hn > 0 ? (size_t)hn : 0);
        strlcpy(src, file, sizeof src);
        /* what the printer takes as it is */
        if ((kind == DOC_JPEG && c->jpeg && !o->pages[0]) || (kind == DOC_PNG && c->png && !o->pages[0]) || (kind == DOC_PWG && c->pwg)) {
            strlcpy(out, file, ocap);
            *mime = doc_mime(kind);
            return 0;
        }
        if (kind == DOC_UNKNOWN) { ksnprintf(err, ecap, "dv-print prints PDF, text, JPEG, PNG, GIF and BMP files; this is none of them"); return -EINVAL; }
        if (kind == DOC_PWG) { ksnprintf(err, ecap, "this printer does not take PWG raster"); return -EINVAL; }
        if (kind != DOC_PDF) {
            int r = 0;
            if (cb) cb(arg, 0, "Making a PDF");
            if (kind == DOC_TEXT || kind == DOC_JPEG) {
                char *t = 0;
                size_t n = 0;
                r = vfs_read_all(file, (void **)&t, &n, (size_t)256 << 20);
                if (!r) r = (kind == DOC_TEXT ? pdf_text(&b, t ? t : "", n, wpt, hpt) : pdf_jpeg(&b, (const uint8_t *)t, n, wpt, hpt)) > 0 ? 0 : -EINVAL;
                kmfree(t);
            }
            if (kind == DOC_PNG || kind == DOC_IMAGE || (kind == DOC_JPEG && r)) {
                struct image im;
                pb_free(&b);
                r = image_load(file, &im);
                if (!r) {
                    uint8_t *rgb = kmalloc((size_t)im.w * (size_t)im.h * 3);
                    if (!rgb) r = -ENOMEM;
                    for (int y = 0; rgb && y < im.h; y++)
                        for (int x = 0; x < im.w; x++) {
                            uint32_t v = im.px[(size_t)y * im.stride + x], a = v >> 24;
                            uint8_t *d = rgb + ((size_t)y * im.w + x) * 3;      /* over white */
                            d[0] = (uint8_t)(((v >> 16 & 255) * a + 255 * (255 - a)) / 255);
                            d[1] = (uint8_t)(((v >> 8 & 255) * a + 255 * (255 - a)) / 255);
                            d[2] = (uint8_t)(((v & 255) * a + 255 * (255 - a)) / 255);
                        }
                    if (rgb && pdf_rgb(&b, rgb, im.w, im.h, wpt, hpt) <= 0) r = -ENOMEM;
                    kmfree(rgb);
                    image_free(&im);
                }
            }
            if (r) { pb_free(&b); ksnprintf(err, ecap, "the file could not be made into a page (%s)", kstrerror(r)); return r; }
            ksnprintf(src, sizeof src, "%s/doc.pdf", tmp);
            r = write_file(src, b.d, b.n);
            pb_free(&b);
            if (r) { ksnprintf(err, ecap, "no room for the page (%s)", kstrerror(r)); return r; }
        }
    }
    /* a PDF now */
    if (c->pdf) {
        if (o->pages[0] && !c->page_ranges) {
            if (!mt) { ksnprintf(err, ecap, "this printer can't pick pages itself; the package mupdf-tools can (pkg install mupdf-tools)"); return -ENOENT; }
            int cnt = mutool_pages(mt, src, tmp);
            int *list = kmalloc(sizeof(int) * 10000);
            int n = list && cnt > 0 ? page_list(o->pages, cnt, list, 10000) : -1;
            kmfree(list);
            if (n <= 0) { ksnprintf(err, ecap, "those pages are not in the document"); return -EINVAL; }
            char cut[300], er[300];
            ksnprintf(cut, sizeof cut, "%s/pages.pdf", tmp);
            ksnprintf(er, sizeof er, "%s/mutool.err", tmp);
            char *av[] = { (char *)mt, "merge", "-o", cut, src, (char *)o->pages, 0 };
            if (run(av, 0, er)) { mutool_said(tmp, err, ecap, "MuPDF could not pick the pages"); return -EIO; }
            strlcpy(src, cut, sizeof src);
            *pages = -1;                                         /* cut already: no page-ranges to the printer */
        }
        strlcpy(out, src, ocap);
        *mime = "application/pdf";
        return 0;
    }
    if (!c->pwg && !c->pclm) {
        if (c->urf) ksnprintf(err, ecap, "this printer only takes Apple's raster (image/urf), which dv-print does not make yet");
        else ksnprintf(err, ecap, "this printer takes none of the formats dv-print makes (it takes %.200s)", c->formats[0] ? c->formats : "nothing it names");
        return -EINVAL;
    }
    if (!mt) { ksnprintf(err, ecap, "this printer takes pictures of the pages, not PDF: the package mupdf-tools draws them (pkg install mupdf-tools)"); return -ENOENT; }
    if (!c->pwg) {                                              /* PCLm only */
        char er[300], res[16];
        ksnprintf(out, ocap, "%s/doc.pclm", tmp);
        ksnprintf(er, sizeof er, "%s/mutool.err", tmp);
        ksnprintf(res, sizeof res, "%d", choose_dpi(c));
        char *av[] = { (char *)mt, "draw", "-q", "-r", res, "-c", o->mono || !c->color ? "gray" : "rgb", "-F", "pclm", "-o", out, src,
                       o->pages[0] ? (char *)o->pages : 0, 0 };
        if (cb) cb(arg, 0, "Preparing the pages");
        if (run(av, 0, er)) { mutool_said(tmp, err, ecap, "MuPDF could not draw the pages"); return -EIO; }
        *mime = "application/PCLm";
        *pages = -1;
        return 0;
    }
    int repeat = o->copies > c->copies_max ? o->copies : 1;    /* a printer that can't make copies gets the pages again */
    if (repeat > 99) repeat = 99;
    ksnprintf(out, ocap, "%s/doc.pwg", tmp);
    *mime = "image/pwg-raster";
    return raster(mt, src, c, o, media, repeat, tmp, out, pages, cb, arg, err, ecap);
}
