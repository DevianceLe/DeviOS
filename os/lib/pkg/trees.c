/* trees.c -- tree packages (docs/packages.md, "Tree packages"): a package whose one file is the list of a whole folder below
 * /opt, /usr/share/devios/trees/<name>.tree.  The feed carries the folder's files by their SHA-256 (files/<sha256>), but no
 * release names them: a large runtime can be tens of thousands of files and many GB, more than
 * latest.json (4 MiB, MAN_MAX) or a package manifest (1 MiB, PM_MAX) can list, and they would be counted again in every release.
 *
 * The list: text, one line each, the fields between tabs, sorted by the path (strcmp), every line ending with a newline:
 *     dvtree 1 /opt/big                                         the first line: the format and the folder (/opt/<name>)
 *     f  <sha256>  <size>  <mode, octal>  <mtime>  <path>       a file below the folder
 *     l  <path>  <target>                                       a symbolic link; the target is relative and stays below the folder
 * It is an ordinary file of its package, so the one signature on latest.json covers every byte: the release's entry -> the
 * package manifest -> the list's SHA-256 -> each file's SHA-256.
 *
 * After each run of the package manager (pkg_apply; `pkg install` of what is installed already) pkg.c hands this file every
 * installed list (pkg_trees_sync).  A list that is not the one last brought in whole (/var/lib/dvpkg/trees/<name>.ok has its
 * SHA-256, <name>.tree is a copy of it) is brought in:
 *   - a file that is there with the list's size and SHA-256 stays (taken over: folders that were there before
 *     their packages are not fetched again); one that the copy names with the same SHA-256 and that has the same size is not
 *     read again;
 *   - any other is fetched from the feed straight into its folder, checked, given the list's mode and time (Python compares a
 *     source's time with the one in its compiled file) and renamed over the old one: a running service keeps its open files;
 *   - what the copy names and no installed list does is removed.
 * When `pkg remove` takes a tree package away, its files go too.  A tree package that leaves with an update or a going back (a
 * build without it) leaves its files where they are, unowned, as they were before their package: a large tree is never deleted by a release.  Nothing of a tree goes to previous/: a rollback brings the older list, and the next run
 * brings its files.  A run that
 * breaks off leaves what came and goes on at the next one; `pkg install NAME` of an installed tree package reads every file
 * again and fetches what is missing or different (the repair).
 * The system log has counts only, never the names of the files.
 */
#include "update_int.h"
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "vfs.h"
#include "proc.h"
#include "tls.h"
#include "dvsys.h"

#define T_DONE "/var/lib/dvpkg/trees"     /* <name>.tree, <name>.ok: the list as it was last brought in whole */
#define T_MAX  (64u << 20)                /* the biggest list (5 MB seen) */
#define T_ROOM (64ull << 20)              /* left free on the drive after the files came */
#define NR_readlink  89
#define NR_symlink   88
#define NR_utimensat 280
#define EMPTY_SHA "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"

struct tent {
    char kind;                            /* 'f' a file, 'l' a link */
    const char *path, *sha, *target;
    uint64_t size;
    int64_t mtime;
    uint32_t mode;
};
struct tlist {
    char name[48], pkg[48], root[64], file[160];
    char sha[65];
    int check;                            /* pkg_tree.check: every file is read again */
    char *text;                           /* the list's bytes, cut into the fields */
    struct tent *e;
    int n;
};
struct tctx {
    struct uctx *c;
    struct tlist *all;                    /* every installed list that was read */
    int nall;
    uint64_t told;
    int keep;                             /* a list could not be read: nothing is removed this run */
    int adopted, fetched, linked, removed, fixed;
    uint64_t fbytes;
};

static void tl_free(struct tlist *l)
{
    kmfree(l->text);
    kmfree(l->e);
    l->text = 0;
    l->e = 0;
    l->n = 0;
}

