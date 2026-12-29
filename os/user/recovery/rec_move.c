/* rec_move.c -- a computer that runs from an XFS drive goes over to ext4, on the same drive, with nobody watching
 * (docs/ext4-root.md, section 5).  The work on the drive is drive-to-ext4's (user/install/to_ext4.c); this file puts the steps around it.
 *
 *   `dv-recovery next ext4`, on the desktop: looks whether it can be done, puts the kernel into both slots, leaves the request ASK
 *   the next start is Recovery, and it goes straight here (rec_ui.c).  In this order:
 *     1. the request goes away and that is written: whatever happens, it runs once
 *     2. nothing may write to the drive any more (/proc/devctl: "drive-ro on"; the journal is empty then)
 *     3. every file as it lies on the drive -- checksum, size, mode, owner, names, times -- into a list in memory, read through a second
 *        mount of the drive, which begins with nothing in its caches and also shows what lies under /tmp and /dev
 *     4. drive-to-ext4 look, turn; e2fsck, which may not change anything
 *     5. the new file system is mounted beside, for reading only, by the driver that will have it as its root, and compared with the list
 *     6. all right: a restart, into ext4.  Anything not: drive-to-ext4 back, a restart, into XFS
 *   Until 6 nothing writes to the ext4, so `back` is always possible.  A power cut before or during `turn` leaves XFS, after it ext4.
 *
 * NOTE is a file of 128 KiB that is written before all this.  Its blocks stay where they are in both file systems, so how it goes is
 * written straight into them, while no driver may write; `drive-to-ext4 look` says where they are.  After the next start
 * `dv-recovery --keep` makes REC_DIR/move-ext4.txt out of it and one line in the log.  Names of files are in that file only, never in the log.
 *
 * For tests: recovery.move_pause=N on the command line waits N seconds after each step.
 *
 * Markers: "recovery: move: step N: ...", "recovery: move: done, restarting", "recovery: move: not done: ..." (no names). */
#include "rec.h"
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "vfs.h"
#include "tls.h"
#include "dvsys.h"
#include "bootslot.h"
#include "../software/sw.h"
#include "../software/sw_live.h"

#define ASK   REC_DIR "/want-ext4"
#define NOTE  REC_DIR "/move-note"
#define TOLD  REC_DIR "/move-ext4.txt"
#define TOOL  "/usr/lib/devios/drive-to-ext4"
#define TOOLM REC_TOOLS "drive-to-ext4"
#define MARK  "/tmp/.move-ext4"             /* a run is on its way: struct where, for a Recovery program that starts again */
#define OLDM  "/media/x"                    /* short: a long path must still fit */
#define NEWM  "/media/e"
#define NOTE_N    (128u * 1024)
#define NOTE_HEAD 4096u                     /* "key=value" lines */
#define NOTE_NAMES 32768u                   /* up to here: what differs, with names; then the end of the kernel's log */
#define BS 4096u
#define IN_WAY "files lie where ext4 needs the space"

enum { S_READY, S_LIST, S_LOOK, S_TURN, S_FSCK, S_SAME, S_END, S_N };
static const char *const step_say[S_N] = { "Get ready", "Write down every file and its checksum", "Plan the new file system", "Write it, and switch over to it",
                                           "Check the new file system", "Compare every file with what was written down", "Restart" };
static const char *const step_id[S_N] = { "ready", "list", "look", "turn", "check", "compare", "end" };

static struct where { char dev[32]; int stage, turned, nmap; uint32_t map[NOTE_N / BS]; } w;
static volatile int stage;
static char why[400], what[80];             /* the reason in full; without names, for the log */
static uint32_t ms[S_N], nfiles, nfolders, nother, ndiffer;
static uint64_t bytes;
static char *names;                         /* what differs */
static size_t namesn;
static int left;                            /* not 0: see rec_move_left */

const char *rec_move_why(void) { return why; }
int rec_move_left(void) { return left; }

/* the first reason stays */
static int fails(const char *w0, const char *f, ...)
{
    if (!why[0]) {
        __builtin_va_list a;
        __builtin_va_start(a, f);
        kvsnprintf(why, sizeof why, f, a);
        __builtin_va_end(a);
        strlcpy(what, w0, sizeof what);
    }
    return -1;
}

int rec_move_text(char *out, size_t cap)
{
    int s = stage;
    size_t o = (size_t)ksnprintf(out, cap, "Do not turn the computer off. Nothing has to be pressed: it restarts by itself when this is done. Your files stay where "
                                 "they are on the drive; only the lists that say where they lie are written anew. If anything is not right, the drive goes back to how it was.\n\n");
    for (int i = 0; i < S_N && o < cap; i++) o += (size_t)ksnprintf(out + o, cap - o, "%s  %s\n", i < s ? "Done:" : i == s ? "Now:" : "Then:", step_say[i]);
    return s;
}

