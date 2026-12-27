/* set_lib.c -- files, settings, other programs and small questions, for every page (set.h). */
#include "set.h"
#include "input.h"

/* ------------------------------------------------------------ files */
char *rd(const char *path, size_t max)
{
    void *d = 0;
    size_t n = 0;
    if (vfs_read_all(path, &d, &n, max)) return 0;
    return d;                                                   /* it ends with a 0 */
}
int exists(const char *path) { struct vfs_stat st; return !vfs_stat(path, &st); }
int wr(const char *path, const char *text)
{
    int fd = dv_open(path, DV_O_WRONLY | DV_O_CLOEXEC, 0);
    if (fd < 0) return fd;
    long r = dv_write(fd, text, strlen(text));
    dv_close(fd);
    return r < 0 ? (int)r : 0;
}
/* fsync.  Not in libdvsys: every program links that, and dv-compositor may not change in this release (kernel/addons/desk/kdisp.c) */
static long to_disk(int fd) { long r; __asm__ volatile ("syscall" : "=a"(r) : "a"(74L), "D"((long)fd) : "rcx", "r11", "memory"); return r; }
int save(const char *path, const char *text, int mode)
{
    char tmp[200];
    ksnprintf(tmp, sizeof tmp, "%s.new", path);
    vfs_mkdir_p("/etc/devios", 0755);
    dv_unlink(tmp);
    int fd = dv_open(tmp, DV_O_WRONLY | DV_O_CREAT | DV_O_TRUNC | DV_O_CLOEXEC, mode);
    if (fd < 0) return fd;
    size_t n = strlen(text), o = 0;
    while (o < n) {
        long r = dv_write(fd, text + o, n - o);
        if (r <= 0) { dv_close(fd); dv_unlink(tmp); return r < 0 ? (int)r : -EIO; }
        o += (size_t)r;
    }
    to_disk(fd);                                 /* or a power cut could leave the new name with nothing in it */
    dv_close(fd);
    int r = dv_rename(tmp, path);
    if (r) dv_unlink(tmp);
    return r;
}
int field(const char *t, const char *key, char *out, size_t cap)
{
    size_t kl = strlen(key);
    out[0] = 0;
    for (const char *l = t; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : 0) {
        if (strncmp(l, key, kl) || l[kl] != ' ') continue;
        const char *v = l + kl + 1, *e = strchr(v, '\n');
        size_t n = e ? (size_t)(e - v) : strlen(v);
        if (n >= cap) n = cap - 1;
        memcpy(out, v, n);
        out[n] = 0;
        return 1;
    }
    return 0;
}
/* the last "key=value" line of a file */
int conf(const char *path, const char *key, char *out, size_t cap)
{
    char *t = rd(path, 65536);
    size_t kl = strlen(key);
    int ok = 0;
    out[0] = 0;
    for (char *l = t; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : 0) {
        if (strncmp(l, key, kl) || l[kl] != '=') continue;
        const char *v = l + kl + 1, *e = strchr(v, '\n');
        size_t n = e ? (size_t)(e - v) : strlen(v);
        while (n && (v[n - 1] == '\r' || v[n - 1] == ' ')) n--;
        if (n >= cap) n = cap - 1;
        memcpy(out, v, n);
        out[n] = 0;
        ok = 1;
    }
    kmfree(t);
    return ok;
}
long conf_n(const char *path, const char *key, long dflt)
{
    char b[32];
    return conf(path, key, b, sizeof b) && b[0] ? kstrtol(b, 0, 10) : dflt;
}
int conf_set(const char *path, const char *key, const char *value)
{
    struct vfs_stat st;
    int mode = vfs_stat(path, &st) ? 0644 : (int)(st.mode & 0777);
    char *t = rd(path, 65536);
    if (!t && exists(path)) return -EIO;                        /* never write over what could not be read */
    size_t kl = strlen(key), n = 0, cap = (t ? strlen(t) : 0) + kl + (value ? strlen(value) : 0) + 8;
    char *o = kmalloc(cap);
    if (!o) { kmfree(t); return -ENOMEM; }
    for (char *l = t; l && *l; ) {
        char *e = strchr(l, '\n');
        size_t m = e ? (size_t)(e - l) : strlen(l);
        if (strncmp(l, key, kl) || l[kl] != '=') { memcpy(o + n, l, m); n += m; o[n++] = '\n'; }
        l = e ? e + 1 : 0;
    }
    o[n] = 0;
    if (value) ksnprintf(o + n, cap - n, "%s=%s\n", key, value);
    int r = save(path, o, mode);
    kmfree(o);
    kmfree(t);
    return r;
}

