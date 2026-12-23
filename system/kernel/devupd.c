/* side.  The updater itself is the ring-3 program dv-software (package
 * app-software; user/software/, the sources kernel/update.c, pkg.c, apk.c,
 * update_app.c built for ring 3).  The kernel keeps:
 *
 *  - /dev/dvupdate (protocol: devupd.h): the primitives that need kernel
 *    space (the boot area, the kernel slots, the core swap, live patches,
 *    modules, the session, the tray icon and the update notification), the
 *    one-update-at-a-time lock (power-off waits for it), the status every
 *    process and the tray share, and the requests for the daemon;
 *  - /dev/dvulog: each line written is a kernel log line as it is (dv-software
 *    tests read, unchanged from when the updater was the kernel's);
 *  - the daemon's start and watch: `/usr/bin/dv-software --daemon` once the
 *    desktop is up, started again when it ends; three ends in ten
 *    minutes and the previous version (/var/lib/dvpkg/previous/app-software)
 *    runs with --fallback, which puts app-software back.  A new core confirms
 *    itself only once the daemon checked in (bootslot.c), so a core whose
 *    updater cannot run goes back to the old core at the next start;
 *  - what the rest of the kernel called in update.c and pkg.c: power-off's lock
 *    (upd_enter/leave/get_status), the
 *    network coming back, the installer entering the drive, a new core's try
 *    failing or confirming itself, the session's "Use the previous version"
 *    (pkg_rollback), the live patches' state (pkg_state_core), wm_stats'
 *    pkg_gen.  The module loader's trust check is modtrust.c.
 *
 * Markers: "update: the updater starts (dv-software pid N)", "update: the
 * updater (pid N) checked in (r4u-2)", "update: the updater ended (status N)",
 * "update: no updater: /usr/bin/dv-software is missing", "update: the
 * updater ended 3 times in 10 minutes: the previous version runs",
 * "update: restarting into <id>". */
#include <stdint.h>
#include <stddef.h>
#include "devupd.h"
#include "update.h"
#include "update_int.h"
#include "update_progress.h"
#include "klib.h"
#include "debug.h"
#include "task.h"
#include "clock.h"
#include "vfs.h"
#include "proc.h"
#include "r3apps.h"
#include "input.h"
#include "net.h"
#include "mem.h"
#include "blk.h"
#include "disk_int.h"
#include "bootslot.h"
#include "handover.h"
#include "livepatch.h"
#include "module.h"
#include "session.h"
#include "devwm.h"         /* devwm_wl_clients */
#include "ui.h"
#include "xfs_int.h"

#define SELF      "/usr/bin/dv-software"
#define PREV_SELF "/var/lib/dvpkg/previous/app-software/files/usr/bin/dv-software"
#define BACK_MS   5000             /* an ended daemon starts again after */
#define CRASH_WIN 600000           /* three ends in ten minutes: the previous version */
#define EVQ       32

void upd_trust_reset_core(void);   /* modtrust.c */

/* ------------------------------------------------------------ shared state */
static kspinlock lk = KSPINLOCK_INIT;
struct duc {                       /* one open file */
    uint8_t *in;  size_t inn, incap;
    uint8_t *rep; size_t repn, repoff;
    int pid;
};
static struct duc *lock_owner;
static int lock_pid, power_holds;
static struct upd_status kst;
static int kst_set;
static uint32_t kst_gen;
static char evq[EVQ][128];
static int nev;
static struct duc *daemon_ctx;
static int daemon_up;
static uint64_t last_input_ms;
static char lp_base[24], lp_eff[24];
static char *lp_patches;

/* the daemon's process, the main loop's */
static int d_pid, d_fallback, d_started, d_missing_noted, d_restart_now;
static uint64_t d_next, d_ends[3];

/* ------------------------------------------------------------ the main loop's work */
enum { A_RESTART_APP = 1, A_CLOSE_APP, A_APPS_CHANGED, A_HIDDEN, A_NOTIFY, A_OFFER, A_BADGE, A_RESTART, A_POWER,
       A_LAUNCH };
struct act { int op; int32_t v; char *a, *b, *c; };
static struct act acts[32];
static int nacts;

static char *dupn(const char *s) { return s ? kstrdup(s) : 0; }