/* a path below the folder: no "/" in front or at the end, no empty part, no "." or ".." part, no tab */
static int rel_ok(const char *p)
{
    if (!*p || *p == '/' || strlen(p) > 900 || strchr(p, '\t')) return 0;
    for (const char *s = p;;) {
        const char *e = strchr(s, '/');
        size_t l = e ? (size_t)(e - s) : strlen(s);
        if (!l || l > VFS_NAME_MAX || (l == 1 && s[0] == '.') || (l == 2 && s[0] == '.' && s[1] == '.')) return 0;
        if (!e) return 1;
        s = e + 1;
    }
}

/* a link's target: relative, and its ".." never climb above the folder */
static int target_ok(const char *path, const char *t)
{
    int depth = 0;
    if (!*t || *t == '/' || strlen(t) > 900 || strchr(t, '\t')) return 0;
    for (const char *s = path; (s = strchr(s, '/')); s++) depth++;     /* the depth of the link's own folder */
    for (const char *s = t;;) {
        const char *e = strchr(s, '/');
        size_t l = e ? (size_t)(e - s) : strlen(s);
        if (l == 2 && s[0] == '.' && s[1] == '.') {
            if (--depth < 0) return 0;
        } else if (l && !(l == 1 && s[0] == '.')) depth++;
        if (!e) return 1;
        s = e + 1;
    }
}

/* the folder: /opt/<name> */
static int root_ok(const char *r)
{
    if (strncmp(r, "/opt/", 5) || !r[5] || r[5] == '.' || strlen(r + 5) > 40) return 0;
    for (r += 5; *r; r++)
        if (!k_isalnum(*r) && *r != '-' && *r != '_' && *r != '.') return 0;
    return 1;
}

static int tl_parse(struct tlist *l, size_t len, char *why, size_t wcap)
{
    char *s = l->text, *e = l->text + len, *nl;
    int cnt = 0;
    for (char *p = s; p < e; p++) if (*p == '\n') cnt++;
    if (!cnt || memchr(s, 0, len)) goto bad;
    nl = memchr(s, '\n', len);
    *nl = 0;
    if (strncmp(s, "dvtree 1 ", 9) || !root_ok(s + 9)) goto bad;
    strlcpy(l->root, s + 9, sizeof l->root);
    l->e = kcalloc((size_t)cnt, sizeof *l->e);
    if (!l->e) {
        ksnprintf(why, wcap, "out of memory");
        return -ENOMEM;
    }
    for (s = nl + 1; s < e; s = nl + 1) {
        char *f[6], *x;
        int k = 1;
        nl = memchr(s, '\n', (size_t)(e - s));
        if (!nl) goto bad;                /* every line ends with a newline */
        *nl = 0;
        f[0] = s;
        for (char *p = s; *p && k < 6; p++)
            if (*p == '\t') {
                *p = 0;
                f[k++] = p + 1;
            }
        struct tent *t = &l->e[l->n];
        if (k == 6 && !strcmp(f[0], "f") && upd_is_hex64(f[1])) {
            t->kind = 'f';
            t->sha = f[1];
            t->size = kstrtoull(f[2], &x, 10);
            if (!*f[2] || *x) goto bad;
            t->mode = (uint32_t)kstrtoull(f[3], &x, 8);
            if (!*f[3] || *x || t->mode > 0777) goto bad;
            t->mtime = (int64_t)kstrtoull(f[4], &x, 10);
            if (!*f[4] || *x) goto bad;
            t->path = f[5];
        } else if (k == 3 && !strcmp(f[0], "l")) {
            t->kind = 'l';
            t->path = f[1];
            t->target = f[2];
            if (!target_ok(f[1], f[2])) goto bad;
        } else
            goto bad;
        if (!rel_ok(t->path) || (l->n && strcmp(l->e[l->n - 1].path, t->path) >= 0)) goto bad;
        l->n++;
    }
    return 0;
bad:
    ksnprintf(why, wcap, "the list of %s is damaged (line %d)", l->name, l->n + 2);
    return -EPROTO;
}

