/* alsa.c -- the ALSA sound card for Linux programs, served
 * by dv-sound through the kernel's pass-through (kernel/uchr.h).  It was the
 * kernel's ux_snd.c; the logic is the same, the kernel's copies
 * of arguments are the request's data now.
 *
 * Firefox (cubeb's ALSA backend), and any program linked with alsa-lib,
 * plays through Linux's ALSA device interface: /dev/snd/controlC0 and
 * /dev/snd/pcmC0D0p and their ioctls.  pcmC0D0c records (cap.c).  Each open playback device is one
 * stream of dv-sound's mixer.
 *
 * THE CARD.  One playback device that takes exactly what the mixer plays:
 * S16_LE, 2 channels, 48000 Hz, interleaved, written (WRITEI) or mapped (the
 * plug PCM maps it).  /etc/asound.conf makes "default" a plug PCM over
 * hw:0,0, so alsa-lib converts anything else (Firefox's float samples,
 * 44.1 kHz) in the program.  The buffer and ALSA's status and control pages
 * are kernel pages both the program and dv-sound map (UCHR_SHBUF, pcmpage.h):
 * a program plays without a round trip to here; what it wrote is seen within a
 * cycle.  Without linux.ko's part (ux_pcm.c) alsa-lib uses SYNC_PTR.
 *
 * TIME.  appl (frames the program wrote) and hw (frames played) count from
 * PREPARE.  START gives the stream an absolute start frame t0 in the mixer
 * (5 ms from now); frame k plays at t0 + k, so hw = min(DMA position, t0 +
 * appl) - t0 and snd_pcm_delay (appl - hw) is exactly how long until the
 * last written frame is heard: Firefox's audio clock, which its video
 * follows.  The mixer's lead is no latency: a write re-renders the part of it
 * that is already mixed.  When the DMA passes appl the stream has run dry: it
 * waits for more (st_update), or a drain ends.
 *
 * DEVICES (sounddevs).  hw:0,0 has a subdevice for each connected output (playback) or input (capture), in their order
 * of preference, after subdevice 0, the default: a program picks one as ALSA has it, PCM_PREFER_SUBDEVICE on controlC0
 * and then the open of the PCM by the same process (hw:0,0,N).  PCM_INFO of subdevice N names it: id the device's key
 * (devs.c), name and subname its friendly name; subdevice 0's reserved bytes (offset 224) carry the key of the device
 * the default is now, so dv-discord's PulseAudio server can name it.  A recorder hears the input it picked (else its
 * program's, else the default: cap.c); a player that picked an output is heard on it apart where sound.ko can (another
 * output of a USB device: app-audio's side rings), else on the one in use (the card plays one output at a time).
 *
 * A blocking WRITEI or DRAIN is answered when it is done (DVS_DEFER: the loop
 * asks again every cycle, ~5 ms).  poll() readiness is pushed to the kernel
 * (UCHR_POLL) after every request and cycle.
 *
 * MARKERS  snd: pid P opened hw:0,0 ... / snd: pid P closed: N frames, U underruns */
#include "dvs.h"
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "dvsys.h"
#include "pcmpage.h"

#define SND_MAXBUF   PCM_RING_FRAMES /* 683 ms */
#define SND_MAXOPEN  12
#define PERIOD_MIN   240             /* discord-perf: frames, 5 ms */
#define EBADFD_      77
#define POLL_IN      0x1
#define POLL_OUT     0x4
#define GAP_MS       2000            /* a longer silence: the program had nothing to play */
#define POLL_ERR     0x8

/* PCM states */
enum { ST_OPEN, ST_SETUP, ST_PREPARED, ST_RUNNING, ST_XRUN, ST_DRAINING, ST_PAUSED, ST_SUSPENDED };

/* hw_params parameters (asound.h) */
enum { P_ACCESS, P_FORMAT, P_SUBFORMAT, P_SAMPLE_BITS = 8, P_FRAME_BITS, P_CHANNELS, P_RATE, P_PERIOD_TIME,
       P_PERIOD_SIZE, P_PERIOD_BYTES, P_PERIODS, P_BUFFER_TIME, P_BUFFER_SIZE, P_BUFFER_BYTES, P_TICK_TIME };
#define HP_SIZE      608
#define HP_MASK(p)   (4 + (p) * 32)
#define HP_IV(p)     (260 + ((p) - 8) * 12)
#define HP_RMASK     512
#define HP_CMASK     516
#define HP_INFO      520
#define HP_MSBITS    524
#define HP_RATE_NUM  528
#define HP_RATE_DEN  532
#define HP_FIFO      536

#define INFO_MMAP            0x00000001
#define INFO_MMAP_VALID      0x00000002
#define INFO_INTERLEAVED     0x00000100
#define INFO_BLOCK_TRANSFER  0x00010000
#define INFO_PAUSE           0x00080000
#define INFO_RESUME          0x00040000

struct spcm {
    int used, ctl, cap, state, nonblock, pid;  /* cap: records (pcmC0D0c) */
    int prefer;                               /* a control file: PCM_PREFER_SUBDEVICE, -1 none */
    int sub, rdev;                            /* sounddevs: the subdevice it opened; a recorder: the capture device it hears (-1 none) */
    char dev[DS_KEY];                         /* the device it picked ("": the default) */
    uint32_t fid, mask;
    uint32_t period, periods, bufsz;          /* frames */
    uint64_t avail_min, start_thr, stop_thr, boundary;
    uint64_t appl, hw;                        /* frames since PREPARE */
    mx_stream voice;                          /* -1: not playing */
    uint64_t t0;
    uint64_t trig_ns;
    uint64_t dma_at, dma_us;                  /* the last DMA position seen and when */
    uint64_t total, xruns;
    uint64_t dry_ns, gaps, gap_ms;            /* ran dry when; gaps that ended within GAP_MS, and their silence */
    uint64_t wrote_ns, seen, tick_ns, pause_ms;   /* the last write (total then: seen), our last cycle, the longest pause between two since then */
    struct prog *prog;                        /* whose volume (ctl.c) */
    int16_t *ring;                            /* bufsz frames: the ALSA buffer itself (the program maps it); PCM_BUF_BYTES */
};
static struct spcm pcms[SND_MAXOPEN];
static struct spcm ctls[8];

