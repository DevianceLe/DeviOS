/* sw_pg_programs.c -- the Programs page of Software: what is installed, what there is to add, everything, and the
 * parts of DeviOS, in one list with a search field.  A row says what a program is, its version and its size, and has the one
 * button that makes sense; it opens to say where it comes from and what comes with it.
 *
 * Two kinds of things are in the list: DeviOS's own packages (pkg.c: `own`), which are updated with DeviOS, and the programs
 * of Alpine's catalog (apk.c), which the daemon's worker adds, removes and updates (sw_progs.c).  The catalog has 28,000
 * packages and its functions take a lock, so a thread makes the list (look()), one job after the other, and hands it over;
 * nothing here waits for it.  What a list holds is only what it shows.
 *
 * Markers: "software: programs list <filter> <n>", "software: catalog search <words> <n>", "software: programs sizes <n>",
 * "software: catalog add|update|remove|refresh <name>", "software: install|remove <package>"; with software.marks=1 also
 * "software: row <arg> <name>", the names behind the marks of sw_ui.c. */
#include "sw_page.h"
#include "sw_ui.h"
#include "sw_upd.h"
#include "sw_progs.h"
#include "sw.h"
#include "pkg.h"
#include "apk_fmt.h"
#include "ui_priv.h"
#include "input.h"
#include "task.h"
#include "vfs.h"
#include "update_progress.h"
#include "update_int.h"

enum { ID_CHIPS = 200, ID_ENT, ID_ALL, ID_MORE, ID_AUTO, ID_CAT, ID_LOOKALL, ID_DEL, C_SEARCH = 210 };
enum { F_HERE, F_ADD, F_ALL, F_PARTS, F_N };
static const char *const chip[F_N] = { "Installed", "To add", "Everything", "Parts of DeviOS" };
static const char *const chip_id[F_N] = { "installed", "available", "catalog", "parts" };

/* the groups of the list, each below a heading, in this order */
enum { G_MINE, G_OWN, G_KIND, G_WIN = G_KIND + SK_N, G_CMD, G_SYS, G_DRV, G_CMDS, G_DATA, G_USED,
       G_PROG, G_TERM, G_PART, G_LIB, G_N };                    /* the last four: what a search found */
static const char *const head[G_N] = {
    "Added by you", "From DeviOS", "Pictures and drawing", "Writing and office", "Internet and chat", "Music and films", "Games",
    "Learning and science", "Files and small tools", "For programmers", "For the Terminal", "More programs", "More for the Terminal",
    "The system", "Drivers", "Commands", "Data", "What your programs use", "Programs", "For the Terminal", "Parts of DeviOS",
    "Libraries, headers and documentation" };
static const int cap0[G_N] = { 200, 100, 60, 60, 60, 60, 60, 60, 60, 60, 80, 40, 40, 100, 100, 100, 100, 40, 40, 30, 20, 15 };
#define DAY 86400
#define SEARCH_H 36
#define TOP_H (14 + SEARCH_H + 6)

/* one row */
struct ent {
    uint32_t id;                                                /* its name as a number: what the form gives back */
    uint8_t own, grp, kind, win, x11, asked, req, twin, desk;   /* kind: SK_* or SK_N; win: opens a window; desk: Start has it */
    int key;                                                    /* its place in the group, then the alphabet */
    char name[64], human[64], line[120], desc[240], inst[40], ver[40], icon[64], other[64], cmd[32], app[48];   /* app: what the desktop starts */
    int pic;
    uint64_t size, disk;                                        /* to download with all it needs, 0: not known yet; on the disk */
    int act1, act2;                                             /* what its buttons do, as they are on the screen now */
};
enum { A_NONE, A_ADD, A_UPDATE, A_REMOVE, A_CANCEL, A_AGAIN, A_OPEN };
/* the catalog has the very same program as DeviOS: nothing to add there */
static int same_as_own(const struct ent *e) { return !e->own && !e->inst[0] && e->twin == APK_TWIN_HERE; }
struct view {
    struct ent **g[G_N];
    int n[G_N], all[G_N];                                       /* how many of a group are here, and how many there are */
    int have, total;                                            /* the catalog is here; its packages */
    int64_t when;
    uint32_t gen;
};
static struct form *f;
static ui_widget *q_w, *hint;
static struct view *cur;
static int filter = F_HERE, before = -1, on_show, more[G_N];    /* before: the filter that comes back after a search */
static char q[64], open_name[64], go_name[64], stop[64];
static int open_own;
static struct sw_prog_run runs[48], runs2[48];
static int nrun;
static struct sw_prog_new nw[64];
static int nnew, new_libs;
static uint64_t new_bytes, slow_ms, all_ms, stop_ms;
static uint32_t own_gen, cat_gen, first_row, after_open;         /* the first row on the screen, and the one after the open one */
static int was_open, want_view;
static int64_t cat_tried;                                       /* the catalog was asked for by this page then */
static char stay[16][64], own_last[48];                         /* what was added or removed just now stays in the list; the last part asked for */
static int nstay, own_last_op, marks_on = -1;
static struct { int run, op; char name[64], stage[96]; int permille, get; } own;     /* a part of DeviOS that comes or goes now */
/* the open row: what adding, updating or removing it would do */
static struct { char name[64]; int op, own, have, asked; uint32_t gen; struct apk_plan p; } plan;

static uint32_t id_of(const char *name, int is_own)
{
    uint32_t h = is_own ? 5381 : 2166136261u;
    for (; *name; name++) h = (h ^ (uint8_t)*name) * 16777619u;
    return (h & 0x3FFFFFFF) | 0x40000000;
}
static char lower(char c) { return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; }
static const struct sw_prog_run *run_of(const char *name)
{
    for (int i = 0; i < nrun; i++) if (runs[i].name[0] && !strcmp(runs[i].name, name)) return &runs[i];
    return 0;
}
static const struct sw_prog_run *run_cat(void) { for (int i = 0; i < nrun; i++) if (!runs[i].name[0]) return &runs[i]; return 0; }
static int works(const struct sw_prog_run *r) { return r && r->state >= SP_WAITS && r->state <= SP_PUTS; }
static const struct sw_prog_new *new_of(const char *name) { for (int i = 0; i < nnew; i++) if (!strcmp(nw[i].name, name)) return &nw[i]; return 0; }
static struct ent *ent_of(uint32_t id)
{
    for (int g = 0; cur && g < G_N; g++) for (int i = 0; i < cur->n[g]; i++) if (cur->g[g][i]->id == id) return cur->g[g][i];
    return 0;
}
static void number(int n, char *out, size_t cap)                /* "28,645" */
{
    if (n < 1000) ksnprintf(out, cap, "%d", n);
    else ksnprintf(out, cap, "%d,%03d", n / 1000, n % 1000);
}
static void short_ver(const char *v, char *out, size_t cap)     /* "3.2.4-r2" as people read it */
{
    const char *r = strrchr(v, '-');
    strlcpy(out, v, cap);
    if (r && r[1] == 'r' && r[2] >= '0' && r[2] <= '9' && (size_t)(r - v) < cap) out[r - v] = 0;
}

/* ================================================================ the thread: which rows there are */
struct query {
    int filter, more[G_N], nstay, npk;
    char q[64], stay[16][64];
    struct pkg_info *pk;
};
struct words { char t[64]; const char *w[6]; int n; };
struct ctx { const struct query *q; struct view *v; struct words w; };

static void words_of(struct words *w, const char *s)
{
    size_t k = 0;
    w->n = 0;
    for (; *s && k + 2 < sizeof w->t; ) {
        while (*s == ' ') s++;
        if (!*s || w->n == 6) break;
        w->w[w->n++] = w->t + k;
        while (*s && *s != ' ' && k + 2 < sizeof w->t) w->t[k++] = lower(*s++);
        w->t[k++] = 0;
    }
    w->t[k] = 0;
}
/* a word in a text: 2 at the start of one of its words, 1 inside one, 0 not */
static int in(const char *s, const char *w)
{
    int best = 0;
    for (const char *p = s; *p; p++) {
        if (lower(*p) != w[0]) continue;
        size_t i = 1;
        while (w[i] && lower(p[i]) == w[i]) i++;
        if (w[i]) continue;
        if (p == s || !(k_isalnum((uint8_t)p[-1]) || (p[-1] & 0x80))) return 2;
        best = 1;
    }
    return best;
}
static int begins(const char *s, const char *w) { size_t i = 0; while (w[i] && lower(s[i]) == w[i]) i++; return !w[i]; }
/* how well it fits what was typed: 0 is its name, more is less, -1 not at all */
static int score(const struct words *w, const char *q, const char *human, const char *name, const char *line, const char *desc)
{
    int worst = 2;
    if (!strcasecmp(human, q) || !strcasecmp(name, q)) return 0;
    if (w->n == 1 && (begins(human, w->w[0]) || begins(name, w->w[0]))) return 1;
    for (int i = 0; i < w->n; i++) {
        const char *x = w->w[i];
        int a = in(human, x), b = a == 2 ? 2 : in(name, x), s;
        if (b > a) a = b;
        if (!a) { b = in(line, x); if (b < 2) { int c = in(desc, x); if (c > b) b = c; } }
        if (a == 2) s = 2;
        else if (!a && b == 2) s = 4;
        else if (!x[0] || !x[1] || !x[2]) return -1;            /* two letters are inside everything */
        else if (a) s = 3;
        else if (b) s = 5;
        else return -1;
        if (s > worst) worst = s;
    }
    return worst;
}