/* ------------------------------------------------------------ /proc/devctl */
int devctl(const char *fmt, ...)
{
    char b[200];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    int n = kvsnprintf(b, sizeof b, fmt, ap);
    __builtin_va_end(ap);
    if (n < 0 || n >= (int)sizeof b) return -E2BIG;
    return wr("/proc/devctl", b);
}
int dc_field(const char *key, char *out, size_t cap)
{
    char *t = rd("/proc/devctl", 8192);
    int r = field(t, key, out, cap);
    kmfree(t);
    return r;
}
long dc_n(const char *key, long dflt)
{
    char b[64];
    return dc_field(key, b, sizeof b) ? kstrtol(b, 0, 10) : dflt;
}

/* ------------------------------------------------------------ words */
void size_text(uint64_t v, char *b, size_t cap)
{
    static const char *const u[] = { "bytes", "KB", "MB", "GB", "TB" };
    int k = 0;
    uint64_t x = v * 10;
    if (v < 1000) { ksnprintf(b, cap, "%u bytes", (unsigned)v); return; }
    while (x >= 10000 && k < 4) { x /= 1000; k++; }
    if (x >= 1000) ksnprintf(b, cap, "%u %s", (unsigned)(x / 10), u[k]);
    else ksnprintf(b, cap, "%u.%u %s", (unsigned)(x / 10), (unsigned)(x % 10), u[k]);
}
void say_error(const char *what, int err)
{
    char m[300];
    ksnprintf(m, sizeof m, "%s\n(%s)", what, kstrerror(err));
    klog(KLOG_WARN, "settings: %s (%s)", what, kstrerror(err));
    ui_message_box(set_win, "Settings", m, UI_ICON_ERROR, 0, 0, 0);
}

void cmd_say(const char *what, int rc)
{
    klog(KLOG_INFO, "settings: %s%s", what, rc < 0 ? " failed" : "");
    if (rc < 0) say_error("That could not be changed.", rc);
}

/* ------------------------------------------------------------ other programs */
#define NR_dup2   33
#define NR_fork   57
#define NR_execve 59
#define NR_wait4  61
#define NR_setsid 112
static long launch_fd(char *const *av, int out, int own)
{
    long pid = dv_syscall(NR_fork, 0, 0, 0, 0, 0, 0);
    if (pid) return pid;
    int nul = dv_open("/dev/null", 2, 0);
    if (own) dv_syscall(NR_setsid, 0, 0, 0, 0, 0, 0);
    if (nul >= 0) dv_syscall(NR_dup2, nul, 0, 0, 0, 0, 0);
    if (out >= 0) { dv_syscall(NR_dup2, out, 1, 0, 0, 0, 0); dv_syscall(NR_dup2, out, 2, 0, 0, 0, 0); }
    dv_syscall(NR_execve, (long)av[0], (long)av, (long)dv_environ, 0, 0, 0);
    dv_exit_group(127);
}
int start_program(const char *const *av) { return (int)launch_fd((char *const *)av, -1, 1); }
int run_wait(struct job *j)
{
    char *av[11];
    int p[2], st = 0;
    for (int i = 0; i < j->argc; i++) av[i] = j->argv[i];
    av[j->argc] = 0;
    size_t cap = 256 * 1024;
    if (!j->out && !(j->out = kmalloc(cap + 1))) return j->rc = -ENOMEM;
    j->n = 0;
    j->out[0] = 0;
    int r = dv_pipe2(p, DV_O_CLOEXEC);
    if (r < 0) return j->rc = r;
    long pid = launch_fd(av, p[1], 0);
    dv_close(p[1]);
    if (pid < 0) { dv_close(p[0]); return j->rc = (int)pid; }
    char spill[512];
    for (;;) {
        long n = j->n < cap ? dv_read(p[0], j->out + j->n, cap - j->n) : dv_read(p[0], spill, sizeof spill);
        if (n == -EINTR) continue;
        if (n <= 0) break;
        if (j->n < cap) j->n += (size_t)n;
    }
    j->out[j->n] = 0;
    dv_close(p[0]);
    while ((r = (int)dv_syscall(NR_wait4, pid, (long)&st, 0, 0, 0, 0)) == -EINTR) { }
    j->rc = r < 0 ? r : (st & 127) ? 128 + (st & 127) : (st >> 8 & 255);
    return j->rc;
}
static void job_end(void *a)
{
    struct job *j = a;
    if (set_win && ui_window_alive(set_win) && j->done) { j->done(j); form_refresh(); }
    kmfree(j->out);
    kmfree(j);
}
static void job_thread(void *a)
{
    struct job *j = a;
    if (j->work) j->work(j);
    else run_wait(j);
    ui_post(job_end, j);
}
int job_work(void (*work)(struct job *), void (*done)(struct job *), int arg)
{
    struct job *j = kzalloc(sizeof *j);
    if (!j) return -ENOMEM;
    j->work = work; j->done = done; j->arg = arg;
    int r = ui_task_spawn(job_thread, j);
    if (r < 0) kmfree(j);
    return r < 0 ? r : 0;
}
int job_run(void (*done)(struct job *), int arg, const char *a0, const char *a1, const char *a2, const char *a3, const char *a4)
{
    const char *a[5] = { a0, a1, a2, a3, a4 };
    struct job *j = kzalloc(sizeof *j);
    if (!j) return -ENOMEM;
    for (int i = 0; i < 5 && a[i]; i++) strlcpy(j->argv[j->argc++], a[i], sizeof j->argv[0]);
    j->done = done; j->arg = arg;
    int r = ui_task_spawn(job_thread, j);
    if (r < 0) kmfree(j);
    return r < 0 ? r : 0;
}

