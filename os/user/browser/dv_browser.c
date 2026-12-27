/* dv_browser.c -- the Browser app: a window with back / forward / reload-stop /
 * home buttons, the address field, the page on a scrolling canvas and a
 * status line.  Loading (fetch, parse, style, layout, then the pictures)
 * runs in a thread per navigation; the window only ever shows a page whose
 * layout is finished, so the UI never waits for the network.
 *
 * a ring-3 program, /usr/bin/dv-browser [URL]
 * (package app-browser, manifest "browser"; was kernel/browser.c).  The
 * toolkit is libdvui (Wayland), the network the Linux sockets (libdvsys's
 * dvsys_net.c under http.c), HTTPS its own copy of tls.c and the crypto.
 * The loading thread holds the UI lock (ui_lock) except while it fetches,
 * which is where the kernel's cooperative task used to yield.
 *
 * Log markers (tests click through these):
 *   browser: open <url>
 *   browser: loading "<url>"
 *   browser: loaded "<url>" <status> <ms> ms       (navigation to on-screen layout)
 *   browser: failed "<url>": <reason>               (the error page is shown)
 *   browser: title "<title>"
 *   browser: link "<text>" x,y,w,h                  (every link on screen, screen coordinates)
 *   browser: scroll <y> of <height>
 *   browser: painted "<url>" <ms> ms after the bytes (layout + first paint)
 *   browser. */
#include "browser.h"
#include "ui.h"
#include "task.h"
#include "debug.h"
#include "clock.h"

#define HOME_URL   "about:home"
#define HOME_FILE  "file:///usr/share/www/index.html"
#define HIST_MAX   64
#define TOOL_H     50
#define STATUS_H   28
#define MAX_APPS   4

/* contract change request (ui.h): the content area's screen position, for
 * the link markers.  Weak: without it the markers are in content
 * coordinates and say so. */
int ui_window_content_pos(ui_window *w, int *sx, int *sy) __attribute__((weak));

enum { CMD_BACK = 1, CMD_FWD, CMD_RELOAD, CMD_HOME, CMD_GO };
enum { TM_LINKS = 1 };
enum { NAV_NEW, NAV_HIST, NAV_RELOAD };

struct br_app;
struct br_job {
    struct br_app *app;
    char url[BR_URL_MAX];          /* what the user asked for (about:home stays about:home) */
    int tid;
    int cancel, orphan, running, installed;
    struct br_page *page;
    int want_w, laid_w;
    int restore_y;
    uint64_t t0, t_start, t_bytes;
    int painted;
};
struct br_app {
    ui_window *win;
    ui_widget *back, *fwd, *reload, *home, *addr, *canvas, *status;
    struct br_job *shown, *loading;
    struct { char *url; int y; } hist[HIST_MAX];
    int hn, hpos;
    int hover, press;
    char msg[160];
    int marked_y;
};
static struct br_app *apps[MAX_APPS];
static struct br_app *open_window(const char *url);

static void job_free(struct br_job *j)
{
    if (!j) return;
    br_page_free(j->page);
    kmfree(j);
}

/* let a job go: a running task frees it when it ends */
static void job_drop(struct br_job *j)
{
    if (!j) return;
    j->cancel = 1;
    if (j->running) { j->orphan = 1; task_request_stop(j->tid); }
    else job_free(j);
}

static int canvas_w(struct br_app *a)
{
    int vw, vh;
    ui_canvas_size(a->canvas, &vw, &vh);
    return vw;
}

static void set_status(struct br_app *a, const char *s)
{
    strlcpy(a->msg, s, sizeof a->msg);
    if (a->hover < 0) ui_widget_set_text(a->status, s);
}

static void update_buttons(struct br_app *a)
{
    ui_widget_enable(a->back, a->hpos > 0);
    ui_widget_enable(a->fwd, a->hpos + 1 < a->hn);
}

