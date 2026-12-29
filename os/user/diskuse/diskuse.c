/* diskuse.c -- Disk Usage (dv-diskuse): what takes the room on a drive, folder by folder, the largest first (as ncdu
 * does it in a terminal).
 *
 * A worker thread walks the chosen place: the whole drive, the home folder, a drive under /media or any folder.  It
 * stays on that drive: a folder where another drive is mounted is listed ("other drive") but not counted.  Every
 * file and folder becomes a node of a tree in memory (an arena that only the worker adds to; the tree lock guards
 * the links and the sizes).  A size is the room on the drive (st.blocks, the size for a file system that has no
 * blocks); a file with more names counts once.
 * The window shows one folder at a time, its folders and files by size, each with its share of the folder as a bar
 * and its items; it can be looked through while the walk goes on (a timer refreshes it every half second).
 *   Enter, Right, a double click: into a folder        Backspace, Left: up one folder        F5: walk it again
 *   Show in Files (also on the right click, with Copy path): the folder, or a file's folder, in Files
 *   Move to Trash (the button, Delete, the right click), after asking: into Files' Trash (/home/user/.trash) by a
 *     rename, so it can be brought back and its room comes free when the Trash is emptied.  Away for good instead,
 *     also after asking and on a thread of its own: what is in the Trash, the Trash itself ("Empty the Trash"), and
 *     what lies on another drive than the Trash (it has none; Files deletes it so too).  Refused: DeviOS's own
 *     folders, a folder at the top of the drive, a home or drive folder, a mount point, the swap file.  Not while
 *     a walk runs; the tree is then mended by hand (a moved item goes under the Trash when the Trash was walked).
 *   dv-diskuse [FOLDER] [--trash DIR]     walks FOLDER at the start (else the whole drive); --trash: another Trash (tests)
 * Markers: "diskuse: scan started", "diskuse: scan done N items, N errors in N ms[, stopped][, out of memory]",
 * "diskuse: trash 1 item E", "diskuse: delete started", "diskuse: delete done N items, error E"; the questions say "the
 * selected folder". */
#include "ui_priv.h"
#include "input.h"
#include "dvsys.h"

#define LABEL_DIM 0x40000          /* a label in the dim text colour (lib/ui/ui_widgets.c; appkit calls it UI_LABEL_DIM) */

enum { C_PLACE = 1, C_SCAN, C_UP, C_SORT, C_SHOW, C_DLG_DIR, C_M_OPEN, C_M_SHOW, C_M_COPY, C_ACT, C_M_ACT, C_DLG_ACT };
enum { T_TICK = 1, T_START };
enum { WIN_W = 960, WIN_H = 640, MIN_W = 720, MIN_H = 420, M = 16, ROW = 34, GAP = 10,
       LINE = 30,                       /* a row of the list */
       LIST_Y = M + ROW + GAP + ROW + GAP, BAR_H = 8, SORT_W = 170, SHOW_W = 150, PLACE_W = 320, SCAN_W = 110,
       ACT_W = 170 };
enum { A_NONE, A_TRASH, A_PURGE, A_EMPTY };     /* what the Move to Trash button does: nothing, the Trash, for good, empty the Trash */

enum { K_FILE, K_DIR, K_OTHER };        /* K_OTHER: a folder where another drive is mounted */
enum { S_SIZE, S_NAME, S_ITEMS };
enum { MAXDEPTH = 96, NPLACES = 16, CHUNK = 1 << 20 };

struct node {
    struct node *parent, *kids, *next;  /* kids: newest first; the window sorts its own copy */
    const char *name;                   /* the root's is its whole path */
    uint64_t size;                      /* bytes on the drive, with everything under it */
    uint64_t items;                     /* files and folders under it */
    uint32_t nkids;
    uint8_t kind, err;                  /* err: the folder could not be read */
};

/* ------------------------------------------------------------ the tree's memory (the worker's; freed when idle) */
struct chunk { struct chunk *next; size_t used, cap; };
static struct chunk *chunks;

static void *arena_alloc(size_t n)
{
    n = (n + 7) & ~(size_t)7;
    if (!chunks || chunks->used + n > chunks->cap) {
        size_t cap = n > CHUNK ? n : CHUNK;
        struct chunk *c = kmalloc(sizeof *c + cap);
        if (!c) return 0;
        c->next = chunks;
        c->used = 0;
        c->cap = cap;
        chunks = c;
    }
    void *p = (char *)(chunks + 1) + chunks->used;
    chunks->used += n;
    return p;
}

static void arena_free(void)
{
    while (chunks) {
        struct chunk *c = chunks;
        chunks = c->next;
        kmfree(c);
    }
}

static struct node *node_new(const char *name, size_t len, int kind)
{
    struct node *n = arena_alloc(sizeof *n + len + 1);
    if (!n) return 0;
    memset(n, 0, sizeof *n);
    char *s = (char *)(n + 1);
    memcpy(s, name, len);
    s[len] = 0;
    n->name = s;
    n->kind = (uint8_t)kind;
    return n;
}

/* files with more than one name: each (drive, inode) counts once */
static uint64_t *hl;
static size_t hl_cap, hl_n;

static int hl_seen(uint32_t dev, uint64_t ino)
{
    uint64_t k = ((uint64_t)dev << 44) ^ ino ^ 0x8000000000000000ull;
    if (hl_n * 2 >= hl_cap) {
        size_t nc = hl_cap ? hl_cap * 2 : 4096;
        uint64_t *nv = kzalloc(nc * sizeof *nv);
        if (!nv) return 0;                          /* counted twice rather than not at all */
        for (size_t i = 0; i < hl_cap; i++) {
            if (!hl[i]) continue;
            size_t j = (size_t)((hl[i] * 0x9E3779B97F4A7C15ull) >> 20) & (nc - 1);
            while (nv[j]) j = (j + 1) & (nc - 1);
            nv[j] = hl[i];
        }
        kmfree(hl);
        hl = nv;
        hl_cap = nc;
    }
    size_t j = (size_t)((k * 0x9E3779B97F4A7C15ull) >> 20) & (hl_cap - 1);
    while (hl[j]) {
        if (hl[j] == k) return 1;
        j = (j + 1) & (hl_cap - 1);
    }
    hl[j] = k;
    hl_n++;
    return 0;
}

static void hl_reset(void)
{
    kmfree(hl);
    hl = 0;
    hl_cap = hl_n = 0;
}

/* ------------------------------------------------------------ the walk (worker thread) */
static struct dv_mutex tl;              /* the tree's links and sizes, and scan's counters and now[] */
static struct {
    struct node *root;
    uint32_t dev;
    volatile int cancel;                /* the window's Stop */
    int oom;
    uint64_t items, bytes, errs;
    uint64_t t0, ms;
    uint64_t used;                      /* the drive's used bytes when the root is the drive's top, else 0 */
    char now[VFS_PATH_MAX];             /* the folder being read */
} scan;
static char wpath[VFS_PATH_MAX];        /* the worker's path */

