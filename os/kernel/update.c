/* update.c -- DeviOS updates itself from the PC's update
 * feed (docs/update-contract.md).  The core, the devios-update
 * command and automatic mode; the Software Update app is update_app.c.
 *
 * An INSTALLED system updates from its disk (its root is XFS on the disk it
 * booted from).  Netboot media run the updater too: it stages the feed in the
 * RAM root (the heap grows into the high arena), applies it there, and leaves
 * the drive's boot region alone -- a restart would only reload the same media.
 *
 *   check   latest.json + .sig from the feed, the ECDSA P-256 signature
 *           against /etc/devios/update-key.pem, the build against
 *           /etc/devios-release (an older build is refused unless asked
 *           for by --to); the files whose SHA-256 differs from the
 *           installed list (/var/lib/devios/update-files.txt).
 *   fetch   files/<sha256> into /var/cache/devios-update/, each checked
 *           for its size and SHA-256.
 *   apply   programs and data (a temporary file, then a rename over the old
 *           one), then /boot files and the boot region through the
 *           installer's routine, files the build dropped are removed (never
 *           /home, never /etc/devios/update.conf), a configuration file
 *           the user changed is kept; last /etc/devios-release and the
 *           list.  Every old file goes to /var/lib/devios/rollback/ (one
 *           level) for --rollback; a failure part-way puts it all back.
 *   restart a new kernel or boot code needs one.  It is only ever OFFERED,
 *           never forced: automatic mode shows "Restart to
 *           finish" (a notification and the app's Restart now / Later) and
 *           waits; Later offers it again after update.remind_s (1 hour).
 *
 * Automatic mode (default on; /etc/devios/update.conf auto=0 turns it
 * off): a check at boot once the network is up, then every 2 minutes; a new
 * build is fetched and applied at once.
 *
 * Feed: url= in /etc/devios/update.conf; without one there are no updates.
 * Tests: cmdline update.url=, update.auto=0|1, update.every_s=, update.idle_s=
 * (the idle time after which it logs that it is NOT restarting), update.remind_s=
 * (fw_cfg, or /etc/devios/cmdline on the installed disk).
 *
 * Markers (contract section 5): "update: check <url> latest <id> installed
 * <id>", "update: available <id> files <n> fetch <bytes>", "update: fetched
 * <n> files <bytes> bytes in <ms> ms", "update: applied <id> changed <n>
 * removed <k> restart <yes|no>", "update: restarting into <id>",
 * "update: FAILED <reason>"; also "update: ready build <id> auto on|off",
 * "update: restart offered [again] for <id>", "update: no input for <n> s;
 * the restart into <id> waits for you (offered, never forced)",
 * "update: rolled back to <id> from <id> restart <yes|no>", "update: kept
 * your <path>". */
#include "update.h"
#include "update_int.h"
#include "apk.h"
#include "apk_fmt.h"
#include "pkg.h"
#include "klib.h"
#include "debug.h"
#include "task.h"
#include "clock.h"
#include "vfs.h"
#include "mem.h"
#include "net.h"
#include "proc.h"
#include "tls.h"
#include "crypto.h"
#include "x509.h"
#include "browser.h"
#include "input.h"
#include "ui.h"
#include "module.h"
#include "names.h"
#include "bootslot.h"
#include "update_progress.h"   /* the update notification's progress */
#ifdef UPD_RING3
#include "sw_ring3.h"          /* dv-software, the updater in ring 3 */
#include "sw_upd.h"            /* what it offers the window */
#include "sw_eng.h"
#endif
#ifndef UPD_TRUST_ONLY
#include "buildnum.h"          /* point releases: Build 289.1 */
#endif

int blk_booted_from_disk(void);              /* blk.c (disk_int.h) */

#define UPD_VERSION "r4u-2"           /* r4u-2: restarts are only offered (first package update) */

struct sbuf { char *p; size_t n, cap; int oom; };

static struct upd_status st;
static int busy, kick;
static int auto_spawned;   /* auto_task already spawned: never spawn it twice */
static uint64_t last_input_ms, applied_ms;
static char last_fail[160];

/* an update never holds the
 * CPU for long.  Tasks are cooperative and the updater's runs CPU 0's main
 * loop's turn: Build 204's delta rebuild of the 60 MB source tar ran 13 s
 * without a yield (no desktop, no log sender, no watchdog heartbeat; the
 * watchdog's limit is 10 s).  Every loop over a file's bytes calls breathe(),
 * which yields once 2 ms have passed since the last yield. */
static uint64_t breathe_us;
#ifdef UPD_RING3
int upd_gentle;                              /* a check in the background (sw_check.c) */
#endif
static void breathe(void)
{
    uint64_t t = clock_us();
    if (t - breathe_us < 2000) return;
#ifdef UPD_RING3
    if (upd_gentle) task_sleep_ms(t - breathe_us > 50000 ? 100 : (t - breathe_us) / 500);
    else
#endif
    task_yield();
    breathe_us = clock_us();
}

/* the SHA-256 of a buffer in 256 KiB steps, breathing between them */
static void sha256_slow(const void *d, size_t n, uint8_t out[32])
{
    struct sha256_ctx s;
    sha256_init(&s);
    for (size_t o = 0; o < n;) {
        size_t k = n - o > (256u << 10) ? (256u << 10) : n - o;
        sha256_update(&s, (const uint8_t *)d + o, k);
        o += k;
        breathe();
    }
    sha256_final(&s, out);
}

#ifndef UPD_TRUST_ONLY   /* the kernel's module trust (modtrust.c) builds only the manifest and trust parts */
/* ================================================================ status */
static void bump(void)
{
    st.gen++;
#ifdef UPD_RING3
    sw_status_set(&st);        /* the kernel's copy (the tray, Software, power-off) */
#endif
    if (st.installed)
        taskbar_set_update_badge(st.restart == 1 || st.core_pending ? 2 : (st.state == UPD_AVAILABLE || st.state == UPD_FETCHING ||
                                                   st.state == UPD_APPLYING) ? 1 : 0);
    update_app_refresh();
}

#ifdef UPD_RING3
/* what really travels, and the whole run on one bar.
 *
 * The network: each byte of a file counts once it is here (wire_bytes, counted where the download is written), and the
 * total is that plus what is still planned.  A delta that does not fit and the compressed copy that comes instead
 * raise the total; a broken download that goes on where it stopped does not.
 * The bar: downloading, unpacking and installing have the share of their work.  A byte over the network weighs
 * BAR_WIRE times one that is unpacked or written.  The bar never goes back: not when the total grows, and not when
 * the updater that went first hands over to the new one (bar_keep, bar_go_on). */
static uint64_t wire_bytes;                 /* the bytes the feed sent for files */
static struct {
    int on, lo, hi, last;                   /* percent: this run's part of the bar, the last one shown */
    int fi, nf;
    uint64_t w0;                            /* wire_bytes at the start */
    uint64_t cur, cur0, rem;                /* planned: this file, wire_bytes when it began, the files after it */
    uint64_t before, after;                 /* the other part of the same update: here already, still to come */
    uint64_t unp, nunp, inst;               /* bytes unpacked, to unpack, to install */
    uint64_t told, unp_ms;
} bar;
static int going_on;                        /* this run is the rest of one the old updater began */
static int run_away;                        /* the last run ended because nobody answered */
static int bar_pct(int state, int pct);
#endif
static void stage(int state, int pct, const char *text)
{
#ifdef UPD_RING3
    /* the whole run on one bar; the new updater, going on, looks again: no news for the owner */
    if (going_on && bar.on && (state == UPD_CHECKING || state == UPD_AVAILABLE)) { state = UPD_FETCHING; text = 0; }
    pct = bar_pct(state, pct);
#endif
    st.state = state;
    st.pct = pct;
    if (text) strlcpy(st.stage, text, sizeof st.stage);
    bump();
}

void upd_get_status(struct upd_status *out)
{
    long r;
    if (UPD_FWD("get_status", out, 0, 0, 0, &r)) return;    /* the updater package's */
#ifdef UPD_RING3
    if (!busy && sw_status_get(out) == 0) return;          /* whoever ran last (the daemon) */
#endif
    *out = st;
}

#ifdef UPD_RING3
/* this process's st from the kernel's copy (another process ran
 * since: the daemon, devios-update, Software) */
static int rel_point(void);
void upd_pull(void)
{
    struct upd_status k;
    if (busy || sw_status_get(&k) != 0 || (!k.build[0] && st.build[0])) return;      /* or one from before state_init (--fallback) */
    uint32_t g = st.gen;
    int on = st.auto_on;
    if (!k.built[0] && !strcmp(k.build, st.build)) strlcpy(k.built, st.built, sizeof k.built);      /* a rollback leaves it out */
    st = k;
    st.gen = g;
    st.auto_on = on;
    if (!upd_pt_there(&st)) {                       /* from a dv-software before point releases: these bytes were its notes */
        upd_pt_set(&st, 1, st.number > 0 ? rel_point() : 0);
        upd_pt_set(&st, 2, 0);
    }
}
#endif

static void say(struct uctx *c, const char *s)
{
    if (c->out >= 0) p_dprintf(c->out, "%s\n", s);
}

static int fail(struct uctx *c, int rc)
{
#ifdef UPD_RING3
    if (rc == -ECANCELED) {          /* the owner's Cancel: before the switch-over, nothing changed */
        klog(KLOG_NOTICE, "update: cancelled by the owner while downloading; nothing was changed");
        if (c->target[0]) sw_back_plain(c, rc, st.error, sizeof st.error);
        else sw_plain(rc, c->why, st.error, sizeof st.error);
        stage(st.latest[0] && strcmp(st.latest, st.build) ? UPD_AVAILABLE : UPD_UPTODATE, 0, "Cancelled");
        if (c->out >= 0) p_dprintf(2, "devios-update: cancelled; nothing was changed\n");
        return rc;
    }
#endif
    /* automatic mode logs a failure once until it changes */
    if (!c->automatic || strcmp(last_fail, c->why)) klog(KLOG_ERR, "update: FAILED %s", c->why);
    strlcpy(last_fail, c->why, sizeof last_fail);
#ifdef UPD_RING3
    if (c->target[0]) sw_back_plain(c, rc, st.error, sizeof st.error);      /* a build the owner chose */
    else sw_plain(rc, c->why, st.error, sizeof st.error);     /* the window shows words, never a code */
#else
    strlcpy(st.error, c->why, sizeof st.error);
#endif
    stage(UPD_FAILED, 0, 0);
    if (c->out >= 0) p_dprintf(2, "devios-update: %s\n", c->why);
    return rc < 0 ? rc : -EIO;
}

#ifdef UPD_RING3
/* a server that sends a byte now and then held the updater for ever.  One answer has a minute, and a second more for each
 * KB that came; Cancel ends it at once */
#define FETCH_MS 60000
static uint64_t lim_t0;
static int lim_cancel(void)
{
    static uint64_t at;
    static int was;
    uint64_t now = clock_ms();
    if (now - at >= 200) { at = now; was = sw_cancel_asked(); }
    return was;
}
static int (*lim_fn)(void);                      /* only while something is downloaded: a look at the server has no Cancel, and an old one is not for it */
static void lim_on(void) { lim_t0 = clock_ms(); lim_fn = st.state == UPD_CHECKING ? 0 : lim_cancel; task_limit(lim_t0 + FETCH_MS, lim_fn); }
static int lim_off(int e)
{
    task_limit(0, 0);
    return e == -EINTR ? (lim_fn && sw_cancel_asked() ? -ECANCELED : -ETIMEDOUT) : e;
}
/* nobody answered (the network or the server's computer is off): this computer is as it was, and so is
 * the status; sw_away() tells it to the window.  The log, the command's words and its exit code are as before */
static int gone_away(struct uctx *c, int rc)
{
    if (!c->automatic || strcmp(last_fail, c->why)) klog(KLOG_ERR, "update: FAILED %s", c->why);
    strlcpy(last_fail, c->why, sizeof last_fail);
    sw_away_set(1);
    if (st.state == UPD_CHECKING) {
        int s = c->was_state;
        if (s == UPD_CHECKING || s == UPD_FETCHING || s == UPD_APPLYING || s == UPD_BUILDING)     /* a run that never ended */
            s = st.restart || st.core_pending ? UPD_RESTART : st.checked ? UPD_UPTODATE : UPD_IDLE;
        stage(s, c->was_pct, c->was_stage);
    } else stage(UPD_AVAILABLE, 0, "An update is available");      /* while it was downloading: what is here stays here */
    if (c->out >= 0) p_dprintf(2, "devios-update: %s\n", c->why);
    return rc < 0 ? rc : -EIO;
}
#endif

#endif /* !UPD_TRUST_ONLY */
/* ============================================================= utilities */
static void hex32(const uint8_t *h, char *out)
{
    static const char d[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        out[2 * i] = d[h[i] >> 4];
        out[2 * i + 1] = d[h[i] & 15];
    }
    out[64] = 0;
}

static int is_hex64(const char *s)
{
    for (int i = 0; i < 64; i++)
        if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) return 0;
    return s[64] == 0;
}

static int id_ok(const char *s)
{
    size_t l = strlen(s);
    if (!l || l > 31) return 0;
    for (size_t i = 0; i < l; i++)
        if (!k_isalnum(s[i]) && s[i] != '-' && s[i] != '_' && s[i] != '.') return 0;
    return 1;
}

static int is_home(const char *p) { return !strcmp(p, "/home") || !strncmp(p, "/home/", 6); }

/* configuration files the installer keeps (install.c keep_path, minus /home) */
static int is_conf(const char *p)
{
    if (!strcmp(p, "/etc/timezone") || !strcmp(p, "/etc/hostname") || !strcmp(p, "/etc/passwd")) return 1;
    static const char ed[] = "/etc/devios/";       /* its length was the old name's: no .conf was kept */
    if (!strncmp(p, ed, sizeof ed - 1) && !strchr(p + sizeof ed - 1, '/')) {
        size_t l = strlen(p);
        return l > sizeof ed - 1 + 5 && !strcmp(p + l - 5, ".conf");
    }
    return 0;
}

/* a path the feed may write */
static int path_ok(const char *p)
{
    static const char *const no[] = { "/dev/", "/proc/", "/tmp/", "/mnt/", "/media/", P_VAR "/", P_CACHE "/", P_CACHE_OLD "/" };
    size_t l = strlen(p);
    if (l < 2 || l > 512 || p[0] != '/' || p[l - 1] == '/') return 0;
    for (const char *q = p; *q; q++) {
        if (*q == '\n' || *q == '\r') return 0;
        if (q[0] == '/' && (q[1] == '/' || (q[1] == '.' && (q[2] == '/' || !q[2] ||
                                                             (q[2] == '.' && (q[3] == '/' || !q[3]))))))
            return 0;
    }
    for (size_t i = 0; i < KARRAY_SIZE(no); i++) if (!strncmp(p, no[i], strlen(no[i]))) return 0;
    return 1;
}

/* like path_ok but without the runtime exclusion list -- used to validate
 * manifest entries, which legitimately include files under /var/lib/devios/ */
static int path_ok_entry(const char *p)
{
    size_t l = strlen(p);
    if (l < 2 || l > 512 || p[0] != '/' || p[l - 1] == '/') return 0;
    for (const char *q = p; *q; q++) {
        if (*q == '\n' || *q == '\r') return 0;
        if (q[0] == '/' && (q[1] == '/' || (q[1] == '.' && (q[2] == '/' || !q[2] ||
                                                             (q[2] == '.' && (q[3] == '/' || !q[3]))))))
            return 0;
    }
    return 1;
}

static void sb_add(struct sbuf *b, const char *s)
{
    size_t l = strlen(s) + 1;
    if (b->n + l + 1 > b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 4096;
        while (nc < b->n + l + 1) nc *= 2;
        char *p = krealloc(b->p, nc);
        if (!p) { b->oom = 1; return; }
        b->p = p;
        b->cap = nc;
    }
    memcpy(b->p + b->n, s, l - 1);
    b->p[b->n + l - 1] = '\n';
    b->n += l;
    b->p[b->n] = 0;
}

/* "key=value" as a word (space or newline separated) of text */
static int word_val(const char *text, const char *key, char *out, size_t cap)
{
    size_t kl = strlen(key);
    for (const char *p = text; *p; p++) {
        if ((p == text || k_isspace(p[-1])) && !strncmp(p, key, kl) && p[kl] == '=') {
            p += kl + 1;
            size_t n = 0;
            while (p[n] && !k_isspace(p[n])) n++;
            if (n >= cap) n = cap - 1;
            memcpy(out, p, n);
            out[n] = 0;
            return 1;
        }
    }
    return 0;
}

static int write_file(const char *p, const void *d, size_t n)
{
    int rc = 0;
    vfs_file *f = vfs_open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644, &rc);
    if (!f) return rc ? rc : -EIO;
    size_t o = 0;
    while (o < n) {
        size_t k = n - o > (1u << 20) ? (1u << 20) : n - o;
        ssize_t w = vfs_write(f, (const char *)d + o, k);
        if (w <= 0) { rc = w < 0 ? (int)w : -ENOSPC; break; }
        o += (size_t)w;
        breathe();
    }
    int r2 = vfs_close(f);
    return rc ? rc : r2;
}

static int copy_file(const char *from, const char *to)
{
    void *d;
    size_t n;
    int rc = vfs_read_all(from, &d, &n, 64u << 20);
    if (rc) return rc;
    rc = vfs_write_all(to, d, n);
    kmfree(d);
    return rc;
}

/* from -> to in 1 MiB steps, never whole in memory; hex and
 * size (either may be 0): the SHA-256 and the size of what was copied */
static int copy_hashed(const char *from, const char *to, char *hex, uint64_t *size)
{
    int rc = 0;
    vfs_file *in = vfs_open(from, O_RDONLY, 0, &rc), *out = 0;
    if (!in) return rc ? rc : -ENOENT;
    uint8_t *buf = kmalloc(256u << 10), h[32];
    struct sha256_ctx s;
    uint64_t n = 0;
    sha256_init(&s);
    if (!buf) rc = -ENOMEM;
    else if (!(out = vfs_open(to, O_WRONLY | O_CREAT | O_TRUNC, 0644, &rc)) && !rc) rc = -EIO;
    while (!rc) {
        ssize_t r = vfs_read(in, buf, 256u << 10);   /* 256 KiB steps (was 1 MiB) */
        if (r < 0) rc = (int)r;
        if (r <= 0) break;
        for (ssize_t o = 0; o < r && !rc;) {
            ssize_t w = vfs_write(out, buf + o, (size_t)(r - o));
            if (w <= 0) rc = w < 0 ? (int)w : -ENOSPC;
            else o += w;
        }
        sha256_update(&s, buf, (size_t)r);
        n += (uint64_t)r;
        breathe();
    }
    if (out) { int r2 = vfs_close(out); if (!rc) rc = r2; }
    vfs_close(in);
    kmfree(buf);
    sha256_final(&s, h);
    if (hex) hex32(h, hex);
    if (size) *size = n;
    return rc;
}

/* a download's place: P_CACHE/<2 hex>/<sha><suf>.  One flat
 * folder stopped Build 108 at its 500th file (ENOSPC: XFS here writes a
 * directory up to the leaf form, ~500 names); 256 folders hold 128,000. */
void upd_cache_path(char *out, size_t cap, const char *sha, const char *suf)
{
    ksnprintf(out, cap, P_CACHE "/%.2s/%s%s", sha, sha, suf ? suf : "");
}

static int mkparent(const char *path)
{
    char *b = kmalloc(VFS_PATH_MAX);
    if (!b) return -ENOMEM;
    strlcpy(b, path, VFS_PATH_MAX);
    char *s = strrchr(b, '/');
    int rc = 0;
    if (s && s != b) {
        *s = 0;
        rc = vfs_mkdir_p(b, 0755);
    }
    kmfree(b);
    return rc;
}

/* the SHA-256 (hex) and size of a file */
static int hash_file(const char *path, char *hex, uint64_t *size)
{
    int rc = 0;
    vfs_file *f = vfs_open(path, O_RDONLY, 0, &rc);
    if (!f) return rc ? rc : -ENOENT;
    uint8_t *buf = kmalloc(256u << 10), h[32];
    struct sha256_ctx s;
    uint64_t n = 0;
    sha256_init(&s);
    if (!buf) rc = -ENOMEM;
    while (!rc) {
        ssize_t r = vfs_read(f, buf, 256u << 10);
        if (r < 0) rc = (int)r;
        if (r <= 0) break;
        sha256_update(&s, buf, (size_t)r);
        n += (uint64_t)r;
        breathe();
    }
    vfs_close(f);
    kmfree(buf);
    sha256_final(&s, h);
    hex32(h, hex);
    if (size) *size = n;
    return rc;
}

/* NUL-separated names of a directory (".", ".." left out); count or -errno */
static int dir_names(const char *dir, char **out)
{
    int rc = 0, cnt = 0;
    size_t n = 0, cap = 0;
    char *b = 0;
    struct vfs_dirent *e = kmalloc(sizeof *e);
    vfs_file *f = e ? vfs_open(dir, O_RDONLY | O_DIRECTORY, 0, &rc) : 0;
    if (!e) rc = -ENOMEM;
    while (f && !rc) {
        int r = vfs_readdir(f, e);
        if (r <= 0) { rc = r; break; }
        if (!strcmp(e->name, ".") || !strcmp(e->name, "..")) continue;
        size_t l = strlen(e->name) + 1;
        if (n + l > cap) {
            size_t nc = cap ? cap * 2 : 2048;
            while (nc < n + l) nc *= 2;
            char *nb = krealloc(b, nc);
            if (!nb) { rc = -ENOMEM; break; }
            b = nb;
            cap = nc;
        }
        memcpy(b + n, e->name, l);
        n += l;
        cnt++;
    }
    if (f) vfs_close(f);
    kmfree(e);
    if (rc < 0) { kmfree(b); return rc; }
    *out = b;
    return cnt;
}

static int rm_tree(const char *p, int depth)
{
    struct vfs_stat sb;
    int rc = vfs_lstat(p, &sb);
    if (rc) return rc == -ENOENT ? 0 : rc;
    if (!S_ISDIR(sb.mode)) return vfs_unlink(p);
    if (depth > 32) return -ELOOP;
    char *names = 0, *q = kmalloc(VFS_PATH_MAX);
    int cnt = q ? dir_names(p, &names) : -ENOMEM;
    rc = cnt < 0 ? cnt : 0;
    char *s = names;
    for (int i = 0; i < cnt && !rc; i++, s += strlen(s) + 1) {
        ksnprintf(q, VFS_PATH_MAX, "%s/%s", p, s);
        rc = rm_tree(q, depth + 1);
        breathe();
    }
    kmfree(names);
    kmfree(q);
    return rc ? rc : vfs_rmdir(p);
}

static int installed(void) { return VFS_ROOT_DISK(vfs_root_kind()) && blk_booted_from_disk(); }

#ifndef UPD_TRUST_ONLY   /* the kernel's module trust (modtrust.c) builds only the manifest and trust parts */
static void inst_read(char *id, size_t cap)
{
    void *d;
    size_t n;
    id[0] = 0;
    if (!vfs_read_all(P_REL, &d, &n, 4096)) {
        word_val(d, "build", id, cap);
        kmfree(d);
    }
    if (!id[0]) strlcpy(id, debug_build_id(), cap);
}

/* the release file's point= (Build 289.1: the same kernel as 289), 0 without one */
static int rel_point(void)
{
    void *d;
    size_t n;
    char v[16] = "";
    if (vfs_read_all(P_REL, &d, &n, 4096)) return 0;
    word_val(d, "point", v, sizeof v);
    kmfree(d);
    int p = (int)kstrtol(v, 0, 10);
    return p > 0 && p < 1000000 ? p : 0;
}

/* ---- every update is a new build: whatever an update changes (a
 * core, a module, an app or only data), the release file names the release
 * just applied, and the running system shows it at once */

/* build=, number= and point= at the top of /etc/devios-release say this
 * release, whatever the feed's copy said (or none); its other lines
 * (release=, core=) are kept.  point=N only for a point release (Build
 * 289.1: the same kernel as 289); an old point= line goes when there is none */
static void release_stamp(const char *build, int number, int point)
{
    void *d = 0;
    size_t n = 0;
    char head[112];
    if (!build || !*build) return;
    int hl = number > 0 && point > 0 ? ksnprintf(head, sizeof head, "build=%s\nnumber=%d\npoint=%d\n", build, number, point)
           : number > 0 ? ksnprintf(head, sizeof head, "build=%s\nnumber=%d\n", build, number)
                        : ksnprintf(head, sizeof head, "build=%s\n", build);
    if (vfs_read_all(P_REL, &d, &n, 4096)) { d = 0; n = 0; }
    char *b = kmalloc((size_t)hl + n + 2);
    if (!b) { kmfree(d); return; }
    memcpy(b, head, (size_t)hl);
    size_t k = (size_t)hl;
    for (const char *l = d; l && *l; ) {
        const char *x = strchr(l, '\n');
        size_t ll = x ? (size_t)(x - l) + 1 : strlen(l);
        if (strncmp(l, "build=", 6) && strncmp(l, "number=", 7) && strncmp(l, "point=", 6)) {
            memcpy(b + k, l, ll);
            k += ll;
            if (!x) b[k++] = '\n';
        }
        l = x ? x + 1 : 0;
    }
    int rc = k != n || memcmp(b, d, n) ? vfs_write_all(P_REL, b, k) : 0;
    if (rc) klog(KLOG_ERR, "update: the release file could not be written: %s", kstrerror(rc));
    kmfree(b);
    kmfree(d);
}

/* after an update applied with no restart: the running build follows the
 * release file (debug.c, core; updater.ko finds it by name, so it still
 * loads on a core from before it: that core's label then changes with its
 * core patch or at its next start) */