/* ------------------------------------------------------------ the markers */
static void mark_links(struct br_app *a)
{
    struct br_job *j = a->shown;
    if (!j || !j->page || !j->page->lay) return;
    struct br_layout *l = j->page->lay;
    struct ui_rect cr = ui_widget_rect(a->canvas);
    int sx, sy, vw, vh, ox = 0, oy = 0, screen = 0;
    ui_canvas_scroll(a->canvas, &sx, &sy);
    ui_canvas_size(a->canvas, &vw, &vh);
    if (ui_window_content_pos && ui_window_content_pos(a->win, &ox, &oy) == 0) screen = 1;
    klog(KLOG_INFO, "browser: scroll %d of %d", sy, l->height);
    for (int i = 0; i < l->nlinks; i++) {
        struct br_link *k = &l->links[i];
        if (!k->have_rect || k->y + k->h <= sy || k->y >= sy + vh || k->x >= sx + vw || k->x + k->w <= sx) continue;
        int x = ox + cr.x + k->x - sx, y = oy + cr.y + k->y - sy;
        int w = KMIN(k->w, cr.x + vw + ox - x), h = KMIN(k->h, cr.y + vh + oy - y);
        if (k->y < sy) { h -= sy - k->y; y = oy + cr.y; }
        if (w <= 0 || h <= 0) continue;
        klog(KLOG_INFO, "browser: link \"%s\" %d,%d,%d,%d%s", k->text, x, y, w, h, screen ? "" : " content");
    }
    a->marked_y = sy;
}

/* ----------------------------------------------------------------- loading */
static void load_status(void *arg, const char *msg)
{
    struct br_job *j = arg;
    ui_lock();                      /* called while the loading thread fetches */
    if (!j->cancel) {
        char b[160];
        ksnprintf(b, sizeof b, "%s...", msg);
        set_status(j->app, b);
    }
    ui_unlock();
}

static void load_progress(void *arg, size_t got, size_t total)
{
    struct br_job *j = arg;
    ui_lock();
    if (j->cancel) { ui_unlock(); return; }
    char b[96];
    if (total) ksnprintf(b, sizeof b, "Loading... %lu of %lu KB", (unsigned long)(got >> 10), (unsigned long)(total >> 10));
    else ksnprintf(b, sizeof b, "Loading... %lu KB", (unsigned long)(got >> 10));
    set_status(j->app, b);
    ui_unlock();
}

static void show(struct br_job *j)
{
    struct br_app *a = j->app;
    struct br_job *old = a->shown;
    struct br_page *p = j->page;
    a->shown = j;
    if (a->loading == j) a->loading = 0;
    j->installed = 1;
    a->hover = -1;
    ui_window_set_cursor(a->win, UI_CURSOR_ARROW);
    job_drop(old);
    const char *title = p->doc && p->doc->title && p->doc->title[0] ? p->doc->title : j->url;
    char wt[160];
    ksnprintf(wt, sizeof wt, "%s - Browser", title);
    ui_window_set_title(a->win, wt);
    ui_widget_set_text(a->addr, j->url);
    ui_canvas_set_extent(a->canvas, p->lay->width, p->lay->height);
    ui_canvas_scroll_to(a->canvas, 0, j->restore_y);
    ui_canvas_invalidate(a->canvas, 0, 0, -1, -1);
    update_buttons(a);
    uint32_t ms = (uint32_t)(clock_ms() - j->t0);
    if (p->failed) {
        klog(KLOG_INFO, "browser: failed \"%s\": %s", j->url, p->reason);
        set_status(a, p->reason);
    } else {
        klog(KLOG_INFO, "browser: loaded \"%s\" %d %u ms", j->url, p->status, ms);
        char b[96];
        ksnprintf(b, sizeof b, "Done in %u ms", ms);
        set_status(a, b);
    }
    klog(KLOG_INFO, "browser: title \"%s\"", title);
    mark_links(a);
}

static int has_images(struct br_page *p)
{
    for (struct br_img *im = p->imgs; im; im = im->next) if (im->state == 0) return 1;
    return 0;
}

static void relayout(struct br_job *j, int w)
{
    struct br_app *a = j->app;
    if (br_page_layout(j->page, w)) return;
    j->laid_w = w;
    br_layout_scale_images(j->page->lay);
    if (j->cancel || a->shown != j) return;
    int sx, sy;
    ui_canvas_scroll(a->canvas, &sx, &sy);
    ui_canvas_set_extent(a->canvas, j->page->lay->width, j->page->lay->height);
    ui_canvas_scroll_to(a->canvas, 0, sy);
    ui_canvas_invalidate(a->canvas, 0, 0, -1, -1);
    if (a->hover >= 0) { a->hover = -1; ui_widget_set_text(a->status, a->msg); }
    mark_links(a);
}

