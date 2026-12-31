/* pg_ext.c -- pages that packages bring, and what the search knows beside the pages' names.
 *
 * A package installs /usr/share/settings/<id>.page; with the package gone the page is gone.  The file (docs/settings-list.md):
 *     Name=Chat                        the page's name; Words=... more words for the search; Note=... a sentence on top
 *     [row]                            then, for each row, one of these types:
 *     Type=switch    Label= Note=  File=/etc/x.conf  Key=k  On=1  Off=0  Default=1
 *     Type=choice    Label= Note=  File=  Key=  Options=One;Two  Values=1;2  Default=1
 *     Type=text      Label= Note=  File=  Key=  Default=  (Private=true: the value is not shown)
 *     Type=button    Label= Note=  Button=Open  Run=/usr/bin/prog arg arg
 *     Type=state     Label=  File=/proc/x  Key=k  ("k value" or "k=value" line)
 *     Type=head      Label=
 * After=/usr/bin/prog arg   on a switch, choice or text: started after the change (to make it count at once). */
#include "set.h"
#define DIR "/usr/share/settings"
#define MAXP 12
#define MAXR 24
enum { T_HEAD, T_SWITCH, T_CHOICE, T_TEXT, T_BUTTON, T_STATE };
struct xrow { int type, priv, n; char label[80], note[160], file[128], key[40], on[40], off[40], dflt[80], button[24], run[160], after[160];
              char opts[256], vals[256]; const char *opt[14], *val[14]; };
struct xpage { struct page p; char id[32], name[48], words[160], note[200]; struct xrow *r; int n; };
static struct xpage *xp[MAXP];
static int nxp = -1, shown;

static int type_of(const char *v)
{
    static const char *const t[] = { "head", "switch", "choice", "text", "button", "state" };
    for (int i = 0; i < 6; i++) if (!strcmp(v, t[i])) return i;
    return -1;
}
static int split(char *s, const char **v)
{
    int n = 0;
    while (*s && n < 14) { v[n++] = s; s = strchr(s, ';'); if (!s) break; *s++ = 0; }
    return n;
}
static void take(struct xpage *x, struct xrow *r, const char *k, const char *v)
{
    static const struct { const char *k; size_t off, cap; } f[] = {
#define F(name, m) { name, offsetof(struct xrow, m), sizeof ((struct xrow *)0)->m }
        F("Label", label), F("Note", note), F("File", file), F("Key", key), F("On", on), F("Off", off), F("Default", dflt), F("Button", button),
        F("Run", run), F("After", after), F("Options", opts), F("Values", vals) };
#undef F
    if (!r) {
        if (!strcmp(k, "Name")) strlcpy(x->name, v, sizeof x->name);
        if (!strcmp(k, "Words")) strlcpy(x->words, v, sizeof x->words);
        if (!strcmp(k, "Note")) strlcpy(x->note, v, sizeof x->note);
        return;
    }
    if (!strcmp(k, "Type")) r->type = type_of(v);
    if (!strcmp(k, "Private")) r->priv = !strcmp(v, "true");
    for (size_t i = 0; i < KARRAY_SIZE(f); i++) if (!strcmp(k, f[i].k)) strlcpy((char *)r + f[i].off, v, f[i].cap);
}
static void build(void);
static void event(int id, int arg, int v);
static struct xpage *load(const char *file)
{
    char p[200];
    ksnprintf(p, sizeof p, DIR "/%s", file);
    char *t = rd(p, 32768);
    struct xpage *x = t ? kzalloc(sizeof *x) : 0;
    if (x) x->r = kzalloc(MAXR * sizeof *x->r);
    if (!x || !x->r) { kmfree(t); kmfree(x); return 0; }
    strlcpy(x->id, file, sizeof x->id);
    char *dot = strrchr(x->id, '.');
    if (dot) *dot = 0;
    struct xrow *r = 0;
    for (char *l = t; l && *l; ) {
        char *e = strchr(l, '\n'), *q;
        if (e) *e = 0;
        size_t n = strlen(l);
        while (n && (l[n - 1] == '\r' || l[n - 1] == ' ')) l[--n] = 0;
        if (!strcmp(l, "[row]")) { r = x->n < MAXR ? &x->r[x->n++] : 0; if (!r) break; r->type = -1; strlcpy(r->on, "1", 2); strlcpy(r->off, "0", 2); }
        else if (*l != '#' && (q = strchr(l, '='))) { *q = 0; take(x, r, l, q + 1); }
        l = e ? e + 1 : 0;
    }
    kmfree(t);
    for (int i = 0; i < x->n; i++) {
        int a = split(x->r[i].opts, x->r[i].opt), b = split(x->r[i].vals, x->r[i].val);
        x->r[i].n = a < b ? a : b;
    }
    if (!x->name[0]) strlcpy(x->name, x->id, sizeof x->name);
    x->p.id = x->id; x->p.name = x->name; x->p.icon = G_EXT; x->p.words = x->words;
    x->p.build = build; x->p.event = event;
    return x;
}
static void find_all(void)
{
    int e = 0;
    nxp = 0;
    vfs_file *d = vfs_open(DIR, O_RDONLY | O_DIRECTORY, 0, &e);
    struct vfs_dirent de;
    while (d && nxp < MAXP && vfs_readdir(d, &de) > 0) {
        size_t n = strlen(de.name);
        if (n < 6 || n > 36 || strcmp(de.name + n - 5, ".page")) continue;
        struct xpage *x = load(de.name);
        if (x) xp[nxp++] = x;
    }
    if (d) vfs_close(d);
}
int ext_count(void) { if (nxp < 0) find_all(); return nxp; }
const struct page *ext_page(int i) { return i >= 0 && i < ext_count() ? &xp[i]->p : 0; }
void ext_shown(const struct page *p) { for (int i = 0; i < nxp; i++) if (&xp[i]->p == p) shown = i; }

