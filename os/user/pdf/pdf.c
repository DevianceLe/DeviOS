/* pdf.c -- the PDF Viewer (dv-pdf, package app-pdf; docs/pdf.md): shows a PDF's pages, scrolls, pages up and down, zooms
 * (fit width, fit page, steps of 25% to 400%), goes to a page, finds text (the matches are marked on the pages) and prints
 * through dv-print when it is installed (package print: `dv-print --dialog FILE`, detached; the button is there only then).
 *
 * MuPDF draws the pages: Alpine's mutool (package mupdf-tools) runs our reader /usr/share/dv-pdf/pdfworker.js as a Linux
 * program (`mutool run`), one line a request on its stdin, a line an answer on its stdout (the protocol is at the top of
 * pdfworker.js).  Two of them: one draws pages (one at a time, the visible ones first, then the next and the one before),
 * one finds text (started for each search, so drawing goes on meanwhile).  A drawn page comes back as a PNM file in a
 * private folder ($XDG_RUNTIME_DIR or /tmp, dv-pdf.<pid>, mode 700), read at once and deleted; the window keeps up to
 * CACHE_MAX pages decoded.  Nothing waits on the reader in the window: its answers come through ui_watch_fd.
 *
 * The owner's rules: no file name, no password and none of the document's text reaches the log (it goes to the PC): the
 * window's title is "PDF Viewer" only, the file's name is painted in the status bar (a canvas, never logged), the file
 * dialog is UI_FD_PRIVATE, the readers' stderr goes to /dev/null and the path and the password go to them through the
 * pipe, not their command line.  The password is kept in memory while the file is open (a reader that stops is started
 * again with it) and wiped after; the saved state (to come back after a restart) is the path, the page and the zoom.
 *   dv-pdf [FILE]      DV_PDF_MUTOOL=, DV_PDF_WORKER=: another mutool and reader script (tests)
 * Markers: "pdf: open pages=N", "pdf: locked", "pdf: unlocked", "pdf: password wrong", "pdf: error KIND",
 * "pdf: page N drawn WxH in T ms", "pdf: page N failed", "pdf: find matches=N pages=M in T ms", "pdf: zoom P%",
 * "pdf: at page N", "pdf: restored at page N", "pdf: print", "pdf: reader stopped", "pdf: reader started again". */
#include "ui_priv.h"
#include "input.h"
#include "dvsys.h"

#define NR_rt_sigaction 13
#define NR_dup2   33
#define NR_fork   57
#define NR_execve 59
#define NR_wait4  61
#define NR_rmdir  84
#define NR_setsid 112
#define SIG_PIPE  13
#define SIG_KILL  9

#define MUTOOL   "/usr/bin/mutool"
#define WORKER   "/usr/share/dv-pdf/pdfworker.js"
#define DV_PRINT "/usr/bin/dv-print"

enum { C_OPEN = 1, C_PREV, C_NEXT, C_PAGE, C_ZOUT, C_ZOOM, C_ZIN, C_FIND, C_FPREV, C_FNEXT, C_PRINT, C_DLG_OPEN, C_PW, C_PWOK };
enum { T_SYNC = 1, T_START };
enum { WIN_W = 1000, WIN_H = 760, MIN_W = 820, MIN_H = 420, M = 8, ROW = 32, GAP = 6, STAT_H = 26,
       OPEN_W = 76, IB_W = 34, PAGE_W = 56, OF_W = 66, ZOOM_W = 118, PRINT_W = 76, FIND_MIN = 100, FIND_L = 40 };
enum { PAD = 16, PGAP = 14 };                   /* around and between the pages in the view (logical pixels) */
enum { S_NONE, S_OPENING, S_PASSWORD, S_READY, S_ERROR };
enum { E_NONE, E_UNREADABLE, E_BROKEN, E_EMPTY, E_NOMUPDF, E_STOPPED, E_NOMEM };
#define MAXPAGES  200000
#define CACHE_MAX 24
#define CACHE_PX  (40u << 20)                   /* decoded pixels kept at most (4 bytes each) */
#define PAGE_PX   (12u << 20)                   /* a page is drawn at most this big; further zoomed it is enlarged */
#define HIT_MAX   8192

/* the zoom list: two fits, then steps in percent (100% = 96 pixels an inch) */
static const char *const zoom_items[] = { "Fit width", "Fit page", "25%", "50%", "75%", "100%", "125%", "150%", "175%",
                                          "200%", "300%", "400%" };
static const int zoom_steps[] = { 25, 50, 75, 100, 125, 150, 175, 200, 300, 400 };
#define NSTEPS ((int)(sizeof zoom_steps / sizeof zoom_steps[0]))
#define Z_WIDTH 0
#define Z_PAGE  1

struct worker { int pid, wfd, rfd, len, dead; char buf[16384]; };
static struct worker rw = { 0, -1, -1, 0, 0, { 0 } }, fw = { 0, -1, -1, 0, 0, { 0 } };   /* draws pages; finds text */
static const char *mutool = MUTOOL, *worker_js = WORKER, *dv_print = DV_PRINT;
static int debug;                               /* DV_PDF_DEBUG=1: each answer's first word is logged (tests) */

static ui_window *win;
static ui_widget *view, *stat, *find_l, *open_b, *prev_b, *next_b, *page_tf, *of_l, *zout_b, *zoom_dd, *zin_b, *find_tf,
                 *fprev_b, *fnext_b, *print_b, *pw_l, *pw_tf, *pw_b, *pw_err;
static char path[VFS_PATH_MAX], pw_mem[256];
static int state = S_NONE, err = E_NONE, restarts, reopening, have_print;
static int npages, *pw100, *ph100, *ytop;       /* sizes in hundredths of a point; tops of the pages in the view */
static int zoom_sel = Z_WIDTH, scale = 1333;    /* the zoom list's entry; logical pixels a point, times 1000 */
static int ext_w, ext_h, want_page = -1, want_zoom = -1, shown_page = -1;
static uint64_t stamp;

struct cpage { int page, k, failed; uint64_t used; struct image img; };
static struct cpage cache[CACHE_MAX];
static int busy_page = -1, busy_k, busy_seq, seq;
static uint64_t busy_t0;
static char tmpdir[160], tmpfile[200];

struct hit { int page, n, x0, y0, x1, y1; };     /* one rectangle of match n */
static struct hit *hits;
static int nhits, nmatch, hit_pages, find_seq, finding, find_scanned, cur_match = -1;
static char find_text[200];
static uint64_t find_t0;

/* ------------------------------------------------------------------ helpers */
static int imin(int a, int b) { return a < b ? a : b; }
static int imax(int a, int b) { return a > b ? a : b; }
static int page_w(int i) { return (int)((int64_t)pw100[i] * scale / 100000); }
static int page_h(int i) { return (int)((int64_t)ph100[i] * scale / 100000); }
static int pct_of(int sc) { return (sc * 3 + 20) / 40; }      /* scale (1333 = 100%) to percent */
static void inval_view(void) { if (view) ui_canvas_invalidate(view, 0, 0, -1, -1); }
static void inval_stat(void) { if (stat) ui_canvas_invalidate(stat, 0, 0, -1, -1); }
static void pump(void);
static void layout(int keep);
static void open_file(const char *p);
static void show_match(void);
static int cur_page(void);
static void sync_page_field(void);
static struct cpage *cache_slot(int px_needed);
static void open_dialog(void);
static int pw_wrong;