/* ------------------------------------------------------------ the note */
static char *note;
static void note_make(const char *st)
{
    void *d = 0;
    size_t n = 0, cap = NOTE_N - NOTE_NAMES;
    memset(note, '\n', NOTE_N);
    int k = ksnprintf(note, NOTE_HEAD, "move 1\nstage=%s\nwhat=%s\nwhy=%s\nfiles=%u\nfolders=%u\nother=%u\nbytes=%llu\ndiffer=%u\nms=%u %u %u %u %u %u\nat=%lld\n", st, what, why,
                      nfiles, nfolders, nother, (unsigned long long)bytes, ndiffer, ms[0], ms[1], ms[2], ms[3], ms[4], ms[5], (long long)clock_time());
    if (k > 0 && k < (int)NOTE_HEAD) note[k] = '\n';
    if (namesn) memcpy(note + NOTE_HEAD, names, namesn);
    if (!vfs_read_all("/proc/kmsg", &d, &n, 1u << 20) && d) {
        size_t from = n > cap ? n - cap : 0;
        memcpy(note + NOTE_NAMES, (char *)d + from, n - from);
    }
    kmfree(d);
}

/* into its blocks, past every driver (the drive is held), or into the file as usual */
static int note_put(const char *st, int raw)
{
    int e = 0, rc = 0;
    if (!note && !(note = kmalloc(NOTE_N))) return -ENOMEM;
    note_make(st);
    if (raw && w.nmap != (int)KARRAY_SIZE(w.map)) return -ENOENT;
    vfs_file *f = vfs_open(raw ? w.dev : NOTE, raw ? O_RDWR : O_RDWR | O_CREAT, 0600, &e);
    if (!f) return e;
    for (uint32_t i = 0; i < KARRAY_SIZE(w.map) && !rc; i++)
        if (vfs_pwrite(f, note + i * BS, BS, raw ? (uint64_t)w.map[i] * BS : (uint64_t)i * BS) != (ssize_t)BS) rc = -EIO;
    if (raw && !rc) rc = vfs_ioctl(f, 0x1261u /* BLKFLSBUF */, 0);
    vfs_close(f);
    if (!raw) rec_ctl("sync");
    return rc;
}

/* a step begins: on the screen, in the log, in the note, in MARK */
static uint64_t t_at;
static void go(int s)
{
    uint64_t now = clock_ms();
    if (s > S_READY) ms[s - 1] = (uint32_t)(now - t_at);
    if (s > S_READY && s < S_END) {
        long p = kcmdline_int("recovery.move_pause", 0);
        if (p > 0 && p < 600) { klog(KLOG_NOTICE, "recovery: move: pause after step %d", s); dv_sleep_ms((uint32_t)p * 1000); now = clock_ms(); }
    }
    t_at = now;
    stage = w.stage = s;
    klog(KLOG_NOTICE, "recovery: move: step %d: %s", s + 1, step_say[s]);
    vfs_write_all(MARK, &w, sizeof w);
    if (w.nmap) note_put(step_id[s], 1);
}

/* ------------------------------------------------------------ every file */
struct ent { uint32_t name, mode, uid, gid, nlink, rdev, rep; uint64_t ino, size; int64_t t[3]; uint8_t sum[32]; };
struct tree { struct ent *e; char *s; uint32_t *by; uint32_t n, cap, sl, scap; };      /* by: the entries in the order of their names */

static struct tree *cur;
static const char *nm(const struct tree *t, uint32_t i) { return t->s + t->e[i].name; }
static int cmp_name(const void *a, const void *b) { return strcmp(nm(cur, *(const uint32_t *)a), nm(cur, *(const uint32_t *)b)); }
static int cmp_ino(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    uint64_t i = cur->e[x].ino, j = cur->e[y].ino;
    return i < j ? -1 : i > j ? 1 : x < y ? -1 : x > y;
}

static int add(struct tree *t, const char *path, const struct vfs_stat *st)
{
    uint32_t l = (uint32_t)strlen(path) + 1;
    if (t->n == t->cap) {
        uint32_t c = t->cap ? t->cap * 2 : 8192;
        void *q = krealloc(t->e, (size_t)c * sizeof *t->e);
        if (!q) return -ENOMEM;
        t->e = q; t->cap = c;
    }
    if (t->sl + l > t->scap) {
        uint32_t c = t->scap ? t->scap * 2 : 1u << 20;
        void *q = krealloc(t->s, c);
        if (!q) return -ENOMEM;
        t->s = q; t->scap = c;
    }
    struct ent *e = &t->e[t->n++];
    memset(e, 0, sizeof *e);
    e->name = t->sl;
    memcpy(t->s + t->sl, path, l);
    t->sl += l;
    e->mode = st->mode; e->uid = st->uid; e->gid = st->gid; e->nlink = st->nlink; e->rdev = S_ISCHR(st->mode) || S_ISBLK(st->mode) ? st->rdev : 0;
    e->ino = st->ino; e->size = S_ISDIR(st->mode) ? 0 : st->size;
    e->t[0] = st->atime; e->t[1] = st->mtime; e->t[2] = st->ctime;
    return 0;
}

