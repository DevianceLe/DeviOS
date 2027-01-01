/* mixer.c -- the `mixer` command, a ring-3
 * program since stage 7 (it was kernel/addons/sound/sound.c's).  it talks
 * to the kernel's /dev/snd/dvhw, which holds the settings, so it works with
 * dv-sound stopped too; dv-sound applies them and saves sound.conf (when it
 * is not running, mixer saves them itself).
 *
 *   mixer [status | volume 0-100 | mute on|off | events on|off | startup on|off]
 *   mixer list | app|output|input NAME [volume|mute|balance|boost|use VALUE] | output|input auto | events volume N ... | reset
 *         (every program's volume, the outputs and inputs, through dv-sound's /dev/snd/dvctl)
 *   mixer devices | default output|input NAME | app NAME output|input DEVICE|default | switchnew on|off
 *         (sounddevs: the order of the devices, the default, a program's own devices; app-audio: it plays apart
 *         where it can, docs/sound-routes.md; "auto" is "default"; dv-sound's 10-band equalizer, SCTLIO_EQ) */
#include "snd.h"
#include "sndctl.h"
#include "klib.h"
#include "dvsys.h"

#define USAGE "usage: mixer [status | volume 0-100 | mute on|off | events on|off | startup on|off]\n" \
              "       mixer list | devices | reset | levels\n" \
              "       mixer default output|input NAME\n" \
              "       mixer output|input NAME [volume 0-100 | mute on|off | balance -100..100 | boost 0-100 |\n" \
              "                                default | use | up | down | never on|off | forget | test]\n" \
              "       mixer output|input auto\n" \
              "       mixer app NAME|/path/to/program [volume 0-100 | mute on|off | output DEVICE|default | input DEVICE|default]\n" \
              "       mixer sounds [volume 0-100 | mute on|off]\n" \
              "       mixer switchnew on|off\n" \
              "       mixer eq [show | on | off | presets | preset NAME | set BAND DB | preamp DB | reset |\n" \
              "                 save NAME | delete NAME | rename OLD NEW]\n"
/* a long text whole (snd_printf stops at 511 bytes) */
static void put(int fd, const char *s) { dv_write(fd, s, strlen(s)); }
static int usage(void)
{
    put(2, USAGE);
    return 2;
}

/* ---- /dev/snd/dvctl; sounddevs: devices with a default and an order, programs set to a device */
static const char *base(const char *p)
{
    const char *b = p;
    for (; *p; p++) if (*p == '/' && p[1]) b = p + 1;
    return b;
}

static struct sctl_item it[160];
static int n;
static const char *const kinds[5] = { "?", "output", "input", "app", "sounds" };

static const char *dev_name(uint32_t id)
{
    for (int i = 0; i < n; i++) if (it[i].id == id && (it[i].kind == SCTL_OUTPUT || it[i].kind == SCTL_INPUT)) return it[i].name;
    return "?";
}

static uint32_t dev_flags(uint32_t id)
{
    for (int i = 0; i < n; i++) if (it[i].id == id && (it[i].kind == SCTL_OUTPUT || it[i].kind == SCTL_INPUT)) return it[i].flags;
    return SCTLF_GONE;
}

static void show(const struct sctl_item *t)
{
    snd_printf(1, "%-7s %-24s %3d%%%s", kinds[t->kind], t->kind == SCTL_APP ? base(t->key) : t->key, t->volume, t->muted ? " muted" : "");
    if (t->kind == SCTL_APP) {
        uint32_t o = sctl_app_out(t), i = sctl_app_in(t);
        if (o) snd_printf(1, " output %s%s", dev_name(o), t->flags & SCTLF_ELSEWHERE ? " (cannot play apart now: heard on the one in use)" :
                          dev_flags(o) & SCTLF_GONE ? " (not connected: the one in use meanwhile)" : dev_flags(o) & SCTLF_IN_USE ? "" : " (apart)");
        if (i) snd_printf(1, " input %s%s", dev_name(i), dev_flags(i) & SCTLF_GONE ? " (not connected: the one in use meanwhile)" :
                          dev_flags(i) & (SCTLF_IN_USE | SCTLF_APART) || !(t->flags & SCTLF_RECORDS) ? "" : " (same device as the input in use: that one meanwhile)");
    } else {
        if (t->balance) snd_printf(1, " balance %d", t->balance);
        if (t->flags & SCTLF_BOOST) snd_printf(1, " boost %d", t->boost);
    }
    if (t->flags & SCTLF_DEFAULT) snd_printf(1, " default");
    if (t->flags & SCTLF_GONE) snd_printf(1, " not connected");
    if (t->flags & SCTLF_IN_USE) snd_printf(1, t->flags & SCTLF_NOW ? " in use (for now)" : t->flags & SCTLF_CHOSEN ? " in use (chosen)" : " in use");
    if (t->flags & SCTLF_NOAUTO) snd_printf(1, " never by itself");
    if (t->flags & SCTLF_APART) snd_printf(1, " apart");
    if (t->flags & SCTLF_JACK) snd_printf(1, t->flags & SCTLF_PLUGGED ? " plugged" : " nothing plugged");
    if (t->flags & SCTLF_PLAYS) snd_printf(1, " plays");
    if (t->flags & SCTLF_RECORDS) snd_printf(1, " records");
    snd_printf(1, "\n");
}

