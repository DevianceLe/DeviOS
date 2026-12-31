/* act_table.c -- the typed actions (actions.h): one entry each says what the model may send, and one function checks
 * it and writes the card.  Nothing here runs anything.  Every sentence on a card is written here; the values are
 * checked first (plain_text: nothing invisible), so a name or path cannot pass for a sentence of ours. */
#include "act_int.h"
#include "act_click.h"

#define NP 4
struct val { int set; struct sb s; long i; };
struct param { const char *key; char type; int need; const char *about, *choice; };      /* type s, i, b; choice "a|b" */
struct action { const char *name, *about; struct param p[NP]; int (*make)(struct card *c, struct val *v, struct sb *why); };

static int no(struct sb *why, const char *fmt, const char *a)
{
    sb_fmt(why, fmt, a);
    return -EINVAL;
}
#define NEVER " DeviBuilder does not do this, also not when it is asked to; say so and look for no way around it."

/* ------------------------------------------------------------ words */
static void set(struct sb *s, const char *fmt, ...)
{
    char b[1500];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvsnprintf(b, sizeof b, fmt, ap);
    __builtin_va_end(ap);
    sb_free(s);
    sb_put(s, b, -1);
}

static void size_txt(char *b, size_t cap, uint64_t n)
{
    if (n < 1024) ksnprintf(b, cap, "%d bytes", (int)n);
    else if (n < 1024 * 1024) ksnprintf(b, cap, "%d KB", (int)((n + 512) / 1024));
    else ksnprintf(b, cap, "%d.%d MB", (int)(n >> 20), (int)((n & 0xFFFFF) * 10 >> 20));
}

static void arg(struct card *c, const char *a)          /* one more argument, and the same on the card */
{
    int plain = *a != 0;
    for (const char *p = a; *p; p++) if (!k_isalnum((uint8_t)*p) && !strchr("_@%+=:,./-", *p)) plain = 0;
    sb_put(&c->p.argv, a, (int)strlen(a) + 1);
    if (c->p.argc++) sb_put(&c->exact, " ", 1);
    if (plain) { sb_put(&c->exact, a, -1); return; }
    sb_put(&c->exact, "'", 1);
    for (const char *p = a; *p; p++) if (*p == '\'') sb_put(&c->exact, "'\\''", 4); else sb_put(&c->exact, p, 1);
    sb_put(&c->exact, "'", 1);
}

static int prog(struct card *c, const char *a0, const char *a1, const char *a2, const char *a3)
{
    c->p.kind = K_PROG;
    strlcpy(c->p.dir, "/home/user", sizeof c->p.dir);
    c->p.limit_s = 60;
    arg(c, a0);
    if (a1) arg(c, a1);
    if (a2) arg(c, a2);
    if (a3) arg(c, a3);
    return 0;
}

static int pkg_name(const char *s)                      /* a package's or program's name: no path, no option */
{
    int i = 0;
    for (; s[i]; i++) if (!k_isalnum((uint8_t)s[i]) && !(i && strchr("+._-", s[i]))) return 0;
    return i > 0 && i < 80;
}

/* a name that is not touched: the list, in Full mode only what act_full.c says */
static int shut(const char *const *l, const char *s)
{
    if (act_full) return full_name(s);
    for (; *l; l++) if (!strcmp(*l, s)) return 1;
    return 0;
}

/* ------------------------------------------------------------ programs */
static int m_install(struct card *c, struct val *v, struct sb *why)
{
    static const char *const never[] = { "core", "core-patch", "mod-install", "pkg-install", "data-apk-keys", 0 };
    const char *n = v[0].s.p;
    int alp = v[1].set && !strcmp(v[1].s.p, "alpine");
    if (!pkg_name(n)) return no(why, "%.80s is not a package's name.", n);
    if (!alp && shut(never, n)) return no(why, "The package %s belongs to the core, the installer or the keys." NEVER, n);
    set(&c->title, "Install a program");
    set(&c->what, "The package \"%s\" and what it needs are fetched from %s and installed.", n, alp ? "Alpine's catalog on the internet" : "DeviOS's own update feed");
    set(&c->undo, "It can be removed again.");
    set(&c->yes, "Install");
    set(&c->past, "Installed the package %s", n);
    prog(c, alp ? "/usr/bin/apk" : "/usr/bin/pkg", alp ? "add" : "install", n, 0);
    c->p.limit_s = 3600;
    return 0;
}

static int m_remove(struct card *c, struct val *v, struct sb *why)
{
    static const char *const never[] = { "core", "core-patch", "base", "base-shell", "data-etc", "data-apk-keys", "data-ca", "sys-updater", "sys-linux", "app-software", "app-devibuilder",
        "alpine-base", "pkg-recovery", "pkg-install", "mod-install", "pkg-session", "pkg-compositor", "pkg-shell", "pkg-netd", "pkg-login", "pkg-power", 0 };
    const char *n = v[0].s.p;
    int alp = v[1].set && !strcmp(v[1].s.p, "alpine");
    if (!pkg_name(n)) return no(why, "%.80s is not a package's name.", n);
    if (shut(never, n)) return no(why, "The package %s is a part DeviOS or this check needs." NEVER, n);
    set(&c->title, "Remove a program");
    set(&c->what, "The package \"%s\" is removed%s.", n, alp ? ", with what nothing else needs" : "");
    set(&c->undo, "It can be installed again. Files in your own folder stay.");
    set(&c->yes, "Remove");
    set(&c->past, "Removed the package %s", n);
    c->strong = 1;
    prog(c, alp ? "/usr/bin/apk" : "/usr/bin/pkg", alp ? "del" : "remove", n, 0);
    c->p.limit_s = 1800;
    return 0;
}

static int m_check(struct card *c, struct val *v, struct sb *why)
{
    (void)v; (void)why;
    set(&c->title, "Look for updates");
    set(&c->what, "DeviOS asks its update feed for a newer build. Nothing is installed.");
    set(&c->undo, "Nothing is changed.");
    set(&c->yes, "Look");
    set(&c->past, "Looked for updates");
    prog(c, "/usr/bin/devios-update", "--check", 0, 0);
    c->p.limit_s = 300;
    return 0;
}

static int m_update(struct card *c, struct val *v, struct sb *why)
{
    const char *n = v[0].s.p;
    (void)why;
    set(&c->yes, "Update");
    if (!strcmp(n, "alpine")) {
        set(&c->title, "Update the programs from Alpine");
        set(&c->what, "Every program that came from Alpine's catalog gets the catalog's version.");
        set(&c->undo, "There is no way back to the versions before.");
        set(&c->past, "Updated the programs from Alpine");
        prog(c, "/usr/bin/apk", "upgrade", 0, 0);
    } else {
        set(&c->title, "Update DeviOS");
        set(&c->what, "The newest build is fetched from DeviOS's update feed and installed. Programs change at once; if the core is new, it waits for a restart that you choose.");
        set(&c->undo, "Software can go back to the build before.");
        set(&c->past, "Updated DeviOS");
        prog(c, "/usr/bin/devios-update", "--apply", 0, 0);
    }
    c->p.limit_s = 3600;
    return 0;
}

static int m_start(struct card *c, struct val *v, struct sb *why)
{
    static const char *const never[] = { "recovery", "install", "login", "devibuilder", 0 };
    const char *n = v[0].s.p, *is;
    char f[ACT_PATH];
    if (!pkg_name(n)) return no(why, "%.80s is not a program's name. The names are those of the files in /usr/share/applications, without .desktop.", n);
    if (shut(never, n)) return no(why, "%s is not started from here." NEVER, n);
    set(&c->title, "Start a program");
    set(&c->what, "\"%s\" is started%s.", n, v[1].set ? " and opens the file named below" : "");
    if (v[1].set) {
        if (v[1].s.p[0] != '/' || act_resolve(v[1].s.p, f, sizeof f)) return no(why, "%.300s is not a full path.", v[1].s.p);
        if ((is = never_touch(f))) { sb_fmt(why, "%.300s is not opened: %s." NEVER, f, is); return -EACCES; }
        struct was w;
        if (file_was(f, &w) || !w.there) return no(why, "There is no file %.300s.", f);
    }
    set(&c->undo, "Close it like any program.");
    set(&c->yes, "Start");
    set(&c->past, "Started %s", n);
    prog(c, "/usr/bin/app", "launch", n, v[1].set ? f : 0);
    c->p.kind = K_START;
    return 0;
}

static int m_close(struct card *c, struct val *v, struct sb *why)
{
    const char *n = v[0].s.p;
    if (!pkg_name(n)) return no(why, "%.80s is not a program's name.", n);
    if (!strcmp(n, "devibuilder")) return no(why, "DeviBuilder does not close itself%s.", "");
    set(&c->title, "Close a program");
    set(&c->what, "The windows of \"%s\" are asked to close. A program with something unsaved asks you first.", n);
    set(&c->undo, "It can be started again.");
    set(&c->yes, "Close it");
    set(&c->past, "Asked %s to close", n);
    return prog(c, "/usr/bin/app", "quit", n, 0);
}

