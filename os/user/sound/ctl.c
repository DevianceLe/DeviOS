/* ctl.c -- dv-sound's volumes and /dev/snd/dvctl (user/include/sndctl.h, docs/sound-control.md).
 *
 * PROGRAMS.  A stream belongs to a struct prog, found by the file its process runs (/proc/PID/exe), so every
 * process and restart of a program has one volume.  Java and Python programs go by the installed app that
 * started them.  Their names and icons come from /usr/share/applications.  Reading those files can hold the
 * mixer for longer than a program's buffer lasts, so another process does it (`dv-sound names`) and leaves one
 * small file, NAMES; dv-sound reads that at its start and when the other process has written it anew.
 * OUTPUTS.  The driver's /dev/snd/dvout says which there are and which is in use (looked at every 50 ms); usbfix: sound.ko's
 * /dev/snd/dvdev adds the USB ones and says which plays.  sounddevs: each is a device of devs.c with a key that stays, the
 * default and the order there; this file makes the one ds_pick says play.  Each keeps its own volume, mute and balance;
 * the kernel holds the values of the one in use (the volume keys).  An output without good saved values takes over those
 * of the one before: it never starts louder.  A program can be set to an output and an input of its own (out,
 * in): its recordings come from that input (cap.c); its sound plays apart on its output where sound.ko can (app-audio: another
 * output of a USB device, a side ring; docs/sound-routes.md), else on the one in use.
 * KEPT in /etc/devios/mixer.conf, 1.5 s after the last change (with the equalizer's lines: eqctl.c).
 * The log gets a program's file name only. */
#include "snd.h"
#include "sound.h"
#include "sndctl.h"
#include "dvs.h"
#include "klib.h"
#include "vfs.h"
#include "debug.h"
#include "clock.h"
#include "dvsys.h"
#include "fence.h"

#ifndef MIXER_CONF                   /* app-audio: a test points these elsewhere */
#define MIXER_CONF  "/etc/devios/mixer.conf"
#define APPS_DIR    "/usr/share/applications"
#define NAMES       "/etc/devios/mixer.names"
#define DVOUT       "/dev/snd/dvout"
#endif
#define SAVE_MS     1500
#define GONE_MS     30000            /* a program without a stream stays in the list this long */
#define NPROG       96
#define NDESK       128

static uint32_t rev = 1;
static uint64_t save_at;
static void changed(int save) { rev++; if (save) save_at = clock_ms() + SAVE_MS; }
void ctl_changed(void) { rev++; }

/* never 0 */
static uint32_t id_of(int kind, const char *key)
{
    uint32_t h = 2166136261u ^ (uint32_t)kind;
    for (; *key; key++) h = (h ^ (uint8_t)*key) * 16777619u;
    return h ? h : 1;
}
uint32_t ctl_id(int kind, const char *key) { return id_of(kind, key); }

static const char *base(const char *p)
{
    const char *b = p;
    for (; *p; p++) if (*p == '/' && p[1]) b = p + 1;
    return b;
}

/* ================================================================ the installed apps: names and icons */
static struct { char exe[80], name[48], icon[32]; } desk[NDESK];
static int ndesk;
static long scan_pid;                        /* the process that looks */
static uint64_t scan_next;                   /* when a new look is allowed */
static int scan_want = 1;

static void desk_file(const char *file)
{
    char path[320], *d = 0;
    size_t n = 0;
    ksnprintf(path, sizeof path, APPS_DIR "/%s", file);
    if (vfs_read_all(path, (void **)&d, &n, 32768) < 0) return;
    char exe[80] = "", name[48] = "", icon[32] = "";
    int in = 0;
    for (char *l = d; l && *l; ) {
        char *nl = strchr(l, '\n');
        if (nl) *nl++ = 0;
        if (*l == '[') in = !strncmp(l, "[Desktop Entry]", 15);
        else if (in && !strncmp(l, "Name=", 5)) strlcpy(name, l + 5, sizeof name);
        else if (in && !strncmp(l, "Icon=", 5)) strlcpy(icon, l + 5, sizeof icon);
        else if (in && !strncmp(l, "Exec=", 5)) {
            char *e = l + 5;
            size_t k = 0;
            while (e[k] && e[k] != ' ' && k < sizeof exe - 1) { exe[k] = e[k]; k++; }
            exe[k] = 0;
        }
        l = nl;
    }
    kmfree(d);
    if (!exe[0] || !name[0]) return;
    int i = 0;
    while (i < ndesk && (strcmp(desk[i].exe, exe) || strcmp(desk[i].name, name))) i++;
    if (i == NDESK) return;
    if (!icon[0]) {                          /* the app's id, as the Start menu does */
        strlcpy(icon, file, sizeof icon);
        char *dot = strstr(icon, ".desktop");
        if (dot) *dot = 0;
    }
    strlcpy(desk[i].exe, exe, sizeof desk[i].exe);
    strlcpy(desk[i].name, name, sizeof desk[i].name);
    strlcpy(desk[i].icon, icon, sizeof desk[i].icon);
    if (i == ndesk) ndesk++;
}

/* `dv-sound names`: read them all, write NAMES */
int ctl_names_main(void)
{
    static char b[NDESK * 168];
    struct vfs_dirent e;
    size_t n = 0;
    vfs_file *d = vfs_open(APPS_DIR, O_RDONLY, 0, 0);
    if (!d) return 1;
    while (vfs_readdir(d, &e) > 0) if (strstr(e.name, ".desktop")) desk_file(e.name);
    vfs_close(d);
    for (int i = 0; i < ndesk; i++) n += (size_t)ksnprintf(b + n, sizeof b - n, "%s\t%s\t%s\n", desk[i].exe, desk[i].name, desk[i].icon);
    return vfs_write_all(NAMES ".new", b, n) < 0 || dv_rename(NAMES ".new", NAMES) < 0;
}

static void names_load(void)
{
    char *d = 0;
    size_t n = 0;
    if (vfs_read_all(NAMES, (void **)&d, &n, NDESK * 168) < 0) return;
    ndesk = 0;
    for (char *l = d; l && *l && ndesk < NDESK; ) {
        char *nl = strchr(l, '\n'), *t1 = strchr(l, '\t'), *t2 = t1 ? strchr(t1 + 1, '\t') : 0;
        if (!nl) break;
        *nl = 0;
        if (t2 && t2 < nl) {
            *t1 = *t2 = 0;
            strlcpy(desk[ndesk].exe, l, sizeof desk[0].exe);
            strlcpy(desk[ndesk].name, t1 + 1, sizeof desk[0].name);
            strlcpy(desk[ndesk++].icon, t2 + 1, sizeof desk[0].icon);
        }
        l = nl + 1;
    }
    kmfree(d);
}

static void names_start(void)
{
    static char *const av[] = { (char *)"/usr/bin/dv-sound", (char *)"names", 0 };
    long pid = dv_syscall(57, 0, 0, 0, 0, 0, 0);                               /* fork */
    if (pid == 0) {
        dv_syscall(59, (long)av[0], (long)av, (long)dv_environ, 0, 0, 0);      /* execve */
        dv_exit_group(127);
    }
    if (pid > 0) scan_pid = pid;
}