static void put32(uint8_t *k, uint32_t v) { memcpy(k, &v, 4); }
static void put64(uint8_t *k, uint64_t v) { memcpy(k, &v, 8); }
static uint32_t get32(const uint8_t *k) { uint32_t v; memcpy(&v, k, 4); return v; }
static uint64_t get64(const uint8_t *k) { uint64_t v; memcpy(&v, k, 8); return v; }

/* ------------------------------------------------------------ the buffer */
static struct pcm_status *pg_st(struct spcm *s) { return (void *)((uint8_t *)s->ring + PCM_ST_OFF); }
static struct pcm_control *pg_ct(struct spcm *s) { return (void *)((uint8_t *)s->ring + PCM_CT_OFF); }
static struct pcm_clock *pg_clk(struct spcm *s) { return (void *)((uint8_t *)pg_st(s) + PCM_CLK_OFF); }

/* ------------------------------------------------------------ the stream */
static void st_stop(struct spcm *s)
{
    if (s->cap && s->state == ST_RUNNING) { ctl_record(s->prog, 0); cap_kick(); }
    if (s->voice >= 0) mx_stop(s->voice);
    s->voice = -1;
}

static uint64_t bnd(struct spcm *s, uint64_t v) { return s->boundary ? v % s->boundary : v; }
static uint64_t st_avail(struct spcm *s);
static void st_feed(struct spcm *s);

/* the shared pages (pcmpage.h).  pg_set: this side moved appl or avail_min.  pg_pull: what the program did there since,
 * as far as it makes sense: it plays on (linux.ko moved hw on by the clock) and it wrote.  pg_push: tell it where we are. */
static void pg_set(struct spcm *s)
{
    pg_ct(s)->avail_min = s->avail_min;
    __atomic_store_n(&pg_ct(s)->appl, bnd(s, s->appl), __ATOMIC_RELEASE);
}

static uint64_t pg_ahead(struct spcm *s, uint64_t *at, uint64_t mine)
{
    uint64_t v = __atomic_load_n(at, __ATOMIC_ACQUIRE), cur = bnd(s, mine);
    return v >= s->boundary ? 0 : v >= cur ? v - cur : v + s->boundary - cur;
}

static void pg_pull(struct spcm *s)
{
    if (!s->boundary || (s->state != ST_PREPARED && s->state != ST_RUNNING && s->state != ST_PAUSED)) return;
    uint64_t d = pg_ahead(s, &pg_st(s)->hw, s->hw);
    if (!s->cap && s->state == ST_RUNNING && d <= s->appl - s->hw) s->hw += d;
    d = pg_ahead(s, &pg_ct(s)->appl, s->appl);
    uint64_t am = pg_ct(s)->avail_min;
    s->avail_min = am ? am : 1;
    if (!d || d > st_avail(s)) return;
    s->appl += d;
    s->total += d;
    st_feed(s);
}

static void put_ts(uint8_t *k, uint64_t ns);
static void pg_push(struct spcm *s)
{
    struct pcm_status *p = pg_st(s);
    struct pcm_clock *k = pg_clk(s);
    uint64_t ns = clock_ns();
    k->seq++;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    k->magic = s->cap ? 0 : PCM_MAGIC;            /* the kernel's shortcut knows playback only: a recorder asks us */
    k->ns = ns;
    k->hw = bnd(s, s->hw);
    k->boundary = s->boundary;
    k->bufsz = s->bufsz;
    k->run = s->state == ST_RUNNING && s->voice >= 0;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    k->seq++;
    put_ts((uint8_t *)p->ts, ns);
    put_ts((uint8_t *)p->ats, (s->hw * 1000000000ull) / 48000);
    __atomic_store_n(&p->hw, bnd(s, s->hw), __ATOMIC_RELEASE);
    __atomic_store_n(&p->state, (uint32_t)s->state, __ATOMIC_RELEASE);
}

/* bring hw up to date.  A stream that runs dry stays RUNNING (Linux would
 * report an XRUN; cubeb's ALSA backend does not always get out of one): it
 * stops, everything written counts as played, and it starts again from its
 * next frame once the program has written a period (st_feed); the program's
 * clock just stands still for the gap.  A drain ends in SETUP. */
static void st_update(struct spcm *s)
{
    if (s->cap || (s->state != ST_RUNNING && s->state != ST_DRAINING)) return;     /* alsa_captured moves a recorder's hw */
    if (s->voice < 0) { if (s->state == ST_DRAINING) s->state = ST_SETUP; return; }
    uint64_t now = mx_vnow(s->voice);           /* app-audio: its output's clock (it may play apart) */
    uint64_t end = s->t0 + s->appl;
    /* the DMA position moves in steps (QEMU: ~10 ms); between them hw runs on the
     * clock (at most 20 ms past the last step), so the program's audio clock, which
     * its video follows, is smooth */
    uint64_t us = clock_us();
    if (now != s->dma_at) { s->dma_at = now; s->dma_us = us; }
    uint64_t est = now + KMIN((us - s->dma_us) * 48 / 1000, 960ull);
    uint64_t pos = est < end ? est : end;
    if (pos > s->t0 && pos - s->t0 > s->hw) s->hw = pos - s->t0;
    if (now >= end || mx_stream_end(s->voice, s->appl) == -ENOENT) {
        s->hw = s->appl;
        st_stop(s);
        if (s->state == ST_DRAINING) s->state = ST_SETUP;
        else {
            s->dry_ns = clock_ns();
            if (s->xruns++ < 20)
                klog(KLOG_INFO, "snd: pid %d ran dry at frame %llu (%llu ms played): it wrote %llu ms ago; the mixer's longest pause since: %llu ms",
                     s->pid, (unsigned long long)s->hw, (unsigned long long)(s->hw / 48),
                     (unsigned long long)((s->dry_ns - s->wrote_ns) / 1000000), (unsigned long long)s->pause_ms);
        }
        s->trig_ns = clock_ns();
    }
}

