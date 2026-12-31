/* smbd_fs.c -- dv-smbd's files (smbd.h): every part walked here, symlinks included, and the real path checked; no "..", no symlink out of
 * the root, only plain files and folders; what is opened is the real path with O_NOFOLLOW.  Nothing here writes. */
#include "smbd.h"

#define ST_ACCESS_DENIED        0xC0000022u
#define ST_OBJECT_NAME_INVALID  0xC0000033u
#define ST_OBJECT_NAME_NOT_FOUND 0xC0000034u
#define ST_OBJECT_PATH_NOT_FOUND 0xC000003Au
#define ST_FILE_IS_A_DIRECTORY  0xC00000BAu
#define ST_TOO_MANY_OPENED      0xC000011Fu
#define ST_NO_MEMORY            0xC000009Au
#define ST_IO_DEVICE_ERROR      0xC0000185u
#define ST_NOT_A_DIRECTORY      0xC0000103u

uint32_t smbd_status_of(long e)
{
    switch (e) {
    case 0: return 0;
    case -ENOENT: case -ELOOP: return ST_OBJECT_NAME_NOT_FOUND;
    case -ENOTDIR: return ST_NOT_A_DIRECTORY;
    case -EACCES: case -EPERM: case -EROFS: return ST_ACCESS_DENIED;
    case -ENAMETOOLONG: case -EINVAL: return ST_OBJECT_NAME_INVALID;
    case -EISDIR: return ST_FILE_IS_A_DIRECTORY;
    case -EMFILE: case -ENFILE: return ST_TOO_MANY_OPENED;
    case -ENOMEM: return ST_NO_MEMORY;
    default: return ST_IO_DEVICE_ERROR;
    }
}

/* ------------------------------------------------------------ names */
uint32_t smbd_path_utf8(const uint8_t *p, size_t n, char *out, size_t cap)
{
    size_t o = 0;
    for (size_t i = 0; i + 1 < n; i += 2) {
        uint32_t u = (uint32_t)p[i] | (uint32_t)p[i + 1] << 8;
        if (u >= 0xD800 && u < 0xDC00) {
            if (i + 3 >= n) return ST_OBJECT_NAME_INVALID;
            uint32_t l = (uint32_t)p[i + 2] | (uint32_t)p[i + 3] << 8;
            if (l < 0xDC00 || l >= 0xE000) return ST_OBJECT_NAME_INVALID;
            u = 0x10000 + ((u - 0xD800) << 10) + (l - 0xDC00);
            i += 2;
        } else if (u >= 0xDC00 && u < 0xE000) return ST_OBJECT_NAME_INVALID;
        if (!u) return ST_OBJECT_NAME_INVALID;
        if (u == '\\') u = '/';
        char b[4];
        int k = utf8_encode(u, b);
        if (k <= 0 || o + (size_t)k + 1 >= cap) return ST_OBJECT_NAME_INVALID;
        memcpy(out + o, b, (size_t)k);
        o += (size_t)k;
    }
    out[o] = 0;
    /* a stream's name: only the file's own data ("name::$DATA") is there */
    if (o >= 7 && !strcasecmp(out + o - 7, "::$DATA")) out[o -= 7] = 0;
    /* the parts: no "." or "..", nothing empty in the middle; leading and trailing '/' go */
    char *s = out, *w = out;
    while (*s) {
        while (*s == '/') s++;
        if (!*s) break;
        char *e = s;
        while (*e && *e != '/') e++;
        size_t l = (size_t)(e - s);
        if ((l == 1 && s[0] == '.') || (l == 2 && s[0] == '.' && s[1] == '.')) return ST_OBJECT_NAME_INVALID;
        if (w != out) *w++ = '/';
        memmove(w, s, l);
        w += l;
        s = e;
    }
    *w = 0;
    return 0;
}
static int under(const char *p, const char *dir)    /* dir itself or inside it */
{
    size_t n = strlen(dir);
    return !strncmp(p, dir, n) && (p[n] == '/' || !p[n]);
}
static long sys_lstat(const char *p, struct lstat_ *st) { return dv_syscall(NR_lstat, (long)p, (long)st, 0, 0, 0, 0); }

