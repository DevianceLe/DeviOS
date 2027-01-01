/* kp_folders.c -- folders the owner opened as DeviBuilder's projects (kp_int.h): a new task in a clean session of its own, under the project
 * it belongs to.
 *
 * A project used to be only an app in /home/user/Projects (appkit) or DeviOS's own source.  Now any folder of the owner's can be one, like
 * ~/Documents/myproject.  Only the owner opens one: in our own folder window (W_FOLDER KD_PICK), or on our card when the model
 * asks for a folder the owner named in the talk (KD_PATH; a card in Full mode too, never "Always").  From then on the window may read, write and
 * search the files below it (W_READ, W_WRITE, W_DELETE, W_SEARCH) and the actions run in it, each name checked here as proj_file() checks an app's:
 * no way out of the folder (no "..", no link that leads elsewhere), no hidden folders, nothing private (secret_path, secret_text), text only.
 *
 * The list is the account's: HOME/.local/share/devios/devibuilder/.folders (a dot file: kp_talks.c never carries it into the window's talks folder,
 * which the window can write), else KP_DIR/folders.  A line "ID<TAB>LAST-USED<TAB>PATH"; the newest first in K_PROJECTS.  Forgetting a folder takes
 * it out of the list; its files are never touched.  The log names no folder. */
#include "kp_int.h"

#define F_MAX 64
static struct fold { char id[40], path[400]; long long used; } F[F_MAX];
static int nf, loaded;
static char store[300], home_[200];

static void where(void)
{
    const char *h = dv_getenv("HOME");
    home_[0] = 0;
    if (!kp_chat && h && h[0] == '/' && h[1] && strlen(h) < sizeof home_ && !strstr(h, "/..")) {
        strlcpy(home_, h, sizeof home_);
        ksnprintf(store, sizeof store, "%s/.local/share/devios/devibuilder/.folders", h);
    } else strlcpy(store, KP_DIR "/folders", sizeof store);
}

static void load(void)
{
    char *d = 0;
    size_t n = 0;
    if (loaded) return;
    loaded = 1;
    where();
    nf = 0;
    if (vfs_read_all(store, (void **)&d, &n, 64 * 1024) || !d) return;
    for (char *l = d, *e; l && l < d + n && nf < F_MAX; l = e ? e + 1 : 0) {
        if ((e = memchr(l, '\n', (size_t)(d + n - l)))) *e = 0;
        char *t1 = strchr(l, '\t'), *t2 = t1 ? strchr(t1 + 1, '\t') : 0;
        if (!t2) continue;
        *t1 = *t2 = 0;
        if (!id_ok(l) || t2[1] != '/' || strlen(t2 + 1) >= sizeof F[0].path) continue;
        strlcpy(F[nf].id, l, sizeof F[0].id);
        F[nf].used = kstrtol(t1 + 1, 0, 10);
        strlcpy(F[nf].path, t2 + 1, sizeof F[0].path);
        nf++;
    }
    kmfree(d);
}

static int save(void)
{
    struct sb o = { 0 };
    char dir[300];
    for (int i = 0; i < nf; i++) sb_fmt(&o, "%s\t%lld\t%s\n", F[i].id, F[i].used, F[i].path);
    strlcpy(dir, store, sizeof dir);
    char *z = strrchr(dir, '/');
    if (z) { *z = 0; vfs_mkdir_p(dir, 0700); }
    int e = o.bad ? -ENOMEM : vfs_write_all(store, o.p ? o.p : "", (size_t)o.n);
    sb_free(&o);
    if (e) klog(KLOG_WARN, TAG ": the list of opened folders could not be written (%d)", e);
    return e;
}

void folders_reload(void) { loaded = 0; load(); }               /* for the tests: another HOME */

static int find(const char *id) { load(); for (int i = 0; i < nf; i++) if (!strcmp(F[i].id, id)) return i; return -1; }
const char *folder_path(const char *id) { int i = id && *id ? find(id) : -1; return i < 0 ? 0 : F[i].path; }

