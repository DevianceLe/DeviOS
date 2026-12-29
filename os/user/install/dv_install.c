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
 * a medium whose flag file has the line "choose=1" asks first, on the screen: which
 * drive, and beside what is there or on all of it.  "drive=<model>|<serial>" with "place=beside" or "place=whole" answers
 * for a test.  Without them nothing changes: one drive is taken, with several the installer refuses.
 * with choose=1 the NVMe drives are offered too, whole only: a new GPT with an EFI partition of its own
 * (devios.efi in it), DeviOS's boot partition and the root.  Every whole drive that is erased asks for the word ERASE.
 * "dv-install --hand --drive 'MODEL|SERIAL' [--partition PARTUUID] [--also DIR]" does it from a terminal, in a DeviOS that runs from memory, once
 * install.ko is loaded: it copies what this computer was started with, the files under DIR (DIR/boot/kernel.bin ...) over it.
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
#include "bootslot.h"
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "vfs.h"
#include "task.h"
#include "names.h"
#include "input.h"
#include "instdev.h"
#include "beside.h"
#include "mkfs_ext4.h"      /* the formatter (kernel/mkfs_ext4.c, -DMKFS_RING3) */
#include "dvsys.h"
#include "bootextra.h"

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
static int media_point;         /* its "point=" (Build 289.1: the same kernel as 289), 0: none */
static int choose;              /* the flag's choose=1 */
static int hand;                /* --hand: in a terminal */
static const char *also;        /* --also DIR: files that go over the medium's */
static int fresh;               /* an NVMe drive, whole: a new table first, then as beside others */
static struct inst_drive it;    /* that drive */
static char want_model[48], want_serial[24], want_place[16];
static int shared;              /* beside others: the plan below counts */
static int own_part;            /* --partition: DeviOS goes into the place of one partition that is given up; the EFI partition and all others are not written */
static uint8_t want_part[16];
static struct bs_table tab;
static struct bs_plan plan;
static uint8_t *efi;            /* the medium's devios.efi */
static size_t efi_len;
static int slow, last_logged = -100, cur_pct, failed;
static char step_name[48];
static uint64_t copy_total, copy_done;

static int io(uint32_t req, const void *arg) { return vfs_ioctl(dev, req, (void *)arg); }
static int io_n(uint32_t req, long v) { return vfs_ioctl(dev, req, (void *)v); }

/* by hand the lines are for the terminal, and the kernel's log has them too */
static void ilog(int level, const char *fmt, ...)
{
    char l[320];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvsnprintf(l, sizeof l - 1, fmt, ap);
    __builtin_va_end(ap);
    klog(level, "%s", l);
    if (!hand) return;
    strlcat(l, "\n", sizeof l);
    vfs_write(dev, l, strlen(l));
}
#define klog ilog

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
    if (hand) { io_n(INSTIO_CACHE, 0); return -1; }
    io_n(INSTIO_CACHE, 0);      /* what the cache holds goes out, as it did with no cache */
    failed = 1;
    char t[160];
    ksnprintf(t, sizeof t, "Installation failed: %s", why);
    screen_text(T_HEAD, t);
    screen_text(T_LINE, fresh ? "The drive does not start now. This can be tried again." : own_part ? "The start partition is as it was. The same again goes on from here." : shared ? "The other system starts as before. This can be tried again." : "The disk was not made bootable.");
    screen_text(T_HINT, "Press Enter or Ctrl+Alt+Del to restart.");
    return -1;
}

/* the next key that is pressed; Ctrl+Alt+Del is KEY_DELETE */
static int key(void)
{
    for (;;) {
        int k = io_n(INSTIO_KEY, 0), mods = k >> 16;
        if (k <= 0) { task_sleep_ms(50); continue; }
        k &= 0xFFFF;
        if (k == KEY_DELETE && !((mods & MOD_CTRL) && (mods & MOD_ALT))) continue;
        return k == KEY_KPENTER ? KEY_ENTER : k;
    }
}

static void restart_now(const char *why)
{
    klog(KLOG_NOTICE, "install: restarting (%s)", why);
    io_n(INSTIO_RESTART, 0);
    for (;;) task_sleep_ms(1000);
}

