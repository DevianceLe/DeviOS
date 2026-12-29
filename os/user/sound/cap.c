/* cap.c -- recording in dv-sound: the driver's /dev/snd/dvcap (docs/sound-capture.md) is one input for
 * one file; here it becomes one for every program that asks (alsa.c's pcmC0D0c), with a volume, mute and boost for
 * each input, kept in mixer.conf by the codec's pin.
 * usbaudio2: two such devices, the card's (/dev/snd/dvcap, snd-hda) and a USB headset's (/dev/snd/dvcap1,
 * snd-usb-audio).
 * sounddevs: every input is a device of devs.c (key "in<pin>" on the card, "usb.<name>" for a USB one), with the default,
 * the order and "use now" there.  Each recording program gets the input it asked for (its ALSA subdevice), else the one
 * its program is set to, else the default (ds_resolve); both devices may record at once, each for its own programs.  On
 * one device one input records at a time (the chip has one converter): the default's when a program on the default
 * records there, else the first program's.  The card picks by its jacks (SELECT -1) unless an input of it was chosen by
 * hand and no jack has changed since, as before.
 *
 * PRIVACY.  The driver records from the first program's START to the last one's stop, never else.  Each block goes
 * from the driver through one buffer on the stack into the programs' own buffers and nowhere else; no level and no
 * sound is logged.  Muted means zeros for every program, and the converter is muted too.  "Test the microphone"
 * keeps at most 5 s in memory, plays them once and wipes them; dv-mixer counts as recording meanwhile.
 *
 * WHEN THE INPUT GIVES NOTHING (driver being updated, stalled hardware) the programs get silence by the clock, so
 * none of them hangs in a read. */
#include "snd.h"
#include "sound.h"
#include "sndctl.h"
#include "sndcap.h"
#include "dvs.h"
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "dvsys.h"

#define NIN        8
#define LOOK_MS    500                  /* jacks, while nothing records */
#define RETRY_MS   2000                 /* no device: the add-on is away */
#define QUIET_NS   200000000ull         /* no frame for so long: silence by the clock */
#define TEST_MAX   (48000u * 5)
#define LEVEL_MS   30000                /* an input's level test (SCTLIO_INLEVEL) at most */

#define NDEV       2                    /* the card's device, the USB one */
#define HW(k, i)   ((k) * 16 + (i))     /* an input's ds hw */
static const char *const dpath[NDEV] = { SNDCAP_DEV, SNDCAP_USB_DEV };
static struct cdev {
    int fd;
    uint64_t next_ms;                   /* the next look at the device */
    struct sndcap_info inf;
    struct sndcap_input in[NIN];
    int nin;
    uint32_t plugged;
    int on, wanted;                     /* it records now; a program wants it */
    int sel;                            /* what we selected on it: an input, -1 by itself, -2 not said yet */
    uint64_t last_ns;                   /* its last frame (or silence) went out */
    int32_t gain, gain_to;              /* Q14, moves at most a step a frame: full scale in 2 ms */
    int peak[2];
    uint64_t peak_ns;
} D[NDEV] = { { .fd = -1, .sel = -2 }, { .fd = -1, .sel = -2 } };
static int hold = -1;                   /* the card's input chosen by hand (its index) until a jack changes; -1 */
static int kick, rescan = 1;
static uint64_t none_ns;                /* streams without any input: their silence's clock */
#define G1    16384
#define GSTEP (G1 / 96)

/* ------------------------------------------------------------ the devices */
static void in_key(int k, const struct sndcap_input *x, char *key, size_t cap)
{
    if (k == 0) ksnprintf(key, cap, "in%x", (unsigned)x->nid);
    else ds_usb_key(key, cap, x->name);
}

/* the ds record of device k's input i */
static struct sdev *rec_of(int k, int i)
{
    for (int j = 0; j < DS_N; j++) if (ds_dev[DS_IN][j].used && ds_dev[DS_IN][j].present && ds_dev[DS_IN][j].hw == HW(k, i)) return &ds_dev[DS_IN][j];
    return 0;
}

