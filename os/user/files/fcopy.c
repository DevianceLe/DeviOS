/* fcopy.c -- Files' copy engine (files-copy): runs on Files' worker thread.  A file goes over in pieces of
 * the job's buffer (4 MiB), never whole in memory, so a file of any size copies (the system's 8 GB /swapfile too).  A
 * sparse original (fewer blocks than its size: a virtual machine's disk) stays sparse: its zero pieces of 64 KiB become
 * a hole, as the terminal's cp does (user/term/cmd_file.c).  A cancel stops after the piece it is on; a cancel or an
 * error removes what the job made (the half file, a folder it began), and a move removes the originals only once the
 * whole copy is there.  Only system calls: the PC's test builds this file over libc. */
#include "fcopy.h"
#include "dvsys.h"
#ifdef FC_HOST
#include <errno.h>
#include <string.h>
#include <fcntl.h>
#else
#include "klib.h"
#include "vfs.h"
#endif

#define FC_HOLE 65536u
#define NR_lseek 8
#define NR_fsync 74
#define NR_rmdir 84
#define NR_symlink 88
#define NR_readlink 89

int fc_join(char *out, const char *root, const char *rel)
{
    size_t a = strlen(root), b = strlen(rel);
    if (a + 1 + b + 1 > FC_PATH) return -ENAMETOOLONG;
    memcpy(out, root, a);
    if (b) {
        if (!a || out[a - 1] != '/') out[a++] = '/';
        memcpy(out + a, rel, b);
        a += b;
    }
    out[a] = 0;
    return 0;
}

static int all_zero(const char *b, size_t n)
{
    const uint64_t *q = (const uint64_t *)b;
    for (size_t i = 0; i < n / 8; i++) if (q[i]) return 0;
    for (size_t i = n / 8 * 8; i < n; i++) if (b[i]) return 0;
    return 1;
}

static int write_all(int fd, const char *b, size_t n)
{
    for (size_t k = 0; k < n; ) {                   /* a full disk takes a part, and says so only at the next try */
        long w = dv_write(fd, b + k, n - k);
        if (w > 0) k += (size_t)w;
        else return w ? (int)w : -ENOSPC;
    }
    return 0;
}

static void tick(struct fc_job *j)
{
    uint64_t now = dv_mono_ns();
    if (j->tick && now - j->last_ns >= 250000000ull) { j->last_ns = now; j->tick(j); }
}

/* src to dst (made here: excl = it must not exist yet).  0, -ECANCELED or -errno with j->where; dst is gone after a failure */
int fc_copy_file(const char *src, const char *dst, const struct fc_item *it, int excl, struct fc_job *j)
{
    int in = dv_open(src, O_RDONLY | DV_O_CLOEXEC, 0);
    if (in < 0) { j->where = FC_W_READ; return in; }
    int out = dv_open(dst, O_WRONLY | O_CREAT | (excl ? O_EXCL : O_TRUNC) | DV_O_CLOEXEC, (int)(it->mode & 0777) | 0600);
    if (out < 0) { dv_close(in); j->where = FC_W_WRITE; return out; }
    int e = 0, sparse = it->blocks * 512 < it->size;
    uint64_t hole = 0;
    while (!e) {
        if (__atomic_load_n(&j->cancel, __ATOMIC_ACQUIRE)) { e = -ECANCELED; break; }
        long r = dv_read(in, j->buf, j->cap);
        if (r < 0) { e = (int)r; j->where = FC_W_READ; break; }
        if (!r) break;
        for (size_t k = 0; k < (size_t)r && !e; ) {
            size_t n = (size_t)r - k < FC_HOLE ? (size_t)r - k : FC_HOLE;
            if (sparse && all_zero(j->buf + k, n)) { hole += n; k += n; continue; }
            if (hole) {
                long s = dv_syscall(NR_lseek, out, (long)hole, 1, 0, 0, 0);       /* SEEK_CUR: a hole in the copy */
                if (s < 0) { e = (int)s; j->where = FC_W_WRITE; break; }
                hole = 0;
            }
            e = write_all(out, j->buf + k, n);
            if (e) j->where = FC_W_WRITE;
            k += n;
        }
        j->done += (uint64_t)r;
        tick(j);
    }
    if (!e && hole) {                               /* it ends in zeros: its last byte is written, so the size is right */
        long s = dv_syscall(NR_lseek, out, (long)hole - 1, 1, 0, 0, 0);
        e = s < 0 ? (int)s : write_all(out, "", 1);
        if (e) j->where = FC_W_WRITE;
    }
    if (!e) {                                       /* on the drive before it counts as copied (a stick may come out next) */
        long s = dv_syscall(NR_fsync, out, 0, 0, 0, 0, 0);
        if (s == -EIO || s == -ENOSPC) { e = (int)s; j->where = FC_W_WRITE; }
    }
    dv_close(in);
    int c = dv_close(out);
    if (!e && c < 0) { e = c; j->where = FC_W_WRITE; }
    if (e) dv_unlink(dst);
    return e;
}

