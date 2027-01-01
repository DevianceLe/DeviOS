/* tracker.c -- the Files app: browse folders, open files with ui_open_path, back / forward / up, new folder,
 * new text file, rename, delete to ~/.trash (/home/user/.trash; for good only from the Trash, after asking), copy,
 * cut and paste (files-copy: any size, in pieces on a worker thread, fcopy.c), and the drives under /media in the
 * sidebar.
 *
 * files-explorer: the folder is drawn by Files itself (a canvas, not a list):
 *   - two views: Details (Name, Size, Type, Modified; a click on a heading sorts by it, again the other way round) and
 *     Icons (big icons, pictures as small pictures of themselves, made a few at a time while Files waits for nothing);
 *   - several items picked at once: Ctrl+click adds or takes away one, Shift+click everything from the last one,
 *     Ctrl+A all; arrows, Home, End, Page Up / Down move, Shift with them picks along; typing a name's first letters
 *     goes to it; Enter opens, Backspace goes up; a middle click on a folder opens it in another window;
 *   - copy, cut, paste and the Trash take everything picked (one copy after the other; names that are taken: keep both,
 *     replace or skip, asked once);
 *   - the place as a path of buttons (each opens that folder; a click after them or Ctrl+L: type a path);
 *   - Find (Ctrl+F): only what has the typed text in its name shows; Esc ends it;
 *   - hidden files (names that start with a dot) only with View > Show hidden files (Ctrl+H);
 *   - the sidebar: Home and its usual folders (Desktop, Documents, Downloads, Music, Pictures, Videos) where they are,
 *     the computer, the Trash, folders pinned with File > Pin to the sidebar (~/.config/devios/files-pins), the drives;
 *   - Properties (Alt+Enter): what an item is, how big, when changed, where (a window whose text is painted, so the log,
 *     which goes to the PC, gets no file names), Copy path, Empty the Trash (asked first);
 *   - Extract here (files-extract): archives (.zip, .tar and its compressed forms, single .gz .xz .bz2 .zst)
 *     unpacked beside themselves by Alpine's tools on a worker thread (fextract.c); one item moves up, more become a
 *     folder named after the archive, a name that is taken gets " (2)".  The status line is painted (a canvas, not a
 *     label: the log lists labels with their text) since it names the archive while it is unpacked.
 * The view, the order and the hidden files are the window's state with its folder (UI_EV_SAVE_STATE). */
#pragma GCC optimize ("Os", "no-tree-loop-distribute-patterns")
#include "ui_priv.h"
#include "input.h"
#include "image.h"
#ifdef UI_BACKEND_WAYLAND
#include "dvsys.h"              /* ring 3: the state file's fd */
#endif
#include "fcopy.h"
#include "fextract.h"

#define HOME "/home/user"
#define TRASH HOME "/.trash"
#define PINS HOME "/.config/devios/files-pins"
#define HIST 16
#define NPLACES 28
#define NPINS 12

/* the folder view (logical pixels) */
#define ROW_H   30
#define HDR_H   30
#define GRID_W  118
#define GRID_H  112
#define THUMB   64
#define T_THUMB 7               /* the timer that makes the small pictures */
#define TYPE_MS 900             /* typing a name: letters this close together belong to one name */

enum { C_BACK = 1, C_FWD, C_UP, C_PATH, C_NEWDIR, C_DELETE, C_LIST, C_PLACES, C_RENAME, C_OPEN, C_CLOSE,
       C_HOME, C_DLG_NEWDIR, C_DLG_RENAME, C_REFRESH, C_COPY, C_CUT, C_PASTE, C_DLG_SAME, C_DLG_SAME_DIR,
       C_SELALL, C_HIDDEN, C_V_DETAILS, C_V_ICONS, C_S_NAME, C_S_SIZE, C_S_TYPE, C_S_DATE, C_S_DESC, C_SEARCH,
       C_FIND, C_LOCATION, C_PROPS, C_COPYPATH, C_PIN, C_UNPIN, C_EMPTY_TRASH, C_DLG_EMPTY, C_DLG_MULTI, C_NEWFILE,
       C_DLG_NEWFILE, C_DLG_PURGE, C_OPEN_NEW, C_PROPS_CLOSE, C_EXTRACT, C_XMSG_CLOSE };
enum { V_DETAILS, V_ICONS };
enum { S_NAME, S_SIZE, S_TYPE, S_DATE };

struct meta {
    uint64_t size;
    int64_t mtime;
    int icon;
    uint8_t sel, thumb_tried;
    struct image *thumb;
};

struct files {
    ui_window *win;
    ui_widget *path, *crumbs, *search, *find_btn, *views, *view, *places, *status, *back, *fwd;
    char dir[VFS_PATH_MAX], shown[VFS_PATH_MAX];   /* the folder to show; the one whose items are read */
    struct ui_dent *ents;
    struct meta *meta;
    int nents;
    int *vis, nvis;             /* what shows, in its order: indexes into ents */
    int cursor, anchor;         /* in vis; -1 none */
    int hover, hdr_hover, crumb_hover, views_hover;
    int mode, sort, desc, hidden;
    int editing, finding;       /* the path as text; Find is open */
    char filter[64];
    char typed[32];
    uint64_t typed_t;
    int thumbs_on;
    char hist[HIST][256];
    int nhist, hpos;            /* hist[0..nhist), hpos = current */
    char place_path[NPLACES][256];
    int nplaces;
    char rename_from[VFS_PATH_MAX];
    struct files *next;         /* every Files window: a copy that ends refreshes the ones that show its folders */
    char pend_src[VFS_PATH_MAX], pend_dst[VFS_PATH_MAX];   /* a paste that waits for "Replace" or "Keep both" */
    int pend_cut;
    char **purge;               /* the picked items of the Trash that wait for "Delete for good" */
    int npurge;
    struct { int x, w, len; } crumb[24];
    int ncrumbs;
    char status_text[240];      /* the status line (painted: it may name the archive being unpacked) */
    int can_extract;            /* File > Extract here is enabled (-1: not set yet) */
};
static struct files *all_wins;
static int holds_swap(const char *p);
static void swap_msg(ui_window *w);
static void load(struct files *f);
static void relist(struct files *f, int keep);
static void status_update(struct files *f);
static void pq_next(void);
static void status_set(struct files *f, const char *t);
static int extract_state(struct files *f, const char **ending);
static int extracting(void);

static void nice_size(uint64_t n, char *out, size_t cap);

/* ------------------------------------------------------------------ menus */
static const struct ui_menu_item file_items[] = {
    { "Open", C_OPEN, 0, KEY_ENTER, 0, 0, 0 },
    { "Open in a new window", C_OPEN_NEW, 0, 0, 0, 0, 0 },
    { "Extract here", C_EXTRACT, 0, 0, 0, 0, 0 },
    { 0, 0, 0, 0, 0, 0, 0 },
    { "New folder", C_NEWDIR, MOD_LCTRL | MOD_LSHIFT, KEY_N, 0, 0, 0 },
    { "New text file", C_NEWFILE, 0, 0, 0, 0, 0 },
    { "Rename", C_RENAME, 0, KEY_F2, 0, 0, 0 },
    { "Move to trash", C_DELETE, 0, KEY_DELETE, 0, 0, 0 },
    { 0, 0, 0, 0, 0, 0, 0 },
    { "Properties", C_PROPS, MOD_LALT, KEY_ENTER, 0, 0, 0 },
    { "Copy path", C_COPYPATH, MOD_LCTRL | MOD_LSHIFT, KEY_C, 0, 0, 0 },
    { "Pin to the sidebar", C_PIN, MOD_LCTRL, KEY_D, 0, 0, 0 },
    { 0, 0, 0, 0, 0, 0, 0 },
    { "Close", C_CLOSE, MOD_LCTRL, KEY_W, 0, 0, 0 },
};
static const struct ui_menu_item edit_items[] = {
    { "Cut", C_CUT, MOD_LCTRL, KEY_X, 0, 0, 0 },
    { "Copy", C_COPY, MOD_LCTRL, KEY_C, 0, 0, 0 },
    { "Paste", C_PASTE, MOD_LCTRL, KEY_V, 0, 0, 0 },
    { 0, 0, 0, 0, 0, 0, 0 },
    { "Select all", C_SELALL, MOD_LCTRL, KEY_A, 0, 0, 0 },
    { "Find", C_FIND, MOD_LCTRL, KEY_F, 0, 0, 0 },
};
static const struct ui_menu_item sort_items[] = {
    { "Name", C_S_NAME, 0, 0, 0, 0, 0 },
    { "Size", C_S_SIZE, 0, 0, 0, 0, 0 },
    { "Type", C_S_TYPE, 0, 0, 0, 0, 0 },
    { "Modified", C_S_DATE, 0, 0, 0, 0, 0 },
    { 0, 0, 0, 0, 0, 0, 0 },
    { "Descending", C_S_DESC, 0, 0, 0, 0, 0 },
};
static const struct ui_menu_item view_items[] = {
    { "Details", C_V_DETAILS, MOD_LCTRL, KEY_1, 0, 0, 0 },
    { "Icons", C_V_ICONS, MOD_LCTRL, KEY_2, 0, 0, 0 },
    { 0, 0, 0, 0, 0, 0, 0 },
    { "Sort by", 0, 0, 0, 0, sort_items, 6 },
    { "Show hidden files", C_HIDDEN, MOD_LCTRL, KEY_H, 0, 0, 0 },
    { 0, 0, 0, 0, 0, 0, 0 },
    { "Refresh", C_REFRESH, 0, KEY_F5, 0, 0, 0 },
};
static const struct ui_menu_item go_items[] = {
    { "Back", C_BACK, MOD_LALT, KEY_LEFT, 0, 0, 0 },
    { "Forward", C_FWD, MOD_LALT, KEY_RIGHT, 0, 0, 0 },
    { "Up one folder", C_UP, MOD_LALT, KEY_UP, 0, 0, 0 },
    { "Home", C_HOME, MOD_LALT, KEY_HOME, 0, 0, 0 },
    { 0, 0, 0, 0, 0, 0, 0 },
    { "Type a location", C_LOCATION, MOD_LCTRL, KEY_L, 0, 0, 0 },
};
static const struct ui_menu files_menus[] = {
    { "File", file_items, 14 },
    { "Edit", edit_items, 6 },
    { "View", view_items, 7 },
    { "Go", go_items, 6 },
};
static const struct ui_menu_item ctx_items[] = {
    { "Open", C_OPEN, 0, 0, 0, 0, 0 },
    { "Open in a new window", C_OPEN_NEW, 0, 0, 0, 0, 0 },
    { 0, 0, 0, 0, 0, 0, 0 },
    { "Cut", C_CUT, 0, 0, 0, 0, 0 },
    { "Copy", C_COPY, 0, 0, 0, 0, 0 },
    { "Paste", C_PASTE, 0, 0, 0, 0, 0 },
    { 0, 0, 0, 0, 0, 0, 0 },
    { "Rename", C_RENAME, 0, KEY_F2, 0, 0, 0 },
    { "Move to trash", C_DELETE, 0, KEY_DELETE, 0, 0, 0 },
    { 0, 0, 0, 0, 0, 0, 0 },
    { "Copy path", C_COPYPATH, 0, 0, 0, 0, 0 },
    { "Pin to the sidebar", C_PIN, 0, 0, 0, 0, 0 },
    { "Properties", C_PROPS, 0, 0, 0, 0, 0 },
};
static struct ui_menu_item bg_items[14];

/* ------------------------------------------------------------------ words for sizes, kinds and times */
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

static const char *ext_of(const char *name)
{
    const char *d = strrchr(name, '.');
    return d && d != name && d[1] ? d + 1 : 0;
}

/* "Folder", "Picture (PNG)", "Text (MD)", "File (ISO)" */
static void type_text(const struct ui_dent *e, int icon, char *out, size_t cap)
{
    const char *k;
    if (e->dir) { strlcpy(out, "Folder", cap); return; }
    switch (icon) {
    case UI_ICON_TEXT: k = "Text"; break;
    case UI_ICON_IMAGE: k = "Picture"; break;
    case UI_ICON_AUDIO: k = "Sound"; break;
    case UI_ICON_PROGRAM: k = "Program"; break;
    default: k = "File"; break;
    }
    const char *x = ext_of(e->name);
    char up[12];
    int n = 0;
    for (; x && x[n] && n < 8; n++) up[n] = (char)(x[n] >= 'a' && x[n] <= 'z' ? x[n] - 32 : x[n]);
    up[n] = 0;
    if (n && x && !x[n]) ksnprintf(out, cap, "%s (%s)", k, up);
    else strlcpy(out, k, cap);
}