/* it plays (again) */
static void gap_end(struct spcm *s)
{
    uint64_t ms = s->dry_ns ? (clock_ns() - s->dry_ns) / 1000000 : GAP_MS;
    if (ms < GAP_MS) { s->gaps++; s->gap_ms += ms; }
    s->dry_ns = 0;
}

/* the program wrote up to appl: the mixer plays it (a dry stream starts again
 * once a period is waiting) */
static void st_feed(struct spcm *s)
{
    if (s->cap || s->state != ST_RUNNING) return;
    if (s->voice >= 0) { mx_stream_end(s->voice, s->appl); return; }
    if (s->appl - s->hw < KMIN((uint64_t)s->period, (uint64_t)s->bufsz / 2)) return;
    mx_stream v = mx_stream_start_dev(s->ring, s->bufsz, s->hw, &s->t0, prog_g(s->prog), s->dev);   /* sounddevs: the output it picked */
    if (v < 0) return;
    s->voice = v;
    gap_end(s);
    mx_stream_end(v, s->appl);
}

static int st_start(struct spcm *s)
{
    if (s->state != ST_PREPARED) return -EBADFD_;
    if (s->cap) {
        s->state = ST_RUNNING;
        s->trig_ns = clock_ns();
        ctl_record(s->prog, 1);
        cap_kick();
        return 0;
    }
    mx_stream v = mx_stream_start_dev(s->ring, s->bufsz, s->hw, &s->t0, prog_g(s->prog), s->dev);   /* sounddevs: the output it picked */
    if (v < 0) return v;
    s->voice = v;
    s->state = ST_RUNNING;
    s->trig_ns = clock_ns();
    gap_end(s);
    mx_stream_end(v, s->appl);
    return 0;
}

static uint64_t st_avail(struct spcm *s)
{
    if (s->cap) return s->hw - s->appl;             /* recorded and not read yet */
    uint64_t used = s->appl - s->hw;
    return used >= s->bufsz ? 0 : s->bufsz - used;
}

/* ------------------------------------------------------------ hw_params */
struct iv { uint32_t min, max; int omin, omax, integer, empty; };

static void iv_get(const uint8_t *hp, int p, struct iv *v)
{
    const uint8_t *k = hp + HP_IV(p);
    uint32_t f = get32(k + 8);
    v->min = get32(k);
    v->max = get32(k + 4);
    v->omin = f & 1;
    v->omax = (f >> 1) & 1;
    v->integer = (f >> 2) & 1;
    v->empty = (f >> 3) & 1;
}
static void iv_put(uint8_t *hp, int p, const struct iv *v)
{
    uint8_t *k = hp + HP_IV(p);
    put32(k, v->min);
    put32(k + 4, v->max);
    put32(k + 8, (uint32_t)(v->omin | v->omax << 1 | v->integer << 2 | v->empty << 3));
}
static int iv_bad(struct iv *v)
{
    if (v->integer) {
        if (v->omin) { if (v->min == 0xFFFFFFFFu) return 1; v->min++; v->omin = 0; }
        if (v->omax) { if (v->max == 0) return 1; v->max--; v->omax = 0; }
    }
    return v->empty || v->min > v->max || (v->min == v->max && (v->omin || v->omax));
}
/* v &= [lo, hi] (open ends as flagged); 1 if v changed */
static int iv_refine(struct iv *v, uint64_t lo, int lo_open, uint64_t hi, int hi_open)
{
    int ch = 0;
    if (lo > 0xFFFFFFFFull) { lo = 0xFFFFFFFFull; lo_open = 1; }
    if (hi > 0xFFFFFFFFull) { hi = 0xFFFFFFFFull; hi_open = 0; }
    if (lo > v->min || (lo == v->min && lo_open && !v->omin)) { v->min = (uint32_t)lo; v->omin = lo_open; ch = 1; }
    if (hi < v->max || (hi == v->max && hi_open && !v->omax)) { v->max = (uint32_t)hi; v->omax = hi_open; ch = 1; }
    return ch;
}
static uint64_t cdiv(uint64_t a, uint64_t b) { return b ? (a + b - 1) / b : 0xFFFFFFFFull; }

/* frames <-> microseconds at 48 kHz: f frames last f * 1000 / 48 us */
static int frames_from_time(struct iv *f, const struct iv *t)
{
    uint64_t lo = cdiv((uint64_t)t->min * 48, 1000), hi = (uint64_t)t->max * 48 / 1000;
    if (t->omin && (uint64_t)t->min * 48 % 1000 == 0) lo++;
    if (t->omax && (uint64_t)t->max * 48 % 1000 == 0 && hi) hi--;
    return iv_refine(f, lo, 0, hi, 0);
}
static int time_from_frames(struct iv *t, const struct iv *f)
{
    uint64_t a = (uint64_t)f->min * 1000, b = (uint64_t)f->max * 1000;
    return iv_refine(t, a / 48, a % 48 != 0, cdiv(b, 48), b % 48 != 0);
}

/* refine the whole space: masks to what the card takes, fixed values, then
 * the relations between sizes, bytes, times and periods until nothing moves.
 * 0 or -EINVAL (empty); *cmask = the parameters that changed */
