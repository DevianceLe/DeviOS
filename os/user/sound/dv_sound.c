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
 *     never for a window that opens (SOUND_EV_OPEN: the owner wants it quiet);
 *     the same event twice within 100 ms plays once.  The kernel's events
 *     are answered (HWIO_EVDONE: how long it plays);
 *   - gives each program and output its own volume, serves /dev/snd/dvctl (ctl.c);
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
static int16_t *dma;
static uint32_t ringf, ring_off, hwgen = ~0u;
static int attached;
static uint64_t played, pos_ns, written;
static struct sndhw_info st;        /* the settings as last applied */

#define SLOT(a) ((uint32_t)(((a) + ring_off) % ringf))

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
    attached = p.attached;
    if (p.gen != hwgen) {               /* a driver attached or left: what was mixed may be gone */
        hwgen = p.gen;
        ring_off = p.ring_off;
        written = p.pos;
    }
    played = p.pos;
    if (written < played)
        written = played;               /* the kernel zeroed what the DMA passed */
}

uint64_t mx_now(void)
{
    pos_refresh(0);
    return played;
}

/* ================================================================ the mixer */
struct voice {
    const int16_t *pcm;       /* the stream's ring: n stereo frames */
    uint32_t n, gen;
    uint64_t t0, tend;
    struct gramp *g;          /* its program's gain */
};
static struct voice vc[NV];
static uint32_t vgen;
static struct gramp ramp[2];  /* the output's, left and right: Q16 */
static struct gramp g_plain = { 0, G_ONE, G_ONE };