static int m_end(struct card *c, struct val *v, struct sb *why)
{
    static const char *const parts[] = { "init", "dv-session", "dv-compositor", "dv-shell", "dv-netd", "dv-wifi", "dv-power", "dv-login", "dv-recovery", "dv-install", "dv-builder", "dv-actions", 0 };
    char name[64], id[16];
    int user = 0, pid = (int)v[0].i, hard = v[1].set && v[1].i;
    if (v[0].i < 2 || v[0].i > 4000000 || proc_was(pid, name, sizeof name, &c->p.pid_start, &user)) return no(why, "There is no program with that number. Look at the running programs first%s.", "");
    if (!user) return no(why, "%s belongs to the core and cannot be ended.", name);
    if (pid == dv_getpid() || shut(parts, name)) return no(why, "%s is a part of DeviOS that everything else needs." NEVER, name);
    if (!plain_text(name, (int)strlen(name), 0)) strlcpy(name, "(a name that cannot be shown)", sizeof name);
    ksnprintf(id, sizeof id, "%d", pid);
    set(&c->title, "End a program");
    set(&c->what, "The program \"%s\" (number %d) is ended%s. What is not saved in it is lost.", name, pid, hard ? " at once, without being asked" : "");
    set(&c->undo, "It can be started again, but not with what was unsaved.");
    set(&c->yes, "End it");
    set(&c->past, "Ended %s", name);
    c->strong = 1;
    c->p.pid = pid;
    return prog(c, "/usr/bin/kill", hard ? "-KILL" : "-TERM", id, 0);
}

/* ------------------------------------------------------------ settings */
static int m_plan(struct card *c, struct val *v, struct sb *why)
{
    (void)why;
    const char *n = v[0].s.p;
    set(&c->title, "Change the power plan");
    set(&c->what, "The power plan becomes \"%s\". It stays until you choose another.", !strcmp(n, "saver") ? "Power saver" : !strcmp(n, "balanced") ? "Balanced" : "Performance");
    set(&c->undo, "Choose another plan in Settings or on the taskbar.");
    set(&c->yes, "Change it");
    set(&c->past, "Changed the power plan to %s", n);
    return prog(c, "/usr/bin/powerplan", n, 0, 0);
}

static int m_bright(struct card *c, struct val *v, struct sb *why)
{
    char *t = 0, *b;
    size_t n = 0;
    if (v[0].i < 5 || v[0].i > 100) return no(why, "The brightness is a number from 5 to 100%s.", "");
    long now = -1;
    if (!vfs_read_all("/proc/devctl", (void **)&t, &n, 65536) && (b = strstr(t, "backlight "))) now = kstrtol(b + 10, 0, 10);
    kmfree(t);
    if (now < 0) return no(why, "This computer's screen has no brightness that can be set%s.", "");
    set(&c->title, "Change the screen's brightness");
    set(&c->what, "The brightness goes from %d to %d percent.", (int)now, (int)v[0].i);
    set(&c->undo, "Set it back in Settings or on the taskbar.");
    set(&c->yes, "Change it");
    set(&c->past, "Set the brightness to %d percent", (int)v[0].i);
    c->p.kind = K_PUT;
    c->p.limit_s = 20;
    strlcpy(c->p.path, "/proc/devctl", sizeof c->p.path);
    set(&c->p.data, "backlight %d", (int)v[0].i);
    set(&c->exact, "write \"%s\" to %s", c->p.data.p, c->p.path);
    return 0;
}

static int m_volume(struct card *c, struct val *v, struct sb *why)
{
    char n[8];
    if (!v[0].set == !v[1].set) return no(why, "Send either percent or mute%s.", "");
    set(&c->title, "Change the volume");
    set(&c->undo, "Set it back in Settings or on the taskbar.");
    set(&c->yes, "Change it");
    if (v[1].set) {
        set(&c->what, v[1].i ? "The sound is switched off." : "The sound is switched on again.");
        set(&c->past, v[1].i ? "Switched the sound off" : "Switched the sound on");
        return prog(c, "/usr/bin/mixer", "mute", v[1].i ? "on" : "off", 0);
    }
    if (v[0].i < 0 || v[0].i > 100) return no(why, "The volume is a number from 0 to 100%s.", "");
    ksnprintf(n, sizeof n, "%d", (int)v[0].i);
    set(&c->what, "The volume becomes %s percent.", n);
    set(&c->past, "Set the volume to %s percent", n);
    return prog(c, "/usr/bin/mixer", "volume", n, 0);
}

/* the Help chat only: the account's own display size, as Home's Larger and Smaller do (dv-settings --text-size) */
static int m_text(struct card *c, struct val *v, struct sb *why)
{
    static const char *const sizes[] = { "normal", "large", "larger", "very_large", "biggest" };
    static const char *const say[] = { "normal size", "large", "larger", "very large", "the biggest size" };
    char n[8];
    int k = 0;
    while (k < 5 && strcmp(v[0].s.p, sizes[k])) k++;
    if (k == 5) return no(why, "The size is one of normal, large, larger, very_large, biggest%s.", "");
    ksnprintf(n, sizeof n, "%d", 100 + 25 * k);
    set(&c->title, "Change the text size");
    set(&c->what, "The text and everything on the screen become %s.", say[k]);
    set(&c->undo, "It can be changed back the same way.");
    set(&c->yes, "Change it");
    set(&c->past, "Made the text %s", say[k]);
    return prog(c, "/usr/bin/dv-settings", "--text-size", n, 0);
}

/* the Help chat only: an icon on the account's own usual desktop (desktop.conf icon= lines, user/login/simple.h; dv-shell sees the change within a
 * second).  The home is the keeper's own (the account the Help chat runs for); dv-settings --icon-add|--icon-remove checks it is an account's. */
static const char *my_home(void)
{
    const char *h = dv_getenv("HOME");
    return h && h[0] == '/' && strlen(h) < 120 && !strstr(h, "/../") && plain_text(h, (int)strlen(h), 0) ? h : 0;
}
static int label_ok(const char *s)
{
    int n = (int)strlen(s);
    return n > 0 && n < 32 && plain_text(s, n, 0) && !strchr(s, '|') && !strchr(s, '\n') && s[0] != ' ';
}
static int has_icon(const char *home, const char *label)    /* the account's desktop.conf has an icon= line of this name */
{
    char f[200], *d = 0;
    size_t n = 0;
    int is = 0, l = (int)strlen(label);
    ksnprintf(f, sizeof f, "%s/.config/devios/desktop.conf", home);
    if (vfs_read_all(f, (void **)&d, &n, 16384) || !d) return 0;
    for (char *p = d; p && *p; ) {
        char *nl = strchr(p, '\n');
        if (nl) *nl = 0;
        while (*p == ' ' || *p == '\t') p++;
        if (!strncmp(p, "icon=", 5)) {
            char *v = p + 5;
            while (*v == ' ') v++;
            if (!strncasecmp(v, label, (size_t)l) && (v[l] == '|' || v[l] == ' ')) is = 1;
        }
        p = nl ? nl + 1 : 0;
    }
    kmfree(d);
    return is;
}
static int m_icon_add(struct card *c, struct val *v, struct sb *why)
{
    static const char *const never[] = { "recovery", "install", "login", "devibuilder", "devibuilder-original", "my-devibuilder", "terminal", 0 };
    const char *home = my_home(), *l = v[0].s.p;
    char t[300], f[200], host[100];
    if (!home) return no(why, "This account has no home to keep its desktop in%s. Nothing was done.", "");
    if (!label_ok(l)) return no(why, "The name under the icon is a few plain words, at most 31 letters, like Facebook%s. Nothing was done.", "");
    if (!v[1].set == !v[2].set) return no(why, "Send either address (a web page) or program%s. Nothing was done.", "");
    if (v[1].set) {
        const char *a = v[1].s.p;
        int n = (int)strlen(a);
        if (strncasecmp(a, "https://", 8) || n < 12 || n > 190 || !plain_text(a, n, 0) || strchr(a, '|') || strchr(a, ' '))
            return no(why, "Only a web page whose address begins with https:// can be put on the desktop%s. Nothing was done.", "");
        int k = 0;
        for (const char *p = a + 8; *p && *p != '/' && *p != '?' && *p != '#' && k < (int)sizeof host - 1; p++) host[k++] = *p;
        host[k] = 0;
        if (!k) return no(why, "That is no web address%s. Nothing was done.", "");
        ksnprintf(t, sizeof t, "%s|web|%s", l, a);
        set(&c->what, "An icon \"%s\" is put on your desktop. It opens the web page %s.", l, host);
    } else {
        const char *p = v[2].s.p;
        if (!pkg_name(p)) return no(why, "%.80s is not a program's name. The names are those of the files in /usr/share/applications, without .desktop.", p);
        if (shut(never, p)) return no(why, "%s is not put on the desktop from here." NEVER, p);
        ksnprintf(f, sizeof f, "/usr/share/applications/%s.desktop", p);
        struct was w;
        if (file_was(f, &w) || !w.there) return no(why, "There is no program %.80s on this computer.", p);
        ksnprintf(t, sizeof t, "%s|app|%s", l, p);
        set(&c->what, "An icon \"%s\" is put on your desktop. It opens the program %s.", l, p);
    }
    set(&c->title, "Put an icon on the desktop");
    set(&c->undo, "It can be taken off again the same way.");
    set(&c->yes, "Put it there");
    set(&c->past, "Put \"%s\" on the desktop", l);
    return prog(c, "/usr/bin/dv-settings", "--icon-add", home, t);
}
static int m_icon_remove(struct card *c, struct val *v, struct sb *why)
{
    const char *home = my_home(), *l = v[0].s.p;
    if (!home) return no(why, "This account has no home to keep its desktop in%s. Nothing was done.", "");
    if (!label_ok(l)) return no(why, "Send the name under the icon, as it stands there%s. Nothing was done.", "");
    if (!has_icon(home, l)) return no(why, "There is no icon called %.40s on this desktop that the Help chat put or that was set for this account. Nothing was done.", l);
    set(&c->title, "Take an icon off the desktop");
    set(&c->what, "The icon \"%s\" is taken off your desktop.", l);
    set(&c->undo, "It can be put back the same way.");
    set(&c->yes, "Take it off");
    set(&c->past, "Took \"%s\" off the desktop", l);
    return prog(c, "/usr/bin/dv-settings", "--icon-remove", home, l);
}