static void job_task(void *arg)
{
    struct br_job *j = arg;
    ui_lock();
    j->t_start = clock_ms();
    if (!j->page) {
        struct br_load_cb cb = { load_status, load_progress, j };
        const char *u = j->url;
        int w0 = j->want_w;
        ui_unlock();                        /* the fetch and parse touch only this job's page */
        struct br_page *p = br_page_load(u, w0, &cb);
        ui_lock();
        if (!p || j->cancel) { br_page_free(p); goto out; }
        j->t_bytes = j->t_start + p->fetch_ms;
        if (br_page_layout(p, j->want_w) || j->cancel) { br_page_free(p); goto out; }
        j->laid_w = j->want_w;
        j->page = p;
        show(j);
        ui_unlock();
        task_yield();                       /* let the page paint before the pictures */
        ui_lock();
    }
    /* the pictures, then a layout at their real sizes */
    uint64_t t0 = clock_ms(), last = t0;
    int n = 0, ok = 0;
    while (!j->cancel && has_images(j->page)) {
        for (struct br_img *im = j->page->imgs; im && !j->cancel; im = im->next) {
            if (im->state != 0) continue;
            n++;
            ui_unlock();
            int e = br_page_load_image(j->page, im);
            ui_lock();
            if (e == 0) ok++;
            if (!j->cancel && clock_ms() - last > 400) { relayout(j, j->want_w); last = clock_ms(); }
        }
        if (!j->cancel) relayout(j, j->want_w);
    }
    if (n && !j->cancel) klog(KLOG_INFO, "browser: images %d/%d \"%s\" %u ms", ok, n, j->url, (uint32_t)(clock_ms() - t0));
    /* the window changed width meanwhile */
    while (!j->cancel && j->laid_w != j->want_w) relayout(j, j->want_w);
    if (!j->cancel && j->app->shown == j) set_status(j->app, j->page->failed ? j->page->reason : "Done");
out:
    j->running = 0;
    if (j->orphan) job_free(j);
    else if (!j->installed && j->app->loading == j) { j->app->loading = 0; job_free(j); }
    ui_unlock();
}

static int start(struct br_job *j)
{
    j->running = 1;
    j->tid = task_spawn("browser", job_task, j, 256 * 1024);
    if (j->tid < 0) { j->running = 0; return j->tid; }
    return 0;
}

/* "about:home" for the start page, whatever way it was typed */
static void canon(const char *in, char *out, size_t cap)
{
    if (!strcmp(in, HOME_FILE) || !strcasecmp(in, "about:home") || !strcasecmp(in, "about:start")) strlcpy(out, HOME_URL, cap);
    else strlcpy(out, in, cap);
}

static void navigate(struct br_app *a, const char *url, int mode, int restore_y)
{
    struct br_job *j = kzalloc(sizeof *j);
    if (!j) return;
    j->app = a;
    canon(url, j->url, sizeof j->url);
    j->want_w = canvas_w(a);
    j->restore_y = restore_y;
    j->t0 = clock_ms();
    if (a->loading) { job_drop(a->loading); a->loading = 0; }
    if (mode == NAV_NEW) {
        int sx, sy;
        ui_canvas_scroll(a->canvas, &sx, &sy);
        if (a->hn) a->hist[a->hpos].y = sy;
        if (!a->hn || strcmp(a->hist[a->hpos].url, j->url)) {
            int at = a->hn ? a->hpos + 1 : 0;
            for (int i = at; i < a->hn; i++) kmfree(a->hist[i].url);
            a->hn = at;
            if (a->hn == HIST_MAX) {
                kmfree(a->hist[0].url);
                memmove(&a->hist[0], &a->hist[1], sizeof a->hist[0] * (HIST_MAX - 1));
                a->hn--;
            }
            a->hist[a->hn].url = kstrdup(j->url);
            a->hist[a->hn].y = 0;
            a->hpos = a->hn++;
        }
    }
    update_buttons(a);
    ui_widget_set_text(a->addr, j->url);
    klog(KLOG_INFO, "browser: loading \"%s\"", j->url);
    set_status(a, "Connecting...");
    a->loading = j;
    if (start(j)) { a->loading = 0; job_free(j); set_status(a, "Out of memory"); }
}

static void go_hist(struct br_app *a, int d)
{
    int to = a->hpos + d;
    if (to < 0 || to >= a->hn) return;
    int sx, sy;
    ui_canvas_scroll(a->canvas, &sx, &sy);
    a->hist[a->hpos].y = sy;
    a->hpos = to;
    navigate(a, a->hist[to].url, NAV_HIST, a->hist[to].y);
}