static int hp_refine(uint8_t *hp, uint32_t *cmask)
{
    static const uint32_t want[3] = { 1u << 0 | 1u << 3, 1u << 2, 1u << 0 };   /* MMAP/RW_INTERLEAVED, S16_LE, STD */
    *cmask = 0;
    for (int m = 0; m < 3; m++) {
        uint8_t *k = hp + HP_MASK(m);
        uint32_t w0 = get32(k), nw = w0 & want[m];
        int rest = 0;
        for (int i = 1; i < 8; i++) if (get32(k + i * 4)) rest = 1;
        if (!nw) return -EINVAL;
        if (nw != w0 || rest) { *cmask |= 1u << m; put32(k, nw); for (int i = 1; i < 8; i++) put32(k + i * 4, 0); }
    }
    struct iv v[20];
    for (int p = P_SAMPLE_BITS; p <= P_TICK_TIME; p++) iv_get(hp, p, &v[p]);
    uint32_t ch = 0;
#define R(p, lo, lop, hi, hip) do { if (iv_refine(&v[p], lo, lop, hi, hip)) ch |= 1u << (p); } while (0)
    R(P_SAMPLE_BITS, 16, 0, 16, 0);
    R(P_FRAME_BITS, 32, 0, 32, 0);
    R(P_CHANNELS, 2, 0, 2, 0);
    R(P_RATE, 48000, 0, 48000, 0);
    /* discord-perf: a period of 5 ms at least, as alsa-lib's own defaults (minperiodtime 5000).  32 frames (0.7 ms) was the
     * smallest here, and a program that leaves the period open gets the smallest: it was woken 1,500 times a second, and
     * each of its requests woke dv-sound and the kernel.  "near" asks (set_period_time_near, set_params) still fit */
    R(P_PERIOD_SIZE, PERIOD_MIN, 0, 16384, 0);
    R(P_PERIODS, 2, 0, 1024, 0);
    R(P_BUFFER_SIZE, 2 * PERIOD_MIN, 0, SND_MAXBUF, 0);
    v[P_PERIOD_SIZE].integer = v[P_BUFFER_SIZE].integer = v[P_PERIODS].integer = 1;
    v[P_PERIOD_BYTES].integer = v[P_BUFFER_BYTES].integer = 1;
    for (int round = 0; round < 32; round++) {
        uint32_t c0 = ch;
        for (int p = P_SAMPLE_BITS; p <= P_TICK_TIME; p++) if (iv_bad(&v[p])) return -EINVAL;
        struct iv *ps = &v[P_PERIOD_SIZE], *pb = &v[P_PERIOD_BYTES], *pt = &v[P_PERIOD_TIME], *np = &v[P_PERIODS];
        struct iv *bs = &v[P_BUFFER_SIZE], *bb = &v[P_BUFFER_BYTES], *bt = &v[P_BUFFER_TIME];
        R(P_PERIOD_SIZE, cdiv(pb->min, 4), 0, pb->max / 4, 0);
        R(P_PERIOD_BYTES, (uint64_t)ps->min * 4, 0, (uint64_t)ps->max * 4, 0);
        R(P_BUFFER_SIZE, cdiv(bb->min, 4), 0, bb->max / 4, 0);
        R(P_BUFFER_BYTES, (uint64_t)bs->min * 4, 0, (uint64_t)bs->max * 4, 0);
        if (frames_from_time(ps, pt)) ch |= 1u << P_PERIOD_SIZE;
        if (time_from_frames(pt, ps)) ch |= 1u << P_PERIOD_TIME;
        if (frames_from_time(bs, bt)) ch |= 1u << P_BUFFER_SIZE;
        if (time_from_frames(bt, bs)) ch |= 1u << P_BUFFER_TIME;
        R(P_BUFFER_SIZE, (uint64_t)ps->min * np->min, 0, (uint64_t)ps->max * np->max, 0);
        R(P_PERIOD_SIZE, cdiv(bs->min, np->max), 0, bs->max / (np->min ? np->min : 1), 0);
        R(P_PERIODS, cdiv(bs->min, ps->max), 0, bs->max / (ps->min ? ps->min : 1), 0);
        if (ch == c0) break;
    }
#undef R
    for (int p = P_SAMPLE_BITS; p <= P_TICK_TIME; p++) {
        if (iv_bad(&v[p])) return -EINVAL;
        iv_put(hp, p, &v[p]);
    }
    *cmask |= ch;
    put32(hp + HP_INFO, INFO_MMAP | INFO_MMAP_VALID | INFO_INTERLEAVED | INFO_BLOCK_TRANSFER | INFO_PAUSE);
    put32(hp + HP_MSBITS, 16);
    put32(hp + HP_RATE_NUM, 48000);
    put32(hp + HP_RATE_DEN, 1);
    put64(hp + HP_FIFO, 0);
    return 0;
}

/* refine, then pick one configuration: the smallest period, the most periods */
static int hp_choose(uint8_t *hp)
{
    uint32_t cm;
    int r = hp_refine(hp, &cm);
    if (r) return r;
    struct iv ps, np, bs;
    iv_get(hp, P_PERIOD_SIZE, &ps);
    ps.max = ps.min;
    iv_put(hp, P_PERIOD_SIZE, &ps);
    if ((r = hp_refine(hp, &cm))) return r;
    iv_get(hp, P_PERIODS, &np);
    iv_get(hp, P_BUFFER_SIZE, &bs);
    uint64_t n = bs.max / ps.min;
    if (n > np.max) n = np.max;
    if (n < np.min || n * ps.min < bs.min) return -EINVAL;
    np.min = np.max = (uint32_t)n;
    iv_put(hp, P_PERIODS, &np);
    return hp_refine(hp, &cm);
}

/* ------------------------------------------------------------ ioctls */
/* sounddevs: subdevice sub of a stream's direction: 0 the default, then each connected device in the order */
static int sub_count(int dir)
{
    int n = 1;
    for (int i = 0; i < DS_N; i++) n += ds_dev[dir][i].used && ds_dev[dir][i].present;
    return n;
}
static struct sdev *sub_dev(int dir, int sub)
{
    for (int r = 0, k = 0; sub > 0; r++) {
        struct sdev *d = ds_nth(dir, r);
        if (!d) return 0;
        if (d->present && ++k == sub) return d;
    }
    return 0;
}

