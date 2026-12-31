/* dv_session.c -- dv-session, the session manager (moved out
 * of the kernel; package pkg-session).
 *
 * What runs: an instance per app process, the windows the session knows
 * (program apps' toplevels by key), the restarts in progress, the crash
 * history and the session record.  The kernel's half (kernel/addons/desk/sessrelay.c)
 * spawns the processes asked for here, reports their ends, carries the
 * transports' clients (Wayland through dv-compositor, pixel clients through
 * /dev/dvsession) both ways, claims a ghost for a new toplevel from the keys
 * made claimable here, keeps the fd store, and works the compositor's
 * windows.  The link is /dev/dvsessctl (kernel/sessctl.h).
 *
 * A restart (update, crash, rollback, Reopen, restore) is a group: the app's
 * windows become ghosts, the old process is ended (prepare -> ready or 2 s
 * -> SIGTERM -> 2 s -> SIGKILL), the new one starts with DV_RESTORE = the
 * ghosts' keys, and each toplevel it creates with one of those keys takes
 * the ghost's window.  The group ends when every ghost is claimed (or 10 s
 * after the launch: the rest become "did not come back").
 *
 * Also, once the desktop is up: session.restore= (bring a record back), the
 * boot jobs (/usr/share/devios/boot-jobs.d/<name>: one command line each,
 * run once per boot, or when the package that brings it is installed).  The same program is the `app`, `dv-open` and `xdg-open`
 * commands ("#!/usr/bin/dv-session" stubs): they talk to the daemon on
 * /run/dv-session.sock.
 *
 * It runs as `dv-session --daemon`, started and restarted by the kernel
 * (svc.c); its log lines go to the kernel log as they are.  A restarted
 * dv-session gets the processes, clients and toplevels back from the kernel;
 * restart groups in progress are lost. */
#include "../login/simple.h"
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "vfs.h"
#include "sound.h"
#include "dvsys.h"
#include "devwm.h"
#include "sessctl.h"
#include "../login/accounts.h"     /* the account on the screen: HOME, USER, DV_SCALE */
#include "../login/login_auth.h"   /* LA_WAIT */
#include "lxlook.h"                 /* the desktop's dark for the Linux programs */

/* as session.h / ui.h / ui_priv.h */
#define SESS_INST_WINDOW 0
#define SESS_INST_SINGLE 1
#define SESS_INST_MULTI  2
#define SESS_RESTORE_STATE    0
#define SESS_RESTORE_RELAUNCH 1
#define SESS_RESTORE_NONE     2
#define SESS_WHY_UPDATE    1
#define SESS_WHY_CORESWAP  2
#define SESS_WHY_LOGOUT    3
#define SESS_WHY_RESTART   4
#define WM_GHOST_UPDATING    1
#define WM_GHOST_RESTARTING  2
#define WM_GHOST_PLACEHOLDER 3
#define UI_ICON_INFO     17
#define UI_ICON_WARNING  18
#define UI_WIN_DIALOG      0x02
#define UI_WIN_FULLSCREEN  0x20
#define UI_WIN_NO_TASKBAR  0x40
#define SIGKILL 9
#define SIGTERM 15

#define INST_MAX  32
#define SWIN_MAX  64
#define GRP_MAX   16
#define CLIENT_MAX 64
#define STAT_MAX  32
#define KEYS_MAX  16
#define MAN_MAX   96
#define SPW_MAX   64
#define CONN_MAX  8

#define SESS_DIR      "/var/lib/devios/session"
#define SESS_FILE     "/var/lib/devios/session.json"
#define APPS_DIR      "/usr/share/applications"
#define JOBS_DIR      "/usr/share/devios/boot-jobs.d"
#define BOOT_MARK     "/tmp/.dv-session-boot"
#include "settle.h"          /* bootsettle: the boot settles before the desktop (ST, st_*) */

/* instance states */
#define I_RUNNING   1
#define I_PREPARING 2      /* prepare sent, waiting for ready (2 s) */
#define I_ENDING    3      /* SIGTERM sent (SIGKILL after 2 s) */

/* why a group restarts */
#define G_UPDATE   1
#define G_CRASH    2
#define G_ROLLBACK 3
#define G_REOPEN   4
#define G_RESTORE  5
#define G_RESTART  6
#define G_CORESWAP 7

struct man { int used, instance, restore, nodisplay, windowless, openvia; char id[48], name[64], exec[256]; };   /* windowless: X-DeviOS-Windowless, it may run with none; openvia: X-DeviOS-OpenVia=firefox (ff_launch) */

struct inst {
    int used;
    char id[48];
    int pid;
    int uid;                      /* the account that opened it (0: none: the desktop, a job, one the kernel started) */
    char version[24];
    int state;
    uint32_t serial;
    uint64_t t_launch, t_state;
    int ended_by_us;              /* we (or the kernel's end-all) sent SIGTERM/SIGKILL: its signal is not a crash */
    int group;                    /* the restart group it is being restarted in, -1 */
    int prepare_why;              /* SESS_WHY_* while preparing for the whole session */
    int ready;                    /* answered ready (prepare_all) */
    int client;                   /* the kernel's client id, 0 */
    int mapped;                   /* opened (or claimed) a window */
    int nr_said;                  /* "not responding" said */
    int spoke;                    /* it named itself with dv_session_v1 (DeviOS's toolkit): only such a program is said to have no window */
    int nowin;                    /* restarted for an update when it had no window: none is waited for (DeviBuilder's keeper for the hub's tasks) */
};

struct swin {
    int used;
    char key[64];
    char app[48];
    int inst;                     /* -1: no live instance (a ghost) */
    uint32_t win;                 /* the compositor's window handle */
    uint32_t ghost_tok;           /* a placeholder window being opened (CQ_GHOST), 0 */
    int ghost;                    /* WM_GHOST_* we made it, 0 */
    uint32_t toplevel;
    int client;
    int group;                    /* -1, or the group whose new instance must claim it */
    int claim_pending;            /* claimed by key; the first frame crossfades */
};

struct group {
    int used;
    char id[48];
    int why;
    char from[24], to[24];
    uint64_t t0;                  /* the restart began */
    uint64_t relaunch_at;         /* 0: waiting for the old process to end */
    uint64_t t_launch;            /* the new process started (0: not yet) */
    int pid;                      /* the new process */
    int spawning;                 /* asked the kernel, waiting for SE_SPAWNED */
    int nwin, nclaimed;
    int gave_up;                  /* 10 s passed: placeholders shown */
    int offer;                    /* the crash-loop offer is up */
    uint32_t rb_tok;              /* waiting for the rollback's answer */
};

struct client { int used; uint32_t id; int pid; int inst; char app[48]; };

struct appstat {
    int used;
    char id[48];
    uint64_t crash_t[8];
    int ncrash;
    int next_key;
    char last_restart[160];       /* the last `app: restart` line (for the `app` command) */
};

/* spawns asked for, waiting for SE_SPAWNED */
struct spw { int used; uint32_t token; char id[48]; char keys[KEYS_MAX * 64]; int group; int job; };

static struct man mans[MAN_MAX];
static struct inst insts[INST_MAX];
static struct swin swins[SWIN_MAX];
static struct group groups[GRP_MAX];
static struct client clients[CLIENT_MAX];
static struct appstat stats[STAT_MAX];
static struct spw spws[SPW_MAX];
static uint32_t next_serial = 1, next_tok = 1;
static int crash_max = 3;
static int crash_window_ms = 600000;
static int hold_ms;               /* session.ghost_hold_ms: keep ghosts up a while (screenshots) */
static uint64_t save_due;
static uint32_t geo_hash;
static int last_saved_apps = -1, last_saved_wins = -1;
static int kfd = -1;
static int desk_up, wl_up, desk_done;
static uint64_t desk_t;
static int pend_sent = -1;

static void save_soon(void) { if (!save_due) save_due = clock_ms() + 1000; }
static void session_offer_choice(int g, int button);
static int session_launch(const char *id, const char *arg);
static int acct_cur_uid(void);
static int system_app(const char *id);
struct inst;
static void begin_end(struct inst *I, const char *reason);

/* ------------------------------------------------------------------ the kernel */
static void wr32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

static void ksend2(uint32_t op, const void *a, uint32_t alen, const void *b, uint32_t blen)
{
    if (kfd < 0) return;
    uint32_t n = 8 + alen + blen;
    uint8_t stack[1024], *m = n <= sizeof stack ? stack : kmalloc(n);
    if (!m) return;
    wr32(m, op);
    wr32(m + 4, alen + blen);
    if (alen) memcpy(m + 8, a, alen);
    if (blen) memcpy(m + 8 + alen, b, blen);
    dv_write(kfd, m, n);
    if (m != stack) kmfree(m);
}
static void ksend(uint32_t op, const void *a, uint32_t alen) { ksend2(op, a, alen, 0, 0); }

static void k_wop(uint32_t h, uint32_t op, int a, int b, const char *text, const char *const *btn, int nbtn)
{
    struct wm_wop o;
    memset(&o, 0, sizeof o);
    o.h = h; o.op = op; o.a = a; o.b = b;
    if (text) strlcpy(o.text, text, sizeof o.text);
    for (int i = 0; i < nbtn && i < 2; i++) strlcpy(o.btn[i], btn[i], sizeof o.btn[i]);
    ksend(CQ_WOP, &o, sizeof o);
}
static void win_close(uint32_t h) { if (h) k_wop(h, WMW_CLOSE, 0, 0, 0, 0, 0); }
static void win_focus(uint32_t h) { if (h) k_wop(h, WMW_FOCUS, 0, 0, 0, 0, 0); }

static void k_kill(int pid, int sig) { int32_t b[2] = { pid, sig }; ksend(CQ_KILL, b, sizeof b); }

static void k_clop(int client, uint32_t op, uint32_t top, int a, int b, const char *s)
{
    struct cq_clop o;
    memset(&o, 0, sizeof o);
    o.client = (uint32_t)client; o.op = op; o.top = top; o.a = a; o.b = b;
    if (s) strlcpy(o.s, s, sizeof o.s);
    ksend(CQ_CLOP, &o, sizeof o);
}

static void k_claim(int add, uint32_t h, const char *key, const char *app)
{
    struct cq_claim c;
    memset(&c, 0, sizeof c);
    c.add = (uint32_t)add; c.handle = h;
    strlcpy(c.key, key, sizeof c.key);
    strlcpy(c.app, app, sizeof c.app);
    ksend(CQ_CLAIM, &c, sizeof c);
}

static void notify(const char *title, const char *body, int icon)
{
    struct cq_notify n;
    memset(&n, 0, sizeof n);
    strlcpy(n.title, title, sizeof n.title);
    strlcpy(n.body, body, sizeof n.body);
    n.icon = icon;
    ksend(CQ_NOTIFY, &n, sizeof n);
}

/* the compositor's windows (devwm's mirror), fetched at most every 20 ms */
static struct sess_wins W;
static uint64_t w_at;
static void wins_get(int now_too)
{
    uint64_t now = clock_ms();
    if (!now_too && w_at && now - w_at < 20) return;
    w_at = now;
    W.n = 0;
    if (dv_syscall(16, kfd, SESSIO_WINS, (long)&W, 0, 0, 0) < 0) W.n = 0;
}
static struct sess_wrec *wrec(uint32_t h)
{
    if (!h) return 0;
    for (int pass = 0; pass < 2; pass++) {
        wins_get(pass);                     /* a window newer than the copy: fetch again before saying it is gone */
        for (uint32_t i = 0; i < W.n; i++)
            if (W.w[i].h == h) return W.w[i].closing ? 0 : &W.w[i];
    }
    return 0;
}
static int w_exists(uint32_t h) { return wrec(h) != 0; }

/* ------------------------------------------------------------------ the manifests */
static int mf_bool(const char *v) { return !strcmp(v, "true") || !strcmp(v, "1"); }

static void mf_one(const char *id, const char *text)
{
    struct man m;
    memset(&m, 0, sizeof m);
    int group = 0, type_app = 0, hidden = 0;
    for (const char *s = text; *s; ) {
        const char *e = s;
        while (*e && *e != '\n') e++;
        char line[512];
        size_t l = (size_t)(e - s) < sizeof line - 1 ? (size_t)(e - s) : sizeof line - 1;
        memcpy(line, s, l);
        line[l] = 0;
        s = *e ? e + 1 : e;
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (!*p || *p == '#') continue;
        if (*p == '[') { group = !strncmp(p, "[Desktop Entry]", 15); continue; }
        char *eq = strchr(p, '=');
        if (!group || !eq) continue;
        char *ke = eq;
        while (ke > p && (ke[-1] == ' ' || ke[-1] == '\t')) ke--;
        *ke = 0;
        char *v = eq + 1;
        while (*v == ' ' || *v == '\t') v++;
        for (char *q = v; *q; q++) if (*q == '#' && q > v && (q[-1] == ' ' || q[-1] == '\t')) { *q = 0; break; }
        size_t vl = strlen(v);
        while (vl && (v[vl - 1] == ' ' || v[vl - 1] == '\t' || v[vl - 1] == '\r')) v[--vl] = 0;
        if (strchr(p, '[')) continue;
        if (!strcmp(p, "Type")) type_app = !strcmp(v, "Application");
        else if (!strcmp(p, "Name")) strlcpy(m.name, v, sizeof m.name);
        else if (!strcmp(p, "Exec")) strlcpy(m.exec, v, sizeof m.exec);
        else if (!strcmp(p, "NoDisplay")) m.nodisplay = mf_bool(v);
        else if (!strcmp(p, "X-DeviOS-Windowless")) m.windowless = mf_bool(v);
        else if (!strcmp(p, "X-DeviOS-OpenVia")) m.openvia = !strcmp(v, "firefox");
        else if (!strcmp(p, "Hidden")) hidden = mf_bool(v);
        else if (!strcmp(p, "X-DeviOS-Instance"))
            m.instance = !strcmp(v, "single") ? SESS_INST_SINGLE : !strcmp(v, "multi") ? SESS_INST_MULTI : SESS_INST_WINDOW;
        else if (!strcmp(p, "X-DeviOS-Restore"))
            m.restore = !strcmp(v, "relaunch") ? SESS_RESTORE_RELAUNCH : !strcmp(v, "none") ? SESS_RESTORE_NONE : SESS_RESTORE_STATE;
    }
    if (!type_app || !m.name[0] || !m.exec[0] || hidden) return;
    for (int i = 0; i < MAN_MAX; i++)
        if (!mans[i].used) {
            m.used = 1;
            strlcpy(m.id, id, sizeof m.id);
            mans[i] = m;
            return;
        }
}

static void scan_manifests(void)
{
    memset(mans, 0, sizeof mans);
    int err;
    vfs_file *d = vfs_open(APPS_DIR, O_RDONLY, 0, &err);
    if (!d) return;
    struct vfs_dirent de;
    int n = 0;
    while (vfs_readdir(d, &de) > 0) {
        size_t l = strlen(de.name);
        if (l <= 8 || strcmp(de.name + l - 8, ".desktop") || l - 8 >= 48) continue;
        char id[48], path[160];
        memcpy(id, de.name, l - 8);
        id[l - 8] = 0;
        ksnprintf(path, sizeof path, "%s/%s", APPS_DIR, de.name);
        void *data;
        size_t len;
        if (vfs_read_all(path, &data, &len, 64 * 1024)) continue;
        mf_one(id, data);
        kmfree(data);
        n++;
    }
    vfs_close(d);
}

