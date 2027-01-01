/* dv_sound.c -- dv-sound, the sound daemon (the mixer and the
 * devices).  Protocols: kernel/devsnd.h,
 * kernel/uchr.h; the parts: dvs.h.
 *
 * The kernel starts it with the desktop (manifest dvsound, NoDisplay) and
 * again if it ends.  It
 *   - holds the DMA ring (/dev/snd/dvhw, HWIO_MIXER, mmap) and mixes every
 *     stream into it with the master volume (the cubic curve) and mute,
 *     2 ms ramps between gains: the kernel's old stream mixer, moved here
 *     (mix_*: written ~200 ms ahead of the DMA engine, a change re-rendered
 *     from 5 ms past it; a stream written whole -- an event sound -- is mixed
 *     to its end at once, so it plays out even if dv-sound stops);
 *   - serves through the kernel's pass-through (/dev/uchr) /dev/snd/dvsnd
 *     (streams of ring-3 programs: play, the terminal's bell) and the ALSA
 *     card Linux programs play through (/dev/snd/controlC0, pcmC0D0p:
 *     alsa.c);
 *   - plays the event sounds (/usr/share/sounds/devios/NAME.wav) the kernel
 *     queues on /dev/snd/dvhw and programs ask for (SNDIO_EVENT), unless
 *     muted or event sounds are off (the boot chime also needs startup=1);
 *     the startup sound waits for the desktop's arrival (chime_*: below);
 *     never for a window that opens (SOUND_EV_OPEN: the owner wants it quiet);
 *     the same event twice within 100 ms plays once.  The kernel's events
 *     are answered (HWIO_EVDONE: how long it plays);
 *   - gives each program and output its own volume, serves /dev/snd/dvctl (ctl.c);
 *   - netaudio: hands one program a copy of the mix before the output's
 *     volume (the tap: SNDIO_TAP, tap_*), and on its word keeps this
 *     computer quiet while it is open (dv-netaudio);
 *   - equalizer: runs each output's mix through the equalizer (eq.c, set by
 *     eqctl.c) after the tap's copy, before the output's volume (eq_*);
 *   - loads /etc/devios/sound.conf into the kernel's settings at start and
 *     saves them when someone changes them (SNDM_STATE).
 * Killed, it leaves silence (the kernel zeroes what the DMA engine passed)
 * after what it had mixed ahead; programs' sound files fail with ENODEV until
 * the kernel has started it again. */
#include "snd.h"
#include "sound.h"
#include "devsnd.h"
#include "uchr.h"
#include "dvs.h"
#include "eq.h"
#include "sndctl.h"
#include "klib.h"
#include "vfs.h"
#include "debug.h"
#include "clock.h"
#include "dvsys.h"

#define NV          16
#define LEAD        (48 * 200)      /* mixed ahead of the DMA engine */
#define REFILL      (48 * 10)
#define MARGIN      240             /* a change is heard 5 ms after it */
#define GUARD       (2 * MARGIN)
#define RAMP        96              /* 2 ms */
#define CHUNK       256
#define CYCLE_MS    5
#define CYCLE_MIN_NS 2000000ull     /* discord-perf: the cycle at most this often while requests come in */
#define IDLE_MS     1000            /* idle-wake: the wait while nothing needs the cycle (the kernel ends it for its records) */
#define LINGER_MS   2000            /* ... from this long after something last did (a program "plays" until 500 ms after) */
#define NFILES      UCHR_FILES
#define NDEFER      16
#define NORPH       8

static int dbg;                     /* sound.debug=1: every request and its answer in the log */

static const char *const ev_name[SOUND_EV_COUNT] = {
    "boot", "click", "open", "close", "notify", "error", "bell", "shutdown"
};

static long ioc(int fd, uint32_t req, long arg) { return dv_syscall(16, fd, (long)req, arg, 0, 0, 0); }

/* ================================================================ the ring */
static int hwfd = -1, ucfd = -1;
static uint32_t ringf, hwgen = ~0u;
static uint64_t pos_ns;
static struct sndhw_info st;        /* the settings as last applied */

/* app-audio (docs/sound-routes.md): the OUTPUTS dv-sound mixes into.  0 is the main ring, the one the output in use plays
 * (sound.ko's DMA ring); 1 + k is sound.ko's slot k's side ring (devsnd.h HWIO_SIDE): another output of a USB device that
 * plays beside the main one.  Each has its own time (its device's position), its own mix of the streams sent to it and
 * its own gain.  A program's streams go where its route says (ctl.c, mixer.conf), when that output can play apart now;
 * else, and the event sounds always, to the main ring.  A stream's frame numbers are its output's; one that moves to
 * another output (a route changed, a side stopped) keeps its own numbers for its program (voice.shift) */
#define NOR       (1 + SNDHW_NSLOT)
#define SIDE_BASE (1ull << 40)      /* a side's frame numbers start here, so t0 = now - k0 of a long stream stays above 0 */
struct outr {
    int16_t *dma;                   /* ringf stereo frames: frame a is in slot (a + ring_off) % ringf */
    uint32_t ring_off, gen;
    int on;                         /* main: a driver is attached (else time stands still); side: its ring plays */
    uint64_t stop_at;               /* a side nobody is routed to any more: it stops once it played to here (what was mixed) */
    uint64_t played, written;       /* the device's frame; mixed up to here */
    struct gramp ramp[2];           /* the output's gain, left and right: Q16 */
    int32_t gt[2];                  /* a side's gain to have (its output's volume, mute, balance: ctl.c) */
};
static struct outr orr[NOR];
#define M (&orr[0])
#define SLOT(o, a) ((uint32_t)(((a) + (o)->ring_off) % ringf))
static int nside, sides_ok = 1, routes_dirty;
static void routes_apply(void);   /* sides on; sound.ko has them; look at the routes in the next cycle */
static uint64_t routes_retry_ms;

/* netaudio: the tap, a copy of the mix before the output's gain (SNDIO_TAP, devsnd.h).  render() writes
 * frame f into slot f % tapn as it writes the DMA ring; a frame the mixer skips (nothing played: `written` moves on without
 * render) is zeroed, so every frame the ring holds is what was mixed.  tapn = the DMA ring + 1 s: the mixer is never more
 * than the DMA ring ahead, so a reader that keeps within a second of `end` never loses a frame.  app-audio: the main mix
 * only (what is routed to another output is not in it). */
static int16_t *tap;
static uint32_t tapn, tapgen;
static uint64_t tap_bytes, tap_from;  /* the ring holds frames from tap_from on */
static void *tap_owner;               /* its /dev/snd/dvsnd file */
static int tap_quiet;                 /* SNDT_QUIET: the output is silent while the tap is open */

/* equalizer: each output's own filters (eq.c) on its mix, after the tap's copy (a computer that gets
 * the tap has its own equalizer), before its gain.  Its memory (the premix and the states: ~1.5 MB) comes with the first
 * setting that is not flat, for the outputs that play then.  A part the mixer renders again leaves what follows it out of
 * step with the filters (eq_out_stale): each cycle renders that again before the device gets within EQ_AHEAD of it */
#define EQ_AHEAD  (48 * 20)
static struct eq_out eqo[NOR];
static int eq_have[NOR];
static struct eq_setting eq_want;
static uint32_t eq_rate;
static int eq_nomem_said;
static uint32_t mix_rate(void) { return st.rate ? st.rate : 48000; }
uint32_t mx_rate(void) { return mix_rate(); }
static int eq_on(int i) { return eq_have[i] && eqo[i].nseg; }

static void tap_zero(uint64_t a, uint64_t b)
{
    if (!tap || b <= a) return;
    if (b - a > tapn) a = b - tapn;
    while (a < b) {
        uint32_t s = (uint32_t)(a % tapn), n = b - a < tapn - s ? (uint32_t)(b - a) : tapn - s;
        memset(tap + (size_t)s * 2, 0, (size_t)n * 4);
        a += n;
    }
}

/* app-audio: the sides' time from the kernel; one it stopped (unplugged, made the main output) loses its streams in the
 * next cycle (mx_routes) */
static void side_refresh(void)
{
    struct sndhw_sides ss;
    memset(&ss, 0, sizeof ss);
    if (ioc(hwfd, HWIO_SIDES, (long)&ss) < 0) return;
    for (int k = 0; k < SNDHW_NSLOT; k++) {
        struct outr *o = &orr[1 + k];
        if (!o->on) continue;
        if (k >= (int)ss.n || !ss.s[k].on || ss.s[k].gen != o->gen) {
            o->on = 0;
            nside--;
            routes_dirty = 1;
            klog(KLOG_INFO, "dv-sound: output slot %d stopped playing apart: its programs go to the main output", k);
            continue;
        }
        o->played = ss.s[k].pos + SIDE_BASE;
        if (o->written < o->played) o->written = o->played;    /* the kernel zeroed what the device passed */
    }
}