static void fill_info(uint8_t *k, int stream, int sub)
{
    int dir = stream ? DS_IN : DS_OUT, n = sub_count(dir);
    struct sdev *d = sub_dev(dir, sub);
    memset(k, 0, 288);
    put32(k + 4, (uint32_t)sub);
    put32(k + 8, (uint32_t)stream);
    if (d) {
        strlcpy((char *)k + 16, d->key, 64);
        strlcpy((char *)k + 80, d->name[0] ? d->name : d->key, 80);
        strlcpy((char *)k + 160, d->name[0] ? d->name : d->key, 32);
    } else {
        int p = ds_pick(dir);
        strlcpy((char *)k + 16, "DeviOS", 64);
        strlcpy((char *)k + 80, "DeviOS HD Audio", 80);
        strlcpy((char *)k + 160, "subdevice #0", 32);
        if (p >= 0) strlcpy((char *)k + 224, ds_dev[dir][p].key, 64);      /* reserved: the default's key now */
    }
    put32(k + 200, (uint32_t)n);                    /* subdevices_count */
    put32(k + 204, (uint32_t)n);                    /* subdevices_avail */
}

static void put_ts(uint8_t *k, uint64_t ns) { put64(k, ns / 1000000000ull); put64(k + 8, ns % 1000000000ull); }

/* snd_pcm_status (152 bytes on x86-64) */
static void fill_status(struct spcm *s, uint8_t *k)
{
    memset(k, 0, 152);
    put32(k, (uint32_t)s->state);
    put_ts(k + 8, s->trig_ns);
    put_ts(k + 24, clock_ns());
    put64(k + 40, bnd(s, s->appl));
    put64(k + 48, bnd(s, s->hw));
    put64(k + 56, s->state == ST_RUNNING || s->state == ST_DRAINING || s->state == ST_PAUSED ? s->cap ? s->hw - s->appl : s->appl - s->hw : 0);
    put64(k + 64, st_avail(s));
    put64(k + 72, st_avail(s));
    put_ts(k + 96, (s->hw * 1000000000ull) / 48000);  /* audio_tstamp: the time the frames played */
}

/* the answer's data: n bytes of k */
static long answer(struct dvs_req *r, const void *k, uint32_t n)
{
    memcpy(r->out, k, n);
    r->outlen = n;
    return 0;
}

/* WRITEI: copy what fits from the program's buffer; a blocking write that is
 * not done waits (DVS_DEFER, r->prog = frames done so far) */
static long pcm_writei(struct spcm *s, struct dvs_req *r, uint64_t ubuf, uint64_t frames, int64_t *res)
{
    uint64_t done = r->prog;
    st_update(s);
    if (s->state == ST_XRUN) { if (!done) return -EPIPE; *res = (int64_t)done; return 0; }
    if (s->state != ST_PREPARED && s->state != ST_RUNNING) return -EBADFD_;
    uint64_t n = frames - done, av = st_avail(s);
    if (n > av) n = av;
    while (n) {
        uint32_t slot = (uint32_t)(s->appl % s->bufsz);
        uint64_t c = n < s->bufsz - slot ? n : s->bufsz - slot;
        if (dvs_rdmem(r, ubuf + done * 4, s->ring + (size_t)slot * 2, c * 4)) {
            if (!done) return -EFAULT;
            break;
        }
        s->appl += c;
        s->total += c;
        done += c;
        n -= c;
    }
    r->prog = done;
    pg_set(s);
    if (s->state == ST_PREPARED && s->appl >= (s->start_thr ? s->start_thr : 1)) {
        int e = st_start(s);
        if (e) return e;
    } else st_feed(s);
    if (done < frames && !s->nonblock) return DVS_DEFER;
    if (!done && frames) return -EAGAIN;
    *res = (int64_t)done;
    return 0;
}

/* READI, the same the other way round */
static long pcm_readi(struct spcm *s, struct dvs_req *r, uint64_t ubuf, uint64_t frames, int64_t *res)
{
    uint64_t done = r->prog;
    if (s->state == ST_PREPARED && !done && frames) st_start(s);
    if (s->state != ST_RUNNING && !(s->state == ST_PAUSED && done)) { if (!done) return -EBADFD_; *res = (int64_t)done; return 0; }
    uint64_t n = KMIN(frames - done, st_avail(s));
    while (n) {
        uint32_t slot = (uint32_t)(s->appl % s->bufsz);
        uint64_t c = n < s->bufsz - slot ? n : s->bufsz - slot;
        if (dvs_wrmem(r, ubuf + done * 4, s->ring + (size_t)slot * 2, c * 4)) {
            if (!done) return -EFAULT;
            break;
        }
        s->appl += c;
        s->total += c;
        done += c;
        n -= c;
    }
    r->prog = done;
    pg_set(s);
    if (done < frames && !s->nonblock) return DVS_DEFER;
    if (!done && frames) return -EAGAIN;
    *res = (int64_t)done;
    return 0;
}

/* cap.c: do programs record, and here are n frames for them.  A recorder that does not read loses the newest
 * frames until there is room again (Linux would stop it with an XRUN; not every program gets out of one).  It never
 * gets as many as its stop threshold: alsa-lib calls that an XRUN by itself. */
int alsa_recording(void)
{
    int n = 0;
    for (int i = 0; i < SND_MAXOPEN; i++) n += pcms[i].used && pcms[i].cap && pcms[i].state == ST_RUNNING;
    return n;
}

/* sounddevs: cap.c asks each recording stream which input it wants and says which device it hears */
int alsa_route(void) { return SND_MAXOPEN; }
int alsa_route_dev(int i)
{
    struct spcm *s = &pcms[i];
    if (!s->used || !s->cap || s->state != ST_RUNNING) return -2;
    return ds_resolve(DS_IN, s->dev, s->prog ? s->prog->in : "");
}
void alsa_route_set(int i, int k) { pcms[i].rdev = k; }
int alsa_route_none(void)
{
    for (int i = 0; i < SND_MAXOPEN; i++) if (pcms[i].used && pcms[i].cap && pcms[i].state == ST_RUNNING && pcms[i].rdev < 0) return 1;
    return 0;
}