static void value(const struct xrow *r, char *b, size_t cap)
{
    if (conf(r->file, r->key, b, cap) && b[0]) return;
    if (r->type == T_STATE) { char *t = rd(r->file, 65536); int ok = field(t, r->key, b, cap); kmfree(t); if (ok) return; }
    strlcpy(b, r->dflt, cap);
}
static void build(void)
{
    if (shown < 0 || shown >= nxp) return;
    struct xpage *x = xp[shown];
    char v[200];
    if (x->note[0]) f_note(x->note);
    for (int i = 0; i < x->n; i++) {
        struct xrow *r = &x->r[i];
        const char *note = r->note[0] ? r->note : 0;
        if (r->type != T_HEAD && r->type != T_BUTTON) value(r, v, sizeof v);
        switch (r->type) {
        case T_HEAD: f_head(r->label); break;
        case T_SWITCH: f_switch(i + 1, 0, r->label, note, !strcmp(v, r->on)); break;
        case T_CHOICE: { int s = -1; for (int k = 0; k < r->n; k++) if (!strcmp(v, r->val[k])) s = k; f_choice(i + 1, 0, r->label, note, r->opt, r->n, s); break; }
        case T_TEXT: f_item(i + 1, 0, 0, r->label, note, !v[0] ? "Not set" : r->priv ? "Set" : v, "Change", 0, 0); break;
        case T_BUTTON: f_button(i + 1, 0, r->label, note, r->button[0] ? r->button : "Open"); break;
        case T_STATE: f_state(i + 1, r->label, v); break;
        }
    }
}
static void run(const char *cmd)
{
    char b[160];
    const char *av[9];
    int n = 0;
    strlcpy(b, cmd, sizeof b);
    for (char *s = b; *s && n < 8; ) { while (*s == ' ') *s++ = 0; if (!*s) break; av[n++] = s; while (*s && *s != ' ') s++; }
    av[n] = 0;
    if (n && av[0][0] == '/') { int r = start_program(av); if (r < 0) say_error("That could not be started.", r); }
}
static void put(const struct xrow *r, const char *v)
{
    char m[120];
    ksnprintf(m, sizeof m, "%s %s", xp[shown]->id, r->key);       /* what, never the value */
    int e = conf_set(r->file, r->key, v);
    cmd_say(m, e);
    if (!e && r->after[0]) run(r->after);
}
static void typed(const char *t, int arg)
{
    if (shown < nxp && arg < xp[shown]->n && !strchr(t, '\n')) put(&xp[shown]->r[arg], t);
}
static void event(int id, int arg, int v)
{
    char b[200];
    (void)arg;
    if (shown < 0 || shown >= nxp || id < 1 || id > xp[shown]->n) return;
    struct xrow *r = &xp[shown]->r[id - 1];
    if (r->type == T_SWITCH) put(r, v ? r->on : r->off);
    if (r->type == T_CHOICE && v >= 0 && v < r->n) put(r, r->val[v]);
    if (r->type == T_BUTTON) run(r->run);
    if (r->type == T_TEXT) { value(r, b, sizeof b); ask_text(r->label, r->note[0] ? r->note : r->label, b, r->priv, typed, id - 1); }
}