/* the DMA position from the kernel (a system call; at most every 0.5 ms) */
static void pos_refresh(int force)
{
    uint64_t now = dv_mono_ns();
    if (!force && now - pos_ns < 500000)
        return;
    struct sndhw_pos p;
    memset(&p, 0, sizeof p);
    if (ioc(hwfd, HWIO_POS, (long)&p) < 0)
        return;
    pos_ns = now;
    M->on = p.attached;
    if (p.gen != hwgen) {               /* a driver attached or left: what was mixed may be gone */
        hwgen = p.gen;
        M->ring_off = p.ring_off;
        M->written = p.pos;
        tapgen++;                       /* the tap's frame numbers start over with these */
        tap_from = p.pos;
        if (eq_have[0]) eq_out_change(&eqo[0], 0, &eq_want, 0, 0);    /* equalizer: and its (nothing is mixed ahead) */
    }
    M->played = p.pos;
    if (M->written < M->played) {
        tap_zero(M->written, M->played);
        M->written = M->played;         /* the kernel zeroed what the DMA passed */
    }
    if (nside) side_refresh();
}

uint64_t mx_now(void)
{
    pos_refresh(0);
    return M->played;
}

/* ================================================================ the mixer */
struct voice {
    const int16_t *pcm;       /* the stream's ring: n stereo frames */
    uint32_t n, gen;
    uint64_t t0, tend;        /* in its output's frames */
    uint64_t shift;           /* app-audio: its program's frame numbers are its output's minus this (it moved) */
    int o;                    /* app-audio: its output (orr) */
    struct gramp *g;          /* its program's gain */
    char dev[48];             /* sounddevs: the output its stream picked (an ALSA subdevice: Discord's sink), "" its program's */
};
static struct voice vc[NV];
static uint32_t vgen;
static struct gramp g_plain = { 0, G_ONE, G_ONE };

static int32_t gain_target(const struct outr *o, int c)
{
    if (o != M) return tap_quiet ? 0 : o->gt[c];
    int64_t g = st.muted || tap_quiet ? 0 : (int64_t)snd_cubic_q16(st.volume);   /* netaudio: quiet here while the tap sends it */
    int b = c ? -ctl_balance() : ctl_balance();              /* to the right: the left goes down */
    return (int32_t)(b > 0 ? g * (100 - b) / 100 : g);
}

static int32_t gain_at(const struct gramp *r, uint64_t t)
{
    if (t <= r->t) return r->from;
    if (t >= r->t + RAMP) return r->to;
    return r->from + (int32_t)((int64_t)(r->to - r->from) * (int64_t)(t - r->t) / RAMP);
}

static void flush(const void *p, size_t n)
{
    uintptr_t a = (uintptr_t)p & ~(uintptr_t)63, e = (uintptr_t)p + n;
    for (; a < e; a += 64)
        __asm__ volatile("clflush (%0)" : : "r"(a) : "memory");
    __asm__ volatile("mfence" : : : "memory");
}

static void mix_voice(const struct voice *v, uint64_t a, uint32_t n, int32_t *acc)
{
    uint64_t s = (int64_t)(v->t0 - a) > 0 ? v->t0 : a, e = a + n < v->tend ? a + n : v->tend;
    if (s >= e) return;
    int32_t *p = acc + (s - a) * 2;
    uint32_t i = (uint32_t)((s - v->t0) % v->n);
    int32_t g = gain_at(v->g, s);
    if (g != G_ONE || g != gain_at(v->g, e)) {               /* not at 100 %, or on the way to or from it */
        int ramping = g != gain_at(v->g, e);
        if (!g && !ramping) return;
        for (uint64_t t = s; t < e; t++, p += 2) {
            const int16_t *x = v->pcm + i * 2;
            if (ramping) g = gain_at(v->g, t);
            p[0] += (x[0] * g) >> 6;
            p[1] += (x[1] * g) >> 6;
            if (++i == v->n) i = 0;
        }
        return;
    }
    for (uint64_t t = s; t < e; t++, p += 2) {
        const int16_t *x = v->pcm + i * 2;
        p[0] += x[0] << 8;
        p[1] += x[1] << 8;
        if (++i == v->n) i = 0;
    }
}

static void render(struct outr *o, uint64_t a, uint64_t b)
{
    int32_t acc[CHUNK * 2];
    int oi = (int)(o - orr);
    if (!o->dma) return;
    while (a < b) {
        uint32_t n = b - a > CHUNK ? CHUNK : (uint32_t)(b - a);
        for (uint32_t i = 0; i < n * 2; i++) acc[i] = 0;
        for (int k = 0; k < NV; k++)
            if (vc[k].pcm && vc[k].o == oi) mix_voice(&vc[k], a, n, acc);
        if (tap && o == M) {                                /* netaudio: the mix before the output's gain (acc is Q8) */
            uint32_t ts = (uint32_t)(a % tapn);
            for (uint32_t i = 0; i < n; i++) {
                for (int c = 0; c < 2; c++) {
                    int32_t s = (acc[i * 2 + c] + 128) >> 8;
                    tap[(size_t)ts * 2 + c] = (int16_t)KCLAMP(s, -32768, 32767);
                }
                if (++ts == tapn) ts = 0;
            }
        }
        if (eq_on(oi)) eq_out_run(&eqo[oi], a, n, acc);    /* equalizer: after the tap's copy, before the gain */
        uint32_t slot = SLOT(o, a), s0 = slot;
        int ramping = a < o->ramp[0].t + RAMP && a + n > o->ramp[0].t;
        int64_t g[2] = { gain_at(&o->ramp[0], a), gain_at(&o->ramp[1], a) };
        for (uint32_t i = 0; i < n; i++) {
            if (ramping) { g[0] = gain_at(&o->ramp[0], a + i); g[1] = gain_at(&o->ramp[1], a + i); }
            for (int c = 0; c < 2; c++) {
                int64_t s = ((int64_t)acc[i * 2 + c] * g[c] + (1 << 23)) >> 24;
                o->dma[slot * 2 + c] = (int16_t)KCLAMP(s, -32768, 32767);
            }
            if (++slot == ringf) {
                flush(o->dma + s0 * 2, (ringf - s0) * 4);
                slot = s0 = 0;
            }
        }
        flush(o->dma + s0 * 2, (slot - s0) * 4);
        a += n;
    }
}

static int any_voice_on(int oi)
{
    for (int k = 0; k < NV; k++) if (vc[k].pcm && vc[k].o == oi) return 1;
    return 0;
}
static int any_voice(void)
{
    for (int k = 0; k < NV; k++) if (vc[k].pcm) return 1;
    return 0;
}

static void retire(void)
{
    for (int k = 0; k < NV; k++)
        if (vc[k].pcm && vc[k].tend <= orr[vc[k].o].played) vc[k].pcm = 0;
}

/* mix output o up to want (never within MARGIN of its device, never a lap ahead) */
static void extend(struct outr *o, uint64_t want)
{
    uint64_t lim = o->played + ringf - GUARD, lo = o->played + MARGIN;
    if (want > lim) want = lim;
    if (o->written < lo) {
        if (o == M) tap_zero(o->written, lo);   /* never mixed: silence */
        o->written = lo;
    }
    if (want > o->written) {
        render(o, o->written, want);
        o->written = want;
    }
}

/* re-render what is mixed from MARGIN past the device's position on */
static void remix(struct outr *o)
{
    uint64_t t = o->played + MARGIN;
    if (o->written > t) render(o, t, o->written);
}

static struct voice *voice_of(mx_stream v)
{
    if (v < 0) return 0;
    struct voice *x = &vc[v % NV];
    return x->pcm && x->gen == (uint32_t)v / NV ? x : 0;
}

void mx_stop(mx_stream v)
{
    struct voice *x = voice_of(v);
    if (!x) return;
    struct outr *o = &orr[x->o];
    pos_refresh(1);
    uint64_t t = o->played + MARGIN;
    if (x->tend > t) {
        x->tend = x->t0 > t ? x->t0 : t;
        remix(o);
    }
    x->pcm = 0;
}

int mx_active(mx_stream v)
{
    struct voice *x = voice_of(v);
    if (!x) return 0;
    pos_refresh(0);
    retire();
    return x->pcm != 0;
}

/* app-audio: the frame the stream's output is at, in the stream's own numbers (mx_now() for one on the main output); a
 * stream that ended: as it was when it ended, as long as its slot is not used again */
uint64_t mx_vnow(mx_stream v)
{
    pos_refresh(0);
    if (v < 0) return M->played;
    const struct voice *x = &vc[v % NV];
    if (x->gen != (uint32_t)v / NV) return M->played;
    return orr[x->o].played - x->shift;
}

/* the output a stream goes to now: the one it picked, else its program's route, if that one plays apart; else the main one */
static int route_of(const struct voice *x)
{
    int k = x->dev[0] ? ctl_dev_route(x->dev) : x->g && x->g != &g_plain ? ctl_route(x->g) : -1;
    return k >= 0 && k < SNDHW_NSLOT && orr[1 + k].on && !orr[1 + k].stop_at ? 1 + k : 0;
}

/* sounddevs: a stream that picked an output wants slot k to play apart: 1 and that output's values */
static const char *start_dev;         /* the stream being started picked this one */
static int voice_side_want(int k, int *volume, int *muted, int *balance)
{
    for (int i = 0; i <= NV; i++) {
        const char *d = i < NV ? (vc[i].pcm ? vc[i].dev : "") : start_dev ? start_dev : "";
        if (d[0] && ctl_dev_route(d) == k) return ctl_dev_values(d, volume, muted, balance);
    }
    return 0;
}