static int isqrt64(uint64_t v)
{
    uint64_t r = 0, b = (uint64_t)1 << 62;
    while (b > v) b >>= 2;
    while (b) {
        if (v >= r + b) { v -= r + b; r = (r >> 1) + b; } else r >>= 1;
        b >>= 2;
    }
    return (int)r;
}

/* the pixels a point (times 1000) page i is drawn at: the zoom on the screen's own pixels, at most PAGE_PX */
static int want_k(int i)
{
    int64_t k = (int64_t)scale * ui_scale() / 100;
    if (k < 50) k = 50;
    uint64_t px = (uint64_t)((int64_t)pw100[i] * k / 100000) * (uint64_t)((int64_t)ph100[i] * k / 100000);
    if (px > PAGE_PX) k = k * isqrt64((uint64_t)PAGE_PX * 10000 / px) / 100;
    return (int)(k < 20 ? 20 : k);
}

/* ------------------------------------------------------------------ the readers (mutool run pdfworker.js) */
static void sig_pipe_ignore(int ign)
{
    uint64_t act[4] = { (uint64_t)ign, 0, 0, 0 };      /* handler (1 = SIG_IGN, 0 = SIG_DFL), flags, restorer, mask */
    dv_syscall(NR_rt_sigaction, SIG_PIPE, (long)act, 0, 8, 0, 0);
}

static void w_line(struct worker *k, char *l);
static void w_readable(int fd, int revents, void *arg);

static void w_stop(struct worker *k)
{
    if (k->rfd >= 0) { ui_unwatch_fd(k->rfd); dv_close(k->rfd); }
    if (k->wfd >= 0) dv_close(k->wfd);
    if (k->pid > 0) {
        int st;
        dv_kill(k->pid, SIG_KILL);
        dv_syscall(NR_wait4, k->pid, (long)&st, 0, 0, 0, 0);
    }
    k->pid = 0;
    k->rfd = k->wfd = -1;
    k->len = 0;
}

static int w_start(struct worker *k)
{
    int in[2], out[2];
    w_stop(k);
    k->dead = 0;
    if (dv_pipe2(in, DV_O_CLOEXEC) < 0) return -1;
    if (dv_pipe2(out, DV_O_CLOEXEC) < 0) { dv_close(in[0]); dv_close(in[1]); return -1; }
    char *argv[4] = { (char *)mutool, "run", (char *)worker_js, 0 };
    long pid = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0);
    if (pid == 0) {
        int nul = dv_open("/dev/null", 2, 0);
        dv_syscall(NR_dup2, in[0], 0, 0, 0, 0, 0);
        dv_syscall(NR_dup2, out[1], 1, 0, 0, 0, 0);
        if (nul >= 0) dv_syscall(NR_dup2, nul, 2, 0, 0, 0, 0);     /* MuPDF's warnings name things: never to our log */
        sig_pipe_ignore(0);
        dv_syscall(NR_execve, (long)mutool, (long)argv, (long)dv_environ, 0, 0, 0);
        dv_exit_group(127);
    }
    dv_close(in[0]);
    dv_close(out[1]);
    if (pid < 0) { dv_close(in[1]); dv_close(out[0]); return -1; }
    k->pid = (int)pid;
    k->wfd = in[1];
    k->rfd = out[0];
    dv_fcntl(k->rfd, DV_F_SETFL, DV_O_NONBLOCK);
    int wr = ui_watch_fd(k->rfd, 1, w_readable, k);
    if (debug) ui_mk("pdf: reader %s started pid %d watch %d", k == &rw ? "pages" : "find", k->pid, wr);
    return 0;
}

/* one request line; fields are separated by tabs, so none may hold a tab or a line end */
static void w_send(struct worker *k, const char *a, const char *b, const char *c, const char *d, const char *e)
{
    const char *f[5] = { a, b, c, d, e };
    char l[VFS_PATH_MAX + 320];
    size_t n = 0;
    for (int i = 0; i < 5 && f[i]; i++) {
        if (i && n < sizeof l - 2) l[n++] = '\t';
        for (const char *s = f[i]; *s && n < sizeof l - 2; s++) l[n++] = *s == '\t' || *s == '\n' || *s == '\r' ? ' ' : *s;
    }
    l[n++] = '\n';
    if (k->wfd >= 0) dv_write(k->wfd, l, n);
    if (a && !strcmp(a, "auth")) memset(l, 0, sizeof l);        /* the password leaves no copy on the stack */
}

static void w_died(struct worker *k)
{
    w_stop(k);
    k->dead = 1;
    if (k == &fw) {
        if (finding) { finding = 0; inval_stat(); }
        return;
    }
    ui_mk("pdf: reader stopped");
    if (busy_page >= 0) {                       /* that page stopped it: it is not asked for again */
        struct cpage *c = cache_slot(0);
        c->page = busy_page; c->k = busy_k; c->failed = 1; c->used = ++stamp;
        busy_page = -1;
    }
    if (state == S_READY && restarts < 3 && !w_start(&rw)) {
        restarts++;
        reopening = 1;
        ui_mk("pdf: reader started again");
        w_send(&rw, "open", path, 0, 0, 0);
        return;
    }
    if (state != S_ERROR) { state = S_ERROR; err = E_STOPPED; }
    inval_view();
    inval_stat();
}

static void w_readable(int fd, int revents, void *arg)
{
    struct worker *k = arg;
    (void)fd; (void)revents;
    for (;;) {
        if (k->rfd < 0) return;
        long r = dv_read(k->rfd, k->buf + k->len, sizeof k->buf - 1 - (size_t)k->len);
        if (debug > 1) ui_mk("pdf: read %ld", r);
        if (r == -11) break;                    /* EAGAIN: all read */
        if (r <= 0) { w_died(k); return; }
        k->len += (int)r;
        char *s = k->buf, *e;
        while ((e = memchr(s, '\n', (size_t)(k->buf + k->len - s))) != 0) {
            *e = 0;
            w_line(k, s);
            if (k->rfd < 0) return;             /* the line stopped this reader (a new search) */
            s = e + 1;
        }
        k->len = (int)(k->buf + k->len - s);
        memmove(k->buf, s, (size_t)k->len);
        if (k->len >= (int)sizeof k->buf - 1) k->len = 0;     /* a line longer than the buffer: dropped */
    }
}

/* the fields of a line, split at tabs in place */
static int fields(char *l, char **f, int max)
{
    int n = 0;
    while (n < max) {
        f[n++] = l;
        char *t = strchr(l, '\t');
        if (!t) break;
        *t = 0;
        l = t + 1;
    }
    return n;
}

static int num(const char *s) { return (int)kstrtoll(s, 0, 10); }

/* ------------------------------------------------------------------ the page cache */
static void cache_drop(struct cpage *c) { image_free(&c->img); memset(c, 0, sizeof *c); }

static void cache_clear(void) { for (int i = 0; i < CACHE_MAX; i++) cache_drop(&cache[i]); }

static int visible_range(int *a, int *b)
{
    int sx, sy, vw, vh;
    *a = 0; *b = -1;
    if (state != S_READY || !npages || !view) return 0;
    ui_canvas_scroll(view, &sx, &sy);
    ui_canvas_size(view, &vw, &vh);
    int lo = 0, hi = npages - 1;
    while (lo < hi) { int m = (lo + hi + 1) / 2; if (ytop[m] <= sy) lo = m; else hi = m - 1; }
    *a = lo;
    int i = lo;
    while (i + 1 < npages && ytop[i + 1] < sy + vh) i++;
    *b = i;
    return 1;
}

