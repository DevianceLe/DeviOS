/* sessrelay.c -- the kernel's half of the session manager.
 *
 * The session manager is the ring-3 program dv-session (user/session/,
 * package pkg-session); sessctl.h has the link and what each side does.
 * This file keeps session.h's calls for the kernel's callers (kdisp,
 * devshell, devsnd, devwm, session_dev, devupd, power, coreswap, ui_app)
 * and carries them to dv-session, plus the mechanism dv-session cannot have
 * in ring 3: spawning app processes from the main loop, watching them end,
 * the clients of the transports, claiming a ghost for a new toplevel, the
 * fd store, and the compositor's windows.
 *
 * Without dv-session (missing, crashed, not yet up) apps still start: the
 * kernel launches a manifest's Exec= itself (single-instance rule only),
 * a dead app's windows close, and session_record has nothing to give.
 * dv-session itself is kept running by svc.c.
 *
 * Contexts: the transports call sess_* from their system calls (any CPU);
 * dv-session's requests that touch processes, clients or the compositor's
 * windows are queued and run by this file's kloop poller on CPU 0, as the
 * in-kernel session manager ran.  One spinlock guards the tables. */
#include "ui_priv.h"
#include "session.h"
#include "sessctl.h"
#include "desk_int.h"
#include "devshell.h"
#include "devwm.h"
#include "proc.h"
#include "r3apps.h"
#include "uproc.h"
#include "sound.h"
#include "svc.h"
#include "../spawnwarm.h"          /* a program's file read by a task before the main loop starts it */

void taskbar_widget_add(const char *app, const char *icon, const char *label);   /* devshell.c */
void taskbar_widget_remove(const char *app);
void session_dev_init(void);                                                    /* session_dev.c */

#define KP_MAX    48
#define SR_CL_MAX    32
#define TL_MAX    64
#define CLAIM_MAX 32
#define FDS_MAX   32
#define WD_MAX    8
#define LATER_MAX 8
#define SR_EVQ       (192 * 1024)
#define RQ        (128 * 1024)

/* the app processes the kernel watches */
struct kp { int used, pid, flags, ending, killed, planned; char id[48]; uint64_t end_t; };
/* a transport's client */
struct sess_client { int used, pid; uint32_t gen; char app[48]; const struct sess_client_ops *ops; void *ctx; };
/* a toplevel the kernel knows (for the claim, dv-session's replay, closing a dead app's windows) */
struct tl { int used, pid, claim_pending; struct sess_client *c; uint32_t top, handle; char key[64]; };
struct claim { int used; uint32_t handle; char key[64]; char app[48]; };
struct fdslot { int used; char app[48]; char name[32]; void *ref; };

static struct kp kps[KP_MAX];
static struct sess_client clients[SR_CL_MAX];
static struct tl tls[TL_MAX];
static struct claim claims[CLAIM_MAX];
static struct fdslot fds[FDS_MAX];
static kspinlock lk;
static uint32_t cl_gen = 1;
static int fb_key = 1;                 /* keys the kernel gives without dv-session */

/* the daemon's channel */
struct dcl { int pid, hello; uint8_t *ev; uint32_t evn, dropped; struct waitq q; };
static struct dcl *dm;
static uint8_t *rq;                    /* its requests, for the poller */
static uint32_t rqn;
static struct svc *dsvc;
/* answers to the kernel's questions */
static uint32_t tok_next = 1;
static volatile uint32_t ans_tok, rec_tok;
static volatile int ans_val, pend_val;
static char *rec_buf;
static int rec_len;
/* state */
static int desk_up, wl_up;
static uint8_t *sr_rq_buf;             /* rq_run's copy of rq */
static uint64_t sr_scan_t;             /* kp_scan */
static volatile int sr_scan_busy;
static char *rs_blob;                  /* a record to restore once dv-session says hello */
static uint32_t rs_len;
static struct { int used; char id[48]; char arg[256]; int has_arg; uint64_t t; } wd[WD_MAX];   /* system launches dv-session owes */
static struct { int used; char id[48]; char arg[256]; int has_arg; } later[LATER_MAX];
/* spawnwarm.h: starts that wait until a task has read the program's file (k_launch's, and dv-session's spawn requests) */
static struct { int used; char id[48]; char arg[256]; int has_arg; } klater[LATER_MAX];
static struct { uint8_t *p; uint32_t len; } sp_later[LATER_MAX];
/* updhold (telemetry): app updates that came while dv-session was away.  They are kept here, one per app (the first from, the last to),
 * and given to dv-session after its hello.  At file level with names of their own: desktop.ko is a live add-on */
#define UPDHOLD_MAX 32
static struct { int used; char id[48]; char from[24]; char to[24]; } updhold[UPDHOLD_MAX];
static int updhold_given;              /* how many the last hello gave, for its log line */

static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static uint32_t get32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

static int up(void) { return dm && dm->hello; }
/* bootsettle (kdisp.c): 2 dv-session said hello, 1 it is there (its hello may come), 0 it is not */
static int sr_daemon_state(void) { return up() ? 2 : dsvc ? 1 : 0; }

/* ------------------------------------------------------------ events to dv-session */
static int ev_push_locked(uint32_t op, const void *a, uint32_t alen, const void *b, uint32_t blen)
{
    struct dcl *c = dm;
    if (!c || !c->hello) return -ENOTCONN;
    if (c->evn + 8 + alen + blen > SR_EVQ) {
        if (!c->dropped++) klog(KLOG_WARN, "session: dv-session is not reading its events: dropping");
        return -ENOBUFS;
    }
    uint8_t *p = c->ev + c->evn;
    put32(p, op);
    put32(p + 4, alen + blen);
    if (alen) memcpy(p + 8, a, alen);
    if (blen) memcpy(p + 8 + alen, b, blen);
    c->evn += 8 + alen + blen;
    return 0;
}

static int ev_push(uint32_t op, const void *a, uint32_t alen, const void *b, uint32_t blen)
{
    kspin_lock(&lk);
    int rc = ev_push_locked(op, a, alen, b, blen);
    struct dcl *c = dm;
    kspin_unlock(&lk);
    if (!rc && c) waitq_wake_all(&c->q);
    return rc;
}

/* ------------------------------------------------------------ helpers */
static const struct ui_app_rec *rec_of(const char *id) { return ui_app_get(ui_app_find(id)); }

static struct kp *kp_of(int pid)
{
    for (int i = 0; i < KP_MAX; i++) if (kps[i].used && kps[i].pid == pid) return &kps[i];
    return 0;
}

static struct kp *kp_add(int pid, const char *id, int flags)
{
    for (int i = 0; i < KP_MAX; i++)
        if (!kps[i].used) {
            memset(&kps[i], 0, sizeof kps[i]);
            kps[i].used = 1;
            kps[i].pid = pid;
            kps[i].flags = flags;
            strlcpy(kps[i].id, id, sizeof kps[i].id);
            return &kps[i];
        }
    return 0;
}

static int kp_live(const char *id)
{
    for (int i = 0; i < KP_MAX; i++)
        if (kps[i].used && !kps[i].ending && !strcmp(kps[i].id, id) && proc_alive(kps[i].pid)) return kps[i].pid;
    return 0;
}

