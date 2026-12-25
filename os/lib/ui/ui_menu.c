/* ui_menu.c -- the menus: window menu bars with accelerators, context
 * (popup) menus, submenus and the dropdown widget's list.  Open menus are a
 * stack of layers above every window; a click anywhere else closes them. */
#include "ui_priv.h"
#include "input.h"
#ifndef UI_BACKEND_WAYLAND
#include "devshell.h"     /* popup menus go to a version-2 dv-shell */
#endif

#define MENU_DEPTH 4
#define MENU_ITEMS 40

struct omenu {
    struct ui_layer *L;
    struct ui_menu_item it[MENU_ITEMS];
    int n, hot;
    int x, y, w, h;
    struct ui_window *win;       /* COMMAND goes here (when cb is 0) */
    ui_menu_cb cb;
    void *arg;
    int bar;                     /* index in win's menu bar, or -1 */
    char title[64];
};
static struct omenu stack[MENU_DEPTH];
static int depth;
static int press_in_menu;

int ui_menu_open_any(void) { return depth > 0; }

/* ------------------------------------------------------------------ helpers */
uint32_t ui_menu_flags(struct ui_window *w, int command, uint32_t base)
{
    if (w) for (int i = 0; i < w->nmbflags; i++) if (w->mbflags[i].command == command) return w->mbflags[i].flags;
    return base;
}

void ui_menu_set_flags(ui_window *h, int command, uint32_t flags)
{
    struct ui_window *w = wm_win(h);
    if (!w) return;
    for (int i = 0; i < w->nmbflags; i++)
        if (w->mbflags[i].command == command) { w->mbflags[i].flags = flags; w->frame_dirty = 1; return; }
    if (w->nmbflags < (int)(sizeof w->mbflags / sizeof w->mbflags[0])) {
        w->mbflags[w->nmbflags].command = command;
        w->mbflags[w->nmbflags].flags = flags;
        w->nmbflags++;
    }
}

static void accel_name(uint16_t mods, uint16_t code, char *out, int cap)
{
    char k[12];
    k[0] = 0;
    if (code >= KEY_A && code <= KEY_Z) { k[0] = (char)('A' + code - KEY_A); k[1] = 0; }
    else if (code >= KEY_1 && code <= KEY_9) { k[0] = (char)('1' + code - KEY_1); k[1] = 0; }
    else if (code == KEY_0) strlcpy(k, "0", sizeof k);
    else if (code >= KEY_F1 && code <= KEY_F12) ksnprintf(k, sizeof k, "F%d", code - KEY_F1 + 1);
    else switch (code) {
        case KEY_DELETE: strlcpy(k, "Del", sizeof k); break;
        case KEY_ENTER: strlcpy(k, "Enter", sizeof k); break;
        case KEY_TAB: strlcpy(k, "Tab", sizeof k); break;
        case KEY_ESC: strlcpy(k, "Esc", sizeof k); break;
        case KEY_EQUAL: strlcpy(k, "+", sizeof k); break;
        case KEY_MINUS: strlcpy(k, "-", sizeof k); break;
        default: break;
    }
    ksnprintf(out, (size_t)cap, "%s%s%s%s", mods & MOD_CTRL ? "Ctrl+" : "", mods & MOD_ALT ? "Alt+" : "",
              mods & MOD_SHIFT ? "Shift+" : "", k);
}

static int item_h(const struct ui_menu_item *it) { return it->label ? UI_MENU_ROW : UI_MENU_SEP; }

static uint32_t item_flags(struct omenu *m, int i)
{
    return ui_menu_flags(m->win, m->it[i].command, m->it[i].flags);
}

static int item_at(struct omenu *m, int sx, int sy)
{
    if (sx < m->x || sx >= m->x + m->w) return -1;
    int y = m->y + 6;
    for (int i = 0; i < m->n; i++) {
        int h = item_h(&m->it[i]);
        if (sy >= y && sy < y + h) return m->it[i].label ? i : -1;
        y += h;
    }
    return -1;
}

static int item_y(struct omenu *m, int k)
{
    int y = 6;
    for (int i = 0; i < k; i++) y += item_h(&m->it[i]);
    return y;
}

