/* sw_live.c -- an update goes in while the computer runs.
 *
 * The live patcher (kernel/addons/update/livepatch.c) puts changed functions into the core and into loaded add-ons while they work.
 * A release brings its patches in the package core-patch: /boot/core-patch.dvlp for the core (pkg.c, kind_patch), and
 * LIVE_PATCHES/<name>.dvlp for each changed add-on.  For an add-on the updater tries, in this order:
 *   1. the patch.  It is made from one very file, the one the last release had: when another one runs (a release was
 *      skipped) the patcher refuses it, and nothing has changed;
 *   2. a reload: the loader unloads the old one and loads the new file, with its state where the add-on can;
 *   3. nothing more: the new file is there for the next start, and waiting.txt says so.
 * A patch whose changes are partly in code that only runs when the add-on starts is better reloaded (-EXDEV); when the
 * reload is refused, the rest of the change goes in all the same.
 * The boot drivers lie in kernel.bin, not in files of their own, and cannot be reloaded: patch, or the next start. */
#include "sw_live.h"
#include "klib.h"
#include "debug.h"
#include "vfs.h"
#include "livepatch.h"
#include "bootmods.h"
#include "tls.h"

int mod_update_hook(const char *path);           /* sw_kapi.c: the loader takes the new file */

/* is the add-on in the running core (/proc/modules: its name starts the line)?  A release has a patch for every changed one, also
 * for those this computer does not use (install.ko).  1 too when that cannot be read: then the patcher says it */
static int loaded(const char *name)
{
    void *d = 0;
    size_t n = 0, l = strlen(name);
    int is = 0;
    if (vfs_read_all("/proc/modules", &d, &n, 1u << 20) || !d) return 1;
    for (char *s = d, *e; s && s < (char *)d + n; s = e ? e + 1 : 0) {
        e = strchr(s, '\n');
        if (!strncmp(s, name, l) && s[l] == ' ') is = 1;
    }
    kmfree(d);
    return is;
}

static int patch(const char *name, int how, char *why, size_t cap)
{
    char p[96];
    struct vfs_stat st;
    why[0] = 0;
    ksnprintf(p, sizeof p, LIVE_PATCHES "/%s.dvlp", name);
    if (vfs_stat(p, &st)) return -ENOENT;
    if (!loaded(name)) { ksnprintf(why, cap, "it is not in use now"); return -ENOENT; }
    return livepatch_apply_path(p, LP_TRUSTED | LP_NOWAIT | how, why, cap);
}

/* /proc/livepatch: "  <name> <from> -> <to>: ..." a patch, oldest first; from, to: the first 8 digits of the file's
 * SHA-256.  1: the newest patch of name was made from path's file and is out again */
static int unpatch(const char *name, const char *path)
{
    void *d = 0;
    size_t n = 0;
    uint8_t h[32];
    char head[48], from[9] = "", was[9];
    if (vfs_read_all("/proc/livepatch", &d, &n, 1u << 20) || !d) return 0;
    size_t hl = (size_t)ksnprintf(head, sizeof head, "  %s ", name);
    char *s = d;
    for (char *l = s, *e; l && l < s + n; l = e ? e + 1 : 0) {
        e = strchr(l, '\n');
        if (!strncmp(l, head, hl)) strlcpy(from, l + hl, sizeof from);
    }
    kmfree(d);
    d = 0;
    if (!from[0] || vfs_read_all(path, &d, &n, 32u << 20)) return 0;
    sha256(d, n, h);
    kmfree(d);
    ksnprintf(was, sizeof was, "%02x%02x%02x%02x", h[0], h[1], h[2], h[3]);
    if (strcmp(was, from)) return 0;
    int err = 0;
    vfs_file *f = vfs_open("/proc/livepatch", O_RDWR, 0, &err);
    if (!f) return 0;
    ksnprintf(head, sizeof head, "revert %s", name);
    ssize_t r = vfs_write(f, head, strlen(head));
    vfs_close(f);
    return r > 0;
}

/* something of an NVMe drive is mounted.  nvme.ko shows the file systems of another system's drive in /media and takes them away for its exchange: a program that has
 * no file open there at that moment (a bot whose settings lie there) would stand without them, for good when the exchange is refused after that */
static int nvme_mounted(void)
{
    void *d = 0;
    size_t n = 0;
    if (vfs_read_all("/proc/mounts", &d, &n, 1u << 20) || !d) return 1;          /* not known: as if */
    int yes = !strncmp(d, "/dev/nvme", 9) || strstr(d, "\n/dev/nvme") != 0;
    kmfree(d);
    return yes;
}

