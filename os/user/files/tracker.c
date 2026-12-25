/* tracker.c -- the Files app: browse folders with icons, open files
 * with ui_open_path, back / forward / up, new folder, rename, delete to
 * ~/.trash (/home/user/.trash; permanently when already in the trash), and
 * the drives under /media in the sidebar. */
#pragma GCC optimize ("Os", "no-tree-loop-distribute-patterns")
#include "ui_priv.h"
#include "input.h"
#ifdef UI_BACKEND_WAYLAND
#include "dvsys.h"              /* ring 3: the state file's fd */
#endif

#define HOME "/home/user"
#define TRASH HOME "/.trash"
#define HIST 16

enum { C_BACK = 1, C_FWD, C_UP, C_PATH, C_NEWDIR, C_DELETE, C_LIST, C_PLACES, C_RENAME, C_OPEN, C_CLOSE,
       C_HOME, C_DLG_NEWDIR, C_DLG_RENAME, C_REFRESH };

struct files {
    ui_window *win;
    ui_widget *path, *list, *places, *status, *back, *fwd;
    char dir[VFS_PATH_MAX];
    struct ui_dent *ents;
    int nents;
    char hist[HIST][128];
    int nhist, hpos;            /* hist[0..nhist), hpos = current */
    char place_path[12][96];
    int nplaces;
    char rename_from[VFS_PATH_MAX];
};

static const struct ui_menu_item file_items[] = {
    { "Open", C_OPEN, 0, KEY_ENTER, 0, 0, 0 },
    { "New folder", C_NEWDIR, MOD_LCTRL | MOD_LSHIFT, KEY_N, 0, 0, 0 },
    { "Rename", C_RENAME, 0, KEY_F2, 0, 0, 0 },
    { "Move to trash", C_DELETE, 0, KEY_DELETE, 0, 0, 0 },
    { 0, 0, 0, 0, 0, 0, 0 },
    { "Close", C_CLOSE, MOD_LCTRL, KEY_W, 0, 0, 0 },
};
static const struct ui_menu_item go_items[] = {
    { "Back", C_BACK, MOD_LALT, KEY_LEFT, 0, 0, 0 },
    { "Forward", C_FWD, MOD_LALT, KEY_RIGHT, 0, 0, 0 },
    { "Up one folder", C_UP, MOD_LALT, KEY_UP, 0, 0, 0 },
    { "Home", C_HOME, MOD_LALT, KEY_HOME, 0, 0, 0 },
    { 0, 0, 0, 0, 0, 0, 0 },
    { "Refresh", C_REFRESH, 0, KEY_F5, 0, 0, 0 },
};
static const struct ui_menu files_menus[] = {
    { "File", file_items, 6 },
    { "Go", go_items, 6 },
};
static const struct ui_menu_item ctx_items[] = {
    { "Open", C_OPEN, 0, 0, 0, 0, 0 },
    { "Rename", C_RENAME, 0, KEY_F2, 0, 0, 0 },
    { "Move to trash", C_DELETE, 0, KEY_DELETE, 0, 0, 0 },
    { 0, 0, 0, 0, 0, 0, 0 },
    { "New folder", C_NEWDIR, 0, 0, 0, 0, 0 },
};

static void size_text(uint64_t n, char *out, int cap)
{
    if (n < 1024) ksnprintf(out, (size_t)cap, "%u bytes", (unsigned)n);
    else if (n < 1024 * 1024) ksnprintf(out, (size_t)cap, "%u KB", (unsigned)((n + 512) / 1024));
    else ksnprintf(out, (size_t)cap, "%u.%u MB", (unsigned)(n >> 20), (unsigned)((n & 0xFFFFF) * 10 >> 20));
}

static const char *type_text(const struct ui_dent *e)
{
    if (e->dir) return "Folder";
    switch (ui_icon_for(e->name, 0)) {
    case UI_ICON_TEXT: return "Text";
    case UI_ICON_IMAGE: return "Picture";
    case UI_ICON_AUDIO: return "Sound";
    case UI_ICON_PROGRAM: return "Program";
    default: return "File";
    }
}