static int newer(const void *a, const void *b)
{
    long long x = ((const struct fold *)a)->used, y = ((const struct fold *)b)->used;
    return x < y ? 1 : x > y ? -1 : 0;
}
int folder_count(void) { load(); kqsort(F, (size_t)nf, sizeof F[0], newer); return nf; }
const char *folder_id_at(int i) { return i >= 0 && i < nf ? F[i].id : ""; }
const char *folder_name_at(int i)                            /* the folder's own name, as Files shows it */
{
    const char *b = i >= 0 && i < nf ? strrchr(F[i].path, '/') : 0;
    return b && b[1] ? b + 1 : "folder";
}
void folder_shown_at(int i, char *o, int cap)                /* its path with ~ for the home */
{
    size_t h = strlen(home_);
    if (i < 0 || i >= nf) { o[0] = 0; return; }
    if (h && !strncmp(F[i].path, home_, h) && F[i].path[h] == '/') ksnprintf(o, (size_t)cap, "~%s", F[i].path + h);
    else strlcpy(o, F[i].path, (size_t)cap);
}

void folder_used(const char *id)
{
    int i = find(id);
    long long now = (long long)clock_time();
    if (i < 0 || now - F[i].used < 60) return;              /* W_OPEN comes often: once a minute is enough for the order */
    F[i].used = now;
    save();
}

/* ------------------------------------------------------------ which folder may be one */
static int below(const char *p, const char *dir) { size_t n = strlen(dir); return !strncmp(p, dir, n) && (!p[n] || p[n] == '/'); }
static int parts(const char *p) { int n = 0; for (; *p; p++) n += *p == '/' && p[1] && p[1] != '/'; return n; }

/* 0 and its real path; else why not (a sentence).  An app's folder or DeviOS's in /home/user/Projects: *app gets that project's id instead */
int folder_check(const char *path, char *real, int cap, char *app, const char **why)
{
    struct vfs_stat st;
    char sub[1100];
    app[0] = 0;
    load();                                                  /* where the home is */
    *why = "That is no folder on this computer.";
    if (!path || path[0] != '/' || path_real(path, real, cap) || vfs_stat(real, &st) || !S_ISDIR(st.mode)) return -ENOENT;
    if (strlen(real) >= sizeof F[0].path - 100) { *why = "That folder's path is too long for a project."; return -ENAMETOOLONG; }
    for (const char *p = real; *p; p++) if (*p == '/' && p[1] == '.') { *why = "Hidden folders (their names begin with a dot) are not opened as projects: they hold settings and keys."; return -EACCES; }
    if (below(real, PROJECTS)) {
        const char *rest = real + strlen(PROJECTS);
        char id[64];
        int k = 0;
        if (*rest == '/') rest++;
        while (rest[k] && rest[k] != '/' && k < 63) { id[k] = rest[k]; k++; }
        id[k] = 0;
        if (!k) { *why = "That is the folder of all the apps. Open one folder in it, or pick the app at the left."; return -EINVAL; }
        if (id_ok(id)) {                                     /* an app of the kit's, or DeviOS's source: a project already */
            if (rest[k]) { *why = "That folder is inside a project already: pick the project at the left."; return -EINVAL; }
            strlcpy(app, id, 40);
            return 0;
        }
    }
    int ok = below(real, "/home") ? parts(real) >= 3 : (below(real, "/media") || below(real, "/mnt")) ? parts(real) >= 2 : below(real, "/srv") ? parts(real) >= 1 : 0;
    if (!ok) { *why = "Only a folder of your own files can be a project: one in your home (like ~/Documents/myproject), or on a drive under /media or /mnt."; return -EACCES; }
    ksnprintf(sub, sizeof sub, "%s/etc", real);
    int sys = !vfs_stat(sub, &st) && S_ISDIR(st.mode);
    ksnprintf(sub, sizeof sub, "%s/usr", real);
    if (sys && !vfs_stat(sub, &st) && S_ISDIR(st.mode)) { *why = "That is the whole of a system (it has etc and usr): open the folder of the project in it."; return -EACCES; }
    if (home_[0] ? !strcmp(real, home_) : 0) { *why = "Your whole home is too much for one project: open the folder of the project in it."; return -EINVAL; }
    if (secret_path(real)) { *why = "That folder is private (keys, passwords, a browser's profile): it stays shut."; return -EACCES; }
    return 0;
}