/* everything under root, folder by folder; the first entry is root itself, by the name "/" */
static int walk(struct tree *t, const char *root, rec_prog p)
{
    char path[VFS_PATH_MAX], name[VFS_PATH_MAX], l[80];
    struct vfs_stat st;
    struct vfs_dirent d;
    int rc = vfs_lstat(root, &st), e = 0;
    if (rc || (rc = add(t, "/", &st))) return rc;
    for (uint32_t i = 0; i < t->n; i++) {
        if (!S_ISDIR(t->e[i].mode)) continue;
        strlcpy(name, nm(t, i), sizeof name);
        size_t k = strlen(name);
        if (k == 1) k = 0;                                              /* "/": the names in it are "/NAME" */
        if (ksnprintf(path, sizeof path, "%s%s", root, name) >= (int)sizeof path) return -ENAMETOOLONG;
        vfs_file *f = vfs_open(path, O_RDONLY | O_DIRECTORY, 0, &e);
        if (!f) return e;
        while (!rc && (rc = vfs_readdir(f, &d)) > 0) {
            size_t m = strlen(d.name);
            if (k + 1 + m + 1 + strlen(root) > sizeof name) { rc = -ENAMETOOLONG; break; }
            name[k] = '/';
            memcpy(name + k + 1, d.name, m + 1);
            ksnprintf(path, sizeof path, "%s%s", root, name);
            rc = vfs_lstat(path, &st);
            if (!rc) rc = add(t, name, &st);
        }
        vfs_close(f);
        if (rc < 0) return rc;
        rc = 0;
        if (p) { ksnprintf(l, sizeof l, "%u files and folders found", t->n); p(-1, l); }
    }
    if (!(t->by = kmalloc((size_t)t->n * 4))) return -ENOMEM;
    for (uint32_t i = 0; i < t->n; i++) t->by[i] = i;
    cur = t;
    kqsort(t->by, t->n, 4, cmp_ino);
    for (uint32_t i = 0, r = 0; i < t->n; i++) {                        /* files with several names: `rep` is the same one for all of them */
        if (!i || t->e[t->by[i]].ino != t->e[t->by[i - 1]].ino) r = i;
        uint32_t best = t->by[r];
        for (uint32_t j = r; j <= i; j++) if (strcmp(nm(t, t->by[j]), nm(t, best)) < 0) best = t->by[j];
        for (uint32_t j = r; j <= i; j++) t->e[t->by[j]].rep = best;
    }
    kqsort(t->by, t->n, 4, cmp_name);
    return 0;
}

/* what is in it is not looked at: memory that was put aside, and our own note, which changes meanwhile */
static int unread(const char *name) { return !strcmp(name, "/swapfile") || !strcmp(name, NOTE); }

static uint8_t *rbuf;
static int sum_of(const char *root, const char *name, const struct ent *e, uint8_t *out)
{
    char path[VFS_PATH_MAX];
    struct sha256_ctx c;
    int err = 0;
    ksnprintf(path, sizeof path, "%s%s", root, name);
    sha256_init(&c);
    if (S_ISLNK(e->mode)) {
        long n = dv_syscall(89, (long)path, (long)rbuf, 1u << 20, 0, 0, 0);     /* readlink */
        if (n < 0) return (int)n;
        sha256_update(&c, rbuf, (size_t)n);
    } else if (S_ISREG(e->mode)) {
        uint64_t at = 0;
        ssize_t n = 0;
        vfs_file *f = vfs_open(path, O_RDONLY, 0, &err);
        if (!f) return err;
        while ((n = vfs_read(f, rbuf, 1u << 20)) > 0) { sha256_update(&c, rbuf, (size_t)n); at += (uint64_t)n; }
        vfs_close(f);
        if (n < 0) return (int)n;
        if (at != e->size) return -EIO;
    }
    sha256_final(&c, out);
    return 0;
}

/* the checksums of t's files, read in the order they lie in (the XFS's inode numbers go with the place).  Against: the list they must be
 * the same as (t's names are in it), or 0 */
static void differs(const char *name, const char *how)
{
    ndiffer++;
    if (names && namesn + strlen(name) + 80 < NOTE_NAMES - NOTE_HEAD) namesn += (size_t)ksnprintf(names + namesn, 1200, "%s: %s\n", name, how);
}
static int sums(struct tree *t, const char *root, rec_prog p, const struct tree *against)
{
    uint32_t *o = kmalloc((size_t)t->n * 4);
    uint64_t all = 0, done = 0, shown = 0;
    int rc = 0;
    char l[100];
    if (!o) return -ENOMEM;
    for (uint32_t i = 0; i < t->n; i++) {
        o[i] = i;
        if (S_ISREG(t->e[i].mode) && t->e[i].rep == i && !unread(nm(t, i))) all += t->e[i].size;
    }
    cur = t;
    kqsort(o, t->n, 4, cmp_ino);
    for (uint32_t i = 0; i < t->n && !rc; i++) {
        struct ent *e = &t->e[o[i]];
        uint8_t s[32];
        if (e->rep != o[i] || S_ISDIR(e->mode) || unread(nm(t, o[i]))) continue;
        rc = sum_of(root, nm(t, o[i]), e, s);
        if (against) {
            if (rc) { differs(nm(t, o[i]), kstrerror(rc)); rc = 0; }
            else if (memcmp(s, e->sum, 32)) differs(nm(t, o[i]), "other contents");
        } else if (rc) return fails("a file could not be read", "%s could not be read: %s.", nm(t, o[i]), kstrerror(rc));
        else memcpy(e->sum, s, 32);
        if (S_ISREG(e->mode)) done += e->size;
        if (clock_ms() - shown > 200) {
            shown = clock_ms();
            ksnprintf(l, sizeof l, "%u of %u files and folders, %llu of %llu MiB", i, t->n, (unsigned long long)(done >> 20), (unsigned long long)(all >> 20));
            p(all ? (int)(done * 100 / all) : 100, l);
        }
    }
    kmfree(o);
    if (!against) bytes = all;
    return rc;
}