/* after a failure: Enter or Ctrl+Alt+Del restarts */
static void wait_restart(void)
{
    for (;;) {
        int k = key();
        if (k == KEY_ENTER || k == KEY_DELETE) restart_now("a key after the failure");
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
static const char *from = SRC;                  /* copy_fn's side: the medium, then `also` */
static int has_also(const char *rel)
{
    char p[VFS_PATH_MAX];
    struct vfs_stat st;
    if (!also) return 0;
    ksnprintf(p, sizeof p, "%s%s", also, rel);
    return !vfs_stat(p, &st) && !S_ISDIR(st.mode);
}
struct copyst { int update; uint32_t files, skipped; uint64_t bytes; uint8_t *buf; char why[128];
                char *list; size_t llen, lcap; int list_oom;
                struct vent *v; uint32_t nv, capv; };

/* one line of /var/lib/devios/update-files.txt.  not
 * the updater's own state the medium carries (/var/lib/dvpkg, the package
 * database, and /var/lib/devios): no release has those files, so the first
 * update after an install took them for dropped files and removed them */
/* a file of this computer and of no release (its name, its keys, what was kept of the system before): an update takes away every file in the list that
 * the new release does not have, so these must not be in it.  An image for one computer names its own ones in the file below; of --also's folder
 * only the kernel's parts and the add-ons are DeviOS's */
#define INSTALLER_PARTS "/usr/share/devios/installer"
#define OWN_FILES INSTALLER_PARTS "/own-files"
static int computers_own(const char *rel)
{
    static char *own;
    static int asked;
    if (also && from == also) return strncmp(rel, "/boot/", 6) && strncmp(rel, "/lib/modules/", 13) && strcmp(rel, "/etc/devios-release");
    if (!asked) {
        void *d = 0;
        size_t n = 0;
        asked = 1;
        if (!vfs_read_all(SRC OWN_FILES, &d, &n, 1u << 16) && (own = kzalloc(n + 1))) memcpy(own, d, n);
        kmfree(d);
    }
    size_t l = strlen(rel);
    for (const char *p = own; p && *p; ) {
        if (!strncmp(p, rel, l) && (p[l] == '\n' || !p[l])) return 1;
        p = strchr(p, '\n');
        if (p) p++;
    }
    return 0;
}

static void list_add(struct copyst *c, const char *rel, uint64_t size, const uint8_t *sha)
{
    if (!strncmp(rel, "/var/lib/dvpkg/", 15) || !strncmp(rel, "/var/lib/devios/", 16) || computers_own(rel)) return;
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
/* the mode a file gets on the drive, from the one it has on the medium: a program 0755, a private file (a key: no bits for group and others) stays private,
 * everything else 0644.  A medium that knows no modes says 0 */
static uint32_t drive_mode(uint32_t mode, int bin)
{
    mode &= 0777;
    if (bin) return 0755;
    if (mode && !(mode & 077)) return mode & 0100 ? 0700 : 0600;
    return mode & 0111 ? 0755 : 0644;
}

static int inst_chmod(const char *path, uint32_t mode) { return (int)dv_syscall(90, (long)path, (long)mode, 0, 0, 0, 0); }

static int copy_fn(const char *rel, int isdir, uint64_t size, void *arg)
{
    struct copyst *c = arg;
    char *s = kmalloc(VFS_PATH_MAX), *d = kmalloc(VFS_PATH_MAX);
    int rc = (!s || !d) ? -ENOMEM : 0;
    if (rc) goto out;
    size_t al = also ? strlen(also) : 0;
    if (al && from != also && !strncmp(rel, also, al) && (!rel[al] || rel[al] == '/')) { rc = 1; goto out; }     /* DIR lies on the medium itself: not as a folder */
    if (!isdir && from != also && has_also(rel)) goto out;
    /* the start from memory's own parts (tools/mkramimg.sh INSTALLER=1: kernel, devios.efi, install.ko, own-files, keep.list): what
     * this install needs of them it reads from there or from --also; on the drive they were files of no release (the first update
     * took them away again).  Every other file of the medium is a package's or data/'s: an image carries a package whole or not at all */
    if (from != also && !strncmp(rel, INSTALLER_PARTS, sizeof INSTALLER_PARTS - 1) &&
        (!rel[sizeof INSTALLER_PARTS - 1] || rel[sizeof INSTALLER_PARTS - 1] == '/')) { rc = 1; goto out; }
    ksnprintf(s, VFS_PATH_MAX, "%s%s", from, rel);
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
        struct vfs_stat ms;
        c->skipped++;
        if ((st.mode & 077) && !vfs_stat(s, &ms) && !(drive_mode(ms.mode, 0) & 077)) inst_chmod(d, 0600);       /* it is private on the medium: here too */
        if (!hash_src(s, c->buf, sum)) list_add(c, rel, size, sum);
        goto out;
    }
    vfs_file *in = vfs_open(s, O_RDONLY, 0, &rc), *o = 0;
    /* programs keep their exec bit (the media's mode, or a bin
     * directory): dvsh is a ring-3 program and execs them by their mode */
    struct vfs_stat ss;
    uint32_t fmode = drive_mode(vfs_stat(s, &ss) == 0 ? ss.mode : 0, !strncmp(rel, "/bin/", 5) || !strncmp(rel, "/sbin/", 6) || !strncmp(rel, "/usr/bin/", 9));
    if (!(fmode & 077) && vfs_stat(d, &st) == 0) inst_chmod(d, fmode);        /* before its content is there */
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
            o = vfs_open(path, O_WRONLY | O_CREAT | O_TRUNC, drive_mode(mode, 0), &rc);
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
    char p[VFS_PATH_MAX];
    ksnprintf(p, sizeof p, "%s%s", has_also(path) ? also : SRC, path);
    return vfs_read_all(p, data, len, max);
}

static int disk_rw(uint64_t lba, uint32_t n, void *buf, int wr)
{
    size_t b = (size_t)n * 512, o = 0;
    while (o < b) {                             /* a drive's node takes a part of a long piece */
        ssize_t r = wr ? vfs_pwrite(disk, (uint8_t *)buf + o, b - o, lba * 512 + o) : vfs_pread(disk, (uint8_t *)buf + o, b - o, lba * 512 + o);
        if (r <= 0 || r % 512) return r < 0 ? (int)r : -EIO;
        o += (size_t)r;
    }
    return 0;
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

/* nvme.ko that belongs to a kernel.bin: 0 or why not */
static const char *extra_file(const void *ker, size_t lk, void **ko, size_t *kn)
{
    char abi[17], p[64];
    *ko = 0;
    if (!bootx_kabi(ker, lk, abi)) return "/boot/kernel.bin does not say which add-ons are its own";
    ksnprintf(p, sizeof p, "/lib/modules/%s/nvme.ko", abi);
    return read_media(p, ko, kn, BOOTX_MAX) ? "there is no nvme.ko for /boot/kernel.bin: it could not start from an NVMe drive" : 0;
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
    if (fresh || own_part) {                    /* an NVMe drive: nvme.ko beside the kernel */
        void *ko = 0;
        size_t kn = 0;
        const char *w = extra_file(ker, lk, &ko, &kn);
        struct inst_extra x = { (uint64_t)(uintptr_t)ko, kn };
        rc = w ? -EINVAL : io(INSTIO_EXTRA, &x);
        kmfree(ko);
        if (rc) { ksnprintf(why, wcap, "%s", w ? w : "nvme.ko cannot be handed over"); goto out; }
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

/* ------------------------------------------ which drive, and beside others */
#define ROOT_LEAST (16ull << 21)                /* 16 GiB in sectors; at most 200 GiB */
#define ROOT_MOST  (200ull << 21)
static const char *const EFI_TO = "EFI/DeviOS/devios.efi", *const ENTRY_TO = "loader/entries/devios.conf";

static const char *gb(uint64_t sectors)
{
    static char b[4][24];
    static int i;
    i = (i + 1) & 3;
    ksnprintf(b[i], sizeof b[i], "%llu.%llu GB", (unsigned long long)(sectors / 1953125), (unsigned long long)(sectors % 1953125 * 10 / 1953125));
    return b[i];
}

/* the menu's two files on the drive's EFI partition: 0 or why not; write 0: only looks */
static const char *menu_files(int write)
{
    static char conf[128];
    int e = bs_esp(&tab);
    if (own_part) return 0;                     /* its entry is there already (docs/nvme-root.md); not one sector of that partition is written */
    if (fresh && e >= 0) {                      /* our own EFI partition: the firmware starts BOOTX64.EFI by itself */
        struct fa_file o[2] = { { EFI_TO, efi, (uint32_t)efi_len }, { "EFI/BOOT/BOOTX64.EFI", efi, (uint32_t)efi_len } };
        fa_any = 1;
        return fa_menu(disk_rw, tab.p[e].lba, tab.p[e].n, o, 2, write);
    }
    if (e < 0) return "it has no EFI partition (a start menu on another drive does not count)";
    ksnprintf(conf, sizeof conf, "title   DeviOS\nefi     /EFI/DeviOS/devios.efi\noptions disk=%08x\n", plan.sig);
    struct fa_file f[2] = { { EFI_TO, efi, (uint32_t)efi_len }, { ENTRY_TO, conf, (uint32_t)strlen(conf) } };
    return fa_menu(disk_rw, tab.p[e].lba, tab.p[e].n, f, 2, write);
}

static const char OWN[] = "this is a DeviOS's own drive";
static int cut_off;             /* an install was cut off in the drive's table: the old one goes back first */

/* can DeviOS go beside what is on the drive that is open as `disk`?  Fills tab and plan; writes nothing */
static const char *beside_look(uint64_t sectors)
{
    uint8_t rnd[52];
    bs_free(&tab);
    if (!efi && read_media("/boot/devios.efi", (void **)&efi, &efi_len, 1 << 20)) { efi = 0; return "this medium has no devios.efi"; }
    if ((cut_off = bs_cut_off(&tab, disk_rw, sectors))) return "an install was cut off in its partition table";
    const char *w = bs_read(&tab, disk_rw, sectors);
    if (!w) w = bs_place(&tab, &plan, ROOT_LEAST, ROOT_MOST);
    if (!w && dv_syscall(318, (long)rnd, sizeof rnd, 0, 0, 0, 0) != (long)sizeof rnd) w = "no random numbers";
    if (!w) w = bs_make(&tab, &plan, rnd);
    return w ? w : menu_files(0);
}

static int is_nvme(const struct inst_drive *d) { return !strncmp(d->name, "nvme", 4); }

/* what an NVMe drive needs, before anything is asked or written: 0 or why not */
static const char *whole_nvme(const struct inst_drive *d)
{
    void *k = 0, *ko = 0;
    size_t n = 0, kn = 0;
    static char why[96];
    if (d->bytes != 512) { ksnprintf(why, sizeof why, "its sectors have %u bytes: DeviOS can read it, not start from it", d->bytes); return why; }
    if (d->sectors < ESP_SECTORS + AREA_SECTORS + ROOT_LEAST) return "it is too small";
    if (!efi && read_media("/boot/devios.efi", (void **)&efi, &efi_len, 1 << 20)) { efi = 0; return "this medium has no devios.efi"; }
    if (read_media("/boot/kernel.bin", &k, &n, BOOTX_AT * 512u)) return "there is no /boot/kernel.bin, or it is too big";
    const char *w = extra_file(k, n, &ko, &kn);
    kmfree(k);
    kmfree(ko);
    return w;
}

static int open_disk(const char *name)
{
    char p[32];
    int rc;
    if (disk) vfs_close(disk);
    ksnprintf(p, sizeof p, "/dev/%s", name);
    disk = vfs_open(p, O_RDWR, 0, &rc);
    return disk ? 0 : rc;
}

/* beside 0: all of the drive, 1: our places, 2: the table alone */
static int choose_drive(const struct inst_drive *d, int beside)
{
    static struct inst_choose c;
    memset(&c, 0, sizeof c);
    strlcpy(c.model, d->model, sizeof c.model);
    strlcpy(c.serial, d->serial, sizeof c.serial);
    if (beside) {
        int e = bs_esp(&tab), n = 0;
        if (beside == 1) {
            c.range[0].lba = plan.area; c.range[0].n = AREA_SECTORS;
            c.range[1].lba = plan.root; c.range[1].n = plan.root_n;
            n = 2;
        }
        for (int i = 0; i < tab.nraw; i++, n++) { c.range[n].lba = tab.raw[i].lba; c.range[n].n = tab.raw[i].n; }
        if (beside == 1 && !own_part) { c.range[n].lba = tab.p[e].lba; c.range[n++].n = tab.p[e].n; }
        c.nranges = (uint32_t)n;
    }
    return io(INSTIO_CHOOSE, &c);
}

/* the drives there are, by name (NVMe drives answer in any order) */
static int drives(struct inst_drive d[8])
{
    int n = 0;
    for (; n < 8; n++) { d[n].i = (uint32_t)n; if (io(INSTIO_DRIVE, &d[n])) break; }
    for (int i = 1; i < n; i++)
        for (int k = i; k && strcmp(d[k - 1].name, d[k].name) > 0; k--) { struct inst_drive x = d[k]; d[k] = d[k - 1]; d[k - 1] = x; }
    return n;
}

/* the word that lets a drive be erased, on the screen; 0: another key or word */
static int typed(void)
{
    char w[8];
    int n = 0;
    for (;;) {
        w[n] = 0;
        ksnprintf(det_rate, sizeof det_rate, "EVERYTHING ON IT IS LOST. Type ERASE and press Enter: %s_      Esc goes back.", w);
        screen_text(T_LINE, "");
        int k = key();
        if (k == KEY_ENTER) return !strcmp(w, "ERASE");
        if (k == KEY_ESC || k == KEY_DELETE) return 0;
        if (k == KEY_BACKSPACE) { if (n) n--; continue; }
        if (k < KEY_A || k > KEY_A + 25 || n == 7) continue;
        w[n++] = (char)('A' + k - KEY_A);
    }
}

/* one line from the terminal; 0: it ended */
static int ask(const char *q, char *to, size_t cap)
{
    size_t n = 0;
    char c;
    dv_write(1, q, strlen(q));
    while (dv_read(0, &c, 1) == 1) {
        if (c == '\n' || c == '\r') { to[n] = 0; return 1; }
        if (n + 1 < cap) to[n++] = c;
    }
    return 0;
}

static void uuid_text(char to[40], const uint8_t u[16])     /* as Linux writes a GPT's UUIDs */
{
    ksnprintf(to, 40, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", u[3], u[2], u[1], u[0], u[5], u[4], u[7], u[6], u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
}
static int uuid_read(uint8_t u[16], const char *s)
{
    static const uint8_t at[16] = { 3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15 };
    int k = 0;
    if (strlen(s) != 36) return -EINVAL;
    for (int i = 0; i < 36; ) {
        if (i == 8 || i == 13 || i == 18 || i == 23) { if (s[i++] != '-') return -EINVAL; continue; }
        int v = 0;
        for (int j = 0; j < 2; j++, i++) {
            int c = s[i] >= 'A' && s[i] <= 'F' ? s[i] + 32 : s[i];
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return -EINVAL;
            v = v * 16 + (c <= '9' ? c - '0' : c - 'a' + 10);
        }
        u[at[k++]] = (uint8_t)v;
    }
    return 0;
}

/* --partition: the one partition with that UUID goes, DeviOS takes its place, and nothing else on the drive is written: install.ko lets writes through
 * to our two places and the table's sectors only.  After a cut the same command goes on: with the old table it is as if nothing had been, with
 * half of the new one the old one is put back first, with the new one our own unfinished partitions are there */
static const char *choice_part(const struct inst_drive *d, int cut)
{
    static char why[200];
    uint8_t rnd[52];
    char a[64], l[200];
    const char *w, *gone = "nothing was written";
    if (cut) {
        if (!ask("An install was cut off here while it changed the partition table. Type ERASE to go on with it, anything else stops: ", a, sizeof a) || strcmp(a, "ERASE"))
            return "ERASE was not typed, nothing was written";
        if (choose_drive(d, 2)) return "the drive cannot be opened for writing (something uses it?)";
        if ((w = bs_back(&tab))) return w;
        io_n(INSTIO_FLUSH, 0);
        klog(KLOG_NOTICE, "install: the partition table from before the install that was cut off is back");
        bs_free(&tab);
        if ((w = bs_read(&tab, disk_rw, d->sectors))) return w;
        gone = "the table from before the install is back";
    }
    w = bs_give_up(&tab, want_part);
    int given = !w;
    const char *p = bs_place(&tab, &plan, ROOT_LEAST, ~0ull);
    if (!plan.again && !given) p = w;           /* neither that partition nor an install that was cut off */
    if (!p && plan.again == 2) p = "DeviOS is installed there already";
    if (!p && plan.again && given) p = "there is an unfinished DeviOS beside that partition";
    if (!p && dv_syscall(318, (long)rnd, sizeof rnd, 0, 0, 0, 0) != (long)sizeof rnd) p = "no random numbers";
    if (!p) p = bs_make(&tab, &plan, rnd);
    if (p) { ksnprintf(why, sizeof why, "%s; %s", p, gone); return why; }
    if (!cut) {
        if (given) ksnprintf(l, sizeof l, "EVERYTHING IN PARTITION %d IS LOST, for good; the others stay. Type ERASE to install DeviOS in its place, anything else stops: ", tab.gone);
        else ksnprintf(l, sizeof l, "An install was cut off here: DeviOS's own two partitions are not finished. Type ERASE to begin them again, anything else stops: ");
        if (!ask(l, a, sizeof a) || strcmp(a, "ERASE")) return "ERASE was not typed, nothing was written";
    }
    klog(KLOG_NOTICE, "install: chosen: /dev/%s, %s", d->name, given ? "the place of one partition" : "the install that was cut off");
    it = *d;
    shared = 1;
    return choose_drive(d, 1) ? "the drive's places cannot be opened for writing (something uses it?)" : 0;
}

/* the same in a terminal (--hand), NVMe drives only (with --partition SATA drives too).  The drive has to be named by its model and its serial number: a number in a list or a name like
 * nvme0n1 says nothing about what lies on it, and can be another drive's at the next start */
static const char *choice_hand(void)
{
    static struct inst_drive d[8];
    char a[64], l[200];
    int n = drives(d), at = -1, same = 0;
    if (!n) return own_part ? "there is no drive here that DeviOS can go on" : "there is no NVMe drive here";
    /* serial numbers and UUIDs are said in the terminal only, not in the log */
    for (int i = 0; i < n; i++) {
        ksnprintf(l, sizeof l, "drive %d: %s|%s   %s, /dev/%s\n", i + 1, d[i].model, d[i].serial, gb(d[i].sectors), d[i].name);
        dv_write(1, l, strlen(l));
        klog(KLOG_NOTICE, "install: drive %d: /dev/%s, %s, %s", i + 1, d[i].name, d[i].model, gb(d[i].sectors));
    }
    if (!want_model[0] || !want_serial[0]) return "say which drive: --drive 'MODEL|SERIAL', both as in the list above; nothing was written";
    for (int i = 0; i < n; i++) if (!strcmp(d[i].model, want_model) && !strcmp(d[i].serial, want_serial)) { at = i; same++; }
    if (!same) return "no drive in the list has that model and that serial number; nothing was written";
    if (same > 1) return "more than one drive has that model and serial number; nothing was written";
    const char *no = whole_nvme(&d[at]);
    if (no) return no;
    if (open_disk(d[at].name)) return "the drive cannot be opened";
    int cut = 0;
    if (own_part) {
        bs_free(&tab);
        if (!(cut = bs_cut_off(&tab, disk_rw, d[at].sectors)) && (no = bs_read(&tab, disk_rw, d[at].sectors))) return no;
    } else beside_look(d[at].sectors);
    ksnprintf(l, sizeof l, "\n%s, serial %s, %s. On it now:\n", d[at].model, d[at].serial, gb(d[at].sectors));
    dv_write(1, l, strlen(l));
    for (int i = 0; i < tab.np && !cut; i++) {
        char u[40];
        uuid_text(u, tab.p[i].uuid);
        ksnprintf(l, sizeof l, "  partition %d: %s, %s, PARTUUID %s\n", tab.p[i].no, tab.p[i].what, gb(tab.p[i].n), tab.gpt ? u : "-");
        dv_write(1, l, strlen(l));
    }
    if (own_part) return choice_part(&d[at], cut);
    if (!tab.np) dv_write(1, "  no partitions that can be read\n", 33);
    if (!ask("EVERYTHING ON IT IS LOST, for good. Type ERASE to install DeviOS on the whole drive, anything else stops: ", a, sizeof a) || strcmp(a, "ERASE"))
        return "ERASE was not typed, nothing was written";
    klog(KLOG_NOTICE, "install: chosen: /dev/%s, the whole drive", d[at].name);
    it = d[at];
    fresh = shared = 1;
    return choose_drive(&d[at], 0) ? "the chosen drive cannot be opened for writing (something uses it?)" : 0;
}

/* the chosen NVMe drive gets its new table; then the places in it are planned, and only they stay writable */
static const char *fresh_table(void)
{
    uint8_t rnd[52];
    if (dv_syscall(318, (long)rnd, sizeof rnd, 0, 0, 0, 0) != (long)sizeof rnd) return "no random numbers";
    const char *w = bs_fresh(disk_rw, it.sectors, rnd);
    if (!w && io_n(INSTIO_FLUSH, 0)) w = "flushing the disk cache failed";
    if (w) return w;
    klog(KLOG_NOTICE, "install: %s has a new partition table and an EFI partition", it.name);
    bs_free(&tab);
    if (dv_syscall(318, (long)rnd, sizeof rnd, 0, 0, 0, 0) != (long)sizeof rnd) return "no random numbers";
    if ((w = bs_read(&tab, disk_rw, it.sectors)) || (w = bs_place(&tab, &plan, ROOT_LEAST, ~0ull)) || (w = bs_make(&tab, &plan, rnd)) || (w = menu_files(0))) return w;
    return choose_drive(&it, 1) ? "the drive's places cannot be opened for writing" : 0;
}

/* the screen with the drives and the two ways; 0: chosen, or why nothing was */
static const char *choice(void)
{
    static struct inst_drive d[8];
    int n = drives(d), at = -1;
    if (!n) return "no candidate disk";
    for (int i = 0; i < n; i++) klog(KLOG_NOTICE, "install: drive %d: /dev/%s, %s, %s", i + 1, d[i].name, d[i].model, gb(d[i].sectors));
    if (want_serial[0]) {                       /* the flag file answers */
        for (int i = 0; i < n; i++) if (!strcmp(d[i].model, want_model) && !strcmp(d[i].serial, want_serial)) at = i;
        if (at < 0) return "the drive that the medium names is not here";
    }
    for (;;) {
        char l[INST_DET][120];
        int k = 0, i;
        if (at < 0) {
            det_nlog = 0;
            for (i = 0; i < n; i++) { ksnprintf(l[0], sizeof l[0], "%d   %s, %s, serial %s", i + 1, d[i].model, gb(d[i].sectors), d[i].serial); det_push(l[0]); }
            det_target[0] = det_steps[0] = det_file[0] = det_rate[0] = 0;
            strlcpy(det_target, "Press its number. Esc restarts the computer. Nothing is written before you confirm.", sizeof det_target);
            strlcpy(st_head, "Which drive is for DeviOS?", sizeof st_head);
            screen_text(T_LINE, "");
            klog(KLOG_NOTICE, "install: asks for the drive");
            k = key();
            if (k == KEY_ESC || k == KEY_DELETE) restart_now("nothing was chosen");
            if (k >= KEY_1 && k < KEY_1 + n) at = k - KEY_1;
            continue;
        }
        if (open_disk(d[at].name)) return "the drive cannot be opened";
        const char *no = beside_look(d[at].sectors), *never = 0;
        if (is_nvme(&d[at])) { no = "an NVMe drive is taken whole or not at all"; cut_off = 0; never = whole_nvme(&d[at]); }
        ksnprintf(det_target, sizeof det_target, "%s, %s, serial %s", d[at].model, gb(d[at].sectors), d[at].serial);
        det_nlog = 0;
        for (i = 0; i < tab.np && i < 8; i++) { ksnprintf(l[0], sizeof l[0], "Partition %d: %s, %s", tab.p[i].no, tab.p[i].what, gb(tab.p[i].n)); det_push(l[0]); }
        if (cut_off) strlcpy(det_steps, "B   beside them: an install was cut off here, the partition table from before it is put back first", sizeof det_steps);
        else if (no) ksnprintf(det_steps, sizeof det_steps, "Not beside them: %s", no);
        else if (plan.again == 2) ksnprintf(det_steps, sizeof det_steps, "B   DeviOS is on it already, beside the others: only its menu entry is put back");
        else ksnprintf(det_steps, sizeof det_steps, "B   beside them: DeviOS takes %s of the free space, all else stays", gb(AREA_SECTORS + plan.root_n));
        int own = no && !strcmp(no, OWN);
        strlcpy(det_file, own ? "W   the whole drive, as now: DeviOS is on it; it is made new, your files stay" : "W   the whole drive: everything on it is erased", sizeof det_file);
        if (never) ksnprintf(det_file, sizeof det_file, "Not the whole drive: %s", never);
        klog(KLOG_NOTICE, "install: drive %d: beside others: %s", at + 1, no ? no : "possible");
        if (never) klog(KLOG_NOTICE, "install: drive %d: the whole drive: %s", at + 1, never);
        if (want_place[0]) k = !strcmp(want_place, "beside") ? KEY_B : !strcmp(want_place, "whole") ? KEY_W : 0;
        else {
            strlcpy(st_head, "Beside what is there, or the whole drive?", sizeof st_head);
            strlcpy(det_rate, never ? "Press Esc for another drive." : no && !cut_off ? "Press W, or Esc for another drive." : "Press B or W, or Esc for another drive.", sizeof det_rate);
            screen_text(T_LINE, "");
            k = key();
            if (k == KEY_DELETE) restart_now("nothing was chosen");
            if (k == KEY_ESC) { at = -1; continue; }
        }
        if (k == KEY_B && no && !cut_off) { if (want_place[0]) return no; continue; }
        if (k == KEY_W && never) { if (want_place[0]) return never; continue; }
        if (k != KEY_B && k != KEY_W) { if (want_place[0]) return "place= is neither beside nor whole"; continue; }
        if (!want_place[0]) {
            if (k == KEY_B) det_file[0] = 0;
            else det_steps[0] = 0;
            strlcpy(st_head, k == KEY_B ? "Install DeviOS beside the others?" : "Erase this drive and install DeviOS?", sizeof st_head);
            if (k == KEY_W && !own) { if (!typed()) continue; }
            else {
                strlcpy(det_rate, "Press Y to begin. Any other key goes back.", sizeof det_rate);
                screen_text(T_LINE, "");
                if (key() != KEY_Y) continue;
            }
        }
        if (k == KEY_B && cut_off) {
            const char *w = choose_drive(&d[at], 2) ? "the chosen drive cannot be opened for writing" : bs_back(&tab);
            if (w) return w;
            io_n(INSTIO_FLUSH, 0);
            klog(KLOG_NOTICE, "install: the partition table from before the install that was cut off is back");
            continue;                           /* and look again */
        }
        shared = k == KEY_B;
        klog(KLOG_NOTICE, "install: chosen: /dev/%s, %s", d[at].name, shared ? "beside others" : "the whole drive");
        det_nlog = 0;
        det_steps[0] = det_file[0] = det_rate[0] = 0;
        if (choose_drive(&d[at], shared)) return "the chosen drive cannot be opened for writing";
        if (is_nvme(&d[at])) { it = d[at]; fresh = shared = 1; }
        return 0;
    }
}

/* the partition of the target that begins at lba */
static int part_at(const char *drive, int no, uint64_t n, char *part, size_t cap)
{
    char p[40];
    struct vfs_stat st;
    size_t l = strlen(drive);
    ksnprintf(part, cap, "%s%s%d", drive, l && drive[l - 1] >= '0' && drive[l - 1] <= '9' ? "p" : "", no);    /* sda1, nvme0n1p1 */
    ksnprintf(p, sizeof p, "/dev/%s", part);
    return vfs_stat(p, &st) || st.size != n * 512 ? -ENODEV : 0;
}

/* our two partitions in the drive's table; part: the root's name */
static const char *beside_parts(const struct inst_target *t, char *part, size_t cap)
{
    const char *w = bs_keep(&tab, &plan);
    if (!w && io_n(INSTIO_FLUSH, 0)) w = "flushing the disk cache failed";
    if (!w && !plan.again) w = bs_write(&tab);
    if (w) return w;
    if (io_n(INSTIO_FLUSH, 0) || io_n(INSTIO_RESCAN, 0) || part_at(t->name, plan.root_no, plan.root_n, part, cap)) {
        if (!plan.again) bs_back(&tab);
        return "the new partitions did not appear; the old table is back";
    }
    klog(KLOG_NOTICE, "install: %s: boot partition %d at %llu, root %d at %llu + %llu", fresh ? "the whole drive" : own_part ? "in the place of the partition that was given up" : "beside others", plan.area_no, (unsigned long long)plan.area,
         plan.root_no, (unsigned long long)plan.root, (unsigned long long)plan.root_n);
    return 0;
}

/* An NVMe drive's first start is a try (kernel/bootslot.h) of the kernel in slot A, with no other one behind it: the core's watch (trywd.c) restarts the computer
 * when no desktop comes, and devios.efi then takes the way back that the menu entry names (else-ram=) instead of the same kernel again.  60 s after the first
 * desktop the kernel confirms itself, and all is as on every other drive */
static const char *first_start(void)
{
    uint8_t s[512];
    if (disk_rw(plan.area + BOOTSLOT_LBA_A, 1, s, 0) || memcmp(s + 4, "DVKL", 4)) return "the kernel on the drive cannot be read";
    uint32_t n = (get_le32(s + 8) - 0x100000u + 511) / 512, sum = 0;
    if (disk_rw(plan.area + BOOTSLOT_CTL_LBA, 1, s, 0)) return "the boot-control sector cannot be read";
    memset(s + BOOTSLOT_BLOCK_OFF, 0, BOOTSLOT_BLOCK_LEN);
    memcpy(s + 32, "DVSLOTS1", 8);
    put_le32(s + 40, plan.sig);
    put_le32(s + 52, BOOTSLOT_ST_ARMED);        /* +44 active and +48 try: slot A */
    put_le32(s + 56, n);
    put_le32(s + 96, 1);
    for (int i = 32; i < 128; i += 4) sum += get_le32(s + i);
    put_le32(s + 124, 0u - sum);
    return disk_rw(plan.area + BOOTSLOT_CTL_LBA, 1, s, 1) ? "the boot-control sector cannot be written" : 0;
}

/* the last steps: the identity, then the start menu */
static const char *beside_end(void)
{
    uint8_t s[1024];
    if (plan.again != 2) {
        if (disk_rw(plan.root + 2, 2, s, 0) || s[56] != 0x53 || s[57] != 0xEF) return "the new root cannot be read";
        const char *w = fresh || own_part ? first_start() : 0;
        if (!w) w = bs_done(&tab, &plan, s + 104);
        if (w) return w;
        if (io_n(INSTIO_FLUSH, 0)) return "flushing the disk cache failed";
    }
    const char *w = menu_files(1);
    if (w) return w;
    if (fresh || own_part) klog(KLOG_NOTICE, "install: the drive starts DeviOS by UEFI");
    else klog(KLOG_NOTICE, "install: the start menu has DeviOS (disk=%08x); the other system stays its default", plan.sig);
    return io_n(INSTIO_FLUSH, 0) ? "flushing the disk cache failed" : 0;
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

static int mount_media(void)
{
    struct inst_mount m;
    memset(&m, 0, sizeof m);
    strlcpy(m.dst, SRC, sizeof m.dst);
    strlcpy(m.fstype, "media", sizeof m.fstype);
    m.ro = 1;
    return io(INSTIO_MOUNT, &m);
}

static int install_run(void)
{
    char why[160];
    uint64_t t0 = clock_ms(), ts;
    struct inst_target t;
    memset(&t, 0, sizeof t);
    int rc = 0;
    if (choose) {
        if ((rc = mount_media())) return fail("cannot read the boot medium");
        const char *w = hand ? choice_hand() : choice();
        if (w) return fail(w);
    }
    rc = io(INSTIO_TARGET, &t);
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
    if (!choose && (rc = mount_media())) return fail(rc == -ENOENT ? "the boot medium is not a media root" : "cannot read the boot medium");
    vfs_mkdir_p(DST, 0755);
    if (shared && plan.again == 2) {            /* only the menu */
        const char *w = beside_end();
        if (w) return fail(w);
        klog(KLOG_NOTICE, "install: done build %s", build);
        screen_text(T_HEAD, "Restarting...");
        task_sleep_ms(500);
        io_n(INSTIO_RESTART, 60000);
        for (;;) task_sleep_ms(1000);
    }
    int update = !shared && is_installed(part, media_kernel_sectors());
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
        if (shared) {
            const char *w = fresh ? fresh_table() : 0;
            if (!w) w = beside_parts(&t, part, sizeof part);
            if (w) return fail(w);
        } else if (partition(&t, why, sizeof why)) return fail(why);
        progress(1, "format");
        ksnprintf(why, sizeof why, "/dev/%s", part);
        if (vfs_stat(why, &pst)) return fail("DeviOS's partition did not appear");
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
    if (also) walk(also, "", &sw, 0);
    progress(5, "copy");
    ts = clock_ms();
    struct walkfn cf = { copy_fn, &c };
    if (!(rc = walk(SRC, "", &cf, 0)) && also) { from = also; rc = walk(also, "", &cf, 0); from = SRC; }
    if (rc) return fail(c.why[0] ? c.why : kstrerror(rc));
    uint64_t ms = clock_ms() - ts;
    klog(KLOG_INFO, "install: copied %u files (%llu bytes) in %llu ms, %llu KB/s%s", c.files,
         (unsigned long long)c.bytes, (unsigned long long)ms, (unsigned long long)(ms ? c.bytes / ms : 0),
         update ? " (kept files not replaced)" : "");
    /* settings */
    progress(91, "settings");
    char rel[96];
    /* the same bytes as the medium's own file (kernel/update.c): the read-back check compares them */
    int rl = media_number > 0 && media_point > 0 ? ksnprintf(rel, sizeof rel, "build=%s\nnumber=%d\npoint=%d\n", build, media_number, media_point)
           : media_number > 0 ? ksnprintf(rel, sizeof rel, "build=%s\nnumber=%d\n", build, media_number)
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
    if (shared) {
        const char *w = beside_end();
        if (w) return fail(w);
    }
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
    if (hand) {
        klog(KLOG_NOTICE, "install: done build %s: restart the computer and let it start from %s", build, it.model);
        return 0;
    }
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

/* MODEL|SERIAL */
static void drive_named(const char *d)
{
    size_t k = 0;
    for (; *d && *d != '|' && *d != '\n' && k < sizeof want_model - 1; ) want_model[k++] = *d++;
    for (k = 0, d += *d == '|'; *d && *d != '\n' && k < sizeof want_serial - 1; ) want_serial[k++] = *d++;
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
    choose = strstr(flag, "choose=1") != 0;
    char *d = strstr(flag, "drive="), *p = strstr(flag, "place=");
    if (d && p) {
        size_t k;
        drive_named(d + 6);
        for (k = 0, p += 6; *p > ' ' && k < sizeof want_place - 1; ) want_place[k++] = *p++;
        choose = 1;
    }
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
        if (!strncmp(l, "point=", 6)) media_point = (int)kstrtol(l + 6, 0, 10);
        l = strchr(l, '\n');
        if (l) l++;
    }
    kmfree(d);
    if (media_point < 0) media_point = 0;
    return num < 0 ? 0 : num;
}

/* --hand */
static int by_hand(int argc, char **argv)
{
    for (int i = 2; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "--also")) {
            size_t l = strlen(argv[i + 1]);
            while (l > 1 && argv[i + 1][l - 1] == '/') argv[i + 1][--l] = 0;
            also = argv[i + 1];
        }
        else if (!strcmp(argv[i], "--drive")) drive_named(argv[i + 1]);
        else if (!strcmp(argv[i], "--partition")) {
            if (uuid_read(want_part, argv[i + 1])) { klog(KLOG_ERR, "dv-install: --partition wants a PARTUUID, as in the list; nothing was written"); return 2; }
            own_part = 1;
        }
        else argc = 1;
    }
    if (argc < 2 || argc % 2) { klog(KLOG_ERR, "dv-install: usage: dv-install --hand --drive 'MODEL|SERIAL' [--partition PARTUUID] [--also DIR]"); return 2; }
    int rc = io_n(INSTIO_HAND, own_part);       /* 1: one partition given up, and then a SATA drive can be named too */
    if (rc) {
        klog(KLOG_ERR, "dv-install: %s", rc == -EBUSY ? "only in a DeviOS that runs from memory, and one at a time" : kstrerror(rc));
        return 1;
    }
    hand = choose = 1;
    media_number = debug_build_number();
    strlcpy(build, debug_build_id(), sizeof build);
    void *d = 0;
    size_t n;
    if (has_also("/etc/devios-release") && !read_media("/etc/devios-release", &d, &n, 4096)) {      /* the files under DIR are of this build */
        char *b = strstr(d, "build="), *u = strstr(d, "number=");
        size_t k = 0;
        for (b = b ? b + 6 : ""; b[k] > ' ' && k < sizeof build - 1; k++) build[k] = b[k];
        build[k] = 0;
        media_number = u ? (int)kstrtol(u + 7, 0, 10) : 0;
        char *pp = strstr(d, "point=");
        media_point = pp ? (int)kstrtol(pp + 6, 0, 10) : 0;
        if (media_point < 0) media_point = 0;
        kmfree(d);
    }
    return install_run() < 0;
}

int main(int argc, char **argv)
{
    int e;
    if (!(dev = vfs_open("/dev/install", O_RDWR, 0, &e))) {
        klog(KLOG_ERR, "install: failed dv-install: no /dev/install (%s): not an installer boot", kstrerror(e));
        return 1;
    }
    if (argc > 1 && !strcmp(argv[1], "--hand")) return by_hand(argc, argv);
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
