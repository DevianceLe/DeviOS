/* t_link.c -- whom the Task Manager talks to: the compositor (dv_tasks_v1, user/comp/wl_tasks.h), the session manager
 * (/run/dv-session.sock, as the `app` command) and the .desktop files. */
#include "tasks.h"
#include "dvwl.h"
#include "dvwl_protocols.h"
#include "sessctl.h"

/* ------------------------------------------------------------ the compositor, on a connection of our own */
static const struct dvwl_msg t_rq[] = { { "list", "", 0, 1, 0 }, { "close", "u", 0, 1, 0 }, { "show", "u", 0, 1, 0 } };
static const struct dvwl_msg t_ev[] = { { "window", "uissu", 0, 1, 0 }, { "done", "", 0, 1, 0 } };
static const struct dvwl_interface I_tasks = { "dv_tasks_v1", 1, 3, t_rq, 2, t_ev };
struct win wins[MAXW];
int nwins, comp_there;
static struct win in[MAXW];
static int nin;
static struct dvwl_conn *C;
static struct dvwl_obj *T;
static uint64_t tried;

static void on_tasks(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
{
    (void)data; (void)o;
    if (op == 1) {
        memcpy(wins, in, sizeof wins[0] * (size_t)nin);
        nwins = nin;
        nin = 0;
        progs_group();
        progs_refresh();
        return;
    }
    if (nin >= MAXW) return;
    struct win *w = &in[nin++];
    w->h = a[0].u;
    w->pid = a[1].i;
    strlcpy(w->app, a[2].s ? a[2].s : "", sizeof w->app);
    strlcpy(w->title, a[3].s ? a[3].s : "", sizeof w->title);
    w->st = a[4].u;
}
static void on_reg(void *data, struct dvwl_obj *o, uint32_t op, const union dvwl_arg *a)
{
    (void)data;
    if (op != WL_REGISTRY_EV_GLOBAL || T || !a[1].s || strcmp(a[1].s, "dv_tasks_v1")) return;
    T = dvwl_send(o, WL_REGISTRY_BIND, a[0].u, &I_tasks, 1u);
    if (T) dvwl_set_dispatch(T, on_tasks, 0);
}
static void drop(void)
{
    if (comp_there) tried = 0;                   /* it was there: a new compositor is asked at the next tick */
    if (C) { ui_unwatch_fd(dvwl_fd(C)); dvwl_disconnect(C); }
    C = 0;
    T = 0;
    comp_there = nwins = nin = 0;
}
static void on_fd(int fd, int revents, void *arg)
{
    int r;
    (void)fd; (void)revents; (void)arg;
    while ((r = dvwl_read(C)) > 0) { }
    dvwl_dispatch_pending(C);
    if (!r || dvwl_error(C)) drop();
}
void comp_ask(void)
{
    int err = 0;
    if (!C && (!tried || clock_ms() - tried > 20000)) {     /* a compositor before this protocol: looked at again now and then */
        tried = clock_ms();
        if (!(C = dvwl_connect(0, &err))) return;
        dvwl_set_dispatch(dvwl_send(dvwl_display(C), WL_DISPLAY_GET_REGISTRY), on_reg, 0);
        if (dvwl_roundtrip(C) || !T) { klog(KLOG_WARN, "tasks: the compositor does not tell its windows"); drop(); return; }
        comp_there = 1;
        ui_watch_fd(dvwl_fd(C), DV_POLLIN, on_fd, 0);
    }
    if (T) { dvwl_send(T, 0); dvwl_flush(C); }
}
void comp_close(uint32_t h) { if (T) { dvwl_send(T, 1, h); dvwl_flush(C); } }
void comp_show(uint32_t h) { if (T) { dvwl_send(T, 2, h); dvwl_flush(C); } }

/* ------------------------------------------------------------ the session manager */
int session_cmd(const char *const *av, int n, char *out, size_t cap)
{
    struct dv_sockaddr_un a;
    uint8_t b[512];
    uint32_t l = 4;
    size_t got = 0;
    out[0] = 0;
    for (int i = 0; i < n; i++) {
        size_t k = strlen(av[i]) + 1;
        if (l + k > sizeof b) return -E2BIG;
        memcpy(b + l, av[i], k);
        l += (uint32_t)k;
    }
    put_le32(b, l - 4);
    int fd = dv_socket(DV_AF_UNIX, DV_SOCK_STREAM | DV_SOCK_CLOEXEC | DV_SOCK_NONBLOCK, 0), st = -EIO;
    if (fd < 0) return fd;
    memset(&a, 0, sizeof a);
    a.family = DV_AF_UNIX;
    strlcpy(a.path, SESS_SOCK, sizeof a.path);
    if (dv_connect(fd, &a, sizeof a) < 0 || dv_write(fd, b, l) != (long)l) { dv_close(fd); return -EIO; }
    for (;;) {                                  /* its text, a NUL, the status digit */
        struct dv_pollfd p = { fd, DV_POLLIN, 0 };
        if (dv_poll(&p, 1, 700) <= 0) { st = -ETIMEDOUT; break; }
        char r[2048];
        long k = dv_read(fd, r, sizeof r), z = 0;
        if (k == -EINTR || k == -EAGAIN) continue;
        if (k <= 0) break;
        while (z < k && r[z]) z++;
        size_t c = (size_t)z < cap - 1 - got ? (size_t)z : cap - 1 - got;
        memcpy(out + got, r, c);
        got += c;
        out[got] = 0;
        if (z == k) continue;
        if (z + 1 < k) st = r[z + 1] - '0';
        else { p.revents = 0; dv_poll(&p, 1, 700); if (dv_read(fd, r, 1) == 1) st = r[0] - '0'; }
        break;
    }
    dv_close(fd);
    return st;
}

/* ------------------------------------------------------------ the .desktop files */
#define APPS "/usr/share/applications"
struct man mans[MAXM];
int nmans;

static int yes(const char *v) { return !strcmp(v, "true") || !strcmp(v, "1"); }
static void man_read(const char *file, size_t idlen)
{
    static char t[16384];
    char path[320];
    struct man *m = &mans[nmans];
    ksnprintf(path, sizeof path, APPS "/%s", file);
    if (nmans >= MAXM || idlen >= sizeof m->id || rd_file(path, t, sizeof t) <= 0) return;
    memset(m, 0, sizeof *m);
    memcpy(m->id, file, idlen);
    int in_entry = 0;
    for (char *l = t, *e; l && *l; l = e ? e + 1 : 0) {
        if ((e = strchr(l, '\n'))) *e = 0;
        if (*l == '[') { in_entry = !strncmp(l, "[Desktop Entry]", 15); continue; }
        char *v = strchr(l, '=');
        if (!in_entry || !v) continue;
        for (char *k = v; k > l && k[-1] == ' '; ) *--k = 0;
        *v++ = 0;
        while (*v == ' ') v++;
        if (!strcmp(l, "Name")) strlcpy(m->name, v, sizeof m->name);
        else if (!strcmp(l, "Icon")) strlcpy(m->icon, v, sizeof m->icon);
        else if (!strcmp(l, "Comment")) strlcpy(m->comment, v, sizeof m->comment);
        else if (!strcmp(l, "StartupWMClass")) strlcpy(m->wmclass, v, sizeof m->wmclass);
        else if (!strcmp(l, "NoDisplay")) m->nodisplay = yes(v);
        else if (!strcmp(l, "X-DeviOS-Autostart")) m->autostart = yes(v);
        else if (!strcmp(l, "Exec")) { char *s = strchr(v, ' '); if (s) *s = 0; strlcpy(m->exec, v, sizeof m->exec); }
    }
    if (m->name[0]) nmans++;
}
int man_scan(void)                              /* 1: the list is a new one */
{
    static char names[MAXM][64];
    int err = 0, n = 0, same = 1;
    vfs_file *d = vfs_open(APPS, O_RDONLY | O_DIRECTORY, 0, &err);
    struct vfs_dirent e;
    if (!d) return 0;
    while (n < MAXM && vfs_readdir(d, &e) > 0) {
        size_t l = strlen(e.name);
        if (l < 9 || l >= sizeof names[0] || strcmp(e.name + l - 8, ".desktop")) continue;
        if (strcmp(names[n], e.name)) { same = 0; strlcpy(names[n], e.name, sizeof names[n]); }
        n++;
    }
    vfs_close(d);
    static int had;
    if (same && n == had) return 0;
    had = n;
    nmans = 0;
    for (int i = 0; i < n; i++) man_read(names[i], strlen(names[i]) - 8);
    return 1;
}
struct man *man_id(const char *id)
{
    if (!id || !*id) return 0;
    for (int i = 0; i < nmans; i++) if (!strcasecmp(mans[i].id, id)) return &mans[i];
    for (int i = 0; i < nmans; i++) if (mans[i].wmclass[0] && !strcasecmp(mans[i].wmclass, id)) return &mans[i];
    return 0;
}
struct man *man_exec(const char *exe)
{
    for (int i = 0; exe && *exe && i < nmans; i++) if (!strcmp(mans[i].exec, exe)) return &mans[i];
    return 0;
}
int man_icon(struct man *m)
{
    static const char *const nm[UI_ICON_COUNT] = {              /* ui_app.c's names of the built-in ones */
        "", "terminal", "editor", "settings", "browser", "installer", "files", "folder", "file", "text", "image", "audio",
        "program", "network", "volume", "disk", "usb", "info", "warning", "error", "question", "lock", "back", "forward",
        "reload", "home" };
    if (m->ic) return m->ic;
    for (int i = 1; i < UI_ICON_COUNT; i++) if (!strcmp(m->icon, nm[i])) m->ic = i;
    if (!m->ic) m->ic = ui_app_theme_icon(m->icon[0] ? m->icon : m->id);
    if (!m->ic) m->ic = UI_ICON_PROGRAM;
    return m->ic;
}