mx_stream mx_stream_start(const int16_t *ring48, uint32_t n, uint64_t k0, uint64_t *t0, struct gramp *g)
{
    return mx_stream_start_dev(ring48, n, k0, t0, g, "");
}

mx_stream mx_stream_start_dev(const int16_t *ring48, uint32_t n, uint64_t k0, uint64_t *t0, struct gramp *g, const char *dev)
{
    if (!M->dma || !st.ready) return -ENODEV;
    if (!ring48 || !n) return -EINVAL;
    int dk = dev && *dev ? ctl_dev_route(dev) : -1;
    if (dk >= 0 && dk < SNDHW_NSLOT && !orr[1 + dk].on) { start_dev = dev; routes_dirty = 1; }    /* its output's side, before its first frame */
    if (routes_dirty) routes_apply();   /* app-audio: a route just set is this stream's */
    start_dev = 0;
    pos_refresh(1);
    retire();
    int k = 0;
    while (k < NV && vc[k].pcm) k++;
    if (k == NV) return -EBUSY;
    struct voice *x = &vc[k];
    x->n = n;
    x->g = g ? g : &g_plain;
    strlcpy(x->dev, dev ? dev : "", sizeof x->dev);
    x->o = route_of(x);
    x->shift = 0;
    x->gen = ++vgen & 0x7FFFFFF;
    x->t0 = orr[x->o].played + MARGIN - k0;     /* frame k0 (the next one to play) 5 ms from now */
    x->tend = x->t0 + k0;               /* nothing to play yet */
    x->pcm = ring48;
    *t0 = x->t0;
    return (mx_stream)(x->gen * NV + (uint32_t)k);
}

/* frames [from, k) of the stream are (re)written and k is its end: 0, or
 * -ENOENT when the voice has ended (played passed its end).  Mixes ahead to
 * the end when `ahead` (as far as the ring holds), else the usual lead. */
static int stream_write(mx_stream v, uint64_t from, uint64_t k, int ahead)
{
    struct voice *x = voice_of(v);
    if (!x) return -ENOENT;
    struct outr *o = &orr[x->o];
    pos_refresh(0);
    uint64_t te = x->t0 + k, old = x->tend;
    uint64_t lo = old < te ? old : te, hi = old < te ? te : old, m = o->played + MARGIN;
    if (old <= o->played) {             /* ran dry: retire it now */
        retire();
        return -ENOENT;
    }
    if (from < k && x->t0 + from < lo) lo = x->t0 + from;
    x->tend = te;
    if (lo < m) lo = m;
    if (hi > o->written) hi = o->written;
    if (lo < hi) render(o, lo, hi);
    if (ahead && te > o->played + LEAD) extend(o, te);
    else if (o->written < o->played + LEAD - REFILL) extend(o, o->played + LEAD);
    return 0;
}

int mx_stream_end(mx_stream v, uint64_t k) { return stream_write(v, k, k, 0); }
int mx_stream_write(mx_stream v, uint64_t from, uint64_t k) { return stream_write(v, from, k, 1); }

static void out_gain(struct outr *o)
{
    if (o->ramp[0].to == gain_target(o, 0) && o->ramp[1].to == gain_target(o, 1)) return;
    pos_refresh(1);
    uint64_t t = o->played + MARGIN;
    for (int c = 0; c < 2; c++) o->ramp[c] = (struct gramp){ t, gain_at(&o->ramp[c], t), gain_target(o, c) };
    remix(o);
}
static void gain_change(void)
{
    for (int i = 0; i < NOR; i++) if (i == 0 || orr[i].on) out_gain(&orr[i]);
}

int mx_uses(const struct gramp *g)
{
    for (int k = 0; k < NV; k++) if (vc[k].pcm && vc[k].g == g) return 1;
    return 0;
}

static struct outr *out_of(const struct gramp *g)        /* the output a program's streams play on */
{
    for (int k = 0; k < NV; k++) if (vc[k].pcm && vc[k].g == g) return &orr[vc[k].o];
    return M;
}

void mx_gain(struct gramp *g, int32_t to)
{
    if (g->to == to) return;
    if (!mx_uses(g)) { *g = (struct gramp){ 0, to, to }; return; }
    pos_refresh(1);
    struct outr *o = out_of(g);
    uint64_t t = o->played + MARGIN;
    *g = (struct gramp){ t, gain_at(g, t), to };
    remix(o);
}

/* equalizer: output i's filters to eq_want, gliding from 5 ms past its device when something is mixed ahead (else at once:
 * its frame numbers are new, or nothing plays); its memory first.  0, -ENOMEM */
static int eq_output(int i, int glide)
{
    struct outr *o = &orr[i];
    if (!eq_have[i]) {
        void *pre = kmalloc(eq_pre_bytes(ringf)), *snap = kmalloc(eq_snap_bytes(ringf));
        if (!pre || !snap) {
            kmfree(pre);
            kmfree(snap);
            if (!eq_nomem_said++) klog(KLOG_WARN, "dv-sound: no memory for the equalizer: the sound plays without it");
            return -ENOMEM;
        }
        eq_out_init(&eqo[i], pre, snap, ringf, mix_rate());
        eq_have[i] = 1;
    } else if (eqo[i].rate != mix_rate()) eq_out_init(&eqo[i], eqo[i].pre, eqo[i].snap, ringf, mix_rate());
    uint64_t m = o->played + MARGIN;
    eq_out_change(&eqo[i], m, &eq_want, glide && o->written > m, m);
    return 0;
}

void mx_eq(const struct eq_setting *s)
{
    eq_want = *s;
    eq_rate = mix_rate();
    if (!ringf) return;
    pos_refresh(1);
    for (int i = 0; i < NOR; i++) {
        struct outr *o = &orr[i];
        if (!o->dma || (i && !o->on) || (!eq_have[i] && eq_setting_flat(s))) continue;
        if (eq_output(i, 1) == 0) remix(o);
    }
}

#define PEAK_FRAMES (48 * 40)          /* what is heard in the next 40 ms: a meter asks 25 times a second */
void mx_peak(const struct gramp *g, int pk[2])
{
    pk[0] = pk[1] = 0;
    if (!M->dma || !st.ready) return;
    pos_refresh(0);
    if (!g) {                          /* the main mix, as it lies in the ring */
        uint64_t a = M->played + 16, b = a + PEAK_FRAMES;
        if (b > M->written) b = M->written;
        for (uint64_t t = a; t < b; t++)
            for (int c = 0; c < 2; c++) { int v = M->dma[SLOT(M, t) * 2 + c]; if (v < 0) v = -v; if (v > pk[c]) pk[c] = v; }
        return;
    }
    for (int k = 0; k < NV; k++) {
        const struct voice *v = &vc[k];
        if (!v->pcm || v->g != g) continue;
        uint64_t a = orr[v->o].played + 16, b = a + PEAK_FRAMES;
        uint64_t s = v->t0 > a ? v->t0 : a, e = v->tend < b ? v->tend : b;
        int m[2] = { 0, 0 };
        for (uint64_t t = s; t < e; t++)
            for (int c = 0; c < 2; c++) { int x = v->pcm[(t - v->t0) % v->n * 2 + (uint64_t)c]; if (x < 0) x = -x; if (x > m[c]) m[c] = x; }
        for (int c = 0; c < 2; c++) pk[c] = KMIN(pk[c] + (int)((int64_t)m[c] * gain_at(g, a) / G_ONE), 32767);
    }
}

int mx_side_on(int k) { return k >= 0 && k < SNDHW_NSLOT && orr[1 + k].on && !orr[1 + k].stop_at; }
static int side_stopping(void) { for (int k = 1; k < NOR; k++) if (orr[k].on && orr[k].stop_at) return 1; return 0; }

/* app-audio: the peaks of what slot k plays apart (its mix as it lies in its ring) */
void mx_side_peak(int k, int pk[2])
{
    pk[0] = pk[1] = 0;
    if (!mx_side_on(k)) return;
    struct outr *o = &orr[1 + k];
    pos_refresh(0);
    uint64_t a = o->played + 16, b = a + PEAK_FRAMES;
    if (b > o->written) b = o->written;
    for (uint64_t t = a; t < b; t++)
        for (int c = 0; c < 2; c++) { int v = o->dma[SLOT(o, t) * 2 + c]; if (v < 0) v = -v; if (v > pk[c]) pk[c] = v; }
}

/* ================================================================ app-audio: routes
 * Side rings on for the outputs programs are routed to (and that can play apart: not the one in use, a USB output), off
 * for the rest; every stream on the output its program wants.  In the cycle after ctl.c says a route or an output's
 * volume changed, a side stopped, the kernel's ring changed; a side the kernel could not start yet is tried every second */