static uint64_t room(const struct vfs_stat *st)
{
    if (st->blocks) return st->blocks * 512;
    return S_ISREG(st->mode) || S_ISDIR(st->mode) ? st->size : 0;
}

static void walk(struct node *dir, size_t plen, int depth)
{
    int err = 0;
    vfs_file *d = vfs_open(wpath, O_RDONLY | O_DIRECTORY, 0, &err);
    dv_mutex_lock(&tl);
    if (!d) { dir->err = 1; scan.errs++; }
    else strlcpy(scan.now, wpath, sizeof scan.now);
    dv_mutex_unlock(&tl);
    if (!d) return;
    struct vfs_dirent de;
    while (!__atomic_load_n(&scan.cancel, __ATOMIC_RELAXED) && vfs_readdir(d, &de) > 0) {
        if (!strcmp(de.name, ".") || !strcmp(de.name, "..")) continue;
        size_t nl = strlen(de.name), at = plen == 1 && wpath[0] == '/' ? 1 : plen + 1;
        if (at + nl >= sizeof wpath) { dv_mutex_lock(&tl); scan.errs++; dv_mutex_unlock(&tl); continue; }
        wpath[at - 1] = '/';
        memcpy(wpath + at, de.name, nl + 1);
        struct vfs_stat st;
        int kind = K_FILE;
        uint64_t sz = 0;
        if (vfs_lstat(wpath, &st)) err = 1;
        else {
            err = 0;
            kind = !S_ISDIR(st.mode) ? K_FILE : st.dev == scan.dev ? K_DIR : K_OTHER;
            sz = kind == K_OTHER ? 0 : room(&st);
            if (kind == K_FILE && st.nlink > 1 && hl_seen(st.dev, st.ino)) sz = 0;
        }
        struct node *n = node_new(de.name, nl, kind);
        if (!n) { scan.oom = 1; __atomic_store_n(&scan.cancel, 1, __ATOMIC_RELAXED); wpath[plen] = 0; break; }
        n->size = sz;
        n->err = (uint8_t)err;
        n->parent = dir;
        dv_mutex_lock(&tl);
        n->next = dir->kids;
        dir->kids = n;
        dir->nkids++;
        for (struct node *p = dir; p; p = p->parent) { p->size += sz; p->items++; }
        scan.items++;
        scan.bytes += sz;
        if (err) scan.errs++;
        dv_mutex_unlock(&tl);
        if (kind == K_DIR && !err && depth < MAXDEPTH) walk(n, at + nl, depth + 1);
        wpath[plen] = 0;
    }
    vfs_close(d);
}

static void scan_done(void *arg);

static void worker(void *arg)
{
    (void)arg;
    strlcpy(wpath, scan.root->name, sizeof wpath);
    walk(scan.root, strlen(wpath), 0);
    dv_mutex_lock(&tl);
    scan.ms = (dv_mono_ns() - scan.t0) / 1000000;
    scan.now[0] = 0;
    dv_mutex_unlock(&tl);
    ui_post(scan_done, 0);
}

/* ------------------------------------------------------------ the window (UI thread) */
static ui_window *win;
static ui_widget *place_dd, *scan_b, *drive_l, *up_b, *path_l, *sort_dd, *view, *bar, *status_l, *show_b, *act_b;
static int running, sort_by, place_sel, pending;    /* pending: start again when the walk has stopped */
static int busy, close_after;                       /* busy: a delete for good runs; close_after: the window closes at its end */
static char pending_path[VFS_PATH_MAX];
static char place_label[NPLACES][160], place_path[NPLACES][VFS_PATH_MAX];
static const char *place_items[NPLACES];
static int nplaces, other_idx;
static struct node *cur, *sel_node, **rows;
static int nrows, rows_cap, sel = -1, menu_row = -1;
static int sel_top = 1;                 /* the selection is the top row until somebody moves it (rows move during a walk) */
static char trash_dir[VFS_PATH_MAX] = "/home/user/.trash";   /* Files' Trash (user/files/tracker.c); --trash DIR for tests */
static char note[240];                  /* what the last Move to Trash or delete did: the status line until the next walk */
static uint32_t trash_dev;              /* the drive the Trash is on (~0: none) */
static unsigned scan_gen, act_gen;      /* a question's answer counts only for the walk it was asked in */
static struct node *act_node;
static int act_kind, act_shown = -1, act_on = -1;
static uint64_t del_count;              /* items the delete thread has removed */

static void nice_size(uint64_t n, char *out, size_t cap)
{
    static const char *const u[] = { "KB", "MB", "GB", "TB", "PB" };
    if (n < 1024) { ksnprintf(out, cap, "%u B", (unsigned)n); return; }
    int i = 0;
    uint64_t d = 1024;
    while (i < 4 && n / d >= 1024) { d *= 1024; i++; }
    uint64_t w = n / d, t = (n % d) * 10 / d;
    if (w < 100) ksnprintf(out, cap, "%llu.%llu %s", (unsigned long long)w, (unsigned long long)t, u[i]);
    else ksnprintf(out, cap, "%llu %s", (unsigned long long)w, u[i]);
}

static void commas(uint64_t v, char *out, size_t cap)
{
    char t[32];
    int n = ksnprintf(t, sizeof t, "%llu", (unsigned long long)v), o = 0;
    for (int i = 0; i < n && o + 2 < (int)cap; i++) {
        if (i && (n - i) % 3 == 0) out[o++] = ',';
        out[o++] = t[i];
    }
    out[o] = 0;
}

static void node_path(const struct node *n, char *out, size_t cap)
{
    const struct node *chain[MAXDEPTH + 2];
    int k = 0;
    for (; n && k < MAXDEPTH + 2; n = n->parent) chain[k++] = n;
    strlcpy(out, chain[k - 1]->name, cap);
    for (int i = k - 2; i >= 0; i--) {
        size_t l = strlen(out);
        if (!(l == 1 && out[0] == '/')) strlcat(out, "/", cap);
        strlcat(out, chain[i]->name, cap);
    }
}

/* statfs (Linux' struct: type, bsize, blocks, bfree, bavail ...): the drive's used and free bytes */
static int drive_room(const char *path, uint64_t *size, uint64_t *used, uint64_t *avail)
{
    uint64_t b[16];
    memset(b, 0, sizeof b);
    if (dv_syscall(137, (long)path, (long)b, 0, 0, 0, 0) < 0 || !b[1] || !b[2]) return -1;
    *size = b[1] * b[2];
    *used = b[1] * (b[2] - b[3]);
    *avail = b[1] * b[4];
    return 0;
}