static void build_now(const char *build, int number, int point)
{
#ifdef MODULE
    int (*f)(void) = (int (*)(void))(uintptr_t)mod_symbol("debug_build_reload");
#else
    int (*f)(void) = debug_build_reload;
#endif
    if (f) f();
    else if (number > 0) {
        char nb[24];
        klog(KLOG_NOTICE, "update: now DeviOS Build %s (%s) on the disk; this core shows it after a restart", build_num(nb, sizeof nb, number, point), build);
    }
    else klog(KLOG_NOTICE, "update: now DeviOS build %s on the disk; this core shows it after a restart", build);
}

/* "Build 101 (b2b2b2b2b2)", "Build 289.1 (b3b3b3b3b3)" for a point release, or "build b2b2b2b2b2" without a number */
static const char *blabel(char *out, size_t cap, const char *id, int number, int point)
{
    char nb[24];
    if (number > 0) ksnprintf(out, cap, "Build %s (%s)", build_num(nb, sizeof nb, number, point), id);
    else ksnprintf(out, cap, "build %s", id);
    return out;
}
const char *upd_blabel(char *out, size_t cap, const char *id, int number, int point) { return blabel(out, cap, id, number, point); }

/* ======================================================== configuration */
/* restart=auto (the default) restarts by itself update.restart_s
 * (20) seconds after an update that needs it, once there has been no keyboard,
 * mouse or touch input for update.restart_idle_s (120) seconds; restart=offer only offers it */
static int auto_restart = 1;

static void conf_load(char *url, size_t ucap)
{
    void *d;
    size_t n;
    int on = 1;
    char v[16];
    url[0] = 0;
    auto_restart = 1;
    if (!vfs_read_all(P_CONF, &d, &n, 8192)) {
        char *s = d;
        for (char *l = s; l && *l; ) {
            char *e = strchr(l, '\n');
            if (e) *e = 0;
            while (*l == ' ' || *l == '\t') l++;
            if (!strncmp(l, "auto=", 5)) on = l[5] != '0' && strncmp(l + 5, "off", 3);
            else if (!strncmp(l, "restart=", 8)) auto_restart = strncmp(l + 8, "offer", 5) != 0;
            else if (!strncmp(l, "url=", 4)) strlcpy(url, l + 4, ucap);
            l = e ? e + 1 : 0;
        }
        kmfree(d);
    }
    const char *c = kcmdline_get("update.url");
    if (c && *c) strlcpy(url, c, ucap);
    else if (!vfs_read_all("/etc/devios/cmdline", &d, &n, 4096)) {   /* before debug_desktop_up reads it */
        char u[160];
        if (word_val(d, "update.url", u, sizeof u) && u[0]) strlcpy(url, u, ucap);
        if (word_val(d, "update.auto", v, sizeof v)) on = v[0] != '0';
        if (word_val(d, "update.restart", v, sizeof v)) auto_restart = strncmp(v, "offer", 5) != 0;
        kmfree(d);
    }
    long a = kcmdline_int("update.auto", -1);
    if (a >= 0) on = a != 0;
    for (size_t i = strlen(url); i > 0 && k_isspace(url[i - 1]); i--) url[i - 1] = 0;
    st.auto_on = on;
}

static long knob(const char *key, long dflt)
{
    long v = kcmdline_int(key, -1);
    void *d;
    size_t n;
    char b[24];
    if (v < 0 && !vfs_read_all("/etc/devios/cmdline", &d, &n, 4096)) {
        if (word_val(d, key, b, sizeof b)) v = kstrtol(b, 0, 10);
        kmfree(d);
    }
    return v > 0 ? v : dflt;
}

/* the gateway of a configured interface (gw 0: any configured one will do) */
#ifdef UPD_RING3
/* the kernel's interfaces (dvsys_net.c's are one stand-in);
 * with gw (a feed URL is made) it waits up to 8 s for the network */
static int net_gateway(uint32_t *gw)
{
    for (int i = 0; i < (gw ? 40 : 1); i++) {
        struct dvupd_info in;
        if (!sw_info(&in) && in.net_up && (in.gateway || !gw)) {
            if (gw) *gw = in.gateway;
            return 1;
        }
        if (gw) task_sleep_ms(200);
    }
    return 0;
}
#else
static int net_gateway(uint32_t *gw)
{
    struct net_ifinfo ni;
    for (int i = 0; i < net_if_count(); i++)
        if (!net_if_info(i, &ni) && ni.configured && (ni.gateway || !gw)) {
            if (gw) *gw = ni.gateway;
            return 1;
        }
    return 0;
}
#endif

static int feed_url(struct uctx *c)
{
    char u[160];
    conf_load(u, sizeof u);
    if (c->url_arg) strlcpy(u, c->url_arg, sizeof u);
    if (!u[0]) {
        ksnprintf(c->why, sizeof c->why, "no update server is set: url= in /etc/devios/update.conf names one");
#ifdef UPD_RING3
        c->away = 1;
#endif
        return -ENOENT;
    }
    size_t l = strlen(u);
    if (l && u[l - 1] != '/' && l + 1 < sizeof u) { u[l] = '/'; u[l + 1] = 0; }
    strlcpy(c->url, u, sizeof c->url);
    strlcpy(st.url, u, sizeof st.url);
    return 0;
}

/* one line "key=value" of update.conf.  The window, Settings and the owner write in that file too, so
 * every other line stays as it is; the new file is complete before it takes the old one's place */
static char *conf_line(char *l, const char *key)            /* the value when this line is key's, else 0 */
{
    size_t k = strlen(key);
    while (*l == ' ' || *l == '\t') l++;
    return !strncmp(l, key, k) && l[k] == '=' ? l + k + 1 : 0;
}

int upd_conf_get(const char *key, char *out, size_t cap)
{
    void *d;
    size_t n;
    int had = 0;
    if (cap) out[0] = 0;
    if (vfs_read_all(P_CONF, &d, &n, 8192)) return 0;
    for (char *l = d; l && *l; ) {
        char *e = strchr(l, '\n'), *v;
        if (e) *e = 0;
        if ((v = conf_line(l, key))) {
            strlcpy(out, v, cap);
            for (size_t i = strlen(out); i > 0 && k_isspace(out[i - 1]); i--) out[i - 1] = 0;
            had = 1;
        }
        l = e ? e + 1 : 0;
    }
    kmfree(d);
    return had;
}

int upd_conf_set(const char *key, const char *val)
{
    void *d = 0;
    size_t n = 0, o = 0;
    if (vfs_read_all(P_CONF, &d, &n, 8192)) d = 0;
    size_t cap = n + strlen(key) + (val ? strlen(val) : 0) + 96;
    char *b = kmalloc(cap);
    int put = 0;
    if (!b) { kmfree(d); return -ENOMEM; }
    if (!d) o = (size_t)ksnprintf(b, cap, "# Software Update (devios-update and the Software app)\n");
    for (char *l = d; l && *l; ) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        if (!conf_line(l, key)) o += (size_t)ksnprintf(b + o, cap - o, "%s\n", l);
        else if (val && !put) { o += (size_t)ksnprintf(b + o, cap - o, "%s=%s\n", key, val); put = 1; }
        l = e ? e + 1 : 0;
    }
    if (val && !put) o += (size_t)ksnprintf(b + o, cap - o, "%s=%s\n", key, val);
    kmfree(d);
    vfs_mkdir_p("/etc/devios", 0755);
    int rc = vfs_write_all(P_CONF ".new", b, o);
    if (!rc) rc = vfs_rename(P_CONF ".new", P_CONF);
    if (rc) { vfs_unlink(P_CONF ".new"); rc = vfs_write_all(P_CONF, b, o); }
    kmfree(b);
    return rc;
}

int upd_restart_auto(void)
{
    char u[160];
    int on = st.auto_on;
    conf_load(u, sizeof u);
    st.auto_on = on;
    return auto_restart;
}

long upd_knob(const char *key, long dflt) { return knob(key, dflt); }

/* nobody answered: the network, the server's computer or its program is not there now */
int upd_net_err(int rc)
{
    return rc == -ETIMEDOUT || rc == -ECONNREFUSED || rc == -ECONNRESET || rc == -ECONNABORTED || rc == -EPIPE ||
           rc == -ENETUNREACH || rc == -EHOSTUNREACH || rc == -ENETDOWN;
}

int upd_set_auto(int on)
{
    long fr;
    if (UPD_FWD("set_auto", on, 0, 0, 0, &fr)) { st.auto_on = on; return (int)fr; }
    long a = kcmdline_int("update.auto", -1);
    int rc = upd_conf_set("auto", on ? "1" : "0");
    st.auto_on = a >= 0 ? a != 0 : on;
    if (on) kick = 1;
    klog(KLOG_NOTICE, "update: auto %s", on ? "on" : "off");
    bump();
    return rc;
}

/* ========================================================== the signature */
#endif /* !UPD_TRUST_ONLY */
static int b64v(int ch)
{
    if (ch >= 'A' && ch <= 'Z') return ch - 'A';
    if (ch >= 'a' && ch <= 'z') return ch - 'a' + 26;
    if (ch >= '0' && ch <= '9') return ch - '0' + 52;
    if (ch == '+') return 62;
    if (ch == '/') return 63;
    return -1;
}

/* /etc/devios/update-key.pem: a PEM SubjectPublicKeyInfo, EC P-256 */
static int load_key(struct uctx *c)
{
    static const uint8_t oid_ec[] = { 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02, 0x01 };
    static const uint8_t oid_p256[] = { 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x03, 0x01, 0x07 };
    void *d;
    size_t n;
    /* names.h: a drive an older build installed may have it under the old name only */
    if (vfs_read_all(P_KEY, &d, &n, 16384)) {
        ksnprintf(c->why, sizeof c->why, "no update key (%s)", P_KEY);
        return -ENOENT;
    }
    char *b = strstr(d, "-----BEGIN PUBLIC KEY-----"), *e = b ? strstr(b + 26, "-----END PUBLIC KEY-----") : 0;
    uint8_t der[160];
    size_t dn = 0;
    uint32_t acc = 0;
    int bits = 0, rc = -EINVAL;
    for (char *p = b ? b + 26 : 0; p && p < e; p++) {
        int v = b64v(*p);
        if (v < 0) continue;
        acc = acc << 6 | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (dn < sizeof der) der[dn++] = (uint8_t)(acc >> bits);
        }
    }
    struct asn1 a, spki, alg, oid, bs;
    asn1_init(&a, der, dn);
    if (e && !asn1_next(&a, ASN1_SEQUENCE, &spki, 0, 0, 0) && !asn1_next(&spki, ASN1_SEQUENCE, &alg, 0, 0, 0) &&
        !asn1_next(&alg, ASN1_OID, &oid, 0, 0, 0) && asn1_oid_is(&oid, oid_ec, sizeof oid_ec) &&
        !asn1_next(&alg, ASN1_OID, &oid, 0, 0, 0) && asn1_oid_is(&oid, oid_p256, sizeof oid_p256) &&
        !asn1_next(&spki, ASN1_BITSTRING, &bs, 0, 0, 0) && bs.end - bs.p == 66 && bs.p[0] == 0 && bs.p[1] == 4) {
        memcpy(c->pub, bs.p + 1, 65);
        rc = 0;
    } else ksnprintf(c->why, sizeof c->why, "the update key %s is not an EC P-256 public key", P_KEY);
    kmfree(d);
    return rc;
}

static int sig_ok(struct uctx *c, const void *data, size_t n, const uint8_t *sig, size_t sn)
{
    uint8_t h[32];
    sha256(data, n, h);
    return crypto_ecdsa_verify(CRYPTO_EC_P256, c->pub, 65, h, 32, sig, sn) == 0;
}

/* ================================================================== JSON */
struct jp { const char *p, *e; char *pool; size_t pn, pcap; };

static void jws(struct jp *j) { while (j->p < j->e && k_isspace(*j->p)) j->p++; }
static int jc(struct jp *j, char ch)
{
    jws(j);
    if (j->p < j->e && *j->p == ch) { j->p++; return 1; }
    return 0;
}
static int jlit(struct jp *j, const char *w)
{
    size_t l = strlen(w);
    jws(j);
    if ((size_t)(j->e - j->p) >= l && !memcmp(j->p, w, l)) { j->p += l; return 1; }
    return 0;
}
static int hex4(const char *p, uint32_t *v)
{
    uint32_t x = 0;
    for (int i = 0; i < 4; i++) {
        int c = p[i], d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 :
                          c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (d < 0) return -1;
        x = x << 4 | (uint32_t)d;
    }
    *v = x;
    return 0;
}

/* a string (null gives "") decoded into the pool */
static int jstr(struct jp *j, char **out)
{
    static char empty[1];
    if (jlit(j, "null")) { *out = empty; return 0; }
    if (j->p >= j->e || *j->p != '"') return -1;
    j->p++;
    char *o = j->pool + j->pn;
    for (;;) {
        if (j->p >= j->e || j->pn + 8 > j->pcap) return -1;
        unsigned char ch = (unsigned char)*j->p++;
        if (ch == '"') break;
        if (ch < 0x20) return -1;
        if (ch == '\\') {
            if (j->p >= j->e) return -1;
            ch = (unsigned char)*j->p++;
            if (ch == 'u') {
                uint32_t cp, lo;
                if (j->e - j->p < 4 || hex4(j->p, &cp)) return -1;
                j->p += 4;
                if (cp >= 0xD800 && cp < 0xDC00 && j->e - j->p >= 6 && j->p[0] == '\\' && j->p[1] == 'u' &&
                    !hex4(j->p + 2, &lo) && lo >= 0xDC00 && lo < 0xE000) {
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    j->p += 6;
                }
                j->pn += (size_t)utf8_encode(cp ? cp : '?', j->pool + j->pn);
                continue;
            }
            ch = ch == 'n' ? '\n' : ch == 't' ? '\t' : ch == 'r' ? '\r' : ch == 'b' ? '\b' : ch == 'f' ? '\f' : ch;
        }
        j->pool[j->pn++] = (char)ch;
    }
    j->pool[j->pn++] = 0;
    *out = o;
    return 0;
}

static int jnum(struct jp *j, uint64_t *v)
{
    uint64_t x = 0;
    jws(j);
    if (j->p >= j->e || !k_isdigit(*j->p)) return -1;
    while (j->p < j->e && k_isdigit(*j->p)) x = x * 10 + (uint64_t)(*j->p++ - '0');
    *v = x;
    return 0;
}

static int jskip(struct jp *j, int depth)
{
    jws(j);
    if (depth > 16 || j->p >= j->e) return -1;
    char ch = *j->p;
    if (ch == '"') {
        for (j->p++; j->p < j->e && *j->p != '"'; j->p++) if (*j->p == '\\') j->p++;
        if (j->p >= j->e) return -1;
        j->p++;
        return 0;
    }
    if (ch == '{' || ch == '[') {
        char close = ch == '{' ? '}' : ']';
        j->p++;
        if (jc(j, close)) return 0;
        do {
            if (ch == '{' && (jskip(j, depth + 1) || !jc(j, ':'))) return -1;
            if (jskip(j, depth + 1)) return -1;
        } while (jc(j, ','));
        return jc(j, close) ? 0 : -1;
    }
    const char *s = j->p;
    while (j->p < j->e && (k_isalnum(*j->p) || *j->p == '-' || *j->p == '+' || *j->p == '.')) j->p++;
    return j->p > s ? 0 : -1;
}

static int kind_of(const char *k)
{
    static const char *const names[] = { "kernel", "boot", "release", "program", "data" };
    for (int i = 0; i < 5; i++) if (!strcmp(k, names[i])) return i + 1;
    return 0;
}

static int cmp_f(const void *a, const void *b)
{
    return strcmp(((const struct ufile *)a)->path, ((const struct ufile *)b)->path);
}

static struct ufile *ufind(struct ufile *v, int n, const char *path)
{
    int lo = 0, hi = n - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2, r = strcmp(v[mid].path, path);
        if (!r) return &v[mid];
        if (r < 0) lo = mid + 1;
        else hi = mid - 1;
    }
    return 0;
}

static void man_free(struct uman *m)
{
    kmfree(m->f); kmfree(m->pool); kmfree(m->notes); kmfree(m->raw); kmfree(m->sig); kmfree(m->pk);
    kmfree(m->dl);
    memset(m, 0, sizeof *m);
}

/* updater-archive repo: one {path, size, sha256} archive object (a package's
 * tar.gz, or the base).  0 when all three are present, -1 otherwise. */
static int jarch(struct jp *j, char *path, size_t pcap, uint64_t *size, char *sha)
{
    char *k, *v;
    int gp = 0, gs = 0, gh = 0;
    if (!jc(j, '{')) return -1;
    if (!jc(j, '}')) {
        do {
            if (jstr(j, &k) || !jc(j, ':')) return -1;
            if (!strcmp(k, "path")) { if (jstr(j, &v)) return -1; strlcpy(path, v, pcap); gp = 1; }
            else if (!strcmp(k, "size")) { if (jnum(j, size)) return -1; gs = 1; }
            else if (!strcmp(k, "sha256")) { if (jstr(j, &v) || strlen(v) != 64) return -1; memcpy(sha, v, 65); gh = 1; }
            else if (jskip(j, 1)) return -1;
        } while (jc(j, ','));
        if (!jc(j, '}')) return -1;
    }
    return (gp && gs && gh) ? 0 : -1;
}

/* latest.json "packages": [{name, version,
 * kind, manifest, size}] */
static int man_pkgs(struct jp *j, struct uman *m)
{
    int cap = 0;
    if (!jc(j, '[')) return -1;
    if (jc(j, ']')) return 0;
    do {
        if (m->npk == cap) {
            cap = cap ? cap * 2 : 32;
            struct upkref *np = krealloc(m->pk, sizeof *np * (size_t)cap);
            if (!np) return -1;
            m->pk = np;
        }
        struct upkref *p = &m->pk[m->npk];
        char *k, *v;
        int got = 0;
        memset(p, 0, sizeof *p);
        if (!jc(j, '{')) return -1;
        if (!jc(j, '}')) {
            do {
                if (jstr(j, &k) || !jc(j, ':')) return -1;
                if (!strcmp(k, "name")) { if (jstr(j, &p->name)) return -1; got |= 1; }
                else if (!strcmp(k, "version")) { if (jstr(j, &p->version)) return -1; got |= 2; }
                else if (!strcmp(k, "kind")) { if (jstr(j, &p->kind)) return -1; got |= 4; }
                else if (!strcmp(k, "manifest")) {
                    if (jstr(j, &v) || strlen(v) != 64) return -1;
                    memcpy(p->sha, v, 65);
                    got |= 8;
                } else if (!strcmp(k, "size")) { if (jnum(j, &p->size)) return -1; }
                else if (!strcmp(k, "number")) {
                    uint64_t nb;
                    if (jnum(j, &nb)) return -1;
                    p->number = nb < 1000000 ? (int)nb : 0;
                } else if (!strcmp(k, "first")) {        /* the updater package */
                    uint64_t nb;
                    if (jnum(j, &nb)) return -1;
                    p->first = nb != 0;
                } else if (!strcmp(k, "archive")) {      /* updater-archive repo: this package's tar.gz */
                    if (jarch(j, p->arch_path, sizeof p->arch_path, &p->arch_size, p->arch_sha)) return -1;
                } else if (jskip(j, 1)) return -1;
            } while (jc(j, ','));
            if (!jc(j, '}')) return -1;
        }
        if (got != 15) return -1;
        m->npk++;
    } while (jc(j, ','));
    return jc(j, ']') ? 0 : -1;
}

/* an entry's "delta": [{"from": <sha256>, "size": n}, ...] into m->dl */
static int man_deltas(struct jp *j, struct uman *m, struct ufile *f)
{
    if (!jc(j, '[')) return -1;
    f->d0 = m->ndl;
    f->nd = 0;
    if (jc(j, ']')) return 0;
    do {
        struct udelta d;
        char *k, *v;
        int got = 0;
        memset(&d, 0, sizeof d);
        if (!jc(j, '{')) return -1;
        if (!jc(j, '}')) {
            do {
                if (jstr(j, &k) || !jc(j, ':')) return -1;
                if (!strcmp(k, "from")) { if (jstr(j, &v) || strlen(v) != 64) return -1; memcpy(d.from, v, 65); got |= 1; }
                else if (!strcmp(k, "size")) { if (jnum(j, &d.size)) return -1; got |= 2; }
                else if (jskip(j, 1)) return -1;
            } while (jc(j, ','));
            if (!jc(j, '}')) return -1;
        }
        if (got != 3 || !is_hex64(d.from) || f->nd >= 8) continue;     /* a bad or extra one is left out */
        if (!(m->ndl & 63)) {
            struct udelta *nd = krealloc(m->dl, sizeof *nd * (size_t)(m->ndl + 64));
            if (!nd) return -1;
            m->dl = nd;
        }
        m->dl[m->ndl++] = d;
        f->nd++;
    } while (jc(j, ','));
    return jc(j, ']') ? 0 : -1;
}

static int man_files(struct jp *j, struct uman *m)
{
    int cap = 0;
    if (!jc(j, '[')) return -1;
    if (jc(j, ']')) return 0;
    do {
        if (m->n == cap) {
            cap = cap ? cap * 2 : 64;
            struct ufile *nf = krealloc(m->f, sizeof *nf * (size_t)cap);
            if (!nf) return -1;
            m->f = nf;
        }
        struct ufile *f = &m->f[m->n];
        char *k, *v, *kind = 0;
        int got = 0;
        memset(f, 0, sizeof *f);
        if (!jc(j, '{')) return -1;
        if (!jc(j, '}')) {
            do {
                if (jstr(j, &k) || !jc(j, ':')) return -1;
                if (!strcmp(k, "path")) { if (jstr(j, &f->path)) return -1; got |= 1; }
                else if (!strcmp(k, "size")) { if (jnum(j, &f->size)) return -1; got |= 2; }
                else if (!strcmp(k, "sha256")) {
                    if (jstr(j, &v) || strlen(v) != 64) return -1;
                    memcpy(f->sha, v, 65);
                    got |= 4;
                } else if (!strcmp(k, "kind")) { if (jstr(j, &kind)) return -1; got |= 8; }
                else if (!strcmp(k, "gz")) { if (jnum(j, &f->gz)) return -1; }
                else if (!strcmp(k, "delta")) { if (man_deltas(j, m, f)) return -1; }
                else if (jskip(j, 1)) return -1;
            } while (jc(j, ','));
            if (!jc(j, '}')) return -1;
        }
        if (got != 15) return -1;
        f->kind = (uint8_t)kind_of(kind);
        m->n++;
    } while (jc(j, ','));
    return jc(j, ']') ? 0 : -1;
}

/* the manifest (update-contract.md section 2); m->raw is not touched */
static int man_parse(struct uman *m, const char *s, size_t n, char *why, size_t wcap)
{
    struct jp j;
    uint64_t fmt = 0, x;
    char *k, *v;
    j.p = s;
    j.e = s + n;
    j.pn = 0;
    j.pcap = n + 64;
    j.pool = m->pool = kmalloc(j.pcap);
    m->notes = kmalloc(n + 1);
    size_t nn = 0;
    if (!j.pool || !m->notes) { ksnprintf(why, wcap, "out of memory"); return -ENOMEM; }
    m->notes[0] = 0;
    if (!jc(&j, '{')) goto bad;
    if (!jc(&j, '}')) {
        do {
            if (jstr(&j, &k) || !jc(&j, ':')) goto bad;
            jws(&j);
            if (!strcmp(k, "format")) { if (jnum(&j, &fmt)) goto bad; }
            else if (!strcmp(k, "build")) { if (jstr(&j, &v) || strlen(v) >= sizeof m->build) goto bad; strlcpy(m->build, v, sizeof m->build); }
            else if (!strcmp(k, "built")) { if (jstr(&j, &v)) goto bad; strlcpy(m->built, v, sizeof m->built); }
            else if (!strcmp(k, "number")) {
                if (jlit(&j, "null")) continue;
                if (jnum(&j, &x)) goto bad;
                m->number = x < 1000000000 ? (int)x : 0;
            }
#ifdef UPD_RING3
            else if (!strcmp(k, "point")) {             /* Build 289.1: the same kernel as 289 */
                if (jlit(&j, "null")) continue;
                if (jnum(&j, &x)) goto bad;
                m->point = x < 1000000 ? (int)x : 0;
            }
#endif
            else if (!strcmp(k, "notes")) {
                if (!jc(&j, '[')) goto bad;
                if (!jc(&j, ']')) {
                    do {
                        if (jstr(&j, &v)) goto bad;
                        for (char *q = v; *q; q++) if (*q == '\n' || *q == '\r') *q = ' ';
                        size_t l = strlen(v);
                        if (nn + l + 2 <= n) { memcpy(m->notes + nn, v, l); nn += l; m->notes[nn++] = '\n'; m->notes[nn] = 0; }
                        m->nnotes++;
                    } while (jc(&j, ','));
                    if (!jc(&j, ']')) goto bad;
                }
            } else if (!strcmp(k, "files")) { if (man_files(&j, m)) goto bad; }
            else if (!strcmp(k, "release")) { if (jnum(&j, &m->release)) goto bad; }
            else if (!strcmp(k, "pkg_format")) { if (jnum(&j, &m->pkg_format)) goto bad; }
            else if (!strcmp(k, "packages")) { if (man_pkgs(&j, m)) goto bad; }
            else if (!strcmp(k, "base_archive")) {   /* updater-archive repo: the base tar.gz */
                if (jarch(&j, m->base_arch, sizeof m->base_arch, &m->base_arch_size, m->base_arch_sha)) goto bad;
            }
            else if (!strcmp(k, "src")) {
                if (jlit(&j, "null")) continue;
                if (!jc(&j, '{')) goto bad;
                if (!jc(&j, '}')) {
                    do {
                        if (jstr(&j, &k) || !jc(&j, ':')) goto bad;
                        if (!strcmp(k, "size")) { if (jnum(&j, &x)) goto bad; m->src_size = x; }
                        else if (!strcmp(k, "sha256")) { if (jstr(&j, &v) || strlen(v) != 64) goto bad; memcpy(m->src_sha, v, 65); }
                        else if (jskip(&j, 1)) goto bad;
                    } while (jc(&j, ','));
                    if (!jc(&j, '}')) goto bad;
                }
                m->has_src = is_hex64(m->src_sha);
            } else if (jskip(&j, 0)) goto bad;
        } while (jc(&j, ','));
        if (!jc(&j, '}')) goto bad;
    }
    jws(&j);
    if (j.p != j.e) goto bad;
    if (fmt != 1) { ksnprintf(why, wcap, "the manifest has format %llu, not 1", (unsigned long long)fmt); return -EPROTO; }
    if (!id_ok(m->build) || !m->n) { ksnprintf(why, wcap, "the manifest has no build id or no files"); return -EPROTO; }
    for (int i = 0; i < m->n; i++) {
        struct ufile *f = &m->f[i];
        if (!path_ok_entry(f->path) || !is_hex64(f->sha) || !f->kind) {
            ksnprintf(why, wcap, "the manifest has a bad entry (%.80s)", f->path);
            return -EPROTO;
        }
    }
    for (int i = 0; i < m->npk; i++)
        if (!m->pk[i].name[0] || strlen(m->pk[i].name) > 47 || !upd_is_hex64(m->pk[i].sha)) {
            ksnprintf(why, wcap, "the manifest has a bad package entry (%.48s)", m->pk[i].name);
            return -EPROTO;
        }
    for (int i = 0; i < m->n; i++) m->f[i].pkg = -1;
    kqsort(m->f, (size_t)m->n, sizeof *m->f, cmp_f);
    for (int i = 1; i < m->n; i++)
        if (!strcmp(m->f[i - 1].path, m->f[i].path)) { ksnprintf(why, wcap, "the manifest names %.80s twice", m->f[i].path); return -EPROTO; }
    return 0;
bad:
    ksnprintf(why, wcap, "the manifest is not valid JSON of format 1 (at byte %u)", (unsigned)(j.p - s));
    return -EPROTO;
}