static int32_t gain_target(int c)
{
    int64_t g = st.muted ? 0 : (int64_t)snd_cubic_q16(st.volume);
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

static void render(uint64_t a, uint64_t b)
{
    int32_t acc[CHUNK * 2];
    if (!dma) return;
    while (a < b) {
        uint32_t n = b - a > CHUNK ? CHUNK : (uint32_t)(b - a);
        for (uint32_t i = 0; i < n * 2; i++) acc[i] = 0;
        for (int k = 0; k < NV; k++)
            if (vc[k].pcm) mix_voice(&vc[k], a, n, acc);
        uint32_t slot = SLOT(a), s0 = slot;
        int ramping = a < ramp[0].t + RAMP && a + n > ramp[0].t;
        int64_t g[2] = { gain_at(&ramp[0], a), gain_at(&ramp[1], a) };
        for (uint32_t i = 0; i < n; i++) {
            if (ramping) { g[0] = gain_at(&ramp[0], a + i); g[1] = gain_at(&ramp[1], a + i); }
            for (int c = 0; c < 2; c++) {
                int64_t s = ((int64_t)acc[i * 2 + c] * g[c] + (1 << 23)) >> 24;
                dma[slot * 2 + c] = (int16_t)KCLAMP(s, -32768, 32767);
            }
            if (++slot == ringf) {
                flush(dma + s0 * 2, (ringf - s0) * 4);
                slot = s0 = 0;
            }
        }
        flush(dma + s0 * 2, (slot - s0) * 4);
        a += n;
    }
}

static int any_voice(void)
{
    for (int k = 0; k < NV; k++) if (vc[k].pcm) return 1;
    return 0;
}

static void retire(void)
{
    for (int k = 0; k < NV; k++)
        if (vc[k].pcm && vc[k].tend <= played) vc[k].pcm = 0;
}

/* mix up to want (never within MARGIN of the DMA engine, never a lap ahead) */
static void extend(uint64_t want)
{
    uint64_t lim = played + ringf - GUARD, lo = played + MARGIN;
    if (want > lim) want = lim;
    if (written < lo) written = lo;
    if (want > written) {
        render(written, want);
        written = want;
    }
}

/* re-render what is mixed from MARGIN past the DMA position on */
static void remix(void)
{
    uint64_t t = played + MARGIN;
    if (written > t) render(t, written);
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
    pos_refresh(1);
    uint64_t t = played + MARGIN;
    if (x->tend > t) {
        x->tend = x->t0 > t ? x->t0 : t;
        remix();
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

mx_stream mx_stream_start(const int16_t *ring48, uint32_t n, uint64_t k0, uint64_t *t0, struct gramp *g)
{
    if (!dma || !st.ready) return -ENODEV;
    if (!ring48 || !n) return -EINVAL;
    pos_refresh(1);
    retire();
    int k = 0;
    while (k < NV && vc[k].pcm) k++;
    if (k == NV) return -EBUSY;
    struct voice *x = &vc[k];
    x->n = n;
    x->g = g ? g : &g_plain;
    x->gen = ++vgen & 0x7FFFFFF;
    x->t0 = played + MARGIN - k0;       /* frame k0 (the next one to play) 5 ms from now */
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
    pos_refresh(0);
    uint64_t te = x->t0 + k, old = x->tend;
    uint64_t lo = old < te ? old : te, hi = old < te ? te : old, m = played + MARGIN;
    if (old <= played) {                /* ran dry: retire it now */
        retire();
        return -ENOENT;
    }
    if (from < k && x->t0 + from < lo) lo = x->t0 + from;
    x->tend = te;
    if (lo < m) lo = m;
    if (hi > written) hi = written;
    if (lo < hi) render(lo, hi);
    if (ahead && te > played + LEAD) extend(te);
    else if (written < played + LEAD - REFILL) extend(played + LEAD);
    return 0;
}

int mx_stream_end(mx_stream v, uint64_t k) { return stream_write(v, k, k, 0); }
int mx_stream_write(mx_stream v, uint64_t from, uint64_t k) { return stream_write(v, from, k, 1); }

static void gain_change(void)
{
    if (ramp[0].to == gain_target(0) && ramp[1].to == gain_target(1)) return;
    pos_refresh(1);
    uint64_t t = played + MARGIN;
    for (int c = 0; c < 2; c++) ramp[c] = (struct gramp){ t, gain_at(&ramp[c], t), gain_target(c) };
    remix();
}

int mx_uses(const struct gramp *g)
{
    for (int k = 0; k < NV; k++) if (vc[k].pcm && vc[k].g == g) return 1;
    return 0;
}

void mx_gain(struct gramp *g, int32_t to)
{
    if (g->to == to) return;
    if (!mx_uses(g)) { *g = (struct gramp){ 0, to, to }; return; }
    pos_refresh(1);
    uint64_t t = played + MARGIN;
    *g = (struct gramp){ t, gain_at(g, t), to };
    remix();
}

#define PEAK_FRAMES (48 * 40)          /* what is heard in the next 40 ms: a meter asks 25 times a second */
void mx_peak(const struct gramp *g, int pk[2])
{
    pk[0] = pk[1] = 0;
    if (!dma || !st.ready) return;
    pos_refresh(0);
    uint64_t a = played + 16, b = a + PEAK_FRAMES;
    if (!g) {                          /* the mix, as it lies in the ring */
        if (b > written) b = written;
        for (uint64_t t = a; t < b; t++)
            for (int c = 0; c < 2; c++) { int v = dma[SLOT(t) * 2 + c]; if (v < 0) v = -v; if (v > pk[c]) pk[c] = v; }
        return;
    }
    for (int k = 0; k < NV; k++) {
        const struct voice *v = &vc[k];
        if (!v->pcm || v->g != g) continue;
        uint64_t s = v->t0 > a ? v->t0 : a, e = v->tend < b ? v->tend : b;
        int m[2] = { 0, 0 };
        for (uint64_t t = s; t < e; t++)
            for (int c = 0; c < 2; c++) { int x = v->pcm[(t - v->t0) % v->n * 2 + (uint64_t)c]; if (x < 0) x = -x; if (x > m[c]) m[c] = x; }
        for (int c = 0; c < 2; c++) pk[c] = KMIN(pk[c] + (int)((int64_t)m[c] * gain_at(g, a) / G_ONE), 32767);
    }
}

/* the cycle: keep the mix ahead while anything plays */
static void mix_cycle(void)
{
    pos_refresh(1);
    retire();
    if (attached && any_voice() && written < played + LEAD - REFILL)
        extend(played + LEAD);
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
    w->pos = c->voice >= 0 ? pos_of(c, mx_now()) : w->end;
    return r < 0 && r != -ENOENT ? r : 0;
}

static void s_pos(struct sndc *c, struct snd_write *w)
{
    memset(w, 0, sizeof *w);
    if (c->voice >= 0 && !mx_active(c->voice)) c->voice = -1;
    w->running = c->voice >= 0;
    w->pos = pos_of(c, mx_now());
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
        if (c->ring) return -EBUSY;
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
    case SNDIO_EVENT:
        if ((uint64_t)arg >= SOUND_EV_COUNT) return -EINVAL;
        play_event((int)arg, 0, 0);
        return 0;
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

/* answer: a kernel event (HWIO_EVDONE with seq) */
static void play_event(int e, uint32_t seq, int answer)
{
    struct snd_evdone d = { seq, e, 0, 0 };
    uint64_t now = clock_ms();
    if (e >= 0 && e < SOUND_EV_COUNT) load_event(e);   /* asked for before the loader got to it */
    if (e >= 0 && e < SOUND_EV_COUNT && ev[e].pcm && st.ready && !st.muted && st.events &&
        e != SOUND_EV_OPEN &&                              /* the owner, nothing sounds when an app opens */
        (e != SOUND_EV_BOOT || st.startup) && (!last_ms[e] || now - last_ms[e] >= 100)) {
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

static void hw_messages(void)
{
    struct snd_msg m[16];
    for (;;) {
        long n = dv_read(hwfd, m, sizeof m);
        if (n <= 0) return;
        for (long i = 0; i < n / (long)sizeof m[0]; i++) {
            if (m[i].type == SNDM_EVENT) play_event(m[i].ev, m[i].seq, 1);
            else if (m[i].type == SNDM_STATE) state_changed(1);
            else if (m[i].type == SNDM_RING) { pos_refresh(1); state_changed(0); }
        }
    }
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
    dma = p;
    st = in;
    for (int c = 0; c < 2; c++) ramp[c] = (struct gramp){ 0, gain_target(c), gain_target(c) };
    int vol = in.volume, mute = in.muted, events = in.events, startup = in.startup;
    if (snd_conf_load(&vol, &mute, &events, &startup) == 0) {
        hw_set(SNDS_VOLUME, vol);
        hw_set(SNDS_MUTE, mute);
        hw_set(SNDS_EVENTS, events);
        hw_set(SNDS_STARTUP, startup);
    }
    state_changed(0);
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
    for (;;) {
        mix_cycle();
        hw_messages();
        int t = snd_out_pump(&out);
        (void)t;
        cap_tick();
        files_tick();
        retry_deferred();
        ctl_tick(st.output);
        long n;
        if (ucfd >= 0) n = dv_read(ucfd, buf, sizeof buf);
        else { dv_sleep_ms(CYCLE_MS); n = -EAGAIN; }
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
