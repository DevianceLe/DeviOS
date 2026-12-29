/* pg_programs.c -- Programs: the default web browser of this account (its desktop.conf browser=, docs/accounts.md),
 * what is installed (the .desktop files), its size and removal (package records in /var/lib/dvpkg, the pkg and apk commands), what
 * starts by itself (autostart.conf) and what opens a kind of file (openwith.conf; the default browser). */
#include "set.h"
#include "../login/simple.h"
#define DBDIR "/var/lib/dvpkg/installed"
#define ALPDIR "/var/lib/dvpkg/alpine/installed"
#define AUTO  "/etc/devios/autostart.conf"
#define OPENW "/etc/devios/openwith.conf"

enum { ID_APP = 1, ID_AUTO, ID_OPEN, ID_MORE, ID_WEB };     /* the search knows them by number (pg_ext.c set_index) */
#define MAXA 64
#define MAXW 8
#define WEB_PICK "web-browser"                  /* openwith.conf: this kind of file opens in the default browser */
static char web[MAXW][48], wshow[MAXW + 1][48]; /* the installed web browsers (by name), and the rows shown */
static int nweb, nwshow;
static struct prog { char id[48], pkg[64]; uint64_t size; int required, alpine, known; } pr[MAXA];
static int npr, scanned, scanning, removing = -1;
static const struct { const char *name, *exts; } kind[] = {
    { "Text", ".txt .log .conf .ini .md .json" }, { "Program source", ".c .h .py .sh .s .asm .js .css" }, { "Web pages", ".html .htm" },
    { "Pictures", ".png .jpg .jpeg .gif .bmp .ppm" }, { "PDF", ".pdf" }, { "Sounds", ".wav" }, { "Films", ".mp4 .mkv" } };
#define NKIND ((int)KARRAY_SIZE(kind))
static const char *oname[NKIND][14];
static const char *oid[NKIND][14];

static const struct ui_app_rec *usable(int i)
{
    const struct ui_app_rec *a = ui_app_get(i);
    return a && a->manifest && !a->nodisplay && !a->hidden && a->app.id && a->app.name ? a : 0;
}

static const struct ui_app_rec *rec_of(const char *id)
{
    for (int i = 0; i < ui_app_count(); i++) { const struct ui_app_rec *a = usable(i); if (a && !strcmp(a->app.id, id)) return a; }
    return 0;
}

/* the number after "key": at or after p, 0 when there is none */
static const char *json_at(const char *p, const char *key)
{
    char k[40];
    ksnprintf(k, sizeof k, "\"%s\"", key);
    const char *s = p ? strstr(p, k) : 0;
    if (!s) return 0;
    s += strlen(k);
    while (*s == ' ' || *s == ':') s++;
    return s;
}
static void one_devios(const char *file, char *t)               /* DeviOS's own package: its manifest */
{
    const char *app = json_at(t, "app"), *id = app && *app == '{' ? json_at(app, "id") : 0;
    if (!id || *id++ != '"') return;
    for (int i = 0; i < npr; i++) {
        size_t l = strlen(pr[i].id);
        if (strncmp(id, pr[i].id, l) || id[l] != '"') continue;
        const char *q = json_at(t, "required");
        pr[i].required = q && (*q == '1' || *q == 't');
        pr[i].size = 0;
        for (const char *s = t; (s = json_at(s, "size")) != 0; ) pr[i].size += (uint64_t)kstrtoll(s, 0, 10);
        strlcpy(pr[i].pkg, file, sizeof pr[i].pkg);
        char *e = strrchr(pr[i].pkg, '.');
        if (e) *e = 0;
        pr[i].known = 1;
    }
}
static void one_alpine(const char *file, char *t, size_t n)      /* Alpine's: lines that end with a 0, "R:x.desktop" */
{
    uint64_t size = 0;
    for (size_t o = 0; o < n; o += strlen(t + o) + 1) {
        if (!strncmp(t + o, "I:", 2)) size = (uint64_t)kstrtoll(t + o + 2, 0, 10);
        if (strncmp(t + o, "R:", 2)) continue;
        for (int i = 0; i < npr; i++) {
            size_t l = strlen(pr[i].id);
            if (pr[i].known || strncmp(t + o + 2, pr[i].id, l) || strcmp(t + o + 2 + l, ".desktop")) continue;
            strlcpy(pr[i].pkg, file, sizeof pr[i].pkg);
            pr[i].size = size;
            pr[i].alpine = pr[i].known = 1;
        }
    }
}
static void scan(struct job *j)
{
    (void)j;
    for (int a = 0; a < 2; a++) {
        int e = 0;
        vfs_file *d = vfs_open(a ? ALPDIR : DBDIR, O_RDONLY | O_DIRECTORY, 0, &e);
        struct vfs_dirent de;
        while (d && vfs_readdir(d, &de) > 0) {
            char p[300];
            void *t = 0;
            size_t n = 0;
            if (de.name[0] == '.' || (!a && strncmp(de.name, "app-", 4) && strncmp(de.name, "gl-", 3))) continue;
            ksnprintf(p, sizeof p, "%s/%s", a ? ALPDIR : DBDIR, de.name);
            if (vfs_read_all(p, &t, &n, 16u << 20)) continue;
            if (a) one_alpine(de.name, t, n);
            else one_devios(de.name, t);
            kmfree(t);
        }
        if (d) vfs_close(d);
    }
}
static void scan_done(struct job *j) { (void)j; scanning = 0; scanned = 1; }