static uint32_t cl_id(struct sess_client *c) { return c->gen << 8 | (uint32_t)(c - clients); }
static struct sess_client *cl_of(uint32_t id)
{
    uint32_t i = id & 0xFF;
    if (i >= SR_CL_MAX || !clients[i].used || clients[i].gen != id >> 8) return 0;
    return &clients[i];
}

static struct tl *tl_of(struct sess_client *c, uint32_t top)
{
    for (int i = 0; i < TL_MAX; i++) if (tls[i].used && tls[i].c == c && tls[i].top == top) return &tls[i];
    return 0;
}

static struct tl *tl_new(struct sess_client *c, uint32_t top)
{
    struct tl *t = tl_of(c, top);
    for (int i = 0; i < TL_MAX && !t; i++) if (!tls[i].used) t = &tls[i];
    if (!t) return 0;
    memset(t, 0, sizeof *t);
    t->used = 1;
    t->c = c;
    t->pid = c->pid;
    t->top = top;
    return t;
}

static void se_top(uint32_t op, struct tl *t, int claimed, int cw, int ch, const char *key)
{
    struct se_top e;
    memset(&e, 0, sizeof e);
    e.client = t->c ? cl_id(t->c) : 0;
    e.top = t->top;
    e.handle = t->handle;
    e.claimed = (uint32_t)claimed;
    e.cw = cw;
    e.ch = ch;
    strlcpy(e.key, key ? key : t->key, sizeof e.key);
    ev_push(op, &e, sizeof e, 0, 0);
}

static void close_handle(uint32_t h)
{
    if (h && devwm_win(h)) devwm_wop(h, WMW_CLOSE, 0, 0, 0, 0, 0, 0, 0, 0, 0);
}

/* ------------------------------------------------------------ launching without dv-session */
/* Exec= split into words ("..." quoting), %U %u %F %f -> arg, other %x dropped */
static int exec_argv(const char *exec, const char *arg, char *buf, size_t cap, char **argv, int max)
{
    int n = 0;
    size_t o = 0;
    const char *s = exec;
    while (*s && n < max - 1) {
        while (*s == ' ' || *s == '\t') s++;
        if (!*s) break;
        size_t start = o;
        int q = 0, field = 0;
        while (*s && (q || (*s != ' ' && *s != '\t'))) {
            if (*s == '"') { q = !q; s++; continue; }
            if (*s == '%' && s[1]) {
                char c = s[1];
                s += 2;
                if (c == '%') { if (o + 1 < cap) buf[o++] = '%'; continue; }
                if ((c == 'U' || c == 'u' || c == 'F' || c == 'f') && arg)
                    for (const char *a = arg; *a && o + 1 < cap; a++) buf[o++] = *a;
                field = 1;
                continue;
            }
            if (o + 1 < cap) buf[o++] = *s;
            s++;
        }
        if (o == start && field) continue;
        if (o + 1 >= cap) return -E2BIG;
        buf[o++] = 0;
        argv[n++] = buf + start;
    }
    argv[n] = 0;
    return n ? n : -ENOENT;
}

static int spawn_io(char *const argv[], char *const envp[], const char *cwd)
{
    static const char *const io[3] = { "/dev/null", "/dev/applog", "/dev/applog" };
    struct proc_spawn_opts o = { -1, -1, -1, cwd && *cwd ? cwd : "/home/user", -1, PROC_SPAWN_NO_TTY };
    return proc_spawn_io(argv[0], argv, envp, &o, io);
}

/* from the main loop only */
static int k_launch(const char *id, const char *arg)
{
    const struct ui_app_rec *a = rec_of(id);
    if (!a || !a->manifest || !a->exec) return -ENOENT;
    if (a->instance != SESS_INST_MULTI && kp_live(id)) return -EALREADY;
    char buf[512], *argv[24], e_id[64];
    int n = exec_argv(a->exec, arg, buf, sizeof buf, argv, 24);
    if (n < 1) return n;
    if (!sw_ready(desk_self, argv[0])) {                 /* a task reads its file first; sr_poll starts it after */
        kspin_lock(&lk);
        for (int i = 0; i < LATER_MAX; i++)
            if (!klater[i].used) {
                klater[i].used = 1;
                strlcpy(klater[i].id, id, sizeof klater[i].id);
                strlcpy(klater[i].arg, arg ? arg : "", sizeof klater[i].arg);
                klater[i].has_arg = arg != 0;
                kspin_unlock(&lk);
                return 0;
            }
        kspin_unlock(&lk);                                /* no place: at once, as before */
    }
    ksnprintf(e_id, sizeof e_id, "DV_APP_ID=%s", id);
    char *envp[] = { "PATH=/usr/bin:/bin", "HOME=/home/user", "USER=user", "WAYLAND_DISPLAY=wayland-0",
                     "XDG_RUNTIME_DIR=/run/user/0", "DV_SESSION_DEV=/dev/dvsession",
                     "QT_WAYLAND_DISABLE_WINDOWDECORATION=1", e_id, 0 };
    int pid = spawn_io(argv, envp, 0);
    if (pid < 0) {
        klog(KLOG_WARN, "app: launch %s failed: %s", id, kstrerror(pid));
        if (!a->nodisplay) {
            char b[128];
            ksnprintf(b, sizeof b, "%s could not start: %s.", a->app.name ? a->app.name : id, kstrerror(pid));
            ui_notify("Can't open the app", b, UI_ICON_WARNING);
        }
        return pid;
    }
    kspin_lock(&lk);
    kp_add(pid, id, SPF_KERNEL);
    kspin_unlock(&lk);
    klog(KLOG_INFO, "app: launch %s pid %d%s", id, pid, up() ? " (by the kernel)" : "");
    if (sound_ready() && !a->nodisplay) sound_play_event(SOUND_EV_OPEN);
    struct se_proc e = { pid, SPF_KERNEL, "" };
    strlcpy(e.id, id, sizeof e.id);
    ev_push(SE_PROC, &e, sizeof e, 0, 0);
    return 0;
}

/* ------------------------------------------------------------ session.h: launching */
int session_is_program(const char *id)
{
    const struct ui_app_rec *a = rec_of(id);
    if (!a || !a->manifest || !a->exec) return 0;
    if (!strncmp(a->exec, "builtin:", 8)) return 0;
    char buf[256], *argv[16];
    if (exec_argv(a->exec, 0, buf, sizeof buf, argv, 16) < 1) return 0;
    struct vfs_stat st;
    if (argv[0][0] == '/') return vfs_stat(argv[0], &st) == 0;
    char path[160];
    ksnprintf(path, sizeof path, "/usr/bin/%s", argv[0]);
    if (vfs_stat(path, &st) == 0) return 1;
    ksnprintf(path, sizeof path, "/bin/%s", argv[0]);
    return vfs_stat(path, &st) == 0;
}

