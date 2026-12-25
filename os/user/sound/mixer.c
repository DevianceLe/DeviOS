/* mixer.c -- the `mixer` command, a ring-3
 * program since stage 7 (it was kernel/addons/sound/sound.c's).  it talks
 * to the kernel's /dev/snd/dvhw, which holds the settings, so it works with
 * dv-sound stopped too; dv-sound applies them and saves sound.conf (when it
 * is not running, mixer saves them itself).
 *
 *   mixer [status | volume 0-100 | mute on|off | events on|off | startup on|off]
 *   mixer list | app|output|input NAME [volume|mute|balance|boost|use VALUE] | output|input auto | events volume N ... | reset
 *         (every program's volume, the outputs and inputs, through dv-sound's /dev/snd/dvctl) */
#include "snd.h"
#include "sndctl.h"
#include "klib.h"
#include "dvsys.h"

#define USAGE "usage: mixer [status | volume 0-100 | mute on|off | events on|off | startup on|off]\n" \
              "       mixer list | reset | levels\n" \
              "       mixer app|output|input NAME [volume 0-100 | mute on|off | balance -100..100 | boost 0-100 | use]\n" \
              "       mixer sounds [volume 0-100 | mute on|off]\n" \
              "       mixer output|input auto\n"
static int usage(void)
{
    snd_printf(2, "%s", USAGE);
    return 2;
}

/* ---- /dev/snd/dvctl */
static const char *base(const char *p)
{
    const char *b = p;
    for (; *p; p++) if (*p == '/' && p[1]) b = p + 1;
    return b;
}

static const char *const kinds[5] = { "?", "output", "input", "app", "sounds" };
static void show(const struct sctl_item *t)
{
    snd_printf(1, "%-7s %-24s %3d%%%s", kinds[t->kind], t->kind == SCTL_APP ? base(t->key) : t->key, t->volume, t->muted ? " muted" : "");
    if (t->balance) snd_printf(1, " balance %d", t->balance);
    if (t->flags & SCTLF_BOOST) snd_printf(1, " boost %d", t->boost);
    if (t->flags & SCTLF_IN_USE) snd_printf(1, t->flags & SCTLF_CHOSEN ? " in use (chosen)" : " in use");
    if (t->flags & SCTLF_JACK) snd_printf(1, t->flags & SCTLF_PLUGGED ? " plugged" : " nothing plugged");
    if (t->flags & SCTLF_PLAYS) snd_printf(1, " plays");
    if (t->flags & SCTLF_RECORDS) snd_printf(1, " records");
    snd_printf(1, "\n");
}

static int control(int argc, char **argv)
{
    static struct sctl_item it[128];
    int kind = 0, fd = sctl_open(), n = fd < 0 ? fd : sctl_get_items(fd, it, 128);
    long r = n;
    if (n < 0) goto bad;
    if (!strcmp(argv[1], "list")) {
        for (int i = 0; i < n; i++) show(&it[i]);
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
    for (int k = 1; k < 5; k++) if (!strcmp(argv[1], kinds[k])) kind = k;
    int a = kind == SCTL_EVENTS ? 2 : 3;               /* where the action stands */
    if (argc < a) return usage();
    if (a == 3 && (kind == SCTL_OUTPUT || kind == SCTL_INPUT) && !strcmp(argv[2], "auto")) {
        if ((r = sctl_put(fd, 0, SCTL_SELECT, kind)) < 0) goto bad;
        return 0;
    }
    struct sctl_item *t = 0;
    for (int i = 0; i < n && !t; i++)
        if (it[i].kind == kind && (a == 2 || !strcmp(argv[2], it[i].key) || !strcmp(argv[2], base(it[i].key)) || !strcasecmp(argv[2], it[i].name))) t = &it[i];
    if (!t) { snd_printf(2, "mixer: no %s %s\n", argv[1], a == 3 ? argv[2] : ""); return 1; }
    if (argc == a) { show(t); return 0; }
    const char *w = argv[a], *v = argc > a + 1 ? argv[a + 1] : "";
    char *e;
    int val = (int)kstrtol(v, &e, 10), num = *v && !*e;
    int what = !strcmp(w, "use") && !*v ? SCTL_SELECT : !strcmp(w, "mute") ? SCTL_MUTE : !num ? 0 : !strcmp(w, "volume") ? SCTL_VOLUME :
               !strcmp(w, "balance") ? SCTL_BALANCE : !strcmp(w, "boost") ? SCTL_BOOST : 0;
    if (what == SCTL_MUTE) val = !strcmp(v, "on") ? 1 : !strcmp(v, "off") ? 0 : -2;
    if (!what || val == -2) return usage();
    if ((r = sctl_put(fd, t->id, what, val)) < 0) goto bad;
    return 0;
bad:
    snd_printf(2, "mixer: %s\n", r == -ENODEV || r == -ENOENT ? "the sound service is not running" : kstrerror((int)r));
    return 1;
}

int main(int argc, char **argv)
{
    struct sndhw_info in;
    if (argc == 2 && (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help"))) {
        snd_printf(1, "%s"
                      "Without arguments, print the sound device, output, volume and mute state.\n"
                      "startup on|off: the chime when the desktop appears.  events on|off: the event sounds at all;\n"
                      "sounds: their volume.  list: every output, input and program with sound.\n", USAGE);
        return 0;
    }
    if (argc > 1)
        for (const char *const *k = (const char *const[]){ "list", "levels", "reset", "app", "output", "input", "sounds", 0 }; *k; k++)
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