uint32_t smbd_resolve(const struct share *s, const char *rel, char *res)
{
    char *work = kmalloc(3 * VFS_PATH_MAX), *tmp = work + VFS_PATH_MAX, *link = tmp + VFS_PATH_MAX;
    uint32_t st = 0;
    int hops = 0;
    if (!work) return ST_NO_MEMORY;
    size_t n = strlen(s->root);
    memcpy(res, s->root, n + 1);
    if (strlcpy(work, rel, VFS_PATH_MAX) >= VFS_PATH_MAX) { kmfree(work); return ST_OBJECT_NAME_INVALID; }
    const char *p = work;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *e = p, *rest;
        while (*e && *e != '/') e++;
        size_t l = (size_t)(e - p), was = n;
        for (rest = e; *rest == '/'; rest++) { }
        if (l == 1 && p[0] == '.') { p = e; continue; }
        if (l == 2 && p[0] == '.' && p[1] == '.') {                 /* only from a symlink's target: the real path so far is textual */
            while (n && res[n - 1] != '/') n--;
            if (n) n--;
            res[n] = 0;
            p = e;
            continue;
        }
        if (n + 1 + l >= VFS_PATH_MAX) { st = ST_OBJECT_NAME_INVALID; break; }
        res[n++] = '/';
        memcpy(res + n, p, l);
        n += l;
        res[n] = 0;
        struct lstat_ ls;
        long r = sys_lstat(res, &ls);
        if (r) { st = r == -ENOENT && *rest ? ST_OBJECT_PATH_NOT_FOUND : smbd_status_of(r); break; }
        if ((ls.mode & S_IFMT) == S_IFLNK) {
            if (++hops > 40) { st = ST_OBJECT_NAME_NOT_FOUND; break; }
            long k = dv_syscall(NR_readlink, (long)res, (long)link, VFS_PATH_MAX - 1, 0, 0, 0);
            if (k <= 0) { st = ST_OBJECT_NAME_NOT_FOUND; break; }
            link[k] = 0;
            if ((size_t)k + 1 + strlen(e) >= VFS_PATH_MAX) { st = ST_OBJECT_NAME_INVALID; break; }
            ksnprintf(tmp, VFS_PATH_MAX, "%s/%s", link, e);
            memcpy(work, tmp, VFS_PATH_MAX);
            p = work;
            n = link[0] == '/' ? 0 : was;                           /* an absolute target starts again at "/", the check comes at the end */
            res[n] = 0;
            continue;
        }
        if (*rest && (ls.mode & S_IFMT) != S_IFDIR) { st = ST_OBJECT_PATH_NOT_FOUND; break; }
        p = e;
    }
    if (!st && !n) { res[0] = '/'; res[1] = 0; }
    if (!st && !under(res, s->root)) st = ST_ACCESS_DENIED;        /* out of the share: refused, whatever it is */
    kmfree(work);
    return st;
}

/* ------------------------------------------------------------ attributes */
static int fill(const struct lstat_ *l, struct fsinfo *fi)
{
    uint32_t t = l->mode & S_IFMT;
    if (t != S_IFREG && t != S_IFDIR) return -EPERM;
    memset(fi, 0, sizeof *fi);
    fi->dir = t == S_IFDIR;
    fi->ino = l->ino;
    fi->size = fi->dir ? 0 : (uint64_t)l->size;
    fi->alloc = fi->dir ? 0 : (uint64_t)l->blocks * 512;
    fi->nlink = l->nlink;
    fi->mtime = ft_of(l->mtime, l->mtime_ns);
    fi->atime = ft_of(l->atime, l->atime_ns);
    fi->chtime = ft_of(l->ctime, l->ctime_ns);
    fi->ctime = fi->mtime < fi->chtime ? fi->mtime : fi->chtime;    /* Linux keeps no creation time here: the older of the two */
    fi->attrs = fi->dir ? FA_DIRECTORY : FA_READONLY;
    return 0;
}
int smbd_stat_fd(int fd, struct fsinfo *fi)
{
    struct lstat_ l;
    long r = dv_syscall(NR_fstat, fd, (long)&l, 0, 0, 0, 0);
    return r ? (int)r : fill(&l, fi);
}
int smbd_stat_path(const char *real, struct fsinfo *fi)
{
    struct lstat_ l;
    long r = sys_lstat(real, &l);
    return r ? (int)r : fill(&l, fi);
}

size_t smbd_utf16(uint8_t *o, size_t cap, const char *s)
{
    size_t n = 0, len = strlen(s), i = 0;
    while (i < len) {
        uint32_t u;
        int k = utf8_decode(s + i, len - i, &u);
        if (k <= 0) return 0;
        i += (size_t)k;
        if (u >= 0x10000) {
            if (n + 4 > cap) return 0;
            u -= 0x10000;
            put_le16(o + n, (uint16_t)(0xD800 | (u >> 10)));
            put_le16(o + n + 2, (uint16_t)(0xDC00 | (u & 0x3FF)));
            n += 4;
        } else {
            if (n + 2 > cap) return 0;
            put_le16(o + n, (uint16_t)u);
            n += 2;
        }
    }
    return n;
}