int session_launch(const char *id, const char *arg)
{
    const struct ui_app_rec *a = rec_of(id);
    if (!a || !a->manifest) return -ENOENT;
    if (up()) {
        struct se_launch e;
        memset(&e, 0, sizeof e);
        strlcpy(e.id, id, sizeof e.id);
        strlcpy(e.arg, arg ? arg : "", sizeof e.arg);
        e.has_arg = arg != 0;
        if (!ev_push(SE_LAUNCH, &e, sizeof e, 0, 0)) {
            if (a->nodisplay) {                   /* a system program: started even if dv-session does not */
                kspin_lock(&lk);
                for (int i = 0; i < WD_MAX; i++)
                    if (!wd[i].used) {
                        wd[i].used = 1;
                        strlcpy(wd[i].id, id, sizeof wd[i].id);
                        strlcpy(wd[i].arg, e.arg, sizeof wd[i].arg);
                        wd[i].has_arg = arg != 0;
                        wd[i].t = clock_ms();
                        break;
                    }
                kspin_unlock(&lk);
            }
            return 0;
        }
    }
    if (proc_self() > 0 || !task_in_main()) {     /* from a process: the main loop starts it (its child, not the caller's) */
        kspin_lock(&lk);
        int ok = -EAGAIN;
        for (int i = 0; i < LATER_MAX && ok; i++)
            if (!later[i].used) {
                later[i].used = 1;
                strlcpy(later[i].id, id, sizeof later[i].id);
                strlcpy(later[i].arg, arg ? arg : "", sizeof later[i].arg);
                later[i].has_arg = arg != 0;
                ok = 0;
            }
        kspin_unlock(&lk);
        return ok;
    }
    return k_launch(id, arg);
}

void session_kill(const char *id)
{
    int pids[KP_MAX], n = 0;
    kspin_lock(&lk);
    for (int i = 0; i < KP_MAX; i++) if (kps[i].used && !strcmp(kps[i].id, id)) pids[n++] = kps[i].pid;
    kspin_unlock(&lk);
    for (int i = 0; i < n; i++) if (proc_alive(pids[i])) proc_kill(pids[i], 9);
}

/* SIGTERM to the app's processes (0: every app); SIGKILL 2 s later (kp_scan) */
static void end_some(const char *id)
{
    int pids[KP_MAX], n = 0;
    uint64_t now = clock_ms();
    kspin_lock(&lk);
    for (int i = 0; i < KP_MAX; i++)
        if (kps[i].used && !kps[i].ending && (!id || !strcmp(kps[i].id, id))) {
            kps[i].ending = 1;
            kps[i].end_t = now;
            pids[n++] = kps[i].pid;
        }
    kspin_unlock(&lk);
    for (int i = 0; i < n; i++) proc_kill(pids[i], SIGTERM);
}

/* ------------------------------------------------------------ session.h: the updater */
static void se_app(uint32_t op, const char *id, const char *from, const char *to)
{
    struct se_app e;
    memset(&e, 0, sizeof e);
    e.op = op;
    strlcpy(e.id, id ? id : "", sizeof e.id);
    strlcpy(e.from, from && *from ? from : "", sizeof e.from);
    strlcpy(e.to, to && *to ? to : "", sizeof e.to);
    ev_push(SE_APP, &e, sizeof e, 0, 0);
}

/* updhold: keep an update for dv-session's next hello, one per app: the first from, the last to.  With lk held.  0 no room */
static int updhold_keep_locked(const struct se_app *e)
{
    int at = -1;
    for (int i = 0; i < UPDHOLD_MAX && at < 0; i++)
        if (updhold[i].used && !strcmp(updhold[i].id, e->id)) at = i;
    for (int i = 0; i < UPDHOLD_MAX && at < 0; i++)
        if (!updhold[i].used) {
            at = i;
            updhold[i].used = 1;
            strlcpy(updhold[i].id, e->id, sizeof updhold[i].id);
            updhold[i].from[0] = 0;
        }
    if (at < 0) return 0;
    if (!updhold[at].from[0]) strlcpy(updhold[at].from, e->from, sizeof updhold[at].from);
    strlcpy(updhold[at].to, e->to, sizeof updhold[at].to);
    return 1;
}

/* updhold: an update goes to dv-session now, or is kept for its hello while svc.c brings it back; one look under the lock, so a hello
 * in between cannot miss it.  An update dv-session's queue has no room for is kept too.  1 given, 2 kept, 0 neither */
static int updhold_relay(const char *id, const char *from, const char *to)
{
    struct se_app e;
    memset(&e, 0, sizeof e);
    e.op = SA_UPDATE;
    strlcpy(e.id, id, sizeof e.id);
    strlcpy(e.from, from && *from ? from : "", sizeof e.from);
    strlcpy(e.to, to && *to ? to : "", sizeof e.to);
    int r = 0;
    kspin_lock(&lk);
    struct dcl *c = dm;
    if (up()) {
        if (!strcmp(e.id, "dvcomp")) desk_swap_planned();     /* dv-session ends the running one for the new version: no crash */
        if (!ev_push_locked(SE_APP, &e, sizeof e, 0, 0)) r = 1;
    }
    if (!r && dsvc && updhold_keep_locked(&e)) r = 2;
    kspin_unlock(&lk);
    if (r == 1 && c) waitq_wake_all(&c->q);
    return r;
}

int session_app_update(const char *app_id, const char *old_ver, const char *new_ver)
{
    ui_app_scan_manifests();                      /* the Start menu; a new app's manifest may have come with it */
    if (!app_id || ui_app_find(app_id) < 0) return -ENOENT;
    int r = updhold_relay(app_id, old_ver, new_ver);
    if (r == 1) return 0;
    const char *f = old_ver && *old_ver ? old_ver : "-", *t = new_ver && *new_ver ? new_ver : "-";
    if (r == 2) klog(KLOG_INFO, "app: updated %s %s -> %s: dv-session is away; it is told when it is back", app_id, f, t);
    else if (dsvc) klog(KLOG_INFO, "app: updated %s %s -> %s: dv-session is away and %d updates wait already; it takes the new files "
                        "when it next starts", app_id, f, t, UPDHOLD_MAX);
    else klog(KLOG_INFO, "app: updated %s %s -> %s: no session manager, it takes the new files when it next starts", app_id, f, t);
    return 0;
}

int session_app_restart(const char *app_id, const char *from, const char *to)
{
    return session_app_update(app_id, from, to);
}

int session_app_close(const char *app_id, char *why, int cap)
{
    (void)why; (void)cap;
    if (up()) { se_app(SA_CLOSE, app_id, 0, 0); return 0; }
    end_some(app_id);
    return 0;
}

void session_apps_changed(void)
{
    if (ui_app_scan_manifests()) ui_mk("app: list changed");
    if (up()) se_app(SA_CHANGED, "", 0, 0);
}

/* ------------------------------------------------------------ session.h: shutdown and the core swap */
/* wait for dv-session's answer to token (it answers from its own system call) */
static int wait_answer(uint32_t tok, volatile uint32_t *slot, int ms)
{
    uint64_t t0 = clock_ms();
    while (up() && *slot != tok + 1 && clock_ms() - t0 < (uint64_t)ms) task_sleep_ms(5);
    return *slot == tok + 1;
}

static void kp_scan(uint64_t now);

int session_prepare_all(int reason)
{
    if (!up()) return 0;
    uint32_t b[2] = { tok_next++, (uint32_t)reason };
    pend_val = 0;
    if (ev_push(SE_PREPARE, b, sizeof b, 0, 0)) return 0;
    if (!wait_answer(b[0], &ans_tok, 1000)) { klog(KLOG_WARN, "session: dv-session did not answer prepare"); return 0; }
    return ans_val;
}

int session_pending(void)
{
    uint64_t now = clock_ms();
    kp_scan(now);
    int n = up() ? pend_val : 0;
    kspin_lock(&lk);
    for (int i = 0; i < KP_MAX; i++) if (kps[i].used && kps[i].ending) n++;
    kspin_unlock(&lk);
    return n;
}

