/* app_ui.c -- the toolkit's window backend as the kit links it: user/libdvui/ui_backend_wl.c, not changed
 * but #included, with these additions:
 *  - which keys are down now (app_key, for games), timers of 10 ms at least;
 *  - the toolkit's marks (labels, rows of lists) only in a trial run: a started app's stderr is the system log, and what
 *    somebody notes in his app has no place there;
 *  - `appkit look`: the app runs without a compositor.  A player does the steps through the backend's own functions for
 *    mouse and keys, sends what the app has painted and a line for each widget (ak_look.c reads them).  It touches
 *    nothing outside the app, so it needs no hole in the fence.  Waiting costs no time: the app's clock jumps from
 *    one timer to the next.
 * In this file x and y are the app's own numbers: 0,0 is the top left of the first window's content. */
#include "ui_priv.h"
#include "input.h"
#include "dvsys.h"
#include "dvwl.h"
#include "dvwl_protocols.h"
#include "ui_clip.h"
#include "app_int.h"

int app_kit_looking;
int64_t app_kit_ahead;                           /* ms the app's clock is ahead of the computer's (look) */
uint8_t app_kit_down[KEY_MAX], app_kit_hit[KEY_MAX];     /* held now; went down since the last step of a game */
int app_kit_boxes[2];                            /* the icons of an empty and a ticked box (app_tick_add) */
unsigned app_kit_lists;
int (*app_kit_busy)(void);
int app_kit_box(ui_widget *l, int row)
{
    int i = l && l->type == WT_LIST && row >= 0 && row < l->nrows ? l->rows[row].icon : 0;
    return !i ? 0 : i == app_kit_boxes[1] ? 2 : i == app_kit_boxes[0];
}
uint64_t app_kit_ms(void) { return clock_ms() + (uint64_t)app_kit_ahead; }

static long k_obj[32];                           /* stands for every object of the compositor in a look */
static struct dvwl_obj *k_nobody(void) { return (struct dvwl_obj *)k_obj; }
static int k_marks;
static void k_mark(const char *s);
static uint16_t evdev_to_hid(uint32_t k);
static void keyboard_ev(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a);

