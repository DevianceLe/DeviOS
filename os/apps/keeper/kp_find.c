/* kp_find.c -- two lookups that take their time (kp_int.h), so each is a process of its own and the window goes on:
 *   find_program   by a word, in DeviOS's own packages (`pkg list`) and Alpine's catalog as it is on this computer
 *                  (`apk search`); nothing is fetched for it
 *   largest_files  what takes the most space: this program itself, started with --largest, walks the disk and only
 *                  reads sizes.  Private things (secret_path) are counted, never named */
#include "kp_int.h"

static struct job fj;
static struct sb own, alp;                                   /* the lines found in each */
static char word[48];
static int nalp, have_alp, step;                             /* step: 1 pkg, 2 apk, 3 the sizes */
static void (*done)(struct sb *res, int vain);

static char low(char c) { return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; }
static int holds(const char *s, const char *w)               /* every word of w is in s, any case */
{
    while (*w) {
        while (*w == ' ') w++;
        int n = 0, hit = !*w;
        while (w[n] && w[n] != ' ') n++;
        for (const char *p = s; *p && !hit; p++) { int i = 0; while (i < n && low(p[i]) == w[i]) i++; hit = i == n; }
        if (!hit) return 0;
        w += n;
    }
    return 1;
}

/* ------------------------------------------------------------ a program */
static void own_line(struct job *j, char *l)                         /* NAME FROM KIND STATE SIZE SUMMARY, in columns */
{
    char f[6][32];
    const char *p = l;
    (void)j;
    int i = 0;
    for (; i < 5; i++) {
        int n = 0;
        while (*p == ' ') p++;
        while (*p && *p != ' ') { if (n < 31) f[i][n++] = *p; p++; }
        f[i][n] = 0;
        if (i == 1 && !strcmp(f[1], "Build")) { while (*p == ' ') p++; while (*p && *p != ' ') p++; }      /* "Build 12" is one column */
        if (i == 4 && p[0] == ' ' && p[1] && p[1] != ' ') { p++; while (*p && *p != ' ') p++; }      /* "12 MB" is one too: two spaces end it */
    }
    while (*p == ' ') p++;
    if (!*f[4] || !strcmp(f[0], "NAME") || !holds(l, word) || own.n > 6000) return;
    sb_fmt(&own, "%s: %.160s (%s)\n", f[0], p, f[3]);
}

static void alp_line(struct job *j, char *l)                         /* NAME VERSION DESCRIPTION; those with the word in the name first */
{
    char name[64];
    int n = 0;
    const char *p = l;
    (void)j;
    while (*p && *p != ' ' && n < 63) name[n++] = *p++;
    name[n] = 0;
    if (*p != ' ' || !holds(l, word) || (k_isdigit((uint8_t)*name) && strstr(l, " packages"))) return;
    while (*p == ' ') p++;
    while (*p && *p != ' ') p++;                             /* the version */
    while (*p == ' ') p++;
    n = (int)strlen(name);
    if (n > 4 && (!strcmp(name + n - 4, "-doc") || !strcmp(name + n - 4, "-dev") || !strcmp(name + n - 4, "-dbg"))) return;
    if (n > 5 && !strcmp(name + n - 5, "-lang")) return;
    nalp++;
    struct sb t = { 0 };
    sb_fmt(&t, "%s: %.140s\n", name, p);
    if (holds(name, word)) {                                 /* to the front */
        sb_put(&t, alp.p ? alp.p : "", alp.n);
        sb_free(&alp);
        alp = t;
    } else { sb_put(&alp, t.p, t.n); sb_free(&t); }
}

static int cut(struct sb *s, int lines)                      /* keeps so many lines; 1: there were more */
{
    int i = 0;
    for (; i < s->n && lines; i++) lines -= s->p[i] == '\n';
    if (i >= s->n) return 0;
    s->n = i;
    s->p[i] = 0;
    return 1;
}

static void answer(struct sb *o, int vain)
{
    step = 0;
    if (done) done(o, vain);
    sb_free(o);
}