int session_record(char *buf, size_t cap)
{
    if (!up()) return -ENOTCONN;
    uint32_t t = tok_next++;
    if (ev_push(SE_RECORD, &t, 4, 0, 0)) return -ENOTCONN;
    if (!wait_answer(t, &rec_tok, 1500)) return -ETIMEDOUT;
    kspin_lock(&lk);
    int n = rec_len;
    if (buf && cap) {
        size_t k = (size_t)n < cap - 1 ? (size_t)n : cap - 1;
        memcpy(buf, rec_buf, k);
        buf[k] = 0;
    }
    kspin_unlock(&lk);
    return buf && (size_t)n >= cap ? n + 1 : n;
}

int session_restore_record(const char *buf, size_t len)
{
    if (!buf || !len || len > 64 * 1024 || !strstr(buf, "\"session\":")) return -EINVAL;
    if (up() && !ev_push(SE_RESTORE, buf, (uint32_t)len, 0, 0)) return 0;
    char *c = kmalloc(len);
    if (!c) return -ENOMEM;
    memcpy(c, buf, len);
    kspin_lock(&lk);
    kmfree(rs_blob);
    rs_blob = c;
    rs_len = (uint32_t)len;
    kspin_unlock(&lk);
    klog(KLOG_INFO, "session: the record waits for dv-session (%u bytes)", (unsigned)len);
    return 0;
}

void session_end_all(void)
{
    ev_push(SE_ENDALL, 0, 0, 0, 0);     /* first: these ends are not crashes */
    end_some(0);
}

void session_desktop_up(void)
{
    desk_up = 1;
    struct se_state e = { 1, (uint32_t)wl_up };
    ev_push(SE_STATE, &e, sizeof e, 0, 0);
}

/* ------------------------------------------------------------ the transports' clients */
struct sess_client *sess_identify(int pid, const char *app_id, const struct sess_client_ops *ops, void *ctx)
{
    struct sess_client *c = 0;
    int adopted = 0;
    kspin_lock(&lk);
    struct kp *p = kp_of(pid);
    if (p && strcmp(p->id, app_id)) {
        kspin_unlock(&lk);
        klog(KLOG_WARN, "app: pid %d says it is %s but was launched as %s", pid, app_id, p->id);
        return 0;
    }
    if (!p) {
        if (ui_app_find(app_id) < 0) {
            kspin_unlock(&lk);
            klog(KLOG_WARN, "app: pid %d identifies as %s, which has no manifest", pid, app_id);
            return 0;
        }
        p = kp_add(pid, app_id, SPF_ADOPTED);
        adopted = p != 0;
    }
    for (int i = 0; i < SR_CL_MAX; i++) if (!clients[i].used) { c = &clients[i]; break; }
    if (c) {
        memset(c, 0, sizeof *c);
        c->used = 1;
        c->gen = ++cl_gen & 0xFFFFFF;
        c->pid = pid;
        c->ops = ops;
        c->ctx = ctx;
        strlcpy(c->app, app_id, sizeof c->app);
    }
    kspin_unlock(&lk);
    if (!c) return 0;
    if (adopted) {
        klog(KLOG_INFO, "app: adopted %s pid %d", app_id, pid);
        struct se_proc e = { pid, SPF_ADOPTED, "" };
        strlcpy(e.id, app_id, sizeof e.id);
        ev_push(SE_PROC, &e, sizeof e, 0, 0);
    }
    klog(KLOG_INFO, "app: identify %s pid %d", app_id, pid);
    struct se_client e = { cl_id(c), pid, "" };
    strlcpy(e.app, app_id, sizeof e.app);
    ev_push(SE_CLIENT, &e, sizeof e, 0, 0);
    /* the fd store: hand over what the previous instance parked */
    for (int i = 0; i < FDS_MAX; i++) {
        kspin_lock(&lk);
        struct fdslot *f = &fds[i];
        if (!f->used || strcmp(f->app, app_id)) { kspin_unlock(&lk); continue; }
        void *ref = f->ref;
        char name[32];
        strlcpy(name, f->name, sizeof name);
        f->used = 0;
        f->ref = 0;
        kspin_unlock(&lk);
        klog(KLOG_INFO, "app: kept fd \"%s\" -> %s pid %d", name, app_id, pid);
        if (ops->kept_fd) ops->kept_fd(ctx, name, ref);
        else proc_fd_unref(ref);
    }
    return c;
}

void sess_client_gone(struct sess_client *c)
{
    if (!c || !c->used) return;
    char app[48];
    strlcpy(app, c->app, sizeof app);
    uint32_t id = cl_id(c);
    kspin_lock(&lk);
    for (int i = 0; i < TL_MAX; i++) if (tls[i].used && tls[i].c == c) { tls[i].c = 0; tls[i].claim_pending = 0; }
    c->used = 0;
    kspin_unlock(&lk);
    taskbar_widget_remove(app);          /* its taskbar widget goes with it */
    ev_push(SE_CLGONE, &id, 4, 0, 0);
}

const char *sess_client_app(struct sess_client *c) { return c ? c->app : ""; }
int sess_client_pid(struct sess_client *c) { return c ? c->pid : 0; }

int sess_toplevel(struct sess_client *c, uint32_t toplevel, const char *key, ui_window **win, int *cw, int *ch)
{
    *win = 0;
    if (!c || !c->used) return -EINVAL;
    uint32_t h = 0;
    kspin_lock(&lk);
    for (int i = 0; i < CLAIM_MAX && key && *key; i++)
        if (claims[i].used && !strcmp(claims[i].key, key) && !strcmp(claims[i].app, c->app)) {
            int k = devwm_ghost_kind(claims[i].handle);
            if (k == WM_GHOST_UPDATING || k == WM_GHOST_RESTARTING) { h = claims[i].handle; claims[i].used = 0; }
            break;
        }
    struct tl *t = tl_new(c, toplevel);
    if (t && h) {
        t->handle = h;
        t->claim_pending = 1;
        strlcpy(t->key, key, sizeof t->key);
    }
    kspin_unlock(&lk);
    if (h) {
        struct ui_window *w = devwm_win(h);
        *win = (ui_window *)(uintptr_t)h;
        *cw = w ? w->cw : 0;
        *ch = w ? w->ch : 0;
        if (c->ops->assign_key) c->ops->assign_key(c->ctx, toplevel, key, 1);
        if (c->ops->configure) c->ops->configure(c->ctx, toplevel, *cw, *ch);
        if (t) se_top(SE_TOP, t, 1, *cw, *ch, key);
        klog(KLOG_INFO, "app: claim \"%s\" pid %d", key, c->pid);
        return 1;
    }
    if (!t) return -ENOSPC;
    if (up()) { se_top(SE_TOP, t, 0, 0, 0, key ? key : ""); return 0; }
    /* no session manager: a key of the kernel's own, so the app has one */
    char k[64];
    if (key && *key && !strncmp(key, c->app, strlen(c->app)) && key[strlen(c->app)] == '/') strlcpy(k, key, sizeof k);
    else ksnprintf(k, sizeof k, "%s/k%d", c->app, fb_key++);
    strlcpy(t->key, k, sizeof t->key);
    if (c->ops->assign_key) c->ops->assign_key(c->ctx, toplevel, k, 0);
    return 0;
}

