/* ui_dialog.c -- the dialogs (message box, file dialog, input dialog,
 * each async or _wait), notifications (toasts above the tray) and the text
 * clipboard.  A dialog is an ordinary window (UI_WIN_DIALOG, modal over its
 * owner); its result goes to the owner's handler as UI_EV_COMMAND, or back
 * to a _wait caller. */
#include "ui_priv.h"
#include "input.h"
#include "update_progress.h"

#define DM_MSG   0
#define DM_FILE  1
#define DM_INPUT 2

struct dlg {
    int kind, mode, priv;                /* priv: UI_FD_PRIVATE, no names in the log */
    ui_window *owner, *win;
    int command;
    int done, value;
    char *out; size_t cap;              /* _wait: where the text goes */
    int waiting;
    int icon;
    ui_widget *list, *path_f, *name_f, *ok, *field;
    char dir[VFS_PATH_MAX];
    char filter[96];
    struct ui_dent *ents;
    int nents;
    char result[VFS_PATH_MAX];
};

/* ------------------------------------------------------------------ directory helper */
static int dent_cmp(const void *a, const void *b)
{
    const struct ui_dent *x = a, *y = b;
    if (x->dir != y->dir) return y->dir - x->dir;
    return strcasecmp(x->name, y->name);
}

int ui_dir_read(const char *path, struct ui_dent **out)
{
    int err = 0;
    *out = 0;
    vfs_file *d = vfs_open(path, O_RDONLY | O_DIRECTORY, 0, &err);
    if (!d) return err ? err : -ENOENT;
    int n = 0, cap = 0;
    struct ui_dent *v = 0;
    struct vfs_dirent de;
    while (vfs_readdir(d, &de) > 0) {
        if (!strcmp(de.name, ".") || !strcmp(de.name, "..")) continue;
        if (n == cap) {
            int nc = cap ? cap * 2 : 32;
            struct ui_dent *nv = kmalloc(sizeof *nv * (size_t)nc);
            if (!nv) break;
            if (v) { memcpy(nv, v, sizeof *nv * (size_t)n); kmfree(v); }
            v = nv;
            cap = nc;
        }
        strlcpy(v[n].name, de.name, sizeof v[n].name);
        v[n].dir = de.type == VFS_DT_DIR;
        v[n].size = 0;
        if (de.type == VFS_DT_UNKNOWN || de.type == VFS_DT_LNK) {
            char p[VFS_PATH_MAX];
            struct vfs_stat st;
            ui_path_join(p, sizeof p, path, de.name);
            if (!vfs_stat(p, &st)) v[n].dir = S_ISDIR(st.mode);
        }
        n++;
    }
    vfs_close(d);
    if (n > 1) kqsort(v, (size_t)n, sizeof *v, dent_cmp);
    *out = v;
    return n;
}

int ui_icon_for(const char *name, int dir)
{
    if (dir) return UI_ICON_FOLDER;
    if (ui_ext_is(name, ".txt .md .c .h .s .asm .py .sh .conf .cfg .ini .log .json .xml .html .htm .css .js"))
        return UI_ICON_TEXT;
    if (ui_ext_is(name, ".bmp .png .jpg .jpeg .gif .ppm .ico")) return UI_ICON_IMAGE;
    if (ui_ext_is(name, ".wav .mp3 .ogg .flac")) return UI_ICON_AUDIO;
    if (ui_ext_is(name, ".bin .elf .exe .com")) return UI_ICON_PROGRAM;
    return UI_ICON_FILE;
}

/* ------------------------------------------------------------------ path helpers */
const char *ui_basename(const char *p)
{
    const char *s = strrchr(p, '/');
    return s ? s + 1 : p;
}

void ui_path_join(char *out, size_t cap, const char *dir, const char *name)
{
    size_t l = strlen(dir);
    ksnprintf(out, cap, "%s%s%s", dir, l && dir[l - 1] == '/' ? "" : "/", name);
}