static void prog_end(struct job *j, int rc)
{
    struct sb res = { 0 }, *o = &res;
    (void)j; (void)rc;
    if (step == 1 && have_alp) {                             /* now the catalog */
        char w[48], *av[8] = { (char *)"/usr/bin/apk", (char *)"search" };
        int n = 2;
        strlcpy(w, word, sizeof w);
        for (char *p = w; p && *p && n < 7; ) { while (*p == ' ') p++; if (!*p) break; av[n++] = p; p = strchr(p, ' '); if (p) *p++ = 0; }
        av[n] = 0;
        step = 2;
        fj.line = alp_line;
        if (!job_start(&fj, av)) return;
    }
    int vain = !own.n && !alp.n;
    cut(&own, 20);
    int more = cut(&alp, 30);
    if (own.n) sb_fmt(o, "DeviOS's own packages (install_program with this name):\n%s", own.p);
    else sb_put(o, "None of DeviOS's own packages fits.\n", -1);
    if (alp.n) sb_fmt(o, "Alpine's catalog (install_program with this name and \"from\":\"alpine\"):\n%s%s", alp.p, more ? "(and more: a longer word finds fewer)\n" : "");
    else if (have_alp) sb_put(o, "Nothing in Alpine's catalog fits. Try another or a shorter word.\n", -1);
    else sb_put(o, "Alpine's catalog of more programs is not on this computer yet. The owner gets it by opening Software once, with the internet on.\n", -1);
    answer(o, vain);
}

static int catalog(void)                                     /* 1: Alpine's catalog is here, so that apk fetches nothing */
{
    struct vfs_dirent de;
    int err = 0, on = 0;
    vfs_file *d = vfs_open("/var/lib/dvpkg/alpine", 0200000, 0, &err);
    while (d && !on && vfs_readdir(d, &de) > 0) on = strlen(de.name) > 7 && !strcmp(de.name + strlen(de.name) - 7, ".tar.gz");
    if (d) vfs_close(d);
    return on;
}

/* ------------------------------------------------------------ the sizes */
static void size_line(struct job *j, char *l) { (void)j; if (own.n < 12000) sb_fmt(&own, "%s\n", l); }
static void size_end(struct job *j, int rc)
{
    struct sb o = { 0 };
    (void)j;
    int vain = !own.n;
    if (own.n) sb_put(&o, own.p, own.n);
    else sb_fmt(&o, "The sizes could not be read (%d).", rc);
    answer(&o, vain);
}

/* w: the word, or the folder ("" the whole disk).  0: done() comes once, unless find_stop() was first */
int find_start(struct sb *why, int largest, const char *w, void (*fn)(struct sb *res, int vain))
{
    if (fj.pid) { sb_put(why, "It is still looking for something else: try again in a moment.", -1); return -EBUSY; }
    sb_free(&own);
    sb_free(&alp);
    nalp = 0;
    fj.limit_ms = 60000;
    if (!largest) {
        int n = 0, l = (int)strlen(w), good = l > 0 && l < (int)sizeof word;
        for (int i = 0; good && i < l; i++) {
            char c = low(w[i]);
            if (!k_isalnum((uint8_t)c) && !strchr(" ._+-", c)) good = 0;
            else if (!(c == '-' && (!n || word[n - 1] == ' '))) word[n++] = c;       /* never an option of the program's */
        }
        while (n && word[n - 1] == ' ') n--;
        word[good ? n : 0] = 0;
        if (!word[0]) { sb_put(why, "\"word\" is one word, like doom: letters and digits.", -1); return -EINVAL; }
        char *av[] = { (char *)"/usr/bin/pkg", (char *)"list", 0 };
        have_alp = catalog();
        fj.line = own_line;
        fj.end = prog_end;
        if (job_start(&fj, av)) { sb_put(why, "It did not work.", -1); return -EIO; }
    } else {
        const char *dir = *w ? w : "/";
        char real[1024];
        struct vfs_stat st;
        char *av[] = { (char *)"/usr/bin/dv-builder", (char *)"--largest", real, 0 };
        fj.line = size_line;
        fj.end = size_end;
        if (*dir == '/' && secret_path(dir)) { sb_put(why, "This folder may hold passwords, keys or private data, so DeviBuilder does not look into it.", -1); return -EACCES; }
        if (*dir != '/' || path_real(dir, real, sizeof real) || secret_path(real) || vfs_stat(real, &st) || !S_ISDIR(st.mode)) {
            sb_put(why, "\"path\" is the full path of a folder; left out: the whole disk.", -1);
            return -EINVAL;
        }
        if (job_start(&fj, av)) { sb_put(why, "It did not work.", -1); return -EIO; }
    }
    step = largest ? 3 : 1;
    done = fn;
    return 0;
}

int find_on(void) { return step != 0; }
void find_stop(void) { step = 0; done = 0; job_stop(&fj); }
void find_tick(void) { job_tick(&fj); }

/* ------------------------------------------------------------ dv-builder --largest DIR */
#define TOPF 25
#define TOPD 600
#define DEEP 32
struct item { uint64_t n; int up; char *path; };             /* up: a folder's own folder in dir[], -1 none */
static struct item file[TOPF], dir[TOPD];
static int nf, nd, hidden, short_;
static uint64_t t_end, hidden_n;
static long files;