static void k_key(uint16_t code, int down)
{
    if (code >= KEY_MAX) return;
    app_kit_down[code] = (uint8_t)down;
    if (down) app_kit_hit[code] = 1;
}
static void pointer_ev(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a);
static void k_after(ui_widget *had, int down);
static ui_widget *k_had(void);
static void k_pointer_ev(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
{
    int left = op == WL_POINTER_EV_BUTTON && a[2].u == 0x110;
    ui_widget *had = left ? k_had() : 0;
    pointer_ev(data, o, op, a);
    if (left) k_after(had, a[3].u == WL_POINTER_BUTTON_STATE_PRESSED);
}
static void k_keyboard_ev(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
{
    if (op == WL_KEYBOARD_EV_KEY) k_key(evdev_to_hid(a[2].u), a[3].u != WL_KEYBOARD_KEY_STATE_RELEASED);
    if (op == WL_KEYBOARD_EV_LEAVE) memset(app_kit_down, 0, sizeof app_kit_down);
    keyboard_ev(data, o, op, a);
}

#define clock_ms app_kit_ms
#define klog(level, fmt, s) k_mark(s)
#define dvwl_send(o, ...) (app_kit_looking ? k_nobody() : (dvwl_send)(o, __VA_ARGS__))
#define dvwl_forget(o) do { if (!app_kit_looking) (dvwl_forget)(o); } while (0)
#define dvwl_set_dispatch(o, fn, data) do { if (!app_kit_looking) (dvwl_set_dispatch)(o, (fn) == keyboard_ev ? k_keyboard_ev : (fn) == pointer_ev ? k_pointer_ev : (fn), data); } while (0)
#define ui_init k_wl_init
#define ui_run k_wl_run
#define ui_notify k_wl_notify
#define ui_timer_start k_wl_timer
#define desktop_iterate k_wl_iterate
#include "ui_backend_wl.c"
#undef clock_ms
#undef klog
#undef dvwl_send
#undef dvwl_forget
#undef dvwl_set_dispatch
#undef ui_init
#undef ui_run
#undef ui_notify
#undef ui_timer_start
#undef desktop_iterate

/* What the toolkit does not do by itself when the left button goes down or up; `had`: who had the keyboard before.
 * A click on the box of a row (app_tick_add) turns it.  A field with nothing but a number in it is selected whole by the
 * click that gives it the keyboard: the next digit takes the place of the old number; a second click sets the cursor. */
static ui_widget *k_had(void) { struct ui_window *w = ptr_window(); return w ? w->focus : 0; }
static unsigned k_lists;
static int k_dist(int a, int b) { return a > b ? a - b : b - a; }
static size_t strspn_blank(const char *s) { size_t n = 0; while (s[n] == ' ' || s[n] == '\n') n++; return n; }
static size_t strspn_number(const char *s) { size_t n = 0; while (s[n] && strchr("0123456789.,:-", s[n])) n++; return n; }
void app_kit_number(ui_widget *f) { if (f->sel == f->cur && f->tlen && f->tlen < 13 && !f->text[strspn_number(f->text)]) ui_textfield_select_all(f); }
static void k_after(ui_widget *had, int down)
{
    static ui_widget *fresh;
    struct ui_window *w = ptr_window();
    ui_widget *f = w ? w->focus : 0;
    if (down) fresh = f && f != had && f->type == WT_TEXTFIELD ? f : 0;
    if (down && f && f->type == WT_LIST && k_lists == app_kit_lists) {
        int x = ptr_x - w->x - f->x, y = ptr_y - w->y - wm_content_top(w) - f->y - 2, row = f->top + y / 28;
        if (x >= 4 && x < 34 && y >= 0 && y < f->h - 4 && app_kit_box(f, row)) {
            struct ui_event ev = { .type = UI_EV_COMMAND };
            ev.widget = f;
            ev.command.id = f->command;
            ev.command.value = row;
            ev.command.text = f->rows[row].text;
            wm_send(w, &ev);
        }
    } else if (!down && fresh) {
        if (f == fresh) app_kit_number(f);
        fresh = 0;
    }
    k_lists = app_kit_lists;
}

int ui_timer_start(ui_window *h, int id, uint32_t ms, int repeat) { return k_wl_timer(h, id, ms < 10 ? 10 : ms, repeat); }

/* a picture goes to appkit as a file in the folder the app starts in, its own: a pipe takes seconds for a large window */
static int k_sent;
static int k_picture(const struct image *p)
{
    int fd = dv_open(".picture", DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC, 0600);
    k_sent = fd >= 0;
    for (int y = 0; k_sent && y < p->h; ) {
        int rows = p->stride == p->w ? KMIN(p->h - y, 64) : 1;
        size_t n = (size_t)p->w * 4 * (size_t)rows;
        k_sent = dv_write(fd, p->px + (size_t)y * (size_t)p->stride, n) == (long)n;
        y += rows;
    }
    if (fd >= 0) dv_close(fd);
    return k_sent;
}

/* ------------------------------------------------------------------ what the player says and sees */
#define TITLE 30                                 /* the strip with the title over a dialog in the picture */
static const char *k_at = "";                    /* the steps that are left, a line each */
static int k_over, k_rounds, k_no;
static struct ent { char label[64]; int x, y, w, h; } k_ents[64];       /* what the open menus have */
static int k_nent;

static void k_out(const void *p, size_t n)
{
    const char *s = p;
    while (n) {
        long r = dv_write(1, s, n);
        if (r == -EINTR) continue;
        if (r <= 0) dv_exit_group(1);
        s += r;
        n -= (size_t)r;
    }
}
void app_kit_say(const char *fmt, ...)           /* a line for appkit look: it begins with a byte no app prints */
{
    char b[900];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    int n = 1 + kvsnprintf(b + 1, sizeof b - 2, fmt, ap);
    __builtin_va_end(ap);
    if (n > (int)sizeof b - 2) n = (int)sizeof b - 2;
    b[0] = 2;
    for (int i = 1; i < n; i++) if ((unsigned char)b[i] < 32) b[i] = ' ';
    b[n++] = '\n';
    k_out(b, (size_t)n);
}

static void k_mark(const char *s)
{
    if (app_kit_looking && !strncmp(s, "ui: menu \"", 10)) {        /* ui: menu "TITLE" "LABEL" x,y,w,h */
        const char *a = strchr(s + 10, '"'), *e = strrchr(s, '"');
        if (a && e > a + 3) {
            struct ent t;
            char *q;
            int n = 0;
            strlcpy(t.label, a + 3, KMIN(sizeof t.label, (size_t)(e - a - 2)));
            t.x = (int)kstrtol(e + 2, &q, 10);
            t.y = (int)kstrtol(q + 1, &q, 10);
            t.w = (int)kstrtol(q + 1, &q, 10);
            t.h = (int)kstrtol(q + 1, &q, 10);
            for (int i = 0; i < k_nent; i++) {           /* an entry that lay here was a menu's that is closed */
                struct ent *o = &k_ents[i];
                if (o->x >= t.x + t.w || t.x >= o->x + o->w || o->y >= t.y + t.h || t.y >= o->y + o->h) k_ents[n++] = *o;
            }
            if (n < 64) k_ents[n++] = t;
            k_nent = n;
        }
    }
    if (k_marks) {                                       /* one line, also when the app's text is more than one */
        char b[600];
        strlcpy(b, s, sizeof b);
        for (char *p = b; *p; p++) if (*p == '\n') *p = ' ';
        klog(KLOG_INFO, "%s", b);
    }
}

void ui_notify(const char *title, const char *body, int icon)
{
    if (!app_kit_looking) { k_wl_notify(title, body, icon); return; }
    app_kit_say("notify \"%s\" \"%s\"", title ? title : "", body ? body : "");
}

/* ------------------------------------------------------------------ the app's time */
static void k_due(void)                          /* what the loop does between two waits, without the compositor */
{
    dv_mutex_unlock(&ui_mu);                     /* a thread of the app may be waiting for the toolkit */
    dv_mutex_lock(&ui_mu);
    for (int i = 0; i < LAYER_MAX; i++) if (layers[i].used) surfs[i].configured = 1;
    post_run();
    key_repeat_tick();
    wm_tick();
}
static int k_dirty(void) { for (int i = 0; i < WIN_MAX; i++) if (win_needs_paint(&wins[i])) return 1; return 0; }
static void k_paint(void)
{
    for (int i = 0; i < WIN_MAX; i++) if (win_needs_paint(&wins[i])) paint_window(&wins[i]);
    for (int i = 0; i < LAYER_MAX; i++) surfs[i].ndmg = 0;
}
static int k_gone(void) { return quit_req || !wm_win_count(); }

static void k_spend_at(int ms, uint64_t gap)            /* gap: ms between two pictures */
{
    uint64_t end = app_kit_ms() + (uint64_t)ms, next = 0, r0 = dv_mono_ns();
    for (;;) {
        k_due();
        if (k_gone()) return;
        uint64_t now = app_kit_ms();
        if (now >= next && k_dirty()) {
            k_paint();
            if (dv_mono_ns() - r0 > 1500000000ull) gap = (uint64_t)ms / 8 + 16;      /* slow to draw: a few more only */
            next = now + gap;
            now = app_kit_ms();
        }
        if (now >= end) break;
        uint64_t to = end;
        int t = wm_next_timer_ms();
        if (t >= 0 && now + (uint64_t)t < to) to = now + (uint64_t)t;
        if (rep_code && focus_win && rep_next < to) to = rep_next;
        if (k_dirty() && next < to) to = next;
        if (to > now) app_kit_ahead += (int64_t)(to - now);
    }
    if (k_dirty()) k_paint();
}
static void k_spend(int ms) { k_spend_at(ms, ms > 3200 ? (uint64_t)ms / 200 : 16); }    /* each 16 ms as on the screen; 200 in a long wait */

/* What the app fetches from the internet comes in real time: a look waits for it, 9 s at most for each step and 14 s in all, and says so now and
 * then (ak_look.c takes silence for a loop without end). */
static void k_internet(void)
{
    static uint64_t used;
    uint64_t t0 = clock_ms(), said = t0, now = t0;
    if (!app_kit_busy || !app_kit_busy()) return;
    while (app_kit_busy() && !k_gone() && now - t0 < 9000 && used + now - t0 < 14000) {
        if (now - said > 1000) { said = now; app_kit_say("waits"); }
        dv_sleep_ms(10);
        k_due();
        now = clock_ms();
    }
    used += now - t0;
    if (!k_gone()) k_spend(120);
}

/* The step wait.  A long one goes in parts of ten minutes until it has cost two seconds of work; what is left then passes at one
 * stroke, as for a computer that was asleep, all but its last minute. */
static void k_wait(int64_t ms)
{
    uint64_t t0 = dv_mono_ns(), gap = ms > 3200 ? (uint64_t)ms / 200 : 16;
    for (; ms > 600000 && !k_gone(); ms -= 600000) {
        if (dv_mono_ns() - t0 > 2000000000ull) { app_kit_ahead += ms - 60000; ms = 60000; break; }
        k_spend_at(600000, gap);
    }
    if (!k_gone()) k_spend_at((int)ms, gap);
}
static int64_t k_time(const char *s)            /* "1500", "90 s", "10 minutes", "1 day" in ms; -1: it is no time */
{
    char *u;
    int64_t n = kstrtol(s, &u, 10), of = 1;
    if (u == s || n < 0 || n > 2000000000) return -1;
    while (*u == ' ') u++;
    if (*u && strcasecmp(u, "ms") && strncasecmp(u, "milli", 5)) {
        char c = (char)k_tolower(*u);
        of = c == 's' ? 1000 : c == 'm' ? 60000 : c == 'h' ? 3600000 : c == 'd' ? 86400000 : c == 'w' ? 604800000 : -1;
    }
    return of < 0 ? -1 : KMIN(n * of, (int64_t)315360000000);
}

/* ------------------------------------------------------------------ places */
static struct ui_window *k_front(void) { struct ui_window *w = wm_focused(); return w ? w : wm_win_by_index(wm_win_count() - 1); }

/* where the content of w stands: the first window at 0,0, the others in the middle of it */
static void k_place(struct ui_window *w, int *x, int *y)
{
    struct ui_window *m = wm_win_by_index(0);
    *x = *y = 0;
    if (!m || w == m) return;
    *x = (m->cw - w->cw) / 2;
    *y = (m->ch - w->ch) / 2;
}
static struct ui_window *k_root(struct ui_layer *l) { while (l && l->kind != LK_WINDOW) l = SURF(l)->parent; return l ? l->owner : 0; }

/* a point of w's content, or of a menu (its own numbers are the virtual screen's), under the pointer */
static void k_point(struct ui_layer *l, int vx, int vy)
{
    ptr_layer = l;
    ptr_x = vx;
    ptr_y = vy;
    if (l->kind == LK_WINDOW) input_win = l->owner;
    mouse_input(0, 0, 0, 1);
}
static void k_button(int down)
{
    ui_widget *had = k_had();
    if (down) ptr_btn |= INPUT_BTN_LEFT;
    else ptr_btn &= (uint8_t)~INPUT_BTN_LEFT;
    mouse_input(0, 0, INPUT_BTN_LEFT, 0);
    k_after(had, down);
}
static void k_press(struct ui_layer *l, int vx, int vy, int twice)
{
    uint64_t since = app_kit_ms() - last_click_t;
    if (since < 500) k_spend((int)(500 - since));       /* two clicks one after the other are no double click */
    if (!l->used) return;
    for (int i = 0; i <= twice; i++) {
        k_point(l, vx, vy);
        k_spend(20);
        k_button(1);
        k_spend(60);
        k_button(0);
        if (!l->used) break;
    }
}
static void k_press_in(struct ui_window *w, int cx, int cy, int twice) { if (w->L) k_press(w->L, w->x + cx, w->y + wm_content_top(w) + cy, twice); }

static struct ui_layer *k_menu_at(int vx, int vy)
{
    for (int i = LAYER_MAX - 1; i >= 0; i--) {
        struct ui_layer *l = &layers[i];
        if (l->used && l->kind == LK_MENU && vx >= l->x && vy >= l->y && vx < l->x + l->w && vy < l->y + l->h) return l;
    }
    return 0;
}

static int k_xy(int x, int y, int x2, int y2, int kind)     /* kind 0 click, 1 double click, 2 drag to x2,y2; 0: nothing there */
{
    int px, py;
    for (int i = 0; i < LAYER_MAX && kind < 2; i++) {
        struct ui_layer *l = &layers[i];
        struct ui_window *w = l->used && l->kind == LK_MENU ? k_root(l) : 0;
        if (!w) continue;
        k_place(w, &px, &py);
        int vx = x - px, vy = y - py + w->mb_h;
        if (vx >= l->x && vy >= l->y && vx < l->x + l->w && vy < l->y + l->h) { k_press(l, vx, vy, 0); return 1; }
    }
    struct ui_window *f = k_front();
    for (int i = wm_win_count(); i >= 0; i--) {
        struct ui_window *w = i == wm_win_count() ? f : wm_win_by_index(i);
        if (!w || !w->L || (i < wm_win_count() && w == f)) continue;
        k_place(w, &px, &py);
        if (x < px || y < py - w->mb_h || x >= px + w->cw || y >= py + w->ch) continue;
        if (kind < 2) { k_press_in(w, x - px, y - py, kind); return 1; }
        struct ui_layer *l = w->L;
        int top = w->y + wm_content_top(w);
        k_point(l, w->x + x - px, top + y - py);
        k_spend(20);
        k_button(1);
        for (int k = 1; k <= 12 && l->used; k++) { k_spend(16); if (l->used) k_point(l, w->x + x - px + (x2 - x) * k / 12, top + y - py + (y2 - y) * k / 12); }
        k_spend(20);
        k_button(0);
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ what stands on a canvas */
/* The app is asked to paint its canvas once more, on a paper with an edge around it.  The texts it draws are written down,
 * and what lands in the edge is cut off in the window. */
#define EDGE 160
#define NOT_PAINTED 0x01FE02FDu
static struct drawn { struct ui_window *win; const ui_widget *on; struct ui_rect r; char s[72]; } k_texts[120];     /* on a canvas, 0: on the window itself; r in the window's numbers */
static int k_ntexts;
static ui_widget *k_asked;
static struct ui_window *k_asked_win;
static uint32_t *k_paper;

static void k_warn(const char *fmt, ...);
static int k_told(const char *s);
static const char *k_q(const char *s);

static void k_text_seen(ui_gc *g, int x, int y, int w, int h, const char *s, int n)
{
    struct drawn *t = &k_texts[k_ntexts];
    int m = KMIN(n, (int)sizeof t->s - 1);
    if (g->px != k_paper || k_ntexts == (int)KARRAY_SIZE(k_texts)) return;     /* (or it goes on a picture of the app's own) */
    while (m < n && m > 0 && (s[m] & 0xC0) == 0x80) m--;
    memcpy(t->s, s, (size_t)KMAX(m, 0));
    t->s[KMAX(m, 0)] = 0;
    if (!t->s[strspn_blank(t->s)]) return;
    t->win = k_asked_win;
    t->on = k_asked;
    t->r = (struct ui_rect){ (k_asked ? k_asked->x : 0) + g->ox + x - EDGE, (k_asked ? k_asked->y : 0) + g->oy + y - EDGE, w, h };
    int mx = t->r.x + w / 2, my = t->r.y + h / 2;
    for (ui_widget *c = k_asked ? 0 : k_asked_win->widgets; c; c = c->next)       /* on the window, but a canvas lies over it */
        if (c->type == WT_CANVAS && c->visible && mx >= c->x && my >= c->y && mx < c->x + c->w && my < c->y + c->h) return;
    for (int i = 0; i < k_ntexts; i++)                   /* a shadow */
        if (k_texts[i].on == t->on && k_texts[i].win == t->win && !strcmp(k_texts[i].s, t->s) && k_dist(k_texts[i].r.x, t->r.x) < 4 && k_dist(k_texts[i].r.y, t->r.y) < 4) return;
    k_ntexts++;
}

static void k_probe(struct ui_window *win, ui_widget *wd, int edges)      /* wd: a canvas, 0: what the window's own handler paints */
{
    int vw = win->cw, vh = win->ch, from = k_ntexts, told = 0;
    if (wd) ui_canvas_size(wd, &vw, &vh);
    int W = vw + 2 * EDGE, H = vh + 2 * EDGE, x0 = 0, y0 = 0, x1 = vw, y1 = vh, sx = wd ? wd->sx : 0, sy = wd ? wd->sy : 0;
    if (vw < 1 || vh < 1 || !(k_paper = kmalloc((size_t)W * (size_t)H * 4))) return;
    if (wd && (wd->ext_w > vw || wd->ext_h > vh)) edges = 0;       /* it can be scrolled */
    for (int i = 0; i < W * H; i++) k_paper[i] = NOT_PAINTED;
    ui_gc g;
    gfx_gc_init(&g, k_paper, W, W, H, 0);
    g.ox = EDGE - sx;
    g.oy = EDGE - sy;
    struct ui_event ev = { .type = UI_EV_PAINT };
    ev.win = wm_handle(win);
    ev.widget = wd;
    ev.paint.gc = &g;
    ev.paint.x = sx;
    ev.paint.y = sy;
    ev.paint.w = vw;
    ev.paint.h = vh;
    k_asked = wd;
    k_asked_win = win;
    app_kit_text = k_text_seen;
    if (wd) wd->on_event(&ev);
    else wm_send(win, &ev);
    app_kit_text = 0;
    const char *on = wd ? "canvas" : "window";
    for (int i = from; edges && i < k_ntexts; i++) {
        struct ui_rect r = k_texts[i].r;
        r.x -= wd ? wd->x : 0;
        r.y -= wd ? wd->y : 0;
        if (r.x >= -2 && r.y >= -2 && r.x + r.w <= vw + 2 && r.y + r.h <= vh + 3) continue;
        k_warn("the text \"%.40s\" drawn on the %s is cut off: it goes from %d,%d to %d,%d, the %s is %d wide and %d high", k_texts[i].s, on, r.x, r.y, r.x + r.w, r.y + r.h, on, vw, vh);
        told = 1;
    }
    uint32_t back = k_paper[EDGE * W + EDGE];            /* an app may fill more than its canvas with the background */
    for (int y = 0; edges && y < H; y++)
        for (int x = 0; x < W; x++) {
            uint32_t c = k_paper[y * W + x];
            if (y >= EDGE && y < EDGE + vh && x >= EDGE && x < EDGE + vw) { x = EDGE + vw - 1; continue; }
            if (c == NOT_PAINTED || c == back) continue;
            x0 = KMIN(x0, x - EDGE);
            y0 = KMIN(y0, y - EDGE);
            x1 = KMAX(x1, x - EDGE + 1);
            y1 = KMAX(y1, y - EDGE + 1);
        }
    if (edges && !told && (x0 < -4 || y0 < -4 || x1 > vw + 4 || y1 > vh + 4) && !k_told("edge"))
        app_kit_say("note a part of the drawing is not seen: it goes from %d,%d to %d,%d, the %s is only %d wide and %d high; if that is not meant, make the %s larger", x0, y0, x1, y1, on, vw, vh, wd ? "canvas and the window" : "window");
    kmfree(k_paper);
    k_paper = 0;
}
static void k_ask(int edges)
{
    k_ntexts = 0;
    for (int i = 0; i < wm_win_count(); i++) {
        struct ui_window *w = wm_win_by_index(i);
        k_probe(w, 0, edges);
        for (ui_widget *wd = w->widgets; wd; wd = wd->next)
            if (wd->type == WT_CANVAS && wd->visible && wd->on_event) k_probe(w, wd, edges);
    }
}

/* ------------------------------------------------------------------ labels */
static const char *k_kind(ui_widget *wd)
{
    static const char *const n[] = { "", "label", "button", "button", "field", "checkbox", "slider", "dropdown", "list", "progress", "tabs", "group", "image", "canvas" };
    return n[wd->type];
}

/* a widget without a text of its own is called by the label left of it or above it */
static const char *k_caption(ui_widget *wd)
{
    const char *best = "";
    int d = 1 << 30;
    for (ui_widget *l = wd->win->widgets; l; l = l->next) {
        if (l->type != WT_LABEL || !l->visible || !l->text || !l->text[0] || l->flags & 0x10000) continue;     /* no headline */
        int tw = KMIN(l->w, ui_text_width(ui_font(UI_FONT_BODY), l->text, -1)), my = l->y + l->h / 2, k = 1 << 30;
        if (my >= wd->y - 4 && my <= wd->y + wd->h + 4 && l->x + tw <= wd->x + 8) k = KMIN(wd->x - l->x - tw, KMAX(wd->x - l->x - l->w, 0) * 2);
        else if (l->y + l->h <= wd->y + 6 && l->x < wd->x + wd->w && l->x + tw > wd->x) k = (wd->y - l->y - l->h) * 8;
        if (k < d && k < 120) { d = k; best = l->text; }
    }
    return best;
}
static const char *k_label(ui_widget *wd)
{
    if (wd->type == WT_ICONBTN) return wd->tip ? wd->tip : "";
    if (wd->type == WT_TEXTFIELD || wd->type == WT_SLIDER || wd->type == WT_DROPDOWN || wd->type == WT_LIST || wd->type == WT_PROGRESS) return k_caption(wd);
    return wd->text ? wd->text : "";
}

/* how well a label answers to what a step says: 0 not at all, 5 the same */
static int k_same(const char *have, const char *want)
{
    char a[80], b[80], *o[2] = { a, b };
    const char *in[2] = { have, want };
    if (!have || !have[0]) return 0;
    if (!strcmp(have, want)) return 5;
    for (int i = 0; i < 2; i++) {
        while (*in[i] == ' ') in[i]++;
        strlcpy(o[i], in[i], 80);
        char *t = strchr(o[i], '\t');
        if (t) *t = 0;
        size_t n = strlen(o[i]);
        while (n > 1 && (o[i][n - 1] == ' ' || o[i][n - 1] == ':' || o[i][n - 1] == '.')) o[i][--n] = 0;
    }
    size_t l = strlen(b);
    if (!l) return 0;
    if (!strcmp(a, b)) return 4;
    if (!strcasecmp(a, b)) return 3;
    if (l > 1 && !strncasecmp(a, b, l)) return 2;
    if (l > 2) for (const char *p = a; *p; p++) if (!strncasecmp(p, b, l)) return 1;
    return 0;
}

static int k_bar_x(struct ui_window *w, int k, int *tw)     /* ui_menu.c's places of the titles */
{
    int x = 6;
    for (int i = 0; i < w->nmenus; i++) {
        *tw = ui_text_width(ui_font(UI_FONT_BODY), w->menus[i].title, -1) + 24;
        if (i == k) break;
        x += *tw;
    }
    return x;
}
static int k_tab_x(ui_widget *wd, int k, int *tw)
{
    int x = wd->x;
    for (int i = 0; i < wd->nitems; i++) {
        *tw = ui_text_width(ui_font(UI_FONT_BODY), wd->items[i], -1) + 32;
        if (i == k) break;
        x += *tw;
    }
    return x;
}

static int k_entry(const char *want, int least)             /* an entry of an open menu */
{
    int best = least - 1, at = -1;
    if (!ui_menu_open_any()) return 0;
    for (int i = 0; i < k_nent; i++) {
        int s = k_same(k_ents[i].label, want);
        if (s > best && s && k_menu_at(k_ents[i].x + 4, k_ents[i].y + 4)) { best = s; at = i; }
    }
    if (at < 0) return 0;
    struct ent t = k_ents[at];
    k_press(k_menu_at(t.x + 4, t.y + 4), t.x + t.w / 2, t.y + t.h / 2, 0);
    return 1;
}

/* the best match in w: *wd (0: a menu of the menu bar, *sub its number, *item its entry or -1), *sub: a tab, a row, an entry */
static int k_search(struct ui_window *w, const char *want, ui_widget **wd, int *sub, int *item)
{
    int best = 0;
    for (ui_widget *q = w->widgets; q; q = q->next) {
        int n = q->type == WT_TABS || q->type == WT_DROPDOWN ? q->nitems : q->type == WT_LIST ? q->nrows : 0;
        if (!q->visible || q->type == WT_PROGRESS) continue;
        int s = k_same(k_label(q), want) * 10;
        if (s && q->type != WT_LABEL && q->type != WT_GROUP) s += q->enabled ? 5 : 2;
        if (s > best) { best = s; *wd = q; *sub = -1; }
        for (int i = 0; i < n; i++) {
            s = k_same(q->type == WT_LIST ? q->rows[i].text : q->items[i], want) * 10;
            if (s) s += q->type == WT_DROPDOWN ? 3 : 4;
            if (s > best) { best = s; *wd = q; *sub = i; }
        }
    }
    for (int i = 0; i < w->nmenus; i++) {
        int s = k_same(w->menus[i].title, want) * 10 + 4;
        if (s > 10 && s > best) { best = s; *wd = 0; *sub = i; *item = -1; }
        for (int k = 0; k < w->menus[i].n; k++) {
            s = w->menus[i].items[k].label ? k_same(w->menus[i].items[k].label, want) * 10 + 1 : 0;
            if (s > 10 && s > best) { best = s; *wd = 0; *sub = i; *item = k; }
        }
    }
    return best;
}

/* clicks what is called `want`; 0, or why not in err */
static int k_click(const char *want, int twice, char *err, size_t cap)
{
    ui_widget *wd = 0, *o;
    int sub = -1, item = -1, tw = 0;
    struct ui_window *w = k_front();
    if (k_entry(want, 1)) return 0;
    if (!w) { strlcpy(err, "there is no window", cap); return -1; }
    int s = k_search(w, want, &wd, &sub, &item);
    if (!s && !(w->flags & UI_WIN_MODAL)) for (int i = 0; !s && i < wm_win_count(); i++) s = k_search(w = wm_win_by_index(i), want, &wd, &sub, &item);
    if (!s) {                                            /* "field", "the list": by its kind, when there is only one of them */
        const char *q = !strncasecmp(want, "the ", 4) ? want + 4 : want;
        int many = 0;
        if (!strncasecmp(q, "text ", 5) || !strncasecmp(q, "text-", 5)) q += 5;
        for (o = (w = k_front())->widgets; o; o = o->next) if (o->visible && o->type != WT_LABEL && (!strcasecmp(k_kind(o), q) || (o->type == WT_TEXTFIELD && !strcasecmp(q, "textfield")))) { many++; wd = o; }
        s = many == 1;
        if (many > 1) { ksnprintf(err, cap, "there are %d of the kind \"%s\": give x and y", many, q); return -1; }
    }
    if (!s) {                                            /* a text the app has drawn itself */
        int at = -1, best = 1;
        k_ask(0);
        for (int i = 0; i < k_ntexts; i++) { int t = k_same(k_texts[i].s, want); if (t > best) { best = t; at = i; } }
        if (at >= 0) { struct ui_rect r = k_texts[at].r; k_press_in(k_texts[at].win, r.x + r.w / 2, r.y + r.h / 2, twice); return 0; }
    }
    if (!s) {
        size_t n = (size_t)ksnprintf(err, cap, "there is no \"%s\"; there is:", want);
        for (int i = 0; i < w->nmenus && n + 40 < cap; i++) n += (size_t)ksnprintf(err + n, cap - n, " \"%s\"", w->menus[i].title);
        for (wd = w->widgets; wd && n + 90 < cap; wd = wd->next)
            if (wd->visible && wd->type != WT_LABEL && wd->type != WT_GROUP && wd->type != WT_TABS)
                n += (size_t)(k_label(wd)[0] ? ksnprintf(err + n, cap - n, " \"%.60s\"", k_label(wd)) : ksnprintf(err + n, cap - n, " a %s at %d %d", k_kind(wd), wd->x + wd->w / 2, wd->y + wd->h / 2));
        if (err[n - 1] == ':') strlcat(err, " nothing with a label, give x and y", cap);
        return -1;
    }
    if (!wd) {
        int x = k_bar_x(w, sub, &tw);
        k_press_in(w, x + tw / 2, -w->mb_h / 2, 0);
        if (item < 0) return 0;
        k_spend(150);
        if (k_entry(want, 1)) return 0;
        ksnprintf(err, cap, "the menu entry \"%s\" cannot be reached", want);
        return -1;
    }
    if (wd->type == WT_LABEL || wd->type == WT_GROUP) {     /* its field: the nearest one right of it or below */
        ui_widget *best = 0;
        for (o = w->widgets; o; o = o->next)
            if (o->visible && o->type != WT_LABEL && o->type != WT_GROUP && !strcmp(k_label(o), wd->text ? wd->text : "") && o->type != WT_PROGRESS) { best = o; break; }
        if (!best) { ksnprintf(err, cap, "\"%s\" is only a text: a click does nothing there", want); return -1; }
        wd = best;
        sub = -1;
    }
    if (!wd->enabled) { ksnprintf(err, cap, "the %s \"%s\" is grey now: it takes no click", k_kind(wd), want); return -1; }
    int x = wd->x + wd->w / 2, y = wd->y + wd->h / 2;
    if (wd->type == WT_CHECKBOX) x = wd->x + 10;
    if (wd->type == WT_TEXTFIELD) x = wd->x + KMIN(wd->w / 2, 24);
    if (wd->type == WT_TABS && sub >= 0) { x = k_tab_x(wd, sub, &tw); x += tw / 2; }
    if (wd->type == WT_LIST && sub >= 0) {
        int vis = KMAX((wd->h - 4) / 28, 1);
        if (sub < wd->top || sub >= wd->top + vis) { wd->top = KCLAMP(sub - vis / 2, 0, KMAX(wd->nrows - vis, 0)); ui_widget_invalidate(wd); }
        x = wd->x + (app_kit_box(wd, sub) ? 20 : KMIN(wd->w / 2, 40));       /* the row's box, or its text */
        y = wd->y + 2 + (sub - wd->top) * 28 + 14;
    }
    k_press_in(w, x, y, twice);
    if (wd->type == WT_DROPDOWN && sub >= 0 && wd->value != sub) {
        k_spend(150);
        if (!k_entry(want, 1)) { ksnprintf(err, cap, "the entry \"%s\" cannot be reached", want); return -1; }
    }
    return 0;
}

/* ------------------------------------------------------------------ keys */
static const struct { const char *n; uint16_t code; } k_names[] = {
    { "left", KEY_LEFT }, { "right", KEY_RIGHT }, { "up", KEY_UP }, { "down", KEY_DOWN }, { "space", KEY_SPACE }, { "enter", KEY_ENTER }, { "return", KEY_ENTER },
    { "tab", KEY_TAB }, { "esc", KEY_ESC }, { "escape", KEY_ESC }, { "backspace", KEY_BACKSPACE }, { "delete", KEY_DELETE }, { "del", KEY_DELETE }, { "home", KEY_HOME },
    { "end", KEY_END }, { "pageup", KEY_PAGEUP }, { "pagedown", KEY_PAGEDOWN }, { "insert", KEY_INSERT }, { "plus", KEY_KPPLUS }, { "minus", KEY_MINUS },
    { "shift", KEY_LEFTSHIFT }, { "ctrl", KEY_LEFTCTRL }, { "alt", KEY_LEFTALT } };

static int k_char(uint32_t c, uint16_t *mods)               /* the key of the US table that types c, 0: none */
{
    for (int i = 0; c && c < 127 && us_plain[i]; i++) {
        if ((uint8_t)us_plain[i] == c) return KEY_A + i;
        if ((uint8_t)us_shift[i] == c) { *mods |= MOD_LSHIFT; return KEY_A + i; }
    }
    return 0;
}

static uint16_t k_code(const char *name, uint16_t *mods)    /* "left", "a", "ctrl+s", "KEY_LEFT", "f5" */
{
    char b[32], *s = b;
    strlcpy(b, name, sizeof b);
    for (char *p = b; *p; p++) if (p[1]) *p = (char)k_tolower(*p);
    if (!b[1]) b[0] = (char)b[0]; else b[strlen(b) - 1] = (char)k_tolower(b[strlen(b) - 1]);
    if (!strncmp(s, "key_", 4)) s += 4;
    for (;;) {
        char *p = strchr(s, '+');
        if (!p || p == s || !p[1]) break;
        *p = 0;
        if (!strcmp(s, "ctrl") || !strcmp(s, "control")) *mods |= MOD_LCTRL;
        else if (!strcmp(s, "shift")) *mods |= MOD_LSHIFT;
        else if (!strcmp(s, "alt")) *mods |= MOD_LALT;
        else return 0;
        s = p + 1;
    }
    if (!s[1]) return (uint16_t)k_char((uint8_t)s[0], mods);
    if (s[0] == 'f' && k_isdigit(s[1])) { int n = (int)kstrtol(s + 1, 0, 10); return n >= 1 && n <= 12 ? (uint16_t)(KEY_F1 + n - 1) : 0; }
    for (size_t i = 0; i < KARRAY_SIZE(k_names); i++) if (!strcmp(k_names[i].n, s)) return k_names[i].code;
    return 0;
}

static void k_stroke(uint16_t code, uint16_t mods, int ms)
{
    uint16_t was = kmods;
    kmods = was | mods;
    if (mods & MOD_LSHIFT) k_key(KEY_LEFTSHIFT, 1);
    if (mods & MOD_LCTRL) k_key(KEY_LEFTCTRL, 1);
    k_key(code, 1);
    if (ms > 100) { rep_code = code; rep_next = app_kit_ms() + (uint64_t)rep_delay; }        /* held: it repeats as a real one */
    key_emit(code, 1, 0);
    k_spend(ms);
    rep_code = 0;
    k_key(code, 0);
    key_emit(code, 0, 0);
    k_key(KEY_LEFTSHIFT, 0);
    k_key(KEY_LEFTCTRL, 0);
    kmods = was;
}

static void k_type(const char *s)
{
    size_t n = strlen(s);
    struct ui_window *w = wm_focused();
    int fields = 0;
    for (ui_widget *wd = w ? w->widgets : 0; wd; wd = wd->next) fields += wd->type == WT_TEXTFIELD && wd->visible;
    if (w && w->focus && (w->focus->type == WT_TEXTFIELD || w->focus->type == WT_CANVAS)) fields = 0;
    while (n) {
        uint32_t c;
        int l = utf8_decode(s, n, &c);
        if (l < 1) break;
        s += l;
        n -= (size_t)l;
        uint16_t mods = 0, code = (uint16_t)k_char(c, &mods);
        if (code) { k_stroke(code, mods, 16); continue; }
        struct input_key k;                                 /* a letter the US keyboard does not have */
        memset(&k, 0, sizeof k);
        k.down = 1;
        k.ch = c;
        key_event(&k);
        k_spend(16);
    }
    w = wm_focused();
    if (fields > 1 && !(w && w->focus && w->focus->type == WT_TEXTFIELD))      /* (app_kit.c gives the first letters to a field) */
        app_kit_say("note step %d typed while no field had the keyboard: click the field first, or give it the keyboard with ui_widget_focus(field)", k_no);
}

/* ------------------------------------------------------------------ the picture and the widgets */
static int k_told(const char *s)                 /* each remark once */
{
    static uint32_t seen[64];
    static int n;
    uint32_t h = 5381;
    for (; *s; s++) h = h * 33 + (uint8_t)*s;
    for (int i = 0; i < n; i++) if (seen[i] == h) return 1;
    if (n < 64) seen[n++] = h;
    return 0;
}
static void k_warn(const char *fmt, ...)
{
    char b[400];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvsnprintf(b, sizeof b, fmt, ap);
    __builtin_va_end(ap);
    if (!k_told(b)) app_kit_say("warning %s", b);
}

/* mistakes in the layout that a reader of numbers does not see */
static void k_layout(struct ui_window *w)
{
    for (ui_widget *a = w->widgets; a; a = a->next) {
        const char *l = k_label(a);
        if (!a->visible || a->type == WT_IMAGE) continue;
        for (int i = 0; a->type == WT_LIST && i < a->nrows; i++)
            if (strchr(a->rows[i].text, '\n')) { k_warn("the row \"%.60s\" has a line break in its text, so more than one line of a file or a field got into it: cut each line off at its \\n", k_q(a->rows[i].text)); break; }
        if (a->x < 0 || a->y < 0 || a->x + a->w > w->cw + 1 || a->y + a->h > w->ch + 1)
            k_warn("the %s \"%.40s\" is not all in the window: it goes from %d,%d to %d,%d, the window is %d wide and %d high", k_kind(a), l, a->x, a->y, a->x + a->w, a->y + a->h, w->cw, w->ch);
        if (a->type == WT_LABEL && a->text && a->text[0]) {
            const struct font *f = app_kit_label_font(a);
            int tw = ui_text_width(f, a->text, -1);
            struct ui_rect box = { 0, 0, a->w, 0 };
            if (!(a->flags & UI_TEXT_WRAP) && !strchr(a->text, '\n') && tw > a->w + 1) k_warn("the text \"%.60s\" is cut off: it needs %d pixels, its label is %d wide", a->text, tw, a->w);
            else if (!(a->flags & UI_TEXT_WRAP) && app_kit_cut(a)) k_warn("the text \"%.60s\" is cut off: it needs %d pixels, its label is %d high", a->text, ui_font_height(f), a->h);
            else if ((a->flags & UI_TEXT_WRAP) && (tw = ui_text_box(0, f, box, a->text, 0, UI_TEXT_WRAP)) > a->h + 2) k_warn("the text \"%.60s\" is cut off: it needs %d pixels, its label is %d high", a->text, tw, a->h);
        }
        if (a->type == WT_BUTTON && a->text && ui_text_width(ui_font(a->flags & UI_BUTTON_DEFAULT ? UI_FONT_BOLD : UI_FONT_BODY), a->text, -1) > a->w - 24)
            k_warn("the text of the button \"%.40s\" does not fit: make it %d wide", a->text, ui_text_width(ui_font(UI_FONT_BOLD), a->text, -1) + 26);
        if (a->type == WT_CANVAS || a->type == WT_GROUP || (a->type == WT_LABEL && !(a->text && a->text[0]))) continue;
        for (ui_widget *b = a->next; b; b = b->next) {
            struct ui_rect p = { a->x, a->y, a->w, a->h }, q = { b->x, b->y, b->w, b->h }, r;
            if (!b->visible || b->type == WT_CANVAS || b->type == WT_GROUP || b->type == WT_IMAGE || (b->type == WT_LABEL && !(b->text && b->text[0]))) continue;
            if (ui_rect_isect(&r, &p, &q) && r.w > 3 && r.h > 3) k_warn("the %s \"%.40s\" and the %s \"%.40s\" lie over each other", k_kind(a), l, k_kind(b), k_label(b));
        }
    }
}

static const char *k_q(const char *s)            /* for between quotes; a line break is seen as \n */
{
    static char b[4][100];
    static int k;
    char *o = b[k++ & 3];
    size_t n = 0;
    for (; *s && n < sizeof b[0] - 2; s++) {
        if (*s == '\n') o[n++] = '\\';
        o[n++] = *s == '"' ? '\'' : *s == '\n' ? 'n' : *s > 1 && *s < 32 ? ' ' : *s;      /* 1: a quote of k_facts */
    }
    if (*s) while (n && (o[n - 1] & 0xC0) == 0x80) n--;      /* no half letter at the cut */
    o[n] = 0;
    return o;
}

static const char *k_boxed(ui_widget *l, int row) { int b = app_kit_box(l, row); return b == 2 ? " ticked" : b ? " not ticked" : ""; }

static void k_list(struct ui_window *w)
{
    int px, py, tw = 0, n = 0;
    k_place(w, &px, &py);
    app_kit_say("window \"%s\" %d %d %d %d", k_q(w->title), px, py, w->cw, w->ch);
    for (int i = 0; i < k_ntexts && n < 40; i++) if (k_texts[i].win == w && !k_texts[i].on) { app_kit_say("widget text \"%s\" %d %d %d %d", k_q(k_texts[i].s), px + k_texts[i].r.x, py + k_texts[i].r.y, k_texts[i].r.w, k_texts[i].r.h); n++; }
    for (int i = 0; i < w->nmenus; i++) { int x = k_bar_x(w, i, &tw); app_kit_say("menu \"%s\" %d %d %d %d", k_q(w->menus[i].title), px + x, py - w->mb_h, tw, w->mb_h); }
    for (ui_widget *wd = w->widgets; wd && n < 120; wd = wd->next) {
        char v[200] = "";
        const char *end = wd->win->focus == wd && w == wm_focused() ? wd->enabled ? " focus" : " focus grey" : wd->enabled ? "" : " grey";
        if (!wd->visible) continue;
        if (wd->type == WT_TEXTFIELD) ksnprintf(v, sizeof v, " \"%s\"", wd->flags & UI_TF_PASSWORD ? "(hidden)" : k_q(wd->text ? wd->text : ""));
        else if (wd->type == WT_CHECKBOX) strlcpy(v, wd->value ? " checked" : " not checked", sizeof v);
        else if (wd->type == WT_SLIDER) ksnprintf(v, sizeof v, " %d of %d to %d", wd->value, wd->vmin, wd->vmax);
        else if (wd->type == WT_DROPDOWN) ksnprintf(v, sizeof v, " \"%s\"", wd->nitems ? k_q(wd->items[wd->value]) : "");
        else if (wd->type == WT_LIST) ksnprintf(v, sizeof v, " rows %d", wd->nrows);
        else if (wd->type == WT_PROGRESS) { if (wd->value < 0) strlcpy(v, " moving", sizeof v); else ksnprintf(v, sizeof v, " %d.%d %%", wd->value / 10, wd->value % 10); }
        if (wd->type == WT_TABS) {
            for (int i = 0; i < wd->nitems; i++, n++) { int x = k_tab_x(wd, i, &tw); app_kit_say("widget tab \"%s\" %d %d %d %d%s", k_q(wd->items[i]), px + x, py + wd->y, tw, wd->h, i == wd->value ? " chosen" : ""); }
            continue;
        }
        app_kit_say("widget %s \"%s\" %d %d %d %d%s%s", k_kind(wd), k_q(k_label(wd)), px + wd->x, py + wd->y, wd->w, wd->h, v, end);
        n++;
        for (int i = wd->top; wd->type == WT_LIST && i < wd->nrows && i < wd->top + KMIN(KMAX((wd->h - 4) / 28, 1), 15); i++, n++)
            app_kit_say("row \"%s\" %d %d %d %d%s%s", k_q(wd->rows[i].text), px + wd->x + 2, py + wd->y + 2 + (i - wd->top) * 28, wd->w - 16, 28, k_boxed(wd, i), i == wd->value ? " chosen" : "");
        for (int i = 0, m = 0; wd->type == WT_CANVAS && i < k_ntexts && m < 40; i++)
            if (k_texts[i].on == wd) { app_kit_say("widget text \"%s\" %d %d %d %d", k_q(k_texts[i].s), px + k_texts[i].r.x, py + k_texts[i].r.y, k_texts[i].r.w, k_texts[i].r.h); m++; n++; }
    }
    k_layout(w);
}

static void k_blit(struct image *o, const uint32_t *s, int stride, int x, int y, int w, int h)
{
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++) if (x + i >= 0 && y + j >= 0 && x + i < o->w && y + j < o->h) o->px[(y + j) * o->w + x + i] = s[j * stride + i] | 0xFF000000u;
}

static void k_shot(void)
{
    struct ui_rect a = { 0, 0, 0, 0 };
    struct image big = { 0, 0, 0, 0, 0 }, small;
    int n = wm_win_count(), px, py;
    if (!n) return;
    k_due();
    if (k_dirty()) k_paint();
    if (!(n = wm_win_count())) return;
    for (int i = 0; i < n; i++) {
        struct ui_window *w = wm_win_by_index(i);
        k_place(w, &px, &py);
        int top = w->mb_h + (i ? TITLE : 0), e = i != 0;
        struct ui_rect r = { px - e, py - top - e, w->cw + 2 * e, w->ch + top + 2 * e };
        if (i) ui_rect_union(&a, &r);
        else a = r;
    }
    for (int i = 0; i < LAYER_MAX; i++) {
        struct ui_layer *l = &layers[i];
        struct ui_window *w = l->used && l->kind == LK_MENU ? k_root(l) : 0;
        if (!w) continue;
        k_place(w, &px, &py);
        struct ui_rect r = { px + l->x, py + l->y - w->mb_h, l->w, l->h };
        ui_rect_union(&a, &r);
    }
    if (a.w > 4096) a.w = 4096;
    if (a.h > 4096) a.h = 4096;
    big.w = big.stride = a.w;
    big.h = a.h;
    big.px = kmalloc((size_t)a.w * (size_t)a.h * 4);
    if (!big.px) { app_kit_say("warning there is no memory for the picture"); return; }
    for (int i = 0; i < a.w * a.h; i++) big.px[i] = ui_color_of(UI_C_DESKTOP) | 0xFF000000u;
    ui_gc g;
    gfx_gc_init(&g, big.px, a.w, a.w, a.h, 0);
    for (int i = 0; i < n; i++) {
        struct ui_window *w = wm_win_by_index(i);
        struct ui_layer *l = w->L;
        int oy = title_h(w), top = w->mb_h + TITLE;
        k_place(w, &px, &py);
        px -= a.x;
        py -= a.y;
        if (i) {
            ui_fill(&g, px - 1, py - top - 1, w->cw + 2, w->ch + top + 2, ui_color_of(UI_C_BORDER));
            ui_fill(&g, px, py - top, w->cw, TITLE, ui_title_c0(1));
            ui_text(&g, ui_font(UI_FONT_BOLD), px + 12, py - top + (TITLE - ui_font_height(ui_font(UI_FONT_BOLD))) / 2, w->title, -1, UI_HEX(0xFFFFFF));
        }
        if (l) k_blit(&big, l->px + (size_t)oy * (size_t)l->pw, l->pw, px, py - w->mb_h, w->cw, w->mb_h + w->ch);
    }
    for (int i = 0; i < LAYER_MAX; i++) {
        struct ui_layer *l = &layers[i];
        struct ui_window *w = l->used && l->kind == LK_MENU ? k_root(l) : 0;
        if (!w) continue;
        k_place(w, &px, &py);
        k_blit(&big, l->px, l->pw, px + l->x - a.x, py + l->y - w->mb_h - a.y, l->w, l->h);
    }
    if (a.w > 1000) {
        if (!image_scale(&big, 1000, KMAX(a.h * 1000 / a.w, 1), &small)) { image_free(&big); big = small; }
    }
    if (k_picture(&big)) app_kit_say("pict %d %d", big.w, big.h);
    else app_kit_say("shot %d %d", big.w, big.h);
    if (!k_sent) for (int y = 0; y < big.h; y++) k_out(big.px + (size_t)y * (size_t)big.stride, (size_t)big.w * 4);
    if (a.w > big.w) app_kit_say("note the picture is made smaller, %d instead of %d wide; the numbers are the window's", big.w, a.w);
    image_free(&big);
    k_ask(1);
    for (int i = 0; i < n; i++) k_list(wm_win_by_index(i));
    if (ui_menu_open_any())
        for (int i = 0; i < k_nent; i++) {
            struct ui_layer *l = k_menu_at(k_ents[i].x + 4, k_ents[i].y + 4);
            struct ui_window *w = l ? k_root(l) : 0;
            if (!w) continue;
            k_place(w, &px, &py);
            app_kit_say("entry \"%s\" %d %d %d %d", k_q(k_ents[i].label), px + k_ents[i].x, py + k_ents[i].y - w->mb_h, k_ents[i].w, k_ents[i].h);
        }
}

/* ------------------------------------------------------------------ what a step has changed */
/* A reader of lists would have to find it out by comparing two of them, and between two pictures there are many steps.  A
 * fact is a widget's text, its value, whether it is grey; a row; a text on a canvas; a window. */
enum { F_WINDOW, F_NAME, F_VALUE, F_GREY, F_FOCUS, F_ROW, F_DRAWN };
struct fact { const void *of, *in; const char *what; int kind, n, x, y, seen; char s[84]; };       /* of a widget, in a window (both may be gone later) */
#define FACTS 500
static struct fact *k_now, *k_was;
static int k_nnow, k_nwas, k_open;                       /* k_open: the step whose changes are not told yet */
static struct { const struct ui_window *win; uint32_t *px; int w, h; } k_pics[4];      /* what the windows showed */
static char k_msg[800];
static int k_msgs;

static const char *k_past;                       /* before a restart: the facts as lines "KIND WIDGET N X Y TEXT" (k_leave) */

static struct fact *k_fact(const void *of, const void *in, const char *what, int kind, int n, const char *s)
{
    static struct fact none;
    struct fact *f = k_nnow < FACTS ? &k_now[k_nnow++] : &none;
    *f = (struct fact){ .of = of, .in = in, .what = what, .kind = kind, .n = n };
    strlcpy(f->s, k_q(s), sizeof f->s);
    return f;
}

static void k_facts(void)
{
    struct fact *t = k_was;
    char v[110];
    k_was = k_now;
    k_nwas = k_nnow;
    for (int i = 0; i < k_nwas; i++) k_was[i].seen = 0;
    k_now = t ? t : kmalloc(sizeof *t * FACTS);
    k_nnow = 0;
    if (!k_now) return;
    k_ask(0);
    for (int i = 0; i < wm_win_count(); i++) {
        struct ui_window *w = wm_win_by_index(i);
        k_fact(w, w, "window", F_WINDOW, 0, w->title);
        k_fact(w, w, "", F_FOCUS, w->focus && w->focus->type == WT_TEXTFIELD ? (int)((uintptr_t)w->focus >> 4 & 0xFFFFFF) : 0, w->focus ? k_label(w->focus) : "");
        for (ui_widget *wd = w->widgets; wd; wd = wd->next) {
            if (!wd->visible) continue;
            k_fact(wd, w, k_kind(wd), F_NAME, 0, wd->type == WT_TABS ? "" : k_label(wd));
            k_fact(wd, w, k_kind(wd), F_GREY, !wd->enabled, "");
            v[0] = 0;
            if (wd->type == WT_TEXTFIELD) ksnprintf(v, sizeof v, "\"%s\"", wd->flags & UI_TF_PASSWORD ? "(hidden)" : k_q(wd->text ? wd->text : ""));
            else if (wd->type == WT_CHECKBOX) strlcpy(v, wd->value ? "checked" : "not checked", sizeof v);
            else if (wd->type == WT_SLIDER) ksnprintf(v, sizeof v, "%d", wd->value);
            else if (wd->type == WT_DROPDOWN || wd->type == WT_TABS) ksnprintf(v, sizeof v, "\"%s\"", wd->nitems ? k_q(wd->items[wd->value]) : "");
            else if (wd->type == WT_PROGRESS && wd->value >= 0) ksnprintf(v, sizeof v, "%d.%d %%", wd->value / 10, wd->value % 10);
            for (char *q = v; *q; q++) if (*q == '"') *q = 1;        /* (k_fact turns quotes in a text into others) */
            if (v[0]) k_fact(wd, w, k_kind(wd), F_VALUE, 0, v);
            for (int r = 0; wd->type == WT_LIST && r < wd->nrows && r < 300; r++) k_fact(wd, w, "row", F_ROW, app_kit_box(wd, r), wd->rows[r].text);
        }
    }
    for (int i = 0; i < k_ntexts; i++) {
        struct fact *f = k_fact(k_texts[i].on ? (const void *)k_texts[i].on : k_texts[i].win, k_texts[i].win, "text", F_DRAWN, 0, k_texts[i].s);
        f->x = k_texts[i].r.x;
        f->y = k_texts[i].r.y;
    }
}

static void k_tell(const char *fmt, ...)
{
    char b[300];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvsnprintf(b, sizeof b, fmt, ap);
    __builtin_va_end(ap);
    if (++k_msgs > 6) return;
    if (k_msg[0]) strlcat(k_msg, "; ", sizeof k_msg);
    strlcat(k_msg, b, sizeof k_msg);
}

static struct fact *k_find(struct fact *f, int n, const void *of, int kind, const char *s, int unseen)
{
    for (int i = 0; i < n; i++) if (f[i].of == of && f[i].kind == kind && (!s || !strcmp(f[i].s, s)) && !(unseen && f[i].seen)) return &f[i];
    return 0;
}

/* the part of each window that is painted in another way than before, without the widgets: they are told by their values */
static void k_drawing(void)
{
    for (int i = 0; i < wm_win_count() && i < (int)KARRAY_SIZE(k_pics); i++) {
        struct ui_window *w = wm_win_by_index(i);
        struct ui_layer *l = w->L;
        int x0 = w->cw, y0 = w->ch, x1 = -1, y1 = -1, same = k_pics[i].win == w && k_pics[i].w == w->cw && k_pics[i].h == w->ch && k_pics[i].px;
        size_t row = (size_t)w->cw * 4;
        if (!l || w->cw < 1 || w->ch < 1) continue;
        if (!same) {
            kmfree(k_pics[i].px);
            k_pics[i].win = w;
            k_pics[i].w = w->cw;
            k_pics[i].h = w->ch;
            if (!(k_pics[i].px = kmalloc(row * (size_t)w->ch))) continue;
        }
        for (int y = 0; y < w->ch; y++) {
            const uint32_t *s = l->px + (size_t)(wm_content_top(w) + y) * (size_t)l->pw;
            uint32_t *d = k_pics[i].px + (size_t)y * (size_t)w->cw;
            int other = same && memcmp(d, s, row);
            for (int x = 0; other && x < w->cw; x++) {
                if (d[x] == s[x]) continue;
                ui_widget *wd = w->widgets;
                while (wd && (!wd->visible || wd->type == WT_CANVAS || wd->type == WT_GROUP || x < wd->x - 2 || y < wd->y - 2 || x >= wd->x + wd->w + 2 || y >= wd->y + wd->h + 2)) wd = wd->next;
                if (wd) { x = wd->x + wd->w + 1; continue; }
                x0 = KMIN(x0, x);
                x1 = KMAX(x1, x);
                y0 = KMIN(y0, y);
                y1 = y;
            }
            memcpy(d, s, row);
        }
        if (y1 >= 0) k_tell("the drawing has changed at %d %d, %dx%d", x0, y0, x1 - x0 + 1, y1 - y0 + 1);
    }
}

/* A restart is a new process.  What stood in the first window goes along through appkit look, a widget by its place in the
 * window's list: so it is told what the app has not kept, or has read back in another way than it was. */
static void k_leave(void)
{
    struct ui_window *w = wm_win_by_index(0);
    char b[200];
    k_out(b, (size_t)ksnprintf(b, sizeof b, "\2was ahead %lld\n", (long long)app_kit_ahead));      /* (app_rt.c) its time goes on */
    k_facts();
    for (int i = 0; w && k_now && i < k_nnow; i++) {
        struct fact *f = &k_now[i];
        int no = -1, n = 0;
        if (f->in != w || f->kind == F_GREY || f->kind == F_FOCUS) continue;
        for (ui_widget *wd = w->widgets; wd && f->of != w; wd = wd->next, n++) if (wd == f->of) { no = n; break; }
        n = ksnprintf(b, sizeof b, "\2was %d %d %d %d %d %s\n", f->kind, no, f->n, f->x, f->y, f->s);
        k_out(b, (size_t)n);
    }
}
static void k_return(void)
{
    struct ui_window *w = wm_win_by_index(0);
    const char *s = k_past;
    k_past = 0;
    if (!w || !(k_now = kmalloc(sizeof *k_now * FACTS))) return;
    if (!strncmp(s, "ahead ", 6)) s = strchr(s, '\n') ? strchr(s, '\n') + 1 : "";
    while (*s && k_nnow < FACTS) {
        struct fact *f = &k_now[k_nnow++];
        long v[5];
        char *e;
        for (int i = 0; i < 5; i++) { v[i] = kstrtol(s, &e, 10); s = e; }
        *f = (struct fact){ .of = v[1] < 0 ? (const void *)w : (const void *)&k_now[k_nnow - 1], .in = w, .kind = (int)v[0], .n = (int)v[2], .x = (int)v[3], .y = (int)v[4] };
        ui_widget *wd = v[1] < 0 ? 0 : w->widgets;
        for (long i = v[1]; wd && i > 0; i--) wd = wd->next;
        if (wd) f->of = wd;
        f->what = f->kind == F_ROW ? "row" : f->kind == F_DRAWN ? "text" : wd ? k_kind(wd) : "";
        s += *s == ' ';
        const char *n = strchr(s, '\n');
        size_t l = n ? (size_t)(n - s) : strlen(s);
        strlcpy(f->s, s, KMIN(l + 1, sizeof f->s));
        s += l + (n != 0);
    }
}

static void k_changes(void)
{
    k_msg[0] = 0;
    k_msgs = 0;
    k_facts();
    for (struct fact *a = k_now; k_now && k_was && a < k_now + k_nnow; a++) {
        ui_widget *wd = (ui_widget *)a->of;
        if (a->kind >= F_ROW) {                          /* first those that are as they were */
            struct fact *b = k_was;
            while (b < k_was + k_nwas && (b->of != a->of || b->kind != a->kind || b->seen || b->n != a->n || strcmp(b->s, a->s))) b++;
            if (b < k_was + k_nwas) a->seen = b->seen = 1;
            continue;
        }
        struct fact *b = k_find(k_was, k_nwas, a->of, a->kind, 0, 0);
        a->seen = 1;
        if (b) b->seen = 1;
        if (b && b->n == a->n && !strcmp(b->s, a->s)) continue;
        if (a->kind == F_WINDOW) k_tell(b ? "the window is called \"%s\" now" : "the window \"%s\" has opened", a->s);
        else if (!k_find(k_was, k_nwas, a->in, F_WINDOW, 0, 0)) continue;        /* in a new window all is new */
        else if (a->kind == F_FOCUS) { if (b && a->n != b->n && a->n) k_tell(a->s[0] ? "field \"%s\" has the keyboard now" : "the field%s has the keyboard now", a->s); }
        else if (!b) { if (a->kind == F_NAME) k_tell("%s \"%s\" has appeared", a->what, a->s); }
        else if (a->kind == F_GREY) k_tell(k_label(wd)[0] ? "%s \"%s\" is %s" : "the %s%s is %s", a->what, k_q(k_label(wd)), a->n ? "grey now" : "no longer grey");
        else if (a->kind == F_NAME) { if (wd->text && wd->type != WT_TEXTFIELD) k_tell("%s \"%s\" is now \"%s\"", a->what, b->s, a->s); }
        else {
            for (char *q = a->s; *q; q++) if (*q == 1) *q = '"';
            if (k_label(wd)[0] && wd->type != WT_TABS) k_tell("%s \"%s\" is now %s", a->what, k_q(k_label(wd)), a->s);
            else k_tell("the %s is now %s", wd->type == WT_TABS ? "tab" : a->what, a->s);
            for (char *q = a->s; *q; q++) if (*q == '"') *q = 1;
        }
    }
    for (struct fact *a = k_now; k_now && k_was && a < k_now + k_nnow; a++) {
        if (a->seen || !k_find(k_was, k_nwas, a->in, F_WINDOW, 0, 0)) continue;
        struct fact *b = a->kind == F_ROW ? k_find(k_was, k_nwas, a->of, F_ROW, a->s, 1) : k_was;
        if (a->kind == F_ROW) {
            if (b) { b->seen = 1; k_tell("row \"%s\" is now %s", a->s, a->n == 2 ? "ticked" : a->n ? "not ticked" : "without a box"); }
            else k_tell("row \"%s\" is new", a->s);
            continue;
        }
        while (b < k_was + k_nwas && (b->of != a->of || b->kind != F_DRAWN || b->seen || k_dist(b->x, a->x) > 30 || k_dist(b->y, a->y) > 4)) b++;
        if (b < k_was + k_nwas) { b->seen = 1; k_tell("the drawn text \"%s\" is now \"%s\"", b->s, a->s); }
        else k_tell("the text \"%s\" is drawn now", a->s);
    }
    for (struct fact *b = k_was; k_was && b < k_was + k_nwas; b++) {
        if (b->seen || (b->kind != F_WINDOW && b->kind != F_NAME && b->kind < F_ROW)) continue;
        if (b->kind == F_WINDOW) k_tell("the window \"%s\" has closed", b->s);
        else if (k_find(k_now, k_nnow, b->in, F_WINDOW, 0, 0) && (b->kind == F_NAME || b->of == b->in || k_find(k_now, k_nnow, b->of, F_NAME, 0, 0))) k_tell("%s \"%s\" is gone", b->kind == F_DRAWN ? "the drawn text" : b->what, b->s);
    }
    k_drawing();
    static int menu;                             /* one was open after the step before */
    char b[160] = "";
    for (int i = 0; ui_menu_open_any() && i < k_nent; i++) {
        size_t n = strlen(b);
        if (k_menu_at(k_ents[i].x + 4, k_ents[i].y + 4) && n + 50 < sizeof b) ksnprintf(b + n, sizeof b - n, " \"%.40s\"", k_q(k_ents[i].label));
    }
    if (b[0] && !menu) k_tell("a menu is open now:%s", b);
    menu = b[0] != 0;
    if (k_msgs > 6) ksnprintf(k_msg + strlen(k_msg), sizeof k_msg - strlen(k_msg), "; and %d more", k_msgs - 6);
}
static void k_tell_step(void)
{
    if (!k_open) return;
    int no = k_open;
    k_open = 0;
    k_changes();
    app_kit_say("changed %d %s", no, k_msg[0] ? k_msg : "nothing changed");
}

/* ------------------------------------------------------------------ the steps */
static void k_end(int shot)                      /* the last picture; then the windows close as if somebody had closed them */
{
    if (shot && !k_gone()) k_shot();
    k_over = 1;
    app_kit_say("done");
    for (int i = 0; i < 6 && wm_win_count(); i++) {
        struct ui_window *w = wm_win_by_index(wm_win_count() - 1);
        wm_request_close(w);
        k_due();
        if (w->used && !w->closing) break;       /* it asks something first: it ends all the same */
    }
}

static int k_num(const char **s, int *v)         /* a number and nothing glued to it */
{
    char *e;
    while (**s == ' ' || **s == ',') (*s)++;
    long n = kstrtol(*s, &e, 10);
    if (e == *s || (*e && *e != ' ' && *e != ',')) return 0;
    *s = e;
    *v = (int)KCLAMP(n, -100000, 100000000);
    return 1;
}
static int k_nums(const char *s, int *v, int n)  /* exactly n numbers */
{
    for (int i = 0; i < n; i++) if (!k_num(&s, &v[i])) return 0;
    while (*s == ' ') s++;
    return !*s;
}

static void k_play(void)                         /* the next step (also while a dialog waits for its answer) */
{
    static int shown;                            /* the last thing it did was a picture */
    char b[400], err[500] = "", *s = b, *arg;
    int v[4];
    if (k_past) {                                /* it was started again */
        k_return();
        k_changes();
        app_kit_say("changed %d %s", k_no, k_msg[0] ? k_msg : "all is as it was before");
    } else if (!k_now) { k_changes(); k_open = 0; }      /* how it is before the first step */
    k_tell_step();                               /* of a step that waits for an answer to its dialog */
    if (!*k_at) { k_end(!shown); return; }
    shown = 0;
    const char *e = strchr(k_at, '\n');
    size_t n = e ? (size_t)(e - k_at) : strlen(k_at);
    strlcpy(b, k_at, KMIN(n + 1, sizeof b));
    k_at += n + (e != 0);
    app_kit_say("step %d %s", ++k_no, b);
    int no = k_no;
    while (*s == ' ') s++;
    if (!strncmp(s, "restart", 7)) { k_leave(); k_at = ""; k_end(0); return; }      /* ak_look.c starts it again */
    arg = strchr(s, ' ');
    if (arg) { *arg++ = 0; while (*arg == ' ') arg++; }
    else arg = s + strlen(s);
    size_t l = strlen(arg);
    if (strcmp(s, "shot") && strcmp(s, "file")) k_open = no;
    if (l > 1 && ((arg[0] == '"' && arg[l - 1] == '"') || (arg[0] == '\'' && arg[l - 1] == '\''))) { arg[l - 1] = 0; arg++; }
    if (!strcmp(s, "wait")) {
        int64_t ms = k_time(arg);
        if (ms >= 0) k_wait(ms);
        else strlcpy(err, "wait needs a number of milliseconds, or a time like 10 minutes or 1 day", sizeof err);
    } else if (!strcmp(s, "click") || !strcmp(s, "doubleclick")) {
        int two = s[0] == 'd';
        if (!*arg) strlcpy(err, "click what? A label, or x and y", sizeof err);
        else if (!k_nums(arg, v, 2)) k_click(arg, two, err, sizeof err);
        else if (!k_xy(v[0], v[1], 0, 0, two)) ksnprintf(err, sizeof err, "%d,%d is not in the window", v[0], v[1]);
    } else if (!strcmp(s, "drag")) {
        if (!k_nums(arg, v, 4)) strlcpy(err, "drag needs four numbers: from x y to x y", sizeof err);
        else if (!k_xy(v[0], v[1], v[2], v[3], 2)) ksnprintf(err, sizeof err, "%d,%d is not in the window", v[0], v[1]);
    } else if (!strcmp(s, "type")) k_type(arg);
    else if (!strcmp(s, "key")) {
        uint16_t mods = 0, code;
        char *sp = strchr(arg, ' ');
        int ms = 60;
        if (sp && sp[1]) { *sp++ = 0; if (!k_nums(sp, v, 1)) sp = 0; else ms = KCLAMP(v[0], 16, 600000); }
        code = k_code(arg, &mods);
        if (code) k_stroke(code, mods, ms);
        else ksnprintf(err, sizeof err, "there is no key \"%s\": left right up down space enter tab esc backspace delete, a letter or a digit, ctrl+s", arg);
    } else if (!strcmp(s, "size")) {
        struct ui_window *w = k_front();
        if (!k_nums(arg, v, 2)) strlcpy(err, "size needs a width and a height", sizeof err);
        else if (w && (w->flags & UI_WIN_RESIZABLE)) win_geometry(w, KCLAMP(v[0], 60, 3000), KCLAMP(v[1], 60, 3000), 0);
        else strlcpy(err, "this window has a fixed size", sizeof err);
    } else if (!strcmp(s, "shot")) {
        k_shot();
        shown = 1;
        return;
    } else if (!strcmp(s, "file")) return;       /* ak_look.c has written it */
    else ksnprintf(err, sizeof err, "there is no step \"%s\": wait MS, click LABEL, click X Y, drag X Y X2 Y2, type TEXT, key NAME, shot", s);
    if (err[0]) {
        app_kit_say("fail %d %s", k_no, err);
        k_at = "";
        k_open = 0;
        return;
    }
    if (!k_gone()) { k_spend(120); k_internet(); }       /* what it did shows */
    if (k_open == no && !k_gone()) k_tell_step();
}

void desktop_iterate(void)
{
    if (!app_kit_looking) { k_wl_iterate(); return; }
    if (!k_over) k_play();
    else if (++k_rounds > 50) dv_exit_group(0);
    else k_due();
}

int ui_run(void)
{
    if (!app_kit_looking) return k_wl_run();
    k_spend(300);
    k_internet();
    while (!k_over && !k_gone()) k_play();
    k_due();
    return 0;
}

int ui_init(int argc, char **argv, const char *id)
{
    const char *s = dv_getenv("APPKIT_LOOK");
    k_marks = dv_getenv("APPKIT") != 0;
    if (!s) return k_wl_init(argc, argv, id);
    dv_mutex_lock(&ui_mu);
    app_kit_looking = 1;
    char *e;
    k_no = (int)kstrtol(s, &e, 10);              /* the steps before a restart are done */
    k_at = *e ? e + 1 : e;
    k_past = dv_getenv("APPKIT_LOOK_WAS");
    strlcpy(app_id, id ? id : "app", sizeof app_id);
    C = (struct dvwl_conn *)k_obj;
    unpaced = 1;
    ui_theme_init();
    ui_fonts_load();
    for (int r = 1; r <= 18; r++) gfx_corner(r);
    gfx_icons_init();
    return 0;
}
