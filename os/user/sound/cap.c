/* cap.c -- recording in dv-sound: the driver's /dev/snd/dvcap (docs/sound-capture.md) is one input for
 * one file; here it becomes one for every program that asks (alsa.c's pcmC0D0c), with a volume, mute and boost for
 * each input, kept in mixer.conf by the codec's pin.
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

static int fd = -1;
static uint64_t next_ms;                /* the next look at the device */
static struct sndcap_info inf;
static struct sndcap_input in[NIN];
static int nin;
static int on;                          /* we have it recording */
static int kick;
static uint64_t last_ns;                /* the last frame (or silence) went out */
static int32_t gain, gain_to;           /* Q14, moves at most a step a frame: full scale in 2 ms */
#define G1    16384
#define GSTEP (G1 / 96)
static int peak[2];
static uint64_t peak_ns;

/* what the owner set, by pin; there may be more than this machine has now */
static struct kept { int nid, volume, muted, boost; } kept[16];
static int nkept;

static struct kept *keep(int nid)
{
    for (int i = 0; i < nkept; i++) if (kept[i].nid == nid) return &kept[i];
    if (nkept == (int)(sizeof kept / sizeof kept[0])) nkept--;
    kept[nkept] = (struct kept){ nid, 100, 0, 0 };
    return &kept[nkept++];
}

static long set(int what, int input, int value)
{
    struct sndcap_set s = { what, input, value, 0 };
    return fd < 0 ? -ENODEV : dv_syscall(16, fd, SNDCAP_SET, (long)&s, 0, 0, 0);
}

/* the values of the input in use */
static void apply(void)
{
    if (inf.active < 0 || inf.active >= nin) return;
    struct kept *k = keep(in[inf.active].nid);
    if (inf.muted != k->muted) set(SNDCAP_MUTE, 0, k->muted);
    gain_to = k->muted ? 0 : (int32_t)(snd_cubic_q16(k->volume) >> 2);
    if (k->muted) gain = 0;             /* at once */
}

static void away(void)
{
    if (fd >= 0) { dv_close(fd); ctl_changed(); }
    fd = -1;
    on = 0;
    nin = 0;
    memset(&inf, 0, sizeof inf);
    next_ms = clock_ms() + 100;         /* an update of the add-on: it is back soon */
}

/* what the driver says now */
static void look(void)
{
    static uint32_t plugged;
    int first = nin == 0;
    if (dv_syscall(16, fd, SNDCAP_INFO, (long)&inf, 0, 0, 0) < 0 || inf.abi != SNDCAP_ABI) { away(); next_ms = clock_ms() + RETRY_MS; return; }
    uint32_t p = 0;
    int n = 0;
    for (int i = 0; i < inf.ninputs && i < NIN; i++) {
        in[n].index = i;
        if (dv_syscall(16, fd, SNDCAP_INPUT, (long)&in[n], 0, 0, 0) < 0) continue;
        in[n].name[sizeof in[n].name - 1] = 0;
        if (in[n].flags & SNDCAPF_PLUGGED) p |= 1u << i;
        n++;
    }
    nin = n;
    if (first) for (int i = 0; i < nin; i++) if (in[i].boost_max) set(SNDCAP_BOOST, i, in[i].boost_max * keep(in[i].nid)->boost / 100);
    if (!first && p != plugged && inf.selected >= 0) { set(SNDCAP_SELECT, -1, 0); kick = 1; }      /* the choice holds until a jack changes */
    plugged = p;
    apply();
    ctl_changed();
}

static void out(const int16_t *f, uint32_t n);

static void silence(uint64_t ns)
{
    static const int16_t z[480 * 2];
    uint64_t n = (ns - last_ns) * 48 / 1000000;
    if (n > 4800) n = 4800;
    last_ns = ns;
    for (; n; ) { uint32_t c = n < 480 ? (uint32_t)n : 480; out(z, c); n -= c; }
}