/* ------------------------------------------------------------------ painting */
static void menu_paint(struct omenu *m)
{
    ui_gc g;
    wm_layer_gc(m->L, &g);
    const struct font *f = ui_font(UI_FONT_BODY);
    int dark = ui_cur_theme.dark;
    ui_fill(&g, 0, 0, m->w, m->h, dark ? UI_HEX(0x16312F) : UI_HEX(0xFFFFFF));
    ui_frame_round(&g, 0, 0, m->w, m->h, UI_MENU_R, 1, ui_color_of(UI_C_BORDER));
    int y = 6;
    for (int i = 0; i < m->n; i++) {
        const struct ui_menu_item *it = &m->it[i];
        if (!it->label) {
            ui_fill(&g, 10, y + UI_MENU_SEP / 2, m->w - 20, 1, ui_color_of(UI_C_BORDER));
            y += UI_MENU_SEP;
            continue;
        }
        uint32_t fl = item_flags(m, i);
        int dis = (fl & UI_MI_DISABLED) != 0, hot = i == m->hot && !dis;
        if (hot) ui_fill_round(&g, 5, y, m->w - 10, UI_MENU_ROW, 6, ui_cur_theme.accent);
        ui_color tc = dis ? ui_color_of(UI_C_TEXT_DISABLED) : hot ? ui_color_of(UI_C_ACCENT_TEXT) : ui_color_of(UI_C_TEXT);
        if (fl & UI_MI_CHECKED) gfx_check(&g, 12, y + (UI_MENU_ROW - 14) / 2, 14, hot ? tc : ui_cur_theme.accent);
        int ty = y + (UI_MENU_ROW - f->line_h) / 2;
        ui_text(&g, f, 34, ty, it->label, -1, tc);
        if (it->key_code) {
            char a[32];
            accel_name(it->key_mods, it->key_code, a, sizeof a);
            int aw = ui_text_width(f, a, -1);
            ui_text(&g, f, m->w - 16 - aw, ty, a, -1, hot ? tc : ui_color_of(UI_C_TEXT_DIM));
        }
        if (it->sub) gfx_chevron(&g, m->w - 18, y + UI_MENU_ROW / 2, 8, 2, tc);
        y += UI_MENU_ROW;
    }
    wm_layer_damage(m->L);
}

static void log_items(struct omenu *m)
{
    int y = m->y + 6;
    for (int i = 0; i < m->n; i++) {
        if (m->it[i].label) ui_mk("ui: menu \"%s\" \"%s\" %d,%d,%d,%d", m->title, m->it[i].label, m->x + 5, y, m->w - 10, UI_MENU_ROW);
        y += item_h(&m->it[i]);
    }
}

/* ------------------------------------------------------------------ open / close */
static int menu_open(int sx, int sy, const struct ui_menu_item *items, int n, const char *title,
                     struct ui_window *win, ui_menu_cb cb, void *arg, int min_w, int bar, int above_y)
{
    if (depth >= MENU_DEPTH || n <= 0) return -1;
    struct omenu *m = &stack[depth];
    memset(m, 0, sizeof *m);
    if (n > MENU_ITEMS) n = MENU_ITEMS;
    memcpy(m->it, items, sizeof *items * (size_t)n);
    m->n = n;
    m->hot = -1;
    m->win = win;
    m->cb = cb;
    m->arg = arg;
    m->bar = bar;
    strlcpy(m->title, title ? title : "", sizeof m->title);
    const struct font *f = ui_font(UI_FONT_BODY);
    int w = 0, h = 12;
    for (int i = 0; i < n; i++) {
        h += item_h(&items[i]);
        if (!items[i].label) continue;
        int iw = ui_text_width(f, items[i].label, -1) + 34 + 24;
        if (items[i].key_code) {
            char a[32];
            accel_name(items[i].key_mods, items[i].key_code, a, sizeof a);
            iw += ui_text_width(f, a, -1) + 32;
        }
        if (items[i].sub) iw += 20;
        if (iw > w) w = iw;
    }
    if (w < min_w) w = min_w;
    if (w < 160) w = 160;
    if (sx + w > wm_screen_w()) sx = wm_screen_w() - w - 4;
    if (sy + h > wm_work_h()) sy = above_y >= 0 && above_y - h >= 0 ? above_y - h : wm_work_h() - h - 4;
    if (sx < 0) sx = 0;
    if (sy < 0) sy = 0;
    m->x = sx; m->y = sy; m->w = w; m->h = h;
    m->L = wm_layer_new(LK_MENU, sx, sy, w, h, 0);
    if (!m->L) return -1;
    m->L->radius = UI_MENU_R;
    m->L->shadow = GFX_SH_SMALL;
    m->L->visible = 1;
    depth++;
    menu_paint(m);
    struct ui_rect to = { sx, sy, w, h }, from = { sx, sy - 6, w, h };
    wm_layer_animate(m->L, AN_FADE_IN, wm_anim_ms(120), from, to, 0, 256, 0);
    log_items(m);
    if (bar >= 0 && win) { win->mb_open = bar; win->frame_dirty = 1; }
    return 0;
}