/* ================================================================= fetch */
#ifndef UPD_TRUST_ONLY   /* the kernel's module trust (modtrust.c) builds only the manifest and trust parts */
static void mb(uint64_t b, char *out, size_t cap)
{
    if (b < 1048576) ksnprintf(out, cap, "%llu KB", (unsigned long long)(b / 1024));
    else ksnprintf(out, cap, "%llu.%llu MB", (unsigned long long)(b / 1048576), (unsigned long long)(b % 1048576 * 10 / 1048576));
}

#ifdef UPD_RING3
#define FW_DELTA  1                         /* ufile.way */
#define FW_GZ     2
#define FW_WHOLE  3
#define FW_HERE   4                         /* it is in the download folder already */
#define BAR_WIRE  40
#define BAR_HOOKS (8u << 20)                /* the lists, programs that start again: like this many bytes */
#define P_RUN     "/var/lib/dvpkg/run.txt"

static uint64_t bar_wire(uint64_t *total)
{
    uint64_t w = wire_bytes - bar.w0, g = wire_bytes - bar.cur0;
    *total = bar.before + w + (bar.cur > g ? bar.cur - g : 0) + bar.rem + bar.after;
    return bar.before + w;
}

static int bar_pct(int state, int pct)
{
    if (!bar.on) return pct;
    if (state != UPD_FETCHING && state != UPD_APPLYING) { bar.on = 0; return pct; }     /* the run ended */
    uint64_t t, w = bar_wire(&t) - bar.before, d, all;
    t -= bar.before + bar.after;
    all = t * BAR_WIRE + bar.nunp + bar.inst;
    if (state == UPD_APPLYING) d = t * BAR_WIRE + bar.nunp + bar.inst * (uint64_t)(pct > 100 ? 100 : pct < 0 ? 0 : pct) / 100;
    else d = w * BAR_WIRE + (bar.unp < bar.nunp ? bar.unp : bar.nunp);
    int p = bar.lo + (all ? (int)(d * (uint64_t)(bar.hi - bar.lo) / all) : 0);
    if (p > bar.hi) p = bar.hi;
    if (p > bar.last) bar.last = p;
    return bar.last;
}

static void bar_new(void)
{
    memset(&bar, 0, sizeof bar);
    bar.on = 1;
    bar.hi = 100;
    bar.w0 = bar.cur0 = wire_bytes;
}

/* the updater went first: the new one goes on from here */
static void bar_keep(const char *build)
{
    char b[96];
    uint64_t t, w = bar_wire(&t);
    ksnprintf(b, sizeof b, "build=%s\nbytes=%llu\npct=%d\n", build, (unsigned long long)w, bar.last);
    vfs_write_all(P_RUN, b, strlen(b));
}
static void bar_go_on(void)
{
    void *d;
    size_t n;
    char v[24];
    if (vfs_read_all(P_RUN, &d, &n, 256)) return;          /* the updater before this one kept no such file */
    bar_new();
    for (char *s = d; *s; s++) if (*s == '\n') *s = ' ';
    if (word_val(d, "bytes", v, sizeof v)) bar.before = (uint64_t)kstrtoull(v, 0, 10);
    if (word_val(d, "pct", v, sizeof v)) bar.lo = bar.last = (int)kstrtol(v, 0, 10);
    if (bar.lo < 0 || bar.lo > 90) bar.lo = bar.last = 0;
    kmfree(d);
    vfs_unlink(P_RUN);
}

/* "Downloading 2 of 6 files (310 KB of 998 KB)": over the network, both */
static void fetch_stage(struct uctx *c, uint64_t got)
{
    char a[24], b[24], line[96];
    uint64_t t, d = bar_wire(&t);
    (void)got;
    bar.told = clock_ms();
    bar.fi = c->fi;
    bar.nf = c->nf;
    if (!t) { stage(UPD_FETCHING, 0, "Getting the files ready"); return; }
    mb(d, a, sizeof a);
    mb(t, b, sizeof b);
    ksnprintf(line, sizeof line, "Downloading %d of %d files (%s of %s)", c->fi, c->nf, a, b);
    stage(UPD_FETCHING, 0, line);
    upr(UPR_DOWNLOAD, d, t, 0);
}

static void fprog(void *arg, size_t got, size_t total)
{
    struct uctx *c = arg;
    (void)total;
    if (c->fi && clock_ms() - bar.told >= 300) fetch_stage(c, got);
}

/* n more bytes of a file are unpacked */
static void bar_unpacked(size_t n)
{
    char line[96];
    uint64_t now = clock_ms();
    bar.unp += n;
    if (!bar.on || now - bar.told < 300) return;
    bar.told = now;
    if (now - bar.unp_ms < 900) { stage(UPD_FETCHING, 0, 0); return; }
    ksnprintf(line, sizeof line, "Unpacking %d of %d files", bar.fi, bar.nf);
    stage(UPD_FETCHING, 0, line);
}
#else
/* "Downloading 2 of 6 files (310 KB of 998 KB)" and the bar */
static uint64_t wire_bytes;                 /* the bytes the feed sent for files */
static void fetch_stage(struct uctx *c, uint64_t got)
{
    char a[24], b[24], line[96];
    uint64_t d = c->done_bytes + got;
    mb(d, a, sizeof a);
    mb(c->total_bytes, b, sizeof b);
    ksnprintf(line, sizeof line, "Downloading %d of %d files (%s of %s)", c->fi, c->nf, a, b);
    stage(UPD_FETCHING, c->total_bytes ? (int)(d * 100 / c->total_bytes) : 0, line);
    upr(UPR_DOWNLOAD, d, c->total_bytes, 0);
}

static void fprog(void *arg, size_t got, size_t total)
{
    struct uctx *c = arg;
    (void)total;
#ifdef UPD_RING3
    task_limit(lim_t0 + FETCH_MS + got, lim_fn);
#endif
    if (!c->fi || !c->total_bytes) return;
    int p = (int)((c->done_bytes + got) * 100 / c->total_bytes);
    if (p != st.pct && p <= 100) fetch_stage(c, got);
}
#endif

static int get(struct uctx *c, const char *rel, size_t max, uint8_t **body, size_t *len)
{
    char url[256];
    struct br_fetch_opts o;
    struct br_resp *r = kzalloc(sizeof *r);
    if (!r) return -ENOMEM;
    ksnprintf(url, sizeof url, "%s%s", c->url, rel);
    memset(&o, 0, sizeof o);
    o.flags = BR_FETCH_RAWBODY | BR_FETCH_NOREDIR;
    o.max_body = max;
    o.progress = fprog;
    o.progress_arg = c;
#ifdef UPD_RING3
    lim_on();
#endif
    int e = br_fetch(url, &o, r);
#ifdef UPD_RING3
    e = lim_off(e);
    c->away = upd_net_err(e);
    if (e == -ECANCELED) ksnprintf(c->why, sizeof c->why, "cancelled");
    else
#endif
    if (e) ksnprintf(c->why, sizeof c->why, "can't reach the update server %s (%s)", c->url,
                     r->reason[0] ? r->reason : br_strerror(e));
    else if (r->status != 200) {
        e = r->status == 404 ? -ENOENT : -EPROTO;
        ksnprintf(c->why, sizeof c->why, "the update server answered %d for %s", r->status, rel);
    } else {
        *body = r->body ? r->body : kzalloc(1);
        *len = r->len;
        r->body = 0;
        if (!*body) e = -ENOMEM;
    }
    br_resp_free(r);
    kmfree(r);
    return e;
}

/* a gzip member in memory, inflated into a buffer of at most max bytes */
struct memrd { const uint8_t *p; size_t n, off; };
static long memrd_fn(void *arg, uint8_t *buf, size_t cap)
{
    struct memrd *r = arg;
    size_t k = r->n - r->off < cap ? r->n - r->off : cap;
    memcpy(buf, r->p + r->off, k);
    r->off += k;
    return (long)k;
}
struct memwr { uint8_t *b; size_t n, cap, max; };
static int memwr_fn(void *arg, const uint8_t *p, size_t n)
{
    struct memwr *w = arg;
    if (w->n + n > w->max) return -EFBIG;
    if (w->n + n + 1 > w->cap) {
        size_t nc = (w->n + n + 1) * 2;
        if (nc > w->max + 1) nc = w->max + 1;
        uint8_t *nb = krealloc(w->b, nc);
        if (!nb) return -ENOMEM;
        w->b = nb;
        w->cap = nc;
    }
    memcpy(w->b + w->n, p, n);
    w->n += n;
    w->b[w->n] = 0;
    return 0;
}
static int gunzip_mem(const uint8_t *z, size_t zn, size_t max, uint8_t **out, size_t *on)
{
    struct memrd r = { z, zn, 0 };
    struct memwr w;
    memset(&w, 0, sizeof w);
    w.max = max;
    int rc = apk_gunzip(memrd_fn, &r, memwr_fn, &w, 0);
    if (rc || !w.b) { kmfree(w.b); return rc ? rc : -EINVAL; }
    *out = w.b;
    *on = w.n;
    return 0;
}

static void sha_hex(const void *d, size_t n, char *hex)
{
    uint8_t h[32];
    sha256_slow(d, n, h);
    hex32(h, hex);
}

/* the last manifest fetched (its signed bytes and signature), so
 * a check whose <rel>.sha256 names the same bytes downloads ~80 bytes, not
 * the whole manifest (about 1 MB, every 2 minutes).  It is checked again
 * like a fresh download: the cache only saves the transfer. */
static char mc_rel[64], mc_sum[65];
static uint8_t *mc_raw, *mc_sig;
static size_t mc_rn, mc_sn;
static uint8_t *dup_bytes(const uint8_t *p, size_t n)
{
    uint8_t *d = kmalloc(n + 1);
    if (d) { memcpy(d, p, n); d[n] = 0; }
    return d;
}

/* rel (latest.json or builds/<id>.json) and its .sig: checked, parsed.
 * with the feed's <rel>.sha256 ("<hex> <size>"), the cached copy
 * when it is the same, else <rel>.gz; either way any trouble falls back to
 * <rel> itself (a feed without them: as before) */
static int man_fetch(struct uctx *c, const char *rel, struct uman *m)
{
    char srel[80], sum[65];
    uint8_t *raw = 0, *sig = 0, *b = 0;
    size_t rn = 0, sn = 0, bn = 0;
    int rc, cached = 0;
    sum[0] = 0;
    ksnprintf(srel, sizeof srel, "%s.sha256", rel);
    if (!get(c, srel, 256, &b, &bn)) {
        if (bn >= 64) { memcpy(sum, b, 64); sum[64] = 0; }
        if (!is_hex64(sum)) sum[0] = 0;
    }
    kmfree(b);
    b = 0;
    c->why[0] = 0;
    if (sum[0] && mc_raw && !strcmp(mc_rel, rel) && !strcmp(mc_sum, sum)) {
        raw = dup_bytes(mc_raw, mc_rn);
        sig = dup_bytes(mc_sig, mc_sn);
        if (raw && sig) { rn = mc_rn; sn = mc_sn; cached = 1; }
        else { kmfree(raw); kmfree(sig); raw = sig = 0; }
    }
    if (!raw && sum[0]) {
        char h[65];
        ksnprintf(srel, sizeof srel, "%s.gz", rel);
        if (!get(c, srel, MAN_MAX, &b, &bn) && !gunzip_mem(b, bn, MAN_MAX, &raw, &rn)) {
            sha_hex(raw, rn, h);
            if (strcmp(h, sum)) { kmfree(raw); raw = 0; rn = 0; }     /* the feed moved on meanwhile */
        }
        kmfree(b);
        c->why[0] = 0;
    }
    rc = raw ? 0 : get(c, rel, MAN_MAX, &raw, &rn);
    ksnprintf(srel, sizeof srel, "%s.sig", rel);
    if (!rc && !cached) rc = get(c, srel, 1024, &sig, &sn);
    if (!rc && !sig_ok(c, raw, rn, sig, sn)) {
        ksnprintf(c->why, sizeof c->why, "bad signature on %s (a wrong key, or the manifest was changed)", rel);
        rc = -EBADMSG;
    }
    if (!rc) rc = man_parse(m, (const char *)raw, rn, c->why, sizeof c->why);
    if (!rc) {
        if (!cached) {
            char h[65];
            sha_hex(raw, rn, h);
            uint8_t *nr = dup_bytes(raw, rn), *ns = dup_bytes(sig, sn);
            kmfree(mc_raw);
            kmfree(mc_sig);
            mc_raw = nr && ns ? nr : 0;
            mc_sig = nr && ns ? ns : 0;
            if (!mc_raw) { kmfree(nr); kmfree(ns); }
            mc_rn = rn;
            mc_sn = sn;
            strlcpy(mc_rel, rel, sizeof mc_rel);
            strlcpy(mc_sum, h, sizeof mc_sum);
        }
        m->raw = (char *)raw;
        m->rawn = rn;
        m->sig = sig;
        m->sign = sn;
    } else {
        kmfree(raw);
        kmfree(sig);
    }
    return rc;
}

/* ===================================================== the installed list */
#endif /* !UPD_TRUST_ONLY */
static int list_load_from(struct uman *l, const char *path)
{
    void *d;
    size_t n;
    memset(l, 0, sizeof *l);
    if (vfs_read_all(path, &d, &n, 16u << 20)) return -ENOENT;
    l->raw = d;
    int lines = 1;
    for (size_t i = 0; i < n; i++) if (l->raw[i] == '\n') lines++;
    l->f = kcalloc((size_t)lines, sizeof *l->f);
    if (!l->f) return -ENOMEM;
    for (char *s = l->raw; s && *s; ) {
        char *e = strchr(s, '\n');
        if (e) *e = 0;
        size_t len = strlen(s);
        if (len && s[len - 1] == '\r') s[--len] = 0;
        char *sp2 = strrchr(s, ' ');
        if (sp2 && sp2 > s) {
            *sp2 = 0;
            char *sp1 = strrchr(s, ' ');
            if (sp1 && sp1 > s && is_hex64(sp2 + 1)) {
                *sp1 = 0;
                struct ufile *f = &l->f[l->n++];
                f->path = s;
                f->size = kstrtoull(sp1 + 1, 0, 10);
                memcpy(f->sha, sp2 + 1, 65);
            }
        }
        s = e ? e + 1 : 0;
    }
    kqsort(l->f, (size_t)l->n, sizeof *l->f, cmp_f);
    return 0;
}
static int list_load(struct uman *l) { return list_load_from(l, P_LIST); }

#ifndef UPD_TRUST_ONLY   /* the kernel's module trust (modtrust.c) builds only the manifest and trust parts */
static void trust_reset(void);

static int list_write(struct uman *m)
{
    trust_reset();
    size_t cap = 16;
    for (int i = 0; i < m->n; i++) cap += strlen(m->f[i].path) + 96;
    char *b = kmalloc(cap);
    if (!b) return -ENOMEM;
    size_t n = 0;
    for (int i = 0; i < m->n; i++)
        n += (size_t)ksnprintf(b + n, cap - n, "%s %llu %s\n", m->f[i].path, (unsigned long long)m->f[i].size, m->f[i].sha);
    vfs_mkdir_p(P_VAR, 0755);
    int rc = vfs_write_all(P_LIST, b, n);
    kmfree(b);
    if (!rc) rc = vfs_write_all(P_INST, m->raw, m->rawn);
    if (!rc) rc = vfs_write_all(P_INSIG, m->sig, m->sign);
    return rc;
}

/* the installed build's date: our copy of its manifest, else the feed's */
static void inst_built(struct uctx *c, char *out, size_t cap)
{
    struct uman *t = kzalloc(sizeof *t);
    void *d;
    size_t n;
    char rel[64], why[96];
    out[0] = 0;
    if (!t) return;
    if (!vfs_read_all(P_INST, &d, &n, MAN_MAX)) {
        if (!man_parse(t, d, n, why, sizeof why) && !strcmp(t->build, c->inst)) strlcpy(out, t->built, cap);
        kmfree(d);
        man_free(t);
    }
    if (!out[0] && c->url[0]) {
        strlcpy(why, c->why, sizeof why);
        ksnprintf(rel, sizeof rel, "builds/%s.json", c->inst);
        if (!man_fetch(c, rel, t) && !strcmp(t->build, c->inst)) strlcpy(out, t->built, cap);
        man_free(t);
        strlcpy(c->why, why, sizeof c->why);
    }
    kmfree(t);
    if (out[0]) strlcpy(st.built, out, sizeof st.built);
}

/* ================================================================= check */
/* 0 up to date, 1 an update is there (c->m), -errno */
#ifdef UPD_RING3
/* a fresh copy of DeviOS and a newer build on the feed: first the
 * packages of the build that is here, from its own signed list (the feed keeps
 * the last few), so Software shows its lists while the newer one downloads */
static void adopt_installed(const char *url)
{
    char rel[64];
    struct uctx *c = kzalloc(sizeof *c);
    if (!c) return;
    c->out = -1;
    c->automatic = 1;
    strlcpy(c->url, url, sizeof c->url);
    inst_read(c->inst, sizeof c->inst);
    ksnprintf(rel, sizeof rel, "builds/%s.json", c->inst);
    int rc = load_key(c);
    if (!rc) rc = man_fetch(c, rel, &c->m);
    if (!rc && c->m.pkg_format == 1 && c->m.npk && !strcmp(c->m.build, c->inst)) rc = pkg_adopt(c);
    if (rc) klog(KLOG_NOTICE, "update: no list of the installed build %s on the feed (%s)", c->inst, kstrerror(rc));
    pkg_plan_free(c);
    man_free(&c->m);
    man_free(&c->old);
    kmfree(c);
}
#endif

#ifdef UPD_RING3
/* nobody knows when the installed build was made (its list is damaged, and the server does not have it): its number in
 * the release file, or the one of the build before it (previous/), says whether the one on offer is older.  Without any number
 * the automatic mode leaves it alone: it once put an older release in, unasked */
static int older_by_number(struct uctx *c)
{
    void *d = 0;
    size_t n = 0;
    char nb[16] = "", pb[16] = "", why[96], x[24], y[24];
    int have = 0, hp = 0;                    /* point releases: Build 289.1 is newer than 289, older than 290 */
    if (!vfs_read_all(P_REL, &d, &n, 4096)) {
        word_val(d, "number", nb, sizeof nb);
        word_val(d, "point", pb, sizeof pb);
        have = (int)kstrtol(nb, 0, 10);
        hp = have > 0 ? (int)kstrtol(pb, 0, 10) : 0;
        kmfree(d);
    }
    struct uman *t = have > 0 ? 0 : kzalloc(sizeof *t);
    if (t && !vfs_read_all(D_ENG "/previous/_release/installed.json", &d, &n, MAN_MAX)) {
        if (!man_parse(t, d, n, why, sizeof why)) { have = t->number; hp = t->point; }
        man_free(t);
        kmfree(d);
    }
    kmfree(t);
    if (have > 0 ? build_cmp(c->m.number, c->m.point, have, hp) >= 0 : !c->automatic) return 0;
    if (have > 0) ksnprintf(c->why, sizeof c->why, "older build %s (Build %s) than the installed %s (Build %s)", c->m.build,
                            build_num(x, sizeof x, c->m.number, c->m.point), c->inst, build_num(y, sizeof y, have, hp));
    else ksnprintf(c->why, sizeof c->why, "nothing says whether build %s is older than the installed %s", c->m.build, c->inst);
    return fail(c, -ERANGE);
}
#endif

static int do_check(struct uctx *c)
{
    char line[256], rel[64], ib[24], la[48], lb[48];
#ifdef UPD_RING3
    c->looked = 1;
    c->was_state = st.state;
    c->was_pct = st.pct;
    strlcpy(c->was_stage, st.stage, sizeof c->was_stage);
    if (going_on) bar_go_on();
#endif
    stage(UPD_CHECKING, 0, c->target[0] || c->ready ? "Getting ready" : "Looking for updates");
#ifdef UPD_RING3
    int here = sw_kept_manifest(c);          /* the build that previous/ holds: no server needed */
    int rc = here ? 0 : feed_url(c);
#else
    int here = 0, rc = feed_url(c);
#endif
    if (!rc) rc = load_key(c);
    if (c->target[0]) ksnprintf(rel, sizeof rel, "builds/%s.json", c->target);
    else strlcpy(rel, "latest-full.json", sizeof rel);  /* see below */
    inst_read(c->inst, sizeof c->inst);
    strlcpy(st.build, c->inst, sizeof st.build);
    if (!rc && !here) {
        ksnprintf(line, sizeof line, "Checking %s%s", c->url, rel);
        say(c, line);
        rc = man_fetch(c, rel, &c->m);
        /* latest-full.json is the whole release; latest.json
         * may be a step for updaters without the streamed cache (a new core
         * first, new packages after).  A feed without it: latest.json. */
        if (rc == -ENOENT && !c->target[0]) {
            strlcpy(rel, "latest.json", sizeof rel);
            c->why[0] = 0;
            rc = man_fetch(c, rel, &c->m);
        }
    }
    struct uman *m = &c->m;
    /* every check says so (the release tool looks for it), a failed one too */
    klog(KLOG_NOTICE, "update: check %s latest %s installed %s", c->url[0] ? c->url : "none", rc ? "unknown" : m->build,
         c->inst);
#ifdef UPD_RING3
    if (rc && c->away && !c->target[0]) return gone_away(c, rc);
    if (!here) sw_away_set(rc && c->away);                   /* 0: it answered, whatever it said */
    if (!rc) sw_notes_keep(m->build, m->notes);
#endif
#ifdef UPD_RING3
    if (!rc && c->target[0] && strcmp(m->build, c->target)) {      /* a genuine list, but of another build than the one that was asked for */
        ksnprintf(c->why, sizeof c->why, "the update server sent the signed list of build %s in place of %s: its signature does not match what was asked for", m->build, c->target);
        rc = -EBADMSG;
    }
#endif
    if (rc) return fail(c, rc);
    last_fail[0] = 0;
    if (!c->target[0]) {                                     /* else a build the owner chose: not the newest */
        st.checked = clock_time();
        strlcpy(st.latest, m->build, sizeof st.latest);
        strlcpy(st.latest_built, m->built, sizeof st.latest_built);
        strlcpy(st.notes, m->notes, UPD_NOTES_MAX);          /* the bytes after it say the points (buildnum.h) */
        st.nnotes = m->nnotes;
        st.latest_number = m->number;                        /* "Build 101" in the app, 0: the feed has none */
        upd_pt_set(&st, 2, m->point);                          /* "Build 289.1" */
    }
    st.error[0] = 0;
    int pkgmode = m->pkg_format == 1 && m->npk > 0;         /* a package-aware feed */
    if (pkgmode && !strcmp(m->build, c->inst)) return pkg_check(c);   /* up to date, or adopting the packages */
    if (!strcmp(m->build, c->inst)) {
        st.nfiles = 0;
        st.bytes = 0;
        if (!st.built[0]) strlcpy(st.built, m->built, sizeof st.built);
        if (!st.number && m->number) st.number = m->number;
        if (st.number == m->number) upd_pt_set(&st, 1, m->point);     /* this very build: its manifest says its point */
        st.latest_number = m->number;
        upd_pt_set(&st, 2, m->point);
        ksnprintf(line, sizeof line, "DeviOS %s is up to date.", blabel(la, sizeof la, c->inst, st.number, UPD_POINT(&st)));
        say(c, line);
        stage(st.restart ? UPD_RESTART : UPD_UPTODATE, 100, "Up to date");
        return 0;
    }
    inst_built(c, ib, sizeof ib);
    if (!c->target[0] && ib[0] && m->built[0] && strcmp(m->built, ib) < 0) {
        ksnprintf(c->why, sizeof c->why, "older build %s (built %s) than the installed %s (built %s)",
                  m->build, m->built, c->inst, ib);
        return fail(c, -ERANGE);
    }
#ifdef UPD_RING3
    if (!c->target[0] && !ib[0] && (rc = older_by_number(c))) return rc;
    if (c->target[0] && (rc = sw_back_look(c, ib))) return fail(c, rc);     /* older or newer, and can it be */
    if (pkgmode && !pkg_known()) adopt_installed(c->url);
#endif
    if (pkgmode) return pkg_check(c);
    c->have_list = list_load(&c->old) == 0;
    int n = 0;
    uint64_t bytes = 0;
    for (int i = 0; i < m->n; i++) {
        struct ufile *f = &m->f[i], *o;
        char h[65];
        uint64_t sz;
        f->chg = 0;
        if (is_home(f->path)) continue;
        if (c->have_list) {
            o = ufind(c->old.f, c->old.n, f->path);
            f->chg = !o || o->size != f->size || strcmp(o->sha, f->sha);
        } else f->chg = hash_file(f->path, h, &sz) || sz != f->size || strcmp(h, f->sha);
        if (f->chg) { n++; bytes += upd_xfer_size(m, f); }    /* what it should take */
    }
    for (int i = 0; i < c->old.n; i++) c->old.f[i].gone = !ufind(m->f, m->n, c->old.f[i].path);
    st.nfiles = n;
    st.bytes = bytes;
    st.latest_number = m->number;
    upd_pt_set(&st, 2, m->point);
    klog(KLOG_NOTICE, "update: available %s files %d fetch %llu", m->build, n, (unsigned long long)bytes);
    if (m->number)
        klog(KLOG_NOTICE, "update: %s -> %s", blabel(la, sizeof la, c->inst, st.number, UPD_POINT(&st)), blabel(lb, sizeof lb, m->build, m->number, m->point));
    mb(bytes, rel, sizeof rel);
    blabel(lb, sizeof lb, m->build, m->number, m->point);
    lb[0] = 'B';
    ksnprintf(line, sizeof line, "%s (built %s) is available: %d changed files, %s to download.",
              lb, m->built[0] ? m->built : "?", n, rel);
    say(c, line);
    if (m->number) {
        ksnprintf(line, sizeof line, "  %s -> %s", blabel(la, sizeof la, c->inst, st.number, UPD_POINT(&st)), blabel(lb, sizeof lb, m->build, m->number, m->point));
        say(c, line);
    }
    for (char *s = m->notes; s && *s; ) {
        char *e = strchr(s, '\n');
        ksnprintf(line, sizeof line, "  * %.*s", e ? (int)(e - s) : (int)strlen(s), s);
        say(c, line);
        s = e ? e + 1 : 0;
    }
    stage(UPD_AVAILABLE, 0, "An update is available");
    return 1;
}