static int lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static int has(const char *s, const char *w)                  /* w in s, any case */
{
    for (; *s; s++) {
        int i = 0;
        while (w[i] && lower(s[i]) == lower(w[i])) i++;
        if (!w[i]) return 1;
    }
    return 0;
}

/* the item of a kind by its key, its file's name (programs), its name; else the one whose name or key has it; 0 none or more than one */
static struct sctl_item *find(int kind, const char *w)
{
    struct sctl_item *t = 0;
    int many = 0;
    for (int i = 0; i < n; i++)
        if (it[i].kind == kind && (!strcmp(w, it[i].key) || !strcmp(w, base(it[i].key)) || !strcasecmp(w, it[i].name))) return &it[i];
    for (int i = 0; i < n; i++)
        if (it[i].kind == kind && (has(it[i].name, w) || has(it[i].key, w))) { many += t != 0; t = &it[i]; }
    if (many) { snd_printf(2, "mixer: more than one %s has \"%s\" in its name\n", kinds[kind], w); return 0; }
    return t;
}

/* app-audio: `mixer app /path/to/program output|input DEVICE|default` for a program dv-sound has not seen yet (SCTLIO_ROUTE by its file) */
static int route_file(int fd, const char *file, const char *w, const char *v)
{
    int in = !strcmp(w, "input");
    char ref[16] = "";
    struct sctl_route cur;
    long r = sctl_route(fd, 0, file, 0, 0, 0, &cur);
    if (r == -ENOENT) { memset(&cur, 0, sizeof cur); r = 0; }
    if (r < 0) goto bad;
    if (strcmp(v, "default")) {
        struct sctl_item *d = find(in ? SCTL_INPUT : SCTL_OUTPUT, v);
        if (!d) { snd_printf(2, "mixer: no %s %s\n", w, v); return 1; }
        sctl_dev_ref(d, ref);
    }
    r = sctl_route(fd, 0, file, 1, in ? cur.out : ref, in ? ref : cur.in, &cur);
    if (r >= 0) return 0;
bad:
    snd_printf(2, "mixer: %s\n", r == -ENOTTY ? "this sound service cannot set a program's devices (update pkg-sound)" :
               r == -EINVAL ? "no such output or input" : r == -ENODEV ? "the sound service is not running" : kstrerror((int)r));
    return 1;
}