static int cmp_rows(const void *a, const void *b)
{
    const struct node *x = *(struct node *const *)a, *y = *(struct node *const *)b;
    if (sort_by == S_SIZE && x->size != y->size) return x->size > y->size ? -1 : 1;
    if (sort_by == S_ITEMS && x->items != y->items) return x->items > y->items ? -1 : 1;
    int c = strcasecmp(x->name, y->name);
    return c ? c : strcmp(x->name, y->name);
}

static void ensure_visible(void)
{
    int sx, sy, vw, vh;
    if (sel < 0) return;
    ui_canvas_scroll(view, &sx, &sy);
    ui_canvas_size(view, &vw, &vh);
    if (sel * LINE < sy) ui_canvas_scroll_to(view, 0, sel * LINE);
    else if ((sel + 1) * LINE > sy + vh) ui_canvas_scroll_to(view, 0, (sel + 1) * LINE - vh);
}

/* p is dir or lies in it */
static int is_under(const char *p, const char *dir)
{
    size_t l = strlen(dir);
    if (l == 1 && dir[0] == '/') return p[0] == '/';
    return !strncmp(p, dir, l) && (!p[l] || p[l] == '/');
}

/* why n (at p) may not be moved to the Trash or deleted: a sentence, or 0 */
static const char *guard(const struct node *n, const char *p)
{
    static const char *const os[] = { "/bin", "/boot", "/compiler", "/dev", "/devios", "/etc", "/firmware", "/lib", "/lib64",
                                      "/proc", "/run", "/sbin", "/sys", "/usr", "/var", "/opt/nvidia" };
    char par[VFS_PATH_MAX];
    if (!n->parent) return "This is the folder that was scanned. Pick the folder above it to remove it.";
    if (n->kind == K_OTHER) return "Another drive is mounted on this folder.";
    for (unsigned i = 0; i < sizeof os / sizeof os[0]; i++)
        if (is_under(p, os[i])) return "This is part of DeviOS itself, so Disk Usage leaves it alone.";
    ui_path_parent(par, sizeof par, p);
    if (!strcmp(par, "/")) return "Disk Usage doesn't remove a folder or file at the top of the drive. Look inside it.";
    if (!strcmp(par, "/home") || !strcmp(par, "/media") || !strcmp(par, "/shared"))
        return "This is an account's home folder or a drive. Look inside it.";
    return 0;
}

/* what the button does for n; *why: the reason for A_NONE (0 when there is no row) */
static int action_for(const struct node *n, const char **why)
{
    char p[VFS_PATH_MAX];
    *why = 0;
    if (!n) return A_NONE;
    node_path(n, p, sizeof p);
    if (!strcmp(p, trash_dir)) return n->kind == K_DIR ? A_EMPTY : A_NONE;
    if ((*why = guard(n, p))) return A_NONE;
    if (is_under(p, trash_dir)) return A_PURGE;
    return scan.dev == trash_dev ? A_TRASH : A_PURGE;
}

static void update_action(void)
{
    static const char *const label[] = { "Move to Trash", "Move to Trash", "Delete for good", "Empty the Trash" };
    const char *why;
    int a = action_for(sel >= 0 && sel < nrows ? rows[sel] : 0, &why), on = a != A_NONE && !running && !busy;
    if (!act_b) return;
    if (a != act_shown) { act_shown = a; ui_widget_set_text(act_b, label[a]); }
    if (on != act_on) { act_on = on; ui_widget_enable(act_b, on); }
}

/* the rows of the folder shown, sorted; the selection stays on its node */
static void rebuild(void)
{
    nrows = 0;
    sel = -1;
    if (cur) {
        dv_mutex_lock(&tl);
        if ((int)cur->nkids > rows_cap) {
            int nc = (int)cur->nkids + 256;
            struct node **nv = kmalloc(sizeof *nv * (size_t)nc);
            if (nv) { kmfree(rows); rows = nv; rows_cap = nc; }
        }
        for (struct node *k = cur->kids; k && nrows < rows_cap; k = k->next) rows[nrows++] = k;
        if (nrows > 1) kqsort(rows, (size_t)nrows, sizeof *rows, cmp_rows);
        dv_mutex_unlock(&tl);
    }
    if (sel_top) sel_node = nrows ? rows[0] : 0;
    for (int i = 0; i < nrows && sel_node; i++) if (rows[i] == sel_node) sel = i;
    if (sel < 0 && nrows) { sel = 0; sel_node = rows[0]; }
    if (sel < 0) sel_node = 0;
    int vw, vh;
    ui_canvas_size(view, &vw, &vh);
    ui_canvas_set_extent(view, vw, nrows * LINE);
    ui_canvas_invalidate(view, 0, 0, -1, -1);
    update_action();
}

static void show_path(void)
{
    char p[VFS_PATH_MAX], t[VFS_PATH_MAX + 96], sz[24], it[32];
    if (!cur) { ui_widget_set_text(path_l, ""); ui_widget_enable(up_b, 0); return; }
    node_path(cur, p, sizeof p);
    dv_mutex_lock(&tl);
    nice_size(cur->size, sz, sizeof sz);
    commas(cur->items, it, sizeof it);
    dv_mutex_unlock(&tl);
    ksnprintf(t, sizeof t, "%s  \xe2\x80\x94  %s, %s item%s", p, sz, it, strcmp(it, "1") ? "s" : "");
    ui_widget_set_text(path_l, t);
    ui_widget_enable(up_b, cur->parent != 0);
    ui_widget_enable(show_b, 1);
}

static void show_status(void)
{
    char t[VFS_PATH_MAX + 200], sz[24], it[32], now[VFS_PATH_MAX];
    if (!scan.root) { ui_widget_set_text(status_l, "Pick a drive or a folder."); return; }
    if (busy) {
        commas(__atomic_load_n(&del_count, __ATOMIC_RELAXED), it, sizeof it);
        ksnprintf(t, sizeof t, "Deleting\xe2\x80\xa6 %s item%s so far", it, strcmp(it, "1") ? "s" : "");
        ui_widget_set_text(status_l, t);
        return;
    }
    if (note[0] && !running) { ui_widget_set_text(status_l, note); return; }
    dv_mutex_lock(&tl);
    uint64_t items = scan.items, bytes = scan.bytes, errs = scan.errs;
    uint64_t ms = running ? (dv_mono_ns() - scan.t0) / 1000000 : scan.ms;
    strlcpy(now, scan.now, sizeof now);
    dv_mutex_unlock(&tl);
    nice_size(bytes, sz, sizeof sz);
    commas(items, it, sizeof it);
    unsigned s = (unsigned)(ms / 1000);
    if (running) {
        ksnprintf(t, sizeof t, "Scanning\xe2\x80\xa6 %s items, %s so far (%u:%02u)%s%s", it, sz, s / 60, s % 60,
                  now[0] ? "  \xe2\x80\x94  " : "", now);
    } else {
        int n = ksnprintf(t, sizeof t, "%s items, %s, scanned in %u:%02u.", it, sz, s / 60, s % 60);
        if (errs) n += ksnprintf(t + n, sizeof t - (size_t)n, " %llu could not be read.", (unsigned long long)errs);
        if (scan.oom) ksnprintf(t + n, sizeof t - (size_t)n, " Out of memory: stopped there.");
        else if (scan.cancel) ksnprintf(t + n, sizeof t - (size_t)n, " Stopped before the end.");
    }
    ui_widget_set_text(status_l, t);
    if (running) {
        int pm = -1;
        if (scan.used) { uint64_t v = bytes * 1000 / scan.used; pm = v > 990 ? 990 : (int)v; }
        ui_progress_set(bar, pm);
    }
}