static int m_restart(struct card *c, struct val *v, struct sb *why)
{
    int off = !strcmp(v[0].s.p, "shut_down");
    (void)why;
    set(&c->title, off ? "Shut the computer down" : "Restart the computer");
    set(&c->what, off ? "Every program is asked to save and close, then the computer turns off." : "Every program is asked to save and close, then the computer starts again.");
    set(&c->undo, "What a program does not save by itself is lost. Save your work first.");
    set(&c->yes, off ? "Shut down" : "Restart");
    set(&c->past, off ? "Shut the computer down" : "Restarted the computer");
    c->strong = 1;
    return prog(c, off ? "/bin/poweroff" : "/usr/bin/reboot", 0, 0, 0);
}

/* ------------------------------------------------------------ files */
static void copy_name(struct card *c)                   /* where the old content goes */
{
    struct clock_tm t;
    char base[64];
    int k = 0;
    const char *b = strrchr(c->p.path, '/');
    clock_localtime(clock_time(), &t);
    for (b = b ? b + 1 : c->p.path; *b && k < 60; b++) base[k++] = k_isalnum((uint8_t)*b) || strchr("._-", *b) ? *b : '_';
    base[k] = 0;
    ksnprintf(c->p.copy, sizeof c->p.copy, "%s/copies/%04d%02d%02d-%02d%02d%02d-%d.%d-%s", act_dir, t.year, t.mon, t.mday, t.hour, t.min, t.sec, dv_getpid(), c->id, base);
}

/* path: a full path, plain, not of the never-list.  It ends with links followed in c->p.path */
static int target(struct card *c, const char *path, struct sb *why)
{
    const char *is;
    if (path[0] != '/' || !plain_text(path, (int)strlen(path), 0) || act_resolve(path, c->p.path, sizeof c->p.path) || !plain_text(c->p.path, (int)strlen(c->p.path), 0))
        return no(why, "%.300s is not a full path without special characters.", path[0] == '/' ? "That" : path);
    if ((is = never_write(path, 0)) || (is = never_write(c->p.path, 0))) { sb_fmt(why, "%.300s is not changed: %s." NEVER, path, is); return -EACCES; }
    if (file_was(c->p.path, &c->p.was)) return no(why, "%.300s cannot be looked at.", path);
    if (c->p.was.there && !S_ISREG(c->p.was.mode)) return no(why, "%.300s is not a file.", path);
    return 0;
}
#define KEEP_MAX (64ull << 20)

static int m_write(struct card *c, struct val *v, struct sb *why)
{
    char up[ACT_PATH], was[32], now[32];
    struct vfs_stat st;
    struct sb *t = &v[1].s;
    int r = target(c, v[0].s.p, why);
    if (r) return r;
    if (t->n > 65536) return no(why, "At most 64 KB of text can be written%s.", "");
    if (!plain_text(t->p ? t->p : "", t->n, 1)) return no(why, "The text has characters in it that are not seen on the card%s. Write it without them.", "");
    if (t->n && secret_text(t->p, t->n)) return no(why, "The text looks like a key or a password list%s." NEVER, "");
    strlcpy(up, c->p.path, sizeof up);
    *(strrchr(up, '/') + (strrchr(up, '/') == up)) = 0;
    if (vfs_stat(up, &st) || !S_ISDIR(st.mode)) return no(why, "There is no folder %.300s.", up);
    if (c->p.was.there && c->p.was.size > KEEP_MAX) return no(why, "%.300s is too large to keep a copy of, so it is not overwritten.", c->p.path);
    size_txt(now, sizeof now, (uint64_t)t->n);
    size_txt(was, sizeof was, c->p.was.size);
    const char *says = place_says(c->p.path);
    if (says) c->strong = 1;
    if (c->p.was.there) {
        copy_name(c);
        set(&c->title, "Overwrite a file");
        set(&c->what, "A file that is there already (%s) gets a new text (%s).%s%s", was, now, says ? " " : "", says ? says : "");
        set(&c->undo, "The old one is kept as %s and can be put back.", c->p.copy);
        set(&c->yes, "Overwrite");
        c->strong = 1;
    } else {
        set(&c->title, "Write a new file");
        set(&c->what, "A new file with %s of text is written.%s%s", now, says ? " " : "", says ? says : "");
        set(&c->undo, "It can be deleted again.");
        set(&c->yes, "Write");
    }
    set(&c->past, "Wrote %.900s", c->p.path);
    set(&c->exact, "%s\n\n", c->p.path);
    c->head = c->exact.n - 2;
    sb_put(&c->exact, t->p ? t->p : "", t->n);
    c->p.kind = K_WRITE;
    c->p.limit_s = 60;
    sb_put(&c->p.data, t->p ? t->p : "", t->n);
    return 0;
}

static int m_delete(struct card *c, struct val *v, struct sb *why)
{
    char was[32];
    int r = target(c, v[0].s.p, why);
    if (r) return r;
    if (!c->p.was.there) return no(why, "There is no file %.300s.", c->p.path);
    size_txt(was, sizeof was, c->p.was.size);
    set(&c->title, "Delete a file");
    set(&c->what, "One file (%s) is deleted.%s", was, act_foreign(c->p.path) ? " It belongs to DeviOS or to one of its programs, which may not work without it." :
        place_says(c->p.path) ? " It belongs to the settings of a program, which starts without them then." : "");
    if (c->p.was.size <= KEEP_MAX) {
        copy_name(c);
        set(&c->undo, "A copy is kept as %s and can be put back.", c->p.copy);
    } else set(&c->undo, "It is too large to keep a copy of: it cannot be brought back.");
    set(&c->yes, "Delete");
    set(&c->past, "Deleted %.900s", c->p.path);
    set(&c->exact, "%s", c->p.path);
    c->strong = 1;
    c->p.kind = K_DELETE;
    c->p.limit_s = 120;
    return 0;
}

static int m_back(struct card *c, struct val *v, struct sb *why)
{
    char idx[ACT_PATH], *d = 0, path[ACT_PATH];
    size_t n = 0, l;
    const char *name = v[0].s.p;
    path[0] = 0;
    if (!strncmp(name, act_dir, strlen(act_dir)) && strrchr(name, '/')) name = strrchr(name, '/') + 1;
    if (!pkg_name(name) && !(strlen(name) < 120 && !strchr(name, '/'))) return no(why, "That is not a copy's name%s.", "");
    ksnprintf(idx, sizeof idx, "%s/copies.txt", act_dir);
    if (!vfs_read_all(idx, (void **)&d, &n, 4 << 20)) {
        l = strlen(name);
        for (char *p = d, *e; p && *p; p = e ? e + 1 : 0) {     /* "NAME\tPATH" */
            if ((e = strchr(p, '\n'))) *e = 0;
            if (l && !strncmp(p, name, l) && p[l] == '\t') strlcpy(path, p + l + 1, sizeof path);
        }
    }
    kmfree(d);
    if (!path[0]) return no(why, "There is no copy with the name %.120s.", plain_text(name, (int)strlen(name), 0) ? name : "?");
    int r = target(c, path, why);
    if (r) return r;
    ksnprintf(c->p.from, sizeof c->p.from, "%s/copies/%s", act_dir, name);
    if (file_sha(c->p.from, KEEP_MAX, c->p.from_sha)) return no(why, "The copy %.120s cannot be read any more.", name);
    if (c->p.was.there && c->p.was.size > KEEP_MAX) return no(why, "%.300s is too large to keep a copy of, so it is not overwritten.", c->p.path);
    if (c->p.was.there) copy_name(c);
    set(&c->title, "Put an old file back");
    const char *says = place_says(c->p.path);
    if (says) c->strong = 1;
    set(&c->what, "%s%s%s", c->p.was.there ? "A kept copy takes the place of the file that is there now." : "A kept copy is put back where the file was.", says ? " " : "", says ? says : "");
    if (c->p.was.there) set(&c->undo, "The one that is there now is kept as %s.", c->p.copy);
    else set(&c->undo, "It can be deleted again.");
    set(&c->yes, "Put it back");
    set(&c->past, "Put back %.900s", c->p.path);
    set(&c->exact, "%s\n->\n%s", c->p.from, c->p.path);
    c->p.kind = K_BACK;
    c->p.limit_s = 120;
    return 0;
}