/* ================================================================= fetch */
static int cached_ok(const char *path, struct ufile *f)
{
    char h[65];
    uint64_t sz;
    return !hash_file(path, h, &sz) && sz == f->size && !strcmp(h, f->sha);
}

/* files/<sha> streamed into the cache as it arrives */
struct fsink { vfs_file *f; struct sha256_ctx s; int werr; };
#ifdef UPD_RING3
static int wire_auto;                       /* the download is automatic mode's */
static uint32_t wire_reqs, wire_port;
static uint64_t own_queue(void)             /* bytes from the feed that arrived and are not read yet (/proc/net/tcp) */
{
    void *d = 0;
    size_t n = 0;
    uint64_t q = 0;
    if (vfs_read_all("/proc/net/tcp", &d, &n, 65536)) return 0;
    ((char *)d)[n] = 0;
    for (char *l = strchr(d, '\n'); l && l[1]; l = strchr(l + 1, '\n')) {      /* "sl: local:port remote:port st tx:rx" */
        char *r = strchr(l, ':');
        for (int i = 0; r && i < 2; i++) r = strchr(r + 1, ':');              /* the remote port's colon */
        if (!r || kstrtoull(r + 1, &r, 16) != wire_port || !(r = strchr(r, ':'))) continue;
        q += kstrtoull(r + 1, 0, 16);
    }
    kmfree(d);
    return q;
}

static uint64_t if_rx(void)                 /* bytes received by the whole system (/proc/net/dev, without lo) */
{
    void *d = 0;
    size_t n = 0;
    uint64_t rx = 0;
    if (vfs_read_all("/proc/net/dev", &d, &n, 8192)) return 0;
    ((char *)d)[n] = 0;
    for (char *l = d; l && *l; ) {
        char *e = strchr(l, '\n'), *c = strchr(l, ':');
        while (*l == ' ') l++;
        if (c && (!e || c < e) && strncmp(l, "lo:", 3)) rx += (uint64_t)kstrtoull(c + 1, 0, 10);
        l = e ? e + 1 : 0;
    }
    kmfree(d);
    return rx;
}

/* an automatic download makes room.  Between two files or pieces
 * (1 MB), at most twice a second, it looks at what the other programs received
 * meanwhile; if that is more than a trickle it leaves the line to them three
 * times as long as it used it, so nobody waits for an update they did not ask
 * for.  Update now and installs run at full speed */
static uint64_t room_t0;                    /* the last look; 0: a new download */
static void make_room(void)
{
    static uint64_t rx0, w0, told;
    static uint32_t r0;
    uint64_t now = clock_ms();
    if (!wire_auto || now - room_t0 < 500) return;
    uint64_t rx = if_rx(), dt = now - room_t0, w = wire_bytes + own_queue();
    uint64_t own = (w > w0 ? w - w0 : 0) * 107 / 100 + (uint64_t)(wire_reqs - r0) * 900;     /* with the packets' headers */
    uint64_t others = rx > rx0 + own ? (rx - rx0 - own) * 1000 / dt : 0;                     /* bytes/s */
    if (room_t0 && rx && others > 12000) {
        int n = dt * 3 < 2000 ? 20 : dt * 3 > 10000 ? 100 : (int)(dt * 3 / 100);
        if (!told || now - told > 60000) {
            klog(KLOG_NOTICE, "update: making room: other programs receive %llu KB/s", (unsigned long long)(others / 1024));
            told = now;
        }
        for (int i = 0; i < n && !sw_cancel_asked(); i++) task_sleep_ms(100);
        rx = if_rx();
        w = wire_bytes + own_queue();
    }
    room_t0 = clock_ms();
    rx0 = rx;
    w0 = w;
    r0 = wire_reqs;
}
#endif
static int fsink_put(void *arg, const void *d, size_t n)
{
    struct fsink *k = arg;
#ifdef UPD_RING3
    if (sw_cancel_asked()) return k->werr = -ECANCELED;     /* Cancel, while downloading */
    wire_bytes += n;
    make_room();
#else
    wire_bytes += n;
#endif
    for (size_t o = 0; o < n;) {
        ssize_t w = vfs_write(k->f, (const char *)d + o, n - o);
        if (w <= 0) return k->werr = w < 0 ? (int)w : -ENOSPC;
        o += (size_t)w;
    }
    sha256_update(&k->s, d, n);
    return 0;
}

/* a
 * download that the network breaks waits for the network to come back and
 * carries on where it stopped (HTTP Range), up to 8 times per file; the
 * SHA-256 runs on over the whole file.  A server that ignores the Range
 * gives a wrong hash; that file is then fetched once more from the start. */
static void wait_link(uint32_t ms)
{
    for (uint64_t t0 = clock_ms(); clock_ms() - t0 < ms; task_sleep_ms(500)) {
        struct net_ifinfo ni;
        for (int i = 0; i < net_if_count(); i++)
            if (!net_if_info(i, &ni) && ni.link_up && ni.configured) { task_sleep_ms(1000); return; }
    }
}

static int fetch_once(struct uctx *c, const char *rel, uint64_t size, const char *part, struct fsink *k, uint64_t from,
                      struct br_resp *r)
{
    char url[256];
    struct br_fetch_sink s;
    int rc = 0;
    memset(&s, 0, sizeof s);
    memset(r, 0, sizeof *r);
    if (!(k->f = vfs_open(part, from ? O_WRONLY | O_APPEND : O_WRONLY | O_CREAT | O_TRUNC, 0644, &rc)) && !rc) rc = -EIO;
    if (rc) return rc;
#ifdef UPD_RING3
    wire_reqs++;
#endif
    k->werr = 0;
    s.o.flags = BR_FETCH_RAWBODY | BR_FETCH_NOREDIR | BR_FETCH_SINK | (from ? BR_FETCH_RANGE : 0);
    s.o.max_body = (size_t)(size - from) + 16;
    s.o.progress = fprog;
    s.o.progress_arg = c;
    s.fn = fsink_put;
    s.arg = k;
    s.from = from;
    ksnprintf(url, sizeof url, "%s%s", c->url, rel);
#ifdef UPD_RING3
    lim_on();
#endif
    int e = br_fetch(url, &s.o, r);
#ifdef UPD_RING3
    e = lim_off(e);
#endif
    int ce = vfs_close(k->f);
    k->f = 0;
    if (k->werr) return k->werr;
    if (ce && !e) return ce;
    return e;
}

/* feed path rel (size bytes; SHA-256 sha, or 0 for no check here)
 * into the cache file cp through part; name says what it is in messages */
static int fetch_blob(struct uctx *c, const char *name, const char *rel, uint64_t size, const char *sha, const char *part,
                      const char *cp)
{
    char hx[65];
    uint8_t h[32];
    struct fsink k;
    struct br_resp *r = kzalloc(sizeof *r);
    int rc = 0, restarted = 0, silent = 0;
    uint64_t got = 0;
    int resumed = 0;
    if (!r) return -ENOMEM;
    memset(&k, 0, sizeof k);
    if ((rc = mkparent(part))) goto werr;
    sha256_init(&k.s);
    for (int tries = 0;; tries++) {
        if (got) {
            resumed = 1;
            klog(KLOG_NOTICE, "update: %s: resuming at byte %llu of %llu with a Range request", name,
                 (unsigned long long)got, (unsigned long long)size);
        }
        const uint64_t from = got;
        rc = fetch_once(c, rel, size, part, &k, from, r);
        int st_ok = r->status == 200 || (from && r->status == 206);
        if (!rc && r->status && !st_ok) {
            rc = r->status == 404 ? -ENOENT : -EPROTO;
            ksnprintf(c->why, sizeof c->why, "the update server answered %d for %.100s", r->status, rel);
            break;
        }
        if (k.werr) goto werr;
        got += r->len;                    /* count what the sink actually took */
        if (rc == -EFBIG && got > from) {
            /* the body ran past this attempt's ceiling.  A Range already in
             * flight means the server ignored it and sent the whole file:
             * throw the append away and fetch from the start.  Otherwise the
             * first attempt was cut on purpose: keep the bytes and let the
             * next loop resume them with a Range request. */
            klog(KLOG_NOTICE, "update: %s: the body ran past the attempt's ceiling at %llu of %llu bytes",
                 name, (unsigned long long)got, (unsigned long long)size);
            if (from) { restarted = 1; got = 0; sha256_init(&k.s); }
            br_resp_free(r);
            continue;
        }
        if (!rc && got >= size) {
            sha256_final(&k.s, h);
            hex32(h, hx);
            if (got != size || (sha && strcmp(hx, sha))) {
                if (!restarted && tries) {          /* a Range the server ignored: once more from the start */
                    restarted = 1; got = 0; sha256_init(&k.s);
                    klog(KLOG_WARN, "update: %s: the resumed download does not match; fetching it whole", name);
                    continue;
                }
                ksnprintf(c->why, sizeof c->why, "%.100s from the feed does not match the manifest (size or SHA-256)", name);
                rc = -EBADMSG;
            } else if ((rc = vfs_rename(part, cp)))
                goto werr;
            else if (resumed)
                klog(KLOG_NOTICE, "update: %s: the resumed download completed over %llu bytes (HTTP Range; the server answered 206)",
                     name, (unsigned long long)size);
            break;
        }
        if (!rc) rc = -ECONNRESET;              /* the body ended early */
#ifdef UPD_RING3
        if (rc == -ECANCELED) { ksnprintf(c->why, sizeof c->why, "cancelled"); break; }
#endif
        silent = rc == -ETIMEDOUT && got == from ? silent + 1 : 0;     /* it takes the call and says nothing: twice is enough */
        if (rc == -ENOSPC || rc == -EROFS || tries >= 7 || silent >= 2) {
            ksnprintf(c->why, sizeof c->why, "can't reach the update server %s (%s)", c->url,
                      r->reason[0] ? r->reason : br_strerror(rc));
#ifdef UPD_RING3
            c->away = upd_net_err(rc);
#endif
            break;
        }
        klog(KLOG_NOTICE, "update: %s: the download broke at %llu of %llu bytes (%s); resuming when the network is back",
             name, (unsigned long long)got, (unsigned long long)size, r->reason[0] ? r->reason : br_strerror(rc));
        br_resp_free(r);
        wait_link(120000);
    }
    goto out;
werr:
    if (!rc) rc = k.werr ? k.werr : -EIO;
    ksnprintf(c->why, sizeof c->why, "cannot write the download of %.80s (%s)", name, kstrerror(rc));
out:
    if (rc) vfs_unlink(part);
    br_resp_free(r);
    kmfree(r);
    return rc;
}

static int fetch_one(struct uctx *c, struct ufile *f, const char *cp)
{
    char part[128], rel[80];
    upd_cache_path(part, sizeof part, f->sha, ".part");
    ksnprintf(rel, sizeof rel, "files/%s", f->sha);
    return fetch_blob(c, f->path, rel, f->size, f->sha, part, cp);
}
#ifdef UPD_RING3
/* tree packages (lib/pkg/trees.c): a file of a list, from the feed straight into its folder */
int upd_fetch_to(struct uctx *c, const char *name, const char *sha, uint64_t size, const char *part, const char *dst)
{
    char rel[80];
    ksnprintf(rel, sizeof rel, "files/%s", sha);
    return fetch_blob(c, name, rel, size, sha, part, dst);
}
#endif

/* ============================================== smaller downloads
 * A feed may also have files/<sha>.gz (the file gzipped) and
 * files/<sha>.from-<old> (a gzipped dvdelta from the blob <old>; the format
 * is at dd_unpack below).  Either is downloaded into the
 * cache, then inflated (and patched against the installed file) into
 * <sha>.part as it streams: 64 KiB buffers plus apk_gunzip's, whatever the
 * size.  The result counts only if its size and SHA-256 are the signed
 * manifest's; on any trouble the caller fetches the file whole. */
struct archrd { vfs_file *f; uint64_t off, end; };
static long arch_rd(void *arg, uint8_t *buf, size_t cap)
{
    struct archrd *r = arg;
    if (r->off >= r->end) return 0;
    size_t n = cap > (size_t)(r->end - r->off) ? (size_t)(r->end - r->off) : cap;
    ssize_t g = vfs_pread(r->f, buf, n, r->off);
    if (g <= 0) return g < 0 ? (int)g : 0;
    r->off += (size_t)g;
    return (long)g;
}

#define DD_BUF (64u << 10)
struct ddec {
    vfs_file *old, *out;
    uint64_t old_size, new_size, pos, w;
    struct sha256_ctx s;
    uint8_t hdr[24];
    int hn, st, op, vsh;
    uint64_t v, left;
    uint8_t *ob, *tb;
    size_t on;
};
enum { DD_HDR, DD_OP, DD_VAR, DD_DATA, DD_END };

static int dd_flush(struct ddec *d)
{
    for (size_t o = 0; o < d->on;) {
        ssize_t w = vfs_write(d->out, d->ob + o, d->on - o);
        if (w <= 0) return w < 0 ? (int)w : -ENOSPC;
        o += (size_t)w;
    }
    sha256_update(&d->s, d->ob, d->on);
#ifdef UPD_RING3
    bar_unpacked(d->on);
#endif
    d->on = 0;
    breathe();
    return 0;
}
static int dd_emit(struct ddec *d, const uint8_t *p, size_t n)
{
    if (d->w + n > d->new_size) return -EBADMSG;
    d->w += n;
    while (n) {
        size_t k = DD_BUF - d->on < n ? DD_BUF - d->on : n;
        memcpy(d->ob + d->on, p, k);
        d->on += k;
        p += k;
        n -= k;
        if (d->on == DD_BUF) { int rc = dd_flush(d); if (rc) return rc; }
    }
    return 0;
}
/* n (<= DD_BUF) old bytes at the old position into tb */
static int dd_old(struct ddec *d, size_t n)
{
    if (d->pos + n > d->old_size) return -EBADMSG;
    for (size_t o = 0; o < n;) {
        ssize_t r = vfs_pread(d->old, d->tb + o, n - o, d->pos + o);
        if (r <= 0) return r < 0 ? (int)r : -EBADMSG;
        o += (size_t)r;
    }
    breathe();
    return 0;
}
static int dd_feed(void *arg, const uint8_t *p, size_t n)
{
    struct ddec *d = arg;
    int rc;
    while (n) {
        if (d->st == DD_HDR) {
            size_t k = 24 - (size_t)d->hn < n ? 24 - (size_t)d->hn : n;
            memcpy(d->hdr + d->hn, p, k);
            d->hn += (int)k;
            p += k;
            n -= k;
            if (d->hn < 24) continue;
            uint64_t oz = 0, nz = 0;
            for (int i = 0; i < 8; i++) {
                oz |= (uint64_t)d->hdr[8 + i] << (8 * i);
                nz |= (uint64_t)d->hdr[16 + i] << (8 * i);
            }
            if (memcmp(d->hdr, "DVDELTA1", 8) || oz != d->old_size || nz != d->new_size) return -EBADMSG;
            d->st = DD_OP;
        } else if (d->st == DD_OP) {
            d->op = *p++;
            n--;
            if (!d->op) d->st = DD_END;
            else if (d->op > 4) return -EBADMSG;
            else { d->st = DD_VAR; d->v = 0; d->vsh = 0; }
        } else if (d->st == DD_VAR) {
            uint8_t b = *p++;
            n--;
            if (d->vsh > 63) return -EBADMSG;
            d->v |= (uint64_t)(b & 127) << d->vsh;
            d->vsh += 7;
            if (b & 128) continue;
            d->st = DD_OP;
            if (d->op == 4) {                       /* SEEK */
                uint64_t z = d->v >> 1;
                if (d->v & 1) {
                    if (z + 1 > d->pos) return -EBADMSG;
                    d->pos -= z + 1;
                } else {
                    if (z > d->old_size - d->pos) return -EBADMSG;
                    d->pos += z;
                }
            } else if (d->op == 1) {                /* COPY */
                if (d->v > d->old_size - d->pos || d->v > d->new_size - d->w) return -EBADMSG;
                while (d->v) {
                    size_t k = d->v > DD_BUF ? DD_BUF : (size_t)d->v;
                    if ((rc = dd_old(d, k)) || (rc = dd_emit(d, d->tb, k))) return rc;
                    d->pos += k;
                    d->v -= k;
                }
            } else {                                /* ADD, INSERT: v bytes follow */
                if (d->v > d->new_size - d->w || (d->op == 2 && d->v > d->old_size - d->pos)) return -EBADMSG;
                d->left = d->v;
                if (d->left) d->st = DD_DATA;
            }
        } else if (d->st == DD_DATA) {
            size_t k = d->left < n ? (size_t)d->left : n;
            if (k > DD_BUF) k = DD_BUF;
            if (d->op == 2) {
                if ((rc = dd_old(d, k))) return rc;
                for (size_t i = 0; i < k; i++) d->tb[i] = (uint8_t)(d->tb[i] + p[i]);
                if ((rc = dd_emit(d, d->tb, k))) return rc;
                d->pos += k;
            } else if ((rc = dd_emit(d, p, k))) return rc;
            p += k;
            n -= k;
            d->left -= k;
            if (!d->left) d->st = DD_OP;
        } else return -EBADMSG;                     /* bytes after END */
        breathe();          /* was a yield only when the output reached a whole MiB: rarely */
    }
    return 0;
}

/* a plain .gz: its bytes straight out (no old file) */
static int dd_plain(void *arg, const uint8_t *p, size_t n)
{
    return dd_emit(arg, p, n);
}

/* the downloaded src (gzip) into cp: patched against oldpath when it is a
 * delta, else inflated as it is; checked against f */
static int dd_unpack(struct ufile *f, const char *src, const char *oldpath, const char *cp)
{
    char part[128], hx[65];
    uint8_t h[32];
    struct archrd rd;
    struct ddec *d = kzalloc(sizeof *d);
    struct vfs_stat sb;
    int rc = 0;
    if (!d) return -ENOMEM;
    memset(&rd, 0, sizeof rd);
    upd_cache_path(part, sizeof part, f->sha, ".part");
    d->ob = kmalloc(DD_BUF);
    d->tb = kmalloc(DD_BUF);
    d->new_size = f->size;
    d->st = oldpath ? DD_HDR : DD_OP;
    sha256_init(&d->s);
    if (!d->ob || !d->tb) { rc = -ENOMEM; goto out; }
    if (oldpath) {
        if ((rc = vfs_stat(oldpath, &sb))) goto out;
        d->old_size = sb.size;
        if (!(d->old = vfs_open(oldpath, O_RDONLY, 0, &rc))) { rc = rc ? rc : -EIO; goto out; }
    }
    if (vfs_stat(src, &sb)) { rc = -ENOENT; goto out; }
    rd.end = sb.size;
    if (!(rd.f = vfs_open(src, O_RDONLY, 0, &rc))) { rc = rc ? rc : -EIO; goto out; }
    if (!(d->out = vfs_open(part, O_WRONLY | O_CREAT | O_TRUNC, 0644, &rc))) { rc = rc ? rc : -EIO; goto out; }
    rc = apk_gunzip(arch_rd, &rd, oldpath ? dd_feed : dd_plain, d, 0);
    if (!rc) rc = dd_flush(d);
    if (!rc && ((oldpath && d->st != DD_END) || d->w != f->size)) rc = -EBADMSG;
    if (!rc) {
        sha256_final(&d->s, h);
        hex32(h, hx);
        if (strcmp(hx, f->sha)) rc = -EBADMSG;
    }
out:
    if (d->out) { int ce = vfs_close(d->out); if (!rc) rc = ce; }
    if (rd.f) vfs_close(rd.f);
    if (d->old) vfs_close(d->old);
    if (!rc) rc = vfs_rename(part, cp);
    if (rc) vfs_unlink(part);
    kmfree(d->ob);
    kmfree(d->tb);
    kmfree(d);
    return rc;
}

/* the delta of f whose base is the installed file, if there is one */
static const struct udelta *delta_for(struct uctx *c, struct ufile *f)
{
    char h[65];
    uint64_t sz;
    if (!f->nd || f->d0 < 0 || f->d0 + f->nd > c->m.ndl) return 0;
    if (hash_file(f->path, h, &sz)) return 0;
    for (int i = 0; i < f->nd; i++)
        if (!strcmp(c->m.dl[f->d0 + i].from, h)) return &c->m.dl[f->d0 + i];
    return 0;
}

/* f into the cache at cp by its delta (how 1) or its .gz (how 2): 0, or
 * -errno and nothing kept (the caller then fetches it whole) */
static int fetch_small(struct uctx *c, struct ufile *f, const char *cp, int how)
{
    char rel[160], dl[128], part[128];
#ifdef UPD_RING3
    const struct udelta *d = how != 1 ? 0 : !f->way ? delta_for(c, f) :        /* bar_plan has looked already */
                             f->way == FW_DELTA ? &c->m.dl[f->d0 + f->dsel] : 0;
    bar.unp_ms = clock_ms();
#else
    const struct udelta *d = how == 1 ? delta_for(c, f) : 0;
#endif
    if (how == 1 && !d) return -ENOENT;
    if (how == 2 && !f->gz) return -ENOENT;
    if (how == 1) ksnprintf(rel, sizeof rel, "files/%s.from-%s", f->sha, d->from);
    else ksnprintf(rel, sizeof rel, "files/%s.gz", f->sha);
    upd_cache_path(dl, sizeof dl, f->sha, how == 1 ? ".dl" : ".gz");
    upd_cache_path(part, sizeof part, f->sha, how == 1 ? ".dl.part" : ".gz.part");
    int rc = fetch_blob(c, f->path, rel, how == 1 ? d->size : f->gz, 0, part, dl);
#ifdef UPD_RING3
    bar.unp_ms = clock_ms();
    uint64_t u0 = bar.unp;
#endif
    if (!rc) rc = dd_unpack(f, dl, how == 1 ? f->path : 0, cp);
    vfs_unlink(dl);
    if (rc && rc != -ECANCELED)
        klog(KLOG_NOTICE, "update: %s: the %s did not work (%s); fetching it %s", f->path, how == 1 ? "delta" : "compressed copy",
             kstrerror(rc), how == 1 && f->gz ? "compressed" : "whole");
#ifdef UPD_RING3
    if (rc) {                                   /* the way that comes next: its bytes are planned instead */
        bar.unp = u0;
        bar.cur = how == 1 && f->gz ? f->gz : f->size;
        bar.cur0 = wire_bytes;
        f->way = how == 1 && f->gz ? FW_GZ : FW_WHOLE;
    }
#endif
    return rc;
}

uint64_t upd_xfer_size(const struct uman *m, const struct ufile *f)
{
    uint64_t b = f->gz && f->gz < f->size ? f->gz : f->size;
    for (int i = 0; i < f->nd && f->d0 >= 0 && f->d0 + i < m->ndl; i++)
        if (m->dl[f->d0 + i].size < b) b = m->dl[f->d0 + i].size;
    return b;
}