static void show_drive(const char *path)
{
    uint64_t size, used, avail;
    char a[24], b[24], c[24], t[160];
    if (drive_room(path, &size, &used, &avail)) { ui_widget_set_text(drive_l, ""); return; }
    nice_size(used, a, sizeof a);
    nice_size(size, b, sizeof b);
    nice_size(avail, c, sizeof c);
    ksnprintf(t, sizeof t, "This drive: %s used of %s, %s free", a, b, c);
    ui_widget_set_text(drive_l, t);
}

static void refresh(void)
{
    rebuild();
    show_path();
    show_status();
}

static void start_scan(const char *path)
{
    char p[VFS_PATH_MAX], parent[VFS_PATH_MAX];
    struct vfs_stat st, ps;
    if (running) {                                      /* this one first stops */
        strlcpy(pending_path, path, sizeof pending_path);
        pending = 1;
        __atomic_store_n(&scan.cancel, 1, __ATOMIC_RELAXED);
        return;
    }
    if (busy) {                                         /* the tree is the delete's until it ends */
        ui_widget_set_value(place_dd, place_sel);
        ui_message_box(win, "Disk Usage", "Something is being deleted. Scan again when that is done.", UI_ICON_INFO, 0, 0, 0);
        return;
    }
    if (vfs_realpath(path, p, sizeof p) || vfs_stat(p, &st) || !S_ISDIR(st.mode)) {
        char b[VFS_PATH_MAX + 64];
        ksnprintf(b, sizeof b, "The folder %s can't be opened.", path);
        ui_message_box(win, "Disk Usage", b, UI_ICON_WARNING, 0, 0, 0);
        return;
    }
    cur = sel_node = 0;
    nrows = 0;
    sel = -1;
    sel_top = 1;
    note[0] = 0;
    act_node = 0;
    scan_gen++;
    arena_free();
    hl_reset();
    memset(&scan, 0, sizeof scan);
    struct vfs_stat ts;
    char tp[VFS_PATH_MAX];
    ui_path_parent(tp, sizeof tp, trash_dir);
    trash_dev = !vfs_stat(trash_dir, &ts) || !vfs_stat(tp, &ts) ? ts.dev : 0xFFFFFFFFu;
    scan.root = node_new(p, strlen(p), K_DIR);
    if (!scan.root) { ui_widget_set_text(status_l, "Out of memory."); return; }
    scan.dev = st.dev;
    scan.root->size = room(&st);
    uint64_t size, used, avail;
    ui_path_parent(parent, sizeof parent, p);
    int top = !strcmp(p, "/") || vfs_stat(parent, &ps) || ps.dev != st.dev;   /* the drive's top: its used room is the whole */
    if (top && !drive_room(p, &size, &used, &avail)) scan.used = used;
    scan.t0 = dv_mono_ns();
    cur = scan.root;
    if (ui_task_spawn(worker, 0) < 0) {
        ui_widget_set_text(status_l, "The scan could not start.");
        return;
    }
    running = 1;
    ui_mk("diskuse: scan started");
    ui_widget_set_text(scan_b, "Stop");
    ui_progress_set(bar, scan.used ? 0 : -1);
    ui_widget_show(bar, 1);
    ui_timer_start(win, T_TICK, 500, 1);
    show_drive(p);
    ui_canvas_scroll_to(view, 0, 0);
    refresh();
}

static void scan_done(void *arg)
{
    (void)arg;
    running = 0;
    ui_mk("diskuse: scan done %llu items, %llu errors in %llu ms%s%s", (unsigned long long)scan.items,
          (unsigned long long)scan.errs, (unsigned long long)scan.ms, scan.cancel ? ", stopped" : "", scan.oom ? ", out of memory" : "");
    if (!win) return;
    ui_timer_stop(win, T_TICK);
    ui_widget_set_text(scan_b, "Scan again");
    ui_widget_show(bar, 0);
    refresh();
    if (pending) { pending = 0; start_scan(pending_path); }
}

static void enter(struct node *n)
{
    if (!n || n->kind != K_DIR) return;
    cur = n;
    sel_node = 0;
    sel_top = 1;
    ui_canvas_scroll_to(view, 0, 0);
    rebuild();
    show_path();
}

static void go_up(void)
{
    if (!cur || !cur->parent) return;
    sel_node = cur;
    sel_top = 0;
    cur = cur->parent;
    rebuild();
    show_path();
    ensure_visible();
}

static void select_row(int i)
{
    if (!nrows) return;
    if (i < 0) i = 0;
    if (i >= nrows) i = nrows - 1;
    sel = i;
    sel_node = rows[i];
    sel_top = 0;
    ensure_visible();
    ui_canvas_invalidate(view, 0, 0, -1, -1);
    update_action();
}

/* the folder of the selected row (a file's: the one it is in), or the one shown */
static void show_in_files(int row)
{
    char p[VFS_PATH_MAX];
    if (!cur) return;
    struct node *n = row >= 0 && row < nrows ? rows[row] : 0;
    node_path(n && n->kind != K_FILE ? n : cur, p, sizeof p);
    ui_open_path(p);
}

static void copy_path(int row)
{
    char p[VFS_PATH_MAX];
    if (!cur) return;
    node_path(row >= 0 && row < nrows ? rows[row] : cur, p, sizeof p);
    ui_clipboard_set(p, strlen(p));
}

/* ------------------------------------------------------------ Move to Trash and delete for good (no walk runs) */
/* the swap file DeviOS uses now (/proc/swaps' first column), or a folder that holds it: it must not move or go
 * (as Files' holds_swap, user/files/tracker.c) */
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

/* n leaves its folder: its size and items leave every folder above it */
static void tree_detach(struct node *n)
{
    struct node *p = n->parent;
    if (!p) return;
    dv_mutex_lock(&tl);
    for (struct node **pp = &p->kids; *pp; pp = &(*pp)->next)
        if (*pp == n) { *pp = n->next; p->nkids--; break; }
    for (struct node *a = p; a; a = a->parent) { a->size -= n->size; a->items -= n->items + 1; }
    n->parent = n->next = 0;
    dv_mutex_unlock(&tl);
}