/* every input that is there now into devs.c */
static void in_scan(void)
{
    char key[DS_KEY];
    ds_scan_begin(DS_IN);
    for (int k = 0; k < NDEV; k++)
        for (int i = 0; i < D[k].nin; i++) {
            in_key(k, &D[k].in[i], key, sizeof key);
            struct sdev *d = ds_seen(DS_IN, key, D[k].in[i].name, HW(k, i), k == 0);
            if (d && !d->known) { d->known = 1; d->volume = 100; d->muted = 0; d->boost = 0; }
        }
    if (ds_scan_end(DS_IN)) ctl_save();
    rescan = 0;
}

static long set(int k, int what, int input, int value)
{
    struct sndcap_set s = { what, input, value, 0 };
    return k < 0 || D[k].fd < 0 ? -ENODEV : dv_syscall(16, D[k].fd, SNDCAP_SET, (long)&s, 0, 0, 0);
}

/* device k's gain and mute: those of the input it records from */
static void apply(int k)
{
    struct cdev *c = &D[k];
    if (c->fd < 0 || c->inf.active < 0 || c->inf.active >= c->nin) return;
    struct sdev *d = rec_of(k, c->inf.active);
    int muted = d ? d->muted : 0, vol = d ? d->volume : 100;
    if (c->inf.muted != muted) set(k, SNDCAP_MUTE, 0, muted);
    c->gain_to = muted ? 0 : (int32_t)(snd_cubic_q16(vol) >> 2);
    if (muted) c->gain = 0;             /* at once */
}

static void away(int k)
{
    struct cdev *c = &D[k];
    if (c->fd >= 0) { dv_close(c->fd); ctl_changed(); }
    c->fd = -1;
    c->on = 0;
    c->sel = -2;
    if (k == 0) hold = -1;
    c->nin = 0;
    memset(&c->inf, 0, sizeof c->inf);
    c->next_ms = clock_ms() + 100;      /* an update of the add-on: it is back soon */
    kick = rescan = 1;
}

/* what device k says now */
static void look(int k)
{
    struct cdev *c = &D[k];
    int first = c->nin == 0, n0 = c->nin;
    if (dv_syscall(16, c->fd, SNDCAP_INFO, (long)&c->inf, 0, 0, 0) < 0 || c->inf.abi != SNDCAP_ABI) { away(k); c->next_ms = clock_ms() + RETRY_MS; return; }
    uint32_t p = 0;
    int n = 0;
    for (int i = 0; i < c->inf.ninputs && i < NIN; i++) {
        c->in[n].index = i;
        if (dv_syscall(16, c->fd, SNDCAP_INPUT, (long)&c->in[n], 0, 0, 0) < 0) continue;
        c->in[n].name[sizeof c->in[n].name - 1] = 0;
        if (c->in[n].flags & SNDCAPF_PLUGGED) p |= 1u << i;
        n++;
    }
    c->nin = n;
    if (n != n0 || first) rescan = 1;
    if (rescan) in_scan();
    if (first) for (int i = 0; i < n; i++) if (c->in[i].boost_max) { struct sdev *d = rec_of(k, i); set(k, SNDCAP_BOOST, i, c->in[i].boost_max * (d ? d->boost : 0) / 100); }
    if (!first && p != c->plugged && k == 0 && hold >= 0) { hold = -1; kick = 1; }      /* the choice holds until a jack changes */
    c->plugged = p;
    apply(k);
    ctl_changed();
}

static void silence(int k, uint64_t ns);

/* ------------------------------------------------------------ the test: record, play once, wipe */
static struct { void *who; struct prog *prog; int16_t *pcm; uint32_t n; int playing; mx_stream v; uint64_t t0; } T = { .v = -1 };
/* the level test: one input, nothing kept */
static struct { void *who; struct prog *prog; char key[DS_KEY]; uint64_t until; } L;

static void test_wipe(void)
{
    if (!T.pcm || T.who || mx_active(T.v)) return;      /* the mixer may still read it */
    memset(T.pcm, 0, TEST_MAX * 4);
    kmfree(T.pcm);
    T.pcm = 0;
    T.v = -1;
}