/* the "key=" line of a desktop entry has the word w (between ';') */
static int has_word(const char *t, const char *key, const char *w)
{
    size_t kl = strlen(key), wl = strlen(w);
    for (const char *l = t; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : 0) {
        if (strncmp(l, key, kl) || l[kl] != '=') continue;
        for (const char *s = l + kl + 1; *s && *s != '\n' && *s != '\r'; ) {
            const char *e = s;
            while (*e && *e != ';' && *e != '\n' && *e != '\r') e++;
            if ((size_t)(e - s) == wl && !strncmp(s, w, wl)) return 1;
            s = *e == ';' ? e + 1 : e;
        }
    }
    return 0;
}
/* a web browser: its desktop entry's Categories has WebBrowser, or its MimeType x-scheme-handler/https or text/html (Chrome, Firefox
 * */
static int is_browser(const char *id)
{
    char p[128];
    ksnprintf(p, sizeof p, "/usr/share/applications/%s.desktop", id);
    char *t = rd(p, 16384);
    int yes = t && (has_word(t, "Categories", "WebBrowser") || has_word(t, "MimeType", "x-scheme-handler/https") || has_word(t, "MimeType", "text/html"));
    kmfree(t);
    return yes;
}
/* sd_browser's question in Settings: an installed app of this id ("chrome": any with chrome in its id) */
static int web_there(const char *id, char *out, size_t cap)
{
    const struct ui_app_rec *a = rec_of(id);
    for (int i = 0; !a && !strcmp(id, "chrome") && i < ui_app_count(); i++) {
        const struct ui_app_rec *b = usable(i);
        if (b && strstr(b->app.id, "chrome")) a = b;
    }
    if (!a) return 0;
    strlcpy(out, a->app.id, cap);
    return 1;
}
static void enter(int on)
{
    if (!on || scanning) return;
    ui_app_scan_manifests();
    npr = 0;
    memset(pr, 0, sizeof pr);
    for (int i = 0; i < ui_app_count() && npr < MAXA; i++) {
        const struct ui_app_rec *a = usable(i);
        if (!a) continue;
        int k = npr++;                                          /* by name */
        for (; k > 0; k--) {
            const struct ui_app_rec *b = rec_of(pr[k - 1].id);
            if (!b || strcasecmp(b->app.name, a->app.name) <= 0) break;
            pr[k] = pr[k - 1];
        }
        strlcpy(pr[k].id, a->app.id, sizeof pr[0].id);
    }
    nweb = 0;
    for (int i = 0; i < npr && nweb < MAXW; i++) if (is_browser(pr[i].id)) strlcpy(web[nweb++], pr[i].id, sizeof web[0]);
    scanning = job_work(scan, scan_done, 0) == 0;
}