static int side_start(int k)
{
    struct outr *o = &orr[1 + k];
    struct sndhw_side x = { k, 1 };
    long r = ioc(hwfd, HWIO_SIDE, (long)&x);
    if (r < 0) return (int)r;
    if (!o->dma) {                      /* the kernel keeps a slot's ring for good: mapped once */
        void *p = dv_mmap(0, (size_t)ringf * 4, DV_PROT_READ | DV_PROT_WRITE, DV_MAP_SHARED, hwfd, (long)SNDHW_SIDE_OFF(ringf, k));
        if (p == DV_MAP_FAILED || ((long)p < 0 && (long)p > -4096)) {
            x.on = 0;
            ioc(hwfd, HWIO_SIDE, (long)&x);
            return -ENOMEM;
        }
        o->dma = p;
    }
    struct sndhw_sides ss;
    memset(&ss, 0, sizeof ss);
    if (ioc(hwfd, HWIO_SIDES, (long)&ss) < 0 || !ss.s[k].on) return -EIO;
    o->gen = ss.s[k].gen;
    o->played = o->written = ss.s[k].pos + SIDE_BASE;
    o->ring_off = (uint32_t)((ss.s[k].ring_off + ringf - SIDE_BASE % ringf) % ringf);
    o->on = 1;
    o->stop_at = 0;
    for (int c = 0; c < 2; c++) o->ramp[c] = (struct gramp){ 0, gain_target(o, c), gain_target(o, c) };
    nside++;
    if (eq_have[1 + k] || !eq_setting_flat(&eq_want)) eq_output(1 + k, 0);    /* equalizer: its frame numbers start anew */
    return 0;
}

static void side_stop(int k)
{
    struct outr *o = &orr[1 + k];
    struct sndhw_side x = { k, 0 };
    if (!o->on) return;
    ioc(hwfd, HWIO_SIDE, (long)&x);
    o->on = 0;
    o->stop_at = 0;
    nside--;
}

/* voice x to output `to`: it goes on from the frame it is at, its program sees no jump */
static void voice_move(struct voice *x, int to)
{
    struct outr *a = &orr[x->o], *b = &orr[to];
    uint64_t d = b->played - a->played;
    x->t0 += d;
    x->tend += d;
    x->shift += d;
    x->o = to;
    if (x->g != &g_plain) { x->g->t = 0; x->g->from = x->g->to; }   /* a ramp's time was the other output's */
}

void mx_routes_changed(void) { routes_dirty = 1; }

static void routes_apply(void)
{
    struct sndhw_sides ss;
    memset(&ss, 0, sizeof ss);
    routes_dirty = 0;
    routes_retry_ms = 0;
    if (!M->dma) return;
    if (sides_ok && ioc(hwfd, HWIO_SIDES, (long)&ss) < 0) {
        sides_ok = 0;                   /* an older sound.ko: every program plays on the main output */
        klog(KLOG_INFO, "dv-sound: sound.ko has no side rings: every program is heard on the output in use");
    }
    pos_refresh(1);
    for (int k = 0; k < SNDHW_NSLOT; k++) {
        struct outr *o = &orr[1 + k];
        int vol = 100, mu = 0, bal = 0;
        int want = sides_ok && k < (int)ss.n && (ctl_side_want(k, &vol, &mu, &bal) || voice_side_want(k, &vol, &mu, &bal)) && (ss.s[k].can || o->on);
        int64_t g = mu ? 0 : (int64_t)snd_cubic_q16(vol);
        for (int c = 0; c < 2; c++) { int b = c ? -bal : bal; o->gt[c] = (int32_t)(b > 0 ? g * (100 - b) / 100 : g); }
        if (want && o->on && o->stop_at) o->stop_at = 0;            /* routed to again before it stopped: it plays on */
        if (want && !o->on) {
            static int said[SNDHW_NSLOT];
            int r = side_start(k);
            if (r == 0) { klog(KLOG_INFO, "dv-sound: output slot %d plays apart (programs routed to it)", k); said[k] = 0; }
            else {
                if (!said[k]++) klog(KLOG_INFO, "dv-sound: output slot %d cannot play apart yet: %s (tried again each second)", k, kstrerror(r));
                routes_retry_ms = clock_ms() + 1000;
            }
        } else if (!want && o->on && !o->stop_at) {                   /* it plays what was mixed for it, then stops */
            o->stop_at = o->written > o->played + MARGIN ? o->played + MARGIN + RAMP : o->played + 1;
            klog(KLOG_INFO, "dv-sound: output slot %d: nothing routed to it any more", k);
        } else if (o->on && !o->stop_at) out_gain(o);
    }
    int moved[NOR] = { 0 };
    for (int k = 0; k < NV; k++) {
        struct voice *x = &vc[k];
        if (!x->pcm) continue;
        int to = route_of(x);
        if (to == x->o) continue;
        moved[x->o] = moved[to] = 1;
        voice_move(x, to);
    }
    for (int i = 0; i < NOR; i++) {
        struct outr *o = &orr[i];
        if (!moved[i] || !o->dma) continue;
        if (i && !o->on) continue;      /* gone: nothing to take out of it */
        remix(o);
        if (any_voice_on(i)) extend(o, o->played + LEAD);
    }
}

/* equalizer: what the cycle does for output i: forget what no render reaches; render again what is out of step before the
 * device gets there */
static void eq_cycle(int i)
{
    struct outr *o = &orr[i];
    if (!eq_on(i) || !o->dma || (i && !o->on)) return;
    uint64_t m = o->played + MARGIN;
    if (!eq_out_tidy(&eqo[i], m)) return;
    uint64_t t = eq_out_stale(&eqo[i]);
    if (t && t < o->written && t < m + EQ_AHEAD) render(o, t, o->written < t + EQ_AHEAD ? o->written : t + EQ_AHEAD);
}

/* the cycle: keep each mix ahead while anything plays on it */
static void mix_cycle(void)
{
    pos_refresh(1);
    if (routes_dirty || (routes_retry_ms && clock_ms() >= routes_retry_ms)) routes_apply();
    retire();
    if (eq_rate && eq_rate != mix_rate()) mx_eq(&eq_want);     /* equalizer: a new rate (another driver): filters for it */
    for (int i = 0; i < NOR; i++) {
        struct outr *o = &orr[i];
        if (i && o->on && o->stop_at && o->played >= o->stop_at) { side_stop(i - 1); continue; }
        eq_cycle(i);
        if (o->on && any_voice_on(i) && o->written < o->played + LEAD - REFILL)
            extend(o, o->played + LEAD);
    }
}

/* ================================================================ settings */
static void apply_state(const struct sndhw_info *in, int save)
{
    int gain = in->volume != st.volume || in->muted != st.muted;
    int changed = gain || in->events != st.events || in->startup != st.startup;
    st = *in;
    if (gain) { gain_change(); ctl_master(st.volume, st.muted); }
    if (changed && save && snd_conf_save(st.volume, st.muted, st.events, st.startup) < 0)
        klog(KLOG_WARN, "dv-sound: could not save " SND_CONF);
}

static void hw_set(int what, int v)
{
    struct snd_set s = { what, v };
    ioc(hwfd, HWIO_SET, (long)&s);
}

static void state_changed(int save)
{
    struct sndhw_info in;
    memset(&in, 0, sizeof in);
    if (ioc(hwfd, HWIO_INFO, (long)&in) == 0)
        apply_state(&in, save);
}

int dvs_ready(void) { return st.ready; }
void dvs_master(int *volume, int *muted) { *volume = st.volume; *muted = st.muted; }
void dvs_master_set(int volume, int muted)
{
    hw_set(SNDS_VOLUME, volume);
    hw_set(SNDS_MUTE, muted);
    state_changed(1);
    gain_change();                      /* the balance */
}

/* ================================================================ the pass-through */
static uint8_t outbuf[UCHR_MAXDATA];

static void reply(uint32_t fid, uint32_t seq, long result, const void *data, uint32_t len)
{
    struct uchr_reply q;
    memset(&q, 0, sizeof q);
    q.fid = fid;
    q.seq = seq;
    q.result = result;
    q.data = (uint64_t)(uintptr_t)data;
    q.len = len;
    ioc(ucfd, UCHR_REPLY, (long)&q);
}

int dvs_rdmem(const struct dvs_req *r, uint64_t addr, void *buf, uint64_t len)
{
    struct uchr_mem q = { r->fid, r->seq, addr, (uint64_t)(uintptr_t)buf, len };
    return (int)ioc(ucfd, UCHR_RDMEM, (long)&q);
}

int dvs_wrmem(const struct dvs_req *r, uint64_t addr, const void *buf, uint64_t len)
{
    struct uchr_mem q = { r->fid, r->seq, addr, (uint64_t)(uintptr_t)buf, len };
    return (int)ioc(ucfd, UCHR_WRMEM, (long)&q);
}

void *dvs_shbuf(uint32_t fid, uint64_t bytes)
{
    struct uchr_buf q = { fid, 0, bytes };
    if (ioc(ucfd, UCHR_SHBUF, (long)&q) < 0) return 0;
    void *p = dv_mmap(0, (size_t)bytes, DV_PROT_READ | DV_PROT_WRITE, DV_MAP_SHARED, ucfd,
                      (long)((uint64_t)fid << UCHR_BUF_SHIFT));
    if (p == DV_MAP_FAILED || ((long)p < 0 && (long)p > -4096)) return 0;
    return p;
}

void dvs_unmap(void *p, uint64_t bytes) { if (p) dv_munmap(p, (size_t)bytes); }