/* rows by plain words: page, the row's id there, what is shown, more words */
const struct sfind set_index[] = {
    { "appearance", 1, "Dark or light", "theme night mode white black" }, { "appearance", 2, "Accent colour", "color teal purple highlight" },
    { "appearance", 4, "Wallpaper", "background picture desktop image" }, { "appearance", 3, "Animations", "motion effects movement" },
    { "appearance", 5, "Temperature in the taskbar", "heat fan sensors cpu" }, { "appearance", 6, "Build and load on the desktop", "stats corner" },
    { "display", 1, "Brightness", "bright dark screen backlight" }, { "display", 2, "Dim the screen", "idle darker energy" },
    { "display", 3, "Switch the screen off", "idle black sleep blank timeout" }, { "display", 4, "Radeon for 3D programs", "graphics card gpu game games fast opengl" },
    { "display", 6, "Draw with the graphics card", "graphics card gpu radeon nvidia intel game games fast opengl vulkan 3d" },
    { "display", 5, "Resolution", "size pixels monitor" },
    { "sound", 1, "Play through", "output speaker headphones device" }, { "sound", 2, "Microphone", "input record recording" },
    { "sound", 3, "Volume", "loud quiet level" }, { "sound", 7, "Sounds for events", "beep notification ding" },
    { "sound", 8, "Sound when the desktop appears", "startup chime boot start" }, { "sound", 9, "Mixer", "program volume each" },
    { "network", 7, "Wi-Fi", "wireless wlan join connect password" }, { "network", 8, "Join Wi-Fi at the start", "autoconnect automatic saved" },
    { "network", 3, "Fixed address", "ip static dhcp manual" }, { "network", 6, "Name server", "dns resolver" },
    { "power", 1, "Power plan", "saver balanced performance fast slow energy" }, { "power", 3, "Fan", "noise loud quiet cooling" },
    { "input", 1, "Main mouse button", "left right handed swap" }, { "input", 2, "Scroll direction", "natural reverse wheel touchpad" },
    { "input", 3, "Key repeat", "delay rate speed hold typing" }, { "input", 6, "Keyboard light", "backlight keys" }, { "input", 5, "Keyboard layout", "language us" },
    { "time", 5, "Time zone", "city country region summer" }, { "time", 6, "24-hour clock", "12 am pm format" }, { "time", 2, "Set the clock from the network", "ntp automatic internet" },
    { "programs", 1, "Remove a program", "uninstall delete size" }, { "programs", 2, "Start by itself", "autostart startup login open" },
    { "programs", 3, "Open files with", "default program association type" }, { "programs", 5, "Default browser", "web internet links chrome firefox" },
    { "updates", 2, "Automatic updates", "install upgrade" }, { "updates", 3, "Restart for an update", "when reboot night" }, { "updates", 4, "Look for an update", "check new version" },
    { "updates", 5, "Pause updates", "wait later day week stop" }, { "updates", 6, "Check DeviOS's files", "repair broken damaged verify mend" }, { "updates", 8, "Go back to an earlier build", "rollback undo history previous" },
    { "storage", 3, "Clean up", "delete temporary cache downloads space free" }, { "storage", 2, "What takes the room", "space size big full" },
    { "recovery", 1, "Start Recovery", "repair restart reboot fix" }, { "recovery", 2, "Safe start", "mode boot problem" },
    { "developer", 5, "Log level", "debug messages verbose" }, { "developer", 3, "Kernel command line", "boot parameters start" },
    { "about", 1, "Computer name", "hostname rename" }, { "about", 2, "Version", "build number release" }, { "about", 4, "Memory", "ram size" }, { "about", 3, "Processor", "cpu cores" },
    { 0, 0, 0, 0 } };