/* a place in group g for something with this key, or 0: the group is full of better ones */
static int before_it(int key, const char *human, const char *name, const struct ent *e)
{
    int c;
    if (key != e->key) return key < e->key;
    c = strcasecmp(human, e->human);
    return c ? c < 0 : strcmp(name, e->name) < 0;
}
static struct ent *place_in(struct ctx *c, int g, int key, const char *human, const char *name)
{
    struct view *v = c->v;
    int cap = cap0[g], lo = 0, hi = v->n[g];
    for (int i = 0; i < c->q->more[g] && cap < 2000; i++) cap *= 4;
    v->all[g]++;
    if (!v->g[g] && !(v->g[g] = kmalloc((size_t)cap * sizeof(struct ent *)))) return 0;
    while (lo < hi) { int m = (lo + hi) / 2; if (before_it(key, human, name, v->g[g][m])) hi = m; else lo = m + 1; }
    if (lo == cap) return 0;
    struct ent *e;
    if (v->n[g] == cap) e = v->g[g][--v->n[g]];                 /* the last one makes room */
    else if (!(e = kmalloc(sizeof *e))) return 0;
    memmove(&v->g[g][lo + 1], &v->g[g][lo], (size_t)(v->n[g] - lo) * sizeof(struct ent *));
    v->g[g][lo] = e;
    v->n[g]++;
    memset(e, 0, sizeof *e);
    e->grp = (uint8_t)g;
    e->key = key;
    e->kind = SK_N;
    strlcpy(e->human, human, sizeof e->human);
    strlcpy(e->name, name, sizeof e->name);
    return e;
}
static void sentence(char *d, size_t cap, const char *s)        /* its first letter large, no full stop */
{
    strlcpy(d, s, cap);
    size_t l = strlen(d);
    while (l && (d[l - 1] == ' ' || d[l - 1] == '.')) d[--l] = 0;
    sw_cap(d);
}

/* ---- DeviOS's own packages */
static int has_stay(const struct query *q, const char *name) { for (int i = 0; i < q->nstay; i++) if (!strcmp(q->stay[i], name)) return 1; return 0; }
static void own_ver(const char *summary, char *out, size_t cap)     /* "(Mozilla Firefox 161.0.1, from Alpine)": 161.0.1 */
{
    const char *p = strchr(summary, '(');
    out[0] = 0;
    for (; p && *p; p++) {
        if (p[0] < '0' || p[0] > '9' || p[-1] != ' ') continue;
        size_t l = 0, dots = 0;
        while ((p[l] >= '0' && p[l] <= '9') || p[l] == '.') dots += p[l++] == '.';
        if (dots && l < cap) { memcpy(out, p, l); out[l] = 0; return; }
        p += l;
        if (!*p) return;
    }
}
static void look_own(struct ctx *c, const struct pkg_info *x)
{
    const struct query *q = c->q;
    char human[64], line[240];
    int app = !strcmp(x->kind, "app"), g, key = 0, keep = has_stay(q, x->name);
    sw_human(x->summary, x->name, human, sizeof human);
    sw_cap(human);
    sentence(line, sizeof line, sw_human_rest(x->summary));
    if (q->filter == F_HERE && !x->installed && !keep) return;
    if (q->filter == F_ADD && x->installed && !keep) return;
    if (q->filter == F_PARTS ? app : !app && !q->q[0]) return;
    if (q->q[0]) {
        int s = score(&c->w, q->q, human, x->name, line, x->app_id);
        const char *t;                                          /* also by its name in the catalog: "openjdk21-jre" */
        for (int i = 0; s < 0 && (t = apk_twin_name(x->name, i)); i++) s = score(&c->w, q->q, human, t, line, x->app_id);
        if (s < 0) return;
        g = app ? G_PROG : G_PART;
        key = s * 2;
    } else g = app ? G_OWN : !strcmp(x->section, "Drivers") ? G_DRV : !strcmp(x->section, "Commands") ? G_CMDS : !strcmp(x->section, "Data") ? G_DATA : G_SYS;
    struct ent *e = place_in(c, g, key, human, x->name);
    if (!e) return;
    e->own = 1;
    e->id = id_of(x->name, 1);
    e->win = (uint8_t)app;
    e->desk = (uint8_t)app;
    e->req = x->required != 0;
    e->asked = x->installed != 0;
    if (app && x->installed) strlcpy(e->app, x->app_id, sizeof e->app);
    e->size = x->installed ? 0 : x->need_xfer;
    e->disk = x->installed ? x->bytes : x->need_bytes;
    e->twin = (uint8_t)(x->nneed > 200 ? 200 : x->nneed);       /* of a part of DeviOS: how many parts come */
    strlcpy(e->desc, line, sizeof e->desc);
    strlcpy(e->line, line, sizeof e->line);
    char *p = strrchr(e->line, '(');
    if (p && p > e->line + 1 && (!strchr(p, ')') || e->line[strlen(e->line) - 1] == ')')) p[-1] = 0;     /* the version is at the right */
    if ((p = strrchr(e->desc, '(')) && p > e->desc + 1 && !strchr(p, ')')) p[-1] = 0;
    if (!strcmp(e->line, human) || !strncmp(e->line, human, strlen(human))) e->line[0] = 0;     /* its name says it all */
    own_ver(x->summary, e->ver, sizeof e->ver);
    int b = x->installed ? x->inst_number : x->number;
    if (!e->ver[0] && b > 0) ksnprintf(e->ver, sizeof e->ver, "Build %d", b);
    if (x->installed) strlcpy(e->inst, e->ver[0] ? e->ver : "1", sizeof e->inst);
}

