/* devupd.c -- the updater's kernel
 * side, part of the add-on update.ko (update_mod.c includes this
 * file; updmod.h).  The updater itself is the ring-3 program dv-software (package
 * app-software; user/software/, the sources kernel/update.c, pkg.c, apk.c,
 * update_app.c built for ring 3).  Here are:
 *
 *  - /dev/dvupdate (protocol: devupd.h): the primitives that need kernel
 *    space (the boot area, the kernel slots, the core swap, live patches,
 *    modules, the session, the tray icon and the update notification), the
 *    one-update-at-a-time lock (power-off waits for it), the status every
 *    process and the tray share, and the requests for the daemon.  The work
 *    of a request is guarded (mod_call): a fault ends it, and the add-on
 *    starts again a second later with its data; the machine goes on;
 *  - /dev/dvulog: each line written is a kernel log line as it is (dv-software
 *    puts its fd 2 there: its klog lines are the markers the release tool and the
 *    tests read, unchanged from when the updater was the kernel's);
 *  - the daemon's start and watch: `/usr/bin/dv-software --daemon` once the
 *    desktop is up, started again when it ends; three ends in ten
 *    minutes and the previous version (/var/lib/dvpkg/previous/app-software)
 *    runs with --fallback, which puts app-software back.  A new core confirms
 *    itself only once the daemon checked in (bootslot.c), so a core whose
 *    updater cannot run goes back to the old core at the next start;
 *  - what the rest of the kernel asks for through updhook.c: power-off's lock,
 *    the network coming back, the session's "Use the previous version", the
 *    live patches' state.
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
#include "module.h"
#include "tls.h"           /* sha256 */
#include "../apps/keeper/own.h"