/* ------------------------------------------------------------ the test: record, play once, wipe */
static struct { void *who; struct prog *prog; int16_t *pcm; uint32_t n; int playing; mx_stream v; uint64_t t0; } T = { .v = -1 };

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
    if (!nin) return -ENODEV;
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

void cap_test_stop(void *who) { if (T.who && T.who == who) test_end(); }

static void test_tick(void)
{
    if (!T.who) { test_wipe(); return; }
    if (T.playing) { if (!mx_active(T.v)) test_end(); return; }
    if (T.n < TEST_MAX) return;
    T.playing = 1;
    ctl_record(T.prog, 0);
    T.v = mx_stream_start(T.pcm, TEST_MAX, 0, &T.t0, prog_g(T.prog));
    if (T.v < 0 || mx_stream_end(T.v, TEST_MAX) < 0) test_end();
}

/* ------------------------------------------------------------ the cycle */
static void out(const int16_t *f, uint32_t n)
{
    if (T.who && !T.playing) {
        uint32_t c = KMIN(n, TEST_MAX - T.n);
        memcpy(T.pcm + (size_t)T.n * 2, f, (size_t)c * 4);
        T.n += c;
    }
    alsa_captured(f, n);
}

static void block(int16_t *f, uint32_t n)
{
    int pk[2] = { 0, 0 };
    for (uint32_t i = 0; i < n; i++) {
        if (gain != gain_to) gain += gain < gain_to ? KMIN(GSTEP, gain_to - gain) : -KMIN(GSTEP, gain - gain_to);
        for (int c = 0; c < 2; c++) {
            int v = gain == G1 ? f[i * 2 + (uint32_t)c] : (int)((int64_t)f[i * 2 + (uint32_t)c] * gain / G1);
            f[i * 2 + (uint32_t)c] = (int16_t)v;
            if (v < 0) v = -v;
            if (v > pk[c]) pk[c] = v;
        }
    }
    uint64_t ns = clock_ns();
    for (int c = 0; c < 2; c++) peak[c] = ns - peak_ns > 40000000ull ? KMIN(pk[c], 32767) : KMAX(peak[c], KMIN(pk[c], 32767));
    if (ns - peak_ns > 40000000ull) peak_ns = ns;
}

void cap_kick(void) { kick = 1; }

void cap_tick(void)
{
    uint64_t now = clock_ms(), ns;
    test_tick();
    int want = alsa_recording() || (T.who && !T.playing);
    if (fd < 0) {
        if (now >= next_ms) {
            next_ms = now + RETRY_MS;
            fd = (int)dv_open(SNDCAP_DEV, 2 | DV_O_CLOEXEC | DV_O_NONBLOCK, 0);
            if (fd >= 0) look();
        }
    } else if (kick || (!on && now >= next_ms)) {
        struct sndcap_info i;
        next_ms = now + LOOK_MS;
        if (dv_syscall(16, fd, SNDCAP_INFO, (long)&i, 0, 0, 0) < 0) away();
        else if (i.gen != inf.gen || kick) look();
    }
    kick = 0;
    if (fd >= 0 && want != on && (!want || nin)) {
        if (want) apply();
        long r = dv_syscall(16, fd, want ? SNDCAP_START : SNDCAP_STOP, 0, 0, 0, 0);
        if (r == -ENODEV) away();
        else if (r >= 0 || !want) {
            on = want;
            gain = gain_to;
            peak[0] = peak[1] = 0;
            last_ns = clock_ns();
            klog(KLOG_INFO, "dv-sound: the microphone is %s", on ? "in use" : "off");
        }
    }
    static int wanted;
    if (want && !wanted) last_ns = clock_ns();
    wanted = want;
    if (!want) return;
    if (on) {
        struct sndcap_pos p;
        if (dv_syscall(16, fd, SNDCAP_POS, (long)&p, 0, 0, 0) >= 0 && p.gen != inf.gen) look();      /* before its frames: another input, another mute */
        int16_t f[960 * 2];
        for (int k = 0; k < 60 && fd >= 0; k++) {
            long n = dv_read(fd, f, sizeof f);
            if (n == -ENODEV) { away(); break; }
            if (n < 4) break;
            block(f, (uint32_t)n / 4);
            out(f, (uint32_t)n / 4);
            last_ns = clock_ns();
        }
        memset(f, 0, sizeof f);
    }
    ns = clock_ns();
    if (ns - last_ns > QUIET_NS) { silence(ns); last_ns = ns - QUIET_NS + 5000000; }
}