/* the app a program file belongs to: the same file, the same file name, or a file in the app's own folder */
static int desk_find(const char *exe)
{
    for (int i = 0; i < ndesk; i++) if (!strcmp(desk[i].exe, exe)) return i;
    for (int i = 0; i < ndesk; i++) if (!strcmp(base(desk[i].exe), base(exe))) return i;
    size_t dir = (size_t)(base(exe) - exe);
    if (dir < 2 || !strncmp(exe, "/usr/bin/", dir) || !strncmp(exe, "/bin/", dir) || !strncmp(exe, "/usr/sbin/", dir) ||
        !strncmp(exe, "/usr/local/bin/", dir)) return -1;
    for (int i = 0; i < ndesk; i++)
        if ((size_t)(base(desk[i].exe) - desk[i].exe) == dir && !strncmp(desk[i].exe, exe, dir)) return i;
    return -1;
}

/* ================================================================ programs */
static struct prog progs[NPROG];
static uint32_t use_no;
static struct prog evprog = { .used = 1, .volume = 100, .name = "Event sounds", .key = "events", .g = { 0, G_ONE, G_ONE } };
struct prog *ctl_events(void) { return &evprog; }

static int32_t prog_gain(const struct prog *p) { return p->muted ? 0 : (int32_t)(snd_cubic_q16(p->volume) >> 2); }

static void prog_label(struct prog *p)
{
    int d = desk_find(p->key);
    char nm[48], ic[32];
    strlcpy(nm, d >= 0 ? desk[d].name : base(p->key), sizeof nm);
    strlcpy(ic, d >= 0 ? desk[d].icon : "", sizeof ic);
    if (!strcmp(nm, p->name) && !strcmp(ic, p->icon)) return;
    strlcpy(p->name, nm, sizeof p->name);
    strlcpy(p->icon, ic, sizeof p->icon);
    if (p->opens) changed(0);
}

/* the program with this key; new if need be (the longest unused one goes, one at 100 % first) */
static struct prog *prog_get(const char *key)
{
    struct prog *o = 0;
    for (int i = 0; i < NPROG; i++) if (progs[i].used && !strcmp(progs[i].key, key)) return &progs[i];
    for (int i = 0; i < NPROG && !o; i++) if (!progs[i].used) o = &progs[i];
    for (int pass = 0; pass < 2 && !o; pass++)
        for (int i = 0; i < NPROG; i++) {
            struct prog *p = &progs[i];
            if (p->opens || mx_uses(&p->g) || (!pass && (p->volume != 100 || p->muted || p->out[0] || p->in[0]))) continue;
            if (!o || p->use < o->use) o = p;
        }
    if (!o) return 0;
    memset(o, 0, sizeof *o);
    o->used = 1;
    o->volume = 100;
    o->g.from = o->g.to = G_ONE;
    strlcpy(o->key, key, sizeof o->key);
    o->id = id_of(SCTL_APP, key);
    prog_label(o);
    return o;
}

static int exe_of(int pid, char *b, size_t cap)
{
    char p[40];
    ksnprintf(p, sizeof p, "/proc/%d/exe", pid);
    long n = dv_syscall(89, (long)p, (long)b, (long)cap - 1, 0, 0, 0);      /* readlink */
    if (n <= 0 || n >= (long)cap) return -1;
    b[n] = 0;
    return b[0] == '/' ? 0 : -1;
}

static int small_file(const char *path, char *b, size_t cap)
{
    int fd = dv_open(path, DV_O_CLOEXEC, 0);
    if (fd < 0) return -1;
    long n = dv_read(fd, b, cap - 1);
    dv_close(fd);
    if (n <= 0) return -1;
    b[n] = 0;
    return (int)n;
}

/* a root process outside the fence (real and effective uid 0): netaudio's tap is only for such a one (it hears everything) */
int ctl_root(int pid)
{
    char p[40], b[1024];
    if (pid <= 0) return 0;
    ksnprintf(p, sizeof p, "/proc/%d/status", pid);
    if (small_file(p, b, sizeof b) < 0) return 0;
    char *u = strstr(b, "\nUid:");
    if (!u) return 0;
    char *s = u + 5;
    for (int k = 0; k < 2; k++) {                                             /* real, effective */
        while (*s == ' ' || *s == '\t') s++;
        if (*s != '0' || (s[1] != ' ' && s[1] != '\t')) return 0;
        s++;
    }
    long in = dv_fence(DVF_WHO, pid);
    return in == 0 || in == -EINVAL;                                          /* -EINVAL: an older linux.ko, no fence */
}

static int parent_of(int pid)
{
    char p[40], b[256];
    ksnprintf(p, sizeof p, "/proc/%d/stat", pid);
    if (small_file(p, b, sizeof b) < 0) return 0;
    char *e = 0;
    for (char *s = b; *s; s++) if (*s == ')') e = s;                         /* "pid (name) S ppid" */
    return e && e[1] && e[2] ? (int)kstrtol(e + 3, 0, 10) : 0;
}

struct prog *ctl_prog(int pid)
{
    char exe[256];
    if (exe_of(pid, exe, sizeof exe) < 0) {                                   /* started before linux.ko kept it */
        char p[40];
        ksnprintf(p, sizeof p, "/proc/%d/comm", pid);
        if (small_file(p, exe, sizeof exe) < 0) strlcpy(exe, "program", sizeof exe);
        char *nl = strchr(exe, '\n');
        if (nl) *nl = 0;
    }
    long in = dv_fence(DVF_WHO, pid);                                         /* behind the fence it can call its files as it likes: a package's own (Discord) goes by its starter */
    char se[64];
    if (in > 0 && exe_of((int)in, se, sizeof se) == 0 && !strncmp(se, "/usr/bin/dv-", 12)) strlcpy(exe, se, sizeof exe);
    const char *b = base(exe);
    if (!strncmp(b, "java", 4) || !strncmp(b, "python", 6))
        for (int k = 0, q = parent_of(pid); k < 4 && q > 1; k++, q = parent_of(q)) {
            char pe[256];
            if (exe_of(q, pe, sizeof pe) < 0) break;
            int d = desk_find(pe);
            if (d >= 0 && strcmp(base(pe), "dv-term")) { strlcpy(exe, pe, sizeof exe); break; }
        }
    if (strlen(exe) >= sizeof progs[0].key) memmove(exe, exe + strlen(exe) - (sizeof progs[0].key - 1), sizeof progs[0].key);
    struct prog *p = prog_get(exe);
    if (!p) return 0;
    if (desk_find(p->key) < 0) scan_want = 1;                                 /* installed since the last look? */
    return p;
}

void ctl_opened(struct prog *p, int pid)
{
    if (!p) return;
    p->opens++;
    p->pid = pid;
    p->use = ++use_no;
    if (p->out[0] && p->opens == 1) mx_routes_changed();                       /* app-audio: its side ring, before its first stream */
    changed(0);
}

void ctl_closed(struct prog *p)
{
    if (!p) return;
    if (p->opens > 0) p->opens--;
    if (p->out[0] && !p->opens) mx_routes_changed();                           /* app-audio: its side may stop */
    p->gone_ms = clock_ms();
    changed(0);
}

void ctl_record(struct prog *p, int on)
{
    if (!p) return;
    p->recs += on ? 1 : p->recs > 0 ? -1 : 0;
    changed(0);
}

static int prog_listed(const struct prog *p, uint64_t now) { return p->used && (p->opens || (p->gone_ms && now - p->gone_ms < GONE_MS)); }