static int control(int argc, char **argv)
{
    struct sctl_state st;
    int kind = 0, fd = sctl_open();
    long r = fd;
    if (fd < 0 || (r = sctl_get_state(fd, &st)) < 0) goto bad;
    n = st.abi >= 2 ? sctl_get_all(fd, it, 160) : sctl_get_items(fd, it, 160);
    if ((r = n) < 0) goto bad;
    if (!strcmp(argv[1], "list")) {
        for (int i = 0; i < n; i++) if (!(it[i].flags & SCTLF_GONE)) show(&it[i]);
        return 0;
    }
    if (!strcmp(argv[1], "devices")) {
        for (int k = SCTL_OUTPUT; k <= SCTL_INPUT; k++) {
            int no = 0;
            snd_printf(1, "%ss, in their order (the first is the default):\n", kinds[k]);
            for (int i = 0; i < n; i++) {
                if (it[i].kind != k) continue;
                snd_printf(1, "  %d. %s (%s)", ++no, it[i].name, it[i].key);
                if (it[i].flags & SCTLF_GONE) snd_printf(1, " not connected");
                else if (it[i].flags & SCTLF_IN_USE) snd_printf(1, it[i].flags & SCTLF_NOW ? " in use (for now)" : " in use");
                else snd_printf(1, " connected");
                if (it[i].flags & SCTLF_NOAUTO) snd_printf(1, ", never by itself");
                snd_printf(1, ", %d%%%s\n", it[i].volume, it[i].muted ? " muted" : "");
            }
            if (!no) snd_printf(1, "  none\n");
        }
        if (st.abi >= 2) snd_printf(1, "a device plugged in for the first time %s\n", st.flags & SCTLS_SWITCHNEW ? "becomes the default (switchnew on)" : "goes to the end (switchnew off)");
        return 0;
    }
    if (!strcmp(argv[1], "levels")) {
        struct sctl_levels lv;
        if ((r = sctl_io(fd, SCTLIO_LEVELS, &lv)) < 0) goto bad;
        for (uint32_t k = 0; k < lv.n; k++)
            for (int i = 0; i < n; i++)
                if (it[i].id == lv.lv[k].id) snd_printf(1, "%s %s %d %d\n", kinds[it[i].kind], base(it[i].key), lv.lv[k].l, lv.lv[k].r);
        return 0;
    }
    if (!strcmp(argv[1], "reset")) {
        if ((r = sctl_put(fd, 0, SCTL_RESET, 0)) < 0) goto bad;
        return 0;
    }
    if (!strcmp(argv[1], "switchnew")) {
        if (argc != 3 || (strcmp(argv[2], "on") && strcmp(argv[2], "off"))) return usage();
        if ((r = sctl_put(fd, 0, SCTL_SWITCHNEW, !strcmp(argv[2], "on"))) < 0) goto bad;
        return 0;
    }
    if (!strcmp(argv[1], "default")) {                         /* mixer default output|input NAME */
        if (argc != 4) return usage();
        kind = !strcmp(argv[2], "output") ? SCTL_OUTPUT : !strcmp(argv[2], "input") ? SCTL_INPUT : 0;
        if (!kind) return usage();
        struct sctl_item *t = find(kind, argv[3]);
        if (!t) { snd_printf(2, "mixer: no %s %s\n", argv[2], argv[3]); return 1; }
        if ((r = sctl_put(fd, t->id, SCTL_SELECT, 0)) < 0) goto bad;
        return 0;
    }
    for (int k = 1; k < 5; k++) if (!strcmp(argv[1], kinds[k])) kind = k;
    int a = kind == SCTL_EVENTS ? 2 : 3;               /* where the action stands */
    if (argc < a) return usage();
    if (a == 3 && (kind == SCTL_OUTPUT || kind == SCTL_INPUT) && !strcmp(argv[2], "auto")) {
        if ((r = sctl_put(fd, 0, SCTL_SELECT, kind)) < 0) goto bad;
        return 0;
    }
    struct sctl_item *t = 0;
    const char *w = argc > a ? argv[a] : "", *v = argc > a + 1 ? argv[a + 1] : "";
    if (kind == SCTL_APP && !strcmp(v, "auto")) v = "default";                 /* app-audio's word */
    if (a == 2) for (int i = 0; i < n && !t; i++) { if (it[i].kind == kind) t = &it[i]; }
    else t = find(kind, argv[2]);
    if (!t && kind == SCTL_APP && argv[2][0] == '/' && (!strcmp(w, "output") || !strcmp(w, "input")) && *v)
        return route_file(fd, argv[2], w, v);                                 /* app-audio: one that has not played yet */
    if (!t) { snd_printf(2, "mixer: no %s %s%s\n", argv[1], a == 3 ? argv[2] : "",
                         kind == SCTL_APP ? " (give its file, /usr/bin/..., to set one that has not played yet)" : ""); return 1; }
    if (argc == a) { show(t); return 0; }
    char *e;
    int val = (int)kstrtol(v, &e, 10), num = *v && !*e, dev = kind == SCTL_OUTPUT || kind == SCTL_INPUT;
    int what = !strcmp(w, "mute") ? SCTL_MUTE : num && !strcmp(w, "volume") ? SCTL_VOLUME : num && !strcmp(w, "balance") ? SCTL_BALANCE :
               num && !strcmp(w, "boost") ? SCTL_BOOST : 0;
    if (what == SCTL_MUTE) val = !strcmp(v, "on") ? 1 : !strcmp(v, "off") ? 0 : -2;
    if (dev && !*v) {
        what = !strcmp(w, "use") ? SCTL_USE : !strcmp(w, "default") ? SCTL_SELECT : !strcmp(w, "forget") ? SCTL_FORGET : !strcmp(w, "test") ? SCTL_TEST : 
               !strcmp(w, "up") ? SCTL_ORDER : !strcmp(w, "down") ? SCTL_ORDER : what;
        val = !strcmp(w, "up") ? -1 : !strcmp(w, "down") ? 1 : 0;
    }
    if (dev && !strcmp(w, "never")) { what = SCTL_NOAUTO; val = !strcmp(v, "on") ? 1 : !strcmp(v, "off") ? 0 : -2; }
    if (kind == SCTL_APP && (!strcmp(w, "output") || !strcmp(w, "input")) && *v) {     /* mixer app NAME output DEVICE|default */
        int dk = !strcmp(w, "output") ? SCTL_OUTPUT : SCTL_INPUT;
        struct sctl_item *d = strcmp(v, "default") ? find(dk, v) : 0;
        if (strcmp(v, "default") && !d) { snd_printf(2, "mixer: no %s %s\n", w, v); return 1; }
        what = dk == SCTL_OUTPUT ? SCTL_APP_OUT : SCTL_APP_IN;
        val = d ? (int)d->id : 0;
    }
    if (!what || val == -2) return usage();
    if ((r = sctl_put(fd, t->id, what, val)) < 0) goto bad;
    if (what == SCTL_APP_OUT && val) {                                        /* app-audio: only a USB device's output plays apart */
        const struct sctl_item *d = 0;
        for (int i = 0; i < n && !d; i++) if (it[i].id == (uint32_t)val && it[i].kind == SCTL_OUTPUT) d = &it[i];
        if (d && d->flags & SCTLF_GONE) snd_printf(2, "mixer: kept; %s is not connected, so it plays on the one in use until it is\n", d->name);
        else if (d && !(d->flags & SCTLF_IN_USE) && strncmp(d->key, "usb", 3))
            snd_printf(2, "mixer: kept; the card plays one output at a time, so it is heard on %s only while that one is in use\n", d->name);
    }
    return 0;
bad:
    snd_printf(2, "mixer: %s\n", r == -ENODEV || r == -ENOENT ? "the sound service is not running" : r == -EINVAL ? "not for this dv-sound or this device" :
               r == -EBUSY ? "it is connected" : kstrerror((int)r));
    return 1;
}