#ifdef UPD_RING3
/* what f takes to download here.  from: the hash of the file this computer has at its path, 0: none */
static uint64_t way_of(const struct uman *m, const struct ufile *f, const char *from, int *way, int *dsel)
{
    for (int i = 0; from && i < f->nd && f->d0 >= 0 && f->d0 + i < m->ndl; i++)
        if (!strcmp(m->dl[f->d0 + i].from, from)) { *way = FW_DELTA; *dsel = i; return m->dl[f->d0 + i].size; }
    *way = f->gz ? FW_GZ : FW_WHOLE;
    return f->gz ? f->gz : f->size;
}

uint64_t upd_xfer_here(struct uctx *c, const struct ufile *f)
{
    char cp[128];
    struct vfs_stat sb;
    int way, dsel;
    upd_cache_path(cp, sizeof cp, f->sha, 0);
    if (!vfs_stat(cp, &sb) && sb.size == f->size) return 0;
    if (sw_kept_has(c, f)) return 0;            /* the build before this one had it: previous/ (sw_kept_seed) */
    struct ufile *o = c->old.n ? ufind(c->old.f, c->old.n, f->path) : 0;
    return way_of(&c->m, f, o ? o->sha : 0, &way, &dsel);
}

/* before the first file: how each one comes, and the sums (the downloads that are here already are checked now) */
static void bar_plan(struct uctx *c)
{
    char cp[128], h[65];
    uint64_t sz;
    if (!bar.on) bar_new();                     /* a package from the Software pages: no release's run began it */
    bar.rem = bar.unp = bar.nunp = 0;
    bar.inst = BAR_HOOKS;
    for (int k = 0; k < c->m.n; k++) {
        struct ufile *f = &c->m.f[k];
        int here = 0, way, dsel = 0;
        if (!f->chg) continue;
        bar.inst += f->size;
        upd_cache_path(cp, sizeof cp, f->sha, 0);
        for (int i = 0; i < k && !here; i++)    /* the same file at two places comes once */
            here = c->m.f[i].size == f->size && c->m.f[i].chg && !strcmp(c->m.f[i].sha, f->sha);
        if (!here) here = !hash_file(cp, h, &sz) && sz == f->size && !strcmp(h, f->sha);
        f->way = FW_HERE;
        if (here) continue;
        bar.rem += way_of(&c->m, f, f->nd && !hash_file(f->path, h, &sz) ? h : 0, &way, &dsel);
        f->way = (uint8_t)way;
        f->dsel = (int16_t)dsel;
        if (way != FW_WHOLE) bar.nunp += f->size;
    }
    if (c->rest_wire || c->rest_size) {         /* the updater goes first: its share of the bar */
        uint64_t a = bar.rem * BAR_WIRE + bar.nunp + bar.inst, b = c->rest_wire * BAR_WIRE + 2 * c->rest_size + BAR_HOOKS;
        bar.after = c->rest_wire;
        bar.hi = bar.lo + (int)(a * (uint64_t)(100 - bar.lo) / (a + b));
        if (bar.hi < bar.lo + 2) bar.hi = bar.lo + 2;
        if (bar.hi > 60 && bar.lo < 50) bar.hi = 60;
    }
}

/* f is the file that comes now */
static void bar_file(const struct uctx *c, const struct ufile *f)
{
    bar.cur = f->way == FW_DELTA ? c->m.dl[f->d0 + f->dsel].size : f->way == FW_GZ ? f->gz : f->way == FW_WHOLE ? f->size : 0;
    bar.rem = bar.rem > bar.cur ? bar.rem - bar.cur : 0;
    bar.cur0 = wire_bytes;
}
#endif

/* ================================================== updater-archive repo */
/* The feed may carry each package's files (and the unpackaged ones) as one
 * compressed tar.gz instead of individual files/<sha> blobs.  fetch_archive()
 * pulls such an archive into the cache and unpacks it into the per-file cache,
 * so the per-file loop in do_fetch() finds every file already there and does
 * not download it individually.  A package (or the base) with an empty archive
 * path is an old feed: the per-file loop covers those files as before. */
struct axst {
    struct uctx *c;
    char tmp[160];
    struct sha256_ctx s;
    vfs_file *f;
    int skip;
    struct ufile *want;
};
static int ax_ent(void *arg, const struct apk_tent *e)
{
    struct axst *x = arg;
    struct ufile *f = upd_ufind(x->c->m.f, x->c->m.n, e->name);
    x->skip = 1;
    x->f = 0;
    x->want = 0;
    if (!f || !f->chg || e->type != '0') return 0;
    upd_cache_path(x->tmp, sizeof x->tmp, f->sha, ".part");
    if (mkparent(x->tmp)) return -ENOMEM;
    vfs_unlink(x->tmp);
    int rc = 0;
    x->f = vfs_open(x->tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644, &rc);
    if (!x->f) return rc ? rc : -EIO;
    sha256_init(&x->s);
    x->want = f;
    x->skip = 0;
    return 0;
}
static int ax_data(void *arg, const uint8_t *p, size_t n)
{
    struct axst *x = arg;
    if (x->skip || !x->f) return 0;
    for (size_t o = 0; o < n;) {
        ssize_t w = vfs_write(x->f, (const char *)p + o, n - o);
        if (w <= 0) return w < 0 ? (int)w : -ENOSPC;
        o += (size_t)w;
    }
    sha256_update(&x->s, p, n);
    breathe();
    return 0;
}
static int ax_end(void *arg, const struct apk_tent *e)
{
    struct axst *x = arg;
    (void)e;
    if (x->skip || !x->f || !x->want) return 0;
    vfs_close(x->f);
    x->f = 0;
    uint8_t h[32];
    char hx[65];
    sha256_final(&x->s, h);
    hex32(h, hx);
    struct ufile *f = x->want;
    x->want = 0;
    if (f->size != (uint64_t)0 && strcmp(hx, f->sha)) return -EBADMSG;
    char cp[160];
    upd_cache_path(cp, sizeof cp, f->sha, 0);
    return vfs_rename(x->tmp, cp);
}

/* pull one archive (rel, size, sha) into the cache and unpack it into the
 * per-file cache; 0 on success, -errno otherwise */
static int fetch_archive(struct uctx *c, const char *rel, uint64_t size, const char *sha)
{
    char part[160], cp[160], url[288], hx[65];
    uint8_t h[32];
    struct fsink k;
    struct br_resp *r = kzalloc(sizeof *r);
    struct br_fetch_sink s;
    struct archrd rd;
    struct apk_tars ts;
    struct axst x;
    int rc = 0;
    if (!r) return -ENOMEM;
    memset(&k, 0, sizeof k);
    memset(&s, 0, sizeof s);
    upd_cache_path(part, sizeof part, sha, ".part");
    upd_cache_path(cp, sizeof cp, sha, 0);
    /* already in the cache and valid: skip the download, just unpack */
    {
        char ch[65];
        uint64_t csz;
        if (!hash_file(cp, ch, &csz) && csz == size && !strcmp(ch, sha)) { rc = 0; goto unpack; }
    }
    if (mkparent(part)) { kmfree(r); return -ENOMEM; }
    k.f = vfs_open(part, O_WRONLY | O_CREAT | O_TRUNC, 0644, &rc);
    if (!k.f) { rc = rc ? rc : -EIO; kmfree(r); return rc; }
    k.werr = 0;
    sha256_init(&k.s);
    s.o.flags = BR_FETCH_RAWBODY | BR_FETCH_NOREDIR | BR_FETCH_SINK;
    s.o.max_body = (size_t)size + (16u << 20);
    s.o.progress = fprog;
    s.o.progress_arg = c;
    s.fn = fsink_put;
    s.arg = &k;
    ksnprintf(url, sizeof url, "%s%s", c->url, rel);
    int e = br_fetch(url, &s.o, r);
    int ce = vfs_close(k.f);
    k.f = 0;
    if (k.werr) rc = k.werr;
    else if (e) rc = e;
    else if (r->status != 200) rc = r->status == 404 ? -ENOENT : -EPROTO;
    else {
        sha256_final(&k.s, h);
        hex32(h, hx);
        if (r->len != size || strcmp(hx, sha)) rc = -EBADMSG;
        else if ((rc = vfs_rename(part, cp))) { /* the .part stays; harmless */ }
    }
    if (ce && !rc) rc = ce;
    br_resp_free(r);
    if (rc) return rc;
unpack:
    memset(&x, 0, sizeof x);
    x.c = c;
    memset(&ts, 0, sizeof ts);
    memset(&rd, 0, sizeof rd);
    rd.f = vfs_open(cp, O_RDONLY, 0, &rc);
    if (!rd.f) { rc = rc ? rc : -EIO; goto out; }
    rd.end = size;
    if ((rc = apk_tars_init(&ts))) { vfs_close(rd.f); goto out; }
    ts.ent = ax_ent; ts.data = ax_data; ts.end = ax_end; ts.arg = &x;
    rc = apk_gunzip(arch_rd, &rd, apk_tars_feed, &ts, 0);
    apk_tars_free(&ts);
    vfs_close(rd.f);
    vfs_unlink(cp);                 /* the archive itself is not needed once unpacked */
out:
    return rc;
}

static int do_fetch(struct uctx *c)
{
    struct uman *m = &c->m;
    char line[160], cp[128], a[24], b[24];
    int n = 0, rc = 0, ndel = 0, ngz = 0;
    uint64_t wire0 = wire_bytes;
    uint64_t got = 0, t0 = clock_ms();
#ifdef UPD_RING3
    const char *hp = strstr(c->url, "://"), *pp = hp ? strchr(hp + 3, ':') : 0;
    wire_port = pp ? (uint32_t)kstrtoull(pp + 1, 0, 10) : 80;
    wire_auto = c->automatic;
    room_t0 = 0;
#endif
    struct vfs_statfs sf;
    c->total_bytes = c->done_bytes = 0;
    for (int k = 0; k < m->n; k++) {
        struct ufile *f = &m->f[k];
        if (!f->chg) continue;
        c->total_bytes += f->size;
        long room = f->kind == K_KERNEL ? install_boot_room() : 0;
        if (room > 0 && f->size > (uint64_t)room) {         /* the release tool reinstalls at once on this */
            ksnprintf(c->why, sizeof c->why, "the kernel of build %s does not fit this drive's boot area "
                      "(%llu bytes, room for %ld): it needs a new install", m->build, (unsigned long long)f->size, room);
            return fail(c, -EFBIG);
        }
    }
    uint64_t ts0 = clock_ms();
    int src = vfs_statfs("/", &sf);
    if (clock_ms() - ts0 > 500)      /* Build 205's laptop ran 6 s without a yield before its first download */
        klog(KLOG_INFO, "update: the free-space check took %llu ms", (unsigned long long)(clock_ms() - ts0));
    if (!src) {
        uint64_t need, have;
        if (installed()) {
            /* the disk holds the staged download AND the applied files at the
             * same time, plus the rollback copy of what they replace */
            need = c->total_bytes * 2 + (16u << 20);
            have = (uint64_t)sf.bavail * sf.bsize;
        } else {
            /* RAM root: apply writes each file out of the download cache and
             * frees the cache entry as it goes, and keeps no rollback copy, so
             * the feed is only ever held once -- the requirement is the feed
             * itself plus a margin, not twice it.  statfs on a ramfs root
             * reports only the chunks grown so far; the arenas' free space is
             * the real room to stage in. */
            need = c->total_bytes + (64u << 20);
            have = mem_arena_free();
        }
        if (have < need) {
            mb(need, a, sizeof a);
            ksnprintf(c->why, sizeof c->why, "not enough free space on the disk (%s needed)", a);
            return fail(c, -ENOSPC);
        }
    }
    {   /* the old flat cache (see P_CACHE): gone, or at least out of the way */
        struct vfs_stat ob;
        if (!vfs_lstat(P_CACHE_OLD, &ob)) {
            int r = rm_tree(P_CACHE_OLD, 0);
            klog(r ? KLOG_WARN : KLOG_NOTICE, "update: the old download folder %s %s", P_CACHE_OLD,
                 r ? "could not be removed (left alone; downloads go to " P_CACHE ")" : "is removed");
        }
    }
    vfs_mkdir_p(P_CACHE, 0755);
#ifdef UPD_RING3
    bar_plan(c);
#endif
    c->fi = 0;
    c->nf = st.nfiles;
    /* updater-archive repo: pull the archives that cover the changed files first,
     * so the per-file loop below finds every one of them already in the cache */
    {
        char arels[64][160];
        uint64_t asizes[64];
        char ashas[64][65];
        int narch = 0;
        for (int k = 0; k < m->n && narch < 64; k++) {
            struct ufile *f = &m->f[k];
            if (!f->chg) continue;
            const char *rel = 0;
            const char *ash = 0;
            uint64_t asz = 0;
            if (f->pkg >= 0 && f->pkg < m->npk) {
                rel = m->pk[f->pkg].arch_path;
                ash = m->pk[f->pkg].arch_sha;
                asz = m->pk[f->pkg].arch_size;
            } else if (m->base_arch[0]) {
                rel = m->base_arch;
                ash = m->base_arch_sha;
                asz = m->base_arch_size;
            }
            if (!rel || !rel[0]) continue;
            int seen = 0;
            for (int q = 0; q < narch; q++) if (!strcmp(ashas[q], ash)) { seen = 1; break; }
            if (seen) continue;
            strlcpy(arels[narch], rel, 160);
            asizes[narch] = asz;
            memcpy(ashas[narch], ash, 65);
            narch++;
        }
        for (int q = 0; q < narch && !rc; q++) {
#ifdef UPD_RING3
            if (sw_cancel_asked()) { rc = -ECANCELED; break; }
#endif
            fetch_stage(c, 0);
            rc = fetch_archive(c, arels[q], asizes[q], ashas[q]);
            if (!rc) klog(KLOG_NOTICE, "update: fetched archive %s (%llu bytes)", arels[q], (uint64_t)asizes[q]);
        }
    }
    for (int k = 0; k < m->n && !rc; k++) {
        struct ufile *f = &m->f[k];
        if (!f->chg) continue;
#ifdef UPD_RING3
        if (sw_cancel_asked()) { rc = -ECANCELED; break; }
        make_room();
#endif
        c->fi++;
#ifdef UPD_RING3
        bar_file(c, f);
#endif
        fetch_stage(c, 0);
        upd_cache_path(cp, sizeof cp, f->sha, 0);
        if (cached_ok(cp, f)) { c->done_bytes += f->size; continue; }
        /* a delta against the installed file, else the .gz, else whole */
        if (!fetch_small(c, f, cp, 1)) { ndel++; rc = 0; }
#ifdef UPD_RING3
        else if (c->away && !sw_cancel_asked()) rc = -ETIMEDOUT;       /* nobody answers: not twice more for the same file */
#endif
        else if (!fetch_small(c, f, cp, 2)) { ngz++; rc = 0; }
#ifdef UPD_RING3
        else if (sw_cancel_asked()) rc = -ECANCELED;
#endif
        else rc = fetch_one(c, f, cp);     /* streamed to the disk, no copy in memory */
        c->done_bytes += f->size;
        if (!rc) got += f->size;
        n++;
        if (!rc && c->out >= 0 && p_signal_pending()) { ksnprintf(c->why, sizeof c->why, "stopped"); rc = -EINTR; }
    }
    if (rc == -ECANCELED) ksnprintf(c->why, sizeof c->why, "cancelled");
#ifdef UPD_RING3
    if (rc && c->away && c->looked && !c->target[0]) return gone_away(c, rc);           /* no failure of this computer; a way back that did not happen is told
                                                                                         * */
    bar.cur = bar.rem = 0;
#endif
    if (rc) return fail(c, rc);
    uint64_t ms = clock_ms() - t0;
    klog(KLOG_NOTICE, "update: fetched %d files %llu bytes in %llu ms", n, (unsigned long long)got, (unsigned long long)ms);
    klog(KLOG_NOTICE, "update: transferred %llu bytes for %llu bytes of files (%d by delta, %d compressed, %d whole)",
         (unsigned long long)(wire_bytes - wire0), (unsigned long long)got, ndel, ngz, n - ndel - ngz);
    mb(got, a, sizeof a);
    mb(wire_bytes - wire0, b, sizeof b);
    ksnprintf(line, sizeof line, "Downloaded %d files (%s, %s over the network) in %llu ms; every file matches the signed manifest.",
              n, a, b, (unsigned long long)ms);
    say(c, line);
    return 0;
}

/* ================================================================= apply */
/* move path into the rollback copy: 0 moved, 1 there was none, -errno.
 * On netboot media there is no rollback copy at all: the drive is not the
 * running system and a restart would only reload the same media, so the old
 * file is simply dropped and the RAM root never holds two copies. */
static int rb_save(const char *path)
{
    struct vfs_stat sb;
    if (vfs_lstat(path, &sb)) return 1;
    if (!installed()) return vfs_unlink(path);
    char *d = kmalloc(VFS_PATH_MAX);
    if (!d) return -ENOMEM;
    ksnprintf(d, VFS_PATH_MAX, P_RB "/files%s", path);
    int rc = mkparent(d);
    if (!rc) rc = vfs_rename(path, d);
    kmfree(d);
    return rc;
}

/* path gets data: a temporary file beside it, the old file into the
 * rollback copy, then the rename */
static int put_file(const char *path, const void *data, size_t len, struct sbuf *added)
{
    char *tmp = kmalloc(VFS_PATH_MAX);
    const char *sl = strrchr(path, '/');
    if (!tmp) return -ENOMEM;
    ksnprintf(tmp, VFS_PATH_MAX, "%.*s/.%s.upd", (int)(sl - path), path, sl + 1);
    int rc = mkparent(path);
    if (!rc) rc = write_file(tmp, data, len);
    if (!rc) {
        int r = rb_save(path);
        if (r < 0) rc = r;
        else if (!(rc = vfs_rename(tmp, path)) && r == 1) sb_add(added, path);
    }
    if (rc) vfs_unlink(tmp);
    kmfree(tmp);
    return rc;
}

static int apply_one(struct uctx *c, struct ufile *f, struct sbuf *added, int *kept)
{
    char cp[128], h[65];
    uint64_t sz;
    uint8_t hb[32];
    void *d;
    size_t n;
    if (is_conf(f->path) && !hash_file(f->path, h, &sz)) {
        struct ufile *o = c->have_list ? ufind(c->old.f, c->old.n, f->path) : 0;
        if (!o || strcmp(o->sha, h)) {                 /* the user changed it: keep theirs */
            klog(KLOG_INFO, "update: kept your %s", f->path);
            (*kept)++;
            return 1;
        }
    }
    upd_cache_path(cp, sizeof cp, f->sha, 0);
    int rc = vfs_read_all(cp, &d, &n, (size_t)f->size + 16);
    if (rc) { ksnprintf(c->why, sizeof c->why, "the download of %.80s is gone (%s)", f->path, kstrerror(rc)); return rc; }
    sha256_slow(d, n, hb);
    hex32(hb, h);
    if (n != f->size || strcmp(h, f->sha)) {
        ksnprintf(c->why, sizeof c->why, "the download of %.80s changed on the disk", f->path);
        rc = -EIO;
    } else if ((rc = put_file(f->path, d, n, added)))
        ksnprintf(c->why, sizeof c->why, "cannot write %.100s (%s)", f->path, kstrerror(rc));
    kmfree(d);
    return rc;
}

/* netboot media: free the download-cache entry the moment the file is in
 * place, so the RAM root never holds the feed twice (staged download AND
 * applied files).  Only the last manifest entry pointing at a sha frees it;
 * every other file sharing that sha still reads from the cache. */
static void cache_drop_last(struct uman *m, const struct ufile *self)
{
    if (installed()) return;
    for (int q = 0; q < m->n; q++)
        if (&m->f[q] != self && m->f[q].chg && !strcmp(m->f[q].sha, self->sha)) return;
    char cp[128];
    upd_cache_path(cp, sizeof cp, self->sha, 0);
    vfs_unlink(cp);
}

/* the boot region from the /boot files now on the root */
/* where the last boot write put the core: 1 a kernel slot
 * (armed for one try; the confirmed core stays the fallback), 0 LBA 17 */
static int bw_slot;

static int boot_files(struct uctx *c, void **mbr, size_t *lm, void **s2, size_t *ls, void **k, size_t *lk)
{
    int rc = vfs_read_all("/boot/mbr.bin", mbr, lm, 4096);
    if (!rc) rc = vfs_read_all("/boot/stage2-disk.bin", s2, ls, 65536);
    if (!rc) rc = vfs_read_all("/boot/kernel.bin", k, lk, 64u << 20);
    if (rc) ksnprintf(c->why, sizeof c->why, "the /boot files cannot be read (%s)", kstrerror(rc));
    return rc;
}

/* The new core into the drive's boot area.  On a drive with kernel slots
 * (bootslot.h) it goes to the slot that is not active, read back and armed
 * for ONE try: if it resets before it confirms itself, stage 2 starts the
 * confirmed core again and that core rolls the update back (pkg.c
 * upd_core_try_failed).  The MBR's code and stage 2 are written only when
 * they changed.  Elsewhere (no slots: an older drive or stage 2), LBA 17 as
 * before. */
static int boot_write(struct uctx *c)
{
    void *mbr = 0, *s2 = 0, *k = 0;
    size_t lm = 0, ls = 0, lk = 0;
    char sw[160];
    int rc = boot_files(c, &mbr, &lm, &s2, &ls, &k, &lk);
    bw_slot = 0;
    /* the core below is on the drive at once, its add-ons and programs may still be in memory only: a power cut would start
     * it without them (no Linux layer, no desktop) */
    int sy = rc ? 0 : vfs_sync();
    if (sy) klog(KLOG_WARN, "update: writing the new files out before the new core: %s", kstrerror(sy));
    if (!rc && !bootslot_usable(sw, sizeof sw)) {
        rc = install_update_bootcode(mbr, lm, s2, ls, c->why, sizeof c->why);
        if (!rc) rc = bootslot_write_core_id(k, lk, c->m.build[0] ? c->m.build : 0, c->why, sizeof c->why);
        if (!rc) {
            bw_slot = 1;
            klog(KLOG_NOTICE, "update: the new core is in a kernel slot, armed for one try; the running core stays "
                 "the fallback");
        }
    } else if (!rc) {
        klog(KLOG_INFO, "update: no kernel slots (%s): the new core goes to LBA 17", sw);
        rc = install_update_boot(mbr, lm, s2, ls, k, lk, c->why, sizeof c->why);
    }
    kmfree(mbr); kmfree(s2); kmfree(k);
    return rc;
}

/* after disk trouble: the boot area read back against the /boot files */
static int boot_check(struct uctx *c)
{
    void *mbr = 0, *s2 = 0, *k = 0;
    size_t lm = 0, ls = 0, lk = 0;
    int rc = boot_files(c, &mbr, &lm, &s2, &ls, &k, &lk);
    if (!rc) rc = install_boot_compare(mbr, lm, s2, ls, bw_slot ? 0 : k, lk, c->why, sizeof c->why);
    if (!rc && bw_slot) rc = bootslot_check_armed(k, lk, c->why, sizeof c->why);
    kmfree(mbr); kmfree(s2); kmfree(k);
    return rc;
}

/* put back the files under P_RB/files<rel> */
static int restore_tree(const char *rel, int depth)
{
    char *src = kmalloc(VFS_PATH_MAX), *sub = kmalloc(VFS_PATH_MAX), *names = 0;
    int rc = src && sub ? 0 : -ENOMEM, cnt = 0;
    if (!rc) {
        ksnprintf(src, VFS_PATH_MAX, P_RB "/files%s", rel);
        cnt = depth > 32 ? -ELOOP : dir_names(src, &names);
        if (cnt < 0) rc = cnt == -ENOENT ? 0 : cnt;
    }
    char *s = names;
    for (int i = 0; i < cnt && !rc; i++, s += strlen(s) + 1) {
        struct vfs_stat sb;
        ksnprintf(sub, VFS_PATH_MAX, "%s/%s", rel, s);
        ksnprintf(src, VFS_PATH_MAX, P_RB "/files%s", sub);
        if ((rc = vfs_lstat(src, &sb))) break;
        if (S_ISDIR(sb.mode)) rc = restore_tree(sub, depth + 1);
        else if (!(rc = mkparent(sub))) {
            struct vfs_stat db;
            if (!vfs_lstat(sub, &db) && S_ISDIR(db.mode)) rm_tree(sub, 0);
            rc = vfs_rename(src, sub);
        }
    }
    kmfree(names); kmfree(src); kmfree(sub);
    return rc;
}

static void restore_or_drop(const char *saved, const char *path)
{
    struct vfs_stat sb;
    if (!vfs_stat(saved, &sb)) vfs_rename(saved, path);
    else vfs_unlink(path);
}

