/* ctl.c -- dv-sound's volumes and /dev/snd/dvctl (user/include/sndctl.h, docs/sound-control.md).
 *
 * PROGRAMS.  A stream belongs to a struct prog, found by the file its process runs (/proc/PID/exe), so every
 * process and restart of a program has one volume.  Java and Python programs go by the installed app that
 * started them.  Their names and icons come from /usr/share/applications.  Reading those files can hold the
 * mixer for longer than a program's buffer lasts, so another process does it (`dv-sound names`) and leaves one
 * small file, NAMES; dv-sound reads that at its start and when the other process has written it anew.
 * OUTPUTS.  The driver's /dev/snd/dvout says which there are and which is in use (looked at every 50 ms).  Each
 * keeps its own volume, mute and balance; the kernel holds the values of the one in use (the volume keys).  An
 * output without good saved values takes over those of the one before: it never starts louder.
 * KEPT in /etc/devios/mixer.conf, 1.5 s after the last change.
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

#define MIXER_CONF  "/etc/devios/mixer.conf"
#define APPS_DIR    "/usr/share/applications"
#define NAMES       "/etc/devios/mixer.names"
#define DVOUT       "/dev/snd/dvout"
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
            if (p->opens || mx_uses(&p->g) || (!pass && (p->volume != 100 || p->muted))) continue;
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
    changed(0);
}

void ctl_closed(struct prog *p)
{
    if (!p) return;
    if (p->opens > 0) p->opens--;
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
static const char *const out_key[4] = { "", "speaker", "headphones", "line" };
static const char *const out_name[4] = { "", "Speaker", "Headphones", "Line out" };
static struct { int known, volume, muted, balance; } outs[4];
static int out_cur, out_have, out_want, out_sense, out_plugged, out_fd = -1;
static uint64_t out_next;

int ctl_balance(void) { return out_cur ? outs[out_cur].balance : 0; }

static int num_after(const char *s, const char *w)
{
    const char *p = strstr(s, w);
    return p ? (int)kstrtol(p + strlen(w), 0, 10) : 0;
}

/* the output n is in use now */
static void out_switch(int n)
{
    int o = out_cur;
    out_cur = n;
    if (!outs[n].known) {                                                     /* never seen: as loud as the one before */
        outs[n].known = 1;
        dvs_master(&outs[n].volume, &outs[n].muted);
        outs[n].balance = 0;
    }
    if (o) klog(KLOG_INFO, "dv-sound: output %s -> %s, volume %d%%%s", out_key[o], out_key[n], outs[n].volume, outs[n].muted ? " (muted)" : "");
    dvs_master_set(outs[n].volume, outs[n].muted);
    changed(1);
}

static void out_look(int fallback)
{
    char b[96];
    int now = 0, have = 0, want = 0, sense = 0, plugged = 0;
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
        if (out_cur && !fallback) return;                                      /* it will be back */
        now = fallback;
        have = 1 << fallback;
    }
    if (now < 1 || now > 3) return;
    if (have != out_have || want != out_want || sense != out_sense || plugged != out_plugged) {
        out_have = have; out_want = want; out_sense = sense; out_plugged = plugged;
        changed(0);
    }
    if (now != out_cur) out_switch(now);
}

/* the kernel's volume or mute changed (the keys, the tray, Settings) */
void ctl_master(int volume, int muted)
{
    if (!out_cur || (outs[out_cur].volume == volume && outs[out_cur].muted == muted)) return;
    outs[out_cur].volume = volume;
    outs[out_cur].muted = muted;
    changed(1);
}