static void prog_set(struct prog *p, int volume, int muted)
{
    if (p->volume == volume && p->muted == muted) return;
    p->volume = volume;
    p->muted = muted;
    mx_gain(&p->g, prog_gain(p));
    changed(1);
}

/* ================================================================ outputs */
/* sounddevs: every output is a device of devs.c: the card's from snd-hda's /dev/snd/dvout ("speaker", "headphones",
 * "line"), each USB one from sound.ko's /dev/snd/dvdev ("usb.<its name>").  ds_pick says which one plays: a USB one is
 * picked in dvdev ("k<slot>", kept over plugs, on a sound.ko that knows it; else "<slot>"), the card by its slot there,
 * and inside the card the jack decides (dvout "0") unless one of its outputs was chosen by hand and no jack has changed
 * since (dvout "<n>").  The kernel holds the volume of the one in use (the keys); each device keeps its own here. */
#ifndef DVDEV                            /* a test points it elsewhere: it writes the picks */
#define DVDEV   "/dev/snd/dvdev"
#endif
#define NUSB    4
#define HW_USB  16                       /* a USB output's hw: HW_USB + its dvdev slot; the card's: 1..3 */
static const char *const card_key[4] = { "", "speaker", "headphones", "line" };
static const char *const card_name[4] = { "", "Speaker", "Headphones", "Line out" };
static int cur = -1;                     /* ds_dev[DS_OUT] index in use, -1 none */
static int out_fd = -1, dev_fd = -1, dev_keep, card_slot = -1;
static int o_want, o_sense = -1, o_plugged = -1;
static int card_hold;                    /* the card's output chosen by hand (1..3) until a jack changes; 0: by its jacks */
static uint64_t out_next, pick_next;
static int pick_tries;                   /* picks that did not take (a driver that cannot stop): each waits twice as long, up to 32 s */
static struct { int at, ms; int back; } otest = { -1, 0, -1 };    /* SCTL_TEST: the output used for it, until when, the one before */
static uint64_t otest_until;

int ctl_balance(void) { return cur >= 0 ? ds_dev[DS_OUT][cur].balance : 0; }
void ctl_save(void) { changed(1); }

static int num_after(const char *s, const char *w)
{
    const char *p = strstr(s, w);
    return p ? (int)kstrtol(p + strlen(w), 0, 10) : 0;
}

/* the output n is in use now */
static void out_switch(int n)
{
    int o = cur;
    cur = n;
    if (n < 0) { changed(0); return; }
    struct sdev *d = &ds_dev[DS_OUT][n];
    if (!d->known) {                                                          /* never seen: as loud as the one before */
        d->known = 1;
        dvs_master(&d->volume, &d->muted);
        d->balance = 0;
    }
    if (o < 0 && d->hw >= HW_USB)   /* bootsettle: the USB device was there before dv-sound (it starts with the desktop, after the boot settled) */
        klog(KLOG_INFO, "dv-sound: output %s from the start (the USB device plays already), volume %d%%%s", d->key, d->volume, d->muted ? " (muted)" : "");
    else klog(KLOG_INFO, "dv-sound: output %s -> %s, volume %d%%%s", o >= 0 ? ds_dev[DS_OUT][o].key : "none", d->key, d->volume, d->muted ? " (muted)" : "");
    mx_routes_changed();            /* app-audio: a program's own output may be this one now, or no longer */
    dvs_master_set(d->volume, d->muted);
    changed(1);
}

/* /dev/snd/dvdev: the slots of the USB outputs (highest prio first) with their labels, the card's; the slot playing, the one
 * picked (-1) */
static int usb_slot[NUSB], nusb;
static char usb_label[NUSB][48];
static void dev_look(int *now, int *pick)
{
    char b[512];
    int uprio[NUSB];
    *now = *pick = -1;
    nusb = 0;
    card_slot = -1;
    if (dev_fd < 0) dev_fd = dv_open(DVDEV, 2 | DV_O_CLOEXEC, 0);
    long n = dev_fd >= 0 ? dv_syscall(17, dev_fd, (long)b, sizeof b - 1, 0, 0, 0) : -1;     /* pread */
    if (n <= 0) {
        if (dev_fd >= 0) { dv_close(dev_fd); dev_fd = -1; }                     /* sound.ko changed, or an older one */
        return;
    }
    b[n] = 0;
    char *e;
    const char *p = strstr(b, "now ");
    if (p) *now = (int)kstrtol(p + 4, 0, 10);
    p = strstr(b, "pick ");
    if (p) *pick = (int)kstrtol(p + 5, 0, 10);
    dev_keep = strstr(b, " keep ") != 0;                                       /* a sound.ko that keeps a pick over plugs */
    for (char *l = strchr(b, '\n'); l && l[1]; l = strchr(l + 1, '\n')) {
        int slot = (int)kstrtol(l + 1, &e, 10);
        if (e == l + 1) continue;
        int prio = (int)kstrtol(e, &e, 10);
        if (prio > 0 && nusb < NUSB) {
            int j = nusb++;
            while (j > 0 && uprio[j - 1] < prio) {                             /* by prio, the highest first */
                usb_slot[j] = usb_slot[j - 1]; uprio[j] = uprio[j - 1];
                memcpy(usb_label[j], usb_label[j - 1], sizeof usb_label[0]);
                j--;
            }
            usb_slot[j] = slot;
            uprio[j] = prio;
            const char *bar = strchr(e, '|'), *nl = strchr(e, '\n');
            size_t k = bar && (!nl || bar < nl) ? (size_t)((nl ? nl : bar + strlen(bar)) - bar - 1) : 0;
            if (k >= sizeof usb_label[0]) k = sizeof usb_label[0] - 1;
            memcpy(usb_label[j], bar ? bar + 1 : "", k);
            usb_label[j][k] = 0;
        } else if (prio <= 0 && card_slot < 0) card_slot = slot;
    }
    static int was[NUSB + 2];                                                  /* app-audio: the routes' slots moved */
    int is[NUSB + 2] = { nusb, card_slot };
    for (int j = 0; j < nusb; j++) is[2 + j] = usb_slot[j];
    if (memcmp(is, was, sizeof is)) { memcpy(was, is, sizeof is); mx_routes_changed(); }
}

static struct sdev *out_hw(int hw)
{
    for (int i = 0; i < DS_N; i++) if (ds_dev[DS_OUT][i].used && ds_dev[DS_OUT][i].present && ds_dev[DS_OUT][i].hw == hw) return &ds_dev[DS_OUT][i];
    return 0;
}

/* ---- a program's own output (app-audio's routes, docs/sound-routes.md; sounddevs' "set to").  sound.ko's slot an output
 * that is there plays on: a USB one its own, the card's all the card's (they play only as the one in use) */
static int out_slot_of(const struct sdev *d)
{
    if (!d || !d->present) return -1;
    return d->hw >= HW_USB ? d->hw - HW_USB : d->hw >= 1 && d->hw <= 3 ? card_slot : -1;
}
/* the slot an output's streams go to when it plays apart; -1: the one in use (none, not there, or it is the one in use) */
int ctl_dev_route(const char *key)
{
    struct sdev *d = key && *key ? ds_find(DS_OUT, key) : 0;
    if (!d || !d->present || ds_index(DS_OUT, d) == cur) return -1;
    return out_slot_of(d);
}
static int route_slot(const struct prog *p) { return ctl_dev_route(p->out); }