/* ---- a package of the catalog: a program with a window, one for the Terminal, or something that supports them */
enum { W_PART, W_WIN, W_CMD, W_X11 };
static int ends(const char *s, size_t l, const char *e) { size_t k = strlen(e); return l > k && !strcmp(s + l - k, e); }
static int class_of(const struct apk_pkg *p)
{
    static const char *const tail[] = { "-doc", "-dev", "-dbg", "-lang", "-static", "-openrc", "-libs", "-completion", "-pyc", "-systemd", "-udev", "-data",
        "-common", "-tests", "-test", "-examples", "-demo", "-plugins", "-plugin", "-l10n", "-server", "-daemon", "-theme", "-themes", "-fonts", "-extra", "-tools" };
    static const char *const front[] = { "font-", "ttf-", "py3-", "perl-", "lua-", "lua5", "ruby-", "php8", "linux-", "gst-", "gstreamer", "qt5-", "qt6-",
        "texlive-", "hunspell-", "aspell-", "postgresql", "xf86-", "xorg", "xwayland", "cross-", "gcc-", "binutils", "musl", "busybox", "alpine-", "rust-", "ghc-",
        "ocaml-", "nginx-", "apache2-", "u-boot", "vim-", "gnome-shell", "gnome-session", "gnome-settings", "gnome-control", "gnome-panel", "gnome-flashback",
        "plasma-", "kwin", "mutter", "muffin", "metacity", "marco", "xfce4-", "xfdesktop", "xfwm4", "mate-", "lxqt-", "lxde", "lxpanel", "sway", "hypr", "weston",
        "labwc", "river", "wayfire", "niri", "cage", "gamescope", "phosh", "phoc", "openbox", "fluxbox", "icewm", "awesome", "i3", "bspwm", "herbstluftwm", "dwm", "jwm",
        "fvwm", "twm", "spectrwm", "qtile", "xmonad", "sddm", "lightdm", "gdm", "greetd", "xdg-desktop-portal", "kde-", "kf6-", "kservice", "kconfig", "kio", "kded",
        "waybar", "wlroots", "gtk", "sxmo", "maliit", "ibus", "fcitx", "uim", "dbus", "elogind", "polkit", "systemd", "eudev", "udev", "mesa", "nvidia", "wine-", "kodi-" };
    static const char *const way[] = { "so:libgtk-3.", "so:libgtk-4.", "so:libadwaita-1", "so:libQt5Widgets", "so:libQt6Widgets", "so:libQt5Quick.", "so:libQt6Quick.",
        "so:libSDL2-", "so:libSDL2.", "so:libSDL3.", "so:libSDL-1.2", "so:libwayland-client", "so:libwebkit", "so:libglfw", "so:libwx_gtk3", "gtk+3.0", "gtk4.0", "libadwaita",
        "py3-qt5", "py3-qt6", "py3-pyside6", "sdl2", "sdl3" };
    const char *n = p->name, *d = p->deps, *end = d + strlen(d);
    size_t l = strlen(n);
    struct apk_dep x;
    int x11 = 0;
    if (!strstr(p->prov, "cmd:")) return W_PART;
    if (!strncmp(n, "lib", 3) && strncmp(n, "libre", 5)) return W_PART;
    for (size_t i = 0; i < KARRAY_SIZE(front); i++) if (!strncmp(n, front[i], strlen(front[i]))) return W_PART;
    for (size_t i = 0; i < KARRAY_SIZE(tail); i++) if (ends(n, l, tail[i])) return W_PART;
    while (apk_dep_next(&d, end, &x) == 1) {
        if (x.conflict) continue;
        for (size_t i = 0; i < KARRAY_SIZE(way); i++) {
            size_t k = strlen(way[i]);
            if (x.nlen >= k && !memcmp(x.name, way[i], k) && (way[i][k - 1] == '.' || way[i][2] == ':' || x.nlen == k)) return W_WIN;
        }
        if (x.nlen == 14 && !memcmp(x.name, "so:libX11.so.6", 14)) x11 = 1;
    }
    return x11 ? W_X11 : W_CMD;
}
static void cmd_of(const struct apk_pkg *p, char *out, size_t cap)      /* what is typed to start it: its only command, or the one with its name */
{
    const char *s = p->prov, *end = s + strlen(s);
    struct apk_dep d;
    size_t nl = strlen(p->name);
    int n = 0, same = 0;
    out[0] = 0;
    while (!same && apk_dep_next(&s, end, &d) == 1) {
        if (d.nlen < 5 || memcmp(d.name, "cmd:", 4) || d.nlen - 4 >= cap) continue;
        same = d.nlen - 4 == nl && !memcmp(d.name + 4, p->name, nl);
        if (n++ && !same) continue;
        memcpy(out, d.name + 4, d.nlen - 4);
        out[d.nlen - 4] = 0;
    }
    if (n > 1 && !same) out[0] = 0;
}
static int own_in(const struct ctx *c, const char *part)        /* DeviOS's own part is in this list */
{
    for (int g = 0; g < G_N; g++) for (int i = 0; i < c->v->n[g]; i++) if (c->v->g[g][i]->own && !strcmp(c->v->g[g][i]->name, part)) return 1;
    return 0;
}
static int look_one(void *arg, const struct apk_pkg *p, const char *inst, int asked)
{
    struct ctx *c = arg;
    const struct query *q = c->q;
    const char *human = p->name, *line = p->desc;
    int kind = SK_N, at = sw_name_known(p->name, &human, &line, &kind), g, key = 0, cls = -1;
    c->v->total++;
    if (q->filter == F_PARTS && !q->q[0]) {
        if (!inst[0] || asked) return 0;
        g = G_USED;
    } else {
        int here = inst[0] != 0, keep = has_stay(q, p->name);
        if (q->filter == F_HERE && (!here || (!asked && !q->q[0])) && !keep) return 0;
        if (q->q[0]) {
            int s = score(&c->w, q->q, human, p->name, line, at ? p->desc : "");
            if (s < 0) return 0;
            cls = at ? (kind == SK_TERM ? W_CMD : W_WIN) : class_of(p);
            if (q->filter == F_PARTS && cls != W_PART) return 0;
            if (q->filter == F_ADD && here && !keep) return 0;
            g = cls == W_PART ? G_LIB : cls == W_WIN ? G_PROG : G_TERM;
            key = s * 2 + 1 - (at != 0);
        } else if (q->filter == F_HERE) g = G_MINE;
        else {
            if (q->filter == F_ADD && here && !keep) return 0;
            if (!at && (cls = class_of(p)) == W_PART) return 0;
            g = at ? G_KIND + kind : cls == W_WIN ? G_WIN : G_CMD;
            if (!at && q->filter == F_ADD) { c->v->all[g]++; return 0; }      /* only counted */
            key = at ? at : here ? 0 : 1;
        }
    }
    char other[64] = "";
    const char *part = inst[0] ? 0 : apk_twin_part(p->name);    /* DeviOS brings it itself: that one stands in the list */
    int tw = part ? apk_twin(p, other, sizeof other) : 0;
    if (tw && (!q->q[0] && tw != APK_TWIN_OFFER ? 1 : tw != APK_TWIN_COPY && own_in(c, part))) return 0;
    struct ent *e = place_in(c, g, key, human, p->name);
    if (!e) return 0;
    if (cls < 0) cls = at ? (kind == SK_TERM ? W_CMD : W_WIN) : class_of(p);
    e->id = id_of(p->name, 0);
    e->kind = (uint8_t)kind;
    e->win = cls == W_WIN;
    e->x11 = cls == W_X11;
    e->asked = (uint8_t)asked;
    e->twin = (uint8_t)(part ? tw : apk_twin(p, other, sizeof other));
    strlcpy(e->other, other, sizeof e->other);
    if (cls == W_CMD || cls == W_X11) cmd_of(p, e->cmd, sizeof e->cmd);
    e->disk = p->isize;
    sentence(e->line, sizeof e->line, line);
    sentence(e->desc, sizeof e->desc, p->desc);
    if (!strcasecmp(e->line, e->desc)) e->desc[0] = 0;
    short_ver(inst, e->inst, sizeof e->inst);
    short_ver(p->ver, e->ver, sizeof e->ver);
    if (!at && cls == W_WIN) sw_cap(e->human);                  /* a command's name is what is typed: it stays as it is */
    return 0;
}
static int line_of(const char *t, const char *key, char *out, size_t cap)      /* "Icon=" of a .desktop file */
{
    const char *s = strstr(t, key);
    size_t l = 0;
    if (!s) return 0;
    for (s += strlen(key); s[l] && s[l] != '\n' && s[l] != '\r'; l++) ;
    if (!l || l >= cap) return 0;
    memcpy(out, s, l);
    out[l] = 0;
    return 1;
}
/* what an installed program says of itself: its name, its picture; that it is in Start */
static void look_desktop(struct ent *e)
{
    char p[300];
    void *d = 0;
    size_t n = 0;
    if (!apk_file_of(e->name, "/usr/share/applications/", ".desktop", p, sizeof p) || vfs_read_all(p, &d, &n, 256 * 1024)) { kmfree(d); return; }
    e->desk = !strstr(d, "\nNoDisplay=true") && !strstr(d, "\nTerminal=true");      /* Start can't open those (apk_put.c mends them) */
    e->win = !strstr(d, "\nTerminal=true") && !strstr(d, "\nExec=/usr/bin/dv-term ");
    line_of(d, "\nIcon=", e->icon, sizeof e->icon);
    if (!sw_name_known(e->name, 0, 0, 0)) line_of(d, "\nName=", e->human, sizeof e->human);
    const char *b = strrchr(p, '/');
    size_t l = b ? strlen(++b) : 0;
    if (e->desk && l > 8 && l - 8 < sizeof e->app) { memcpy(e->app, b, l - 8); e->app[l - 8] = 0; }
    kmfree(d);
}
static void view_free(struct view *v)
{
    for (int g = 0; v && g < G_N; g++) { for (int i = 0; i < v->n[g]; i++) kmfree(v->g[g][i]); kmfree(v->g[g]); }
    kmfree(v);
}
static struct view *look(const struct query *q)
{
    struct view *v = kzalloc(sizeof *v);
    struct ctx c = { q, v, { { 0 }, { 0 }, 0 } };
    if (!v) return 0;
    words_of(&c.w, q->q);
    v->gen = apk_cat_gen();                                     /* first: what changes meanwhile is seen the next time */
    v->when = apk_cat_when();
    v->have = v->when != 0;
    for (int i = 0; i < q->npk; i++) look_own(&c, &q->pk[i]);
    apk_each(look_one, &c);
    for (int g = 0; g < G_N; g++) for (int i = 0; i < v->n[g]; i++) if (!v->g[g][i]->own && v->g[g][i]->inst[0]) look_desktop(v->g[g][i]);
    for (int i = 0; i < v->n[G_TERM]; i++) {                    /* it has a window after all: it says so itself */
        struct ent *e = v->g[G_TERM][i], *t;
        if (!e->desk || !e->win || !(t = place_in(&c, G_PROG, e->key, e->human, e->name))) continue;
        *t = *e;
        t->grp = G_PROG;
        kmfree(e);
        memmove(&v->g[G_TERM][i], &v->g[G_TERM][i + 1], (size_t)(--v->n[G_TERM] - i) * sizeof(struct ent *));
        v->all[G_TERM]--;
        i--;
    }
    for (int i = 1; i < v->n[G_MINE]; i++)                      /* some have another name now */
        for (int k = i; k > 0 && strcasecmp(v->g[G_MINE][k]->human, v->g[G_MINE][k - 1]->human) < 0; k--) {
            struct ent *t = v->g[G_MINE][k]; v->g[G_MINE][k] = v->g[G_MINE][k - 1]; v->g[G_MINE][k - 1] = t;
        }
    return v;
}

/* ---- one job after the other: a question of the owner, the list, the open row, the sizes */
enum { J_LOOK = 1, J_PLAN, J_SIZES, J_ASK };
#define BATCH 40
struct job {
    uint64_t ms;
    int what, op, own, rc, open;
    struct query q;
    struct view *v;
    char name[64], who[200];
    int nwho, nown;                                             /* nown: who has names for people already */
    struct apk_plan p;
    int n;
    char names[BATCH][64];
    uint64_t size[BATCH], disk[BATCH];
    uint32_t gen;
};
static int working, want_look, want_top, want_sizes;
static struct { char name[64]; int own; } want_ask;
static struct { uint32_t id; uint64_t size, disk; } known[1024];     /* the sizes that were worked out, for this catalog */
static uint32_t known_gen;
static void kick(void);
static void done(void *arg);
static void view_open(void);

