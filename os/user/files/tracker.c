/* tracker.c -- the Files app: browse folders with icons, open files
 * with ui_open_path, back / forward / up, new folder, rename, delete to
 * ~/.trash (/home/user/.trash; permanently when already in the trash), copy,
 * cut and paste (files-copy: any size, in pieces on a worker thread, fcopy.c),
 * and the drives under /media in the sidebar. */
#pragma GCC optimize ("Os", "no-tree-loop-distribute-patterns")
#include "ui_priv.h"
#include "input.h"
#ifdef UI_BACKEND_WAYLAND
#include "dvsys.h"              /* ring 3: the state file's fd */
#endif
#include "fcopy.h"

#define HOME "/home/user"
#define TRASH HOME "/.trash"
#define HIST 16

enum { C_BACK = 1, C_FWD, C_UP, C_PATH, C_NEWDIR, C_DELETE, C_LIST, C_PLACES, C_RENAME, C_OPEN, C_CLOSE,
       C_HOME, C_DLG_NEWDIR, C_DLG_RENAME, C_REFRESH, C_COPY, C_CUT, C_PASTE, C_DLG_SAME, C_DLG_SAME_DIR };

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
    struct files *next;         /* every Files window: a copy that ends refreshes the ones that show its folders */
    char pend_src[VFS_PATH_MAX], pend_dst[VFS_PATH_MAX];   /* a paste that waits for "Replace" or "Keep both" */
    int pend_cut;
};
static struct files *all_wins;
static int holds_swap(const char *p);
static void swap_msg(ui_window *w);

static const struct ui_menu_item file_items[] = {
    { "Open", C_OPEN, 0, KEY_ENTER, 0, 0, 0 },
    { "New folder", C_NEWDIR, MOD_LCTRL | MOD_LSHIFT, KEY_N, 0, 0, 0 },
    { "Rename", C_RENAME, 0, KEY_F2, 0, 0, 0 },
    { "Move to trash", C_DELETE, 0, KEY_DELETE, 0, 0, 0 },
    { 0, 0, 0, 0, 0, 0, 0 },
    { "Close", C_CLOSE, MOD_LCTRL, KEY_W, 0, 0, 0 },
};
static const struct ui_menu_item edit_items[] = {
    { "Cut", C_CUT, MOD_LCTRL, KEY_X, 0, 0, 0 },
    { "Copy", C_COPY, MOD_LCTRL, KEY_C, 0, 0, 0 },
    { "Paste", C_PASTE, MOD_LCTRL, KEY_V, 0, 0, 0 },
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
    { "Edit", edit_items, 3 },
    { "Go", go_items, 6 },
};
static const struct ui_menu_item ctx_items[] = {
    { "Open", C_OPEN, 0, 0, 0, 0, 0 },
    { 0, 0, 0, 0, 0, 0, 0 },
    { "Cut", C_CUT, 0, 0, 0, 0, 0 },
    { "Copy", C_COPY, 0, 0, 0, 0, 0 },
    { "Paste", C_PASTE, 0, 0, 0, 0, 0 },
    { 0, 0, 0, 0, 0, 0, 0 },
    { "Rename", C_RENAME, 0, KEY_F2, 0, 0, 0 },
    { "Move to trash", C_DELETE, 0, KEY_DELETE, 0, 0, 0 },
    { 0, 0, 0, 0, 0, 0, 0 },
    { "New folder", C_NEWDIR, 0, 0, 0, 0, 0 },
};