void dvs_poll(uint32_t fid, uint32_t mask)
{
    struct uchr_poll q = { fid, mask };
    ioc(ucfd, UCHR_POLL, (long)&q);
}

/* ================================================================ /dev/snd/dvsnd */
#define K_DVSND 1
#define K_CTL   2
#define K_PCM   3
#define K_CAP   5              /* pcmC0D0c: recording */
#define K_MIX   4                   /* /dev/snd/dvctl (ctl.c) */

struct sndc {                       /* a /dev/snd/dvsnd file (or dv-sound's own event stream) */
    uint32_t fid;
    int pid;
    uint32_t flags;
    int16_t *ring;
    uint64_t bytes;
    int internal;
    uint32_t n;
    mx_stream voice;                /* -1: not playing */
    uint64_t t0;
    struct prog *prog;              /* whose volume (from SNDIO_STREAM on) */
};
static struct { mx_stream v; void *ring; uint64_t bytes; } orph[NORPH];

static uint64_t pos_of(struct sndc *c, uint64_t now) { return (int64_t)(now - c->t0) > 0 ? now - c->t0 : 0; }

static long s_write(struct sndc *c, struct snd_write *w)
{
    if (!c->ring) return -EINVAL;
    if (w->end < w->from || w->end - w->from > c->n) return -EINVAL;
    int r = c->voice >= 0 ? mx_stream_write(c->voice, w->from, w->end) : -ENOENT;
    if (r == -ENOENT) {             /* not playing, or ran dry: frame `from` 5 ms from now */
        c->voice = -1;
        if (w->end > w->from) {
            mx_stream v = mx_stream_start(c->ring, c->n, w->from, &c->t0, prog_g(c->prog));
            if (v < 0) return v;
            c->voice = v;
            r = mx_stream_write(v, w->from, w->end);
        } else
            r = 0;
    }
    w->running = c->voice >= 0;
    w->pos = c->voice >= 0 ? pos_of(c, mx_vnow(c->voice)) : w->end;
    return r < 0 && r != -ENOENT ? r : 0;
}

static void s_pos(struct sndc *c, struct snd_write *w)
{
    memset(w, 0, sizeof *w);
    if (c->voice >= 0 && !mx_active(c->voice)) c->voice = -1;
    w->running = c->voice >= 0;
    w->pos = pos_of(c, mx_vnow(c->voice));
}

static void s_close(struct sndc *c)
{
    int kept = 0;
    if (c->voice >= 0 && (c->flags & SNDF_DRAIN) && mx_active(c->voice))
        for (int i = 0; i < NORPH && !kept; i++)
            if (!orph[i].ring) {
                orph[i].v = c->voice;
                orph[i].ring = c->ring;
                orph[i].bytes = c->bytes;
                kept = 1;
            }
    if (c == tap_owner) {               /* netaudio: the tap ends; the output plays here again */
        dvs_unmap(tap, tap_bytes);
        tap = 0;
        tapn = 0;
        tap_owner = 0;
        klog(KLOG_INFO, "dv-sound: the tap is closed");
        if (tap_quiet) { tap_quiet = 0; gain_change(); }
    }
    if (!c->internal) ctl_closed(c->prog);
    if (!kept) {
        if (c->voice >= 0) mx_stop(c->voice);
        if (!c->internal) dvs_unmap(c->ring, c->bytes);
    }
    kmfree(c);
}

static void info_fill(struct snd_info *o)
{
    struct sndhw_info in;
    memset(&in, 0, sizeof in);
    memset(o, 0, sizeof *o);
    if (ioc(hwfd, HWIO_INFO, (long)&in) < 0) return;
    o->ready = in.ready;
    o->attached = in.attached;
    o->volume = in.volume;
    o->muted = in.muted;
    o->events = in.events;
    o->startup = in.startup;
    o->output = in.output;
    o->daemon = dv_getpid();
    o->now = in.pos;
    memcpy(o->status, in.status, sizeof o->status);
}

static void play_event(int e, uint32_t seq, int answer);
static void chime_cue(uint32_t late_ms);

/* one SNDIO_* request: in/out are the argument (the struct, or arg as a value) */
static long dvsnd_ioctl(struct sndc *c, uint32_t req, long arg, void *io, uint32_t *outlen)
{
    switch (req) {
    case SNDIO_INFO:
        info_fill(io);
        *outlen = sizeof(struct snd_info);
        return 0;
    case SNDIO_SET: {
        struct snd_set *s = io;
        if (s->what < SNDS_VOLUME || s->what > SNDS_STARTUP) return -EINVAL;
        if (s->what == SNDS_VOLUME && (s->value < 0 || s->value > 100)) return -EINVAL;
        hw_set(s->what, s->value);
        state_changed(1);
        return 0;
    }
    case SNDIO_STREAM: {
        uint64_t f = (uint64_t)arg;
        if (c->ring || c == tap_owner) return -EBUSY;
        if (f < 4800 || f > SND_MAX_FRAMES) return -EINVAL;
        uint64_t bytes = (f * 4 + 4095) & ~4095ull;
        if (!(c->ring = dvs_shbuf(c->fid, bytes))) return -ENOMEM;
        c->bytes = bytes;
        c->n = (uint32_t)f;
        c->prog = ctl_prog(c->pid);
        ctl_opened(c->prog, c->pid);
        if (c->prog) c->prog->plays_too = 1;
        return 0;
    }
    case SNDIO_WRITE: {
        long r = s_write(c, io);
        *outlen = sizeof(struct snd_write);
        return r;
    }
    case SNDIO_POS:
        s_pos(c, io);
        *outlen = sizeof(struct snd_write);
        return 0;
    case SNDIO_STOP:
        if (c->voice >= 0) mx_stop(c->voice);
        c->voice = -1;
        return 0;
    case SNDIO_FLAGS:
        c->flags = (uint32_t)arg & SNDF_DRAIN;
        return 0;
    case SNDIO_EVENT: {
        uint64_t a = (uint64_t)arg;
        int e = (int)(a & 0xFF);
        if (e >= SOUND_EV_COUNT || (a >> 24) || (e != SOUND_EV_BOOT && (a >> 8))) return -EINVAL;
        if (e == SOUND_EV_BOOT) chime_cue((uint32_t)(a >> 8));          /* SND_EV_LATE: the cue, and how late it is */
        else play_event(e, 0, 0);
        return 0;
    }
    case SNDIO_TAP: {                   /* netaudio: this file becomes the tap (devsnd.h, above tap_zero) */
        if ((uint64_t)arg & ~(uint64_t)SNDT_QUIET) return -EINVAL;
        if (c->ring || c->internal || (tap_owner && tap_owner != c)) return -EBUSY;
        if (tap_owner != c && !ctl_root(c->pid)) return -EPERM;  /* it hears every program: root's, never a fenced one */
        if (!M->dma || !ringf) return -ENODEV;
        if (!tap) {
            uint32_t n = ringf + 48000;
            uint64_t bytes = ((uint64_t)n * 4 + 4095) & ~4095ull;
            int16_t *t = dvs_shbuf(c->fid, bytes);
            if (!t) return -ENOMEM;
            pos_refresh(1);
            tap = t;
            tapn = n;
            tap_bytes = bytes;
            tap_owner = c;
            tap_from = M->played + MARGIN;
            if (M->written > tap_from) remix(M);        /* what is mixed ahead already: into the tap too (the same samples) */
            klog(KLOG_INFO, "dv-sound: the mix goes to a tap too (pid %d, netaudio)", c->pid);
        }
        int q = (int)((uint64_t)arg & SNDT_QUIET);
        if (q != tap_quiet) {
            tap_quiet = q;
            gain_change();
            klog(KLOG_INFO, q ? "dv-sound: quiet here while the tap sends the mix" : "dv-sound: the output plays here again");
        }
        return (long)tapn;
    }
    case SNDIO_TAPPOS: {
        struct snd_tappos *t = io;
        if (!tap || tap_owner != c) return -EINVAL;
        pos_refresh(1);
        retire();
        uint64_t e = M->played + MARGIN;
        if (M->written < e) {               /* nothing was mixed that far: silence, and the mixer goes on from there */
            tap_zero(M->written, e);
            M->written = e;
        }
        t->end = e;
        t->first = M->written > tapn && M->written - tapn > tap_from ? M->written - tapn : tap_from;
        t->frames = tapn;
        t->gen = tapgen;
        t->voices = 0;
        for (int k = 0; k < NV; k++) if (vc[k].pcm && !vc[k].o) t->voices++;
        t->quiet = (uint32_t)tap_quiet;
        *outlen = sizeof *t;
        return 0;
    }
    }
    return -ENOTTY;
}

/* ================================================================ the files */
struct dfile { int used, kind; uint32_t fid; void *priv; };
static struct dfile dfiles[NFILES];
static int node_kind[UCHR_NODES];
struct dreq { int used; int pid; uint32_t fid, seq, req, inlen; uint64_t arg, prog; uint8_t in[UCHR_MAXDATA]; };
static struct dreq defer[NDEFER];

static struct dfile *df_find(uint32_t fid)
{
    for (int i = 0; i < NFILES; i++) if (dfiles[i].used && dfiles[i].fid == fid) return &dfiles[i];
    return 0;
}

