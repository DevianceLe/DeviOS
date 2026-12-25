/* ak_fence.c -- everything appkit starts, the compiler too, stands behind the fence (docs/fence.md):
 * the child process walks in right before it becomes the program.  When the fence cannot be put up nothing starts:
 * there is no switch, no variable and no file that lets a program start without it.  Also here: `appkit open`, how
 * the Start menu starts an app that was made on this computer. */
#include "appkit.h"
#include "ui.h"

#ifdef APPKIT_TEST_NOFENCE                               /* never packed */
static long walk_in(struct dvf_policy *f) { return f->flags & DVFP_NET ? 0 : dv_syscall(272, 0x40000000, 0, 0, 0, 0, 0); }      /* unshare: no network without --net */
#else
static long walk_in(struct dvf_policy *f) { return dv_fence(DVF_ENTER, f); }
#endif

void fence_init(struct dvf_policy *f, uint32_t flags, const char *project, const char *data)
{
    memset(f, 0, sizeof *f);
    f->size = sizeof *f;
    f->flags = flags;
    f->report_fd = -1;
    strlcpy(f->project, project ? project : "", sizeof f->project);
    strlcpy(f->data, data ? data : "", sizeof f->data);
}

/* a program it may start, by this name and by the file's own */
void fence_program(struct dvf_policy *f, const char *path)
{
    char own[P_MAX];
    int k = 0;
    while (k < 4 && f->exec[k][0]) k++;
    if (k < 4) strlcpy(f->exec[k++], path, sizeof f->exec[0]);
    if (!real_path(path, own, sizeof own) && strcmp(own, path) && k < 4) strlcpy(f->exec[k], own, sizeof f->exec[0]);
}

/* .local/share/my-NAME: none of the three is a link.  The fence follows links once, when it goes up, and one here would
 * hand the app somebody else's folder, the owner's documents for example */
static int own_place(const char *data)
{
    char d[P_MAX], *s;
    struct vfs_stat st;
    strlcpy(d, data, sizeof d);
    for (int i = 0; i < 3; i++) {
        if (vfs_lstat(d, &st) || !S_ISDIR(st.mode) || !(s = strrchr(d, '/'))) return 0;
        *s = 0;
    }
    return 1;
}

/* in the child, right before execve: 0 or -errno */
int fence_enter(struct dvf_policy *f)
{
    if (f->data[0] && !own_place(f->data)) return -ELOOP;
    long e = walk_in(f);
    return e > 0 ? -EIO : (int)e;
}

const char *fence_why(int e)
{
    static char b[160];
    if (e == -ENOSYS) return "the fence that keeps apps in their place is not on this computer: install the newest update, then try again";
    if (e == -EAGAIN) return "the fence that keeps apps in their place was just renewed: try again in a few minutes";
    if (e == -ELOOP) return "the folder where it keeps its files is only a link to another place. Delete the link, then try again";
    ksnprintf(b, sizeof b, "the fence that keeps apps in their place could not be put up (%s)", kstrerror(e));
    return b;
}

/* "refused open /etc/passwd" -> "fence refused open /etc/passwd", each once */
static int files;                                        /* it was refused one */
void fence_line(const char *l)
{
    static uint32_t seen[64];
    static int n;
    uint32_t h = 5381;
    for (const char *s = l; *s; s++) h = h * 33 + (uint8_t)*s;
    for (int i = 0; i < n; i++) if (seen[i] == h) return;
    if (n < 64) seen[n++] = h;
    if (strncmp(l, "refused", 7)) return;
    say("fence %.240s", l);
    files |= !strncmp(l, "refused open /", 14) || !strncmp(l, "refused write /", 15);
}

/* at the end of a trial: what to write in place of a file that was refused */
void fence_note(int python)
{
    if (files) say("note an app reaches no files but its own, and those have plain names: %s(\"notes.txt\", \"w\")", python ? "open" : "fopen");
    files = 0;
}

/* the owner's yes to the internet for the project NAME of ~/Projects: DeviBuilder's window keeps it, nobody else writes there */
int net_allowed(const char *project)
{
    char f[P_MAX], up[P_MAX];
    struct vfs_stat st;
    const char *s = strrchr(project, '/');
    if (!s || !id_ok(s + 1) || real_dir(env_or("APPKIT_PROJECTS", PROJECTS), up, sizeof up)) return 0;
    if (strlen(up) != (size_t)(s - project) || strncmp(project, up, (size_t)(s - project))) return 0;      /* another folder with the same name */
    ksnprintf(f, sizeof f, "/var/lib/devios/devibuilder/internet/%s", s + 1);
    return !vfs_lstat(root(f), &st) && (st.mode & S_IFMT) == S_IFREG;
}

/* ------------------------------------------------------------------ appkit open my-NAME */
static ui_window *told;
static int on_told(const struct ui_event *ev) { if (ev->type == UI_EV_COMMAND || ev->type == UI_EV_DESTROY) ui_quit(); return 0; }