/* the list in file (its SHA-256 must be sha, unless sha is 0) */
static int tl_load(struct tlist *l, const char *file, const char *sha, char *why, size_t wcap)
{
    void *d = 0;
    size_t n = 0;
    uint8_t h[32];
    char hx[65];
    int rc = vfs_read_all(file, &d, &n, T_MAX);
    if (rc) {
        ksnprintf(why, wcap, "cannot read the list of %s (%s)", l->name, kstrerror(rc));
        return rc;
    }
    sha256(d, n, h);
    upd_hex32(h, hx);
    if (sha && strcmp(hx, sha)) {
        kmfree(d);
        ksnprintf(why, wcap, "the list of %s on the drive is not its package's", l->name);
        return -EBADMSG;
    }
    memcpy(l->sha, hx, sizeof l->sha);
    l->text = d;
    rc = tl_parse(l, n, why, wcap);
    if (rc) tl_free(l);
    return rc;
}

static struct tent *tl_find(const struct tlist *l, const char *path)
{
    int lo = 0, hi = l->n - 1;
    while (lo <= hi) {
        int mid = lo + (hi - lo) / 2, c = strcmp(l->e[mid].path, path);
        if (!c) return &l->e[mid];
        if (c < 0) lo = mid + 1;
        else hi = mid - 1;
    }
    return 0;
}

/* another installed list (not self) names root/rel */
static int named_elsewhere(struct tctx *x, const struct tlist *self, const char *root, const char *rel)
{
    for (int i = 0; i < x->nall; i++)
        if (&x->all[i] != self && x->all[i].e && !strcmp(x->all[i].root, root) && tl_find(&x->all[i], rel)) return 1;
    return 0;
}

static int t_utime(const char *path, int64_t mtime)
{
    struct { long s, ns; } ts[2] = { { 0, (1L << 30) - 2 }, { (long)mtime, 0 } };     /* atime: UTIME_OMIT */
    return (int)dv_syscall(NR_utimensat, -100 /* AT_FDCWD */, (long)path, (long)ts, 0, 0, 0);
}

static void t_stage(struct tctx *x, const char *what, const struct tlist *l, int i, int n)
{
    char line[96];
    uint64_t now = clock_ms();
    if (now - x->told < 500 && i != n) return;
    x->told = now;
    ksnprintf(line, sizeof line, "%s %s (%d of %d)", what, l->pkg, i, n);
    upd_stage(UPD_APPLYING, n ? (int)((uint64_t)i * 100 / (uint64_t)n) : 100, line);
}

/* root/rel goes, and its folders while they are empty, never the root itself */
static void t_remove(struct tctx *x, const char *root, const char *rel, char *buf)
{
    struct vfs_stat sb;
    size_t rl = strlen(root);
    ksnprintf(buf, VFS_PATH_MAX, "%s/%s", root, rel);
    if (vfs_lstat(buf, &sb) || S_ISDIR(sb.mode) || vfs_unlink(buf)) return;
    x->removed++;
    for (char *s = strrchr(buf, '/'); s && s > buf + rl; s = strrchr(buf, '/')) {
        *s = 0;
        if (vfs_rmdir(buf)) break;
    }
}

/* free bytes where the folder is (or would be) */
static uint64_t t_free(const char *root)
{
    struct vfs_statfs s;
    if (!vfs_statfs(root, &s) || !vfs_statfs("/opt", &s) || !vfs_statfs("/", &s)) return s.bavail * s.bsize;
    return ~0ull;
}