static int m_clean(struct card *c, struct val *v, struct sb *why)
{
    int files = 0, days = v[1].set ? (int)KCLAMP(v[1].i, 1L, 3650L) : 0, old = !strcmp(v[0].s.p, "old_copies");
    uint64_t bytes = 0;
    char sz[32], d[ACT_PATH];
    if (!days) days = old ? 30 : 1;
    if (old) { ksnprintf(d, sizeof d, "%s/copies", act_dir); run_clean_list(c, d, days, 1, &files, &bytes); }
    else { run_clean_list(c, "/tmp", days, 0, &files, &bytes); run_clean_list(c, "/var/tmp", days, 0, &files, &bytes); }
    if (!files) return no(why, "There is nothing to clean up%s.", "");
    size_txt(sz, sizeof sz, bytes);
    set(&c->title, old ? "Delete old copies" : "Clean up temporary files");
    set(&c->what, "%d %s (%s) that nobody has changed for %d %s %s deleted: %s.", files, files == 1 ? "file" : "files", sz, days, days == 1 ? "day" : "days", files == 1 ? "is" : "are", old ? "copies DeviBuilder kept of files it changed" : "what programs left in /tmp and /var/tmp");
    set(&c->undo, files == 1 ? "It cannot be brought back." : "They cannot be brought back.");
    set(&c->yes, files == 1 ? "Delete it" : "Delete them");
    set(&c->past, "Deleted %d %s (%s)", files, old ? files == 1 ? "old copy" : "old copies" : files == 1 ? "temporary file" : "temporary files", sz);
    c->strong = 1;
    c->p.kind = K_CLEAN;
    c->p.limit_s = 300;
    return 0;
}

/* ------------------------------------------------------------ building: dv-build (user/devbuild, docs/compile-on-devios.md) */
#ifndef DV_BUILD
#define DV_BUILD "/usr/bin/dv-build"                    /* a test's own dv-actions may name another one (-DDV_BUILD=...) */
#endif
static int m_compile(struct card *c, struct val *v, struct sb *why)
{
    char p[ACT_PATH], dir[ACT_PATH];
    struct vfs_stat st;
    const char *is, *how = v[2].set ? v[2].s.p : 0;
    int run = v[1].set && v[1].i, folder;
    if (v[0].s.p[0] != '/' || act_resolve(v[0].s.p, p, sizeof p) || !plain_text(p, (int)strlen(p), 0)) return no(why, "%.300s is not a full path.", v[0].s.p);
    if ((is = never_touch(p))) { sb_fmt(why, "%.300s is not built: %s." NEVER, p, is); return -EACCES; }
    if (vfs_stat(p, &st) || (!S_ISDIR(st.mode) && !S_ISREG(st.mode))) return no(why, "There is no file or folder %.300s.", p);
    folder = S_ISDIR(st.mode);
    strlcpy(dir, p, sizeof dir);
    if (!folder) *(strrchr(dir, '/') + (strrchr(dir, '/') == dir)) = 0;
    if ((is = never_write(dir, 0))) { sb_fmt(why, "Nothing is built in %.300s: %s." NEVER, dir, is); return -EACCES; }
    set(&c->title, run ? "Compile and run" : "Compile");
    set(&c->what, "dv-build looks at the %s, takes the tools that work on this computer (gcc or DeviOS's cc, make, CMake, Meson ...) and builds it%s into "
        "the folder's build/. %s%s", folder ? "folder" : "file", how ? !strcmp(how, "debug") ? " without optimisation, for debugging," : " optimised" : "",
        folder ? "A project's own build files (a Makefile, a configure script) can run any command, with all rights. " : "",
        run ? "Then the program it made runs, with all rights, for 30 minutes at most." : "Nothing it builds is started.");
    set(&c->undo, "Delete the folder build/ it made. A build in place (make, configure) also leaves its files beside the sources.");
    set(&c->yes, run ? "Compile and run" : "Compile");
    set(&c->past, "%s %.900s", run ? "Compiled and ran" : "Compiled", p);
    c->strong = folder || run;
    prog(c, DV_BUILD, p, run ? "--run" : 0, how ? !strcmp(how, "debug") ? "--debug" : "--release" : 0);
    strlcpy(c->p.dir, dir, sizeof c->p.dir);
    c->p.limit_s = 1800;
    return 0;
}

/* ------------------------------------------------------------ DeviOS's own work on a running machine ("devibuilder is like the os
 * heart of improving all aspects of the os and the kernel itself"): show a bug with a small test before a change and gone after it, run a test of the
 * source, and the small repairs that need no restart.  Each is typed: a name from a list or a file of DeviOS's, never a command line of the model's */
#ifndef DEVIOS_SRC
#define DEVIOS_SRC "/home/user/Projects/devios"         /* the kit's project DeviOS (apps/appkit/src.h), unpacked from /usr/src/devios.tar */
#endif
#define TRY_MAX 65536

static int words_ok(const char *s, int most)            /* plain words for a program's arguments: letters, digits, _ . / = : , + - */
{
    int n = 0, in = 0;
    for (const char *p = s; *p; p++) {
        if (*p == ' ') { in = 0; continue; }
        if (!k_isalnum((uint8_t)*p) && !strchr("_./=:,+-", *p)) return -1;
        if (!in) n++;
        in = 1;
    }
    return n <= most ? n : -1;
}
static void words_to(struct card *c, const char *s, int card)     /* each word an argument; card: also onto the card's command line */
{
    char w[200];
    for (const char *p = s; *p; ) {
        while (*p == ' ') p++;
        int k = 0;
        while (*p && *p != ' ') { if (k < (int)sizeof w - 1) w[k++] = *p; p++; }
        w[k] = 0;
        if (!k) continue;
        if (card) arg(c, w);
        else { sb_put(&c->p.argv, w, k + 1); c->p.argc++; }
    }
}
#define words_arg(c, s)  words_to(c, s, 1)
#define words_argv(c, s) words_to(c, s, 0)
static int read_text(const char *path, struct sb *o, struct sb *why)
{
    void *d = 0;
    size_t n = 0;
    if (vfs_read_all(path, &d, &n, TRY_MAX + 1) || n > TRY_MAX) { kmfree(d); return no(why, "%.300s cannot be read, or it is over 64 KB.", path); }
    sb_put(o, d ? d : "", (int)n);
    kmfree(d);
    if (!plain_text(o->p ? o->p : "", o->n, 1)) return no(why, "%.300s has characters in it that cannot be shown as text.", path);
    return 0;
}

/* try_program: no card.  The program can read what any app behind the fence may read (/usr, /lib, a few files of /etc), write its own folder and its
 * /tmp, and call the kernel as any program does; it reaches no network, no file of the owner's, no other process (docs/fence.md) */