static long out_select(int n)
{
    char c = (char)('0' + n);
    if (out_fd < 0) return -ENODEV;
    long r = dv_syscall(18, out_fd, (long)&c, 1, 0, 0, 0);                     /* pwrite */
    out_look(0);
    return r < 0 ? r : 0;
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

static char last_out[16];
static void conf_load(void)
{
    char *b = 0;
    size_t len;
    if (vfs_read_all(MIXER_CONF, (void **)&b, &len, 32768) < 0) return;
    for (char *l = b; l && *l; ) {
        char *nl = strchr(l, '\n');
        if (nl) *nl++ = 0;
        int v[3];
        if (!strncmp(l, "app ", 4)) {
            const char *key = nums(l + 4, v, 2);
            struct prog *p = ok_line(v[0], v[1]) && *key ? prog_get(key) : 0;
            if (p) {
                p->volume = v[0];
                p->muted = v[1];
                p->g.from = p->g.to = prog_gain(p);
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
        else if (!strncmp(l, "out ", 4))
            for (int i = 1; i < 4; i++) {
                size_t k = strlen(out_key[i]);
                if (strncmp(l + 4, out_key[i], k) || l[4 + k] != ' ') continue;
                nums(l + 4 + k, v, 3);
                if (!ok_line(v[0], v[1])) break;                               /* broken: as if never seen */
                outs[i].known = 1;
                outs[i].volume = v[0];
                outs[i].muted = v[1];
                outs[i].balance = v[2] >= -100 && v[2] <= 100 ? v[2] : 0;
            }
        l = nl;
    }
    kmfree(b);
}

static void conf_save(void)
{
    static char b[16384];
    int n = ksnprintf(b, sizeof b, "last %s\nevents %d %d\n", out_key[out_cur], evprog.volume, evprog.muted);
    for (int i = 1; i < 4; i++)
        if (outs[i].known) n += ksnprintf(b + n, sizeof b - (size_t)n, "out %s %d %d %d\n", out_key[i], outs[i].volume, outs[i].muted, outs[i].balance);
    n += cap_conf_put(b + n, (int)sizeof b - n);
    uint32_t from = 0;                                                         /* the 64 used last, oldest first */
    int cnt = 0;
    for (int i = 0; i < NPROG; i++) cnt += progs[i].used && (progs[i].volume != 100 || progs[i].muted);
    for (;;) {
        struct prog *p = 0;
        for (int i = 0; i < NPROG; i++) {
            struct prog *q = &progs[i];
            if (q->used && (q->volume != 100 || q->muted) && q->use > from && (!p || q->use < p->use)) p = q;
        }
        if (!p) break;
        from = p->use;
        if (cnt-- > 64) continue;
        n += ksnprintf(b + n, sizeof b - (size_t)n, "app %d %d %s\n", p->volume, p->muted, p->key);
    }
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
    t->flags = (p->plays ? SCTLF_PLAYS : 0) | (p->recs ? SCTLF_RECORDS : 0) | (p != &evprog && !p->plays_too ? SCTLF_ONLYREC : 0);
    t->volume = p->volume;
    t->muted = p->muted;
    t->pid = p->opens && kind == SCTL_APP ? p->pid : 0;
    strlcpy(t->name, p->name, sizeof t->name);
    strlcpy(t->icon, p->icon, sizeof t->icon);
    strlcpy(t->key, p->key, sizeof t->key);
}

/* item no. want, or (id) that one: how many there are */
static int items(int want, struct sctl_item *t)
{
    int n = 0;
    uint64_t now = clock_ms();
    for (int i = 1; i < 4; i++) {
        if (!(out_have & 1 << i)) continue;
        if (n++ != want) continue;
        int k = outs[i].known, use = i == out_cur;
        memset(t, 0, sizeof *t);
        t->id = id_of(SCTL_OUTPUT, out_key[i]);
        t->kind = SCTL_OUTPUT;
        t->flags = SCTLF_BALANCE | (use ? SCTLF_IN_USE : 0) | (out_want == i ? SCTLF_CHOSEN : 0) |
                   (i == 2 && out_sense ? SCTLF_JACK | (out_plugged ? SCTLF_PLUGGED : 0) : 0);
        t->volume = k ? outs[i].volume : outs[out_cur].volume;
        t->muted = k ? outs[i].muted : outs[out_cur].muted;
        t->balance = k ? outs[i].balance : 0;
        strlcpy(t->name, out_name[i], sizeof t->name);
        strlcpy(t->key, out_key[i], sizeof t->key);
    }
    for (int i = 0; i < cap_ninputs(); i++) if (n++ == want) cap_item(i, t);
    for (int i = 0; i < NPROG; i++) if (prog_listed(&progs[i], now) && n++ == want) put_prog(t, &progs[i], SCTL_APP);
    if (n++ == want) put_prog(t, &evprog, SCTL_EVENTS);
    return n;
}

static long do_set(const struct sctl_set *s)
{
    int v = s->value;
    if (s->what == SCTL_RESET && !s->id) {
        for (int i = 0; i < NPROG; i++) if (progs[i].used) prog_set(&progs[i], 100, 0);
        prog_set(&evprog, 100, 0);
        for (int i = 1; i < 4; i++) if (outs[i].balance) { outs[i].balance = 0; if (i == out_cur) dvs_master_set(outs[i].volume, outs[i].muted); changed(1); }
        return 0;
    }
    if (s->what == SCTL_SELECT && !s->id) return v == SCTL_OUTPUT ? out_select(0) : v == SCTL_INPUT ? cap_select(-1) : -EINVAL;
    if (s->what == SCTL_VOLUME && (v < 0 || v > 100)) return -EINVAL;
    if (s->what == SCTL_MUTE && (v < -1 || v > 1)) return -EINVAL;
    for (int i = 1; i < 4; i++) {
        if (!(out_have & 1 << i) || s->id != id_of(SCTL_OUTPUT, out_key[i])) continue;
        if (s->what == SCTL_SELECT) return out_select(i);
        if (!outs[i].known) { outs[i] = outs[out_cur]; outs[i].known = 1; outs[i].balance = 0; }
        if (s->what == SCTL_VOLUME) outs[i].volume = v;
        else if (s->what == SCTL_MUTE) outs[i].muted = v < 0 ? !outs[i].muted : v;
        else if (s->what == SCTL_BALANCE && v >= -100 && v <= 100) outs[i].balance = v;
        else return -EINVAL;
        if (i == out_cur) dvs_master_set(outs[i].volume, outs[i].muted);
        changed(1);
        return 0;
    }
    for (int i = 0; i < cap_ninputs(); i++) {
        struct sctl_item t;
        cap_item(i, &t);
        if (t.id != s->id) continue;
        long r = s->what == SCTL_SELECT ? cap_select(i) : cap_set(i, s->what, s->what == SCTL_MUTE && v < 0 ? !t.muted : v);
        if (!r) changed(1);
        return r;
    }
    struct prog *p = s->id == id_of(SCTL_EVENTS, "events") ? &evprog : 0;
    for (int i = 0; i < NPROG && !p; i++) if (progs[i].used && progs[i].id == s->id) p = &progs[i];
    if (!p) return -ENOENT;
    if (s->what == SCTL_VOLUME) prog_set(p, v, p->muted);
    else if (s->what == SCTL_MUTE) prog_set(p, p->volume, v < 0 ? !p->muted : v);
    else return -EINVAL;
    return 0;
}

static void put_level(struct sctl_levels *o, uint32_t id, const int pk[2])
{
    if (o->n >= SCTL_LEVELS_N || (!pk[0] && !pk[1])) return;
    o->lv[o->n++] = (struct sctl_level){ id, (uint16_t)KMIN(pk[0], 32767), (uint16_t)KMIN(pk[1], 32767) };
}

long ctl_ioctl(void *fp, struct dvs_req *r)
{
    struct cfile *f = fp;
    uint32_t sz = (r->req >> 16) & 0x3FFF;
    if (((r->req >> 30) & 1) && r->inlen < sz) return -EFAULT;
    switch (r->req) {
    case SCTLIO_STATE: {
        struct sctl_state s;
        struct sctl_item t;
        memset(&s, 0, sizeof s);
        s.abi = SCTL_ABI;
        s.rev = rev;
        s.ready = dvs_ready();
        s.nitems = items(-1, 0);
        s.out = out_cur ? id_of(SCTL_OUTPUT, out_key[out_cur]) : 0;
        for (int i = 0; i < cap_ninputs(); i++) { cap_item(i, &t); if (t.flags & SCTLF_IN_USE) s.in = t.id; }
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
        memset(l, 0, sizeof *l);
        l->start = start;
        l->rev = rev;
        l->total = (uint32_t)items(-1, 0);
        while (l->n < SCTL_LIST_N && start + l->n < l->total) { items((int)(start + l->n), &l->item[l->n]); l->n++; }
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
        if (out_cur) put_level(&o, id_of(SCTL_OUTPUT, out_key[out_cur]), pk);
        uint32_t in = cap_peak(pk);
        if (in) put_level(&o, in, pk);
        for (int i = 0; i < NPROG; i++) if (progs[i].used && progs[i].opens) { mx_peak(&progs[i].g, pk); put_level(&o, progs[i].id, pk); }
        mx_peak(&evprog.g, pk);
        put_level(&o, id_of(SCTL_EVENTS, "events"), pk);
        memcpy(r->out, &o, sizeof o);
        r->outlen = sizeof o;
        return 0; }
    case SCTLIO_MICTEST: return r->arg ? cap_test_start(f, r->pid) : (cap_test_stop(f), 0);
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
    int n = output >= 1 && output <= 3 ? output : 0, same = n && !strcmp(last_out, out_key[n]);
    if (n && (same || !outs[n].known)) {                                       /* sound.conf's volume is this output's (or the one before's) */
        dvs_master(&outs[n].volume, &outs[n].muted);
        if (!outs[n].known) outs[n].balance = 0;
        outs[n].known = 1;
    }
    out_look(n);
    save_at = 0;
}

void ctl_tick(int output)
{
    uint64_t now = clock_ms();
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