static void act_queue(int op, int32_t v, const char *a, const char *b, const char *c)
{
    kspin_lock(&lk);
    if (nacts < 32) {
        struct act *x = &acts[nacts++];
        x->op = op;
        x->v = v;
        x->a = dupn(a);
        x->b = dupn(b);
        x->c = dupn(c);
    }
    kspin_unlock(&lk);
}

static int badge_of(const struct upd_status *s)
{
    if (!s->installed) return 0;
    return s->restart || s->core_pending ? 2 : (s->state == UPD_AVAILABLE || s->state == UPD_FETCHING ||
                                                s->state == UPD_APPLYING) ? 1 : 0;
}

static void act_run(struct act *x)
{
    char why[160];
    switch (x->op) {
    case A_RESTART_APP: session_app_restart(x->a, x->b, x->c); break;
    case A_CLOSE_APP: session_app_close(x->a, why, sizeof why); break;
    case A_APPS_CHANGED: session_apps_changed(); break;
    case A_HIDDEN: ui_app_set_hidden(x->a, x->v); break;
    case A_NOTIFY: ui_notify(x->a ? x->a : "", x->b ? x->b : "", x->v); break;
    case A_OFFER: if (session_launch("update", "offer") < 0) ui_app_launch("update", 0); break;
    case A_BADGE: taskbar_set_update_badge(x->v); break;
    case A_LAUNCH: session_launch(x->a, x->b && x->b[0] ? x->b : 0); break;
    case A_POWER: vfs_sync(); net_flush(); power_request(x->v); break;
    case A_RESTART:
        /* the quick core swap (no BIOS; the session comes back); when it is
         * refused it restarts through power_request itself */
        if (coreswap_request(0, x->a) == 0) break;
        vfs_sync();
        net_flush();
        power_request(1);
        break;
    }
}

/* ------------------------------------------------------------ requests for the daemon */
void devupd_request(const char *line)
{
    kspin_lock(&lk);
    if (nev < EVQ) strlcpy(evq[nev++], line, sizeof evq[0]);
    kspin_unlock(&lk);
}

/* ------------------------------------------------------------ the ops */
static void reply(struct duc *c, int32_t rc, const void *p, size_t n)
{
    kmfree(c->rep);
    c->rep = kmalloc(sizeof(struct dvupd_rep) + n + 1);
    c->repoff = 0;
    if (!c->rep) { c->repn = 0; return; }
    struct dvupd_rep r = { rc, (uint32_t)n };
    memcpy(c->rep, &r, sizeof r);
    if (n) memcpy(c->rep + sizeof r, p, n);
    c->repn = sizeof r + n;
}

static void reply_why(struct duc *c, int32_t rc, const char *why)
{
    reply(c, rc, why, why ? strlen(why) + 1 : 0);
}

/* the i-th NUL-terminated string of p[0..n) ("" when there are fewer) */
static const char *str_at(const uint8_t *p, size_t n, int i)
{
    size_t o = 0;
    for (int k = 0; k < i && o < n; k++) {
        while (o < n && p[o]) o++;
        o++;
    }
    if (o >= n) return "";
    for (size_t e = o; e < n; e++) if (!p[e]) return (const char *)p + o;
    return "";                                    /* not terminated: nothing */
}

/* n uint64 lengths, an optional string, then the images: 0 and the pointers, or -EINVAL */
static int images(const uint8_t *p, size_t n, int k, int with_str, const char **str, const uint8_t **img, size_t *len)
{
    size_t o = (size_t)k * 8;
    if (n < o) return -EINVAL;
    for (int i = 0; i < k; i++) { uint64_t l; memcpy(&l, p + i * 8, 8); len[i] = (size_t)l; }
    if (with_str) {
        size_t e = o;
        while (e < n && p[e]) e++;
        if (e >= n) return -EINVAL;
        *str = (const char *)p + o;
        o = e + 1;
    }
    for (int i = 0; i < k; i++) {
        if (len[i] > n - o) return -EINVAL;
        img[i] = p + o;
        o += len[i];
    }
    return 0;
}

static void lines_to_log(const uint8_t *p, size_t n)
{
    char line[240];
    size_t l = 0;
    for (size_t i = 0; i <= n; i++) {
        if (i == n || p[i] == '\n' || l >= sizeof line - 1) {
            if (l) { line[l] = 0; klog(KLOG_NOTICE, "%s", line); }
            l = 0;
            if (i < n && p[i] != '\n') line[l++] = (char)p[i];
            continue;
        }
        if (p[i] != '\r' && p[i]) line[l++] = (char)p[i];
    }
}