static void stop(struct br_app *a)
{
    if (a->loading) { job_drop(a->loading); a->loading = 0; set_status(a, "Stopped"); }
    if (a->shown && a->shown->running) a->shown->cancel = 1;
}

static void go_typed(struct br_app *a)
{
    char typed[BR_URL_MAX], url[BR_URL_MAX];
    ui_widget_text(a->addr, typed, sizeof typed);
    br_url_fixup(typed, url, sizeof url);
    if (url[0]) navigate(a, url, NAV_NEW, 0);
}

/* ------------------------------------------------------------ the canvas */
static void scroll_by(struct br_app *a, int dy)
{
    int sx, sy;
    ui_canvas_scroll(a->canvas, &sx, &sy);
    ui_canvas_scroll_to(a->canvas, sx, sy + dy);
}

static int canvas_event(const struct ui_event *ev)
{
    struct br_app *a = ui_widget_user(ev->widget);
    struct br_job *j = a->shown;
    struct br_layout *l = j && j->page ? j->page->lay : 0;
    int vw, vh;
    ui_canvas_size(a->canvas, &vw, &vh);
    switch (ev->type) {
    case UI_EV_PAINT: {
        if (!l) {
            ui_fill(ev->paint.gc, ev->paint.x, ev->paint.y, ev->paint.w, ev->paint.h, UI_HEX(0xFFFFFF));
            return 1;
        }
        br_paint(l, ev->paint.gc, ev->paint.x, ev->paint.y, ev->paint.w, ev->paint.h);
        if (!j->painted) {
            j->painted = 1;
            if (!j->page->failed)
                klog(KLOG_INFO, "browser: painted \"%s\" %u ms after the bytes, %u ms after the click", j->url,
                     (uint32_t)(clock_ms() - (j->t_bytes ? j->t_bytes : j->t0)), (uint32_t)(clock_ms() - j->t0));
        }
        int sx, sy;
        ui_canvas_scroll(a->canvas, &sx, &sy);
        if (sy != a->marked_y) ui_timer_start(a->win, TM_LINKS, 150, 0);
        return 1;
    }
    case UI_EV_MOUSE_MOVE: {
        int li = br_link_at(l, ev->mouse.x, ev->mouse.y);
        if (li != a->hover) {
            a->hover = li;
            ui_window_set_cursor(a->win, li >= 0 ? UI_CURSOR_HAND : UI_CURSOR_ARROW);
            ui_widget_set_text(a->status, li >= 0 ? l->links[li].href : a->msg);
        }
        return 1;
    }
    case UI_EV_MOUSE_LEAVE:
        if (a->hover >= 0) { a->hover = -1; ui_widget_set_text(a->status, a->msg); }
        return 1;
    case UI_EV_MOUSE_DOWN:
        a->press = ev->mouse.button == INPUT_BTN_LEFT ? br_link_at(l, ev->mouse.x, ev->mouse.y) : -1;
        return 1;
    case UI_EV_MOUSE_UP:
        if (ev->mouse.button == INPUT_BTN_LEFT && a->press >= 0 && l && br_link_at(l, ev->mouse.x, ev->mouse.y) == a->press) {
            char *href = kstrdup(l->links[a->press].href);
            a->press = -1;
            if (href) {
                klog(KLOG_INFO, "browser: follow \"%s\"", href);
                navigate(a, href, NAV_NEW, 0);
                kmfree(href);
            }
        }
        a->press = -1;
        return 1;
    case UI_EV_KEY: {
        if (!ev->key.down) return 0;
        uint16_t m = ev->key.mods;
        switch (ev->key.code) {
        case KEY_DOWN: scroll_by(a, 40); return 1;
        case KEY_UP: scroll_by(a, -40); return 1;
        case KEY_PAGEDOWN: scroll_by(a, vh - 40); return 1;
        case KEY_PAGEUP: scroll_by(a, -(vh - 40)); return 1;
        case KEY_SPACE: scroll_by(a, (m & MOD_SHIFT) ? -(vh - 40) : vh - 40); return 1;
        case KEY_HOME: if (m & MOD_ALT) return 0; ui_canvas_scroll_to(a->canvas, 0, 0); return 1;
        case KEY_END: ui_canvas_scroll_to(a->canvas, 0, 1 << 30); return 1;
        case KEY_BACKSPACE: go_hist(a, (m & MOD_SHIFT) ? 1 : -1); return 1;
        }
        return 0;
    }
    }
    return 0;
}