void sess_toplevel_mapped(struct sess_client *c, uint32_t toplevel, ui_window *win)
{
    kspin_lock(&lk);
    struct tl *t = c ? tl_of(c, toplevel) : 0;
    if (t) t->handle = (uint32_t)(uintptr_t)win;
    kspin_unlock(&lk);
    if (t) se_top(SE_MAPPED, t, 0, 0, 0, 0);
}

int sess_toplevel_shown(struct sess_client *c, uint32_t toplevel, ui_handler on_event, void *user)
{
    kspin_lock(&lk);
    struct tl *t = c ? tl_of(c, toplevel) : 0;
    int pending = t && t->claim_pending;
    if (t) t->claim_pending = 0;
    uint32_t h = t ? t->handle : 0;
    struct tl copy;
    if (t) copy = *t;
    kspin_unlock(&lk);
    if (!pending) return 0;
    int k = devwm_ghost_kind(h);
    if (k != WM_GHOST_UPDATING && k != WM_GHOST_RESTARTING) return 0;
    wm_ghost_claim((ui_window *)(uintptr_t)h, on_event, user);
    klog(KLOG_INFO, "app: restored \"%s\" pid %d", copy.key, c->pid);
    se_top(SE_SHOWN, &copy, 1, 0, 0, 0);
    return 1;
}

void sess_toplevel_gone(struct sess_client *c, uint32_t toplevel)
{
    kspin_lock(&lk);
    struct tl *t = c ? tl_of(c, toplevel) : 0;
    struct tl copy;
    if (t) { copy = *t; t->used = 0; }
    kspin_unlock(&lk);
    if (!t) return;
    if (up()) { se_top(SE_TOPGONE, &copy, 0, 0, 0, 0); return; }
    if (!devwm_ghost_kind(copy.handle)) close_handle(copy.handle);   /* the app closed it */
}

void sess_ready(struct sess_client *c, uint32_t serial)
{
    if (!c || !c->used) return;
    uint32_t b[2] = { cl_id(c), serial };
    ev_push(SE_READY, b, sizeof b, 0, 0);
}

void sess_keep_fd(struct sess_client *c, const char *name, void *ref)
{
    if (!c || !name) { if (ref) proc_fd_unref(ref); return; }
    void *old[FDS_MAX];
    int nold = 0, stored = 0;
    kspin_lock(&lk);
    for (int i = 0; i < FDS_MAX; i++)
        if (fds[i].used && !strcmp(fds[i].app, c->app) && !strcmp(fds[i].name, name)) {
            old[nold++] = fds[i].ref;
            fds[i].used = 0;
        }
    for (int i = 0; i < FDS_MAX && ref && !stored; i++)
        if (!fds[i].used) {
            fds[i].used = 1;
            strlcpy(fds[i].app, c->app, sizeof fds[i].app);
            strlcpy(fds[i].name, name, sizeof fds[i].name);
            fds[i].ref = ref;
            stored = 1;
        }
    kspin_unlock(&lk);
    for (int i = 0; i < nold; i++) proc_fd_unref(old[i]);
    if (stored) klog(KLOG_INFO, "app: keep fd \"%s\" for %s", name, c->app);
    else if (ref) proc_fd_unref(ref);
}

void sess_notify(struct sess_client *c, const char *title, const char *body, const char *icon)
{
    static const char *const names[] = { "info", "warning", "error", "question", "network", "volume", "disk", "usb" };
    static const int ids[] = { UI_ICON_INFO, UI_ICON_WARNING, UI_ICON_ERROR, UI_ICON_QUESTION, UI_ICON_NETWORK,
                               UI_ICON_VOLUME, UI_ICON_DISK, UI_ICON_USB };
    int ic = UI_ICON_INFO;
    for (int i = 0; icon && i < 8; i++) if (!strcmp(icon, names[i])) ic = ids[i];
    (void)c;
    ui_notify(title ? title : "", body ? body : "", ic);
}

void sess_widget(struct sess_client *c, const char *icon, const char *label)
{
    if (!c || !c->used) return;
    taskbar_widget_add(c->app, icon, label);
    klog(KLOG_INFO, "session: %s put a \"%s\" widget next to Start", c->app, label && label[0] ? label : "widget");
}

/* ------------------------------------------------------------ dv-session's requests (the main loop) */
static void ph_cb(void *arg, int button)
{
    uint32_t b[2] = { (uint32_t)(uintptr_t)arg, (uint32_t)button };
    ev_push(SE_GHBTN, b, sizeof b, 0, 0);
}

/* the program a spawn request names (its first string), or 0 */
static const char *spawn_prog(const uint8_t *p, uint32_t len)
{
    if (len <= sizeof(struct cq_spawn)) return 0;
    const char *a = (const char *)p + sizeof(struct cq_spawn);
    return memchr(a, 0, len - sizeof(struct cq_spawn)) ? a : 0;
}
static void do_spawn(const uint8_t *p, uint32_t len)
{
    struct cq_spawn s;
    struct se_spawned r = { 0, -EINVAL };
    if (len < sizeof s) return;
    if (!sw_ready(desk_self, spawn_prog(p, len))) {      /* a task reads its file first; sr_poll answers after */
        uint8_t *c = kmalloc(len);
        for (int i = 0; c && i < LATER_MAX; i++)
            if (!sp_later[i].p) {
                memcpy(c, p, len);
                sp_later[i].p = c;
                sp_later[i].len = len;
                return;
            }
        kmfree(c);                                        /* no place: at once, as before */
    }
    memcpy(&s, p, sizeof s);
    s.id[sizeof s.id - 1] = s.cwd[sizeof s.cwd - 1] = 0;
    r.token = s.token;
    char *strs = kmalloc(len - sizeof s + 1), *argv[32], *envp[24];
    if (!strs) { r.pid = -ENOMEM; ev_push(SE_SPAWNED, &r, sizeof r, 0, 0); return; }
    memcpy(strs, p + sizeof s, len - sizeof s);
    strs[len - sizeof s] = 0;
    char *q = strs, *end = strs + (len - sizeof s);
    int na = 0, ne = 0;
    while (q < end && *q && na < 31) { argv[na++] = q; q += strlen(q) + 1; }
    argv[na] = 0;
    if (q < end) q++;
    while (q < end && *q && ne < 23) { envp[ne++] = q; q += strlen(q) + 1; }
    envp[ne] = 0;
    if (na && s.id[0]) {
        r.pid = spawn_io(argv, envp, s.cwd);
        if (r.pid > 0) {
            kspin_lock(&lk);
            kp_add(r.pid, s.id, 0);
            kspin_unlock(&lk);
        }
    }
    kmfree(strs);
    ev_push(SE_SPAWNED, &r, sizeof r, 0, 0);
}

static void do_clop(const uint8_t *p, uint32_t len)
{
    struct cq_clop o;
    if (len < sizeof o) return;
    memcpy(&o, p, sizeof o);
    o.s[sizeof o.s - 1] = 0;
    struct sess_client *c = cl_of(o.client);
    if (!c) return;
    const struct sess_client_ops *ops = c->ops;
    switch (o.op) {
    case CO_PREPARE: if (ops->prepare) ops->prepare(c->ctx, (uint32_t)o.a, o.s); break;
    case CO_OPEN: if (ops->open) ops->open(c->ctx, o.s); break;
    case CO_ASSIGN: {
        kspin_lock(&lk);
        struct tl *t = tl_of(c, o.top);
        if (t) strlcpy(t->key, o.s, sizeof t->key);
        kspin_unlock(&lk);
        if (ops->assign_key) ops->assign_key(c->ctx, o.top, o.s, o.a);
        break;
    }
    case CO_CONFIGURE: if (ops->configure) ops->configure(c->ctx, o.top, o.a, o.b); break;
    case CO_CLOSE: if (ops->close) ops->close(c->ctx, o.top); break;
    }
}