/* the volume, mute and balance an output plays apart with: its own, else the one in use's */
static int dev_values(const struct sdev *d, int *volume, int *muted, int *balance)
{
    const struct sdev *c = cur >= 0 ? &ds_dev[DS_OUT][cur] : 0;
    *volume = d->known ? d->volume : c ? c->volume : 100;
    *muted = d->known ? d->muted : c ? c->muted : 0;
    *balance = d->known ? d->balance : 0;
    return 1;
}
int ctl_dev_values(const char *key, int *volume, int *muted, int *balance)
{
    struct sdev *d = key && *key ? ds_find(DS_OUT, key) : 0;
    return d ? dev_values(d, volume, muted, balance) : 0;
}

int ctl_route(const struct gramp *g)
{
    for (int i = 0; i < NPROG; i++) if (progs[i].used && &progs[i].g == g) return route_slot(&progs[i]);
    return -1;
}

/* a program that has sound open is set to the output on slot k: 1 and that output's volume, mute and balance (a side ring
 * plays only while one does: nothing to mix for one that is not running) */
int ctl_side_want(int k, int *volume, int *muted, int *balance)
{
    struct sdev *d = 0;
    for (int i = 0; i < NPROG && !d; i++)
        if (progs[i].used && progs[i].opens && progs[i].out[0] && route_slot(&progs[i]) == k) d = ds_find(DS_OUT, progs[i].out);
    return d ? dev_values(d, volume, muted, balance) : 0;
}

/* app-audio's keys in an older mixer.conf ("usb", "usb2", "usb3": its USB outputs by prio; "in103": a USB input by its
 * interface): the key of the device that has it, once that is there */
static void routes_alias(void)
{
    static const char *const ok[3] = { "usb", "usb2", "usb3" };
    for (int i = 0; i < NPROG; i++) {
        struct prog *p = &progs[i];
        if (!p->used || (!p->out[0] && !p->in[0])) continue;
        if (p->out[0] && !ds_find(DS_OUT, p->out))
            for (int j = 0; j < 3 && j < nusb; j++) {
                struct sdev *d = out_hw(HW_USB + usb_slot[j]);
                if (strcmp(p->out, ok[j]) || !d) continue;
                klog(KLOG_INFO, "dv-sound: %s: its output %s is %s", base(p->key), p->out, d->key);
                strlcpy(p->out, d->key, sizeof p->out);
                mx_routes_changed();
                changed(1);
            }
        char key[DS_KEY];
        if (p->in[0] && !ds_find(DS_IN, p->in) && cap_alias(p->in, key, sizeof key)) {
            klog(KLOG_INFO, "dv-sound: %s: its input %s is %s", base(p->key), p->in, key);
            strlcpy(p->in, key, sizeof p->in);
            cap_kick();
            changed(1);
        }
    }
}

static int dev_write(char c, int slot)
{
    char b[2] = { c, (char)('0' + slot) };
    int k = c ? 1 : 0;
    long r = dev_fd < 0 ? -ENODEV : dv_syscall(18, dev_fd, (long)(b + 1 - k), (long)(1 + k), 0, 0, 0);    /* pwrite: "k3" or "3" */
    return r < 0 ? (int)r : 0;
}

/* make the device ds_pick says play */
static void out_apply(int dnow, int dpick)
{
    int p = ds_pick(DS_OUT);
    if (otest.at >= 0) p = otest.at;
    if (p < 0) return;
    struct sdev *d = &ds_dev[DS_OUT][p];
    uint64_t t = clock_ms();
    int slot = d->hw >= HW_USB ? d->hw - HW_USB : card_slot;
    /* sound.ko: a pick that holds over plugs where it can (then also for the card alone: a headset that comes does not play
     * before we say so), else only when several are there */
    if (dnow == slot) pick_tries = 0;
    if (slot >= 0 && dev_fd >= 0 && (dpick != slot || dnow != slot) && (dev_keep || nusb) && t >= pick_next) {
        pick_next = t + (1000ull << KMIN(pick_tries, 5));
        if (dnow != slot) pick_tries++;
        dev_write(dev_keep ? 'k' : 0, slot);
    }
    if (d->hw >= 1 && d->hw <= 3 && out_fd >= 0) {                            /* inside the card */
        int w = card_hold >= 1 && card_hold <= 3 ? card_hold : 0;
        if (w != o_want) {
            char c = (char)('0' + w);
            dv_syscall(18, out_fd, (long)&c, 1, 0, 0, 0);                      /* pwrite */
            o_want = w;
        }
    }
}

static void out_look(int fallback)
{
    char b[96];
    char key[DS_KEY];
    int dnow, dpick;
    int now = 0, have = 0, want = 0, sense = 0, plugged = 0;
    dev_look(&dnow, &dpick);
    if (out_fd < 0) out_fd = dv_open(DVOUT, 2 | DV_O_CLOEXEC, 0);
    long n = out_fd >= 0 ? dv_syscall(17, out_fd, (long)b, sizeof b - 1, 0, 0, 0) : -1;     /* pread */
    if (n > 0) {
        b[n] = 0;
        now = num_after(b, "now ");
        want = num_after(b, "want ");
        have = num_after(b, "have ");
        sense = num_after(b, "sense ");
        plugged = num_after(b, "plugged ");
    } else {
        if (out_fd >= 0) { dv_close(out_fd); out_fd = -1; }                    /* the add-on was changed, or is an older one */
        if (cur >= 0 && !fallback && !nusb) return;                            /* it will be back */
        now = fallback;
        have = fallback ? 1 << fallback : 0;
        want = o_want;
    }
    if (o_sense >= 0 && (sense != o_sense || plugged != o_plugged) && card_hold) {
        card_hold = 0;                                                        /* a jack changed: the card by its jacks again */
        klog(KLOG_INFO, "dv-sound: a jack changed: the card chooses by itself again");
    }
    if (sense != o_sense || plugged != o_plugged || want != o_want) changed(0);
    o_sense = sense; o_plugged = plugged; o_want = want;
    ds_scan_begin(DS_OUT);
    for (int i = 1; i <= 3; i++) if (have & 1 << i) ds_seen(DS_OUT, card_key[i], card_name[i], i, 1);
    for (int j = 0; j < nusb; j++) {
        ds_usb_key(key, sizeof key, usb_label[j]);
        struct sdev *d = ds_seen(DS_OUT, key, usb_label[j][0] ? usb_label[j] : "USB output", HW_USB + usb_slot[j], 0);
        if (d && d->fresh) { d->fresh = 0; klog(KLOG_INFO, "dv-sound: a new output, %s%s", d->key, d->rank ? "" : ": the default now"); }
    }
    if (ds_scan_end(DS_OUT)) { changed(1); pick_next = 0; pick_tries = 0; mx_routes_changed(); }
    routes_alias();
    if (otest.at >= 0 && !ds_dev[DS_OUT][otest.at].present) otest.at = -1;
    out_apply(dnow, dpick);
    struct sdev *pl = dnow >= 0 && dnow != card_slot ? out_hw(HW_USB + dnow) : now >= 1 && now <= 3 ? out_hw(now) : 0;
    int pi = ds_index(DS_OUT, pl);
    if (cur >= 0 && !ds_dev[DS_OUT][cur].used) cur = -1;                      /* forgotten meanwhile */
    if (pl && pi != cur) out_switch(pi);
}