void ui_path_parent(char *out, size_t cap, const char *path)
{
    strlcpy(out, path, cap);
    char *s = strrchr(out, '/');
    if (!s) { strlcpy(out, "/", cap); return; }
    if (s == out) s[1] = 0;
    else *s = 0;
}

int ui_ext_is(const char *path, const char *exts)
{
    const char *dot = strrchr(path, '.');
    if (!dot || strchr(dot, '/')) return 0;
    size_t l = strlen(dot);
    for (const char *p = exts; *p; ) {
        while (*p == ' ') p++;
        const char *e = p;
        while (*e && *e != ' ') e++;
        if ((size_t)(e - p) == l && !strncasecmp(p, dot, l)) return 1;
        p = e;
    }
    return 0;
}

/* ------------------------------------------------------------------ results */
static void dlg_finish(struct dlg *d, int value, const char *text)
{
    if (d->done) return;
    d->done = 1;
    d->value = value;
    if (d->waiting) {
        if (d->out && d->cap && text) strlcpy(d->out, text, d->cap);
    } else {
        struct ui_window *o = wm_win(d->owner);
        if (o) {
            struct ui_event ev = { .type = UI_EV_COMMAND };
            ev.command.id = d->command;
            ev.command.value = value;
            ev.command.text = text;
            wm_send(o, &ev);
        }
    }
    ui_mk("ui: dialog result %d \"%s\"", value, d->priv ? "(private)" : text ? text : "");
    struct ui_window *w = wm_win(d->win);
    if (w) {
        if (d->waiting) w->user = 0;          /* d lives on the waiter's stack */
        ui_window_close(d->win);
    }
}

static int dlg_wait_loop(struct dlg *d)
{
    while (!d->done) {
        if (task_self() > 0) task_yield();
        else desktop_iterate();
    }
    kmfree(d->ents);
    d->ents = 0;
    return d->value;
}

static int can_wait(void) { return !(task_self() == 0 && task_in_main()); }

/* ------------------------------------------------------------------ message box */
static int msg_event(const struct ui_event *ev)
{
    struct dlg *d = ui_window_user(ev->win);
    if (!d) return 0;
    switch (ev->type) {
    case UI_EV_COMMAND:
        if (ev->widget) dlg_finish(d, ev->command.id, 0);
        return 1;
    case UI_EV_PAINT:
        if (d->icon > 0) ui_icon(ev->paint.gc, d->icon, 48, 24, 22);
        return 0;
    case UI_EV_DESTROY:
        if (!d->done) { d->win = 0; dlg_finish(d, -1, 0); }
        if (!d->waiting) kmfree(d);
        return 1;
    }
    return 0;
}

static struct dlg *dlg_new(int kind, ui_window *owner, int command, int waiting)
{
    struct dlg *d = kzalloc(sizeof *d);
    if (!d) return 0;
    d->kind = kind;
    d->owner = owner;
    d->command = command;
    d->waiting = waiting;
    return d;
}

static ui_window *dlg_window(struct dlg *d, const char *title, int w, int h, ui_handler fn, int icon)
{
    struct ui_window_desc wd = { title, UI_POS_CENTER, 0, w, h, 0, 0, UI_WIN_DIALOG | (d->owner ? UI_WIN_MODAL : 0) | UI_WIN_NO_TASKBAR,
                                 icon, d->owner, fn, d };
    if (!d->owner) wd.flags &= ~(uint32_t)UI_WIN_NO_TASKBAR;
    d->win = ui_window_open(&wd);
    return d->win;
}