static int m_try(struct card *c, struct val *v, struct sb *why)
{
    struct sb text = { 0 };
    char path[ACT_PATH], in[ACT_PATH];
    const char *is, *name = "test.c";
    struct vfs_stat st;
    int secs = v[2].set ? (int)KCLAMP(v[2].i, 1L, 120L) : 20, r = 0;
    if (v[0].set == v[1].set) return no(why, "Send either source (the whole C text of the test) or file (a .c file)%s.", "");
    if (v[1].set) {
        const char *f = v[1].s.p;
        if (f[0] != '/' && act_here[0]) { if (ksnprintf(in, sizeof in, "%s/%s", act_here, f) >= (int)sizeof in) return no(why, "%.300s is too long.", f); f = in; }
        if (f[0] != '/' || act_resolve(f, path, sizeof path) || !plain_text(path, (int)strlen(path), 0)) return no(why, "%.300s is not a full path, nor a file in the open project.", v[1].s.p);
        if ((is = never_touch(path))) { sb_fmt(why, "%.300s is not read: %s." NEVER, path, is); return -EACCES; }
        size_t l = strlen(path);
        if (l < 3 || strcmp(path + l - 2, ".c") || vfs_stat(path, &st) || !S_ISREG(st.mode)) return no(why, "%.300s is no C file (.c) that is there.", path);
        if ((r = read_text(path, &text, why))) return r;
        name = strrchr(path, '/') + 1;
    } else {
        if (!v[0].s.n || v[0].s.n > TRY_MAX) return no(why, "The test is empty or over 64 KB%s.", "");
        if (!plain_text(v[0].s.p, v[0].s.n, 1)) return no(why, "The test has characters in it that cannot be shown as text%s. Write it without them.", "");
        sb_put(&text, v[0].s.p, v[0].s.n);
    }
    if (v[3].set && words_ok(v[3].s.p, 8) < 0) { sb_free(&text); return no(why, "The arguments are plain words, 8 at most: letters, digits and _ . / = : , + -%s.", ""); }
    if (vfs_stat(DV_CC, &st)) { sb_free(&text); return no(why, "DeviOS's C compiler is not on this computer: install the packages devtools and musl-dev (install_program) first%s.", ""); }
    if (vfs_stat(DV_LIBC, &st)) { sb_free(&text); return no(why, "The C library for DeviOS's compiler is not on this computer: install the package musl-dev (install_program) first%s.", ""); }
    set(&c->title, "Try a test program");
    set(&c->what, "%s is compiled with DeviOS's own compiler and runs behind the fence for %d seconds at most, against the running system. It can read what any app may "
        "read and write only its own folder, which is deleted when it ends; it reaches no network and none of the owner's files.", name, secs);
    set(&c->undo, "Nothing to take back: it changes nothing on the system.");
    set(&c->yes, "Run it");
    set(&c->past, "Tried the test program %.200s", name);
    set(&c->exact, "cc -O1 -pthread test.c -o test && ./test%s%s\n\n", v[3].set && v[3].s.n ? " " : "", v[3].set ? v[3].s.p : "");
    c->head = c->exact.n - 2;
    sb_put(&c->exact, text.p, text.n);
    c->p.kind = K_TRY;
    c->fenced = 1;
    c->p.limit_s = secs + 70;                               /* the compiler's minute too; the run itself ends after secs (act_run.c, do_try) */
    sb_put(&c->p.data, text.p, text.n);
    sb_free(&text);
    words_argv(c, "test");                                  /* the card says it in its first line */
    if (v[3].set) words_argv(c, v[3].s.p);
    ksnprintf(c->p.dir, sizeof c->p.dir, "%s/try/%d-%d", act_dir, dv_getpid(), c->id);
    return 0;
}

/* run_test: the script's whole text on the card, its bytes checked again before it runs */
static int m_test(struct card *c, struct val *v, struct sb *why)
{
    char top[ACT_PATH], p[ACT_PATH], real[ACT_PATH], rel[200];
    const char *t = v[0].s.p, *s = v[1].set ? v[1].s.p : "run.sh", *how = 0, *is;
    struct vfs_stat st;
    struct sb text = { 0 };
    int mins = v[3].set ? (int)KCLAMP(v[3].i, 1L, 30L) : 10, r;
    if (!pkg_name(t)) return no(why, "%.80s is not the name of a folder in test/, like undo-all.", t);
    if (!pkg_name(s)) return no(why, "%.80s is not the name of a file in that folder, like run.sh.", s);
    if (v[2].set && words_ok(v[2].s.p, 8) < 0) return no(why, "The arguments are plain words, 8 at most: letters, digits and _ . / = : , + -%s.", "");
    if (act_resolve(DEVIOS_SRC, top, sizeof top) || vfs_stat(top, &st) || !S_ISDIR(st.mode)) return no(why, "DeviOS's source is not on this computer (%s): open the project DeviOS once.", DEVIOS_SRC);
    ksnprintf(rel, sizeof rel, "test/%s/%s", t, s);
    ksnprintf(p, sizeof p, "%s/%s", top, rel);
    if (act_resolve(p, real, sizeof real) || strcmp(real, p) || vfs_stat(real, &st) || !S_ISREG(st.mode)) return no(why, "There is no file %.300s (a link is not followed).", p);
    if ((is = never_touch(real))) { sb_fmt(why, "%.300s is not run: %s." NEVER, real, is); return -EACCES; }
    if ((r = read_text(real, &text, why))) return r;
    size_t l = strlen(s);
    int py = l > 3 && !strcmp(s + l - 3, ".py"), bash = !vfs_stat("/bin/bash", &st);
    if (py) how = "/usr/bin/python3";
    else if (!strncmp(text.p ? text.p : "", "#!/bin/sh", 9) && (text.p[9] == '\n' || text.p[9] == ' ')) how = "/bin/sh";
    else if ((l > 3 && !strcmp(s + l - 3, ".sh")) || !strncmp(text.p ? text.p : "", "#!/bin/bash", 11) || !strncmp(text.p ? text.p : "", "#!/usr/bin/env bash", 19)) how = bash ? "/bin/bash" : "/bin/sh";
    if (!how) { sb_free(&text); return no(why, "%.300s is no shell or Python script: only those are run here.", p); }
    if (vfs_stat(how, &st)) { sb_free(&text); return no(why, "%s is not on this computer: install it first.", how); }
    set(&c->title, "Run a test of DeviOS's source");
    set(&c->what, "The script below (%s, from DeviOS's source in %.300s) runs with all rights on this computer, in that folder, for %d minutes at most. A test may build "
        "and start programs and write in its own folders, most below /tmp: read it first.", rel, top, mins);
    set(&c->undo, "What the test changes cannot be taken back here.");
    set(&c->yes, "Run the test");
    set(&c->past, "Ran the test %.200s", rel);
    c->strong = 1;
    prog(c, how, rel, 0, 0);
    if (v[2].set) words_arg(c, v[2].s.p);
    c->head = c->exact.n;
    sb_fmt(&c->exact, "      (in %s)\n\n", top);
    sb_put(&c->exact, text.p, text.n);
    sb_free(&text);
    strlcpy(c->p.dir, top, sizeof c->p.dir);
    c->p.limit_s = mins * 60;
    struct script *x = &c->p.script[c->p.nscript++];
    strlcpy(x->path, real, sizeof x->path);
    if (file_sha(real, TRY_MAX, x->sha)) return no(why, "%.300s cannot be read.", real);
    return 0;
}

/* load or reload an add-on of DeviOS's: by its name, from the folder of the running core's ABI (/proc/modset), a file a package installed */
static int m_addon(struct card *c, struct val *v, struct sb *why)
{
    static const char *const never[] = { "linux", "update", "livepatch", "selfbuild", "install", 0 };
    char n[80], dir[200] = "", f[ACT_PATH], real[ACT_PATH], sz[32];
    char *t = 0;
    size_t len = 0;
    struct vfs_stat st;
    int reload = !strcmp(v[1].s.p, "reload");
    strlcpy(n, v[0].s.p, sizeof n);
    size_t l = strlen(n);
    if (l > 3 && !strcmp(n + l - 3, ".ko")) n[l - 3] = 0;
    if (!pkg_name(n) || strchr(n, '.')) return no(why, "%.80s is not an add-on's name, like snd-hda or sound.", v[0].s.p);
    for (int i = 0; never[i]; i++)
        if (!strcmp(n, never[i])) return no(why, "The add-on %s holds the fence, the updates or the installer: it is not loaded from here." NEVER, n);
    if (!vfs_read_all("/proc/modset", (void **)&t, &len, 512) && t)
        for (char *s = t; s && *s; s = strchr(s, '\n') ? strchr(s, '\n') + 1 : 0) if (!strncmp(s, "dir ", 4)) { strlcpy(dir, s + 4, sizeof dir); if (strchr(dir, '\n')) *strchr(dir, '\n') = 0; }
    kmfree(t);
    if (strncmp(dir, "/lib/modules/", 13) || strchr(dir + 13, '/')) return no(why, "The folder of the running core's add-ons is not known here%s.", "");
    ksnprintf(f, sizeof f, "%s/%s.ko", dir, n);
    if (act_resolve(f, real, sizeof real) || strcmp(real, f) || vfs_stat(f, &st) || !S_ISREG(st.mode)) return no(why, "DeviOS has no add-on %.80s for the running core.", n);
    size_txt(sz, sizeof sz, st.size);
    set(&c->title, reload ? "Load an add-on again" : "Load an add-on");
    if (reload) set(&c->what, "The kernel's add-on \"%s\" is loaded again from DeviOS's own file (%s) and takes over from the running one without a restart; it keeps its state. "
        "If it fails to start or crashes within 60 seconds, the one before comes back.", n, sz);
    else set(&c->what, "The kernel's add-on \"%s\" is loaded from DeviOS's own file (%s), with what it needs, and takes the devices it drives.", n, sz);
    set(&c->undo, reload ? "The one before comes back by itself if this one fails." : "It can be unloaded again (modunload), unless something uses it.");
    set(&c->yes, reload ? "Load it again" : "Load it");
    set(&c->past, "%s the add-on %s", reload ? "Loaded again" : "Loaded", n);
    c->strong = 1;
    prog(c, "/usr/bin/dvsys", reload ? "modreload" : "modload", n, reload ? f : 0);
    c->p.limit_s = 120;
    return 0;
}