#define SELF      "/usr/bin/dv-software"
#define PREV_SELF "/var/lib/dvpkg/previous/app-software/files/usr/bin/dv-software"
#define BACK_MS   5000             /* an ended daemon starts again after */
#define CRASH_WIN 600000           /* three ends in ten minutes: the previous version */
#define EVQ       32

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
static int d_started, d_pid, d_fallback, d_missing_noted, d_restart_now;
static uint64_t d_next, d_last, d_ends[3];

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
    return s->restart == 1 || s->core_pending ? 2 :       /* 2: only the desktop program waits, for no restart */
            (s->state == UPD_AVAILABLE || s->state == UPD_FETCHING ||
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
    case A_POWER: vfs_sync(); power_request(x->v); break;
    case A_RESTART:
        /* the quick core swap (no BIOS; the session comes back); when it is
         * refused it restarts through power_request itself.  with a virtual
         * machine running it is a real restart, which shuts that down first (power.c) */
        {
            int (*vms)(void) = (int (*)(void))(uintptr_t)mod_symbol("power_machines");
            if (!(vms && vms()) && coreswap_request(0, x->a) == 0) break;
        }
        vfs_sync();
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

/* ------------------------------------------------------------ the second list (apps/keeper/own.h) */
/* the program that asks, not one behind the fence: 1 and its file.  linux.ko knows it; one without that says nothing */
static int asker(char *exe, size_t cap)
{
    int (*who)(char *, size_t) = (int (*)(char *, size_t))(uintptr_t)mod_symbol("ux_own_who");
    exe[0] = 0;
    return who ? who(exe, cap) : -ENOSYS;
}

/* 0: the keeper asks, and its file is the one of the signed manifest */
static int keeper_asks(char *why, size_t cap)
{
    int (*tr)(const char *, const void *, size_t, char *, size_t) =
        (int (*)(const char *, const void *, size_t, char *, size_t))(uintptr_t)mod_symbol("upd_module_trusted");
    char exe[128], w[160] = "";
    void *d = 0;
    size_t n = 0;
    if (!tr) { ksnprintf(why, cap, "this core has no second list yet: restart the computer once"); return -ENOSYS; }
    if (asker(exe, sizeof exe) != 1 || strcmp(exe, OWN_KEEPER)) { ksnprintf(why, cap, "only DeviBuilder's keeper may ask for that"); return -EPERM; }
    tr("/", "", 0, w, sizeof w);                 /* which list it goes by: the installer's has no signature */
    if (!strstr(w, "signed manifest")) { ksnprintf(why, cap, "there is no signed list of the installed build"); return -EPERM; }
    int rc = vfs_read_all(exe, &d, &n, 32u << 20);
    if (!rc && tr(exe, d, n, w, sizeof w) != 1) { ksnprintf(why, cap, "DeviBuilder's keeper is not the one DeviOS came with"); rc = -EPERM; }
    kmfree(d);
    return rc;
}

static int own_path_ok(const char *p)
{
    int k = 0;
    if (strnlen(p, 144) >= 144) return 0;
    if (!strncmp(p, "/lib/modules/", 13)) {
        for (p += 13; k < 16 && ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f')); k++) p++;
        size_t l = strlen(p);
        return k == 16 && *p == '/' && !strchr(p + 1, '/') && l > 4 && !strcmp(p + l - 3, ".ko");
    }
    if (strncmp(p, OWN_SETS "/", sizeof OWN_SETS)) return 0;
    for (p += sizeof OWN_SETS; *p >= '0' && *p <= '9'; k++) p++;
    return k && !strcmp(p, "/to.dvlp");
}

/* the file, whole and right, with room for one more; one that is damaged counts as none */
static struct own_allow_file *own_load(void)
{
    struct own_allow_file *f = kzalloc(sizeof *f + (OWN_ALLOW_MAX + 1) * sizeof f->e[0]);
    void *d = 0;
    size_t n = 0;
    uint8_t h[32];
    if (!f) return 0;
    if (!vfs_read_all(OWN_ALLOWED, &d, &n, sizeof *f + OWN_ALLOW_MAX * sizeof f->e[0]) && n >= sizeof *f) {
        const struct own_allow_file *o = d;
        sha256((const uint8_t *)d + sizeof *f, n - sizeof *f, h);
        if (o->magic == OWN_ALLOW_MAGIC && o->n <= OWN_ALLOW_MAX && n == sizeof *f + o->n * sizeof f->e[0] && !memcmp(h, o->sum, 32)) memcpy(f, d, n);
        else klog(KLOG_WARN, "update: the list of the owner's own files is damaged: it starts empty");
    }
    kmfree(d);
    f->magic = OWN_ALLOW_MAGIC;
    return f;
}

static int own_save(struct own_allow_file *f)
{
    size_t n = f->n * sizeof f->e[0];
    sha256(f->e, n, f->sum);
    int rc = vfs_mkdir_p(OWN_DIR, 0700);
    if (!rc) rc = vfs_write_all(OWN_ALLOWED ".new", f, sizeof *f + n);
    if (!rc) rc = vfs_sync();
    if (!rc) rc = vfs_rename(OWN_ALLOWED ".new", OWN_ALLOWED);
    if (!rc) rc = vfs_sync();
    return rc;
}

/* e: an entry comes (it replaces the one of the same set and path); 0: those of set (0: any) with path ("": any) go */
static int own_change_list(const struct own_allow *e, uint32_t set, const char *path)
{
    int rc = lock();
    if (rc) return rc;
    struct own_allow_file *f = own_load();
    uint32_t k = 0, was = f ? f->n : 0;
    if (e) { set = e->set; path = e->path; }
    for (uint32_t i = 0; i < was; i++) {
        if ((!set || f->e[i].set == set) && (!path[0] || !strncmp(f->e[i].path, path, sizeof f->e[0].path))) continue;
        if (k != i) f->e[k] = f->e[i];
        k++;
    }
    if (!f) rc = -ENOMEM;
    else if (e && k >= OWN_ALLOW_MAX) rc = -ENOSPC;
    else if (e || k != was) {
        if (e) f->e[k++] = *e;
        f->n = k;
        rc = own_save(f);
    }
    kmfree(f);
    unlock();
    return rc;
}

static int own_allow(const uint8_t *p, size_t n, char *why, size_t cap)
{
    struct own_allow e;
    int rc = keeper_asks(why, cap);
    if (rc) return rc;
    if (n != sizeof e) return -EINVAL;
    memcpy(&e, p, sizeof e);
    if (e.size != sizeof e || !e.set || e.start > OWN_START_NOW || !own_path_ok(e.path)) { ksnprintf(why, cap, "not a file for the second list"); return -EINVAL; }
    if (e.start == OWN_START_NOW) e.start = (uint32_t)clock_time();
    rc = own_change_list(&e, 0, 0);
    klog(rc ? KLOG_WARN : KLOG_NOTICE, "update: the owner's own %s (set %u%s) %s%s", e.path, e.set, e.start ? ", on trial" : "",
         rc ? "is not on the list: " : "is on the second list", rc ? kstrerror(rc) : "");
    return rc;
}

/* a caller's word that a live patch was checked counts from the updater and Recovery only; every other patch has to be on the second list */
static int lp_how(int how)
{
    static const char *const may[] = { SELF, PREV_SELF, "/usr/bin/dv-recovery" };
    char exe[128];
    int r = asker(exe, sizeof exe);
    if (r == -ENOSYS) return how;                /* a linux.ko from before that */
    for (size_t i = 0; r == 1 && i < KARRAY_SIZE(may); i++) if (!strcmp(exe, may[i])) return how;
    return how & ~LP_TRUSTED;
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
        rc = livepatch_apply_path(str_at(p + 4, n - 4, 0), lp_how(t), why, sizeof why);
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
            /* this line once a second): said once, then when the number
             * of open programs or the versions change, else every 10 minutes */
            static char said_ver[64];
            static int said_n;
            static uint64_t said_ms;
            char ver[64];
            uint64_t now = clock_ms();
            const char *from = str_at(p, n, 1) ? str_at(p, n, 1) : "", *to = str_at(p, n, 2) ? str_at(p, n, 2) : "";
            ksnprintf(ver, sizeof ver, "%s>%s", from, to);
            if (nwl != said_n || strcmp(ver, said_ver) || !said_ms || now - said_ms >= 600000) {
                klog(KLOG_NOTICE, "update: dv-compositor %s -> %s waits for the restart (%d Wayland program%s open)",
                     from, to, nwl, nwl == 1 ? "" : "s");
                said_n = nwl;
                strlcpy(said_ver, ver, sizeof said_ver);
                said_ms = now ? now : 1;
            }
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
    case DVU_OWN_ALLOW: rc = own_allow(p, n, why, sizeof why); break;
    case DVU_OWN_DROP: {
        int32_t set = 0;
        if (n < 5) { rc = -EINVAL; break; }
        memcpy(&set, p, 4);
        char exe[8];
        rc = asker(exe, sizeof exe) == 0 ? -EPERM : own_change_list(0, (uint32_t)set, str_at(p + 4, n - 4, 0));
        break;
    }
    case DVU_OWN_LIST: {
        struct own_allow_file *f = own_load();
        if (!f) { rc = -ENOMEM; break; }
        reply(c, (int32_t)f->n, f->e, f->n * sizeof f->e[0]);
        kmfree(f);
        return;
    }
    case DVU_OWN_CONFIRM:
        if ((rc = keeper_asks(why, sizeof why))) break;
        own_click = 1;
        rc = confirm(why, sizeof why);
        own_click = 0;
        confirmed_tell();
        break;
    case DVU_SYNC: rc = vfs_sync(); break;
    case DVU_LAUNCH: act_queue(A_LAUNCH, 0, str_at(p, n, 0), str_at(p, n, 1), 0); break;
    case DVU_SYMLINK: rc = strstr(str_at(p, n, 1), "devios/own/") ? -EPERM : vfs_symlink(str_at(p, n, 0), str_at(p, n, 1)); break;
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

/* the complete requests in c->in */
static long du_work(struct duc *c)
{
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
    return 0;
}

static ssize_t du_write(void *ctx, const void *buf, size_t n, uint64_t off, int flags)
{
    struct duc *c = ctx;
    struct module *m = mod_find("update");       /* not upd_self: it is gone for the second after a crash */
    (void)off; (void)flags;
    if (!m) return -ENODEV;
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
    long rc = mod_call(m, (const void *)(uintptr_t)du_work, (long)(uintptr_t)c, 0, 0, 0);
    if (rc) {                                    /* it crashed on this request: not again */
        if (rc == -EFAULT) lk = (kspinlock)KSPINLOCK_INIT;      /* nobody else had it: such a stretch never waits */
        c->inn = 0;
        return (int)rc;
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
    d_pid = upd_started = pid;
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
    if (now - d_last < 500) return 0;
    d_last = now;
    confirm_tick(now);                           /* bootslot.c */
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
    /* once the desktop is up: the command line is whole then (/etc/devios/cmdline
     * comes in at "wm: desktop up"), and the root is the drive's */
    if (now < d_next || !desktop_seen()) return 0;
    if (!d_started) { d_started = 1; cs_desktop_up(); }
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

/* update_mod.c, at every start of the add-on; how: mod_live_reason (0: fresh data, 2: after a crash) */
static int devupd_start(struct module *self, int how)
{
    if (!how) {
        if (upd_started > 1) {                   /* another version was here in this start, and its data has another shape: */
            d_pid = upd_started;                 /* the daemon talks to that one: a new daemon comes for this one */
            d_restart_now = 1;
        }
        last_input_ms = clock_ms();
        vfs_synth_remove(DVUPD_PATH);            /* an earlier version's, with its own data */
        vfs_synth_remove("/dev/dvulog");
    }
    /* the add-on's own: a crash in a call is its crash, not linux.ko's; open files stay across a reload (vfs.c) */
    vfs_synth_node_mod(DVUPD_PATH, S_IFCHR | 0666, (10u << 8) | 210, &du_ops, 0, self);
    vfs_synth_node_mod("/dev/dvulog", S_IFCHR | 0666, (10u << 8) | 211, &ul_ops, 0, self);
    if (how == 2) lk = (kspinlock)KSPINLOCK_INIT;
    input_add_filter_mod(idle_filter, 0, self);
    debug_selftest_register_mod("apk", st_apk, self);
    return mod_poller_add(self, d_poll, 0);
}

/* ------------------------------------------------------------ for the rest of the kernel (updhook.c, install.ko) */
/* the installer entered the drive it installed with no restart (install_mod.c):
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
static int op_enter(void)
{
    int rc = 0;
    kspin_lock(&lk);
    if (lock_owner || power_holds) rc = -EBUSY;
    else power_holds = 1;
    kspin_unlock(&lk);
    return rc;
}
static void op_leave(void)
{
    kspin_lock(&lk);
    power_holds = 0;
    kspin_unlock(&lk);
}
static void op_status(struct upd_status *out)
{
    kspin_lock(&lk);
    *out = kst;
    kspin_unlock(&lk);
}

/* sessrelay.c: the crash loop's "Use the previous version": the daemon puts the
 * package back (pkg rollback) and restarts the app; the session goes on now */
static int op_rollback(const char *name, char *from_ver, char *to_ver, size_t cap)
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
static int op_patches(const char *base, const char *effective, const char *patches_json)
{
    strlcpy(lp_base, base ? base : "", sizeof lp_base);
    strlcpy(lp_eff, effective ? effective : "", sizeof lp_eff);
    kmfree(lp_patches);
    lp_patches = patches_json ? kstrdup(patches_json) : 0;
    devupd_request("core-state");
    return 0;
}