void alsa_captured(int dev, const int16_t *f, uint32_t n)
{
    for (int i = 0; i < SND_MAXOPEN; i++) {
        struct spcm *s = &pcms[i];
        if (!s->used || !s->cap || s->state != ST_RUNNING || !s->bufsz || s->rdev != dev) continue;
        pg_pull(s);
        uint64_t used = s->hw - s->appl, max = (s->stop_thr > 1 && s->stop_thr < s->bufsz ? s->stop_thr : s->bufsz) - 1, room = used < max ? max - used : 0;
        uint32_t c = n < room ? n : (uint32_t)room;
        if (c < n) s->xruns++;
        for (uint32_t k = 0; k < c; ) {
            uint32_t slot = (uint32_t)(s->hw % s->bufsz), m = KMIN(c - k, s->bufsz - slot);
            memcpy(s->ring + (size_t)slot * 2, f + (size_t)k * 2, (size_t)m * 4);
            s->hw += m;
            k += m;
        }
    }
}

static long pcm_ioctl(struct spcm *s, struct dvs_req *r)
{
    uint32_t req = r->req, nr = req & 0xFF, sz = (req >> 16) & 0x3FFF;
    uint64_t arg = r->arg;
    uint8_t k[HP_SIZE];
    if (((req >> 8) & 0xFF) != 'A') return -ENOTTY;
    if (sz > sizeof k) return -EINVAL;
    /* the argument the kernel copied in (len 0: not a pointer) */
    memset(k, 0, sizeof k);
    if (r->inlen) memcpy(k, r->in, r->inlen < sizeof k ? r->inlen : sizeof k);
    int have = r->inlen >= sz;
    switch (nr) {
    case 0x00: { uint32_t v = 0x0002000E; return answer(r, &v, 4); }                           /* PVERSION 2.0.14 */
    case 0x01: fill_info(k, s->cap, s->dev[0] && ds_find(s->cap ? DS_IN : DS_OUT, s->dev) ? s->sub : 0); return answer(r, k, 288);  /* INFO */
    case 0x02: case 0x03: case 0x04: return 0;                                                   /* TSTAMP, TTSTAMP, USER_PVERSION */
    case 0x10: case 0x11: {                                                                      /* HW_REFINE, HW_PARAMS */
        if (sz != HP_SIZE) return -EINVAL;
        if (!have) return -EFAULT;
        uint32_t cm = 0;
        int e;
        if (nr == 0x10) e = hp_refine(k, &cm);
        else {
            if (s->state != ST_OPEN && s->state != ST_SETUP && s->state != ST_PREPARED) return -EBADFD_;
            e = hp_choose(k);
            if (!e) {
                struct iv a, b;
                iv_get(k, P_PERIOD_SIZE, &a);
                iv_get(k, P_BUFFER_SIZE, &b);
                st_stop(s);
                memset(s->ring, 0, PCM_ST_OFF);
                s->period = a.min;
                s->bufsz = b.min;
                s->periods = a.min ? b.min / a.min : 0;
                s->avail_min = s->period;
                s->start_thr = 1;
                s->stop_thr = s->bufsz;
                s->boundary = s->bufsz;
                while (s->boundary * 2 <= 0x7FFFFFFFFFFFFFFFull - s->bufsz) s->boundary *= 2;
                s->appl = s->hw = 0;
                pg_set(s);
                s->state = ST_SETUP;
                klog(KLOG_INFO, "snd: pid %d hw:0,0%s S16_LE 2ch 48000 Hz, period %u, buffer %u frames", s->pid, s->cap ? " (capture)" : "", s->period, s->bufsz);
            }
        }
        if (e) return e;
        put32(k + HP_CMASK, cm);
        put32(k + HP_RMASK, 0);
        return answer(r, k, HP_SIZE); }
    case 0x12:                                                                                   /* HW_FREE */
        if (s->state == ST_RUNNING || s->state == ST_DRAINING) return -EBADFD_;
        st_stop(s);
        s->state = ST_OPEN;
        return 0;
    case 0x13: {                                                                                 /* SW_PARAMS */
        if (sz != 136 || s->state == ST_OPEN) return s->state == ST_OPEN ? -EBADFD_ : -EINVAL;
        if (!have) return -EFAULT;
        uint64_t am = get64(k + 16), b = get64(k + 64);
        s->avail_min = am ? am : 1;
        s->start_thr = get64(k + 32);
        s->stop_thr = get64(k + 40);
        if (b && b % s->bufsz == 0) s->boundary = b;
        put64(k + 64, s->boundary);
        pg_set(s);
        return answer(r, k, 136); }
    case 0x20: case 0x24:                                                                        /* STATUS, STATUS_EXT */
        if (sz != 152) return -EINVAL;
        st_update(s);
        fill_status(s, k);
        return answer(r, k, 152);
    case 0x21: {                                                                                 /* DELAY */
        st_update(s);
        if (s->state == ST_XRUN) return -EPIPE;
        int64_t d = s->cap ? (int64_t)(s->hw - s->appl) : (int64_t)(s->appl - s->hw);
        return answer(r, &d, 8); }
    case 0x22:                                                                                   /* HWSYNC */
        st_update(s);
        return s->state == ST_XRUN ? -EPIPE : 0;
    case 0x23: {                                                                                 /* SYNC_PTR */
        if (sz != 136) return -EINVAL;
        if (!have) return -EFAULT;
        uint32_t fl = get32(k);
        st_update(s);
        if (!(fl & 2)) {                    /* the program's appl_ptr (only moves forward within the buffer) */
            uint64_t a = get64(k + 72), cur = bnd(s, s->appl);
            uint64_t d = s->boundary && a < cur ? a + s->boundary - cur : a - cur;
            if (d && d <= st_avail(s)) {
                s->appl += d;
                s->total += d;
                st_feed(s);
            }
        }
        if (!(fl & 4)) { uint64_t am = get64(k + 80); s->avail_min = am ? am : 1; }
        pg_set(s);
        memset(k + 8, 0, 128);
        put32(k + 8, (uint32_t)s->state);
        put64(k + 16, bnd(s, s->hw));
        put_ts(k + 24, clock_ns());
        put_ts(k + 48, (s->hw * 1000000000ull) / 48000);
        put64(k + 72, bnd(s, s->appl));
        put64(k + 80, s->avail_min);
        return answer(r, k, 136); }
    case 0x40:                                                                                   /* PREPARE */
        if (s->state == ST_OPEN) return -EBADFD_;
        st_stop(s);
        s->appl = s->hw = 0;
        pg_set(s);
        s->state = ST_PREPARED;
        return 0;
    case 0x41:                                                                                   /* RESET */
        st_update(s);
        s->appl = s->hw;                    /* a recorder: what waits is dropped */
        pg_set(s);
        if (s->voice >= 0) mx_stream_end(s->voice, s->appl);
        return 0;
    case 0x42: return st_start(s);                                                               /* START */
    case 0x43:                                                                                   /* DROP */
        if (s->state == ST_OPEN) return -EBADFD_;
        st_update(s);
        st_stop(s);
        if (s->state != ST_SETUP) s->state = ST_SETUP;
        return 0;
    case 0x44:                                                                                   /* DRAIN */
        if (!r->prog) {
            if (s->state == ST_OPEN) return -EBADFD_;
            if (s->cap) { st_stop(s); s->state = ST_SETUP; return 0; }
            if (s->state == ST_PREPARED) {
                if (s->appl == s->hw) { s->state = ST_SETUP; return 0; }
                int e = st_start(s);
                if (e) return e;
            }
            if (s->state == ST_XRUN) { s->state = ST_SETUP; return 0; }
            if (s->state == ST_RUNNING) s->state = ST_DRAINING;
            if (s->state == ST_PAUSED) { st_stop(s); s->state = ST_SETUP; return 0; }
            r->prog = 1;
        }
        st_update(s);
        if (s->state == ST_DRAINING) return s->nonblock ? -EAGAIN : DVS_DEFER;
        return 0;
    case 0x45: {                                                                                 /* PAUSE (arg: an int value) */
        int on = (int)arg;
        st_update(s);
        if (on) {
            if (s->state != ST_RUNNING) return -EBADFD_;
            st_stop(s);
            s->state = ST_PAUSED;
        } else {
            if (s->state != ST_PAUSED) return -EBADFD_;
            s->state = ST_PREPARED;
            int e = st_start(s);
            if (e) { s->state = ST_PAUSED; return e; }
        }
        s->trig_ns = clock_ns();
        return 0; }
    case 0x46: case 0x49: { uint64_t z = 0; return dvs_wrmem(r, arg, &z, 8) ? -EFAULT : 0; }       /* REWIND, FORWARD: none */
    case 0x47: return -ENOSYS;                                                                   /* RESUME */
    case 0x48:                                                                                   /* XRUN */
        st_stop(s);
        s->state = ST_XRUN;
        return 0;
    case 0x50: {                                                                                 /* WRITEI_FRAMES */
        if (sz != 24 || s->cap) return -EINVAL;
        if (!have) return -EFAULT;
        int64_t res = 0;
        long e = pcm_writei(s, r, get64(k + 8), get64(k + 16), &res);
        if (e) return e;
        return dvs_wrmem(r, arg, &res, 8) ? -EFAULT : 0; }                                       /* the result goes back into the _IOW struct */
    case 0x32: {                                                                                 /* CHANNEL_INFO */
        if (sz != 24 || !have) return -EFAULT;
        uint32_t c = get32(k);
        if (c > 1 || !s->ring) return -EINVAL;
        put64(k + 8, 0);
        put32(k + 16, c * 16);
        put32(k + 20, 32);
        return answer(r, k, 24); }
    case 0x51: {                                                                                 /* READI_FRAMES */
        if (sz != 24 || !s->cap) return -EINVAL;
        if (!have) return -EFAULT;
        int64_t res = 0;
        long e = pcm_readi(s, r, get64(k + 8), get64(k + 16), &res);
        if (e) return e;
        return dvs_wrmem(r, arg, &res, 8) ? -EFAULT : 0; }
    case 0x52: case 0x53: return -EINVAL;                                                        /* WRITEN, READN */
    case 0x60: case 0x61: return -ENOSYS;                                                        /* LINK, UNLINK */
    }
    return -ENOTTY;
}