/* the best picture of page i: one at k, else the newest of another size; 0 when there is none */
static struct cpage *cache_get(int i, int k, int exact)
{
    struct cpage *best = 0;
    for (int c = 0; c < CACHE_MAX; c++) {
        if (cache[c].page != i || (!cache[c].img.px && !cache[c].failed)) continue;
        if (cache[c].k == k) return &cache[c];
        if (!exact && cache[c].img.px && (!best || cache[c].used > best->used)) best = &cache[c];
    }
    return best;
}

static struct cpage *cache_slot(int px_needed)
{
    int a, b;
    visible_range(&a, &b);
    for (;;) {
        uint64_t total = 0;
        int empty = -1, lru = -1;
        for (int c = 0; c < CACHE_MAX; c++) {
            if (!cache[c].img.px && !cache[c].failed) { if (empty < 0) empty = c; continue; }
            total += (uint64_t)cache[c].img.w * (uint64_t)cache[c].img.h;
            int vis = cache[c].page >= a && cache[c].page <= b;
            if (!vis && (lru < 0 || cache[c].used < cache[lru].used)) lru = c;
        }
        if (empty >= 0 && total + (uint64_t)px_needed <= CACHE_PX) return &cache[empty];
        if (lru < 0) {                          /* all visible: the oldest goes anyway */
            for (int c = 0; c < CACHE_MAX; c++) if (lru < 0 || cache[c].used < cache[lru].used) lru = c;
        }
        cache_drop(&cache[lru]);
        if (empty < 0) return &cache[lru];
    }
}

/* a PNM file (P6 RGB or P5 grey, 8 bits) as an opaque picture */
static int pnm_load(const char *p, struct image *img)
{
    void *d = 0;
    size_t n = 0;
    int e = vfs_read_all(p, &d, &n, (size_t)PAGE_PX * 3 + 4096);
    if (e) return e;
    const unsigned char *s = d, *end = s + n;
    int f[3], k = 0, grey;
    if (n < 3 || s[0] != 'P' || (s[1] != '6' && s[1] != '5')) { kmfree(d); return -EINVAL; }
    grey = s[1] == '5';
    s += 2;
    while (k < 3 && s < end) {
        while (s < end && (*s == ' ' || *s == '\n' || *s == '\r' || *s == '\t' || *s == '#'))
            if (*s == '#') { while (s < end && *s != '\n') s++; } else s++;
        int v = 0, dig = 0;
        while (s < end && *s >= '0' && *s <= '9' && v < 1000000) { v = v * 10 + (*s - '0'); s++; dig++; }
        if (!dig) break;
        f[k++] = v;
    }
    if (k < 3 || s >= end || f[2] != 255 || f[0] < 1 || f[1] < 1 || (uint64_t)f[0] * (uint64_t)f[1] > PAGE_PX * 2ull) {
        kmfree(d);
        return -EINVAL;
    }
    s++;
    size_t need = (size_t)f[0] * (size_t)f[1] * (grey ? 1 : 3);
    if ((size_t)(end - s) < need) { kmfree(d); return -EINVAL; }
    img->px = kmalloc((size_t)f[0] * (size_t)f[1] * 4);
    if (!img->px) { kmfree(d); return -ENOMEM; }
    img->w = img->stride = f[0];
    img->h = f[1];
    img->has_alpha = 0;
    size_t np = (size_t)f[0] * (size_t)f[1];
    if (grey) for (size_t i = 0; i < np; i++) img->px[i] = 0xFF000000u | (uint32_t)s[i] * 0x010101u;
    else for (size_t i = 0; i < np; i++, s += 3) img->px[i] = 0xFF000000u | (uint32_t)s[0] << 16 | (uint32_t)s[1] << 8 | s[2];
    kmfree(d);
    return 0;
}

static void page_rect(int i, int *x, int *y, int *w, int *h)
{
    int vw, vh;
    ui_canvas_size(view, &vw, &vh);
    *w = page_w(i);
    *h = page_h(i);
    *x = (imax(vw, ext_w) - *w) / 2;
    *y = ytop[i];
}

static void inval_page(int i)
{
    int x, y, w, h;
    if (i < 0 || i >= npages) return;
    page_rect(i, &x, &y, &w, &h);
    ui_canvas_invalidate(view, x - 4, y - 4, w + 10, h + 10);
}

static void start_render(int i, int k)
{
    char a[16], b[16], c[16];
    busy_page = i;
    busy_k = k;
    busy_seq = ++seq;
    busy_t0 = clock_ms();
    ksnprintf(a, sizeof a, "%d", busy_seq);
    ksnprintf(b, sizeof b, "%d", i);
    ksnprintf(c, sizeof c, "%d", k);
    w_send(&rw, "render", a, b, c, tmpfile);                      /* render SEQ I K OUT */
}

/* the next page to draw: the visible ones from the middle out, then the page after and the page before */
static void pump(void)
{
    int a, b;
    if (state != S_READY || rw.pid <= 0 || busy_page >= 0 || reopening || !visible_range(&a, &b)) return;
    int mid = (a + b) / 2, order[64], n = 0;
    for (int d = 0; n < 60 && (mid - d >= a || mid + d <= b); d++) {
        if (mid + d <= b) order[n++] = mid + d;
        if (d && mid - d >= a) order[n++] = mid - d;
    }
    if (b + 1 < npages) order[n++] = b + 1;
    if (a > 0) order[n++] = a - 1;
    for (int j = 0; j < n; j++) {
        int i = order[j], k = want_k(i);
        struct cpage *c = cache_get(i, k, 1);
        if (c) { c->used = ++stamp; continue; }
        start_render(i, k);
        return;
    }
}

/* ------------------------------------------------------------------ answers */
/* what can be used depends on whether a file is shown */
static void controls(void)
{
    int on = state == S_READY;
    if (!view) return;
    ui_widget_enable(prev_b, on && cur_page() > 0);
    ui_widget_enable(next_b, on && cur_page() < npages - 1);
    ui_widget_enable(page_tf, on);
    ui_widget_enable(zout_b, on);
    ui_widget_enable(zoom_dd, on);
    ui_widget_enable(zin_b, on);
    ui_widget_enable(find_tf, on);
    ui_widget_enable(fprev_b, on);
    ui_widget_enable(fnext_b, on);
    if (print_b) ui_widget_enable(print_b, on);
}

static void set_error(int e)
{
    state = S_ERROR;
    err = e;
    static const char *const names[] = { "", "unreadable", "broken", "empty", "no-mupdf", "stopped", "no-memory" };
    ui_mk("pdf: error %s", names[e]);
    controls();
    if (pw_l) { ui_widget_show(pw_l, 0); ui_widget_show(pw_tf, 0); ui_widget_show(pw_b, 0); ui_widget_show(pw_err, 0); }
    if (view) ui_widget_show(view, 1);
    inval_view();
    inval_stat();
}

static void pw_panel(int on, int wrong)
{
    pw_wrong = wrong;
    int cw, ch;
    ui_window_size(win, &cw, &ch);
    int top = M + ROW + GAP, x = (cw - 420) / 2, y = top + (ch - top - STAT_H) / 2 - 80;
    ui_widget_move(pw_l, x, y, 420, 48);
    ui_widget_move(pw_tf, x, y + 56, 300, ROW);
    ui_widget_move(pw_b, x + 310, y + 56, 110, ROW);
    ui_widget_move(pw_err, x, y + 56 + ROW + 8, 420, 24);
    ui_widget_show(view, !on);
    ui_widget_show(pw_l, on);
    ui_widget_show(pw_tf, on);
    ui_widget_show(pw_b, on);
    ui_widget_show(pw_err, on && wrong);
    if (on) ui_widget_focus(pw_tf);
}