long cap_test_start(void *who, int pid)
{
    if (T.who == who) return 0;
    test_wipe();
    if (T.who || T.pcm) return -EBUSY;
    if (!cap_ninputs()) return -ENODEV;
    if (!(T.pcm = kmalloc(TEST_MAX * 4))) return -ENOMEM;
    memset(T.pcm, 0, TEST_MAX * 4);
    T.who = who;
    T.prog = ctl_prog(pid);
    T.n = 0;
    T.playing = 0;
    T.v = -1;
    ctl_opened(T.prog, pid);            /* it is listed, by name, while the test runs */
    ctl_record(T.prog, 1);
    kick = 1;
    return 0;
}

static void test_end(void)
{
    if (!T.who) return;
    if (!T.playing) ctl_record(T.prog, 0);
    if (T.v >= 0) mx_stop(T.v);
    ctl_closed(T.prog);
    T.who = 0;
    kick = 1;
    ctl_changed();
    test_wipe();
}

static void level_end(void)
{
    if (!L.who) return;
    ctl_record(L.prog, 0);
    ctl_closed(L.prog);
    L.who = 0;
    kick = 1;
    ctl_changed();
}

/* SCTLIO_INLEVEL: id 0 stops */
long cap_level(void *who, int pid, uint32_t id)
{
    if (!id) { if (L.who == who) level_end(); return 0; }
    struct sdev *d = ds_by_id(DS_IN, id);
    if (!d || !d->present) return -ENOENT;
    if (L.who && L.who != who) return -EBUSY;
    if (!L.who) {
        L.who = who;
        L.prog = ctl_prog(pid);
        ctl_opened(L.prog, pid);
        ctl_record(L.prog, 1);
    }
    strlcpy(L.key, d->key, sizeof L.key);
    L.until = clock_ms() + LEVEL_MS;
    kick = 1;
    return 0;
}

void cap_test_stop(void *who) { if (T.who && T.who == who) test_end(); if (L.who && L.who == who) level_end(); }

static void test_tick(void)
{
    if (L.who && clock_ms() >= L.until) level_end();
    if (!T.who) { test_wipe(); return; }
    if (T.playing) { if (!mx_active(T.v)) test_end(); return; }
    if (T.n < TEST_MAX) return;
    T.playing = 1;
    ctl_record(T.prog, 0);
    T.v = mx_stream_start(T.pcm, TEST_MAX, 0, &T.t0, prog_g(T.prog));
    if (T.v < 0 || mx_stream_end(T.v, TEST_MAX) < 0) test_end();
}

/* ------------------------------------------------------------ the cycle */
static int test_dev = -2;               /* the device the microphone test records from this cycle */

static void out(int k, const int16_t *f, uint32_t n)
{
    if (T.who && !T.playing && k == test_dev) {
        uint32_t c = KMIN(n, TEST_MAX - T.n);
        memcpy(T.pcm + (size_t)T.n * 2, f, (size_t)c * 4);
        T.n += c;
    }
    alsa_captured(k, f, n);
}

static void silence(int k, uint64_t ns)
{
    static const int16_t z[480 * 2];
    uint64_t *last = k >= 0 ? &D[k].last_ns : &none_ns;
    uint64_t n = (ns - *last) * 48 / 1000000;
    if (n > 4800) n = 4800;
    *last = ns;
    for (; n; ) { uint32_t c = n < 480 ? (uint32_t)n : 480; out(k, z, c); n -= c; }
}

static void block(struct cdev *c, int16_t *f, uint32_t n)
{
    int pk[2] = { 0, 0 };
    for (uint32_t i = 0; i < n; i++) {
        if (c->gain != c->gain_to) c->gain += c->gain < c->gain_to ? KMIN(GSTEP, c->gain_to - c->gain) : -KMIN(GSTEP, c->gain - c->gain_to);
        for (int ch = 0; ch < 2; ch++) {
            int v = c->gain == G1 ? f[i * 2 + (uint32_t)ch] : (int)((int64_t)f[i * 2 + (uint32_t)ch] * c->gain / G1);
            f[i * 2 + (uint32_t)ch] = (int16_t)v;
            if (v < 0) v = -v;
            if (v > pk[ch]) pk[ch] = v;
        }
    }
    uint64_t ns = clock_ns();
    for (int ch = 0; ch < 2; ch++) c->peak[ch] = ns - c->peak_ns > 40000000ull ? KMIN(pk[ch], 32767) : KMAX(c->peak[ch], KMIN(pk[ch], 32767));
    if (ns - c->peak_ns > 40000000ull) c->peak_ns = ns;
}