static void load(struct files *f)
{
    kmfree(f->ents);
    f->ents = 0;
    f->nents = 0;
    ui_list_clear(f->list);
    int n = ui_dir_read(f->dir, &f->ents);
    if (n < 0) {
        char b[96];
        ksnprintf(b, sizeof b, "Can't open %s: %s", f->dir, kstrerror(n));
        ui_widget_set_text(f->status, b);
        n = 0;
    }
    f->nents = n;
    for (int i = 0; i < n; i++) {
        struct ui_dent *e = &f->ents[i];
        char row[VFS_NAME_MAX + 48], sz[24];
        sz[0] = 0;
        if (!e->dir) {
            char p[VFS_PATH_MAX];
            struct vfs_stat st;
            ui_path_join(p, sizeof p, f->dir, e->name);
            if (!vfs_stat(p, &st)) { e->size = st.size; size_text(st.size, sz, sizeof sz); }
        }
        ksnprintf(row, sizeof row, "%s\t%s\t%s", e->name, sz, type_text(e));
        ui_list_add(f->list, row, ui_icon_for(e->name, e->dir));
    }
    ui_widget_set_text(f->path, f->dir);
    char st[64];
    if (n >= 0) { ksnprintf(st, sizeof st, "%d item%s", n, n == 1 ? "" : "s"); ui_widget_set_text(f->status, st); }
    char title[64];
    ksnprintf(title, sizeof title, "Files - %s", strcmp(f->dir, "/") ? ui_basename(f->dir) : "/");
    ui_window_set_title(f->win, title);
    ui_widget_enable(f->back, f->hpos > 0);
    ui_widget_enable(f->fwd, f->hpos < f->nhist - 1);
    ui_mk("files: dir \"%s\" %d entries", f->dir, n);
#ifdef UI_BACKEND_WAYLAND
    ui_state_changed(f->win);
#endif
}

static int go(struct files *f, const char *path, int push)
{
    char p[VFS_PATH_MAX];
    struct vfs_stat st;
    if (vfs_realpath(path, p, sizeof p) || vfs_stat(p, &st) || !S_ISDIR(st.mode)) {
        char b[160];
        ksnprintf(b, sizeof b, "The folder %s can't be opened.", path);
        ui_message_box(f->win, "Files", b, UI_ICON_WARNING, 0, 0, 0);
        return -ENOENT;
    }
    strlcpy(f->dir, p, sizeof f->dir);
    if (push) {
        if (f->nhist && f->hpos < f->nhist - 1) f->nhist = f->hpos + 1;
        if (f->nhist == HIST) { memmove(f->hist[0], f->hist[1], sizeof f->hist[0] * (HIST - 1)); f->nhist--; }
        strlcpy(f->hist[f->nhist], p, sizeof f->hist[0]);
        f->hpos = f->nhist++;
    }
    load(f);
    return 0;
}

static void places_fill(struct files *f)
{
    static const char *const names[] = { "Home", "Computer", "Pictures", "Wallpapers", "Temporary", "Trash" };
    static const char *const paths[] = { HOME, "/", "/pictures", "/usr/share/wallpapers", "/tmp", TRASH };
    static const int icons[] = { UI_ICON_HOME, UI_ICON_DISK, UI_ICON_IMAGE, UI_ICON_IMAGE, UI_ICON_FOLDER, ICON_X_TRASH };
    f->nplaces = 0;
    for (int i = 0; i < 6; i++) {
        struct vfs_stat st;
        if ((i == 2 || i == 3) && vfs_stat(paths[i], &st)) continue;     /* not every disk has them */
        ui_list_add(f->places, names[i], icons[i]);
        strlcpy(f->place_path[f->nplaces++], paths[i], sizeof f->place_path[0]);
    }
    struct ui_dent *v;
    int n = ui_dir_read("/media", &v);
    for (int i = 0; i < n && f->nplaces < 12; i++) {
        if (!v[i].dir) continue;
        ui_list_add(f->places, v[i].name, UI_ICON_USB);
        ui_path_join(f->place_path[f->nplaces++], sizeof f->place_path[0], "/media", v[i].name);
    }
    if (n > 0) kmfree(v);
}

