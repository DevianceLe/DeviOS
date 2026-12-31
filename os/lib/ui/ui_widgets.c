/* ui_widgets.c -- the widgets: label, button, icon button, text field,
 * checkbox, slider, dropdown, list, progress bar, tabs, group box, image
 * view and the app-drawn canvas (with toolkit scrollbars).  Each widget is
 * a rectangle in its window's content, painted after the window's own PAINT
 * handler, in creation order.  Values travel to the window's handler as
 * UI_EV_CHANGED / UI_EV_COMMAND. */
#include "ui_priv.h"
#include "input.h"

#define ROW_H 28
#define TABS_H 36

static int focus_visible;            /* focus came from the keyboard: show the ring */
static uint64_t caret_t0;
static ui_widget *tip_wd;
static uint64_t tip_since;
static struct ui_layer *tip_layer;

/* ------------------------------------------------------------------ basics */
static ui_window *H(ui_widget *wd) { return wm_handle(wd->win); }

void ui_widget_invalidate(ui_widget *wd)
{
    if (!wd || !wd->win) return;
    ui_window_invalidate(H(wd), wd->x - 4, wd->y - 4, wd->w + 8, wd->h + 8);
}

static void send(ui_widget *wd, int type, int value, const char *text)
{
    struct ui_event ev = { .type = type };
    ev.widget = wd;
    ev.command.id = wd->command;
    ev.command.value = value;
    ev.command.text = text;
    wm_send(wd->win, &ev);
}

static void set_text_raw(ui_widget *wd, const char *s, int n)
{
    if (n < 0) n = s ? (int)strlen(s) : 0;
    if (n + 1 > wd->tcap) {
        int cap = n + 32;
        char *t = kmalloc((size_t)cap);
        if (!t) return;
        kmfree(wd->text);
        wd->text = t;
        wd->tcap = cap;
    }
    if (n) memcpy(wd->text, s, (size_t)n);
    wd->text[n] = 0;
    wd->tlen = n;
}

static const char *wlabel(ui_widget *wd)
{
    switch (wd->type) {
    case WT_ICONBTN: return wd->tip ? wd->tip : "";
    case WT_DROPDOWN: return wd->nitems && wd->value >= 0 && wd->value < wd->nitems ? wd->items[wd->value] : "";
    case WT_LIST: return wd->text ? wd->text : "list";
    case WT_SLIDER: return wd->text ? wd->text : "slider";
    default: return wd->text ? wd->text : "";
    }
}

static void log_one(ui_widget *wd, const char *label, int x, int y, int w, int h)
{
    struct ui_rect c;
    char t[64], l[72];
    int n = 0;
    wm_content_rect(wd->win, &c);
    for (const char *p = wd->win->title; *p && n < 62; p++) t[n++] = *p == '"' ? '\'' : *p;
    t[n] = 0;
    n = 0;
    for (const char *p = label; *p && *p != '\t' && n < 70; p++) l[n++] = *p == '"' ? '\'' : *p;
    l[n] = 0;
    ui_mk("ui: widget \"%s\" \"%s\" %d,%d,%d,%d", t, l, c.x + x, c.y + y, w, h);
}

/* what the log may say of a text field or a list's row: a private one (ui_widget_set_private) shows "(hidden)" or the
 * row's number, a password never anything.  What is in a text field is never logged (the owner's rule: nothing typed,
 * no names of files or networks reach the log, which goes to the PC): an empty one is "", any other "(hidden)". */
static const char *log_text(ui_widget *wd, int row)
{
    static char b[24];
    if (row >= 0) {
        if (!(wd->flags & UI_WF_PRIVATE)) return wd->rows[row].text;
        ksnprintf(b, sizeof b, "row %d", row);
        return b;
    }
    if (wd->type == WT_TEXTFIELD) return wd->tlen ? "(hidden)" : "";
    return wlabel(wd);
}
void ui_widget_set_private(ui_widget *wd, int on)
{
    if (wd) wd->flags = on ? wd->flags | UI_WF_PRIVATE : wd->flags & ~UI_WF_PRIVATE;
}

static void list_log_rows(ui_widget *wd);
static void log_widget(ui_widget *wd)
{
    if (!wd->visible || wd->type == WT_CANVAS || wd->type == WT_IMAGE || wd->type == WT_PROGRESS) return;
    if (wd->type == WT_TABS) {
        int x = wd->x;
        const struct font *f = ui_font(UI_FONT_BODY);
        for (int i = 0; i < wd->nitems; i++) {
            int tw = ui_text_width(f, wd->items[i], -1) + 32;
            log_one(wd, wd->items[i], x, wd->y, tw, TABS_H);
            x += tw;
        }
        return;
    }
    log_one(wd, log_text(wd, -1), wd->x, wd->y, wd->w, wd->h);
    if (wd->type == WT_LIST) list_log_rows(wd);
    wd->logged = 1;
}

void ui_widgets_log(struct ui_window *w)
{
    for (ui_widget *wd = w->widgets; wd; wd = wd->next) log_widget(wd);
}

static ui_widget *wd_new(ui_window *h, int type, int x, int y, int ww, int wh)
{
    struct ui_window *w = wm_win(h);
    if (!w) return 0;
    ui_widget *wd = kzalloc(sizeof *wd);
    if (!wd) return 0;
    wd->win = w;
    wd->type = type;
    wd->x = x; wd->y = y; wd->w = ww; wd->h = wh;
    wd->anchors = UI_ANCHOR_LEFT | UI_ANCHOR_TOP;
    wd->enabled = wd->visible = 1;
    wd->hot = -1;
    ui_widget **pp = &w->widgets;
    while (*pp) pp = &(*pp)->next;
    *pp = wd;
    ui_widget_invalidate(wd);
    return wd;
}

static ui_widget *labelled(ui_widget *wd, const char *text)
{
    if (!wd) return 0;
    set_text_raw(wd, text ? text : "", -1);
    log_widget(wd);
    return wd;
}

static char **copy_items(const char *const *items, int n)
{
    char **v = kzalloc(sizeof(char *) * (size_t)(n > 0 ? n : 1));
    if (!v) return 0;
    for (int i = 0; i < n; i++) v[i] = kstrdup(items[i] ? items[i] : "");
    return v;
}

/* ------------------------------------------------------------------ creation */
ui_widget *ui_label(ui_window *w, int x, int y, int ww, int wh, const char *text, uint32_t align)
{
    ui_widget *wd = wd_new(w, WT_LABEL, x, y, ww, wh);
    if (wd) wd->flags = align;
    return labelled(wd, text);
}

ui_widget *ui_button(ui_window *w, int x, int y, int ww, int wh, const char *label, int command)
{
    ui_widget *wd = wd_new(w, WT_BUTTON, x, y, ww, wh);
    if (wd) wd->command = command;
    return labelled(wd, label);
}

void ui_button_set_style(ui_widget *b, uint32_t style)
{
    if (!b) return;
    b->flags = style;
    if (style & UI_BUTTON_DEFAULT) b->win->def_button = b;
    else if (b->win->def_button == b) b->win->def_button = 0;
    ui_widget_invalidate(b);
}

ui_widget *ui_icon_button(ui_window *w, int x, int y, int ww, int wh, int icon, const char *tooltip, int command)
{
    ui_widget *wd = wd_new(w, WT_ICONBTN, x, y, ww, wh);
    if (!wd) return 0;
    wd->command = command;
    wd->tip_icon = icon;
    wd->tip = tooltip ? kstrdup(tooltip) : 0;
    log_widget(wd);
    return wd;
}

ui_widget *ui_textfield(ui_window *w, int x, int y, int ww, int wh, const char *text, int command)
{
    ui_widget *wd = wd_new(w, WT_TEXTFIELD, x, y, ww, wh);
    if (!wd) return 0;
    wd->command = command;
    labelled(wd, text);
    wd->cur = wd->sel = wd->tlen;
    return wd;
}

void ui_textfield_set_flags(ui_widget *t, uint32_t flags) { if (t) { t->flags = flags | (t->flags & UI_WF_PRIVATE); ui_widget_invalidate(t); } }
void ui_textfield_select_all(ui_widget *t) { if (t) { t->sel = 0; t->cur = t->tlen; ui_widget_invalidate(t); } }

ui_widget *ui_checkbox(ui_window *w, int x, int y, int ww, int wh, const char *label, int checked, int command)
{
    ui_widget *wd = wd_new(w, WT_CHECKBOX, x, y, ww, wh);
    if (wd) { wd->command = command; wd->value = !!checked; }
    return labelled(wd, label);
}

ui_widget *ui_slider(ui_window *w, int x, int y, int ww, int wh, int min, int max, int value, int command)
{
    ui_widget *wd = wd_new(w, WT_SLIDER, x, y, ww, wh);
    if (!wd) return 0;
    wd->command = command;
    wd->vmin = min;
    wd->vmax = max > min ? max : min + 1;
    wd->value = value < min ? min : value > wd->vmax ? wd->vmax : value;
    log_widget(wd);
    return wd;
}