/* back to the build before the last update; undo: a failed apply */
static int rollback_run(struct uctx *c, int undo)
{
    void *d;
    size_t n;
    char to[32] = "", from[32] = "", bf[8] = "1", line[160];
    if (!undo) {                                              /* the last update was a package one */
        int r = pkg_rollback_all(c);
        if (r != 1) return r;
    }
    if (vfs_read_all(P_RB "/build", &d, &n, 4096)) {
        ksnprintf(c->why, sizeof c->why, "there is no earlier build to go back to");
        return undo ? -ENOENT : fail(c, -ENOENT);
    }
    char nb[16] = "", pb[16] = "";
    word_val(d, "to", to, sizeof to);
    word_val(d, "from", from, sizeof from);
    word_val(d, "boot", bf, sizeof bf);
    word_val(d, "number", nb, sizeof nb);
    word_val(d, "point", pb, sizeof pb);
    kmfree(d);
    int boot = bf[0] != '0';
    if (!undo) {
        ksnprintf(line, sizeof line, "Going back to build %s", to);
        stage(UPD_APPLYING, 20, line);
        say(c, line);
    }
    if (!vfs_read_all(P_RB "/added", &d, &n, 16u << 20)) {
        for (char *s = d; s && *s; ) {
            char *e = strchr(s, '\n');
            if (e) *e = 0;
            if (*s == '/') vfs_unlink(s);
            s = e ? e + 1 : 0;
        }
        kmfree(d);
    }
    int rc = restore_tree("", 0);
    if (rc) ksnprintf(c->why, sizeof c->why, "cannot put the earlier files back (%s)", kstrerror(rc));
    if (!rc && boot) rc = boot_write(c);
    restore_or_drop(P_RB "/update-files.txt", P_LIST);
    restore_or_drop(P_RB "/installed.json", P_INST);
    restore_or_drop(P_RB "/installed.json.sig", P_INSIG);
    if (!rc) rm_tree(P_RB, 0);
    vfs_sync();
    if (undo) {
        klog(KLOG_WARN, "update: put back build %s after a failed update to %s%s", to, from, rc ? " (INCOMPLETE)" : "");
        return rc;
    }
    if (rc) return fail(c, rc);
    vfs_write_all(P_SKIP, from, strlen(from));
    strlcpy(st.skip, from, sizeof st.skip);
    strlcpy(st.build, to, sizeof st.build);
    st.number = (int)kstrtol(nb, 0, 10);
    upd_pt_set(&st, 1, st.number > 0 ? (int)kstrtol(pb, 0, 10) : 0);
    st.built[0] = 0;
    klog(KLOG_NOTICE, "update: rolled back to %s from %s restart %s", to, from, boot ? "yes" : "no");
    if (boot) {
        st.restart = 1;
        strlcpy(st.restart_build, to, sizeof st.restart_build);
        applied_ms = clock_ms();
    }
    if (!boot) build_now(to, st.number, UPD_POINT(&st));     /* the desktop shows the earlier build again */
    ksnprintf(line, sizeof line, "Build %s is back%s", to, boot ? "; restart to finish." : ".");
    say(c, line);
    stage(boot ? UPD_RESTART : UPD_UPTODATE, 100, line);
    return 0;
}

static int do_apply(struct uctx *c)
{
    if (c->plan) return pkg_apply(c);                         /* package mode */
    struct uman *m = &c->m;
    struct sbuf added;
    char line[160], lb[48];
    int changed = 0, removed = 0, kept = 0, boot = 0, nchg = 0, i = 0, rc = 0, nins = 0, ins = 0;
    memset(&added, 0, sizeof added);
    for (int k = 0; k < m->n; k++) if (m->f[k].chg) nchg++;
    for (int k = 0; k < m->n; k++) if (m->f[k].chg && m->f[k].kind != K_RELEASE) nins++;   /* the release file goes last */
    stage(UPD_APPLYING, 0, "Installing the update");
    /* the rollback copy (one level): the old list and manifest, then every
     * file the update replaces or removes */
    rm_tree(P_RB, 0);
    rc = vfs_mkdir_p(P_RB "/files", 0755);
    copy_file(P_LIST, P_RB "/update-files.txt");
    copy_file(P_INST, P_RB "/installed.json");
    copy_file(P_INSIG, P_RB "/installed.json.sig");
    ksnprintf(line, sizeof line, "to=%s\nfrom=%s\nboot=1\nnumber=%d\npoint=%d\n", c->inst, m->build, st.number, UPD_POINT(&st));
    if (!rc) rc = vfs_write_all(P_RB "/build", line, strlen(line));
    if (rc) ksnprintf(c->why, sizeof c->why, "cannot keep the old files for a rollback (%s)", kstrerror(rc));
    /* programs and data, then the /boot files */
    for (int pass = 0; pass < 2 && !rc; pass++)
        for (int k = 0; k < m->n && !rc; k++) {
            struct ufile *f = &m->f[k];
            int bk = f->kind == K_KERNEL || f->kind == K_BOOT;
            if (!f->chg || f->kind == K_RELEASE || bk != pass) continue;
            int r = apply_one(c, f, &added, &kept);
            if (r < 0) rc = r;
            else if (!r) { changed++; boot |= bk; }
            if (r >= 0) cache_drop_last(m, f);   /* netboot: free the stage as it lands */
            ksnprintf(line, sizeof line, "Installing %d of %d files", ++i, nchg);
            stage(UPD_APPLYING, nchg ? i * 85 / nchg : 85, line);
            upr(UPR_INSTALL, (uint64_t)++ins, (uint64_t)nins, f->path);
        }
    /* what the new build no longer has */
    for (int k = 0; k < c->old.n && !rc; k++) {
        struct ufile *o = &c->old.f[k];
        if (!o->gone || is_home(o->path) || !strcmp(o->path, P_CONF) || !path_ok(o->path)) continue;
        int r = rb_save(o->path);
        if (r < 0) { rc = r; ksnprintf(c->why, sizeof c->why, "cannot remove %.100s (%s)", o->path, kstrerror(r)); }
        else if (!r) removed++;
    }
    /* the boot region through the installer's routine */
    if (!rc && boot) {
        if (installed()) {
            stage(UPD_APPLYING, 90, "Writing the new kernel and boot code");
            upr(UPR_CORE, 0, 0, "Writing the new kernel and boot code");
            rc = boot_write(c);
        } else {
            /* netboot media: the drive is not the running system, so its boot
             * region is not written; the new core lives in the RAM root until the
             * next boot, and a restart would only reload the same media */
            klog(KLOG_NOTICE, "update: netboot media: the boot region is not written (the drive is not the running system)");
            boot = 0;
        }
    }
    /* last: the release and the list */
    if (!rc) {
        struct ufile *f = ufind(m->f, m->n, P_REL);
        if (f && f->chg) {
            int r = apply_one(c, f, &added, &kept);
            if (r < 0) rc = r;
            else changed++;
            if (r >= 0) cache_drop_last(m, f);
        } else if (!f) {
            if (m->number && m->point > 0) ksnprintf(line, sizeof line, "build=%s\nnumber=%d\npoint=%d\n", m->build, m->number, m->point);
            else if (m->number) ksnprintf(line, sizeof line, "build=%s\nnumber=%d\n", m->build, m->number);
            else ksnprintf(line, sizeof line, "build=%s\n", m->build);
            if ((rc = put_file(P_REL, line, strlen(line), &added))) ksnprintf(c->why, sizeof c->why, "cannot write %s", P_REL);
            else changed++;
        }
        if (!rc) release_stamp(m->build, m->number, m->point);   /* every update is a new build */
    }
    if (!rc && (rc = list_write(m))) ksnprintf(c->why, sizeof c->why, "cannot write the installed list (%s)", kstrerror(rc));
    ksnprintf(line, sizeof line, "to=%s\nfrom=%s\nboot=%d\nnumber=%d\npoint=%d\n", c->inst, m->build, boot, st.number, UPD_POINT(&st));
    vfs_write_all(P_RB "/build", line, strlen(line));
    vfs_write_all(P_RB "/added", added.p ? added.p : "", added.n);
    kmfree(added.p);
    if (rc) {
        char why[200];
        strlcpy(why, c->why, sizeof why);
        rollback_run(c, 1);
        strlcpy(c->why, why, sizeof c->why);
        return fail(c, rc);
    }
    vfs_sync();
    rm_tree(P_CACHE, 0);
    vfs_unlink(P_SKIP);
    /* driver modules of this core that changed reload now, keeping their state */
    for (int k = 0; k < m->n; k++) {
        static const char mdir[] = MOD_DIR KABI_HASH "/";
        struct ufile *f = &m->f[k];
        if (f->chg && f->kind == K_DATA && !strncmp(f->path, mdir, sizeof mdir - 1)) mod_update_hook(f->path);
    }
    st.skip[0] = 0;
    klog(KLOG_NOTICE, "update: applied %s changed %d removed %d restart %s", m->build, changed, removed, boot ? "yes" : "no");
    strlcpy(st.build, m->build, sizeof st.build);
    strlcpy(st.built, m->built, sizeof st.built);
    st.number = m->number;
    upd_pt_set(&st, 1, m->point);
    st.nfiles = 0;
    st.bytes = 0;
    if (boot) {
        st.restart = 1;
        strlcpy(st.restart_build, m->build, sizeof st.restart_build);
        applied_ms = clock_ms();
    }
    blabel(lb, sizeof lb, m->build, m->number, m->point);
    lb[0] = 'B';
    ksnprintf(line, sizeof line, "%s is installed: %d files changed, %d removed%s%s.", lb, changed, removed,
              kept ? ", your own settings kept" : "", boot ? "; restart to finish (new kernel or boot code)" : "");
    say(c, line);
    if (!boot) build_now(m->build, m->number, m->point);   /* the desktop shows the new build at once */
    stage(boot ? UPD_RESTART : UPD_UPTODATE, 100, boot ? "Restart to finish" : "Up to date");
    return 0;
}

#endif /* !UPD_TRUST_ONLY */
/* ======================================================= module trust */
static struct uman trust_man, trust_prev;
static int trust_state;           /* 0 not read, 1 the signed manifest, 2 the installer's list, -1 neither */
static int trust_prev_state;      /* the previous release's signed manifest: 0 not read, 1, -1 none */
/* the release whose updater package went first (pkg.c first_done) */
static struct uman trust_first;
static int trust_first_state;
static struct uman trust_kept;    /* a kept module set's manifest (upd_module_trusted_kept) */
static int trust_kept_state;
static char trust_kept_list[96];
#define P_FIRST_INST "/var/lib/dvpkg/first.json"
/* this computer's own add-ons, which no release has (a graphics card's driver that its owner put there): one more list, signed with the same key,
 * and only for add-ons.  No update writes it or takes it away; format as installed.json: format, build, files with the path that is loaded */
static struct uman trust_here;
static int trust_here_state;
#define P_HERE "/etc/devios/addons.json"
static void trust_reset(void)
{
    man_free(&trust_man);
    man_free(&trust_prev);
    man_free(&trust_first);
    man_free(&trust_kept);
    man_free(&trust_here);
    trust_state = trust_prev_state = trust_first_state = trust_kept_state = trust_here_state = 0;
}

/* the release before the last update (pkg.c keeps its signed
 * manifest for a rollback).  After a new core's try failed, stage 2 starts
 * the confirmed core again while the newer release's files are still in
 * place: its own modules (kept until the new core confirms, pkg.c) are
 * listed only there, so the network comes up before the rollback runs. */
#define P_PREV_INST "/var/lib/dvpkg/previous/_release/installed.json"
/* a signed manifest kept on the disk (mp, mp.sig) lists path with this hash */
static int signed_lists(const char *mp, struct uman *m, int *state, const char *path, const char *hex)
{
    if (!*state) {
        struct uctx *c = kzalloc(sizeof *c);
        void *raw = 0, *sig = 0;
        size_t rn = 0, sn = 0;
        char sp[96];
        ksnprintf(sp, sizeof sp, "%s.sig", mp);
        *state = -1;
        if (c && !vfs_read_all(mp, &raw, &rn, MAN_MAX) && !vfs_read_all(sp, &sig, &sn, 1024) &&
            !load_key(c) && sig_ok(c, raw, rn, sig, sn) && !man_parse(m, (const char *)raw, rn, c->why, sizeof c->why)) {
            m->raw = raw;
            m->sig = sig;
            raw = sig = 0;
            *state = 1;
        }
        kmfree(raw);
        kmfree(sig);
        kmfree(c);
    }
    if (*state != 1) return 0;
    struct ufile *f = ufind(m->f, m->n, path);
    return f && !strcmp(f->sha, hex);
}

static int prev_trusted(const char *path, const char *hex)
{
    return signed_lists(P_PREV_INST, &trust_prev, &trust_prev_state, path, hex);
}

/* the running core's modules kept by the updater before an update
 * with a new core (pkg.c keep_core_modules) carry that release's signed manifest */
int upd_module_trusted_kept(const char *dir, const char *canon, const void *data, size_t len, char *why, size_t cap)
{
    char list[96], hex[65];
    uint8_t h[32];
    if (!installed()) return 1;
    ksnprintf(list, sizeof list, "%s/installed.json", dir);
    if (strcmp(list, trust_kept_list)) {
        man_free(&trust_kept);
        trust_kept_state = 0;
        strlcpy(trust_kept_list, list, sizeof trust_kept_list);
    }
    sha256(data, len, h);
    hex32(h, hex);
    if (signed_lists(list, &trust_kept, &trust_kept_state, canon, hex)) return 1;
    if (upd_module_trusted(canon, data, len, why, cap) == 1) return 1;
    ksnprintf(why, cap, "neither %s nor the installed build's signed manifest lists it with this SHA-256", list);
    return 0;
}


static void trust_load(void)
{
    struct uctx *c = kzalloc(sizeof *c);
    void *raw = 0, *sig = 0;
    size_t rn = 0, sn = 0;
    trust_state = -1;
    if (!c) return;
    c->out = -1;
    if (!vfs_read_all(P_INST, &raw, &rn, MAN_MAX) && !vfs_read_all(P_INSIG, &sig, &sn, 1024) && !load_key(c) &&
        sig_ok(c, raw, rn, sig, sn) && !man_parse(&trust_man, (const char *)raw, rn, c->why, sizeof c->why)) {
        trust_man.raw = raw;
        trust_man.sig = sig;
        raw = sig = 0;
        trust_state = 1;
    } else {
        man_free(&trust_man);
        if (!list_load(&trust_man)) {
            trust_state = 2;
            klog(KLOG_WARN, "update: no signed manifest of the installed build; modules are checked against %s", P_LIST);
        }
    }
    kmfree(raw);
    kmfree(sig);
    kmfree(c);
}

int upd_module_trusted(const char *path, const void *data, size_t len, char *why, size_t cap)
{
    if (!installed()) return 1;           /* boot media: the modules came with the kernel */
    if (!trust_state) trust_load();
    if (trust_state < 0) {
        ksnprintf(why, cap, "no manifest of the installed build (%s)", P_INST);
        return 0;
    }
    uint8_t h[32];
    char hex[65];
    sha256(data, len, h);
    hex32(h, hex);
    struct ufile *f = ufind(trust_man.f, trust_man.n, path);
    if (f && !strcmp(f->sha, hex)) return 1;
    if (prev_trusted(path, hex)) {
        klog(KLOG_NOTICE, "update: %s is the previous release's (its signed manifest lists it)", path);
        return 1;
    }
    if (signed_lists(P_FIRST_INST, &trust_first, &trust_first_state, path, hex)) {
        klog(KLOG_NOTICE, "update: %s is the new release's updater, installed first (its signed manifest lists it)", path);
        return 1;
    }
    size_t pl = strlen(path);
    if (pl > 3 && !strcmp(path + pl - 3, ".ko") && signed_lists(P_HERE, &trust_here, &trust_here_state, path, hex)) {
        klog(KLOG_NOTICE, "update: %s is this computer's own (" P_HERE ", signed, lists it)", path);
        return 1;
    }
#ifdef UPD_TRUST_ONLY
    if (own_lists(path, hex)) return 1;   /* the owner's own build of it (modtrust.c) */
#endif
    ksnprintf(why, cap, f ? "its SHA-256 is not the one in the %s" : "it is not listed in the %s",
              trust_state == 1 ? "signed manifest of the installed build" : "installer's file list");
    return 0;
}

#ifndef UPD_TRUST_ONLY   /* the kernel's module trust (modtrust.c) builds only the manifest and trust parts */
/* ============================================================ from source */
/* the devios-rebuild is here (a native program or a file on PATH) */
int upd_can_rebuild(void)
{
    struct vfs_stat sb;
    return proc_find_prog("devios-rebuild") || !vfs_stat("/usr/bin/devios-rebuild", &sb) ||
           !vfs_stat("/bin/devios-rebuild", &sb);
}

static int do_source(struct uctx *c)
{
    char rel[96];
    uint8_t *d = 0, h[32];
    size_t len = 0;
    char hx[65];
    if (!upd_can_rebuild()) {
        ksnprintf(c->why, sizeof c->why, "from-source needs devios-rebuild");
        return fail(c, -ENOSYS);
    }
    int rc = do_check(c);
    if (rc < 0) return rc;
    if (!c->m.has_src) {
        ksnprintf(c->why, sizeof c->why, "build %s has no source on the feed", c->m.build);
        return fail(c, -ENOENT);
    }
    stage(UPD_FETCHING, 0, "Downloading the source");
    c->total_bytes = c->m.src_size;
    c->done_bytes = 0;
    ksnprintf(rel, sizeof rel, "files/%s", c->m.src_sha);
    rc = get(c, rel, (size_t)c->m.src_size + 16, &d, &len);
    if (!rc) {
        sha256_slow(d, len, h);
        hex32(h, hx);
        if (len != c->m.src_size || strcmp(hx, c->m.src_sha)) {
            ksnprintf(c->why, sizeof c->why, "the source from the feed does not match the manifest");
            rc = -EBADMSG;
        }
    }
    if (!rc) {
        vfs_mkdir_p("/usr/src", 0755);
        rc = write_file("/usr/src/.devios.tar.upd", d, len);
        if (!rc) rc = vfs_rename("/usr/src/.devios.tar.upd", "/usr/src/devios.tar");
        if (rc) ksnprintf(c->why, sizeof c->why, "cannot write /usr/src/devios.tar (%s)", kstrerror(rc));
    }
    kmfree(d);
    if (rc) return fail(c, rc);
    /* the devios-rebuild builds /usr/src and, with --install,
     * installs the result and offers the restart (integration */
    stage(UPD_BUILDING, 0, "Building DeviOS from its source");
    klog(KLOG_NOTICE, "update: building %s from source", c->m.build);
    char *argv[3];
    argv[0] = "devios-rebuild";
    argv[1] = "--install";
    argv[2] = 0;
    struct proc_spawn_opts o;
    memset(&o, 0, sizeof o);
    o.fd_in = o.fd_out = o.fd_err = -1;
    o.flags = c->out >= 0 ? 0 : PROC_SPAWN_NO_TTY;
    int status = 0, pid = proc_spawn("devios-rebuild", argv, 0, &o);
    if (pid > 0) proc_wait(pid, &status, 0);
    if (pid <= 0 || !PROC_WIFEXITED(status) || PROC_WEXITSTATUS(status)) {
        ksnprintf(c->why, sizeof c->why, "devios-rebuild failed (%d)", pid <= 0 ? pid : PROC_WEXITSTATUS(status));
        return fail(c, -EIO);
    }
    stage(UPD_UPTODATE, 100, "Built from source");
    return 0;
}

/* ======================================================= restart offers */
/* A restart is only ever offered (the owner's rule): a notification plus the
 * Software Update app on its "Restart now" / "Later" prompt.  Later (or an
 * offer nobody answered) is offered again after update.remind_s; idle time
 * never restarts anything. */
static uint64_t offered_ms;     /* the last offer or "Later"; 0: no reminders */
static int idle_noted;

static void offer_open(void *arg)
{
    (void)arg;
    update_app_offer();                     /* on task 0, where apps are launched */
}

static void offer_restart(int again)
{
    offered_ms = clock_ms();
    if (!again) idle_noted = 0;
    klog(KLOG_NOTICE, "update: restart offered%s for %s", again ? " again" : "", st.restart_build);
    upr(UPR_DONE, 0, 1, st.restart_build);  /* the update toast, not a new one each time */
#ifdef UPD_RING3
    /* auto-update, restart-hold: Software never opens by itself, not now and not for a reminder.  The restart by itself waits for
     * its quiet time (sw_hold.c); one that only asks (restart=offer, an image-root computer) says so with one quiet notice a build,
     * whose click opens Software, and the taskbar's update button */
    if (sw_restart_auto()) klog(KLOG_INFO, "update: the restart into %s waits quietly", st.restart_build);
    else sw_restart_notice(st.restart_build);
    (void)offer_open;
#else
    ktimer_start(1, offer_open, 0);
#endif
}

/* ============================================================ operations */
/* the crash-loop guard.  While a build is fetched and applied,
 * P_TRY says "<build> <n>" (n: the runs that started on it); the run's end,
 * whatever its result, removes it.  So a run that finds n >= 2 for the same
 * build knows two runs never ended: the system went down twice while taking
 * that update (Build 204 -> 205 on the test laptop, three crashes in a row).
 * An automatic run then skips the build (P_SKIP, as after a rollback: the
 * next build clears it; devios-update --to ID still installs it by hand),
 * keeps the running build and says so in the log and a notification. */
#define P_TRY "/var/lib/devios/update-try"
static int try_begin(struct uctx *c)
{
    void *d;
    size_t n;
    int prev = 0;
    char line[64];
    if (!vfs_read_all(P_TRY, &d, &n, 64)) {
        char *s = d, *sp = 0;
        s[n < 63 ? n : 63] = 0;
        if ((sp = strchr(s, ' ')) && (size_t)(sp - s) == strlen(c->m.build) && !strncmp(s, c->m.build, (size_t)(sp - s)))
            prev = (int)kstrtol(sp + 1, 0, 10);
        kmfree(d);
    }
    if (prev >= 2 && c->automatic) {
        char a[48], b[48], msg[240];
        blabel(a, sizeof a, c->m.build, c->m.number, c->m.point);
        blabel(b, sizeof b, st.build, st.number, UPD_POINT(&st));
        klog(KLOG_ERR, "update: %s took the system down %d times while it was being installed; skipping it and staying "
             "on %s (the next build clears this; devios-update --to %s tries it by hand)", a, prev, b, c->m.build);
        char x[24];
        if (c->m.number > 0) ksnprintf(a, sizeof a, "Build %s", build_num(x, sizeof x, c->m.number, c->m.point)); else strlcpy(a, "The new build", sizeof a);
        if (st.number > 0) ksnprintf(b, sizeof b, "Build %s", build_num(x, sizeof x, st.number, UPD_POINT(&st))); else strlcpy(b, "the build it has", sizeof b);
        ksnprintf(msg, sizeof msg, "%s could not be installed: the computer restarted %d times while installing it. "
                  "DeviOS stays on %s and takes the next one.", a, prev, b);
        ui_notify("Software", msg, UI_ICON_WARNING);
        vfs_write_all(P_SKIP, c->m.build, strlen(c->m.build));
        strlcpy(st.skip, c->m.build, sizeof st.skip);
        vfs_unlink(P_TRY);
        bump();
        return 1;
    }
    if (prev) klog(KLOG_WARN, "update: the last %d run%s on %s did not end (the system went down); trying again", prev,
                   prev == 1 ? "" : "s", c->m.build);
    ksnprintf(line, sizeof line, "%s %d\n", c->m.build, prev + 1);
    vfs_mkdir_p(P_VAR, 0755);
    if (!vfs_write_all(P_TRY, line, strlen(line))) vfs_sync();   /* on the disk before the risky part */
    return 0;
}

#ifdef UPD_RING3
/* the history (sw_hist.c) after an update and after going back,
 * and the quiet notice: an automatic update that needs no restart says so
 * once ("Updated to Build N"); the toast's click opens Software on it */
int pkg_offer_parts(const char *build, char *out, size_t cap);   /* pkg.c */
static void history_update(struct uctx *c, const char *from, int from_n, uint64_t bytes, int automatic)
{
    struct sw_hist *h = kzalloc(sizeof *h);
    if (!h) return;
    h->kind = 'u';
    strlcpy(h->from, from, sizeof h->from);
    h->from_n = from_n;
    strlcpy(h->to, c->m.build, sizeof h->to);
    h->to_n = c->m.number;
    h->restart = st.restart == 1 || st.core_pending;       /* 2: only the desktop program waits, for no restart */
    h->by_auto = automatic;
    h->bytes = bytes;
    pkg_offer_parts(c->m.build, h->parts, sizeof h->parts);
    {
        char tt[12][120];
        int more = 0, nt = update_notes_titles(c->m.notes ? c->m.notes : "", tt, 12, &more);
        size_t k = 0;
        for (int i = 0; i < nt && k + 2 < sizeof h->notes; i++) {
            ksnprintf(h->notes + k, sizeof h->notes - k, "%s%s", k ? "\x1f" : "", tt[i]);
            k = strlen(h->notes);
        }
        if (more && k + 24 < sizeof h->notes) ksnprintf(h->notes + k, sizeof h->notes - k, "\x1f...and %d more", more);
    }
    int fresh = sw_hist_add(h);
    sw_offer_drop();
    if (fresh && automatic && !h->restart && !sw_apps_now()) {     /* auto-update: quiet; Software has the notes when it is opened */
        char t[64], x[24];
        if (c->m.number > 0) ksnprintf(t, sizeof t, "Updated to Build %s", build_num(x, sizeof x, c->m.number, c->m.point));
        else ksnprintf(t, sizeof t, "Updated to build %s", c->m.build);
        sw_notify(t, st.restart == 2 ? "No restart needed. The new desktop program takes over when no window is open." :
                  "No restart needed. Software, in the Start menu, tells what is new.", UI_ICON_INSTALLER);
        klog(KLOG_NOTICE, "software: notice %s, no restart needed", t);
    }
    kmfree(h);
}

/* to a build the owner chose, older than the one that was here */
static void history_went_back(struct uctx *c, const char *from, int from_n, uint64_t bytes, int automatic)
{
    struct sw_hist *h = kzalloc(sizeof *h);
    if (!h) return;
    h->kind = 'b';
    strlcpy(h->from, from, sizeof h->from);
    h->from_n = from_n;
    strlcpy(h->to, c->m.build, sizeof h->to);
    h->to_n = c->m.number;
    h->restart = st.restart == 1 || st.core_pending;       /* 2: only the desktop program waits, for no restart */
    h->by_auto = automatic;
    h->bytes = bytes;
    sw_hist_add(h);
    sw_offer_drop();
    kmfree(h);
}

void upd_history(struct uctx *c, const char *from, int from_n, uint64_t bytes, int automatic)
{
    if (c->back) history_went_back(c, from, from_n, bytes, automatic);
    else history_update(c, from, from_n, bytes, automatic);
}