/* a service: one the kernel keeps running (ended, it starts again by itself), or a boot job (/usr/share/devios/boot-jobs.d/NAME: ended, run again) */
#define JOBS "/usr/share/devios/boot-jobs.d"
static const struct { const char *name, *prog, *what; } kept[] = {
    { "sound", "dv-sound", "the sound service: sound stops for a second" },
    { "power", "dv-power", "the power service (fans, power plan, battery): the fans may run up for a moment" },
};
int job_pids(const char *line, int *pid, uint64_t *start, int most);    /* act_run.c: the running processes of a boot job's program */
static int m_service(struct card *c, struct val *v, struct sb *why)
{
    static const char *const never[] = { "devibuilder", "recovery", 0 };
    const char *n = v[0].s.p;
    char p[ACT_PATH], real[ACT_PATH], name[64], id[16];
    struct sb text = { 0 };
    int user, pid = 0;
    for (int i = 0; i < (int)KARRAY_SIZE(kept); i++) {
        if (strcmp(n, kept[i].name)) continue;
        char *t = 0, *l, *e;                                /* its process by name: /proc/procs */
        size_t len = 0;
        if (!vfs_read_all("/proc/procs", (void **)&t, &len, 1 << 20))
            for (l = t; l && *l && !pid; l = e ? e + 1 : 0) {
                if ((e = strchr(l, '\n'))) *e = 0;
                char *tab = strchr(l, '\t'), *sp = tab ? tab : l + strlen(l);
                while (sp > l && sp[-1] != ' ') sp--;
                if (!strncmp(sp, kept[i].prog, strlen(kept[i].prog)) && (sp[strlen(kept[i].prog)] == 0 || sp[strlen(kept[i].prog)] == '\t')) pid = (int)kstrtol(l, 0, 10);
            }
        kmfree(t);
        if (pid < 2 || proc_was(pid, name, sizeof name, &c->p.pid_start, &user) || !user) return no(why, "%s does not run now; the kernel starts it by itself when it can.", kept[i].prog);
        ksnprintf(id, sizeof id, "%d", pid);
        set(&c->title, "Restart a service");
        set(&c->what, "%s (number %d), %s, is ended; the kernel starts it again within a few seconds.", kept[i].prog, pid, kept[i].what);
        set(&c->undo, "Nothing to take back: it comes back as it was.");
        set(&c->yes, "Restart it");
        set(&c->past, "Restarted %s", kept[i].prog);
        c->p.pid = pid;
        return prog(c, "/usr/bin/kill", "-TERM", id, 0);
    }
    if (!pkg_name(n)) return no(why, "%.80s is no service's name: sound, power, or a boot job's name from " JOBS ".", n);
    for (int i = 0; never[i]; i++) if (!strcmp(n, never[i])) return no(why, "The boot job %s is DeviBuilder's own or Recovery's: it is not restarted from here." NEVER, n);
    ksnprintf(p, sizeof p, JOBS "/%s", n);
    if (act_resolve(p, real, sizeof real) || strcmp(real, p) || read_text(real, &text, why)) { sb_free(&text); why->n = 0; return no(why, "There is no service or boot job %.80s. The services: sound, power, and the names in " JOBS ".", n); }
    char *nl = text.p ? strchr(text.p, '\n') : 0;
    if (nl) { *nl = 0; text.n = (int)(nl - text.p); }
    if (!text.n || text.p[0] != '/') { sb_free(&text); return no(why, "The boot job %.80s has no program to start.", n); }
    int pids[8];
    uint64_t st[8];
    int k = job_pids(text.p, pids, st, 8);
    set(&c->title, "Restart a boot job");
    set(&c->what, "The boot job \"%s\" is ended (%d %s of it %s) and started again as at the computer's start, with the line below.", n, k, k == 1 ? "process" : "processes", k == 1 ? "runs" : "run");
    set(&c->undo, "Nothing to take back: it starts again as at the computer's start.");
    set(&c->yes, "Restart it");
    set(&c->past, "Restarted the boot job %s", n);
    set(&c->exact, "%s", text.p);
    sb_put(&c->p.data, text.p, text.n);
    sb_free(&text);
    c->p.nscript = 1;                                       /* the job's file is read again before it runs */
    strlcpy(c->p.script[0].path, real, sizeof c->p.script[0].path);
    if (file_sha(real, TRY_MAX, c->p.script[0].sha)) return no(why, "%.300s cannot be read.", real);
    c->strong = 1;
    c->p.kind = K_JOB;
    c->p.limit_s = 60;
    strlcpy(c->p.path, real, sizeof c->p.path);
    return 0;
}

/* a check from a fixed list, switched on or off; none lasts past a restart */
static const struct { const char *name, *what, *on[4], *off[4]; } checks[] = {
    { "gfxaccel_check", "the check of the desktop's copies on the graphics engine (each copy compared with the CPU's; a difference goes into the log as gxa: check)",
      { "/usr/bin/dvsys", "gfxaccel", "check", "on" }, { "/usr/bin/dvsys", "gfxaccel", "check", "off" } },
    { "gfxaccel", "the desktop's copies on the graphics engine (off: the CPU draws everything, from the next frame)",
      { "/usr/bin/dvsys", "gfxaccel", "on", 0 }, { "/usr/bin/dvsys", "gfxaccel", "off", 0 } },
};
static int m_switch(struct card *c, struct val *v, struct sb *why)
{
    int on = !strcmp(v[1].s.p, "on");
    for (int i = 0; i < (int)KARRAY_SIZE(checks); i++) {
        if (strcmp(v[0].s.p, checks[i].name)) continue;
        const char *const *a = on ? checks[i].on : checks[i].off;
        set(&c->title, on ? "Switch a check on" : "Switch a check off");
        set(&c->what, "%s: %s. It holds until the next restart.", on ? "Switched on" : "Switched off", checks[i].what);
        set(&c->undo, "Switch it %s again, or restart the computer.", on ? "off" : "on");
        set(&c->yes, on ? "Switch it on" : "Switch it off");
        set(&c->past, "Switched %s %s", checks[i].name, on ? "on" : "off");
        return prog(c, a[0], a[1], a[2], a[3]);
    }
    return no(why, "%.80s is no check of the list: gfxaccel_check, gfxaccel.", v[0].s.p);
}

/* ------------------------------------------------------------ the last one */
char act_here[256];

/* A walk over the whole drive (find /, du /, ls -R /, grep -r x /) reads every file's details, and on DeviOS each costs the first processor some
 * milliseconds: a find / can hold it for many minutes.  0, or what to say */
static const char WHOLE[] = "That would walk through the whole drive, which takes many minutes on DeviOS and slows everything else down. In the open project use "
    "search_source (a word, or \"file names\") and list_folder with a path in it like user/clippy; elsewhere name the folder where it can be, like /home/user or /etc";
static const char *whole_disk(const char *cmd, int n)
{
    char tok[16][64];
    int k = 0, i = 0;
    for (;;) {
        int end = i >= n || strchr("|;&\n()", cmd[i]);
        if (end) {                                      /* one simple command in tok[0..k) */
            int a = 0;
            while (a < k && (!strcmp(tok[a], "nice") || !strcmp(tok[a], "time") || !strcmp(tok[a], "command") || !strcmp(tok[a], "exec") || !strcmp(tok[a], "busybox")))
                a++;
            if (a < k && !strcmp(tok[a], "timeout")) { a++; while (a < k && tok[a][0] == '-') a++; a++; }
            if (a < k) {
                const char *p = strrchr(tok[a], '/') ? strrchr(tok[a], '/') + 1 : tok[a];
                int root = 0, rec = 0;
                for (int j = a + 1; j < k; j++) {
                    root |= !strcmp(tok[j], "/") || !strcmp(tok[j], "/*") || !strcmp(tok[j], "/.") || !strcmp(tok[j], "//");
                    rec |= tok[j][0] == '-' && (strchr(tok[j], 'R') || (strcmp(p, "ls") && strchr(tok[j], 'r')) || !strcmp(tok[j], "--recursive"));
                }
                int walks = !strcmp(p, "find") || !strcmp(p, "du") || !strcmp(p, "tree") || !strcmp(p, "rg") ||
                            ((!strcmp(p, "ls") || !strcmp(p, "grep") || !strcmp(p, "egrep") || !strcmp(p, "fgrep") || !strcmp(p, "chmod") || !strcmp(p, "chown")) && rec);
                if (root && walks) return WHOLE;
            }
            k = 0;
            if (i >= n) return 0;
            i++;
            continue;
        }
        if (cmd[i] == ' ' || cmd[i] == '\t') { i++; continue; }
        int l = 0;                                      /* a word, its quotes taken off */
        char q = 0;
        while (i < n && (q || !strchr(" \t|;&\n()", cmd[i]))) {
            if (!q && (cmd[i] == '"' || cmd[i] == '\'')) q = cmd[i];
            else if (q && cmd[i] == q) q = 0;
            else if (l < 63) tok[k < 16 ? k : 15][l++] = cmd[i];
            i++;
        }
        tok[k < 16 ? k : 15][l] = 0;
        if (k < 16) k++;
    }
}