static void do_op(struct duc *c, uint32_t op, const uint8_t *p, size_t n)
{
    char why[200];
    why[0] = 0;
    int rc = 0;
    switch (op) {
    case DVU_LOG: lines_to_log(p, n); break;
    case DVU_LOCK:
        kspin_lock(&lk);
        if (lock_owner == c) rc = 0;
        else if (lock_owner || power_holds) rc = -EBUSY;
        else { lock_owner = c; lock_pid = c->pid; }
        kspin_unlock(&lk);
        if (rc) ksnprintf(why, sizeof why, "%d", power_holds ? 0 : lock_pid);
        reply_why(c, rc, rc ? why : 0);
        return;
    case DVU_UNLOCK:
        kspin_lock(&lk);
        if (lock_owner == c) lock_owner = 0;
        kspin_unlock(&lk);
        upd_trust_reset_core();                   /* the run may have written a new installed manifest */
        break;
    case DVU_STATUS_SET:
        if (n != sizeof kst) { rc = -EINVAL; break; }
        kspin_lock(&lk);
        memcpy(&kst, p, sizeof kst);
        kst.gen = ++kst_gen;
        kst_set = 1;
        kspin_unlock(&lk);
        act_queue(A_BADGE, badge_of(&kst), 0, 0, 0);
        break;
    case DVU_STATUS_GET: {
        struct upd_status s;
        kspin_lock(&lk);
        s = kst;
        int set = kst_set;
        kspin_unlock(&lk);
        if (!set) { reply(c, 1, 0, 0); return; }
        reply(c, 0, &s, sizeof s);
        return;
    }
    case DVU_DAEMON:
        daemon_ctx = c;
        break;
    case DVU_CHECKIN:
        if (c == daemon_ctx) {
            if (!daemon_up) klog(KLOG_NOTICE, "update: the updater (dv-software pid %d) checked in (%.*s)", c->pid,
                                 (int)(n > 32 ? 32 : n), n ? (const char *)p : "");
            daemon_up = 1;
        } else rc = -EPERM;
        break;
    case DVU_EVENTS: {
        if (c != daemon_ctx) { rc = -EPERM; break; }
        char *b = kmalloc(EVQ * 130 + 1);
        size_t o = 0;
        if (!b) { rc = -ENOMEM; break; }
        kspin_lock(&lk);
        for (int i = 0; i < nev; i++) o += (size_t)ksnprintf(b + o, EVQ * 130 + 1 - o, "%s\n", evq[i]);
        nev = 0;
        kspin_unlock(&lk);
        reply(c, 0, b, o);
        kmfree(b);
        return;
    }
    case DVU_REQUEST: {
        char line[128];
        size_t l = n < sizeof line - 1 ? n : sizeof line - 1;
        memcpy(line, p, l);
        line[l] = 0;
        for (char *s = line; *s; s++) if (*s == '\n') *s = ' ';
        if (!daemon_ctx) { rc = -ESRCH; break; }
        devupd_request(line);
        break;
    }
    case DVU_PROGRESS: {
        if (n < 21) { rc = -EINVAL; break; }
        int32_t s;
        uint64_t d, t;
        memcpy(&s, p, 4);
        memcpy(&d, p + 4, 8);
        memcpy(&t, p + 12, 8);
        update_progress(s, d, t, str_at(p + 20, n - 20, 0));
        break;
    }
    case DVU_PROGRESS_VIEW: {
        struct upr_view v;
        update_progress_view(&v);
        reply(c, 0, &v, sizeof v);
        return;
    }
    case DVU_BADGE: {
        int32_t b = 0;
        if (n >= 4) memcpy(&b, p, 4);
        act_queue(A_BADGE, b, 0, 0, 0);
        break;
    }
    case DVU_NOTIFY: {
        int32_t ic = 0;
        if (n < 4) { rc = -EINVAL; break; }
        memcpy(&ic, p, 4);
        act_queue(A_NOTIFY, ic, str_at(p + 4, n - 4, 0), str_at(p + 4, n - 4, 1), 0);
        break;
    }
    case DVU_OFFER: act_queue(A_OFFER, 0, 0, 0, 0); break;
    case DVU_RESTART: {
        const char *b = str_at(p, n, 0);
        klog(KLOG_NOTICE, "update: restarting into %s", b[0] ? b : debug_build_id());
        act_queue(A_RESTART, 0, b, 0, 0);
        break;
    }
    case DVU_POWER: {
        int32_t v = 1;
        if (n >= 4) memcpy(&v, p, 4);
        act_queue(A_POWER, v ? 1 : 0, 0, 0, 0);
        break;
    }
    case DVU_INFO: {
        struct dvupd_info in;
        memset(&in, 0, sizeof in);
        in.version = DVUPD_VERSION;
        in.root_kind = vfs_root_kind();
        in.booted_from_disk = blk_booted_from_disk();
        in.blk_trouble = blk_trouble();
        in.build_number = debug_build_number();
        in.arena_free = mem_arena_free();
        uint64_t now = clock_ms();
        in.idle_ms = now > last_input_ms ? now - last_input_ms : 0;
        strlcpy(in.build_id, debug_build_id(), sizeof in.build_id);
        struct net_ifinfo ni;
        for (int i = 0; i < net_if_count(); i++)
            if (!net_if_info(i, &ni) && ni.configured) {
                in.net_up = 1;
                if (ni.gateway) { in.gateway = ni.gateway; break; }
            }
        reply(c, 0, &in, sizeof in);
        return;
    }
    case DVU_BUILD_RELOAD: rc = debug_build_reload(); upd_trust_reset_core(); break;
    case DVU_BOOT_ROOM: rc = (int)install_boot_room(); break;
    case DVU_BOOT_WRITE:
    case DVU_BOOT_COMPARE: {
        const uint8_t *im[3];
        size_t l[3];
        if ((rc = images(p, n, 3, 0, 0, im, l))) break;
        rc = op == DVU_BOOT_WRITE ? install_update_boot(im[0], l[0], im[1], l[1], im[2], l[2], why, sizeof why)
                                  : install_boot_compare(im[0], l[0], im[1], l[1], im[2], l[2], why, sizeof why);
        break;
    }
    case DVU_BOOT_CODE: {
        const uint8_t *im[2];
        size_t l[2];
        if ((rc = images(p, n, 2, 0, 0, im, l))) break;
        rc = install_update_bootcode(im[0], l[0], im[1], l[1], why, sizeof why);
        break;
    }
    case DVU_SLOT_USABLE: rc = bootslot_usable(why, sizeof why); break;
    case DVU_SLOT_WRITE: {
        const uint8_t *im[1];
        size_t l[1];
        const char *b = 0;
        if ((rc = images(p, n, 1, 1, &b, im, l))) break;
        rc = bootslot_write_core_id(im[0], l[0], b && b[0] ? b : 0, why, sizeof why);
        break;
    }
    case DVU_SLOT_ARMED: {
        const uint8_t *im[1];
        size_t l[1];
        if ((rc = images(p, n, 1, 0, 0, im, l))) break;
        rc = bootslot_check_armed(im[0], l[0], why, sizeof why);
        break;
    }
    case DVU_SLOT_DISARM: rc = bootslot_disarm(why, sizeof why); break;
    case DVU_CORESWAP: {
        const char *pa = str_at(p, n, 0), *to = str_at(p, n, 1);
        rc = coreswap_request(pa[0] ? pa : 0, to[0] ? to : 0);
        break;
    }
    case DVU_LP_APPLY: {
        int32_t t = 0;
        if (n < 5) { rc = -EINVAL; break; }
        memcpy(&t, p, 4);
        rc = livepatch_apply_path(str_at(p + 4, n - 4, 0), t, why, sizeof why);
        upd_trust_reset_core();
        break;
    }
    case DVU_LP_EFFECTIVE: {
        const char *e = livepatch_effective();
        reply_why(c, 0, e ? e : "");
        return;
    }
    case DVU_LP_SET_BASE: livepatch_set_base(str_at(p, n, 0)); break;
    case DVU_LP_STATE: {
        size_t lb = strlen(lp_base), le = strlen(lp_eff), lp = lp_patches ? strlen(lp_patches) : 2;
        char *b = kmalloc(lb + le + lp + 3);
        if (!b) { rc = -ENOMEM; break; }
        memcpy(b, lp_base, lb + 1);
        memcpy(b + lb + 1, lp_eff, le + 1);
        memcpy(b + lb + le + 2, lp_patches ? lp_patches : "[]", lp + 1);
        reply(c, 0, b, lb + le + lp + 3);
        kmfree(b);
        return;
    }
    case DVU_MOD_UPDATE: upd_trust_reset_core(); rc = mod_update_hook(str_at(p, n, 0)); break;
    case DVU_MOD_UNLOAD: rc = mod_unload(str_at(p, n, 0), why, sizeof why); break;
    case DVU_APP_RESTART: {
        /* a pkg-compositor update restarts dv-compositor only while no
         * Wayland program runs (a restart drops Firefox's and Telegram's
         * connections); otherwise -EBUSY: the updater offers a restart instead */
        const char *id = str_at(p, n, 0);
        int nwl = id && !strcmp(id, "dvcomp") ? devwm_wl_clients() : 0;
        if (nwl > 0) {
            klog(KLOG_NOTICE, "update: dv-compositor %s -> %s waits for the restart (%d Wayland program%s open)",
                 str_at(p, n, 1) ? str_at(p, n, 1) : "", str_at(p, n, 2) ? str_at(p, n, 2) : "", nwl, nwl == 1 ? "" : "s");
            rc = -EBUSY;
            break;
        }
        act_queue(A_RESTART_APP, 0, id, str_at(p, n, 1), str_at(p, n, 2));
        break;
    }
    case DVU_APP_CLOSE: act_queue(A_CLOSE_APP, 0, str_at(p, n, 0), 0, 0); break;
    case DVU_APPS_CHANGED: act_queue(A_APPS_CHANGED, 0, 0, 0, 0); break;
    case DVU_APP_HIDDEN: {
        int32_t h = 0;
        if (n < 5) { rc = -EINVAL; break; }
        memcpy(&h, p, 4);
        act_queue(A_HIDDEN, h ? 1 : 0, str_at(p + 4, n - 4, 0), 0, 0);
        break;
    }
    case DVU_XFS_CHECK: {
        uint32_t ck = 0;
        char b[4 + 200];
        rc = xfs_check_disk(&ck, b + 4, 200);
        memcpy(b, &ck, 4);
        reply(c, rc, b, 4 + strlen(b + 4) + 1);
        return;
    }
    case DVU_FWCFG: {
        char *b = kmalloc(65536);
        if (!b) { rc = -ENOMEM; break; }
        long r = kfwcfg_read(str_at(p, n, 0), b, 65536);
        reply(c, (int32_t)r, b, r > 0 ? (size_t)r : 0);
        kmfree(b);
        return;
    }
    case DVU_SYNC: rc = vfs_sync(); break;
    case DVU_LAUNCH: act_queue(A_LAUNCH, 0, str_at(p, n, 0), str_at(p, n, 1), 0); break;
    case DVU_SYMLINK: rc = vfs_symlink(str_at(p, n, 0), str_at(p, n, 1)); break;
    default: rc = -ENOSYS;
    }
    reply_why(c, rc, why[0] ? why : 0);
}

