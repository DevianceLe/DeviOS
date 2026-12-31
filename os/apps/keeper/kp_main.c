/* kp_main.c -- DeviBuilder's keeper: the start, the loop, the window's process (kp_int.h; keeper.h says what the two are to each other).
 *
 *   dv-builder               DeviBuilder.  When it runs already: its window comes to the front
 *   dv-builder --original    the one DeviOS came with, this once
 *   dv-builder --protect | --full | --fence | --changes | --versions       the windows for the three switches; the lists (Settings starts these: data/usr/share/settings/devibuilder.page)
 *   dv-builder --app-fences  the apps the owner let out of the fence, each with "Put the fence back" (kp_ask.c)
 *   dv-builder --undo-all | --undo-back    "Undo all DeviBuilder changes to DeviOS" with its list and question (kp_os.c); that undo taken back
 *   dv-builder --own-ask     a boot job, and after a change of DeviOS went in: is somebody to be asked "Keep it?"        --largest DIR  kp_find.c
 *   dv-builder --diag NAME [PID] | --watch MINUTES PATTERN    diagnose and watch_log on stdout (kp_diag.c)
 *
 * There is one keeper: dv-session has one process of the app "devibuilder" and passes every further start on to it; whoever starts this file in another
 * way is passed on to dv-session.  The keeper has no window of its own most of the time, so it asks dv-session on a second connection
 * for what the toolkit gives to windows only: "started once more" and "an update comes, save".
 *
 * An update: the window saves its talk and ends, then this process; the new keeper starts a window with the same talk. */
#include "kp_int.h"
#include "dvwl_protocols.h"

struct kp K = { .rfd = -1, .wfd = -1 };
struct win V;
int view_dirty;
const struct chatprog P = { .tag = "dv-builder", .dir = KP_TALKS };           /* chat_net.c: its name in the request's head */

static int logfd = -1, tfd = -1, pace, quit_now, due, no_fence, prep, hidden;
static uint64_t due_at, prep_at, up_at;
static uint32_t prep_serial;
static int64_t log_room = KP_LOG_BURST;

/* ------------------------------------------------------------ "DeviBuilder is starting" */
static ui_window *sw, *more[8];                              /* more: cards that stood there when an update came; nobody takes their place, so these do for a moment */
static ui_widget *sl;
static int splash_event(const struct ui_event *ev)
{
    if (ev->win != sw) return ev->type == UI_EV_SAVE_STATE || ev->type == UI_EV_RESTORE_STATE;
    if (ev->type == UI_EV_CLOSE) { quit_now = 1; return 0; }
    if (ev->type == UI_EV_DESTROY) { sw = 0; return 1; }
    return ev->type == UI_EV_SAVE_STATE || ev->type == UI_EV_RESTORE_STATE;
}
static void splash(const char *t)
{
    if (!sw) {                                               /* no dialog: it takes the place of the window that an update has closed */
        struct ui_window_desc d = { .title = "DeviBuilder", .x = UI_POS_CENTER, .y = UI_POS_CENTER, .w = 420, .h = 96, .icon = UI_ICON_PROGRAM, .on_event = splash_event };
        if (!(sw = ui_window_open(&d))) return;
        sl = ui_label(sw, 24, 20, 372, 60, t, UI_TEXT_WRAP);
        d.w = 200;
        d.h = 60;
        for (int i = 0; i < 8 && ui_restore_pending() > 0; i++) more[i] = ui_window_open(&d);
    } else ui_widget_set_text(sl, t);
}