static void menu_close_top(int chosen)
{
    if (!depth) return;
    struct omenu *m = &stack[--depth];
    if (m->L) wm_layer_free(m->L);
    m->L = 0;
    if (m->bar >= 0 && m->win && m->win->used) { m->win->mb_open = -1; m->win->frame_dirty = 1; }
    if (!chosen && m->cb && depth == 0) m->cb(m->arg, 0, -1);
}

void ui_menu_close_all(void)
{
    while (depth) menu_close_top(0);
}

void ui_menu_drop(void)
{
    for (int i = 0; i < depth; i++)
        if (stack[i].win && (!stack[i].win->used || stack[i].win->closing)) { ui_menu_close_all(); return; }
}

void ui_menu_popup_cb(int sx, int sy, const struct ui_menu_item *items, int n, const char *title,
                      ui_menu_cb cb, void *arg, int min_w)
{
    ui_menu_close_all();
#ifndef UI_BACKEND_WAYLAND
    if (devshell_menu(sx, sy, items, n, title, 0, cb, arg, min_w, -1)) return;   /* the shell's menus */
#endif
    menu_open(sx, sy, items, n, title, 0, cb, arg, min_w, -1, -1);
}

void ui_popup_menu(ui_window *h, int x, int y, const struct ui_menu_item *items, int n)
{
    struct ui_window *w = wm_win(h);
    if (!w) return;
    struct ui_rect c;
    wm_content_rect(w, &c);
    ui_menu_close_all();
#ifndef UI_BACKEND_WAYLAND
    if (devshell_menu(c.x + x, c.y + y, items, n, w->title, w, 0, 0, 0, c.y + y)) return;
#endif
    menu_open(c.x + x, c.y + y, items, n, w->title, w, 0, 0, 0, -1, c.y + y);
}

static void activate(int level, int i)
{
    struct omenu *m = &stack[level];
    const struct ui_menu_item *it = &m->it[i];
    if (!it->label || (item_flags(m, i) & UI_MI_DISABLED)) return;
    if (it->sub) {
        while (depth > level + 1) menu_close_top(1);
        menu_open(m->x + m->w - 6, m->y + item_y(m, i) - 6, it->sub, it->nsub, m->title, m->win, m->cb, m->arg, 0, -1, -1);
        return;
    }
    struct ui_window *w = m->win;
    ui_menu_cb cb = m->cb;
    void *arg = m->arg;
    int cmd = it->command;
    char label[64];
    strlcpy(label, it->label, sizeof label);
    ui_mk("ui: menuitem \"%s\" \"%s\"", m->title, label);
    while (depth) menu_close_top(1);
    if (cb) cb(arg, cmd, i);
    else if (w && w->used && !w->closing) {
        struct ui_event ev = { .type = UI_EV_COMMAND };
        ev.command.id = cmd;
        ev.command.value = i;
        ev.command.text = label;
        wm_send(w, &ev);
    }
}

/* ------------------------------------------------------------------ menu bar */
static int bar_title_x(struct ui_window *w, int k, int *tw)
{
    const struct font *f = ui_font(UI_FONT_BODY);
    int x = 6;
    for (int i = 0; i < w->nmenus; i++) {
        int ww = ui_text_width(f, w->menus[i].title, -1) + 24;
        if (i == k) { if (tw) *tw = ww; return x; }
        x += ww;
    }
    if (tw) *tw = 0;
    return x;
}

static int bar_hit(struct ui_window *w, int x, int y)
{
    if (y < 0 || y >= w->mb_h) return -1;
    for (int i = 0; i < w->nmenus; i++) {
        int tw, tx = bar_title_x(w, i, &tw);
        if (x >= tx && x < tx + tw) return i;
    }
    return -1;
}