/* the kernel's volume or mute changed (the keys, the tray, Settings) */
void ctl_master(int volume, int muted)
{
    if (cur < 0) return;
    struct sdev *d = &ds_dev[DS_OUT][cur];
    if (d->volume == volume && d->muted == muted) return;
    d->volume = volume;
    d->muted = muted;
    changed(1);
}

/* the default (keep 1) or for the moment (0); i -1: the moment's choice ends */
static long out_choose(int i, int keep)
{
    if (i >= 0 && !ds_dev[DS_OUT][i].present && !keep) return -ENOENT;
    if (i >= 0 && keep) ds_set_default(DS_OUT, i);
    else ds_use(DS_OUT, i);
    int hw = i >= 0 ? ds_dev[DS_OUT][i].hw : 0;
    card_hold = hw >= 1 && hw <= 3 ? hw : 0;
    pick_next = 0;
    pick_tries = 0;
    klog(KLOG_INFO, "dv-sound: output %s %s", i >= 0 ? ds_dev[DS_OUT][i].key : "choice", i < 0 ? "ends: the order decides" : keep ? "is the default" : "used for now");
    changed(1);
    out_look(0);
    return 0;
}

/* SCTL_TEST: the output plays a short sound; it is used for those seconds, then the one before again */
static void play_test(void) { dvs_test_sound(); }
static long out_test(int i)
{
    if (!ds_dev[DS_OUT][i].present) return -ENOENT;
    otest.at = i;
    otest_until = clock_ms() + 2200;
    pick_next = 0;
    out_look(0);
    play_test();
    return 0;
}

/* ================================================================ mixer.conf */
static int ok_line(int v, int m) { return v >= 0 && v <= 100 && (m == 0 || m == 1); }

/* up to 3 numbers after the word; the rest of the line */
static const char *nums(const char *s, int *v, int n)
{
    for (int i = 0; i < n; i++) {
        char *e;
        while (*s == ' ') s++;
        v[i] = (int)kstrtol(s, &e, 10);
        if (e == s) v[i] = -1000;
        s = e;
    }
    while (*s == ' ') s++;
    return s;
}

static int route_key(int dir, const char *ref, char *key);
static char last_out[DS_KEY];
static void conf_load(void)
{
    char *b = 0;
    size_t len;
    if (vfs_read_all(MIXER_CONF, (void **)&b, &len, 65536) < 0) return;
    ds_conf_begin();
    eqc_conf_begin();
    for (char *l = b; l && *l; ) {
        char *nl = strchr(l, '\n');
        if (nl) *nl++ = 0;
        int v[3];
        if (ds_conf_line(l)) { }
        else if (eqc_conf_line(l)) { }                                         /* equalizer: "eq", "eqpreset" */
        else if (!strncmp(l, "app ", 4)) {
            const char *key = nums(l + 4, v, 2);
            struct prog *p = ok_line(v[0], v[1]) && *key ? prog_get(key) : 0;
            if (p) {
                p->volume = v[0];
                p->muted = v[1];
                p->g.from = p->g.to = prog_gain(p);
                p->use = ++use_no;
            }
        } else if (!strncmp(l, "route ", 6)) {                                 /* app-audio: "route OUT IN PROGRAM" ("-": the one in use) */
            char w[2][DS_KEY];
            const char *q = l + 6;
            int ok = 1;
            for (int k = 0; k < 2 && ok; k++) {
                size_t n = 0;
                while (*q == ' ') q++;
                while (*q && *q != ' ') { if (n + 1 < sizeof w[k]) w[k][n++] = *q; q++; }
                w[k][n] = 0;
                ok = n && *q == ' ';
            }
            while (*q == ' ') q++;
            int one = ok && (!strcmp(w[0], "out") || !strcmp(w[0], "in"));     /* sounddevs' "route out|in DEVICE PROGRAM" (never shipped) */
            char ko[DS_KEY], ki[DS_KEY];                                       /* a device that is no output's or input's: the line is dropped */
            if (one) ok = route_key(w[0][0] == 'o' ? DS_OUT : DS_IN, w[1], w[0][0] == 'o' ? ko : ki) == 0;
            else ok = ok && route_key(DS_OUT, strcmp(w[0], "-") ? w[0] : "", ko) == 0 && route_key(DS_IN, strcmp(w[1], "-") ? w[1] : "", ki) == 0;
            struct prog *p = ok && *q ? prog_get(q) : 0;
            if (p) {
                if (one) strlcpy(w[0][0] == 'o' ? p->out : p->in, w[0][0] == 'o' ? ko : ki, sizeof p->out);
                else { strlcpy(p->out, ko, sizeof p->out); strlcpy(p->in, ki, sizeof p->in); }
                p->use = ++use_no;
            }
        } else if (!strncmp(l, "events ", 7)) {
            nums(l + 7, v, 2);
            if (ok_line(v[0], v[1])) {
                evprog.volume = v[0];
                evprog.muted = v[1];
                evprog.g.from = evprog.g.to = prog_gain(&evprog);
            }
        } else if (!strncmp(l, "last ", 5)) strlcpy(last_out, l + 5, sizeof last_out);
        else if (!strncmp(l, "in ", 3)) cap_conf(l + 3);
        else if (!strncmp(l, "out ", 4)) {                                    /* before sounddevs: "out KEY VOLUME MUTED BALANCE" */
            const char *k = l + 4, *sp = strchr(k, ' ');
            char key[DS_KEY];
            if (!sp || (size_t)(sp - k) >= sizeof key) { l = nl; continue; }
            memcpy(key, k, (size_t)(sp - k));
            key[sp - k] = 0;
            nums(sp, v, 3);
            if (ok_line(v[0], v[1])) ds_legacy(DS_OUT, key, v[0], v[1], v[2] >= -100 && v[2] <= 100 ? v[2] : 0, 0);
        }
        l = nl;
    }
    ds_conf_done();
    eqc_conf_done();
    kmfree(b);
}

static int kept_prog(const struct prog *p) { return p->used && (p->volume != 100 || p->muted || p->out[0] || p->in[0]); }