static int cannot(const char *name, const char *why, int terminal)       /* somebody clicked: he is told, in a small window */
{
    static const char *const ok[] = { "OK" };
    char t[400];
    ksnprintf(t, sizeof t, "%s was not started: %s.", name, why);
    if (terminal || ui_init(dv_argc, dv_argv, "appkit")) { say("%s", t); return 1; }
    struct ui_window_desc d;
    memset(&d, 0, sizeof d);
    d.title = name;
    d.x = d.y = UI_POS_CENTER;
    d.w = 460;
    d.h = 150;
    d.icon = UI_ICON_WARNING;
    d.on_event = on_told;
    if ((told = ui_window_open(&d))) {
        ui_label(told, 20, 18, 420, 80, t, UI_TEXT_WRAP);
        ui_button_set_style(ui_button(told, 340, 104, 100, 34, ok[0], 1), UI_BUTTON_DEFAULT);
        ui_run();
    }
    return 1;
}

int cmd_open(const char *arg, int terminal)
{
    char dir[P_MAX], prog[P_MAX], data[P_MAX], name[80] = "", from[P_MAX] = "", v[12][P_MAX], *envp[16], *argv[4];
    static const char *const pass[] = { "WAYLAND_DISPLAY", "XDG_RUNTIME_DIR", "DV_APP_ID", "DV_RESTORE", "TERM", 0 };
    const char *id = !strncmp(arg, "my-", 3) ? arg + 3 : arg;
    struct dvf_policy f;
    int n = 0, k = 0, python, e;
    if (!id_ok(id) || !made_read(id, name, sizeof name, from, sizeof from)) return cannot(arg, "it is not among the apps made on this computer", terminal);
    if (!name[0]) strlcpy(name, id, sizeof name);
    ksnprintf(dir, sizeof dir, "%s", root(APPS "/my-"));
    strlcat(dir, id, sizeof dir);
    ksnprintf(prog, sizeof prog, "%s/main.py", dir);
    python = is_file(prog);
    if (python && !terminal) {                           /* its window is a Terminal; the fence goes up in it */
        ksnprintf(v[0], P_MAX, "/usr/bin/appkit open my-%s --terminal", id);
        char *tv[] = { "/usr/bin/dv-term", "-e", v[0], 0 };
        e = (int)dv_syscall(59, (long)tv[0], (long)tv, (long)dv_environ, 0, 0, 0);
        return cannot(name, kstrerror(e), 0);
    }
    if (!python) ksnprintf(prog, sizeof prog, "%s/my-%s", dir, id);
    if (!is_file(prog)) return cannot(name, "its program is missing. Add it to Start again in DeviBuilder", terminal);
    strlcpy(data, data_dir(id), sizeof data);
    vfs_mkdir_p(data, 0755);
    envp[n++] = "PATH=/usr/bin:/bin";
    envp[n++] = "USER=user";
    envp[n++] = "PYTHONDONTWRITEBYTECODE=1";
    envp[n++] = STATE_ENV;
    ksnprintf(v[k], P_MAX, "HOME=%s", env_or("HOME", "/home/user"));
    envp[n++] = v[k++];
    ksnprintf(v[k], P_MAX, "APPKIT_DIR=%s", dir);
    envp[n++] = v[k++];
    ksnprintf(v[k], P_MAX, "TMPDIR=%s", data);
    envp[n++] = v[k++];
    for (int i = 0; pass[i]; i++) if (env_or(pass[i], 0)) { ksnprintf(v[k], P_MAX, "%s=%s", pass[i], env_or(pass[i], "")); envp[n++] = v[k++]; }
    envp[n] = 0;
    n = 0;
    fence_init(&f, (python ? DVFP_TTY : DVFP_WAYLAND | DVFP_SOUND) | DVFP_RO_PROJECT | (net_allowed(from) ? DVFP_NET : 0), dir, data);
    if (python) fence_program(&f, argv[n++] = (char *)env_or("APPKIT_PYTHON", "/usr/bin/python3"));
    argv[n++] = prog;
    argv[n] = 0;
    dv_syscall(80, (long)data, 0, 0, 0, 0, 0);           /* plain file names lie in the data folder */
    e = fence_enter(&f);
    if (e == -EBADF && !terminal) {                      /* started from somewhere with a file as its output */
        int nul = dv_open("/dev/null", 2, 0);
        for (int i = 0; i < 3 && nul >= 0; i++) dv_syscall(33, nul, i, 0, 0, 0, 0);
        e = fence_enter(&f);
    }
    if (e) return cannot(name, fence_why(e), terminal);
    if (python) {                                        /* the Terminal's title is the app's name */
        char t[100] = "\033]0;";
        size_t c = 4;
        for (const char *s = name; *s && c < sizeof t - 2; s++) if ((uint8_t)*s >= 32 && *s != 127) t[c++] = *s;
        t[c++] = 7;
        dv_write(1, t, c);
    }
    e = (int)dv_syscall(59, (long)argv[0], (long)argv, (long)envp, 0, 0, 0);
    return cannot(name, kstrerror(e), terminal);
}