static void history_back(const char *from, int from_n, int automatic)
{
    struct sw_hist *h = kzalloc(sizeof *h);
    if (!h) return;
    h->kind = 'b';
    strlcpy(h->from, from, sizeof h->from);
    h->from_n = from_n;
    strlcpy(h->to, st.build, sizeof h->to);
    h->to_n = st.number;
    /* the rollback's own answer (pkg.c's waiting file: a core line only when the kernel went back);
     * st.restart may still be the left build's (a compositor that waited) */
    struct sw_wait wv[4];
    char wb[40];
    int nw = sw_wait_load(wb, sizeof wb, wv, 4);
    for (int i = 0; i < nw; i++) if (wv[i].kind == 'c') h->restart = 1;
    h->by_auto = automatic;
    sw_hist_add(h);
    kmfree(h);
}
#endif

#ifdef UPD_RING3
/* One new core at a time: when a core does not start, the way back takes out the last update, and the core before it
 * must find its own release then.  So the next release waits until a core that is put in was started, and until a started
 * one has confirmed itself (a minute after the desktop).  1: it waits, *rc is the run's answer. */
static int held;
static int core_first(struct uctx *c, int *rc)
{
    static char told[32];                   /* automatic mode asks every 2 minutes: one log line for each build */
    char a[48], b[48], line[200];
    if (!installed() || c->back || !strcmp(c->m.build, c->inst)) return 0;       /* going back has its own rules (sw_back.c) */
    if (c->automatic && ((st.skip[0] && !strcmp(st.skip, c->m.build)) || sw_stay_leaves(&c->m))) return 0;   /* it does not go in at all */
    if (st.core_pending) {
        ksnprintf(line, sizeof line, "DeviOS %s waits for a restart; %s goes in after it.",
                  blabel(a, sizeof a, c->inst, st.number, UPD_POINT(&st)), blabel(b, sizeof b, c->m.build, c->m.number, c->m.point));
        say(c, line);
        if (strcmp(told, c->m.build)) klog(KLOG_INFO, "update: %s is held back: the core of %s waits for a restart", c->m.build, c->inst);
        strlcpy(told, c->m.build, sizeof told);
        stage(UPD_RESTART, 100, "Restart to finish");
        *rc = 0;
        return 1;
    }
    if (!upd_core_trial()) return 0;
    if (strcmp(told, c->m.build)) klog(KLOG_INFO, "update: %s is held back: the core of %s has not confirmed itself yet", c->m.build, c->inst);
    strlcpy(told, c->m.build, sizeof told);
    held = 1;                               /* automatic mode looks again as soon as it has */
    *rc = 0;
    if (c->automatic) return 1;
    ksnprintf(c->why, sizeof c->why, "build %s runs for the first time and is not confirmed yet; try again in a minute", c->inst);
    *rc = fail(c, -EAGAIN);
    return 1;
}
#endif

static int run_here(int op, int out, const char *to, const char *url, int automatic)
{
#ifdef UPD_RING3
    if (!sw_there()) {                       /* the add-on update.ko did not load (kernel/updmod.h) */
        strlcpy(st.error, "This start cannot install updates\nThe part that installs them did not start. Restart the computer; "
                "if that does not help, press F8 at the start.", sizeof st.error);
        stage(UPD_FAILED, 0, 0);
        return -ENODEV;
    }
#endif
    apk_init();                              /* `apk` after a live core patch brought it in (once) */
    if (!installed()) {
        /* installer media (the USB stick): an automatic update here pulled the
         * whole build into RAM while the installer wrote the drive, and the
         * install's read-back check failed on the test laptop */
        if (automatic) return -EBUSY;
        klog(KLOG_NOTICE, "update: running on installer media (root is not an installed disk)");
    }
#ifdef UPD_RING3
    if (upd_enter()) return -EBUSY;          /* one update in all of DeviOS (the kernel's lock) */
    busy = 0;
    upd_pull();                              /* what the last run (in any process) left */
    busy = 1;
#else
    if (busy) return -EBUSY;
#endif
#ifndef UPD_MODULE
    if (upd_fallback && op != UPD_OP_ROLLBACK) {     /* a failed core try is rolled back first */
        if (out >= 0) p_dprintf(out, "%s", "The update after a failed new core is being undone; try again in a minute.\n");
#ifdef UPD_RING3
        upd_leave();
#endif
        return -EBUSY;
    }
#ifdef UPD_RING3
    if (upd_fallback && !upd_try_current()) { upd_leave(); return -ECANCELED; }    /* another update went in meanwhile */
#endif
#endif
    busy = 1;
    struct uctx *c = kzalloc(sizeof *c);
    int rc = -ENOMEM;
    if (c) {
        c->out = out;
        c->automatic = automatic;
        c->url_arg = url;
        if (to) strlcpy(c->target, to, sizeof c->target);
        if (op == UPD_OP_ROLLBACK) {
#ifdef UPD_RING3
            char b_from[32];
            int b_from_n = st.number;
            strlcpy(b_from, st.build, sizeof b_from);
            rc = rollback_run(c, 0);
            if (!rc) history_back(b_from, b_from_n, automatic);
#else
            rc = rollback_run(c, 0);
#endif
        }
        else if (op == UPD_OP_SOURCE) rc = do_source(c);
        else {
#ifdef UPD_RING3
            c->ready = op == UPD_OP_APPLY && !automatic;      /* "Update now": the page says at once that it began */
#endif
            rc = do_check(c);
#ifdef UPD_RING3
            if (rc == 1 && op == UPD_OP_APPLY && core_first(c, &rc)) ;
            else
#endif
            if (rc == 1 && op == UPD_OP_APPLY) {
                if (automatic && st.skip[0] && !strcmp(st.skip, c->m.build)) rc = 0;     /* rolled back from it */
#ifdef UPD_RING3
                else if (automatic && sw_stay_leaves(&c->m)) rc = 0;       /* you went back to an older one */
                else if (automatic && sw_cancelled(c->m.build)) rc = 0;    /* you cancelled it (Update now takes it) */
#endif
                else if (try_begin(c)) rc = 0;                                            /* crashed on it twice */
                else {
                    int newer = strcmp(c->m.build, c->inst) != 0;     /* else parts this build lacks: no update */
#ifdef UPD_RING3
                    if (!newer && c->plan) pkg_now_write(c);
                    else pkg_now_clear();
#endif
                    /* one notification for the whole run, updated in place
                     * (update_progress.c): the build, its notes, the bar and the stage */
                    size_t lb = strlen(c->m.build), ln = c->m.notes ? strlen(c->m.notes) : 0;
                    char *bl = kmalloc(lb + ln + 2);
                    if (bl) {
                        memcpy(bl, c->m.build, lb);
                        bl[lb] = '\n';
                        if (ln) memcpy(bl + lb + 1, c->m.notes, ln);
                        bl[lb + 1 + ln] = 0;
                    }
                    if (newer) upr(UPR_BEGIN, (uint64_t)(c->m.number > 0 ? c->m.number : 0), 0, bl ? bl : c->m.build);
                    kmfree(bl);
#ifdef UPD_RING3
                    if (!automatic) sw_cancelled_set(0);
                    sw_cancel_clear();           /* a Cancel from before this run is not for it */
                    char h_from[32];             /* the history's "from" */
                    int h_from_n = st.number;
                    uint64_t h_bytes = st.bytes;
                    strlcpy(h_from, c->inst[0] ? c->inst : st.build, sizeof h_from);
                    if (!bar.on) bar_new();      /* one bar from here to the end */
                    if (c->back) {               /* the window looks for this line, as of pkg_rollback_all */
                        char bt[64];
                        ksnprintf(bt, sizeof bt, "Going back to build %s", c->m.build);
                        stage(UPD_FETCHING, 0, bt);
                    }
                    if (c->plan) sw_kept_seed(c);       /* what previous/ has is not downloaded again */
                    rc = 0;
                    if (c->here && !c->url[0] && st.bytes && (rc = feed_url(c))) fail(c, rc);
                    if (!rc)
#endif
                    rc = do_fetch(c);
#ifdef UPD_RING3
                    if (!rc) { uint64_t t; h_bytes = bar_wire(&t); }     /* what really came */
                    /* the switch-over: a Cancel asked now still leaves the old version (nothing is written yet) */
                    if (!rc && sw_cancel_asked()) { ksnprintf(c->why, sizeof c->why, "cancelled"); rc = fail(c, -ECANCELED); }
                    if (rc == -ECANCELED) sw_cancelled_set(c->m.build);
                    if (rc == -ECANCELED && !newer) pkg_leave_out(c);
                    sw_cancel_clear();
#endif
                    if (!rc) rc = do_apply(c);
                    if (!rc && newer) upr(UPR_DONE, 0, st.restart == 1 || st.core_pending ? 1 : 0, c->m.build);
#ifdef UPD_RING3
                    else if (rc == UPD_RERUN) {          /* the updater went first: progress, not a failure */
                        bar_keep(c->m.build);
                        upr(UPR_CORE, 0, 0, "Software updated itself; finishing the update\xE2\x80\xA6");
                    } else {                             /* the toast: the headline in words */
                        char pl[200], hd[100], tx[160];
                        if (c->target[0]) sw_back_plain(c, rc, pl, sizeof pl);
                        else sw_plain(rc, c->why, pl, sizeof pl);
                        sw_plain_split(pl, hd, sizeof hd, tx, sizeof tx);
                        upr(UPR_FAILED, 0, 0, hd);
                    }
                    if (!rc && newer) upd_history(c, h_from, h_from_n, h_bytes, automatic);
                    sw_jr_close(rc);                     /* only now is the run over */
                    if (rc < 0 && newer && rc != -ECANCELED && rc != -EINTR && !c->away)     /* History says that it failed */
                        sw_hist_failed(h_from, h_from_n, c->m.build, c->m.number, st.error, automatic);
                    pkg_now_clear();
#else
                    else upr(UPR_FAILED, 0, 0, c->why[0] ? c->why : kstrerror(rc));
#endif
                    vfs_unlink(P_TRY);                  /* the run ended */
                    if (!rc && automatic && (st.restart == 1 || st.core_pending)) offer_restart(0);   /* or a new core waits */
                }
            }
#ifdef UPD_RING3
            else if (rc < 0 && rc != -ERANGE && rc != -EBUSY && op == UPD_OP_APPLY && !c->away && c->m.build[0] && strcmp(c->m.build, c->inst))
                sw_hist_failed(c->inst, st.number, c->m.build, c->m.number, st.error, automatic);    /* its parts did not fit */
#endif
        }
#ifdef UPD_RING3
        run_away = c->away;
#endif
        pkg_plan_free(c);
        man_free(&c->m);
        man_free(&c->old);
        kmfree(c);
    }
#ifdef UPD_RING3
    bar.on = 0;
    upd_leave();
#else
    busy = 0;
#endif
    return rc;
}

#ifdef UPD_RING3
int upd_man_fetch(struct uctx *c, const char *rel, struct uman *m) { return man_fetch(c, rel, m); }
#endif

/* every update runs here.  In the core: through the updater
 * package when it runs (updmod.c), else the core's own updater, which
 * also starts the updater package when it put a new one first.  In the
 * package (UPD_MODULE): a run that put the updater first ends at once and
 * leaves the rest to the core's dispatcher, which starts the new updater
 * once this one has returned (it cannot reload itself while it runs). */
#ifdef UPD_MODULE
static struct { int set; struct upd_runargs a; char to[32], url[160]; } um_pending;
#endif
#ifdef UPD_RING3
/* a run that the power (or a crash of this program) stopped is finished before anything else (sw_back.c).
 * 0: there is none, or not any more */
static int journal_run(void)
{
    if (upd_fallback || !sw_jr_open()) return 0;
    if (upd_enter()) return -EBUSY;
    busy = 0;
    upd_pull();
    busy = 1;
    apk_init();
    int r = sw_jr_run();
    bar.on = 0;
    if (r == 1) offer_restart(0);
    upd_leave();
    bump();
    return !sw_jr_open() ? 0 : r < 0 ? r : -EAGAIN;
}
#endif
static int run(int op, int out, const char *to, const char *url, int automatic)
{
#ifdef UPD_MODULE
    int rc = run_here(op, out, to, url, automatic);
    if (rc == UPD_RERUN) {
        um_pending.a = (struct upd_runargs){ op, out, 0, 0, automatic };
        strlcpy(um_pending.to, to ? to : "", sizeof um_pending.to);
        strlcpy(um_pending.url, url ? url : "", sizeof um_pending.url);
        um_pending.set = 1;
        rc = 0;
    }
    return rc;
#elif defined(UPD_RING3)
    /* a run that put the updater (app-software) first goes on in
     * the new dv-software: this process becomes it (sw_main.c), with the
     * same run; when the exec fails, this one does the rest */
    /* "go back" is an install of the build that previous/ holds: it checks every file, can be stopped by
     * a power cut, and what runs changes with it.  A core that did not start goes back the short way */
    char kb[32];
    int rc = journal_run(), rb = op == UPD_OP_ROLLBACK && !upd_fallback && sw_kept_build(kb, sizeof kb);
    if (rc) {
        if (out >= 0 && rc != -EBUSY) p_dprintf(2, "devios-update: the run before this one was interrupted and is not finished yet; try again in a minute\n");
        return rc;
    }
    if (rb) { op = UPD_OP_APPLY; to = kb; }
    rc = run_here(op, out, to, url, automatic);
    if (rb && rc < 0 && run_away) {          /* a file of it is not here any more, and nobody answers: the old way */
        klog(KLOG_NOTICE, "update: build %s is not here whole and the server is away: going back with what is here", kb);
        rc = run_here(UPD_OP_ROLLBACK, out, 0, url, automatic);
    }
    if (rc == UPD_RERUN) {
        sw_rerun(op, to, url, automatic);
        going_on = 1;
        rc = run_here(op, out, to, url, automatic);
    }
    going_on = 0;
    if (rc == UPD_RERUN) {          /* it went first twice: never a code on the screen */
        klog(KLOG_ERR, "update: FAILED the updater went first again for %s; trying again at the next check", st.latest);
        strlcpy(st.error, "Software updated itself\nBut it could not finish the update yet. It tries again by itself in a few minutes.",
                sizeof st.error);
        stage(UPD_FAILED, 0, 0);
        upr(UPR_FAILED, 0, 0, "Software updated itself; the rest follows at the next check");
        rc = -EAGAIN;
    }
    return rc;
#else
    struct upd_runargs a = { op, out, to, url, automatic };
    int rc;
    if (updmod_run(&a, &rc)) return rc;
    rc = run_here(op, out, to, url, automatic);
    if (rc == UPD_RERUN) {                    /* the core put the updater package first: it does the rest */
        if (updmod_run(&a, &rc)) return rc;
        rc = run_here(op, out, to, url, automatic);   /* it did not start: the core's own updater goes on */
    }
    return rc;
#endif
}

int upd_run(int op, int out_fd) { return run(op, out_fd, 0, 0, 0); }
#ifdef UPD_RING3
int upd_run_to(const char *id, int out) { return run(UPD_OP_APPLY, out, id, 0, 0); }
#endif

/* /lib/modules/<abi>/updater.ko, the updater package's file */
int upd_is_updater_file(const char *p)
{
#ifdef UPD_RING3
    if (!strcmp(p, "/usr/bin/dv-software")) return 1;     /* the updater is this program now */
#endif
    size_t l = strlen(p);
    return !strncmp(p, "/lib/modules/", 13) && l > 24 && !strcmp(p + l - 11, "/updater.ko");
}
#if !defined(UPD_MODULE) && !defined(UPD_RING3)
/* the core's own updater, whatever runs */
int upd_run_args(const struct upd_runargs *a) { return run_here(a->op, a->out, a->to, a->url, a->automatic); }
#endif

static void worker(void *arg)
{
    run((int)(uintptr_t)arg, -1, 0, 0, 0);
}

void upd_spawn(int op)
{
    if (busy) return;
#ifdef UPD_RING3
    {   /* the Software window asks the daemon (it runs the updater that goes first) */
        char line[32];
        ksnprintf(line, sizeof line, "run %d", op);
        if (sw_mode == SW_GUI && !sw_daemon_request(line)) return;
    }
#endif
    task_spawn("update", worker, (void *)(uintptr_t)op, 64 * 1024);
}

/* The restart goes through power_request(1), like the Start menu's Restart:
 * it plays the whole shutdown sound (at most 3 s), then reboots.  The marker
 * comes first and is flushed to the PC at once (the release tool waits for it). */
static int restarting;

int coreswap_request(const char *path, const char *to) __attribute__((weak));   /* handover.h */
void upd_restart(void)
{
    if (restarting) return;                 /* asked again while the shutdown sound plays */
    restarting = 1;
#ifdef UPD_RING3
    /* the kernel says "update: restarting into" and swaps the core or restarts */
    upd_pull();
    if (sw_req(DVU_RESTART, st.restart_build[0] ? st.restart_build : st.build,
               strlen(st.restart_build[0] ? st.restart_build : st.build) + 1, 0, 0) < 0)
        power_request(1);                   /* update.ko is gone: a plain restart */
    return;
#endif
    klog(KLOG_NOTICE, "update: restarting into %s", st.restart_build[0] ? st.restart_build : st.build);
    /* the quick core swap (no BIOS; the session comes back);
     * when the swap is refused it restarts through power_request itself */
    if (coreswap_request && coreswap_request(0, st.restart_build[0] ? st.restart_build : st.build) == 0) return;
    vfs_sync();
    power_request(1);
}

void upd_restart_later(void)
{
    long fr;
    UPD_FWD("restart_later", 0, 0, 0, 0, &fr);
#ifdef UPD_RING3
    if (sw_mode != SW_DAEMON && !sw_daemon_request("later")) return;   /* the daemon offers it again */
#endif
    offered_ms = clock_ms();                /* offered again after update.remind_s */
    klog(KLOG_NOTICE, "update: restart later");
}

/* ========================================================= automatic mode */
static int idle_filter(const struct input_event *ev, void *arg)
{
    (void)ev;
    (void)arg;
    last_input_ms = clock_ms();
    return 0;
}

/* the network came back after a link drop (net_if.c): check at once */
void update_net_back(void)
{
    if (!busy) { kick = 1; klog(KLOG_INFO, "update: the network is back; checking now"); }
}

#ifdef UPD_RING3
/* "Close them and finish": Software asked the open programs to
 * quit (the session's normal quit) and closed itself; the compositor that
 * waited for them restarts live once none is left (up to a minute), and the
 * update is finished without a restart when nothing else waits */
int session_app_restart(const char *app_id, const char *from, const char *to);   /* sw_kapi.c: /dev/dvupdate */
static int quiet_wait;                                         /* sweep3: finish_waiting says nothing of what still waits */
static int finish_waiting(int tries)                           /* tries, a second apart; sweep3: 1 something still waits */
{
    struct sw_wait *w = kcalloc(16, sizeof *w);
    char build[40];
    if (!w) return 0;
    if (upd_enter()) { kmfree(w); klog(KLOG_NOTICE, "update: finish: another update runs; later"); return 0; }
    int n = sw_wait_load(build, sizeof build, w, 16), k = 0, done = 0, core = 0, left = 0;
    for (int i = 0; i < n; i++) {
        int rs = !strcmp(w[i].id, "dvcomp") && sw_core_version() < 186;       /* as in pkg.c, kind_program */
        if (w[i].kind != 'a' || rs) { core |= w[i].kind == 'c' || w[i].kind == 'x' || rs; w[k++] = w[i]; continue; }
        int r = -EBUSY;
        for (int t = 0; t < tries && r == -EBUSY; t++) {
            if (t) task_sleep_ms(1000);
            r = session_app_restart(w[i].id, w[i].from, w[i].to);
        }
        if (!r || !quiet_wait)                             /* sweep3: desktop_turn's retries say it once */
            klog(r ? KLOG_WARN : KLOG_NOTICE, "update: finish: %s %s -> %s %s", w[i].id, w[i].from, w[i].to,
                 r ? "still waits (programs are open)" : "restarted live");
        if (r) { w[k++] = w[i]; left = 1; }
        else done++;
    }
    if (!done && !left && st.restart == 2) done = 1;       /* the list is gone: nothing waits */
    sw_wait_write(build, w, k);
    if (done && !left && !core && !st.core_pending) {      /* a driver in use waits for no restart */
        st.restart = 0;
        st.restart_build[0] = 0;
        stage(UPD_UPTODATE, 100, "Up to date");
        sw_hist_set_restart(build, 2);
        build_now(st.build, st.number, UPD_POINT(&st));
        klog(KLOG_NOTICE, "update: finished %s with no restart", build);
    }
    upd_leave();
    kmfree(w);
    return left;
}

/* only the desktop program waits (restart 2): nobody has to do anything about it.  When no window is open
 * and nobody has touched the computer for a moment (the screen goes blank while the new one starts), it takes over */
static void desktop_turn(void)
{
    static uint64_t next, back_ms;                  /* sweep3: back_ms, the wait after a refusal */
    static int refused;
    uint64_t now = clock_ms();
    struct sw_openapp o[16];
    if (st.restart != 2 || st.core_pending || busy || restarting || now < next ||
        now - last_input_ms < (uint64_t)knob("update.desktop_s", 20) * 1000) return;
    next = now + 5000;
    int no = sw_open_apps(o, 16);
    if (no > 0 && sw_apps_now() && now - last_input_ms >= (uint64_t)knob("update.restart_idle_s", 120) * 1000) {
        /* auto-update: nobody is at the computer: the programs with windows close (the session's normal quit), the new desktop
         * program takes over, and they open again.  Not while one of them has work that is not saved */
        int i;
        for (i = 0; i < no && !sw_app_unsaved(o[i].id); i++) ;
        if (i < no) { next = now + 30000; return; }
        next = now + 60000;
        klog(KLOG_NOTICE, "update: nobody is at the computer: %d program%s close for the new desktop program and open again", no,
             no == 1 ? "" : "s");
        for (i = 0; i < no; i++) sw_app_quit(o[i].id);
        finish_waiting(30);
        for (i = 0; i < no; i++) sw_app_launch(o[i].id);
        klog(KLOG_NOTICE, "update: restarted %d program%s and the desktop program (0 waited for unsaved work)", no, no == 1 ? "" : "s");
        return;
    }
    if (no > 0) return;
    /* sweep3: no app of the session has a window, but a program outside it can still hold a Wayland connection (a virtual
     * machine's window, QEMU on the test PC): the kernel refuses the restart then.  This said "no window is open", tried
     * every minute and logged three lines each time for hours (the second test PC, the test PC).  Now the line comes once,
     * and after a refusal the next try waits twice as long, up to half an hour */
    if (!refused) klog(KLOG_NOTICE, "update: no app window is open and nobody is at the computer: the new desktop program takes over");
    quiet_wait = refused;
    int left = finish_waiting(1);
    quiet_wait = 0;
    if (left) {
        if (!refused) klog(KLOG_NOTICE, "update: the new desktop program waits: a program outside the session's apps is connected to the "
                           "desktop; it is tried again now and then");
        refused = 1;
        back_ms = back_ms ? (back_ms * 2 < 1800000 ? back_ms * 2 : 1800000) : 120000;
        next = now + back_ms;
    } else {
        refused = 0;
        back_ms = 0;
        next = now + 60000;
    }
}

/* the daemon's share of each second: the status another process
 * left, the time since the last input (the kernel's), and what others asked
 * for through the kernel (Software's buttons, "Later", the network coming
 * back, a new core's try that failed or confirmed itself) */
static void r3_events(void)
{
    upd_pull();
    uint64_t idle = sw_idle_ms(), now = clock_ms();
    last_input_ms = now > idle ? now - idle : 0;
    char *ev = 0;
    size_t n = 0;
    if (sw_req(DVU_EVENTS, 0, 0, (void **)&ev, &n) < 0 || !ev) { kmfree(ev); return; }
    for (char *l = ev; l && *l; ) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        if (!strncmp(l, "run ", 4)) {
            int op = (int)kstrtol(l + 4, 0, 10);
            if (op >= UPD_OP_CHECK && op <= UPD_OP_SOURCE) run(op, -1, 0, 0, 0);
        } else if (!strncmp(l, "to ", 3)) { if (id_ok(l + 3)) run(UPD_OP_APPLY, -1, l + 3, 0, 0); }     /* sw_build_go */
        else if (!strncmp(l, "check-files ", 12)) sw_check_daemon(l[12] == '1');
        else if (!strcmp(l, "later")) upd_restart_later();
        else if (!strcmp(l, "finish")) finish_waiting(60);   /* Software closed the programs it waited for */
        else if (!strcmp(l, "kick")) update_net_back();
        else if (!strcmp(l, "core-state")) {     /* a live patch changed the running core */
            char *v = 0;
            size_t vn = 0;
            if (sw_req(DVU_LP_STATE, 0, 0, (void **)&v, &vn) == 0 && v) {
                const char *b = v, *e = b + strlen(b) + 1, *pj = e < v + vn ? e + strlen(e) + 1 : "";
                if (e >= v + vn) e = "";
                if (pj >= v + vn) pj = "[]";
                pkg_state_core(b, e, pj);
            }
            kmfree(v);
        }
        else if (!strncmp(l, "try-failed ", 11)) upd_core_try_failed(l + 11);
        else if (!strncmp(l, "confirmed ", 10)) {
            upd_core_confirmed(l + 10);
            if (held) { held = 0; kick = 1; }
        }
        else if (!strncmp(l, "pkg-rollback ", 13)) {
            char f[24] = "", t[24] = "";
            int r = pkg_rollback(l + 13, f, t, sizeof f);
            if (r) klog(KLOG_WARN, "update: rollback of %s for the session: %s", l + 13, kstrerror(r));
        }
        l = e ? e + 1 : 0;
    }
    kmfree(ev);
    if (!busy && !sw_check_busy()) sw_daemon_idle();             /* a new dv-software: this process becomes it */
}
#endif