ui_widget *ui_dropdown(ui_window *w, int x, int y, int ww, int wh, const char *const *items, int n, int sel, int command)
{
    ui_widget *wd = wd_new(w, WT_DROPDOWN, x, y, ww, wh);
    if (!wd) return 0;
    wd->command = command;
    wd->items = copy_items(items, n);
    wd->nitems = wd->items ? n : 0;
    wd->value = sel >= 0 && sel < n ? sel : 0;
    log_widget(wd);
    return wd;
}

ui_widget *ui_list(ui_window *w, int x, int y, int ww, int wh, int command)
{
    ui_widget *wd = wd_new(w, WT_LIST, x, y, ww, wh);
    if (!wd) return 0;
    wd->command = command;
    wd->value = -1;
    log_widget(wd);
    return wd;
}

ui_widget *ui_progress(ui_window *w, int x, int y, int ww, int wh)
{
    return wd_new(w, WT_PROGRESS, x, y, ww, wh);
}

ui_widget *ui_tabs(ui_window *w, int x, int y, int ww, int wh, const char *const *labels, int n, int command)
{
    ui_widget *wd = wd_new(w, WT_TABS, x, y, ww, wh > 0 ? wh : TABS_H);
    if (!wd) return 0;
    wd->command = command;
    wd->items = copy_items(labels, n);
    wd->nitems = wd->items ? n : 0;
    log_widget(wd);
    return wd;
}

ui_widget *ui_group(ui_window *w, int x, int y, int ww, int wh, const char *title)
{
    return labelled(wd_new(w, WT_GROUP, x, y, ww, wh), title);
}

ui_widget *ui_image_view(ui_window *w, int x, int y, int ww, int wh, const struct image *img)
{
    ui_widget *wd = wd_new(w, WT_IMAGE, x, y, ww, wh);
    if (!wd || !img || !img->px) return wd;
    size_t n = (size_t)img->w * (size_t)img->h;
    wd->img.px = kmalloc(n * 4);
    if (wd->img.px) {
        for (int j = 0; j < img->h; j++)
            memcpy(wd->img.px + (size_t)j * (size_t)img->w, img->px + (size_t)j * (size_t)img->stride, (size_t)img->w * 4);
        wd->img.w = img->w; wd->img.h = img->h; wd->img.stride = img->w; wd->img.has_alpha = img->has_alpha;
    }
    return wd;
}

ui_widget *ui_canvas(ui_window *w, int x, int y, int ww, int wh, uint32_t flags, ui_handler on_event, void *user)
{
    ui_widget *wd = wd_new(w, WT_CANVAS, x, y, ww, wh);
    if (!wd) return 0;
    wd->flags = flags;
    wd->on_event = on_event;
    wd->user = user;
    return wd;
}

/* ------------------------------------------------------------------ canvas helpers */
static int sb_v(ui_widget *wd) { return wd->type == WT_CANVAS ? (wd->flags & UI_CANVAS_VSCROLL) != 0 : 0; }
static int sb_h(ui_widget *wd) { return wd->type == WT_CANVAS ? (wd->flags & UI_CANVAS_HSCROLL) != 0 : 0; }

void ui_canvas_size(ui_widget *c, int *vw, int *vh)
{
    if (!c) return;
    if (vw) *vw = c->w - (sb_v(c) ? UI_SB_W : 0);
    if (vh) *vh = c->h - (sb_h(c) ? UI_SB_W : 0);
}

static void canvas_clamp(ui_widget *c)
{
    int vw, vh;
    ui_canvas_size(c, &vw, &vh);
    int mx = c->ext_w - vw, my = c->ext_h - vh;
    if (c->sx > mx) c->sx = mx;
    if (c->sy > my) c->sy = my;
    if (c->sx < 0) c->sx = 0;
    if (c->sy < 0) c->sy = 0;
}

void ui_canvas_set_extent(ui_widget *c, int cw, int ch)
{
    if (!c) return;
    c->ext_w = cw; c->ext_h = ch;
    canvas_clamp(c);
    ui_widget_invalidate(c);
}

void ui_canvas_scroll_to(ui_widget *c, int sx, int sy)
{
    if (!c) return;
    int ox = c->sx, oy = c->sy;
    c->sx = sx; c->sy = sy;
    canvas_clamp(c);
    if (ox != c->sx || oy != c->sy) ui_widget_invalidate(c);
}

void ui_canvas_scroll(ui_widget *c, int *sx, int *sy) { if (sx) *sx = c ? c->sx : 0; if (sy) *sy = c ? c->sy : 0; }

void ui_canvas_invalidate(ui_widget *c, int x, int y, int ww, int wh)
{
    if (!c) return;
    if (ww < 0 || wh < 0) { ui_window_invalidate(H(c), c->x, c->y, c->w, c->h); return; }
    struct ui_rect r = { c->x + x - c->sx, c->y + y - c->sy, ww, wh }, v = { c->x, c->y, c->w, c->h };
    if (ui_rect_isect(&r, &r, &v)) ui_window_invalidate(H(c), r.x, r.y, r.w, r.h);
}

/* ------------------------------------------------------------------ common */
void ui_widget_set_text(ui_widget *wd, const char *text)
{
    if (!wd) return;
    set_text_raw(wd, text ? text : "", -1);
    if (wd->type == WT_TEXTFIELD) { wd->cur = wd->sel = wd->tlen; wd->scroll_x = 0; }
    ui_widget_invalidate(wd);
}

int ui_widget_text(ui_widget *wd, char *buf, size_t cap)
{
    const char *s = wd ? wlabel(wd) : "";
    if (buf && cap) strlcpy(buf, s, cap);
    return (int)strlen(s);
}

static int clampv(ui_widget *wd, int v)
{
    switch (wd->type) {
    case WT_CHECKBOX: return !!v;
    case WT_SLIDER: return v < wd->vmin ? wd->vmin : v > wd->vmax ? wd->vmax : v;
    case WT_DROPDOWN: case WT_TABS: return v < 0 ? 0 : v >= wd->nitems ? (wd->nitems ? wd->nitems - 1 : 0) : v;
    case WT_PROGRESS: return v < -1 ? -1 : v > 1000 ? 1000 : v;
    case WT_LIST: return v < -1 || v >= wd->nrows ? -1 : v;
    }
    return v;
}

void ui_widget_set_value(ui_widget *wd, int v)
{
    if (!wd) return;
    v = clampv(wd, v);
    if (wd->value == v) return;
    wd->value = v;
    ui_widget_invalidate(wd);
    if (wd->type == WT_DROPDOWN) log_widget(wd);      /* its label is the value */
}

int ui_widget_value(ui_widget *wd) { return wd ? wd->value : 0; }
void ui_widget_enable(ui_widget *wd, int on) { if (wd && wd->enabled != !!on) { wd->enabled = !!on; ui_widget_invalidate(wd); } }

void ui_widget_show(ui_widget *wd, int on)
{
    if (!wd || wd->visible == !!on) return;
    wd->visible = !!on;
    ui_window_invalidate(H(wd), wd->x - 4, wd->y - 4, wd->w + 8, wd->h + 8);
    if (on) log_widget(wd);
    if (!on && wd->win->focus == wd) wd->win->focus = 0;
}

void ui_widget_move(ui_widget *wd, int x, int y, int ww, int wh)
{
    if (!wd) return;
    ui_window_invalidate(H(wd), wd->x - 4, wd->y - 4, wd->w + 8, wd->h + 8);
    wd->x = x; wd->y = y; wd->w = ww; wd->h = wh;
    if (wd->type == WT_CANVAS) canvas_clamp(wd);
    ui_widget_invalidate(wd);
    log_widget(wd);
}

void ui_widget_set_anchor(ui_widget *wd, uint32_t a) { if (wd) wd->anchors = a; }

void ui_widget_focus(ui_widget *wd)
{
    if (!wd || !wd->win) return;
    struct ui_window *w = wd->win;
    if (w->focus == wd) return;
    if (w->focus) { ui_widget *o = w->focus; w->focus = 0; ui_widget_blur(o); }
    w->focus = wd;
    caret_t0 = wm_now();
    ui_widget_invalidate(wd);
    if (wd->type == WT_CANVAS && wd->on_event) {
        struct ui_event ev = { .type = UI_EV_FOCUS };
        ev.win = H(wd); ev.widget = wd;
        wd->on_event(&ev);
    }
}

void ui_widget_blur(ui_widget *wd)
{
    if (!wd) return;
    if (wd->type == WT_TEXTFIELD) wd->sel = wd->cur;
    ui_widget_invalidate(wd);
    if (wd->type == WT_CANVAS && wd->on_event) {
        struct ui_event ev = { .type = UI_EV_BLUR };
        ev.win = H(wd); ev.widget = wd;
        wd->on_event(&ev);
    }
}

static void wd_free(ui_widget *wd)
{
    if (wd->items) { for (int i = 0; i < wd->nitems; i++) kmfree(wd->items[i]); kmfree(wd->items); }
    if (wd->rows) { for (int i = 0; i < wd->nrows; i++) kmfree(wd->rows[i].text); kmfree(wd->rows); }
    kmfree(wd->text);
    kmfree(wd->tip);
    kmfree(wd->img.px);
    kmfree(wd);
}