static void tree_attach(struct node *n, struct node *p)
{
    dv_mutex_lock(&tl);
    n->parent = p;
    n->next = p->kids;
    p->kids = n;
    p->nkids++;
    for (struct node *a = p; a; a = a->parent) { a->size += n->size; a->items += n->items + 1; }
    dv_mutex_unlock(&tl);
}

/* the Trash's node in this walk, made when the Trash is new; 0 when the walk did not cover the Trash */
static struct node *trash_node(void)
{
    const char *r = scan.root->name, *rest;
    if (trash_dev != scan.dev || !is_under(trash_dir, r) || !strcmp(trash_dir, r)) return 0;
    rest = trash_dir + (strcmp(r, "/") ? strlen(r) + 1 : 1);
    struct node *at = scan.root;
    while (*rest) {
        const char *e = strchr(rest, '/');
        size_t l = e ? (size_t)(e - rest) : strlen(rest);
        struct node *k = at->kids;
        for (; k; k = k->next) if (strlen(k->name) == l && !strncmp(k->name, rest, l)) break;
        if (!k) {
            struct vfs_stat st;
            if (e || vfs_stat(trash_dir, &st)) return 0;                /* only the Trash itself may be new */
            k = node_new(rest, l, K_DIR);
            if (!k) return 0;
            k->size = room(&st);
            tree_attach(k, at);
        }
        if (k->kind != K_DIR) return 0;
        at = k;
        rest += l;
        if (*rest == '/') rest++;
    }
    return at;
}

/* the selection goes to the row after n (or before it) when n leaves the list */
static void select_past(const struct node *n)
{
    for (int i = 0; i < nrows; i++)
        if (rows[i] == n) { sel_node = i + 1 < nrows ? rows[i + 1] : i ? rows[i - 1] : 0; sel_top = 0; return; }
}

static void trash_move(struct node *n, const char *p)
{
    char t[VFS_PATH_MAX], nm[VFS_NAME_MAX + 8], sz[24], b[200];
    struct vfs_stat st;
    vfs_mkdir_p(trash_dir, 0755);
    strlcpy(nm, n->name, sizeof nm);
    ui_path_join(t, sizeof t, trash_dir, nm);
    for (int k = 2; !vfs_lstat(t, &st) && k < 100; k++) {      /* the name is taken in the Trash: name.2, name.3 ... */
        ksnprintf(nm, sizeof nm, "%s.%d", n->name, k);
        ui_path_join(t, sizeof t, trash_dir, nm);
    }
    int e = vfs_rename(p, t);
    ui_mk("diskuse: trash 1 item %d", e);
    if (e) {
        ksnprintf(b, sizeof b, "It could not be moved to the Trash: %s.", kstrerror(e));
        ui_message_box(win, "Disk Usage", b, UI_ICON_ERROR, 0, 0, 0);
        return;
    }
    nice_size(n->size, sz, sizeof sz);
    select_past(n);
    tree_detach(n);
    struct node *tn = trash_node();
    if (tn) {                                                   /* still on the drive, under the Trash's row */
        char *s = arena_alloc(strlen(nm) + 1);
        if (s) { strlcpy(s, nm, strlen(nm) + 1); n->name = s; }
        tree_attach(n, tn);
    }
    ksnprintf(note, sizeof note, "Moved to the Trash (%s); emptying the Trash frees it.", sz);
    refresh();
}

/* the delete thread: what del.path is, for good; del.keep keeps that folder itself (Empty the Trash) */
static struct { struct node *node; int keep, err; uint32_t dev; char path[VFS_PATH_MAX]; } del;
static char dpath[VFS_PATH_MAX];

static void rm_tree(size_t plen, int depth, int keep)
{
    struct vfs_stat st;
    int e = vfs_lstat(dpath, &st);
    if (!e && S_ISDIR(st.mode)) {
        if (st.dev != del.dev) e = -EBUSY;                     /* another drive mounted inside: not touched */
        else if (depth > MAXDEPTH) e = -ELOOP;
        else {
            struct ui_dent *v;
            int n = ui_dir_read(dpath, &v);
            if (n < 0) e = n;
            for (int i = 0; i < n; i++) {
                size_t nl = strlen(v[i].name);
                if (plen + 1 + nl >= sizeof dpath) { if (!del.err) del.err = -ENAMETOOLONG; continue; }
                dpath[plen] = '/';
                memcpy(dpath + plen + 1, v[i].name, nl + 1);
                rm_tree(plen + 1 + nl, depth + 1, 0);
                dpath[plen] = 0;
            }
            if (n > 0) kmfree(v);
            if (!e && !keep) e = vfs_rmdir(dpath);
        }
    } else if (!e) e = vfs_unlink(dpath);
    if (e && !del.err) del.err = e;
    if (!e && !keep) __atomic_add_fetch(&del_count, 1, __ATOMIC_RELAXED);
}

static void del_done(void *arg);

static void deleter(void *arg)
{
    (void)arg;
    strlcpy(dpath, del.path, sizeof dpath);
    rm_tree(strlen(dpath), 0, del.keep);
    ui_post(del_done, 0);
}

static void start_delete(struct node *n, const char *p, int keep)
{
    struct vfs_stat st;
    if (vfs_lstat(p, &st)) { ui_message_box(win, "Disk Usage", "It is not there any more. Scan again.", UI_ICON_INFO, 0, 0, 0); return; }
    memset(&del, 0, sizeof del);
    del.node = n;
    del.keep = keep;
    del.dev = st.dev;
    strlcpy(del.path, p, sizeof del.path);
    __atomic_store_n(&del_count, 0, __ATOMIC_RELAXED);
    if (ui_task_spawn(deleter, 0) < 0) { ui_message_box(win, "Disk Usage", "The delete could not start.", UI_ICON_ERROR, 0, 0, 0); return; }
    busy = 1;
    ui_mk("diskuse: delete started");
    ui_widget_enable(scan_b, 0);
    ui_progress_set(bar, -1);
    ui_widget_show(bar, 1);
    ui_timer_start(win, T_TICK, 500, 1);
    update_action();
    show_status();
}

static void del_done(void *arg)
{
    (void)arg;
    char sz[24], it[32];
    struct node *n = del.node;
    uint64_t count = __atomic_load_n(&del_count, __ATOMIC_RELAXED);
    busy = 0;
    ui_mk("diskuse: delete done %llu items, error %d", (unsigned long long)count, del.err);
    if (!win) return;
    ui_timer_stop(win, T_TICK);
    ui_widget_show(bar, 0);
    ui_widget_enable(scan_b, 1);
    commas(count, it, sizeof it);
    if (!del.err) {
        if (del.keep) {
            uint64_t was = n->size;
            while (n->kids) tree_detach(n->kids);
            nice_size(was - n->size, sz, sizeof sz);
        } else {
            nice_size(n->size, sz, sizeof sz);
            select_past(n);
            tree_detach(n);
        }
        ksnprintf(note, sizeof note, "Deleted for good: %s freed (%s item%s).", sz, it, strcmp(it, "1") ? "s" : "");
    } else ksnprintf(note, sizeof note, "%s item%s deleted, but not all of it: %s. Scan again for the true sizes.", it,
                     strcmp(it, "1") ? "s were" : " was", kstrerror(del.err));
    refresh();
    show_drive(scan.root->name);
    if (close_after) ui_window_close(win);
}