int sw_live_module(const char *path, const char *what, int back)
{
    char name[40], why[160];
    const char *b = strrchr(path, '/');
    b = b ? b + 1 : path;
    size_t l = strlen(b);
    if (l < 4 || l - 3 >= sizeof name) return -EINVAL;
    memcpy(name, b, l - 3);
    name[l - 3] = 0;
    if (back && unpatch(name, path)) {
        klog(KLOG_NOTICE, "pkg: module %s: the change is out of the running one again", what);
        return 0;
    }
    int k = patch(name, 0, why, sizeof why);
    if (!k) {
        klog(KLOG_NOTICE, "pkg: module %s: patched while it runs", what);
        return 0;
    }
    if (k != -ENOENT && why[0]) klog(KLOG_INFO, "pkg: module %s: not patched (%s)", what, why);
    int r = !strcmp(name, "nvme") && nvme_mounted() ? -EBUSY : 0;
    if (r) klog(KLOG_NOTICE, "pkg: module %s: a file system of an NVMe drive is mounted: the new one takes over at the next start", what);
    else {
        klog(KLOG_NOTICE, "pkg: module %s: reloading %s", what, path);
        r = mod_update_hook(path);
        if (!r) return 0;
        klog(KLOG_WARN, "pkg: module %s: the module loader said %d for %s", what, r, path);
    }
    if (k == -EXDEV && !patch(name, LP_FORCE, why, sizeof why)) {
        klog(KLOG_NOTICE, "pkg: module %s: patched while it runs; what it does at its start changes at the next one", what);
        return 0;
    }
    return r;
}

/* entry k of an image's archive of boot modules, which starts at `at` (bootmods.h); 0 past the last one */
static int boot_ent(const uint8_t *img, size_t n, size_t at, uint32_t k, struct bootmods_ent *e)
{
    uint32_t cnt;
    const uint8_t *t = img + n - BOOTMODS_TRAILER;
    memcpy(&cnt, t + 8, 4);
    if (k >= cnt || cnt > (n - at - BOOTMODS_TRAILER) / BOOTMODS_ENT) return 0;
    memcpy(e, t - (size_t)(cnt - k) * BOOTMODS_ENT, sizeof *e);
    return e->off <= n - at && e->len <= n - at - e->off;
}

int sw_live_boot_changed(const char *oldf, const char *newf, char *names, size_t cap)
{
    void *od = 0, *nw = 0;
    size_t on = 0, nn = 0, oc = 0, nc = 0;
    int cnt = -1;
    struct bootmods_ent e, q;
    names[0] = 0;
    if (!vfs_read_all(oldf, &od, &on, 32u << 20) && !vfs_read_all(newf, &nw, &nn, 32u << 20)) {
        oc = bootmods_core_len(od, on);
        nc = bootmods_core_len(nw, nn);
    }
    if (oc && nc && oc != on && nc != nn) {
        cnt = 0;
        for (uint32_t k = 0; boot_ent(nw, nn, nc, k, &e); k++) {
            uint32_t j = 0;
            while (boot_ent(od, on, oc, j, &q) && memcmp(q.name, e.name, sizeof e.name)) j++;
            if (boot_ent(od, on, oc, j, &q) && q.len == e.len && !memcmp((uint8_t *)nw + nc + e.off, (uint8_t *)od + oc + q.off, e.len))
                continue;
            if (!strncmp(e.name, "ksyms", sizeof e.name)) continue;      /* the core's own symbol table: no driver */
            size_t o = strlen(names);
            if (o + sizeof e.name + 2 < cap) ksnprintf(names + o, cap - o, "%s%.24s", o ? " " : "", e.name);
            cnt++;
        }
    }
    kmfree(od);
    kmfree(nw);
    return cnt;
}

int sw_live_in_boot(const char *name)
{
    void *d = 0;
    size_t n = 0, at;
    int is = 0;
    struct bootmods_ent e;
    if (vfs_read_all("/boot/kernel.bin", &d, &n, 32u << 20) || !d) return 0;
    if ((at = bootmods_core_len(d, n)) && at != n)
        for (uint32_t k = 0; !is && boot_ent(d, n, at, k, &e); k++) is = !strncmp(e.name, name, sizeof e.name);
    kmfree(d);
    return is;
}