/* b, the ext4, is a, the list */
static void same(const struct tree *a, struct tree *b)
{
    uint32_t i = 0, j = 0;
    while (i < a->n || j < b->n) {
        const char *x = i < a->n ? nm(a, a->by[i]) : 0, *y = j < b->n ? nm(b, b->by[j]) : 0;
        int c = !x ? 1 : !y ? -1 : strcmp(x, y);
        if (c < 0) { differs(x, "it is missing"); i++; continue; }
        if (c > 0) {
            if (strcmp(y, "/lost+found") && strcmp(y, "/lost+found.ext4")) differs(y, "it was not there before");     /* every ext4 has that one */
            j++;
            continue;
        }
        const struct ent *e = &a->e[a->by[i]];
        struct ent *f = &b->e[b->by[j]];
        int dir = S_ISDIR(e->mode), top = !strcmp(x, "/");
        if (e->mode != f->mode) differs(x, "other mode");
        else if (e->uid != f->uid || e->gid != f->gid) differs(x, "other owner");
        else if (e->size != f->size) differs(x, "other size");
        else if (e->rdev != f->rdev) differs(x, "another device");
        else if (e->nlink + (uint32_t)top != f->nlink && !(dir && f->nlink == 1 && e->nlink > 65000)) differs(x, "another count of names");
        else if (strcmp(nm(a, e->rep), nm(b, f->rep))) differs(x, "its other names are not the same");
        else if (e->t[0] != f->t[0] || e->t[1] != f->t[1] || e->t[2] != f->t[2]) differs(x, "other times");
        memcpy(f->sum, e->sum, 32);
        i++;
        j++;
    }
}

/* ------------------------------------------------------------ drive-to-ext4 */
struct said { int can, moves; char no[300]; };
static char in_way[4000];                   /* the files that `look` names, "  NAME" lines, for the command */
const char *rec_move_files(void) { return in_way; }
static void tool_line(void *a, char *l)
{
    struct said *s = a;
    if (!strncmp(l, "note ", 5)) {
        char *e = 0;
        long at = kstrtol(l + 5, &e, 10), blk = kstrtol(e, &e, 10), n = kstrtol(e, &e, 10);
        for (long i = 0; i < n && at + i < (long)KARRAY_SIZE(w.map); i++) { w.map[at + i] = (uint32_t)(blk + i); w.nmap++; }
    } else if (!strncmp(l, "move ", 5)) {
        size_t o = strlen(in_way);
        if (o + strlen(l) + 2 < sizeof in_way) ksnprintf(in_way + o, sizeof in_way - o, "  %s\n", l + 5);
        s->moves++;
    } else if (!strncmp(l, "no: ", 4)) strlcpy(s->no, l + 4, sizeof s->no);
    else if (!strcmp(l, "it can be done")) s->can = 1;
    else if (l[0] >= '0' && l[0] <= '9' && strstr(l, "inode table")) klog(KLOG_INFO, "recovery: move: %s", l);
}
static int tool(const char *prog, const char *how, struct said *s)
{
    const char *av[] = { prog, how, w.dev, 0 };
    memset(s, 0, sizeof *s);
    if (!strcmp(how, "look") || !strcmp(how, "turn")) w.nmap = 0;
    int rc = rec_run(av, tool_line, s);
    if (rc && !s->no[0]) ksnprintf(s->no, sizeof s->no, "drive-to-ext4 ended with %d", rc);
    return rc;
}
/* 0: it can be done and the note's place is known; else why */
static int look(const char *prog)
{
    struct said s;
    in_way[0] = 0;
    int rc = tool(prog, "look", &s);
    if (s.moves)
        return fails(IN_WAY, "%d file%s where ext4 needs the space. Each has to be copied, and the copy put in its place; then ask again.", s.moves, s.moves == 1 ? " lies" : "s lie");
    if (rc || !s.can) return fails("this drive cannot be changed", "This drive cannot be changed: %s.", s.no);
    if (w.nmap != (int)KARRAY_SIZE(w.map)) return fails("the note's place", "The place for the report on the drive was not found.");
    return 0;
}

/* ------------------------------------------------------------ dv-recovery next ext4 */
static int word_in(const char *path, const char *word)
{
    void *d = 0;
    size_t n = 0;
    int is = !vfs_read_all(path, &d, &n, 1u << 20) && d && strstr(d, word);
    kmfree(d);
    return is;
}

/* live patches in the core since it started */
static int core_patched(void)
{
    char *v = 0;
    size_t n = 0;
    int r = 1;
    if (!sw_req(DVU_LP_STATE, 0, 0, (void **)&v, &n) && v) {            /* base, effective, the patches as a list */
        size_t o = strlen(v) + 1;
        if (o < n) o += strlen(v + o) + 1;
        r = o < n && v[o] && strcmp(v + o, "[]");
    }
    kmfree(v);
    return r;
}

/* the kernel's slots: this start is the confirmed one, nothing waits, and the slot that the next start takes holds /boot/kernel.bin.
 * *k: that file; other: the other slot has it too; id: its build */