/* X-DeviOS-Autostart of the program's own file */
static int own_auto(const char *id)
{
    char p[128];
    ksnprintf(p, sizeof p, "/usr/share/applications/%s.desktop", id);
    char *t = rd(p, 16384), v[16] = "";
    char *s = t ? strstr(t, "\nX-DeviOS-Autostart") : 0;
    if (s && (s = strchr(s, '='))) { s++; while (*s == ' ') s++; for (int i = 0; i < 15 && s[i] && s[i] != '\n'; i++) { v[i] = s[i]; v[i + 1] = 0; } }
    kmfree(t);
    return !strncmp(v, "true", 4) || v[0] == '1';
}
static void first_ext(int k, char *b, size_t cap)
{
    size_t i = 0;
    while (kind[k].exts[i] && kind[k].exts[i] != ' ' && i < cap - 1) { b[i] = kind[k].exts[i]; i++; }
    b[i] = 0;
}
/* the account's default browser: the one web links open in (sd_browser: its browser= list, then Chrome, Firefox) */
static void build_web(void)
{
    struct sd_conf c;
    char now[48];
    sd_load_current(&c, 0, 0);
    if (!sd_browser(&c, web_there, now, sizeof now)) now[0] = 0;
    f_head("Default browser");
    nwshow = 0;
    for (int k = 0; k < nweb; k++) strlcpy(wshow[nwshow++], web[k], sizeof wshow[0]);
    int listed = !now[0];
    for (int k = 0; k < nwshow; k++) listed |= !strcmp(wshow[k], now);
    if (!listed) strlcpy(wshow[nwshow++], now, sizeof wshow[0]);       /* browser= names a program that is no browser by its entry */
    for (int k = 0; k < nwshow; k++) {
        const struct ui_app_rec *a = rec_of(wshow[k]);
        if (!a) continue;
        int icon = ui_app_icon_id(wshow[k]), on = !strcmp(wshow[k], now);
        f_item(ID_WEB, k, icon > 0 ? icon : UI_ICON_BROWSER, a->app.name, a->comment, on ? "Default" : 0, on ? 0 : "Make default", 0, 0);
    }
    if (!nwshow) { f_button(ID_WEB, 0, "None installed: get Chrome or Firefox in Software", 0, "Software"); return; }
    f_note("Web links open in it: from programs, the desktop's and Home's web pictures, and web pages (.html) unless Open files with says "
           "otherwise. For this account. If it is removed, links go to the next one.");
}
static void build(void)
{
    char s[24], c[16], e[16], v[48];
    build_web();
    f_head("Installed");
    for (int i = 0; i < npr; i++) {
        const struct ui_app_rec *a = rec_of(pr[i].id);
        if (!a) continue;
        size_text(pr[i].size, s, sizeof s);
        int icon = ui_app_icon_id(pr[i].id);
        if (icon <= 0) icon = UI_ICON_PROGRAM;
        f_item(ID_APP, i, icon, a->app.name, a->comment, pr[i].known ? s : scanned ? 0 : "...", pr[i].known && !pr[i].required ? "Remove" : 0, 0, 0);
        f_busy(removing == i);
    }
    f_button(ID_MORE, 0, "More programs", "Software has the catalog to add programs from.", "Software");
    f_head("Start by themselves");
    for (int i = 0; i < npr; i++) {
        const struct ui_app_rec *a = rec_of(pr[i].id);
        if (!a) continue;
        int on = conf(AUTO, pr[i].id, c, sizeof c) ? !strcmp(c, "on") : own_auto(pr[i].id);
        f_switch(ID_AUTO, i, a->app.name, 0, on);
    }
    f_note("A program that is switched on here opens when the desktop appears. A change counts from the next start.");
    f_head("Open files with");
    for (int k = 0; k < NKIND; k++) {
        int n = 0, sel = 0;
        first_ext(k, e, sizeof e);
        if (!conf(OPENW, e, v, sizeof v)) v[0] = 0;
        if (!strcmp(e, ".html")) { oid[k][n] = WEB_PICK; oname[k][n++] = "Default browser"; }    /* also when nothing is chosen (ui_app.c) */
        for (int i = 0; i < ui_app_count() && n < 14; i++) {
            const struct ui_app_rec *a = usable(i);
            if (!a || !a->app.exts) continue;
            char f[24];
            ksnprintf(f, sizeof f, "x%s", e);
            if (!ui_ext_is(f, a->app.exts)) continue;
            if (!strcmp(v, a->app.id)) sel = n;
            oid[k][n] = a->app.id;
            oname[k][n++] = a->app.name;
        }
        if (n) { f_choice(ID_OPEN, k, kind[k].name, kind[k].exts, oname[k], n, sel); f_off(n == 1); }
    }
}
static void removed(struct job *j)
{
    removing = -1;
    klog(KLOG_INFO, "settings: remove: %d", j->rc);
    if (j->rc) {
        char m[300], *l = j->out ? j->out : "";                  /* its last line says why */
        size_t n = strlen(l);
        while (n && l[n - 1] == '\n') l[--n] = 0;
        char *q = strrchr(l, '\n');
        ksnprintf(m, sizeof m, "It could not be removed.\n%s", q ? q + 1 : l);
        ui_message_box(set_win, "Programs", m, UI_ICON_ERROR, 0, 0, 0);
    }
    enter(1);
}
static void do_remove(int i)
{
    if (i < 0 || i >= npr || removing >= 0) return;
    klog(KLOG_INFO, "settings: remove %s", pr[i].pkg);
    int r = pr[i].alpine ? job_run(removed, i, "/usr/bin/apk", "del", pr[i].pkg, 0, 0) : job_run(removed, i, "/usr/bin/pkg", "remove", pr[i].pkg, 0, 0);
    if (r >= 0) removing = i;
}
static void event(int id, int arg, int v)
{
    char m[300], e[16];
    switch (id) {
    case ID_APP: {
        const struct ui_app_rec *a = arg < npr ? rec_of(pr[arg].id) : 0;
        if (!a) break;
        ksnprintf(m, sizeof m, "Remove %s from this computer? Files you made with it stay. Software can add it again.", a->app.name);
        ask("Remove a program", m, "Remove", do_remove, arg);
        break;
    }
    case ID_AUTO:
        ksnprintf(m, sizeof m, "autostart %s %s", pr[arg].id, v ? "on" : "off");
        cmd_say(m, conf_set(AUTO, pr[arg].id, v ? "on" : "off"));
        break;
    case ID_OPEN: {
        int r = 0;
        for (const char *s = kind[arg].exts; *s && !r; ) {
            size_t n = 0;
            while (s[n] && s[n] != ' ' && n < sizeof e - 1) { e[n] = s[n]; n++; }
            e[n] = 0;
            r = conf_set(OPENW, e, oid[arg][v]);
            s += n;
            while (*s == ' ') s++;
        }
        ksnprintf(m, sizeof m, "open %s with %s", kind[arg].name, oid[arg][v]);
        cmd_say(m, r);
        break;
    }
    case ID_MORE: ui_app_launch("update", "catalog"); break;
    case ID_WEB: {
        struct sd_conf c;
        char home[128], f[180];
        if (!nwshow) { ui_app_launch("update", "catalog"); break; }          /* none installed: Software */
        if (arg < 0 || arg >= nwshow) break;
        int r = sd_load_current(&c, home, sizeof home);
        ksnprintf(f, sizeof f, "%s/.config/devios/" SD_NAME, home);
        if (r && exists(f)) { cmd_say("default browser (desktop.conf unreadable)", -EIO); break; }    /* never written over */
        sd_browser_choose(&c, wshow[arg]);
        ksnprintf(m, sizeof m, "default browser %s", wshow[arg]);
        cmd_say(m, sd_save_home(home, &c));
        break;
    }
    }
}
const struct page pg_programs = { "programs", "Programs", G_PROGS, "programs apps applications install remove uninstall autostart startup start open with default file size browser web", build, event, enter };