static void run_one(uint32_t op, const uint8_t *p, uint32_t len)
{
    switch (op) {
    case CQ_SPAWN: do_spawn(p, len); break;
    case CQ_KILL:
        if (len >= 8) {
            int pid = (int)get32(p), sig = (int)get32(p + 4);
            kspin_lock(&lk);
            struct kp *k = kp_of(pid);
            int ok = k != 0;
            if (k) k->planned = 1;                      /* dv-session ends it (an update's restart) */
            kspin_unlock(&lk);
            if (ok) proc_kill(pid, sig);
        }
        break;
    case CQ_WOP:
        if (len >= sizeof(struct wm_wop)) {
            struct wm_wop o;
            memcpy(&o, p, sizeof o);
            o.text[sizeof o.text - 1] = 0;
            o.app[sizeof o.app - 1] = 0;
            o.btn[0][31] = o.btn[1][31] = 0;
            const char *btn[2] = { o.btn[0], o.btn[1] };
            if (o.op == WMW_PLACEHOLD)
                wm_ghost_placeholder((ui_window *)(uintptr_t)o.h, o.text, btn, o.a > 2 ? 2 : o.a, ph_cb,
                                     (void *)(uintptr_t)(uint32_t)o.b);
            else if (devwm_win(o.h))
                devwm_wop(o.h, o.op, o.a, o.b, o.c, o.d, o.e, o.text[0] ? o.text : 0, btn, 0, o.app[0] ? o.app : 0);
        }
        break;
    case CQ_CLOP: do_clop(p, len); break;
    case CQ_CLAIM:
        if (len >= sizeof(struct cq_claim)) {
            struct cq_claim c;
            memcpy(&c, p, sizeof c);
            c.key[sizeof c.key - 1] = c.app[sizeof c.app - 1] = 0;
            kspin_lock(&lk);
            int free_i = -1;
            for (int i = 0; i < CLAIM_MAX; i++) {
                if (claims[i].used && !strcmp(claims[i].key, c.key)) claims[i].used = 0;
                if (!claims[i].used && free_i < 0) free_i = i;
            }
            if (c.add && free_i >= 0) {
                claims[free_i].used = 1;
                claims[free_i].handle = c.handle;
                strlcpy(claims[free_i].key, c.key, sizeof claims[free_i].key);
                strlcpy(claims[free_i].app, c.app, sizeof claims[free_i].app);
            }
            kspin_unlock(&lk);
        }
        break;
    case CQ_NOTIFY:
        if (len >= sizeof(struct cq_notify)) {
            struct cq_notify n;
            memcpy(&n, p, sizeof n);
            n.title[sizeof n.title - 1] = n.body[sizeof n.body - 1] = 0;
            ui_notify(n.title, n.body, n.icon);
        }
        break;
    case CQ_SOUND: if (len >= 4 && sound_ready()) sound_play_event((int)get32(p)); break;
    case CQ_OPEN:
        if (len > 4) {
            char t[512];
            size_t k = len - 4 < sizeof t - 1 ? len - 4 : sizeof t - 1;
            memcpy(t, p + 4, k);
            t[k] = 0;
            int e = get32(p) == 1 ? ui_open_url(t) : ui_open_path(t);
            if (e) klog(KLOG_WARN, "app: open %s: %s", t, kstrerror(e));
        }
        break;
    case CQ_GHOST:
        if (len >= sizeof(struct cq_ghost)) {
            struct cq_ghost g;
            memcpy(&g, p, sizeof g);
            g.title[sizeof g.title - 1] = g.app[sizeof g.app - 1] = 0;
            uint32_t b[2] = { g.token, devwm_open_ghost(g.title, g.app, g.x, g.y, g.cw, g.ch, g.max) };
            ev_push(SE_GHOST, b, sizeof b, 0, 0);
        }
        break;
    case CQ_ROLLBACK:
        if (len >= 4 + 64) {
            struct se_rolled r;
            char pkg[64];
            memset(&r, 0, sizeof r);
            r.token = get32(p);
            memcpy(pkg, p + 4, 64);
            pkg[63] = 0;
            r.rc = pkg_rollback(pkg, r.from, r.to, sizeof r.from);
            ev_push(SE_ROLLED, &r, sizeof r, 0, 0);
        }
        break;
    default: break;
    }
}

static void rq_run(void)
{
    if (!sr_rq_buf && !(sr_rq_buf = kmalloc(RQ))) return;
    uint8_t *buf = sr_rq_buf;
    kspin_lock(&lk);
    uint32_t n = rqn;
    if (n) memcpy(buf, rq, n);
    rqn = 0;
    kspin_unlock(&lk);
    for (uint32_t i = 0; i + 8 <= n; ) {
        uint32_t op = get32(buf + i), len = get32(buf + i + 4);
        run_one(op, buf + i + 8, len);
        i += 8 + len;
    }
}

/* ------------------------------------------------------------ the app processes */
static void fallback_ended(const char *id, int pid, int code, int crashed)
{
    if (crashed) klog(KLOG_INFO, "app: crash %s status %d", id, code);
    else klog(KLOG_INFO, "app: exit %s pid %d status %d", id, pid, code);
    uint32_t hs[TL_MAX];
    int n = 0;
    kspin_lock(&lk);
    for (int i = 0; i < TL_MAX; i++) if (tls[i].used && tls[i].pid == pid && tls[i].handle) hs[n++] = tls[i].handle;
    kspin_unlock(&lk);
    for (int i = 0; i < n; i++) close_handle(hs[i]);
}

static void kp_scan(uint64_t now)
{
    if (now - sr_scan_t < 40 || __sync_lock_test_and_set(&sr_scan_busy, 1)) return;
    sr_scan_t = now;
    for (int i = 0; i < KP_MAX; i++) {
        kspin_lock(&lk);
        struct kp k = kps[i];
        kspin_unlock(&lk);
        if (!k.used) continue;
        int st = 0, r = proc_exit_status(k.pid, &st);
        if (r == 0) {
            if (k.ending && !k.killed && now - k.end_t >= 2000) {
                klog(KLOG_INFO, "app: %s pid %d still there 2 s after SIGTERM: SIGKILL", k.id, k.pid);
                proc_kill(k.pid, SIGKILL);
                kspin_lock(&lk);
                if (kps[i].used && kps[i].pid == k.pid) kps[i].killed = 1;
                kspin_unlock(&lk);
            }
            continue;
        }
        if (r == 1) proc_reap(k.pid);
        else st = 0;
        kspin_lock(&lk);
        if (kps[i].used && kps[i].pid == k.pid) kps[i].used = 0;
        kspin_unlock(&lk);
        int sig = PROC_WIFSIGNALED(st) ? PROC_WTERMSIG(st) : 0;
        int code = sig ? 128 + sig : PROC_WEXITSTATUS(st);
        /* before it is up, the rescue screen takes over; not when it was asked to end (devshell_tick: it must be back in 8 s) */
        if (!strcmp(k.id, "dvshell") && !k.ending && !k.planned) devshell_ended(code);
        struct se_exit e = { k.pid, st, (uint32_t)k.ending };
        if (ev_push(SE_EXIT, &e, sizeof e, 0, 0)) fallback_ended(k.id, k.pid, code, sig && !k.ending);
        kspin_lock(&lk);
        for (int j = 0; j < TL_MAX; j++) if (tls[j].used && tls[j].pid == k.pid) tls[j].used = 0;
        kspin_unlock(&lk);
    }
    __sync_lock_release(&sr_scan_busy);
}