static int id_for(const char *real, char id[40])             /* "dir-" and the folder's name, as an app's id is made; another one has it: -2, -3 ... */
{
    const char *b = strrchr(real, '/');
    char base[40], t[40];
    int n = 0;
    for (const char *s = b ? b + 1 : real; *s && n < 20; s++) {
        char c = *s >= 'A' && *s <= 'Z' ? (char)(*s + 32) : *s;
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) base[n++] = c;
        else if (n && base[n - 1] != '-') base[n++] = '-';
    }
    while (n && base[n - 1] == '-') n--;
    base[n] = 0;
    if (!n) strlcpy(base, "folder", sizeof base);
    for (int k = 1; k < 100; k++) {
        if (k == 1) ksnprintf(t, sizeof t, "dir-%s", base);
        else ksnprintf(t, sizeof t, "dir-%.17s-%d", base, k);
        if (id_ok(t) && find(t) < 0 && !proj_name(t)) { strlcpy(id, t, 40); return 0; }
    }
    return -EEXIST;
}

int folder_add(const char *real, char id[40])                /* the owner opened it: its id (the one it had, when it is there already) */
{
    load();
    for (int i = 0; i < nf; i++) if (!strcmp(F[i].path, real)) { strlcpy(id, F[i].id, 40); folder_used(id); return 0; }
    if (nf == F_MAX) {                                       /* the one used longest ago makes room; its files stay, it can be opened again */
        folder_count();
        nf--;
    }
    if (id_for(real, id)) return -EEXIST;
    strlcpy(F[nf].id, id, sizeof F[0].id);
    strlcpy(F[nf].path, real, sizeof F[0].path);
    F[nf].used = (long long)clock_time();
    nf++;
    int e = save();
    klog(KLOG_INFO, TAG ": a folder was opened as a project (%d in the list)", nf);
    return e;
}

int folder_forget(const char *id)
{
    int i = find(id);
    if (i < 0) return -ENOENT;
    F[i] = F[--nf];
    klog(KLOG_INFO, TAG ": a folder left the list of projects; its files stay (%d left)", nf);
    return save();
}

/* ------------------------------------------------------------ a file of the folder */
/* A name below the folder ("src/main.c").  write: no hidden part at all, and the folders on the way are made.  0 and the path, else why */
int folder_file(const char *id, const char *name, char *path, int cap, const char **why, int write)
{
    const char *base = folder_path(id);
    char real[1024], dir[1024];
    size_t n = strlen(name);
    *why = "That folder is not open as a project any more.";
    if (!base) return -ENOENT;
    *why = "A file of the project is named from its folder on, like src/main.c: no / at the start, no .. and no hidden folders.";
    if (!n || n > 300 || name[0] == '/' || strchr(name, '\\') || !plain_text(name, (int)n, 0)) return -EINVAL;
    for (const char *p = name; *p; ) {
        const char *e = strchr(p, '/');
        size_t l = e ? (size_t)(e - p) : strlen(p);
        if (!l || (l == 1 && p[0] == '.') || (l == 2 && p[0] == '.' && p[1] == '.')) return -EINVAL;
        if (p[0] == '.' && (write || e)) return -EINVAL;     /* a hidden file is read at most, never written; a hidden folder never */
        if (!e) break;
        p = e + 1;
    }
    if (ksnprintf(path, (size_t)cap, "%s/%s", base, name) >= cap) { *why = "That name is too long."; return -ENAMETOOLONG; }
    *why = "That file is private (a key, a password, a browser's profile): it stays shut.";
    if (secret_below(base, name)) return -EACCES;
    strlcpy(dir, path, sizeof dir);
    *strrchr(dir, '/') = 0;
    if (write) {                                             /* the folders on the way: each is checked before the next is made */
        char at[1024];
        size_t bl = strlen(base);
        strlcpy(at, dir, sizeof at);
        for (size_t i = bl + 1; i <= strlen(dir); i++) {
            if (dir[i] != '/' && dir[i]) continue;
            at[i] = 0;
            struct vfs_stat st;
            if (vfs_lstat(at, &st)) { if (vfs_mkdir(at, 0755)) { *why = "Its folder could not be made."; return -EIO; } }
            else if (!S_ISDIR(st.mode)) { *why = "A part of that name is no folder."; return -ENOTDIR; }
            at[i] = dir[i];
        }
    }
    *why = "That name leads out of the project's folder.";
    if (path_real(dir, real, sizeof real) || !below(real, base)) return -EACCES;
    struct vfs_stat st;
    *why = "That name is a folder or a link, not a file.";
    if (!vfs_lstat(path, &st) && !S_ISREG(st.mode)) return -EINVAL;
    *why = 0;
    return 0;
}