/* ------------------------------------------------------------ the window */
static void layout_widgets(struct br_app *a, int cw, int ch)
{
    ui_widget_move(a->addr, 180, 7, cw - 192, 36);
    ui_widget_move(a->canvas, 0, TOOL_H, cw, ch - TOOL_H - STATUS_H);
    ui_widget_move(a->status, 12, ch - STATUS_H, cw - 24, STATUS_H);
}

static int win_event(const struct ui_event *ev)
{
    struct br_app *a = ui_window_user(ev->win);
    switch (ev->type) {
    case UI_EV_PAINT: {
        int cw, ch;
        ui_window_size(ev->win, &cw, &ch);
        ui_fill(ev->paint.gc, 0, 0, cw, TOOL_H, ui_color_of(UI_C_SURFACE));
        ui_fill(ev->paint.gc, 0, TOOL_H - 1, cw, 1, ui_color_of(UI_C_BORDER));
        ui_fill(ev->paint.gc, 0, ch - STATUS_H, cw, STATUS_H, ui_color_of(UI_C_SURFACE));
        return 1;
    }
    case UI_EV_COMMAND:
        switch (ev->command.id) {
        case CMD_BACK: go_hist(a, -1); return 1;
        case CMD_FWD: go_hist(a, 1); return 1;
        case CMD_RELOAD:
            if (a->loading) stop(a);
            else if (a->hn) navigate(a, a->hist[a->hpos].url, NAV_RELOAD, 0);
            return 1;
        case CMD_HOME: navigate(a, HOME_URL, NAV_NEW, 0); return 1;
        case CMD_GO: go_typed(a); ui_widget_focus(a->canvas); return 1;
        }
        return 0;
    case UI_EV_KEY: {
        if (!ev->key.down) return 0;
        uint16_t m = ev->key.mods, c = ev->key.code;
        if ((m & MOD_ALT) && c == KEY_LEFT) { go_hist(a, -1); return 1; }
        if ((m & MOD_ALT) && c == KEY_RIGHT) { go_hist(a, 1); return 1; }
        if ((m & MOD_ALT) && c == KEY_HOME) { navigate(a, HOME_URL, NAV_NEW, 0); return 1; }
        if (c == KEY_F5 || ((m & MOD_CTRL) && c == KEY_R)) { win_event(&(struct ui_event){ .type = UI_EV_COMMAND, .win = ev->win, .command = { CMD_RELOAD, 0, 0 } }); return 1; }
        if (c == KEY_ESC) { stop(a); return 1; }
        if (c == KEY_F6 || ((m & MOD_CTRL) && c == KEY_L)) { ui_widget_focus(a->addr); ui_textfield_select_all(a->addr); return 1; }
        return 0;
    }
    case UI_EV_TIMER:
        if (ev->timer.id == TM_LINKS) mark_links(a);
        return 1;
    case UI_EV_RESIZE: {
        int cw, ch;
        ui_window_size(ev->win, &cw, &ch);
        layout_widgets(a, cw, ch);
        struct br_job *j = a->shown;
        int w = canvas_w(a);
        if (a->loading) a->loading->want_w = w;
        if (j && j->page && j->laid_w != w) {
            j->want_w = w;
            if (!j->running && !j->cancel) start(j);
        }
        return 1;
    }
    case UI_EV_OPEN:                        /* a second launch: its URL in a window of its own */
        if (!open_window(ev->open.arg)) klog(KLOG_WARN, "browser: can't open a window");
        return 1;
    case UI_EV_DESTROY:
        job_drop(a->loading);
        job_drop(a->shown);
        for (int i = 0; i < a->hn; i++) kmfree(a->hist[i].url);
        for (int i = 0; i < MAX_APPS; i++) if (apps[i] == a) apps[i] = 0;
        klog(KLOG_INFO, "browser: closed");
        kmfree(a);
        return 1;
    }
    return 0;
}