static int sr_poll(void *arg)
{
    (void)arg;
    uint64_t now = clock_ms();
    rq_run();
    kp_scan(now);
    if (devwm_wl_listening() != wl_up) {
        wl_up = devwm_wl_listening();
        struct se_state e = { (uint32_t)desk_up, (uint32_t)wl_up };
        ev_push(SE_STATE, &e, sizeof e, 0, 0);
    }
    for (int i = 0; i < LATER_MAX; i++) {
        kspin_lock(&lk);
        int go = later[i].used;
        char id[48], a[256];
        int has = later[i].has_arg;
        if (go) { strlcpy(id, later[i].id, sizeof id); strlcpy(a, later[i].arg, sizeof a); later[i].used = 0; }
        kspin_unlock(&lk);
        if (go) session_launch(id, has ? a : 0);
    }
    for (int i = 0; i < LATER_MAX; i++) {                 /* spawnwarm.h: their files are read by now */
        kspin_lock(&lk);
        int go = klater[i].used;
        char id[48], a[256];
        int has = klater[i].has_arg;
        if (go) { strlcpy(id, klater[i].id, sizeof id); strlcpy(a, klater[i].arg, sizeof a); klater[i].used = 0; }
        kspin_unlock(&lk);
        if (go) k_launch(id, has ? a : 0);                /* not read yet: back into klater */
    }
    for (int i = 0; i < LATER_MAX; i++) {
        uint8_t *p = sp_later[i].p;
        if (!p || !sw_ready(desk_self, spawn_prog(p, sp_later[i].len))) continue;
        sp_later[i].p = 0;
        do_spawn(p, sp_later[i].len);
        kmfree(p);
    }
    for (int i = 0; i < WD_MAX; i++) {
        kspin_lock(&lk);
        int go = wd[i].used && (now - wd[i].t >= 2000 || !up());
        char id[48], a[256];
        int has = wd[i].has_arg;
        if (go) { strlcpy(id, wd[i].id, sizeof id); strlcpy(a, wd[i].arg, sizeof a); wd[i].used = 0; }
        kspin_unlock(&lk);
        if (go && !kp_live(id)) {
            klog(KLOG_WARN, "session: dv-session did not start %s in 2 s: the kernel starts it", id);
            k_launch(id, has ? a : 0);
        }
    }
    return 0;
}

/* ------------------------------------------------------------ /dev/dvsessctl */
static void replay_locked(void)
{
    struct se_hello h = { SESSCTL_PROTO, (uint32_t)desk_up, (uint32_t)wl_up, rs_blob != 0 };
    ev_push_locked(SE_HELLO, &h, sizeof h, 0, 0);
    for (int i = 0; i < KP_MAX; i++)
        if (kps[i].used) {
            struct se_proc e = { kps[i].pid, (uint32_t)kps[i].flags, "" };
            strlcpy(e.id, kps[i].id, sizeof e.id);
            ev_push_locked(SE_PROC, &e, sizeof e, 0, 0);
        }
    for (int i = 0; i < SR_CL_MAX; i++)
        if (clients[i].used) {
            struct se_client e = { cl_id(&clients[i]), clients[i].pid, "" };
            strlcpy(e.app, clients[i].app, sizeof e.app);
            ev_push_locked(SE_CLIENT, &e, sizeof e, 0, 0);
        }
    for (int i = 0; i < TL_MAX; i++)
        if (tls[i].used && tls[i].c) {
            struct se_top e;
            memset(&e, 0, sizeof e);
            e.client = cl_id(tls[i].c);
            e.top = tls[i].top;
            e.handle = tls[i].handle;
            strlcpy(e.key, tls[i].key, sizeof e.key);
            ev_push_locked(SE_TOPREC, &e, sizeof e, 0, 0);
        }
    if (rs_blob) {
        ev_push_locked(SE_RESTORE, rs_blob, rs_len, 0, 0);
        kmfree(rs_blob);
        rs_blob = 0;
    }
    /* updhold: after the processes, clients and windows above, so dv-session restarts the running ones as at the update */
    updhold_given = 0;
    for (int i = 0; i < UPDHOLD_MAX; i++) {
        if (!updhold[i].used) continue;
        struct se_app e;
        memset(&e, 0, sizeof e);
        e.op = SA_UPDATE;
        strlcpy(e.id, updhold[i].id, sizeof e.id);
        strlcpy(e.from, updhold[i].from, sizeof e.from);
        strlcpy(e.to, updhold[i].to, sizeof e.to);
        if (!strcmp(e.id, "dvcomp")) desk_swap_planned();
        if (ev_push_locked(SE_APP, &e, sizeof e, 0, 0)) break;     /* no room: the rest wait for the next hello */
        updhold[i].used = 0;
        updhold_given++;
    }
}

static void sr_rec(struct dcl *c, uint32_t op, const uint8_t *p, uint32_t len)
{
    switch (op) {
    case CQ_HELLO: {
        uint32_t proto = len >= 4 ? get32(p) : 0;
        kspin_lock(&lk);
        c->hello = 1;
        replay_locked();
        int given = updhold_given;
        kspin_unlock(&lk);
        waitq_wake_all(&c->q);
        klog(KLOG_INFO, "session: dv-session is up (pid %d, protocol %u)", c->pid, proto);
        if (given) klog(KLOG_INFO, "session: %d app update%s that came while dv-session was away given to it", given, given == 1 ? "" : "s");
        return;
    }
    case CQ_ANSWER:
        if (len >= 8) { ans_val = (int)get32(p + 4); ans_tok = get32(p) + 1; }
        return;
    case CQ_RECORD:
        if (len >= 4) {
            kspin_lock(&lk);
            if (!rec_buf) rec_buf = kmalloc(SESSCTL_MAXREC);
            rec_len = rec_buf ? (int)(len - 4) : 0;
            if (rec_buf) memcpy(rec_buf, p + 4, len - 4);
            kspin_unlock(&lk);
            rec_tok = get32(p) + 1;
        }
        return;
    case CQ_PENDING: if (len >= 4) pend_val = (int)get32(p); return;
    case CQ_LOG:
        if (len) {
            char t[256];
            size_t k = len < sizeof t - 1 ? len : sizeof t - 1;
            memcpy(t, p, k);
            t[k] = 0;
            while (k && (t[k - 1] == '\n' || t[k - 1] == '\r')) t[--k] = 0;
            klog(KLOG_INFO, "%s", t);
        }
        return;
    default: break;
    }
    kspin_lock(&lk);                    /* the rest runs in the main loop */
    if (rqn + 8 + len <= RQ) {
        put32(rq + rqn, op);
        put32(rq + rqn + 4, len);
        memcpy(rq + rqn + 8, p, len);
        rqn += 8 + len;
    } else klog(KLOG_WARN, "session: dv-session's requests overflow: one dropped");
    kspin_unlock(&lk);
}