/* W_OPEN: the files at the top of the folder, "file NAME SIZE", and its folders as "folder NAME" (an older window skips those) */
static int by_name(const void *a, const void *b) { return strcmp(a, b); }
void folder_files(const char *id, struct sb *o)
{
    static char v[200][64];
    const char *base = folder_path(id);
    char f[700];
    int err = 0, n = 0;
    struct vfs_dirent de;
    vfs_file *d = base ? vfs_open(base, O_RDONLY, 0, &err) : 0;
    while (d && n < (int)KARRAY_SIZE(v) && vfs_readdir(d, &de) > 0) if (de.name[0] != '.' && strlen(de.name) < 64) strlcpy(v[n++], de.name, 64);
    if (d) vfs_close(d);
    kqsort(v, (size_t)n, 64, by_name);
    int files = 0;
    for (int i = 0; i < n; i++) {
        struct vfs_stat st;
        ksnprintf(f, sizeof f, "%s/%s", base, v[i]);
        if (strchr(v[i], ' ') || !plain_text(v[i], (int)strlen(v[i]), 0) || vfs_lstat(f, &st) || secret_below(base, v[i])) continue;
        if (S_ISREG(st.mode) && files++ < 64) sb_fmt(o, "file %s %llu\n", v[i], (unsigned long long)st.size);
        else if (S_ISDIR(st.mode)) sb_fmt(o, "folder %s\n", v[i]);
    }
}