static void msg_build(struct dlg *d, const char *title, const char *text, int icon, const char *const *buttons, int nb)
{
    static const char *const ok[] = { "OK" };
    if (!buttons || nb <= 0) { buttons = ok; nb = 1; }
    if (nb > 4) nb = 4;
    const struct font *f = ui_font(UI_FONT_BODY);
    int tw = 380;
    struct ui_rect m = { 0, 0, tw, 0 };
    int th = ui_text_box(0, f, m, text ? text : "", 0, UI_TEXT_WRAP);
    int bw[4], total = 0;
    for (int i = 0; i < nb; i++) {
        bw[i] = ui_text_width(ui_font(UI_FONT_BOLD), buttons[i], -1) + 40;
        if (bw[i] < 96) bw[i] = 96;
        total += bw[i] + (i ? 8 : 0);
    }
    int ix = icon > 0 ? 88 : 24, W = ix + tw + 24;
    if (W < total + 48) W = total + 48;
    int H = 24 + (th > 48 ? th : 48) + 24 + 32 + 20;
    ui_window *w = dlg_window(d, title, W, H, msg_event, icon);
    if (!w) return;
    d->icon = icon;
    ui_label(w, ix, 24 + (th < 48 ? (48 - th) / 2 : 0), tw, th, text ? text : "", UI_TEXT_WRAP);
    int x = W - 24 - total;
    for (int i = 0; i < nb; i++) {
        ui_widget *b = ui_button(w, x, H - 20 - 32, bw[i], 32, buttons[i], i);
        if (i == 0) { ui_button_set_style(b, UI_BUTTON_DEFAULT); ui_widget_focus(b); }
        x += bw[i] + 8;
    }
    ui_mk("ui: dialog \"%s\" \"%s\"", title ? title : "", text ? text : "");
    if (icon == UI_ICON_ERROR && sound_ready()) sound_play_event(SOUND_EV_ERROR);
}

void ui_message_box(ui_window *owner, const char *title, const char *text, int icon,
                    const char *const *buttons, int nbuttons, int command)
{
    struct dlg *d = dlg_new(DM_MSG, owner, command, 0);
    if (!d) return;
    msg_build(d, title, text, icon, buttons, nbuttons);
    if (!d->win) kmfree(d);
}

int ui_message_box_wait(ui_window *owner, const char *title, const char *text, int icon,
                        const char *const *buttons, int nbuttons)
{
    if (!can_wait()) return -EAGAIN;
    struct dlg d;
    memset(&d, 0, sizeof d);
    d.kind = DM_MSG; d.owner = owner; d.waiting = 1;
    msg_build(&d, title, text, icon, buttons, nbuttons);
    if (!d.win) return -ENOMEM;
    return dlg_wait_loop(&d);
}

/* ------------------------------------------------------------------ input dialog */
static int input_event(const struct ui_event *ev)
{
    struct dlg *d = ui_window_user(ev->win);
    if (!d) return 0;
    char buf[512];
    switch (ev->type) {
    case UI_EV_COMMAND:
        if (!ev->widget) return 1;
        if (ev->command.id == 1) { dlg_finish(d, -1, 0); return 1; }
        ui_widget_text(d->field, buf, sizeof buf);
        dlg_finish(d, 0, buf);
        return 1;
    case UI_EV_DESTROY:
        if (!d->done) { d->win = 0; dlg_finish(d, -1, 0); }
        if (!d->waiting) kmfree(d);
        return 1;
    }
    return 0;
}

static void input_build(struct dlg *d, const char *title, const char *prompt, const char *initial)
{
    const struct font *f = ui_font(UI_FONT_BODY);
    struct ui_rect m = { 0, 0, 372, 0 };
    int ph = prompt && *prompt ? ui_text_box(0, f, m, prompt, 0, UI_TEXT_WRAP) : 0;
    int W = 420, H = 24 + ph + (ph ? 12 : 0) + 32 + 24 + 32 + 20;
    ui_window *w = dlg_window(d, title, W, H, input_event, 0);
    if (!w) return;
    if (ph) ui_label(w, 24, 24, 372, ph, prompt, UI_TEXT_WRAP);
    int y = 24 + ph + (ph ? 12 : 0);
    d->field = ui_textfield(w, 24, y, 372, 32, initial ? initial : "", 0);
    ui_widget_focus(d->field);
    ui_textfield_select_all(d->field);
    ui_widget *ok = ui_button(w, W - 24 - 96, H - 20 - 32, 96, 32, "OK", 0);
    ui_button_set_style(ok, UI_BUTTON_DEFAULT);
    ui_button(w, W - 24 - 96 - 8 - 96, H - 20 - 32, 96, 32, "Cancel", 1);
    ui_mk("ui: dialog \"%s\" \"%s\"", title ? title : "", prompt ? prompt : "");
}