static void *sc_open(void *ctx, int flags, int *err)
{
    (void)ctx; (void)flags;
    int pid = proc_self();
    if (pid <= 0) { *err = -EPERM; return 0; }
    struct dcl *c = kzalloc(sizeof *c);
    if (!c || !(c->ev = kmalloc(SR_EVQ))) { kmfree(c); *err = -ENOMEM; return 0; }
    c->pid = pid;
    kspin_lock(&lk);
    if (dm) { kspin_unlock(&lk); kmfree(c->ev); kmfree(c); *err = -EBUSY; return 0; }
    dm = c;
    kspin_unlock(&lk);
    return c;
}

static void sc_close(void *ctx)
{
    struct dcl *c = ctx;
    if (!c) return;
    int rescued = 0;
    kspin_lock(&lk);
    if (dm == c) dm = 0;
    /* updhold: updates it had not read yet (svc.c's SIGTERM came first) go to the next one, not away with this queue */
    for (uint32_t k = 0; dsvc && k + 8 <= c->evn;) {
        uint32_t l = get32(c->ev + k + 4);
        if (k + 8 + l > c->evn) break;
        if (get32(c->ev + k) == SE_APP && l >= sizeof(struct se_app)) {
            struct se_app e;
            memcpy(&e, c->ev + k + 8, sizeof e);
            e.id[sizeof e.id - 1] = e.from[sizeof e.from - 1] = e.to[sizeof e.to - 1] = 0;
            if (e.op == SA_UPDATE && updhold_keep_locked(&e)) rescued++;
        }
        k += 8 + l;
    }
    kspin_unlock(&lk);
    if (c->hello) klog(KLOG_WARN, "session: dv-session (pid %d) let go: apps keep running; no restarts or session saving until it is back", c->pid);
    if (rescued) klog(KLOG_INFO, "session: %d app update%s dv-session had not read kept for the next one", rescued, rescued == 1 ? "" : "s");
    waitq_wake_all(&c->q);
    kmfree(c->ev);
    kmfree(c);
}

static ssize_t sc_write(void *ctx, const void *buf, size_t n, uint64_t off, int flags)
{
    (void)off; (void)flags;
    struct dcl *c = ctx;
    const uint8_t *b = buf;
    size_t i = 0;
    while (i + 8 <= n) {
        uint32_t op = get32(b + i), len = get32(b + i + 4);
        if (len > SESSCTL_MAXREC || i + 8 + len > n) return -EINVAL;
        sr_rec(c, op, b + i + 8, len);
        i += 8 + len;
    }
    return i == n ? (ssize_t)n : -EINVAL;
}

static ssize_t sc_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)off;
    struct dcl *c = ctx;
    if (!c->evn) {
        if (flags & O_NONBLOCK) return -EAGAIN;
        int r = proc_block(&c->q, 250);
        if (r == -EINTR) return -EINTR;
        if (!c->evn) return -EAGAIN;
    }
    kspin_lock(&lk);
    uint32_t k = 0;
    while (k < c->evn) {
        uint32_t l = 8 + get32(c->ev + k + 4);
        if (k + l > n) break;
        k += l;
    }
    if (k) {
        memcpy(buf, c->ev, k);
        memmove(c->ev, c->ev + k, c->evn - k);
        c->evn -= k;
        if (!c->evn) c->dropped = 0;
    }
    kspin_unlock(&lk);
    return k ? (ssize_t)k : -EINVAL;
}

static int sc_poll(void *ctx)
{
    struct dcl *c = ctx;
    return VFS_POLLOUT | (c->evn ? VFS_POLLIN : 0);
}

static int sc_ioctl(void *ctx, uint32_t req, void *arg)
{
    (void)ctx;
    if (req != VFS_IOC_LINUX) return -ENOTTY;
    struct vfs_linux_ioctl *li = arg;
    if (li->req != SESSIO_WINS) return -ENOTTY;
    struct sess_wins *o = kzalloc(sizeof *o);
    if (!o) return -ENOMEM;
    memset(o, 0, sizeof *o);        /* the caller's n and handles are not needed (devwm walks ghosts too) */
    struct ui_window *fw = devwm_focused(), *w;
    for (int i = 0; o->n < SESS_WIN_MAX && (w = devwm_win_by_index(i)); i++) {
        struct sess_wrec *r = &o->w[o->n++];
        r->h = devwm_handle(w);
        r->x = w->x; r->y = w->y; r->cw = w->cw; r->ch = w->ch;
        r->rx = w->restore.x; r->ry = w->restore.y; r->rw = w->restore.w; r->rh = w->restore.h;
        r->flags = w->flags;
        r->max = w->maximized; r->min = w->minimized; r->focused = w == fw;
        r->ghost = w->ghost; r->closing = w->closing;
        r->z = devwm_z(w); r->top = devwm_top(w);
        r->seq = w->seq;
        const struct ui_app_rec *a = w->app_tag > 0 ? ui_app_get(w->app_tag - 1) : 0;
        if (a && a->app.id) strlcpy(r->app, a->app.id, sizeof r->app);
        strlcpy(r->title, w->title, sizeof r->title);
    }
    int e = ucopy_out(li->mm, li->arg, o, sizeof *o, 1) ? -EFAULT : 0;
    kmfree(o);
    return e;
}

static const struct vfs_node_ops sc_ops = { .read = sc_read, .write = sc_write, .poll = sc_poll, .close = sc_close,
                                            .ioctl = sc_ioctl, .open_priv = sc_open };

/* ------------------------------------------------------------ start-up */
/* the app a process belongs to (/dev/applog's lines: devctl.c) */
int session_app_name(int pid, char *b, int cap)
{
    kspin_lock(&lk);
    struct kp *p = kp_of(pid);
    if (p) strlcpy(b, p->id, (size_t)cap);
    kspin_unlock(&lk);
    return p != 0;
}

/* every instance of desktop.ko (desk_mod.c): what is this instance's own.  crashed: the one before
 * crashed, and a lock its call held is free */
void session_init(int crashed)
{
    if (crashed) { memset(&lk, 0, sizeof lk); sr_scan_busy = 0; }
    vfs_synth_node(SESSCTL_PATH, S_IFCHR | 0600, (10u << 8) | 221, &sc_ops, 0);
    session_dev_init();
    devshell_init();             /* /dev/shell, /dev/fb, /dev/input, /dev/wm */
    kloop_add("session", sr_poll, 0);
}

/* once, when the desktop starts (kdisp.c) */
void session_start(void)
{
    static const struct svc_def d = {
        "dv-session", "session", SESS_DAEMON, SESS_DAEMON_PREV, "--daemon", "pkg-session",
        "apps start without restarts in place, crash recovery or session saving", "session.daemon", "/dev/kmsg", 0 };
    if (!rq) rq = kmalloc(RQ);
    vfs_mkdir_p("/run/user/1000", 0700);
    vfs_mkdir_p("/run/user/0", 0700);
    ui_app_scan_manifests();
    if (!dsvc) dsvc = svc_add(&d);
    klog(KLOG_INFO, "session: ready (the session manager is dv-session)");
}