static void work(void *arg)
{
    struct job *j = arg;
    switch (j->what) {
    case J_LOOK: j->v = look(&j->q); break;
    case J_PLAN: apk_plan(j->op, j->name, &j->p); break;
    case J_ASK:
        if (j->own) {
            j->nwho = apk_needs_part(j->name, j->who, sizeof j->who);
            if (j->nwho <= 0) j->nown = pkg_needed_by(j->name, j->who, sizeof j->who);      /* DeviOS's own programs: Firefox needs Alpine's libraries */
        }
        else { apk_plan(APK_DEL, j->name, &j->p); j->open = apk_runs(j->name); }
        break;
    case J_SIZES: {
        const char *nm[BATCH];
        for (int i = 0; i < j->n; i++) nm[i] = j->names[i];
        j->rc = apk_sizes(nm, j->n, j->size, j->disk);
        break;
    }
    }
    ui_post(done, j);
}
static int size_known(uint32_t id, struct ent *e)
{
    for (uint32_t h = id % 1024, k = 0; k < 1024 && known[h].id; h = (h + 1) % 1024, k++)
        if (known[h].id == id) { if (e) { e->size = known[h].size; e->disk = known[h].disk; } return 1; }
    return 0;
}
static void size_keep(uint32_t id, uint64_t size, uint64_t disk)
{
    static int n;
    if (n > 800) { memset(known, 0, sizeof known); n = 0; }
    uint32_t h = id % 1024;
    while (known[h].id && known[h].id != id) h = (h + 1) % 1024;
    n += !known[h].id;
    known[h].id = id; known[h].size = size; known[h].disk = disk;
}
static int picture_of(struct ent *e)                            /* its own, else one for its kind */
{
    static const int kind[SK_N] = { UI_ICON_IMAGE, UI_ICON_TEXT, UI_ICON_BROWSER, UI_ICON_AUDIO, UI_ICON_PROGRAM, UI_ICON_PROGRAM, UI_ICON_SETTINGS, UI_ICON_EDITOR, UI_ICON_TERMINAL };
    int ic = e->own ? sw_pkg_icon(e->name) : e->icon[0] ? ui_app_theme_icon(e->icon) : 0;
    if (ic > 0) return ic;
    if (e->grp == G_LIB || e->grp == G_USED) return ends(e->name, strlen(e->name), "-doc") ? UI_ICON_TEXT : UI_ICON_FILE;
    return e->kind < SK_N ? kind[e->kind] : e->win ? UI_ICON_PROGRAM : UI_ICON_TERMINAL;
}
static void ask_remove(const struct job *j);
static void set_open(const struct ent *e) { strlcpy(open_name, e ? e->name : "", sizeof open_name); open_own = e && e->own; plan.have = plan.asked = 0; }
static void done(void *arg)
{
    struct job *j = arg;
    struct ent *e;
    working = 0;
    switch (j->what) {
    case J_LOOK: {
        int n = 0;
        kmfree(j->q.pk);
        if (!j->v) break;
        view_free(cur);
        cur = j->v;
        if (known_gen != cur->gen) { memset(known, 0, sizeof known); known_gen = cur->gen; }
        for (int g = 0; g < G_N; g++)
            for (int i = 0; i < cur->n[g]; i++, n++) {
                e = cur->g[g][i];
                e->pic = picture_of(e);
                if (!e->own && !e->inst[0]) size_known(e->id, e);
                if (marks_on > 0) klog(KLOG_INFO, "software: row %u %s", e->id, e->name);
            }
        cat_gen = cur->gen;
        want_sizes = 1;
        if (j->q.q[0]) klog(KLOG_INFO, "software: catalog search %s %d", j->q.q, n);
        else klog(KLOG_INFO, "software: programs list %s %d", chip_id[j->q.filter], n);
        klog(KLOG_DEBUG, "software: programs looked for %d ms", (int)(clock_ms() - j->ms));
        if (go_name[0] && !strcmp(j->q.q, q)) {                 /* opened with a program's name: the package's, or as people know it */
            struct ent *best = 0;
            const char *part = apk_twin_part(go_name);
            int at = 0;
            for (int g = 0; g < G_N; g++)
                for (int i = 0; i < cur->n[g]; i++) {
                    e = cur->g[g][i];
                    int k = !strcmp(e->name, go_name) ? 4 : part && e->own && !strcmp(e->name, part) ? 3 : !strcasecmp(e->human, go_name) ? 2 : 0;
                    if (k > at) { at = k; best = e; }
                }
            if (best) { set_open(best); want_view = 1; }
            go_name[0] = 0;
        }
        if (want_top) { form_top(f); want_top = 0; }
        break;
    }
    case J_PLAN:
        if (strcmp(j->name, plan.name) || j->op != plan.op) break;
        plan.p = j->p;
        plan.have = 1;
        plan.gen = j->gen;
        if (j->op == APK_ADD && !j->p.rc) { size_keep(id_of(j->name, 0), j->p.fetch, j->p.disk); if ((e = ent_of(id_of(j->name, 0)))) { e->size = j->p.fetch; e->disk = j->p.disk; } }
        break;
    case J_SIZES:
        for (int i = 0; i < j->n; i++) {
            uint32_t id = id_of(j->names[i], 0);
            if (size_known(id, 0)) continue;
            size_keep(id, j->size[i], j->disk[i]);
            if ((e = ent_of(id))) { e->size = j->size[i]; e->disk = j->disk[i]; }
        }
        want_sizes = 1;
        break;
    case J_ASK: ask_remove(j); break;
    }
    kmfree(j);
    if (want_view && (plan.have || open_own)) { want_view = 0; view_open(); }
    else form_refresh(f);
    kick();
}
static void kick(void)
{
    struct job *j;
    if (working || !on_show || !(j = kzalloc(sizeof *j))) return;
    if (want_ask.name[0]) {
        j->what = J_ASK;
        strlcpy(j->name, want_ask.name, sizeof j->name);
        j->own = want_ask.own;
        want_ask.name[0] = 0;
    } else if (want_look) {
        want_look = 0;
        j->what = J_LOOK;
        j->q.filter = filter;
        memcpy(j->q.more, more, sizeof more);
        memcpy(j->q.stay, stay, sizeof stay);
        j->q.nstay = nstay;
        strlcpy(j->q.q, q, sizeof j->q.q);
        own_gen = pkg_gen();
        j->q.npk = pkg_list_snapshot(&j->q.pk);
        if (j->q.npk < 0) j->q.npk = 0;
    } else if (open_name[0] && !open_own && !plan.asked) {
        struct ent *e = ent_of(id_of(open_name, 0));
        plan.asked = 1;
        if (!e || same_as_own(e)) { kmfree(j); return; }
        j->what = J_PLAN;
        j->op = plan.op = !e->inst[0] ? APK_ADD : new_of(e->name) ? APK_UP : APK_DEL;
        j->gen = cat_gen;
        strlcpy(j->name, e->name, sizeof j->name);
        strlcpy(plan.name, e->name, sizeof plan.name);
    } else if (want_sizes && cur && cur->have) {
        j->what = J_SIZES;
        for (int g = 0; g < G_N; g++)
            for (int i = 0; i < cur->n[g] && j->n < BATCH; i++) {
                struct ent *e = cur->g[g][i];
                if (!e->own && !e->inst[0] && !e->size && !same_as_own(e) && !size_known(e->id, 0)) strlcpy(j->names[j->n++], e->name, 64);
            }
        if (!j->n) { want_sizes = 0; kmfree(j); return; }
        if (j->n < BATCH) klog(KLOG_DEBUG, "software: programs sizes %d", j->n);
    } else { kmfree(j); return; }
    working = 1;
    j->ms = clock_ms();
    if (task_spawn("programs-page", work, j, 512 * 1024) < 0) { working = 0; kmfree(j->q.pk); kmfree(j); }
}
/* all that the open row says is on the screen: the row after it first, then the row itself */
static void view_open(void)
{
    form_refresh(f);
    if (!open_name[0]) return;
    if (after_open) form_find(f, ID_ENT, (int)after_open);
    form_find(f, ID_ENT, (int)id_of(open_name, open_own));
}
static void again(int top) { want_look = 1; want_top |= top; plan.asked = 0; kick(); }

/* ================================================================ what runs */
static void news_load(void)
{
    nnew = sw_progs_new(nw, 64, &new_bytes, &new_libs);
    if (nnew < 0) nnew = 0;
    if (nnew > 64) nnew = 64;
}
static void own_load(void)                                      /* a part of DeviOS that is installed or removed now */
{
    char what[160], parts[700];
    struct upr_view pv;
    int s = sw_st.state;
    memset(&own, 0, sizeof own);
    if ((s != UPD_FETCHING && s != UPD_APPLYING) || !sw_now_load(what, sizeof what, parts, sizeof parts)) return;
    own.run = 1;
    own.op = what[0] == '-' ? PKG_OP_REMOVE : PKG_OP_INSTALL;
    own.get = s == UPD_FETCHING;
    strlcpy(own.name, what[0] == '+' || what[0] == '-' || what[0] == '~' ? what + 1 : what, sizeof own.name);
    strlcpy(own.stage, sw_st.stage, sizeof own.stage);
    update_progress_view(&pv);
    own.permille = pv.stage >= UPR_BEGIN && pv.stage <= UPR_CORE ? pv.permille : sw_st.pct * 10;
}
/* "Firefox and what it needs" begins with its name */
static int own_runs(const struct ent *e)
{
    size_t l = strlen(e->human);
    return own.run && !strncasecmp(own.name, e->human, l) && (!own.name[l] || own.name[l] == ' ' || own.name[l] == ',');
}
static int runs_load(void)                                      /* 1: something is different now */
{
    int n = sw_progs_runs(runs2, 48), d = n != nrun || memcmp(runs, runs2, (size_t)n * sizeof runs[0]);
    if (!d) return 0;
    memcpy(runs, runs2, sizeof runs);
    nrun = n;
    for (int i = 0; i < nrun; i++) {                            /* what ended stays where it is in the list */
        const struct sw_prog_run *r = &runs[i];
        int have = 0;
        if (r->state != SP_DONE || !r->op || r->op == APK_UP) continue;
        for (int k = 0; k < nstay; k++) have |= !strcmp(stay[k], r->name);
        if (!have && nstay < 16) strlcpy(stay[nstay++], r->name, sizeof stay[0]);
    }
    return 1;
}
static void forget(void)                                        /* how things ended was on the screen: another list begins */
{
    for (int i = 0; i < nrun; i++)
        if (runs[i].state == SP_DONE || (runs[i].state == SP_FAILED && runs[i].op && clock_time() - runs[i].when > 20)) sw_progs_seen(runs[i].name);
    nstay = 0;
    runs_load();
}