void cap_kick(void) { kick = 1; }
int  cap_busy(void) { return D[0].on || D[1].on || T.who || T.pcm || L.who || alsa_recording(); }    /* idle-wake: recording, or a test */

/* d (a ds index) as device k and its input i; -1 */
static int dev_of(int d, int *i)
{
    *i = -1;
    if (d < 0 || ds_dev[DS_IN][d].hw < 0) return -1;
    int h = ds_dev[DS_IN][d].hw, k = h / 16;
    if (k >= NDEV || h % 16 >= D[k].nin) return -1;
    *i = h % 16;
    return k;
}

/* one wish for device k's input i: the default's beats the others; the first of those beats the rest */
static void wish(int *want, int *sel, int *by_def, int k, int i, int is_def)
{
    if (k < 0) return;
    int s = is_def && k == 0 && hold != i ? -1 : i;     /* the card's default: by its jacks unless chosen by hand */
    if (!want[k] || (is_def && !by_def[k])) { sel[k] = s; by_def[k] = is_def; }
    want[k] = 1;
}

void cap_tick(void)
{
    uint64_t now = clock_ms(), ns;
    test_tick();
    for (int k = 0; k < NDEV; k++) {
        struct cdev *c = &D[k];
        if (c->fd < 0) {
            if (now >= c->next_ms) {
                c->next_ms = now + RETRY_MS;
                c->fd = (int)dv_open(dpath[k], 2 | DV_O_CLOEXEC | DV_O_NONBLOCK, 0);
                if (c->fd >= 0) look(k);
            }
        } else if (kick || (!c->on && now >= c->next_ms)) {
            struct sndcap_info i;
            c->next_ms = now + LOOK_MS;
            if (dv_syscall(16, c->fd, SNDCAP_INFO, (long)&i, 0, 0, 0) < 0) away(k);
            else if (i.gen != c->inf.gen || kick) look(k);
        }
    }
    if (rescan) in_scan();
    kick = 0;
    /* who wants which device: every recording program, the microphone test (the default), the level test (its input) */
    int want[NDEV] = { 0, 0 }, sel[NDEV] = { -2, -2 }, by_def[NDEV] = { 0, 0 }, i, def = ds_pick(DS_IN);
    int any = alsa_route(), dk = dev_of(def, &i);
    for (int s = 0; s < any; s++) {
        int d = alsa_route_dev(s);
        if (d == -2) continue;                          /* not recording */
        int k = dev_of(d, &i);
        alsa_route_set(s, k);
        wish(want, sel, by_def, k, i, d == def);
    }
    test_dev = T.who && !T.playing ? dk : -2;
    if (test_dev >= 0) wish(want, sel, by_def, dk, i, 1);
    if (L.who) {
        struct sdev *ld = ds_find(DS_IN, L.key);
        int li, lk = ld && ld->present ? dev_of(ds_index(DS_IN, ld), &li) : -1;
        if (lk >= 0) wish(want, sel, by_def, lk, li, 0);
    }
    for (int k = 0; k < NDEV; k++) {
        struct cdev *c = &D[k];
        if (c->fd < 0) continue;
        if (want[k] && sel[k] != c->sel && sel[k] != -2) {          /* which input of it */
            if (set(k, SNDCAP_SELECT, sel[k], 0) >= 0) { c->sel = sel[k]; look(k); }
        }
        if (c->on && !want[k]) {
            dv_syscall(16, c->fd, SNDCAP_STOP, 0, 0, 0, 0);
            klog(KLOG_INFO, "dv-sound: the microphone is off (%s)", k ? "USB" : "the card's");
            c->on = 0;
            if (k == 0 && c->sel >= 0 && hold < 0 && set(k, SNDCAP_SELECT, -1, 0) >= 0) { c->sel = -1; look(k); }   /* by its jacks again */
            ctl_changed();
        }
        if (want[k] && !c->on) {
            apply(k);
            long r = dv_syscall(16, c->fd, SNDCAP_START, 0, 0, 0, 0);
            if (r == -ENODEV) { away(k); continue; }
            if (r >= 0) {
                c->on = 1;
                c->gain = c->gain_to;
                c->peak[0] = c->peak[1] = 0;
                c->last_ns = clock_ns();
                klog(KLOG_INFO, "dv-sound: the microphone is in use (%s)", k ? "USB" : "the card's");
                ctl_changed();
            }
        }
    }
    for (int k = 0; k < NDEV; k++) {
        struct cdev *c = &D[k];
        if (!c->on || c->fd < 0) continue;
        struct sndcap_pos p;
        if (dv_syscall(16, c->fd, SNDCAP_POS, (long)&p, 0, 0, 0) >= 0 && p.gen != c->inf.gen) look(k);      /* before its frames: another input, another mute */
        int16_t f[960 * 2];
        for (int j = 0; j < 60 && c->on && c->fd >= 0; j++) {
            long n = dv_read(c->fd, f, sizeof f);
            if (n == -ENODEV) { away(k); break; }
            if (n < 4) break;
            block(c, f, (uint32_t)n / 4);
            out(k, f, (uint32_t)n / 4);
            c->last_ns = clock_ns();
            if (n < (long)sizeof f) break;          /* discord-perf: it gave what it had; asking again only hears "nothing" */
        }
        memset(f, 0, sizeof f);
    }
    ns = clock_ns();
    for (int k = 0; k < NDEV; k++) {                /* a device that gives nothing (or did not start): its programs get silence by the clock */
        if (want[k] && !D[k].wanted) D[k].last_ns = ns;
        D[k].wanted = want[k];
        if (want[k] && ns - D[k].last_ns > QUIET_NS) { silence(k, ns); D[k].last_ns = ns - QUIET_NS + 5000000; }
    }
    if (alsa_route_none()) {                        /* programs with no input at all */
        if (!none_ns) none_ns = ns;
        if (ns - none_ns > QUIET_NS) { silence(-1, ns); none_ns = ns - QUIET_NS + 5000000; }
    } else none_ns = 0;
}