static void sized(void)
{
    for (int i = 1; i < npages; i++) if (pw100[i] <= 0 || ph100[i] <= 0) { pw100[i] = pw100[i - 1]; ph100[i] = ph100[i - 1]; }
}

static void ready(void)
{
    sized();
    int again = reopening;
    reopening = 0;
    state = S_READY;
    if (pw_l) pw_panel(0, 0);
    controls();
    if (!again) {
        ui_mk("pdf: open pages=%d", npages);
        if (want_zoom >= 0 && want_zoom < (int)KARRAY_SIZE(zoom_items)) { zoom_sel = want_zoom; ui_widget_set_value(zoom_dd, zoom_sel); }
        ui_canvas_scroll_to(view, 0, 0);
        layout(0);
        if (want_page > 0 && want_page < npages) {
            ui_canvas_scroll_to(view, 0, ytop[want_page] - PAD / 2);
            ui_mk("pdf: restored at page %d", want_page + 1);
        }
        want_page = want_zoom = -1;
        char b[24];
        ksnprintf(b, sizeof b, "of %d", npages);
        ui_widget_set_text(of_l, b);
        ui_widget_focus(view);
        sync_page_field();
    }
    inval_view();
    inval_stat();
    pump();
}

static void found_line(char **f, int n)
{
    if (num(f[1]) != find_seq) return;
    if (!strcmp(f[0], "scan")) { find_scanned = num(f[2]); inval_stat(); return; }
    if (!strcmp(f[0], "found")) {
        finding = 0;
        hit_pages = num(f[3]);
        ui_mk("pdf: find matches=%d pages=%d in %llu ms", nmatch, hit_pages, (unsigned long long)(clock_ms() - find_t0));
        w_stop(&fw);                            /* one reader for each search */
        inval_stat();
        return;
    }
    if (strcmp(f[0], "hit") || n < 4) return;
    int pg = num(f[2]);
    if (pg < 0 || pg >= npages) return;
    int m = nmatch++;
    for (char *s = f[3]; s && *s && nhits < HIT_MAX; ) {
        char *e = strchr(s, ';');
        if (e) *e = 0;
        char *v[4];
        int k = 0;
        for (char *t = s; k < 4 && t; ) { v[k++] = t; t = strchr(t, ' '); if (t) *t++ = 0; }
        if (k == 4) {
            struct hit *h = &hits[nhits++];
            h->page = pg; h->n = m; h->x0 = num(v[0]); h->y0 = num(v[1]); h->x1 = num(v[2]); h->y1 = num(v[3]);
        }
        s = e ? e + 1 : 0;
    }
    inval_page(pg);
    inval_stat();
    if (cur_match < 0) {                        /* the first match: shown at once */
        cur_match = 0;
        show_match();
    }
}

static void w_line(struct worker *k, char *l)
{
    char *f[6];
    if (!l[0] || l[0] == ' ') return;           /* pdfworker.js's padding that flushes its output */
    int n = fields(l, f, 6);
    if (debug) ui_mk("pdf: %s says %s", k == &rw ? "pages" : "find", f[0]);
    if (k == &fw) {
        if (!strcmp(f[0], "password")) { w_send(&fw, "auth", pw_mem, 0, 0, 0); return; }
        if (!strcmp(f[0], "ready") && n == 1) {
            char s[16];
            ksnprintf(s, sizeof s, "%d", find_seq);
            w_send(&fw, "find", s, find_text, 0, 0);
            return;
        }
        if (n >= 3) found_line(f, n);
        return;
    }
    if (!strcmp(f[0], "pages") && n >= 2) {
        int np = num(f[1]);
        if (np < 1 || np > MAXPAGES) { set_error(E_BROKEN); return; }
        if (reopening && np == npages) return;
        kmfree(pw100); kmfree(ph100); kmfree(ytop);
        npages = np;
        pw100 = kzalloc(sizeof(int) * (size_t)np);
        ph100 = kzalloc(sizeof(int) * (size_t)np);
        ytop = kzalloc(sizeof(int) * (size_t)(np + 1));
        if (!pw100 || !ph100 || !ytop) { npages = 0; set_error(E_NOMEM); return; }
        pw100[0] = 59500; ph100[0] = 84200;     /* A4 until the reader says */
        return;
    }
    if (!strcmp(f[0], "size") && n >= 4) {
        int i = num(f[1]), w = num(f[2]), h = num(f[3]);
        if (i >= 0 && i < npages && w > 0 && h > 0 && w < 100000000 && h < 100000000) { pw100[i] = w; ph100[i] = h; }
        return;
    }
    if (!strcmp(f[0], "ready")) { ready(); return; }
    if (!strcmp(f[0], "password")) {
        if (pw_mem[0]) { w_send(&rw, "auth", pw_mem, 0, 0, 0); return; }    /* the reader started again */
        state = S_PASSWORD;
        ui_mk("pdf: locked");
        pw_panel(1, 0);
        inval_stat();
        return;
    }
    if (!strcmp(f[0], "auth-bad")) {
        memset(pw_mem, 0, sizeof pw_mem);
        state = S_PASSWORD;
        ui_mk("pdf: password wrong");
        pw_panel(1, 1);
        return;
    }
    if (!strcmp(f[0], "auth-ok")) { if (!reopening) ui_mk("pdf: unlocked"); return; }
    if (!strcmp(f[0], "error") && n >= 2) {
        if (reopening) { reopening = 0; set_error(E_STOPPED); return; }
        set_error(!strcmp(f[1], "unreadable") ? E_UNREADABLE : !strcmp(f[1], "empty") ? E_EMPTY : E_BROKEN);
        return;
    }
    if ((!strcmp(f[0], "done") || !strcmp(f[0], "fail")) && n >= 3) {
        if (num(f[1]) != busy_seq) return;
        int i = busy_page;
        busy_page = -1;
        struct image img;
        memset(&img, 0, sizeof img);
        int e = !strcmp(f[0], "done") ? pnm_load(tmpfile, &img) : -EINVAL;
        vfs_unlink(tmpfile);
        if (i < 0 || i >= npages) { image_free(&img); pump(); return; }
        struct cpage *c = cache_slot(e ? 0 : img.w * img.h);
        c->page = i;
        c->k = busy_k;
        c->used = ++stamp;
        c->failed = e != 0;
        c->img = img;
        restarts = 0;
        if (e) ui_mk("pdf: page %d failed", i + 1);
        else ui_mk("pdf: page %d drawn %dx%d in %llu ms", i + 1, img.w, img.h, (unsigned long long)(clock_ms() - busy_t0));
        inval_page(i);
        pump();
    }
}

/* ------------------------------------------------------------------ layout and moving about */
static int fit_scale(int page)
{
    int vw, vh, mw = 1, mh = 1;
    ui_canvas_size(view, &vw, &vh);
    for (int i = 0; i < npages; i++) mw = imax(mw, pw100[i]);
    int sw = (int)((int64_t)imax(vw - 2 * PAD, 100) * 100000 / mw);
    if (zoom_sel == Z_WIDTH) return sw;
    mh = ph100[page >= 0 && page < npages ? page : 0];
    int sh = (int)((int64_t)imax(vh - 2 * PAD, 100) * 100000 / imax(mh, 1));
    int pwid = pw100[page >= 0 && page < npages ? page : 0];
    sw = (int)((int64_t)imax(vw - 2 * PAD, 100) * 100000 / imax(pwid, 1));
    return imin(sw, sh);
}