void ui_input_dialog(ui_window *owner, const char *title, const char *prompt, const char *initial, int command)
{
    struct dlg *d = dlg_new(DM_INPUT, owner, command, 0);
    if (!d) return;
    input_build(d, title, prompt, initial);
    if (!d->win) kmfree(d);
}

int ui_input_dialog_wait(ui_window *owner, const char *title, const char *prompt, const char *initial,
                         char *out, size_t cap)
{
    if (!can_wait()) return -EAGAIN;
    struct dlg d;
    memset(&d, 0, sizeof d);
    d.kind = DM_INPUT; d.owner = owner; d.waiting = 1; d.out = out; d.cap = cap;
    input_build(&d, title, prompt, initial);
    if (!d.win) return -ENOMEM;
    return dlg_wait_loop(&d) == 0 ? 0 : -ECANCELED;
}

/* ------------------------------------------------------------------ file dialog */
static int filter_ok(struct dlg *d, const char *name)
{
    if (!d->filter[0]) return 1;
    for (const char *p = d->filter; *p; ) {
        const char *e = p;
        while (*e && *e != ';') e++;
        if (e - p >= 2 && p[0] == '*' && p[1] == '.') {
            size_t l = (size_t)(e - p - 1), nl = strlen(name);
            if (nl >= l && !strncasecmp(name + nl - l, p + 1, l)) return 1;
        } else if (e - p == 1 && p[0] == '*') return 1;
        p = *e ? e + 1 : e;
    }
    return 0;
}

static void fd_load(struct dlg *d)
{
    kmfree(d->ents);
    d->ents = 0;
    d->nents = 0;
    ui_list_clear(d->list);
    struct ui_dent *v;
    int n = ui_dir_read(d->dir, &v);
    if (n < 0) n = 0;
    int k = 0;
    for (int i = 0; i < n; i++) {
        if (!v[i].dir && (d->mode == UI_FD_DIR || !filter_ok(d, v[i].name))) continue;
        v[k++] = v[i];
    }
    d->ents = v;
    d->nents = k;
    for (int i = 0; i < k; i++) ui_list_add(d->list, v[i].name, ui_icon_for(v[i].name, v[i].dir));
    ui_widget_set_text(d->path_f, d->dir);
    ui_mk("ui: filedialog dir \"%s\" %d entries", d->priv ? "(private)" : d->dir, k);
}

static void fd_go(struct dlg *d, const char *dir)
{
    char p[VFS_PATH_MAX];
    struct vfs_stat st;
    if (vfs_realpath(dir, p, sizeof p) || vfs_stat(p, &st) || !S_ISDIR(st.mode)) return;
    strlcpy(d->dir, p, sizeof d->dir);
    fd_load(d);
}

static void fd_choose(struct dlg *d)
{
    char name[VFS_NAME_MAX + 1];
    int sel = ui_list_selected(d->list);
    if (d->mode == UI_FD_DIR) {
        if (sel >= 0 && d->ents[sel].dir) ui_path_join(d->result, sizeof d->result, d->dir, d->ents[sel].name);
        else strlcpy(d->result, d->dir, sizeof d->result);
        dlg_finish(d, 0, d->result);
        return;
    }
    if (d->name_f) ui_widget_text(d->name_f, name, sizeof name);
    else name[0] = 0;
    if (!name[0] && sel >= 0) strlcpy(name, d->ents[sel].name, sizeof name);
    if (!name[0]) return;
    if (name[0] == '/') strlcpy(d->result, name, sizeof d->result);
    else ui_path_join(d->result, sizeof d->result, d->dir, name);
    struct vfs_stat st;
    if (!vfs_stat(d->result, &st) && S_ISDIR(st.mode)) { fd_go(d, d->result); return; }
    if (d->mode == UI_FD_OPEN && vfs_stat(d->result, &st)) return;
    dlg_finish(d, 0, d->result);
}