static const struct man *man_of(const char *id)
{
    for (int i = 0; i < MAN_MAX; i++) if (mans[i].used && !strcmp(mans[i].id, id)) return &mans[i];
    return 0;
}

/* ------------------------------------------------------------------ helpers */
static const char *app_name(const char *id)
{
    const struct man *a = man_of(id);
    return a && a->name[0] ? a->name : id;
}

static struct appstat *stat_of(const char *id)
{
    struct appstat *fr = 0;
    for (int i = 0; i < STAT_MAX; i++) {
        if (stats[i].used && !strcmp(stats[i].id, id)) return &stats[i];
        if (!stats[i].used && !fr) fr = &stats[i];
    }
    if (!fr) fr = &stats[0];
    memset(fr, 0, sizeof *fr);
    fr->used = 1;
    fr->next_key = 1;
    strlcpy(fr->id, id, sizeof fr->id);
    return fr;
}

/* the package version of app id: /var/lib/dvpkg/installed/app-<id>.json "version" */
static void app_version(const char *id, char *out, size_t cap)
{
    char path[128];
    void *data;
    size_t len;
    strlcpy(out, "-", cap);
    ksnprintf(path, sizeof path, "/var/lib/dvpkg/installed/app-%s.json", id);
    if (vfs_read_all(path, &data, &len, 64 * 1024)) return;
    const char *p = strstr(data, "\"version\"");
    if (p && (p = strchr(p + 9, ':'))) {
        while (*++p == ' ') { }
        if (*p == '"') {
            p++;
            size_t n = 0;
            while (p[n] && p[n] != '"' && n + 1 < cap) n++;
            memcpy(out, p, n);
            out[n] = 0;
        }
    }
    kmfree(data);
}

static int key_n(const char *key)
{
    const char *s = strrchr(key, '/');
    return s ? (int)kstrtoul(s + 1, 0, 10) : 0;
}

static struct swin *swin_by_key(const char *key)
{
    for (int i = 0; i < SWIN_MAX; i++) if (swins[i].used && !strcmp(swins[i].key, key)) return &swins[i];
    return 0;
}

static struct swin *swin_by_top(int client, uint32_t top)
{
    for (int i = 0; i < SWIN_MAX; i++)
        if (swins[i].used && swins[i].client == client && swins[i].toplevel == top) return &swins[i];
    return 0;
}

static struct swin *swin_new(const char *app, const char *key)
{
    for (int i = 0; i < SWIN_MAX; i++)
        if (!swins[i].used) {
            memset(&swins[i], 0, sizeof swins[i]);
            swins[i].used = 1;
            swins[i].inst = -1;
            swins[i].group = -1;
            strlcpy(swins[i].app, app, sizeof swins[i].app);
            strlcpy(swins[i].key, key, sizeof swins[i].key);
            struct appstat *st = stat_of(app);
            if (key_n(key) >= st->next_key) st->next_key = key_n(key) + 1;
            return &swins[i];
        }
    return 0;
}

static void swin_free(struct swin *s)
{
    if (s->ghost == WM_GHOST_UPDATING || s->ghost == WM_GHOST_RESTARTING) k_claim(0, s->win, s->key, s->app);
    s->used = 0;
}

static void new_key(const char *app, char *out, size_t cap)
{
    struct appstat *st = stat_of(app);
    for (;;) {
        ksnprintf(out, cap, "%s/%d", app, st->next_key++);
        if (!swin_by_key(out)) return;
    }
}

/* the window becomes a ghost of kind (claimable by key for the updating and restarting kinds) */
static void ghost_set(struct swin *s, int kind)
{
    s->ghost = kind;
    if (s->ghost_tok) return;                       /* opened as a ghost: the kernel did it */
    k_wop(s->win, WMW_GHOST, kind, 0, 0, 0, 0);
    if (kind == WM_GHOST_UPDATING || kind == WM_GHOST_RESTARTING) k_claim(1, s->win, s->key, s->app);
}

static void placeholder(struct swin *s, const char *text, const char *const *btns, int n, uint32_t token)
{
    k_claim(0, s->win, s->key, s->app);
    s->ghost = WM_GHOST_PLACEHOLDER;
    k_wop(s->win, WMW_PLACEHOLD, n, (int)token, text, btns, n);
}

static int inst_of_pid(int pid)
{
    for (int i = 0; i < INST_MAX; i++) if (insts[i].used && insts[i].pid == pid) return i;
    return -1;
}

static struct client *client_of(int id)
{
    for (int i = 0; i < CLIENT_MAX; i++) if (clients[i].used && (int)clients[i].id == id) return &clients[i];
    return 0;
}

static int group_of(const char *id)
{
    for (int i = 0; i < GRP_MAX; i++) if (groups[i].used && !strcmp(groups[i].id, id)) return i;
    return -1;
}

static int group_new(const char *id, int why, const char *from, const char *to)
{
    int g = group_of(id);
    if (g < 0)
        for (int i = 0; i < GRP_MAX; i++) if (!groups[i].used) { g = i; break; }
    if (g < 0) return -1;
    struct group *G = &groups[g];
    int keep_offer = G->used ? G->offer : 0;
    memset(G, 0, sizeof *G);
    G->used = 1;
    strlcpy(G->id, id, sizeof G->id);
    G->why = why;
    strlcpy(G->from, from ? from : "-", sizeof G->from);
    strlcpy(G->to, to ? to : "-", sizeof G->to);
    G->t0 = clock_ms();
    G->offer = keep_offer;
    return g;
}

static void group_free(int g)
{
    for (int i = 0; i < SWIN_MAX; i++) if (swins[i].used && swins[i].group == g) swins[i].group = -1;
    for (int i = 0; i < INST_MAX; i++) if (insts[i].used && insts[i].group == g) insts[i].group = -1;
    memset(&groups[g], 0, sizeof groups[g]);
}

static const char *why_word(int why)
{
    switch (why) {
    case G_UPDATE: return "update";
    case G_CRASH: return "crash";
    case G_ROLLBACK: return "rollback";
    case G_REOPEN: return "reopen";
    case G_RESTORE: return "restore";
    case G_CORESWAP: return "core-swap";
    default: return "restart";
    }
}

static struct inst *inst_new(int pid, const char *id, int group)
{
    for (int i = 0; i < INST_MAX; i++)
        if (!insts[i].used) {
            struct inst *I = &insts[i];
            memset(I, 0, sizeof *I);
            I->used = 1;
            strlcpy(I->id, id, sizeof I->id);
            I->pid = pid;
            I->state = I_RUNNING;
            I->t_launch = I->t_state = clock_ms();
            I->group = group;
            I->nowin = group >= 0 && group < GRP_MAX && groups[group].used && !groups[group].nwin;
            I->uid = 0;                                 /* spawned() gives it its account: a program an account opened */
            app_version(id, I->version, sizeof I->version);
            for (int k = 0; k < CLIENT_MAX; k++)       /* a client that came first */
                if (clients[k].used && clients[k].pid == pid) { clients[k].inst = i; I->client = (int)clients[k].id; I->spoke = 1; }
            return I;
        }
    return 0;
}

/* ------------------------------------------------------------------ launching */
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
        if (o == start && field) continue;                 /* %U with no argument: no word */
        if (o + 1 >= cap) return -E2BIG;
        buf[o++] = 0;
        argv[n++] = buf + start;
    }
    argv[n] = 0;
    return n ? n : -ENOENT;
}