/* ------------------------------------------------------------ /dev/dvupdate */
static void *du_open(void *ctx, int flags, int *err)
{
    (void)ctx; (void)flags;
    struct duc *c = kzalloc(sizeof *c);
    if (!c) { *err = -ENOMEM; return 0; }
    c->pid = proc_self();
    return c;
}

static ssize_t du_write(void *ctx, const void *buf, size_t n, uint64_t off, int flags)
{
    struct duc *c = ctx;
    (void)off; (void)flags;
    if (c->inn + n > c->incap) {
        size_t cap = c->incap ? c->incap : 4096;
        while (cap < c->inn + n) cap *= 2;
        if (cap > DVUPD_MAX + 64) { c->inn = 0; reply(c, -E2BIG, 0, 0); return -E2BIG; }
        uint8_t *g = krealloc(c->in, cap);
        if (!g) return -ENOMEM;
        c->in = g;
        c->incap = cap;
    }
    memcpy(c->in + c->inn, buf, n);
    c->inn += n;
    while (c->inn >= sizeof(struct dvupd_hdr)) {
        struct dvupd_hdr h;
        memcpy(&h, c->in, sizeof h);
        if (h.len > DVUPD_MAX) { c->inn = 0; reply(c, -E2BIG, 0, 0); break; }
        if (c->inn < sizeof h + h.len) break;
        do_op(c, h.op, c->in + sizeof h, h.len);
        size_t used = sizeof h + h.len;
        memmove(c->in, c->in + used, c->inn - used);
        c->inn -= used;
    }
    if (c->incap > (1u << 20) && c->inn < 4096) {     /* a core went through: give the memory back */
        uint8_t *g = krealloc(c->in, 4096);
        if (g) { c->in = g; c->incap = 4096; }
    }
    return (ssize_t)n;
}