static int cur_page(void)
{
    int sx, sy, vw, vh;
    if (state != S_READY || !npages) return 0;
    ui_canvas_scroll(view, &sx, &sy);
    ui_canvas_size(view, &vw, &vh);
    int y = sy + vh / 3, lo = 0, hi = npages - 1;
    if (sy <= 0) return 0;
    while (lo < hi) { int m = (lo + hi + 1) / 2; if (ytop[m] <= y) lo = m; else hi = m - 1; }
    return lo;
}

/* lays the pages out at the zoom; keep: the point in the middle of the view stays there */
static void layout(int keep)
{
    if (state != S_READY || !npages) return;
    int sx, sy, vw, vh, ap = 0, af = 0, ax = 0;
    ui_canvas_scroll(view, &sx, &sy);
    ui_canvas_size(view, &vw, &vh);
    if (keep) {
        int cy = sy + vh / 2, lo = 0, hi = npages - 1;
        while (lo < hi) { int m = (lo + hi + 1) / 2; if (ytop[m] <= cy) lo = m; else hi = m - 1; }
        ap = lo;
        af = page_h(lo) ? (int)((int64_t)(cy - ytop[lo]) * 10000 / page_h(lo)) : 0;
        ax = ext_w > vw ? (int)((int64_t)(sx + vw / 2) * 10000 / ext_w) : 5000;
    }
    if (zoom_sel == Z_WIDTH || zoom_sel == Z_PAGE) scale = fit_scale(keep ? ap : cur_page());
    else scale = zoom_steps[zoom_sel - 2] * 40 / 3;
    if (scale < 50) scale = 50;
    int y = PAD, mw = 0;
    for (int i = 0; i < npages; i++) {
        ytop[i] = y;
        y += page_h(i) + PGAP;
        mw = imax(mw, page_w(i));
    }
    ytop[npages] = y;
    ext_w = mw + 2 * PAD;
    ext_h = y - PGAP + PAD;
    ui_canvas_set_extent(view, ext_w, ext_h);
    if (keep) {
        int ny = ytop[ap] + (int)((int64_t)page_h(ap) * af / 10000) - vh / 2;
        int nx = ext_w > vw ? (int)((int64_t)ext_w * ax / 10000) - vw / 2 : 0;
        ui_canvas_scroll_to(view, imax(nx, 0), imax(ny, 0));
    }
    inval_view();
    inval_stat();
    pump();
}

static void go_page(int i)
{
    if (state != S_READY || !npages) return;
    i = imax(0, imin(npages - 1, i));
    int sx, sy;
    ui_canvas_scroll(view, &sx, &sy);
    ui_canvas_scroll_to(view, sx, i ? ytop[i] - PAD / 2 : 0);
    ui_mk("pdf: at page %d", i + 1);
    pump();
}

static void scroll_by(int dx, int dy)
{
    int sx, sy;
    ui_canvas_scroll(view, &sx, &sy);
    ui_canvas_scroll_to(view, imax(0, sx + dx), imax(0, sy + dy));
    pump();
}

static void set_zoom(int sel)
{
    if (sel < 0 || sel >= (int)KARRAY_SIZE(zoom_items)) return;
    int p = cur_page();
    zoom_sel = sel;
    ui_widget_set_value(zoom_dd, sel);
    layout(1);
    if (sel == Z_PAGE) go_page(p);              /* a whole page: from its top */
    ui_mk("pdf: zoom %d%%", pct_of(scale));
}

/* +1 / -1: the next step from the zoom shown now */
static void zoom_step(int d)
{
    int p = pct_of(scale), i;
    if (d > 0) { for (i = 0; i < NSTEPS && zoom_steps[i] <= p; i++) { } if (i >= NSTEPS) i = NSTEPS - 1; }
    else { for (i = NSTEPS - 1; i >= 0 && zoom_steps[i] >= p; i--) { } if (i < 0) i = 0; }
    set_zoom(i + 2);
}

static void show_match(void)
{
    if (cur_match < 0 || cur_match >= nmatch) return;
    for (int j = 0; j < nhits; j++) {
        if (hits[j].n != cur_match) continue;
        int x, y, w, h, sx, sy, vw, vh;
        page_rect(hits[j].page, &x, &y, &w, &h);
        ui_canvas_scroll(view, &sx, &sy);
        ui_canvas_size(view, &vw, &vh);
        int hy = y + (int)((int64_t)hits[j].y0 * scale / 100000), hx = x + (int)((int64_t)hits[j].x0 * scale / 100000);
        if (hy < sy + 20 || hy > sy + vh - 40) sy = imax(0, hy - vh / 3);
        if (hx < sx || hx > sx + vw - 40) sx = imax(0, hx - vw / 3);
        ui_canvas_scroll_to(view, sx, sy);
        inval_view();
        inval_stat();
        pump();
        return;
    }
}

static void next_match(int d)
{
    if (!nmatch) return;
    cur_match = (cur_match + d + nmatch) % nmatch;
    show_match();
}

static void start_find(void)
{
    char t[200];
    ui_widget_text(find_tf, t, sizeof t);
    char *s = t;
    while (*s == ' ') s++;
    for (char *p = s; *p; p++) if ((unsigned char)*p < ' ') *p = ' ';
    if (state != S_READY) return;
    if (!strcmp(s, find_text) && (finding || nmatch)) { next_match(1); return; }    /* Enter again: the next match */
    strlcpy(find_text, s, sizeof find_text);
    w_stop(&fw);
    nhits = nmatch = hit_pages = find_scanned = 0;
    cur_match = -1;
    finding = 0;
    inval_view();
    if (!find_text[0]) { inval_stat(); return; }
    if (!hits) hits = kmalloc(sizeof *hits * HIT_MAX);
    if (!hits || w_start(&fw)) { inval_stat(); return; }
    find_seq++;
    finding = 1;
    find_t0 = clock_ms();
    w_send(&fw, "open", path, 0, 0, 0);
    inval_stat();
}

/* ------------------------------------------------------------------ painting */
static void paint_center(ui_gc *g, int x, int y, int w, int h, const char *msg, int icon)
{
    const struct font *f = ui_font(UI_FONT_BODY);
    if (icon) ui_icon(g, icon, 48, x + (w - 48) / 2, y + h / 2 - 72);
    int tw = imin(w - 80, 560);
    struct ui_rect r = { x + (w - tw) / 2, y + h / 2 - 10, tw, 120 };
    ui_text_box(g, f, r, msg, ui_tint(UI_T_LIGHT), UI_ALIGN_CENTER | UI_TEXT_WRAP);
}

static const char *err_text(void)
{
    switch (err) {
    case E_UNREADABLE: return "This file can't be read. It may have been moved or deleted, or you may not be allowed to open it.";
    case E_EMPTY:      return "This PDF has no pages.";
    case E_NOMUPDF:    return "PDFs are drawn by MuPDF, which is not installed on this computer. Install the package "
                              "mupdf-tools in Software, then open the file again.";
    case E_STOPPED:    return "The PDF reader stopped while reading this file. The file may be damaged.";
    case E_NOMEM:      return "There is not enough memory to show this file.";
    default:           return "This file can't be shown. It is damaged, or it is not a PDF.";
    }
}