void sw_live_stay(const char *name, const char *path)
{
    char w[200];
    int err = 0;
    if (loaded(name)) return;
    vfs_file *f = vfs_open("/proc/modules", O_RDWR, 0, &err);
    if (!f) return;
    ksnprintf(w, sizeof w, "load %s", path);
    if (vfs_write(f, w, strlen(w)) < 0) klog(KLOG_NOTICE, "pkg: %s: not loaded now; the next start has it", name);
    vfs_close(f);
}

int sw_live_boot(char *names, size_t cap)
{
    char all[128], why[160];
    int left = 0;
    strlcpy(all, names, sizeof all);
    names[0] = 0;
    for (char *w = all, *e; w && *w; w = e) {
        e = strchr(w, ' ');
        if (e) *e++ = 0;
        if (!loaded(w)) {                                           /* nothing old of it runs: no reason to restart */
            klog(KLOG_NOTICE, "pkg: boot driver %s: not in use now; the next start has the new one", w);
            continue;
        }
        if (!strcmp(w, "intro")) {                                  /* the boot screen: only a start shows it, never a restart for it */
            klog(KLOG_NOTICE, "pkg: boot driver intro: the next start shows the new boot screen");
            continue;
        }
        int r = patch(w, LP_FORCE, why, sizeof why);
        if (!r) { klog(KLOG_NOTICE, "pkg: boot driver %s: patched while it runs", w); continue; }
        klog(KLOG_NOTICE, "pkg: boot driver %s: the new one starts at the next start (%s)", w, why[0] ? why : "no patch for it");
        size_t o = strlen(names);
        ksnprintf(names + o, cap - o, "%s%s", o ? " " : "", w);
        left++;
    }
    return left;
}

/* ------------------------------------------------------------------ the words */
const char *sw_live_boot_words(const char *names, char *out, size_t cap)
{
    static const struct { const char *id, *word; } w[] = {
        { "xfs", "disk" }, { "ext4", "disk" }, { "ahci", "disk" }, { "ata", "disk" }, { "ps2", "keyboard" }, { "rescue", "rescue screen" },
        { "panic", "error screen" }, { "mediafs", "installer" }, { "intro", "boot screen" } };
    const char *say[8];
    int n = 0;
    for (const char *p = names; *p;) {
        size_t l = 0;
        while (p[l] && p[l] != ' ') l++;
        for (size_t i = 0; i < KARRAY_SIZE(w); i++) {
            if (strlen(w[i].id) != l || strncmp(p, w[i].id, l)) continue;
            int k = 0;
            while (k < n && strcmp(say[k], w[i].word)) k++;
            if (k == n && n < 8) say[n++] = w[i].word;
        }
        p += l;
        while (*p == ' ') p++;
    }
    out[0] = 0;
    for (int i = 0; i < n; i++) {
        size_t o = strlen(out);
        ksnprintf(out + o, cap - o, "%s%s", !i ? "" : i + 1 == n ? " and " : ", ", say[i]);
    }
    if (!n) strlcpy(out, "start-up", cap);
    return out;
}

/* the reason without what only a programmer reads: "... in a new form (struct blk_ops)" */
static const char *reason(const char *why, char *out, size_t cap)
{
    const char *p = strstr(why, " (");
    size_t n = p ? (size_t)(p - why) + 1 : cap;
    strlcpy(out, why, n < cap ? n : cap);
    return out;
}

void sw_live_offer_words(const struct sw_offer *o, char *out, size_t cap)
{
    char why[160];
    const char *desk = "The desktop program is new: it switches over by itself when no window is open.";
    if (o->restart == 1)
        ksnprintf(out, cap, "Restart: needed, and you pick when. The core (the kernel) is new%s%s.", o->why[0] ? ": " : "", reason(o->why, why, sizeof why));
    else if (o->restart == 2)
        ksnprintf(out, cap, "Restart: not needed. %s%s", desk, o->live ? " The core (the kernel) changes while you work." : "");
    else
        ksnprintf(out, cap, "Restart: not needed. Everything switches over while you work%s.", o->live ? ", the core (the kernel) too" : "");
}

void sw_live_plain(const char *why, char *out, size_t cap)
{
    strlcpy(out, !strncmp(why, "busy: ", 6) ? "a part of it was in use the whole time" :
                 strstr(why, "no live patcher") ? "the part that does that did not start this time" :
                 "its change for a running computer does not fit the one that runs here", cap);
}

void sw_live_wait_words(const struct sw_wait *w, char *out, size_t cap)
{
    char why[160];
    out[0] = 0;
    if (w->kind == 'c' && w->what[0]) ksnprintf(out, cap, " The core can't change while the computer runs this time: %s.", reason(w->what, why, sizeof why));
}