/* ================================================================ the page */
static void size_words(char *out, size_t cap, const char *ver, uint64_t bytes)
{
    char s[24];
    sw_size(bytes, s, sizeof s);
    ksnprintf(out, cap, "%s%s%s", ver, ver[0] && bytes ? " \xC2\xB7 " : "", bytes ? s : "");
}
static void quiet_line(void)
{
    const struct sw_prog_run *r = run_cat();
    char t[300], w[64];
    int have = cur && cur->have;
    if (works(r) && have) { f_note("Fetching the newest catalog of programs. The one from before can be used meanwhile."); return; }
    if (r && r->state == SP_FAILED && have && filter != F_PARTS) {
        sw_when_in(cur->when, w, sizeof w);
        ksnprintf(t, sizeof t, "The server does not answer right now, so this is the catalog from %s.", !strncmp(w, "on ", 3) ? w + 3 : w);
        f_note(t);
    }
}
/* a catalog that is not here yet */
static int no_catalog(void)
{
    const struct sw_prog_run *r = run_cat();
    char t[80] = "", a[24], b[24];
    if (!cur || cur->have || filter == F_PARTS) return 0;
    if (works(r)) {
        if (r->total) { sw_size(r->done, a, sizeof a); sw_size(r->total, b, sizeof b); ksnprintf(t, sizeof t, "%s of %s", a, b); }
        f_head("More programs");
        f_progress("Fetching the catalog of programs", t, r->total ? (int)(r->done * 1000 / r->total) : -1, "Thousands of programs made for Linux, signed by Alpine Linux. It is kept here and looked at once a day.");
    } else {
        f_head("More programs");
        f_button(ID_CAT, 0, "The catalog of programs is not here yet", r && r->state == SP_FAILED && r->text[0] ? r->text : "Thousands of programs made for Linux, signed by Alpine Linux.", "Fetch it");
    }
    return 1;
}
static void with_words(char *out, size_t cap, const struct apk_plan *p, int most)      /* "gegl, babl and 54 more" */
{
    const char *s = p->with;
    size_t k = 0;
    int i = 0;
    out[0] = 0;
    while (*s && i < most && k + 80 < cap) {
        const char *e = strstr(s, ", ");
        size_t l = e ? (size_t)(e - s) : strlen(s);
        int last = i + 1 == p->nwith;
        ksnprintf(out + k, cap - k, "%s%.*s", !i ? "" : last ? " and " : ", ", (int)l, s);
        k = strlen(out);
        s = e ? e + 2 : "";
        i++;
    }
    if (i < p->nwith) ksnprintf(out + k, cap - k, " and %d more", p->nwith - i);
}
static void inside(struct ent *e)                               /* the open row */
{
    char t[700], a[24], b[24], w[400];
    const struct apk_plan *p = &plan.p;
    if (e->own) {
        if (e->desc[0] && strcmp(e->desc, e->line)) f_text(e->desc);
        f_text(e->req ? "It is a part of DeviOS that everything else needs, so it can't be removed. It is updated with DeviOS." : "It comes from DeviOS and is updated with it.");
        if (!e->inst[0]) {
            sw_size(e->size, a, sizeof a);
            sw_size(e->disk, b, sizeof b);
            if (e->twin > 1) ksnprintf(t, sizeof t, "%d more part%s of DeviOS that it needs come%s with it. %s to download in all, %s on the disk.", e->twin - 1, e->twin == 2 ? "" : "s", e->twin == 2 ? "s" : "", a, b);
            else ksnprintf(t, sizeof t, "%s to download, %s on the disk. Nothing else has to come with it.", a, b);
            f_text(t);
        }
        return;
    }
    if (e->desc[0]) f_text(e->desc);
    if (same_as_own(e)) {
        ksnprintf(t, sizeof t, "DeviOS brings %s itself and keeps it up to date. The one in the catalog has the very same files, so there is nothing to add.", e->other);
        f_text(t);
        return;
    }
    if (e->twin == APK_TWIN_COPY) {
        ksnprintf(t, sizeof t, "DeviOS brings %s itself and keeps it up to date. This is a second copy, which only this page updates.", e->other);
        f_text(t);
        f_tone(TONE_WARN);
    }
    if (e->inst[0] && !e->asked) f_text("It came along because one of your programs needs it, and it goes when none of them does any more.");
    else f_text(!e->inst[0] ? "It comes from Alpine Linux's catalog and is signed there. DeviOS checks that before it installs anything." :
                sw_progs_auto() ? "You added it from Alpine Linux's catalog. Newer versions are installed by themselves." : "You added it from Alpine Linux's catalog. Software tells you when there is a newer version.");
    if (e->inst[0] && e->asked && !e->win && !e->x11 && e->cmd[0]) {
        ksnprintf(t, sizeof t, e->desk ? "You find it in Start, or type %s in the Terminal." : "Type %s in the Terminal to start it.", e->cmd);
        f_text(t);
    }
    if (e->x11) { f_text("If it opens a window, it does so through X11. DeviOS does not have that, so only its commands work."); f_tone(TONE_WARN); }
    if (e->twin == APK_TWIN_CMD) { ksnprintf(t, sizeof t, "DeviOS has a command %s of its own and keeps it.", e->other); f_text(t); }
    if (!plan.have || strcmp(plan.name, e->name)) { f_text("Looking up what comes with it."); f_tone(TONE_DIM); return; }
    if (p->rc) { f_text(p->why); f_tone(TONE_WARN); return; }
    sw_size(p->fetch, a, sizeof a);
    if (plan.op == APK_DEL) {
        if (!e->asked) return;
        if (p->stays[0]) { sw_progs_human(p->stays, w, sizeof w); ksnprintf(t, sizeof t, "It stays on the computer as long as %s needs it.", w); }
        else {
            sw_size(p->freed, b, sizeof b);
            with_words(w, sizeof w, p, 3);
            if (p->nwith) ksnprintf(t, sizeof t, "When you remove it, %s go%s too, because nothing else needs %s. That frees %s.", w, p->nwith == 1 ? "es" : "", p->nwith == 1 ? "it" : "them", b);
            else ksnprintf(t, sizeof t, "Removing it frees %s.", b);
        }
        f_text(t);
        return;
    }
    if (plan.op == APK_ADD && !p->nadd) { f_text("DeviOS has this already, as a part of its own."); return; }
    sw_size(p->disk, b, sizeof b);
    with_words(w, sizeof w, p, 6);
    if (!p->nwith) ksnprintf(t, sizeof t, "Nothing else has to come with it. ");
    else ksnprintf(t, sizeof t, plan.op == APK_UP ? "%s change%s with it. " : "What it needs comes with it: %s. ", w, p->nwith == 1 ? "s" : "");
    size_t k = strlen(t);
    if (!p->fetch) strlcpy(t + k, "All of it is on this computer already, so nothing has to be downloaded", sizeof t - k);
    else ksnprintf(t + k, sizeof t - k, "%s to download%s", a, p->nwith ? " in all" : "");
    k = strlen(t);
    if (p->disk >= 1048576) ksnprintf(t + k, sizeof t - k, ", %s more on the disk", b);
    strlcpy(t + strlen(t), ".", sizeof t - strlen(t));
    f_text(t);
    if ((plan.op == APK_UP || e->act1 == A_OPEN) && e->asked && !works(run_of(e->name)))       /* the row's own button is Update, or Open */
        f_button(ID_DEL, (int)e->id, "Or remove it", "Your own files and its settings stay", "Remove");
}
static void amounts(char *out, size_t cap, const char *what, uint64_t have, uint64_t all)
{
    char a[24], b[24];
    sw_size(have, a, sizeof a);
    sw_size(all, b, sizeof b);
    size_t l = strlen(a), m = strlen(b);
    if (l > 3 && m > 3 && !strcmp(a + l - 3, b + m - 3)) a[l - 3] = 0;       /* "3.2 of 12.0 MB" */
    ksnprintf(out, cap, "%s, %s of %s", what, a, b);
}
static void row(struct ent *e)
{
    const struct sw_prog_run *r = e->own ? 0 : run_of(e->name);
    const struct sw_prog_new *n = e->own ? 0 : new_of(e->name);
    const char *b1 = 0, *busy = 0;
    char note[400], right[96], h[80], t[160];
    int bar = -2, off = 0, open = !strcmp(open_name, e->name) && open_own == e->own, here = e->inst[0] != 0, tone = -1;
    strlcpy(note, e->line, sizeof note);
    size_words(right, sizeof right, here ? e->inst : e->ver, here ? e->disk : e->size);
    if (e->own && !strncmp(right, "1 \xC2\xB7", 4)) memmove(right, right + 5, strlen(right + 5) + 1);     /* a version nobody knows */
    strlcpy(h, e->human, sizeof h);
    if (!e->own && e->twin == APK_TWIN_COPY) ksnprintf(note, sizeof note, "A second copy: %s comes with DeviOS and is updated with it", e->other);
    if (same_as_own(e)) {
        strlcpy(note, "It is here already: it comes with DeviOS and is updated with it", sizeof note);
        size_words(right, sizeof right, e->ver, 0);
    }
    e->act1 = A_NONE;
    if (e->own) {
        int queued = pkg_queued(e->name), fail = 0;
        if (own_runs(e)) {
            if (own.get) { strlcpy(note, own.stage, sizeof note); b1 = "Cancel"; e->act1 = A_CANCEL; }
            else { strlcpy(note, own.stage, sizeof note); busy = own.op == PKG_OP_REMOVE ? "Removing" : "Installing"; }
            bar = own.permille;
        } else if (queued) {
            strlcpy(note, queued == PKG_OP_REMOVE ? "Goes as soon as it is its turn" : "Waits for its turn", sizeof note);
            b1 = queued == PKG_OP_REMOVE ? "Keep it" : "Cancel"; e->act1 = A_CANCEL;
        } else {
            if (!strcmp(own_last, e->name) && !own.run && !pkg_busy() && here == (own_last_op == PKG_OP_REMOVE)) {
                const char *err = pkg_last_error();
                if (err && *err) { char hd[100], tx[240]; sw_plain_split(err, hd, sizeof hd, tx, sizeof tx); ksnprintf(note, sizeof note, "%s. %s", hd, tx); fail = 1; }
            }
            if (!fail && here && e->app[0] && !strcmp(own_last, e->name) && own_last_op == PKG_OP_INSTALL && !own.run) { b1 = "Open"; e->act1 = A_OPEN; }      /* it was added just now */
            else if (here && !e->req) { b1 = fail ? "Try again" : "Remove"; e->act1 = A_REMOVE; }
            else if (!here) { b1 = fail ? "Try again" : "Add"; e->act1 = A_ADD; }
            off = sw_st.state == UPD_NETBOOT;
        }
    } else if (works(r)) {
        int last = !strcmp(stop, e->name) && clock_ms() - stop_ms < 5000;
        switch (r->state) {
        case SP_WAITS: strlcpy(note, "Waits for its turn", sizeof note); break;
        case SP_LOOKS: strlcpy(note, "Looking up what it needs", sizeof note); bar = -1; break;
        case SP_FETCHES:
            if (r->total) { amounts(note, sizeof note, "Downloading", r->done, r->total); bar = (int)(r->done * 1000 / r->total); }
            else { strlcpy(note, "Downloading", sizeof note); bar = -1; }
            break;
        case SP_UNPACKS: strlcpy(note, "Everything is here and checked; unpacking it", sizeof note); bar = r->total ? (int)(r->done * 1000 / r->total) : -1; break;
        default: strlcpy(note, r->op == APK_DEL ? "This takes a moment" : "Putting everything in its place", sizeof note); bar = r->total ? (int)(r->done * 1000 / r->total) : -1;
        }
        if (r->state == SP_PUTS || r->op == APK_DEL) busy = r->state == SP_WAITS ? 0 : r->op == APK_DEL ? "Removing" : "Installing";
        if (!busy) { b1 = last ? "Stopping" : "Cancel"; e->act1 = A_CANCEL; off = last; }
        right[0] = 0;
    } else {
        if (r && r->state == SP_FAILED) { strlcpy(note, r->text, sizeof note); b1 = "Try again"; e->act1 = A_AGAIN; right[0] = 0; }
        else if (n) {
            char s[24];
            sw_size(n->bytes, s, sizeof s);
            if (strstr(n->to, "-r")) {                          /* 3.1-r0, 3.1-r1: the same version */
                short_ver(n->to, h, sizeof h);
                ksnprintf(note, sizeof note, "Still version %s, built anew by Alpine", h);
                strlcpy(h, e->human, sizeof h);
            } else ksnprintf(note, sizeof note, "%s is here, %s is ready", n->from, n->to);
            size_words(right, sizeof right, "", n->bytes);
            b1 = "Update"; e->act1 = A_UPDATE;
        } else if (!here) { if (!same_as_own(e)) { b1 = "Add"; e->act1 = A_ADD; } }
        else if (e->asked) { b1 = "Remove"; e->act1 = A_REMOVE; }
        if (r && r->state == SP_DONE && !(n && r->op != APK_DEL)) {      /* a newer version is the later news */
            tone = TONE_GOOD;
            if (r->op == APK_DEL) { strlcpy(note, "Removed. Your own files are still there.", sizeof note); if (here) tone = -1; }
            else if (r->op == APK_UP) ksnprintf(note, sizeof note, "Up to date. The new version starts the next time you open it.");
            else if (e->x11) strlcpy(note, "Installed. Its windows need X11, which DeviOS does not have.", sizeof note);
            else if (here && !e->desk && e->cmd[0]) ksnprintf(note, sizeof note, "Installed. Type %s in the Terminal to start it.", e->cmd);
            else strlcpy(note, e->desk ? "Installed. You find it in Start." : "Installed.", sizeof note);
            if (r->op == APK_ADD && here && e->app[0]) { b1 = "Open"; e->act1 = A_OPEN; }
            if (r->op != APK_UP && here == (r->op == APK_DEL)) { b1 = 0; e->act1 = A_NONE; }     /* the list is not read again yet */
            strlcpy(right, r->op == APK_DEL ? "Removed" : r->op == APK_UP ? "Updated" : "Installed", sizeof right);
        }
        if (plan.have && plan.op == APK_ADD && !here && !strcmp(plan.name, e->name) && !plan.p.rc && !plan.p.nadd) { b1 = 0; e->act1 = A_NONE; }
    }
    (void)t;
    if (!first_row) first_row = e->id;
    if (was_open) after_open = e->id;
    was_open = open;
    f_item(ID_ENT, (int)e->id, e->pic, h, note, right, b1, 0, 1);
    f_open(open);
    if (busy) f_busy(busy);
    if (off) f_off(1);
    if (bar != -2) f_run(bar);
    if (tone >= 0) f_tone(tone);
    if (open) inside(e);
}
static int group(int g, const char *title, int skip_new)
{
    char t[64], c[16];
    int n = 0;
    if (!cur) return 0;
    for (int i = 0; i < cur->n[g]; i++) {
        struct ent *e = cur->g[g][i];
        if (skip_new && new_of(e->name) && !e->own) continue;
        if (!n++) f_head(title);
        row(e);
    }
    if (cur->all[g] > cur->n[g] && cur->n[g]) {
        number(cur->all[g] - cur->n[g], c, sizeof c);
        ksnprintf(t, sizeof t, "%s more", c);
        f_button(ID_MORE, g, t, 0, "Show more");
    }
    return n;
}
static void newer(void)                                         /* the programs with a newer version, before everything else */
{
    char t[120], d[200], s[24];
    int n = 0, run = 0;
    if (!cur) return;
    for (int i = 0; i < cur->n[G_MINE]; i++) if (new_of(cur->g[G_MINE][i]->name)) { n++; run += works(run_of(cur->g[G_MINE][i]->name)); }
    if (!n && !new_libs) return;
    sw_size(new_bytes, s, sizeof s);
    f_head("Newer versions");
    if (n > 1 || !n || new_libs) {
        if (n) ksnprintf(t, sizeof t, n == 1 ? "One program has a newer version" : "%d programs have a newer version", n);
        else ksnprintf(t, sizeof t, new_libs == 1 ? "One library of your programs has a newer version" : "%d libraries of your programs have a newer version", new_libs);
        if (n && new_libs) ksnprintf(d, sizeof d, "%s to download, with %d librar%s that %s", s, new_libs, new_libs == 1 ? "y" : "ies", n == 1 ? "it uses" : "they use");
        else ksnprintf(d, sizeof d, "%s to download", s);
        int all = run >= n && (n || clock_ms() - all_ms < 8000);
        f_item(ID_ALL, 0, -PIC_NEW, t, d, 0, all ? 0 : n ? "Update all" : "Update", 0, 0);
        if (all) f_busy("On its way");
    }
    for (int i = 0; i < cur->n[G_MINE]; i++) if (new_of(cur->g[G_MINE][i]->name)) row(cur->g[G_MINE][i]);
}
static void running(void)                                       /* what comes or goes and is not in this list */
{
    char h[64], t[120];
    int n = 0;
    for (int i = 0; i < nrun; i++) {
        const struct sw_prog_run *r = &runs[i];
        struct ent *e;
        if (!strcmp(r->name, "@fix") && works(r)) {             /* after an update of DeviOS */
            if (!n++) f_head("Now");
            if (r->state == SP_FETCHES && r->total) amounts(t, sizeof t, "Downloading", r->done, r->total);
            else strlcpy(t, r->state == SP_LOOKS ? "DeviOS was updated; looking whether they have everything" : "Putting it in its place", sizeof t);
            f_item(ID_ENT, 0, UI_ICON_INSTALLER, "What your programs need", t, 0, 0, 0, 0);
            f_run(r->total ? (int)(r->done * 1000 / r->total) : -1);
            continue;
        }
        if (!r->op || r->name[0] == '@' || (!works(r) && r->state != SP_FAILED) || ((e = ent_of(id_of(r->name, 0))) && !(filter == F_HERE && q[0]))) continue;
        if (!n++) f_head("Now");
        sw_progs_human(r->name, h, sizeof h);
        if (r->state == SP_FAILED) f_item(ID_ENT, (int)id_of(r->name, 0), -PIC_WARN, h, r->text, 0, "All right", 0, 0);
        else {
            if (r->state == SP_FETCHES && r->total) amounts(t, sizeof t, "Downloading", r->done, r->total);
            else strlcpy(t, r->state == SP_WAITS ? "Waits for its turn" : r->state == SP_LOOKS ? "Looking up what it needs" : r->op == APK_DEL ? "Removing it" : "Installing it", sizeof t);
            f_item(ID_ENT, (int)id_of(r->name, 0), UI_ICON_INSTALLER, h, t, 0, r->state == SP_PUTS ? 0 : "Cancel", 0, 0);
            if (r->state != SP_WAITS) f_run(r->total ? (int)(r->done * 1000 / r->total) : -1);
        }
    }
}
static void catalog_row(void)
{
    char w[64], t[200], c[16];
    if (!cur || !cur->have) return;
    sw_when_in(cur->when, w, sizeof w);
    number(cur->total, c, sizeof c);
    ksnprintf(t, sizeof t, "%s packages, signed by Alpine Linux. Last looked %s; DeviOS looks once a day.", c, w);
    f_button(ID_CAT, 0, "The catalog of programs", t, "Look now");
    if (works(run_cat())) f_busy("Looking");
}
static void build(void)
{
    char t[300], c[16];
    int n = 0;
    first_row = after_open = 0;
    was_open = 0;
    f_chips(ID_CHIPS, chip, F_N, filter);
    quiet_line();
    if (!cur) { f_head(chip[filter]); f_progress("Reading what there is", 0, -1, 0); return; }
    running();
    if (q[0]) {
        for (int g = G_PROG; g <= G_LIB; g++) n += group(g, head[g], 0);
        if (!n && !no_catalog()) {
            ksnprintf(t, sizeof t, filter == F_HERE ? "Nothing that is installed has \"%s\" in its name or description." : filter == F_ADD ? "There is nothing to add with \"%s\" in its name or description." :
                      filter == F_PARTS ? "No part of DeviOS and no library has \"%s\" in its name or description." : "Nothing has \"%s\" in its name or description.", q);
            f_head("Nothing found");
            f_text(t);
            if (filter != F_ALL) f_button(ID_LOOKALL, 0, "Look everywhere", "Also in what is not installed, or is installed already", "Everything");
        }
        return;
    }
    switch (filter) {
    case F_HERE:
        newer();
        group(G_MINE, head[G_MINE], 1);
        group(G_OWN, "Comes with DeviOS", 0);
        f_head("How newer versions come");
        f_switch(ID_AUTO, 0, "Install them by themselves", sw_progs_auto() ? "Once a day, when the network is quiet and the program is not open" : "Software tells you what is newer, once a day, and downloads nothing", sw_progs_auto());
        catalog_row();
        no_catalog();
        f_note("This is about the programs you add from the catalog. What comes with DeviOS is updated with it.");
        break;
    case F_ADD:
        group(G_OWN, "Made ready for DeviOS", 0);
        for (int k = 0; k < SK_N; k++) group(G_KIND + k, head[G_KIND + k], 0);
        if (no_catalog()) break;
        f_head("Everything else");
        number(cur->all[G_WIN] + cur->all[G_CMD], c, sizeof c);
        ksnprintf(t, sizeof t, "The catalog has %s more programs. Type at the top what you are looking for, or show Everything.", c);
        f_text(t);
        catalog_row();
        f_note("These programs are made for Linux. Most of them work here, but not every one was tried with DeviOS.");
        break;
    case F_ALL:
        group(G_OWN, head[G_OWN], 0);
        for (int g = G_KIND; g <= G_CMD; g++) group(g, head[g], 0);
        if (!no_catalog()) { f_gap(); catalog_row(); }
        break;
    case F_PARTS:
        for (int g = G_SYS; g <= G_USED; g++) group(g, head[g], 0);
        if (cur->have) f_note("The catalog also has thousands of libraries, headers and documentation. Type at the top to find one.");
        break;
    }
}

