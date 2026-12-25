/* dv_install.c -- dv-install, the automatic installer (package pkg-install.
 *
 * The kernel starts it at boot ("dv-install --auto") when the boot medium
 * carries /etc/devios/autoinstall ("build=<id>" and "target=disk"): that
 * boot is in installer mode, the install screen replaces the desktop.  Its
 * stdout and stderr are /dev/install: every klog line here goes to the kernel
 * log as it is.  What files cannot do goes through /dev/install's ioctls
 * (kernel/instdev.h): the target disk, its write gate, mounts under
 * /mnt/install-*, the partition rescan, mkfs.xfs, the write-back cache, the
 * swap file, the boot code, the screen, entering the drive, the restart.
 *
 * It installs onto the one internal AHCI disk that is not the boot medium:
 *   first install: MBR (boot code from /boot/mbr.bin, a random disk
 *     signature, one 0x83 partition from LBA 65536 to the end, at most 2 TiB:
 *     the kernel layout 2 keeps LBA 0-65535 as the boot area, room for
 *     stage 2's 15 MiB kernel limit; started it at LBA 2048),
 *     quick ext4 format of sda1, every file of the boot medium except the flag
 *     (all read back from the disk at the end and their SHA-256 compared
 *     with the medium's), /etc/devios-release = build=<id>,
 *     a /home/user skeleton, /usr/src unpacked from /usr/src/devios.tar
 *     when the medium has it (the OS's own source, for
 *     devios-rebuild), then the boot code: /boot/stage2-disk.bin at LBA
 *     1-16 and /boot/kernel.bin from LBA 17.
 *   update (the disk already holds an installed system whose boot area, the
 *     LBAs before partition 1, has room for the new kernel; otherwise it is a
 *     first install; never with /etc/devios/install-fresh, the USB stick):
 *     keeps /home, /etc/devios/(*).conf, /etc/timezone, /etc/hostname,
 *     /etc/passwd and replaces the rest (/usr/src unpacked afresh), then the
 *     boot code.
 * Then "install: done build <id>" and either the drive is entered with no
 * restart (the drive holds the running core: the kernel's install_go_live,
 * "install: entered the drive with no restart") or the restart.
 * On any error: "install: failed <reason>"; the screen says what failed and
 * stays (never the desktop) until Enter or Ctrl+Alt+Del restarts the computer.
 * Log: "install: start build <id> on /dev/sda", "install: mode first|update",
 * "install: step <name> <pct>%" at least every 10 %.
 * cmdline "install.slow=1" pauses at each step line (for screendumps).
 * from the format to the unmount every write to
 * the target goes through the kernel's RAM write-back cache (INSTIO_CACHE);
 * the per-file read-back is one pass at the end, the target mounted afresh,
 * read-only ("install: step verify", "install: verified N files").
 * both modes write /var/lib/devios/update-files.txt, one
 * "<path> <size> <sha256>" line per file of the boot medium (the shipped
 * bytes, also for kept files). */
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "vfs.h"
#include "task.h"
#include "names.h"
#include "input.h"
#include "instdev.h"
#include "mkfs_ext4.h"      /* the formatter (kernel/mkfs_ext4.c, -DMKFS_RING3) */
#include "dvsys.h"

#define FLAG "/etc/devios/autoinstall"
#define OLD_FLAG OLD_ETC_DIR "/autoinstall"     /* names.h: media an older release tool made */
static int is_flag(const char *rel) { return !strcmp(rel, FLAG) || !strcmp(rel, OLD_FLAG); }
#define SRC INST_SRC
#define DST INST_DST
#define INSTALL_PART_LBA 65536      /* kernel layout 2: partition 1 of a new install */

static vfs_file *dev;           /* /dev/install */
static vfs_file *disk;          /* the target, /dev/sdX */
static char build[64];
static int media_number;        /* the media's release file "number=" (DeviOS Build 101), 0: none */
static int slow, last_logged = -100, cur_pct, failed;
static char step_name[48];
static uint64_t copy_total, copy_done;

static int io(uint32_t req, const void *arg) { return vfs_ioctl(dev, req, (void *)arg); }
static int io_n(uint32_t req, long v) { return vfs_ioctl(dev, req, (void *)v); }