static char *dup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *d = kmalloc(n);
    if (d) memcpy(d, s, n);
    return d;
}

static uint64_t walk(char *p, int l, int deep, int up)
{
    struct vfs_dirent de;
    struct vfs_stat st;
    uint64_t sum = 0;
    int err = 0, me = -1;
    if (deep > DEEP || clock_ms() > t_end) { short_ = 1; return 0; }
    vfs_file *d = vfs_open(l ? p : "/", 0200000, 0, &err);
    if (!d) return 0;
    if (deep && deep < 5 && nd < TOPD && (dir[nd].path = dup(p))) { me = nd++; dir[me].up = up; }
    while (vfs_readdir(d, &de) > 0) {
        int n = (int)strlen(de.name);
        if (!strcmp(de.name, ".") || !strcmp(de.name, "..") || l + n + 2 > 1400) continue;
        p[l] = '/';
        memcpy(p + l + 1, de.name, (size_t)n + 1);
        if (vfs_lstat(p, &st)) continue;
        int is_dir = S_ISDIR(st.mode);
        if (is_dir && !l && (!strcmp(de.name, "proc") || !strcmp(de.name, "sys") || !strcmp(de.name, "dev") || !strcmp(de.name, "run"))) continue;
        if (!is_dir && !S_ISREG(st.mode)) continue;
        if (secret_path(p)) { hidden++; if (!is_dir) hidden_n += st.blocks * 512; continue; }
        if (is_dir) { sum += walk(p, l + n + 1, deep + 1, me); continue; }
        uint64_t sz = st.blocks ? st.blocks * 512 : st.size;
        if (sz > st.size + 65536) sz = st.size;              /* room that was taken in advance */
        files++;
        sum += sz;
        if (sz < (1 << 20) || (nf == TOPF && sz <= file[nf - 1].n)) continue;
        if (nf == TOPF) kmfree(file[--nf].path);
        int i = nf++;
        for (; i && file[i - 1].n < sz; i--) file[i] = file[i - 1];
        file[i].n = sz;
        file[i].path = dup(p);
    }
    vfs_close(d);
    p[l] = 0;
    if (me >= 0) dir[me].n = sum;
    return sum;
}

static void size_words(char *b, size_t cap, uint64_t n)
{
    if (n >= 1000ull << 20) ksnprintf(b, cap, "%d.%d GB", (int)(n >> 30), (int)((n >> 20 & 1023) * 10 / 1024));
    else ksnprintf(b, cap, "%d MB", (int)((n + (1 << 19)) >> 20));
}

int find_main(const char *at)
{
    static char p[1500];
    struct sb o = { 0 };
    char s[32];
    int k = 0;
    strlcpy(p, at, 1024);
    int l = (int)strlen(p);
    while (l && p[l - 1] == '/') p[--l] = 0;
    t_end = clock_ms() + 25000;
    size_words(s, sizeof s, walk(p, l, 0, -1));
    sb_fmt(&o, "%s in %ld files%s.\nThe largest folders, with all that is in them:\n", s, files, short_ ? " (not everything could be looked at in the time)" : "");
    while (k < 14) {                                         /* the largest first; not one whose size is nearly all in a folder of its own */
        int b = -1;
        for (int i = 0; i < nd; i++) if (dir[i].n > (b < 0 ? (uint64_t)(4 << 20) : dir[b].n)) b = i;
        if (b < 0) break;
        uint64_t n = dir[b].n;
        int one = 0;
        for (int i = 0; i < nd; i++) if (dir[i].up == b && dir[i].n > n / 10 * 9) one = 1;
        dir[b].n = 0;
        if (one) continue;
        size_words(s, sizeof s, n);
        sb_fmt(&o, "%s  %s\n", s, dir[b].path);
        k++;
    }
    sb_put(&o, nf ? "The largest files:\n" : "No file is larger than 1 MB.\n", -1);
    for (int i = 0; i < nf; i++) { size_words(s, sizeof s, file[i].n); const char *f = file[i].path ? file[i].path : "?"; sb_fmt(&o, "%s  %s%s\n", s, f, act_foreign(f) ? "  (belongs to DeviOS or a program: leave it)" : ""); }
    if (hidden) { size_words(s, sizeof s, hidden_n); sb_fmt(&o, "(%d private items are not named)\n", hidden); }
    sb_put(&o, "What belongs to a program goes only with remove_program, what is in /tmp with clean_up, never file by file. What is in /home/user is the owner's own.\n", -1);
    for (int i = 0; i < o.n; ) { long w = dv_write(1, o.p + i, (size_t)(o.n - i)); if (w <= 0) return 1; i += (int)w; }
    return 0;
}