/* ------------------------------------------------------------ questions */
static void (*ask_fn)(int);
static int ask_arg;
void ask(const char *title, const char *text, const char *yes, void (*fn)(int), int arg)
{
    const char *b[2] = { yes, "Cancel" };
    ask_fn = fn;
    ask_arg = arg;
    ui_message_box(set_win, title, text, UI_ICON_QUESTION, b, 2, CMD_ASK);
}
static void (*file_fn)(const char *, int);
static int file_arg;
void ask_file(const char *title, const char *start, const char *filter, void (*fn)(const char *, int), int arg)
{
    file_fn = fn;
    file_arg = arg;
    ui_file_dialog(set_win, UI_FD_OPEN | UI_FD_PRIVATE, title, start, filter, CMD_FILE);
}
int lib_command(const struct ui_event *ev)
{
    if (ev->type == UI_EV_COMMAND && ev->command.id == CMD_FILE) {
        void (*fn)(const char *, int) = file_fn;
        file_fn = 0;
        if (ev->command.value == 0 && ev->command.text && ev->command.text[0] && fn) { fn(ev->command.text, file_arg); form_refresh(); }
        return 1;
    }
    if (ev->type != UI_EV_COMMAND || ev->command.id != CMD_ASK) return 0;
    void (*fn)(int) = ask_fn;
    ask_fn = 0;
    if (ev->command.value == 0 && fn) { fn(ask_arg); form_refresh(); }
    return 1;
}

/* a line of text.  Its own window, not the toolkit's: that one writes the answer to the log. */
static struct { ui_window *w; ui_widget *t; char prompt[300]; void (*fn)(const char *, int); int arg; } tx;
static void text_done(int ok)
{
    char b[300];
    ui_window *w = tx.w;
    void (*fn)(const char *, int) = tx.fn;
    int arg = tx.arg;
    if (!w) return;
    ui_widget_text(tx.t, b, sizeof b);
    tx.w = 0;
    tx.fn = 0;
    ui_window_close(w);
    if (ok && fn) { fn(b, arg); form_refresh(); }
    memset(b, 0, sizeof b);
}
static int text_event(const struct ui_event *ev)
{
    if (ev->type == UI_EV_PAINT) {
        ui_text_box(ev->paint.gc, ui_font(UI_FONT_BODY), (struct ui_rect){ 22, 18, 416, 70 }, tx.prompt, ui_color_of(UI_C_TEXT), UI_TEXT_WRAP);
        return 1;
    }
    if (ev->type == UI_EV_COMMAND && (ev->command.id == 1 || ev->command.id == 2)) { text_done(1); return 1; }
    if (ev->type == UI_EV_COMMAND && ev->command.id == 3) { text_done(0); return 1; }
    if (ev->type == UI_EV_DESTROY && ev->win == tx.w) tx.w = 0;
    return 0;
}
void ask_text(const char *title, const char *prompt, const char *initial, int secret, void (*fn)(const char *, int), int arg)
{
    if (tx.w && ui_window_alive(tx.w)) ui_window_close(tx.w);
    strlcpy(tx.prompt, prompt, sizeof tx.prompt);
    struct ui_window_desc d = { .title = title, .x = UI_POS_CENTER, .y = UI_POS_CENTER, .w = 460, .h = 196, .icon = UI_ICON_SETTINGS,
                                .flags = UI_WIN_DIALOG | UI_WIN_MODAL, .owner = set_win, .on_event = text_event };
    tx.w = ui_window_open(&d);
    if (!tx.w) return;
    tx.fn = fn;
    tx.arg = arg;
    tx.t = ui_textfield(tx.w, 22, 92, 416, 34, secret ? "" : initial, 1);
    ui_widget_set_private(tx.t, 1);                             /* a name the user typed is not for the log */
    if (secret) ui_textfield_set_flags(tx.t, UI_TF_PASSWORD);
    ui_button_set_style(ui_button(tx.w, 216, 146, 106, 34, "OK", 2), UI_BUTTON_DEFAULT);
    ui_button(tx.w, 332, 146, 106, 34, "Cancel", 3);
    ui_widget_focus(tx.t);
    if (!secret) ui_textfield_select_all(tx.t);
}