/* list l onto the drive; old: the copy of the one brought in before (0: none, or a repair) */
static int t_bring(struct tctx *x, struct tlist *l, struct tlist *old)
{
    struct uctx *c = x->c;
    char *full = kmalloc(VFS_PATH_MAX), *tmp = kmalloc(VFS_PATH_MAX), *part = kmalloc(VFS_PATH_MAX), t[1024], line[200];
    uint8_t *need = kzalloc((size_t)l->n + 1);
    uint64_t bytes = 0;
    int nneed = 0, rc = 0, done = 0, a0 = x->adopted, f0 = x->fetched, k0 = x->linked, r0 = x->removed, x0 = x->fixed;
    uint64_t b0 = x->fbytes;
    if (!full || !tmp || !part || !need) {
        ksnprintf(c->why, sizeof c->why, "out of memory");
        rc = -ENOMEM;
        goto out;
    }
    /* 1. what is there already */
    for (int i = 0; i < l->n && !rc; i++) {
        struct tent *e = &l->e[i];
        struct vfs_stat sb;
        ksnprintf(full, VFS_PATH_MAX, "%s/%s", l->root, e->path);
        int there = !vfs_lstat(full, &sb);
        if (there && S_ISDIR(sb.mode)) {
            ksnprintf(c->why, sizeof c->why, "a folder of %s is where its list has a %s", l->root, e->kind == 'l' ? "link" : "file");
            ksnprintf(line, sizeof line, "%s: %s is a folder", l->pkg, full);
            upd_say(c, line);
            rc = -EISDIR;
            break;
        }
        if (e->kind == 'l') {
            long k = there && S_ISLNK(sb.mode) ? dv_syscall(NR_readlink, (long)full, (long)t, sizeof t - 1, 0, 0, 0) : -1;
            if (k >= 0) t[k] = 0;
            if (k < 0 || strcmp(t, e->target)) need[i] = 1, nneed++;
            continue;
        }
        if (!there || !S_ISREG(sb.mode) || sb.size != e->size) {
            need[i] = 1, nneed++, bytes += e->size;
            continue;
        }
        struct tent *o = old && !strcmp(old->root, l->root) ? tl_find(old, e->path) : 0;
        if (!o || o->kind != 'f' || strcmp(o->sha, e->sha)) {
            char h[65];
            uint64_t sz = 0;
            t_stage(x, "Checking the files of", l, i + 1, l->n);
            if (upd_hash_file(full, h, &sz) || sz != e->size || strcmp(h, e->sha)) {
                need[i] = 1, nneed++, bytes += e->size;
                continue;
            }
            x->adopted++;
        }
        if ((sb.mode & 07777) != e->mode && !vfs_chmod(full, e->mode)) x->fixed++;      /* it stays: the list's mode and time */
        if (sb.mtime != e->mtime && !t_utime(full, e->mtime)) x->fixed++;
    }
    if (rc) goto out;
    /* 2. room for what comes (a file that is replaced takes its room twice until the rename) */
    if (bytes && t_free(l->root) < bytes + T_ROOM) {
        char a[24], b[24];
        upd_mb(bytes, a, sizeof a);
        upd_mb(t_free(l->root), b, sizeof b);
        ksnprintf(c->why, sizeof c->why, "%s needs %s more on the drive, which has %s free", l->pkg, a, b);
        rc = -ENOSPC;
        goto out;
    }
    if (nneed) {
        char a[24];
        upd_mb(bytes, a, sizeof a);
        ksnprintf(line, sizeof line, "%s: %d of its %d files and links come from the update server (%s)", l->pkg, nneed, l->n, a);
        upd_say(c, line);
    }
    if (nneed && !c->url[0] && (rc = upd_feed_url(c))) goto out;
    /* 3. the missing and changed ones */
    int fi0 = c->fi;
    c->fi = 0;                            /* fetch_blob's own progress is for the update's files */
    for (int i = 0; i < l->n && !rc; i++) {
        struct tent *e = &l->e[i];
        if (!need[i]) continue;
        ksnprintf(full, VFS_PATH_MAX, "%s/%s", l->root, e->path);
        t_stage(x, "Getting the files of", l, ++done, nneed);
        if ((rc = upd_mkparent(full))) {
            ksnprintf(c->why, sizeof c->why, "cannot make a folder in %s (%s)", l->root, kstrerror(rc));
            break;
        }
        if (e->kind == 'l') {
            struct vfs_stat sb;
            if (!vfs_lstat(full, &sb)) vfs_unlink(full);
            rc = (int)dv_syscall(NR_symlink, (long)e->target, (long)full, 0, 0, 0, 0);
            if (rc == -ENOSYS) rc = vfs_symlink(e->target, full);          /* a linux.ko without it: update.ko makes it */
            if (rc) ksnprintf(c->why, sizeof c->why, "cannot make a link in %s (%s)", l->root, kstrerror(rc));
            else x->linked++;
            continue;
        }
        const char *sl = strrchr(full, '/');
        ksnprintf(part, VFS_PATH_MAX, "%.*s/.dvtree-%.16s.part", (int)(sl - full), full, e->sha);
        ksnprintf(tmp, VFS_PATH_MAX, "%.*s/.dvtree-%.16s.new", (int)(sl - full), full, e->sha);
        if (!e->size && !strcmp(e->sha, EMPTY_SHA)) rc = vfs_write_all(tmp, "", 0);
        else if ((rc = upd_fetch_to(c, l->pkg, e->sha, e->size, part, tmp)) && !c->why[0])
            ksnprintf(c->why, sizeof c->why, "a file of %s did not come (%s)", l->pkg, kstrerror(rc));
        if (!rc && (rc = vfs_chmod(tmp, e->mode)))
            ksnprintf(c->why, sizeof c->why, "cannot set a file's mode in %s (%s)", l->root, kstrerror(rc));
        if (!rc) t_utime(tmp, e->mtime);
        if (!rc && (rc = vfs_rename(tmp, full)))
            ksnprintf(c->why, sizeof c->why, "cannot write a file of %s (%s)", l->root, kstrerror(rc));
        if (rc) {
            vfs_unlink(tmp);
            vfs_unlink(part);
            ksnprintf(line, sizeof line, "%s: %s did not come", l->pkg, full);
            upd_say(c, line);
            break;
        }
        x->fetched++;
        x->fbytes += e->size;
    }
    c->fi = fi0;
    if (rc) goto out;
    /* 4. what the copy names and no installed list does */
    for (int i = 0; old && !x->keep && i < old->n; i++) {
        struct tent *o = &old->e[i];
        int named = (!strcmp(old->root, l->root) && tl_find(l, o->path)) || named_elsewhere(x, l, old->root, o->path);
        if (!named) t_remove(x, old->root, o->path, full);
    }
    /* 5. brought in whole: the copy and its SHA-256 say so */
    rc = vfs_mkdir_p(T_DONE, 0755);
    if (!rc) {
        ksnprintf(full, VFS_PATH_MAX, T_DONE "/%s.tree", l->name);
        rc = upd_copy_file(l->file, full);
    }
    if (!rc) {
        ksnprintf(full, VFS_PATH_MAX, T_DONE "/%s.ok", l->name);
        ksnprintf(t, sizeof t, "%s\n%s\n", l->sha, l->pkg);
        rc = vfs_write_all(full, t, strlen(t));
    }
    if (rc) ksnprintf(c->why, sizeof c->why, "cannot write down that %s is complete (%s)", l->pkg, kstrerror(rc));
out:
    if (!rc || x->fetched > f0 || x->adopted > a0) {
        char a[24];
        upd_mb(x->fbytes - b0, a, sizeof a);
        klog(rc ? KLOG_WARN : KLOG_NOTICE, "pkg: tree %s: %d files and links in %s: %d taken over, %d fetched (%s), %d links made, "
             "%d removed, %d set to the list's mode or time%s", l->pkg, l->n, l->root, x->adopted - a0, x->fetched - f0, a,
             x->linked - k0, x->removed - r0, x->fixed - x0, rc ? "; not complete yet" : "");
        ksnprintf(line, sizeof line, "%s: %d files in %s, %d were there already, %d came (%s)%s", l->pkg, l->n, l->root,
                  l->n - nneed, x->fetched - f0, a, rc ? "; not complete yet" : "");
        upd_say(c, line);
    }
    kmfree(need);
    kmfree(part);
    kmfree(tmp);
    kmfree(full);
    return rc;
}