void ui_menubar_paint(struct ui_window *w, ui_gc *g)
{
    const struct font *f = ui_font(UI_FONT_BODY);
    ui_fill(g, 0, 0, w->cw, w->mb_h, ui_color_of(UI_C_WINDOW));
    ui_fill(g, 0, w->mb_h - 1, w->cw, 1, ui_color_of(UI_C_BORDER));
    for (int i = 0; i < w->nmenus; i++) {
        int tw, tx = bar_title_x(w, i, &tw);
        if (i == w->mb_open) ui_fill_round(g, tx, 3, tw, w->mb_h - 6, 6, gfx_alpha(ui_cur_theme.accent, 200));
        else if (i == w->mb_hover) ui_fill_round(g, tx, 3, tw, w->mb_h - 6, 6, gfx_alpha(ui_color_of(UI_C_TEXT), 24));
        ui_text(g, f, tx + 12, (w->mb_h - f->line_h) / 2, w->menus[i].title, -1,
                i == w->mb_open ? ui_color_of(UI_C_ACCENT_TEXT) : ui_color_of(UI_C_TEXT));
    }
}

static void bar_open(struct ui_window *w, int k)
{
    int tw, tx = bar_title_x(w, k, &tw);
    ui_menu_close_all();
    struct ui_menu_item it[MENU_ITEMS];
    int n = w->menus[k].n < MENU_ITEMS ? w->menus[k].n : MENU_ITEMS;
    memcpy(it, w->menus[k].items, sizeof *it * (size_t)n);
    menu_open(w->x + tx, w->y + UI_TITLE_H + w->mb_h - 2, it, n, w->title, w, 0, 0, 0, k, -1);
}

int ui_menubar_mouse(struct ui_window *w, int x, int y, int down)
{
    int k = bar_hit(w, x, y);
    if (!down) {
        if (k != w->mb_hover) { w->mb_hover = k; w->frame_dirty = 1; }
        return k >= 0;
    }
    if (k < 0) return 0;
    if (w->mb_open == k) { ui_menu_close_all(); return 1; }
    bar_open(w, k);
    return 1;
}

void ui_window_set_menubar(ui_window *h, const struct ui_menu *menus, int n)
{
    struct ui_window *w = wm_win(h);
    if (!w) return;
    w->menus = menus;
    w->nmenus = menus ? n : 0;
    int mb = w->nmenus ? UI_MENUBAR_H : 0;
    if (mb != w->mb_h && w->L) {
        w->mb_h = mb;
        wm_layer_resize(w->L, w->cw, wm_content_top(w) + w->ch);
        ui_window_invalidate(h, 0, 0, -1, -1);
    }
    w->frame_dirty = 1;
    wm_log_geometry(w);
}

/* "ui: menubar <title> <menu> x,y,w,h" for each menu bar title (screen
 * coordinates); wm_log_geometry calls it whenever the window moves */
void ui_menubar_log(struct ui_window *w, const char *esc_title)
{
    for (int i = 0; i < w->nmenus; i++) {
        int tw, tx = bar_title_x(w, i, &tw);
        ui_mk("ui: menubar \"%s\" \"%s\" %d,%d,%d,%d", esc_title, w->menus[i].title, w->x + tx, w->y + UI_TITLE_H, tw, w->mb_h);
    }
}

static int accel_match(const struct ui_menu_item *it, int n, struct ui_window *w, const struct input_key *k,
                       uint16_t mods, const char *title)
{
    for (int i = 0; i < n; i++) {
        if (it[i].sub && accel_match(it[i].sub, it[i].nsub, w, k, mods, title)) return 1;
        if (!it[i].label || !it[i].key_code || it[i].key_code != k->code) continue;
        uint16_t want = it[i].key_mods;
        uint16_t wm = (uint16_t)((want & MOD_CTRL ? 1 : 0) | (want & MOD_SHIFT ? 2 : 0) | (want & MOD_ALT ? 4 : 0));
        if (wm != mods) continue;
        if (ui_menu_flags(w, it[i].command, it[i].flags) & UI_MI_DISABLED) return 1;
        ui_mk("ui: menuitem \"%s\" \"%s\"", title, it[i].label);
        struct ui_event ev = { .type = UI_EV_COMMAND };
        ev.command.id = it[i].command;
        ev.command.value = i;
        ev.command.text = it[i].label;
        wm_send(w, &ev);
        return 1;
    }
    return 0;
}