#ifdef UPD_RING3
/* it does not look at the server by itself: said once, in the marker's words.  The release tool takes an installed system without
 * "update: check " in the log of its start for one that has no updater, and would install the test laptop anew */
static void no_look(const char *why)
{
    static const char *said;
    if (said != why && why) klog(KLOG_NOTICE, "update: check put off: %s", why);
    said = why;
}
#endif

#ifdef UPD_RING3
static void tell_newer(void)                     /* once for each build, also over a restart */
{
    void *d = 0;
    size_t n = 0;
    char t[64], x[24];
    if (st.state != UPD_AVAILABLE || !st.latest[0] || !strcmp(st.latest, st.build) || !strcmp(st.latest, st.skip) || sw_went_back()) return;
    int told = !vfs_read_all(D_ENG "/told.txt", &d, &n, 64) && n && !strcmp(d, st.latest);
    kmfree(d);
    if (told || vfs_write_all(D_ENG "/told.txt", st.latest, strlen(st.latest))) return;
    if (st.latest_number > 0) ksnprintf(t, sizeof t, "Build %s is ready", build_num(x, sizeof x, st.latest_number, UPD_LPOINT(&st)));
    else strlcpy(t, "A new build is ready", sizeof t);
    sw_notify(t, "It waits for you: Software has Update now.", UI_ICON_INSTALLER);
    klog(KLOG_NOTICE, "software: notice %s, automatic updates are off", t);
}
#endif

static void auto_task(void *arg)
{
    uint64_t next = 0, every = (uint64_t)knob("update.every_s", 115) * 1000;   /* 2 minutes, less the time a check takes */
    (void)arg;
#ifdef UPD_RING3
    int left_seen = 0;
#endif
    for (;;) {
        task_sleep_ms(1000);
#ifdef UPD_RING3
        r3_events();
        static uint64_t jr_at;                       /* a run that was stopped: at once, then once a minute */
        if (!busy && !upd_fallback && clock_ms() >= jr_at && sw_jr_open()) {
            journal_run();
            jr_at = clock_ms() + 60000;
            continue;
        }
        if (!left_seen) { left_seen = 1; upd_try_left(); if (upd_core_trial() && !vfs_write_all(P_SHOWN, st.build, strlen(st.build))) vfs_sync(); }
#endif
#ifdef UPD_RING3
        if (!busy && pkg_queue_run()) continue;      /* what Software asked for, one after the other */
        if (!busy) sw_apps_tick();                   /* auto-update: programs that waited for their work to be saved */
        desktop_turn();
#endif
        uint64_t now = clock_ms(), quiet = last_input_ms > applied_ms ? last_input_ms : applied_ms;
        int need = st.restart == 1 || st.core_pending;          /* not for the desktop program alone */
        if (need && !restarting && !idle_noted &&
            now - quiet >= (uint64_t)knob("update.idle_s", 300) * 1000) {
            idle_noted = 1;                 /* restarted here; now it only says so */
            klog(KLOG_NOTICE, "update: no input for %llu s; the restart into %s waits for you (offered, never forced)",
                 (unsigned long long)((now - quiet) / 1000), st.restart_build);
        }
#ifdef UPD_RING3
        /* a restart that waits since another process installed something ("Update now" in a Terminal), or
         * since before this daemon was the new one: it counts as offered from now on */
        if (need && !restarting && !busy && !offered_ms) offered_ms = now;
        /* and nothing runs that it would cut off, and the notice was there for a minute (sw_hold.c) */
        int due = sw_restart_tick(need && !restarting && !busy && offered_ms, now - offered_ms, now - last_input_ms, st.restart_build);
#else
        int due = need && !restarting && !busy && offered_ms && auto_restart &&
                  now - offered_ms >= (uint64_t)knob("update.restart_s", 20) * 1000 &&
                  now - last_input_ms >= (uint64_t)knob("update.restart_idle_s", 120) * 1000;    /* owner wait until idle */
#endif
        if (due) {
            klog(KLOG_NOTICE, "update: restarting by itself into %s (restart=auto, no input for %llu s)", st.restart_build,
                 (unsigned long long)((now - last_input_ms) / 1000));
            upd_restart();
            continue;
        }
        if (need && !restarting && !busy && offered_ms &&
#ifdef UPD_RING3
            !sw_restart_in() &&
#endif
            now - offered_ms >= (uint64_t)knob("update.remind_s", 3600) * 1000)
            offer_restart(1);
        if (busy || (now < next && !kick) || !net_gateway(0)) continue;
        char u[160];
        conf_load(u, sizeof u);
#ifdef UPD_RING3
        if (!st.auto_on) {
            /* "Software tells you about a new build, and waits for Update now": so it looks, and says it once.  Not with
             * update.auto=0 on the command line, which is for tests: that one asks no server at all */
            if (kcmdline_int("update.auto", -1) == 0 || sw_pause_get()) no_look("automatic updates are off");
            else { kick = 0; next = now + every; no_look(0); run(UPD_OP_CHECK, -1, 0, 0, 1); tell_newer(); continue; }
        }
#endif
        if (!st.auto_on) { next = now + every; continue; }
#ifdef UPD_RING3
        if (sw_pause_get()) { no_look("automatic updates are paused"); kick = 0; next = now + every; continue; }      /* "Update now" works all the same */
        no_look(0);
#endif
        kick = 0;
        next = now + every;                     /* from the start of a check */
        run(UPD_OP_APPLY, -1, 0, 0, 1);
#ifdef UPD_RING3
        if (!busy) sw_progs_daily();            /* what the owner added from the Catalog: at most once a day */
#endif
    }
}

/* ============================================================== command */
#ifdef UPD_RING3
static const char *when_text(int64_t at, char *t, size_t cap)
{
    struct clock_tm tm;
    clock_localtime(at, &tm);
    clock_strftime(t, cap, "%Y-%m-%d %H:%M", &tm);
    return t;
}

/* --pause day|week|off */
static int pause_cmd(const char *v)
{
    char t[40];
    int64_t s = !strcmp(v, "day") ? 86400 : !strcmp(v, "week") ? 7 * 86400 : !strcmp(v, "off") ? 0 : -1;
    if (s < 0) { p_dprintf(2, "devios-update: --pause takes day, week or off\n"); return 2; }
    int rc = sw_pause_set(s ? clock_time() + s : 0);
    if (rc) { p_dprintf(2, "devios-update: cannot write %s (%s)\n", P_CONF, kstrerror(rc)); return 1; }
    if (s) p_printf("Automatic updates are paused until %s.\n", when_text(clock_time() + s, t, sizeof t));
    else p_printf("Automatic updates go on.\n");
    return 0;
}
#endif
static void status_print(void)
{
    char t[40];
    struct clock_tm tm;
    char lb[48];
    p_printf("Installed:   DeviOS %s%s%s%s\n", blabel(lb, sizeof lb, st.build, st.number, UPD_POINT(&st)), st.built[0] ? ", built " : "",
             st.built, "");
    p_printf("Update feed: %s\n", st.url[0] ? st.url : "(none: url= in /etc/devios/update.conf names one)");
    if (st.checked) {
        clock_localtime(st.checked, &tm);
        clock_strftime(t, sizeof t, "%Y-%m-%d %H:%M", &tm);
        p_printf("Last check:  %s: newest %s%s\n", t, blabel(lb, sizeof lb, st.latest, st.latest_number, UPD_LPOINT(&st)),
                 !strcmp(st.latest, st.build) ? " (installed)" : "");
    } else p_printf("Last check:  none yet\n");
    p_printf("Automatic:   %s\n", st.auto_on ? "on (checks every 2 minutes)" : "off");
#ifdef UPD_RING3
    if (sw_pause_get()) p_printf("Paused:      until %s\n", when_text(sw_pause_get(), t, sizeof t));
    int64_t tried = 0;
    int aw = sw_away(&tried);
    if (aw) p_printf("Server:      no answer at %s%s\n", when_text(tried, t, sizeof t), aw == 2 ? ", for more than a day" : "");
    if (st.state == UPD_FETCHING || st.state == UPD_APPLYING || st.state == UPD_BUILDING)
        p_printf("Now:         %s (%d%% of all)\n", st.stage, st.pct);
#endif
    if (st.restart == 1 || st.core_pending)
        p_printf("Waiting:     a restart into build %s (devios-update --restart)\n", st.restart_build);
    else if (st.restart)
        p_printf("Waiting:     the new desktop program takes over when no window is open\n");
    if (st.pkg_mode)                                /* release numbers stay inside: the owner sees Build N */
        p_printf("Packages:    on%s\n", st.core_pending ? " (a new core waits for a restart)" : "");
    if (st.skip[0]) p_printf("Skipped:     build %s (rolled back from it)\n", st.skip);
    if (st.state == UPD_FAILED) p_printf("Last error:  %s\n", st.error);
}

/* tests only: devios-update --unpack-test DL OLD SHA SIZE runs a
 * delta (or with OLD "-" a .gz) through dd_unpack as an update would, so the
 * longest stretch without a yield shows in /proc/cpustat */
static int unpack_test(char **v)
{
    struct ufile f;
    char cp[128];
    memset(&f, 0, sizeof f);
    f.path = v[1];
    strlcpy(f.sha, v[2], sizeof f.sha);
    f.size = (uint64_t)kstrtol(v[3], 0, 10);
    upd_cache_path(cp, sizeof cp, f.sha, 0);
    mkparent(cp);
    uint64_t t0 = clock_ms();
    int rc = dd_unpack(&f, v[0], strcmp(v[1], "-") ? v[1] : 0, cp);
    p_printf("unpack-test: %s in %llu ms\n", rc ? kstrerror(rc) : "ok", (unsigned long long)(clock_ms() - t0));
    vfs_unlink(cp);
    return rc ? 1 : 0;
}

/* tests only: devios-update --guard-test BUILD begin|end: the
 * crash-loop guard's start of an automatic run on BUILD (prints "skip" or
 * "go"), or its end */
static int guard_test(const char *build, const char *what)
{
    if (!strcmp(what, "end")) { vfs_unlink(P_TRY); p_printf("guard-test: end\n"); return 0; }
    struct uctx *c = kzalloc(sizeof *c);
    if (!c) return 1;
    strlcpy(c->m.build, build, sizeof c->m.build);
    c->automatic = 1;
    int r = try_begin(c);
    kmfree(c);
    p_printf("guard-test: %s\n", r ? "skip" : "go");
    return 0;
}

static int upd_main(int argc, char **argv)
{
#ifdef UPD_RING3
    upd_pull();                               /* what the daemon (or another run) knows */
#endif
#if !defined(UPD_MODULE) && !defined(UPD_RING3)
    int fr;
    if (updmod_cmd("upd_main", argc, argv, &fr)) return fr;
#endif
    int op = UPD_OP_CHECK, opset = 0, restart = 0, status = 0;
    const char *to = 0, *url = 0, *autov = 0;
#ifdef UPD_RING3
    const char *pausev = 0;
    int builds = 0, files = 0, repair = 0;
#endif
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--check") || !strcmp(a, "-c")) { op = UPD_OP_CHECK; opset = 1; }
        else if (!strcmp(a, "--apply") || !strcmp(a, "-a")) { op = UPD_OP_APPLY; opset = 1; }
        else if (!strcmp(a, "--rollback")) { op = UPD_OP_ROLLBACK; opset = 1; }
        else if (!strcmp(a, "--from-source")) { op = UPD_OP_SOURCE; opset = 1; }
        else if (!strcmp(a, "--restart") || !strcmp(a, "-r")) restart = 1;
        else if (!strcmp(a, "--status") || !strcmp(a, "-s")) status = 1;
        else if (!strcmp(a, "--to") && i + 1 < argc) { to = argv[++i]; op = UPD_OP_APPLY; opset = 1; }
        else if (!strcmp(a, "--url") && i + 1 < argc) url = argv[++i];
        else if (!strcmp(a, "--auto") && i + 1 < argc) autov = argv[++i];
#ifdef UPD_RING3
        else if (!strcmp(a, "--pause") && i + 1 < argc) pausev = argv[++i];
        else if (!strcmp(a, "--builds")) builds = 1;
        else if (!strcmp(a, "--check-files")) files = 1;
        else if (!strcmp(a, "--repair")) repair = files = 1;
#endif
        else if (!strcmp(a, "--unpack-test") && i + 4 < argc) return unpack_test(argv + i + 1);   /* tests */
        else if (!strcmp(a, "--guard-test") && i + 2 < argc) return guard_test(argv[i + 1], argv[i + 2]);   /* tests */
        else {
            p_dprintf(2, "devios-update: unknown option %s (see devios-update --help)\n", a);
            return 2;
        }
    }
    if (to && !id_ok(to)) { p_dprintf(2, "devios-update: %s is not a build id\n", to); return 2; }
    if (autov) {
        int on = !strcmp(autov, "on") || !strcmp(autov, "1");
        upd_set_auto(on);
        p_printf("Automatic updates are %s.\n", on ? "on" : "off");
        if (!opset && !restart && !status) return 0;
    }
#ifdef UPD_RING3
    if (pausev) {
        int r = pause_cmd(pausev);
        if (r || (!opset && !restart && !status)) return r;
    }
    if (builds) return sw_builds_print();
    if (files) return sw_check_print(repair);
#endif
    if (status) { status_print(); if (!opset && !restart) return 0; }
    if (restart && !opset) {
        if (!st.restart && !st.core_pending) { p_printf("No update is waiting for a restart.\n"); return 0; }
        upd_restart();
        return 0;
    }
    if (busy) { p_dprintf(2, "devios-update: another update is running (see the Software Update app)\n"); return 1; }
    int rc = run(op, 1, to, url, 0);
#ifdef UPD_RING3
    if (rc == -EBUSY) p_dprintf(2, "devios-update: another update is running (see the Software app)\n");
    if (rc == -ENODEV && !sw_there()) p_dprintf(2, "devios-update: this start cannot install updates: the add-on update.ko is not loaded (dmesg says why)\n");
#endif
    if (rc >= 0 && (st.restart || st.core_pending)) {
        if (restart) { upd_restart(); return 0; }
        if ((st.restart == 1 || st.core_pending) && (op != UPD_OP_CHECK || st.state == UPD_RESTART))
            p_printf("Restart to finish: devios-update --restart, or Restart now in Software Update.\n");
    }
    return rc < 0 ? 1 : 0;
}

static const struct proc_prog upd_prog = {
    "devios-update", upd_main, "update DeviOS from the update feed",
    "Usage: devios-update [--check | --apply | --to ID | --rollback | --from-source] [--restart]\n"
    "                       [--status] [--auto on|off] [--pause day|week|off] [--url URL]\n"
    "                       [--builds] [--check-files [--repair]]\n"
    "  --check        look for a newer build on the update feed (the default)\n"
    "  --apply        download and install the newest build: programs and data at once;\n"
    "                 a new kernel or boot code needs a restart\n"
    "  --to ID        install build ID from the feed, even an older one\n"
    "  --rollback     go back to the build before the last update\n"
    "  --restart      restart now to finish an update (with --apply: right after it)\n"
    "  --from-source  rebuild DeviOS here from its source (devios-rebuild)\n"
    "  --status       the installed build, the feed, automatic mode\n"
    "  --auto on|off  turn automatic updates on or off (/etc/devios/update.conf)\n"
    "  --pause day|week|off  no automatic update for that long (off: they go on)\n"
    "  --builds       the builds this computer can go to (--to ID)\n"
    "  --check-files  compare DeviOS's files with the signed list of the installed build;\n"
    "                 with --repair the damaged ones are fetched again\n"
    "  --url URL      use this update feed for this run\n",
};

/* ====================================================== for pkg.c */
struct upd_status *upd_sp(void) { return &st; }
int  upd_fail(struct uctx *c, int rc) { return fail(c, rc); }
void upd_say(struct uctx *c, const char *s) { say(c, s); }
void upd_stage(int state, int pct, const char *text) { stage(state, pct, text); }
void upd_bump(void) { bump(); }
int  upd_get(struct uctx *c, const char *rel, size_t max, uint8_t **body, size_t *len) { return get(c, rel, max, body, len); }
int  upd_feed_url(struct uctx *c) { return feed_url(c); }
int  upd_load_key(struct uctx *c) { return load_key(c); }
int  upd_sig_ok(struct uctx *c, const void *data, size_t n, const uint8_t *sig, size_t sn) { return sig_ok(c, data, n, sig, sn); }
int  upd_man_parse(struct uman *m, const char *s, size_t n, char *why, size_t wcap) { return man_parse(m, s, n, why, wcap); }
void upd_man_free(struct uman *m) { man_free(m); }
struct ufile *upd_ufind(struct ufile *v, int n, const char *path) { return ufind(v, n, path); }
int  upd_list_load(struct uman *l) { return list_load(l); }
int  upd_list_load_from(struct uman *l, const char *path) { return list_load_from(l, path); }
int  upd_hash_file(const char *path, char *hex, uint64_t *size) { return hash_file(path, hex, size); }
int  upd_write_file(const char *p, const void *d, size_t n) { return write_file(p, d, n); }
int  upd_mkparent(const char *path) { return mkparent(path); }
int  upd_rm_tree(const char *p) { return rm_tree(p, 0); }
int  upd_dir_names(const char *dir, char **out) { return dir_names(dir, out); }
int  upd_copy_file(const char *from, const char *to) { return copy_file(from, to); }
void upd_release_stamp(const char *build, int number, int point) { release_stamp(build, number, point); }
void upd_build_now(const char *build, int number, int point) { build_now(build, number, point); }
int  upd_copy_hashed(const char *from, const char *to, char *hex, uint64_t *size) { return copy_hashed(from, to, hex, size); }
#ifdef UPD_MODULE
/* the module loader asks the core's copy (upd_module_trusted), so it reads again too */
void upd_trust_reset(void) { trust_reset(); upd_trust_reset_core(); }
#else
void upd_trust_reset(void) { trust_reset(); }
void upd_trust_reset_core(void) { trust_reset(); }
#endif
int  upd_is_home(const char *p) { return is_home(p); }
int  upd_is_conf(const char *p) { return is_conf(p); }
int  upd_path_ok(const char *p) { return path_ok(p); }
int  upd_is_hex64(const char *s) { return is_hex64(s); }
void upd_hex32(const uint8_t *h, char *out) { hex32(h, out); }
int  upd_installed(void) { return installed(); }
int  upd_do_fetch(struct uctx *c) { return do_fetch(c); }
int  upd_boot_write(struct uctx *c) { return boot_write(c); }
int  upd_boot_check(struct uctx *c) { return boot_check(c); }
int  upd_boot_slotted(void) { return bw_slot; }
void upd_inst_read(char *id, size_t cap) { inst_read(id, cap); }
void upd_mb(uint64_t b, char *out, size_t cap) { mb(b, out, cap); }
int  upd_enter(void)
{
    long fr;
    if (UPD_FWD("enter", 0, 0, 0, 0, &fr)) return (int)fr;
#ifdef UPD_RING3
    /* of two threads one gets it (the kernel's lock is this process's: it says yes to both) */
    if (__atomic_exchange_n(&busy, 1, __ATOMIC_ACQ_REL)) return -EBUSY;
    if (sw_lock()) { busy = 0; return -EBUSY; }      /* the kernel's lock, for every process */
#else
    if (busy) return -EBUSY;
    busy = 1;
#endif
    return 0;
}
void upd_leave(void)
{
    long fr;
    if (UPD_FWD("leave", 0, 0, 0, 0, &fr)) return;
#ifdef UPD_RING3
    bar.on = 0;
    sw_unlock();                             /* before busy: else another thread's lock would go with it */
    __atomic_store_n(&busy, 0, __ATOMIC_RELEASE);
#else
    busy = 0;
#endif
}

struct uctx *upd_ctx_new(int out)
{
    struct uctx *c = kzalloc(sizeof *c);
    if (c) c->out = out;
    return c;
}

void upd_ctx_free(struct uctx *c)
{
    if (!c) return;
    pkg_plan_free(c);
    man_free(&c->m);
    man_free(&c->old);
    kmfree(c);
}

/* ================================================================== init */
/* names.h: the old command name, for a release */
static const struct proc_prog upd_prog_old = {
    OLD_UPDATE_CMD, upd_main, "the old name of " NOW_UPDATE_CMD " (it goes after a release)", 0,
};

/* the updater's state from the disk (update_init; the updater package's init) */
static int state_init(void)
{
    st.installed = installed();
    inst_read(st.build, sizeof st.build);
    st.number = debug_build_number();
    upd_pt_set(&st, 1, st.number > 0 ? rel_point() : 0);     /* Build 289.1 */
    if (!st.installed)
        st.state = UPD_NETBOOT;   /* netboot media: still bring the updater up */
    void *d;
    size_t n;
    char u[160], why[96];
    struct uman *t = kzalloc(sizeof *t);
    if (t && !vfs_read_all(P_INST, &d, &n, MAN_MAX)) {
        if (!man_parse(t, d, n, why, sizeof why) && !strcmp(t->build, st.build)) strlcpy(st.built, t->built, sizeof st.built);
        kmfree(d);
        man_free(t);
    }
    kmfree(t);
    if (!vfs_read_all(P_SKIP, &d, &n, 64)) {
        strlcpy(st.skip, d, sizeof st.skip);
        for (char *s = st.skip; *s; s++) if (k_isspace(*s)) *s = 0;
        kmfree(d);
    }
    conf_load(u, sizeof u);
    vfs_mkdir_p(P_VAR, 0755);
    return 1;
}

#if !defined(UPD_MODULE) && !defined(UPD_RING3)   /* ring 3: the kernel starts the daemon again */
/* the installer entered the drive it installed with no restart
 * (install.c): the rest of update_init, which stopped at "netboot media" */
void pkg_root_switched(void);
void update_root_switched(void)
{
    if (st.installed || !installed()) return;
    pkg_root_switched();
    if (!state_init()) return;
    input_add_filter(idle_filter, 0);
    klog(KLOG_NOTICE, "update: ready build %s auto %s (updater %s)", st.build, st.auto_on ? "on" : "off", UPD_VERSION);
    if (!auto_spawned) { auto_spawned = 1; task_spawn("update-auto", auto_task, 0, 64 * 1024); }
}
#endif

#ifdef UPD_RING3
static struct { int set, op, automatic; char to[32], url[160]; } r3_rerun;

/* every dv-software process: the commands, the packages, the
 * state from the disk, then what the kernel's copy says (the last run) */
void upd_ring3_init(void)
{
    proc_register(&upd_prog);
    pkg_init();
    if (NAMES_MOVED) proc_register(&upd_prog_old);
    state_init();
    upd_pull();
}

/* the daemon (`dv-software --daemon`, started by the kernel): update_init's
 * markers, the check-in, then automatic mode for good */
int upd_ring3_daemon(int argc, char **argv)
{
    (void)argc; (void)argv;
    sw_req(DVU_DAEMON, 0, 0, 0, 0);          /* this process is the daemon: the requests and events come here */
    upd_ring3_init();
    klog(KLOG_NOTICE, "update: ready build %s auto %s (updater %s, dv-software pid %d)", st.build,
         st.auto_on ? "on" : "off", UPD_VERSION, dv_getpid());
    if (st.number) { char x[24]; klog(KLOG_NOTICE, "update: installed is DeviOS Build %s", build_num(x, sizeof x, st.number, UPD_POINT(&st))); }
    sw_req(DVU_CHECKIN, UPD_VERSION, sizeof UPD_VERSION, 0, 0);
    pkg_now_clear();                          /* a run the last shutdown ended */
    bump();
    sw_hold_init();                           /* no countdown, no half run from before */
    if (r3_rerun.set) {                       /* the run the old updater handed over (sw_rerun) */
        r3_rerun.set = 0;
        going_on = 1;
        run(r3_rerun.op, -1, r3_rerun.to[0] ? r3_rerun.to : 0, r3_rerun.url[0] ? r3_rerun.url : 0, r3_rerun.automatic);
    }
    sw_rerun_over();
    vfs_unlink(P_RUN);
    auto_task(0);
    return 0;
}

void upd_ring3_set_rerun(int op, const char *to, const char *url, int automatic)
{
    r3_rerun.set = 1;
    r3_rerun.op = op;
    r3_rerun.automatic = automatic;
    strlcpy(r3_rerun.to, to ? to : "", sizeof r3_rerun.to);
    strlcpy(r3_rerun.url, url ? url : "", sizeof r3_rerun.url);
}

/* devios-update in the new dv-software: the rest of the run the old one began */
int upd_rerun_main(int op, const char *to, const char *url, int automatic, int out)
{
    going_on = 1;
    int rc = run(op, out, to, url, automatic);
    if (rc >= 0 && (st.restart == 1 || st.core_pending) && op != UPD_OP_CHECK)
        p_printf("Restart to finish: devios-update --restart, or Restart now in Software Update.\n");
    return rc < 0 ? 1 : 0;
}
#endif

#if !defined(UPD_MODULE) && !defined(UPD_RING3)
void update_init(void)
{
    proc_register(&upd_prog);                /* the app registers with the built-ins (apps.c) */
    pkg_init();                              /* the pkg command, hidden apps, "core: running" */
    if (NAMES_MOVED) proc_register(&upd_prog_old);
    state_init();                           /* returns 1 even on netboot media now */
    input_add_filter(idle_filter, 0);
    klog(KLOG_NOTICE, "update: ready build %s auto %s (updater %s)", st.build, st.auto_on ? "on" : "off", UPD_VERSION);
    if (st.number) { char x[24]; klog(KLOG_NOTICE, "update: installed is DeviOS Build %s", build_num(x, sizeof x, st.number, UPD_POINT(&st))); }
    if (!auto_spawned) { auto_spawned = 1; task_spawn("update-auto", auto_task, 0, 64 * 1024); }
}
#endif
#endif /* !UPD_TRUST_ONLY */