static int fd_event(const struct ui_event *ev)
{
    struct dlg *d = ui_window_user(ev->win);
    if (!d) return 0;
    char p[VFS_PATH_MAX];
    switch (ev->type) {
    case UI_EV_COMMAND:
        if (!ev->widget) return 1;
        switch (ev->command.id) {
        case 1: dlg_finish(d, -1, 0); break;                     /* Cancel */
        case 2: fd_choose(d); break;                             /* Open / Save / Choose; Enter in the name */
        case 3: ui_path_parent(p, sizeof p, d->dir); fd_go(d, p); break;   /* Up */
        case 4: ui_widget_text(d->path_f, p, sizeof p); fd_go(d, p); break;  /* typed path */
        case 5: {                                                 /* list activation */
            int r = ev->command.value;
            if (r < 0 || r >= d->nents) break;
            if (d->ents[r].dir) { ui_path_join(p, sizeof p, d->dir, d->ents[r].name); fd_go(d, p); }
            else fd_choose(d);
            break;
        }
        }
        return 1;
    case UI_EV_CHANGED:
        if (ev->widget == d->list && d->name_f) {
            int r = ev->command.value;
            if (r >= 0 && r < d->nents && !d->ents[r].dir) ui_widget_set_text(d->name_f, d->ents[r].name);
        }
        return 1;
    case UI_EV_DESTROY:
        if (!d->done) { d->win = 0; dlg_finish(d, -1, 0); }
        kmfree(d->ents);
        d->ents = 0;
        if (!d->waiting) kmfree(d);
        return 1;
    }
    return 0;
}

static void fd_build(struct dlg *d, int mode, const char *title, const char *start, const char *filter)
{
    int W = 640, H = 470;
    d->priv = (mode & UI_FD_PRIVATE) != 0;
    mode &= ~UI_FD_PRIVATE;
    d->mode = mode;
    strlcpy(d->filter, filter ? filter : "", sizeof d->filter);
    const char *t = title ? title : mode == UI_FD_SAVE ? "Save" : mode == UI_FD_DIR ? "Choose a folder" : "Open";
    ui_window *w = dlg_window(d, t, W, H, fd_event, UI_ICON_FOLDER);
    if (!w) return;
    char init_name[VFS_NAME_MAX + 1];
    init_name[0] = 0;
    struct vfs_stat st;
    const char *s = start && *start ? start : "/";
    if (!vfs_stat(s, &st) && S_ISDIR(st.mode)) strlcpy(d->dir, s, sizeof d->dir);
    else {
        ui_path_parent(d->dir, sizeof d->dir, s);
        strlcpy(init_name, ui_basename(s), sizeof init_name);
        if (vfs_stat(d->dir, &st) || !S_ISDIR(st.mode)) strlcpy(d->dir, "/", sizeof d->dir);
    }
    ui_icon_button(w, 16, 16, 32, 32, ICON_X_UP, "Up one folder", 3);
    d->path_f = ui_textfield(w, 56, 16, W - 72, 32, d->priv ? "" : d->dir, 4);     /* a new widget is logged with its text */
    if (d->priv) { ui_widget_set_private(d->path_f, 1); ui_widget_set_text(d->path_f, d->dir); }
    int lh = H - 16 - 32 - 12 - 20 - 32 - 16;
    if (mode == UI_FD_SAVE) lh -= 44;
    d->list = ui_list(w, 16, 60, W - 32, lh, 5);
    if (mode == UI_FD_SAVE) {
        ui_label(w, 16, 60 + lh + 12, 80, 32, "Name:", UI_VALIGN_MIDDLE);
        d->name_f = ui_textfield(w, 96, 60 + lh + 12, W - 112, 32, d->priv ? "" : init_name, 2);
        if (d->priv) { ui_widget_set_private(d->name_f, 1); ui_widget_set_text(d->name_f, init_name); }
    }
    d->ok = ui_button(w, W - 16 - 104, H - 20 - 32, 104, 32, mode == UI_FD_SAVE ? "Save" : mode == UI_FD_DIR ? "Choose" : "Open", 2);
    ui_button_set_style(d->ok, UI_BUTTON_DEFAULT);
    ui_button(w, W - 16 - 104 - 8 - 104, H - 20 - 32, 104, 32, "Cancel", 1);
    fd_load(d);
    ui_widget_focus(d->name_f ? d->name_f : d->list);
    if (d->priv) {
        ui_widget_set_private(d->path_f, 1);
        ui_widget_set_private(d->list, 1);
        if (d->name_f) ui_widget_set_private(d->name_f, 1);
    }
    ui_mk("ui: dialog \"%s\" \"%s\"", t, d->priv ? "(private)" : d->dir);
}