/* asks first; the answer comes as C_DLG_ACT */
static void ask_action(int row)
{
    static const char *const bt_trash[] = { "Move to Trash", "Cancel" }, *const bt_purge[] = { "Delete for good", "Cancel" },
                             *const bt_empty[] = { "Empty the Trash", "Cancel" };
    const char *why;
    char p[VFS_PATH_MAX], sz[24], it[32], what[96], b[400];
    if (row < 0 || row >= nrows) return;
    if (running || busy) {
        ui_message_box(win, "Disk Usage", running ? "Wait for the scan to end, or stop it, before removing anything."
                       : "Something is being deleted. Wait for the end.", UI_ICON_INFO, 0, 0, 0);
        return;
    }
    struct node *n = rows[row];
    int a = action_for(n, &why);
    if (a == A_NONE) { if (why) ui_message_box(win, "Disk Usage", why, UI_ICON_INFO, 0, 0, 0); return; }
    node_path(n, p, sizeof p);
    if (holds_swap(p)) {
        ui_message_box(win, "Disk Usage", "DeviOS uses this file as extra memory (swap) right now, so it can't be removed.",
                       UI_ICON_INFO, 0, 0, 0);
        return;
    }
    nice_size(n->size, sz, sizeof sz);
    commas(n->items, it, sizeof it);
    if (n->kind == K_DIR) ksnprintf(what, sizeof what, "the selected folder (%s, %s item%s)", sz, it, strcmp(it, "1") ? "s" : "");
    else ksnprintf(what, sizeof what, "the selected file (%s)", sz);
    if (a == A_TRASH)
        ksnprintf(b, sizeof b, "Move %s to the Trash? It can be brought back from there in Files. Its room on the drive "
                  "comes free when the Trash is emptied.", what);
    else if (a == A_EMPTY)
        ksnprintf(b, sizeof b, "Delete everything in the Trash for good (%s, %s item%s)? It can't be brought back.", sz, it,
                  strcmp(it, "1") ? "s" : "");
    else if (is_under(p, trash_dir))
        ksnprintf(b, sizeof b, "Delete %s from the Trash for good? It can't be brought back.", what);
    else
        ksnprintf(b, sizeof b, "This drive has no Trash. Delete %s for good? It can't be brought back.", what);
    act_node = n;
    act_kind = a;
    act_gen = scan_gen;
    ui_message_box(win, "Disk Usage", b, a == A_TRASH ? UI_ICON_QUESTION : UI_ICON_WARNING,
                   a == A_TRASH ? bt_trash : a == A_EMPTY ? bt_empty : bt_purge, 2, C_DLG_ACT);
}

static void do_action(void)
{
    char p[VFS_PATH_MAX];
    struct node *n = act_node;
    act_node = 0;
    if (!n || act_gen != scan_gen || running || busy) return;
    node_path(n, p, sizeof p);
    if (act_kind == A_TRASH) trash_move(n, p);
    else start_delete(n, p, act_kind == A_EMPTY);
}