static ssize_t du_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    struct duc *c = ctx;
    (void)off; (void)flags;
    if (!c->rep || c->repoff >= c->repn) return 0;
    size_t k = c->repn - c->repoff < n ? c->repn - c->repoff : n;
    memcpy(buf, c->rep + c->repoff, k);
    c->repoff += k;
    if (c->repoff >= c->repn) { kmfree(c->rep); c->rep = 0; c->repn = c->repoff = 0; }
    return (ssize_t)k;
}

static int du_poll(void *ctx)
{
    struct duc *c = ctx;
    return VFS_POLLOUT | (c->rep ? VFS_POLLIN : 0);
}

static void du_close(void *ctx)
{
    struct duc *c = ctx;
    kspin_lock(&lk);
    if (lock_owner == c) lock_owner = 0;
    kspin_unlock(&lk);
    if (daemon_ctx == c) daemon_ctx = 0;
    kmfree(c->in);
    kmfree(c->rep);
    kmfree(c);
}

static const struct vfs_node_ops du_ops = { .read = du_read, .write = du_write, .poll = du_poll, .close = du_close,
                                            .open_priv = du_open };

/* ------------------------------------------------------------ /dev/dvulog */
static struct { int pid; char line[240]; int n; } ul[8];

static void ul_flush(int k)
{
    if (!ul[k].n) return;
    ul[k].line[ul[k].n] = 0;
    klog(KLOG_NOTICE, "%s", ul[k].line);
    ul[k].n = 0;
}