/* ------------------------------------------------------------ for ctl.c */
int cap_ninputs(void) { return nin; }

void cap_item(int i, struct sctl_item *t)
{
    memset(t, 0, sizeof *t);
    if (i < 0 || i >= nin) return;
    struct kept *k = keep(in[i].nid);
    ksnprintf(t->key, sizeof t->key, "in%x", (unsigned)in[i].nid);
    strlcpy(t->name, in[i].name, sizeof t->name);
    t->id = ctl_id(SCTL_INPUT, t->key);
    t->kind = SCTL_INPUT;
    t->volume = k->volume;
    t->muted = k->muted;
    t->boost = k->boost;
    int use = i == inf.active;
    t->flags = (use ? SCTLF_IN_USE : 0) | (inf.selected == i ? SCTLF_CHOSEN : 0) | (in[i].flags & SNDCAPF_SENSE ? SCTLF_JACK : 0) |
               (in[i].flags & SNDCAPF_SENSE && in[i].flags & SNDCAPF_PLUGGED ? SCTLF_PLUGGED : 0) | (use && on ? SCTLF_RECORDS : 0) |
               (in[i].boost_max ? SCTLF_BOOST : 0);
}

long cap_select(int i)
{
    if (i >= nin) return -EINVAL;
    long r = set(SNDCAP_SELECT, i, 0);
    if (r >= 0) kick = 1;
    return r;
}

long cap_set(int i, int what, int v)
{
    if (i < 0 || i >= nin) return -EINVAL;
    struct kept *k = keep(in[i].nid);
    if (what == SCTL_VOLUME) k->volume = v < 0 ? 0 : v > 100 ? 100 : v;
    else if (what == SCTL_MUTE) k->muted = v != 0;
    else if (what == SCTL_BOOST && in[i].boost_max) {
        k->boost = v < 0 ? 0 : v > 100 ? 100 : v;
        long r = set(SNDCAP_BOOST, i, in[i].boost_max * k->boost / 100);
        if (r < 0) return r;
    } else return -EINVAL;
    apply();
    kick = 1;
    return 0;
}

uint32_t cap_peak(int pk[2])
{
    pk[0] = on ? peak[0] : 0;
    pk[1] = on ? peak[1] : 0;
    if (!on || inf.active < 0 || inf.active >= nin) return 0;
    struct sctl_item t;
    cap_item(inf.active, &t);
    return t.id;
}

/* "in PIN VOLUME MUTED BOOST" */
void cap_conf(const char *l)
{
    char *e;
    long v[4] = { 0, 100, 0, 0 };
    for (int i = 0; i < 4; i++) {
        v[i] = kstrtol(l, &e, 10);
        if (e == l) return;
        l = e;
    }
    if (v[0] <= 0 || v[1] < 0 || v[1] > 100 || v[3] < 0 || v[3] > 100) return;
    *keep((int)v[0]) = (struct kept){ (int)v[0], (int)v[1], v[2] != 0, (int)v[3] };
}

int cap_conf_put(char *b, int cap)
{
    int n = 0;
    for (int i = 0; i < nkept; i++)
        if (kept[i].volume != 100 || kept[i].muted || kept[i].boost)
            n += ksnprintf(b + n, (size_t)(cap - n), "in %d %d %d %d\n", kept[i].nid, kept[i].volume, kept[i].muted, kept[i].boost);
    return n;
}