/* "8.0 GB", "350 MB", "12 KB", "200 bytes" (1024s); files-copy: GB and TB too (an 8 GB file showed "8192.0 MB") */
static void nice_size(uint64_t n, char *out, size_t cap)
{
    static const char *const u[] = { "KB", "MB", "GB", "TB", "PB" };
    if (n < 1024) { ksnprintf(out, cap, "%u byte%s", (unsigned)n, n == 1 ? "" : "s"); return; }
    int i = 0;
    uint64_t d = 1024;
    while (i < 4 && n / d >= 1024) { d *= 1024; i++; }
    uint64_t w = n / d, t = (n % d) * 10 / d;
    if (w < 100 && i) ksnprintf(out, cap, "%llu.%llu %s", (unsigned long long)w, (unsigned long long)t, u[i]);
    else ksnprintf(out, cap, "%llu %s", (unsigned long long)w, u[i]);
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
            if (!vfs_stat(p, &st)) { e->size = st.size; nice_size(st.size, sz, sizeof sz); }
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

/* ntfs: a Windows drive mounted at /media/<name> by ntfs.ko shows its label (/proc/ntfs: "device mount ... label ..." by tabs) */
static void media_label(const char *name, char *out, size_t cap)
{
    void *d = 0;
    size_t n = 0;
    char want[96];
    strlcpy(out, name, cap);
    ui_path_join(want, sizeof want, "/media", name);
    if (vfs_read_all("/proc/ntfs", &d, &n, 16384) || !d) return;
    for (char *l = d; l && *l;) {
        char *e = strchr(l, '\n'), *f[7];
        if (e) *e = 0;
        int k = 0;
        for (char *p = l; k < 7; k++) { f[k] = p; p = p ? strchr(p, '\t') : 0; if (p) *p++ = 0; }
        if (f[5] && !strcmp(f[1], want) && f[5][0] && strcmp(f[5], name)) { ksnprintf(out, cap, "%s (%s)", f[5], name); break; }
        l = e ? e + 1 : 0;
    }
    kmfree(d);
}

/* storage: how much room a drive under /media has, " - 1.2 TB free" (Linux' statfs: type, bsize, blocks, bfree, bavail) */
static void media_free(const char *dir, char *out, size_t cap)
{
    uint64_t b[24];
    static const char *const u[] = { "KB", "MB", "GB", "TB", "PB" };
    out[0] = 0;
    memset(b, 0, sizeof b);
#ifdef UI_BACKEND_WAYLAND
    if (dv_syscall(137, (long)dir, (long)b, 0, 0, 0, 0) < 0 || !b[2]) return;
#else
    (void)dir;
    return;
#endif
    uint64_t v = b[1] * b[4] / 1000, frac = 0;
    int i = 0;
    while (v >= 1000 && i < 4) { frac = v % 1000; v /= 1000; i++; }
    if (v < 100) ksnprintf(out, cap, " - %llu.%llu %s free", (unsigned long long)v, (unsigned long long)(frac / 100), u[i]);
    else ksnprintf(out, cap, " - %llu %s free", (unsigned long long)v, u[i]);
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
        char shown[160], room[40], at[96];
        if (v[i].name[0] == '.') continue;                              /* storage's look at a volume (.storage-look) */
        ui_path_join(at, sizeof at, "/media", v[i].name);
        media_label(v[i].name, shown, sizeof shown);
        media_free(at, room, sizeof room);
        if (room[0]) strlcpy(shown + strlen(shown), room, sizeof shown - strlen(shown));
        int dev_named = !strncmp(v[i].name, "sd", 2) && v[i].name[2] >= 'a' && v[i].name[2] <= 'z';   /* the kernel's automount of a stick */
        ui_list_add(f->places, shown, dev_named ? UI_ICON_USB : UI_ICON_DISK);
        strlcpy(f->place_path[f->nplaces++], at, sizeof f->place_path[0]);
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
    if (strncmp(f->dir, TRASH, strlen(TRASH)) && holds_swap(p)) { swap_msg(f->win); return; }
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

/* ------------------------------------------------------------------ copy, cut and paste (files-copy)
 * Copy and Cut remember the picked file or folder; Paste puts it into the folder on show.  The bytes go over on a
 * worker thread (fcopy.c) in pieces, so a file of any size copies and Files keeps drawing; a copy that takes more than
 * a moment shows a window with a bar, how much is done, the time left and Cancel.  Messages are plain words, and
 * neither they nor the log name a file (the log goes to the PC; dialogs are logged with their text). */
#define CP_MAX_ITEMS 100000
#define CP_SHOW_NOW  (256ull << 20)     /* a copy this big shows its window at the first tick (a quarter second: one that fails
                                         * at once, on a drive that can only be read, shows none), a smaller one after a second */
#define CP_CANCEL    1

static struct { char path[VFS_PATH_MAX]; int cut; } clip;

struct cjob {
    struct fc_job j;                    /* first: the worker's tick hands &j back */
    int busy;
    ui_window *win, *owner;             /* the progress window (0 until it shows); the Files window that pasted */
    ui_widget *bar, *cancel_btn;
    int closed;                         /* Cancel or the close box: the window does not come back */
    uint64_t need;                      /* the room the copy takes (a sparse file's blocks) */
    char what[160], now[VFS_NAME_MAX + 1], left[96];
    char ddir[VFS_PATH_MAX], sdir[VFS_PATH_MAX], name[VFS_NAME_MAX + 1];
};
static struct cjob cj;                  /* one copy at a time */
static volatile int cj_go;              /* the worker's futex word: 1 while it copies cj */
static int worker_up;

static void time_text(uint64_t s, char *out, size_t cap)
{
    if (s < 10) strlcpy(out, "a few seconds", cap);
    else if (s < 60) ksnprintf(out, cap, "about %u seconds", (unsigned)((s + 4) / 5 * 5));
    else if (s < 3600) {
        unsigned m = (unsigned)((s + 30) / 60);
        ksnprintf(out, cap, "about %u minute%s", m, m == 1 ? "" : "s");
    } else {
        unsigned h = (unsigned)(s / 3600), m = (unsigned)((s % 3600 + 30) / 60);
        if (m == 60) { h++; m = 0; }
        if (!m) ksnprintf(out, cap, "about %u hour%s", h, h == 1 ? "" : "s");
        else ksnprintf(out, cap, "about %u hour%s %u minute%s", h, h == 1 ? "" : "s", m, m == 1 ? "" : "s");
    }
}

/* the folder as the sidebar calls it: "Home", "Computer", "Pictures", a drive's label */
static void place_name(const char *dir, char *out, size_t cap)
{
    if (!strcmp(dir, "/")) strlcpy(out, "Computer", cap);
    else if (!strcmp(dir, HOME)) strlcpy(out, "Home", cap);
    else if (!strcmp(dir, TRASH)) strlcpy(out, "Trash", cap);
    else if (!strcmp(dir, "/tmp")) strlcpy(out, "Temporary", cap);
    else if (!strncmp(dir, "/media/", 7) && !strchr(dir + 7, '/')) media_label(dir + 7, out, cap);
    else strlcpy(out, ui_basename(dir), cap);
}

/* free bytes on the drive of dir (Linux' statfs: bsize, blocks, bfree, bavail); 0 = can't tell (a drive that says 0
 * free is found full by the first write, and that says so too) */
static int dir_free(const char *dir, uint64_t *out)
{
    uint64_t b[16];
    memset(b, 0, sizeof b);
    if (dv_syscall(137, (long)dir, (long)b, 0, 0, 0, 0) < 0 || !b[1] || !b[2] || !b[4]) return 0;
    *out = b[1] * b[4];
    return 1;
}

/* the swap file DeviOS uses now (/proc/swaps' first column), or a folder that holds it: it must not move or go to the
 * Trash (emptying it would free blocks the swap still writes).  Copying it is fine. */
static int holds_swap(const char *p)
{
    void *d = 0;
    size_t n = 0, pl = strlen(p);
    int hit = 0;
    if (vfs_read_all("/proc/swaps", &d, &n, 8192) || !d) return 0;
    for (char *l = strchr((char *)d, '\n'); l && l[1]; ) {
        char *s = ++l;
        while (*l && *l != ' ' && *l != '\t' && *l != '\n') l++;
        size_t k = (size_t)(l - s);
        if (k == pl && !strncmp(s, p, k)) hit = 1;
        else if (k > pl && !strncmp(s, p, pl) && (s[pl] == '/' || (pl == 1 && *p == '/'))) hit = 1;
        l = strchr(l, '\n');
    }
    kmfree(d);
    return hit;
}

static void swap_msg(ui_window *w)
{
    ui_message_box(w, "Files", "DeviOS uses this file as extra memory (swap) right now, so it can't be moved, replaced or put "
                   "in the Trash. Copying it works.", UI_ICON_INFO, 0, 0, 0);
}

/* plain words for what stopped a copy (never "File too large") */
static void copy_error(ui_window *w, int e, int where, int move)
{
    const char *m;
    char b[160];
    if (e == -ENOSPC) m = "The drive is full, so the copy was stopped. Nothing half-copied was left behind.";
    else if (where == FC_W_WRITE && (e == -EROFS || e == -EPERM || e == -EACCES))
        m = "Nothing can be put here: this place can only be read, not changed.";
    else if (e == -EROFS || e == -EPERM || e == -EACCES) m = move ? "This may not be moved from where it is." : "This file may not be read, so it can't be copied.";
    else if (e == -ENOENT && where == FC_W_READ) m = "The file or folder is not there any more.";
    else if (e == -ENOENT) m = "The folder to paste into is not there any more.";
    else if (e == -EEXIST) m = "Something with the same name turned up here in the meantime. Nothing was changed.";
    else if (e == -ENAMETOOLONG) m = "A name is too long for this place.";
    else if (e == -EFBIG) m = "This file is too big for the drive it should go to.";
    else if (e == -EIO && where == FC_W_READ) m = "A part of the file could not be read (the drive may be damaged), so the copy was stopped.";
    else if (e == -EIO) m = "The drive could not save the copy (it may be damaged or was taken out), so the copy was stopped.";
    else if (e == -ENOMEM) m = "There is not enough memory free for this. Close a program, then try again.";
    else if (e == -E2BIG) m = "This folder holds too many files to copy at once (more than 100,000).";
    else if (e == -ELOOP) m = "The folders inside this one go too deep to copy.";
    else if (e == -ENODEV) m = "This is not a normal file (it is a device or a connection), so it can't be copied.";
    else { ksnprintf(b, sizeof b, "The %s could not be finished (error %d).", move ? "move" : "copy", -e); m = b; }
    ui_message_box(w, "Files", m, UI_ICON_ERROR, 0, 0, 0);
}

static ui_window *some_win(ui_window *pref)
{
    if (pref && ui_window_alive(pref)) return pref;
    return all_wins ? all_wins->win : 0;
}

/* the windows that show a or b again; sel picked in those on a */
static void refresh_dirs(const char *a, const char *b, const char *sel)
{
    for (struct files *w = all_wins; w; w = w->next) {
        if (strcmp(w->dir, a) && (!b || strcmp(w->dir, b))) continue;
        load(w);
        if (sel && !strcmp(w->dir, a)) select_name(w, sel);
    }
}

/* "NAME (copy).ext", "NAME (copy 2).ext" ... (a move: "NAME (2).ext" ...): a name that is free in dir */
static int copy_name(const char *dir, const char *name, int is_dir, int cut, char *out, size_t cap)
{
    const char *dot = is_dir ? 0 : strrchr(name, '.');
    if (dot == name) dot = 0;                                   /* ".profile" */
    int bl = dot ? (int)(dot - name) : (int)strlen(name), xl = dot ? (int)strlen(dot) : 0;
    for (int k = 1; k < 1000; k++) {
        char suf[16], nm[VFS_NAME_MAX + 1];
        struct vfs_stat st;
        if (cut) ksnprintf(suf, sizeof suf, " (%d)", k + 1);
        else if (k == 1) strlcpy(suf, " (copy)", sizeof suf);
        else ksnprintf(suf, sizeof suf, " (copy %d)", k);
        int room = VFS_NAME_MAX - (int)strlen(suf) - xl;
        if (room < 1) return -ENAMETOOLONG;
        ksnprintf(nm, sizeof nm, "%.*s%s%s", bl < room ? bl : room, name, suf, dot ? dot : "");
        ui_path_join(out, cap, dir, nm);
        if (vfs_lstat(out, &st)) return 0;
    }
    return -EEXIST;
}

static int plan_add(struct cjob *c, const char *rel, const struct vfs_stat *st, int *cap)
{
    if (c->j.nitems >= CP_MAX_ITEMS) return -E2BIG;
    if (c->j.nitems == *cap) {
        int nc = *cap ? *cap * 2 : 16;
        struct fc_item *nv = krealloc(c->j.items, sizeof *nv * (size_t)nc);
        if (!nv) return -ENOMEM;
        c->j.items = nv;
        *cap = nc;
    }
    struct fc_item *it = &c->j.items[c->j.nitems];
    memset(it, 0, sizeof *it);
    if (!(it->rel = kstrdup(rel))) return -ENOMEM;
    it->kind = S_ISDIR(st->mode) ? FC_DIR : S_ISLNK(st->mode) ? FC_LINK : FC_FILE;
    it->mode = st->mode;
    it->size = st->size;
    it->blocks = st->blocks;
    c->j.nitems++;
    if (it->kind == FC_FILE) {
        c->j.nfiles++;
        c->j.total += st->size;
        c->need += st->blocks && st->blocks * 512 < st->size ? st->blocks * 512 : st->size;
    }
    return 0;
}

/* the item and, for a folder, all in it (folders of other drives mounted inside, devices and pipes left out) */
static int plan_walk(struct cjob *c, const char *rel, const struct vfs_stat *st, uint32_t dev, int depth, int *cap)
{
    if (!S_ISDIR(st->mode) && !S_ISREG(st->mode) && !S_ISLNK(st->mode)) return depth ? 0 : -ENODEV;
    int e = plan_add(c, rel, st, cap);
    if (e || !S_ISDIR(st->mode)) return e;
    if (depth >= 32) return -ELOOP;
    char p[VFS_PATH_MAX];
    if (fc_join(p, c->j.src, rel)) return -ENAMETOOLONG;
    struct ui_dent *v;
    int n = ui_dir_read(p, &v);
    if (n < 0) return n;
    for (int i = 0; i < n && !e; i++) {
        char r[VFS_PATH_MAX], q[VFS_PATH_MAX];
        struct vfs_stat cs;
        if (fc_join(r, rel, v[i].name) || fc_join(q, c->j.src, r)) e = -ENAMETOOLONG;
        else if (!vfs_lstat(q, &cs) && (!S_ISDIR(cs.mode) || cs.dev == dev)) e = plan_walk(c, r, &cs, dev, depth + 1, cap);
    }
    if (n > 0) kmfree(v);
    return e;
}

static void job_free(struct cjob *c)
{
    for (int i = 0; i < c->j.nitems; i++) kmfree(c->j.items[i].rel);
    kmfree(c->j.items);
    kmfree(c->j.buf);
    memset(c, 0, sizeof *c);
}

static void prog_update(struct cjob *c)
{
    uint64_t done = c->j.done, total = c->j.total;
    if (done > total) done = total;
    char a[24], b[24], t[40];
    nice_size(done, a, sizeof a);
    nice_size(total, b, sizeof b);
    uint64_t ms = (dv_mono_ns() - c->j.t0_ns) / 1000000;
    if (c->j.cancel) strlcpy(c->left, "Stopping...", sizeof c->left);
    else if (total && done >= total) ksnprintf(c->left, sizeof c->left, "%s of %s - finishing...", a, b);
    else if (ms < 2000 || !done) ksnprintf(c->left, sizeof c->left, "%s of %s", a, b);
    else {
        uint64_t rate = done * 1000 / ms;
        time_text(rate ? (total - done) / rate : 0, t, sizeof t);
        ksnprintf(c->left, sizeof c->left, "%s of %s - %s left", a, b, t);
    }
    int i = c->j.cur;
    if (i >= 0 && i < c->j.nitems) strlcpy(c->now, c->j.items[i].rel[0] ? ui_basename(c->j.items[i].rel) : c->name, sizeof c->now);
    if (!c->win) return;
    ui_progress_set(c->bar, total ? (int)(done * 1000 / total) : -1);
    ui_window_invalidate(c->win, 0, 0, -1, -1);
}

static void prog_cancel(struct cjob *c)
{
    __atomic_store_n(&c->j.cancel, 1, __ATOMIC_RELEASE);
    c->closed = 1;
    if (c->cancel_btn) ui_widget_enable(c->cancel_btn, 0);
    prog_update(c);
}

/* the progress window: its text is painted, not labels (the log lists labels, and these name files and folders) */
static int prog_event(const struct ui_event *ev)
{
    struct cjob *c = &cj;
    if (ev->win != c->win) return 0;
    switch (ev->type) {
    case UI_EV_PAINT: {
        int cw, ch;
        ui_window_size(ev->win, &cw, &ch);
        uint32_t fl = UI_TEXT_ELLIPSIS | UI_VALIGN_MIDDLE;
        ui_text_box(ev->paint.gc, ui_font(UI_FONT_BOLD), (struct ui_rect){ 20, 14, cw - 40, 30 }, c->what, ui_color_of(UI_C_TEXT), fl);
        ui_text_box(ev->paint.gc, ui_font(UI_FONT_BODY), (struct ui_rect){ 20, 46, cw - 40, 28 }, c->now, ui_color_of(UI_C_TEXT_DIM), fl);
        ui_text_box(ev->paint.gc, ui_font(UI_FONT_BODY), (struct ui_rect){ 20, 110, cw - 40, 28 }, c->left, ui_color_of(UI_C_TEXT), fl);
        return 0;
    }
    case UI_EV_COMMAND:
        if (ev->command.id == CP_CANCEL) prog_cancel(c);
        return 1;
    case UI_EV_CLOSE: prog_cancel(c); return 1;               /* the close box is Cancel: the window goes once the copy stopped */
    case UI_EV_DESTROY: c->win = 0; c->bar = c->cancel_btn = 0; return 1;
    }
    return 0;
}

static void prog_open(struct cjob *c)
{
    struct ui_window_desc d = { c->j.move ? "Moving" : "Copying", UI_POS_CENTER, 0, 500, 196, 0, 0, 0, UI_ICON_FILES, 0, prog_event, c };
    if (!(c->win = ui_window_open(&d))) return;
    c->bar = ui_progress(c->win, 20, 80, 460, 22);
    c->cancel_btn = ui_button(c->win, 500 - 140, 196 - 52, 120, 36, "Cancel", CP_CANCEL);
    prog_update(c);
}

/* on the UI thread, about every 250 ms while the worker copies */
static void job_tick(void *arg)
{
    struct cjob *c = arg;
    if (!c->busy) return;
    if (!c->win && !c->closed && (c->j.total >= CP_SHOW_NOW || dv_mono_ns() - c->j.t0_ns >= 1000000000ull)) prog_open(c);
    prog_update(c);
}

static void job_done(void *arg)
{
    struct cjob *c = arg;
    int e = c->j.err, shown = c->win != 0;
    unsigned s = (unsigned)((dv_mono_ns() - c->j.t0_ns) / 1000000000ull);
    char tail[40] = "";
    if (e && e != -ECANCELED) ksnprintf(tail, sizeof tail, " (%d %s)", e, c->j.where == FC_W_READ ? "reading" : "writing");
    ui_mk("files: %s %d file%s, %llu bytes, %s %u s%s%s", c->j.move ? "move" : "copy", c->j.nfiles, c->j.nfiles == 1 ? "" : "s",
          (unsigned long long)c->j.total, !e ? "done in" : e == -ECANCELED ? "cancelled after" : "failed after", s, tail,
          c->j.skipped || c->j.kept ? ", some left out" : "");
    if (c->win) ui_window_close(c->win);
    c->win = 0;
    ui_app_set_unsaved(0);
    ui_window *w = some_win(c->owner);
    if (!e && c->j.move) clip.path[0] = 0;
    if (!e && shown) ui_notify(c->j.move ? "Move finished" : "Copy finished", c->what, UI_ICON_FILES);
    if (e && e != -ECANCELED) copy_error(w, e, c->j.where, c->j.move);
    else if (c->j.kept) ui_message_box(w, "Files", "Everything was copied, but some of the originals could not be removed.", UI_ICON_WARNING, 0, 0, 0);
    else if (c->j.skipped) ui_message_box(w, "Files", "Everything was copied except some shortcuts (links) inside the folder.", UI_ICON_WARNING, 0, 0, 0);
    char ddir[VFS_PATH_MAX], sdir[VFS_PATH_MAX], name[VFS_NAME_MAX + 1];
    strlcpy(ddir, c->ddir, sizeof ddir);
    strlcpy(sdir, c->sdir, sizeof sdir);
    strlcpy(name, e ? "" : ui_basename(c->j.dst), sizeof name);
    int move = c->j.move;
    job_free(c);
    refresh_dirs(ddir, move ? sdir : 0, name[0] ? name : 0);
}

static void tick_post(struct fc_job *j) { ui_post(job_tick, j); }

/* the worker thread: one for the program's life (a thread's stack is never given back) */
static void worker(void *arg)
{
    (void)arg;
    for (;;) {
        while (!__atomic_load_n(&cj_go, __ATOMIC_ACQUIRE)) dv_futex_wait(&cj_go, 0, -1);
        fc_run(&cj.j);
        __atomic_store_n(&cj_go, 0, __ATOMIC_RELEASE);
        ui_post(job_done, &cj);
    }
}

/* src (a file or folder) to dst (free, or a file that a whole copy replaces), moved when cut */
static void paste_to(struct files *f, const char *src, const char *dst, int replace, int cut)
{
    struct vfs_stat st, dd;
    char ddir[VFS_PATH_MAX], b[200], sz[24], pl[96];
    struct cjob *c = &cj;
    ui_path_parent(ddir, sizeof ddir, dst);
    if (vfs_lstat(src, &st)) { copy_error(f->win, -ENOENT, FC_W_READ, cut); clip.path[0] = 0; return; }
    if ((cut && holds_swap(src)) || (replace && holds_swap(dst))) { swap_msg(f->win); return; }
    if (cut && !vfs_stat(ddir, &dd) && dd.dev == st.dev) {     /* the same drive: it only gets its new place */
        int e = replace ? vfs_unlink(dst) : 0;
        if (!e) e = vfs_rename(src, dst);
        if (e != -EXDEV) {
            ui_mk("files: move 1 item on its drive, %d", e);
            if (e) copy_error(f->win, e, FC_W_WRITE, 1);
            else clip.path[0] = 0;
            char sdir[VFS_PATH_MAX];
            ui_path_parent(sdir, sizeof sdir, src);
            refresh_dirs(ddir, sdir, e ? 0 : ui_basename(dst));
            return;
        }
    }
    memset(c, 0, sizeof *c);
    strlcpy(c->j.src, src, sizeof c->j.src);
    strlcpy(c->j.dst, dst, sizeof c->j.dst);
    strlcpy(c->ddir, ddir, sizeof c->ddir);
    ui_path_parent(c->sdir, sizeof c->sdir, src);
    strlcpy(c->name, ui_basename(src), sizeof c->name);
    c->j.move = cut;
    int cap = 0, e = 0;
    if (replace) {                                              /* written next to it, hidden, and renamed over it at the end */
        char nm[VFS_NAME_MAX + 1];
        ksnprintf(nm, sizeof nm, ".%s.copying", ui_basename(dst));
        ui_path_join(c->j.tmp, sizeof c->j.tmp, ddir, nm);
        if (strlen(ui_basename(dst)) + 9 > VFS_NAME_MAX) e = -ENAMETOOLONG;
    }
    if (!e) e = plan_walk(c, "", &st, st.dev, 0, &cap);
    uint64_t room = 0;
    if (!e && dir_free(ddir, &room) && c->need > room) {
        char nb[24], rb[24];
        nice_size(c->need, nb, sizeof nb);
        nice_size(room, rb, sizeof rb);
        ksnprintf(b, sizeof b, "Not enough free space on this drive: %s needed, %s free.", nb, rb);
        ui_mk("files: %s not started, %llu bytes needed, %llu free", cut ? "move" : "copy", (unsigned long long)c->need, (unsigned long long)room);
        ui_message_box(f->win, "Files", b, UI_ICON_WARNING, 0, 0, 0);
        job_free(c);
        return;
    }
    if (!e) {
        c->j.cap = 4u << 20;
        if (!(c->j.buf = kmalloc(c->j.cap))) c->j.buf = kmalloc(c->j.cap = 1u << 20);
        if (!c->j.buf) e = -ENOMEM;
    }
    if (!e && !worker_up) {
        if (ui_task_spawn(worker, 0) < 0) e = -ENOMEM;
        else worker_up = 1;
    }
    if (e) {
        ui_mk("files: %s not started, %d", cut ? "move" : "copy", e);
        copy_error(f->win, e, FC_W_READ, cut);
        job_free(c);
        return;
    }
    nice_size(c->j.total, sz, sizeof sz);
    place_name(ddir, pl, sizeof pl);
    if (S_ISDIR(st.mode)) ksnprintf(c->what, sizeof c->what, "%s a folder (%d file%s, %s) to %s", cut ? "Moving" : "Copying",
                                    c->j.nfiles, c->j.nfiles == 1 ? "" : "s", sz, pl);
    else ksnprintf(c->what, sizeof c->what, "%s 1 file (%s) to %s", cut ? "Moving" : "Copying", sz, pl);
    strlcpy(c->now, c->name, sizeof c->now);
    c->owner = f->win;
    c->busy = 1;
    c->j.tick = tick_post;
    c->j.t0_ns = dv_mono_ns();
    ui_app_set_unsaved(1);                                      /* an update waits until the copy is done */
    ui_mk("files: %s %d file%s, %llu bytes, started", cut ? "move" : "copy", c->j.nfiles, c->j.nfiles == 1 ? "" : "s",
          (unsigned long long)c->j.total);
    __atomic_store_n(&cj_go, 1, __ATOMIC_RELEASE);
    dv_futex_wake(&cj_go, 1);
}

static void clip_set(struct files *f, int cut)
{
    char p[VFS_PATH_MAX];
    if (!selected(f, p, sizeof p)) { ui_widget_set_text(f->status, "First click a file or folder, then choose Copy or Cut."); return; }
    if (cut && holds_swap(p)) { swap_msg(f->win); return; }
    strlcpy(clip.path, p, sizeof clip.path);
    clip.cut = cut;
    ui_widget_set_text(f->status, cut ? "Cut. Now open the folder where it should go and choose Paste."
                                      : "Copied. Now open the folder where the copy should go and choose Paste.");
    ui_mk("files: %s picked", cut ? "cut" : "copy");
}

static void paste(struct files *f)
{
    struct vfs_stat st, dt;
    char dst[VFS_PATH_MAX];
    if (!clip.path[0]) { ui_widget_set_text(f->status, "Nothing to paste yet: click a file or folder and choose Copy first."); return; }
    if (cj.busy) {
        ui_message_box(f->win, "Files", "Files is still copying. Please wait until that is done, then paste again.", UI_ICON_INFO, 0, 0, 0);
        return;
    }
    if (vfs_lstat(clip.path, &st)) { copy_error(f->win, -ENOENT, FC_W_READ, clip.cut); clip.path[0] = 0; return; }
    const char *name = ui_basename(clip.path);
    size_t l = strlen(clip.path);
    ui_path_join(dst, sizeof dst, f->dir, name);
    if (!strcmp(dst, clip.path)) {                              /* its own folder: a copy gets "NAME (copy)" */
        if (clip.cut) { ui_widget_set_text(f->status, "It is already in this folder."); return; }
        if (copy_name(f->dir, name, S_ISDIR(st.mode), 0, dst, sizeof dst)) { copy_error(f->win, -ENAMETOOLONG, FC_W_WRITE, 0); return; }
        paste_to(f, clip.path, dst, 0, 0);
        return;
    }
    if (S_ISDIR(st.mode) && !strncmp(f->dir, clip.path, l) && (f->dir[l] == '/' || !f->dir[l] || l == 1)) {
        ui_message_box(f->win, "Files", clip.cut ? "A folder can't be moved into itself." : "A folder can't be copied into itself.",
                       UI_ICON_WARNING, 0, 0, 0);
        return;
    }
    if (!vfs_lstat(dst, &dt)) {                                 /* the name is taken here: ask */
        strlcpy(f->pend_src, clip.path, sizeof f->pend_src);
        strlcpy(f->pend_dst, dst, sizeof f->pend_dst);
        f->pend_cut = clip.cut;
        if (S_ISDIR(st.mode) || S_ISDIR(dt.mode)) {
            static const char *const b2[] = { "Keep both", "Cancel" };
            ui_message_box(f->win, "Files", S_ISDIR(dt.mode) ? "A folder with the same name is already here. Keep both? The new one gets a new name."
                                                              : "A file with the same name is already here. Keep both? The new one gets a new name.",
                           UI_ICON_QUESTION, b2, 2, C_DLG_SAME_DIR);
        } else {
            static const char *const b3[] = { "Keep both", "Replace", "Cancel" };     /* the first is Enter's: nothing is lost */
            ui_message_box(f->win, "Files", "A file with the same name is already here. Keep both, or replace it with the one you are pasting?",
                           UI_ICON_QUESTION, b3, 3, C_DLG_SAME);
        }
        return;
    }
    paste_to(f, clip.path, dst, 0, clip.cut);
}

/* the answer to "the name is taken": keep both (the new one as "NAME (copy)") or replace */
static void paste_answer(struct files *f, int keep, int replace)
{
    char dst[VFS_PATH_MAX], dir[VFS_PATH_MAX];
    struct vfs_stat st;
    if (!f->pend_src[0] || cj.busy || vfs_lstat(f->pend_src, &st)) { f->pend_src[0] = 0; return; }
    if (keep) {
        ui_path_parent(dir, sizeof dir, f->pend_dst);
        if (copy_name(dir, ui_basename(f->pend_dst), S_ISDIR(st.mode), f->pend_cut, dst, sizeof dst)) { copy_error(f->win, -ENAMETOOLONG, FC_W_WRITE, 0); return; }
        paste_to(f, f->pend_src, dst, 0, f->pend_cut);
    } else if (replace) paste_to(f, f->pend_src, f->pend_dst, 1, f->pend_cut);
    f->pend_src[0] = 0;
}

/* the path field has the keyboard: Ctrl+C/X/V and Delete are its own (the menu bar's keys come first) */
static int path_key(struct files *f, int code, uint32_t ch)
{
    struct ui_window *w = wm_win(f->win);          /* f->win is a handle */
    if (!w || w->focus != f->path) return 0;
    struct ui_event k;
    memset(&k, 0, sizeof k);
    k.type = UI_EV_KEY;
    k.win = f->win;
    k.widget = f->path;
    k.key.code = (uint16_t)code;
    k.key.down = 1;
    k.key.mods = ch ? MOD_LCTRL : 0;
    k.key.ch = ch;
    ui_widget_key(f->path, &k);
    return 1;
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
        case C_DELETE: if (!ev->widget && path_key(f, KEY_DELETE, 0)) return 1; delete_sel(f); return 1;
        case C_COPY: if (!path_key(f, KEY_C, 'c')) clip_set(f, 0); return 1;
        case C_CUT: if (!path_key(f, KEY_X, 'x')) clip_set(f, 1); return 1;
        case C_PASTE: if (!path_key(f, KEY_V, 'v')) paste(f); return 1;
        case C_DLG_SAME: paste_answer(f, ev->command.value == 0, ev->command.value == 1); return 1;
        case C_DLG_SAME_DIR: paste_answer(f, ev->command.value == 0, 0); return 1;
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
            if (ui_rect_hit(&lr, ev->mouse.x, ev->mouse.y)) ui_popup_menu(f->win, ev->mouse.x, ev->mouse.y, ctx_items, 10);
            return 1;
        }
        return 0;
    case UI_EV_KEY:
        if (ev->key.down && ev->key.code == KEY_BACKSPACE) { ui_path_parent(p, sizeof p, f->dir); go(f, p, 1); return 1; }
        return 0;
    case UI_EV_DESTROY:
        for (struct files **pp = &all_wins; *pp; pp = &(*pp)->next)
            if (*pp == f) { *pp = f->next; break; }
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
    f->next = all_wins;
    all_wins = f;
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
    ui_window_set_menubar(w, files_menus, 3);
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
    int r = ui_run();
    while (__atomic_load_n(&cj_go, __ATOMIC_ACQUIRE)) dv_sleep_ms(50);   /* the last window closed during a short copy: it ends first */
    return r;
}
#endif