static void conf_save(void)
{
    static char b[32768];                                                      /* equalizer: + its 33 lines (< 2.5 KB) */
    int n = ksnprintf(b, sizeof b, "last %s\nevents %d %d\n", cur >= 0 ? ds_dev[DS_OUT][cur].key : "", evprog.volume, evprog.muted);
    for (int i = 1; i <= 3; i++) {                                             /* for an older dv-sound: the card's outputs as it had them */
        struct sdev *d = ds_find(DS_OUT, card_key[i]);
        if (d && d->known) n += ksnprintf(b + n, sizeof b - (size_t)n, "out %s %d %d %d\n", d->key, d->volume, d->muted, d->balance);
    }
    n += cap_conf_put(b + n, (int)sizeof b - n);
    n += ds_conf_put(b + n, (int)sizeof b - n);
    n += eqc_conf_put(b + n, (int)sizeof b - n);
    uint32_t from = 0;                                                         /* the 64 used last, oldest first */
    int cnt = 0;
    for (int i = 0; i < NPROG; i++) cnt += kept_prog(&progs[i]);
    for (;;) {
        struct prog *p = 0;
        for (int i = 0; i < NPROG; i++) {
            struct prog *q = &progs[i];
            if (kept_prog(q) && q->use > from && (!p || q->use < p->use)) p = q;
        }
        if (!p) break;
        from = p->use;
        if (cnt-- > 64) continue;
        if (p->volume != 100 || p->muted) n += ksnprintf(b + n, sizeof b - (size_t)n, "app %d %d %s\n", p->volume, p->muted, p->key);
        if (p->out[0] || p->in[0])                                             /* app-audio's line; a key longer than 15: an older dv-sound skips it */
            n += ksnprintf(b + n, sizeof b - (size_t)n, "route %s %s %s\n", p->out[0] ? p->out : "-", p->in[0] ? p->in : "-", p->key);
    }
    if (n >= (int)sizeof b) n = (int)sizeof b - 1;
    if (vfs_write_all(MIXER_CONF ".new", b, (size_t)n) < 0 || dv_rename(MIXER_CONF ".new", MIXER_CONF) < 0)
        klog(KLOG_WARN, "dv-sound: could not save " MIXER_CONF);
}

/* ================================================================ the device */
struct cfile { int used, seen_any; uint32_t fid, seen, mask; };
static struct cfile cfiles[24];

void *ctl_open(uint32_t fid, int *err)
{
    for (int i = 0; i < (int)(sizeof cfiles / sizeof cfiles[0]); i++)
        if (!cfiles[i].used) {
            memset(&cfiles[i], 0, sizeof cfiles[i]);
            cfiles[i].used = 1;
            cfiles[i].fid = fid;
            return &cfiles[i];
        }
    *err = -EMFILE;
    return 0;
}

void ctl_close(void *f)
{
    cap_test_stop(f);
    ((struct cfile *)f)->used = 0;
}

static void file_news(struct cfile *f)
{
    uint32_t m = !f->seen_any || f->seen != rev ? 1 : 0;                        /* POLLIN */
    if (m != f->mask) { f->mask = m; dvs_poll(f->fid, m); }
}

static void put_prog(struct sctl_item *t, const struct prog *p, int kind)
{
    memset(t, 0, sizeof *t);
    t->id = kind == SCTL_EVENTS ? id_of(SCTL_EVENTS, "events") : p->id;
    t->kind = kind;
    t->flags = (p->plays ? SCTLF_PLAYS : 0) | (p->recs ? SCTLF_RECORDS : 0) | (p != &evprog && !p->plays_too ? SCTLF_ONLYREC : 0) |
               (p->out[0] || p->in[0] ? SCTLF_ROUTED : 0);
    t->volume = p->volume;
    t->muted = p->muted;
    t->pid = p->opens && kind == SCTL_APP ? p->pid : 0;
    strlcpy(t->name, p->name, sizeof t->name);
    strlcpy(t->icon, p->icon, sizeof t->icon);
    strlcpy(t->key, p->key, sizeof t->key);
    if (kind != SCTL_APP) return;
    struct sdev *o = p->out[0] ? ds_find(DS_OUT, p->out) : 0, *i = p->in[0] ? ds_find(DS_IN, p->in) : 0;
    t->balance = (int32_t)(o ? o->id : 0);                                    /* sctl_app_out */
    t->boost = (int32_t)(i ? i->id : 0);                                      /* sctl_app_in */
    int k = route_slot(p);
    if (o && o->present && ds_index(DS_OUT, o) != cur && (k < 0 || !mx_side_on(k))) t->flags |= SCTLF_ELSEWHERE;
}

/* a device as an item */
static void put_dev(struct sctl_item *t, int dir, struct sdev *d)
{
    int i = ds_index(dir, d);
    memset(t, 0, sizeof *t);
    t->id = d->id;
    t->kind = dir == DS_OUT ? SCTL_OUTPUT : SCTL_INPUT;
    t->volume = d->known ? d->volume : cur >= 0 ? ds_dev[DS_OUT][cur].volume : 100;
    t->muted = d->known ? d->muted : 0;
    t->flags = (d->rank == 0 ? SCTLF_DEFAULT : 0) | (!d->present ? SCTLF_GONE : 0) | (d->noauto ? SCTLF_NOAUTO : 0) | (ds_temp(dir) == i ? SCTLF_NOW : 0);
    if (dir == DS_OUT) {
        t->balance = d->known ? d->balance : 0;
        t->flags |= SCTLF_BALANCE | (i == cur ? SCTLF_IN_USE : 0) |
                    (d->present && d->hw >= 1 && d->hw <= 3 && card_hold == d->hw ? SCTLF_CHOSEN : 0) |
                    (d->present && d->hw == 2 && o_sense ? SCTLF_JACK | (o_plugged ? SCTLF_PLUGGED : 0) : 0) |
                    (i != cur && out_slot_of(d) >= 0 && mx_side_on(out_slot_of(d)) ? SCTLF_APART : 0);
    } else {
        t->boost = d->boost;
        if (d->present) t->flags |= cap_flags(d);
    }
    strlcpy(t->name, d->name[0] ? d->name : d->key, sizeof t->name);
    strlcpy(t->key, d->key, sizeof t->key);
}

/* item no. want, or (id) that one: how many there are.  all: also the devices that are not connected */
static int items(int want, struct sctl_item *t, int all)
{
    int n = 0;
    uint64_t now = clock_ms();
    for (int dir = 0; dir < 2; dir++)
        for (int r = 0; ; r++) {
            struct sdev *d = ds_nth(dir, r);
            if (!d) break;
            if (!d->present && !all) continue;
            if (n++ == want) put_dev(t, dir, d);
        }
    for (int i = 0; i < NPROG; i++) if (prog_listed(&progs[i], now) && n++ == want) put_prog(t, &progs[i], SCTL_APP);
    if (n++ == want) put_prog(t, &evprog, SCTL_EVENTS);
    return n;
}

static struct prog *prog_by_id(uint32_t id)
{
    if (id == id_of(SCTL_EVENTS, "events")) return &evprog;
    for (int i = 0; i < NPROG; i++) if (progs[i].used && progs[i].id == id) return &progs[i];
    return 0;
}