void ui_widget_destroy(ui_widget *wd)
{
    if (!wd || !wd->win) return;
    struct ui_window *w = wd->win;
    ui_window_invalidate(H(wd), wd->x - 4, wd->y - 4, wd->w + 8, wd->h + 8);
    for (ui_widget **pp = &w->widgets; *pp; pp = &(*pp)->next)
        if (*pp == wd) { *pp = wd->next; break; }
    if (w->focus == wd) w->focus = 0;
    if (w->hover == wd) w->hover = 0;
    if (w->capture == wd) w->capture = 0;
    if (w->def_button == wd) w->def_button = 0;
    if (tip_wd == wd) tip_wd = 0;
    wd_free(wd);
}

void ui_widgets_free(struct ui_window *w)
{
    ui_widget *wd = w->widgets;
    while (wd) {
        ui_widget *n = wd->next;
        if (tip_wd == wd) tip_wd = 0;
        wd_free(wd);
        wd = n;
    }
    w->widgets = w->focus = w->hover = w->capture = w->def_button = 0;
}

void *ui_widget_user(ui_widget *wd) { return wd ? wd->user : 0; }
struct ui_rect ui_widget_rect(ui_widget *wd)
{
    struct ui_rect r = { 0, 0, 0, 0 };
    if (wd) { r.x = wd->x; r.y = wd->y; r.w = wd->w; r.h = wd->h; }
    return r;
}

void ui_widgets_relayout(struct ui_window *w, int ow, int oh)
{
    int dw = w->cw - ow, dh = w->ch - oh;
    for (ui_widget *wd = w->widgets; wd; wd = wd->next) {
        if (wd->anchors & UI_ANCHOR_RIGHT) { if (wd->anchors & UI_ANCHOR_LEFT) wd->w += dw; else wd->x += dw; }
        if (wd->anchors & UI_ANCHOR_BOTTOM) { if (wd->anchors & UI_ANCHOR_TOP) wd->h += dh; else wd->y += dh; }
        if (wd->w < 0) wd->w = 0;
        if (wd->h < 0) wd->h = 0;
        if (wd->type == WT_CANVAS) canvas_clamp(wd);
    }
}

/* ------------------------------------------------------------------ list */
void ui_list_clear(ui_widget *l)
{
    if (!l) return;
    for (int i = 0; i < l->nrows; i++) kmfree(l->rows[i].text);
    l->nrows = 0;
    l->value = -1;
    l->top = 0;
    l->hot = -1;
    l->logged = 0;
    ui_widget_invalidate(l);
}

int ui_list_add(ui_widget *l, const char *text, int icon)
{
    if (!l) return -EINVAL;
    if (l->nrows == l->rcap) {
        int nc = l->rcap ? l->rcap * 2 : 32;
        struct ui_list_row *r = kmalloc(sizeof *r * (size_t)nc);
        if (!r) return -ENOMEM;
        if (l->rows) { memcpy(r, l->rows, sizeof *r * (size_t)l->nrows); kmfree(l->rows); }
        l->rows = r;
        l->rcap = nc;
    }
    l->rows[l->nrows].text = kstrdup(text ? text : "");
    l->rows[l->nrows].icon = icon;
    l->logged = 0;
    ui_widget_invalidate(l);
    return l->nrows++;
}

void ui_list_set_columns(ui_widget *l, const int *widths, int n)
{
    if (!l) return;
    if (n > 8) n = 8;
    for (int i = 0; i < n; i++) l->cols[i] = widths[i];
    l->ncols = n;
    ui_widget_invalidate(l);
}

int ui_list_selected(ui_widget *l) { return l ? l->value : -1; }

static int list_vis(ui_widget *l) { int n = (l->h - 4) / ROW_H; return n > 0 ? n : 1; }

static void list_scroll_into(ui_widget *l, int row)
{
    int vis = list_vis(l);
    if (row < l->top) l->top = row;
    if (row >= l->top + vis) l->top = row - vis + 1;
    if (l->top > l->nrows - vis) l->top = l->nrows - vis;
    if (l->top < 0) l->top = 0;
}

void ui_list_select(ui_widget *l, int row)
{
    if (!l) return;
    row = clampv(l, row);
    l->value = row;
    if (row >= 0) list_scroll_into(l, row);
    l->logged = 0;
    ui_widget_invalidate(l);
}

static void list_log_rows(ui_widget *l)
{
    int vis = list_vis(l);
    for (int i = l->top; i < l->nrows && i < l->top + vis && i < l->top + 24; i++)
        log_one(l, log_text(l, i), l->x + 2, l->y + 2 + (i - l->top) * ROW_H, l->w - 4 - UI_SB_W, ROW_H);
    l->logged = 1;
}

/* ------------------------------------------------------------------ progress */
void ui_progress_set(ui_widget *p, int permille)
{
    if (!p) return;
    p->value = clampv(p, permille);
    ui_widget_invalidate(p);
}

/* ------------------------------------------------------------------ painting */
#define C(r) ui_color_of(r)

static void focus_ring(ui_gc *g, int x, int y, int w, int h, int r)
{
    ui_frame_round(g, x - 3, y - 3, w + 6, h + 6, r + 3, 2, ui_cur_theme.accent);
}

static int has_focus(ui_widget *wd) { return wd->win->focus == wd && wm_focused() == wd->win; }

static void paint_scrollbar(ui_gc *g, int x, int y, int len, int vertical, int pos, int view, int total, int hot)
{
    if (total <= view || len <= 16) return;
    int tl = len * view / total;
    if (tl < 28) tl = 28;
    int tp = (int)((int64_t)(len - tl) * pos / (total - view));
    ui_color c = gfx_alpha(C(UI_C_TEXT_DIM), hot ? 220 : 140);
    if (vertical) ui_fill_round(g, x + 3, y + tp + 2, UI_SB_W - 6, tl - 4, (UI_SB_W - 6) / 2, c);
    else ui_fill_round(g, x + tp + 2, y + 3, tl - 4, UI_SB_W - 6, (UI_SB_W - 6) / 2, c);
}

