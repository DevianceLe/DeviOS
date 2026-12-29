/* apk_want.c -- a DeviOS package's "depends = ... apk:NAME" (pkg.c): once it is in, NAME goes into /etc/apk/world and
 * there is A_PENDING; the daemon's worker (user/software/sw_progs.c) then does an APK_FIX, tried again until it works.
 * Of the catalog this is all that Recovery needs (mk/recovery.mk): it has this file and no apk.c. */
#include "apk_int.h"
#include "debug.h"

void apk_want(const char *name)
{
    static const char tmp[] = A_WORLD ".want.tmp";
    size_t l = strlen(name), n = 0;
    void *d = 0;
    if (!l || l > 120 || name[0] == '-' || strchr(name, '/') || strchr(name, ' ') || strchr(name, '\n')) {
        klog(KLOG_WARN, "apk: apk:%s is not a package name", name);
        return;
    }
    if (vfs_read_all(A_WORLD, &d, &n, 1u << 20)) { d = 0; n = 0; }
    int has = 0;
    for (const char *s = d; s && *s && !has; ) {
        size_t k = 0;
        while (s[k] && s[k] != '\n' && s[k] != ' ') k++;
        has = k == l && !memcmp(s, name, l);
        s += k + (s[k] != 0);
    }
    if (!has) {
        char *b = kmalloc(n + l + 3);
        if (b) {
            if (n) memcpy(b, d, n);
            if (n && b[n - 1] != '\n') b[n++] = '\n';
            memcpy(b + n, name, l);
            b[n + l] = '\n';
            vfs_mkdir_p("/etc/apk", 0755);
            int rc = vfs_write_all(tmp, b, n + l + 1);
            if (!rc) rc = vfs_rename(tmp, A_WORLD);
            if (rc) klog(KLOG_WARN, "apk: can't write %s (%s)", A_WORLD, kstrerror(rc));
        }
        kmfree(b);
    }
    kmfree(d);
    vfs_mkdir_p(A_ROOT, 0755);
    vfs_write_all(A_PENDING, "1\n", 2);
    klog(KLOG_NOTICE, "apk: %s wanted by a DeviOS package", name);
}

int apk_wanted(void)
{
    struct vfs_stat st;
    return !vfs_stat(A_PENDING, &st);
}

/* without apk.c there is no command and nothing to look after */
__attribute__((weak)) void apk_init(void) {}
/* nor any Alpine package to own a file (pkg verify --strays) */
__attribute__((weak)) int apk_inst_owns(const char *const *paths, int n, uint8_t *hit) { (void)paths; (void)n; (void)hit; return 0; }