static ssize_t ul_write(void *ctx, const void *buf, size_t n, uint64_t off, int flags)
{
    (void)ctx; (void)off; (void)flags;
    int pid = proc_self(), k = -1;
    kspin_lock(&lk);
    for (int i = 0; i < 8; i++) if (ul[i].pid == pid) k = i;
    if (k < 0) {
        for (int i = 0; i < 8; i++) if (!ul[i].pid || !proc_alive(ul[i].pid)) { k = i; break; }
        if (k < 0) k = 0;
        ul_flush(k);
        ul[k].pid = pid;
        ul[k].n = 0;
    }
    const char *s = buf;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '\n' || ul[k].n >= (int)sizeof ul[k].line - 1) { ul_flush(k); if (s[i] == '\n') continue; }
        if (s[i] != '\r') ul[k].line[ul[k].n++] = s[i];
    }
    kspin_unlock(&lk);
    return (ssize_t)n;
}

static const struct vfs_node_ops ul_ops = { .write = ul_write };

/* ------------------------------------------------------------ /proc/cmdline */
/* the command line as the kernel has it (boot, fw_cfg, /etc/devios/cmdline):
 * ring-3 programs read it here (libdvsys's kcmdline: update.url, update.auto,
 * shell=, ...), as on Linux */
static ssize_t pc_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)ctx; (void)flags;
    const char *c = kcmdline();
    size_t l = strlen(c) + 1;                     /* with the "\n" */
    if (off >= l) return 0;
    size_t k = l - off < n ? l - (size_t)off : n;
    for (size_t i = 0; i < k; i++) ((char *)buf)[i] = off + i < l - 1 ? c[off + i] : '\n';
    return (ssize_t)k;
}

static const struct vfs_node_ops pc_ops = { .read = pc_read };

/* ------------------------------------------------------------ the daemon */
static int file_ok(const char *p)
{
    struct vfs_stat sb;
    return !vfs_stat(p, &sb) && S_ISREG(sb.mode) && sb.size > 0;
}