/* what <name>.ok says: the list's SHA-256 (or ""), and its package (pkg may be 0; "" when it does not say) */
static void t_done_sha(const char *name, char out[65], char *pkg, size_t pcap)
{
    char f[160];
    void *d = 0;
    size_t n = 0;
    struct vfs_stat sb;
    out[0] = 0;
    if (pkg) pkg[0] = 0;
    ksnprintf(f, sizeof f, T_DONE "/%s.tree", name);
    if (vfs_stat(f, &sb)) return;
    ksnprintf(f, sizeof f, T_DONE "/%s.ok", name);
    if (vfs_read_all(f, &d, &n, 256)) return;
    if (n >= 64) {
        memcpy(out, d, 64);
        out[64] = 0;
        if (!upd_is_hex64(out)) out[0] = 0;
    }
    if (pkg && n > 66 && ((char *)d)[64] == '\n') {
        char *p = (char *)d + 65, *e = memchr(p, '\n', n - 65);
        size_t l = e ? (size_t)(e - p) : n - 65;
        if (l < pcap) {
            memcpy(pkg, p, l);
            pkg[l] = 0;
        }
    }
    kmfree(d);
}

/* the name of a list: its file's name without ".tree" */
static int t_name(const char *file, char *out, size_t cap)
{
    const char *b = strrchr(file, '/');
    size_t l;
    b = b ? b + 1 : file;
    l = strlen(b);
    if (l < 6 || l - 5 >= cap || strcmp(b + l - 5, ".tree")) return -EINVAL;
    memcpy(out, b, l - 5);
    out[l - 5] = 0;
    for (const char *s = out; *s; s++)
        if (!k_isalnum(*s) && *s != '-' && *s != '_' && *s != '.' && *s != '+') return -EINVAL;
    return out[0] == '.' ? -EINVAL : 0;
}

