/* null and
 * zero (block devices come from blk.c's blk_vfs_ready), and (stage 9) kmsg:
 * a write-only door into the kernel log for ring-3 programs, as on Linux.
 * Each line written becomes one klog line (COM1, the log, dmesg); a
 * leading "<N>" (0-7) is its level, else KLOG_INFO.  The self-build
 * (pkg-build) puts its serial markers there. */
#include "vfs.h"
#include "klib.h"
#include "debug.h"

static ssize_t null_read(void *c, void *b, size_t n, uint64_t o, int f) { (void)c; (void)b; (void)n; (void)o; (void)f; return 0; }
static ssize_t zero_read(void *c, void *b, size_t n, uint64_t o, int f) { (void)c; (void)o; (void)f; memset(b, 0, n); return (ssize_t)n; }
static ssize_t sink(void *c, const void *b, size_t n, uint64_t o, int f) { (void)c; (void)b; (void)o; (void)f; return (ssize_t)n; }
static const struct vfs_node_ops null_ops = { 0, null_read, sink, 0, 0, 0, 0 };
static const struct vfs_node_ops zero_ops = { 0, zero_read, sink, 0, 0, 0, 0 };

static ssize_t kmsg_write(void *c, const void *b, size_t n, uint64_t o, int f)
{
    (void)c; (void)o; (void)f;
    const char *p = b, *end = p + n;
    while (p < end) {
        const char *e = memchr(p, '\n', (size_t)(end - p));
        size_t l = (size_t)((e ? e : end) - p);
        int level = KLOG_INFO;
        if (l >= 3 && p[0] == '<' && p[1] >= '0' && p[1] <= '7' && p[2] == '>') { level = p[1] - '0'; p += 3; l -= 3; }
        if (l > 1000) l = 1000;
        if (l) klog(level, "%.*s", (int)l, p);
        p = e ? e + 1 : end;
    }
    return (ssize_t)n;
}
static const struct vfs_node_ops kmsg_ops = { 0, null_read, kmsg_write, 0, 0, 0, 0 };

void devfs_init(void)
{
    vfs_synth_node("/dev/null", S_IFCHR | 0666, (1 << 8) | 3, &null_ops, 0);
    vfs_synth_node("/dev/zero", S_IFCHR | 0666, (1 << 8) | 5, &zero_ops, 0);
    vfs_synth_node("/dev/kmsg", S_IFCHR | 0622, (1 << 8) | 11, &kmsg_ops, 0);
}