/* ------------------------------------------------------------ for ctl.c */
int cap_ninputs(void) { int n = 0; for (int k = 0; k < NDEV; k++) n += D[k].nin; return n; }

/* what a connected input is doing: SCTLF_* of the moment (in use, chosen, jack, records, boost) */
uint32_t cap_flags(const struct sdev *d)
{
    int i, k = dev_of(ds_index(DS_IN, d), &i);
    if (k < 0) return 0;
    const struct cdev *c = &D[k];
    const struct sndcap_input *x = &c->in[i];
    int def = ds_pick(DS_IN), di, dk = dev_of(def, &di), use = 0;
    /* in use: the default route's input; on the card by its jacks (not chosen by hand) the one the chip uses */
    if (dk == k) use = k == 0 && hold != di && c->inf.active >= 0 ? c->inf.active == i : di == i;
    int recs = c->on && c->inf.active == i;
    return (recs && !use ? SCTLF_APART : 0) | (use ? SCTLF_IN_USE : 0) | (k == 0 && hold == i ? SCTLF_CHOSEN : 0) | (x->flags & SNDCAPF_SENSE ? SCTLF_JACK : 0) |
           (x->flags & SNDCAPF_SENSE && x->flags & SNDCAPF_PLUGGED ? SCTLF_PLUGGED : 0) | (recs ? SCTLF_RECORDS : 0) |
           (x->boost_max ? SCTLF_BOOST : 0);
}

/* app-audio (SCTLIO_ROUTE): where a program's own input records: SCTLR_IN_MAIN it is the one in use, SCTLR_IN_APART it is on
 * another device, which records it (or would: nothing else holds that device to another input); 0 the one in use meanwhile */
int cap_route_state(const struct prog *p)
{
    struct sdev *d = p && p->in[0] ? ds_find(DS_IN, p->in) : 0;
    if (!d || !d->present) return 0;
    if (cap_flags(d) & SCTLF_IN_USE) return SCTLR_IN_MAIN;
    int i, k = dev_of(ds_index(DS_IN, d), &i), di, dk = dev_of(ds_pick(DS_IN), &di);
    if (k < 0 || D[k].fd < 0) return 0;
    if (k == dk) return 0;                                      /* one input a device: the one in use's */
    return !D[k].on || D[k].inf.active == i ? SCTLR_IN_APART : 0;
}