/* ---- equalizer: dv-sound's 10-band equalizer */
static const char *const eq_hz[SCTL_EQ_BANDS] = { "31 Hz", "62 Hz", "125 Hz", "250 Hz", "500 Hz", "1 kHz", "2 kHz", "4 kHz", "8 kHz", "16 kHz" };
static const char *const eq_word[SCTL_EQ_BANDS] = { "31", "62", "125", "250", "500", "1k", "2k", "4k", "8k", "16k" };
static const int eq_whole[SCTL_EQ_BANDS] = { 31, 62, 125, 250, 500, 1000, 2000, 4000, 8000, 16000 };     /* Hz */

/* "-3.5", "+6", "2.25dB": tenths of a dB (rounded); 0: not a number */
static int eq_db(const char *s, int *tenths)
{
    int neg = 0, v = 0, d = 0, frac = 0, any = 0;
    if (*s == '+' || *s == '-') neg = *s++ == '-';
    for (; *s >= '0' && *s <= '9'; s++, any = 1) { v = v * 10 + (*s - '0'); if (v > 1000) return 0; }
    if (*s == '.' || *s == ',') {
        s++;
        for (int i = 0; *s >= '0' && *s <= '9'; s++, i++, any = 1) {
            if (i == 0) frac = *s - '0';
            else if (i == 1) d = *s - '0';
        }
    }
    if (*s == 'd' || *s == 'D') s += (s[1] == 'b' || s[1] == 'B') ? 2 : 1;
    if (!any || *s) return 0;
    int t = v * 10 + frac + (d >= 5);
    *tenths = neg ? -t : t;
    return 1;
}
/* a band: 1..10, or its frequency ("31", "1k", "1000", "16 kHz" as "16k", "16khz") */
static int eq_band(const char *s)
{
    char w[16];
    size_t n = 0;
    for (; *s && n < sizeof w - 1; s++) if (*s != ' ') w[n++] = (char)k_tolower(*s);
    w[n] = 0;
    if (n > 2 && !strcmp(w + n - 2, "hz")) w[n -= 2] = 0;
    char *e;
    long v = kstrtol(w, &e, 10);
    if (*w && !*e && v >= 1 && v <= 10) return (int)v - 1;
    for (int k = 0; k < SCTL_EQ_BANDS; k++) {
        if (!strcmp(w, eq_word[k])) return k;
        if (*w && !*e && (v == eq_whole[k] || (k < 2 && v == eq_whole[k] + 1))) return k;     /* 31 (32), 62 (63), 125 ... 16000 */
    }
    return -1;
}
static void eq_put(int fd, int t)
{
    int a = t < 0 ? -t : t;
    snd_printf(fd, "%c%d.%d dB", t < 0 ? '-' : t > 0 ? '+' : ' ', a / 10, a % 10);
}
static void eq_show(const struct sctl_eq *e)
{
    snd_printf(1, "equalizer %s, %s%s", e->flags & SCTLEQF_ON ? "on" : "off", e->preset >= 0 ? "preset " : "", e->name);
    if (e->rate) snd_printf(1, " (%u Hz)", e->rate);
    snd_printf(1, "\n");
    snd_printf(1, "  preamp  ");
    eq_put(1, e->preamp);
    snd_printf(1, "\n");
    for (int k = 0; k < SCTL_EQ_BANDS; k++) {
        snd_printf(1, "  %6s  ", eq_hz[k]);
        eq_put(1, e->gain[k]);
        snd_printf(1, "\n");
    }
}
/* the words from i on, with one space between (a preset's name may have spaces); 0: longer than a name can be */
static int eq_words(char *b, size_t cap, int argc, char **argv, int i)
{
    b[0] = 0;
    for (; i < argc; i++) {
        if (b[0]) strlcat(b, " ", cap);
        strlcat(b, argv[i], cap);
    }
    if (strlen(b) < SCTL_EQ_NAME) return 1;
    snd_printf(2, "mixer: a preset's name is at most %d letters\n", SCTL_EQ_NAME - 1);
    return 0;
}
static int eq_cmd(int argc, char **argv)
{
    int fd = sctl_open();
    if (fd < 0) { snd_printf(2, "mixer: the sound service is not running\n"); return 1; }
    const char *w = argc > 2 ? argv[2] : "show";
    struct sctl_eq e;
    char name[SCTL_EQ_NAME * 2], name2[SCTL_EQ_NAME * 2];
    long r;
    memset(&e, 0, sizeof e);
    if (!strcmp(w, "show") && argc <= 3) r = sctl_eq(fd, SCTLEQ_GET, 0, 0, 0, 0, &e);
    else if ((!strcmp(w, "on") || !strcmp(w, "off")) && argc == 3) r = sctl_eq(fd, SCTLEQ_ON, 0, w[1] == 'n', 0, 0, &e);
    else if (!strcmp(w, "presets") && argc == 3) {
        if ((r = sctl_eq(fd, SCTLEQ_GET, 0, 0, 0, 0, &e)) < 0) goto bad;
        for (int i = 0; i < e.npresets; i++) {
            struct sctl_eq p;
            if (sctl_eq(fd, SCTLEQ_PRESET, i, 0, 0, 0, &p) < 0) continue;
            snd_printf(1, "%c %-24s %s\n", i == e.preset ? '*' : ' ', p.name, p.flags & SCTLEQF_BUILTIN ? "" : "(own)");
        }
        return 0;
    } else if (!strcmp(w, "preset") && argc >= 4) {
        if (!eq_words(name, sizeof name, argc, argv, 3)) return 1;
        r = sctl_eq(fd, SCTLEQ_LOAD, 0, 1, name, 0, &e);                        /* and on */
    } else if (!strcmp(w, "set") && argc == 5) {
        int k = eq_band(argv[3]), t;
        if (k < 0 || !eq_db(argv[4], &t)) return usage();
        r = sctl_eq(fd, SCTLEQ_BAND, k, t, 0, 0, &e);
    } else if (!strcmp(w, "preamp") && argc == 4) {
        int t;
        if (!eq_db(argv[3], &t)) return usage();
        r = sctl_eq(fd, SCTLEQ_PREAMP, 0, t, 0, 0, &e);
    } else if (!strcmp(w, "reset") && argc == 3) r = sctl_eq(fd, SCTLEQ_SET, 0, 0, 0, 0, &e);    /* e: all 0 */
    else if ((!strcmp(w, "save") || !strcmp(w, "delete")) && argc >= 4) {
        if (!eq_words(name, sizeof name, argc, argv, 3)) return 1;
        r = sctl_eq(fd, w[0] == 's' ? SCTLEQ_SAVE : SCTLEQ_DELETE, 0, 0, name, 0, &e);
    } else if (!strcmp(w, "rename") && argc == 5) {
        if (!eq_words(name, sizeof name, 4, argv, 3) || !eq_words(name2, sizeof name2, 5, argv, 4)) return 1;
        r = sctl_eq(fd, SCTLEQ_RENAME, 0, 0, name, name2, &e);
    } else return usage();
    if (r < 0) goto bad;
    eq_show(&e);
    return 0;
bad:
    if (r == -ENOSPC) { snd_printf(2, "mixer: %d own presets already: delete one first\n", SCTL_EQ_OWN); return 1; }
    snd_printf(2, "mixer: %s\n", r == -ENOTTY ? "this dv-sound has no equalizer (an older one)" :
               r == -ENODEV ? "the sound service is not running" : r == -ENOENT ? "no such preset" :
               r == -EPERM ? "a built-in preset cannot be changed, deleted or renamed" : r == -EEXIST ? "there is a preset of that name" :
               r == -EINVAL ? "not a value the equalizer takes (bands -12..+12 dB; a name of 1..31 letters, not a built-in one's)" :
               kstrerror((int)r));
    return 1;
}