static const struct ui_dent *selected(struct files *f, char *path, size_t cap)
{
    int r = ui_list_selected(f->list);
    if (r < 0 || r >= f->nents) return 0;
    ui_path_join(path, cap, f->dir, f->ents[r].name);
    return &f->ents[r];
}

static void open_sel(struct files *f)
{
    char p[VFS_PATH_MAX];
    const struct ui_dent *e = selected(f, p, sizeof p);
    if (!e) return;
    if (e->dir) go(f, p, 1);
    else ui_open_path(p);
}

static int remove_tree(const char *p, int depth)
{
    struct vfs_stat st;
    if (vfs_lstat(p, &st)) return -ENOENT;
    if (!S_ISDIR(st.mode)) return vfs_unlink(p);
    if (depth > 8) return -ENOTEMPTY;
    struct ui_dent *v;
    int n = ui_dir_read(p, &v);
    for (int i = 0; i < n; i++) {
        char c[VFS_PATH_MAX];
        ui_path_join(c, sizeof c, p, v[i].name);
        remove_tree(c, depth + 1);
    }
    if (n > 0) kmfree(v);
    return vfs_rmdir(p);
}

static void delete_sel(struct files *f)
{
    char p[VFS_PATH_MAX], t[VFS_PATH_MAX];
    const struct ui_dent *e = selected(f, p, sizeof p);
    if (!e) return;
    int e2;
    if (!strncmp(f->dir, TRASH, strlen(TRASH))) {
        e2 = remove_tree(p, 0);
        ui_mk("files: delete \"%s\" %d", p, e2);
    } else {
        vfs_mkdir_p(TRASH, 0755);
        ui_path_join(t, sizeof t, TRASH, e->name);
        struct vfs_stat st;
        for (int k = 2; !vfs_lstat(t, &st) && k < 100; k++) {
            char nm[VFS_NAME_MAX + 8];
            ksnprintf(nm, sizeof nm, "%s.%d", e->name, k);
            ui_path_join(t, sizeof t, TRASH, nm);
        }
        e2 = vfs_rename(p, t);
        if (e2 == -EXDEV) e2 = remove_tree(p, 0);
        ui_mk("files: trash \"%s\" -> \"%s\" %d", p, t, e2);
    }
    if (e2) {
        char b[160];
        ksnprintf(b, sizeof b, "Couldn't delete %s: %s", e->name, kstrerror(e2));
        ui_message_box(f->win, "Files", b, UI_ICON_ERROR, 0, 0, 0);
    }
    load(f);
}

static void select_name(struct files *f, const char *name)
{
    for (int i = 0; i < f->nents; i++) if (!strcmp(f->ents[i].name, name)) { ui_list_select(f->list, i); return; }
}

#ifdef UI_BACKEND_WAYLAND
/* ring 3: session state: "files 1\ndir D\nsel NAME\n" */
static void state_save(struct files *f, int fd)
{
    char b[VFS_PATH_MAX + VFS_NAME_MAX + 32];
    int r = ui_list_selected(f->list);
    int n = ksnprintf(b, sizeof b, "files 1\ndir %s\nsel %s\n", f->dir, r >= 0 && r < f->nents ? f->ents[r].name : "");
    dv_write(fd, b, (size_t)n);
}
static void state_restore(struct files *f, int fd)
{
    char b[VFS_PATH_MAX + VFS_NAME_MAX + 32];
    long n = dv_read(fd, b, sizeof b - 1);
    if (n <= 0) return;
    b[n] = 0;
    char *d = strstr(b, "\ndir "), *s = strstr(b, "\nsel ");
    if (strncmp(b, "files 1\n", 8) || !d || !s) return;
    d += 5;
    s += 5;
    *strchr(d, '\n') = 0;
    char *e = strchr(s, '\n');
    if (e) *e = 0;
    if (go(f, d, 1) == 0 && *s) select_name(f, s);
    ui_mk("files: restored \"%s\" sel \"%s\"", f->dir, s);
}
#endif