/* ------------------------------------------------- the computer's name (pg_about.c, pg_net.c) */
void name_get(char *out, size_t cap)
{
    char *t = rd(NAME_CONF, 256), *e;
    if (t && (e = strchr(t, '\n'))) *e = 0;
    strlcpy(out, t && t[0] ? t : "devios", cap);
    kmfree(t);
}
static void name_done(const char *t, int arg)
{
    char b[80];
    size_t n = strlen(t);
    int ok = n > 0 && n < 64 && t[0] != '-' && t[n - 1] != '-';
    (void)arg;
    for (const char *s = t; *s; s++) if (!k_isalnum((uint8_t)*s) && *s != '-') ok = 0;
    if (!ok) { ui_message_box(set_win, "Computer name", "A name has letters, digits and - (not at an end), at most 63 of them.", UI_ICON_WARNING, 0, 0, 0); return; }
    ksnprintf(b, sizeof b, "%s\n", t);
    cmd_say("computer name", save(NAME_CONF, b, 0644));         /* dv-netd sees the new file and tells the router */
}
void name_ask(void)
{
    char b[80];
    name_get(b, sizeof b);
    ask_text("Computer name", "The computer's new name:", b, 0, name_done, 0);
}

/* one of many, with a search field; fn 0: a choice of the form (form_menu) */
#define PMAX 160
static struct { ui_window *w; ui_widget *q, *l; const char *const *it; int n, sel, shown[PMAX], ns; void (*fn)(int, int); int arg; } pk;
static int has_text(const char *s, const char *q)
{
    size_t n = strlen(q);
    for (; *s; s++) if (!strncasecmp(s, q, n)) return 1;
    return !n;
}
static void pick_fill(void)
{
    char q[64];
    int at = -1;
    ui_widget_text(pk.q, q, sizeof q);
    ui_list_clear(pk.l);
    pk.ns = 0;
    for (int i = 0; i < pk.n && pk.ns < PMAX; i++) {
        if (!has_text(pk.it[i], q)) continue;
        if (i == pk.sel) at = pk.ns;
        pk.shown[pk.ns++] = i;
        ui_list_add(pk.l, pk.it[i], 0);
    }
    if (pk.ns) ui_list_select(pk.l, at < 0 ? 0 : at);
}
static void pick_done(int ok)
{
    ui_window *w = pk.w;
    int s = ui_list_selected(pk.l), which = s >= 0 && s < pk.ns ? pk.shown[s] : -1;
    if (!w) return;
    pk.w = 0;
    ui_window_close(w);
    if (!ok || which < 0) return;
    if (pk.fn) { pk.fn(which, pk.arg); form_refresh(); }
    else form_menu(CMD_MENU + which);
}
static int pick_event(const struct ui_event *ev)
{
    if (ev->type == UI_EV_DESTROY && ev->win == pk.w) pk.w = 0;
    if (ev->type == UI_EV_CHANGED && ev->command.id == 1) { pick_fill(); return 1; }
    if (ev->type == UI_EV_COMMAND && ev->command.id >= 1 && ev->command.id <= 3) { pick_done(1); return 1; }
    if (ev->type == UI_EV_COMMAND && ev->command.id == 4) { pick_done(0); return 1; }
    if (ev->type == UI_EV_KEY && ev->key.down && (ev->key.code == KEY_DOWN || ev->key.code == KEY_UP)) {     /* from the search field */
        int s = ui_list_selected(pk.l) + (ev->key.code == KEY_DOWN ? 1 : -1);
        if (s >= 0 && s < pk.ns) ui_list_select(pk.l, s);
        return 1;
    }
    return 0;
}
void pick(const char *title, const char *const *items, int n, int sel, void (*fn)(int, int), int arg)
{
    if (pk.w && ui_window_alive(pk.w)) ui_window_close(pk.w);
    struct ui_window_desc d = { .title = title, .x = UI_POS_CENTER, .y = UI_POS_CENTER, .w = 420, .h = 480, .icon = UI_ICON_SETTINGS,
                                .flags = UI_WIN_DIALOG | UI_WIN_MODAL, .owner = set_win, .on_event = pick_event };
    pk.w = ui_window_open(&d);
    if (!pk.w) return;
    pk.it = items; pk.n = n; pk.sel = sel; pk.fn = fn; pk.arg = arg;
    pk.q = ui_textfield(pk.w, 18, 16, 384, 34, "", 1);
    pk.l = ui_list(pk.w, 18, 60, 384, 356, 2);
    ui_button_set_style(ui_button(pk.w, 180, 430, 106, 34, "Choose", 3), UI_BUTTON_DEFAULT);
    ui_button(pk.w, 296, 430, 106, 34, "Cancel", 4);
    pick_fill();
    ui_widget_focus(pk.q);
}