static long card_ioctl(struct spcm *cs, struct dvs_req *r)
{
    uint32_t req = r->req, nr = req & 0xFF, sz = (req >> 16) & 0x3FFF;
    uint8_t k[376];
    if (((req >> 8) & 0xFF) != 'U') return -ENOTTY;
    memset(k, 0, sizeof k);
    if (r->inlen) memcpy(k, r->in, r->inlen < sizeof k ? r->inlen : sizeof k);
    switch (nr) {
    case 0x00: { uint32_t v = 0x00020009; return answer(r, &v, 4); }                           /* PVERSION 2.0.9 */
    case 0x01:                                                                                   /* CARD_INFO */
        memset(k, 0, sizeof k);
        strlcpy((char *)k + 8, "DeviOS", 16);
        strlcpy((char *)k + 24, "DeviOS", 16);
        strlcpy((char *)k + 40, "DeviOS HD Audio", 32);
        strlcpy((char *)k + 72, "DeviOS HD Audio (dv-sound's mixer)", 80);
        strlcpy((char *)k + 168, "DeviOS Mixer", 80);
        return answer(r, k, 376);
    case 0x10: {                                                                                 /* ELEM_LIST: no controls */
        if (r->inlen < 16) return -EFAULT;
        put32(k + 8, 0);
        put32(k + 12, 0);
        return answer(r, k, sz < sizeof k ? sz : (uint32_t)sizeof k); }
    case 0x32: {                                                                                 /* PCM_PREFER_SUBDEVICE: for this process's next open */
        if (r->inlen < 4) return -EFAULT;
        int32_t v;
        memcpy(&v, k, 4);
        cs->prefer = v < 0 ? -1 : v;
        return 0; }
    case 0x16: case 0xD0: return 0;                                                              /* SUBSCRIBE_EVENTS, POWER */
    case 0xD1: { uint32_t v = 0; return answer(r, &v, 4); }                                     /* POWER_STATE: D0 */
    case 0x20: case 0x30: case 0x40: case 0x41: {                                                /* *_NEXT_DEVICE */
        if (r->inlen < 4) return -EFAULT;
        int32_t d;
        memcpy(&d, k, 4);
        d = nr == 0x30 && d < 0 ? 0 : -1;
        return answer(r, &d, 4); }
    case 0x31: {                                                                                 /* PCM_INFO */
        if (r->inlen < 12) return -EFAULT;
        uint32_t sub = get32(k + 4), st = get32(k + 8);
        if (get32(k) != 0 || st > (cap_ninputs() ? 1u : 0u) || (sub != 0xFFFFFFFFu && sub >= (uint32_t)sub_count(st ? DS_IN : DS_OUT))) return -ENOENT;
        fill_info(k, (int)st, sub == 0xFFFFFFFFu ? 0 : (int)sub);
        return answer(r, k, 288); }
    }
    return -ENOTTY;
}