static void do_open(const struct uchr_msg *m)
{
    int kind = m->node < UCHR_NODES ? node_kind[m->node] : 0;
    struct dfile *f = 0;
    for (int i = 0; i < NFILES; i++) if (!dfiles[i].used) { f = &dfiles[i]; break; }
    if (!kind || !f) { reply(m->fid, m->seq, kind ? -ENFILE : -ENODEV, 0, 0); return; }
    int err = 0;
    void *p = 0;
    if (kind == K_DVSND) {
        struct sndc *c = kzalloc(sizeof *c);
        if (c) { c->fid = m->fid; c->pid = m->pid; c->voice = -1; }
        else err = -ENOMEM;
        p = c;
    } else if (kind == K_MIX) p = ctl_open(m->fid, &err);
    else
        p = alsa_open(kind == K_CTL, kind == K_CAP, m->fid, m->pid, m->flags, &err);
    if (dbg) klog(KLOG_INFO, "dv-sound: pid %d opens node %u (kind %d): %d", m->pid, m->node, kind, p ? 0 : err);
    if (!p) { reply(m->fid, m->seq, err ? err : -ENOMEM, 0, 0); return; }
    f->used = 1;
    f->kind = kind;
    f->fid = m->fid;
    f->priv = p;
    reply(m->fid, m->seq, 0, 0, 0);
}

static void do_close(uint32_t fid)
{
    struct dfile *f = df_find(fid);
    for (int i = 0; i < NDEFER; i++) if (defer[i].used && defer[i].fid == fid) defer[i].used = 0;
    if (!f) return;
    if (f->kind == K_DVSND) s_close(f->priv);
    else if (f->kind == K_MIX) ctl_close(f->priv);
    else alsa_close(f->priv);
    f->used = 0;
}

/* run one request: 1 = answered, 0 = deferred */
static int run_req(struct dfile *f, struct dreq *d)
{
    struct dvs_req r;
    memset(&r, 0, sizeof r);
    r.fid = d->fid;
    r.seq = d->seq;
    r.req = d->req;
    r.pid = d->pid;
    r.arg = d->arg;
    r.in = d->in;
    r.inlen = d->inlen;
    r.out = outbuf;
    r.prog = d->prog;
    long res;
    if (f->kind == K_DVSND) {
        uint8_t io[256];
        memset(io, 0, sizeof io);
        uint32_t sz = (d->req >> 16) & 0x3FFF;
        if (sz > sizeof io) res = -EINVAL;
        else if (sz && d->inlen < sz && ((d->req >> 30) & 1)) res = -EFAULT;      /* _IOW data that did not arrive */
        else {
            memcpy(io, d->in, d->inlen < sizeof io ? d->inlen : sizeof io);
            uint32_t ol = 0;
            res = dvsnd_ioctl(f->priv, d->req, (long)d->arg, io, &ol);
            memcpy(outbuf, io, ol);
            r.outlen = ol;
        }
    } else
        res = f->kind == K_MIX ? ctl_ioctl(f->priv, &r) : alsa_ioctl(f->priv, &r);
    if (res == DVS_DEFER) {
        d->prog = r.prog;
        return 0;
    }
    if (dbg)
        klog(KLOG_INFO, "dv-sound: fid %u pid %d ioctl %08x (%u in) -> %ld (%u out)", d->fid, d->pid, d->req, d->inlen, res, r.outlen);
    reply(d->fid, d->seq, res, outbuf, r.outlen);
    return 1;
}

static void do_ioctl(const struct uchr_msg *m, const uint8_t *data)
{
    struct dfile *f = df_find(m->fid);
    if (!f) { reply(m->fid, m->seq, -EBADF, 0, 0); return; }
    static struct dreq d;
    memset(&d, 0, sizeof d);
    d.pid = m->pid;
    d.fid = m->fid;
    d.seq = m->seq;
    d.req = m->req;
    d.arg = m->arg;
    d.inlen = m->len > UCHR_MAXDATA ? UCHR_MAXDATA : m->len;
    memcpy(d.in, data, d.inlen);
    if (run_req(f, &d)) return;
    for (int i = 0; i < NDEFER; i++)
        if (!defer[i].used) {
            defer[i] = d;
            defer[i].used = 1;
            return;
        }
    reply(m->fid, m->seq, -EAGAIN, 0, 0);      /* too many waiting */
}

static void retry_deferred(void)
{
    for (int i = 0; i < NDEFER; i++) {
        if (!defer[i].used) continue;
        struct dfile *f = df_find(defer[i].fid);
        if (!f) { defer[i].used = 0; continue; }
        if (run_req(f, &defer[i])) defer[i].used = 0;
    }
}

static void requests(const uint8_t *b, long n)
{
    for (long o = 0; o + (long)sizeof(struct uchr_msg) <= n; ) {
        const struct uchr_msg *m = (const void *)(b + o);
        const uint8_t *data = (const uint8_t *)(m + 1);
        switch (m->type) {
        case UCM_OPEN: do_open(m); break;
        case UCM_IOCTL: do_ioctl(m, data); break;
        case UCM_CLOSE: do_close(m->fid); break;
        case UCM_CANCEL:
            for (int i = 0; i < NDEFER; i++)
                if (defer[i].used && defer[i].fid == m->fid && defer[i].seq == m->seq) defer[i].used = 0;
            break;
        }
        o += (long)((sizeof *m + m->len + 7) & ~(size_t)7);
    }
}

static void files_tick(void)
{
    for (int i = 0; i < NFILES; i++)
        if (dfiles[i].used && (dfiles[i].kind == K_PCM || dfiles[i].kind == K_CAP)) alsa_tick(dfiles[i].priv);
    for (int i = 0; i < NORPH; i++)
        if (orph[i].ring && !mx_active(orph[i].v)) {
            dvs_unmap(orph[i].ring, orph[i].bytes);
            orph[i].ring = 0;
        }
}

/* ================================================================ event sounds */
static struct { int16_t *pcm; uint32_t n, rate; uint8_t ch; } ev[SOUND_EV_COUNT];
static uint64_t last_ms[SOUND_EV_COUNT];
static int tried[SOUND_EV_COUNT];
static struct snd_out out;          /* dv-sound's own stream: every event sound */
static struct sndc evc;
static int16_t *evring;

static long ev_io(struct snd_out *o, uint32_t req, long arg)
{
    uint32_t ol = 0;
    return dvsnd_ioctl(o->io_ctx, req, 0, (void *)arg, &ol);
}

/* a file is read in small pieces with the mixer's cycle between them: a whole one held it for up to a second and a
 * half on a slow disk, longer than any program's buffer */
#define LOAD_PIECE 16384
static struct { int i, fd; uint8_t *b; size_t n, len; } ld = { .i = -1, .fd = -1 };

static void load_done(void)
{
    struct snd_wav w;
    int i = ld.i;
    if (ld.n == ld.len && !snd_wav_parse(ld.b, ld.len, &w) && (ev[i].pcm = snd_wav_pcm16(&w))) {
        ev[i].n = w.frames;
        ev[i].rate = w.rate;
        ev[i].ch = (uint8_t)w.channels;
    }
    dv_close(ld.fd);
    kmfree(ld.b);
    ld.i = ld.fd = -1;
    ld.b = 0;
}

static void load_piece(void)
{
    size_t c = KMIN(ld.len - ld.n, (size_t)LOAD_PIECE);
    long n = c ? dv_read(ld.fd, ld.b + ld.n, c) : 0;
    if (n > 0) ld.n += (size_t)n;
    if (n <= 0 || ld.n == ld.len) load_done();
}

static void load_begin(int i)
{
    if (tried[i]++) return;
    char path[96];
    struct vfs_stat sb;
    ksnprintf(path, sizeof path, SND_SOUNDS "%s.wav", ev_name[i]);
    if (vfs_stat(path, &sb) || !sb.size || sb.size > (8u << 20)) return;
    if ((ld.fd = (int)dv_open(path, DV_O_CLOEXEC, 0)) < 0) return;
    ld.len = (size_t)sb.size;
    ld.n = 0;
    if (!(ld.b = kmalloc(ld.len))) { dv_close(ld.fd); ld.fd = -1; return; }
    ld.i = i;
}

/* all of it, now: an event asks for it */
static void load_event(int i)
{
    while (ld.i == i) load_piece();
    if (tried[i]) return;
    while (ld.i >= 0) load_piece();
    load_begin(i);
    while (ld.i == i) load_piece();
}

/* ================================================================ the startup sound (startup-sound)
 * It starts with the desktop's ARRIVAL, the boot screen's last act: boot.wav is composed on it (tools/mksounds.py:
 * a swell while the taskbar slides up, a drop as each icon lands, the chord when the desktop is there).  The core's
 * intro posts SOUND_EV_BOOT as soon as the sound card is up, but on every machine dv-sound starts after the intro's
 * wave, so that event waits in the kernel's queue (6 s at most) and here only ARMS the sound: boot.wav is loaded and
 * waits for its CUE, SOUND_EV_BOOT on /dev/snd/dvsnd from dv-shell when the taskbar starts to move (sh_arrive.c) or
 * from dv-login when its panel rises.  The cue says how late it is (SND_EV_LATE: dv-sound was not up yet when the
 * arrival began); that much of the swell is skipped, so the drops still land with the icons.
 *   - No cue CHIME_WAIT_MS after the wave (no arrival: an older dv-shell, animations off and no new one): it plays
 *     then.  No /proc/intro (no intro.ko) or a wave long gone when the event comes: at once, as before.
 *   - A cue with nothing armed (the card came after the intro, or the kernel's wait ran out) plays at once; one
 *     before the card is up waits CHIME_CARD_MS for it.
 *   - Once a start: what comes after it is answered and ignored.  Muted, startup=0, event sounds off or
 *     sound.startup=0 on the command line: not played (docs/sound-control.md, "The startup sound"). */