/* ================================================================ what the owner does */
static void set_filter(int k)
{
    if (k < 0 || k >= F_N) return;
    if (k != filter) { forget(); set_open(0); memset(more, 0, sizeof more); }
    filter = k;
    again(1);
}
static void searched(void)                                      /* the words changed */
{
    char was = q[0];
    ui_widget_text(q_w, q, sizeof q);
    while (q[0] == ' ') memmove(q, q + 1, strlen(q));
    for (size_t l = strlen(q); l && q[l - 1] == ' '; ) q[--l] = 0;
    ui_widget_invalidate(hint);
    if (!was && q[0] && filter != F_PARTS && filter != F_ALL) { before = filter; filter = F_ALL; forget(); }     /* what is typed is looked for everywhere */
    if (was && !q[0] && before >= 0) { if (filter == F_ALL) filter = before; before = -1; }
    memset(more, 0, sizeof more);
    set_open(0);
    again(1);
}
static void clear_search(void) { ui_widget_set_text(q_w, ""); searched(); }
static void catalog(void)
{
    if (works(run_cat())) return;
    klog(KLOG_NOTICE, "software: catalog refresh");
    cat_tried = clock_time();
    sw_progs_catalog();
    runs_load();
}
static void not_started(const char *human)
{
    char t[120];
    ksnprintf(t, sizeof t, "%s", human);
    sw_tell(t, "That could not be written down: the disk can't be written right now.");
}
static char yes_name[64];
static int yes_own;
static void yes_remove(int arg)
{
    (void)arg;
    if (yes_own) {
        klog(KLOG_NOTICE, "software: remove %s", yes_name);
        strlcpy(own_last, yes_name, sizeof own_last);
        own_last_op = PKG_OP_REMOVE;
        pkg_error_seen();
        pkg_spawn(PKG_OP_REMOVE, yes_name);
    } else {
        klog(KLOG_NOTICE, "software: catalog remove %s", yes_name);
        if (sw_progs_ask(APK_DEL, yes_name)) not_started("Remove");
    }
    runs_load();
    form_refresh(f);
}
static void yes_add(int arg)
{
    (void)arg;
    klog(KLOG_NOTICE, "software: catalog add %s", yes_name);
    if (sw_progs_ask(APK_ADD, yes_name)) not_started("Add");
    runs_load();
    form_refresh(f);
}
static void ask_remove(const struct job *j)                     /* what goes with it is known now */
{
    struct ent *e = ent_of(id_of(j->name, j->own));
    const struct apk_plan *p = &j->p;
    char t[100], q2[900], w[300], s[24], h[64];
    size_t k;
    if (!e) return;
    ksnprintf(t, sizeof t, "Remove %s", e->human);
    strlcpy(yes_name, j->name, sizeof yes_name);
    yes_own = j->own;
    if (j->own) {
        if (j->nwho > 0) {
            char *c = j->who[0] ? (char *)(uintptr_t)j->who : (char *)"", nm[200] = "";
            for (int i = 0; *c && i < 3; i++) {                 /* their names, as people know them */
                char *x = strstr(c, ", "), one[64];
                size_t l = x ? (size_t)(x - c) : strlen(c);
                strlcpy(one, c, l + 1 < sizeof one ? l + 1 : sizeof one);
                sw_progs_human(one, h, sizeof h);
                k = strlen(nm);
                ksnprintf(nm + k, sizeof nm - k, "%s%s", !i ? "" : x || j->nwho > 3 ? ", " : " and ", h);
                c = x ? x + 2 : (char *)"";
            }
            k = strlen(nm);
            if (j->nwho > 3) ksnprintf(nm + k, sizeof nm - k, " and %d more", j->nwho - 3);
            ksnprintf(q2, sizeof q2, "%s use%s these libraries. Remove %s first, then this part can go.", nm, j->nwho == 1 ? "s" : "", j->nwho == 1 ? "it" : "them");
            sw_tell(e->human, q2);
            return;
        }
        if (j->nown > 0) {
            ksnprintf(q2, sizeof q2, "%s need%s it. Remove %s first, then this part can go.", j->who, j->nown == 1 ? "s" : "", j->nown == 1 ? "it" : "them");
            sw_tell(e->human, q2);
            return;
        }
        ksnprintf(q2, sizeof q2, "%s.%s Your own files and settings stay, and Software can add it again.", e->desc[0] ? e->desc : e->human, e->win ? " Its windows close first." : "");
        sw_ask(t, q2, "Remove", yes_remove, 0);
        return;
    }
    if (p->rc) { sw_tell(e->human, p->why); return; }
    if (p->stays[0]) {
        sw_progs_human(p->stays, h, sizeof h);
        ksnprintf(q2, sizeof q2, "%s needs it, so it stays on the computer. It goes when you remove %s.", h, h);
        sw_ask(t, q2, "All right", yes_remove, 0);
        return;
    }
    sw_size(p->freed, s, sizeof s);
    with_words(w, sizeof w, p, 3);
    if (p->nwith) ksnprintf(q2, sizeof q2, "With it go%s %s, because nothing else needs %s.", p->nwith == 1 ? "es" : "", w, p->nwith == 1 ? "it" : "them");
    else q2[0] = 0;
    k = strlen(q2);
    ksnprintf(q2 + k, sizeof q2 - k, "%s%s will be free on the disk. Your own files and its settings stay.%s", k ? " " : "", s,
              j->open ? "\n\nIt is open right now, and goes on until you close it." : "");
    sw_ask(t, q2, "Remove", yes_remove, 0);
}
static void open_it(void *a) { if (a) sw_app_launch(a); kmfree(a); }
static void press(struct ent *e, int act)
{
    char t[100], d[300];
    int rc = 0;
    switch (act) {
    case A_ADD:
        if (e->own) {
            klog(KLOG_NOTICE, "software: install %s", e->name);
            strlcpy(own_last, e->name, sizeof own_last);
            own_last_op = PKG_OP_INSTALL;
            pkg_error_seen();
            pkg_spawn(PKG_OP_INSTALL, e->name);
            return;
        }
        if (e->twin == APK_TWIN_COPY) {
            char size[48] = "";
            strlcpy(yes_name, e->name, sizeof yes_name);
            ksnprintf(t, sizeof t, "%s comes with DeviOS", e->other);
            if (e->size) { sw_size(e->size, size, sizeof size); strlcat(size, " to download", sizeof size); }
            ksnprintf(d, sizeof d, "DeviOS brings %s itself and keeps it up to date. This one is a second copy from the catalog%s%s, and only this page updates it.", e->other, size[0] ? ", with " : "", size);
            sw_ask(t, d, "Add it anyway", yes_add, 0);
            return;
        }
        klog(KLOG_NOTICE, "software: catalog add %s", e->name);
        rc = sw_progs_ask(APK_ADD, e->name);
        break;
    case A_OPEN:
        klog(KLOG_NOTICE, "software: open %s", e->app);
        ui_task_spawn(open_it, kstrdup(e->app));
        return;
    case A_UPDATE: klog(KLOG_NOTICE, "software: catalog update %s", e->name); rc = sw_progs_update(e->name); break;
    case A_REMOVE:
        if (e->own && pkg_last_error()[0]) pkg_error_seen();
        strlcpy(want_ask.name, e->name, sizeof want_ask.name);
        want_ask.own = e->own;
        kick();
        return;
    case A_CANCEL:
        klog(KLOG_NOTICE, "software: not waiting for %s any more", e->name);
        if (e->own) { if (pkg_queued(e->name)) pkg_unqueue(e->name); else sw_cancel_ask(); return; }
        strlcpy(stop, e->name, sizeof stop);
        stop_ms = clock_ms();
        sw_progs_cancel(e->name);
        break;
    case A_AGAIN: {
        const struct sw_prog_run *r = run_of(e->name);
        int op = r && r->op ? r->op : e->inst[0] ? APK_UP : APK_ADD;
        klog(KLOG_NOTICE, "software: catalog %s %s", op == APK_ADD ? "add" : op == APK_UP ? "update" : "remove", e->name);
        rc = sw_progs_ask(op, e->name);
        break;
    }
    }
    if (rc) not_started(e->human);
    runs_load();
}
static void event(int id, int arg, int v)
{
    struct ent *e;
    switch (id) {
    case ID_CHIPS: before = -1; set_filter(v); return;
    case ID_ENT:
        if (!(e = ent_of((uint32_t)arg))) {                     /* a row of "Now" */
            for (int i = 0; i < nrun; i++)
                if (runs[i].op && id_of(runs[i].name, 0) == (uint32_t)arg) { if (works(&runs[i])) sw_progs_cancel(runs[i].name); else sw_progs_seen(runs[i].name); }
            runs_load();
            return;
        }
        if (v == 0 && e->act1) { press(e, e->act1); return; }
        set_open(!strcmp(open_name, e->name) && open_own == e->own ? 0 : e);
        want_view = open_name[0] && !open_own;                  /* again when it is known what comes with it */
        view_open();
        kick();
        return;
    case ID_DEL: if ((e = ent_of((uint32_t)arg))) press(e, A_REMOVE); return;
    case ID_ALL: klog(KLOG_NOTICE, "software: catalog update all"); all_ms = clock_ms(); if (sw_progs_update(0) < 0) not_started("Update all"); runs_load(); return;
    case ID_MORE: if (arg >= 0 && arg < G_N) { more[arg]++; again(0); } return;
    case ID_AUTO: if (sw_progs_auto_set(v)) not_started("Newer versions"); klog(KLOG_NOTICE, "software: programs auto %d", v); return;
    case ID_CAT: catalog(); return;
    case ID_LOOKALL: before = -1; set_filter(F_ALL); return;
    }
}