static void paint_button(ui_widget *wd, ui_gc *g)
{
    int def = (wd->flags & UI_BUTTON_DEFAULT) != 0;
    ui_color bg = def ? ui_cur_theme.accent : C(UI_C_RAISED);
    if (wd->enabled && wd->pressed && wd->hover) bg = gfx_lerp(bg, 0xFF000000u, 40) | 0xFF000000u;
    else if (wd->enabled && wd->hover) bg = gfx_lerp(bg, 0xFFFFFFFFu, ui_cur_theme.dark ? 22 : 60) | 0xFF000000u;
    if (!wd->enabled) bg = gfx_alpha(bg, 140);
    ui_fill_round(g, wd->x, wd->y, wd->w, wd->h, UI_CTRL_R, bg);
    if (!def) ui_frame_round(g, wd->x, wd->y, wd->w, wd->h, UI_CTRL_R, 1, C(UI_C_BORDER));
    else ui_fill(g, wd->x + UI_CTRL_R, wd->y + 1, wd->w - 2 * UI_CTRL_R, 1, UI_ARGB(50, 255, 255, 255));
    ui_color tc = !wd->enabled ? C(UI_C_TEXT_DISABLED) : def ? C(UI_C_ACCENT_TEXT) : C(UI_C_TEXT);
    struct ui_rect b = { wd->x + 12, wd->y, wd->w - 24, wd->h };
    ui_text_box(g, ui_font(def ? UI_FONT_BOLD : UI_FONT_BODY), b, wd->text, tc,
                UI_ALIGN_CENTER | UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    if (has_focus(wd) && focus_visible) focus_ring(g, wd->x, wd->y, wd->w, wd->h, UI_CTRL_R);
}

static void paint_iconbtn(ui_widget *wd, ui_gc *g)
{
    if (wd->enabled && (wd->hover || wd->pressed)) {
        ui_color bg = wd->pressed && wd->hover ? gfx_alpha(C(UI_C_TEXT), 60) : gfx_alpha(C(UI_C_TEXT), 30);
        ui_fill_round(g, wd->x, wd->y, wd->w, wd->h, UI_CTRL_R, bg);
    }
    int s = wd->w >= 40 && wd->h >= 40 ? 24 : 16;
    if (wd->w >= 60 && wd->h >= 60) s = 48;
    int ix = wd->x + (wd->w - s) / 2, iy = wd->y + (wd->h - s) / 2;
    if (!wd->enabled) gfx_icon_tint(g, wd->tip_icon, s, ix, iy, C(UI_C_TEXT_DISABLED));
    else ui_icon(g, wd->tip_icon, s, ix, iy);
    if (has_focus(wd) && focus_visible) focus_ring(g, wd->x, wd->y, wd->w, wd->h, UI_CTRL_R);
}

static int tf_px(ui_widget *wd, int byte)       /* x of a byte offset, relative to the text start */
{
    const struct font *f = ui_font(UI_FONT_BODY);
    if (wd->flags & UI_TF_PASSWORD) {
        int n = 0;
        for (int i = 0; i < byte; i++) if ((wd->text[i] & 0xC0) != 0x80) n++;
        return n * ui_text_width(f, "\xE2\x80\xA2", -1);
    }
    return ui_text_width(f, wd->text, byte);
}

static void tf_scroll(ui_widget *wd)
{
    int vw = wd->w - 24, cx = tf_px(wd, wd->cur);
    if (cx - wd->scroll_x > vw) wd->scroll_x = cx - vw;
    if (cx - wd->scroll_x < 0) wd->scroll_x = cx;
    if (wd->scroll_x < 0) wd->scroll_x = 0;
}

static void paint_textfield(ui_widget *wd, ui_gc *g)
{
    int foc = has_focus(wd);
    ui_color bg = (wd->flags & UI_TF_READONLY) || !wd->enabled ? C(UI_C_WINDOW) : C(UI_C_SURFACE);
    ui_fill_round(g, wd->x, wd->y, wd->w, wd->h, UI_CTRL_R, bg);
    if (foc) ui_frame_round(g, wd->x - 1, wd->y - 1, wd->w + 2, wd->h + 2, UI_CTRL_R + 1, 2, ui_cur_theme.accent);
    else ui_frame_round(g, wd->x, wd->y, wd->w, wd->h, UI_CTRL_R, 1, wd->hover ? C(UI_C_TEXT_DIM) : C(UI_C_BORDER));
    const struct font *f = ui_font(UI_FONT_BODY);
    ui_push(g, wd->x + 12, wd->y, wd->w - 24, wd->h);
    int ty = (wd->h - f->line_h) / 2, ox = -wd->scroll_x;
    if (foc && wd->sel != wd->cur) {
        int a = wd->sel < wd->cur ? wd->sel : wd->cur, b = wd->sel < wd->cur ? wd->cur : wd->sel;
        int xa = tf_px(wd, a), xb = tf_px(wd, b);
        ui_fill(g, ox + xa, ty, xb - xa, f->line_h, gfx_alpha(ui_cur_theme.accent, 150));
    }
    ui_color tc = wd->enabled ? C(UI_C_TEXT) : C(UI_C_TEXT_DISABLED);
    if (wd->flags & UI_TF_PASSWORD) {
        int x = ox;
        for (int i = 0; i < wd->tlen; i++) if ((wd->text[i] & 0xC0) != 0x80) x = ui_text(g, f, x, ty, "\xE2\x80\xA2", -1, tc);
    } else ui_text(g, f, ox, ty, wd->text, wd->tlen, tc);
    if (foc && !(wd->flags & UI_TF_READONLY) && (((wm_now() - caret_t0) / 530) & 1) == 0)
        ui_fill(g, ox + tf_px(wd, wd->cur), ty + 1, 2, f->line_h - 2, ui_cur_theme.accent);
    ui_pop(g);
}

static void paint_checkbox(ui_widget *wd, ui_gc *g)
{
    int s = 20, bx = wd->x, by = wd->y + (wd->h - s) / 2;
    if (wd->value) {
        ui_color a = wd->enabled ? ui_cur_theme.accent : C(UI_C_TEXT_DISABLED);
        if (wd->hover && wd->enabled) a = gfx_lerp(a, 0xFFFFFFFFu, 30) | 0xFF000000u;
        ui_fill_round(g, bx, by, s, s, 5, a);
        gfx_check(g, bx + 1, by + 1, s - 2, C(UI_C_ACCENT_TEXT));
    } else {
        ui_fill_round(g, bx, by, s, s, 5, C(UI_C_SURFACE));
        ui_frame_round(g, bx, by, s, s, 5, wd->hover ? 2 : 1, wd->hover && wd->enabled ? ui_cur_theme.accent : C(UI_C_TEXT_DIM));
    }
    if (has_focus(wd) && focus_visible) focus_ring(g, bx, by, s, s, 5);
    struct ui_rect t = { bx + s + 10, wd->y, wd->w - s - 10, wd->h };
    ui_text_box(g, ui_font(UI_FONT_BODY), t, wd->text, wd->enabled ? C(UI_C_TEXT) : C(UI_C_TEXT_DISABLED),
                UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
}

static int slider_x(ui_widget *wd)
{
    int span = wd->w - 20;
    return wd->x + 10 + (int)((int64_t)span * (wd->value - wd->vmin) / (wd->vmax - wd->vmin));
}

static void paint_slider(ui_widget *wd, ui_gc *g)
{
    int cy = wd->y + wd->h / 2, tx = slider_x(wd);
    ui_fill_round(g, wd->x + 10, cy - 2, wd->w - 20, 4, 2, C(UI_C_BORDER));
    ui_color a = wd->enabled ? ui_cur_theme.accent : C(UI_C_TEXT_DISABLED);
    ui_fill_round(g, wd->x + 10, cy - 2, tx - wd->x - 10, 4, 2, a);
    int r = wd->pressed ? 11 : wd->hover ? 10 : 9;
    gfx_circle(g, tx * 2 + 1, cy * 2, (r + 1) * 2, ui_cur_theme.dark ? UI_ARGB(120, 0, 0, 0) : UI_ARGB(60, 40, 0, 80));
    gfx_circle(g, tx * 2 + 1, cy * 2, r * 2, UI_HEX(0xFFFFFF));
    gfx_circle(g, tx * 2 + 1, cy * 2, 8, a);
    if (has_focus(wd) && focus_visible) gfx_ring(g, tx * 2 + 1, cy * 2, (r + 4) * 2, 4, ui_cur_theme.accent);
}

static void paint_dropdown(ui_widget *wd, ui_gc *g)
{
    ui_color bg = C(UI_C_SURFACE);
    if (wd->hover && wd->enabled) bg = gfx_lerp(bg, ui_cur_theme.dark ? 0xFFFFFFFFu : 0xFF000000u, 12) | 0xFF000000u;
    ui_fill_round(g, wd->x, wd->y, wd->w, wd->h, UI_CTRL_R, bg);
    ui_frame_round(g, wd->x, wd->y, wd->w, wd->h, UI_CTRL_R, 1, C(UI_C_BORDER));
    struct ui_rect t = { wd->x + 12, wd->y, wd->w - 40, wd->h };
    ui_text_box(g, ui_font(UI_FONT_BODY), t, wlabel(wd), wd->enabled ? C(UI_C_TEXT) : C(UI_C_TEXT_DISABLED),
                UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    gfx_chevron(g, wd->x + wd->w - 18, wd->y + wd->h / 2, 10, 0, C(UI_C_TEXT_DIM));
    if (has_focus(wd) && focus_visible) focus_ring(g, wd->x, wd->y, wd->w, wd->h, UI_CTRL_R);
}

static void paint_list(ui_widget *wd, ui_gc *g)
{
    ui_fill_round(g, wd->x, wd->y, wd->w, wd->h, UI_CTRL_R, C(UI_C_SURFACE));
    ui_frame_round(g, wd->x, wd->y, wd->w, wd->h, UI_CTRL_R, 1, has_focus(wd) && focus_visible ? ui_cur_theme.accent : C(UI_C_BORDER));
    const struct font *f = ui_font(UI_FONT_BODY);
    int vis = list_vis(wd), sbw = wd->nrows > vis ? UI_SB_W : 0;
    ui_push(g, wd->x + 2, wd->y + 2, wd->w - 4, wd->h - 4);
    for (int i = wd->top; i < wd->nrows && i <= wd->top + vis; i++) {
        int y = (i - wd->top) * ROW_H, rw = wd->w - 4 - sbw;
        if (i == wd->value) ui_fill_round(g, 2, y + 1, rw - 4, ROW_H - 2, 5, gfx_alpha(ui_cur_theme.accent, has_focus(wd) ? 200 : 130));
        else if (i == wd->hot) ui_fill_round(g, 2, y + 1, rw - 4, ROW_H - 2, 5, gfx_alpha(C(UI_C_TEXT), 22));
        ui_color tc = i == wd->value ? C(UI_C_ACCENT_TEXT) : C(UI_C_TEXT);
        int x = 10;
        if (wd->rows[i].icon > 0) { ui_icon(g, wd->rows[i].icon, 16, x, y + (ROW_H - 16) / 2); x += 24; }
        const char *s = wd->rows[i].text;
        int ty = y + (ROW_H - f->line_h) / 2;
        for (int c = 0; ; c++) {
            const char *tab = strchr(s, '\t');
            int n = tab ? (int)(tab - s) : (int)strlen(s);
            int cw = c < wd->ncols ? wd->cols[c] - (c == 0 ? x - 10 : 0) : rw - x - 8;
            struct ui_rect b = { x, ty, cw - 8, f->line_h };
            char tmp[160];
            if (n > (int)sizeof tmp - 1) n = sizeof tmp - 1;
            memcpy(tmp, s, (size_t)n);
            tmp[n] = 0;
            ui_text_box(g, f, b, tmp, c ? (i == wd->value ? tc : C(UI_C_TEXT_DIM)) : tc, UI_TEXT_ELLIPSIS);
            if (!tab) break;
            x += cw;
            s = tab + 1;
        }
    }
    ui_pop(g);
    paint_scrollbar(g, wd->x + wd->w - UI_SB_W - 1, wd->y + 2, wd->h - 4, 1, wd->top, vis, wd->nrows, wd->sb_drag == 1);
    if (!wd->logged) list_log_rows(wd);
}

static void paint_progress(ui_widget *wd, ui_gc *g)
{
    int h = wd->h < 8 ? wd->h : 8, y = wd->y + (wd->h - h) / 2;
    ui_fill_round(g, wd->x, y, wd->w, h, h / 2, C(UI_C_BORDER));
    if (wd->value >= 0) {
        int fw = (int)((int64_t)wd->w * wd->value / 1000);
        if (fw > 0) {
            ui_push(g, wd->x, y, fw, h);
            ui_fill_round(g, 0, 0, wd->w, h, h / 2, ui_cur_theme.accent);
            ui_pop(g);
        }
    } else {
        int seg = wd->w / 4, pos = (int)(wm_now() / 4 % (uint64_t)(wd->w + seg)) - seg;
        ui_push(g, wd->x, y, wd->w, h);
        ui_fill_round(g, pos, 0, seg, h, h / 2, ui_cur_theme.accent);
        ui_pop(g);
    }
}

static void paint_tabs(ui_widget *wd, ui_gc *g)
{
    const struct font *f = ui_font(UI_FONT_BODY);
    ui_fill(g, wd->x, wd->y + wd->h - 1, wd->w, 1, C(UI_C_BORDER));
    int x = wd->x;
    for (int i = 0; i < wd->nitems; i++) {
        int tw = ui_text_width(f, wd->items[i], -1) + 32;
        if (i == wd->hot && i != wd->value) ui_fill_round(g, x + 2, wd->y + 4, tw - 4, wd->h - 10, 6, gfx_alpha(C(UI_C_TEXT), 20));
        ui_color tc = i == wd->value ? C(UI_C_TEXT) : C(UI_C_TEXT_DIM);
        ui_text(g, i == wd->value ? ui_font(UI_FONT_BOLD) : f, x + 16, wd->y + (wd->h - f->line_h) / 2 - 1, wd->items[i], -1, tc);
        if (i == wd->value) ui_fill_round(g, x + 10, wd->y + wd->h - 3, tw - 20, 3, 1, ui_cur_theme.accent);
        if (i == wd->value && has_focus(wd) && focus_visible) focus_ring(g, x + 4, wd->y + 4, tw - 8, wd->h - 10, 6);
        x += tw;
    }
}

static void paint_group(ui_widget *wd, ui_gc *g)
{
    const struct font *f = ui_font(UI_FONT_SMALL);
    int th = wd->text && wd->text[0] ? f->line_h + 6 : 0;
    ui_fill_round(g, wd->x, wd->y, wd->w, wd->h, 10, ui_cur_theme.dark ? UI_ARGB(60, 0, 0, 0) : UI_ARGB(120, 255, 255, 255));
    ui_frame_round(g, wd->x, wd->y, wd->w, wd->h, 10, 1, C(UI_C_BORDER));
    if (th) ui_text(g, ui_font(UI_FONT_BOLD), wd->x + 14, wd->y + 8, wd->text, -1, C(UI_C_TEXT_DIM));
}

static void paint_image(ui_widget *wd, ui_gc *g)
{
    if (!wd->img.px || !wd->img.w || !wd->img.h) return;
    int w = wd->w, h = (int)((int64_t)wd->img.h * wd->w / wd->img.w);
    if (h > wd->h) { h = wd->h; w = (int)((int64_t)wd->img.w * wd->h / wd->img.h); }
    if (w >= wd->img.w && h >= wd->img.h && wd->img.w <= wd->w && wd->img.h <= wd->h) { w = wd->img.w; h = wd->img.h; }
    ui_image_scaled(g, wd->x + (wd->w - w) / 2, wd->y + (wd->h - h) / 2, w, h, &wd->img);
}

int ui_widget_canvas_paint(ui_widget *wd, ui_gc *g, const struct ui_rect *dirty)
{
    int vw, vh;
    ui_canvas_size(wd, &vw, &vh);
    struct ui_rect v = { wd->x, wd->y, vw, vh }, d;
    if (ui_rect_isect(&d, &v, dirty) && wd->on_event) {
        ui_push(g, wd->x - wd->sx, wd->y - wd->sy, vw + wd->sx, vh + wd->sy);
        gfx_gc_clip_l(g, wd->sx, wd->sy, vw, vh);
        gfx_gc_clip_l(g, -wd->x + wd->sx + d.x, -wd->y + wd->sy + d.y, d.w, d.h);
        struct ui_event ev = { .type = UI_EV_PAINT };
        ev.win = H(wd);
        ev.widget = wd;
        ev.paint.gc = g;
        ev.paint.x = d.x - wd->x + wd->sx; ev.paint.y = d.y - wd->y + wd->sy; ev.paint.w = d.w; ev.paint.h = d.h;
        wd->on_event(&ev);
        ui_pop(g);
    }
    if (sb_v(wd)) {
        ui_fill(g, wd->x + vw, wd->y, UI_SB_W, wd->h, C(UI_C_SURFACE));
        paint_scrollbar(g, wd->x + vw, wd->y, vh, 1, wd->sy, vh, wd->ext_h, wd->sb_drag == 1);
    }
    if (sb_h(wd)) {
        ui_fill(g, wd->x, wd->y + vh, wd->w, UI_SB_W, C(UI_C_SURFACE));
        paint_scrollbar(g, wd->x, wd->y + vh, vw, 0, wd->sx, vw, wd->ext_w, wd->sb_drag == 2);
    }
    if (has_focus(wd) && focus_visible && (wd->flags & UI_CANVAS_FOCUSABLE))
        ui_frame(g, wd->x, wd->y, wd->w, wd->h, 2, gfx_alpha(ui_cur_theme.accent, 180));
    return 0;
}

void ui_widget_paint_one(ui_widget *wd, ui_gc *g)
{
    switch (wd->type) {
    case WT_LABEL: {
        struct ui_rect b = { wd->x, wd->y, wd->w, wd->h };
        uint32_t fl = wd->flags;
        ui_text_box(g, ui_font(fl & 0x10000 ? UI_FONT_HEADING : fl & 0x20000 ? UI_FONT_SMALL : UI_FONT_BODY), b, wd->text,
                    wd->enabled ? (fl & 0x40000 ? C(UI_C_TEXT_DIM) : C(UI_C_TEXT)) : C(UI_C_TEXT_DISABLED), fl & 0xFFFF);
        break;
    }
    case WT_BUTTON: paint_button(wd, g); break;
    case WT_ICONBTN: paint_iconbtn(wd, g); break;
    case WT_TEXTFIELD: paint_textfield(wd, g); break;
    case WT_CHECKBOX: paint_checkbox(wd, g); break;
    case WT_SLIDER: paint_slider(wd, g); break;
    case WT_DROPDOWN: paint_dropdown(wd, g); break;
    case WT_LIST: paint_list(wd, g); break;
    case WT_PROGRESS: paint_progress(wd, g); break;
    case WT_TABS: paint_tabs(wd, g); break;
    case WT_GROUP: paint_group(wd, g); break;
    case WT_IMAGE: paint_image(wd, g); break;
    }
}

void ui_widgets_paint(struct ui_window *w, ui_gc *g, const struct ui_rect *dirty)
{
    for (ui_widget *wd = w->widgets; wd; wd = wd->next) {
        if (!wd->visible) continue;
        struct ui_rect r = { wd->x - 4, wd->y - 4, wd->w + 8, wd->h + 8 }, t;
        if (!ui_rect_isect(&t, &r, dirty)) continue;
        if (wd->type == WT_CANVAS) ui_widget_canvas_paint(wd, g, dirty);
        else ui_widget_paint_one(wd, g);
    }
}

/* ------------------------------------------------------------------ hit tests */
ui_widget *ui_widget_at(struct ui_window *w, int x, int y)
{
    ui_widget *hit = 0;
    for (ui_widget *wd = w->widgets; wd; wd = wd->next) {
        if (!wd->visible || wd->type == WT_LABEL || wd->type == WT_GROUP || wd->type == WT_PROGRESS) continue;
        if (x >= wd->x && y >= wd->y && x < wd->x + wd->w && y < wd->y + wd->h) hit = wd;
    }
    return hit;
}

int ui_widget_focusable(ui_widget *wd)
{
    if (!wd->visible || !wd->enabled) return 0;
    switch (wd->type) {
    case WT_BUTTON: case WT_ICONBTN: case WT_TEXTFIELD: case WT_CHECKBOX: case WT_SLIDER:
    case WT_DROPDOWN: case WT_LIST: case WT_TABS: return 1;
    case WT_CANVAS: return (wd->flags & UI_CANVAS_FOCUSABLE) != 0;
    }
    return 0;
}

void ui_widget_focus_next(struct ui_window *w, int back)
{
    ui_widget *list[64];
    int n = 0, cur = -1;
    for (ui_widget *wd = w->widgets; wd && n < 64; wd = wd->next)
        if (ui_widget_focusable(wd)) { if (wd == w->focus) cur = n; list[n++] = wd; }
    if (!n) return;
    int k = cur < 0 ? (back ? n - 1 : 0) : (cur + (back ? n - 1 : 1)) % n;
    focus_visible = 1;
    ui_widget_focus(list[k]);
    if (list[k]->type == WT_TEXTFIELD) ui_textfield_select_all(list[k]);
}

/* ------------------------------------------------------------------ text editing */
static int u8_prev(const char *s, int i) { if (i <= 0) return 0; i--; while (i > 0 && (s[i] & 0xC0) == 0x80) i--; return i; }
static int u8_next(const char *s, int n, int i) { if (i >= n) return n; i++; while (i < n && (s[i] & 0xC0) == 0x80) i++; return i; }
static int is_word(char c) { return k_isalnum((uint8_t)c) || c == '_' || (c & 0x80); }

static int word_left(ui_widget *wd, int i)
{
    while (i > 0 && !is_word(wd->text[i - 1])) i--;
    while (i > 0 && is_word(wd->text[i - 1])) i--;
    return i;
}

static int word_right(ui_widget *wd, int i)
{
    while (i < wd->tlen && !is_word(wd->text[i])) i++;
    while (i < wd->tlen && is_word(wd->text[i])) i++;
    return i;
}

static void tf_delete_sel(ui_widget *wd)
{
    int a = wd->sel < wd->cur ? wd->sel : wd->cur, b = wd->sel < wd->cur ? wd->cur : wd->sel;
    if (a == b) return;
    memmove(wd->text + a, wd->text + b, (size_t)(wd->tlen - b + 1));
    wd->tlen -= b - a;
    wd->cur = wd->sel = a;
}

static void tf_insert(ui_widget *wd, const char *s, int n)
{
    tf_delete_sel(wd);
    if (wd->tlen + n + 1 > wd->tcap) {
        int cap = (wd->tlen + n + 1) * 2;
        char *t = kmalloc((size_t)cap);
        if (!t) return;
        memcpy(t, wd->text, (size_t)wd->tlen + 1);
        kmfree(wd->text);
        wd->text = t;
        wd->tcap = cap;
    }
    memmove(wd->text + wd->cur + n, wd->text + wd->cur, (size_t)(wd->tlen - wd->cur + 1));
    memcpy(wd->text + wd->cur, s, (size_t)n);
    wd->tlen += n;
    wd->cur += n;
    wd->sel = wd->cur;
}

static int tf_hit(ui_widget *wd, int x)
{
    int rel = x - wd->x - 12 + wd->scroll_x, best = 0, bd = 1 << 30;
    for (int i = 0; i <= wd->tlen; i = u8_next(wd->text, wd->tlen, i)) {
        int d = tf_px(wd, i) - rel;
        if (d < 0) d = -d;
        if (d < bd) { bd = d; best = i; }
        if (i == wd->tlen) break;
    }
    return best;
}

static int tf_key(ui_widget *wd, const struct input_key *k)
{
    if (!k->down) return 0;
    int ro = (wd->flags & UI_TF_READONLY) != 0, ctrl = (k->mods & MOD_CTRL) != 0, shift = (k->mods & MOD_SHIFT) != 0;
    int changed = 0, moved = 0, np = wd->cur;
    switch (k->code) {
    case KEY_LEFT: np = ctrl ? word_left(wd, wd->cur) : (!shift && wd->sel != wd->cur ? (wd->sel < wd->cur ? wd->sel : wd->cur) : u8_prev(wd->text, wd->cur)); moved = 1; break;
    case KEY_RIGHT: np = ctrl ? word_right(wd, wd->cur) : (!shift && wd->sel != wd->cur ? (wd->sel > wd->cur ? wd->sel : wd->cur) : u8_next(wd->text, wd->tlen, wd->cur)); moved = 1; break;
    case KEY_HOME: np = 0; moved = 1; break;
    case KEY_END: np = wd->tlen; moved = 1; break;
    case KEY_BACKSPACE:
        if (ro) return 1;
        if (wd->sel == wd->cur) wd->sel = ctrl ? word_left(wd, wd->cur) : u8_prev(wd->text, wd->cur);
        tf_delete_sel(wd);
        changed = 1;
        break;
    case KEY_DELETE:
        if (ro) return 1;
        if (wd->sel == wd->cur) wd->sel = ctrl ? word_right(wd, wd->cur) : u8_next(wd->text, wd->tlen, wd->cur);
        tf_delete_sel(wd);
        changed = 1;
        break;
    case KEY_ENTER: case KEY_KPENTER:
        /* a password never reaches the log (it goes to the log too) */
        ui_mk("ui: enter \"%s\" \"%s\"", wd->win->title, log_text(wd, -1));
        send(wd, UI_EV_COMMAND, 0, wd->text);
        return 1;
    case KEY_TAB: case KEY_ESC: case KEY_UP: case KEY_DOWN: case KEY_PAGEUP: case KEY_PAGEDOWN:
        return 0;
    default:
        if (ctrl && k->code == KEY_A) { wd->sel = 0; wd->cur = wd->tlen; ui_widget_invalidate(wd); return 1; }
        if (ctrl && (k->code == KEY_C || k->code == KEY_X)) {
            int a = wd->sel < wd->cur ? wd->sel : wd->cur, b = wd->sel < wd->cur ? wd->cur : wd->sel;
            if (a != b && !(wd->flags & UI_TF_PASSWORD)) ui_clipboard_set(wd->text + a, (size_t)(b - a));
            if (k->code == KEY_X && !ro && a != b) { tf_delete_sel(wd); changed = 1; break; }
            return 1;
        }
        if (ctrl && k->code == KEY_V) {
            if (ro) return 1;
            char buf[512];
            int n = ui_clipboard_get(buf, sizeof buf);
            if (n > (int)sizeof buf - 1) n = sizeof buf - 1;
            for (int i = 0; i < n; i++) if (buf[i] == '\n' || buf[i] == '\r' || buf[i] == '\t') buf[i] = ' ';
            if (n > 0) { tf_insert(wd, buf, n); changed = 1; }
            break;
        }
        if (ctrl || (k->mods & MOD_LALT)) return 0;
        if (k->ch >= 32 && k->ch != 0x7F) {
            if (ro) return 1;
            char u[4];
            int n = utf8_encode(k->ch, u);
            tf_insert(wd, u, n);
            changed = 1;
            break;
        }
        return 0;
    }
    if (moved) {
        wd->cur = np;
        if (!shift) wd->sel = np;
    }
    caret_t0 = wm_now();
    tf_scroll(wd);
    ui_widget_invalidate(wd);
    if (changed) send(wd, UI_EV_CHANGED, 0, wd->text);
    return 1;
}

/* ------------------------------------------------------------------ dropdown */
static void dropdown_cb(void *arg, int command, int index)
{
    ui_widget *wd = arg;
    (void)command;
    if (index < 0) return;
    ui_widget_set_dropdown_value(wd, index);
}

void ui_widget_set_dropdown_value(ui_widget *wd, int v)
{
    if (v == wd->value) return;
    wd->value = clampv(wd, v);
    ui_widget_invalidate(wd);
    ui_mk("ui: pick \"%s\" \"%s\"", wd->win->title, wlabel(wd));
    log_widget(wd);
    send(wd, UI_EV_CHANGED, wd->value, wlabel(wd));
}

static void dropdown_open(ui_widget *wd)
{
    struct ui_menu_item it[32];
    int n = wd->nitems < 32 ? wd->nitems : 32;
    for (int i = 0; i < n; i++) {
        it[i] = (struct ui_menu_item){ wd->items[i], i + 1, 0, 0, i == wd->value ? UI_MI_CHECKED : 0, 0, 0 };
    }
    struct ui_rect c;
    wm_content_rect(wd->win, &c);
    ui_menu_popup_cb(c.x + wd->x, c.y + wd->y + wd->h + 4, it, n, wd->win->title, dropdown_cb, wd, wd->w);
}

/* ------------------------------------------------------------------ mouse */
static void slider_set_from(ui_widget *wd, int x)
{
    int span = wd->w - 20;
    int v = wd->vmin + (int)(((int64_t)(x - wd->x - 10) * (wd->vmax - wd->vmin) + span / 2) / (span > 0 ? span : 1));
    v = clampv(wd, v);
    if (v != wd->value) { wd->value = v; ui_widget_invalidate(wd); send(wd, UI_EV_CHANGED, v, 0); }
}

static int tabs_hit(ui_widget *wd, int x)
{
    const struct font *f = ui_font(UI_FONT_BODY);
    int tx = wd->x;
    for (int i = 0; i < wd->nitems; i++) {
        int tw = ui_text_width(f, wd->items[i], -1) + 32;
        if (x >= tx && x < tx + tw) return i;
        tx += tw;
    }
    return -1;
}

static int sb_thumb(int len, int pos, int view, int total, int *tl)
{
    *tl = len * view / total;
    if (*tl < 28) *tl = 28;
    return (int)((int64_t)(len - *tl) * pos / (total - view));
}

static int canvas_mouse(ui_widget *wd, const struct ui_event *ev)
{
    int vw, vh;
    ui_canvas_size(wd, &vw, &vh);
    int x = ev->mouse.x, y = ev->mouse.y;
    if (ev->type == UI_EV_WHEEL) {
        struct ui_event e = *ev;
        e.widget = wd;
        e.wheel.x = x - wd->x + wd->sx; e.wheel.y = y - wd->y + wd->sy;
        if (wd->on_event && wd->on_event(&e)) return 1;
        if (sb_v(wd) && ev->wheel.dy) ui_canvas_scroll_to(wd, wd->sx, wd->sy - ev->wheel.dy * 48);
        else if (sb_h(wd)) ui_canvas_scroll_to(wd, wd->sx - (ev->wheel.dx ? ev->wheel.dx : ev->wheel.dy) * 48, wd->sy);
        return 1;
    }
    if (ev->type == UI_EV_MOUSE_DOWN && ev->mouse.button == INPUT_BTN_LEFT) {
        if (sb_v(wd) && x >= wd->x + vw && wd->ext_h > vh) {
            int tl, tp = sb_thumb(vh, wd->sy, vh, wd->ext_h, &tl), ry = y - wd->y;
            if (ry >= tp && ry < tp + tl) { wd->sb_drag = 1; wd->sb_grab = ry - tp; }
            else ui_canvas_scroll_to(wd, wd->sx, wd->sy + (ry < tp ? -vh : vh));
            return 1;
        }
        if (sb_h(wd) && y >= wd->y + vh && wd->ext_w > vw) {
            int tl, tp = sb_thumb(vw, wd->sx, vw, wd->ext_w, &tl), rx = x - wd->x;
            if (rx >= tp && rx < tp + tl) { wd->sb_drag = 2; wd->sb_grab = rx - tp; }
            else ui_canvas_scroll_to(wd, wd->sx + (rx < tp ? -vw : vw), wd->sy);
            return 1;
        }
    }
    if (wd->sb_drag) {
        if (ev->type == UI_EV_MOUSE_MOVE) {
            int tl;
            if (wd->sb_drag == 1) {
                sb_thumb(vh, wd->sy, vh, wd->ext_h, &tl);
                int tp = y - wd->y - wd->sb_grab;
                ui_canvas_scroll_to(wd, wd->sx, vh > tl ? (int)((int64_t)tp * (wd->ext_h - vh) / (vh - tl)) : 0);
            } else {
                sb_thumb(vw, wd->sx, vw, wd->ext_w, &tl);
                int tp = x - wd->x - wd->sb_grab;
                ui_canvas_scroll_to(wd, vw > tl ? (int)((int64_t)tp * (wd->ext_w - vw) / (vw - tl)) : 0, wd->sy);
            }
        } else if (ev->type == UI_EV_MOUSE_UP) { wd->sb_drag = 0; ui_widget_invalidate(wd); }
        return 1;
    }
    if (ev->type == UI_EV_MOUSE_DOWN && (wd->flags & UI_CANVAS_FOCUSABLE)) { focus_visible = 0; ui_widget_focus(wd); }
    if (!wd->on_event) return 0;
    struct ui_event e = *ev;
    e.widget = wd;
    e.mouse.x = x - wd->x + wd->sx;
    e.mouse.y = y - wd->y + wd->sy;
    wd->on_event(&e);
    return 1;
}

static int list_mouse(ui_widget *wd, const struct ui_event *ev)
{
    int vis = list_vis(wd), y = ev->mouse.y - wd->y - 2;
    int sbx = wd->x + wd->w - UI_SB_W - 1;
    if (ev->type == UI_EV_WHEEL) {
        int nt = wd->top - ev->wheel.dy * 3;
        if (nt > wd->nrows - vis) nt = wd->nrows - vis;
        if (nt < 0) nt = 0;
        if (nt != wd->top) { wd->top = nt; wd->logged = 0; ui_widget_invalidate(wd); }
        return 1;
    }
    if (ev->type == UI_EV_MOUSE_DOWN && wd->nrows > vis && ev->mouse.x >= sbx) {
        int tl, len = wd->h - 4, tp = sb_thumb(len, wd->top, vis, wd->nrows, &tl);
        if (y >= tp && y < tp + tl) { wd->sb_drag = 1; wd->sb_grab = y - tp; }
        else { wd->top += y < tp ? -vis : vis; list_scroll_into(wd, wd->top < 0 ? 0 : wd->top); wd->logged = 0; ui_widget_invalidate(wd); }
        return 1;
    }
    if (wd->sb_drag) {
        if (ev->type == UI_EV_MOUSE_MOVE) {
            int tl, len = wd->h - 4;
            sb_thumb(len, wd->top, vis, wd->nrows, &tl);
            int nt = len > tl ? (int)((int64_t)(y - wd->sb_grab) * (wd->nrows - vis) / (len - tl)) : 0;
            if (nt > wd->nrows - vis) nt = wd->nrows - vis;
            if (nt < 0) nt = 0;
            if (nt != wd->top) { wd->top = nt; wd->logged = 0; ui_widget_invalidate(wd); }
        } else if (ev->type == UI_EV_MOUSE_UP) { wd->sb_drag = 0; ui_widget_invalidate(wd); }
        return 1;
    }
    int row = y >= 0 ? wd->top + y / ROW_H : -1;
    if (row >= wd->nrows) row = -1;
    if (ev->type == UI_EV_MOUSE_MOVE) {
        if (row != wd->hot) { wd->hot = row; ui_widget_invalidate(wd); }
        return 1;
    }
    if (ev->type == UI_EV_MOUSE_DOWN) {
        focus_visible = 0;
        ui_widget_focus(wd);
        if (row >= 0 && row != wd->value) {
            wd->value = row;
            ui_widget_invalidate(wd);
            ui_mk("ui: select \"%s\" \"%s\"", wd->win->title, log_text(wd, row));
            send(wd, UI_EV_CHANGED, row, wd->rows[row].text);
        }
        if (row >= 0 && ev->mouse.clicks == 2 && ev->mouse.button == INPUT_BTN_LEFT) {
            ui_mk("ui: activate \"%s\" \"%s\"", wd->win->title, log_text(wd, row));
            send(wd, UI_EV_COMMAND, row, wd->rows[row].text);
            return 1;
        }
        return ev->mouse.button == INPUT_BTN_LEFT;       /* right clicks also reach the window (context menus) */
    }
    return 1;
}

int ui_widget_mouse(ui_widget *wd, const struct ui_event *ev)
{
    if (!wd->enabled) return 1;
    int inside = ev->mouse.x >= wd->x && ev->mouse.y >= wd->y && ev->mouse.x < wd->x + wd->w && ev->mouse.y < wd->y + wd->h;
    int left = ev->mouse.button == INPUT_BTN_LEFT;
    switch (wd->type) {
    case WT_CANVAS: return canvas_mouse(wd, ev);
    case WT_LIST: return list_mouse(wd, ev);
    case WT_BUTTON: case WT_ICONBTN:
        if (ev->type == UI_EV_MOUSE_DOWN && left) { wd->pressed = 1; focus_visible = 0; ui_widget_focus(wd); ui_widget_invalidate(wd); return 1; }
        if (ev->type == UI_EV_MOUSE_MOVE) { if (wd->hover != inside) { wd->hover = inside; ui_widget_invalidate(wd); } return 1; }
        if (ev->type == UI_EV_MOUSE_UP && left) {
            int fire = wd->pressed && inside;
            wd->pressed = 0;
            ui_widget_invalidate(wd);
            if (fire) {
                ui_mk("ui: button \"%s\" \"%s\"", wd->win->title, wlabel(wd));
                send(wd, UI_EV_COMMAND, 0, wlabel(wd));
            }
            return 1;
        }
        return ev->type != UI_EV_WHEEL;
    case WT_TEXTFIELD:
        if (ev->type == UI_EV_MOUSE_DOWN && left) {
            ui_widget_focus(wd);
            int p = tf_hit(wd, ev->mouse.x);
            if (ev->mouse.clicks >= 2) { wd->sel = 0; wd->cur = wd->tlen; }
            else { wd->cur = p; if (!(ev->mouse.mods & MOD_SHIFT)) wd->sel = p; }
            wd->pressed = 1;
            caret_t0 = wm_now();
            ui_widget_invalidate(wd);
            return 1;
        }
        if (ev->type == UI_EV_MOUSE_MOVE && wd->pressed) {
            int p = tf_hit(wd, ev->mouse.x);
            if (p != wd->cur) { wd->cur = p; tf_scroll(wd); ui_widget_invalidate(wd); }
            return 1;
        }
        if (ev->type == UI_EV_MOUSE_UP) { wd->pressed = 0; return 1; }
        return ev->type == UI_EV_MOUSE_MOVE;
    case WT_CHECKBOX:
        if (ev->type == UI_EV_MOUSE_DOWN && left) { wd->pressed = 1; focus_visible = 0; ui_widget_focus(wd); return 1; }
        if (ev->type == UI_EV_MOUSE_MOVE) { if (wd->hover != inside) { wd->hover = inside; ui_widget_invalidate(wd); } return 1; }
        if (ev->type == UI_EV_MOUSE_UP && left) {
            if (wd->pressed && inside) {
                wd->value = !wd->value;
                ui_widget_invalidate(wd);
                ui_mk("ui: check \"%s\" \"%s\" %d", wd->win->title, wd->text, wd->value);
                send(wd, UI_EV_CHANGED, wd->value, 0);
            }
            wd->pressed = 0;
            return 1;
        }
        return 1;
    case WT_SLIDER:
        if (ev->type == UI_EV_MOUSE_DOWN && left) { wd->pressed = 1; focus_visible = 0; ui_widget_focus(wd); slider_set_from(wd, ev->mouse.x); return 1; }
        if (ev->type == UI_EV_MOUSE_MOVE) {
            if (wd->pressed) slider_set_from(wd, ev->mouse.x);
            else if (wd->hover != inside) { wd->hover = inside; ui_widget_invalidate(wd); }
            return 1;
        }
        if (ev->type == UI_EV_MOUSE_UP && left && wd->pressed) {
            wd->pressed = 0;
            ui_widget_invalidate(wd);
            ui_mk("ui: slider \"%s\" %d", wd->win->title, wd->value);
            return 1;
        }
        if (ev->type == UI_EV_WHEEL) {
            int st = (wd->vmax - wd->vmin) / 20;
            ui_widget_set_value(wd, wd->value + ev->wheel.dy * (st ? st : 1));
            send(wd, UI_EV_CHANGED, wd->value, 0);
            return 1;
        }
        return 1;
    case WT_DROPDOWN:
        if (ev->type == UI_EV_MOUSE_DOWN && left) { focus_visible = 0; ui_widget_focus(wd); dropdown_open(wd); return 1; }
        if (ev->type == UI_EV_MOUSE_MOVE) { if (wd->hover != inside) { wd->hover = inside; ui_widget_invalidate(wd); } }
        return 1;
    case WT_TABS: {
        int t = tabs_hit(wd, ev->mouse.x);
        if (ev->type == UI_EV_MOUSE_MOVE) { if (t != wd->hot) { wd->hot = t; ui_widget_invalidate(wd); } return 1; }
        if (ev->type == UI_EV_MOUSE_DOWN && left && t >= 0) {
            focus_visible = 0;
            ui_widget_focus(wd);
            if (t != wd->value) {
                wd->value = t;
                ui_widget_invalidate(wd);
                ui_mk("ui: tab \"%s\" \"%s\"", wd->win->title, wd->items[t]);
                send(wd, UI_EV_CHANGED, t, wd->items[t]);
            }
        }
        return 1;
    }
    }
    return 0;
}

/* ------------------------------------------------------------------ keys */
int ui_widget_key(ui_widget *wd, const struct ui_event *ev)
{
    const struct input_key *k = &ev->key;
    if (wd->type == WT_CANVAS) {
        if (!wd->on_event) return 0;
        struct ui_event e = *ev;
        e.win = H(wd);
        e.widget = wd;
        return wd->on_event(&e);
    }
    if (wd->type == WT_TEXTFIELD) return tf_key(wd, k);
    if (!k->down) return 0;
    switch (wd->type) {
    case WT_BUTTON: case WT_ICONBTN:
        if (k->code == KEY_SPACE || k->code == KEY_ENTER) {
            ui_mk("ui: button \"%s\" \"%s\"", wd->win->title, wlabel(wd));
            send(wd, UI_EV_COMMAND, 0, wlabel(wd));
            return 1;
        }
        return 0;
    case WT_CHECKBOX:
        if (k->code == KEY_SPACE) { wd->value = !wd->value; ui_widget_invalidate(wd); send(wd, UI_EV_CHANGED, wd->value, 0); return 1; }
        return 0;
    case WT_SLIDER: {
        int st = (wd->vmax - wd->vmin) / 20, v = wd->value;
        if (!st) st = 1;
        if (k->code == KEY_LEFT || k->code == KEY_DOWN) v -= st;
        else if (k->code == KEY_RIGHT || k->code == KEY_UP) v += st;
        else if (k->code == KEY_HOME) v = wd->vmin;
        else if (k->code == KEY_END) v = wd->vmax;
        else return 0;
        v = clampv(wd, v);
        if (v != wd->value) { wd->value = v; ui_widget_invalidate(wd); send(wd, UI_EV_CHANGED, v, 0); }
        return 1;
    }
    case WT_DROPDOWN:
        if (k->code == KEY_SPACE || k->code == KEY_ENTER) { dropdown_open(wd); return 1; }
        if (k->code == KEY_UP && wd->value > 0) { ui_widget_set_dropdown_value(wd, wd->value - 1); return 1; }
        if (k->code == KEY_DOWN && wd->value < wd->nitems - 1) { ui_widget_set_dropdown_value(wd, wd->value + 1); return 1; }
        return 0;
    case WT_TABS:
        if ((k->code == KEY_LEFT && wd->value > 0) || (k->code == KEY_RIGHT && wd->value < wd->nitems - 1)) {
            wd->value += k->code == KEY_LEFT ? -1 : 1;
            ui_widget_invalidate(wd);
            send(wd, UI_EV_CHANGED, wd->value, wd->items[wd->value]);
            return 1;
        }
        return 0;
    case WT_LIST: {
        int vis = list_vis(wd), r = wd->value;
        if (k->code == KEY_ENTER && r >= 0) {
            ui_mk("ui: activate \"%s\" \"%s\"", wd->win->title, log_text(wd, r));
            send(wd, UI_EV_COMMAND, r, wd->rows[r].text);
            return 1;
        }
        if (k->code == KEY_UP) r = r < 0 ? 0 : r - 1;
        else if (k->code == KEY_DOWN) r = r + 1;
        else if (k->code == KEY_HOME) r = 0;
        else if (k->code == KEY_END) r = wd->nrows - 1;
        else if (k->code == KEY_PAGEUP) r -= vis;
        else if (k->code == KEY_PAGEDOWN) r += vis;
        else return 0;
        if (r >= wd->nrows) r = wd->nrows - 1;
        if (r < 0) r = wd->nrows ? 0 : -1;
        if (r != wd->value && r >= 0) {
            ui_list_select(wd, r);
            send(wd, UI_EV_CHANGED, r, wd->rows[r].text);
        }
        return 1;
    }
    }
    return 0;
}

/* ------------------------------------------------------------------ tick: caret, progress, tooltips */
int ui_widget_wants_tick(void) { return 0; }

static void tip_hide(void)
{
    if (tip_layer) { wm_layer_free(tip_layer); tip_layer = 0; }
}

void ui_widgets_tick(void)
{
    static uint64_t last_blink;
    uint64_t now = wm_now();
    struct ui_window *fw = wm_focused();
    if (fw && fw->focus && fw->focus->type == WT_TEXTFIELD && now - last_blink >= 530) {
        last_blink = now;
        ui_widget_invalidate(fw->focus);
    }
    /* indeterminate progress bars animate */
    for (int i = 0; ; i++) {
        struct ui_window *w = wm_win_by_index(i);
        if (!w) break;
        for (ui_widget *wd = w->widgets; wd; wd = wd->next)
            if (wd->type == WT_PROGRESS && wd->value < 0 && wd->visible && !w->minimized) ui_widget_invalidate(wd);
    }
    /* tooltips: icon buttons, after 600 ms of hover */
    ui_widget *h = 0;
    for (int i = 0; ; i++) {
        struct ui_window *w = wm_win_by_index(i);
        if (!w) break;
        if (w->hover && w->hover->type == WT_ICONBTN && w->hover->tip && w->hover->hover) h = w->hover;
    }
    if (h != tip_wd) { tip_wd = h; tip_since = now; tip_hide(); }
    if (tip_wd && !tip_layer && now - tip_since > 600) {
        const struct font *f = ui_font(UI_FONT_SMALL);
        int tw = ui_text_width(f, tip_wd->tip, -1) + 20, th = f->line_h + 10, px, py;
        wm_pointer(&px, &py);
        int x = px + 4, y = py + 24;
        if (x + tw > wm_screen_w()) x = wm_screen_w() - tw;
        tip_layer = wm_layer_new(LK_TIP, x, y, tw, th, 0);
        if (tip_layer) {
            ui_gc g;
            wm_layer_gc(tip_layer, &g);
            ui_fill(&g, 0, 0, tw, th, ui_tint(UI_T_TIP));
            ui_text(&g, f, 10, 5, tip_wd->tip, -1, ui_tint(UI_T_TIP_TEXT));
            tip_layer->radius = 6;
            tip_layer->shadow = GFX_SH_SMALL;
            tip_layer->visible = 1;
            wm_layer_damage(tip_layer);
        }
    }
}