static int view_event(const struct ui_event *ev)
{
    if (ev->type == UI_EV_PAINT) {
        ui_gc *g = ev->paint.gc;
        int vw, vh, sx, sy;
        ui_canvas_size(view, &vw, &vh);
        ui_canvas_scroll(view, &sx, &sy);
        ui_fill(g, ev->paint.x, ev->paint.y, ev->paint.w, ev->paint.h, ui_tint(UI_T_DEEP));
        if (state == S_ERROR) { paint_center(g, sx, sy, vw, vh, err_text(), UI_ICON_WARNING); return 1; }
        if (state == S_NONE) { paint_center(g, sx, sy, vw, vh, "Open a PDF with the Open button or Ctrl+O.", UI_ICON_FILE); return 1; }
        if (state != S_READY) { paint_center(g, sx, sy, vw, vh, "Opening\xe2\x80\xa6", 0); return 1; }
        int a, b;
        visible_range(&a, &b);
        for (int i = a; i <= b; i++) {
            int x, y, w, h;
            page_rect(i, &x, &y, &w, &h);
            if (y > ev->paint.y + ev->paint.h || y + h + 4 < ev->paint.y) continue;
            ui_fill(g, x + 3, y + 4, w, h, UI_ARGB(90, 0, 0, 0));            /* the page's shadow */
            ui_fill(g, x, y, w, h, UI_RGB(255, 255, 255));
            int k = want_k(i);
            struct cpage *c = cache_get(i, k, 0);
            if (c && c->img.px) {
                c->used = ++stamp;
                ui_push(g, x, y, w, h);
                if (ui_scale() == 100 && c->k == k && c->img.w - w <= 2 && w - c->img.w <= 2 && c->img.h - h <= 2 && h - c->img.h <= 2)
                    ui_image(g, 0, 0, &c->img);
                else ui_image_scaled(g, 0, 0, w, h, &c->img);
                ui_pop(g);
            }
            if (!c || !c->img.px || c->k != k) {
                char t[48];
                if (c && c->failed && c->k == k) ksnprintf(t, sizeof t, "Page %d could not be drawn.", i + 1);
                else ksnprintf(t, sizeof t, "Page %d\xe2\x80\xa6", i + 1);
                if (!c || !c->img.px) {
                    struct ui_rect r = { x, y + imin(h / 2, 200) - 10, w, 30 };
                    ui_text_box(g, ui_font(UI_FONT_BODY), r, t, UI_RGB(110, 120, 120), UI_ALIGN_CENTER);
                }
            }
            for (int j = 0; j < nhits; j++) {                                 /* the matches of the search */
                if (hits[j].page != i) continue;
                int hx = x + (int)((int64_t)hits[j].x0 * scale / 100000), hy = y + (int)((int64_t)hits[j].y0 * scale / 100000);
                int hw = imax(2, (int)((int64_t)(hits[j].x1 - hits[j].x0) * scale / 100000));
                int hh = imax(2, (int)((int64_t)(hits[j].y1 - hits[j].y0) * scale / 100000));
                ui_color acc = ui_color_of(UI_C_ACCENT);
                if (hits[j].n == cur_match) {
                    ui_fill(g, hx - 1, hy - 1, hw + 2, hh + 2, (acc & 0xFFFFFFu) | 0x90000000u);
                    ui_frame(g, hx - 2, hy - 2, hw + 4, hh + 4, 2, acc);
                } else ui_fill(g, hx, hy, hw, hh, UI_ARGB(110, 255, 196, 40));
            }
        }
        pump();
        return 1;
    }
    if (ev->type == UI_EV_WHEEL && (ev->wheel.mods & MOD_CTRL)) { zoom_step(ev->wheel.dy > 0 ? 1 : -1); return 1; }
    if (ev->type == UI_EV_KEY && ev->key.down) {
        int vw, vh;
        ui_canvas_size(view, &vw, &vh);
        if (ev->key.mods & MOD_CTRL) return 0;              /* the window's shortcuts */
        switch (ev->key.code) {
        case KEY_DOWN: scroll_by(0, 48); return 1;
        case KEY_UP: scroll_by(0, -48); return 1;
        case KEY_RIGHT: scroll_by(48, 0); return 1;
        case KEY_LEFT: scroll_by(-48, 0); return 1;
        case KEY_SPACE: scroll_by(0, (ev->key.mods & MOD_SHIFT) ? -(vh - 40) : vh - 40); return 1;
        case KEY_PAGEDOWN: go_page(cur_page() + 1); return 1;
        case KEY_PAGEUP: go_page(cur_page() - 1); return 1;
        case KEY_HOME: go_page(0); return 1;
        case KEY_END: go_page(npages - 1); return 1;
        }
    }
    return 0;
}

static int stat_event(const struct ui_event *ev)
{
    if (ev->type != UI_EV_PAINT) return 0;
    ui_gc *g = ev->paint.gc;
    int w, h;
    ui_canvas_size(stat, &w, &h);
    ui_fill(g, 0, 0, w, h, ui_color_of(UI_C_SURFACE));
    ui_fill(g, 0, 0, w, 1, ui_color_of(UI_C_BORDER));
    const struct font *f = ui_font(UI_FONT_SMALL);
    char r[200];
    r[0] = 0;
    if (state == S_READY) {
        int n = ksnprintf(r, sizeof r, "Page %d of %d  \xc2\xb7  %d%%", cur_page() + 1, npages, pct_of(scale));
        if (finding) ksnprintf(r + n, sizeof r - (size_t)n, "  \xc2\xb7  Finding\xe2\x80\xa6 %d of %d pages, %d found",
                               find_scanned, npages, nmatch);
        else if (find_text[0] && !nmatch) ksnprintf(r + n, sizeof r - (size_t)n, "  \xc2\xb7  Not found");
        else if (nmatch) ksnprintf(r + n, sizeof r - (size_t)n, "  \xc2\xb7  Match %d of %d (on %d page%s)", cur_match + 1, nmatch,
                                   hit_pages, hit_pages == 1 ? "" : "s");
    } else if (state == S_PASSWORD) strlcpy(r, "Locked with a password", sizeof r);
    int rw_ = r[0] ? ui_text_width(f, r, -1) : 0, fh = ui_font_height(f);
    if (r[0]) ui_text(g, f, w - rw_ - 10, (h - fh) / 2, r, -1, ui_color_of(UI_C_TEXT_DIM));
    if (path[0]) {
        const char *nm = ui_basename(path);
        struct ui_rect b = { 10, (h - fh) / 2, imax(40, w - rw_ - 40), fh };
        ui_text_box(g, f, b, nm, ui_color_of(UI_C_TEXT), UI_TEXT_ELLIPSIS);
    }
    return 1;
}

/* ------------------------------------------------------------------ the window */
/* the page field follows the page shown, except while someone types into it */
static void sync_page_field(void)
{
    if (state != S_READY) return;
    int p = cur_page();
    struct ui_window *w = wm_win(win);
    if (p == shown_page || (w && w->focus == page_tf)) return;
    char b[16];
    shown_page = p;
    ui_state_changed(win);                      /* the page is part of the saved state (at most once a second) */
    ksnprintf(b, sizeof b, "%d", p + 1);
    ui_widget_set_text(page_tf, b);
    ui_widget_enable(prev_b, p > 0);
    ui_widget_enable(next_b, p < npages - 1);
    inval_stat();
}

static void do_print(void)
{
    if (!have_print || !path[0] || state != S_READY) return;
    ui_mk("pdf: print");
    char *argv[4] = { (char *)dv_print, "--dialog", path, 0 };
    long pid = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0);
    if (pid == 0) {                             /* detached: a grandchild in its own session; this child ends at once */
        dv_syscall(NR_setsid, 0, 0, 0, 0, 0, 0);
        if (dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0) == 0) {
            int nul = dv_open("/dev/null", 2, 0);
            if (nul >= 0) { dv_syscall(NR_dup2, nul, 0, 0, 0, 0, 0); dv_syscall(NR_dup2, nul, 1, 0, 0, 0, 0); }
            sig_pipe_ignore(0);
            dv_syscall(NR_execve, (long)dv_print, (long)argv, (long)dv_environ, 0, 0, 0);
        }
        dv_exit_group(0);
    }
    if (pid > 0) { int st; dv_syscall(NR_wait4, pid, (long)&st, 0, 0, 0, 0); }
}