/* ------------------------------------------------------------ the files */
void *alsa_open(int ctl, int cap, uint32_t fid, int pid, int flags, int *err)
{
    if (cap && !cap_ninputs()) { *err = -ENODEV; return 0; }
    struct spcm *tab = ctl ? ctls : pcms, *s = 0;
    int n = ctl ? (int)(sizeof ctls / sizeof ctls[0]) : SND_MAXOPEN;
    for (int i = 0; i < n; i++) if (!tab[i].used) { s = &tab[i]; break; }
    if (!s) { *err = -EBUSY; return 0; }
    memset(s, 0, sizeof *s);
    s->used = 1;
    s->ctl = ctl;
    s->cap = cap;
    s->fid = fid;
    s->voice = -1;
    s->nonblock = (flags & 04000) != 0;             /* O_NONBLOCK */
    s->pid = pid;
    s->prefer = -1;
    s->rdev = -1;
    if (!ctl) {
        for (int i = 0; i < (int)(sizeof ctls / sizeof ctls[0]); i++)    /* the subdevice this process asked for */
            if (ctls[i].used && ctls[i].pid == pid && ctls[i].prefer > 0) {
                struct sdev *d = sub_dev(cap ? DS_IN : DS_OUT, ctls[i].prefer);
                if (d) { strlcpy(s->dev, d->key, sizeof s->dev); s->sub = ctls[i].prefer; }
            }
        if (!(s->ring = dvs_shbuf(fid, PCM_BUF_BYTES))) { s->used = 0; *err = -ENOMEM; return 0; }
        pg_push(s);
        s->prog = ctl_prog(pid);
        ctl_opened(s->prog, pid);
        if (!cap && s->prog) s->prog->plays_too = 1;
        klog(KLOG_INFO, "snd: pid %d opened hw:0,0%s%s%s%s", s->pid, cap ? " (capture)" : "", s->nonblock ? " (non-blocking)" : "", s->dev[0] ? ", device " : "", s->dev);
        s->mask = POLL_ERR | (cap ? POLL_IN : POLL_OUT);     /* OPEN */
        dvs_poll(fid, s->mask);
    }
    return s;
}

void alsa_close(void *f)
{
    struct spcm *s = f;
    if (!s) return;
    if (!s->ctl) {
        st_stop(s);
        s->state = ST_OPEN;
        ctl_closed(s->prog);
        if (s->cap) memset(s->ring, 0, PCM_ST_OFF);          /* nothing recorded stays */
        klog(KLOG_INFO, "snd: pid %d closed hw:0,0: %llu frames, %llu underruns, %llu gaps in the sound (%llu ms)", s->pid,
             (unsigned long long)s->total, (unsigned long long)s->xruns, (unsigned long long)s->gaps, (unsigned long long)s->gap_ms);
        dvs_unmap(s->ring, PCM_BUF_BYTES);
        s->ring = 0;
    }
    s->used = 0;
}

static uint32_t pcm_mask(struct spcm *s)
{
    st_update(s);
    switch (s->state) {
    case ST_XRUN: case ST_OPEN: case ST_SETUP: return POLL_ERR | (s->cap ? POLL_IN : POLL_OUT);
    case ST_RUNNING: case ST_PREPARED: return st_avail(s) >= s->avail_min ? s->cap ? POLL_IN : POLL_OUT : 0;
    }
    return 0;
}

void alsa_tick(void *f)
{
    struct spcm *s = f;
    if (!s || s->ctl) return;
    uint64_t now = clock_ns();
    uint64_t p = s->tick_ns ? (now - s->tick_ns) / 1000000 : 0;
    if (s->total != s->seen) { s->seen = s->total; s->wrote_ns = now; s->pause_ms = p; }
    else s->pause_ms = KMAX(s->pause_ms, p);
    s->tick_ns = now;
    pg_pull(s);
    uint32_t m = pcm_mask(s);
    pg_push(s);
    if (m != s->mask) {
        s->mask = m;
        dvs_poll(s->fid, m);
    }
}

long alsa_ioctl(void *f, struct dvs_req *r)
{
    struct spcm *s = f;
    if (s->ctl) return card_ioctl(s, r);
    pg_pull(s);
    long e = pcm_ioctl(s, r);
    if (e != DVS_DEFER) alsa_tick(s);
    return e;
}