/* app-audio's key of an input ("in" and its nid in hex; a USB one's nid is SNDCAP_USB_NID and up): the key devs.c has
 * for it now, if it is there.  1: key holds it */
int cap_alias(const char *old, char *key, size_t cap)
{
    char *e;
    if (strncmp(old, "in", 2) || !old[2]) return 0;
    long nid = kstrtol(old + 2, &e, 16);
    if (*e || nid < SNDCAP_USB_NID) return 0;                  /* the card's "in19" is its key already */
    for (int i = 0; i < D[1].nin; i++)
        if (D[1].in[i].nid == nid) {
            struct sdev *d = rec_of(1, i);
            if (!d) return 0;
            strlcpy(key, d->key, cap);
            return 1;
        }
    return 0;
}

/* the input in use's id (STATE), 0 none */
uint32_t cap_in_use(void)
{
    for (int j = 0; j < DS_N; j++) if (ds_dev[DS_IN][j].used && ds_dev[DS_IN][j].present && (cap_flags(&ds_dev[DS_IN][j]) & SCTLF_IN_USE)) return ds_dev[DS_IN][j].id;
    return 0;
}

/* chosen by hand (default or use now) on the card: it holds against the jacks until one changes */
void cap_chosen(const struct sdev *d)
{
    int i, k = dev_of(ds_index(DS_IN, d), &i);
    hold = k == 0 ? i : -1;
    kick = 1;
}

/* a value of a connected input changed (volume, mute: devs.c has it): boost goes to the chip */
long cap_set(const struct sdev *d, int what)
{
    int i, k = dev_of(ds_index(DS_IN, d), &i);
    if (k >= 0 && what == SCTL_BOOST) {
        if (!D[k].in[i].boost_max) return -EINVAL;
        long r = set(k, SNDCAP_BOOST, i, D[k].in[i].boost_max * d->boost / 100);
        if (r < 0) return r;
    }
    if (k >= 0) apply(k);
    kick = 1;
    return 0;
}

int cap_has_boost(const struct sdev *d)
{
    int i, k = dev_of(ds_index(DS_IN, d), &i);
    return k >= 0 && D[k].in[i].boost_max;
}

/* each recording input's peak: fn(id, pk) */
void cap_peaks(void (*fn)(void *ctx, uint32_t id, const int pk[2]), void *ctx)
{
    for (int k = 0; k < NDEV; k++) {
        const struct cdev *c = &D[k];
        if (!c->on || c->inf.active < 0 || c->inf.active >= c->nin) continue;
        struct sdev *d = rec_of(k, c->inf.active);
        if (d) fn(ctx, d->id, c->peak);
    }
}

/* the old "in PIN VOLUME MUTED BOOST" lines of mixer.conf: the card's pins are "in<pin>" now; a USB one (0x100 and up) was any USB input */
void cap_conf(const char *l)
{
    char *e, key[16];
    long v[4] = { 0, 100, 0, 0 };
    for (int i = 0; i < 4; i++) {
        v[i] = kstrtol(l, &e, 10);
        if (e == l) return;
        l = e;
    }
    if (v[0] <= 0 || v[1] < 0 || v[1] > 100 || v[3] < 0 || v[3] > 100) return;
    if (v[0] >= SNDCAP_USB_NID) strlcpy(key, "usb", sizeof key);
    else ksnprintf(key, sizeof key, "in%x", (unsigned)v[0]);
    ds_legacy(DS_IN, key, (int)v[1], v[2] != 0, 0, (int)v[3]);
}

/* the same for an older dv-sound: the card's inputs */
int cap_conf_put(char *b, int cap)
{
    int n = 0;
    for (int j = 0; j < DS_N && n < cap; j++) {
        const struct sdev *d = &ds_dev[DS_IN][j];
        char *e;
        if (!d->used || strncmp(d->key, "in", 2) || strchr(d->key, '.')) continue;
        long nid = kstrtol(d->key + 2, &e, 16);
        if (*e || nid <= 0) continue;
        n += ksnprintf(b + n, (size_t)(cap - n), "in %ld %d %d %d\n", nid, d->volume, d->muted, d->boost);
    }
    return n < cap ? n : cap;
}