static int m_shell(struct card *c, struct val *v, struct sb *why)
{
    struct sb notes = { 0 };
    char dir[ACT_PATH], in[ACT_PATH];
    struct vfs_stat st;
    const char *cmd = v[0].s.p, *is, *want = v[1].set ? v[1].s.p : act_here[0] && !vfs_stat(act_here, &st) && S_ISDIR(st.mode) ? act_here : vfs_stat("/home/user", &st) ? "/" : "/home/user";
    int n = v[0].s.n;
    if (v[1].set && want[0] != '/' && act_here[0]) {     /* a folder in the open project: "user/clippy" */
        if (ksnprintf(in, sizeof in, "%s/%s", act_here, want) >= (int)sizeof in) return no(why, "There is no folder %.300s.", want);
        want = in;
    }
    if (n <= 4000 && (is = whole_disk(cmd, n))) { sb_fmt(why, "The command was not run: %s.", is); return -EACCES; }
    if (act_resolve(want, dir, sizeof dir) || !plain_text(dir, (int)strlen(dir), 0) || vfs_stat(dir, &st) || !S_ISDIR(st.mode)) return no(why, "There is no folder %.300s.", want);
    if ((is = never_touch(dir))) { sb_fmt(why, "Not in the folder %.300s: %s." NEVER, dir, is); return -EACCES; }
    if (n > 4000) return no(why, "The command is too long%s.", "");
    if (!plain_text(cmd, n, 1)) return no(why, "The command has characters in it that are not seen on the card%s. Write it without them.", "");
    sb_put(&c->exact, cmd, n);                              /* the text of its scripts comes behind it */
    c->head = n;
    int r = 0;
    if (act_full) {
        if ((is = full_text(cmd, n, dir, 0))) { sb_fmt(why, "The command was not run: %s." NEVER, is); return -EACCES; }
    } else r = shell_check(c, cmd, n, dir, &notes, why);
    if (r) {
        if (!why->n) sb_put(why, "The command could not be checked", -1);
        sb_put(why, ". The command was not run and the owner was not asked. If it can be written in a plainer way or there is an action for it, use that; what is private or belongs to disks, "
               "the installer, the boot files or the keys is never done, so say so and look for no way around it.", -1);
        sb_free(&notes);
        return -EACCES;
    }
    set(&c->title, "Run a command");
    set(&c->what, "This command runs with all rights on this computer, in the folder %.700s. DeviBuilder does not know what it will do: read it. ", dir);
    if (notes.n) { sb_put(&c->what, "\n", 1); sb_put(&c->what, notes.p, notes.n - 1); }
    set(&c->undo, "What it changes or deletes cannot be taken back here.");
    set(&c->yes, "Run it");
    set(&c->past, "Ran: %.200s", cmd);                       /* the owner reads in the talk what was done, not only that something was */
    for (int i = 0; i < c->past.n; i++) if ((uint8_t)c->past.p[i] < 32) c->past.p[i] = ' ';
    c->strong = 1;
    c->p.kind = K_PROG;
    c->p.limit_s = act_full ? 300 : 120;                 /* one command, not a job: dv-build, installs and releases have actions of their own */
    strlcpy(c->p.dir, dir, sizeof c->p.dir);
    sb_put(&c->p.argv, "/bin/sh\0-c", 11);
    sb_put(&c->p.argv, cmd, n + 1);
    c->p.argc = 3;
    sb_free(&notes);
    return 0;
}

/* ------------------------------------------------------------ the list */
#define FROM { "from", 's', 0, "devios: DeviOS's own packages (the default); alpine: Alpine's catalog", "devios|alpine" }
static const struct action table[] = {
    { "install_program", "Install a package.", { { "name", 's', 1, "the package's name", 0 }, FROM }, m_install },
    { "remove_program", "Remove an installed package.", { { "name", 's', 1, "the package's name", 0 }, FROM }, m_remove },
    { "check_updates", "Look for a newer build of DeviOS.", { { 0, 0, 0, 0, 0 } }, m_check },
    { "update", "Install the newest build of DeviOS, or the newest versions of the programs from Alpine.", { { "what", 's', 1, "which", "devios|alpine" } }, m_update },
    { "start_program", "Start a program.", { { "name", 's', 1, "like files, editor, terminal, firefox", 0 }, { "file", 's', 0, "full path of a file to open", 0 } }, m_start },
    { "close_program", "Ask a program's windows to close.", { { "name", 's', 1, "like files, editor, firefox", 0 } }, m_close },
    { "end_program", "End a program that hangs.", { { "pid", 'i', 1, "its number from running_programs", 0 }, { "force", 'b', 0, "only if ending it did not help", 0 } }, m_end },
    { "power_plan", "Change the power plan.", { { "plan", 's', 1, "which", "saver|balanced|performance" } }, m_plan },
    { "brightness", "Set the screen's brightness.", { { "percent", 'i', 1, "5 to 100", 0 } }, m_bright },
    { "volume", "Set the volume, or mute.", { { "percent", 'i', 0, "0 to 100", 0 }, { "mute", 'b', 0, "sound off or on", 0 } }, m_volume },
    { "text_size", "Make the text and everything on the screen bigger or smaller, for this account.", { { "size", 's', 1, "which", "normal|large|larger|very_large|biggest" } }, m_text },
    { "put_on_desktop", "Put a website or a program on this account's desktop, as an icon.", { { "label", 's', 1, "the name under the icon, like Facebook", 0 },
      { "address", 's', 0, "a web page, beginning with https://", 0 }, { "program", 's', 0, "or a program, like files or chrome", 0 } }, m_icon_add },
    { "take_off_desktop", "Take an icon off this account's desktop.", { { "label", 's', 1, "the name under the icon, as it stands there", 0 } }, m_icon_remove },
    { "clean_up", "Delete old temporary files, or old copies that DeviBuilder kept.", { { "what", 's', 1, "which", "temporary_files|old_copies" }, { "days", 'i', 0, "not changed for so many days", 0 } }, m_clean },
    { "write_file", "Write a text file outside the project, new or over an old one.", { { "path", 's', 1, "the full path", 0 }, { "text", 's', 1, "the whole new text", 0 } }, m_write },
    { "delete_file", "Delete one file. A copy is kept.", { { "path", 's', 1, "the full path", 0 } }, m_delete },
    { "restore_file", "Put back a copy that write_file or delete_file kept.", { { "copy", 's', 1, "the copy's name from that answer", 0 } }, m_back },
    { "restart", "Restart or shut down the computer.", { { "how", 's', 1, "which", "restart|shut_down" } }, m_restart },
    { "compile", "Compile a source file or a folder with dv-build: C, C++, a Makefile, CMake, Meson, configure, Rust, Go, Node.js, Python. It picks the tools that "
      "work here and builds into the folder's build/. The answer has the build's first errors; a missing tool is named with what installs it (then install_program).",
      { { "path", 's', 1, "full path of the file or folder", 0 }, { "run", 'b', 0, "also run the program it made", 0 }, { "how", 's', 0, "optimised or for debugging; the project's own way if left out", "release|debug" } }, m_compile },
    { "try_program", "Compiles a small C test program with DeviOS's own compiler and runs it behind the fence against the running system, for a few seconds; gives its "
      "output and exit status. To show a bug before a change and that it is gone after it: print PASS or FAIL. It can read what any app may and write only its own folder and /tmp; "
      "no network, none of the owner's files, no other process. Nobody is asked: it changes nothing.",
      { { "source", 's', 0, "the whole C text of the test (#include <stdio.h> ... int main(void) ...)", 0 }, { "file", 's', 0, "or a .c file: a full path, or a file in the open project", 0 },
        { "seconds", 'i', 0, "how long it may run, 1 to 120; 20 if left out", 0 }, { "args", 's', 0, "its arguments: plain words, 8 at most", 0 } }, m_try },
    { "run_test", "Runs one test of DeviOS's source on this computer: test/NAME/run.sh (or another script in that folder), with all rights. The owner reads the script on the card first. Gives its output and exit status.",
      { { "test", 's', 1, "the folder in test/, like undo-all", 0 }, { "script", 's', 0, "a .sh or .py file in it; run.sh if left out", 0 },
        { "args", 's', 0, "its arguments: plain words, 8 at most", 0 }, { "minutes", 'i', 0, "how long it may run, 1 to 30; 10 if left out", 0 } }, m_test },
    { "reload_addon", "Loads one of DeviOS's own kernel add-ons (.ko) again without a restart (it keeps its state; the one before comes back if it fails), or loads one that is not loaded.",
      { { "name", 's', 1, "the add-on's name, like snd-hda or sound", 0 }, { "how", 's', 1, "which", "reload|load" } }, m_addon },
    { "restart_service", "Restarts a system service (sound, power: the kernel starts it again) or a boot job by its name (a file in /usr/share/devios/boot-jobs.d): ends it and starts it again.",
      { { "name", 's', 1, "sound, power, or the boot job's name", 0 } }, m_service },
    { "switch_check", "Switches one of DeviOS's checks on or off, until the next restart: gfxaccel_check (the graphics engine's copies compared with the CPU's), gfxaccel (the copies on the graphics engine at all).",
      { { "check", 's', 1, "which", "gfxaccel_check|gfxaccel" }, { "to", 's', 1, "which", "on|off" } }, m_switch },
    { "run_command", "One shell command, only when no other action does it. Plain commands joined by | && || ; with > and < only: no variables, $(...), loops, cd or &. It starts DeviOS's programs and short scripts of the owner's, never what was made here. "
      "It is ended after 2 minutes (5 in Full mode). Never over the whole drive (find /, du /, ls -R /): that is refused.",
      { { "command", 's', 1, "the command", 0 }, { "folder", 's', 0, "where it runs: a full path, or a folder in the open project like user/clippy; left out: the open project's folder, else /home/user", 0 } }, m_shell },
};