/* what the job made (items marked made), from the last: a cancel or an error leaves nothing of it behind */
static void undo(struct fc_job *j)
{
    char d[FC_PATH];
    for (int i = j->nitems - 1; i >= 0; i--) {
        if (!j->items[i].made || fc_join(d, i == 0 && j->tmp[0] ? j->tmp : j->dst, j->items[i].rel)) continue;
        if (j->items[i].kind == FC_DIR) dv_syscall(NR_rmdir, (long)d, 0, 0, 0, 0, 0);
        else dv_unlink(d);
        j->items[i].made = 0;
    }
}

int fc_run(struct fc_job *j)
{
    char s[FC_PATH], d[FC_PATH], l[FC_PATH];
    int e = 0;
    j->t0_ns = j->last_ns = dv_mono_ns();
    for (int i = 0; i < j->nitems; i++) {
        struct fc_item *it = &j->items[i];
        j->cur = i;
        if (__atomic_load_n(&j->cancel, __ATOMIC_ACQUIRE)) { e = -ECANCELED; break; }
        if (fc_join(s, j->src, it->rel)) { e = -ENAMETOOLONG; j->where = FC_W_READ; break; }
        if (fc_join(d, i == 0 && j->tmp[0] ? j->tmp : j->dst, it->rel)) { e = -ENAMETOOLONG; j->where = FC_W_WRITE; break; }
        if (it->kind == FC_DIR) {
            e = dv_mkdir(d, (int)(it->mode & 0777) | 0700);
            if (e) { j->where = FC_W_WRITE; break; }
        } else if (it->kind == FC_LINK) {
            long n = dv_syscall(NR_readlink, (long)s, (long)l, sizeof l - 1, 0, 0, 0);
            if (n >= 0) { l[n] = 0; n = dv_syscall(NR_symlink, (long)l, (long)d, 0, 0, 0, 0); }
            if (n < 0) { j->skipped++; continue; }
        } else {
            e = fc_copy_file(s, d, it, !(i == 0 && j->tmp[0]), j);
            if (e) break;
        }
        it->made = 1;
        tick(j);
    }
    if (!e && j->tmp[0]) {                          /* Replace: the old file goes only now that the new one is whole */
        int u = dv_unlink(j->dst);
        e = u && u != -ENOENT ? u : dv_rename(j->tmp, j->dst);
        if (e) j->where = FC_W_WRITE;
    }
    if (e) undo(j);
    else if (j->move) {
        for (int k = j->nitems - 1; k >= 0; k--) {  /* the originals, the deepest first; what was not copied stays */
            long r = -1;
            if (j->items[k].made && !fc_join(s, j->src, j->items[k].rel))
                r = j->items[k].kind == FC_DIR ? dv_syscall(NR_rmdir, (long)s, 0, 0, 0, 0, 0) : dv_unlink(s);
            if (r < 0) j->kept++;
        }
    }
    j->err = e;
    return e;
}