void ui_file_dialog(ui_window *owner, int mode, const char *title, const char *start_path, const char *filter, int command)
{
    struct dlg *d = dlg_new(DM_FILE, owner, command, 0);
    if (!d) return;
    fd_build(d, mode, title, start_path, filter);
    if (!d->win) kmfree(d);
}

int ui_file_dialog_wait(ui_window *owner, int mode, const char *title, const char *start_path,
                        const char *filter, char *out, size_t cap)
{
    if (!can_wait()) return -EAGAIN;
    struct dlg d;
    memset(&d, 0, sizeof d);
    d.kind = DM_FILE; d.owner = owner; d.waiting = 1; d.out = out; d.cap = cap;
    fd_build(&d, mode, title, start_path, filter);
    if (!d.win) return -ENOMEM;
    return dlg_wait_loop(&d) == 0 ? 0 : -ECANCELED;
}

void ui_dialog_window_closed(struct ui_window *w)
{
    ui_window *h = wm_handle(w);
    for (int i = 0; ; i++) {
        struct ui_window *d = wm_win_by_index(i);
        if (!d) break;
        if (d->owner == h && (d->flags & UI_WIN_DIALOG)) ui_window_close(wm_handle(d));
    }
}

/* ------------------------------------------------------------------ toasts */
#ifndef UI_BACKEND_WAYLAND
#include "devshell.h"
#endif
#ifndef UI_BACKEND_WAYLAND      /* ring 3: ui_notify goes to the compositor (dv_session.notify, ui_backend_wl.c) */
#define TOAST_MAX 4
#define TOAST_W 380
static struct toast { struct ui_layer *L; uint64_t until; int h; int leaving; } toasts[TOAST_MAX];

static void toast_free(struct ui_layer *l)
{
    for (int i = 0; i < TOAST_MAX; i++) if (toasts[i].L == l) toasts[i].L = 0;
    wm_layer_free(l);
}

static void toast_layout(void)
{
    int y = wm_work_h() - 16, uh = update_toast_height();      /* the update toast stays lowest */
    if (uh) y -= uh + 12;
    for (int i = 0; i < TOAST_MAX; i++) {
        struct toast *t = &toasts[i];
        if (!t->L || t->leaving) continue;
        y -= t->h;
        if (!t->L->anim) wm_layer_move(t->L, wm_screen_w() - TOAST_W - 16, y);
        else { t->L->y = y; t->L->r1.y = y; }
        y -= 12;
    }
}