#define CHIME_WAIT_MS  2500      /* after the wave ended */
#define CHIME_CARD_MS  3000
#define CHIME_LATE_MS  20000     /* armed this long: too late for a startup sound */
#define CHIME_SKIP_MS  400       /* at most this much of the swell is skipped: the first drop is at 440 ms */

static struct { int armed, cued, done; uint32_t seq, late; uint64_t at, look; } chime;

/* /proc/intro (intro.ko): 0 rest, 1 wave, 2 done, -1 no file; ms since the wave began, how long it takes */
static int intro_state(int *since, int *fade)
{
    void *d = 0;
    size_t n = 0;
    int s = -1;
    *since = 0;
    *fade = 800;
    if (vfs_read_all("/proc/intro", &d, &n, 512) || !d) return -1;
    for (char *l = d; l && *l; ) {
        if (!strncmp(l, "state ", 6)) s = !strncmp(l + 6, "rest", 4) ? 0 : !strncmp(l + 6, "wave", 4) ? 1 : 2;
        else if (!strncmp(l, "since ", 6)) *since = (int)kstrtol(l + 6, 0, 10);
        else if (!strncmp(l, "fade ", 5)) *fade = (int)kstrtol(l + 5, 0, 10);
        l = strchr(l, '\n');
        if (l) l++;
    }
    kmfree(d);
    return s;
}

static void evdone(uint32_t seq, uint32_t ms)
{
    struct snd_evdone d = { seq, SOUND_EV_BOOT, ms, 0 };
    ioc(hwfd, HWIO_EVDONE, (long)&d);
}

static const char *chime_off(void)
{
    if (!st.startup || !kcmdline_int("sound.startup", 1)) return "it is off";
    if (st.muted) return "muted";
    if (!st.events) return "event sounds are off";
    if (!ev[SOUND_EV_BOOT].pcm) return "no boot.wav";
    return 0;
}

/* play it now, skip ms of its start (with a 10 ms fade in) */
static void chime_play(const char *when, uint32_t skip_ms)
{
    const char *off = chime_off();
    uint32_t ms = 0;
    if (off) klog(KLOG_INFO, "dv-sound: startup sound not played: %s", off);
    else {
        const int16_t *pcm = ev[SOUND_EV_BOOT].pcm;
        uint32_t n = ev[SOUND_EV_BOOT].n, ch = ev[SOUND_EV_BOOT].ch, rate = ev[SOUND_EV_BOOT].rate;
        uint32_t skip = (uint32_t)((uint64_t)KMIN(skip_ms, CHIME_SKIP_MS) * rate / 1000);
        int16_t *cut = 0;
        if (skip && skip + rate / 10 < n && (cut = kmalloc((size_t)(n - skip) * ch * 2))) {
            memcpy(cut, pcm + (size_t)skip * ch, (size_t)(n - skip) * ch * 2);
            uint32_t fin = rate / 100;
            for (uint32_t i = 0; i < fin * ch; i++) cut[i] = (int16_t)((int32_t)cut[i] * (int32_t)(i / ch) / (int32_t)fin);
            pcm = cut;
            n -= skip;
        } else skip = 0;
        int v = snd_out_add(&out, pcm, cut, n, rate, (int)ch, 256, 0);
        if (v >= 0) {
            snd_out_pump(&out);
            ms = snd_out_left_ms(&out, v);
            if (!ms) ms = 1;
        }
        klog(KLOG_INFO, "dv-sound: startup sound %s (%u ms%s)", when, ms, skip ? ", its swell shortened" : "");
    }
    if (chime.armed) evdone(chime.seq, ms);
    chime.armed = chime.cued = 0;
    chime.done = 1;
}

/* the kernel's SOUND_EV_BOOT: arm */
static void chime_arm(uint32_t seq)
{
    load_event(SOUND_EV_BOOT);
    if (chime.done) { evdone(seq, 0); return; }
    if (chime.armed) evdone(chime.seq, 0);                 /* a second one (sound.test_chime): the newest counts */
    chime.armed = 1;
    chime.seq = seq;
    chime.at = clock_ms();
    chime.look = chime.at + 200;
    if (chime.cued) return;                                /* the cue came first and waits for the card: chime_tick */
    int since, fade, s = intro_state(&since, &fade);
    if (s < 0) chime_play("at once (no boot screen to follow)", 0);
    else if (s == 2 && since > fade + CHIME_WAIT_MS) chime_play("at once (the boot screen ended before dv-sound came)", 0);
    else klog(KLOG_INFO, "dv-sound: startup sound waits for the desktop's arrival");
}

/* SOUND_EV_BOOT from a program: the arrival begins (late_ms ago) */
static void chime_cue(uint32_t late_ms)
{
    load_event(SOUND_EV_BOOT);
    if (chime.done) return;
    if (!st.ready) {                                       /* no sound card yet: chime_tick */
        if (!chime.cued) { chime.cued = 1; chime.late = late_ms; chime.at = clock_ms(); }
        return;
    }
    chime_play("on the desktop's arrival", late_ms);
}

/* each cycle: the fallbacks */
static void chime_tick(void)
{
    if (chime.done || (!chime.armed && !chime.cued)) return;
    uint64_t now = clock_ms();
    if (chime.cued) {
        if (st.ready) chime_play("on the desktop's arrival (the sound card came late)", chime.late + (uint32_t)(now - chime.at));
        else if (now - chime.at > CHIME_CARD_MS) {
            klog(KLOG_INFO, "dv-sound: startup sound not played: no sound card");
            chime.cued = 0;
            chime.done = 1;
        }
        return;
    }
    if (now < chime.look) return;
    chime.look = now + 200;
    int since, fade, s = intro_state(&since, &fade);
    if (s < 0 || (s == 2 && since >= fade + CHIME_WAIT_MS)) chime_play("without an arrival to start on", 0);
    else if (now - chime.at > CHIME_LATE_MS) {
        klog(KLOG_INFO, "dv-sound: startup sound not played: the desktop did not arrive in %d s", CHIME_LATE_MS / 1000);
        evdone(chime.seq, 0);
        chime.armed = 0;
        chime.done = 1;
    }
}

/* answer: a kernel event (HWIO_EVDONE with seq) */
static void play_event(int e, uint32_t seq, int answer)
{
    struct snd_evdone d = { seq, e, 0, 0 };
    uint64_t now = clock_ms();
    if (e == SOUND_EV_BOOT) {
        if (answer) chime_arm(seq);
        else chime_cue(0);
        return;
    }
    if (e >= 0 && e < SOUND_EV_COUNT) load_event(e);   /* asked for before the loader got to it */
    if (e >= 0 && e < SOUND_EV_COUNT && ev[e].pcm && st.ready && !st.muted && st.events &&
        e != SOUND_EV_OPEN &&                              /* the owner, nothing sounds when an app opens */
        (!last_ms[e] || now - last_ms[e] >= 100)) {
        last_ms[e] = now;
        int v = snd_out_add(&out, ev[e].pcm, 0, ev[e].n, ev[e].rate, ev[e].ch, 256, 0);
        if (v >= 0) {
            snd_out_pump(&out);
            d.ms = snd_out_left_ms(&out, v);
            if (!d.ms) d.ms = 1;
        }
    }
    if (answer) ioc(hwfd, HWIO_EVDONE, (long)&d);
}

/* sounddevs: Settings' "Test" of an output: the notify sound (else the bell), also with event sounds off; the output's mute stays */
void dvs_test_sound(void)
{
    int e = SOUND_EV_NOTIFY;
    load_event(e);
    if (!ev[e].pcm) load_event(e = SOUND_EV_BELL);
    if (!ev[e].pcm || !st.ready) return;
    if (snd_out_add(&out, ev[e].pcm, 0, ev[e].n, ev[e].rate, ev[e].ch, 256, 0) >= 0) snd_out_pump(&out);
}

static void hw_messages(void)
{
    struct snd_msg m[16];
    for (;;) {
        long n = dv_read(hwfd, m, sizeof m);
        if (n <= 0) return;
        for (long i = 0; i < n / (long)sizeof m[0]; i++) {
            if (m[i].type == SNDM_EVENT) play_event(m[i].ev, m[i].seq, 1);
            else if (m[i].type == SNDM_STATE) state_changed(1);
            else if (m[i].type == SNDM_RING) { pos_refresh(1); state_changed(0); routes_dirty = 1; }   /* app-audio: a side may be gone */
        }
    }
}