static struct br_app *open_window(const char *url)
{
    int slot = -1;
    for (int i = 0; i < MAX_APPS; i++) if (!apps[i]) { slot = i; break; }
    if (slot < 0) return 0;
    struct br_app *a = kzalloc(sizeof *a);
    if (!a) return 0;
    a->hover = a->press = -1;
    a->marked_y = -1;
    int sw, sh;
    ui_screen_size(&sw, &sh);
    struct ui_window_desc d;
    memset(&d, 0, sizeof d);
    d.title = "Browser";
    d.x = d.y = UI_POS_CENTER;
    d.w = KMIN(1280, sw - 40);
    d.h = KMIN(880, sh - 140);
    d.min_w = 420;
    d.min_h = 260;
    d.flags = UI_WIN_RESIZABLE;
    d.icon = UI_ICON_BROWSER;
    d.on_event = win_event;
    d.user = a;
    a->win = ui_window_open(&d);
    if (!a->win) { kmfree(a); return 0; }
    int cw, ch;
    ui_window_size(a->win, &cw, &ch);
    a->back = ui_icon_button(a->win, 10, 7, 38, 36, UI_ICON_BACK, "Back", CMD_BACK);
    a->fwd = ui_icon_button(a->win, 52, 7, 38, 36, UI_ICON_FORWARD, "Forward", CMD_FWD);
    a->reload = ui_icon_button(a->win, 94, 7, 38, 36, UI_ICON_RELOAD, "Reload", CMD_RELOAD);
    a->home = ui_icon_button(a->win, 136, 7, 38, 36, UI_ICON_HOME, "Home", CMD_HOME);
    a->addr = ui_textfield(a->win, 180, 7, cw - 192, 36, "", CMD_GO);
    a->canvas = ui_canvas(a->win, 0, TOOL_H, cw, ch - TOOL_H - STATUS_H, UI_CANVAS_VSCROLL | UI_CANVAS_FOCUSABLE, canvas_event, a);
    a->status = ui_label(a->win, 12, ch - STATUS_H, cw - 24, STATUS_H, "Ready", UI_ALIGN_LEFT | UI_VALIGN_MIDDLE);
    if (!a->back || !a->fwd || !a->reload || !a->home || !a->addr || !a->canvas || !a->status) {
        ui_window_close(a->win);
        return 0;
    }
    ui_widget_set_anchor(a->addr, UI_ANCHOR_LEFT | UI_ANCHOR_RIGHT | UI_ANCHOR_TOP);
    ui_widget_set_anchor(a->canvas, UI_ANCHOR_LEFT | UI_ANCHOR_RIGHT | UI_ANCHOR_TOP | UI_ANCHOR_BOTTOM);
    ui_widget_set_anchor(a->status, UI_ANCHOR_LEFT | UI_ANCHOR_RIGHT | UI_ANCHOR_BOTTOM);
    ui_widget_focus(a->canvas);
    apps[slot] = a;
    klog(KLOG_INFO, "browser: open %s", url && *url ? url : HOME_URL);
    navigate(a, url && *url ? url : HOME_URL, NAV_NEW, 0);
    return a;
}

/* ------------------------------------------------------ for the self-tests */
struct br_app *br_app_open(const char *url) { return open_window(url); }
void br_app_navigate(struct br_app *a, const char *url) { navigate(a, url, NAV_NEW, 0); }
void br_app_back(struct br_app *a) { go_hist(a, -1); }
int br_app_busy(struct br_app *a) { return a->loading != 0 || (a->shown && a->shown->running); }
int br_app_task(struct br_app *a) { return a->loading ? a->loading->tid : a->shown && a->shown->running ? a->shown->tid : 0; }
const char *br_app_url(struct br_app *a) { return a->shown ? a->shown->url : ""; }
struct br_page *br_app_page(struct br_app *a) { return a->shown ? a->shown->page : 0; }
void br_app_close(struct br_app *a) { ui_window_close(a->win); }

/* ------------------------------------------------------------------ main */
/* dv-browser [URL]: a window on URL (else the start page).  The session
 * sends a second launch's URL here (X-DeviOS-Instance=window): a new window. */
int main(int argc, char **argv)
{
    ui_scale_draws = 0;                       /* the page is painted pixel by pixel: the compositor enlarges it */
    if (ui_init(argc, argv, "browser")) return 1;
    const char *url = 0;
    for (int i = 1; i < argc; i++) if (argv[i][0] && argv[i][0] != '-') url = argv[i];
    if (!open_window(url)) { klog(KLOG_WARN, "browser: can't open a window"); return 1; }
    return ui_run();
}