static void d_start(void)
{
    const char *exe = SELF;
    int fb = 0;
    uint64_t now = clock_ms();
    if (d_ends[2] && now - d_ends[2] < CRASH_WIN && file_ok(PREV_SELF)) {    /* three ends in ten minutes */
        exe = PREV_SELF;
        fb = 1;
        if (!d_fallback) klog(KLOG_WARN, "update: the updater ended 3 times in 10 minutes: the previous version runs");
    }
    if (!file_ok(exe)) {
        if (!d_missing_noted++) klog(KLOG_WARN, "update: no updater: %s is missing (package app-software)", exe);
        d_next = now + 60000;
        return;
    }
    char *argv[] = { "dv-software", "--daemon", fb ? "--fallback" : 0, 0 };
    char *envp[] = { "PATH=/usr/bin:/bin:/usr/sbin:/sbin", "HOME=/root", "USER=root", "DV_APP_ID=update-daemon", 0 };
    static const char *const io[3] = { "/dev/null", "/dev/applog", "/dev/applog" };
    struct proc_spawn_opts o = { -1, -1, -1, "/", -1, PROC_SPAWN_NO_TTY };
    int pid = proc_spawn_io(exe, argv, envp, &o, io);
    if (pid < 0) {
        klog(KLOG_WARN, "update: the updater did not start: %s", kstrerror(pid));
        d_next = now + 30000;
        return;
    }
    d_pid = pid;
    d_fallback = fb;
    d_missing_noted = 0;
    klog(KLOG_NOTICE, "update: the updater starts (dv-software pid %d%s)", pid, fb ? ", the previous version" : "");
}

static int d_poll(void *arg)
{
    (void)arg;
    /* the desktop's share of the requests */
    for (;;) {
        struct act x;
        kspin_lock(&lk);
        if (!nacts) { kspin_unlock(&lk); break; }
        x = acts[0];
        for (int i = 1; i < nacts; i++) acts[i - 1] = acts[i];
        nacts--;
        kspin_unlock(&lk);
        act_run(&x);
        kmfree(x.a); kmfree(x.b); kmfree(x.c);
    }
    uint64_t now = clock_ms();
    static uint64_t last;
    if (now - last < 500) return 0;
    last = now;
    if (d_pid > 0) {
        int st = 0;
        if (d_restart_now) {
            d_restart_now = 0;
            proc_kill(d_pid, SIGTERM);
        }
        int r = proc_exit_status(d_pid, &st);
        if (r == 0) return 0;
        if (r == 1) proc_reap(d_pid);
        klog(KLOG_WARN, "update: the updater (pid %d) ended (status %d)", d_pid, st);
        d_pid = 0;
        daemon_up = 0;
        if (st) { d_ends[2] = d_ends[1]; d_ends[1] = d_ends[0]; d_ends[0] = now; }
        d_next = now + BACK_MS;
        return 0;
    }
    if (now < d_next) return 0;
    if (!d_started) {
        /* once the desktop is up: the command line is whole then (/etc/devios/cmdline
         * comes in at "wm: desktop up"), and the root is the drive's */
        static uint32_t cur;
        static int up;
        struct klog_rec r;
        char t[40];
        while (!up && dmesg_read(&cur, &r, t, sizeof t))
            if (!strncmp(t, "wm: desktop up", 14)) up = 1;
        if (!up) return 0;
    }
    d_started = 1;
    d_start();
    return 0;
}

static int idle_filter(const struct input_event *ev, void *arg)
{
    (void)ev; (void)arg;
    last_input_ms = clock_ms();
    return 0;
}

/* selftest=apk: Alpine's catalog is dv-software's: it runs the script
 * (fw_cfg opt/devios/apk-test) and logs "apk-test: ..." as before */
static int st_apk(void)
{
    char *argv[] = { "dv-software", "--selftest", "apk", 0 };
    char *envp[] = { "PATH=/usr/bin:/bin:/usr/sbin:/sbin", "HOME=/root", "USER=root", 0 };
    static const char *const io[3] = { "/dev/null", "/dev/applog", "/dev/applog" };
    struct proc_spawn_opts o = { -1, -1, -1, "/", -1, PROC_SPAWN_NO_TTY };
    int pid = proc_spawn_io(SELF, argv, envp, &o, io);
    if (pid < 0) { klog(KLOG_INFO, "apk-test: dv-software did not start: %s", kstrerror(pid)); return pid; }
    int st = 0, r;
    for (int i = 0; (r = proc_exit_status(pid, &st)) == 0 && i < 20 * 60 * 10; i++) task_sleep_ms(100);
    if (r == 0) { proc_kill(pid, SIGKILL); return -ETIMEDOUT; }
    if (r == 1) proc_reap(pid);
    return st ? -EIO : 0;
}