/* ------------------------------------------------------------ the session, on a line of our own */
static struct dvwl_conn *S;
static struct dvwl_obj *ses;
static void started_again(const char *a);
static void splash_gone(void)
{
    if (sw) ui_window_close(sw);
    for (int i = 0; i < 8; i++) { if (more[i] && ui_window_alive(more[i])) ui_window_close(more[i]); more[i] = 0; }
}
static void ses_is(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
{
    (void)data; (void)o;
    if (op == DV_SESSION_V1_EV_PREPARE) {
        klog(KLOG_INFO, TAG ": asked to save (%s)", a[1].s ? a[1].s : "");
        prep = 1;
        prep_at = clock_ms();
        prep_serial = a[0].u;
        card_drop(0);
        due = 0;
        if (V.pid) window_end("an update");
    } else if (op == DV_SESSION_V1_EV_OPEN) started_again(a[0].s ? a[0].s : "");
    else if (op == DV_SESSION_V1_EV_KEPT_FD && a[1].h >= 0) dv_close(a[1].h);
}
static void registry(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
{
    struct dvwl_obj **to = data;
    if (op != WL_REGISTRY_EV_GLOBAL || !a[1].s || strcmp(a[1].s, "dv_session_v1") || *to) return;
    *to = dvwl_send(o, WL_REGISTRY_BIND, a[0].u, &dvwl_iface_dv_session_v1, 1u);
    dvwl_set_dispatch(*to, ses_is, 0);
}
static void on_session(int fd, int re, void *arg)
{
    (void)re; (void)arg;
    while (dvwl_read(S) > 0) { }
    dvwl_dispatch_pending(S);
    dvwl_flush(S);
    if (dvwl_error(S)) { ui_unwatch_fd(fd); ses = 0; }       /* the compositor is gone: the toolkit's own line ends us */
}
static void session_start(void)
{
    int err = 0;
    if (!(S = dvwl_connect(0, &err))) return;
    dvwl_set_dispatch(dvwl_send(dvwl_display(S), WL_DISPLAY_GET_REGISTRY), registry, &ses);
    dvwl_roundtrip(S);
    if (ses) dvwl_send(ses, DV_SESSION_V1_IDENTIFY, kp_chat ? "helpchat" : "devibuilder");
    dvwl_flush(S);
    ui_watch_fd(dvwl_fd(S), DV_POLLIN, on_session, 0);
}
static void ready(void)                                      /* saved: whoever asked goes on, and ends us when it is an update */
{
    if (ses) { dvwl_send(ses, DV_SESSION_V1_READY, prep_serial); dvwl_flush(S); }
    prep = 2;
    prep_at = clock_ms();
}

/* ------------------------------------------------------------ the window's process */
static void on_pipe(int fd, int re, void *arg) { (void)fd; (void)re; (void)arg; }              /* turn() comes after every event */
static void watch(void)
{
    static int in = -1, out = -1;
    struct dv_pollfd p[2] = { { -1, 0, 0 }, { -1, 0, 0 } };
    if (K.rfd >= 0) kp_poll(&K, p);
    if (p[0].fd != in) { if (in >= 0) ui_unwatch_fd(in); if ((in = p[0].fd) >= 0) ui_watch_fd(in, DV_POLLIN, on_pipe, 0); }
    if (p[1].fd != out) { if (out >= 0) ui_unwatch_fd(out); if ((out = p[1].fd) >= 0) ui_watch_fd(out, DV_POLLOUT, on_pipe, 0); }
}
int watch_net(void)                                          /* the sockets to the model; not read while the window has much to take still */
{
    static struct dv_pollfd w[NET_MAX];
    static int nw;
    struct dv_pollfd p[NET_MAX];
    int n = K.bout < KP_MB ? net_fds(p, NET_MAX) : 0;
    for (int i = 0; i < nw; i++) {                           /* what is not wanted any more, or wanted for another event */
        int keep = 0;
        for (int j = 0; j < n; j++) keep |= p[j].fd == w[i].fd && p[j].events == w[i].events;
        if (!keep) { ui_unwatch_fd(w[i].fd); w[i--] = w[--nw]; }
    }
    for (int j = 0; j < n; j++) {
        int there = 0;
        for (int i = 0; i < nw; i++) there |= p[j].fd == w[i].fd;
        if (!there && nw < NET_MAX) { ui_watch_fd(p[j].fd, p[j].events, on_pipe, 0); w[nw++] = p[j]; }
    }
    return n;
}

static void on_log(int fd, int re, void *arg)                /* what the window prints, and what its fence refused: into the log, not without end */
{
    static int full;                                         /* it has printed too much: nothing more until there is some room again */
    char b[4096];
    long n = 0;
    (void)re; (void)arg;
    for (int i = 0; i < 16 && (n = dv_read(fd, b, sizeof b)) > 0; i++) {
        if (full && log_room > KP_LOG_BURST / 4) full = 0;
        if (full) continue;
        dv_write(2, b, (size_t)n);
        if ((log_room -= n) > 0) continue;
        full = 1;
        klog(KLOG_WARN, TAG ": the window prints too much, the rest of it is left out");
    }
    if (n <= 0 && n != -EAGAIN && n != -EINTR) { ui_unwatch_fd(fd); dv_close(fd); logfd = -1; }
}

static void hello(int newer)
{
    char rel[80] = "", mod[128], *d = 0, *z;
    size_t n = 0;
    struct kp_w w = { 0 };
    if (!vfs_read_all("/etc/devios-release", (void **)&d, &n, 4096) && d) { strlcpy(rel, d, KMIN(n + 1, sizeof rel)); if ((z = strchr(rel, '\n'))) *z = 0; }
    kmfree(d);
    model_name(mod, sizeof mod);
    kp_u(&w, KP_CONTRACT); kp_u(&w, KP_OLDEST);
    kp_u(&w, (uint32_t)((V.changed ? KH_CHANGED : 0) | (V.trial ? KH_TRIAL : 0) | (newer ? KH_NEWER : 0) | os_flags()));
    kp_u(&w, (uint32_t)V.ver);
    kp_t(&w, rel, -1); kp_t(&w, mod, -1); kp_t(&w, ver_say, -1);
    kp_send(&K, K_HELLO, 0, &w);
    ver_say[0] = 0;
}

/* ------------------------------------------------------------ the Help chat (dv-builder --chat; desktop.conf assistant=chat, docs/keeper.md) */
int kp_chat, kp_account;
static char chat_dir[200];                                   /* HOME/.local/share/devios/helpchat: the talk stays in the account's home */
static int account_number(void)                              /* the line of the account on the screen in the accounts file, 1 without one */
{
    char *d = 0, *l, uid[16] = "";
    size_t n = 0;
    int no = 0, k = 0;
    if (!vfs_read_all("/run/devios/account", (void **)&d, &n, 512) && d) { for (size_t i = 0; i < n && i < sizeof uid - 1 && d[i] > ' '; i++) uid[k++] = d[i]; uid[k] = 0; }
    kmfree(d);
    d = 0;
    if (!uid[0] || vfs_read_all("/etc/devios/accounts", (void **)&d, &n, 65536) || !d) { kmfree(d); return 1; }
    l = d;
    for (int i = 0; l && *l; ) {
        char *nl = strchr(l, '\n'), *c = strchr(l, ':');
        if (nl) *nl = 0;
        if (*l && *l != '#' && c) {
            i++;
            size_t ul = strlen(uid);
            if (!strncmp(c + 1, uid, ul) && c[1 + ul] == ':') { no = i; break; }
        }
        l = nl ? nl + 1 : 0;
    }
    kmfree(d);
    return no ? no : 1;
}
static void chat_begin(void)
{
    const char *h = dv_getenv("HOME");
    kp_chat = act_chat = 1;                                  /* the actions: its few only */
    kp_account = account_number();
    ksnprintf(chat_dir, sizeof chat_dir, "%s/" KP_CHAT_DIR, h && h[0] == '/' && strlen(h) < 120 ? h : "/home/user");
    vfs_mkdir_p(chat_dir, 0700);
    char w[220];
    ksnprintf(w, sizeof w, "%s/window", chat_dir);
    vfs_mkdir_p(w, 0700);
    klog(KLOG_INFO, "chat: account %d, the Help chat starts", kp_account);
}

#define EXIT_NOFENCE 120                                     /* the child's ends: the fence is not ready yet, there is none, it would not */
static int child(char *prog, const char *dir, const char *tmp, int in, int out, int lg, int unfenced)
{
    static struct dvf_policy p;
    static char e1[120], e2[120], e3[240], e4[240], e5[40];
    const char *d = dv_getenv("WAYLAND_DISPLAY"), *x = dv_getenv("XDG_RUNTIME_DIR");
    ksnprintf(e1, sizeof e1, "WAYLAND_DISPLAY=%s", d ? d : "wayland-0");
    ksnprintf(e2, sizeof e2, "XDG_RUNTIME_DIR=%s", x ? x : "/run/user/0");
    const char *talks = kp_chat ? chat_dir : KP_TALKS;
    ksnprintf(e3, sizeof e3, "HOME=%s", talks);
    ksnprintf(e4, sizeof e4, "DV_STATE_DIR=%s/window", talks);
    ksnprintf(e5, sizeof e5, "DV_CHAT=%d", kp_chat ? kp_account : 0);       /* the window's plain look and the account's number for its log */
    char *av[] = { prog, 0 };
    char *ev[] = { e1, e2, e3, e4, (char *)"PATH=/usr/bin:/bin", (char *)"TMPDIR=/tmp", (char *)"DV_KEEPER=1", e5, kcmdline_has("chat.marks") ? (char *)"DV_CMDLINE=chat.marks=1" : 0, 0 };
    in = (int)dv_fcntl(in, 0, 10);                           /* F_DUPFD: out of the way of 0 to 3 */
    out = (int)dv_fcntl(out, 0, 10);
    lg = (int)dv_fcntl(lg, 0, 10);
    dv_syscall(33, in, 0, 0, 0, 0, 0);
    dv_syscall(33, lg, 1, 0, 0, 0, 0);
    dv_syscall(33, lg, 2, 0, 0, 0, 0);
    dv_syscall(33, out, KP_FD_OUT, 0, 0, 0, 0);
    p.size = sizeof p;
    p.flags = DVFP_WAYLAND | DVFP_SOUND | DVFP_RO_PROJECT;
    strlcpy(p.project, dir, sizeof p.project);
    strlcpy(p.data, talks, sizeof p.data);
    strlcpy(p.tmp, tmp, sizeof p.tmp);
    if (!*dir) strlcpy(p.exec[0], prog, sizeof p.exec[0]);
    p.report_fd = lg;
    long r = unfenced ? 0 : dv_fence(DVF_ENTER, &p);         /* "Run DeviBuilder outside the fence" (OWN_UNFENCED): an ordinary program of the session */
    if (r) { klog(KLOG_WARN, TAG ": no fence around the window (%s)", kstrerror((int)-r)); return EXIT_NOFENCE + (r == -EAGAIN ? 0 : r == -ENOSYS ? 1 : 2); }
    dv_fcntl(KP_FD_OUT, DV_F_SETFD, 0);
    dv_syscall(59, (long)prog, (long)av, (long)ev, 0, 0, 0);
    return 127;
}

static void clean_tmp(const char *p)                         /* a new empty folder: what the last one left goes */
{
    struct vfs_dirent de;
    char f[400];
    int err = 0;
    for (int i = 0; i < 2; i++) {
        vfs_file *d = vfs_open(p, 0200000, 0, &err);
        while (d && vfs_readdir(d, &de) > 0) if (strcmp(de.name, ".") && strcmp(de.name, "..")) { ksnprintf(f, sizeof f, "%s/%s", p, de.name); dv_unlink(f); }
        if (d) vfs_close(d);
    }
    vfs_mkdir_p(p, 0700);
}

static int start(void)
{
    int to[2] = { -1, -1 }, from[2] = { -1, -1 }, lg[2] = { -1, -1 };
    char prog[200], dir[200], tmp[100];
    memset(&V, 0, sizeof V);
    up_at = 0;
    int n = kp_chat ? 0 : ver_due(prog, sizeof prog, dir, sizeof dir);      /* the Help chat: always the window DeviOS came with */
    if (kp_chat) { strlcpy(prog, KP_ORIGINAL, sizeof prog); dir[0] = 0; }
    struct which w;
    which_read(&w);
    struct vfs_stat st;
    if (!n && !vfs_stat(prog, &st) && !(st.mode & 0111)) vfs_chmod(prog, 0755);                /* a system started from the network has modes for /usr/bin only */
    ksnprintf(tmp, sizeof tmp, "%s/%s", KP_DIR, kp_chat ? "tmp-chat" : "tmp");
    clean_tmp(tmp);
    if (!kp_chat) vfs_mkdir_p(KP_TALKS "/window", 0700);
    if (dv_pipe2(to, DV_O_CLOEXEC) || dv_pipe2(from, DV_O_CLOEXEC) || dv_pipe2(lg, DV_O_CLOEXEC)) {
        for (int i = 0; i < 2; i++) { if (to[i] >= 0) dv_close(to[i]); if (from[i] >= 0) dv_close(from[i]); if (lg[i] >= 0) dv_close(lg[i]); }
        return -EMFILE;
    }
    talks_in();                                              /* the account's talks (kp_talks.c) */
    int out = os_unfenced();
    int pid = (int)dv_syscall(57, 0, 0, 0, 0, 0, 0);
    if (!pid) dv_exit_group(child(prog, dir, tmp, to[0], from[1], lg[1], out));
    dv_close(to[0]); dv_close(from[1]); dv_close(lg[1]);
    if (pid < 0) { dv_close(to[1]); dv_close(from[0]); dv_close(lg[0]); return pid; }
    V.pid = pid;
    V.ver = n;
    V.changed = n != 0;
    V.trial = n && w.trying == n;
    V.t0 = V.t_seen = V.t_alive = clock_ms();
    hidden = 0;
    kp_open(&K, from[0], to[1], 1);
    if (logfd >= 0) { ui_unwatch_fd(logfd); dv_close(logfd); }
    logfd = lg[0];
    log_room = KP_LOG_BURST;
    dv_fcntl(logfd, DV_F_SETFL, DV_O_NONBLOCK);
    ui_watch_fd(logfd, DV_POLLIN, on_log, 0);
    klog(KLOG_INFO, TAG ": version %d%s starts (pid %d)%s", n, V.trial ? ", on trial," : "", pid, out ? " outside the fence" : "");
    hello(ver_newer(n));
    return 0;
}

void kp_start(void) { if (!prep) { due = 1; due_at = clock_ms(); } kp_wake(); }

void window_end(const char *why)
{
    struct kp_w w = { 0 };
    if (!V.pid || V.asked) return;
    V.asked = 1;
    V.t_bye = clock_ms();
    klog(KLOG_INFO, TAG ": the window is asked to end: %s", why);
    kp_t(&w, why, -1);
    if (kp_send(&K, K_BYE, 0, &w)) V.t_bye = 0;              /* it takes nothing: at once */
}

void window_hide(int on)
{
    if (!V.pid) { if (!on) kp_start(); return; }
    kp_send(&K, on ? K_HIDE : K_SHOW, 0, 0);
    hidden = 0;
}
int window_hidden(void) { return hidden || !V.pid || !V.up; }

void say(const char *fmt, ...)
{
    char b[600];
    struct kp_w w = { 0 };
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvsnprintf(b, sizeof b, fmt, ap);
    __builtin_va_end(ap);
    if (!V.pid || V.asked) { strlcpy(ver_say, b, sizeof ver_say); return; }                    /* the next one says it */
    kp_t(&w, b, -1);
    kp_send(&K, K_SAY, 0, &w);
}

static const char *odd;                                      /* what the log says about it, when the owner reads "did something it may not do" */
/* The process has ended, or is ended now.  why: 0 it went by itself */
static void ended(const char *why)
{
    int st = 0;
    if (why) dv_kill(V.pid, 9);
    long r;
    do r = dv_syscall(61, V.pid, (long)&st, 0, 0, 0, 0); while (r == -EINTR);
    int code = r < 0 ? 255 : st & 127 ? 128 + (st & 127) : st >> 8 & 255, ok = V.asked || (V.bye && (!code || why));
    klog(KLOG_INFO, TAG ": version %d ended after %d s (%d)%s%s", V.ver, (int)((clock_ms() - V.t0) / 1000), code, why ? ": " : "", odd ? odd : why ? why : "");
    odd = 0;
    for (int i = 0; i < 16 && logfd >= 0; i++) on_log(logfd, 0, 0);
    talks_out(1);                                            /* what it saved last goes to the account's copy */
    if (logfd >= 0) { ui_unwatch_fd(logfd); dv_close(logfd); logfd = -1; }
    kp_close(&K);
    watch();
    ask_drop_all();
    V.pid = 0;
    if (code >= EXIT_NOFENCE && code <= EXIT_NOFENCE + 2) {
        if (code == EXIT_NOFENCE) {                          /* right after an update: up to a minute and a half */
            splash("Waiting a moment: the fence around DeviBuilder was just renewed. It opens by itself.");
            V.trial = 0;
            due = 1;
            due_at = clock_ms() + 3000;
            return;
        }
        no_fence = 1;
        splash("DeviBuilder needs the fence of this DeviOS and did not get it, so it does not start. Restart the computer; if that does not help, update DeviOS.");
        return;
    }
    if (prep) return;
    ver_ended(why ? why : code > 128 ? "crashed" : "ended by itself", !ok);
    V.trial = V.pid ? V.trial : 0;
}

static void watchdog(void)
{
    uint64_t now = clock_ms();                               /* later than everything in V */
    if (!V.pid) return;
    if (V.asked && now - V.t_bye > KP_BYE_MS) { ended("did not end when it was asked to"); return; }
    if (V.asked) return;
    if (!V.hello && now - V.t0 > KP_HELLO_MS) { ended("did not start"); return; }
    if (!V.up && now - V.t0 > KP_UP_MS) { ended("showed no window"); return; }
    if (!V.up) { if (now - V.t0 > 2500) splash(kp_chat ? "The Help chat is starting." : "DeviBuilder is starting."); return; }
    if (V.bye) { if (now - V.t_bye > KP_BYE_MS) ended("did not end after its window was closed"); return; }
    if (now - V.t_alive >= KP_ALIVE_MS) { V.t_alive = now; kp_send(&K, K_ALIVE, 0, 0); }
    if ((now > V.t_seen && now - V.t_seen > KP_DEAD_MS) || kp_stuck(&K) > KP_DEAD_MS) ended("hung");
}

/* ------------------------------------------------------------ its messages about itself; the rest is asked in kp_ask.c */
static void message(struct kp_msg *m)
{
    struct kp_r r = kp_fields(m);
    char t[100];
    uint32_t n;
    if (!V.hello && m->type != W_HELLO) { ended("did not say what it speaks"); return; }
    switch (m->type) {
    case W_HELLO:
        if (V.hello) return;
        n = kp_gu(&r);
        strlcpy(t, kp_gt(&r, 80, 0), sizeof t);
        if (r.bad || !name_plain(t, 80)) strlcpy(t, "?", sizeof t);
        klog(KLOG_INFO, TAG ": \"%s\" speaks contract %d", t, (int)n);
        if (!kp_speaks(n)) { strlcpy(ver_say, kp_too_old(n), sizeof ver_say); ended("speaks another language than this keeper"); return; }
        V.hello = 1;
        return;
    case W_UP:
        if (V.up) return;
        V.up = 1;
        V.t_seen = clock_ms();
        klog(KLOG_INFO, TAG ": the window is up after %d ms", (int)(clock_ms() - V.t0));
        splash_gone();
        up_at = V.t_seen;
        { struct kp_w w = { 0 }; kp_u(&w, 1); kp_send(&K, K_NEWS, 0, &w); }     /* the button for what was copied: whether there is any we learn only when it is asked for */
        return;
    case W_ALIVE: V.t_seen = clock_ms(); return;
    case W_SAVED: return;                                    /* its end follows */
    case W_BYE: if (!V.bye) { V.bye = 1; V.t_bye = clock_ms(); card_drop(0); } return;
    case W_HIDDEN: hidden = 1; return;
    default: if (V.up && !V.bye && !V.asked) ask(m); else if (m->id) kp_end(&K, m->id, -EAGAIN, 0, "");
    }
}

/* ------------------------------------------------------------ the loop */
/* 1: it is one that needs no DeviBuilder's window */
static int word(const char *a)
{
    if (!strcmp(a, "--protect")) os_switch();
    else if (!strcmp(a, "--full")) os_full_switch();
    else if (!strcmp(a, "--fence")) os_fence_switch();
    else if (!strcmp(a, "--app-fences")) app_fences();
    else if (!strcmp(a, "--changes")) os_list();
    else if (!strcmp(a, "--versions")) ver_list();
    else if (!strcmp(a, "--own-ask")) os_begin();
    else if (!strcmp(a, "--undo-all")) os_undo_all();
    else if (!strcmp(a, "--undo-back")) os_undo_back();
    else return 0;
    return 1;
}
static void started_again(const char *a)
{
    klog(KLOG_INFO, TAG ": started once more%s%.20s", *a ? " " : "", a);
    if (kp_chat) a = "";                                     /* the Help chat: only comes to the front */
    if (word(a)) return;
    if (!strcmp(a, "--original")) ver_original();
    else if (no_fence) quit_now = 1;
    else if (V.pid && V.up && !V.bye) window_hide(0);
    else if (!V.pid && !due) kp_start();
}

static int posted;
static void nothing(void *arg) { (void)arg; posted = 0; }
void kp_wake(void) { if (!posted) { posted = 1; ui_post(nothing, 0); } }

static void on_time(int fd, int re, void *arg)
{
    uint64_t n;
    (void)re; (void)arg;
    dv_read(fd, &n, sizeof n);
    log_room = KMIN(log_room + KP_LOG_RATE * (pace ? 1 : 5) / 5, (int64_t)KP_LOG_BURST);
}
static void set_pace(int quick)                              /* five times a second while something goes on, once else */
{
    if (tfd < 0 && (tfd = (int)dv_syscall(283, 1, 04000 | 02000000, 0, 0, 0, 0)) >= 0) { pace = -1; ui_watch_fd(tfd, DV_POLLIN, on_time, 0); }        /* timerfd */
    if (tfd < 0 || pace == quick) return;
    long ns = quick ? 200000000 : 999000000, t[4] = { 0, ns, 0, ns };
    dv_syscall(286, tfd, 0, (long)t, 0, 0, 0);
    pace = quick;
}

static void turn(void)
{
    uint64_t now = clock_ms();
    struct kp_msg *m;
    if (V.pid) talks_out(0);
    if (K.rfd >= 0) {
        kp_run(&K);
        for (uint64_t t = now; K.rfd >= 0 && clock_ms() - t < 40 && (m = kp_next(&K)); ) { message(m); kp_free(m); }
        if (K.in) kp_wake();                                 /* more waits: after the windows had their turn */
        else if (K.rfd >= 0 && K.err) { odd = K.err == KP_E_GONE ? 0 : kp_err(K.err); ended(K.err == KP_E_GONE ? 0 : "did something it may not do"); }
    }
    if (V.pid) {                                             /* gone without a word, its pipe held by nobody we know */
        struct { int pad[32]; } si;
        memset(&si, 0, sizeof si);
        if (!dv_syscall(247, 1, V.pid, (long)&si, 4 | 1 | 0x1000000, 0, 0) && si.pad[0] == 17 && !K.in) ended(0);          /* waitid, looking only */
    }
    if (K.bout < KP_MB) net_run();
    ask_tick();
    act_tick();
    card_tick();
    os_tick();
    ver_tick();
    watchdog();
    if (up_at && V.up && clock_ms() > up_at + 900) { up_at = 0; ver_up(); }        /* its window lies on top now, and the question comes over it */
    if (due && !V.pid && clock_ms() >= due_at) {
        due = 0;
        int r = start();
        if (r) { klog(KLOG_ERR, TAG ": the window could not be started (%s)", kstrerror(-r)); due = 1; due_at = clock_ms() + 2000; }
    }
    if (prep == 1 && (!V.pid || clock_ms() - prep_at > 1700)) ready();
    if (prep == 2 && clock_ms() - prep_at > 15000) { prep = 0; if (!V.pid) kp_start(); }              /* nothing came of it */
    if (K.rfd >= 0) kp_run(&K);
    watch();
    watch_net();
    int busy = due || prep == 1 || (V.pid && (!V.up || V.asked || V.bye)) || card_up(0) || card_up(1) || jobs_on() || act_running() || ask_busy() || os_busy();
    set_pace(busy);
    if (!V.pid && !due && !prep && !no_fence && !sw && !card_up(0) && !card_up(1) && !ask_busy() && !os_busy() && !act_running() && !wm_win_count()) quit_now = 1;
}

/* The program that draws the screen has ended: a crash, or a changed one takes its place, and then somebody has to ask "Keep it?".  The toolkit cannot
 * connect again, so this process starts itself anew as soon as there is a desktop; dv-session goes on knowing it by its number. */
static int line_dead(void)
{
    if (!S) return 0;
    while (dvwl_read(S) > 0) { }
    return dvwl_error(S) != 0;
}
static void once_more(char **argv)
{
    static char *ev[64];
    int n = 0, err = 0, open = V.pid && !V.bye;
    klog(KLOG_WARN, TAG ": the desktop is gone; waiting for the next one");
    if (V.pid) {                                             /* its line is dead too: it has saved its talk with every message */
        window_end("the desktop ends");
        for (uint64_t t = clock_ms(); clock_ms() - t < 1500 && !K.err; dv_sleep_ms(20)) kp_run(&K);
        dv_kill(V.pid, 9);
    }
    for (int i = 0; dv_environ[i] && n < 63; i++) if (strncmp(dv_environ[i], "DV_RESTORE=", 11)) ev[n++] = dv_environ[i];
    for (int i = 0; i < 240; i++) {
        struct dvwl_conn *c = dvwl_connect(0, &err);
        if (c) {
            int up = dvwl_roundtrip(c) >= 0;
            dvwl_disconnect(c);
            if (up) {
                char *av[] = { argv[0], (char *)(open ? "" : "--own-ask"), 0 };
                dv_sleep_ms(500);
                dv_syscall(59, (long)"/usr/bin/dv-builder", (long)av, (long)ev, 0, 0, 0);
                break;
            }
        }
        dv_sleep_ms(250);
    }
    dv_exit_group(1);
}

static int pass_on(const char *a)                            /* to dv-session, which knows whether one runs.  0: it took it */
{
    struct sb o = { 0 };
    char *av[] = { (char *)"/usr/bin/app", (char *)"launch", (char *)(kp_chat ? "helpchat" : "devibuilder"), (char *)(*a && !kp_chat ? a : 0), 0 };
    int r = job_quick(av, &o, 5000);
    if (r) klog(KLOG_WARN, TAG ": dv-session did not take the start (%d) %s", r, o.p ? o.p : "");
    sb_free(&o);
    return r;
}

int main(int argc, char **argv)
{
    const char *a = argc > 1 ? argv[1] : "", *id = dv_getenv("DV_APP_ID");
    if (argc == 3 && !strcmp(a, "--largest")) return find_main(argv[2]);
    if (!strcmp(a, "--diag") || !strcmp(a, "--watch")) return diag_main(argc - 1, argv + 1);      /* kp_diag.c: read-only, no desktop */
    if (!strcmp(a, "--own-ask") && !os_begin_needed()) return 0;          /* the boot job: a "Keep it?" to ask */
    static const char *const words[] = { "--original", "--protect", "--full", "--fence", "--changes", "--versions", "--own-ask", "--undo-all", "--undo-back", "--app-fences" };
    int known = 0;
    if (!strcmp(a, "--chat")) { kp_chat = 1; a = ""; }       /* the Help chat: nothing else of DeviBuilder's with it */
    for (int i = 0; i < (int)KARRAY_SIZE(words); i++) known |= !strcmp(a, words[i]);
    if (!known) a = "";
    if ((!id || strcmp(id, kp_chat ? "helpchat" : "devibuilder")) && !dv_getenv("DV_KEEPER_ALONE") && !pass_on(a)) return 0;
    vfs_mkdir_p(KP_DIR, 0700);
    if (kp_chat) chat_begin();
    int lock = dv_open(kp_chat ? KP_DIR "/one-chat" : KP_DIR "/one", O_RDWR | DV_O_CREAT | DV_O_CLOEXEC, 0600);
    for (int i = 0; lock >= 0 && dv_syscall(73, lock, 2 | 4, 0, 0, 0, 0) == -EAGAIN; i++) {    /* flock: the one before is on its way out, or it runs */
        if (i == 40) { klog(KLOG_WARN, TAG ": another one runs already"); return 0; }
        dv_sleep_ms(100);
    }
    int r = ui_init(argc, argv, kp_chat ? "helpchat" : "devibuilder");
    if (r) { klog(KLOG_ERR, "dv-builder: no desktop (%s)", kstrerror(-r)); return 1; }
    session_start();
    act_start();
    if (!kp_chat) trash_sweep();                             /* projects deleted more than 7 days ago (kp_ask.c) */
    set_pace(1);
    klog(KLOG_INFO, TAG ": up");
    if (!kp_chat) os_begin();
    if (!word(a)) {
        if (ui_restore_pending() > 0) splash(kp_chat ? "The Help chat is starting." : "DeviBuilder is starting.");      /* after an update: it takes the place of the old window, which would stand there as one that "did not come back" */
        /* no "is starting" yet (watchdog(), after 2.5 s): a window that comes and goes just before the real one makes the shell give the focus, and the
         * place in front, to somebody else */
        if (*a) ver_original();
        kp_start();
    }
    while (!quit_now) {                                      /* ui_run() would end with the last window */
        uint64_t t = clock_us();
        desktop_iterate();
        if (clock_us() - t < 100 && line_dead()) once_more(argv);        /* a dead line makes it return at once */
        turn();
    }
    if (V.pid) { window_end("DeviBuilder ends"); for (uint64_t t = clock_ms(); V.pid && clock_ms() - t < 1500; ) { kp_run(&K); if (K.err) break; dv_sleep_ms(20); } if (V.pid) dv_kill(V.pid, 9); }
    klog(KLOG_INFO, TAG ": ends");
    return 0;
}