static long do_set(const struct sctl_set *s)
{
    int v = s->value;
    if (s->what == SCTL_RESET && !s->id) {
        for (int i = 0; i < NPROG; i++) if (progs[i].used) prog_set(&progs[i], 100, 0);
        prog_set(&evprog, 100, 0);
        for (int i = 0; i < DS_N; i++) if (ds_dev[DS_OUT][i].used && ds_dev[DS_OUT][i].balance) {
            ds_dev[DS_OUT][i].balance = 0;
            if (i == cur) dvs_master_set(ds_dev[DS_OUT][i].volume, ds_dev[DS_OUT][i].muted);
            changed(1);
        }
        return 0;
    }
    if (s->what == SCTL_SWITCHNEW && !s->id) { ds_switchnew = v != 0; changed(1); return 0; }
    if (s->what == SCTL_SELECT && !s->id) {                                    /* the moment's choice ends */
        if (v == SCTL_OUTPUT) return out_choose(-1, 0);
        if (v != SCTL_INPUT) return -EINVAL;
        ds_use(DS_IN, -1);
        cap_kick();
        changed(0);
        return 0;
    }
    if (s->what == SCTL_VOLUME && (v < 0 || v > 100)) return -EINVAL;
    if (s->what == SCTL_MUTE && (v < -1 || v > 1)) return -EINVAL;
    for (int dir = 0; dir < 2; dir++) {
        struct sdev *d = ds_by_id(dir, s->id);
        if (!d) continue;
        int i = ds_index(dir, d);
        switch (s->what) {
        case SCTL_SELECT: case SCTL_USE:
            if (dir == DS_OUT) return out_choose(i, s->what == SCTL_SELECT);
            if (s->what == SCTL_USE && ds_use(DS_IN, i)) return -ENOENT;
            if (s->what == SCTL_SELECT) ds_set_default(DS_IN, i);
            if (d->present) cap_chosen(d);
            klog(KLOG_INFO, "dv-sound: input %s %s", d->key, s->what == SCTL_SELECT ? "is the default" : "used for now");
            cap_kick();
            changed(1);
            return 0;
        case SCTL_ORDER:
            if (ds_move(dir, i, v)) return -EINVAL;
            changed(1);
            if (dir == DS_OUT) { pick_next = 0; out_look(0); } else cap_kick();
            return 0;
        case SCTL_NOAUTO:
            d->noauto = v != 0;
            changed(1);
            if (dir == DS_OUT) { pick_next = 0; out_look(0); } else cap_kick();
            return 0;
        case SCTL_FORGET:
            if (ds_forget(dir, i)) return -EBUSY;
            if (dir == DS_OUT && cur == i) cur = -1;
            changed(1);
            return 0;
        case SCTL_TEST:
            return dir == DS_OUT ? out_test(i) : -EINVAL;
        }
        if (!d->known) {                                                      /* first values of its own: from the one in use */
            d->known = 1;
            if (dir == DS_OUT && cur >= 0) { d->volume = ds_dev[DS_OUT][cur].volume; d->muted = ds_dev[DS_OUT][cur].muted; }
            d->balance = 0;
        }
        if (s->what == SCTL_VOLUME) d->volume = v;
        else if (s->what == SCTL_MUTE) d->muted = v < 0 ? !d->muted : v;
        else if (s->what == SCTL_BALANCE && dir == DS_OUT && v >= -100 && v <= 100) d->balance = v;
        else if (s->what == SCTL_BOOST && dir == DS_IN && v >= 0 && v <= 100 && (!d->present || cap_has_boost(d))) d->boost = v;
        else return -EINVAL;
        if (dir == DS_OUT && i == cur) dvs_master_set(d->volume, d->muted);
        else if (dir == DS_OUT) mx_routes_changed();                           /* app-audio: it may play apart */
        if (dir == DS_IN && d->present) { long r = cap_set(d, s->what); if (r < 0) return r; }
        changed(1);
        return 0;
    }
    struct prog *p = prog_by_id(s->id);
    if (!p) return -ENOENT;
    if (s->what == SCTL_APP_OUT || s->what == SCTL_APP_IN) {
        int dir = s->what == SCTL_APP_OUT ? DS_OUT : DS_IN;
        struct sdev *d = v ? ds_by_id(dir, (uint32_t)v) : 0;
        char *pin = dir == DS_OUT ? p->out : p->in;
        if (p == &evprog || (v && !d)) return -EINVAL;
        if (!strcmp(pin, d ? d->key : "")) return 0;
        strlcpy(pin, d ? d->key : "", sizeof p->out);
        p->use = ++use_no;
        klog(KLOG_INFO, "dv-sound: %s %s %s", base(p->key), dir == DS_OUT ? "plays on" : "records from", d ? d->key : "the one in use");
        if (dir == DS_IN) cap_kick(); else mx_routes_changed();
        changed(1);
        return 0;
    }
    if (s->what == SCTL_VOLUME) prog_set(p, v, p->muted);
    else if (s->what == SCTL_MUTE) prog_set(p, p->volume, v < 0 ? !p->muted : v);
    else return -EINVAL;
    return 0;
}

/* ---- SCTLIO_ROUTE (app-audio): a program's own output and input by the devices' keys.  A key longer than the 15 the struct
 * holds goes as "#" and the id in hex both ways (sctl_dev_ref); app-audio's "usb2", "in103" name what had them then */
static int route_key(int dir, const char *ref, char *key)
{
    struct sdev *d = 0;
    if (!ref[0]) { key[0] = 0; return 0; }
    if (ref[0] == '#') {
        char *e;
        uint32_t id = (uint32_t)kstrtoul(ref + 1, &e, 16);
        if (*e || !(d = ds_by_id(dir, id))) return -EINVAL;
    } else d = ds_find(dir, ref);
    if (d) { strlcpy(key, d->key, DS_KEY); return 0; }
    /* app-audio's keys of a device not there now: kept, and made the device's own when it comes (routes_alias) */
    int alias = dir == DS_OUT ? !strcmp(ref, "usb") || !strcmp(ref, "usb2") || !strcmp(ref, "usb3") || !strcmp(ref, card_key[1]) || !strcmp(ref, card_key[2]) ||
                                !strcmp(ref, card_key[3]) : !strncmp(ref, "in", 2) && ref[2];
    for (const char *c = ref + 2; alias && dir == DS_IN && *c; c++) if (!((*c >= '0' && *c <= '9') || (*c >= 'a' && *c <= 'f'))) alias = 0;
    if (!alias) return -EINVAL;
    strlcpy(key, ref, DS_KEY);
    return 0;
}
static void route_ref(int dir, const char *key, char ref[16])
{
    struct sdev *d = key[0] ? ds_find(dir, key) : 0;
    if (strlen(key) < 16) strlcpy(ref, key, 16);
    else if (d) ksnprintf(ref, 16, "#%08x", d->id);
    else strlcpy(ref, "", 16);
}

static long route_io(struct dvs_req *r)
{
    struct sctl_route x;
    char ok[DS_KEY], ik[DS_KEY];
    memcpy(&x, r->in, sizeof x);
    x.out[sizeof x.out - 1] = x.in[sizeof x.in - 1] = x.key[sizeof x.key - 1] = 0;
    struct prog *p = 0;
    for (int i = 0; i < NPROG && !p && x.id; i++) if (progs[i].used && progs[i].id == x.id) p = &progs[i];
    if (!x.id && x.key[0] == '/') {
        for (int i = 0; i < NPROG && !p; i++) if (progs[i].used && !strcmp(progs[i].key, x.key)) p = &progs[i];
        if (!p && x.set && (x.out[0] || x.in[0])) p = prog_get(x.key);
    }
    if (!p) return -ENOENT;
    if (x.set) {
        if (route_key(DS_OUT, x.out, ok) < 0 || route_key(DS_IN, x.in, ik) < 0) return -EINVAL;
        if (strcmp(p->out, ok) || strcmp(p->in, ik)) {
            strlcpy(p->out, ok, sizeof p->out);
            strlcpy(p->in, ik, sizeof p->in);
            p->use = ++use_no;
            klog(KLOG_INFO, "dv-sound: %s: output %s, input %s", base(p->key), p->out[0] ? p->out : "(the one in use)", p->in[0] ? p->in : "(the one in use)");
            routes_alias();
            mx_routes_changed();
            cap_kick();
            changed(1);
        }
    }
    memset(&x, 0, sizeof x);
    x.id = p->id;
    route_ref(DS_OUT, p->out, x.out);
    route_ref(DS_IN, p->in, x.in);
    strlcpy(x.key, p->key, sizeof x.key);
    struct sdev *o = p->out[0] ? ds_find(DS_OUT, p->out) : 0;
    int k = route_slot(p);
    if (o && o->present && ds_index(DS_OUT, o) == cur) x.flags |= SCTLR_OUT_MAIN;
    else if (k >= 0 && mx_side_on(k)) x.flags |= SCTLR_OUT_APART;
    x.flags |= (uint32_t)cap_route_state(p);
    memcpy(r->out, &x, sizeof x);
    r->outlen = sizeof x;
    return 0;
}