static int slots(void **k, size_t *kn, int *other, char *id, size_t cap)
{
    void *d = 0;
    char *f[6], disk[32], me = 0, act = 0, wait[12] = "", how[12] = "";
    uint32_t lba[2] = { BOOTSLOT_LBA_A, BOOTSLOT_LBA_B }, len[2] = { 0, 0 };
    size_t n = 0;
    int e = 0, ok[2] = { 0, 0 };
    if (vfs_read_all("/proc/bootslot", &d, &n, 4096) || !d) return fails("no kernel slots", "This start does not say which kernel it took.");
    for (char *l = d, *x; l && *l; l = x ? x + 1 : 0) {
        if ((x = strchr(l, '\n'))) *x = 0;
        int c = 0;
        for (char *q = l; c < 6 && q; c++) { f[c] = q; if ((q = strchr(q, ' '))) *q++ = 0; }
        if (!strcmp(f[0], "why")) return fails("no kernel slots", "This drive has no room for two kernels.");
        if (!strcmp(f[0], "this") && c >= 3) { me = f[1][0]; strlcpy(how, f[2], sizeof how); }
        if (!strcmp(f[0], "block") && c >= 5) { act = f[2][0]; strlcpy(wait, f[4], sizeof wait); }
        if (!strcmp(f[0], "slot") && c >= 5 && (f[1][0] == 'A' || f[1][0] == 'B')) {
            len[f[1][0] - 'A'] = (uint32_t)kstrtol(f[3], 0, 10);
            if (f[1][0] == act) strlcpy(id, f[4], cap);
        }
    }
    kmfree(d);
    if (me != act || (act != 'A' && act != 'B')) return fails("not the confirmed kernel", "DeviOS does not run from the kernel that the drive starts with. Restart it once, then ask again.");
    if (!strcmp(how, "try") || !strcmp(wait, "trying")) return fails("the kernel is not confirmed yet", "This kernel is on its first start and not confirmed yet. Wait two minutes, then ask again.");
    if (!strcmp(wait, "armed")) return fails("an update waits for a restart", "An update waits for its restart. Restart DeviOS, wait two minutes, then ask again.");
    if (vfs_read_all("/boot/kernel.bin", k, kn, 16u << 20)) return fails("no kernel file", "The kernel's file could not be read.");
    strlcpy(disk, w.dev, sizeof disk);
    for (size_t i = strlen(disk); i > 0 && disk[i - 1] >= '0' && disk[i - 1] <= '9'; i--) disk[i - 1] = 0;
    vfs_file *v = vfs_open(disk, O_RDONLY, 0, &e);
    uint8_t *b = kmalloc(65536);
    for (int s = 0; v && b && s < 2; s++) {
        ok[s] = len[s] == (*kn + 511) / 512;
        for (size_t o = 0; o < *kn && ok[s]; o += 65536) {
            size_t m = *kn - o < 65536 ? *kn - o : 65536, r = (m + 511) & ~(size_t)511;
            ok[s] = vfs_pread(v, b, r, (uint64_t)lba[s] * 512 + o) == (ssize_t)r && !memcmp(b, (char *)*k + o, m);
        }
    }
    kmfree(b);
    if (v) vfs_close(v);
    if (!ok[act - 'A']) return fails("the slot holds another kernel", "The drive starts with another kernel than the installed one. Restart DeviOS, wait two minutes, then ask again.");
    *other = ok[act == 'A'];
    return 0;
}

/* this kernel into the other slot too, not armed ("spare", kernel/addons/update/bootslot.c).  An older update.ko does not know the word: the try goes away again */
static void both_slots(const void *k, size_t kn, const char *id)
{
    char t[200] = "";
    if (bootslot_write_core_id(k, kn, id[0] == '(' ? "" : id, t, sizeof t)) { klog(KLOG_WARN, "recovery: move: the other kernel slot stays as it is: %s", t); return; }
    int fd = dv_open("/proc/bootslot", 02 | DV_O_CLOEXEC, 0);
    long r = fd < 0 ? fd : dv_write(fd, "spare", 5);
    if (fd >= 0) dv_close(fd);
    if (r < 0) {
        int rc = bootslot_disarm(t, sizeof t);
        klog(KLOG_WARN, "recovery: move: the other kernel slot is empty now (%s, %s)", kstrerror((int)r), rc ? t : "nothing waits in it");
    } else klog(KLOG_NOTICE, "recovery: move: both kernel slots hold this kernel");
}

void rec_move_forget(void)
{
    if (!vfs_unlink(ASK)) klog(KLOG_NOTICE, "recovery: the move to ext4 is not asked for any more");
}