/* The Help chat (act_chat): these few, each asked for; anything else is declined with the words below, which the model passes on kindly */
int act_chat;
static const char *const chat_ok[] = { "volume", "brightness", "text_size", "put_on_desktop", "take_off_desktop", "start_program", "close_program", 0 };
static int chat_only(const struct action *a) { return a->make == m_text || a->make == m_icon_add || a->make == m_icon_remove; }
static int chat_allows(const char *name)
{
    for (int i = 0; chat_ok[i]; i++) if (!strcmp(chat_ok[i], name)) return 1;
    return 0;
}
#define CHAT_NO "The Help chat does not do this%s: erasing, installing programs or drivers, accounts and DeviOS's own files are for the owner. Nothing was done. " \
                "Say kindly in one or two plain sentences that the owner can do it, and look for no way around it."

const char *act_spec(void)
{
    static struct sb spec[3];                               /* 1: in Full mode, 2: the Help chat's */
    int which = act_chat ? 2 : !!act_full;
    struct sb o = spec[which];
    if (o.n) return o.p;
    for (int i = 0, m = 0; i < (int)KARRAY_SIZE(table); i++) {
        const struct action *a = &table[i];
        if (act_chat ? !chat_allows(a->name) : chat_only(a)) continue;
        sb_fmt(&o, "%s{\"type\":\"function\",\"function\":{\"name\":\"%s\",\"description\":\"", m++ ? "," : "", a->name);
        sb_json(&o, act_full && a->make == m_shell ? "Any shell command, run at once as the system's administrator, in one go: variables, loops, scripts and what was made here too. It has an hour at most; what it leaves running in the background ends with it." : a->about, -1);
        sb_put(&o, act_full || a->make == m_try ? "\"" : act_chat ? " She is asked first, with Yes and No.\"" : " The owner is asked first.\"", -1);
        sb_put(&o, ",\"parameters\":{\"type\":\"object\",\"properties\":{", -1);
        for (int k = 0; k < NP && a->p[k].key; k++) {
            const struct param *p = &a->p[k];
            sb_fmt(&o, "%s\"%s\":{\"type\":\"%s\",\"description\":\"", k ? "," : "", p->key, p->type == 's' ? "string" : p->type == 'i' ? "integer" : "boolean");
            sb_json(&o, p->about, -1);
            sb_put(&o, "\"", 1);
            if (p->choice) {
                sb_put(&o, ",\"enum\":[\"", -1);
                for (const char *q = p->choice; *q; q++) if (*q == '|') sb_put(&o, "\",\"", 3); else sb_put(&o, q, 1);
                sb_put(&o, "\"]", 2);
            }
            sb_put(&o, "}", 1);
        }
        sb_put(&o, "},\"required\":[", -1);
        for (int k = 0, m = 0; k < NP && a->p[k].key; k++) if (a->p[k].need) sb_fmt(&o, "%s\"%s\"", m++ ? "," : "", a->p[k].key);
        sb_put(&o, "]}}}", -1);
    }
    spec[which] = o;
    return o.bad ? "" : o.p;
}

static const struct action *find(const char *name)
{
    for (int i = 0; i < (int)KARRAY_SIZE(table); i++) if (!strcmp(table[i].name, name)) return &table[i];
    return 0;
}

int act_known(const char *name) { const struct action *a = find(name); return a && (act_chat || !chat_only(a)); }

/* ------------------------------------------------------------ what the model sent */
static const char *sp(const char *p, const char *e) { while (p < e && k_isspace((uint8_t)*p)) p++; return p; }

static int choice_ok(const char *l, const char *s)
{
    size_t n = strlen(s);
    for (const char *p = l; p; p = strchr(p, '|') ? strchr(p, '|') + 1 : 0) if (n && !strncmp(p, s, n) && (!p[n] || p[n] == '|')) return 1;
    return 0;
}

/* only the members of the table, each once, each of its kind; anything else is refused, not passed over */
static int read_args(const struct action *a, const char *p, const char *e, struct val *v, struct sb *why)
{
    struct sb k = { 0 };
    p = sp(p, e);
    if (p < e && !strncmp(p, "null", KMIN((size_t)(e - p), 4ul)) && e - p >= 4) p = sp(p + 4, e);
    else if (p < e) {
        if (*p != '{') goto bad;
        p = sp(p + 1, e);
        while (p < e && *p != '}') {
            sb_free(&k);
            int i = 0;
            if (*p != '"' || js_str(p, e, &k)) goto bad;
            if (!(p = js_skip(p, e))) goto bad;
            p = sp(p, e);
            if (p >= e || *p != ':') goto bad;
            p = sp(p + 1, e);
            const char *end = js_skip(p, e);
            if (!end) goto bad;
            while (i < NP && a->p[i].key && strcmp(a->p[i].key, k.p ? k.p : "")) i++;
            if (i == NP || !a->p[i].key) { sb_fmt(why, "%s takes no \"%.40s\". Nothing was done.", a->name, k.p && plain_text(k.p, k.n, 0) ? k.p : "?"); goto out; }
            if (v[i].set) goto bad;
            if (a->p[i].type == 's') {
                if (js_str(p, e, &v[i].s) || v[i].s.bad) goto kind;
                if (!v[i].s.p) sb_put(&v[i].s, "", 0);
                if ((int)strlen(v[i].s.p) != v[i].s.n) goto kind;
                for (const char *q = p; q + 6 <= end; q++) { if (*q == '\\' && q[1] == '\\') q++; else if (!memcmp(q, "\\u0000", 6)) goto kind; }
                if (a->p[i].choice && !choice_ok(a->p[i].choice, v[i].s.p)) goto kind;
                if (!v[i].s.n && a->p[i].need && strcmp(a->p[i].key, "text")) goto kind;
            } else if (a->p[i].type == 'i') {
                const char *q = p + (*p == '"'), *z = end - (*p == '"');
                if (q >= z || z - q > 9) goto kind;
                for (const char *x = q; x < z; x++) if (!k_isdigit((uint8_t)*x)) goto kind;
                v[i].i = js_int(p, e, -1);
            } else {
                if (end - p == 4 && !memcmp(p, "true", 4)) v[i].i = 1;
                else if (!(end - p == 5 && !memcmp(p, "false", 5))) goto kind;
            }
            v[i].set = 1;
            p = sp(end, e);
            if (p < e && *p == ',') { p = sp(p + 1, e); if (p >= e || *p != '"') goto bad; }
            else if (p >= e || *p != '}') goto bad;
            continue;
        kind:
            sb_fmt(why, "\"%s\" of %s is not right: %s%s%s. Nothing was done.", a->p[i].key, a->name, a->p[i].about, a->p[i].choice ? ", one of " : "", a->p[i].choice ? a->p[i].choice : "");
            goto out;
        }
        if (p >= e) goto bad;
        p = sp(p + 1, e);
    }
    if (p < e) goto bad;
    for (int i = 0; i < NP && a->p[i].key; i++) if (a->p[i].need && !v[i].set) { sb_fmt(why, "%s needs \"%s\": %s. Nothing was done.", a->name, a->p[i].key, a->p[i].about); goto out; }
    sb_free(&k);
    return 0;
bad:
    sb_fmt(why, "The values for %s cannot be read. Nothing was done.", a->name);
out:
    sb_free(&k);
    return -EINVAL;
}

int act_propose(const char *name, const char *args, int n, struct sb *why)
{
    const struct action *a = find(name);
    struct val v[NP];
    memset(v, 0, sizeof v);
    if (!a) return no(why, "There is no such action%s. Nothing was done.", "");
    if (act_chat && !chat_allows(name)) return no(why, CHAT_NO, "");
    if (!act_chat && chat_only(a)) return no(why, "There is no such action%s. Nothing was done.", "");
    int r = read_args(a, args ? args : "", args ? args + (n < 0 ? (int)strlen(args) : n) : args, v, why);
    struct card *c = 0;
    if (!r && !(c = card_new())) r = no(why, "Too many cards wait for the owner already%s. Nothing was done.", "");
    if (!r) r = a->make(c, v, why);
    if (!r && (c->title.bad || c->what.bad || c->exact.bad || c->undo.bad || c->yes.bad || c->p.argv.bad || c->p.data.bad || c->p.list.bad)) r = no(why, "There is not enough free memory%s. Nothing was done.", "");
    for (int i = 0; i < NP; i++) sb_free(&v[i].s);
    if (r) { if (c) card_free(c); return r < 0 ? r : -EINVAL; }
    c->state = ACT_WAIT;
    return c->id;
}