static void place_widgets(void)
{
    int cw, ch;
    ui_window_size(win, &cw, &ch);
    int x = M, y = M;
    ui_widget_move(open_b, x, y, OPEN_W, ROW); x += OPEN_W + GAP * 2;
    ui_widget_move(prev_b, x, y, IB_W, ROW); x += IB_W + 2;
    ui_widget_move(next_b, x, y, IB_W, ROW); x += IB_W + GAP;
    ui_widget_move(page_tf, x, y, PAGE_W, ROW); x += PAGE_W + 4;
    ui_widget_move(of_l, x, y, OF_W, ROW); x += OF_W + GAP;
    ui_widget_move(zout_b, x, y, IB_W, ROW); x += IB_W + 2;
    ui_widget_move(zoom_dd, x, y, ZOOM_W, ROW); x += ZOOM_W + 2;
    ui_widget_move(zin_b, x, y, IB_W, ROW); x += IB_W + GAP * 2;
    int right = cw - M - (have_print ? PRINT_W + GAP * 2 : 0);
    ui_widget_move(find_l, x, y, FIND_L, ROW); x += FIND_L;
    int fw_ = imax(FIND_MIN, right - x - 2 * (IB_W + 2));
    ui_widget_move(find_tf, x, y, fw_, ROW); x += fw_ + 2;
    ui_widget_move(fprev_b, x, y, IB_W, ROW); x += IB_W + 2;
    ui_widget_move(fnext_b, x, y, IB_W, ROW);
    if (print_b) ui_widget_move(print_b, cw - M - PRINT_W, y, PRINT_W, ROW);
    int top = M + ROW + GAP;
    ui_widget_move(view, 0, top, cw, ch - top - STAT_H);
    ui_widget_move(stat, 0, ch - STAT_H, cw, STAT_H);
    if (state == S_PASSWORD) pw_panel(1, pw_wrong);
}

static void close_doc(void)
{
    w_stop(&rw);
    w_stop(&fw);
    cache_clear();
    memset(pw_mem, 0, sizeof pw_mem);
    kmfree(pw100); kmfree(ph100); kmfree(ytop);
    pw100 = ph100 = ytop = 0;
    npages = nhits = nmatch = hit_pages = 0;
    cur_match = -1;
    finding = 0;
    find_text[0] = 0;
    busy_page = -1;
    restarts = reopening = 0;
    shown_page = -1;
    state = S_NONE;
    err = E_NONE;
}

static void open_file(const char *p)
{
    struct vfs_stat st;
    close_doc();
    if (!p || !*p || strchr(p, '\n') || strlen(p) >= sizeof path) { path[0] = 0; inval_view(); inval_stat(); return; }
    strlcpy(path, p, sizeof path);
    if (win) ui_state_changed(win);
    if (vfs_stat(mutool, &st) || vfs_stat(worker_js, &st)) { set_error(E_NOMUPDF); return; }
    if (vfs_stat(path, &st)) { set_error(E_UNREADABLE); return; }
    if (w_start(&rw)) { set_error(E_STOPPED); return; }
    state = S_OPENING;
    controls();
    w_send(&rw, "open", path, 0, 0, 0);
    if (of_l) ui_widget_set_text(of_l, "");
    if (page_tf) ui_widget_set_text(page_tf, "");
    inval_view();
    inval_stat();
}

static void open_dialog(void)
{
    char dir[VFS_PATH_MAX];
    const char *home = dv_getenv("HOME");
    if (path[0]) {                              /* the folder of the file shown */
        strlcpy(dir, path, sizeof dir);
        char *sl = strrchr(dir, '/');
        if (sl && sl != dir) *sl = 0;
    } else strlcpy(dir, home && home[0] == '/' ? home : "/", sizeof dir);
    ui_file_dialog(win, UI_FD_OPEN | UI_FD_PRIVATE, "Open a PDF", dir, "*.pdf;*.PDF", C_DLG_OPEN);
}

static int on_event(const struct ui_event *ev)
{
    switch (ev->type) {
    case UI_EV_COMMAND:
        switch (ev->command.id) {
        case C_OPEN: open_dialog(); return 1;
        case C_DLG_OPEN:
            if (ev->command.value >= 0 && ev->command.text && ev->command.text[0]) open_file(ev->command.text);
            return 1;
        case C_PREV: go_page(cur_page() - 1); return 1;
        case C_NEXT: go_page(cur_page() + 1); return 1;
        case C_PAGE: {
            char b[16];
            ui_widget_text(page_tf, b, sizeof b);
            int p = num(b);
            if (p >= 1 && p <= npages) go_page(p - 1);
            shown_page = -1;
            ui_widget_focus(view);
            sync_page_field();
            return 1;
        }
        case C_ZOUT: zoom_step(-1); return 1;
        case C_ZIN: zoom_step(1); return 1;
        case C_FIND: start_find(); return 1;
        case C_FPREV: next_match(-1); return 1;
        case C_FNEXT: if (nmatch) next_match(1); else start_find(); return 1;
        case C_PRINT: do_print(); return 1;
        case C_PW: case C_PWOK: {
            if (state != S_PASSWORD) return 1;
            ui_widget_text(pw_tf, pw_mem, sizeof pw_mem);
            ui_widget_set_text(pw_tf, "");
            if (!pw_mem[0]) return 1;
            state = S_OPENING;
            w_send(&rw, "auth", pw_mem, 0, 0, 0);
            return 1;
        }
        }
        return 0;
    case UI_EV_CHANGED:
        if (ev->widget == zoom_dd) { set_zoom(ui_widget_value(zoom_dd)); return 1; }
        return 0;
    case UI_EV_KEY:
        if (!ev->key.down) return 0;
        if (ev->key.mods & MOD_CTRL) {
            switch (ev->key.code) {
            case KEY_O: open_dialog(); return 1;
            case KEY_F: ui_widget_focus(find_tf); ui_textfield_select_all(find_tf); return 1;
            case KEY_G: ui_widget_focus(page_tf); ui_textfield_select_all(page_tf); return 1;
            case KEY_P: do_print(); return 1;
            case KEY_W: ui_window_close(win); return 1;
            case KEY_EQUAL: case KEY_KPPLUS: zoom_step(1); return 1;
            case KEY_MINUS: case KEY_KPMINUS: zoom_step(-1); return 1;
            case KEY_0: set_zoom(5); return 1;                    /* 100% */
            case KEY_1: set_zoom(Z_WIDTH); return 1;
            case KEY_2: set_zoom(Z_PAGE); return 1;
            case KEY_HOME: go_page(0); return 1;
            case KEY_END: go_page(npages - 1); return 1;
            }
            return 0;
        }
        if (ev->key.code == KEY_F3) { next_match((ev->key.mods & MOD_SHIFT) ? -1 : 1); return 1; }
        if (ev->key.code == KEY_ESC && (nmatch || finding)) {
            w_stop(&fw);
            nhits = nmatch = 0; cur_match = -1; finding = 0; find_text[0] = 0;
            inval_view(); inval_stat();
            ui_widget_focus(view);
            return 1;
        }
        return 0;
    case UI_EV_RESIZE:
        place_widgets();
        if (state == S_READY) layout(1);
        return 0;
    case UI_EV_TIMER:
        if (ev->timer.id == T_SYNC) { sync_page_field(); if (finding) inval_stat(); }
        return 1;
    case UI_EV_SAVE_STATE: {
        char b[VFS_PATH_MAX + 64];
        int n = ksnprintf(b, sizeof b, "path %s\npage %d\nzoom %d\n", path, cur_page(), zoom_sel);
        dv_write(ev->state.fd, b, (size_t)n);
        return 1;
    }
    case UI_EV_OPEN:
        if (ev->open.arg && ev->open.arg[0]) open_file(ev->open.arg);
        return 1;
    case UI_EV_DESTROY:
        close_doc();
        win = 0;
        return 0;
    }
    return 0;
}