static int asks(void)
{
    char fs[16], m[24], id[24] = "", t[100];
    struct vfs_stat st;
    void *k = 0;
    size_t kn = 0;
    int other = 0;
    if (dv_syscall(107, 0, 0, 0, 0, 0, 0)) return fails("not root", "Only the administrator can do this.");          /* geteuid */
    if (!rec_root(w.dev, sizeof w.dev, fs, sizeof fs, 0)) return fails("no drive", "DeviOS does not run from a drive here.");
    if (!strcmp(fs, "ext4")) return fails("ext4 already", "This drive has ext4 already.");
    if (strcmp(fs, "xfs")) return fails("not XFS", "DeviOS does not run from an XFS drive here.");
    if (rec_proc("mode", m, sizeof m) || strcmp(m, "normal")) return fails("not a normal start", "Start DeviOS normally first, then ask again.");
    if (vfs_stat(TOOL, &st) || vfs_stat("/usr/lib/drive-check/e2fsck", &st)) return fails("a program is missing", "The programs for this are not installed.");
    if (core_patched()) return fails("the kernel was changed while it ran", "The kernel was changed by an update while it ran. Restart DeviOS once, wait two minutes, then ask again.");
    if (!word_in("/proc/modules", "ext4 ") || !sw_live_in_boot("ext4"))
        return fails("the kernel has no ext4", "The kernel that runs cannot start from an ext4 drive. Bring DeviOS up to date and restart it, then ask again.");
    if (slots(&k, &kn, &other, id, sizeof id)) return -1;
    if (word_in("/proc/procs", "qemu-system")) return fails("a virtual machine runs", "A virtual machine is running. Shut it down, then ask again.");
    int rc = note_put("asked", 0);
    if (rc) return fails("the drive could not be written", "The drive could not be written: %s.", kstrerror(rc));
    /* the drive is in use: a change of this moment may make a list look wrong, so it looks again */
    for (int i = 0; i < 8; i++) {
        why[0] = 0;
        rec_ctl("sync");
        rc = look(TOOL);
        if (!rc || !strcmp(what, IN_WAY)) break;
        dv_sleep_ms(500);
    }
    if (rc) { vfs_unlink(NOTE); return -1; }
    if (!other) both_slots(k, kn, id);
    kmfree(k);
    ksnprintf(t, sizeof t, "ext4 %s\nat %lld\n", w.dev, (long long)clock_time());
    if ((rc = rec_want("recovery")) || (rc = vfs_write_all(ASK, t, strlen(t)))) { rec_move_forget(); return fails("the drive could not be written", "The drive could not be written: %s.", kstrerror(rc)); }
    rec_ctl("sync");
    return 0;
}

int rec_move_ask(char *out, size_t cap)
{
    if (sw_lock()) { strlcpy(out, "DeviOS is being updated. Ask again when that is done.", cap); return -EBUSY; }
    why[0] = 0;
    int rc = asks();
    sw_unlock();
    strlcpy(out, why, cap);
    klog(rc ? KLOG_WARN : KLOG_NOTICE, "recovery: move: %s%s", rc ? "not asked for: " : "the next start moves this drive to ext4", rc ? what : "");
    return rc;
}

/* ------------------------------------------------------------ at that start */
int rec_move_wanted(const char *came)
{
    struct vfs_stat st;
    void *d = 0;
    size_t n = 0;
    if (!vfs_read_all(MARK, &d, &n, 4096) && d && n == sizeof w) {
        memcpy(&w, d, sizeof w);
        kmfree(d);
        klog(KLOG_WARN, "recovery: move: the program ended in step %d: it is brought to an end", w.stage + 1);
        return 2;
    }
    kmfree(d);
    if (vfs_stat(ASK, &st)) return 0;
    int rc = vfs_unlink(ASK);
    rec_ctl("sync");
    if (!rc && vfs_stat(ASK, &st)) return strcmp(came, "asked") ? 0 : 1;
    klog(KLOG_ERR, "recovery: move: the request cannot be taken away (%s): it is not done", kstrerror(rc));
    return 0;
}

/* back to XFS: whatever `turn` came to */
static void undo(void)
{
    struct said s;
    klog(KLOG_WARN, "recovery: move: back to XFS");
    rec_ctl("umount " NEWM);
    int rc = -1;
    for (int i = 0; i < 3 && rc; i++) {
        rc = tool(TOOLM, "back", &s);
        if (strstr(s.no, "was not XFS before")) rc = 0;                 /* it still is: the switch was never written */
        if (rc) dv_sleep_ms(1000);
    }
    char no[300];
    strlcpy(no, s.no, sizeof no);
    struct where keep = w;
    int rc2 = rc ? 0 : tool(TOOLM, "look", &s);
    if (!w.nmap) w = keep;
    klog(rc || rc2 ? KLOG_ERR : KLOG_NOTICE, "recovery: move: %s", rc ? "it could NOT be made XFS again" : rc2 ? "XFS again, but it does not look right" : "XFS again, and it is sound");
    size_t l = strlen(why);
    if (rc) { left = 1; ksnprintf(why + l, sizeof why - l, " The drive could not be made XFS again: %s.", no); }
    else if (rc2) ksnprintf(why + l, sizeof why - l, " The drive is XFS again, but: %s.", s.no);
}