static void row_text(struct ui_gc *g, const struct font *f, int x, int y, int w, const char *s, ui_color c, uint32_t fl)
{
    struct ui_rect r;
    if (w <= 0) return;
    r.x = x; r.y = y; r.w = w; r.h = LINE;
    ui_text_box(g, f, r, s, c, fl | UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
}

static void paint_view(const struct ui_event *ev)
{
    ui_gc *g = ev->paint.gc;
    int vw, vh, sx, sy;
    ui_canvas_size(view, &vw, &vh);
    ui_canvas_scroll(view, &sx, &sy);
    const struct font *body = ui_font(UI_FONT_BODY), *small = ui_font(UI_FONT_SMALL);
    ui_color text = ui_color_of(UI_C_TEXT), dim = ui_color_of(UI_C_TEXT_DIM), acc = ui_color_of(UI_C_ACCENT);
    ui_fill(g, ev->paint.x, ev->paint.y, ev->paint.w, ev->paint.h, ui_color_of(UI_C_SURFACE));
    if (!nrows) {
        struct ui_rect r;
        r.x = 0; r.y = sy; r.w = vw; r.h = vh;
        const char *s = !cur ? "Pick a drive or a folder above, and it shows what takes the room there."
                      : running ? "Reading\xe2\x80\xa6" : cur->err ? "This folder could not be read." : "This folder is empty.";
        ui_text_box(g, body, r, s, dim, UI_ALIGN_CENTER | UI_VALIGN_MIDDLE | UI_TEXT_WRAP);
        return;
    }
    /* columns: size | share | bar | icon name | items */
    int size_x = 10, size_w = 84, pct_x = 100, pct_w = 54, bar_x = 166, bar_w = vw < 820 ? 90 : 140;
    int icon_x = bar_x + bar_w + 14, name_x = icon_x + 24, items_w = 130, items_x = vw - items_w - 12;
    int first = ev->paint.y / LINE, last = (ev->paint.y + ev->paint.h) / LINE + 1;
    if (first < 0) first = 0;
    if (last > nrows) last = nrows;
    dv_mutex_lock(&tl);
    uint64_t whole = cur->size;
    for (int i = first; i < last; i++) {
        struct node *n = rows[i];
        int y = i * LINE;
        char sz[24], pc[16], it[48];
        if (i == sel) ui_fill(g, 0, y, vw, LINE, ui_color_of(UI_C_SELECTION));
        unsigned pm = whole ? (unsigned)(n->size * 1000 / whole) : 0;
        if (n->kind == K_OTHER) { strlcpy(sz, "", sizeof sz); strlcpy(pc, "", sizeof pc); }
        else {
            nice_size(n->size, sz, sizeof sz);
            ksnprintf(pc, sizeof pc, "%u.%u%%", pm / 10, pm % 10);
        }
        row_text(g, body, size_x, y, size_w, sz, text, UI_ALIGN_RIGHT);
        row_text(g, small, pct_x, y, pct_w, pc, dim, UI_ALIGN_RIGHT);
        if (n->kind != K_OTHER) {
            int by = y + (LINE - 12) / 2, fw = (int)((uint64_t)pm * (unsigned)bar_w / 1000);
            ui_fill_round(g, bar_x, by, bar_w, 12, 4, ui_color_of(UI_C_RAISED));
            if (fw < 3 && n->size) fw = 3;
            if (fw > 0) ui_fill_round(g, bar_x, by, fw, 12, 4, acc);
        }
        int icon = n->kind == K_DIR ? UI_ICON_FOLDER : n->kind == K_OTHER ? UI_ICON_DISK : ui_icon_for(n->name, 0);
        ui_icon(g, icon, 16, icon_x, y + (LINE - 16) / 2);
        row_text(g, body, name_x, y, items_x - name_x - 10, n->name, text, 0);
        it[0] = 0;
        if (n->kind == K_OTHER) strlcpy(it, "other drive", sizeof it);
        else if (n->err) strlcpy(it, n->kind == K_DIR ? "can't read" : "can't look", sizeof it);
        else if (n->kind == K_DIR) {
            char c[32];
            commas(n->items, c, sizeof c);
            ksnprintf(it, sizeof it, "%s item%s", c, n->items == 1 ? "" : "s");
        }
        row_text(g, small, items_x, y, items_w, it, dim, UI_ALIGN_RIGHT);
    }
    dv_mutex_unlock(&tl);
}

static struct ui_menu_item row_menu[] = {
    { "Open", C_M_OPEN, 0, KEY_ENTER, 0, 0, 0 },
    { "Show in Files", C_M_SHOW, 0, 0, 0, 0, 0 },
    { "Copy path", C_M_COPY, 0, 0, 0, 0, 0 },
    { 0, 0, 0, 0, 0, 0, 0 },
    { "Move to Trash", C_M_ACT, 0, KEY_DELETE, 0, 0, 0 },      /* its words and state: the button's (update_action) */
};

static int view_key(const struct input_key *k)
{
    int sx, sy, vw, vh;
    if (!k->down) return 0;
    ui_canvas_size(view, &vw, &vh);
    ui_canvas_scroll(view, &sx, &sy);
    int page = vh / LINE > 1 ? vh / LINE - 1 : 1;
    switch (k->code) {
    case KEY_UP: select_row(sel - 1); return 1;
    case KEY_DOWN: select_row(sel + 1); return 1;
    case KEY_PAGEUP: select_row(sel - page); return 1;
    case KEY_PAGEDOWN: select_row(sel + page); return 1;
    case KEY_HOME: select_row(0); return 1;
    case KEY_END: select_row(nrows - 1); return 1;
    case KEY_ENTER: case KEY_RIGHT: if (sel >= 0) enter(rows[sel]); return 1;
    case KEY_BACKSPACE: case KEY_LEFT: go_up(); return 1;
    case KEY_DELETE: ask_action(sel); return 1;
    }
    return 0;
}

static int view_event(const struct ui_event *ev)
{
    switch (ev->type) {
    case UI_EV_PAINT: paint_view(ev); return 1;
    case UI_EV_MOUSE_DOWN: {
        int i = ev->mouse.y / LINE;
        if (i < 0 || i >= nrows) return 1;
        select_row(i);
        if (ev->mouse.button == INPUT_BTN_RIGHT) {
            int sx, sy;
            struct ui_rect r = ui_widget_rect(view);
            ui_canvas_scroll(view, &sx, &sy);
            static const char *const words[] = { "Move to Trash", "Move to Trash", "Delete for good", "Empty the Trash" };
            menu_row = i;
            row_menu[4].label = words[act_shown >= 0 ? act_shown : 0];
            row_menu[4].flags = act_on == 1 ? 0 : UI_MI_DISABLED;
            ui_popup_menu(win, r.x + ev->mouse.x - sx, r.y + ev->mouse.y - sy, row_menu, 5);
        } else if (ev->mouse.button == INPUT_BTN_LEFT && ev->mouse.clicks == 2) enter(rows[i]);
        return 1;
    }
    case UI_EV_KEY: return view_key(&ev->key);
    case UI_EV_WHEEL: return 0;
    }
    return 0;
}

static void pick_place(int i)
{
    if (i < 0 || i >= nplaces) return;
    if (i == other_idx) {
        ui_file_dialog(win, UI_FD_DIR | UI_FD_PRIVATE, "Folder to scan", place_path[1], 0, C_DLG_DIR);
        return;
    }
    place_sel = i;
    start_scan(place_path[i]);
}

static int on_event(const struct ui_event *ev)
{
    switch (ev->type) {
    case UI_EV_COMMAND:
        switch (ev->command.id) {
        case C_SCAN:
            if (busy) return 1;
            if (running) { pending = 0; __atomic_store_n(&scan.cancel, 1, __ATOMIC_RELAXED); }
            else if (scan.root) start_scan(scan.root->name);
            else pick_place(ui_widget_value(place_dd));
            return 1;
        case C_UP: go_up(); return 1;
        case C_SHOW: show_in_files(sel); return 1;
        case C_M_OPEN:
            if (menu_row >= 0 && menu_row < nrows) {
                if (rows[menu_row]->kind == K_DIR) enter(rows[menu_row]);
                else { char p[VFS_PATH_MAX]; node_path(rows[menu_row], p, sizeof p); ui_open_path(p); }
            }
            return 1;
        case C_M_SHOW: show_in_files(menu_row); return 1;
        case C_M_COPY: copy_path(menu_row); return 1;
        case C_ACT: ask_action(sel); return 1;
        case C_M_ACT: ask_action(menu_row); return 1;
        case C_DLG_ACT: if (ev->command.value == 0) do_action(); else act_node = 0; return 1;
        case C_DLG_DIR:
            if (ev->command.value == 0 && ev->command.text && ev->command.text[0]) {
                place_sel = other_idx;
                start_scan(ev->command.text);
            } else ui_widget_set_value(place_dd, place_sel);
            return 1;
        }
        return 0;
    case UI_EV_CHANGED:
        if (ev->command.id == C_PLACE) { pick_place(ev->command.value); return 1; }
        if (ev->command.id == C_SORT) { sort_by = ev->command.value; rebuild(); ensure_visible(); return 1; }
        return 0;
    case UI_EV_TIMER:
        if (ev->timer.id == T_TICK && running) refresh();
        if (ev->timer.id == T_TICK && busy) show_status();
        if (ev->timer.id == T_START) start_scan(pending_path);
        return 1;
    case UI_EV_KEY:
        if (!ev->key.down) return 0;
        if (ev->key.code == KEY_F5) { if (!running && !busy && scan.root) start_scan(scan.root->name); return 1; }
        return view_key(&ev->key);                  /* what the focused button or list did not take moves in the list */
    case UI_EV_RESIZE:
        rebuild();
        ensure_visible();
        return 0;
    case UI_EV_THEME:
        ui_canvas_invalidate(view, 0, 0, -1, -1);
        return 0;
    case UI_EV_CLOSE:
        if (busy) {                                     /* a half-done delete is worse than a short wait */
            close_after = 1;
            ui_widget_set_text(status_l, "The window closes when the delete is done.");
            return 1;
        }
        __atomic_store_n(&scan.cancel, 1, __ATOMIC_RELAXED);
        return 0;
    case UI_EV_DESTROY:
        win = 0;
        return 0;
    }
    return 0;
}

static void add_place(const char *label, const char *path)
{
    if (nplaces >= NPLACES) return;
    strlcpy(place_label[nplaces], label, sizeof place_label[0]);
    strlcpy(place_path[nplaces], path, sizeof place_path[0]);
    place_items[nplaces] = place_label[nplaces];
    nplaces++;
}

/* the whole drive, home, the drives under /media (with how full each is), another folder */
static void find_places(void)
{
    const char *home = dv_getenv("HOME");
    char l[160], at[VFS_PATH_MAX], a[24];
    uint64_t size, used, avail;
    if (!drive_room("/", &size, &used, &avail)) {
        nice_size(avail, a, sizeof a);
        ksnprintf(l, sizeof l, "Whole drive (/) \xe2\x80\x94 %s free", a);
    } else strlcpy(l, "Whole drive (/)", sizeof l);
    add_place(l, "/");
    add_place("Home folder", home && home[0] == '/' ? home : "/home/user");
    struct ui_dent *v;
    int n = ui_dir_read("/media", &v);
    for (int i = 0; i < n && nplaces < NPLACES - 1; i++) {
        struct vfs_stat st, ms;
        if (!v[i].dir || v[i].name[0] == '.') continue;
        ui_path_join(at, sizeof at, "/media", v[i].name);
        if (vfs_stat(at, &st) || vfs_stat("/media", &ms) || st.dev == ms.dev) continue;   /* nothing mounted there */
        if (!drive_room(at, &size, &used, &avail)) {
            nice_size(avail, a, sizeof a);
            ksnprintf(l, sizeof l, "Drive %s \xe2\x80\x94 %s free", at, a);
        } else ksnprintf(l, sizeof l, "Drive %s", at);
        add_place(l, at);
    }
    if (n > 0) kmfree(v);
    other_idx = nplaces;
    add_place("Another folder\xe2\x80\xa6", "");
}

static void make_window(void)
{
    struct ui_window_desc d = { "Disk Usage", UI_POS_CENTER, 0, WIN_W, WIN_H, MIN_W, MIN_H, UI_WIN_RESIZABLE,
                                UI_ICON_DISK, 0, on_event, 0 };
    static const char *const sorts[] = { "Largest first", "By name", "Most items first" };
    ui_window *w = ui_window_open(&d);
    if (!w) return;
    win = w;
    int y2 = M + ROW + GAP, by = WIN_H - M - ROW, bar_y = by - GAP - BAR_H;
    place_dd = ui_dropdown(w, M, M, PLACE_W, ROW, place_items, nplaces, place_sel, C_PLACE);
    scan_b = ui_button(w, M + PLACE_W + GAP, M, SCAN_W, ROW, "Scan", C_SCAN);
    int dx = M + PLACE_W + GAP + SCAN_W + 2 * GAP;
    drive_l = ui_label(w, dx, M, WIN_W - M - dx, ROW, "", UI_ALIGN_RIGHT | UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS | LABEL_DIM);
    ui_widget_set_anchor(drive_l, UI_ANCHOR_LEFT | UI_ANCHOR_RIGHT | UI_ANCHOR_TOP);
    up_b = ui_button(w, M, y2, 80, ROW, "Up", C_UP);
    path_l = ui_label(w, M + 80 + GAP, y2, WIN_W - 2 * M - 80 - GAP - SORT_W - GAP, ROW, "",
                      UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS);
    ui_widget_set_anchor(path_l, UI_ANCHOR_LEFT | UI_ANCHOR_RIGHT | UI_ANCHOR_TOP);
    sort_dd = ui_dropdown(w, WIN_W - M - SORT_W, y2, SORT_W, ROW, sorts, 3, sort_by, C_SORT);
    ui_widget_set_anchor(sort_dd, UI_ANCHOR_RIGHT | UI_ANCHOR_TOP);
    view = ui_canvas(w, M, LIST_Y, WIN_W - 2 * M, bar_y - GAP - LIST_Y, UI_CANVAS_VSCROLL | UI_CANVAS_FOCUSABLE, view_event, 0);
    ui_widget_set_anchor(view, UI_ANCHOR_LEFT | UI_ANCHOR_RIGHT | UI_ANCHOR_TOP | UI_ANCHOR_BOTTOM);
    bar = ui_progress(w, M, bar_y, WIN_W - 2 * M, BAR_H);
    ui_widget_set_anchor(bar, UI_ANCHOR_LEFT | UI_ANCHOR_RIGHT | UI_ANCHOR_BOTTOM);
    ui_widget_show(bar, 0);
    status_l = ui_label(w, M, by, WIN_W - 2 * M - SHOW_W - GAP - ACT_W - GAP, ROW, "", UI_VALIGN_MIDDLE | UI_TEXT_ELLIPSIS | LABEL_DIM);
    ui_widget_set_anchor(status_l, UI_ANCHOR_LEFT | UI_ANCHOR_RIGHT | UI_ANCHOR_BOTTOM);
    act_b = ui_button(w, WIN_W - M - SHOW_W - GAP - ACT_W, by, ACT_W, ROW, "Move to Trash", C_ACT);
    ui_widget_set_anchor(act_b, UI_ANCHOR_RIGHT | UI_ANCHOR_BOTTOM);
    act_shown = A_TRASH;
    show_b = ui_button(w, WIN_W - M - SHOW_W, by, SHOW_W, ROW, "Show in Files", C_SHOW);
    ui_widget_set_anchor(show_b, UI_ANCHOR_RIGHT | UI_ANCHOR_BOTTOM);
    ui_widget_enable(up_b, 0);
    ui_widget_enable(show_b, 0);
    ui_widget_enable(act_b, 0);
    act_on = 0;
    show_status();
    ui_widget_focus(view);
}

int main(int argc, char **argv)
{
    if (ui_init(argc, argv, "diskuse")) return 1;
    find_places();
    strlcpy(pending_path, "/", sizeof pending_path);
    for (int a = 1; a < argc; a++) {
        if (!strcmp(argv[a], "--trash") && a + 1 < argc && argv[a + 1][0] == '/') {   /* another Trash: for tests */
            strlcpy(trash_dir, argv[++a], sizeof trash_dir);
        } else if (argv[a][0] == '/') {
            strlcpy(pending_path, argv[a], sizeof pending_path);
            place_sel = other_idx;
            for (int i = 0; i < nplaces; i++) if (!strcmp(place_path[i], argv[a])) place_sel = i;
        }
    }
    make_window();
    if (!win) return 1;
    ui_timer_start(win, T_START, 50, 0);               /* the window is on the screen first */
    return ui_run();
}