/* '*' any run, '?' one; DOS's '<' as '*', '>' as '?' or nothing, '"' as '.' or the end (MS-FSA's wildcards, near enough) */
int smbd_match(const char *p, const char *s)
{
    while (*p) {
        char c = *p;
        if (c == '*' || c == '<') {
            while (*p == '*' || *p == '<') p++;
            if (!*p) return 1;
            for (; *s; s++) if (smbd_match(p, s)) return 1;
            return smbd_match(p, s);
        }
        if (c == '>') { if (*s && *s != '.' && smbd_match(p + 1, s + 1)) return 1; p++; continue; }
        if (c == '"') { if (*s == '.') s++; else if (*s) return 0; p++; continue; }
        if (!*s) return 0;
        if (c != '?' && k_tolower((unsigned char)c) != k_tolower((unsigned char)*s)) return 0;
        p++; s++;
    }
    return !*s;
}

/* ------------------------------------------------------------ folders */
static int dir_add(struct dirlist *d, const char *name, size_t l)
{
    if (d->n == d->cap) {
        uint32_t c = d->cap ? d->cap * 2 : 64;
        uint32_t *o = krealloc(d->off, c * sizeof *o);
        if (!o) return -ENOMEM;
        d->off = o;
        d->cap = c;
    }
    if (d->bytes + l + 1 > d->bcap) {
        uint32_t c = d->bcap ? d->bcap * 2 : 4096;
        while (c < d->bytes + l + 1) c *= 2;
        char *nb = krealloc(d->buf, c);
        if (!nb) return -ENOMEM;
        d->buf = nb;
        d->bcap = c;
    }
    char *b = d->buf;
    memcpy(b + d->bytes, name, l);
    b[d->bytes + l] = 0;
    d->off[d->n++] = d->bytes;
    d->bytes += (uint32_t)(l + 1);
    return 0;
}
void smbd_dir_free(struct dirlist *d)
{
    kmfree(d->buf);
    kmfree(d->off);
    memset(d, 0, sizeof *d);
}
int smbd_dir_read(int fd, struct dirlist *d)
{
    static const int bsz = 32768;
    smbd_dir_free(d);
    char *b = kmalloc((size_t)bsz);
    if (!b) return -ENOMEM;
    int r = dir_add(d, ".", 1);
    if (!r) r = dir_add(d, "..", 2);
    /* getdents64 from the start: the fd is ours alone, so a fresh one for every reading (the caller opens it) */
    while (!r) {
        long k = dv_syscall(NR_getdents64, fd, (long)b, bsz, 0, 0, 0);
        if (k < 0) { r = (int)k; break; }
        if (!k) break;
        for (long at = 0; at < k;) {
            uint16_t rl = (uint16_t)((uint8_t)b[at + 16] | (uint8_t)b[at + 17] << 8);
            const char *nm = b + at + 19;
            if (rl < 20 || at + rl > k) { r = -EIO; break; }
            if (strcmp(nm, ".") && strcmp(nm, "..") && (r = dir_add(d, nm, strnlen(nm, (size_t)rl - 19)))) break;
            at += rl;
        }
    }
    kmfree(b);
    if (r) smbd_dir_free(d);
    return r;
}
int smbd_dir_entry(const struct share *s, const char *real, const char *name, struct fsinfo *fi)
{
    char *path = kmalloc(2 * VFS_PATH_MAX), *res = path + VFS_PATH_MAX;
    int r = 1;
    if (!path) return 1;
    if (!strcmp(name, ".") || (!strcmp(name, "..") && !strcmp(real, s->root))) r = smbd_stat_path(real, fi) ? 1 : 0;
    else if (!strcmp(name, "..")) {
        strlcpy(path, real, VFS_PATH_MAX);
        char *sl = strrchr(path, '/');
        if (sl && sl != path) *sl = 0;
        r = smbd_stat_path(path, fi) ? 1 : 0;
    } else if (ksnprintf(path, VFS_PATH_MAX, "%s/%s", real, name) < VFS_PATH_MAX) {
        struct lstat_ l;
        if (!sys_lstat(path, &l)) {
            if ((l.mode & S_IFMT) != S_IFLNK) r = fill(&l, fi) ? 1 : 0;
            else if (!smbd_resolve(s, path + strlen(s->root) + 1, res)) r = smbd_stat_path(res, fi) ? 1 : 0;   /* only a link that stays inside */
        }
    }
    kmfree(path);
    return r;
}