int main(int argc, char **argv)
{
    struct sndhw_info in;
    if (argc == 2 && (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help"))) {
        put(1, USAGE);
        put(1,        "Without arguments, print the sound device, output, volume and mute state.\n"
                      "startup on|off: the chime when the desktop appears.  events on|off: the event sounds at all;\n"
                      "sounds: their volume.  list: every output, input and program with sound.\n"
                      "devices: the outputs and inputs in their order, also those not connected; the first is the default.\n"
                      "default: make one the default (kept).  use: for now, until a device comes or goes.  up, down: its place\n"
                      "in the order.  never on: not used by itself while another one is there.  test: a short sound on it.\n"
                      "app NAME output|input DEVICE: the output it is heard on and the input it records from, beside the ones\n"
                      "in use (another output of a USB headset, an input on another device; else the one in use meanwhile);\n"
                      "default (or auto): the ones in use.  switchnew: a device plugged in for the first time becomes the default.\n"
                      "eq: the 10-band equalizer on everything played (31 Hz .. 16 kHz, -12..+12 dB, a preamp): preset NAME\n"
                      "loads one and turns it on; set BAND DB (BAND 1-10 or 31, 62, 125 ... 1k ... 16k; DB like -3.5); reset: flat;\n"
                      "save NAME keeps the setting as an own preset (quote a name with spaces).\n");
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "eq")) return eq_cmd(argc, argv);
    if (argc > 1)
        for (const char *const *k = (const char *const[]){ "list", "devices", "default", "switchnew", "levels", "reset", "app", "output", "input", "sounds", 0 }; *k; k++)
            if (!strcmp(argv[1], *k)) return control(argc, argv);
    int fd = dv_open(SNDHW_DEV, 2 | DV_O_CLOEXEC, 0);
    long r = fd < 0 ? fd : (memset(&in, 0, sizeof in), snd_ioctl(fd, HWIO_INFO, (long)&in));
    if (r < 0) {
        snd_printf(2, "mixer: %s: %s\n", SNDHW_DEV, kstrerror((int)r));
        return 1;
    }
    if (argc == 1 || (argc == 2 && !strcmp(argv[1], "status"))) {
        snd_printf(1, "%s\n", in.status);
        return 0;
    }
    if (argc != 3)
        return usage();
    char *e;
    long n = kstrtol(argv[2], &e, 10);
    int on = !strcmp(argv[2], "on") ? 1 : !strcmp(argv[2], "off") ? 0 : -1;
    struct snd_set s = { 0, on };
    if (!strcmp(argv[1], "volume") && !*e && *argv[2] && n >= 0 && n <= 100) {
        s.what = SNDS_VOLUME;
        s.value = (int)n;
    } else if (on >= 0 && !strcmp(argv[1], "mute"))
        s.what = SNDS_MUTE;
    else if (on >= 0 && !strcmp(argv[1], "events"))
        s.what = SNDS_EVENTS;
    else if (on >= 0 && !strcmp(argv[1], "startup"))
        s.what = SNDS_STARTUP;
    else
        return usage();
    r = snd_ioctl(fd, HWIO_SET, (long)&s);
    if (r < 0) {
        snd_printf(2, "mixer: %s\n", kstrerror((int)r));
        return 1;
    }
    memset(&in, 0, sizeof in);
    if (snd_ioctl(fd, HWIO_INFO, (long)&in) == 0 && !in.mixer)
        snd_conf_save(in.volume, in.muted, in.events, in.startup);
    return 0;
}