static void make_window(void)
{
    int ic = ui_app_icon_id("pdf");
    struct ui_window_desc d = { "PDF Viewer", UI_POS_CENTER, 0, WIN_W, WIN_H, MIN_W, MIN_H, UI_WIN_RESIZABLE,
                                ic > 0 ? ic : UI_ICON_FILE, 0, on_event, 0, 0 };
    struct vfs_stat st;
    have_print = !vfs_stat(dv_print, &st);
    win = ui_window_open(&d);
    if (!win) return;
    open_b = ui_button(win, 0, 0, OPEN_W, ROW, "Open", C_OPEN);
    prev_b = ui_icon_button(win, 0, 0, IB_W, ROW, UI_ICON_BACK, "Previous page", C_PREV);
    next_b = ui_icon_button(win, 0, 0, IB_W, ROW, UI_ICON_FORWARD, "Next page", C_NEXT);
    page_tf = ui_textfield(win, 0, 0, PAGE_W, ROW, "", C_PAGE);
    of_l = ui_label(win, 0, 0, OF_W, ROW, "", UI_VALIGN_MIDDLE);
    zout_b = ui_button(win, 0, 0, IB_W, ROW, "-", C_ZOUT);
    zoom_dd = ui_dropdown(win, 0, 0, ZOOM_W, ROW, zoom_items, (int)KARRAY_SIZE(zoom_items), zoom_sel, C_ZOOM);
    zin_b = ui_button(win, 0, 0, IB_W, ROW, "+", C_ZIN);
    find_l = ui_label(win, 0, 0, FIND_L, ROW, "Find", UI_VALIGN_MIDDLE);
    find_tf = ui_textfield(win, 0, 0, FIND_MIN, ROW, "", C_FIND);
    ui_widget_set_private(find_tf, 1);
    fprev_b = ui_icon_button(win, 0, 0, IB_W, ROW, UI_ICON_BACK, "Previous match", C_FPREV);
    fnext_b = ui_icon_button(win, 0, 0, IB_W, ROW, UI_ICON_FORWARD, "Next match", C_FNEXT);
    print_b = have_print ? ui_button(win, 0, 0, PRINT_W, ROW, "Print", C_PRINT) : 0;
    view = ui_canvas(win, 0, 0, 100, 100, UI_CANVAS_VSCROLL | UI_CANVAS_HSCROLL | UI_CANVAS_FOCUSABLE, view_event, 0);
    stat = ui_canvas(win, 0, 0, 100, STAT_H, 0, stat_event, 0);
    pw_l = ui_label(win, 0, 0, 420, 48, "This PDF is locked with a password. Type the password to open it.",
                    UI_TEXT_WRAP | UI_VALIGN_MIDDLE);
    pw_tf = ui_textfield(win, 0, 0, 300, ROW, "", C_PW);          /* made empty, then made a password box */
    ui_textfield_set_flags(pw_tf, UI_TF_PASSWORD);
    ui_widget_set_private(pw_tf, 1);
    pw_b = ui_button(win, 0, 0, 110, ROW, "Open", C_PWOK);
    ui_button_set_style(pw_b, UI_BUTTON_DEFAULT);
    pw_err = ui_label(win, 0, 0, 420, 24, "That password is not right. Try again.", UI_VALIGN_MIDDLE);
    ui_widget_show(pw_l, 0); ui_widget_show(pw_tf, 0); ui_widget_show(pw_b, 0); ui_widget_show(pw_err, 0);
    place_widgets();
    controls();
    ui_widget_focus(view);
    ui_timer_start(win, T_SYNC, 200, 1);
}

static void tmp_setup(void)
{
    const char *base = dv_getenv("XDG_RUNTIME_DIR");
    struct vfs_stat st;
    if (!base || base[0] != '/' || vfs_stat(base, &st)) base = "/tmp";
    struct ui_dent *v;                          /* what a viewer that was killed left: its process is gone */
    int n = ui_dir_read(base, &v);
    for (int i = 0; i < n; i++) {
        char d[200], f[240], pr[40];
        if (!v[i].dir || strncmp(v[i].name, "dv-pdf.", 7)) continue;
        ksnprintf(pr, sizeof pr, "/proc/%s", v[i].name + 7);
        if (!vfs_stat(pr, &st)) continue;
        ksnprintf(d, sizeof d, "%s/%s", base, v[i].name);
        ksnprintf(f, sizeof f, "%s/page.pnm", d);
        vfs_unlink(f);
        dv_syscall(NR_rmdir, (long)d, 0, 0, 0, 0, 0);
    }
    if (n > 0) kmfree(v);
    ksnprintf(tmpdir, sizeof tmpdir, "%s/dv-pdf.%d", base, dv_getpid());
    dv_mkdir(tmpdir, 0700);
    ksnprintf(tmpfile, sizeof tmpfile, "%s/page.pnm", tmpdir);
}

static void tmp_remove(void)
{
    vfs_unlink(tmpfile);
    dv_syscall(NR_rmdir, (long)tmpdir, 0, 0, 0, 0, 0);
}

int main(int argc, char **argv)
{
    const char *e = dv_getenv("DV_PDF_MUTOOL"), *j = dv_getenv("DV_PDF_WORKER");
    if (e && e[0] == '/') mutool = e;
    if (j && j[0] == '/') worker_js = j;
    j = dv_getenv("DV_PDF_PRINT");
    if (j && j[0] == '/') dv_print = j;
    debug = dv_getenv("DV_PDF_DEBUG") && dv_getenv("DV_PDF_DEBUG")[0] >= '1' ? dv_getenv("DV_PDF_DEBUG")[0] - '0' : 0;
    if (ui_init(argc, argv, "pdf")) return 1;
    sig_pipe_ignore(1);                         /* a reader that went away is seen as the end of its pipe */
    tmp_setup();
    const char *arg = 0;
    char rb[VFS_PATH_MAX + 64];
    if (ui_restore_pending() > 0) {             /* the saved state: path, page, zoom */
        long n = ui_restore_peek(rb, sizeof rb - 1);
        if (n > 5 && !strncmp(rb, "path ", 5)) {
            rb[n] = 0;
            char *p = rb + 5, *nl = strchr(p, '\n');
            if (nl) {
                *nl = 0;
                char *q = strstr(nl + 1, "page ");
                if (q) want_page = num(q + 5);
                q = strstr(nl + 1, "zoom ");
                if (q) want_zoom = num(q + 5);
            }
            if (p[0] == '/') arg = p;
        }
        if (!arg) ui_restore_skip();
    }
    for (int a = 1; a < argc; a++) if (argv[a][0] && argv[a][0] != '-') { arg = argv[a]; want_page = want_zoom = -1; }
    make_window();
    if (!win) return 1;
    if (arg) open_file(arg);
    int r = ui_run();
    close_doc();
    tmp_remove();
    return r;
}