/* the words in the empty search field, or a cross that empties it */
static int on_hint(const struct ui_event *ev)
{
    int w = 0, h = 0;
    ui_canvas_size(hint, &w, &h);
    switch (ev->type) {
    case UI_EV_PAINT: {
        ui_gc *g = ev->paint.gc;
        ui_color dim = ui_color_of(UI_C_TEXT_DIM);
        const struct font *n = ui_font(UI_FONT_BODY);
        ui_fill(g, 0, 0, w, h, ui_color_of(UI_C_SURFACE));
        if (q[0]) {
            for (int i = 0; i < 10; i++) { ui_fill(g, w - 19 + i, h / 2 - 5 + i, 2, 1, dim); ui_fill(g, w - 10 - i, h / 2 - 5 + i, 2, 1, dim); }
            return 1;
        }
        gfx_ring(g, 2 * (w - 15), h - 3, 2 * 6, 4, dim);        /* a magnifying glass */
        for (int i = 0; i < 5; i++) ui_fill(g, w - 11 + i, h / 2 + 3 + i, 2, 2, dim);
        if (w > 60) ui_text_box(g, n, (struct ui_rect){ 2, (h - ui_font_height(n)) / 2, w - 40, ui_font_height(n) }, "Search programs", dim, UI_TEXT_ELLIPSIS);
        return 1;
    }
    case UI_EV_MOUSE_DOWN:
        if (q[0]) clear_search();
        ui_widget_focus(q_w);
        return 1;
    case UI_EV_MOUSE_MOVE: ui_window_set_cursor(sw_win, q[0] ? UI_CURSOR_HAND : UI_CURSOR_ARROW); return 1;
    case UI_EV_WHEEL: return 1;
    }
    return 0;
}
static struct ui_rect area;
static void place_hint(void)
{
    struct ui_rect r = ui_widget_rect(q_w);
    char t[4];
    ui_widget_text(q_w, t, sizeof t);
    if (t[0]) ui_widget_move(hint, r.x + r.w - 34, r.y + 3, 30, r.h - 6);
    else ui_widget_move(hint, r.x + 15, r.y + 3, r.w - 19, r.h - 6);
    ui_widget_invalidate(hint);
}
static void make(ui_window *w)
{
    marks_on = (int)kcmdline_int("software.marks", 0);
    q_w = ui_textfield(w, 28, 60, 400, SEARCH_H, "", C_SEARCH);
    hint = ui_canvas(w, 40, 63, 300, SEARCH_H - 6, 0, on_hint, 0);
    f = form_new(w, "programs", build, event);
    ui_widget_show(q_w, 0);
    ui_widget_show(hint, 0);
}
static void place(struct ui_rect r)
{
    int cw = r.w - 2 * (r.w < 700 ? 20 : 28);
    if (cw > 800) cw = 800;
    area = r;
    ui_widget_move(q_w, r.x + (r.w - cw) / 2, r.y + 14, cw, SEARCH_H);
    place_hint();
    form_place(f, (struct ui_rect){ r.x, r.y + TOP_H, r.w, r.h - TOP_H });
}
static void show(int on, const char *arg)
{
    if (!on) {
        if (on_show) forget();
        on_show = 0;
        ui_widget_show(q_w, 0);
        ui_widget_show(hint, 0);
        form_show(f, 0);
        return;
    }
    int first = !on_show;
    on_show = 1;
    runs_load();
    news_load();
    if (arg) {
        int k = !strcmp(arg, "updates") ? F_HERE : -1;
        for (int i = 0; i < F_N; i++) if (!strcmp(arg, chip_id[i])) k = i;
        before = -1;
        set_open(0);
        if (k >= 0) { filter = k; ui_widget_set_text(q_w, ""); q[0] = 0; }
        else {                                                  /* a program's name */
            filter = F_ALL;
            strlcpy(go_name, arg, sizeof go_name);
            const char *human = arg;
            if (!strncmp(arg, "app-", 4)) human = arg + 4;
            strlcpy(q, human, sizeof q);
            ui_widget_set_text(q_w, q);
        }
        place_hint();
    }
    ui_widget_show(q_w, 1);
    ui_widget_show(hint, 1);
    form_show(f, 1);
    if (first || arg) again(arg != 0);
}
static void paint(ui_gc *g, struct ui_rect r) { ui_fill(g, r.x, r.y, r.w, TOP_H, ui_color_of(UI_C_WINDOW)); }
static void tick(void)
{
    uint64_t t = clock_ms();
    static uint64_t own_ms, fresh_ms;
    static int was_run;
    int d;
    if (t - slow_ms >= (on_show ? 1000 : 4000)) { int n = nnew; slow_ms = t; news_load(); if (n != nnew) fresh_ms = 0; }
    if (!on_show) return;
    if (wm_focused() == wm_win(sw_win)) sw_progs_watch();
    d = runs_load();
    if (t - own_ms >= 400) { own_ms = t; own_load(); d |= own.run || was_run; was_run = own.run; }
    if (pkg_gen() != own_gen || (cur && apk_cat_gen() != cat_gen)) { want_look = 1; plan.asked = 0; }
    /* the catalog comes by itself: when it is older than a day, once each time the page is looked at (and again after an hour) */
    if (cur && !works(run_cat()) && clock_time() - cur->when > DAY && clock_time() - cat_tried > 3600) catalog();
    if (d || t - fresh_ms >= 2000) { fresh_ms = t; form_refresh(f); }
    kick();
}
static int badge(void) { return nnew; }
static int on_event(const struct ui_event *ev)
{
    const struct input_key *k = &ev->key;
    if (ev->type == UI_EV_CHANGED && ev->command.id == C_SEARCH) { searched(); place_hint(); return 1; }
    if (ev->type == UI_EV_COMMAND && ev->command.id == C_SEARCH) {     /* Enter: the first one that was found */
        struct ent *e = ent_of(first_row);
        if (e && q[0]) { set_open(e); want_view = !e->own; form_focus(f); view_open(); kick(); }
        return 1;
    }
    if (ev->type != UI_EV_KEY || !k->down) return 0;
    if (k->code == KEY_F5) { catalog(); form_refresh(f); return 1; }
    if (k->code == KEY_F && (k->mods & MOD_CTRL)) { ui_widget_focus(q_w); ui_textfield_select_all(q_w); return 1; }
    if (k->code == KEY_ESC) {
        if (open_name[0]) { set_open(0); form_refresh(f); return 1; }
        if (q[0]) { clear_search(); place_hint(); ui_widget_focus(q_w); return 1; }
        return 0;
    }
    if (k->mods & (MOD_CTRL | MOD_ALT)) return 0;
    if (k->code == KEY_DOWN || k->code == KEY_PAGEDOWN) {       /* from the search field into the list */
        form_focus(f);
        if (k->code == KEY_DOWN && q[0] && first_row) { form_find(f, ID_ENT, (int)first_row); return 1; }
        return form_key(f, k);
    }
    if (k->code == KEY_BACKSPACE && q[0]) { ui_widget_focus(q_w); return ui_widget_key(q_w, ev); }
    if (k->ch > 32 && k->ch != 0x7F) { ui_widget_focus(q_w); return ui_widget_key(q_w, ev); }     /* typed in the list: a search */
    return 0;
}
const struct sw_page page_programs = { "programs", "Programs", make, place, show, paint, on_event, tick, badge };
