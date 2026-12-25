/* rngdev.c -- /dev/random, /dev/urandom and the "rng"
 * self-test, tls_test.c.  The TLS client left the kernel (the
 * updater, the Browser, curl and wget are ring-3 programs with their own copy
 * of tls.c); the DRBG (rng.c) stays for getrandom, the network, XFS and ELF. */
#include "crypto.h"
#include "rng.h"
#include "debug.h"
#include "vfs.h"

/* ----------------------------------------------------- the device files */
static ssize_t dev_rng_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)ctx;
    (void)off;
    (void)flags;
    if (n > 1024 * 1024)
        n = 1024 * 1024;
    rng_bytes(buf, n);
    return (ssize_t)n;
}

static ssize_t dev_rng_write(void *ctx, const void *buf, size_t n, uint64_t off, int flags)
{
    (void)ctx;
    (void)off;
    (void)flags;
    rng_add_entropy(buf, n);           /* mixed in, never trusted alone */
    return (ssize_t)n;
}

static const struct vfs_node_ops dev_rng_ops = {
    .read = dev_rng_read,
    .write = dev_rng_write,
};

/* ------------------------------------------------------ replay engine */
static int st_rng(void)
{
    const size_t total = 1024 * 1024;
    uint32_t *count = (uint32_t *)kzalloc(256 * sizeof(uint32_t));
    uint8_t *buf = (uint8_t *)kmalloc(65536), first[16], a[64], b[64];
    uint64_t sum = 0;
    int ok = 1;
    char hex[40];
    vfs_file *f;
    int err = 0;
    if (!count || !buf) {
        kmfree(count);
        kmfree(buf);
        return -ENOMEM;
    }
    rng_bytes(first, sizeof first);
    for (int i = 0; i < 16; i++)
        ksnprintf(hex + 2 * i, 3, "%02x", first[i]);
    klog(KLOG_INFO, "rng: source %s (hw %d), first output %s", rng_source(), rng_hw(), hex);
    for (size_t done = 0; done < total; done += 65536) {
        rng_bytes(buf, 65536);
        for (size_t i = 0; i < 65536; i++)
            count[buf[i]]++;
    }
    for (int i = 0; i < 256; i++) {
        int64_t d = (int64_t)count[i] - (int64_t)(total / 256);
        sum += (uint64_t)(d * d);
    }
    /* chi-square = sum / 4096 with 255 degrees of freedom; p > 0.001 <=> chi2 < 330.52 */
    {
        uint64_t chi100 = sum * 100 / (total / 256);
        int pass = sum < 1353800;                /* 330.52 * 4096 */
        klog(KLOG_INFO, "rng: 1 MiB chi-square %u.%02u (255 df, p > 0.001 needs < 330.52) %s",
             (unsigned)(chi100 / 100), (unsigned)(chi100 % 100), pass ? "ok" : "FAIL");
        if (!pass)
            ok = 0;
    }
    kmfree(count);
    kmfree(buf);
    /* the device files */
    for (int d = 0; d < 2; d++) {
        const char *path = d ? "/dev/random" : "/dev/urandom";
        ssize_t n1 = -1, n2 = -1;
        f = vfs_open(path, O_RDONLY, 0, &err);
        if (f) {
            n1 = vfs_read(f, a, sizeof a);
            n2 = vfs_read(f, b, sizeof b);
            vfs_close(f);
        }
        if (n1 != (ssize_t)sizeof a || n2 != (ssize_t)sizeof b || !memcmp(a, b, sizeof a)) {
            klog(KLOG_INFO, "rng: %s read failed (%s)", path, f ? "short or repeated" : kstrerror(err));
            ok = 0;
        } else {
            for (int i = 0; i < 8; i++)
                ksnprintf(hex + 2 * i, 3, "%02x", a[i]);
            klog(KLOG_INFO, "rng: %s read 2 x %u bytes ok (%s...)", path, (unsigned)sizeof a, hex);
        }
    }
    return ok ? 0 : -1;
}

void rng_dev_init(void)
{
    rng_init();
    vfs_synth_node("/dev/random", S_IFCHR | 0666, (1 << 8) | 8, &dev_rng_ops, 0);
    vfs_synth_node("/dev/urandom", S_IFCHR | 0666, (1 << 8) | 9, &dev_rng_ops, 0);
    debug_selftest_register("rng", st_rng);
}