/* ================================================================ idle-wake
 * The cycle ran every CYCLE_MS whatever happened: 200 wakes and ~1000 system calls a second with nothing playing, the busiest
 * program on 10 of 12 idle computers (telemetry: 1 to 3% of a CPU, all day).  Now the read on /dev/uchr waits IDLE_MS while
 * nothing below needs the cycle, LINGER_MS after the last thing that did.  A request ends that wait as always; the kernel's
 * records on /dev/snd/dvhw (event sounds, settings, the ring) end it too, but only a sound.ko that says so (HWIO_WAKES; asked
 * again at most every second, so an older one swapped back in is seen): else the cycle stays at CYCLE_MS and an event sound
 * is never late.  What changes only by looking (the output's jack, a microphone that came) is seen within IDLE_MS meanwhile;
 * whatever plays wakes the cycle, which looks again before it is heard. */
static int served;                  /* nodes made (serve): the kernel finds the read to end by them */

static int kernel_wakes(void)
{
    static int wakes;
    static uint64_t asked_ms;
    uint64_t now = clock_ms();
    if (!asked_ms || now - asked_ms >= 1000) {
        int was = wakes;
        asked_ms = now;
        wakes = ioc(hwfd, HWIO_WAKES, 0) == 0;
        if (wakes != was) klog(KLOG_INFO, "dv-sound: %s", wakes ? "the kernel wakes it: while nothing plays it waits up to 1 s"
                                                               : "the kernel does not wake it: it looks every 5 ms");
    }
    return wakes;
}

/* something that needs the cycle every few ms */
static int cycle_needed(int loading)
{
    if (loading || any_voice() || routes_dirty || routes_retry_ms || side_stopping() || chime.armed || chime.cued || cap_busy()) return 1;     /* mixing, the startup sound, recording */
    for (int k = 0; k < SND_NV; k++) if (snd_out_active(&out, k)) return 1;              /* an event sound still to write */
    for (int i = 0; i < NDEFER; i++) if (defer[i].used) return 1;                        /* a request waits for room */
    for (int i = 0; i < NORPH; i++) if (orph[i].ring) return 1;                          /* a closed stream plays out */
    for (int i = 0; i < NFILES; i++)                                                      /* an ALSA stream: its position, */
        if (dfiles[i].used && (dfiles[i].kind == K_PCM || dfiles[i].kind == K_CAP)) return 1;   /* its poll mask */
    return 0;
}

/* ================================================================ start */
static int serve(const char *path, int kind, uint32_t rdev)
{
    struct uchr_create c;
    memset(&c, 0, sizeof c);
    strlcpy(c.path, path, sizeof c.path);
    c.mode = 0666;
    c.rdev = rdev;
    long r = -EBUSY;
    for (int i = 0; i < 50 && (r = ioc(ucfd, UCHR_CREATE, (long)&c)) == -EBUSY; i++)
        dv_sleep_ms(100);              /* the old dv-sound may still be on its way out */
    if (r < 0 || r >= UCHR_NODES) {
        klog(KLOG_ERR, "dv-sound: cannot serve %s: %s", path, kstrerror((int)r));
        return -1;
    }
    node_kind[r] = kind;
    served++;
    return 0;
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "names")) return ctl_names_main();        /* see ctl.c */
    dbg = (int)kcmdline_int("sound.debug", 0);
    hwfd = dv_open(SNDHW_DEV, 2 | DV_O_CLOEXEC | DV_O_NONBLOCK, 0);
    if (hwfd < 0) {
        klog(KLOG_ERR, "dv-sound: %s: %s", SNDHW_DEV, kstrerror(hwfd));
        return 1;
    }
    /* one mixer: a restart (an update) may find the old one still there */
    long r = -EBUSY;
    for (int i = 0; i < 50 && (r = ioc(hwfd, HWIO_MIXER, 0)) == -EBUSY; i++)
        dv_sleep_ms(100);
    if (r < 0) {
        klog(KLOG_ERR, "dv-sound: not the mixer: %s", kstrerror((int)r));
        return r == -EBUSY ? 0 : 1;
    }
    struct sndhw_info in;
    memset(&in, 0, sizeof in);
    ioc(hwfd, HWIO_INFO, (long)&in);
    ringf = in.ring_frames;
    void *p = ringf ? dv_mmap(0, (size_t)ringf * 4, DV_PROT_READ | DV_PROT_WRITE, DV_MAP_SHARED, hwfd, 0) : DV_MAP_FAILED;
    if (p == DV_MAP_FAILED || ((long)p < 0 && (long)p > -4096)) {
        klog(KLOG_ERR, "dv-sound: cannot map the DMA ring");
        return 1;
    }
    M->dma = p;
    st = in;
    for (int c = 0; c < 2; c++) M->ramp[c] = (struct gramp){ 0, gain_target(M, c), gain_target(M, c) };
    int vol = in.volume, mute = in.muted, events = in.events, startup = in.startup;
    int conf = snd_conf_load(&vol, &mute, &events, &startup);
    if (conf >= 0) {
        hw_set(SNDS_VOLUME, vol);
        hw_set(SNDS_MUTE, mute);
        hw_set(SNDS_EVENTS, events);
        hw_set(SNDS_STARTUP, startup);
    }
    state_changed(0);
    if (conf == 1) {                    /* startup-sound: an older sound.conf; the startup sound is on, once */
        klog(KLOG_INFO, "dv-sound: the startup sound is on (sound.conf from before it)");
        if (snd_conf_save(st.volume, st.muted, st.events, st.startup) < 0) klog(KLOG_WARN, "dv-sound: could not save " SND_CONF);
    }
    ctl_init(st.output);
    pos_refresh(1);
    /* the event sounds' stream: an internal /dev/snd/dvsnd file */
    evring = kmalloc((size_t)SND_RING * 4);
    if (!evring) return 1;
    memset(evring, 0, (size_t)SND_RING * 4);
    evc.voice = -1;
    evc.ring = evring;
    evc.n = SND_RING;
    evc.internal = 1;
    evc.prog = ctl_events();
    snd_out_init_mem(&out, evring, SND_RING, ev_io, &evc);

    ucfd = dv_open(UCHR_DEV, 2 | DV_O_CLOEXEC, 0);
    if (ucfd < 0) klog(KLOG_ERR, "dv-sound: %s: %s (no ALSA card, no /dev/snd/dvsnd)", UCHR_DEV, kstrerror(ucfd));
    else {
        ioc(ucfd, UCHR_WAIT, CYCLE_MS);
        serve(SND_DEV, K_DVSND, (116u << 8) | 200);
        serve(SNDCTL_DEV, K_MIX, (116u << 8) | 203);
        serve("/dev/snd/controlC0", K_CTL, (116u << 8) | 0);
        serve("/dev/snd/pcmC0D0p", K_PCM, (116u << 8) | 16);
        serve("/dev/snd/pcmC0D0c", K_CAP, (116u << 8) | 24);
    }
    klog(KLOG_INFO, "dv-sound: mixing into the DMA ring (%u frames), volume %d%%%s; serving " SND_DEV
         " and the ALSA card", ringf, st.volume, st.muted ? " (muted)" : "");

    /* the files load one at a time between requests; one asked for first loads at once */
    static uint8_t buf[32768];
    int next = 0;
    uint64_t cycled = 0, needed_ms = clock_ms();
    uint32_t wait_ms = CYCLE_MS;                        /* as set with UCHR_WAIT at the start */
    for (;;) {
        /* discord-perf: the cycle (4 to 6 system calls) ran again after every single request, and a program that plays and
         * records asks 2 or 3 times in a row each time it wakes: in a Discord call dv-sound woke the kernel's main loop
         * ~2,500 times a second.  Now the cycle runs every CYCLE_MS when nothing asks, and at most every CYCLE_MIN_NS
         * when something does: what a program wrote is seen as soon as before, it waits 2 ms at most for the next look */
        uint64_t now = clock_ns();
        if (now - cycled >= CYCLE_MIN_NS) {
            cycled = now;
            mix_cycle();
            hw_messages();
            chime_tick();
            int t = snd_out_pump(&out);
            (void)t;
            cap_tick();
            files_tick();
            retry_deferred();
            ctl_tick(st.output);
        }
        long n;
        if (ucfd >= 0) {
            uint64_t ms = clock_ms();                   /* idle-wake: the wait, CYCLE_MS or IDLE_MS (above) */
            if (cycle_needed(ld.i >= 0 || next < SOUND_EV_COUNT)) needed_ms = ms;
            uint32_t w = served && ms - needed_ms >= LINGER_MS && kernel_wakes() ? IDLE_MS : CYCLE_MS;
            if (w != wait_ms && ioc(ucfd, UCHR_WAIT, w) == 0) wait_ms = w;
            n = dv_read(ucfd, buf, sizeof buf);
            if (n <= 0) cycled = 0;                     /* no request ended it (the time, or the kernel's records): the cycle runs */
        } else { dv_sleep_ms(CYCLE_MS); n = -EAGAIN; }
        if (n > 0) {
            requests(buf, n);
            continue;
        }
        while (next < SOUND_EV_COUNT && tried[next]) next++;
        if (ld.i >= 0) load_piece();
        else if (next < SOUND_EV_COUNT) load_begin(next);
        else ctl_idle();
    }
}