static int session_is_program(const char *id)
{
    const struct man *a = man_of(id);
    if (!a || !strncmp(a->exec, "builtin:", 8)) return 0;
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

/* ask the kernel to start argv (NULL-ended) for app id; SE_SPAWNED answers */
static int k_spawn(const char *id, char **argv, char **envp, const char *keys, int group, int job)
{
    struct spw *w = 0;
    for (int i = 0; i < SPW_MAX; i++) if (!spws[i].used) { w = &spws[i]; break; }
    if (!w) return -EAGAIN;
    uint8_t b[4096];
    struct cq_spawn s;
    memset(&s, 0, sizeof s);
    s.token = next_tok++;
    strlcpy(s.id, id, sizeof s.id);
    strlcpy(s.cwd, "/home/user", sizeof s.cwd);
    size_t o = 0;
    for (int pass = 0; pass < 2; pass++) {
        char **v = pass ? envp : argv;
        for (int i = 0; v[i]; i++) {
            size_t l = strlen(v[i]) + 1;
            if (o + l + 2 > sizeof b) return -E2BIG;
            memcpy(b + o, v[i], l);
            o += l;
        }
        b[o++] = 0;
    }
    memset(w, 0, sizeof *w);
    w->used = 1;
    w->token = s.token;
    strlcpy(w->id, id, sizeof w->id);
    strlcpy(w->keys, keys ? keys : "", sizeof w->keys);
    w->group = group;
    w->job = job;
    ksend2(CQ_SPAWN, &s, sizeof s, b, (uint32_t)o);
    return 0;
}

/* ------------------------------------------------------------------ the accounts (docs/accounts.md)
 * dv-compositor writes the account on the screen (/run/devios/account) and the ones signed in (/run/devios/sessions).
 * A program starts with its account's HOME, USER and DV_SCALE; when an account signs out, its programs end. */
static struct acct sa;
static int sa_ok;
static uint64_t sa_t;
static void acct_look(int force)
{
    uint64_t now = clock_ms();
    if (!force && now - sa_t < 400) return;
    sa_t = now;
    sa_ok = !acct_current(&sa);
}
static int acct_cur_uid(void) { acct_look(0); return sa_ok ? sa.uid : 0; }

/* the desktop itself and the computer's own jobs belong to no account: a sign-out never ends them (the
 * compositor and dv-shell serve every session; without dv-shell the kernel shows its rescue screen) */
static int system_app(const char *id)
{
    return !strcmp(id, "dvcomp") || !strcmp(id, "dvshell") || !strcmp(id, "dvsession") || !strncmp(id, "boot-", 5);
}

static void signed_out_look(void)
{
    static uint64_t t;
    uint64_t now = clock_ms();
    if (now - t < 500) return;
    t = now;
    void *d = 0;
    size_t n = 0;
    int in[ACCT_MAX], nin = 0;
    if (vfs_read_all(ACCT_RUNDIR "/sessions", &d, &n, 4096) || !d) return;      /* no accounts' sessions yet */
    for (char *p = d; *p && nin < ACCT_MAX; ) {
        char *e;
        long u = kstrtol(p, &e, 10);
        if (e == p) break;
        in[nin++] = (int)u;
        p = e;
        while (*p == '\n' || *p == ' ') p++;
    }
    kmfree(d);
    for (int i = 0; i < INST_MAX; i++) {
        struct inst *I = &insts[i];
        if (!I->used || !I->uid || I->state != I_RUNNING || system_app(I->id)) continue;
        int still = 0;
        for (int k = 0; k < nin; k++) still |= in[k] == I->uid;
        if (still) continue;
        klog(KLOG_INFO, "session: %s pid %d ends: its account signed out", I->id, I->pid);
        begin_end(I, "signed out");
    }
}

/* start a process for app id; keys: DV_RESTORE (0 = a fresh start) */
static int spawn(const char *id, const char *arg, const char *keys, int group)
{
    const struct man *a = man_of(id);
    if (!a) return -ENOENT;
    char buf[1536], *argv[24];                            /* a web address may have 900 characters */
    int n = exec_argv(a->exec, arg, buf, sizeof buf, argv, 24);
    if (n < 1) return n;
    char e_id[64], e_restore[KEYS_MAX * 64 + 16];
    ksnprintf(e_id, sizeof e_id, "DV_APP_ID=%s", id);
    char *envp[14], e_home[ACCT_HOME + 8], e_user[ACCT_NAME + 8], e_scale[24];
    int k = 0;
    acct_look(1);
    envp[k++] = "PATH=/usr/bin:/bin";
    if (sa_ok) {
        ksnprintf(e_home, sizeof e_home, "HOME=%s", sa.home);
        ksnprintf(e_user, sizeof e_user, "USER=%s", sa.name);
        ksnprintf(e_scale, sizeof e_scale, "DV_SCALE=%d", sa.scale);
        envp[k++] = e_home;
        envp[k++] = e_user;
        envp[k++] = e_scale;
    } else {
        struct acct all[ACCT_MAX];                        /* nobody signed in: account 1 ("user" with no accounts file) */
        if (acct_has_file() && acct_load(all, ACCT_MAX) > 0) {
            ksnprintf(e_home, sizeof e_home, "HOME=%s", all[0].home);
            ksnprintf(e_user, sizeof e_user, "USER=%s", all[0].name);
            envp[k++] = e_home;
            envp[k++] = e_user;
        } else {
            envp[k++] = "HOME=/home/user";
            envp[k++] = "USER=user";
        }
    }
    envp[k++] = "WAYLAND_DISPLAY=wayland-0";
    envp[k++] = "XDG_RUNTIME_DIR=/run/user/0";
    envp[k++] = "DV_SESSION_DEV=/dev/dvsession";
    envp[k++] = "QT_WAYLAND_DISABLE_WINDOWDECORATION=1";   /* the DeviOS frame is the one title bar */
    if (lx_look_dark()) envp[k++] = LX_GTK_DARK;          /* GTK in the desktop's dark: Firefox, Thunderbird (dv-chrome and the others set their own) */
    envp[k++] = e_id;
    if (keys && *keys) { ksnprintf(e_restore, sizeof e_restore, "DV_RESTORE=%s", keys); envp[k++] = e_restore; }
    envp[k] = 0;
    int slot = -1;
    for (int i = 0; i < INST_MAX; i++) if (!insts[i].used) { slot = i; break; }
    if (slot < 0) return -EAGAIN;
    return k_spawn(id, argv, envp, keys, group, 0);
}

static void spawned(uint32_t token, int pid)
{
    struct spw *w = 0;
    for (int i = 0; i < SPW_MAX; i++) if (spws[i].used && spws[i].token == token) { w = &spws[i]; break; }
    if (!w) return;
    w->used = 0;
    if (w->job) {
        if (pid < 0) klog(KLOG_WARN, "session: boot job %s did not start: %s", w->id, kstrerror(pid));
        else klog(KLOG_INFO, "session: boot job %s runs (pid %d)", w->id, pid);
        st_spawned(w->id, pid, clock_ms());             /* bootsettle */
        return;
    }
    struct group *G = w->group >= 0 && groups[w->group].used ? &groups[w->group] : 0;
    if (G) G->spawning = 0;
    if (pid < 0) {
        klog(KLOG_WARN, "app: launch %s failed: %s", w->id, kstrerror(pid));
        if (G) {
            klog(KLOG_WARN, "app: restart %s failed: %s", G->id, kstrerror(pid));
            G->t_launch = clock_ms() - 10000;               /* straight to "did not come back" */
        } else {
            char b[128];
            ksnprintf(b, sizeof b, "%s could not start: %s.", app_name(w->id), kstrerror(pid));
            notify("Can't open the app", b, UI_ICON_WARNING);
        }
        return;
    }
    int ii = inst_of_pid(pid);
    if (ii < 0) { struct inst *I = inst_new(pid, w->id, G ? w->group : -1); ii = I ? (int)(I - insts) : -1; }
    if (ii >= 0) insts[ii].uid = system_app(w->id) ? 0 : acct_cur_uid();      /* it ends when that account signs out */
    klog(KLOG_INFO, "app: launch %s pid %d%s%s", w->id, pid, w->keys[0] ? " restore " : "", w->keys);
    if (G) { G->pid = pid; G->t_launch = clock_ms(); }
    save_soon();
}

static struct inst *live_inst(const char *id)
{
    for (int i = 0; i < INST_MAX; i++)
        if (insts[i].used && !strcmp(insts[i].id, id) && insts[i].state == I_RUNNING) return &insts[i];
    return 0;
}

/* ------------------------------------------------------------------ one Firefox (firefox-one)
 * Firefox 162 hands a second start's address to the running one only through D-Bus (nsDBusRemoteServer: it has no X11 or socket
 * remote), and DeviOS has no session bus.  So every link a program opened, and every click on Firefox in the Start menu, started
 * another Firefox on the same profile: two writers of cookies.sqlite (cookies lost), and with real file locks "Firefox is already
 * running".  An app with X-DeviOS-OpenVia=firefox (firefox.desktop, X-DeviOS-Instance=single) is one per account instead: a click
 * raises its window, and a web address goes to the add-on "DeviOS links" in that Firefox (browser/extensions/devios-open@devios.org)
 * through its native messaging host dv-firefox-open (this program: ffopen_main), which listens on ff_sock_path's socket for as
 * long as that Firefox runs.  docs/firefox-alpine.md, "One Firefox" */
#define FF_URL_MAX 4000
/* the socket of the Firefox of the account whose home is `home`: in /run/user/0 (XDG_RUNTIME_DIR of every app, where wayland-0
 * is), named by a hash of the home, so dv-session and the host (which has the HOME dv-session gave Firefox) find the same one */
static void ff_sock_path(const char *home, char *out, size_t cap)
{
    uint64_t h = 0xcbf29ce484222325ull;
    for (const char *q = home; *q; q++) h = (h ^ (uint8_t)*q) * 0x100000001b3ull;
    ksnprintf(out, cap, "/run/user/0/devios-firefox-%08x%08x", (unsigned)(h >> 32), (unsigned)h);
}
/* the HOME spawn gives a program now */
static void session_home(char *out, size_t cap)
{
    acct_look(1);
    if (sa_ok) { strlcpy(out, sa.home, cap); return; }
    struct acct all[ACCT_MAX];
    if (acct_has_file() && acct_load(all, ACCT_MAX) > 0) strlcpy(out, all[0].home, cap);
    else strlcpy(out, "/home/user", cap);
}
/* hand a web address to the running Firefox of the account with that home (its add-on opens a tab).  Never waits: a host that does
 * not take the connection at once (none listens, or it is stuck) is "no".  1: handed over */
static int ff_hand_home(const char *home, const char *url)
{
    size_t l = strlen(url);
    if (l > FF_URL_MAX || (strncasecmp(url, "https://", 8) && strncasecmp(url, "http://", 7))) return 0;
    for (size_t i = 0; i < l; i++) if ((uint8_t)url[i] < 0x20 || url[i] == 0x7f) return 0;
    struct dv_sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.family = DV_AF_UNIX;
    ff_sock_path(home, a.path, sizeof a.path);
    int fd = dv_socket(DV_AF_UNIX, DV_SOCK_STREAM | DV_SOCK_CLOEXEC | DV_SOCK_NONBLOCK, 0);
    if (fd < 0) return 0;
    char b[FF_URL_MAX + 2];
    memcpy(b, url, l);
    b[l] = '\n';
    int ok = dv_connect(fd, &a, sizeof a) == 0 && dv_write(fd, b, l + 1) == (long)(l + 1);
    dv_close(fd);
    return ok;
}
/* the account's running Firefox: its own, else one of no known account (started by Firefox itself, e.g. its restart for an update) */
static struct inst *ff_inst(const char *id)
{
    struct inst *any = 0;
    int uid = acct_cur_uid();
    for (int i = 0; i < INST_MAX; i++) {
        struct inst *I = &insts[i];
        if (!I->used || strcmp(I->id, id) || I->state != I_RUNNING) continue;
        if (I->uid == uid) return I;
        if (!I->uid && !any) any = I;
    }
    return any;
}
static void inst_raise(struct inst *I)
{
    for (int i = 0; i < SWIN_MAX; i++)
        if (swins[i].used && swins[i].inst == (int)(I - insts) && w_exists(swins[i].win)) { win_focus(swins[i].win); break; }
}
/* session_launch for such an app: -EALREADY handled (the running one has the address, or was raised, or the owner was told);
 * 1: none runs for this account, start it as before */
static int ff_launch(const char *id, const char *arg)
{
    struct inst *F = ff_inst(id);
    char home[ACCT_HOME + 8];
    session_home(home, sizeof home);
    int handed = arg && *arg && ff_hand_home(home, arg);
    int starting = 0;
    for (int i = 0; i < SPW_MAX; i++) if (spws[i].used && !spws[i].job && !strcmp(spws[i].id, id)) starting = 1;
    if (!handed && !F && !starting) return 1;
    if (F) inst_raise(F);
    if (!handed && arg && *arg) {
        char b[160];
        int web = !strncasecmp(arg, "https://", 8) || !strncasecmp(arg, "http://", 7);
        if ((starting && !F) || (F && clock_ms() - F->t_launch < 30000))     /* its add-on comes a few seconds after the window */
            ksnprintf(b, sizeof b, "%s is starting: open the link again in a moment.", app_name(id));
        else if (web) ksnprintf(b, sizeof b, "The link could not be handed to it. Close %s and open the link again: from then on links go to it.", app_name(id));
        else ksnprintf(b, sizeof b, "Open the file from its menu (Open File).");
        char t[64];
        ksnprintf(t, sizeof t, "%s is already open", app_name(id));
        notify(t, b, UI_ICON_INFO);
    }
    klog(KLOG_INFO, "app: %s runs%s: %s", id, F ? "" : " (not started by the session)",
         handed ? "a link handed to it" : arg && *arg ? "a link NOT handed to it" : "its window raised");
    return -EALREADY;
}

static int session_launch(const char *id, const char *arg)
{
    const struct man *a = man_of(id);
    if (!a) {
        scan_manifests();                                 /* a manifest that came since */
        if (!(a = man_of(id))) return -ENOENT;
    }
    int g = group_of(id);
    if (g >= 0 && !groups[g].offer) {                     /* restarting: the new instance will be there soon */
        klog(KLOG_INFO, "app: launch %s: it is restarting", id);
        return -EALREADY;
    }
    if (g >= 0 && groups[g].offer) {                      /* the crash-loop offer is up: Reopen */
        session_offer_choice(g, 0);
        return -EALREADY;
    }
    if (a->openvia) {                                     /* firefox-one: one Firefox per account, links handed to it */
        int r = ff_launch(id, arg);
        if (r != 1) return r;
    }
    for (int i = 0; i < SPW_MAX; i++)                     /* asked already, the kernel is starting it */
        if (spws[i].used && !spws[i].job && !strcmp(spws[i].id, id) && a->instance != SESS_INST_MULTI) return -EALREADY;
    struct inst *I = live_inst(id);
    if (I && a->instance != SESS_INST_MULTI && !a->openvia) {     /* firefox-one: another account's Firefox is not this one's */
        if (a->instance == SESS_INST_SINGLE) {               /* raise its window */
            for (int i = 0; i < SWIN_MAX; i++)
                if (swins[i].used && swins[i].inst == (int)(I - insts) && w_exists(swins[i].win)) {
                    win_focus(swins[i].win);
                    break;
                }
        }
        if (I->client && (arg || a->instance == SESS_INST_WINDOW)) k_clop(I->client, CO_OPEN, 0, 0, 0, arg ? arg : "");
        klog(KLOG_INFO, "app: open %s pid %d \"%s\"", id, I->pid, arg ? arg : "");
        return -EALREADY;
    }
    if (!a->nodisplay) { int32_t ev = SOUND_EV_OPEN; ksend(CQ_SOUND, &ev, 4); }   /* not for dv-sound, dv-shell */
    int e = spawn(id, arg, 0, -1);
    if (e < 0) {
        char b[128];
        ksnprintf(b, sizeof b, "%s could not start: %s.", app_name(id), kstrerror(e));
        notify("Can't open the app", b, UI_ICON_WARNING);
        return e;
    }
    return 0;
}

/* ------------------------------------------------------------------ restarts */
static void keys_of_group(int g, char *out, size_t cap)
{
    out[0] = 0;
    int n = 0;
    for (int i = 0; i < SWIN_MAX && n < KEYS_MAX; i++) {
        if (!swins[i].used || swins[i].group != g) continue;
        if (out[0]) strlcat(out, ",", cap);
        strlcat(out, swins[i].key, cap);
        n++;
    }
}

/* ghost the windows of instance ii (ii < 0: the app's windows with no live
 * instance, i.e. placeholders and orphans) and put them in group g */
static int ghost_windows(const char *id, int ii, int g, int kind)
{
    int n = 0;
    for (int i = 0; i < SWIN_MAX; i++) {
        struct swin *s = &swins[i];
        if (!s->used || strcmp(s->app, id) || (!s->ghost_tok && !w_exists(s->win))) continue;
        if (ii >= 0 ? s->inst != ii : s->inst >= 0) continue;
        ghost_set(s, kind);
        klog(KLOG_INFO, "app: ghost \"%s\" %s", s->key, kind == WM_GHOST_UPDATING ? "updating" : "restarting");
        s->group = g;
        s->claim_pending = 0;
        n++;
    }
    if (g >= 0) groups[g].nwin = n;
    return n;
}

static void end_process(struct inst *I, int sig)
{
    I->ended_by_us = 1;
    k_kill(I->pid, sig);
    if (sig == SIGTERM) { I->state = I_ENDING; I->t_state = clock_ms(); }
}

/* the planned part of a restart: prepare, or straight to SIGTERM without a client */
static void begin_end(struct inst *I, const char *reason)
{
    I->prepare_why = 0;
    if (I->client && I->state == I_RUNNING) {
        I->serial = next_serial++;
        I->state = I_PREPARING;
        I->t_state = clock_ms();
        k_clop(I->client, CO_PREPARE, 0, (int)I->serial, 0, reason);
        return;
    }
    if (I->state != I_ENDING) end_process(I, SIGTERM);
}

static int restart_app(const char *id, int why, const char *from, const char *to)
{
    int any = 0;
    for (int i = 0; i < INST_MAX; i++) if (insts[i].used && !strcmp(insts[i].id, id)) any = 1;
    if (!any) return 0;
    char vf[24], vt[24];
    if (!from || !*from) { struct inst *L = live_inst(id); strlcpy(vf, L ? L->version : "-", sizeof vf); from = vf; }
    if (!to || !*to) { app_version(id, vt, sizeof vt); to = vt; }
    int g = group_new(id, why, from, to);
    if (g < 0) return -ENOSPC;
    for (int i = 0; i < INST_MAX; i++) {
        struct inst *I = &insts[i];
        if (!I->used || strcmp(I->id, id)) continue;
        I->group = g;
        ghost_windows(id, i, g, WM_GHOST_UPDATING);
        begin_end(I, "update");
    }
    klog(KLOG_INFO, "app: restarting %s %s -> %s (%s) windows %d", id, groups[g].from, groups[g].to, why_word(why),
         groups[g].nwin);
    return 1;
}

static int session_app_update(const char *app_id, const char *old_ver, const char *new_ver)
{
    scan_manifests();                                   /* a new app's manifest, or Exec= changed */
    if (!app_id || !man_of(app_id)) return -ENOENT;
    char from[24], to[24];
    if (old_ver && *old_ver) strlcpy(from, old_ver, sizeof from);
    else {
        struct inst *I = live_inst(app_id);
        strlcpy(from, I ? I->version : "-", sizeof from);
    }
    if (new_ver && *new_ver) strlcpy(to, new_ver, sizeof to);
    else app_version(app_id, to, sizeof to);
    int r = restart_app(app_id, G_UPDATE, from, to);
    if (r == 0) klog(KLOG_INFO, "app: updated %s %s -> %s (not running)", app_id, from, to);
    return r < 0 ? r : 0;
}

/* before an app package is removed: its processes end (they save their state
 * on prepare) and its windows close */
static void session_app_close(const char *app_id)
{
    int n = 0;
    int g = group_of(app_id);
    if (g >= 0) group_free(g);
    for (int i = 0; i < INST_MAX; i++) {
        struct inst *I = &insts[i];
        if (!I->used || strcmp(I->id, app_id)) continue;
        I->group = -1;
        begin_end(I, "logout");
        n++;
    }
    for (int i = 0; i < SWIN_MAX; i++) {
        struct swin *s = &swins[i];
        if (!s->used || strcmp(s->app, app_id)) continue;
        win_close(s->win);
        swin_free(s);
    }
    klog(KLOG_INFO, "app: close %s: %d processes asked to end", app_id, n);
    save_soon();
}

static int session_app_busy(const char *app_id)
{
    int g = group_of(app_id);
    return g >= 0 && !groups[g].offer;
}

static int session_app_quit(const char *app_id)
{
    int n = 0;
    for (int i = 0; i < SWIN_MAX; i++) {
        struct swin *s = &swins[i];
        if (!s->used || strcmp(s->app, app_id) || !w_exists(s->win)) continue;
        if (s->ghost) { win_close(s->win); continue; }
        if (s->client) { k_clop(s->client, CO_CLOSE, s->toplevel, 0, 0, 0); n++; }
    }
    return n;
}

/* ------------------------------------------------------------------ crash loops */
static int crash_count(struct appstat *st, uint64_t now)
{
    int n = 0;
    for (int i = 0; i < st->ncrash; i++) if (now - st->crash_t[i] <= (uint64_t)crash_window_ms) n++;
    return n;
}

/* placeholder tokens: a group's offer g + 1; a "did not come back" window 0x10000 + swin + 1 */
static void open_ghost_window(struct swin *s, const char *title, int x, int y, int cw, int ch, int max)
{
    struct cq_ghost q;
    memset(&q, 0, sizeof q);
    q.token = next_tok++;
    q.x = x; q.y = y; q.cw = cw; q.ch = ch; q.max = max;
    strlcpy(q.title, title, sizeof q.title);
    strlcpy(q.app, s->app, sizeof q.app);
    s->ghost_tok = q.token;
    s->ghost = WM_GHOST_RESTARTING;
    ksend(CQ_GHOST, &q, sizeof q);
}

static void show_offer(int g)
{
    struct group *G = &groups[g];
    G->offer = 1;
    G->relaunch_at = 0;
    char text[96];
    ksnprintf(text, sizeof text, "%s stopped after a problem", app_name(G->id));
    static const char *const btns[2] = { "Reopen", "Use the previous version" };
    int shown = 0;
    for (int i = 0; i < SWIN_MAX; i++) {
        struct swin *s = &swins[i];
        if (!s->used || s->group != g || (!s->ghost_tok && !w_exists(s->win))) continue;
        if (s->ghost_tok) continue;                       /* placeholder when it opens (ghost_opened) */
        placeholder(s, text, btns, 2, (uint32_t)(g + 1));
        klog(KLOG_INFO, "app: ghost \"%s\" placeholder", s->key);
        shown++;
    }
    if (!shown) {                                       /* crashed before it opened a window */
        char key[64];
        new_key(G->id, key, sizeof key);
        struct swin *s = swin_new(G->id, key);
        if (s) {
            s->group = g;
            open_ghost_window(s, app_name(G->id), -1, -1, 460, 220, 0);   /* -1, -1: centred */
            G->nwin = 1;
        }
    }
    char body[128];
    ksnprintf(body, sizeof body, "%s crashed %d times. Reopen it, or go back to the previous version.",
              app_name(G->id), crash_max);
    notify(text, body, UI_ICON_WARNING);
}

static void offer_continue(int g, int rollback, const char *from, const char *to)
{
    struct group *G = &groups[g];
    char id[48];
    strlcpy(id, G->id, sizeof id);
    if (rollback) {
        klog(KLOG_INFO, "app: rollback %s %s -> %s", id, from, to);
        scan_manifests();
        G->why = G_ROLLBACK;
        strlcpy(G->from, from, sizeof G->from);
        strlcpy(G->to, to, sizeof G->to);
    } else {
        G->why = G_REOPEN;
        char v[24];
        app_version(id, v, sizeof v);
        strlcpy(G->from, v, sizeof G->from);
        strlcpy(G->to, v, sizeof G->to);
    }
    stat_of(id)->ncrash = 0;                             /* a fresh start for the crash count */
    G->offer = 0;
    G->gave_up = 0;
    G->t0 = clock_ms();
    G->t_launch = 0;
    G->nclaimed = 0;
    ghost_windows(id, -1, g, WM_GHOST_RESTARTING);
    G->relaunch_at = clock_ms() + 1;
}

static void session_offer_choice(int g, int button)
{
    if (g < 0 || g >= GRP_MAX || !groups[g].used) return;
    struct group *G = &groups[g];
    if (button == 1) {                                   /* the package manager puts the previous version back */
        if (G->rb_tok) return;
        uint8_t b[4 + 64];
        memset(b, 0, sizeof b);
        G->rb_tok = next_tok++;
        wr32(b, G->rb_tok);
        ksnprintf((char *)b + 4, 64, "app-%s", G->id);
        ksend(CQ_ROLLBACK, b, sizeof b);
        return;
    }
    offer_continue(g, 0, 0, 0);
}

static void rolled(const struct se_rolled *r)
{
    for (int g = 0; g < GRP_MAX; g++) {
        struct group *G = &groups[g];
        if (!G->used || G->rb_tok != r->token) continue;
        G->rb_tok = 0;
        if (r->rc) {
            char b[128];
            ksnprintf(b, sizeof b, "There is no previous version of %s to go back to (%s).", app_name(G->id), kstrerror(r->rc));
            notify("Use the previous version", b, UI_ICON_WARNING);
            klog(KLOG_WARN, "app: rollback %s failed: %s", G->id, kstrerror(r->rc));
            return;
        }
        char from[24], to[24];
        strlcpy(from, r->from, sizeof from);
        strlcpy(to, r->to, sizeof to);
        offer_continue(g, 1, from, to);
        return;
    }
}

static void offer_cb(int g, int button)
{
    if (g < 0 || g >= GRP_MAX || !groups[g].used) return;
    if (button >= 0) { session_offer_choice(g, button); return; }
    int left = 0;                                        /* a placeholder was closed */
    for (int i = 0; i < SWIN_MAX; i++) {
        struct swin *s = &swins[i];
        if (!s->used || s->group != g) continue;
        if (w_exists(s->win)) left++;
        else swin_free(s);
    }
    if (!left) { klog(KLOG_INFO, "app: %s closed after the problem", groups[g].id); group_free(g); }
    save_soon();
}

/* "did not come back": Reopen */
static void reopen_window(int si)
{
    if (si < 0 || si >= SWIN_MAX || !swins[si].used) return;
    struct swin *s = &swins[si];
    /* Reopen: start the app again; the new instance claims this window by its key */
    int g = group_new(s->app, G_REOPEN, "-", "-");
    if (g < 0) return;
    app_version(s->app, groups[g].from, sizeof groups[g].from);
    strlcpy(groups[g].to, groups[g].from, sizeof groups[g].to);
    s->inst = -1;
    s->client = 0;
    s->group = g;
    s->claim_pending = 0;
    ghost_set(s, WM_GHOST_RESTARTING);
    klog(KLOG_INFO, "app: ghost \"%s\" restarting", s->key);
    groups[g].nwin = 1;
    groups[g].relaunch_at = clock_ms() + 1;
}

static void gone_cb(int si, int button)
{
    if (si < 0 || si >= SWIN_MAX || !swins[si].used) return;
    if (button < 0) { swin_free(&swins[si]); save_soon(); return; }
    reopen_window(si);
}

/* a placeholder window the kernel opened for us (CQ_GHOST) */
static void ghost_opened(uint32_t token, uint32_t h)
{
    for (int i = 0; i < SWIN_MAX; i++) {
        struct swin *s = &swins[i];
        if (!s->used || s->ghost_tok != token) continue;
        s->ghost_tok = 0;
        if (!h) { swin_free(s); return; }
        s->win = h;
        int g = s->group;
        if (g >= 0 && groups[g].used && groups[g].offer) {
            char text[96];
            static const char *const btns[2] = { "Reopen", "Use the previous version" };
            ksnprintf(text, sizeof text, "%s stopped after a problem", app_name(groups[g].id));
            placeholder(s, text, btns, 2, (uint32_t)(g + 1));
            klog(KLOG_INFO, "app: ghost \"%s\" placeholder", s->key);
        } else if (s->ghost == WM_GHOST_RESTARTING || s->ghost == WM_GHOST_UPDATING)
            k_claim(1, s->win, s->key, s->app);
        return;
    }
}

/* ------------------------------------------------------------------ the process ended */
static void close_windows_of(int ii)
{
    for (int i = 0; i < SWIN_MAX; i++) {
        struct swin *s = &swins[i];
        if (!s->used || s->inst != ii) continue;
        if (s->group < 0) { win_close(s->win); swin_free(s); }
        else s->inst = -1;
    }
}

static void inst_ended(int ii, int status)
{
    struct inst *I = &insts[ii];
    int sig = (status & 0x7F) && (status & 0x7F) != 0x7F ? status & 0x7F : 0;
    int code = sig ? 128 + sig : (status >> 8) & 0xFF;
    char id[48];
    strlcpy(id, I->id, sizeof id);
    uint64_t now = clock_ms();
    struct client *cl = client_of(I->client);
    if (cl) cl->inst = -1;
    int g = I->group;
    if (g >= 0 && groups[g].used && groups[g].pid != I->pid) {
        /* the old process of a restart is gone: relaunch (after the screenshot hold, if any) */
        klog(KLOG_INFO, "app: %s pid %d ended (status %d) for the %s", id, I->pid, code, why_word(groups[g].why));
        for (int i = 0; i < SWIN_MAX; i++) if (swins[i].used && swins[i].inst == ii) swins[i].inst = -1;
        I->used = 0;
        int others = 0;
        for (int i = 0; i < INST_MAX; i++) if (insts[i].used && insts[i].group == g && insts[i].pid != groups[g].pid) others++;
        if (!others && !groups[g].relaunch_at) groups[g].relaunch_at = now + (uint64_t)hold_ms + 1;
        save_soon();
        return;
    }
    int crashed = sig && !I->ended_by_us;
    if (!crashed) {
        klog(KLOG_INFO, "app: exit %s pid %d status %d", id, I->pid, code);
        close_windows_of(ii);
        I->used = 0;
        if (g >= 0 && groups[g].used && groups[g].pid == I->pid && !groups[g].offer) groups[g].pid = 0;
        save_soon();
        return;
    }
    klog(KLOG_INFO, "app: crash %s status %d", id, code);
    struct appstat *st = stat_of(id);
    if (st->ncrash == 8) { memmove(st->crash_t, st->crash_t + 1, 7 * sizeof st->crash_t[0]); st->ncrash = 7; }
    st->crash_t[st->ncrash++] = now;
    int n = crash_count(st, now);
    const struct man *a = man_of(id);
    int restore = a ? a->restore : SESS_RESTORE_STATE;
    if (g < 0 || !groups[g].used) {
        g = group_new(id, G_CRASH, I->version, I->version);
        if (g < 0) { close_windows_of(ii); I->used = 0; return; }
    } else groups[g].why = G_CRASH;
    groups[g].pid = 0;
    groups[g].t_launch = 0;
    int nwin = 0;
    for (int i = 0; i < SWIN_MAX; i++) {
        struct swin *s = &swins[i];
        if (!s->used || (s->inst != ii && s->group != g) || strcmp(s->app, id)) continue;
        if (s->ghost_tok || w_exists(s->win)) {
            if (s->ghost != WM_GHOST_PLACEHOLDER) ghost_set(s, WM_GHOST_RESTARTING);
            s->group = g;
            s->claim_pending = 0;
            nwin++;
            klog(KLOG_INFO, "app: ghost \"%s\" restarting", s->key);
        }
        s->inst = -1;
    }
    groups[g].nwin = nwin;
    groups[g].nclaimed = 0;
    I->used = 0;
    if (n >= crash_max) {
        klog(KLOG_INFO, "app: crash-loop %s %d crashes in %d s: offering the previous version", id, n,
             (int)((now - st->crash_t[st->ncrash - n]) / 1000));
        show_offer(g);
    } else if (restore == SESS_RESTORE_NONE) {
        for (int i = 0; i < SWIN_MAX; i++)
            if (swins[i].used && swins[i].group == g) { win_close(swins[i].win); swin_free(&swins[i]); }
        group_free(g);
        char b[96];
        ksnprintf(b, sizeof b, "%s quit unexpectedly.", app_name(id));
        notify(app_name(id), b, UI_ICON_WARNING);
    } else {
        groups[g].relaunch_at = now + 1000;              /* 1 s, as the module loader waits */
    }
    save_soon();
}

/* ------------------------------------------------------------------ the poller */
static void group_tick(int g, uint64_t now)
{
    struct group *G = &groups[g];
    if (G->offer) return;
    if (G->relaunch_at && now >= G->relaunch_at && !G->pid && !G->spawning) {
        G->relaunch_at = 0;
        char keys[KEYS_MAX * 64];
        const struct man *a = man_of(G->id);
        keys_of_group(g, keys, sizeof keys);
        /* a "relaunch" app gets its keys too: they are how its windows take the ghosts over (one with no state to bring back says so
         * itself, ui_backend_wl.c).  Without them the old window stayed, empty, beside the new one */
        int e = spawn(G->id, 0, a && a->restore == SESS_RESTORE_NONE ? 0 : keys, g);
        if (e < 0) {
            klog(KLOG_WARN, "app: restart %s failed: %s", G->id, kstrerror(e));
            G->t_launch = now - 10000;                  /* straight to "did not come back" */
        } else G->spawning = 1;
    }
    /* claimed? */
    int left = 0, claimed = 0;
    for (int i = 0; i < SWIN_MAX; i++) {
        struct swin *s = &swins[i];
        if (!s->used || s->group != g) continue;
        if (!s->ghost_tok && !w_exists(s->win)) { swin_free(s); continue; }
        if (s->ghost) left++;
        else claimed++;
    }
    G->nclaimed = claimed;
    if (G->t_launch && !left && !G->gave_up) {
        char line[160];
        ksnprintf(line, sizeof line, "app: restart %s %s -> %s windows %d restored %d in %d ms", G->id, G->from,
                  G->to, G->nwin, claimed, (int)(now - G->t0));
        klog(KLOG_INFO, "%s", line);
        strlcpy(stat_of(G->id)->last_restart, line, sizeof stat_of(G->id)->last_restart);
        group_free(g);
        save_soon();
        return;
    }
    if (G->t_launch && now - G->t_launch >= 10000 && !G->gave_up) {
        G->gave_up = 1;
        char line[160];
        ksnprintf(line, sizeof line, "app: restart %s %s -> %s windows %d restored %d in %d ms", G->id, G->from,
                  G->to, G->nwin, claimed, (int)(now - G->t0));
        klog(KLOG_INFO, "%s", line);
        strlcpy(stat_of(G->id)->last_restart, line, sizeof stat_of(G->id)->last_restart);
        char text[96];
        ksnprintf(text, sizeof text, "%s did not come back", app_name(G->id));
        static const char *const btn[1] = { "Reopen" };
        for (int i = 0; i < SWIN_MAX; i++) {
            struct swin *s = &swins[i];
            if (!s->used || s->group != g || !s->ghost) continue;
            placeholder(s, text, btn, 1, 0x10000u + (uint32_t)i + 1);
            klog(KLOG_INFO, "app: ghost \"%s\" placeholder", s->key);
            s->group = -1;
        }
        group_free(g);
    }
}

static uint32_t geometry_hash(void)
{
    uint32_t h = 2166136261u;
    wins_get(0);
    for (uint32_t i = 0; i < W.n; i++) {
        struct sess_wrec *w = &W.w[i];
        int v[6] = { w->x, w->y, w->cw, w->ch, w->max | w->min << 1, w->focused };
        for (int k = 0; k < 6; k++) { h ^= (uint32_t)v[k]; h *= 16777619u; }
    }
    return h;
}

static void session_save(void);
static int session_pending(void);

static int busy(void)
{
    for (int g = 0; g < GRP_MAX; g++) if (groups[g].used && !groups[g].offer) return 1;
    for (int i = 0; i < INST_MAX; i++) if (insts[i].used && insts[i].state != I_RUNNING) return 1;
    return 0;
}

static int fenced_half(const char *id)                      /* DeviBuilder's window is a program of its own behind the fence, my-devibuilder (docs/keeper.md) */
{
    for (int i = 0; i < INST_MAX; i++) if (insts[i].used && !strncmp(insts[i].id, "my-", 3) && !strcmp(insts[i].id + 3, id)) return 1;
    return 0;
}

/* notresp: a window of a program this instance started counts as its own (Help starts my-devibuilder behind the fence, and that one
 * opens the window): is the process of a mapped instance below I's in /proc/procs ("pid ppid ..." a line)? */
static int child_mapped(const struct inst *I)
{
    int any = 0;
    for (int i = 0; i < INST_MAX && !any; i++) any = insts[i].used && &insts[i] != I && insts[i].mapped && insts[i].pid > 0;
    if (!any) return 0;
    void *d = 0;
    size_t n = 0;
    if (vfs_read_all("/proc/procs", &d, &n, 256 * 1024) || !d) return 0;
    static int pp[2][512];                              /* pid, parent */
    int np = 0;
    for (char *l = d, *end = (char *)d + n; l < end && np < 512; ) {
        char *e = l;
        while (e < end && *e != '\n') e++;
        int v[2] = { 0, 0 }, k = 0;
        for (char *q = l; q < e && k < 2; k++) {
            while (q < e && *q == ' ') q++;
            while (q < e && *q >= '0' && *q <= '9') v[k] = v[k] * 10 + (*q++ - '0');
        }
        if (v[0] > 0) { pp[0][np] = v[0]; pp[1][np] = v[1]; np++; }
        l = e + 1;
    }
    kmfree(d);
    int found = 0;
    for (int i = 0; i < INST_MAX && !found; i++) {
        if (!insts[i].used || &insts[i] == I || !insts[i].mapped || insts[i].pid <= 0) continue;
        int p = insts[i].pid;
        for (int depth = 0; depth < 16 && p > 1 && !found; depth++) {
            int up = 0;
            for (int k = 0; k < np; k++) if (pp[0][k] == p) { up = pp[1][k]; break; }
            if (up == I->pid) found = 1;
            p = up;
        }
    }
    return found;
}

static void poll_fn(void)
{
    static uint64_t last_geo;
    uint64_t now = clock_ms();
    for (int i = 0; i < INST_MAX; i++) {
        struct inst *I = &insts[i];
        if (!I->used) continue;
        if (!I->mapped && fenced_half(I->id)) I->mapped = 1;
        if (I->state == I_PREPARING && now - I->t_state >= 2000) {
            klog(KLOG_INFO, "app: %s pid %d did not answer ready in 2 s", I->id, I->pid);
            I->ready = 1;
            if (I->prepare_why && I->group < 0) I->state = I_RUNNING;
            else end_process(I, SIGTERM);
        } else if (I->state == I_ENDING && now - I->t_state >= 2000 && !I->nr_said) {
            I->nr_said = 1;
            klog(KLOG_INFO, "app: %s pid %d still there 2 s after SIGTERM: SIGKILL", I->id, I->pid);
            end_process(I, SIGKILL);
        } else if (I->state == I_RUNNING && !I->mapped && !I->nr_said && !I->nowin && now - I->t_launch >= 10000 &&
                   I->group < 0 && !(man_of(I->id) && (man_of(I->id)->nodisplay || man_of(I->id)->windowless))) {   /* NoDisplay = no window; X-DeviOS-Windowless: may have none */
            /* notresp: only DeviOS's own programs tell this session that they have a window.  Firefox, Chrome, Discord or any other
             * Wayland program never does (and behind the fence its windows come from another process than the one started here),
             * so after 10 s every one of them was "Not responding" while it worked.  Such a program is never called that here:
             * dv-compositor says it, when it does not answer the ping after a click or key (wl_tasks.h).  Nor is a program that a
             * window of its own child stands for. */
            if (!I->spoke || child_mapped(I)) { I->mapped = 1; continue; }
            I->nr_said = 1;
            klog(KLOG_INFO, "app: %s pid %d not responding (no window in 10 s)", I->id, I->pid);
            char b[96];
            ksnprintf(b, sizeof b, "%s has not opened a window yet.", app_name(I->id));
            notify("Not responding", b, UI_ICON_WARNING);
        }
    }
    for (int g = 0; g < GRP_MAX; g++) if (groups[g].used) group_tick(g, now);
    signed_out_look();
    if (now - last_geo >= 500) {
        last_geo = now;
        uint32_t h = geometry_hash();
        if (h != geo_hash) { geo_hash = h; save_soon(); }
    }
    /* not before the desktop is up: session.restore= reads the record first */
    if (save_due && now >= save_due && desk_done) { save_due = 0; session_save(); }
    int p = session_pending();
    if (p != pend_sent) { pend_sent = p; int32_t v = p; ksend(CQ_PENDING, &v, 4); }
}

/* ------------------------------------------------------------------ the kernel's events about clients */
static void ev_client(const struct se_client *e)
{
    struct client *c = client_of((int)e->client);
    for (int i = 0; i < CLIENT_MAX && !c; i++) if (!clients[i].used) c = &clients[i];
    if (!c) return;
    memset(c, 0, sizeof *c);
    c->used = 1;
    c->id = e->client;
    c->pid = e->pid;
    strlcpy(c->app, e->app, sizeof c->app);
    int ii = inst_of_pid(e->pid);
    if (ii < 0) {                                        /* SE_PROC comes first; an old kernel's adoption */
        struct inst *I = inst_new(e->pid, e->app, group_of(e->app));
        ii = I ? (int)(I - insts) : -1;
    }
    c->inst = ii;
    if (ii >= 0) { insts[ii].client = (int)c->id; insts[ii].spoke = 1; }
}

static void ev_clgone(int id)
{
    struct client *c = client_of(id);
    if (!c) return;
    if (c->inst >= 0 && insts[c->inst].used && insts[c->inst].client == id) insts[c->inst].client = 0;
    /* the windows stay as they are: the process's end ghosts them (crash) or closes them (exit) */
    for (int i = 0; i < SWIN_MAX; i++)
        if (swins[i].used && swins[i].client == id) { swins[i].client = 0; swins[i].claim_pending = 0; }
    c->used = 0;
}

static void ev_top(const struct se_top *e)
{
    struct client *c = client_of((int)e->client);
    if (!c) return;
    if (e->claimed) {                                    /* the kernel gave it the ghost */
        struct swin *s = swin_by_key(e->key);
        if (!s) return;
        s->inst = c->inst;
        s->client = (int)c->id;
        s->toplevel = e->top;
        s->claim_pending = 1;
        if (c->inst >= 0) insts[c->inst].mapped = 1;
        return;
    }
    char k[64];
    const char *key = e->key;
    size_t al = strlen(c->app);
    if (key[0] && !swin_by_key(key) && !strncmp(key, c->app, al) && key[al] == '/')
        strlcpy(k, key, sizeof k);                        /* a restored key with no ghost (cold restore) */
    else
        new_key(c->app, k, sizeof k);
    struct swin *s = swin_new(c->app, k);
    if (!s) return;
    s->inst = c->inst;
    s->client = (int)c->id;
    s->toplevel = e->top;
    k_clop(s->client, CO_ASSIGN, e->top, 0, 0, k);
}

static void ev_toprec(const struct se_top *e)             /* replay after a restart of dv-session */
{
    struct client *c = client_of((int)e->client);
    if (!c || !e->key[0]) return;
    struct swin *s = swin_by_key(e->key);
    if (!s) s = swin_new(c->app, e->key);
    if (!s) return;
    s->inst = c->inst;
    s->client = (int)c->id;
    s->toplevel = e->top;
    s->win = e->handle;
    if (c->inst >= 0 && e->handle) insts[c->inst].mapped = 1;
}

static void ev_mapped(const struct se_top *e)
{
    struct swin *s = swin_by_top((int)e->client, e->top);
    if (!s) return;
    s->win = e->handle;
    if (s->inst >= 0 && insts[s->inst].used) insts[s->inst].mapped = 1;
    save_soon();
}

static void ev_shown(const struct se_top *e)
{
    struct swin *s = swin_by_top((int)e->client, e->top);
    if (!s) return;
    s->claim_pending = 0;
    s->ghost = 0;
    save_soon();
}

static void ev_topgone(const struct se_top *e)
{
    struct swin *s = swin_by_top((int)e->client, e->top);
    if (!s) return;
    s->client = 0;
    int ii = s->inst;
    int restarting = s->group >= 0 || (ii >= 0 && insts[ii].used && insts[ii].state != I_RUNNING);
    if (restarting || s->ghost) return;                  /* the ghost stays for the next instance */
    win_close(s->win);                                   /* the app closed it */
    swin_free(s);
    save_soon();
}

static void ev_ready(int client, uint32_t serial)
{
    struct client *c = client_of(client);
    if (!c || c->inst < 0 || !insts[c->inst].used) return;
    struct inst *I = &insts[c->inst];
    if (I->state != I_PREPARING || serial != I->serial) return;
    I->ready = 1;
    klog(KLOG_INFO, "app: ready %s pid %d in %d ms", I->id, I->pid, (int)(clock_ms() - I->t_state));
    if (I->prepare_why && I->group < 0) I->state = I_RUNNING;   /* prepare_all: it waits for the end-all */
    else end_process(I, SIGTERM);
}

static void ev_proc(const struct se_proc *e)
{
    if (inst_of_pid(e->pid) >= 0) return;
    int g = group_of(e->id);
    struct inst *I = inst_new(e->pid, e->id, -1);
    if (!I) return;
    if (g >= 0 && !groups[g].pid && !groups[g].offer && (groups[g].relaunch_at || groups[g].spawning)) {
        /* the kernel started the program the group was about to start: that is the new instance */
        groups[g].pid = e->pid;
        groups[g].t_launch = clock_ms();
        groups[g].relaunch_at = 0;
        I->group = g;
    }
    if (e->flags & SPF_ADOPTED) klog(KLOG_INFO, "app: adopted %s pid %d", e->id, e->pid);
}

/* ------------------------------------------------------------------ the session record */
static void js_str(char *buf, size_t cap, size_t *o, const char *s)
{
    if (*o + 2 < cap) buf[(*o)++] = '"';
    for (; s && *s; s++) {
        char c = *s;
        if (c == '"' || c == '\\') { if (*o + 2 < cap) { buf[(*o)++] = '\\'; buf[(*o)++] = c; } }
        else if ((unsigned char)c < 0x20) { if (*o + 1 < cap) buf[(*o)++] = ' '; }
        else if (*o + 1 < cap) buf[(*o)++] = c;
    }
    if (*o + 1 < cap) buf[(*o)++] = '"';
}

static void js_raw(char *buf, size_t cap, size_t *o, const char *fmt, ...)
{
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    if (*o < cap) *o += (size_t)kvsnprintf(buf + *o, cap - *o, fmt, ap);
    __builtin_va_end(ap);
    if (*o > cap) *o = cap;
}

static int record_build(char *buf, size_t cap, int *napps_out, int *nwin_out)
{
    size_t o = 0;
    int na = 0, nw = 0;
    js_raw(buf, cap, &o, "{\"session\":1,\"saved_ms\":%llu,\"apps\":[", (unsigned long long)clock_ms());
    for (int i = 0; i < INST_MAX; i++) {
        struct inst *I = &insts[i];
        if (!I->used) continue;
        const struct man *a = man_of(I->id);
        js_raw(buf, cap, &o, "%s{\"id\":", na ? "," : "");
        js_str(buf, cap, &o, I->id);
        js_raw(buf, cap, &o, ",\"kind\":\"program\",\"pid\":%d,\"version\":", I->pid);
        js_str(buf, cap, &o, I->version);
        js_raw(buf, cap, &o, ",\"restore\":\"%s\",\"exec\":",
               a && a->restore == SESS_RESTORE_RELAUNCH ? "relaunch" : a && a->restore == SESS_RESTORE_NONE ? "none" : "state");
        js_str(buf, cap, &o, a ? a->exec : "");
        js_raw(buf, cap, &o, "}");
        na++;
    }
    js_raw(buf, cap, &o, "],\"windows\":[");
    wins_get(1);
    for (uint32_t i = 0; i < W.n; i++) {
        struct sess_wrec *w = &W.w[i];
        if (w->closing || (w->flags & (UI_WIN_DIALOG | UI_WIN_NO_TASKBAR | UI_WIN_FULLSCREEN))) continue;
        struct swin *s = 0;
        for (int k = 0; k < SWIN_MAX; k++) if (swins[k].used && swins[k].win == w->h) { s = &swins[k]; break; }
        if (!s) continue;                                /* not a session app's window */
        int pid = s->inst >= 0 && insts[s->inst].used ? insts[s->inst].pid : 0;
        int x = w->max ? w->rx : w->x, y = w->max ? w->ry : w->y;
        int ww = w->max ? w->rw : w->cw, hh = w->max ? w->rh - w->top : w->ch;
        js_raw(buf, cap, &o, "%s{\"key\":", nw ? "," : "");
        js_str(buf, cap, &o, s->key);
        js_raw(buf, cap, &o, ",\"app\":");
        js_str(buf, cap, &o, s->app);
        js_raw(buf, cap, &o, ",\"pid\":%d,\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d,\"z\":%d,\"max\":%d,\"min\":%d,\"focus\":%d,"
               "\"ghost\":%d,\"title\":", pid, x, y, ww, hh, w->z, w->max, w->min, w->focused, w->ghost);
        js_str(buf, cap, &o, w->title);
        js_raw(buf, cap, &o, "}");
        nw++;
    }
    js_raw(buf, cap, &o, "]}\n");
    if (napps_out) *napps_out = na;
    if (nwin_out) *nwin_out = nw;
    return (int)o;
}

static uint64_t ended_ms;                       /* every program was ended for a restart, after its state was saved (clock_ms) */
static void session_save(void)
{
    char *buf = kmalloc(32768);
    if (!buf) return;
    int na, nw;
    int n = record_build(buf, 32768, &na, &nw);
    vfs_mkdir_p("/var/lib/devios", 0755);
    int e = vfs_write_all(SESS_FILE ".tmp", buf, (size_t)n);
    if (!e) e = vfs_rename(SESS_FILE ".tmp", SESS_FILE);
    if (e) klog(KLOG_WARN, "session: not saved: %s", kstrerror(e));
    else if (na != last_saved_apps || nw != last_saved_wins) {
        klog(KLOG_INFO, "session: saved %d apps %d windows", na, nw);
        last_saved_apps = na;
        last_saved_wins = nw;
    }
    kmfree(buf);
}

/* a tolerant reader for the record's flat objects: the value of "name" in obj */
static int js_get(const char *obj, const char *end, const char *name, char *out, size_t cap)
{
    char pat[40];
    ksnprintf(pat, sizeof pat, "\"%s\":", name);
    size_t pl = strlen(pat);
    for (const char *p = obj; p + pl < end; p++) {
        if (strncmp(p, pat, pl)) continue;
        p += pl;
        size_t n = 0;
        if (*p == '"') {
            p++;
            while (p < end && *p != '"' && n + 1 < cap) { if (*p == '\\' && p + 1 < end) p++; out[n++] = *p++; }
        } else {
            while (p < end && *p != ',' && *p != '}' && n + 1 < cap) out[n++] = *p++;
        }
        out[n] = 0;
        return 0;
    }
    out[0] = 0;
    return -ENOENT;
}

static int js_int(const char *obj, const char *end, const char *name, int dflt)
{
    char v[24];
    if (js_get(obj, end, name, v, sizeof v)) return dflt;
    return (int)kstrtol(v, 0, 10);
}

/* the objects of array "name": calls fn(obj, end) for each */
static void js_each(const char *buf, size_t len, const char *name, void (*fn)(const char *, const char *))
{
    char pat[32];
    ksnprintf(pat, sizeof pat, "\"%s\":[", name);
    const char *p = strstr(buf, pat), *end = buf + len;
    if (!p) return;
    p += strlen(pat);
    while (p < end && *p != ']') {
        if (*p != '{') { p++; continue; }
        const char *q = p + 1;
        int quote = 0;
        while (q < end && (quote || *q != '}')) { if (*q == '"' && q[-1] != '\\') quote = !quote; q++; }
        fn(p, q);
        p = q + 1;
    }
}

static int rs_skipped;

static void restore_window(const char *o, const char *e)
{
    char key[64], app[48], title[64];
    js_get(o, e, "key", key, sizeof key);
    js_get(o, e, "app", app, sizeof app);
    js_get(o, e, "title", title, sizeof title);
    int x = js_int(o, e, "x", 100), y = js_int(o, e, "y", 100), w = js_int(o, e, "w", 400), h = js_int(o, e, "h", 300);
    int mx = js_int(o, e, "max", 0);
    if (!key[0] || !app[0]) return;
    if (!session_is_program(app)) { rs_skipped++; return; }   /* the kernel's own apps have no windows on the desktop now */
    /* a ghost at the old place; the relaunched app claims it by key */
    if (swin_by_key(key)) return;
    struct swin *s = swin_new(app, key);
    if (!s) return;
    open_ghost_window(s, title[0] ? title : app_name(app), x, y, w, h, mx);
    int g = group_of(app);
    if (g < 0) { g = group_new(app, G_RESTORE, "-", "-"); if (g >= 0) app_version(app, groups[g].from, 24); }
    if (g >= 0) {
        s->group = g;
        strlcpy(groups[g].to, groups[g].from, sizeof groups[g].to);
        groups[g].nwin++;
        groups[g].relaunch_at = clock_ms() + 300;        /* after the ghosts are open and claimable */
    }
}

static int session_restore_record(const char *buf, size_t len)
{
    if (!buf || !len || !strstr(buf, "\"session\":")) return -EINVAL;
    rs_skipped = 0;
    js_each(buf, len, "windows", restore_window);
    int ng = 0;
    for (int g = 0; g < GRP_MAX; g++) if (groups[g].used && groups[g].why == G_RESTORE) ng++;
    klog(KLOG_INFO, "session: restore %d program apps (%d other windows skipped)", ng, rs_skipped);
    return 0;
}

/* ------------------------------------------------------------------ shutdown and the core swap */
static int session_prepare_all(int reason)
{
    int n = 0;
    const char *why = reason == SESS_WHY_CORESWAP ? "core-swap" : reason == SESS_WHY_LOGOUT ? "logout" : "update";
    for (int i = 0; i < INST_MAX; i++) {
        struct inst *I = &insts[i];
        if (!I->used || I->state != I_RUNNING) continue;
        I->prepare_why = reason;
        I->ready = 0;
        ghost_windows(I->id, i, -1, WM_GHOST_UPDATING);
        if (I->client) {
            I->serial = next_serial++;
            I->state = I_PREPARING;
            I->t_state = clock_ms();
            k_clop(I->client, CO_PREPARE, 0, (int)I->serial, 0, why);
        } else I->ready = 1;
        n++;
    }
    /* the quick restart ended the programs and was refused after that; now the full one asks: their record stays */
    if (n || !ended_ms || clock_ms() - ended_ms > 60000) session_save();
    klog(KLOG_INFO, "session: prepare %s: %d apps", why, n);
    return n;
}

static int session_pending(void)
{
    int n = 0;
    for (int i = 0; i < INST_MAX; i++) {
        struct inst *I = &insts[i];
        if (!I->used) continue;
        if (I->prepare_why && !I->ready && clock_ms() - I->t_state < 2000) n++;
    }
    return n;
}

/* the drill and the shutdown: every app ends; its ends are not crashes */
static void end_all_local(void)
{
    ended_ms = clock_ms();
    for (int i = 0; i < INST_MAX; i++)
        if (insts[i].used) { insts[i].ended_by_us = 1; insts[i].group = -1; }
    for (int g = 0; g < GRP_MAX; g++) if (groups[g].used) group_free(g);
}

/* ------------------------------------------------------------------ desktop up: the record, boot jobs */
static int mark_has(const char *what)
{
    void *d;
    size_t n;
    if (vfs_read_all(BOOT_MARK, &d, &n, 4096)) return 0;
    int r = strstr(d, what) != 0;
    kmfree(d);
    return r;
}
static void mark_add(const char *what)
{
    void *d = 0;
    size_t n = 0;
    char b[4096];
    b[0] = 0;
    if (!vfs_read_all(BOOT_MARK, &d, &n, sizeof b - 64)) { memcpy(b, d, n); b[n] = 0; kmfree(d); }
    strlcat(b, what, sizeof b);
    strlcat(b, "\n", sizeof b);
    vfs_write_all(BOOT_MARK, b, strlen(b));
}

/* A boot job of a package that is not installed: the installed release names its file, no installed package does. `pkg verify --strays` lists
 * them).  Such a job is not started and keeps no turn: when its package is installed, the list of apps changes and it runs then.  A job that
 * no release names (a computer's own) runs as before; so does every job without a package database. */
#define JP_REL  "/var/lib/devios/installed.json"
#define JP_INST "/var/lib/dvpkg/installed"
struct jobpkg { char *rel; char *inst[160]; int n; };
static void jobpkg_load(struct jobpkg *j)
{
    void *d;
    size_t n;
    int err;
    memset(j, 0, sizeof *j);
    if (vfs_read_all(JP_REL, &d, &n, 16u << 20)) return;
    j->rel = d;
    vfs_file *dir = vfs_open(JP_INST, O_RDONLY, 0, &err);
    struct vfs_dirent de;
    char path[200];
    while (dir && j->n < (int)(sizeof j->inst / sizeof j->inst[0]) && vfs_readdir(dir, &de) > 0) {
        size_t l = strlen(de.name);
        if (l < 6 || strcmp(de.name + l - 5, ".json")) continue;
        ksnprintf(path, sizeof path, "%s/%s", JP_INST, de.name);
        if (!vfs_read_all(path, &d, &n, 8u << 20)) j->inst[j->n++] = d;
    }
    if (dir) vfs_close(dir);
    if (!j->n) { kmfree(j->rel); j->rel = 0; }          /* no installed package at all: not a package-managed root */
}
static void jobpkg_free(struct jobpkg *j)
{
    kmfree(j->rel);
    for (int i = 0; i < j->n; i++) kmfree(j->inst[i]);
    memset(j, 0, sizeof *j);
}
static int jobpkg_stray(const struct jobpkg *j, const char *path)
{
    char q[200];
    ksnprintf(q, sizeof q, "\"%s\"", path);
    if (!j->rel || !strstr(j->rel, q)) return 0;
    for (int i = 0; i < j->n; i++) if (strstr(j->inst[i], q)) return 0;
    return 1;
}

/* the boot jobs: each runs once per boot, and the one of a package that is installed later runs then (the list of apps has changed: jobs_look again).
 * In the mark's file: "jobs;" they were looked at, ";NAME;" this one had its turn; it loses that when its package goes.
 * bootsettle: pre 1, before the desktop: only the jobs marked before-desktop (their file's second line, settle.h) run, at once; they have their
 * turn then, so the look once the desktop is up leaves them out. */
static void jobs_look_ex(int pre)
{
    int old = mark_has("jobs") && !mark_has("jobs;"), err;          /* an older dv-session ran those that are there now */
    vfs_file *d = vfs_open(JOBS_DIR, O_RDONLY, 0, &err);
    struct vfs_dirent de;
    char path[160], line[1024], key[160];               /* line: a boot job's command (dv-session took 255 characters) */
    if (!mark_has("jobs;")) mark_add("jobs;");
    void *m = 0;
    size_t mn = 0;
    if (!vfs_read_all(BOOT_MARK, &m, &mn, 4096)) {
        char keep[4096];
        size_t k = 0;
        for (char *l = m, *end = (char *)m + mn, *e; l < end; l = e) {
            struct vfs_stat st;
            for (e = l; e < end && *e++ != '\n'; ) { }
            size_t n = (size_t)(e - l);
            if (n > 3 && n < 100 && l[0] == ';' && l[n - 2] == ';') {
                ksnprintf(path, sizeof path, "%s/%.*s", JOBS_DIR, (int)n - 3, l + 1);
                if (vfs_stat(path, &st) == -ENOENT) continue;
            }
            if (k + n > sizeof keep) break;
            memcpy(keep + k, l, n);
            k += n;
        }
        if (k != mn) vfs_write_all(BOOT_MARK, keep, k);
        kmfree(m);
    }
    struct jobpkg jp;
    jobpkg_load(&jp);
    while (d && vfs_readdir(d, &de) > 0) {
        if (de.name[0] == '.' || strlen(de.name) > 90) continue;
        ksnprintf(key, sizeof key, ";%s;", de.name);
        if (mark_has(key)) continue;
        ksnprintf(path, sizeof path, "%s/%s", JOBS_DIR, de.name);
        if (!old && jobpkg_stray(&jp, path)) {
            static char said[1024];                       /* once a start for each job */
            if (!strstr(said, key) && strlen(said) + strlen(key) < sizeof said) {
                strlcat(said, key, sizeof said);
                klog(KLOG_NOTICE, "session: boot job %s not started: it belongs to a package that is not installed here (pkg verify --strays)", de.name);
            }
            continue;
        }
        void *data;
        size_t len;
        int rd = old ? -1 : vfs_read_all(path, &data, &len, sizeof line - 1);
        if (!rd) {
            memcpy(line, data, len);
            line[len] = 0;
            kmfree(data);
        }
        uint32_t cap = 0;
        char ready[128];
        if (pre && (rd || !st_job_mark(line, &cap, ready, sizeof ready) || ST.njobs >= ST_JOBS)) continue;
        mark_add(key);
        if (rd) continue;
        char *nl = strchr(line, '\n');
        if (nl) *nl = 0;
        char buf[1536], *argv[32];                        /* the hub's screen bridge had 279 characters and 15 words: skipped without a word */
        if (exec_argv(line, 0, buf, sizeof buf, argv, 32) < 1) {
            klog(KLOG_WARN, "session: boot job %s: its line is empty or too long (%u characters, at most %u)", de.name, (unsigned)strlen(line),
                 (unsigned)sizeof buf - 1);
            continue;
        }
        char id[48];
        ksnprintf(id, sizeof id, "boot-%s", de.name);
        char *envp[] = { "PATH=/usr/bin:/bin:/usr/sbin:/sbin", "HOME=/root", "USER=root", 0 };
        struct st_job *sj = pre ? st_job_add(de.name, id, cap, ready) : 0;
        int rc = k_spawn(id, argv, envp, 0, -1, 1);
        if (rc < 0) klog(KLOG_WARN, "session: boot job %s did not start: %s", id, kstrerror(rc));
        if (rc < 0 && sj) sj->state = STJ_NOSTART;
    }
    jobpkg_free(&jp);
    if (d) vfs_close(d);
}
static void jobs_look(void) { jobs_look_ex(0); }

/* the sign-in screen: nobody has signed in since the start, and what starts by itself waits (the boot jobs do not) */
static int login_waits(void)
{
    struct vfs_stat st;
    static uint64_t t0;
    if (!t0) t0 = clock_ms();
    if (!vfs_lstat(LA_WAIT, &st)) return 1;
    /* an account signs in by itself in a moment: its programs start with its HOME and USER (60 s at most) */
    return acct_signin_pending() && clock_ms() - t0 < 60000;
}

static void desktop_tick(uint64_t now)
{
    static int rest_done, waits = 1;
    static uint64_t look;
    if (!desk_up) return;
    if (waits && now >= look) { look = now + 300; waits = login_waits(); }
    if (!desk_done) {
        desk_done = 1;
        jobs_look();
    }
    if (waits) return;
    if (!rest_done) {
        rest_done = 1;
        desk_t = now;
        if (kcmdline_has("session.restore") && !mark_has("restore")) {
            mark_add("restore");
            void *data;
            size_t len;
            const char *path = kcmdline_get("session.restore");
            if (!path || !*path || !strcmp(path, "1")) path = SESS_FILE;
            if (vfs_read_all(path, &data, &len, 1 << 20)) klog(KLOG_INFO, "session: nothing to restore at %s", path);
            else { session_restore_record(data, len); kmfree(data); }
        }
    }
}

/* ------------------------------------------------------------------ the kernel's events */
static void dispatch(uint32_t op, const uint8_t *p, uint32_t len)
{
    switch (op) {
    case SE_HELLO:
        if (len >= sizeof(struct se_hello)) {
            struct se_hello h;
            memcpy(&h, p, sizeof h);
            desk_up = (int)h.desktop_up;
            wl_up = (int)h.wl_up;
        }
        break;
    case SE_STATE:
        if (len >= sizeof(struct se_state)) {
            struct se_state s;
            memcpy(&s, p, sizeof s);
            desk_up = (int)s.desktop_up;
            wl_up = (int)s.wl_up;
        }
        break;
    case SE_PROC: if (len >= sizeof(struct se_proc)) ev_proc((const struct se_proc *)p); break;
    case SE_SPAWNED: if (len >= 8) spawned(rd32(p), (int)rd32(p + 4)); break;
    case SE_EXIT:
        if (len >= sizeof(struct se_exit)) {
            struct se_exit e;
            memcpy(&e, p, sizeof e);
            st_exit(e.pid, e.status, clock_ms());           /* bootsettle: a boot job the desktop waits for */
            int ii = inst_of_pid(e.pid);
            if (ii < 0) break;
            if (e.by_kernel) insts[ii].ended_by_us = 1;
            inst_ended(ii, e.status);
        }
        break;
    case SE_LAUNCH:
        if (len >= sizeof(struct se_launch)) {
            struct se_launch l;
            memcpy(&l, p, sizeof l);
            l.id[sizeof l.id - 1] = l.arg[sizeof l.arg - 1] = 0;
            session_launch(l.id, l.has_arg ? l.arg : 0);
        }
        break;
    case SE_CLIENT: if (len >= sizeof(struct se_client)) ev_client((const struct se_client *)p); break;
    case SE_CLGONE: if (len >= 4) ev_clgone((int)rd32(p)); break;
    case SE_TOP: if (len >= sizeof(struct se_top)) ev_top((const struct se_top *)p); break;
    case SE_TOPREC: if (len >= sizeof(struct se_top)) ev_toprec((const struct se_top *)p); break;
    case SE_MAPPED: if (len >= sizeof(struct se_top)) ev_mapped((const struct se_top *)p); break;
    case SE_SHOWN: if (len >= sizeof(struct se_top)) ev_shown((const struct se_top *)p); break;
    case SE_TOPGONE: if (len >= sizeof(struct se_top)) ev_topgone((const struct se_top *)p); break;
    case SE_READY: if (len >= 8) ev_ready((int)rd32(p), rd32(p + 4)); break;
    case SE_APP:
        if (len >= sizeof(struct se_app)) {
            struct se_app a;
            memcpy(&a, p, sizeof a);
            a.id[sizeof a.id - 1] = a.from[sizeof a.from - 1] = a.to[sizeof a.to - 1] = 0;
            if (a.op == SA_UPDATE) session_app_update(a.id, a.from, a.to);
            else if (a.op == SA_CLOSE) session_app_close(a.id);
            else if (a.op == SA_QUIT) session_app_quit(a.id);
            else if (a.op == SA_CHANGED) { scan_manifests(); if (desk_done) jobs_look(); }
        }
        break;
    case SE_PREPARE:
        if (len >= 8) {
            uint32_t b[2] = { rd32(p), (uint32_t)session_prepare_all((int)rd32(p + 4)) };
            int32_t v = session_pending();
            pend_sent = v;
            ksend(CQ_PENDING, &v, 4);
            ksend(CQ_ANSWER, b, sizeof b);
        }
        break;
    case SE_RECORD:
        if (len >= 4) {
            char *buf = kmalloc(32768);
            uint32_t t = rd32(p);
            int n = buf ? record_build(buf, 32768, 0, 0) : 0;
            ksend2(CQ_RECORD, &t, 4, buf, (uint32_t)n);
            kmfree(buf);
        }
        break;
    case SE_RESTORE: {
        char *b = kmalloc(len + 1);
        if (b) { memcpy(b, p, len); b[len] = 0; session_restore_record(b, len); kmfree(b); }
        break;
    }
    case SE_ENDALL: end_all_local(); break;
    case SE_GHBTN:
        if (len >= 8) {
            uint32_t t = rd32(p);
            int button = (int)rd32(p + 4);
            if (t & 0x10000u) gone_cb((int)(t & 0xFFFF) - 1, button);
            else offer_cb((int)t - 1, button);
        }
        break;
    case SE_GHOST: if (len >= 8) ghost_opened(rd32(p), rd32(p + 4)); break;
    case SE_ROLLED: if (len >= sizeof(struct se_rolled)) rolled((const struct se_rolled *)p); break;
    default: break;
    }
}

static uint8_t *kin;
static uint32_t kin_n;
#define KIN (256 * 1024)

static int read_kernel(void)
{
    long r = dv_read(kfd, kin + kin_n, KIN - kin_n);
    if (r == -EAGAIN || r == -EINTR) return 0;
    if (r <= 0) return -1;
    kin_n += (uint32_t)r;
    uint32_t i = 0;
    while (i + 8 <= kin_n) {
        uint32_t op = rd32(kin + i), len = rd32(kin + i + 4);
        if (i + 8 + len > kin_n) break;
        dispatch(op, kin + i + 8, len);
        i += 8 + len;
    }
    memmove(kin, kin + i, kin_n - i);
    kin_n -= i;
    return 0;
}

/* ------------------------------------------------------------------ the command socket */
struct conn {
    int used, fd;
    uint8_t in[2048];
    uint32_t n;
    int state;                    /* 0 reading, 1 waiting (update/restart), 2-4 the drill's steps */
    char id[48];
    uint64_t t0;
    int napps, rlen;
    char *rec;
};
static struct conn conns[CONN_MAX];
static int lfd = -1;

/* telefix: a client that left before its answer (an `app` or `dv-open` call) made dv_write raise SIGPIPE:  send with MSG_NOSIGNAL: EPIPE
 * only */
static long c_send(int fd, const void *b, size_t n)
{
    return dv_syscall(44, fd, (long)b, (long)n, 0x4000 /* MSG_NOSIGNAL */, 0, 0);
}

static void c_out(struct conn *c, const char *fmt, ...)
{
    char b[1024];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    int n = kvsnprintf(b, sizeof b, fmt, ap);
    __builtin_va_end(ap);
    if (n > (int)sizeof b - 1) n = (int)sizeof b - 1;
    if (n > 0) c_send(c->fd, b, (size_t)n);
}
static void c_write(struct conn *c, const char *s, size_t n)
{
    while (n) {
        long w = c_send(c->fd, s, n);
        if (w <= 0) return;
        s += w;
        n -= (size_t)w;
    }
}

static void c_done(struct conn *c, int status)
{
    char b[2] = { 0, (char)('0' + status) };
    c_send(c->fd, b, 2);
    dv_close(c->fd);
    kmfree(c->rec);
    memset(c, 0, sizeof *c);
}

static void cmd_list(struct conn *c)
{
    for (int i = 0; i < MAN_MAX; i++) {
        const struct man *a = &mans[i];
        if (!a->used) continue;
        c_out(c, "%-12s %-22s %s%s%s\n", a->id, a->name, session_is_program(a->id) ? "program " : "manifest (no program) ",
              a->exec, a->nodisplay ? " (hidden)" : "");
    }
    for (int i = 0; i < INST_MAX; i++) {
        struct inst *I = &insts[i];
        if (!I->used) continue;
        int nw = 0;
        for (int k = 0; k < SWIN_MAX; k++) if (swins[k].used && swins[k].inst == i) nw++;
        static const char *const sn[4] = { "?", "running", "preparing", "ending" };
        c_out(c, "running %s pid %d version %s %s windows %d\n", I->id, I->pid, I->version, sn[I->state & 3], nw);
    }
    for (int k = 0; k < SWIN_MAX; k++)
        if (swins[k].used) c_out(c, "window %s %s ghost %d\n", swins[k].key, swins[k].app, swins[k].ghost);
}

/* the browser for web pages (docs/accounts.md): the account's list (desktop.conf browser=ID,ID; Settings > Programs > Default browser),
 * then Chrome, Firefox and DeviOS's own Browser (only the web edition has it); "chrome" is any app whose id has chrome in it
 * (sd_browser).  0: none of them is installed */
static int browser_there(const char *id, char *out, size_t cap)
{
    if (session_is_program(id)) { strlcpy(out, id, cap); return 1; }
    if (!strcmp(id, "chrome"))
        for (int i = 0; i < MAN_MAX; i++)
            if (mans[i].used && strstr(mans[i].id, "chrome") && session_is_program(mans[i].id)) { strlcpy(out, mans[i].id, cap); return 1; }
    return 0;
}
static int web_browser(char *out, size_t cap)
{
    struct sd_conf sc;
    sd_load_current(&sc, 0, 0);
    for (int pass = 0; pass < 2; pass++) {
        if (pass) scan_manifests();                      /* one installed since the last look */
        if (sd_browser(&sc, browser_there, out, cap)) return 1;
    }
    return 0;
}

static int hexv(int c) { return c <= '9' ? c - '0' : (c | 32) - 'a' + 10; }

/* a file for dv-open / xdg-open: the app Settings > Programs > Open files with chose for its kind (/etc/devios/openwith.conf ".html=ID",
 * as the toolkit's open_with);  0: the
 * kernel picks by the file's extension, as before */
static int file_app(const char *path, char *out, size_t cap)
{
    struct vfs_stat st;
    const char *b = strrchr(path, '/'), *dot = strrchr(b ? b : path, '.');
    if (!dot || (!vfs_stat(path, &st) && S_ISDIR(st.mode))) return 0;
    char id[48] = "";
    void *d = 0;
    size_t n = 0, dl = strlen(dot);
    if (!vfs_read_all("/etc/devios/openwith.conf", &d, &n, 16384) && d) {
        for (const char *l = d; *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : l + strlen(l)) {
            size_t k = 0;
            if (strncasecmp(l, dot, dl) || l[dl] != '=') continue;
            for (const char *v = l + dl + 1; *v && *v != '\n' && *v != '\r' && k < sizeof id - 1; v++) id[k++] = *v;
            id[k] = 0;
        }
        kmfree(d);
    }
    if (id[0] && strcmp(id, "web-browser")) {
        if (strchr(id, '/') || !session_is_program(id)) return 0;
        strlcpy(out, id, cap);
        return 1;
    }
    if (id[0] || !strcasecmp(dot, ".html") || !strcasecmp(dot, ".htm")) return web_browser(out, cap);
    return 0;
}

static void command(struct conn *c, int argc, char **argv)
{
    const char *cmd = argc > 0 ? argv[0] : "list";
    if (!strcmp(cmd, "open")) {                          /* dv-open / xdg-open: kind, then the text */
        if (argc < 3) { c_done(c, 2); return; }
        /* web pages go to the account's browser, else Chrome, else Firefox (web_browser).  It is started by dv-session, so it is a
         * program of its own, whoever asked.  None installed: said plainly, status 3 */
        if (kstrtol(argv[1], 0, 10) == 1 && (!strncasecmp(argv[2], "https://", 8) || !strncasecmp(argv[2], "http://", 7))) {
            char id[48];
            if (!web_browser(id, sizeof id)) {
                static const char no[] = "No web browser is installed: install Chrome or Firefox in Software.";
                notify("No web browser", no, UI_ICON_WARNING);
                klog(KLOG_NOTICE, "session: a web page was not opened: no web browser is installed");
                c_out(c, "%s\n", no);
                c_done(c, 3);
                return;
            }
            int e = session_launch(id, argv[2]);
            if (!e || e == -EALREADY) { c_done(c, 0); return; }
            klog(KLOG_WARN, "session: %s did not start for a web page: %s", id, kstrerror(e));
        }
        char fp[512], id[48];
        const char *f = kstrtol(argv[1], 0, 10) == 2 ? argv[2] : 0;
        if (!f && !strncasecmp(argv[2], "file:", 5)) {    /* file:///x.html (Linux programs): the path, %XX decoded */
            const char *u = argv[2] + 5;
            size_t k = 0;
            int nul = 0;
            if (u[0] == '/' && u[1] == '/') u += 2;
            for (; *u && *u != '?' && *u != '#' && k < sizeof fp - 1; u++) {
                int h = u[0] == '%' && k_isxdigit((uint8_t)u[1]) && k_isxdigit((uint8_t)u[2]);
                fp[k] = h ? (char)(hexv(u[1]) * 16 + hexv(u[2])) : *u;
                nul |= !fp[k++];
                if (h) u += 2;
            }
            fp[k] = 0;
            f = fp[0] == '/' && !nul ? fp : 0;
        }
        if (f) {                                          /* a file: the app chosen for its kind; web pages the browser (file_app) */
            if (file_app(f, id, sizeof id)) {
                int e = session_launch(id, f);
                if (!e || e == -EALREADY) { c_done(c, 0); return; }
                klog(KLOG_WARN, "session: %s did not start for a file: %s", id, kstrerror(e));
            }
        }
        uint8_t b[4 + 512];
        size_t l = strlen(argv[2]);
        if (l > 511) l = 511;
        wr32(b, (uint32_t)kstrtol(argv[1], 0, 10));
        memcpy(b + 4, argv[2], l);
        ksend(CQ_OPEN, b, (uint32_t)(4 + l));
        c_done(c, 0);
        return;
    }
    if (!strcmp(cmd, "list")) { cmd_list(c); c_done(c, 0); return; }
    if (argc < 2 && strcmp(cmd, "session") && strcmp(cmd, "rescan") && strcmp(cmd, "restore") && strcmp(cmd, "drill")) {
        c_out(c, "usage: app list | launch ID [ARG] | update ID [OLD NEW] | restart ID | quit ID | end PID [SIGNAL] | session | rescan | hold MS\n");
        c_done(c, 2);
        return;
    }
    if (!strcmp(cmd, "launch")) {
        int e = session_launch(argv[1], argc > 2 ? argv[2] : 0);
        if (e && e != -EALREADY) { c_out(c, "app: %s: %s\n", argv[1], kstrerror(e)); c_done(c, 1); return; }
        c_done(c, 0);
        return;
    }
    if (!strcmp(cmd, "update") || !strcmp(cmd, "restart")) {
        int e = !strcmp(cmd, "update") ? session_app_update(argv[1], argc > 2 ? argv[2] : 0, argc > 3 ? argv[3] : 0)
                                       : restart_app(argv[1], G_RESTART, 0, 0);
        if (e < 0) { c_out(c, "app: %s: %s\n", argv[1], kstrerror(e)); c_done(c, 1); return; }
        stat_of(argv[1])->last_restart[0] = 0;
        strlcpy(c->id, argv[1], sizeof c->id);
        c->state = 1;                                    /* answered when it is idle (30 s at most) */
        c->t0 = clock_ms();
        return;
    }
    if (!strcmp(cmd, "quit")) { c_out(c, "asked %d windows\n", session_app_quit(argv[1])); c_done(c, 0); return; }
    if (!strcmp(cmd, "end")) {                           /* end PID [SIGNAL] (the Task Manager): ended on purpose, so not a crash to come back from */
        int pid = (int)kstrtol(argv[1], 0, 10), ii = pid > 0 ? inst_of_pid(pid) : -1;
        int sig = argc > 2 ? (int)kstrtol(argv[2], 0, 10) : SIGTERM;
        if (ii < 0 || (sig != SIGTERM && sig != SIGKILL)) { c_out(c, "app: %s is not a program of this session\n", argv[1]); c_done(c, 1); return; }
        klog(KLOG_INFO, "app: end %s pid %d signal %d (asked for)", insts[ii].id, pid, sig);
        insts[ii].ended_by_us = 1;
        k_kill(pid, sig);
        c_done(c, 0);
        return;
    }
    if (!strcmp(cmd, "session")) {
        char *buf = kmalloc(32768);
        if (!buf) { c_done(c, 1); return; }
        int n = record_build(buf, 32768, 0, 0);
        c_write(c, buf, (size_t)n);
        kmfree(buf);
        c_done(c, 0);
        return;
    }
    if (!strcmp(cmd, "rescan")) { scan_manifests(); c_done(c, 0); return; }
    if (!strcmp(cmd, "restore")) {                       /* bring back a saved session record */
        void *data;
        size_t len;
        const char *path = argc > 1 ? argv[1] : SESS_FILE;
        int e = vfs_read_all(path, &data, &len, 1 << 20);
        if (!e) { e = session_restore_record(data, len); kmfree(data); }
        if (e) { c_out(c, "app: %s: %s\n", path, kstrerror(e)); c_done(c, 1); return; }
        c_done(c, 0);
        return;
    }
    if (!strcmp(cmd, "drill")) {
        /* (tests) the core swap's layer 4 without the swap: prepare every app
         * (core-swap), take the record, end them all, bring everything back */
        c->rec = kmalloc(32768);
        if (!c->rec) { c_done(c, 1); return; }
        c->t0 = clock_ms();
        c->napps = session_prepare_all(SESS_WHY_CORESWAP);
        c->state = 2;
        return;
    }
    if (!strcmp(cmd, "hold")) {                          /* tests: keep ghosts up MS after the old process ended */
        hold_ms = (int)kstrtol(argv[1], 0, 10);
        c_out(c, "app: ghosts held %d ms\n", hold_ms);
        c_done(c, 0);
        return;
    }
    c_out(c, "app: unknown command %s\n", cmd);
    c_done(c, 2);
}

static void conn_tick(struct conn *c, uint64_t now)
{
    if (c->state == 1) {
        if (session_app_busy(c->id) && now - c->t0 < 30000) return;
        const char *last = stat_of(c->id)->last_restart;
        if (last[0]) c_out(c, "%s\n", last);
        else if (!session_app_busy(c->id)) c_out(c, "app: %s is not running\n", c->id);
        if (session_app_busy(c->id)) { c_out(c, "app: %s: still restarting\n", c->id); c_done(c, 1); return; }
        c_done(c, 0);
    } else if (c->state == 2) {                          /* the drill: prepared */
        if (session_pending() && now - c->t0 < 3000) return;
        c->rlen = record_build(c->rec, 32768, 0, 0);
        c_out(c, "app: drill: %d apps prepared in %d ms, record %d bytes\n", c->napps, (int)(now - c->t0), c->rlen);
        end_all_local();
        for (int i = 0; i < INST_MAX; i++) if (insts[i].used) end_process(&insts[i], SIGTERM);
        c->t0 = now;
        c->state = 3;
    } else if (c->state == 3) {                          /* the drill: every app ended */
        int alive = 0;
        for (int i = 0; i < INST_MAX; i++) alive += insts[i].used;
        if (alive && now - c->t0 <= 6000) return;
        c_out(c, "app: drill: apps ended in %d ms\n", (int)(now - c->t0));
        c_out(c, "app: drill: closed 0 windows of built-in apps\n");
        int e = c->rlen > 0 && c->rlen < 32768 ? session_restore_record(c->rec, (size_t)c->rlen) : -E2BIG;
        if (e) { c_out(c, "app: drill: %s\n", kstrerror(e)); c_done(c, 1); return; }
        c_out(c, "app: drill: restoring\n");
        c_done(c, 0);
    }
}

static void conn_read(struct conn *c)
{
    long r = dv_read(c->fd, c->in + c->n, sizeof c->in - c->n);
    if (r <= 0) { if (r != -EAGAIN) { dv_close(c->fd); kmfree(c->rec); memset(c, 0, sizeof *c); } return; }
    c->n += (uint32_t)r;
    if (c->n < 4) return;
    uint32_t want = rd32(c->in);
    if (want > sizeof c->in - 4) { c_done(c, 2); return; }
    if (c->n < 4 + want) return;
    char *argv[8];
    int argc = 0;
    char *s = (char *)c->in + 4, *end = s + want;
    while (s < end && argc < 8) { argv[argc++] = s; s += strlen(s) + 1; }
    command(c, argc, argv);
}

static int listen_sock(void)
{
    int fd = dv_socket(DV_AF_UNIX, DV_SOCK_STREAM | DV_SOCK_CLOEXEC | DV_SOCK_NONBLOCK, 0);
    if (fd < 0) return fd;
    struct dv_sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.family = DV_AF_UNIX;
    strlcpy(a.path, SESS_SOCK, sizeof a.path);
    dv_unlink(SESS_SOCK);
    long r = dv_syscall(49, fd, (long)&a, sizeof a, 0, 0, 0);          /* bind */
    if (r >= 0) r = dv_syscall(50, fd, 8, 0, 0, 0, 0);                  /* listen */
    if (r < 0) { dv_close(fd); return (int)r; }
    return fd;
}

/* ------------------------------------------------------------------ the commands (client side) */
static int client(int argc, char **argv)
{
    int fd = dv_socket(DV_AF_UNIX, DV_SOCK_STREAM | DV_SOCK_CLOEXEC, 0);
    struct dv_sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.family = DV_AF_UNIX;
    strlcpy(a.path, SESS_SOCK, sizeof a.path);
    if (fd < 0 || dv_connect(fd, &a, sizeof a) < 0) {
        const char m[] = "the session manager (dv-session) is not running\n";
        dv_write(2, m, sizeof m - 1);
        return 1;
    }
    uint8_t b[1024];
    uint32_t o = 4;
    for (int i = 0; i < argc; i++) {
        size_t l = strlen(argv[i]) + 1;
        if (o + l > sizeof b) return 2;
        memcpy(b + o, argv[i], l);
        o += (uint32_t)l;
    }
    wr32(b, o - 4);
    dv_write(fd, b, o);
    int status = 1;
    for (;;) {
        char r[4096];
        long n = dv_read(fd, r, sizeof r);
        if (n <= 0) break;
        long k = 0;
        while (k < n && r[k]) k++;
        if (k) dv_write(1, r, (size_t)k);
        if (k < n) { if (k + 1 < n) status = r[k + 1] - '0'; else { char s; if (dv_read(fd, &s, 1) == 1) status = s - '0'; } break; }
    }
    dv_close(fd);
    return status;
}

static int dvopen(int argc, char **argv)
{
    int bad = 0;
    if (argc < 2) return 2;
    for (int i = 1; i < argc; i++) {
        const char *s = argv[i];
        char abs[512], kind[2] = "1";
        if (!(strstr(s, "://") || !strncmp(s, "file:", 5) || !strncmp(s, "mailto:", 7))) {
            kind[0] = '2';
            if (s[0] == '/') strlcpy(abs, s, sizeof abs);
            else {
                char cwd[256];
                long r = dv_syscall(79, (long)cwd, sizeof cwd, 0, 0, 0, 0);
                if (r < 0) strlcpy(cwd, "/", sizeof cwd);
                ksnprintf(abs, sizeof abs, "%s%s%s", cwd, cwd[strlen(cwd) - 1] == '/' ? "" : "/", s);
            }
            s = abs;
        }
        char *v[3] = { "open", kind, (char *)s };
        int r = client(3, v);
        if (r) bad = r;                                  /* 3: no web browser is installed */
    }
    return bad;
}

/* ------------------------------------------------------------------ main */
static int daemon_main(void)
{
    kfd = dv_open(SESSCTL_PATH, 2 | DV_O_CLOEXEC, 0);
    if (kfd < 0) {
        klog(KLOG_ERR, "session: dv-session: %s: %s", SESSCTL_PATH, kstrerror(kfd));
        return 1;
    }
    kin = kmalloc(KIN);
    if (!kin) return 1;
    crash_max = (int)kcmdline_int("session.crash_max", 3);
    crash_window_ms = (int)kcmdline_int("session.crash_window_s", 600) * 1000;
    hold_ms = (int)kcmdline_int("session.ghost_hold_ms", 0);
    if (crash_max < 1) crash_max = 1;
    vfs_mkdir_p(SESS_DIR, 0755);
    scan_manifests();
    lfd = listen_sock();
    if (lfd < 0) klog(KLOG_WARN, "session: no command socket %s: %s (the app command will not work)", SESS_SOCK, kstrerror(lfd));
    int settle = st_should(clock_ms(), mark_has("jobs"));
    if (settle) st_hold();                              /* bootsettle (settle.h): BS_SETTLING before the hello: kdisp.c sees it with the hello */
    uint32_t proto = SESSCTL_PROTO;
    ksend(CQ_HELLO, &proto, 4);
    if (settle) {                                       /* after the hello: the kernel's SE_SPAWNED and SE_EXIT of the jobs reach us */
        jobs_look_ex(1);
        st_begin(clock_ms());
    }
    klog(KLOG_INFO, "session: dv-session ready (crash loop: %d in %d s)", crash_max, crash_window_ms / 1000);
    for (;;) {
        struct dv_pollfd pf[2 + CONN_MAX];
        int n = 0;
        pf[n++] = (struct dv_pollfd){ kfd, DV_POLLIN, 0 };
        if (lfd >= 0) pf[n++] = (struct dv_pollfd){ lfd, DV_POLLIN, 0 };
        int map[CONN_MAX];
        for (int i = 0; i < CONN_MAX; i++)
            if (conns[i].used && conns[i].state == 0) { map[n - 2] = i; pf[n++] = (struct dv_pollfd){ conns[i].fd, DV_POLLIN, 0 }; }
        int waiting = 0;
        for (int i = 0; i < CONN_MAX; i++) if (conns[i].used && conns[i].state) waiting = 1;
        int to = busy() || waiting || save_due ? 20 : ST.on && !ST.desktop ? 50 : 500;   /* bootsettle: 50 while the desktop waits */
        int r = dv_poll(pf, n, to);
        if (r > 0 && (pf[0].revents & (DV_POLLIN | DV_POLLHUP | DV_POLLERR)) && read_kernel() < 0) {
            klog(KLOG_ERR, "session: dv-session lost %s", SESSCTL_PATH);
            return 1;
        }
        if (r > 0 && lfd >= 0 && (pf[1].revents & DV_POLLIN)) {
            int cfd = (int)dv_syscall(288, lfd, 0, 0, DV_SOCK_CLOEXEC, 0, 0);   /* accept4 */
            if (cfd >= 0) {
                struct conn *c = 0;
                for (int i = 0; i < CONN_MAX && !c; i++) if (!conns[i].used) c = &conns[i];
                if (!c) dv_close(cfd);
                else { memset(c, 0, sizeof *c); c->used = 1; c->fd = cfd; }
            }
        }
        for (int k = 2; r > 0 && k < n; k++)
            if (pf[k].revents & (DV_POLLIN | DV_POLLHUP | DV_POLLERR)) conn_read(&conns[map[k - 2]]);
        uint64_t now = clock_ms();
        for (int i = 0; i < CONN_MAX; i++) if (conns[i].used && conns[i].state) conn_tick(&conns[i], now);
        poll_fn();
        st_tick(now);
        desktop_tick(now);
    }
}

static int is_cmd(const char *path)
{
    const char *b = strrchr(path, '/');
    b = b ? b + 1 : path;
    return !strcmp(b, "app") || !strcmp(b, "dv-open") || !strcmp(b, "xdg-open") || !strcmp(b, "dv-firefox-open");
}

/* one address from dv-session ("URL\n", 300 ms at most) to the add-on: u32 length, then {"url":"..."} */
static void ff_serve(int c)
{
    static char u[FF_URL_MAX + 2], j[2 * FF_URL_MAX + 16];
    size_t n = 0;
    while (n < sizeof u - 1 && !memchr(u, '\n', n)) {
        struct dv_pollfd p = { c, DV_POLLIN, 0 };
        if (dv_poll(&p, 1, 300) <= 0) break;
        long r = dv_read(c, u + n, sizeof u - 1 - n);
        if (r <= 0) break;
        n += (size_t)r;
    }
    char *nl = memchr(u, '\n', n);
    if (!nl) return;                                      /* cut off, or too long */
    *nl = 0;
    size_t l = (size_t)(nl - u), o = 4;
    if (strncasecmp(u, "https://", 8) && strncasecmp(u, "http://", 7)) return;
    o += (size_t)ksnprintf(j + o, sizeof j - o, "{\"url\":\"");
    for (size_t i = 0; i < l; i++) {
        uint8_t ch = (uint8_t)u[i];
        if (ch < 0x20 || ch == 0x7f) return;
        if (ch == '"' || ch == '\\') j[o++] = '\\';
        j[o++] = (char)ch;
    }
    j[o++] = '"';
    j[o++] = '}';
    wr32((uint8_t *)j, (uint32_t)(o - 4));
    for (size_t w = 0; w < o; ) {                         /* the add-on reads it whole; a full pipe waits for Firefox */
        long r = dv_write(1, j + w, o - w);
        if (r <= 0) return;
        w += (size_t)r;
    }
    const char m[] = "dv-firefox-open: a link passed to the add-on\n";     /* Firefox's log; never the address */
    dv_write(2, m, sizeof m - 1);
}

/* dv-firefox-open (firefox-one, see ff_launch): the native messaging host of the add-on "DeviOS links" in Firefox (manifest
 * /usr/lib/mozilla/native-messaging-hosts/devios_open.json).  Firefox starts it when the add-on starts and closes its stdin when
 * Firefox ends; meanwhile it listens on ff_sock_path(HOME) and passes each web address dv-session writes there to the add-on, which
 * opens a tab.  `dv-firefox-open --send URL`: what dv-session does, from a command line */
static int ffopen_main(int argc, char **argv)
{
    const char *home = dv_getenv("HOME");
    if (!home || !*home) home = "/home/user";
    if (argc >= 3 && !strcmp(argv[1], "--send")) return ff_hand_home(home, argv[2]) ? 0 : 1;
    struct dv_sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.family = DV_AF_UNIX;
    ff_sock_path(home, a.path, sizeof a.path);
    int ls = dv_socket(DV_AF_UNIX, DV_SOCK_STREAM | DV_SOCK_CLOEXEC | DV_SOCK_NONBLOCK, 0);
    if (ls < 0) return 1;
    dv_unlink(a.path);                                    /* a host before this one that was killed */
    long r = dv_syscall(49, ls, (long)&a, sizeof a, 0, 0, 0);          /* bind */
    if (r >= 0) r = dv_syscall(90, (long)a.path, 0600, 0, 0, 0, 0);   /* chmod: the account's and dv-session's (root) */
    if (r >= 0) r = dv_syscall(50, ls, 8, 0, 0, 0, 0);                 /* listen */
    if (r < 0) {
        const char m[] = "dv-firefox-open: no socket for the links\n";
        dv_write(2, m, sizeof m - 1);
        return 1;
    }
    char in[512];
    for (;;) {
        struct dv_pollfd p[2] = { { 0, DV_POLLIN, 0 }, { ls, DV_POLLIN, 0 } };
        int n = dv_poll(p, 2, -1);
        if (n < 0 && n != -4) break;                      /* -EINTR: again */
        if (n <= 0) continue;
        if (p[0].revents) {                               /* the add-on's answers ({"ok":true}); end of file: Firefox ended */
            long k = dv_read(0, in, sizeof in);
            if (k <= 0) break;
            int ok = 0;
            for (long i = 0; i + 4 <= k && !ok; i++) ok = !memcmp(in + i, "true", 4);
            const char *m = ok ? "dv-firefox-open: Firefox opened a link\n" : "dv-firefox-open: Firefox did not open a link\n";
            dv_write(2, m, strlen(m));
        }
        if (p[1].revents & DV_POLLIN) {
            int c = (int)dv_syscall(288, ls, 0, 0, DV_SOCK_CLOEXEC, 0, 0);   /* accept4 */
            if (c >= 0) { ff_serve(c); dv_close(c); }
        }
    }
    dv_unlink(a.path);
    return 0;
}

int main(int argc, char **argv)
{
    const char *me = argc > 0 ? argv[0] : "dv-session";
    if (argc >= 2 && argv[1][0] == '/' && is_cmd(argv[1])) {   /* a "#!/usr/bin/dv-session" stub: argv[1] is the stub */
        me = argv[1];
        argv++;
        argc--;
    }
    const char *base = strrchr(me, '/');
    base = base ? base + 1 : me;
    if (argc > 1 && !strcmp(argv[1], "--daemon")) return daemon_main();
    if (!strcmp(base, "dv-open") || !strcmp(base, "xdg-open")) return dvopen(argc, argv);
    if (!strcmp(base, "app")) return client(argc - 1, argv + 1);
    if (!strcmp(base, "dv-firefox-open")) return ffopen_main(argc, argv);
    const char m[] = "usage: dv-session --daemon (the kernel starts it); app, dv-open and xdg-open are its commands\n";
    dv_write(2, m, sizeof m - 1);
    return 2;
}