static void put_level(struct sctl_levels *o, uint32_t id, const int pk[2])
{
    if (o->n >= SCTL_LEVELS_N || (!pk[0] && !pk[1])) return;
    o->lv[o->n++] = (struct sctl_level){ id, (uint16_t)KMIN(pk[0], 32767), (uint16_t)KMIN(pk[1], 32767) };
}
static void put_level_cb(void *ctx, uint32_t id, const int pk[2]) { put_level(ctx, id, pk); }

long ctl_ioctl(void *fp, struct dvs_req *r)
{
    struct cfile *f = fp;
    uint32_t sz = (r->req >> 16) & 0x3FFF;
    if (((r->req >> 30) & 1) && r->inlen < sz) return -EFAULT;
    switch (r->req) {
    case SCTLIO_STATE: {
        struct sctl_state s;
        memset(&s, 0, sizeof s);
        s.abi = SCTL_ABI;
        s.rev = rev;
        s.ready = dvs_ready();
        s.nitems = items(-1, 0, 0);
        s.out = cur >= 0 ? ds_dev[DS_OUT][cur].id : 0;
        s.in = cap_in_use();
        s.flags = ds_switchnew ? SCTLS_SWITCHNEW : 0;
        for (int i = 0; i < NPROG; i++) s.recording += progs[i].used && progs[i].recs > 0;
        f->seen = rev;
        f->seen_any = 1;
        file_news(f);
        memcpy(r->out, &s, sizeof s);
        r->outlen = sizeof s;
        return 0; }
    case SCTLIO_LIST: {
        struct sctl_list *l = (void *)r->out;
        uint32_t start;
        memcpy(&start, r->in, 4);
        int all = (start & SCTL_LIST_ALL) != 0;
        start &= ~SCTL_LIST_ALL;
        memset(l, 0, sizeof *l);
        l->start = start;
        l->rev = rev;
        l->total = (uint32_t)items(-1, 0, all);
        while (l->n < SCTL_LIST_N && start + l->n < l->total) { items((int)(start + l->n), &l->item[l->n], all); l->n++; }
        r->outlen = sizeof *l;
        return 0; }
    case SCTLIO_SET: {
        struct sctl_set s;
        memcpy(&s, r->in, sizeof s);
        return do_set(&s); }
    case SCTLIO_LEVELS: {
        struct sctl_levels o;
        int pk[2];
        memset(&o, 0, sizeof o);
        mx_peak(0, pk);
        if (cur >= 0) put_level(&o, ds_dev[DS_OUT][cur].id, pk);
        for (int i = 0; i < DS_N; i++) {                                       /* app-audio: outputs that play apart */
            struct sdev *d = &ds_dev[DS_OUT][i];
            int k = i != cur && d->used ? out_slot_of(d) : -1;
            if (k >= 0 && mx_side_on(k)) { mx_side_peak(k, pk); put_level(&o, d->id, pk); }
        }
        cap_peaks(put_level_cb, &o);
        for (int i = 0; i < NPROG; i++) if (progs[i].used && progs[i].opens) { mx_peak(&progs[i].g, pk); put_level(&o, progs[i].id, pk); }
        mx_peak(&evprog.g, pk);
        put_level(&o, id_of(SCTL_EVENTS, "events"), pk);
        memcpy(r->out, &o, sizeof o);
        r->outlen = sizeof o;
        return 0; }
    case SCTLIO_MICTEST: return r->arg ? cap_test_start(f, r->pid) : (cap_test_stop(f), 0);
    case SCTLIO_INLEVEL: return cap_level(f, r->pid, (uint32_t)r->arg);
    case SCTLIO_ROUTE: return route_io(r);
    case SCTLIO_EQ: return eqc_ioctl(r);                                       /* abi 3: the equalizer (eqctl.c) */
    }
    return -ENOTTY;
}

/* ================================================================ the cycle */
/* before the first sound: what was saved.  output: SOUND_OUT_*, 0 without a driver */
void ctl_init(int output)
{
    conf_load();
    names_load();
    if (ndesk) scan_next = clock_ms() + 30000;                                 /* known: a fresh look can wait */
    int n = output >= 1 && output <= 3 ? output : 0, same = n && !strcmp(last_out, card_key[n]);
    struct sdev *d = n ? ds_find(DS_OUT, card_key[n]) : 0;
    if (n && (same || !d || !d->known)) {                                       /* sound.conf's volume is this output's (or the one before's) */
        if (!d) {
            ds_scan_begin(DS_OUT);
            d = ds_seen(DS_OUT, card_key[n], card_name[n], n, 1);
            ds_scan_end(DS_OUT);
        }
        if (d) {
            dvs_master(&d->volume, &d->muted);
            if (!d->known) d->balance = 0;
            d->known = 1;
        }
    }
    out_look(n);
    save_at = 0;
}

void ctl_tick(int output)
{
    uint64_t now = clock_ms();
    if (otest.at >= 0 && now >= otest_until) { otest.at = -1; pick_next = 0; out_next = 0; }    /* the test is over: the one before again */
    if (now >= out_next) { out_next = now + 50; out_look(output); }
    for (int i = 0; i <= NPROG; i++) {
        struct prog *p = i < NPROG ? &progs[i] : &evprog;
        if (!p->used) continue;
        if ((p->opens || p->plays || p == &evprog) && mx_uses(&p->g)) p->heard_ms = now;
        int plays = p->heard_ms && now - p->heard_ms < 500;                    /* a short gap is not a stop */
        if (plays && !p->plays_too) p->plays_too = 1;
        if (plays != p->plays) { p->plays = plays; changed(0); }
        if (p->gone_ms && now - p->gone_ms >= GONE_MS) { p->gone_ms = 0; if (!p->opens) changed(0); }
    }
    for (int i = 0; i < (int)(sizeof cfiles / sizeof cfiles[0]); i++) if (cfiles[i].used) file_news(&cfiles[i]);
}

/* one small step of work that may wait for the disk, when no request waits */
void ctl_idle(void)
{
    uint64_t now = clock_ms();
    if (save_at && now >= save_at) { save_at = 0; conf_save(); return; }
    if (scan_pid > 0) {
        int st = 0;
        if (dv_syscall(61, scan_pid, (long)&st, 1, 0, 0, 0) == 0) return;      /* wait4, WNOHANG: still at it */
        scan_pid = 0;
        if (st) return;
        names_load();
        for (int i = 0; i < NPROG; i++) if (progs[i].used) prog_label(&progs[i]);
    } else if (scan_want && now >= scan_next) {
        scan_want = 0;
        scan_next = now + 20000;
        names_start();
    }
}