/* ------------------------------------------------------------ W_SEARCH in a folder: a walk in a copy of the keeper (req_fork), lines on stdout */
static struct { char base[400], below[300], word[200], low[200]; int op, most, hits, files; } W;
static void out(const char *t, int n) { while (n > 0) { long w = dv_write(1, t, (size_t)n); if (w <= 0) return; t += w; n -= (int)w; } }
static int skipped(const char *name)
{
    static const char *const no[] = { "node_modules", "__pycache__", "venv", ".git", 0 };
    if (name[0] == '.') return 1;
    for (int i = 0; no[i]; i++) if (!strcmp(name, no[i])) return 1;
    return 0;
}
static int has_low(const char *s, int n, const char *w)      /* the word in it, big or small letters alike */
{
    int l = (int)strlen(w);
    for (int i = 0; i + l <= n; i++) {
        int k = 0;
        while (k < l && (s[i + k] >= 'A' && s[i + k] <= 'Z' ? s[i + k] + 32 : s[i + k]) == w[k]) k++;
        if (k == l) return 1;
    }
    return 0;
}
static int has(const char *s, int n, const char *w)          /* the word in it, exactly */
{
    int l = (int)strlen(w);
    for (int i = 0; i + l <= n; i++) if (s[i] == w[0] && !memcmp(s + i, w, (size_t)l)) return 1;
    return 0;
}
static void one(const char *path, const char *rel)
{
    char *d = 0, line[400];
    size_t n = 0;
    if (W.op == KG_NAME) {
        if (has_low(rel, (int)strlen(rel), W.low)) { int k = ksnprintf(line, sizeof line, "%s\n", rel); out(line, k); W.hits++; }
        return;
    }
    if (vfs_read_all(path, (void **)&d, &n, 2u << 20) || !d) { kmfree(d); return; }
    if (memchr(d, 0, KMIN(n, (size_t)8192)) || secret_text(d, (int)n)) { kmfree(d); return; }       /* no text, or a key in it */
    int ln = 1;
    for (char *l = d, *e; l < d + n && W.hits < W.most; l = e + 1, ln++) {
        e = memchr(l, '\n', (size_t)(d + n - l));
        if (!e) e = d + n;
        if (W.op == KG_TEXT ? has(l, (int)(e - l), W.word) : has_low(l, (int)(e - l), W.low)) {
            int k = ksnprintf(line, sizeof line, "%s:%d: %.*s\n", rel, ln, KMIN((int)(e - l), 200), l);
            out(line, KMIN(k, (int)sizeof line - 1));
            W.hits++;
        }
    }
    kmfree(d);
}
static void walk(const char *dir, const char *rel, int depth)
{
    static char names[64][256];
    int err = 0;
    struct vfs_dirent de;
    if (depth > 16 || W.hits >= W.most || W.files > 40000) return;
    vfs_file *d = vfs_open(dir, O_RDONLY, 0, &err);
    if (!d) return;
    int n = 0, more = 1;
    while (more) {                                           /* a few names at a time: the folder stays open while the ones below are walked */
        n = 0;
        while (n < 64 && (more = vfs_readdir(d, &de) > 0)) if (!skipped(de.name) && strlen(de.name) < 256) strlcpy(names[n++], de.name, 256);
        char (*mine)[256] = kmalloc((size_t)n * 256 + 1);
        if (!mine) break;
        memcpy(mine, names, (size_t)n * 256);
        for (int i = 0; i < n && W.hits < W.most; i++) {
            char p[1200], r[1000];
            struct vfs_stat st;
            ksnprintf(p, sizeof p, "%s/%s", dir, mine[i]);
            ksnprintf(r, sizeof r, "%s%s%s", rel, *rel ? "/" : "", mine[i]);
            if (vfs_lstat(p, &st) || secret_below(W.base, r)) continue;      /* links are not followed: nothing outside comes in */
            if (S_ISDIR(st.mode)) walk(p, r, depth + 1);
            else if (S_ISREG(st.mode) && st.size <= (2u << 20)) { W.files++; one(p, r); }
        }
        kmfree(mine);
    }
    vfs_close(d);
}
int folder_search_fn(void *arg)                              /* the copy: walks, writes the lines, ends */
{
    char at[800];
    (void)arg;
    ksnprintf(at, sizeof at, "%s%s%s", W.base, W.below[0] ? "/" : "", W.below);
    walk(at, W.below, 0);
    if (W.hits >= W.most) { char t[80]; int k = ksnprintf(t, sizeof t, "(%d shown; there may be more)\n", W.most); out(t, k); }
    return 0;
}
/* 0: the walk may start (folder_search_fn in a copy); else why not */
int folder_search_set(const char *id, int op, const char *word, const char *sub, int most, const char **why)
{
    const char *base = folder_path(id);
    char path[1024];
    *why = "That folder is not open as a project any more.";
    if (!base) return -ENOENT;
    *why = "Give a word to look for.";
    if (!word[0] || strlen(word) >= sizeof W.word) return -EINVAL;
    if (sub[0]) {
        const char *w2;
        char probe[400];
        ksnprintf(probe, sizeof probe, "%s/x", sub);
        if (folder_file(id, probe, path, sizeof path, &w2, 0)) { *why = "That folder is not in the project."; return -EINVAL; }
    }
    memset(&W, 0, sizeof W);
    strlcpy(W.base, base, sizeof W.base);
    strlcpy(W.below, sub, sizeof W.below);
    while (W.below[0] && W.below[strlen(W.below) - 1] == '/') W.below[strlen(W.below) - 1] = 0;
    strlcpy(W.word, word, sizeof W.word);
    for (int i = 0; word[i] && i < (int)sizeof W.low - 1; i++) W.low[i] = word[i] >= 'A' && word[i] <= 'Z' ? (char)(word[i] + 32) : word[i];
    W.op = op == KG_NAME ? KG_NAME : op == KG_TEXT ? KG_TEXT : KG_DEFINED;          /* a definition and its uses: the word anywhere, big or small */
    W.most = KCLAMP(most, 1, 200);
    *why = 0;
    return 0;
}