/* "Today 15:43", "Yesterday 9:02", "12 Dec 2026" */
static void when_text(int64_t t, char *out, size_t cap)
{
    static const char *const mon[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    if (t <= 0) { strlcpy(out, "", cap); return; }
    struct clock_tm tm, now;
    clock_localtime(t, &tm);
    clock_localtime(clock_time(), &now);
    char hm[24];
    clock_fmt_time(hm, sizeof hm, &tm, 0);
    int64_t day = clock_timegm(&tm) / 86400, today = clock_timegm(&now) / 86400;
    if (day == today) ksnprintf(out, cap, "Today %s", hm);
    else if (day == today - 1) ksnprintf(out, cap, "Yesterday %s", hm);
    else ksnprintf(out, cap, "%d %s %d, %s", tm.mday, mon[(tm.mon + 11) % 12], tm.year, hm);
}

static int lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

/* names as people read them: no case, and numbers by their value ("2" before "10") */
static int natcmp(const char *a, const char *b)
{
    while (*a && *b) {
        if (*a >= '0' && *a <= '9' && *b >= '0' && *b <= '9') {
            while (*a == '0' && a[1] >= '0' && a[1] <= '9') a++;
            while (*b == '0' && b[1] >= '0' && b[1] <= '9') b++;
            int la = 0, lb = 0;
            while (a[la] >= '0' && a[la] <= '9') la++;
            while (b[lb] >= '0' && b[lb] <= '9') lb++;
            if (la != lb) return la - lb;
            for (int i = 0; i < la; i++) if (a[i] != b[i]) return a[i] - b[i];
            a += la; b += lb;
            continue;
        }
        int d = lower((unsigned char)*a) - lower((unsigned char)*b);
        if (d) return d;
        a++; b++;
    }
    return (unsigned char)*a - (unsigned char)*b;
}

static int has_text(const char *name, const char *pat)
{
    if (!pat[0]) return 1;
    for (const char *s = name; *s; s++) {
        int i = 0;
        while (pat[i] && s[i] && lower((unsigned char)s[i]) == lower((unsigned char)pat[i])) i++;
        if (!pat[i]) return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ the folder's items: read, sorted, filtered */
static void thumbs_free(struct files *f)
{
    for (int i = 0; f->meta && i < f->nents; i++)
        if (f->meta[i].thumb) { image_free(f->meta[i].thumb); kmfree(f->meta[i].thumb); f->meta[i].thumb = 0; }
}

static struct files *sort_f;
static int sort_cmp(const void *pa, const void *pb)
{
    struct files *f = sort_f;
    int a = *(const int *)pa, b = *(const int *)pb;
    const struct ui_dent *ea = &f->ents[a], *eb = &f->ents[b];
    if (ea->dir != eb->dir) return ea->dir ? -1 : 1;           /* folders first, either way round */
    int d = 0;
    if (f->sort == S_SIZE && !ea->dir) d = f->meta[a].size < f->meta[b].size ? -1 : f->meta[a].size > f->meta[b].size;
    else if (f->sort == S_DATE) d = f->meta[a].mtime < f->meta[b].mtime ? -1 : f->meta[a].mtime > f->meta[b].mtime;
    else if (f->sort == S_TYPE && !ea->dir) {
        char ta[48], tb[48];
        type_text(ea, f->meta[a].icon, ta, sizeof ta);
        type_text(eb, f->meta[b].icon, tb, sizeof tb);
        d = natcmp(ta, tb);
    }
    if (!d) d = natcmp(ea->name, eb->name);
    if (!d) d = a - b;
    return f->desc ? -d : d;
}

static int sel_count(struct files *f, uint64_t *bytes)
{
    int n = 0;
    uint64_t b = 0;
    for (int i = 0; i < f->nvis; i++) {
        int k = f->vis[i];
        if (!f->meta[k].sel) continue;
        n++;
        if (!f->ents[k].dir) b += f->meta[k].size;
    }
    if (bytes) *bytes = b;
    return n;
}

static void view_extent(struct files *f);
static void ensure_visible(struct files *f, int i);

/* what shows (hidden files, Find) in its order; keep: the picked items stay picked */
static void relist(struct files *f, int keep)
{
    char cur[VFS_NAME_MAX + 1] = "";
    if (f->cursor >= 0 && f->cursor < f->nvis) strlcpy(cur, f->ents[f->vis[f->cursor]].name, sizeof cur);
    kmfree(f->vis);
    f->vis = kmalloc(sizeof(int) * (size_t)(f->nents + 1));
    f->nvis = 0;
    for (int i = 0; f->vis && i < f->nents; i++) {
        const struct ui_dent *e = &f->ents[i];
        int show = (f->hidden || e->name[0] != '.') && has_text(e->name, f->filter);
        if (!show || !keep) f->meta[i].sel = 0;
        if (show) f->vis[f->nvis++] = i;
    }
    sort_f = f;
    if (f->nvis > 1) kqsort(f->vis, (size_t)f->nvis, sizeof(int), sort_cmp);
    f->cursor = f->anchor = -1;
    f->hover = -1;
    for (int i = 0; cur[0] && i < f->nvis; i++) if (!strcmp(f->ents[f->vis[i]].name, cur)) f->cursor = f->anchor = i;
    view_extent(f);
    if (f->cursor >= 0) ensure_visible(f, f->cursor);
    ui_canvas_invalidate(f->view, 0, 0, -1, -1);
    status_update(f);
}

static void crumbs_layout(struct files *f);
static void edit_begin(struct files *f);
static void set_mode(struct files *f, int mode);

static void load(struct files *f)
{
    char keep[VFS_NAME_MAX + 1] = "";
    int same = !strcmp(f->shown, f->dir);
    if (same && f->cursor >= 0 && f->cursor < f->nvis) strlcpy(keep, f->ents[f->vis[f->cursor]].name, sizeof keep);
    f->cursor = f->anchor = -1;
    f->nvis = 0;
    strlcpy(f->shown, f->dir, sizeof f->shown);
    ui_timer_stop(f->win, T_THUMB);
    thumbs_free(f);
    kmfree(f->ents);
    kmfree(f->meta);
    f->ents = 0;
    f->meta = 0;
    f->nents = 0;
    int n = ui_dir_read(f->dir, &f->ents);
    if (n < 0) {
        char b[96];
        ksnprintf(b, sizeof b, "This folder can't be opened (%s).", kstrerror(n));
        status_set(f, b);
        n = 0;
    }
    f->nents = n;
    f->meta = kzalloc(sizeof(struct meta) * (size_t)(n + 1));
    if (!f->meta) n = f->nents = 0;
    for (int i = 0; i < n; i++) {
        struct ui_dent *e = &f->ents[i];
        char p[VFS_PATH_MAX];
        struct vfs_stat st;
        ui_path_join(p, sizeof p, f->dir, e->name);
        if (!vfs_stat(p, &st)) {
            if (!e->dir) e->size = st.size;
            f->meta[i].size = st.size;
            f->meta[i].mtime = st.mtime;
        }
        f->meta[i].icon = ui_icon_for(e->name, e->dir);
    }
    ui_widget_set_text(f->path, f->dir);
    char title[64];
    ksnprintf(title, sizeof title, "Files - %s", strcmp(f->dir, "/") ? ui_basename(f->dir) : "/");
    ui_window_set_title(f->win, title);
    ui_widget_enable(f->back, f->hpos > 0);
    ui_widget_enable(f->fwd, f->hpos < f->nhist - 1);
    f->thumbs_on = 0;
    relist(f, 0);
    for (int i = 0; keep[0] && i < f->nvis; i++)               /* a refresh: the cursor stays where it was */
        if (!strcmp(f->ents[f->vis[i]].name, keep)) { f->cursor = f->anchor = i; ensure_visible(f, i); }
    crumbs_layout(f);
    ui_mk("files: dir \"%s\" %d entries", f->dir, n);
#ifdef UI_BACKEND_WAYLAND
    ui_state_changed(f->win);
#endif
}

static void find_end(struct files *f, int focus_view);
static void edit_end(struct files *f);

static int go(struct files *f, const char *path, int push)
{
    char p[VFS_PATH_MAX];
    struct vfs_stat st;
    if (vfs_realpath(path, p, sizeof p) || vfs_stat(p, &st) || !S_ISDIR(st.mode)) {
        ui_message_box(f->win, "Files", "That folder can't be opened: it is not there, or it is not a folder.", UI_ICON_WARNING, 0, 0, 0);
        return -ENOENT;
    }
    int same = !strcmp(f->dir, p);
    strlcpy(f->dir, p, sizeof f->dir);
    if (push && !same) {
        if (f->nhist && f->hpos < f->nhist - 1) f->nhist = f->hpos + 1;
        if (f->nhist == HIST) { memmove(f->hist[0], f->hist[1], sizeof f->hist[0] * (HIST - 1)); f->nhist--; }
        strlcpy(f->hist[f->nhist], p, sizeof f->hist[0]);
        f->hpos = f->nhist++;
    }
    if (f->finding) { f->filter[0] = 0; find_end(f, 0); }
    if (f->editing) edit_end(f);
    ui_canvas_scroll_to(f->view, 0, 0);
    load(f);
    return 0;
}

/* ------------------------------------------------------------------ the status line
 * A canvas that paints its text, not a label: the log lists labels with their text (it goes to the PC), and the line names
 * the archive that is being unpacked. */
static int status_event(const struct ui_event *ev)
{
    struct files *f = ui_widget_user(ev->widget);
    if (!f || ev->type != UI_EV_PAINT) return 0;
    struct ui_rect r = ui_widget_rect(ev->widget);
    ui_fill(ev->paint.gc, 0, 0, r.w, r.h, ui_color_of(UI_C_WINDOW));
    ui_text_box(ev->paint.gc, ui_font(UI_FONT_BODY), (struct ui_rect){ 0, 0, r.w, r.h }, f->status_text,
                ui_color_of(UI_C_TEXT_DIM), UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    return 1;
}

static void status_set(struct files *f, const char *t)
{
    strlcpy(f->status_text, t, sizeof f->status_text);
    if (f->status) ui_canvas_invalidate(f->status, 0, 0, -1, -1);
}

static const char *extract_now(int *i, int *n);
static int dir_free(const char *dir, uint64_t *out);
static void status_update(struct files *f)
{
    char b[320], s[24], fr[24];
    uint64_t bytes, room;
    int n = sel_count(f, &bytes), hid = 0, k = 0, xi, xn;
    for (int i = 0; i < f->nents; i++) hid += f->ents[i].name[0] == '.';
    const char *xname = extract_now(&xi, &xn);
    if (xname) {                                            /* an archive is being unpacked: first that */
        k = ksnprintf(b, sizeof b, "Extracting %.*s", 120, xname);
        if (xn > 1) k += ksnprintf(b + k, sizeof b - (size_t)k, " (%d of %d)", xi, xn);
        k += ksnprintf(b + k, sizeof b - (size_t)k, "...   |   ");
    }
    k += ksnprintf(b + k, sizeof b - (size_t)k, "%d item%s", f->nvis, f->nvis == 1 ? "" : "s");
    if (f->filter[0]) k += ksnprintf(b + k, sizeof b - (size_t)k, " found");
    else if (!f->hidden && hid) k += ksnprintf(b + k, sizeof b - (size_t)k, " (%d hidden)", hid);
    if (n) {
        nice_size(bytes, s, sizeof s);
        k += ksnprintf(b + k, sizeof b - (size_t)k, "   |   %d picked%s%s", n, bytes ? ", " : "", bytes ? s : "");
    }
    if (dir_free(f->dir, &room)) {
        nice_size(room, fr, sizeof fr);
        ksnprintf(b + k, sizeof b - (size_t)k, "   |   %s free", fr);
    }
    status_set(f, b);
    int can = extract_state(f, 0) == 1;                     /* File > Extract here: only when every item picked is an archive */
    if (can != f->can_extract) { f->can_extract = can; ui_menu_set_flags(f->win, C_EXTRACT, can ? 0 : UI_MI_DISABLED); }
}

/* ------------------------------------------------------------------ the folder view: geometry */
static int view_w(struct files *f) { int vw, vh; ui_canvas_size(f->view, &vw, &vh); return vw; }
static int view_h(struct files *f) { int vw, vh; ui_canvas_size(f->view, &vw, &vh); return vh; }
static int grid_cols(struct files *f) { int c = (view_w(f) - 12) / GRID_W; return c < 1 ? 1 : c; }

static void item_rect(struct files *f, int i, struct ui_rect *r)
{
    if (f->mode == V_ICONS) {
        int c = grid_cols(f), x0 = (view_w(f) - c * GRID_W) / 2;
        r->x = x0 + (i % c) * GRID_W; r->y = 8 + (i / c) * GRID_H; r->w = GRID_W; r->h = GRID_H;
    } else {
        r->x = 0; r->y = HDR_H + i * ROW_H; r->w = view_w(f); r->h = ROW_H;
    }
}

static void view_extent(struct files *f)
{
    int h = f->mode == V_ICONS ? 16 + (f->nvis + grid_cols(f) - 1) / grid_cols(f) * GRID_H : HDR_H + f->nvis * ROW_H + 8;
    ui_canvas_set_extent(f->view, view_w(f), h);
}

static int item_at(struct files *f, int x, int y)
{
    for (int i = 0; i < f->nvis; i++) {
        struct ui_rect r;
        item_rect(f, i, &r);
        if (f->mode == V_ICONS) { r.x += 4; r.w -= 8; r.h -= 6; }
        if (x >= r.x && y >= r.y && x < r.x + r.w && y < r.y + r.h) return i;
        if (f->mode == V_DETAILS && r.y > y) break;
    }
    return -1;
}

static void ensure_visible(struct files *f, int i)
{
    if (i < 0 || i >= f->nvis) return;
    struct ui_rect r;
    item_rect(f, i, &r);
    int sx, sy, top = f->mode == V_DETAILS ? HDR_H : 0, vh = view_h(f);
    ui_canvas_scroll(f->view, &sx, &sy);
    if (r.y - top < sy) ui_canvas_scroll_to(f->view, 0, r.y - top);
    else if (r.y + r.h > sy + vh) ui_canvas_scroll_to(f->view, 0, r.y + r.h - vh);
}

/* the details' columns: name, size, type, modified (0 wide: not shown, the view is narrow) */
static void columns(struct files *f, int *x, int *w)
{
    int vw = view_w(f);
    w[1] = 92; w[2] = 128; w[3] = 176;
    if (vw < 620) w[3] = 0;
    if (vw < 460) w[2] = 0;
    w[0] = vw - w[1] - w[2] - w[3] - 12;
    if (w[0] < 120) w[0] = 120;
    x[0] = 0; x[1] = w[0]; x[2] = x[1] + w[1]; x[3] = x[2] + w[2];
}

/* ------------------------------------------------------------------ picking */
static void sel_none(struct files *f) { for (int i = 0; i < f->nents; i++) f->meta[i].sel = 0; }

static void pick(struct files *f, int i, uint16_t mods)
{
    if (i < 0 || i >= f->nvis) return;
    if ((mods & MOD_SHIFT) && f->anchor >= 0) {
        if (!(mods & MOD_CTRL)) sel_none(f);
        int a = f->anchor < i ? f->anchor : i, b = f->anchor < i ? i : f->anchor;
        for (int k = a; k <= b; k++) f->meta[f->vis[k]].sel = 1;
    } else if (mods & MOD_CTRL) {
        f->meta[f->vis[i]].sel ^= 1;
        f->anchor = i;
    } else {
        sel_none(f);
        f->meta[f->vis[i]].sel = 1;
        f->anchor = i;
    }
    f->cursor = i;
    ensure_visible(f, i);
    ui_canvas_invalidate(f->view, 0, 0, -1, -1);
    status_update(f);
#ifdef UI_BACKEND_WAYLAND
    ui_state_changed(f->win);
#endif
}

/* the picked items' names (kstrdup'd, the caller frees); 0 none */
static char **picked(struct files *f, int *n)
{
    int c = sel_count(f, 0);
    *n = 0;
    if (!c && f->cursor >= 0 && f->cursor < f->nvis) { f->meta[f->vis[f->cursor]].sel = 1; c = 1; }
    if (!c) return 0;
    char **v = kzalloc(sizeof(char *) * (size_t)c);
    if (!v) return 0;
    for (int i = 0; i < f->nvis && *n < c; i++) {
        int k = f->vis[i];
        if (f->meta[k].sel && (v[*n] = kstrdup(f->ents[k].name))) (*n)++;
    }
    return v;
}

static void names_free(char **v, int n) { for (int i = 0; v && i < n; i++) kmfree(v[i]); kmfree(v); }

/* the one item the command is for (the cursor's, else the first picked); 0 none */
static const struct ui_dent *selected(struct files *f, char *path, size_t cap)
{
    int k = -1;
    if (f->cursor >= 0 && f->cursor < f->nvis && f->meta[f->vis[f->cursor]].sel) k = f->vis[f->cursor];
    for (int i = 0; k < 0 && i < f->nvis; i++) if (f->meta[f->vis[i]].sel) k = f->vis[i];
    if (k < 0) return 0;
    ui_path_join(path, cap, f->dir, f->ents[k].name);
    return &f->ents[k];
}

static void select_name(struct files *f, const char *name)
{
    for (int i = 0; i < f->nvis; i++) if (!strcmp(f->ents[f->vis[i]].name, name)) { pick(f, i, 0); return; }
}

/* ------------------------------------------------------------------ the folder view: painting */
static int is_picture(const struct meta *m) { return m->icon == UI_ICON_IMAGE; }

static void paint_item_icon(struct files *f, ui_gc *g, int k, int size, int x, int y)
{
    struct meta *m = &f->meta[k];
    if (size >= 48 && m->thumb && m->thumb->w > 0) {
        int tx = x + (THUMB - m->thumb->w) / 2, ty = y + (THUMB - m->thumb->h) / 2;
        ui_fill(g, tx - 1, ty - 1, m->thumb->w + 2, m->thumb->h + 2, ui_color_of(UI_C_BORDER));
        ui_image_scaled(g, tx, ty, m->thumb->w, m->thumb->h, m->thumb);
        return;
    }
    int o = size >= 48 ? (THUMB - 48) / 2 : 0;
    ui_icon(g, m->icon, size >= 48 ? 48 : 16, x + o, y + o);
}

static void paint_view(struct files *f, const struct ui_event *ev)
{
    ui_gc *g = ev->paint.gc;
    int vw = view_w(f), sx, sy, focused = 0;
    ui_canvas_scroll(f->view, &sx, &sy);
    struct ui_window *ww = wm_win(f->win);
    focused = ww && ww->focus == f->view;
    ui_fill(g, ev->paint.x, ev->paint.y, ev->paint.w, ev->paint.h, ui_color_of(UI_C_SURFACE));
    const struct font *fn = ui_font(UI_FONT_BODY), *fs = ui_font(UI_FONT_SMALL);
    ui_color tx = ui_color_of(UI_C_TEXT), dim = ui_color_of(UI_C_TEXT_DIM), selc = ui_color_of(UI_C_SELECTION);
    ui_color acc = ui_cur_theme.accent | 0xFF000000u;
    int y0 = ev->paint.y, y1 = ev->paint.y + ev->paint.h, hov = f->view->hover ? f->hover : -1;
    if (f->mode == V_DETAILS) {
        int cx[4], cw[4];
        columns(f, cx, cw);
        int first = (y0 - HDR_H) / ROW_H;
        if (first < 0) first = 0;
        for (int i = first; i < f->nvis; i++) {
            int y = HDR_H + i * ROW_H;
            if (y >= y1) break;
            int k = f->vis[i];
            const struct ui_dent *e = &f->ents[k];
            const struct meta *m = &f->meta[k];
            if (m->sel) ui_fill_round(g, 4, y + 1, vw - 8, ROW_H - 2, 6, focused ? selc : gfx_alpha(selc, 150));
            else if (i == hov) ui_fill_round(g, 4, y + 1, vw - 8, ROW_H - 2, 6, gfx_alpha(selc, 70));
            if (i == f->cursor && focused) ui_frame_round(g, 4, y + 1, vw - 8, ROW_H - 2, 6, 1, gfx_alpha(acc, 200));
            ui_color c = e->name[0] == '.' ? dim : tx;
            ui_icon(g, m->icon, 16, 14, y + (ROW_H - 16) / 2);
            struct ui_rect r = { 40, y + (ROW_H - fn->line_h) / 2, cw[0] - 48, fn->line_h };
            ui_text_box(g, fn, r, e->name, c, UI_TEXT_ELLIPSIS);
            char b[64];
            if (!e->dir) {
                nice_size(m->size, b, sizeof b);
                r = (struct ui_rect){ cx[1], y + (ROW_H - fs->line_h) / 2, cw[1] - 12, fs->line_h };
                ui_text_box(g, fs, r, b, dim, UI_ALIGN_RIGHT);
            }
            if (cw[2]) {
                type_text(e, m->icon, b, sizeof b);
                r = (struct ui_rect){ cx[2] + 8, y + (ROW_H - fs->line_h) / 2, cw[2] - 12, fs->line_h };
                ui_text_box(g, fs, r, b, dim, UI_TEXT_ELLIPSIS);
            }
            if (cw[3]) {
                when_text(m->mtime, b, sizeof b);
                r = (struct ui_rect){ cx[3] + 8, y + (ROW_H - fs->line_h) / 2, cw[3] - 12, fs->line_h };
                ui_text_box(g, fs, r, b, dim, UI_TEXT_ELLIPSIS);
            }
        }
        /* the headings stay on top while it scrolls */
        static const char *const hn[4] = { "Name", "Size", "Type", "Modified" };
        ui_fill(g, 0, sy, vw, HDR_H, ui_color_of(UI_C_WINDOW));
        ui_fill(g, 0, sy + HDR_H - 1, vw, 1, ui_color_of(UI_C_BORDER));
        for (int c = 0; c < 4; c++) {
            if (!cw[c]) continue;
            int on = f->sort == c;
            if (f->view->hover && f->hdr_hover == c) ui_fill_round(g, cx[c] + 2, sy + 3, cw[c] - 4, HDR_H - 6, 6, gfx_alpha(selc, 90));
            int lx = c ? cx[c] + 8 : 40;
            struct ui_rect r = { lx, sy + (HDR_H - fs->line_h) / 2, cw[c] - (lx - cx[c]) - 22, fs->line_h };
            if (c == 1) { r.x = cx[c]; r.w = cw[c] - 26; }
            ui_text_box(g, on ? ui_font(UI_FONT_BOLD) : fs, r, hn[c], on ? tx : dim, (c == 1 ? UI_ALIGN_RIGHT : 0) | UI_TEXT_ELLIPSIS);
            if (on) gfx_chevron(g, cx[c] + cw[c] - 14, sy + HDR_H / 2, 4, f->desc ? 0 : 1, dim);
            if (c) ui_fill(g, cx[c], sy + 8, 1, HDR_H - 16, ui_color_of(UI_C_BORDER));
        }
    } else {
        int cols = grid_cols(f);
        int first = (y0 - 8) / GRID_H * cols;
        if (first < 0) first = 0;
        for (int i = first; i < f->nvis; i++) {
            struct ui_rect r;
            item_rect(f, i, &r);
            if (r.y >= y1) break;
            int k = f->vis[i];
            const struct ui_dent *e = &f->ents[k];
            const struct meta *m = &f->meta[k];
            struct ui_rect c = { r.x + 4, r.y + 2, r.w - 8, r.h - 6 };
            if (m->sel) ui_fill_round(g, c.x, c.y, c.w, c.h, 10, focused ? selc : gfx_alpha(selc, 150));
            else if (i == hov) ui_fill_round(g, c.x, c.y, c.w, c.h, 10, gfx_alpha(selc, 70));
            if (i == f->cursor && focused) ui_frame_round(g, c.x, c.y, c.w, c.h, 10, 1, gfx_alpha(acc, 200));
            paint_item_icon(f, g, k, 48, r.x + (r.w - THUMB) / 2, r.y + 6);
            struct ui_rect tb = { c.x + 4, r.y + 8 + THUMB + 2, c.w - 8, fn->line_h * 2 };
            ui_text_box(g, fn, tb, e->name, e->name[0] == '.' ? dim : tx, UI_ALIGN_CENTER | UI_TEXT_WRAP | UI_TEXT_ELLIPSIS);
        }
    }
    if (!f->nvis) {
        const char *t = f->filter[0] ? "Nothing in this folder has that in its name." : "This folder is empty.";
        struct ui_rect r = { 20, sy + (f->mode == V_DETAILS ? HDR_H : 0) + 40, vw - 40, fn->line_h * 2 };
        ui_text_box(g, fn, r, t, dim, UI_ALIGN_CENTER | UI_TEXT_WRAP);
    }
}

/* ------------------------------------------------------------------ small pictures of pictures (Icons view) */
static int thumb_next(struct files *f)
{
    if (f->mode != V_ICONS) return 0;
    int sx, sy, vh = view_h(f);
    ui_canvas_scroll(f->view, &sx, &sy);
    for (int pass = 0; pass < 2; pass++)                    /* what shows first, then the rest */
        for (int i = 0; i < f->nvis; i++) {
            int k = f->vis[i];
            struct meta *m = &f->meta[k];
            if (!is_picture(m) || m->thumb_tried || f->ents[k].dir) continue;
            struct ui_rect r;
            item_rect(f, i, &r);
            int on = r.y + r.h > sy && r.y < sy + vh;
            if (!pass && !on) continue;
            return k + 1;
        }
    return 0;
}

static void thumb_make(struct files *f, int k)
{
    struct meta *m = &f->meta[k];
    m->thumb_tried = 1;
    if (m->size > (12u << 20)) return;                      /* big ones would hold the window up */
    char p[VFS_PATH_MAX];
    ui_path_join(p, sizeof p, f->dir, f->ents[k].name);
    struct image src;
    memset(&src, 0, sizeof src);
    if (image_load(p, &src) || src.w <= 0 || src.h <= 0) { image_free(&src); return; }
    int tw = THUMB, th = THUMB;
    if (src.w >= src.h) th = (int)((int64_t)THUMB * src.h / src.w);
    else tw = (int)((int64_t)THUMB * src.w / src.h);
    if (tw < 1) tw = 1;
    if (th < 1) th = 1;
    struct image *t = kzalloc(sizeof *t);
    if (t && image_scale(&src, tw, th, t) == 0) m->thumb = t;
    else kmfree(t);
    image_free(&src);
}

static void thumbs_kick(struct files *f)
{
    if (f->mode != V_ICONS || f->thumbs_on || !thumb_next(f)) return;
    f->thumbs_on = 1;
    ui_timer_start(f->win, T_THUMB, 15, 1);
}

static void thumbs_tick(struct files *f)
{
    int k = thumb_next(f);
    if (!k) { ui_timer_stop(f->win, T_THUMB); f->thumbs_on = 0; return; }
    k--;
    thumb_make(f, k);
    for (int i = 0; i < f->nvis; i++)
        if (f->vis[i] == k) { struct ui_rect r; item_rect(f, i, &r); ui_canvas_invalidate(f->view, r.x, r.y, r.w, r.h); break; }
}

/* ------------------------------------------------------------------ the path as buttons */
static void crumb_label(struct files *f, int i, char *out, size_t cap)
{
    int a = i ? f->crumb[i - 1].len : 0, len = f->crumb[i].len;
    if (!i) {
        if (!strncmp(f->dir, TRASH, strlen(TRASH)) && len == (int)strlen(TRASH)) strlcpy(out, "Trash", cap);
        else if (len == (int)strlen(HOME) && !strncmp(f->dir, HOME, (size_t)len)) strlcpy(out, "Home", cap);
        else strlcpy(out, "Computer", cap);
        return;
    }
    while (a < len && f->dir[a] == '/') a++;
    int n = len - a;
    if (n > (int)cap - 1) n = (int)cap - 1;
    memcpy(out, f->dir + a, (size_t)n);
    out[n] = 0;
}

/* the segments: the first is Home or the Trash for a folder in it, else the computer ("/") */
static void crumbs_layout(struct files *f)
{
    f->ncrumbs = 0;
    int L = (int)strlen(f->dir), start = 1, hl = (int)strlen(HOME), tl = (int)strlen(TRASH);
    if (!strncmp(f->dir, TRASH, (size_t)tl) && (f->dir[tl] == '/' || !f->dir[tl])) start = tl;
    else if (!strncmp(f->dir, HOME, (size_t)hl) && (f->dir[hl] == '/' || !f->dir[hl])) start = hl;
    f->crumb[f->ncrumbs++].len = start;
    for (int i = start + 1; i <= L && f->ncrumbs < 24; i++)
        if (i == L || f->dir[i] == '/') { if (i > f->crumb[f->ncrumbs - 1].len + 1) f->crumb[f->ncrumbs++].len = i; }
    const struct font *fn = ui_font(UI_FONT_BODY);
    int x = 6;
    for (int i = 0; i < f->ncrumbs; i++) {
        char b[VFS_NAME_MAX + 1];
        crumb_label(f, i, b, sizeof b);
        int w = ui_text_width(i == f->ncrumbs - 1 ? ui_font(UI_FONT_BOLD) : fn, b, -1) + 16 + (i ? 0 : 22);   /* the last is bold */
        if (w > 220) w = 220;
        f->crumb[i].x = x;
        f->crumb[i].w = w;
        x += w + 14;
    }
    /* too long: the first ones after the root make room ("...") */
    struct ui_rect cr = ui_widget_rect(f->crumbs);
    int room = cr.w - 40, cut = 1;
    while (x + (cut > 1 ? 0 : 34) > room && cut < f->ncrumbs - 1) {
        int d = f->crumb[cut].w + 14;
        f->crumb[cut].w = 0;
        x -= d;
        cut++;
    }
    int nx = f->crumb[0].x + f->crumb[0].w + 14 + (cut > 1 ? 34 : 0);
    for (int i = 1; i < f->ncrumbs; i++) if (f->crumb[i].w) { f->crumb[i].x = nx; nx += f->crumb[i].w + 14; }
    if (f->crumbs) ui_canvas_invalidate(f->crumbs, 0, 0, -1, -1);
}

static int crumb_at(struct files *f, int x)
{
    for (int i = 0; i < f->ncrumbs; i++) if (f->crumb[i].w && x >= f->crumb[i].x && x < f->crumb[i].x + f->crumb[i].w) return i;
    return -1;
}

static int crumbs_event(const struct ui_event *ev)
{
    struct files *f = ui_widget_user(ev->widget);
    if (!f) return 0;
    struct ui_rect cr = ui_widget_rect(ev->widget);
    switch (ev->type) {
    case UI_EV_PAINT: {
        ui_gc *g = ev->paint.gc;
        ui_fill(g, 0, 0, cr.w, cr.h, ui_color_of(UI_C_WINDOW));
        ui_fill_round(g, 0, 0, cr.w, cr.h, 8, ui_color_of(UI_C_SURFACE));
        ui_frame_round(g, 0, 0, cr.w, cr.h, 8, 1, ui_color_of(UI_C_BORDER));
        const struct font *fn = ui_font(UI_FONT_BODY);
        ui_color tx = ui_color_of(UI_C_TEXT), dim = ui_color_of(UI_C_TEXT_DIM);
        int prev = -1;
        for (int i = 0; i < f->ncrumbs; i++) {
            if (!f->crumb[i].w) continue;
            int x = f->crumb[i].x, w = f->crumb[i].w;
            if (prev >= 0) {
                int gap0 = f->crumb[prev].x + f->crumb[prev].w;
                if (i > prev + 1) {                            /* the ones left out: "> ..." */
                    gfx_chevron(g, gap0 + 7, cr.h / 2, 4, 2, dim);
                    ui_text(g, fn, gap0 + 16, (cr.h - fn->line_h) / 2, "...", -1, dim);
                    gap0 += 34;
                }
                gfx_chevron(g, gap0 + 7, cr.h / 2, 4, 2, dim);
            }
            if (ev->widget->hover && i == f->crumb_hover) ui_fill_round(g, x, 4, w, cr.h - 8, 6, gfx_alpha(ui_color_of(UI_C_SELECTION), 120));
            char b[VFS_NAME_MAX + 1];
            crumb_label(f, i, b, sizeof b);
            int lx = x + 8;
            if (!i) {
                int ic = !strcmp(b, "Home") ? UI_ICON_HOME : !strcmp(b, "Trash") ? ICON_X_TRASH : UI_ICON_DISK;
                ui_icon(g, ic, 16, lx, (cr.h - 16) / 2);
                lx += 22;
            }
            struct ui_rect r = { lx, (cr.h - fn->line_h) / 2, x + w - 8 - lx, fn->line_h };
            ui_text_box(g, i == f->ncrumbs - 1 ? ui_font(UI_FONT_BOLD) : fn, r, b, tx, UI_TEXT_ELLIPSIS);
            prev = i;
        }
        return 1;
    }
    case UI_EV_MOUSE_MOVE: {
        int h = crumb_at(f, ev->mouse.x);
        if (h != f->crumb_hover) { f->crumb_hover = h; ui_canvas_invalidate(ev->widget, 0, 0, -1, -1); }
        return 1;
    }
    case UI_EV_MOUSE_LEAVE:
        if (f->crumb_hover >= 0) { f->crumb_hover = -1; ui_canvas_invalidate(ev->widget, 0, 0, -1, -1); }
        return 1;
    case UI_EV_MOUSE_DOWN: {
        if (ev->mouse.button != INPUT_BTN_LEFT) return 1;
        int i = crumb_at(f, ev->mouse.x);
        if (i >= 0) {
            char p[VFS_PATH_MAX];
            int n = f->crumb[i].len;
            if (n >= (int)sizeof p) n = (int)sizeof p - 1;
            memcpy(p, f->dir, (size_t)n);
            p[n] = 0;
            if (!p[0]) strlcpy(p, "/", sizeof p);
            if (strcmp(p, f->dir)) go(f, p, 1);
            return 1;
        }
        edit_begin(f);                                          /* after the buttons: type a path */
        return 1;
    }
    }
    return 0;
}

static void edit_begin(struct files *f)
{
    if (f->finding) find_end(f, 0);
    f->editing = 1;
    ui_widget_set_text(f->path, f->dir);
    ui_widget_show(f->crumbs, 0);
    ui_widget_show(f->path, 1);
    ui_widget_focus(f->path);
    ui_textfield_select_all(f->path);
}

static void edit_end(struct files *f)
{
    if (!f->editing) return;
    f->editing = 0;
    ui_widget_show(f->path, 0);
    ui_widget_show(f->crumbs, 1);
    crumbs_layout(f);
    ui_widget_focus(f->view);
}

/* ------------------------------------------------------------------ Find */
static void find_begin(struct files *f)
{
    if (f->editing) edit_end(f);
    if (!f->finding) {
        f->finding = 1;
        ui_widget_set_text(f->search, f->filter);
        ui_widget_show(f->crumbs, 0);
        ui_widget_show(f->search, 1);
    }
    ui_widget_focus(f->search);
    ui_textfield_select_all(f->search);
    status_set(f, "Type a part of the name. Esc shows the whole folder again.");
}

static void find_end(struct files *f, int focus_view)
{
    if (!f->finding) return;
    f->finding = 0;
    ui_widget_show(f->search, 0);
    ui_widget_show(f->crumbs, 1);
    crumbs_layout(f);
    if (f->filter[0]) { f->filter[0] = 0; relist(f, 1); }
    if (focus_view) ui_widget_focus(f->view);
}

/* ------------------------------------------------------------------ the view switch (two segments) */
static int views_event(const struct ui_event *ev)
{
    struct files *f = ui_widget_user(ev->widget);
    if (!f) return 0;
    struct ui_rect cr = ui_widget_rect(ev->widget);
    int half = cr.w / 2;
    switch (ev->type) {
    case UI_EV_PAINT: {
        ui_gc *g = ev->paint.gc;
        ui_fill(g, 0, 0, cr.w, cr.h, ui_color_of(UI_C_WINDOW));
        ui_fill_round(g, 0, 0, cr.w, cr.h, 8, ui_color_of(UI_C_RAISED));
        ui_frame_round(g, 0, 0, cr.w, cr.h, 8, 1, ui_color_of(UI_C_BORDER));
        ui_color acc = ui_cur_theme.accent | 0xFF000000u;
        for (int s = 0; s < 2; s++) {
            int x = s * half, on = f->mode == s;
            if (on) ui_fill_round(g, x + 3, 3, half - 6, cr.h - 6, 6, acc);
            else if (ev->widget->hover && f->views_hover == s) ui_fill_round(g, x + 3, 3, half - 6, cr.h - 6, 6, gfx_alpha(ui_color_of(UI_C_SELECTION), 120));
            ui_color c = on ? ui_color_of(UI_C_ACCENT_TEXT) : ui_color_of(UI_C_TEXT);
            int cx = x + half / 2, cy = cr.h / 2;
            if (!s) for (int l = -1; l <= 1; l++) {               /* rows */
                ui_fill(g, cx - 7, cy + l * 5 - 1, 3, 3, c);
                ui_fill(g, cx - 2, cy + l * 5 - 1, 10, 2, c);
            } else for (int q = 0; q < 4; q++)                    /* a grid */
                ui_fill_round(g, cx - 7 + (q & 1) * 8, cy - 7 + (q >> 1) * 8, 6, 6, 2, c);
        }
        return 1;
    }
    case UI_EV_MOUSE_MOVE: {
        int h = ev->mouse.x < half ? 0 : 1;
        if (h != f->views_hover) { f->views_hover = h; ui_canvas_invalidate(ev->widget, 0, 0, -1, -1); }
        return 1;
    }
    case UI_EV_MOUSE_LEAVE: f->views_hover = -1; ui_canvas_invalidate(ev->widget, 0, 0, -1, -1); return 1;
    case UI_EV_MOUSE_DOWN: set_mode(f, ev->mouse.x < half ? V_DETAILS : V_ICONS); return 1;
    }
    return 0;
}

static void menu_marks(struct files *f)
{
    ui_menu_set_flags(f->win, C_V_DETAILS, f->mode == V_DETAILS ? UI_MI_CHECKED : 0);
    ui_menu_set_flags(f->win, C_V_ICONS, f->mode == V_ICONS ? UI_MI_CHECKED : 0);
    ui_menu_set_flags(f->win, C_S_NAME, f->sort == S_NAME ? UI_MI_CHECKED : 0);
    ui_menu_set_flags(f->win, C_S_SIZE, f->sort == S_SIZE ? UI_MI_CHECKED : 0);
    ui_menu_set_flags(f->win, C_S_TYPE, f->sort == S_TYPE ? UI_MI_CHECKED : 0);
    ui_menu_set_flags(f->win, C_S_DATE, f->sort == S_DATE ? UI_MI_CHECKED : 0);
    ui_menu_set_flags(f->win, C_S_DESC, f->desc ? UI_MI_CHECKED : 0);
    ui_menu_set_flags(f->win, C_HIDDEN, f->hidden ? UI_MI_CHECKED : 0);
}

static void set_mode(struct files *f, int mode)
{
    if (mode == f->mode) return;
    int keep = f->cursor;
    f->mode = mode;
    view_extent(f);
    ui_canvas_scroll_to(f->view, 0, 0);
    if (keep >= 0) ensure_visible(f, keep);
    ui_canvas_invalidate(f->view, 0, 0, -1, -1);
    ui_canvas_invalidate(f->views, 0, 0, -1, -1);
    menu_marks(f);
    thumbs_kick(f);
#ifdef UI_BACKEND_WAYLAND
    ui_state_changed(f->win);
#endif
}

static void set_sort(struct files *f, int sort, int desc)
{
    f->sort = sort;
    f->desc = desc;
    relist(f, 1);
    menu_marks(f);
#ifdef UI_BACKEND_WAYLAND
    ui_state_changed(f->win);
#endif
}

/* ------------------------------------------------------------------ the sidebar */
static void place_add(struct files *f, const char *name, const char *path, int icon)
{
    if (f->nplaces >= NPLACES) return;
    ui_list_add(f->places, name, icon);
    strlcpy(f->place_path[f->nplaces++], path, sizeof f->place_path[0]);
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
        char *e = strchr(l, '\n'), *fl[7];
        if (e) *e = 0;
        int k = 0;
        for (char *p = l; k < 7; k++) { fl[k] = p; p = p ? strchr(p, '\t') : 0; if (p) *p++ = 0; }
        if (fl[5] && !strcmp(fl[1], want) && fl[5][0] && strcmp(fl[5], name)) { ksnprintf(out, cap, "%s (%s)", fl[5], name); break; }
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

static int pins_read(char out[][256], int max)
{
    void *d = 0;
    size_t n = 0;
    int k = 0;
    if (vfs_read_all(PINS, &d, &n, 16384) || !d) return 0;
    for (char *l = d; l && *l && k < max;) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        if (l[0] == '/') strlcpy(out[k++], l, 256);
        l = e ? e + 1 : 0;
    }
    kmfree(d);
    return k;
}

static void pins_write(char v[][256], int n)
{
    char *b = kmalloc((size_t)n * 257 + 1);
    if (!b) return;
    size_t k = 0;
    for (int i = 0; i < n; i++) { size_t l = strlen(v[i]); memcpy(b + k, v[i], l); b[k + l] = '\n'; k += l + 1; }
    vfs_mkdir_p(HOME "/.config/devios", 0755);
    vfs_write_all(PINS, b, k);
    kmfree(b);
}

static void places_fill(struct files *f)
{
    static const char *const names[] = { "Home", "Desktop", "Documents", "Downloads", "Music", "Pictures", "Videos" };
    static const char *const sub[] = { "", "/Desktop", "/Documents", "/Downloads", "/Music", "/Pictures", "/Videos" };
    static const int icons[] = { UI_ICON_HOME, UI_ICON_FOLDER, UI_ICON_TEXT, UI_ICON_FOLDER, UI_ICON_AUDIO, UI_ICON_IMAGE, UI_ICON_FOLDER };
    struct vfs_stat st;
    ui_list_clear(f->places);
    f->nplaces = 0;
    for (int i = 0; i < 7; i++) {
        char p[256];
        ksnprintf(p, sizeof p, "%s%s", HOME, sub[i]);
        if (i && (vfs_stat(p, &st) || !S_ISDIR(st.mode))) continue;   /* not every account has them */
        place_add(f, names[i], p, icons[i]);
    }
    place_add(f, "Computer", "/", UI_ICON_DISK);
    if (!vfs_stat("/pictures", &st)) place_add(f, "Shared pictures", "/pictures", UI_ICON_IMAGE);
    if (!vfs_stat("/usr/share/wallpapers", &st)) place_add(f, "Wallpapers", "/usr/share/wallpapers", UI_ICON_IMAGE);
    place_add(f, "Temporary", "/tmp", UI_ICON_FOLDER);
    place_add(f, "Trash", TRASH, ICON_X_TRASH);
    static char pins[NPINS][256];
    int np = pins_read(pins, NPINS);
    for (int i = 0; i < np; i++) if (!vfs_stat(pins[i], &st) && S_ISDIR(st.mode)) place_add(f, ui_basename(pins[i]), pins[i], UI_ICON_FOLDER);
    struct ui_dent *v;
    int n = ui_dir_read("/media", &v);
    for (int i = 0; i < n && f->nplaces < NPLACES; i++) {
        if (!v[i].dir) continue;
        char shown[160], room[40], at[96];
        if (v[i].name[0] == '.') continue;                              /* storage's look at a volume (.storage-look) */
        ui_path_join(at, sizeof at, "/media", v[i].name);
        media_label(v[i].name, shown, sizeof shown);
        media_free(at, room, sizeof room);
        if (room[0]) strlcpy(shown + strlen(shown), room, sizeof shown - strlen(shown));
        int dev_named = !strncmp(v[i].name, "sd", 2) && v[i].name[2] >= 'a' && v[i].name[2] <= 'z';   /* the kernel's automount of a stick */
        place_add(f, shown, at, dev_named ? UI_ICON_USB : UI_ICON_DISK);
    }
    if (n > 0) kmfree(v);
}

static void places_refresh_all(void) { for (struct files *w = all_wins; w; w = w->next) places_fill(w); }

static void pin(struct files *f, const char *path, int on)
{
    static char v[NPINS][256];
    int n = pins_read(v, NPINS), at = -1;
    for (int i = 0; i < n; i++) if (!strcmp(v[i], path)) at = i;
    if (on && at < 0) {
        if (n == NPINS) { ui_message_box(f->win, "Files", "The sidebar holds twelve pinned folders. Take one away first.", UI_ICON_INFO, 0, 0, 0); return; }
        strlcpy(v[n++], path, 256);
    } else if (!on && at >= 0) {
        memmove(v[at], v[at + 1], (size_t)(n - at - 1) * 256);
        n--;
    } else return;
    pins_write(v, n);
    ui_mk("files: %s the sidebar", on ? "pinned to" : "taken off");
    places_refresh_all();
}

static int pinned(const char *path)
{
    static char v[NPINS][256];
    int n = pins_read(v, NPINS);
    for (int i = 0; i < n; i++) if (!strcmp(v[i], path)) return 1;
    return 0;
}

/* ------------------------------------------------------------------ open, delete */
static void open_sel(struct files *f, int new_window)
{
    int n;
    char **v = picked(f, &n);
    int opened = 0;
    for (int i = 0; i < n && opened < 10; i++) {
        char p[VFS_PATH_MAX];
        struct vfs_stat st;
        ui_path_join(p, sizeof p, f->dir, v[i]);
        if (!vfs_stat(p, &st) && S_ISDIR(st.mode)) {
            if (new_window || n > 1) files_open(p);
            else { names_free(v, n); go(f, p, 1); return; }
        } else ui_open_path(p);
        opened++;
    }
    names_free(v, n);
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

static int in_trash(struct files *f) { size_t l = strlen(TRASH); return !strncmp(f->dir, TRASH, l) && (!f->dir[l] || f->dir[l] == '/'); }

/* one item to the Trash (or, in the Trash, away for good); 0 or -errno */
static int delete_one(struct files *f, const char *name)
{
    char p[VFS_PATH_MAX], t[VFS_PATH_MAX];
    ui_path_join(p, sizeof p, f->dir, name);
    if (in_trash(f)) {
        int e = remove_tree(p, 0);
        ui_mk("files: delete 1 item %d", e);
        return e;
    }
    vfs_mkdir_p(TRASH, 0755);
    ui_path_join(t, sizeof t, TRASH, name);
    struct vfs_stat st;
    for (int k = 2; !vfs_lstat(t, &st) && k < 100; k++) {
        char nm[VFS_NAME_MAX + 8];
        ksnprintf(nm, sizeof nm, "%s.%d", name, k);
        ui_path_join(t, sizeof t, TRASH, nm);
    }
    int e = vfs_rename(p, t);
    if (e == -EXDEV) e = remove_tree(p, 0);
    ui_mk("files: trash 1 item %d", e);
    return e;
}

static void delete_names(struct files *f, char **v, int n)
{
    int done = 0;
    for (int i = 0; i < n; i++) {
        char p[VFS_PATH_MAX];
        ui_path_join(p, sizeof p, f->dir, v[i]);
        if (!in_trash(f) && holds_swap(p)) { swap_msg(f->win); break; }
        int e = delete_one(f, v[i]);
        if (e) {
            char b[160];
            ksnprintf(b, sizeof b, "%s could not be deleted: %s.", n > 1 ? "One of the items" : "It", kstrerror(e));
            ui_message_box(f->win, "Files", b, UI_ICON_ERROR, 0, 0, 0);
            break;
        }
        done++;
    }
    if (n > 1) ui_mk("files: %d of %d items deleted", done, n);
    load(f);
}

static void delete_sel(struct files *f)
{
    int n;
    char **v = picked(f, &n);
    if (!n) return;
    if (in_trash(f)) {                                        /* for good: asked first */
        names_free(f->purge, f->npurge);
        f->purge = v;
        f->npurge = n;
        char b[160];
        static const char *const bt[] = { "Delete for good", "Cancel" };
        if (n == 1) strlcpy(b, "Delete this item for good? It can't be brought back.", sizeof b);
        else ksnprintf(b, sizeof b, "Delete these %d items for good? They can't be brought back.", n);
        ui_message_box(f->win, "Files", b, UI_ICON_WARNING, bt, 2, C_DLG_PURGE);
        return;
    }
    delete_names(f, v, n);
    names_free(v, n);
}

static void empty_trash(struct files *f)
{
    struct ui_dent *v;
    int n = ui_dir_read(TRASH, &v), bad = 0;
    for (int i = 0; i < n; i++) {
        char p[VFS_PATH_MAX];
        ui_path_join(p, sizeof p, TRASH, v[i].name);
        if (remove_tree(p, 0)) bad++;
    }
    if (n > 0) kmfree(v);
    ui_mk("files: trash emptied, %d items, %d left", n > 0 ? n : 0, bad);
    if (bad) ui_message_box(f->win, "Files", "Some items in the Trash could not be deleted.", UI_ICON_WARNING, 0, 0, 0);
    for (struct files *w = all_wins; w; w = w->next) if (in_trash(w)) load(w);
}

/* ------------------------------------------------------------------ Properties: a window whose text is painted
 * (the log lists labels and dialogs with their text, and it goes to the PC: no file names there) */
struct props { ui_window *win; char line[7][2][192]; int n; };

static int props_event(const struct ui_event *ev)
{
    struct props *p = ui_window_user(ev->win);
    if (!p) return 0;
    switch (ev->type) {
    case UI_EV_PAINT: {
        int cw, ch;
        ui_window_size(ev->win, &cw, &ch);
        const struct font *fb = ui_font(UI_FONT_BOLD), *fn = ui_font(UI_FONT_BODY);
        for (int i = 0; i < p->n; i++) {
            int y = 20 + i * (fn->line_h + 12);
            ui_text_box(ev->paint.gc, fb, (struct ui_rect){ 20, y, 110, fn->line_h }, p->line[i][0], ui_color_of(UI_C_TEXT_DIM), UI_TEXT_ELLIPSIS);
            ui_text_box(ev->paint.gc, fn, (struct ui_rect){ 136, y, cw - 156, fn->line_h }, p->line[i][1], ui_color_of(UI_C_TEXT), UI_TEXT_ELLIPSIS);
        }
        return 0;
    }
    case UI_EV_COMMAND: if (ev->command.id == C_PROPS_CLOSE) ui_window_close(p->win); return 1;
    case UI_EV_DESTROY: kmfree(p); return 1;
    }
    return 0;
}

/* how much a folder holds (files, folders, bytes), walking at most limit items; 1 when it stopped early */
static int tree_size(const char *p, int depth, int *files, int *dirs, uint64_t *bytes, int *budget)
{
    struct ui_dent *v;
    int n = ui_dir_read(p, &v), cut = 0;
    for (int i = 0; i < n && !cut; i++) {
        if (--*budget <= 0) { cut = 1; break; }
        char c[VFS_PATH_MAX];
        struct vfs_stat st;
        ui_path_join(c, sizeof c, p, v[i].name);
        if (vfs_lstat(c, &st)) continue;
        if (S_ISDIR(st.mode)) { (*dirs)++; if (depth < 24) cut = tree_size(c, depth + 1, files, dirs, bytes, budget); }
        else { (*files)++; *bytes += st.size; }
    }
    if (n > 0) kmfree(v);
    return cut;
}

static void props_open(struct files *f)
{
    int n;
    char **v = picked(f, &n);
    struct props *p = kzalloc(sizeof *p);
    if (!p) { names_free(v, n); return; }
    char s[40];
    if (n == 1) {
        char path[VFS_PATH_MAX];
        struct vfs_stat st;
        ui_path_join(path, sizeof path, f->dir, v[0]);
        int isdir = !vfs_stat(path, &st) && S_ISDIR(st.mode);
        struct ui_dent e;
        memset(&e, 0, sizeof e);
        strlcpy(e.name, v[0], sizeof e.name);
        e.dir = isdir;
        strlcpy(p->line[p->n][0], "Name", 192); strlcpy(p->line[p->n++][1], v[0], 192);
        strlcpy(p->line[p->n][0], "Type", 192); type_text(&e, ui_icon_for(v[0], isdir), p->line[p->n++][1], 192);
        if (isdir) {
            int fl = 0, dr = 0, budget = 50000;
            uint64_t by = 0;
            int cut = tree_size(path, 0, &fl, &dr, &by, &budget);
            nice_size(by, s, sizeof s);
            strlcpy(p->line[p->n][0], "Holds", 192);
            ksnprintf(p->line[p->n++][1], 192, "%s%d file%s in %d folder%s, %s", cut ? "more than " : "", fl, fl == 1 ? "" : "s", dr, dr == 1 ? "" : "s", s);
        } else {
            nice_size(st.size, s, sizeof s);
            strlcpy(p->line[p->n][0], "Size", 192);
            ksnprintf(p->line[p->n++][1], 192, "%s (%llu bytes)", s, (unsigned long long)st.size);
        }
        strlcpy(p->line[p->n][0], "Modified", 192); when_text(st.mtime, p->line[p->n++][1], 192);
        strlcpy(p->line[p->n][0], "Where", 192); strlcpy(p->line[p->n++][1], f->dir, 192);
        strlcpy(p->line[p->n][0], "Permissions", 192);
        ksnprintf(p->line[p->n++][1], 192, "%03o, owner %u", (unsigned)(st.mode & 0777), (unsigned)st.uid);
    } else {
        int fl = 0, dr = 0;
        uint64_t by = 0;
        for (int i = 0; i < n; i++) {
            char path[VFS_PATH_MAX];
            struct vfs_stat st;
            ui_path_join(path, sizeof path, f->dir, v[i]);
            if (vfs_stat(path, &st)) continue;
            if (S_ISDIR(st.mode)) dr++;
            else { fl++; by += st.size; }
        }
        nice_size(by, s, sizeof s);
        strlcpy(p->line[p->n][0], "Picked", 192);
        ksnprintf(p->line[p->n++][1], 192, "%d items: %d file%s, %d folder%s", n, fl, fl == 1 ? "" : "s", dr, dr == 1 ? "" : "s");
        strlcpy(p->line[p->n][0], "Files' size", 192); strlcpy(p->line[p->n++][1], s, 192);
        strlcpy(p->line[p->n][0], "Where", 192); strlcpy(p->line[p->n++][1], f->dir, 192);
    }
    names_free(v, n);
    int h = 20 + p->n * (ui_font(UI_FONT_BODY)->line_h + 12) + 64;
    struct ui_window_desc d = { "Properties", UI_POS_CENTER, 0, 520, h, 0, 0, UI_WIN_DIALOG, UI_ICON_INFO, f->win, props_event, p };
    if (!(p->win = ui_window_open(&d))) { kmfree(p); return; }
    ui_widget *b = ui_button(p->win, 520 - 120, h - 52, 100, 36, "Close", C_PROPS_CLOSE);
    ui_button_set_style(b, UI_BUTTON_DEFAULT);
    ui_mk("files: properties of %d item%s", n, n == 1 ? "" : "s");
}

/* ------------------------------------------------------------------ copy, cut and paste (files-copy)
 * Copy and Cut remember the picked files and folders; Paste puts them into the folder on show, one after the other.
 * The bytes go over on a worker thread (fcopy.c) in pieces, so a file of any size copies and Files keeps drawing; a
 * copy that takes more than a moment shows a window with a bar, how much is done, the time left and Cancel.  Messages
 * are plain words, and neither they nor the log name a file (the log goes to the PC; dialogs are logged with their
 * text). */
#define CP_MAX_ITEMS 100000
#define CP_SHOW_NOW  (256ull << 20)     /* a copy this big shows its window at the first tick (a quarter second: one that fails
                                         * at once, on a drive that can only be read, shows none), a smaller one after a second */
#define CP_CANCEL    1
#define CLIP_MAX     1000

static struct { char **paths; int n, cut; } clip;

static void clip_clear(void) { names_free(clip.paths, clip.n); clip.paths = 0; clip.n = 0; }

/* a moved item is not on the clipboard any more */
static void clip_forget(const char *path)
{
    for (int i = 0; i < clip.n; i++)
        if (!strcmp(clip.paths[i], path)) {
            kmfree(clip.paths[i]);
            memmove(&clip.paths[i], &clip.paths[i + 1], sizeof clip.paths[0] * (size_t)(clip.n - i - 1));
            clip.n--;
            return;
        }
}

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

/* the paste of several items: one after the other (pq_next after each) */
static struct { struct files *f; char **src; int n, i, cnt, cut, mode; } pq;   /* cnt held; mode: 0 keep both, 1 replace, 2 skip */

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
    pq.n = pq.i;                                              /* the items after it are not pasted either */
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
    ui_app_set_unsaved(extracting());                         /* an archive being unpacked holds an update too */
    ui_window *w = some_win(c->owner);
    if (!e && c->j.move) clip_forget(c->j.src);
    int more = !e && pq.i < pq.n;
    if (!e && shown && !more) ui_notify(c->j.move ? "Move finished" : "Copy finished", c->what, UI_ICON_FILES);
    if (e && e != -ECANCELED) copy_error(w, e, c->j.where, c->j.move);
    else if (c->j.kept) ui_message_box(w, "Files", "Everything was copied, but some of the originals could not be removed.", UI_ICON_WARNING, 0, 0, 0);
    else if (c->j.skipped) ui_message_box(w, "Files", "Everything was copied except some shortcuts (links) inside the folder.", UI_ICON_WARNING, 0, 0, 0);
    char ddir[VFS_PATH_MAX], sdir[VFS_PATH_MAX], name[VFS_NAME_MAX + 1];
    strlcpy(ddir, c->ddir, sizeof ddir);
    strlcpy(sdir, c->sdir, sizeof sdir);
    strlcpy(name, e ? "" : ui_basename(c->j.dst), sizeof name);
    int move = c->j.move;
    job_free(c);
    if (e) pq.n = pq.i;                                       /* a copy that failed stops the ones after it */
    refresh_dirs(ddir, move ? sdir : 0, name[0] ? name : 0);
    pq_next();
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

/* src (a file or folder) to dst (free, or a file that a whole copy replaces), moved when cut; 1 when a copy started on
 * the worker (it ends in job_done), 0 when it is done or failed here */
static int paste_to(struct files *f, const char *src, const char *dst, int replace, int cut)
{
    struct vfs_stat st, dd;
    char ddir[VFS_PATH_MAX], b[200], sz[24], pl[96];
    struct cjob *c = &cj;
    ui_path_parent(ddir, sizeof ddir, dst);
    if (vfs_lstat(src, &st)) { copy_error(f->win, -ENOENT, FC_W_READ, cut); clip_forget(src); return 0; }
    if ((cut && holds_swap(src)) || (replace && holds_swap(dst))) { swap_msg(f->win); return 0; }
    if (cut && !vfs_stat(ddir, &dd) && dd.dev == st.dev) {     /* the same drive: it only gets its new place */
        int e = replace ? vfs_unlink(dst) : 0;
        if (!e) e = vfs_rename(src, dst);
        if (e != -EXDEV) {
            ui_mk("files: move 1 item on its drive, %d", e);
            if (e) { copy_error(f->win, e, FC_W_WRITE, 1); pq.n = pq.i; }
            else clip_forget(src);
            char sdir[VFS_PATH_MAX];
            ui_path_parent(sdir, sizeof sdir, src);
            refresh_dirs(ddir, sdir, e ? 0 : ui_basename(dst));
            return 0;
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
        pq.n = pq.i;
        return 0;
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
        pq.n = pq.i;
        return 0;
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
    return 1;
}

static void clip_set(struct files *f, int cut)
{
    int n;
    char **v = picked(f, &n);
    if (!n) { status_set(f, "First click a file or folder, then choose Copy or Cut."); return; }
    int got = n;
    if (n > CLIP_MAX) n = CLIP_MAX;
    clip_clear();
    clip.paths = kzalloc(sizeof(char *) * (size_t)n);
    for (int i = 0; clip.paths && i < n; i++) {
        char p[VFS_PATH_MAX];
        ui_path_join(p, sizeof p, f->dir, v[i]);
        if (cut && holds_swap(p)) { names_free(v, got); clip_clear(); swap_msg(f->win); return; }
        if ((clip.paths[clip.n] = kstrdup(p))) clip.n++;
    }
    names_free(v, got);
    clip.cut = cut;
    char b[120];
    if (clip.n == 1) strlcpy(b, cut ? "Cut. Now open the folder where it should go and choose Paste."
                                    : "Copied. Now open the folder where the copy should go and choose Paste.", sizeof b);
    else ksnprintf(b, sizeof b, "%d items %s. Now open the folder where they should go and choose Paste.", clip.n, cut ? "cut" : "copied");
    status_set(f, b);
    ui_mk("files: %s picked", cut ? "cut" : "copy");
}

/* the next item of a paste of several: copy_name for a name that is taken (keep both), replace, or skip */
static void pq_next(void)
{
    while (pq.src && pq.i < pq.n && !cj.busy) {
        struct files *f = pq.f;
        int alive = 0;
        for (struct files *w = all_wins; w; w = w->next) alive |= w == f;
        if (!alive) break;
        const char *src = pq.src[pq.i++];
        struct vfs_stat st, dt;
        char dst[VFS_PATH_MAX];
        if (!src || vfs_lstat(src, &st)) continue;
        ui_path_join(dst, sizeof dst, f->dir, ui_basename(src));
        size_t l = strlen(src);
        if (S_ISDIR(st.mode) && !strncmp(f->dir, src, l) && (f->dir[l] == '/' || !f->dir[l] || l == 1)) continue;   /* into itself */
        int taken = !vfs_lstat(dst, &dt), replace = 0;
        if (!strcmp(dst, src)) {
            if (pq.cut) continue;                               /* already here */
            taken = 1;
        }
        if (taken) {
            if (pq.mode == 2) continue;
            if (pq.mode == 1 && strcmp(dst, src) && !S_ISDIR(st.mode) && !S_ISDIR(dt.mode)) replace = 1;
            else if (copy_name(f->dir, ui_basename(src), S_ISDIR(st.mode), pq.cut && strcmp(dst, src), dst, sizeof dst)) {
                copy_error(f->win, -ENAMETOOLONG, FC_W_WRITE, 0);
                break;
            }
        }
        if (paste_to(f, src, dst, replace, pq.cut)) return;     /* on the worker: job_done comes back here */
    }
    if (pq.src && !cj.busy) {
        if (pq.n > 1) ui_mk("files: paste of %d items ended at %d", pq.n, pq.i);
        names_free(pq.src, pq.cnt);
        memset(&pq, 0, sizeof pq);
    }
}

static void pq_start(struct files *f, int mode)
{
    if (pq.src) return;
    pq.src = kzalloc(sizeof(char *) * (size_t)clip.n);
    if (!pq.src) return;
    for (int i = 0; i < clip.n; i++) pq.src[i] = kstrdup(clip.paths[i]);
    pq.n = pq.cnt = clip.n;
    pq.i = 0;
    pq.cut = clip.cut;
    pq.mode = mode;
    pq.f = f;
    pq_next();
}

static void paste(struct files *f)
{
    struct vfs_stat st, dt;
    char dst[VFS_PATH_MAX];
    if (!clip.n) { status_set(f, "Nothing to paste yet: click a file or folder and choose Copy first."); return; }
    if (cj.busy || pq.src) {
        ui_message_box(f->win, "Files", "Files is still copying. Please wait until that is done, then paste again.", UI_ICON_INFO, 0, 0, 0);
        return;
    }
    if (clip.n > 1) {                                           /* several: the names that are taken, asked once */
        int taken = 0;
        for (int i = 0; i < clip.n; i++) {
            ui_path_join(dst, sizeof dst, f->dir, ui_basename(clip.paths[i]));
            size_t l = strlen(clip.paths[i]);
            if (!vfs_lstat(clip.paths[i], &st) && S_ISDIR(st.mode) && !strncmp(f->dir, clip.paths[i], l) &&
                (f->dir[l] == '/' || !f->dir[l] || l == 1)) {
                ui_message_box(f->win, "Files", clip.cut ? "A folder can't be moved into itself." : "A folder can't be copied into itself.",
                               UI_ICON_WARNING, 0, 0, 0);
                return;
            }
            taken += strcmp(dst, clip.paths[i]) && !vfs_lstat(dst, &dt);
        }
        if (!taken) { pq_start(f, 0); return; }
        char b[200];
        static const char *const b4[] = { "Keep both", "Replace", "Skip those", "Cancel" };
        ksnprintf(b, sizeof b, "%d of the %d items have names that are already here. Keep both (the new ones get new names), "
                  "replace the files that are here, or skip those items?", taken, clip.n);
        ui_message_box(f->win, "Files", b, UI_ICON_QUESTION, b4, 4, C_DLG_MULTI);
        return;
    }
    const char *src = clip.paths[0];
    if (vfs_lstat(src, &st)) { copy_error(f->win, -ENOENT, FC_W_READ, clip.cut); clip_clear(); return; }
    const char *name = ui_basename(src);
    size_t l = strlen(src);
    ui_path_join(dst, sizeof dst, f->dir, name);
    if (!strcmp(dst, src)) {                                    /* its own folder: a copy gets "NAME (copy)" */
        if (clip.cut) { status_set(f, "It is already in this folder."); return; }
        if (copy_name(f->dir, name, S_ISDIR(st.mode), 0, dst, sizeof dst)) { copy_error(f->win, -ENAMETOOLONG, FC_W_WRITE, 0); return; }
        paste_to(f, src, dst, 0, 0);
        return;
    }
    if (S_ISDIR(st.mode) && !strncmp(f->dir, src, l) && (f->dir[l] == '/' || !f->dir[l] || l == 1)) {
        ui_message_box(f->win, "Files", clip.cut ? "A folder can't be moved into itself." : "A folder can't be copied into itself.",
                       UI_ICON_WARNING, 0, 0, 0);
        return;
    }
    if (!vfs_lstat(dst, &dt)) {                                 /* the name is taken here: ask */
        strlcpy(f->pend_src, src, sizeof f->pend_src);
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
    paste_to(f, src, dst, 0, clip.cut);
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

/* ------------------------------------------------------------------ Extract here (files-extract)
 * The archives picked are unpacked one after the other on a worker thread of their own (fextract.c runs Alpine's tar,
 * unzip, gzip, xz, bzip2 or zstd as a child process), so Files keeps drawing and a copy can go on meanwhile.  The status
 * line says "Extracting NAME..." (painted, never logged); a message that quotes the tool is a window whose text is
 * painted too (the log lists dialogs with their text, and a tool's line names what is inside the archive).  The log gets
 * the results as numbers only. */
struct xjob {
    struct fx_job j;
    int busy;
    char name[VFS_NAME_MAX + 1], dir[VFS_PATH_MAX];
};
static struct xjob xj;                  /* one archive at a time */
static volatile int xj_go;              /* the extract worker's futex word: 1 while it unpacks xj */
static int xworker_up;
static struct { char **src; int n, i, cnt; ui_window *owner; } xq;   /* the archives waiting, as whole paths (cnt held) */

static void xq_next(void);

/* the archive being unpacked (its name), which of how many; 0 none */
static const char *extract_now(int *i, int *n)
{
    if (!xj.busy) return 0;
    *i = xq.i;
    *n = xq.n;
    return xj.name;
}

static void status_all(void) { for (struct files *w = all_wins; w; w = w->next) status_update(w); }
static int extracting(void) { return xj.busy; }

/* the picked items: 1 every one is an archive Files can unpack, 2 one is a .7z or .rar (*ending: which), 0 else */
static int extract_state(struct files *f, const char **ending)
{
    int n = 0, notool = 0;
    for (int i = 0; i < f->nvis; i++) {
        int k = f->vis[i], ext = 0;
        if (!f->meta[k].sel) continue;
        if (f->ents[k].dir) return 0;
        int kind = fx_kind(f->ents[k].name, &ext);
        if (kind == FX_NONE) return 0;
        if (kind == FX_NOTOOL && !notool++ && ending) *ending = f->ents[k].name + strlen(f->ents[k].name) - ext;
        n++;
    }
    return !n ? 0 : notool ? 2 : 1;
}

/* ".tar.gz" of a name, lower case */
static void ending_of(const char *name, char *out, size_t cap)
{
    int ext = 0;
    fx_kind(name, &ext);
    const char *e = name + strlen(name) - ext;
    size_t i = 0;
    for (; e[i] && i + 1 < cap; i++) out[i] = (char)lower((unsigned char)e[i]);
    out[i] = 0;
}

static void missing_msg(ui_window *w, const char *name, const char *tool)
{
    char e[16], b[200];
    ending_of(name, e, sizeof e);
    ksnprintf(b, sizeof b, "Extracting %s files needs %s from the Unix tools: install \"Unix tools\" in Software.", e, tool);
    ui_message_box(w, "Files", b, UI_ICON_INFO, 0, 0, 0);
}

/* a message whose text is painted: what the tool said names things inside the archive, and the log lists dialogs */
struct xmsg { ui_window *win; int icon, th; char head[200], body[FX_LINE + 40]; };

static int xmsg_event(const struct ui_event *ev)
{
    struct xmsg *m = ui_window_user(ev->win);
    if (!m) return 0;
    switch (ev->type) {
    case UI_EV_PAINT: {
        int cw, ch;
        ui_window_size(ev->win, &cw, &ch);
        const struct font *fb = ui_font(UI_FONT_BOLD), *fn = ui_font(UI_FONT_BODY);
        ui_icon(ev->paint.gc, m->icon, 48, 24, 22);
        ui_text_box(ev->paint.gc, fb, (struct ui_rect){ 88, 24, cw - 112, m->th }, m->head, ui_color_of(UI_C_TEXT), UI_TEXT_WRAP);
        if (m->body[0])
            ui_text_box(ev->paint.gc, fn, (struct ui_rect){ 88, 24 + m->th + 10, cw - 112, ch - m->th - 120 }, m->body,
                        ui_color_of(UI_C_TEXT_DIM), UI_TEXT_WRAP);
        return 0;
    }
    case UI_EV_COMMAND: if (ev->command.id == C_XMSG_CLOSE) ui_window_close(m->win); return 1;
    case UI_EV_DESTROY: kmfree(m); return 1;
    }
    return 0;
}

static void xmsg_open(ui_window *owner, int icon, const char *head, const char *line)
{
    struct xmsg *m = kzalloc(sizeof *m);
    if (!m) return;
    m->icon = icon;
    strlcpy(m->head, head, sizeof m->head);
    if (line && line[0]) ksnprintf(m->body, sizeof m->body, "The tool said: %s", line);
    const struct font *fb = ui_font(UI_FONT_BOLD), *fn = ui_font(UI_FONT_BODY);
    struct ui_rect box = { 0, 0, 408, 0 };
    m->th = ui_text_box(0, fb, box, m->head, 0, UI_TEXT_WRAP);
    int bh = m->body[0] ? ui_text_box(0, fn, box, m->body, 0, UI_TEXT_WRAP) + 10 : 0;
    int h = 24 + (m->th + bh > 48 ? m->th + bh : 48) + 24 + 32 + 20;
    struct ui_window_desc d = { "Files", UI_POS_CENTER, 0, 520, h, 0, 0, UI_WIN_DIALOG | (owner ? UI_WIN_MODAL | UI_WIN_NO_TASKBAR : 0),
                                icon, owner, xmsg_event, m, 0 };       /* as the toolkit's message boxes */
    if (!(m->win = ui_window_open(&d))) { kmfree(m); return; }
    ui_widget *b = ui_button(m->win, 520 - 24 - 96, h - 20 - 32, 96, 32, "OK", C_XMSG_CLOSE);
    ui_button_set_style(b, UI_BUTTON_DEFAULT);
    ui_widget_focus(b);
}

/* the result of one archive, on the UI thread */
static void xj_done(void *arg)
{
    struct xjob *x = arg;
    struct fx_job *j = &x->j;
    int e = j->err;
    x->busy = 0;
    ui_app_set_unsaved(cj.busy);
    ui_mk("files: extract %d of %d: %s, tool status %d%s", xq.i, xq.n, !e ? "done" : e == FX_E_TOOL ? "the tool failed" :
          e == FX_E_EMPTY ? "empty" : e == FX_E_NOTOOL ? "tool missing" : "failed", j->status, j->warned ? ", it warned" : "");
    if (e && e != FX_E_TOOL && e != FX_E_EMPTY && e != FX_E_NOTOOL) ui_mk("files: extract error %d", e);
    ui_window *w = some_win(xq.owner);
    char made[VFS_NAME_MAX + 1] = "";
    if (!e) strlcpy(made, ui_basename(j->made), sizeof made);
    if (!e && j->warned)
        xmsg_open(w, UI_ICON_WARNING, "The archive was unpacked, but the tool warned that some of it may be missing or was "
                  "changed to stay inside the folder.", j->line);
    else if (e == FX_E_NOTOOL) missing_msg(w, x->name, j->tool ? j->tool : "a program");
    else if (e == FX_E_EMPTY) ui_message_box(w, "Files", "There was nothing in this archive to unpack.", UI_ICON_INFO, 0, 0, 0);
    else if (e == -ENOSPC) ui_message_box(w, "Files", "The drive is full, so the archive could not be unpacked. Nothing "
                                          "half-unpacked was left behind.", UI_ICON_ERROR, 0, 0, 0);
    else if (e == FX_E_TOOL) {
        int pw = strstr(j->line, "password") != 0;
        xmsg_open(w, UI_ICON_ERROR, pw ? "This archive is protected with a password, and Files can't unpack such archives yet. "
                                         "Nothing half-unpacked was left behind."
                                       : "The archive could not be unpacked: it may be damaged or not what its name says. "
                                         "Nothing half-unpacked was left behind.", j->line);
    } else if (e == -EROFS || e == -EACCES || e == -EPERM)
        ui_message_box(w, "Files", "Nothing can be put here: this place can only be read, not changed.", UI_ICON_ERROR, 0, 0, 0);
    else if (e == -ENAMETOOLONG) ui_message_box(w, "Files", "A name is too long for this place.", UI_ICON_ERROR, 0, 0, 0);
    else if (e == -ENOENT) ui_message_box(w, "Files", "The archive is not there any more.", UI_ICON_ERROR, 0, 0, 0);
    else if (e) {
        char b[120];
        ksnprintf(b, sizeof b, "The archive could not be unpacked (error %d).", -e);
        ui_message_box(w, "Files", b, UI_ICON_ERROR, 0, 0, 0);
    }
    char dir[VFS_PATH_MAX], name[VFS_NAME_MAX + 1];
    strlcpy(dir, x->dir, sizeof dir);
    strlcpy(name, x->name, sizeof name);
    refresh_dirs(dir, 0, made[0] ? made : 0);
    xq_next();                                              /* the next one, or the status lines without "Extracting" */
    if (made[0] && !xj.busy)
        for (struct files *f = all_wins; f; f = f->next)
            if (!strcmp(f->dir, dir)) {
                char b[VFS_NAME_MAX * 2 + 40];
                ksnprintf(b, sizeof b, "%s was unpacked to %s.", name, made);
                status_set(f, b);
            }
}

/* the extract worker: one for the program's life, as the copy's */
static void xworker(void *arg)
{
    (void)arg;
    for (;;) {
        while (!__atomic_load_n(&xj_go, __ATOMIC_ACQUIRE)) dv_futex_wait(&xj_go, 0, -1);
        fx_run(&xj.j);
        __atomic_store_n(&xj_go, 0, __ATOMIC_RELEASE);
        ui_post(xj_done, &xj);
    }
}

static void xq_next(void)
{
    while (xq.src && xq.i < xq.n && !xj.busy) {
        const char *src = xq.src[xq.i++];
        struct vfs_stat st;
        if (!src || vfs_lstat(src, &st) || !S_ISREG(st.mode)) continue;
        const char *tool = fx_missing(fx_kind(ui_basename(src), 0));
        if (tool) { missing_msg(some_win(xq.owner), ui_basename(src), tool); continue; }
        if (!xworker_up) {
            if (ui_task_spawn(xworker, 0) < 0) {
                ui_message_box(some_win(xq.owner), "Files", "There is not enough memory free for this. Close a program, then try again.",
                               UI_ICON_ERROR, 0, 0, 0);
                xq.n = xq.i;
                break;
            }
            xworker_up = 1;
        }
        memset(&xj, 0, sizeof xj);
        strlcpy(xj.j.src, src, sizeof xj.j.src);
        strlcpy(xj.name, ui_basename(src), sizeof xj.name);
        ui_path_parent(xj.dir, sizeof xj.dir, src);
        xj.busy = 1;
        ui_app_set_unsaved(1);                              /* an update waits until it is done */
        ui_mk("files: extract %d of %d started", xq.i, xq.n);
        __atomic_store_n(&xj_go, 1, __ATOMIC_RELEASE);
        dv_futex_wake(&xj_go, 1);
        status_all();
        return;
    }
    if (xq.src && !xj.busy) {
        names_free(xq.src, xq.cnt);
        memset(&xq, 0, sizeof xq);
        status_all();
    }
}

/* File > Extract here: every picked archive, after the ones that wait already */
static void extract_sel(struct files *f)
{
    const char *ending = 0;
    int st = extract_state(f, &ending);
    if (st == 2) {
        char b[160], e[12];
        size_t i = 0;
        for (; ending && ending[i] && i + 1 < sizeof e; i++) e[i] = (char)lower((unsigned char)ending[i]);
        e[i] = 0;
        ksnprintf(b, sizeof b, "Files can't unpack %s archives: DeviOS has no program for them.", e);
        ui_message_box(f->win, "Files", b, UI_ICON_INFO, 0, 0, 0);
        return;
    }
    if (st != 1) { status_set(f, "Extract here unpacks archives: .zip, .tar, .tar.gz, .tar.xz, .tar.bz2, .tar.zst, .gz, .xz, .bz2, .zst."); return; }
    int n;
    char **v = picked(f, &n);
    if (!n) return;
    for (int i = 0; i < n; i++) {                           /* a missing tool: said once, before anything starts */
        const char *tool = fx_missing(fx_kind(v[i], 0));
        if (tool) { missing_msg(f->win, v[i], tool); names_free(v, n); return; }
    }
    char **nv = krealloc(xq.src, sizeof(char *) * (size_t)(xq.cnt + n));
    if (!nv) { names_free(v, n); return; }
    xq.src = nv;
    if (xq.n < xq.cnt) { for (int i = xq.n; i < xq.cnt; i++) kmfree(xq.src[i]); xq.cnt = xq.n; }   /* cut short before */
    for (int i = 0; i < n; i++) {
        char p[VFS_PATH_MAX];
        ui_path_join(p, sizeof p, f->dir, v[i]);
        xq.src[xq.cnt++] = kstrdup(p);
    }
    xq.n = xq.cnt;
    names_free(v, n);
    xq.owner = f->win;
    xq_next();
}

/* a text field has the keyboard: Ctrl+C/X/V/A and Delete are its own (the menu bar's keys come first) */
static int field_key(struct files *f, int code, uint32_t ch)
{
    struct ui_window *w = wm_win(f->win);          /* f->win is a handle */
    if (!w || (w->focus != f->path && w->focus != f->search)) return 0;
    struct ui_event k;
    memset(&k, 0, sizeof k);
    k.type = UI_EV_KEY;
    k.win = f->win;
    k.widget = w->focus;
    k.key.code = (uint16_t)code;
    k.key.down = 1;
    k.key.mods = ch ? MOD_LCTRL : 0;
    k.key.ch = ch;
    ui_widget_key(w->focus, &k);
    return 1;
}

static void copy_path(struct files *f)
{
    int n;
    char **v = picked(f, &n);
    size_t cap = (size_t)(n ? n : 1) * (VFS_PATH_MAX + 2), k = 0;
    char *b = kmalloc(cap);
    if (!b) { names_free(v, n); return; }
    if (!n) k = strlcpy(b, f->dir, cap);
    for (int i = 0; i < n; i++) {
        char p[VFS_PATH_MAX];
        ui_path_join(p, sizeof p, f->dir, v[i]);
        k += (size_t)ksnprintf(b + k, cap - k, "%s%s", i ? "\n" : "", p);
    }
    ui_clipboard_set(b, k);
    status_set(f, n > 1 ? "The paths are copied." : "The path is copied.");
    ui_mk("files: path copied");
    kmfree(b);
    names_free(v, n);
}

/* ------------------------------------------------------------------ the folder view: mouse and keys */
static void view_menu(struct files *f, int cx, int cy, int on_item)
{
    struct ui_rect vr = ui_widget_rect(f->view);
    int sx, sy;
    ui_canvas_scroll(f->view, &sx, &sy);
    int x = vr.x + cx - sx, y = vr.y + cy - sy;
    if (on_item) {                                              /* archives picked: Extract here after the Open items */
        static struct ui_menu_item ctx[14];
        static char no[64];
        const char *ending = 0;
        int st = extract_state(f, &ending), k = 0;
        for (int i = 0; i < 13; i++) {
            ctx[k++] = ctx_items[i];
            if (i != 1 || !st) continue;
            if (st == 1) ctx[k++] = (struct ui_menu_item){ "Extract here", C_EXTRACT, 0, 0, 0, 0, 0 };
            else {
                ksnprintf(no, sizeof no, "Extract here (no program for %s)", ending ? ending : "it");
                for (char *q = no; *q; q++) *q = (char)lower((unsigned char)*q);
                no[0] = 'E';
                ctx[k++] = (struct ui_menu_item){ no, C_EXTRACT, 0, 0, UI_MI_DISABLED, 0, 0 };
            }
        }
        ui_popup_menu(f->win, x, y, ctx, k);
        return;
    }
    int n = 0;
    bg_items[n++] = (struct ui_menu_item){ "New folder", C_NEWDIR, 0, 0, 0, 0, 0 };
    bg_items[n++] = (struct ui_menu_item){ "New text file", C_NEWFILE, 0, 0, 0, 0, 0 };
    bg_items[n++] = (struct ui_menu_item){ "Paste", C_PASTE, 0, 0, clip.n ? 0 : UI_MI_DISABLED, 0, 0 };
    bg_items[n++] = (struct ui_menu_item){ 0, 0, 0, 0, 0, 0, 0 };
    bg_items[n++] = (struct ui_menu_item){ "Select all", C_SELALL, 0, 0, 0, 0, 0 };
    bg_items[n++] = (struct ui_menu_item){ "Sort by", 0, 0, 0, 0, sort_items, 6 };
    bg_items[n++] = (struct ui_menu_item){ f->mode == V_DETAILS ? "Show as icons" : "Show as details", f->mode == V_DETAILS ? C_V_ICONS : C_V_DETAILS, 0, 0, 0, 0, 0 };
    bg_items[n++] = (struct ui_menu_item){ "Show hidden files", C_HIDDEN, 0, 0, f->hidden ? UI_MI_CHECKED : 0, 0, 0 };
    bg_items[n++] = (struct ui_menu_item){ 0, 0, 0, 0, 0, 0, 0 };
    if (pinned(f->dir)) bg_items[n++] = (struct ui_menu_item){ "Take off the sidebar", C_UNPIN, 0, 0, 0, 0, 0 };
    else bg_items[n++] = (struct ui_menu_item){ "Pin this folder to the sidebar", C_PIN, 0, 0, 0, 0, 0 };
    if (in_trash(f)) bg_items[n++] = (struct ui_menu_item){ "Empty the Trash", C_EMPTY_TRASH, 0, 0, f->nents ? 0 : UI_MI_DISABLED, 0, 0 };
    bg_items[n++] = (struct ui_menu_item){ "Refresh", C_REFRESH, 0, 0, 0, 0, 0 };
    ui_popup_menu(f->win, x, y, bg_items, n);
}

static void move_cursor(struct files *f, int to, uint16_t mods)
{
    if (!f->nvis) return;
    if (to < 0) to = 0;
    if (to >= f->nvis) to = f->nvis - 1;
    if (mods & MOD_SHIFT) {
        if (f->anchor < 0) f->anchor = f->cursor >= 0 ? f->cursor : to;
        pick(f, to, MOD_SHIFT);
    } else if (mods & MOD_CTRL) {                              /* Ctrl+arrows move without picking; Ctrl+Space picks */
        f->cursor = to;
        ensure_visible(f, to);
        ui_canvas_invalidate(f->view, 0, 0, -1, -1);
    } else pick(f, to, 0);
}

static void type_to(struct files *f, uint32_t ch)
{
    uint64_t now = wm_now();
    size_t l = strlen(f->typed);
    if (now - f->typed_t > TYPE_MS) l = 0;
    if (l < sizeof f->typed - 1) { f->typed[l++] = (char)ch; f->typed[l] = 0; }
    f->typed_t = now;
    int same = 1;                                              /* the same letter again: the next name with it */
    for (size_t i = 1; i < l; i++) same &= f->typed[i] == f->typed[0];
    int start = f->cursor < 0 ? 0 : f->cursor + (same && l > 1 ? 1 : (l == 1 ? 1 : 0));
    const char *want = same && l > 1 ? f->typed + l - 1 : f->typed;
    for (int n = 0; n < f->nvis; n++) {
        int i = (start + n) % f->nvis;
        const char *nm = f->ents[f->vis[i]].name;
        if (nm[0] == '.' && want[0] != '.') nm++;              /* ".trash" is found by "tra" */
        size_t k = 0;
        while (want[k] && lower((unsigned char)nm[k]) == lower((unsigned char)want[k])) k++;
        if (!want[k]) { pick(f, i, 0); return; }
    }
}

static int view_key(struct files *f, const struct input_key *k)
{
    if (!k->down) return 0;
    int per = f->mode == V_ICONS ? grid_cols(f) : 1;
    int page = view_h(f) / (f->mode == V_ICONS ? GRID_H : ROW_H) * per;
    if (page < per) page = per;
    int c = f->cursor;
    switch (k->code) {
    case KEY_DOWN: move_cursor(f, c < 0 ? 0 : c + per, k->mods); return 1;
    case KEY_UP: if (k->mods & MOD_ALT) return 0; move_cursor(f, c < 0 ? 0 : c - per, k->mods); return 1;
    case KEY_RIGHT: if (f->mode != V_ICONS || (k->mods & MOD_ALT)) return 0; move_cursor(f, c + 1, k->mods); return 1;
    case KEY_LEFT: if (f->mode != V_ICONS || (k->mods & MOD_ALT)) return 0; move_cursor(f, c - 1, k->mods); return 1;
    case KEY_HOME: if (k->mods & MOD_ALT) return 0; move_cursor(f, 0, k->mods); return 1;
    case KEY_END: move_cursor(f, f->nvis - 1, k->mods); return 1;
    case KEY_PAGEDOWN: move_cursor(f, (c < 0 ? 0 : c) + page, k->mods); return 1;
    case KEY_PAGEUP: move_cursor(f, (c < 0 ? 0 : c) - page, k->mods); return 1;
    case KEY_ENTER: case KEY_KPENTER: if (k->mods & MOD_ALT) return 0; open_sel(f, 0); return 1;
    case KEY_SPACE:
        if ((k->mods & MOD_CTRL) && c >= 0) { pick(f, c, MOD_CTRL); return 1; }
        break;
    case KEY_ESC:
        if (f->finding) { find_end(f, 1); return 1; }
        if (sel_count(f, 0)) { sel_none(f); ui_canvas_invalidate(f->view, 0, 0, -1, -1); status_update(f); return 1; }
        return 0;
    }
    if (k->ch > ' ' && k->ch < 127 && !(k->mods & (MOD_CTRL | MOD_ALT))) { type_to(f, k->ch); return 1; }
    if (k->ch == ' ' && f->typed[0] && wm_now() - f->typed_t <= TYPE_MS) { type_to(f, ' '); return 1; }
    return 0;
}

static int view_event(const struct ui_event *ev)
{
    struct files *f = ui_widget_user(ev->widget);
    if (!f) return 0;
    switch (ev->type) {
    case UI_EV_PAINT: paint_view(f, ev); thumbs_kick(f); return 1;
    case UI_EV_FOCUS: case UI_EV_BLUR: ui_canvas_invalidate(f->view, 0, 0, -1, -1); return 1;
    case UI_EV_MOUSE_MOVE: {
        int sx, sy;
        ui_canvas_scroll(f->view, &sx, &sy);
        int hh = -1, h = -1;
        if (f->mode == V_DETAILS && ev->mouse.y - sy < HDR_H) {
            int cx[4], cw[4];
            columns(f, cx, cw);
            for (int c = 0; c < 4; c++) if (cw[c] && ev->mouse.x >= cx[c] && ev->mouse.x < cx[c] + cw[c]) hh = c;
        } else h = item_at(f, ev->mouse.x, ev->mouse.y);
        if (h != f->hover || hh != f->hdr_hover) { f->hover = h; f->hdr_hover = hh; ui_canvas_invalidate(f->view, 0, 0, -1, -1); }
        return 1;
    }
    case UI_EV_MOUSE_LEAVE:
        if (f->hover >= 0 || f->hdr_hover >= 0) { f->hover = f->hdr_hover = -1; ui_canvas_invalidate(f->view, 0, 0, -1, -1); }
        return 1;
    case UI_EV_WHEEL: return 0;
    case UI_EV_MOUSE_DOWN: {
        int sx, sy;
        ui_canvas_scroll(f->view, &sx, &sy);
        if (f->editing) edit_end(f);
        if (f->mode == V_DETAILS && ev->mouse.y - sy < HDR_H) {   /* a heading: sorted by it, again the other way */
            if (ev->mouse.button != INPUT_BTN_LEFT) return 1;
            int cx[4], cw[4];
            columns(f, cx, cw);
            for (int c = 0; c < 4; c++)
                if (cw[c] && ev->mouse.x >= cx[c] && ev->mouse.x < cx[c] + cw[c]) set_sort(f, c, f->sort == c ? !f->desc : c == S_DATE || c == S_SIZE);
            return 1;
        }
        int i = item_at(f, ev->mouse.x, ev->mouse.y);
        uint16_t mods = ev->mouse.mods;
        if (ev->mouse.button == INPUT_BTN_MIDDLE) {             /* a folder in another window */
            if (i >= 0 && f->ents[f->vis[i]].dir) {
                char p[VFS_PATH_MAX];
                ui_path_join(p, sizeof p, f->dir, f->ents[f->vis[i]].name);
                files_open(p);
            }
            return 1;
        }
        if (ev->mouse.button == INPUT_BTN_RIGHT) {
            if (i >= 0 && !f->meta[f->vis[i]].sel) pick(f, i, 0);
            else if (i >= 0) { f->cursor = i; ui_canvas_invalidate(f->view, 0, 0, -1, -1); }
            view_menu(f, ev->mouse.x, ev->mouse.y, i >= 0);
            return 1;
        }
        if (ev->mouse.button != INPUT_BTN_LEFT) return 1;
        if (i < 0) {                                            /* the empty part: nothing picked */
            if (!(mods & (MOD_CTRL | MOD_SHIFT))) { sel_none(f); f->anchor = -1; ui_canvas_invalidate(f->view, 0, 0, -1, -1); status_update(f); }
            return 1;
        }
        if (ev->mouse.clicks == 2 && !(mods & (MOD_CTRL | MOD_SHIFT))) { pick(f, i, 0); open_sel(f, 0); return 1; }
        pick(f, i, mods);
        return 1;
    }
    case UI_EV_KEY: return view_key(f, &ev->key);
    }
    return 0;
}

/* ------------------------------------------------------------------ the window */
#ifdef UI_BACKEND_WAYLAND
/* ring 3: session state: "files 1\ndir D\nsel NAME\n", then "view V sort S desc D hidden H\n" */
static void state_save(struct files *f, int fd)
{
    char b[VFS_PATH_MAX + VFS_NAME_MAX + 96];
    const char *sel = "";
    for (int i = 0; i < f->nvis && !sel[0]; i++) if (f->meta[f->vis[i]].sel) sel = f->ents[f->vis[i]].name;
    int n = ksnprintf(b, sizeof b, "files 1\ndir %s\nsel %s\nview %d sort %d desc %d hidden %d\n", f->dir, sel, f->mode, f->sort, f->desc, f->hidden);
    dv_write(fd, b, (size_t)n);
}
static void state_restore(struct files *f, int fd)
{
    char b[VFS_PATH_MAX + VFS_NAME_MAX + 96];
    long n = dv_read(fd, b, sizeof b - 1);
    if (n <= 0) return;
    b[n] = 0;
    char *d = strstr(b, "\ndir "), *s = strstr(b, "\nsel "), *v = strstr(b, "\nview ");
    if (strncmp(b, "files 1\n", 8) || !d || !s) return;
    if (v) {
        char *q = v + 6;
        int vm = (int)kstrtol(q, &q, 10);
        char *so = strstr(q, "sort "), *de = strstr(q, "desc "), *hi = strstr(q, "hidden ");
        f->mode = vm == V_ICONS ? V_ICONS : V_DETAILS;
        if (so) { int x = (int)kstrtol(so + 5, 0, 10); f->sort = x >= S_NAME && x <= S_DATE ? x : S_NAME; }
        if (de) f->desc = kstrtol(de + 5, 0, 10) != 0;
        if (hi) f->hidden = kstrtol(hi + 7, 0, 10) != 0;
        *v = 0;
    }
    d += 5;
    s += 5;
    *strchr(d, '\n') = 0;
    char *e = strchr(s, '\n');
    if (e) *e = 0;
    menu_marks(f);
    if (go(f, d, 1) == 0 && *s) select_name(f, s);
    ui_canvas_invalidate(f->views, 0, 0, -1, -1);
    ui_mk("files: restored \"%s\" sel \"%s\"", f->dir, s);
}
#endif

static void new_entry(struct files *f, const char *text, int dir)
{
    if (!text || !text[0] || strchr(text, '/')) return;
    char name[VFS_NAME_MAX + 1], p[VFS_PATH_MAX];
    strlcpy(name, text, sizeof name);
    ui_path_join(p, sizeof p, f->dir, name);
    struct vfs_stat st;
    int e = !vfs_lstat(p, &st) ? -EEXIST : dir ? vfs_mkdir(p, 0755) : vfs_write_all(p, "", 0);
    ui_mk("files: %s %d", dir ? "mkdir" : "new file", e);
    if (e) {
        char b[160];
        ksnprintf(b, sizeof b, e == -EEXIST ? "Something with that name is already here." : "That could not be made here: %s.", kstrerror(e));
        ui_message_box(f->win, "Files", b, UI_ICON_ERROR, 0, 0, 0);
    }
    load(f);
    select_name(f, name);
}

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
        case C_REFRESH: load(f); places_fill(f); return 1;
        case C_PATH: ui_widget_text(f->path, p, sizeof p); if (!go(f, p, 1)) edit_end(f); return 1;
        case C_LOCATION: edit_begin(f); return 1;
        case C_FIND: find_begin(f); return 1;
        case C_SEARCH:                                          /* Enter in Find: to the first one found */
            ui_widget_focus(f->view);
            if (f->nvis) pick(f, 0, 0);
            return 1;
        case C_LIST: case C_OPEN: if (!ev->widget && field_key(f, KEY_ENTER, 0)) return 1; open_sel(f, 0); return 1;
        case C_OPEN_NEW: open_sel(f, 1); return 1;
        case C_EXTRACT: extract_sel(f); return 1;
        case C_PLACES: return 1;
        case C_NEWDIR: ui_input_dialog(f->win, "New folder", "Name of the new folder:", "New folder", C_DLG_NEWDIR); return 1;
        case C_NEWFILE: ui_input_dialog(f->win, "New text file", "Name of the new file:", "New text file.txt", C_DLG_NEWFILE); return 1;
        case C_RENAME: {
            const struct ui_dent *e = selected(f, f->rename_from, sizeof f->rename_from);
            if (e) ui_input_dialog(f->win, "Rename", "New name:", e->name, C_DLG_RENAME);
            return 1;
        }
        case C_DELETE: if (!ev->widget && field_key(f, KEY_DELETE, 0)) return 1; delete_sel(f); return 1;
        case C_COPY: if (!field_key(f, KEY_C, 'c')) clip_set(f, 0); return 1;
        case C_CUT: if (!field_key(f, KEY_X, 'x')) clip_set(f, 1); return 1;
        case C_PASTE: if (!field_key(f, KEY_V, 'v')) paste(f); return 1;
        case C_SELALL:
            if (field_key(f, KEY_A, 'a')) return 1;
            for (int i = 0; i < f->nvis; i++) f->meta[f->vis[i]].sel = 1;
            ui_canvas_invalidate(f->view, 0, 0, -1, -1);
            status_update(f);
            return 1;
        case C_HIDDEN:
            f->hidden = !f->hidden;
            relist(f, 1);
            menu_marks(f);
#ifdef UI_BACKEND_WAYLAND
            ui_state_changed(f->win);
#endif
            return 1;
        case C_V_DETAILS: set_mode(f, V_DETAILS); return 1;
        case C_V_ICONS: set_mode(f, V_ICONS); return 1;
        case C_S_NAME: case C_S_SIZE: case C_S_TYPE: case C_S_DATE: {
            int s = ev->command.id - C_S_NAME;
            set_sort(f, s, s == f->sort ? f->desc : s == S_DATE || s == S_SIZE);
            return 1;
        }
        case C_S_DESC: set_sort(f, f->sort, !f->desc); return 1;
        case C_PROPS: props_open(f); return 1;
        case C_COPYPATH: copy_path(f); return 1;
        case C_PIN: {                                           /* the folder picked, else the one on show */
            const struct ui_dent *e = selected(f, p, sizeof p);
            pin(f, e && e->dir ? p : f->dir, 1);
            return 1;
        }
        case C_UNPIN: pin(f, f->dir, 0); return 1;
        case C_EMPTY_TRASH: {
            static const char *const bt[] = { "Empty the Trash", "Cancel" };
            ui_message_box(f->win, "Files", "Delete everything in the Trash for good? It can't be brought back.", UI_ICON_WARNING, bt, 2, C_DLG_EMPTY);
            return 1;
        }
        case C_DLG_EMPTY: if (ev->command.value == 0) empty_trash(f); return 1;
        case C_DLG_PURGE:
            if (ev->command.value == 0 && f->purge) delete_names(f, f->purge, f->npurge);
            names_free(f->purge, f->npurge);
            f->purge = 0;
            f->npurge = 0;
            return 1;
        case C_DLG_MULTI: if (ev->command.value >= 0 && ev->command.value <= 2) pq_start(f, ev->command.value); return 1;
        case C_DLG_SAME: paste_answer(f, ev->command.value == 0, ev->command.value == 1); return 1;
        case C_DLG_SAME_DIR: paste_answer(f, ev->command.value == 0, 0); return 1;
        case C_CLOSE: ui_window_close(f->win); return 1;
        case C_DLG_NEWDIR: if (ev->command.value == 0) new_entry(f, ev->command.text, 1); return 1;
        case C_DLG_NEWFILE: if (ev->command.value == 0) new_entry(f, ev->command.text, 0); return 1;
        case C_DLG_RENAME: {
            if (ev->command.value != 0 || !ev->command.text || !ev->command.text[0] || strchr(ev->command.text, '/')) return 1;
            char name[VFS_NAME_MAX + 1];
            strlcpy(name, ev->command.text, sizeof name);
            ui_path_join(p, sizeof p, f->dir, name);
            struct vfs_stat st;
            int e = strcmp(p, f->rename_from) && !vfs_lstat(p, &st) ? -EEXIST : vfs_rename(f->rename_from, p);
            ui_mk("files: rename %d", e);
            if (e) {
                char b[160];
                ksnprintf(b, sizeof b, e == -EEXIST ? "Something with that name is already here." : "Couldn't rename: %s", kstrerror(e));
                ui_message_box(f->win, "Files", b, UI_ICON_ERROR, 0, 0, 0);
            }
            load(f);
            select_name(f, name);
            return 1;
        }
        }
        return 0;
    case UI_EV_CHANGED:
        if (ev->widget == f->search) {                          /* Find: as it is typed */
            ui_widget_text(f->search, f->filter, sizeof f->filter);
            relist(f, 0);
            if (f->nvis) { f->cursor = 0; ui_canvas_invalidate(f->view, 0, 0, -1, -1); }
            return 1;
        }
        if (ev->widget == f->places) {
            int r = ev->command.value;
            if (r >= 0 && r < f->nplaces) {
                if (!strcmp(f->place_path[r], TRASH)) vfs_mkdir_p(TRASH, 0755);
                go(f, f->place_path[r], 1);
                ui_widget_focus(f->view);
            }
        }
        return 1;
    case UI_EV_TIMER:
        if (ev->timer.id == T_THUMB) thumbs_tick(f);
        return 1;
    case UI_EV_RESIZE:
        view_extent(f);
        crumbs_layout(f);
        return 0;
    case UI_EV_KEY:
        if (!ev->key.down) return 0;
        if (ev->key.code == KEY_ESC && (f->editing || f->finding)) {
            if (f->editing) edit_end(f);
            else find_end(f, 1);
            return 1;
        }
        if (ev->key.code == KEY_BACKSPACE) { ui_path_parent(p, sizeof p, f->dir); if (strcmp(p, f->dir)) go(f, p, 1); return 1; }
        return 0;
    case UI_EV_DESTROY:
        for (struct files **pp = &all_wins; *pp; pp = &(*pp)->next)
            if (*pp == f) { *pp = f->next; break; }
        if (pq.f == f) pq.n = pq.i;
        thumbs_free(f);
        names_free(f->purge, f->npurge);
        kmfree(f->ents);
        kmfree(f->meta);
        kmfree(f->vis);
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
    struct ui_window_desc d = { "Files", UI_POS_CASCADE, 0, 980, 600, 560, 340, UI_WIN_RESIZABLE, UI_ICON_FILES, 0, files_event, f };
    ui_window *w = ui_window_open(&d);
    if (!w) { kmfree(f); return -ENOMEM; }
    f->win = w;
    f->next = all_wins;
    all_wins = f;
    f->cursor = f->anchor = f->hover = f->hdr_hover = f->crumb_hover = f->views_hover = -1;
    int cw, ch;
    ui_window_size(w, &cw, &ch);
    f->back = ui_icon_button(w, 12, 10, 36, 36, UI_ICON_BACK, "Back", C_BACK);
    f->fwd = ui_icon_button(w, 50, 10, 36, 36, UI_ICON_FORWARD, "Forward", C_FWD);
    ui_icon_button(w, 88, 10, 36, 36, ICON_X_UP, "Up one folder", C_UP);
    int right = 4 * 40 + 76 + 8;                                /* find, the view switch, new folder, trash */
    f->crumbs = ui_canvas(w, 132, 10, cw - 132 - right, 36, 0, crumbs_event, f);
    ui_widget_set_anchor(f->crumbs, UI_ANCHOR_LEFT | UI_ANCHOR_RIGHT | UI_ANCHOR_TOP);
    f->path = ui_textfield(w, 132, 12, cw - 132 - right, 32, "/", C_PATH);
    ui_widget_set_anchor(f->path, UI_ANCHOR_LEFT | UI_ANCHOR_RIGHT | UI_ANCHOR_TOP);
    ui_widget_show(f->path, 0);
    f->search = ui_textfield(w, 132, 12, cw - 132 - right, 32, "", C_SEARCH);
    ui_widget_set_anchor(f->search, UI_ANCHOR_LEFT | UI_ANCHOR_RIGHT | UI_ANCHOR_TOP);
    ui_widget_show(f->search, 0);
    f->find_btn = ui_icon_button(w, cw - right + 8, 10, 36, 36, ICON_X_SEARCH, "Find in this folder (Ctrl+F)", C_FIND);
    ui_widget_set_anchor(f->find_btn, UI_ANCHOR_RIGHT | UI_ANCHOR_TOP);
    f->views = ui_canvas(w, cw - right + 52, 10, 76, 36, 0, views_event, f);
    ui_widget_set_anchor(f->views, UI_ANCHOR_RIGHT | UI_ANCHOR_TOP);
    ui_widget *nd = ui_icon_button(w, cw - 88, 10, 36, 36, ICON_X_NEWFOLDER, "New folder", C_NEWDIR);
    ui_widget_set_anchor(nd, UI_ANCHOR_RIGHT | UI_ANCHOR_TOP);
    ui_widget *del = ui_icon_button(w, cw - 48, 10, 36, 36, ICON_X_TRASH, "Move to trash", C_DELETE);
    ui_widget_set_anchor(del, UI_ANCHOR_RIGHT | UI_ANCHOR_TOP);
    f->places = ui_list(w, 12, 56, 200, ch - 56 - 40, C_PLACES);
    ui_widget_set_anchor(f->places, UI_ANCHOR_LEFT | UI_ANCHOR_TOP | UI_ANCHOR_BOTTOM);
    f->view = ui_canvas(w, 220, 56, cw - 232, ch - 56 - 40, UI_CANVAS_VSCROLL | UI_CANVAS_FOCUSABLE, view_event, f);
    ui_widget_set_anchor(f->view, UI_ANCHOR_LEFT | UI_ANCHOR_RIGHT | UI_ANCHOR_TOP | UI_ANCHOR_BOTTOM);
    f->can_extract = -1;
    f->status = ui_canvas(w, 16, ch - 32, cw - 32, 24, 0, status_event, f);
    ui_widget_set_anchor(f->status, UI_ANCHOR_LEFT | UI_ANCHOR_RIGHT | UI_ANCHOR_BOTTOM);
    ui_window_set_menubar(w, files_menus, 4);
    menu_marks(f);
    places_fill(f);
    if (go(f, path && *path ? path : HOME, 1)) go(f, "/", 1);
    ui_widget_focus(f->view);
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
    while (__atomic_load_n(&cj_go, __ATOMIC_ACQUIRE) || __atomic_load_n(&xj_go, __ATOMIC_ACQUIRE))
        dv_sleep_ms(50);                                /* the last window closed during a copy or an unpacking: it ends first */
    return r;
}
#endif