static int files_event(const struct ui_event *ev)
{
    struct files *f = ui_window_user(ev->win);
    if (!f) return 0;
    char p[VFS_PATH_MAX];
    switch (ev->type) {
    case UI_EV_COMMAND:
        switch (ev->command.id) {
        case C_BACK: if (f->hpos > 0) { f->hpos--; go(f, f->hist[f->hpos], 0); } return 1;
        case C_FWD: if (f->hpos < f->nhist - 1) { f->hpos++; go(f, f->hist[f->hpos], 0); } return 1;
        case C_UP: ui_path_parent(p, sizeof p, f->dir); if (strcmp(p, f->dir)) go(f, p, 1); return 1;
        case C_HOME: go(f, HOME, 1); return 1;
        case C_REFRESH: load(f); return 1;
        case C_PATH: ui_widget_text(f->path, p, sizeof p); go(f, p, 1); return 1;
        case C_LIST: case C_OPEN: open_sel(f); return 1;
        case C_PLACES: return 1;
        case C_NEWDIR: ui_input_dialog(f->win, "New folder", "Name of the new folder:", "New folder", C_DLG_NEWDIR); return 1;
        case C_RENAME: {
            const struct ui_dent *e = selected(f, f->rename_from, sizeof f->rename_from);
            if (e) ui_input_dialog(f->win, "Rename", "New name:", e->name, C_DLG_RENAME);
            return 1;
        }
        case C_DELETE: delete_sel(f); return 1;
        case C_CLOSE: ui_window_close(f->win); return 1;
        case C_DLG_NEWDIR: {
            if (ev->command.value != 0 || !ev->command.text || !ev->command.text[0] || strchr(ev->command.text, '/')) return 1;
            char name[VFS_NAME_MAX + 1];
            strlcpy(name, ev->command.text, sizeof name);
            ui_path_join(p, sizeof p, f->dir, name);
            int e = vfs_mkdir(p, 0755);
            ui_mk("files: mkdir \"%s\" %d", p, e);
            if (e) {
                char b[160];
                ksnprintf(b, sizeof b, "Couldn't create %s: %s", name, kstrerror(e));
                ui_message_box(f->win, "Files", b, UI_ICON_ERROR, 0, 0, 0);
            }
            load(f);
            select_name(f, name);
            return 1;
        }
        case C_DLG_RENAME: {
            if (ev->command.value != 0 || !ev->command.text || !ev->command.text[0] || strchr(ev->command.text, '/')) return 1;
            char name[VFS_NAME_MAX + 1];
            strlcpy(name, ev->command.text, sizeof name);
            ui_path_join(p, sizeof p, f->dir, name);
            int e = vfs_rename(f->rename_from, p);
            ui_mk("files: rename \"%s\" -> \"%s\" %d", f->rename_from, p, e);
            if (e) {
                char b[160];
                ksnprintf(b, sizeof b, "Couldn't rename: %s", kstrerror(e));
                ui_message_box(f->win, "Files", b, UI_ICON_ERROR, 0, 0, 0);
            }
            load(f);
            select_name(f, name);
            return 1;
        }
        }
        return 0;
    case UI_EV_CHANGED:
#ifdef UI_BACKEND_WAYLAND
        if (ev->widget == f->list) ui_state_changed(f->win);
#endif
        if (ev->widget == f->places) {
            int r = ev->command.value;
            if (r >= 0 && r < f->nplaces) {
                if (!strcmp(f->place_path[r], TRASH)) vfs_mkdir_p(TRASH, 0755);
                go(f, f->place_path[r], 1);
            }
        }
        return 1;
    case UI_EV_MOUSE_DOWN:
        if (ev->mouse.button == INPUT_BTN_RIGHT) {
            struct ui_rect lr = ui_widget_rect(f->list);
            if (ui_rect_hit(&lr, ev->mouse.x, ev->mouse.y)) ui_popup_menu(f->win, ev->mouse.x, ev->mouse.y, ctx_items, 5);
            return 1;
        }
        return 0;
    case UI_EV_KEY:
        if (ev->key.down && ev->key.code == KEY_BACKSPACE) { ui_path_parent(p, sizeof p, f->dir); go(f, p, 1); return 1; }
        return 0;
    case UI_EV_DESTROY:
        kmfree(f->ents);
        kmfree(f);
        return 1;
#ifdef UI_BACKEND_WAYLAND
    case UI_EV_SAVE_STATE: state_save(f, ev->state.fd); return 1;
    case UI_EV_RESTORE_STATE: state_restore(f, ev->state.fd); return 1;
    case UI_EV_OPEN: files_open(ev->open.arg); return 1;       /* X-DeviOS-Instance=window */
#endif
    }
    return 0;
}