int devupd_daemon_up(void) { return daemon_up; }

void devupd_init(void)
{
    vfs_synth_node(DVUPD_PATH, S_IFCHR | 0666, (10u << 8) | 210, &du_ops, 0);
    vfs_synth_node("/dev/dvulog", S_IFCHR | 0666, (10u << 8) | 211, &ul_ops, 0);
    vfs_synth_node("/proc/cmdline", S_IFREG | 0444, 0, &pc_ops, 0);
    input_add_filter(idle_filter, 0);
    last_input_ms = clock_ms();
    kloop_add("devupd", d_poll, 0);
    debug_selftest_register("apk", st_apk);
}

/* ------------------------------------------------------------ the rest of the kernel */
/* the network came back after a link drop (net_if.c): the daemon checks at once */
void update_net_back(void) { devupd_request("kick"); }

/* the installer entered the drive it installed with no restart (install.c):
 * the daemon starts again on the new root */
void update_root_switched(void)
{
    klog(KLOG_NOTICE, "update: the root is the installed drive now: the updater starts again");
    if (d_pid > 0) d_restart_now = 1;
    else d_next = 0;
}

/* bootslot.c: a new core's try failed (the old core runs) / confirmed itself */
void upd_core_try_failed(const char *build)
{
    char l[96];
    ksnprintf(l, sizeof l, "try-failed %s", build);
    devupd_request(l);
}
void upd_core_confirmed(const char *build)
{
    char l[96];
    ksnprintf(l, sizeof l, "confirmed %s", build);
    devupd_request(l);
}

/* power.c: an update that is applying finishes before the power goes off */
int upd_enter(void)
{
    int rc = 0;
    kspin_lock(&lk);
    if (lock_owner || power_holds) rc = -EBUSY;
    else power_holds = 1;
    kspin_unlock(&lk);
    return rc;
}
void upd_leave(void)
{
    kspin_lock(&lk);
    power_holds = 0;
    kspin_unlock(&lk);
}
void upd_get_status(struct upd_status *out)
{
    kspin_lock(&lk);
    *out = kst;
    kspin_unlock(&lk);
}

/* the update notification's Restart now and Later (update_progress.c) */
void upd_restart(void)
{
    static int restarting;
    if (restarting) return;
    restarting = 1;
    char b[32];
    kspin_lock(&lk);
    strlcpy(b, kst.restart_build[0] ? kst.restart_build : kst.build, sizeof b);
    kspin_unlock(&lk);
    klog(KLOG_NOTICE, "update: restarting into %s", b[0] ? b : debug_build_id());
    act_queue(A_RESTART, 0, b, 0, 0);
}
void upd_restart_later(void) { devupd_request("later"); }

/* wm_stats.c: the package database changed (an update applied) */
uint32_t pkg_gen(void) { return kst_gen; }

/* session.c: the crash loop's "Use the previous version": the daemon puts the
 * package back (pkg rollback) and restarts the app; the session goes on now */
int pkg_rollback(const char *name, char *from_ver, char *to_ver, size_t cap)
{
    char l[96];
    if (!daemon_ctx) return -ESRCH;
    ksnprintf(l, sizeof l, "pkg-rollback %s", name);
    devupd_request(l);
    if (cap) { strlcpy(from_ver, "-", cap); strlcpy(to_ver, "-", cap); }
    return 0;
}

/* livepatch.c: the live patches changed: the daemon writes them to the
 * package state (state.json) */
int pkg_state_core(const char *base, const char *effective, const char *patches_json)
{
    strlcpy(lp_base, base ? base : "", sizeof lp_base);
    strlcpy(lp_eff, effective ? effective : "", sizeof lp_eff);
    kmfree(lp_patches);
    lp_patches = patches_json ? kstrdup(patches_json) : 0;
    devupd_request("core-state");
    return 0;
}