/* ---------------------------------------------------------- SHA-256 */
struct sha { uint32_t h[8]; uint64_t len; uint8_t buf[64]; uint32_t n; };
static const uint32_t K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};
#define ROR32(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static void sha_block(uint32_t st[8], const uint8_t *p)
{
    uint32_t w[16], a = st[0], b = st[1], c = st[2], d = st[3], e = st[4], f = st[5], g = st[6], h = st[7];
    for (int i = 0; i < 64; i++) {
        uint32_t wi;
        if (i < 16) wi = w[i] = be32(p + 4 * i);
        else {
            uint32_t x = w[(i - 15) & 15], y = w[(i - 2) & 15];
            wi = w[i & 15] = w[i & 15] + (ROR32(x, 7) ^ ROR32(x, 18) ^ (x >> 3)) + w[(i - 7) & 15] +
                             (ROR32(y, 17) ^ ROR32(y, 19) ^ (y >> 10));
        }
        uint32_t t1 = h + (ROR32(e, 6) ^ ROR32(e, 11) ^ ROR32(e, 25)) + ((e & f) ^ (~e & g)) + K256[i] + wi;
        uint32_t t2 = (ROR32(a, 2) ^ ROR32(a, 13) ^ ROR32(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    st[0] += a; st[1] += b; st[2] += c; st[3] += d; st[4] += e; st[5] += f; st[6] += g; st[7] += h;
}
static void sha_init(struct sha *c)
{
    static const uint32_t iv[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    for (int i = 0; i < 8; i++) c->h[i] = iv[i];
    c->len = 0;
    c->n = 0;
}
static void sha_update(struct sha *c, const void *data, size_t n)
{
    const uint8_t *p = data;
    c->len += n;
    if (c->n) {
        while (n && c->n < 64) { c->buf[c->n++] = *p++; n--; }
        if (c->n < 64) return;
        sha_block(c->h, c->buf);
        c->n = 0;
    }
    for (; n >= 64; p += 64, n -= 64) sha_block(c->h, p);
    while (n--) c->buf[c->n++] = *p++;
}
static void sha_final(struct sha *c, uint8_t out[32])
{
    uint64_t bits = c->len * 8;
    uint32_t i = c->n;
    c->buf[i++] = 0x80;
    if (i > 56) { while (i < 64) c->buf[i++] = 0; sha_block(c->h, c->buf); i = 0; }
    while (i < 56) c->buf[i++] = 0;
    for (int k = 0; k < 8; k++) c->buf[56 + k] = (uint8_t)(bits >> (56 - 8 * k));
    sha_block(c->h, c->buf);
    for (i = 0; i < 32; i++) out[i] = (uint8_t)(c->h[i / 4] >> (24 - 8 * (i % 4)));
}

/* ---------------------------------------------------------- the screen
 * The boot intro's status view (INSTIO_STATUS): a heading, a line, the bar
 * and the details under it ("detailed when installing"). */
static char st_head[96], st_line[160];
static int st_pm = -1;
#define DET_LOG 10
static char det_target[128], det_file[160], det_steps[200], det_rate[128];
static char det_log[DET_LOG][120];
static int det_nlog;
static uint64_t det_copy_t0, det_drawn;
static void det_push(const char *line)
{
    if (det_nlog == DET_LOG) { memmove(det_log[0], det_log[1], sizeof det_log[0] * (DET_LOG - 1)); det_nlog--; }
    strlcpy(det_log[det_nlog++], line, sizeof det_log[0]);
}
static void det_draw(int force)
{
    if (!force && clock_ms() - det_drawn < 250) return;
    det_drawn = clock_ms();
    static struct inst_status s;
    memset(&s, 0, sizeof s);
    strlcpy(s.head, st_head, sizeof s.head);
    strlcpy(s.line, st_line, sizeof s.line);
    s.permille = failed ? -1 : st_pm;
    const char *d[4] = { det_target, det_steps, det_file, det_rate };
    for (int i = 0; i < 4; i++) strlcpy(s.det[s.ndet++], d[i], sizeof s.det[0]);
    for (int i = 0; i < det_nlog && s.ndet < INST_DET; i++) strlcpy(s.det[s.ndet++], det_log[i], sizeof s.det[0]);
    io(INSTIO_STATUS, &s);
}
enum { T_HEAD, T_LINE, T_HINT };
static void screen_text(int which, const char *s)
{
    if (which == T_HEAD) strlcpy(st_head, s, sizeof st_head);
    else if (which == T_LINE || *s) strlcpy(st_line, s, sizeof st_line);
    det_draw(1);
}

/* overall progress; logs every step change and every 10 % */
static void progress(int pct, const char *step)
{
    if (pct > 100) pct = 100;
    if (pct < cur_pct) pct = cur_pct;
    int changed = step && strcmp(step, step_name);
    if (step) strlcpy(step_name, step, sizeof step_name);
    cur_pct = pct;
    static const char *const ks[] = { "partition", "format", "keep", "copy", "settings", "verify", "boot", "finish" };
    static const char *const vs[] = { "Partition", "Format", "Keep files", "Copy", "Settings", "Check", "Boot code", "Finish" };
    if (changed) {
        static const char *const names[] = { "Partitioning the disk", "Creating the file system", "Keeping your files",
                                             "Copying DeviOS", "Writing settings", "Checking the files on the disk",
                                             "Making the disk bootable", "Finishing" };
        const char *v = step_name;
        for (int i = 0; i < 8; i++) if (!strcmp(ks[i], step_name)) v = names[i];
        strlcpy(st_head, v, sizeof st_head);
    }
    st_pm = pct * 10;
    ksnprintf(st_line, sizeof st_line, "%d %%", pct);
    {
        static int seen[8];
        int o = 0, cur = -1;
        for (int i = 0; i < 8; i++) if (!strcmp(ks[i], step_name)) cur = i;
        if (cur >= 0) seen[cur] = 1;
        for (int i = 0; i < 8; i++) {
            if (i != cur && !seen[i] && i != 2) {
                o += ksnprintf(det_steps + o, sizeof det_steps - (size_t)o, "%s%s", o ? "   " : "", vs[i]);
                continue;
            }
            if (i == 2 && !seen[2]) continue;
            o += ksnprintf(det_steps + o, sizeof det_steps - (size_t)o, "%s%s %s", o ? "   " : "", vs[i],
                           i == cur ? (pct >= 100 ? "done" : "now") : "done");
        }
        if (changed) { char t[120]; ksnprintf(t, sizeof t, "%d%%  %s", pct, step_name); det_push(t); }
        if (!strcmp(step_name, "copy") && copy_total) {
            if (!det_copy_t0) det_copy_t0 = clock_ms();
            uint64_t ms = clock_ms() - det_copy_t0, rate = ms ? copy_done * 1000 / ms : 0;
            uint64_t left = rate ? (copy_total - copy_done) / rate : 0;
            ksnprintf(det_rate, sizeof det_rate, "%llu.%llu of %llu.%llu MB   %llu.%llu MB/s   %llu:%02llu left",
                      (unsigned long long)(copy_done / 1000000), (unsigned long long)(copy_done / 100000 % 10),
                      (unsigned long long)(copy_total / 1000000), (unsigned long long)(copy_total / 100000 % 10),
                      (unsigned long long)(rate / 1000000), (unsigned long long)(rate / 100000 % 10),
                      (unsigned long long)(left / 60), (unsigned long long)(left % 60));
        } else if (changed && strcmp(step_name, "copy")) det_file[0] = 0;
        det_draw(changed);
    }
    /* a new step logs its exact value; within a step, each new ten */
    if (changed || pct / 10 > last_logged / 10) {
        int v = changed ? pct : pct - pct % 10;
        klog(KLOG_NOTICE, "install: step %s %d%%", step_name, v);
        last_logged = pct;
        if (slow) task_sleep_ms(1500);
    }
}

static int fail(const char *why)
{
    klog(KLOG_ERR, "install: failed %s", why);
    io_n(INSTIO_CACHE, 0);      /* what the cache holds goes out, as it did with no cache */
    failed = 1;
    char t[160];
    ksnprintf(t, sizeof t, "Installation failed: %s", why);
    screen_text(T_HEAD, t);
    screen_text(T_LINE, "The disk was not made bootable.");
    screen_text(T_HINT, "Press Enter or Ctrl+Alt+Del to restart.");
    return -1;
}

/* after a failure: Enter or Ctrl+Alt+Del restarts (/dev/input, every key) */
static void wait_restart(void)
{
    int e;
    vfs_file *in = vfs_open("/dev/input", O_RDONLY, 0, &e);
    for (;;) {
        struct input_event ev;
        if (!in || vfs_read(in, &ev, sizeof ev) != (ssize_t)sizeof ev) { task_sleep_ms(250); continue; }
        const struct input_key *k = &ev.key;
        if (ev.type == INPUT_KEY && k->down && !k->repeat && (k->code == KEY_ENTER || k->code == KEY_KPENTER ||
            (k->code == KEY_DELETE && (k->mods & MOD_CTRL) && (k->mods & MOD_ALT)))) {
            klog(KLOG_NOTICE, "install: restarting (a key after the failure)");
            io_n(INSTIO_RESTART, 0);
            for (;;) task_sleep_ms(1000);
        }
    }
}

/* --------------------------------------------------------------- files */
static int keep_path(const char *p)
{
    if (!strcmp(p, "/home") || !strncmp(p, "/home/", 6)) return 1;
    if (!strcmp(p, "/etc/timezone") || !strcmp(p, "/etc/hostname") || !strcmp(p, "/etc/passwd")) return 1;
    static const char ed[] = "/etc/devios/";       /* its length was the old name's: no .conf was kept */
    if (!strncmp(p, ed, sizeof ed - 1) && !strchr(p + sizeof ed - 1, '/')) {
        size_t l = strlen(p);
        return l > sizeof ed - 1 + 5 && !strcmp(p + l - 5, ".conf");
    }
    /* names.h: a drive an older build installed keeps the owner's settings
     * under the old name; the new system moves them at its first boot */
    size_t ol = strlen(OLD_ETC_DIR);
    if (NAMES_MOVED && !strncmp(p, OLD_ETC_DIR, ol) && p[ol] == '/' && !strchr(p + ol + 1, '/')) {
        size_t l = strlen(p);
        return l > ol + 6 && !strcmp(p + l - 5, ".conf");
    }
    return 0;
}

struct walkfn { int (*fn)(const char *rel, int isdir, uint64_t size, void *arg); void *arg; };

/* depth-first walk under root, rel paths ("/etc/x"); fn may return <0 */
static int walk(const char *root, const char *rel, const struct walkfn *w, int depth)
{
    if (depth > 32) return -ELOOP;
    char *p = kmalloc(VFS_PATH_MAX), *r = kmalloc(VFS_PATH_MAX);
    struct vfs_dirent *e = kmalloc(sizeof *e);
    int rc = (!p || !r || !e) ? -ENOMEM : 0;
    vfs_file *f = 0;
    if (!rc) {
        ksnprintf(p, VFS_PATH_MAX, "%s%s", root, rel);
        f = vfs_open(p, O_RDONLY | O_DIRECTORY, 0, &rc);
    }
    while (f && !rc) {
        int n = vfs_readdir(f, e);
        if (n <= 0) { rc = n; break; }
        if (!strcmp(e->name, ".") || !strcmp(e->name, "..")) continue;
        ksnprintf(r, VFS_PATH_MAX, "%s/%s", rel, e->name);
        ksnprintf(p, VFS_PATH_MAX, "%s%s", root, r);
        struct vfs_stat st;
        if ((rc = vfs_lstat(p, &st))) break;
        if (S_ISDIR(st.mode)) {
            if ((rc = w->fn(r, 1, 0, w->arg)) < 0) break;
            if (rc == 0) rc = walk(root, r, w, depth + 1);
            else rc = 0;
        } else if (S_ISREG(st.mode)) rc = w->fn(r, 0, st.size, w->arg);
        if (rc > 0) rc = 0;
    }
    if (f) vfs_close(f);
    kmfree(p); kmfree(r); kmfree(e);
    return rc;
}

/* a copied file, for the read-back at the end */
struct vent { char *rel; uint64_t size; uint8_t sha[32]; };
struct copyst { int update; uint32_t files, skipped; uint64_t bytes; uint8_t *buf; char why[128];
                char *list; size_t llen, lcap; int list_oom;
                struct vent *v; uint32_t nv, capv; };

/* one line of /var/lib/devios/update-files.txt.  not
 * the updater's own state the medium carries (/var/lib/dvpkg, the package
 * database, and /var/lib/devios): no release has those files, so the first
 * update after an install took them for dropped files and removed them */
static void list_add(struct copyst *c, const char *rel, uint64_t size, const uint8_t *sha)
{
    if (!strncmp(rel, "/var/lib/dvpkg/", 15) || !strncmp(rel, "/var/lib/devios/", 16)) return;
    size_t need = strlen(rel) + 96;
    if (c->llen + need > c->lcap) {
        size_t nc = c->lcap ? c->lcap * 2 : 16384;
        while (nc < c->llen + need) nc *= 2;
        char *n = krealloc(c->list, nc);
        if (!n) { c->list_oom = 1; return; }
        c->list = n;
        c->lcap = nc;
    }
    char *o = c->list + c->llen;
    int k = ksnprintf(o, c->lcap - c->llen, "%s %llu ", rel, (unsigned long long)size);
    for (int i = 0; i < 32; i++) k += ksnprintf(o + k, c->lcap - c->llen - (size_t)k, "%02x", sha[i]);
    o[k++] = '\n';
    c->llen += (size_t)k;
}

/* the SHA-256 of a whole file (a kept file's shipped bytes) */
static int hash_src(const char *path, uint8_t *buf, uint8_t *sum)
{
    int rc = 0;
    struct sha h;
    sha_init(&h);
    vfs_file *f = vfs_open(path, O_RDONLY, 0, &rc);
    if (!f && !rc) rc = -EIO;
    while (f) {
        ssize_t n = vfs_read(f, buf, 256u << 10);
        if (n < 0) { rc = (int)n; break; }
        if (!n) break;
        sha_update(&h, buf, (size_t)n);
    }
    if (f) vfs_close(f);
    sha_final(&h, sum);
    return rc;
}

static int sum_fn(const char *rel, int isdir, uint64_t size, void *arg)
{
    if (!isdir && !is_flag(rel)) *(uint64_t *)arg += size;
    return 0;
}

/* chmod(2): this program's kernel API shim has no vfs_chmod */
static int inst_chmod(const char *path, uint32_t mode) { return (int)dv_syscall(90, (long)path, (long)mode, 0, 0, 0, 0); }

static int copy_fn(const char *rel, int isdir, uint64_t size, void *arg)
{
    struct copyst *c = arg;
    char *s = kmalloc(VFS_PATH_MAX), *d = kmalloc(VFS_PATH_MAX);
    int rc = (!s || !d) ? -ENOMEM : 0;
    if (rc) goto out;
    ksnprintf(s, VFS_PATH_MAX, SRC "%s", rel);
    ksnprintf(d, VFS_PATH_MAX, DST "%s", rel);
    if (isdir) {
        struct vfs_stat st;
        if (vfs_stat(d, &st)) rc = vfs_mkdir(d, 0755);
        else if (!S_ISDIR(st.mode)) { vfs_unlink(d); rc = vfs_mkdir(d, 0755); }
        if (rc) ksnprintf(c->why, sizeof c->why, "cannot create %s (%s)", rel, kstrerror(rc));
        goto out;
    }
    if (is_flag(rel)) goto out;
    struct vfs_stat st;
    uint8_t sum[32];
    if (c->update && keep_path(rel) && vfs_stat(d, &st) == 0) {
        c->skipped++;
        if (!hash_src(s, c->buf, sum)) list_add(c, rel, size, sum);
        goto out;
    }
    vfs_file *in = vfs_open(s, O_RDONLY, 0, &rc), *o = 0;
    /* programs keep their exec bit (the media's mode, or a bin
     * directory): dvsh is a ring-3 program and execs them by their mode */
    struct vfs_stat ss;
    uint32_t fmode = (vfs_stat(s, &ss) == 0 && (ss.mode & 0111)) || !strncmp(rel, "/bin/", 5) ||
                     !strncmp(rel, "/sbin/", 6) || !strncmp(rel, "/usr/bin/", 9) ? 0755 : 0644;
    if (in) o = vfs_open(d, O_WRONLY | O_CREAT | O_TRUNC, fmode, &rc);
    uint64_t done = 0;
    struct sha sh;
    sha_init(&sh);
    ksnprintf(det_file, sizeof det_file, "Writing %s", rel);
    if (size >= (1u << 20)) { char t[120]; ksnprintf(t, sizeof t, "%s  %llu KB", rel, (unsigned long long)(size >> 10)); det_push(t); }
    while (in && o && !rc && done < size) {
        ssize_t n = vfs_read(in, c->buf, 1u << 20);
        if (n <= 0) { rc = n ? (int)n : -EIO; break; }
        sha_update(&sh, c->buf, (size_t)n);
        ssize_t w = vfs_write(o, c->buf, (size_t)n);
        if (w != n) { rc = w < 0 ? (int)w : -ENOSPC; break; }
        done += (uint64_t)n;
        copy_done += (uint64_t)n;
        progress(5 + (int)(copy_total ? copy_done * 85 / copy_total : 85), "copy");
    }
    if (in) vfs_close(in);
    if (o) vfs_close(o);
    if (!rc) inst_chmod(d, fmode);         /* an update-mode install overwrote an older file's mode-less copy */
    if (rc) { ksnprintf(c->why, sizeof c->why, "cannot copy %s (%s)", rel, kstrerror(rc)); goto out; }
    sha_final(&sh, sum);
    list_add(c, rel, done, sum);
    /* read back at the end (verify_all), from the disk */
    if (c->nv == c->capv) {
        uint32_t nc = c->capv ? c->capv * 2 : 1024;
        struct vent *nv = krealloc(c->v, nc * sizeof *nv);
        if (!nv) { rc = -ENOMEM; ksnprintf(c->why, sizeof c->why, "out of memory"); goto out; }
        c->v = nv;
        c->capv = nc;
    }
    if (!(c->v[c->nv].rel = kstrdup(rel))) { rc = -ENOMEM; ksnprintf(c->why, sizeof c->why, "out of memory"); goto out; }
    c->v[c->nv].size = done;
    memcpy(c->v[c->nv].sha, sum, 32);
    c->nv++;
    c->files++;
    c->bytes += done;
out:
    kmfree(s);
    kmfree(d);
    return rc;
}

/* update: delete everything on the target that is neither kept nor on the
 * way to something kept */
static int rm_rf(const char *p, int depth)
{
    struct vfs_stat st;
    int rc = vfs_lstat(p, &st);
    if (rc) return rc;
    if (!S_ISDIR(st.mode)) return vfs_unlink(p);
    if (depth > 32) return -ELOOP;
    char *q = kmalloc(VFS_PATH_MAX);
    struct vfs_dirent *e = kmalloc(sizeof *e);
    vfs_file *f = q && e ? vfs_open(p, O_RDONLY | O_DIRECTORY, 0, &rc) : 0;
    if (!q || !e) rc = -ENOMEM;
    /* collect then delete (the directory changes under readdir) */
    while (f && !rc) {
        int n = vfs_readdir(f, e);
        if (n <= 0) break;
        if (!strcmp(e->name, ".") || !strcmp(e->name, "..")) continue;
        vfs_close(f);
        ksnprintf(q, VFS_PATH_MAX, "%s/%s", p, e->name);
        rc = rm_rf(q, depth + 1);
        f = rc ? 0 : vfs_open(p, O_RDONLY | O_DIRECTORY, 0, &rc);
    }
    if (f) vfs_close(f);
    kmfree(q);
    kmfree(e);
    return rc ? rc : vfs_rmdir(p);
}

/* update (fixed at integration): read a directory's names first, then prune
 * them.  Deleting while readdir walks the same directory skipped the entry
 * after each deletion (XFS short-form cookies are entry indexes), so old
 * files such as /etc/devios/cmdline survived updates. */
static int prune_dir(const char *rel, int depth)
{
    if (depth > 32) return -ELOOP;
    char *p = kmalloc(VFS_PATH_MAX), *r = kmalloc(VFS_PATH_MAX);
    struct vfs_dirent *e = kmalloc(sizeof *e);
    char *names = 0;
    size_t nlen = 0, ncap = 0;
    int rc = (!p || !r || !e) ? -ENOMEM : 0;
    vfs_file *f = 0;
    if (!rc) {
        ksnprintf(p, VFS_PATH_MAX, DST "%s", rel);
        f = vfs_open(p, O_RDONLY | O_DIRECTORY, 0, &rc);
    }
    while (f && !rc) {
        int n = vfs_readdir(f, e);
        if (n <= 0) { rc = n; break; }
        if (!strcmp(e->name, ".") || !strcmp(e->name, "..")) continue;
        size_t l = strlen(e->name) + 1;
        if (nlen + l > ncap) {
            size_t nc = ncap ? ncap * 2 : 4096;
            while (nc < nlen + l) nc *= 2;
            char *nn = krealloc(names, nc);
            if (!nn) { rc = -ENOMEM; break; }
            names = nn;
            ncap = nc;
        }
        memcpy(names + nlen, e->name, l);
        nlen += l;
    }
    if (f) vfs_close(f);
    for (size_t o = 0; !rc && o < nlen; o += strlen(names + o) + 1) {
        ksnprintf(r, VFS_PATH_MAX, "%s/%s", rel, names + o);
        if (keep_path(r)) continue;                      /* kept (dirs: not descended) */
        ksnprintf(p, VFS_PATH_MAX, DST "%s", r);
        struct vfs_stat st;
        if ((rc = vfs_lstat(p, &st))) break;
        if (S_ISDIR(st.mode) && (!strcmp(r, "/etc") || !strcmp(r, "/etc/devios") || !strcmp(r, OLD_ETC_DIR)))
            rc = prune_dir(r, depth + 1);                /* on the way to kept files */
        else
            rc = rm_rf(p, 0);
    }
    kmfree(names); kmfree(p); kmfree(r); kmfree(e);
    return rc < 0 ? rc : 0;
}

static int count_fn(const char *rel, int isdir, uint64_t size, void *arg)
{
    (void)rel; (void)size;
    if (!isdir) (*(uint32_t *)arg)++;
    return 0;
}

/* /usr/src from the medium's source tar (ustar), streamed; the
 * tar's SHA-256 in /usr/src/.devios-tar.sha256, as selfbuild.c wrote it */
static uint64_t octal(const uint8_t *p, int n)
{
    uint64_t v = 0;
    for (int i = 0; i < n && p[i]; i++) if (p[i] >= '0' && p[i] <= '7') v = v * 8 + (uint64_t)(p[i] - '0');
    return v;
}
static int safe_rel(const char *p)
{
    if (!*p || *p == '/') return 0;
    for (const char *s = p; *s; ) {
        const char *e = strchr(s, '/');
        size_t l = e ? (size_t)(e - s) : strlen(s);
        if ((l == 2 && s[0] == '.' && s[1] == '.') || (l == 1 && s[0] == '.')) return 0;
        s = e ? e + 1 : s + l;
    }
    return 1;
}
static int unpack_src(const char *tar, const char *dir, uint8_t *buf, char *why, size_t wcap)
{
    int rc;
    uint64_t t0 = clock_ms(), total = 0;
    uint32_t nf = 0;
    vfs_file *t = vfs_open(tar, O_RDONLY, 0, &rc), *o = 0;
    if (!t) { ksnprintf(why, wcap, "cannot read %s: %s", tar, kstrerror(rc)); return rc; }
    struct sha h;
    sha_init(&h);
    vfs_mkdir_p(dir, 0755);
    uint8_t hd[512];
    char *path = kmalloc(VFS_PATH_MAX);
    if (!path) { vfs_close(t); return -ENOMEM; }
    rc = 0;
    for (;;) {
        ssize_t n = vfs_read(t, hd, 512);
        if (n == 0) break;
        if (n != 512) { ksnprintf(why, wcap, "the tar %s is cut short", tar); rc = -EINVAL; break; }
        sha_update(&h, hd, 512);
        total += 512;
        int zero = 1;
        for (int i = 0; i < 512; i++) if (hd[i]) { zero = 0; break; }
        if (zero) {                     /* the end: hash the rest of the file too */
            while ((n = vfs_read(t, buf, 1u << 20)) > 0) { sha_update(&h, buf, (size_t)n); total += (uint64_t)n; }
            break;
        }
        char name[260];
        size_t pl = strnlen((const char *)hd + 345, 155), nl = strnlen((const char *)hd, 100), k = 0;
        if (pl) { memcpy(name, hd + 345, pl); k = pl; name[k++] = '/'; }
        memcpy(name + k, hd, nl);
        name[k + nl] = 0;
        while (k + nl > 0 && name[k + nl - 1] == '/') name[--nl + k] = 0;
        uint64_t size = octal(hd + 124, 12), left = (size + 511) / 512 * 512;
        uint32_t mode = (uint32_t)octal(hd + 100, 8);
        char type = (char)hd[156];
        if (!safe_rel(name)) { ksnprintf(why, wcap, "unsafe path in the tar: %.80s", name); rc = -EINVAL; break; }
        ksnprintf(path, VFS_PATH_MAX, "%s/%s", dir, name);
        o = 0;
        if (type == '5') rc = vfs_mkdir_p(path, 0755);
        else if (type == '0' || type == 0) {
            char *sl = strrchr(path, '/');
            if (sl && sl != path) { *sl = 0; vfs_mkdir_p(path, 0755); *sl = '/'; }
            o = vfs_open(path, O_WRONLY | O_CREAT | O_TRUNC, (mode & 0111) ? 0755 : 0644, &rc);
            nf++;
        }
        while (!rc && left) {
            size_t want = left < (1u << 20) ? (size_t)left : (1u << 20);
            n = vfs_read(t, buf, want);
            if (n != (ssize_t)want) { ksnprintf(why, wcap, "the tar ends inside %s", name); rc = -EINVAL; break; }
            sha_update(&h, buf, want);
            total += want;
            uint64_t data = size < want ? size : want;
            if (o && data && vfs_write(o, buf, (size_t)data) != (ssize_t)data) rc = -ENOSPC;
            size -= data;
            left -= want;
        }
        if (o) vfs_close(o);
        if (rc) { if (rc != -EINVAL) ksnprintf(why, wcap, "writing %s: %s", path, kstrerror(rc)); break; }
    }
    vfs_close(t);
    if (!rc) {
        uint8_t d[32];
        char hx[72];
        sha_final(&h, d);
        for (int i = 0; i < 32; i++) ksnprintf(hx + 2 * i, 3, "%02x", d[i]);
        strlcat(hx, "\n", sizeof hx);
        ksnprintf(path, VFS_PATH_MAX, "%s/.devios-tar.sha256", dir);
        vfs_write_all(path, hx, strlen(hx));
        klog(KLOG_NOTICE, "selfbuild: unpacked %s into %s: %u files, %llu bytes in %llu ms", tar, dir, nf,
             (unsigned long long)total, (unsigned long long)(clock_ms() - t0));
    }
    kmfree(path);
    return rc;
}

/* what partition 1 holds.  A first install makes ext4; an installed system
 * that is updated keeps what it has: is_installed says "xfs" for one of before */
static const char *part_fs = "ext4";

/* the format is ours (kernel/mkfs_ext4.c built for ring 3):
 * pwrite on /dev/<part>, which the write gate let through (INSTIO_ALLOW) */
static int format_part(const char *part)
{
    char p[32];
    int rc;
    ksnprintf(p, sizeof p, "/dev/%s", part);
    vfs_file *f = vfs_open(p, O_RDWR, 0, &rc);
    if (!f) return rc;
    struct vfs_stat st;
    rc = vfs_fstat(f, &st);
    if (!rc) {
        struct mkfs_target t = { f, st.size / 512 };
        struct mkfs_opts o = { "devios", 1, 0 };
        uint64_t t0 = clock_ms();
        rc = mkfs_ext4_file(&t, &o);
        if (!rc) klog(KLOG_INFO, "install: formatted %s as ext4 in %llu ms", p, (unsigned long long)(clock_ms() - t0));
    }
    vfs_close(f);
    return rc;
}

/* ------------------------------------------------------------ the disk */
static int read_media(const char *path, void **data, size_t *len, size_t max)
{
    char p[96];
    ksnprintf(p, sizeof p, SRC "%s", path);
    return vfs_read_all(p, data, len, max);
}

static int disk_rw(uint64_t lba, uint32_t n, void *buf, int wr)
{
    size_t b = (size_t)n * 512;
    ssize_t r = wr ? vfs_pwrite(disk, buf, b, lba * 512) : vfs_pread(disk, buf, b, lba * 512);
    return r == (ssize_t)b ? 0 : r < 0 ? (int)r : -EIO;
}

static int write_check(uint64_t lba, uint32_t n, const void *buf)
{
    int rc = disk_rw(lba, n, (void *)buf, 1);
    if (rc) return rc;
    uint8_t *v = kmalloc((size_t)n * 512);
    if (!v) return -ENOMEM;
    rc = disk_rw(lba, n, v, 0);
    if (!rc && memcmp(v, buf, (size_t)n * 512)) rc = -EIO;
    kmfree(v);
    return rc;
}

/* stage 2 and the kernel behind the MBR, then the MBR's boot code (the
 * kernel's write_boot, INSTIO_BOOT) */
static int boot_code(char *why, size_t wcap)
{
    void *mbr = 0, *st2 = 0, *ker = 0;
    size_t lm, ls, lk;
    int rc = read_media("/boot/mbr.bin", &mbr, &lm, 4096);
    if (rc || lm < 440) { ksnprintf(why, wcap, "no /boot/mbr.bin"); rc = rc ? rc : -EINVAL; goto out; }
    if ((rc = read_media("/boot/stage2-disk.bin", &st2, &ls, 8192))) {
        ksnprintf(why, wcap, "no valid /boot/stage2-disk.bin");
        goto out;
    }
    if ((rc = read_media("/boot/kernel.bin", &ker, &lk, 15728640))) {   /* layout 2's limit */
        ksnprintf(why, wcap, "no /boot/kernel.bin that stage 2 can load");
        goto out;
    }
    static struct inst_boot b;
    memset(&b, 0, sizeof b);
    b.mbr = (uint64_t)(uintptr_t)mbr; b.lm = lm;
    b.st2 = (uint64_t)(uintptr_t)st2; b.ls = ls;
    b.ker = (uint64_t)(uintptr_t)ker; b.lk = lk;
    rc = io(INSTIO_BOOT, &b);
    if (rc) {
        if (b.why[0]) strlcpy(why, b.why, wcap);
        else ksnprintf(why, wcap, "writing the boot code: %s", kstrerror(rc));
    }
    progress(96, "boot");
out:
    kmfree(mbr); kmfree(st2); kmfree(ker);
    return rc;
}

static int partition(const struct inst_target *t, char *why, size_t wcap)
{
    uint8_t sec[512];
    memset(sec, 0, 512);
    uint64_t end = t->sectors > 0xFFFFFFFFull ? 0xFFFFFFFFull : t->sectors;
    uint32_t sig = 0;
    if (dv_syscall(318, (long)&sig, sizeof sig, 0, 0, 0, 0) != (long)sizeof sig) sig = (uint32_t)dv_mono_ns();
    sig |= 1u;
    put_le32(sec + 440, sig);
    uint8_t *e = sec + 446;
    /* bootable; CHS of LBA 65536 in the 255-head, 63-sector translation
     * (cylinder 4, head 20, sector 17, as fdisk writes it), the end past
     * 1023 cylinders */
    e[0] = 0x80; e[1] = 20; e[2] = 17; e[3] = 4;
    e[4] = 0x83; e[5] = 0xFE; e[6] = 0xFF; e[7] = 0xFF;
    put_le32(e + 8, INSTALL_PART_LBA);
    put_le32(e + 12, (uint32_t)(end - INSTALL_PART_LBA));
    sec[510] = 0x55; sec[511] = 0xAA;
    uint8_t z[512];
    memset(z, 0, 512);
    int rc = disk_rw(t->sectors - 1, 1, z, 1);          /* a stale backup GPT header */
    for (uint32_t l = 1; !rc && l < 34; l++) rc = disk_rw(l, 1, z, 1);
    if (!rc) rc = write_check(0, 1, sec);
    if (!rc) rc = io_n(INSTIO_FLUSH, 0);
    if (!rc) rc = io_n(INSTIO_RESCAN, 0);
    if (rc) ksnprintf(why, wcap, "partitioning: %s", kstrerror(rc));
    else klog(KLOG_INFO, "install: partition 1: LBA %u + %llu, disk signature %08x", INSTALL_PART_LBA,
              (unsigned long long)(end - INSTALL_PART_LBA), sig);
    return rc;
}

/* the sectors stage 2 loads for the medium's /boot/kernel.bin: its size with
 * kernel layout 2's header ("DVKL" at byte 4), else fixed 2031 */
static uint32_t media_kernel_sectors(void)
{
    uint32_t ks = 2048 - 17;
    uint8_t h[16];
    struct vfs_stat st;
    int e;
    vfs_file *f = vfs_open(SRC "/boot/kernel.bin", O_RDONLY, 0, &e);
    if (!f) return ks;
    if (vfs_fstat(f, &st) == 0 && vfs_read(f, h, 16) == 16 && !memcmp(h + 4, "DVKL", 4) &&
        (st.size + 511) / 512 > ks)
        ks = (uint32_t)((st.size + 511) / 512);
    vfs_close(f);
    return ks;
}

static int mount_part(const char *part, int ro)
{
    struct inst_mount m;
    memset(&m, 0, sizeof m);
    ksnprintf(m.src, sizeof m.src, "/dev/%s", part);
    strlcpy(m.dst, DST, sizeof m.dst);
    strlcpy(m.fstype, part_fs, sizeof m.fstype);
    m.ro = (uint32_t)ro;
    return io(INSTIO_MOUNT, &m);
}
static int umount_dir(const char *dir)
{
    char p[64];
    memset(p, 0, sizeof p);
    strlcpy(p, dir, sizeof p);
    return io(INSTIO_UMOUNT, p);
}

/* an installed system already on the disk, with a boot area (LBA 17 up to
 * partition 1) that has room for ksec kernel sectors? */
static int is_installed(const char *part, uint32_t ksec)
{
    uint8_t s[512];
    if (disk_rw(0, 1, s, 0) || s[510] != 0x55 || s[511] != 0xAA || !get_le32(s + 440)) return 0;
    if (s[446 + 4] != 0x83 || get_le32(s + 446 + 8) < 2048) return 0;
    if (17 + ksec > get_le32(s + 446 + 8)) {
        klog(KLOG_NOTICE, "install: the drive's boot area (LBA 17-%u) has no room for this kernel (%u sectors): "
             "a first install", get_le32(s + 446 + 8) - 1, ksec);
        return 0;
    }
    if (disk_rw(16, 1, s, 0) || memcmp(s + 504, "KMAX", 4)) return 0;
    char dp[32];
    ksnprintf(dp, sizeof dp, "/dev/%s", part);
    struct vfs_stat st;
    if (vfs_stat(dp, &st)) return 0;
    int e;
    vfs_file *pf = vfs_open(dp, O_RDONLY, 0, &e);     /* the superblock's magic: ext4, or XFS from */
    uint8_t *f4 = kmalloc(4096);
    const char *has = pf && f4 && vfs_read(pf, f4, 4096) == 4096 ? drive_fs_name(f4) : 0;
    if (pf) vfs_close(pf);
    kmfree(f4);
    if (!has) return 0;
    part_fs = has;
    if (mount_part(part, 1)) { part_fs = "ext4"; return 0; }
    int ok = vfs_stat(DST "/etc/devios-release", &st) == 0 || vfs_stat(DST OLD_RELEASE, &st) == 0;
    umount_dir(DST);
    if (!ok) part_fs = "ext4";
    return ok;
}

/* every copied file read back from the disk through a fresh,
 * read-only mount (nothing cached: not the data, the inodes or the
 * directories) and compared with the SHA-256 of the medium's bytes */
static int verify_all(struct copyst *c, const char *part, char *why, size_t wcap)
{
    uint64_t ts = clock_ms(), bytes = 0;
    io_n(INSTIO_CACHE, 2);
    int rc = mount_part(part, 1);
    if (rc) { io_n(INSTIO_CACHE, 0); ksnprintf(why, wcap, "cannot mount /dev/%s to check it: %s", part, kstrerror(rc)); return rc; }
    char *p = kmalloc(VFS_PATH_MAX);
    if (!p) rc = -ENOMEM;
    for (uint32_t i = 0; i < c->nv && !rc; i++) {
        const struct vent *v = &c->v[i];
        ksnprintf(p, VFS_PATH_MAX, DST "%s", v->rel);
        ksnprintf(det_file, sizeof det_file, "Checking %s", v->rel);
        struct sha h;
        sha_init(&h);
        uint64_t got = 0;
        vfs_file *f = vfs_open(p, O_RDONLY, 0, &rc);
        while (f) {
            ssize_t n = vfs_read(f, c->buf, 1u << 20);
            if (n < 0) { rc = (int)n; break; }
            if (!n) break;
            sha_update(&h, c->buf, (size_t)n);
            got += (uint64_t)n;
        }
        if (f) vfs_close(f);
        uint8_t sum[32];
        sha_final(&h, sum);
        if (rc || got != v->size || memcmp(sum, v->sha, 32)) {
            ksnprintf(why, wcap, "read-back check of %s failed", v->rel);
            rc = -EIO;
            break;
        }
        bytes += got;
        progress(92, "verify");
    }
    kmfree(p);
    int r2 = umount_dir(DST);
    io_n(INSTIO_CACHE, 0);
    if (!rc && r2) { ksnprintf(why, wcap, "unmounting the checked system: %s", kstrerror(r2)); rc = r2; }
    if (!rc)
        klog(KLOG_INFO, "install: verified %u files (%llu bytes) on the disk in %llu ms", c->nv,
             (unsigned long long)bytes, (unsigned long long)(clock_ms() - ts));
    return rc;
}

static int install_run(void)
{
    char why[160];
    uint64_t t0 = clock_ms(), ts;
    struct inst_target t;
    memset(&t, 0, sizeof t);
    int rc = io(INSTIO_TARGET, &t);
    if (rc == -EEXIST) return fail("more than one candidate disk");
    if (rc) return fail("no candidate disk");
    /* it joins at the first heartbeat it hears and keeps the log
     * from the first log packet after it (builds r3disk-l3 and
     * -l4 lost "install: mode update" that way). */
    task_sleep_ms(3000);
    klog(KLOG_NOTICE, "install: start build %s on /dev/%s", build, t.name);
    ksnprintf(det_target, sizeof det_target, "Build %s  to  /dev/%s (%llu GB), partition 1 /dev/%s1", build[0] ? build : "?",
              t.name, (unsigned long long)(t.sectors * 512 / 1000000000), t.name);
    progress(0, "partition");
    if (io_n(INSTIO_ALLOW, 0)) return fail("write refused");
    char dpath[32], part[24];
    ksnprintf(dpath, sizeof dpath, "/dev/%s", t.name);
    ksnprintf(part, sizeof part, "%s1", t.name);
    if (!(disk = vfs_open(dpath, O_RDWR, 0, &rc))) { ksnprintf(why, sizeof why, "cannot open %s: %s", dpath, kstrerror(rc)); return fail(why); }
    /* the boot medium, bare (no RAM overlay), as the source */
    {
        struct inst_mount m;
        memset(&m, 0, sizeof m);
        strlcpy(m.dst, SRC, sizeof m.dst);
        strlcpy(m.fstype, "media", sizeof m.fstype);
        m.ro = 1;
        if ((rc = io(INSTIO_MOUNT, &m))) return fail(rc == -ENOENT ? "the boot medium is not a media root" : "cannot read the boot medium");
    }
    vfs_mkdir_p(DST, 0755);
    int update = is_installed(part, media_kernel_sectors());
    {
        /* the USB installer stick carries /etc/devios/install-fresh: it always
         * repartitions and formats (two update-mode installs over
         * the test laptop's aged XFS failed their read-back check) */
        struct vfs_stat fst;
        if (update && vfs_stat("/etc/devios/install-fresh", &fst) == 0) {
            klog(KLOG_NOTICE, "install: install-fresh: the drive is formatted, not updated");
            update = 0;
            part_fs = "ext4";
        }
    }
    klog(KLOG_NOTICE, "install: mode %s (%s)", update ? "update" : "first", part_fs);
    struct vfs_stat pst;
    if (!update) {
        ts = clock_ms();
        if (partition(&t, why, sizeof why)) return fail(why);
        progress(1, "format");
        ksnprintf(why, sizeof why, "/dev/%s", part);
        if (vfs_stat(why, &pst)) return fail("partition 1 did not appear");
        io_n(INSTIO_CACHE, 1);  /* after the partition table (its rescan), before mkfs */
        if ((rc = format_part(part))) { ksnprintf(why, sizeof why, "formatting: %s", kstrerror(rc)); return fail(why); }
        progress(4, "format");
        klog(KLOG_INFO, "install: partition and format took %llu ms", (unsigned long long)(clock_ms() - ts));
    } else {
        ksnprintf(why, sizeof why, "/dev/%s", part);
        if (vfs_stat(why, &pst)) return fail("partition 1 vanished");
        io_n(INSTIO_CACHE, 1);
    }
    if ((rc = mount_part(part, 0))) { ksnprintf(why, sizeof why, "cannot mount /dev/%s: %s", part, kstrerror(rc)); return fail(why); }
    struct copyst c;
    memset(&c, 0, sizeof c);
    c.update = update;
    c.buf = kmalloc(1u << 20);
    if (!c.buf) return fail("out of memory");
    if (update) {
        progress(4, "keep");
        if ((rc = prune_dir("", 0))) { ksnprintf(why, sizeof why, "clearing the old system: %s", kstrerror(rc)); return fail(why); }
        uint32_t kept = 0;
        struct walkfn cw = { count_fn, &kept };
        walk(DST, "/home", &cw, 0);
        klog(KLOG_NOTICE, "install: kept /home (%u files)", kept);
    }
    /* copy */
    copy_total = copy_done = 0;
    struct walkfn sw = { sum_fn, &copy_total };
    walk(SRC, "", &sw, 0);
    progress(5, "copy");
    ts = clock_ms();
    struct walkfn cf = { copy_fn, &c };
    if ((rc = walk(SRC, "", &cf, 0))) return fail(c.why[0] ? c.why : kstrerror(rc));
    uint64_t ms = clock_ms() - ts;
    klog(KLOG_INFO, "install: copied %u files (%llu bytes) in %llu ms, %llu KB/s%s", c.files,
         (unsigned long long)c.bytes, (unsigned long long)ms, (unsigned long long)(ms ? c.bytes / ms : 0),
         update ? " (kept files not replaced)" : "");
    /* settings */
    progress(91, "settings");
    char rel[96];
    int rl = media_number > 0 ? ksnprintf(rel, sizeof rel, "build=%s\nnumber=%d\n", build, media_number)
                              : ksnprintf(rel, sizeof rel, "build=%s\n", build);
    if ((rc = vfs_write_all(DST "/etc/devios-release", rel, (size_t)rl))) return fail("cannot write /etc/devios-release");
    /* the installed-file list (update-contract.md 4.2) */
    if (c.list_oom || vfs_mkdir_p(DST "/var/lib/devios", 0755) ||
        vfs_write_all(DST "/var/lib/devios/update-files.txt", c.list ? c.list : "", c.llen))
        return fail("cannot write /var/lib/devios/update-files.txt");
    klog(KLOG_INFO, "install: wrote /var/lib/devios/update-files.txt (%u files)", c.files + c.skipped);
    kmfree(c.list);
    /* T5: the package DB (staged on the media by the release tool) lets the first
     * post-install check short-circuit.  Log it so the QEMU proof can assert it. */
    {
        struct vfs_stat sb;
        if (!vfs_stat(DST "/var/lib/dvpkg/feed.json", &sb))
            klog(KLOG_NOTICE, "install: wrote package database (r%d)", media_number);
    }
    static const char *const skel[] = { DST "/home/user", DST "/home/user/Documents", DST "/home/user/Pictures",
                                        DST "/home/user/Downloads" };
    for (size_t i = 0; i < sizeof skel / sizeof skel[0]; i++) {
        struct vfs_stat st;
        if (vfs_stat(skel[i], &st) && (rc = vfs_mkdir_p(skel[i], 0755))) return fail("cannot create /home/user");
    }
    /* the kernel made these at the start, on the medium's root; entered with no restart, the drive needs its own
     * (the compositor's sockets are there: without them no app could open a window until the next start) */
    /* what the core makes at the start for its mounts, and Recovery's folder: a drive that is damaged before its first start can only be read then */
    static const char *const at[] = { DST "/dev", DST "/tmp", DST "/media", DST "/proc", DST "/var/tmp", DST "/var/lib/devios/recovery" };
    for (size_t i = 0; i < sizeof at / sizeof at[0]; i++) {
        struct vfs_stat st;
        if (vfs_stat(at[i], &st)) vfs_mkdir_p(at[i], 0755);
    }
    vfs_mkdir_p(DST "/run/user/0", 0700);
    vfs_mkdir_p(DST "/run/user/1000", 0700);
    /* the OS's own source, for devios-rebuild */
    {
        struct vfs_stat st;
        const char *tar = vfs_stat(DST "/usr/src/devios.tar", &st) == 0 ? DST "/usr/src/devios.tar"
                        : NAMES_MOVED && vfs_stat(DST OLD_SRC_TAR, &st) == 0 ? DST OLD_SRC_TAR : 0;
        if (tar && unpack_src(tar, DST "/usr/src", c.buf, why, sizeof why))
            return fail(why);
    }
    {
        char sp[64];
        memset(sp, 0, sizeof sp);
        strlcpy(sp, DST "/swapfile", sizeof sp);
        io(INSTIO_SWAPFILE, sp);    /* an 8 GiB /swapfile (swap.c); not fatal */
    }
    if ((rc = umount_dir(DST))) { ksnprintf(why, sizeof why, "unmounting the new system: %s", kstrerror(rc)); return fail(why); }
    io_n(INSTIO_CACHE, 0);
    if ((rc = io_n(INSTIO_FLUSH, 0))) return fail("flushing the disk cache failed");
    progress(92, "verify");
    if (verify_all(&c, part, why, sizeof why)) return fail(why);
    for (uint32_t i = 0; i < c.nv; i++) kmfree(c.v[i].rel);
    kmfree(c.v);
    /* boot code */
    progress(93, "boot");
    if (boot_code(why, sizeof why)) return fail(why);
    progress(99, "finish");
    struct inst_live lv;                        /* before the medium goes: its kernel's size */
    memset(&lv, 0, sizeof lv);
    strlcpy(lv.part, part, sizeof lv.part);
    int live = io(INSTIO_LIVE, &lv) == 0;
    umount_dir(SRC);
    if ((rc = io_n(INSTIO_FLUSH, 1))) return fail("flushing the disk cache failed");
    kmfree(c.buf);
    vfs_close(disk);
    disk = 0;
    progress(100, "finish");
    klog(KLOG_INFO, "install: took %llu ms", (unsigned long long)(clock_ms() - t0));
    if (live) {                                 /* owner: into the installed system with no restart */
        screen_text(T_HEAD, "Starting DeviOS");
        screen_text(T_LINE, "From the internal disk, with no restart");
        klog(KLOG_NOTICE, "install: done build %s", build);
        task_sleep_ms(slow ? 3000 : 500);
        if ((rc = io_n(INSTIO_GO, 0)) == 0) return 0;   /* the kernel's install_go_live, in the desktop task */
        ksnprintf(lv.why, sizeof lv.why, "entering the drive: %s", kstrerror(rc));
    }
    klog(KLOG_NOTICE, "install: restart needed: %s", lv.why[0] ? lv.why : "?");
    screen_text(T_HEAD, "Restarting into DeviOS...");
    if (!live) klog(KLOG_NOTICE, "install: done build %s", build);
    task_sleep_ms(slow ? 3000 : 500);
    io_n(INSTIO_RESTART, 60000);    /* a link drop during the install: its log goes out first */
    for (;;) task_sleep_ms(1000);
}

/* the flag: "build=<id>" and "target=disk"; 0, or why it cannot be used */
static const char *read_flag(void)
{
    void *flag;
    size_t n;
    if (vfs_read_all(FLAG, &flag, &n, 4096) && (!NAMES_MOVED || vfs_read_all(OLD_FLAG, &flag, &n, 4096)))
        return "there is no /etc/devios/autoinstall";
    char *b = strstr(flag, "build="), *t = strstr(flag, "target=");
    if (b) {
        b += 6;
        size_t k = 0;
        while (b[k] && b[k] != '\n' && b[k] != '\r' && b[k] != ' ' && k < sizeof build - 1) { build[k] = b[k]; k++; }
        build[k] = 0;
    }
    int isdisk = t && !strncmp(t + 7, "disk", 4);
    kmfree(flag);
    if (!build[0]) return "the flag has no build=<id>";
    if (!isdisk) return "the flag has no target=disk";
    return 0;
}

/* the media's release file "number=" (vfs_init read it for the kernel) */
static int read_number(void)
{
    void *d;
    size_t n;
    int num = 0;
    if (vfs_read_all(NOW_RELEASE, &d, &n, 4096) && (!NAMES_MOVED || vfs_read_all(OLD_RELEASE, &d, &n, 4096))) return 0;
    for (const char *l = d; l && *l; ) {
        if (!strncmp(l, "number=", 7)) num = (int)kstrtol(l + 7, 0, 10);
        l = strchr(l, '\n');
        if (l) l++;
    }
    kmfree(d);
    return num < 0 ? 0 : num;
}

int main(int argc, char **argv)
{
    int e;
    if (!(dev = vfs_open("/dev/install", O_RDWR, 0, &e))) {
        klog(KLOG_ERR, "install: failed dv-install: no /dev/install (%s): not an installer boot", kstrerror(e));
        return 1;
    }
    if (argc < 2 || strcmp(argv[1], "--auto")) {
        klog(KLOG_ERR, "dv-install: usage: dv-install --auto (the kernel starts it on an auto-install medium)");
        return 2;
    }
    slow = kcmdline_int("install.slow", 0) != 0;
    media_number = read_number();
    klog(KLOG_INFO, "install: dv-install pid %d", dv_getpid());
    const char *bad = read_flag();
    if (bad) {
        klog(KLOG_ERR, "install: failed %s", bad);
        failed = 1;
        char t[96];
        ksnprintf(t, sizeof t, "Installation failed: %s", bad);
        screen_text(T_HEAD, t);
        screen_text(T_LINE, "Nothing was written to the disk.");
        screen_text(T_HINT, "Press Enter or Ctrl+Alt+Del to restart.");
        wait_restart();
    }
    strlcpy(st_head, "Preparing", sizeof st_head);
    if (install_run() < 0) wait_restart();
    return 0;
}