static int moves(rec_prog p)
{
    static struct tree a, b;
    static struct rec_drive r;
    struct said s;
    char fs[16], t[120], m[24];
    int rc, ro = 0;
    go(S_READY);
    p(-1, step_say[S_READY]);
    if (!rec_root(w.dev, sizeof w.dev, fs, sizeof fs, &ro) || strcmp(fs, "xfs") || ro) return fails("not an XFS drive", "DeviOS does not run from an XFS drive that can be written.");
    if (word_in("/proc/bootslot", " try\n")) return fails("a new kernel", "This start tries a new kernel. Start DeviOS normally first, then ask again.");
    if (rec_proc("mode", m, sizeof m) || strcmp(m, "recovery") || word_in("/proc/swaps", "/swapfile")) return fails("not in Recovery", "This is done in Recovery only.");
    rc = note_put("ready", 0);
    if (!rc) rc = rec_drive_copy();
    if (!rc) rc = rec_copy_prog(TOOL, TOOLM);
    if (rc) return fails("the programs could not be copied", "The programs for this could not be copied into memory: %s.", kstrerror(rc));
    rbuf = kmalloc(1u << 20);
    names = kzalloc(NOTE_NAMES - NOTE_HEAD);
    if (!rbuf || !names) return fails("not enough memory", "There is not enough memory.");
    vfs_mkdir_p(OLDM, 0700);
    vfs_mkdir_p(NEWM, 0700);
    if ((rc = rec_ctl("drive-ro on")) || !rec_root(w.dev, sizeof w.dev, fs, sizeof fs, &ro) || !ro)
        return fails("writing could not be held back", "Writing to the drive could not be held back: %s.", rc ? kstrerror(rc) : "it is still open");

    go(S_LIST);
    ksnprintf(t, sizeof t, "mount %s " OLDM " xfs ro", w.dev);
    if ((rc = rec_ctl(t))) return fails("the drive could not be read", "The drive could not be read: %s.", kstrerror(rc));
    if ((rc = walk(&a, OLDM, p))) return fails("the list of the files", "The list of the files could not be made: %s.", kstrerror(rc));
    for (uint32_t i = 0; i < a.n; i++) { if (S_ISREG(a.e[i].mode)) nfiles++; else if (S_ISDIR(a.e[i].mode)) nfolders++; else nother++; }
    if ((rc = sums(&a, OLDM, p, 0))) return fails("the list of the files", "The list of the files could not be made: %s.", kstrerror(rc));
    if ((rc = rec_ctl("umount " OLDM))) return fails("the drive is in use", "The drive is in use: %s.", kstrerror(rc));
    klog(KLOG_NOTICE, "recovery: move: %u files, %u folders, %u others, %llu MiB written down", nfiles, nfolders, nother, (unsigned long long)(bytes >> 20));

    go(S_LOOK);
    p(-1, step_say[S_LOOK]);
    if (look(TOOLM)) return -1;

    w.turned = 1;
    go(S_TURN);
    p(-1, step_say[S_TURN]);
    if (tool(TOOLM, "turn", &s)) return fails("the new file system could not be written", "The new file system could not be written: %s.", s.no);

    go(S_FSCK);
    strlcpy(r.dev, w.dev, sizeof r.dev);
    r.quiet = 1;
    rc = rec_fsck(&r, 0, p);
    klog(rc ? KLOG_ERR : KLOG_NOTICE, "recovery: move: e2fsck ended with %d", rc);
    if (rc) {
        for (int i = 0; i < r.nsaid; i++) namesn += (size_t)ksnprintf(names + namesn, 200, "e2fsck: %s\n", r.said[i]);
        return fails("e2fsck found something", "The check of the new file system found something wrong (%d): %s", rc, r.nsaid ? r.said[r.nsaid - 1] : "it could not run.");
    }

    go(S_SAME);
    ksnprintf(t, sizeof t, "mount %s " NEWM " ext4 ro", w.dev);
    if ((rc = rec_ctl(t))) return fails("the new file system cannot be mounted", "DeviOS cannot read the new file system: %s.", kstrerror(rc));
    if ((rc = walk(&b, NEWM, p))) return fails("the new file system cannot be read", "The new file system could not be read: %s.", kstrerror(rc));
    same(&a, &b);
    if (!ndiffer && (rc = sums(&b, NEWM, p, &a))) return fails("the files could not be compared", "The files could not be compared: %s.", kstrerror(rc));
    rc = rec_ctl("umount " NEWM);
    klog(ndiffer ? KLOG_ERR : KLOG_NOTICE, "recovery: move: %u of %u differ", ndiffer, a.n);
    if (ndiffer) return fails("files differ", "%u of %u files and folders are not the same in the new file system.", ndiffer, a.n);
    if (rc) return fails("the new file system is in use", "The new file system is in use: %s.", kstrerror(rc));
    go(S_END);
    return 0;
}

int rec_move_run(int broken, rec_prog p)
{
    if (broken) stage = w.stage;
    int rc = broken ? fails("Recovery's program broke off", "Recovery's own program broke off in the middle.") : moves(p), ro = 0;
    if (!rc) {
        klog(KLOG_NOTICE, "recovery: move: done, restarting");
        if (note_put("done", 1)) klog(KLOG_WARN, "recovery: move: the report could not be written");
        vfs_unlink(MARK);
        return 0;
    }
    p(-1, "Going back to how it was");
    if (w.stage < S_END) ms[w.stage] = (uint32_t)(clock_ms() - t_at);
    if (w.turned) {
        undo();
        klog(KLOG_ERR, "recovery: move: not done: %s", what);
        if (note_put("failed", 1)) klog(KLOG_WARN, "recovery: move: the report could not be written");
    } else {                                                            /* nothing was written: the XFS driver goes on */
        char dev[32], fs[16];
        rec_ctl("umount " OLDM);
        if (rec_root(dev, sizeof dev, fs, sizeof fs, &ro) && ro) rec_ctl("drive-ro off");
        klog(KLOG_ERR, "recovery: move: not done: %s", what);
        note_put("failed", 0);
    }
    vfs_unlink(MARK);
    return -1;
}