int ui_menubar_accel(struct ui_window *w, const struct input_key *k)
{
    if (!k->down) return 0;
    uint16_t mods = (uint16_t)((k->mods & MOD_CTRL ? 1 : 0) | (k->mods & MOD_SHIFT ? 2 : 0) | (k->mods & MOD_ALT ? 4 : 0));
    if (!mods && !(k->code >= KEY_F1 && k->code <= KEY_F12) && k->code != KEY_DELETE) return 0;
    if (k->code == KEY_F10 && !mods && w->nmenus) { bar_open(w, 0); stack[0].hot = 0; menu_paint(&stack[0]); return 1; }
    for (int i = 0; i < w->nmenus; i++)
        if (accel_match(w->menus[i].items, w->menus[i].n, w, k, mods, w->title)) return 1;
    return 0;
}

/* ------------------------------------------------------------------ routing */
int ui_menu_route_mouse(const struct input_event *ev, int x, int y)
{
    if (!depth) return 0;
    int lvl = -1, i = -1;
    for (int l = depth - 1; l >= 0; l--) {
        struct omenu *m = &stack[l];
        if (x >= m->x && y >= m->y && x < m->x + m->w && y < m->y + m->h) { lvl = l; i = item_at(m, x, y); break; }
    }
    uint8_t pressed = ev->mouse.changed & ev->mouse.buttons, released = ev->mouse.changed & ~ev->mouse.buttons;
    struct omenu *bm = &stack[0];
    if (lvl < 0) {
        /* over the owning window's menu bar: slide between its menus */
        if (bm->bar >= 0 && bm->win && bm->win->used) {
            struct ui_window *w = bm->win;
            int k = bar_hit(w, x - w->x, y - w->y - UI_TITLE_H);
            if (k >= 0) {
                if (pressed) { if (k == w->mb_open) ui_menu_close_all(); else bar_open(w, k); return 1; }
                if (k != w->mb_open && !released) bar_open(w, k);
                return 1;
            }
        }
        if (pressed) { ui_menu_close_all(); return 1; }
        if (released && press_in_menu) { press_in_menu = 0; return 1; }
        /* hovering outside: keep the open submenu, clear the highlight of the top one */
        struct omenu *top = &stack[depth - 1];
        if (top->hot >= 0 && !top->it[top->hot].sub) { top->hot = -1; menu_paint(top); }
        return 0;
    }
    struct omenu *m = &stack[lvl];
    if (i != m->hot) {
        m->hot = i;
        menu_paint(m);
        while (depth > lvl + 1) menu_close_top(1);
        if (i >= 0 && m->it[i].sub && !(item_flags(m, i) & UI_MI_DISABLED)) activate(lvl, i);
    }
    if (pressed) press_in_menu = 1;
    if (released && i >= 0) { press_in_menu = 0; activate(lvl, i); }
    else if (released) press_in_menu = 0;
    return 1;
}

static int next_item(struct omenu *m, int from, int dir)
{
    for (int k = 0; k < m->n; k++) {
        from = (from + dir + m->n) % m->n;
        if (m->it[from].label && !(item_flags(m, from) & UI_MI_DISABLED)) return from;
    }
    return -1;
}

int ui_menu_route_key(const struct input_key *k)
{
    if (!depth) return 0;
    if (!k->down) return 1;
    struct omenu *m = &stack[depth - 1];
    switch (k->code) {
    case KEY_ESC: menu_close_top(0); return 1;
    case KEY_DOWN: m->hot = next_item(m, m->hot < 0 ? -1 : m->hot, 1); menu_paint(m); return 1;
    case KEY_UP: m->hot = next_item(m, m->hot < 0 ? 0 : m->hot, -1); menu_paint(m); return 1;
    case KEY_ENTER: case KEY_SPACE: case KEY_KPENTER:
        if (m->hot >= 0) activate(depth - 1, m->hot);
        return 1;
    case KEY_RIGHT:
        if (m->hot >= 0 && m->it[m->hot].sub) { activate(depth - 1, m->hot); stack[depth - 1].hot = 0; menu_paint(&stack[depth - 1]); }
        else if (stack[0].bar >= 0 && stack[0].win) { struct ui_window *w = stack[0].win; bar_open(w, (stack[0].bar + 1) % w->nmenus); }
        return 1;
    case KEY_LEFT:
        if (depth > 1) menu_close_top(1);
        else if (stack[0].bar >= 0 && stack[0].win) { struct ui_window *w = stack[0].win; bar_open(w, (stack[0].bar + w->nmenus - 1) % w->nmenus); }
        return 1;
    }
    return 1;
}