int pkg_trees_sync(struct uctx *c, const struct pkg_tree *want, int nwant, char (*drop)[48], int ndrop)
{
    struct tctx x;
    struct upd_status *st = upd_sp();
    char why[200], first[200], name[48], have[65], f[200], *names = 0, *buf = 0;
    int rc = 0, work = 0, ndone;
    memset(&x, 0, sizeof x);
    x.c = c;
    first[0] = 0;
    /* 0. the fast way: each installed list is the one brought in last, and no copy is left whose package went */
    for (int i = 0; i < nwant && !work; i++) {
        if (t_name(want[i].list, name, sizeof name)) continue;
        t_done_sha(name, have, 0, 0);
        work = want[i].check || strcmp(have, want[i].sha);
    }
    ndone = upd_dir_names(T_DONE, &names);
    for (int k = 0, at = 0; k < ndone && !work; k++, at += (int)strlen(names + at) + 1) {
        const char *s = names + at;
        size_t l = strlen(s);
        int listed = 0;
        if (l < 6 || strcmp(s + l - 5, ".tree")) continue;
        for (int i = 0; i < nwant && !listed; i++)
            listed = !t_name(want[i].list, name, sizeof name) && strlen(name) == l - 5 && !strncmp(name, s, l - 5);
        work = !listed;
    }
    if (!work) {
        kmfree(names);
        return 0;
    }
    int st0 = st->state, pct0 = st->pct;
    char stage0[96];
    strlcpy(stage0, st->stage, sizeof stage0);
    buf = kmalloc(VFS_PATH_MAX);
    x.all = kcalloc((size_t)nwant + 1, sizeof *x.all);
    if (!buf || !x.all) {
        strlcpy(first, "out of memory", sizeof first);
        rc = -ENOMEM;
        goto out;
    }
    /* 1. every installed list, read and checked against its package; two lists may not name the same file */
    for (int i = 0; i < nwant; i++) {
        struct tlist *l = &x.all[x.nall];
        memset(l, 0, sizeof *l);
        if (t_name(want[i].list, l->name, sizeof l->name)) continue;
        strlcpy(l->pkg, want[i].pkg, sizeof l->pkg);
        strlcpy(l->file, want[i].list, sizeof l->file);
        l->check = want[i].check;
        int r = tl_load(l, want[i].list, want[i].sha, why, sizeof why);
        for (int k = 0; !r && k < l->n; k++)
            if (named_elsewhere(&x, l, l->root, l->e[k].path)) {
                ksnprintf(why, sizeof why, "%s and another package name the same file in %s", l->pkg, l->root);
                tl_free(l);
                r = -EEXIST;
            }
        if (r) {
            klog(KLOG_ERR, "pkg: FAILED tree %s: %s", want[i].pkg, why);
            if (!rc) strlcpy(first, why, sizeof first);
            rc = rc ? rc : r;
            x.keep = 1;                   /* its files are not known now: nothing goes */
            continue;
        }
        x.nall++;
    }
    /* 2. each list that is not the one brought in last */
    for (int i = 0; i < x.nall; i++) {
        struct tlist *l = &x.all[i], old;
        t_done_sha(l->name, have, 0, 0);
        if (!l->check && !strcmp(have, l->sha)) continue;
        memset(&old, 0, sizeof old);
        strlcpy(old.name, l->name, sizeof old.name);
        ksnprintf(f, sizeof f, T_DONE "/%s.tree", l->name);
        int had = !l->check && !tl_load(&old, f, 0, why, sizeof why);
        ksnprintf(f, sizeof f, T_DONE "/%s.ok", l->name);
        vfs_unlink(f);                    /* not complete until it is */
        c->why[0] = 0;
        int r = t_bring(&x, l, had ? &old : 0);
        tl_free(&old);
        if (r) {
            klog(KLOG_ERR, "pkg: FAILED tree %s: %s", l->pkg, c->why);
            if (!rc) strlcpy(first, c->why, sizeof first);
            rc = rc ? rc : r;
        }
    }
    /* 3. copies whose package went.  `pkg remove` named it (drop): its files go, but for what an installed list names.  It left
     * with an update or a going back: its files stay, unowned.  A list that is still on the drive keeps its files and its copy:
     * its package is there, only its entry in the database could not be read this time */
    for (int k = 0, at = 0; k < ndone && !x.keep; k++, at += (int)strlen(names + at) + 1) {
        const char *s = names + at;
        size_t l = strlen(s);
        int listed = 0;
        struct vfs_stat sb;
        if (l < 6 || l - 5 >= sizeof name || strcmp(s + l - 5, ".tree")) continue;
        memcpy(name, s, l - 5);
        name[l - 5] = 0;
        for (int i = 0; i < nwant && !listed; i++) {
            char n2[48];
            listed = !t_name(want[i].list, n2, sizeof n2) && !strcmp(n2, name);
        }
        ksnprintf(f, sizeof f, PKG_TREES "%s.tree", name);
        if (listed || !vfs_lstat(f, &sb)) continue;
        struct tlist old;
        int gone = 0;
        memset(&old, 0, sizeof old);
        strlcpy(old.name, name, sizeof old.name);
        t_done_sha(name, have, old.pkg, sizeof old.pkg);
        if (!old.pkg[0]) strlcpy(old.pkg, name, sizeof old.pkg);
        for (int i = 0; i < ndrop && !gone; i++) gone = !strcmp(drop[i], old.pkg);
        ksnprintf(f, sizeof f, T_DONE "/%s.tree", name);
        if (!tl_load(&old, f, 0, why, sizeof why)) {
            int r0 = x.removed;
            for (int i = 0; gone && i < old.n; i++)
                if (!named_elsewhere(&x, 0, old.root, old.e[i].path)) t_remove(&x, old.root, old.e[i].path, buf);
            if (gone) klog(KLOG_NOTICE, "pkg: tree %s: removed with its package: %d files and links from %s", old.pkg, x.removed - r0, old.root);
            else klog(KLOG_NOTICE, "pkg: tree %s: its package left with the update; its %d files and links stay in %s, owned by none",
                      old.pkg, old.n, old.root);
            tl_free(&old);
        }
        vfs_unlink(f);
        ksnprintf(f, sizeof f, T_DONE "/%s.ok", name);
        vfs_unlink(f);
    }
out:
    for (int i = 0; i < x.nall; i++) tl_free(&x.all[i]);
    kmfree(x.all);
    kmfree(buf);
    kmfree(names);
    if (rc) strlcpy(c->why, first, sizeof c->why);
    st->state = st0;                      /* the run's own last words stay */
    st->pct = pct0;
    strlcpy(st->stage, stage0, sizeof st->stage);
    upd_bump();
    return rc;
}