void ui_notify(const char *title, const char *body, int icon)
{
    if (devshell_notify(title, body, icon)) {     /* a version-2 dv-shell shows it */
        ui_mk("ui: notify \"%s\"", title ? title : "");
        if (sound_ready()) sound_play_event(SOUND_EV_NOTIFY);
        return;
    }
    struct toast *t = 0;
    for (int i = 0; i < TOAST_MAX; i++) if (!toasts[i].L) { t = &toasts[i]; break; }
    if (!t) {               /* the oldest goes */
        toast_free(toasts[0].L);
        memmove(&toasts[0], &toasts[1], sizeof toasts[0] * (TOAST_MAX - 1));
        t = &toasts[TOAST_MAX - 1];
        memset(t, 0, sizeof *t);
    }
    const struct font *fb = ui_font(UI_FONT_BOLD), *fs = ui_font(UI_FONT_BODY);
    int tx = icon > 0 ? 64 : 20, tw = TOAST_W - tx - 20;
    struct ui_rect m = { 0, 0, tw, 0 };
    int bh = body && *body ? ui_text_box(0, fs, m, body, 0, UI_TEXT_WRAP) : 0;
    if (bh > fs->line_h * 4) bh = fs->line_h * 4;
    int h = 16 + fb->line_h + (bh ? 4 + bh : 0) + 16;
    if (h < 72) h = 72;
    int x = wm_screen_w() - TOAST_W - 16;
    struct ui_layer *L = wm_layer_new(LK_TOAST, x, 0, TOAST_W, h, 0);
    if (!L) return;
    t->L = L; t->h = h; t->leaving = 0;
    t->until = wm_now() + 5000 * (uint64_t)(ui_anim_scale > 0 ? ui_anim_scale : 1);
    ui_gc g;
    wm_layer_gc(L, &g);
    ui_fill(&g, 0, 0, TOAST_W, h, ui_tint(UI_T_TOAST));
    ui_fill(&g, 0, 0, 4, h, ui_cur_theme.accent);
    ui_frame_round(&g, 0, 0, TOAST_W, h, 12, 1, ui_color_of(UI_C_BORDER));
    if (icon > 0) ui_icon(&g, icon, 32, 20, (h - 32) / 2);
    ui_text(&g, fb, tx, 16, title ? title : "", -1, ui_color_of(UI_C_TEXT));
    if (bh) {
        struct ui_rect b = { tx, 16 + fb->line_h + 4, tw, bh };
        ui_push(&g, 0, 0, TOAST_W, b.y + bh);
        ui_text_box(&g, fs, b, body, ui_color_of(UI_C_TEXT_DIM), UI_TEXT_WRAP);
        ui_pop(&g);
    }
    L->radius = 12;
    L->shadow = GFX_SH_SMALL;
    L->visible = 1;
    toast_layout();
    struct ui_rect to = { L->x, L->y, TOAST_W, h }, from = { L->x + 60, L->y, TOAST_W, h };
    wm_layer_animate(L, AN_SLIDE, wm_anim_ms(250), from, to, 0, 256, 0);
    ui_mk("ui: notify \"%s\"", title ? title : "");
    if (sound_ready()) sound_play_event(SOUND_EV_NOTIFY);
}

void ui_toast_relayout(void) { toast_layout(); }      /* the update toast came, went or grew */

void ui_toast_tick(void)
{
    update_toast_tick();                 /* the update notification, in place */
    uint64_t now = wm_now();
    for (int i = 0; i < TOAST_MAX; i++) {
        struct toast *t = &toasts[i];
        if (!t->L || t->leaving || now < t->until) continue;
        t->leaving = 1;
        struct ui_rect to = { t->L->x + 60, t->L->y, t->L->w, t->L->h };
        wm_layer_animate(t->L, AN_FADE_OUT, wm_anim_ms(200), t->L->dr, to, t->L->da, 0, toast_free);
        toast_layout();
    }
}

int ui_toast_animating(void) { return 0; }
#endif

/* ------------------------------------------------------------------ clipboard */
#ifndef UI_CLIP_SHARED                           /* the Wayland programs': user/libdvui/ui_clip.c */
static char *clip;
static size_t clip_n;

int ui_clipboard_set(const char *utf8, size_t n)
{
    char *c = kmalloc(n + 1);
    if (!c) return -ENOMEM;
    memcpy(c, utf8, n);
    c[n] = 0;
    kmfree(clip);
    clip = c;
    clip_n = n;
    return 0;
}

int ui_clipboard_get(char *buf, size_t cap)
{
    if (cap) {
        size_t m = clip_n < cap - 1 ? clip_n : cap - 1;
        if (clip) memcpy(buf, clip, m);
        buf[m] = 0;
    }
    return (int)clip_n;
}
#endif