int files_open(const char *path)
{
    struct files *f = kzalloc(sizeof *f);
    if (!f) return -ENOMEM;
    struct ui_window_desc d = { "Files", UI_POS_CASCADE, 0, 860, 540, 520, 300, UI_WIN_RESIZABLE, UI_ICON_FILES, 0, files_event, f };
    ui_window *w = ui_window_open(&d);
    if (!w) { kmfree(f); return -ENOMEM; }
    f->win = w;
    int cw, ch;
    ui_window_size(w, &cw, &ch);
    f->back = ui_icon_button(w, 12, 10, 36, 36, UI_ICON_BACK, "Back", C_BACK);
    f->fwd = ui_icon_button(w, 50, 10, 36, 36, UI_ICON_FORWARD, "Forward", C_FWD);
    ui_icon_button(w, 88, 10, 36, 36, ICON_X_UP, "Up one folder", C_UP);
    f->path = ui_textfield(w, 132, 12, cw - 132 - 96, 32, "/", C_PATH);
    ui_widget_set_anchor(f->path, UI_ANCHOR_LEFT | UI_ANCHOR_RIGHT | UI_ANCHOR_TOP);
    ui_widget *nd = ui_icon_button(w, cw - 88, 10, 36, 36, ICON_X_NEWFOLDER, "New folder", C_NEWDIR);
    ui_widget_set_anchor(nd, UI_ANCHOR_RIGHT | UI_ANCHOR_TOP);
    ui_widget *del = ui_icon_button(w, cw - 48, 10, 36, 36, ICON_X_TRASH, "Move to trash", C_DELETE);
    ui_widget_set_anchor(del, UI_ANCHOR_RIGHT | UI_ANCHOR_TOP);
    f->places = ui_list(w, 12, 56, 180, ch - 56 - 40, C_PLACES);
    ui_widget_set_anchor(f->places, UI_ANCHOR_LEFT | UI_ANCHOR_TOP | UI_ANCHOR_BOTTOM);
    f->list = ui_list(w, 200, 56, cw - 212, ch - 56 - 40, C_LIST);
    ui_widget_set_anchor(f->list, UI_ANCHOR_LEFT | UI_ANCHOR_RIGHT | UI_ANCHOR_TOP | UI_ANCHOR_BOTTOM);
    static const int cols[] = { 380, 110, 100 };
    ui_list_set_columns(f->list, cols, 3);
    f->status = ui_label(w, 16, ch - 32, cw - 32, 24, "", UI_VALIGN_MIDDLE | 0x40000);
    ui_widget_set_anchor(f->status, UI_ANCHOR_LEFT | UI_ANCHOR_RIGHT | UI_ANCHOR_BOTTOM);
    ui_window_set_menubar(w, files_menus, 2);
    places_fill(f);
    if (go(f, path && *path ? path : HOME, 1)) go(f, "/", 1);
    ui_widget_focus(f->list);
    return 0;
}

static void files_launch(const char *arg) { files_open(arg); }

void files_register(void)
{
    static const struct ui_app a = { "files", "Files", "System", UI_ICON_FILES, 0, 0, files_launch };
    ui_app_register_builtin(&a, 0, 1);
}

#ifdef UI_BACKEND_WAYLAND
/* dv-files: Files as its own program.  `dv-files [FOLDER]`; files it
 * opens go to their apps through the session (ui_open_path -> dv_session.launch). */
int main(int argc, char **argv)
{
    if (ui_init(argc, argv, "files")) return 1;
    int n = ui_restore_pending();
    for (int i = 0; i < n; i++) files_open("/");        /* its state moves it to its folder before the first paint */
    if (!n || argc > 1) files_open(argc > 1 ? argv[1] : 0);
    return ui_run();
}
#endif