/* ------------------------------------------------------------ after the next start */
static void val(const char *t, const char *key, char *out, size_t cap)
{
    size_t k = strlen(key), i = 0;
    out[0] = 0;
    for (const char *l = t; l && *l && *l != '\n'; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : 0)
        if (!strncmp(l, key, k) && l[k] == '=') { for (l += k + 1; l[i] && l[i] != '\n' && i + 1 < cap; i++) out[i] = l[i]; out[i] = 0; return; }
}

void rec_move_told(void)
{
    void *d = 0;
    size_t n = 0;
    char st[16], wh[80], y[400], nf[16], nd[16], no[16], by[24], df[16], tm[80], dev[32], fs[16], when[64];
    rec_move_forget();                                                  /* the start that should have done it went another way */
    if (vfs_read_all(NOTE, &d, &n, NOTE_N) || !d) return;
    char *t = d;
    if (n != NOTE_N || strncmp(t, "move 1\n", 7)) { kmfree(d); vfs_unlink(NOTE); return; }
    val(t, "stage", st, sizeof st); val(t, "what", wh, sizeof wh); val(t, "why", y, sizeof y); val(t, "files", nf, sizeof nf); val(t, "folders", nd, sizeof nd);
    val(t, "other", no, sizeof no); val(t, "bytes", by, sizeof by); val(t, "differ", df, sizeof df); val(t, "ms", tm, sizeof tm); val(t, "at", when, sizeof when);
    rec_root(dev, sizeof dev, fs, sizeof fs, 0);
    if (!strcmp(st, "asked")) { kmfree(d); vfs_unlink(NOTE); return; }
    uint32_t s[6] = { 0, 0, 0, 0, 0, 0 };
    char *q = tm;
    for (int i = 0; i < 6; i++) s[i] = (uint32_t)kstrtol(q, &q, 10);
    int early = !strcmp(st, "ready");                                   /* the note's place is known from the third step on: "ready" is the first, second or third */
    int ext4 = !strcmp(fs, "ext4"), done = !strcmp(st, "done"), failed = !strcmp(st, "failed");
    char *o = kzalloc(NOTE_N + 4096), head[500];
    if (!o) { kmfree(d); return; }
    if (done && ext4)
        ksnprintf(head, sizeof head, "This drive was moved from XFS to ext4: %s files, %s folders, %s others, %llu MiB. Every one was compared, none differs.", nf, nd, no,
                  (unsigned long long)kstrtoll(by, 0, 10) >> 20);
    else if (failed) ksnprintf(head, sizeof head, "The move to ext4 was not done. The drive is %s%s. %s", ext4 ? "ext4" : "XFS", ext4 ? "" : ", as before", y);
    else if (done) ksnprintf(head, sizeof head, "The move to ext4 was done, but the drive is %s.", fs);
    else ksnprintf(head, sizeof head, "The computer went off during the move to ext4, %s%s. The drive is %s.%s", early ? "" : "in the step: ", early ? "before anything was written" : st, ext4 ? "ext4" : "XFS, as before",
                   ext4 ? " The comparison of the files did not come to its end." : "");
    struct clock_tm c;
    clock_localtime((int64_t)kstrtoll(when, 0, 10), &c);
    clock_strftime(when, sizeof when, "%e %B %Y, %H:%M", &c);
    int k = ksnprintf(o, 2048, "%s\n%s\nSeconds: ready %u, list %u, look %u, turn %u, check %u, compare %u\nDifferent: %s\n\n", when, head, s[0] / 1000, s[1] / 1000, s[2] / 1000,
                      s[3] / 1000, s[4] / 1000, s[5] / 1000, df);
    for (uint32_t part = 0; part < 2; part++) {
        uint32_t from = part ? NOTE_NAMES : NOTE_HEAD, to = part ? NOTE_N : NOTE_NAMES;
        while (to > from && t[to - 1] == '\n') to--;
        if (part) k += ksnprintf(o + k, 64, "The log of that start:\n");
        memcpy(o + k, t + from, to - from);
        k += (int)(to - from);
        o[k++] = '\n';
    }
    int rc = vfs_write_all(TOLD, o, (size_t)k);
    dv_syscall(90, (long)TOLD, 0600, 0, 0, 0, 0);
    if (!rc) vfs_unlink(NOTE);
    kmfree(o);
    kmfree(d);
    klog(done && ext4 ? KLOG_NOTICE : KLOG_WARN, "recovery: move: %s: %s files, %s folders, %s others, %s bytes, %s differ; ms: ready %u, list %u, look %u, turn %u, check %u, compare %u%s%s",
         done && ext4 ? "this drive is ext4 now" : failed ? "not done, the drive is as before" : ext4 ? "it was cut off, the drive is ext4" : "it was cut off, the drive is XFS as before",
         nf, nd, no, by, df, s[0], s[1], s[2], s[3], s[4], s[5], failed ? ": " : done ? "" : early ? ": " : ": in the step ", failed ? wh : done ? "" : early ? "before anything was written" : st);
}
