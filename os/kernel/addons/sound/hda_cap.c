/* hda_cap.c -- recording: the capture half of the module snd-hda,
 * included by hda.c.  The device /dev/snd/dvcap (sndcap.h, docs/sound-capture.md) and the
 * read-only report /proc/hda.
 *
 *  - Inputs: every pin the firmware describes as a microphone or line in (its configuration
 *    word: nothing is assumed about pin numbers), with the shortest route
 *    ADC <- (mixer|selector)* <- pin.  A route never goes through a widget of an output.
 *  - Stream: the first input stream descriptor, tag CAP_TAG, 48 kHz 16-bit stereo, a BDL of
 *    its own over a ring of its own.  Playback's stream, ring and widgets are not touched.
 *  - It runs from SNDCAP_START to SNDCAP_STOP, the close of that file or the module's end,
 *    and at no other time.  An update of the module ends it (the reader opens again): only
 *    the settings go over to the next instance.
 *
 * Calls come from system calls and from the core's sound poller, both under the big kernel
 * lock, and nothing here lets it go: no lock of our own. */
#include "sndcap.h"
#include "vfs.h"
#include "proc.h"
#include "uproc.h"

#define CAP_TAG     2
#define CAP_ENTRIES 8
#define CAP_BYTES   (SNDCAP_RING * 4)
#define CAP_ENTRY   (CAP_BYTES / CAP_ENTRIES)   /* 24576: a multiple of 128 */
#define CAP_MAXIN   6
#define CAP_FILES   8
#define V_GET_PINCTL 0xF07

typedef char cap_info_size[sizeof(struct sndcap_info) == ((SNDCAP_INFO >> 16) & 0x3FFF) ? 1 : -1];
typedef char cap_input_size[sizeof(struct sndcap_input) == ((SNDCAP_INPUT >> 16) & 0x3FFF) ? 1 : -1];
typedef char cap_set_size[sizeof(struct sndcap_set) == ((SNDCAP_SET >> 16) & 0x3FFF) ? 1 : -1];
typedef char cap_pos_size[sizeof(struct sndcap_pos) == ((SNDCAP_POS >> 16) & 0x3FFF) ? 1 : -1];

struct cap_in {
    struct path p;                      /* ADC first, pin last; sel: the connection taken at each node */
    uint8_t  kind, flags;
    int8_t   gnode;                     /* the node of p with the gain, -1: none */
    uint8_t  gout;                      /* its output amplifier (else the input one) */
    uint32_t gcaps, bcaps;              /* amplifier capabilities: the gain's, the pin's boost */
    uint8_t  gain, boost;               /* steps */
};
struct capf { int used, pid; uint32_t seen; };  /* an open file */

/* what goes over to the next instance of the module */
struct cap_state {
    int32_t selected, muted, n;
    struct { uint8_t nid, gain, boost, pad; } in[CAP_MAXIN];
};

static struct cap_in cin[CAP_MAXIN];
static int cap_n;
static int cap_sel = -1, cap_act = -1, cap_muted;
static uint32_t cap_gen = 1;
static struct capf cfile[CAP_FILES];
static struct capf *cap_rec;            /* the file that records, 0: the stream is stopped */
static int16_t *cap_ring;
static uint32_t *cap_bdl;
static uint32_t cap_pinctl;             /* the active pin's control as it was before us */
static int cap_posbuf, cap_fifo, cap_told;
static uint32_t cap_last;               /* the ring slot the hardware was at */
static uint64_t cap_raw, cap_next, cap_lost, cap_silent, cap_last_us, cap_move_us, cap_start_us, cap_ns;

static struct widget *cap_w(const struct cap_in *c, int i) { return &wid[c->p.w[i]]; }
static struct widget *cap_pin(const struct cap_in *c) { return cap_w(c, c->p.n - 1); }

/* ---- amplifiers: capabilities are offset 6:0, steps 14:8, step size 22:16 (0.25 dB each), mute 31 */
static int amp_steps(uint32_t caps) { return (int)((caps >> 8) & 0x7F); }
static int amp_cdb(uint32_t caps, int step)
{
    return amp_steps(caps) ? (step - (int)(caps & 0x7F)) * (int)(((caps >> 16) & 0x7F) + 1) * 25 : 0;
}
static int amp_step(uint32_t caps, int cdb)     /* the nearest step */
{
    int unit = (int)(((caps >> 16) & 0x7F) + 1) * 25, v = cdb + (int)(caps & 0x7F) * unit;
    return KCLAMP(v < 0 ? 0 : (v + unit / 2) / unit, 0, amp_steps(caps));
}
static void amp_set(struct widget *x, int out, int idx, int step, int mute)
{
    cmd(x->nid, V_SET_AMP, (out ? 0x8000u : 0x4000u) | 0x3000u | (uint32_t)idx << 8 | (mute ? 0x80u : 0) | (uint32_t)step);
}

static const char *cap_kind(int k)
{
    return k == SNDCAP_MIC_INTERNAL ? "Internal microphone" : k == SNDCAP_MIC_JACK ? "Microphone jack" : "Line in";
}
static void cap_name(int k, char *b, size_t n)
{
    int same = 1;
    for (int i = 0; i < k; i++)
        same += cin[i].kind == cin[k].kind;
    if (same == 1)
        ksnprintf(b, n, "%s", cap_kind(cin[k].kind));
    else
        ksnprintf(b, n, "%s %d", cap_kind(cin[k].kind), same);
}

/* ---------------------------------------------------------------- inputs */
static int path_has(const struct path *p, int w)
{
    for (int i = 0; i < p->n; i++)
        if (p->w[i] == w)
            return 1;
    return 0;
}

/* a route of at most max steps from node w (the ADC at depth 0) to the pin */
static int cap_find(struct path *p, int w, int depth, int max, int pin)
{
    struct widget *x = &wid[w];
    p->w[depth] = (uint8_t)w;
    if (w == pin) {
        p->n = (uint8_t)(depth + 1);
        return 1;
    }
    if (depth >= max || (depth && x->type != WT_MIX && x->type != WT_SEL) ||
        path_has(&pspk, w) || path_has(&php, w) || path_has(&pline, w))
        return 0;
    for (int i = 0; i < x->nconn; i++) {
        int c = widx(x->conn[i]), seen = 0;
        for (int d = 0; d <= depth; d++)
            seen |= p->w[d] == c;
        if (c < 0 || seen)
            continue;
        p->sel[depth] = (uint8_t)i;
        if (cap_find(p, c, depth + 1, max, pin))
            return 1;
    }
    return 0;
}

static void cap_amps(struct cap_in *c)
{
    c->gnode = -1;
    for (int i = 0; i < c->p.n - 1 && c->gnode < 0; i++) {
        struct widget *x = cap_w(c, i);
        for (int out = 0; out < 2; out++) {     /* bit 1: an input amplifier, bit 2: an output one */
            uint32_t a = x->caps & (out ? 1u << 2 : 1u << 1) ? ampcaps(x, out) : 0;
            if (a == ~0u || !amp_steps(a))
                continue;
            c->gnode = (int8_t)i;
            c->gout = (uint8_t)out;
            c->gcaps = a;
            break;
        }
    }
    struct widget *pin = cap_pin(c);
    c->bcaps = pin->caps & (1u << 1) ? ampcaps(pin, 0) : 0;
    if (c->bcaps == ~0u)
        c->bcaps = 0;
    c->gain = (uint8_t)KMIN((int)(c->gcaps & 0x7F), amp_steps(c->gcaps));
    c->boost = (uint8_t)KMIN((int)(c->bcaps & 0x7F), amp_steps(c->bcaps));
}

/* the jacks: which have something in them; 1 when that changed */
static int cap_sense(void)
{
    int changed = 0;
    for (int i = 0; i < cap_n; i++) {
        struct cap_in *c = &cin[i];
        if (!(c->flags & SNDCAPF_SENSE))
            continue;
        struct widget *pin = cap_pin(c);
        if ((pin->pincaps >> 1) & 1)            /* trigger required */
            cmd(pin->nid, 0x709, 0);
        uint32_t s = cmd(pin->nid, V_SENSE, 0);
        uint8_t f = (uint8_t)((c->flags & ~SNDCAPF_PLUGGED) | (s >> 31 ? SNDCAPF_PLUGGED : 0));
        if (s == ~0u || f == c->flags)
            continue;
        c->flags = f;
        changed = 1;
        klog(KLOG_INFO, "hda: jack 0x%02x (%s) %s", pin->nid, cap_kind(c->kind), s >> 31 ? "plugged" : "unplugged");
    }
    cap_gen += (uint32_t)changed;
    return changed;
}

static int cap_want(void)
{
    if (cap_sel >= 0)
        return cap_sel;
    for (int i = 0; i < cap_n; i++)
        if ((cin[i].flags & SNDCAPF_SENSE) && (cin[i].flags & SNDCAPF_PLUGGED))
            return i;
    for (int i = 0; i < cap_n; i++)
        if (cin[i].kind == SNDCAP_MIC_INTERNAL)
            return i;
    return cap_n ? 0 : -1;
}

/* the codec's widgets are known: which inputs are there (changes nothing in the codec) */
static void cap_discover(void)
{
    cap_n = 0;
    if (!((gcap >> 8) & 15))
        return;
    for (int i = 0; i < nwid && cap_n < CAP_MAXIN; i++) {
        struct widget *x = &wid[i];
        uint32_t dev = (x->config >> 20) & 15, port = x->config >> 30;
        struct cap_in *c = &cin[cap_n];
        if (x->type != WT_PIN || !(x->pincaps & (1u << 5)) || port == 1 || (dev != 0x8 && dev != 0xA))
            continue;
        memset(c, 0, sizeof *c);
        for (int max = 1; max < 6 && !c->p.n; max++)
            for (int a = 0; a < nwid && !c->p.n; a++)
                if (wid[a].type == 1 && !(wid[a].caps & (1u << 9)))     /* an ADC, not S/PDIF */
                    cap_find(&c->p, a, 0, max, i);
        if (!c->p.n) {
            klog(KLOG_INFO, "hda: input pin 0x%02x has no way to a converter", x->nid);
            continue;
        }
        int inside = port == 2 || ((x->config >> 28) & 3) == 1;
        c->kind = dev == 0x8 ? SNDCAP_LINE : inside ? SNDCAP_MIC_INTERNAL : SNDCAP_MIC_JACK;
        if (((x->config >> 16) & 15) == 6)
            c->flags |= SNDCAPF_DIGITAL;
        if (c->kind == SNDCAP_MIC_INTERNAL)
            c->flags |= SNDCAPF_PLUGGED;
        else if ((x->pincaps & (1u << 2)) && !(x->config & (1u << 8)))
            c->flags |= SNDCAPF_SENSE;
        cap_amps(c);
        char via[40];
        int o = 0;
        for (int k = c->p.n - 2; k >= 0; k--)
            o += ksnprintf(via + o, sizeof via - (size_t)o, " -> 0x%02x", cap_w(c, k)->nid);
        klog(KLOG_INFO, "hda: input 0x%02x (%s%s)%s, config %08x", x->nid, cap_kind(c->kind),
             c->flags & SNDCAPF_DIGITAL ? ", digital" : "", via, (unsigned)x->config);
        cap_n++;
    }
    cap_sense();
    cap_act = cap_want();
}

/* ----------------------------------------------------------------- route */
static void cap_gain(const struct cap_in *c)
{
    if (c->gnode >= 0)
        amp_set(cap_w(c, c->gnode), c->gout, c->gout ? 0 : c->p.sel[c->gnode], c->gain, cap_muted);
    if (c->bcaps)
        amp_set(cap_pin(c), 0, 0, c->boost, 0);
}

static void cap_route(const struct cap_in *c)
{
    struct widget *pin = cap_pin(c), *adc = cap_w(c, 0);
    uint32_t v = (pin->pincaps >> 8) & 0xFF, ctl = 0x20;        /* input on; the bias voltages it can give */
    if (c->kind != SNDCAP_LINE && !(c->flags & SNDCAPF_DIGITAL))
        ctl |= v & 0x10 ? 4 : v & 2 ? 1 : v & 0x20 ? 5 : 0;     /* 80 %, 50 %, 100 % */
    if (pin->caps & (1u << 10))
        cmd(pin->nid, V_POWER, 0);
    cap_pinctl = cmd(pin->nid, V_GET_PINCTL, 0);
    cmd(pin->nid, V_PINCTL, ctl);
    for (int i = c->p.n - 2; i >= 0; i--) {
        struct widget *x = cap_w(c, i);
        if (x->caps & (1u << 10))
            cmd(x->nid, V_POWER, 0);
        if (i && (x->caps & (1u << 2)))
            amp(x, 1, 0, 0);
        if (x->type == WT_MIX) {
            if (x->caps & (1u << 1))
                for (int k = 0; k < x->nconn; k++)
                    amp(x, 0, k, k != c->p.sel[i]);
        } else {
            if (x->nconn > 1)
                cmd(x->nid, V_SEL, c->p.sel[i]);
            if ((x->caps & (1u << 1)) && (i != c->gnode || c->gout))
                amp(x, 0, c->p.sel[i], 0);      /* the gain's own: below, it may be muted */
        }
    }
    cap_gain(c);
    cmd(adc->nid, V_SET_FMT, FMT_48K_16_2);
    cmd(adc->nid, V_STREAM, CAP_TAG << 4);
}

static void cap_unroute(const struct cap_in *c)
{
    cmd(cap_w(c, 0)->nid, V_STREAM, 0);
    if (c->gnode >= 0)
        amp_set(cap_w(c, c->gnode), c->gout, c->gout ? 0 : c->p.sel[c->gnode], 0, 1);
    if (cap_pinctl != ~0u)
        cmd(cap_pin(c)->nid, V_PINCTL, cap_pinctl);
}

/* the selection or a jack changed */
static void cap_choose(void)
{
    int k = cap_want();
    if (k == cap_act)
        return;
    if (cap_rec) {
        cap_unroute(&cin[cap_act]);
        cap_route(&cin[k]);
        klog(KLOG_INFO, "hda: recording goes on from pin 0x%02x (%s)", cap_pin(&cin[k])->nid, cap_kind(cin[k].kind));
    }
    cap_act = k;
    cap_gen++;
}

/* ---------------------------------------------------------------- stream */
#define CSD 0x80                        /* the first input stream's registers (posbuf slot 0) */

/* count the frames the hardware has written */
static void cap_update(void)
{
    if (!cap_rec)
        return;
    uint64_t now = clock_us(), el = (now - cap_last_us) * 48 / 1000;
    uint32_t b = cap_posbuf ? posbuf[0] : r32(CSD + SD_LPIB);
    if (!cap_raw && !b && !cap_posbuf && now - cap_start_us > 20000 && posbuf[0]) {
        cap_posbuf = 1;                 /* LPIB does not move: the DMA position buffer does */
        b = posbuf[0];
    }
    uint32_t fr = b >= CAP_BYTES ? 0 : b / 4;
    uint64_t d = (fr + SNDCAP_RING - cap_last) % SNDCAP_RING;
    if (d > el + SNDCAP_RING / 4 && el < SNDCAP_RING / 4)
        return;                         /* read a hair behind */
    if (el > d + SNDCAP_RING / 2) {     /* whole laps nobody saw; a clock that fits none: it stood still */
        uint64_t laps = (el - d + SNDCAP_RING / 2) / SNDCAP_RING, t = d + laps * SNDCAP_RING;
        if ((t > el ? t - el : el - t) < SNDCAP_RING / 8)
            d = t;
    }
    cap_last = fr;
    cap_last_us = now;
    cap_ns = clock_ns();
    cap_raw += d;
    if (d)
        cap_move_us = now;
    else if (now - cap_move_us > 200000 && !cap_told) {
        cap_told = 1;
        klog(KLOG_WARN, "hda: recording: the input stream does not move (control %08x)", (unsigned)r32(CSD + SD_CTL));
    }
}

/* what is surely in memory: the counter less the FIFO */
static uint64_t cap_pos(void) { return cap_raw > (uint64_t)cap_fifo ? cap_raw - (uint64_t)cap_fifo : 0; }

static int cap_start(struct capf *f)
{
    if (cap_rec)
        return cap_rec == f ? 0 : -EBUSY;
    if (cap_n)
        cap_sense();
    int k = cap_want();
    if (k < 0)
        return -ENODEV;
    if (!cap_ring && !(cap_ring = mod_dma_alloc(self_m, CAP_BYTES, 4096)))
        return -ENOMEM;
    memset(cap_ring, 0, CAP_BYTES);
    sound_flush(cap_ring, CAP_BYTES);
    cap_bdl = (uint32_t *)(dmapage + 3328);
    int rc = sd_prepare(CSD, cap_bdl, CAP_ENTRIES, cap_ring, CAP_ENTRY, CAP_TAG);
    if (rc)
        return rc;
    posbuf[0] = 0;
    sound_flush((const void *)(uintptr_t)posbuf, 8);
    cap_route(&cin[k]);
    if (cap_act != k)
        cap_act = k;
    cap_fifo = KCLAMP((r16(CSD + SD_FIFOS) + 1) / 4, 32, 1024);
    cap_raw = cap_next = cap_lost = cap_silent = 0;
    cap_last = 0;
    cap_told = 0;
    cap_posbuf = 0;
    cap_start_us = cap_move_us = cap_last_us = clock_us();
    cap_ns = clock_ns();
    cap_rec = f;
    f->pid = proc_self();               /* who records: not always the process that opened the file */
    w32(CSD + SD_CTL, (r32(CSD + SD_CTL) & 0x00FFFFFFu) | 2);   /* RUN */
    cap_gen++;
    klog(KLOG_INFO, "hda: recording for pid %d from pin 0x%02x (%s)%s", f->pid, cap_pin(&cin[k])->nid,
         cap_kind(cin[k].kind), cap_muted ? ", muted" : "");
    return 0;
}

static void cap_stop(void)
{
    if (!cap_rec)
        return;
    cap_update();
    w32(CSD + SD_CTL, r32(CSD + SD_CTL) & 0x00FFFFFDu);
    waitreg(CSD + SD_CTL, 4, 2, 0, 2000);
    cap_unroute(&cin[cap_act]);
    memset(cap_ring, 0, CAP_BYTES);     /* nothing recorded is kept */
    sound_flush(cap_ring, CAP_BYTES);
    klog(KLOG_INFO, "hda: recording for pid %d ended after %llu ms", cap_rec->pid,
         (unsigned long long)((clock_us() - cap_start_us) / 1000));
    cap_rec = 0;
    cap_gen++;
}

/* twice a second, from the core's sound poller (its jack_poll) */
static void cap_tick(void)
{
    int files = 0;
    for (int i = 0; i < CAP_FILES; i++)
        files += cfile[i].used;
    if (!files)
        return;
    cap_update();
    if (cap_sense())
        cap_choose();
}

/* ------------------------------------------------------- /dev/snd/dvcap */
static void *cap_open(void *ctx, int flags, int *err)
{
    (void)ctx; (void)flags;
    if (!mmio) { *err = -ENODEV; return 0; }
    for (int i = 0; i < CAP_FILES; i++)
        if (!cfile[i].used) {
            cfile[i].used = 1;
            cfile[i].pid = proc_self();
            cfile[i].seen = 0;
            if (cap_sense())
                cap_choose();
            return &cfile[i];
        }
    *err = -EMFILE;
    return 0;
}

static void cap_close(void *ctx)
{
    struct capf *f = ctx;
    if (f && f == cap_rec)
        cap_stop();
    if (f)
        f->used = 0;
}

static ssize_t cap_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)off; (void)flags;
    if (!mmio)
        return -ENODEV;
    if (ctx != cap_rec || n < 4)
        return -EINVAL;
    cap_update();
    uint64_t pos = cap_pos();
    if (pos - cap_next > SNDCAP_RING - 2048) {          /* the hardware is about to lap us */
        uint64_t to = pos - SNDCAP_RING / 2;
        cap_lost += to - cap_next;
        cap_next = to;
    }
    uint64_t k = KMIN(pos - cap_next, (uint64_t)(n / 4));
    if (!k)
        return -EAGAIN;
    int16_t *out = buf;
    for (uint64_t done = 0; done < k;) {
        uint32_t s = (uint32_t)((cap_next + done) % SNDCAP_RING);
        uint32_t m = (uint32_t)KMIN(k - done, (uint64_t)(SNDCAP_RING - s));
        sound_flush(cap_ring + s * 2, m * 4);           /* the controller may not snoop */
        memcpy(out + done * 2, cap_ring + s * 2, m * 4);
        done += m;
    }
    uint64_t z = cap_muted ? k : cap_silent > cap_next ? KMIN(cap_silent - cap_next, k) : 0;
    memset(out, 0, (size_t)z * 4);
    cap_next += k;
    return (ssize_t)(k * 4);
}

static int cap_vpoll(void *ctx)
{
    struct capf *f = ctx;
    if (!mmio)
        return VFS_POLLIN | VFS_POLLHUP;
    if (f != cap_rec)
        return f->seen != cap_gen ? VFS_POLLIN : 0;
    cap_update();
    return cap_pos() > cap_next ? VFS_POLLIN : 0;
}

static int cap_set(const struct sndcap_set *s)
{
    if (s->what == SNDCAP_MUTE) {
        if (cap_muted == (s->value != 0))
            return 0;
        cap_update();
        cap_muted = s->value != 0;
        cap_silent = cap_raw;           /* what came in while muted stays silent */
        if (cap_rec)
            cap_gain(&cin[cap_act]);
        cap_gen++;
        return 0;
    }
    if (s->input < (s->what == SNDCAP_SELECT ? -1 : 0) || s->input >= cap_n)
        return -EINVAL;
    if (s->what == SNDCAP_SELECT) {
        cap_gen += cap_sel != s->input;
        cap_sel = s->input;
        cap_choose();
        return 0;
    }
    struct cap_in *c = &cin[s->input];
    uint32_t caps = s->what == SNDCAP_GAIN ? c->gcaps : s->what == SNDCAP_BOOST ? c->bcaps : 0;
    if (!amp_steps(caps))
        return -EINVAL;
    int step = amp_step(caps, KCLAMP(s->value, -20000, 20000));
    uint8_t *v = s->what == SNDCAP_GAIN ? &c->gain : &c->boost;
    cap_gen += *v != step;
    *v = (uint8_t)step;
    if (cap_rec && s->input == cap_act)
        cap_gain(c);
    return 0;
}

static int cap_ioctl(void *ctx, uint32_t req, void *arg)
{
    struct capf *f = ctx;
    if (req != VFS_IOC_LINUX)
        return -ENOTTY;
    if (!mmio)
        return -ENODEV;
    struct vfs_linux_ioctl *li = arg;
    switch (li->req) {
    case SNDCAP_INFO: {
        struct sndcap_info in;
        memset(&in, 0, sizeof in);
        in.abi = SNDCAP_ABI;
        in.ninputs = cap_n;
        in.selected = cap_sel;
        in.active = cap_act;
        in.recording = cap_rec != 0;
        in.pid = cap_rec ? cap_rec->pid : 0;
        in.muted = cap_muted;
        in.gen = f->seen = cap_gen;
        in.rate = SNDCAP_RATE;
        in.channels = 2;
        in.ring_frames = SNDCAP_RING;
        return ucopy_out(li->mm, li->arg, &in, sizeof in, 1) ? -EFAULT : 0;
    }
    case SNDCAP_INPUT: {
        struct sndcap_input in;
        if (ucopy_in(li->mm, &in, li->arg, sizeof in, 1)) return -EFAULT;
        int k = in.index;
        if (k < 0 || k >= cap_n) return -EINVAL;
        const struct cap_in *c = &cin[k];
        memset(&in, 0, sizeof in);
        in.index = k;
        in.kind = c->kind;
        in.flags = c->flags;
        in.nid = cap_pin(c)->nid;
        in.gain = amp_cdb(c->gcaps, c->gain);
        in.gain_min = amp_cdb(c->gcaps, 0);
        in.gain_max = amp_cdb(c->gcaps, amp_steps(c->gcaps));
        in.gain_step = amp_cdb(c->gcaps, 1) - in.gain_min;
        in.boost = amp_cdb(c->bcaps, c->boost);
        in.boost_max = amp_cdb(c->bcaps, amp_steps(c->bcaps));
        in.boost_step = amp_cdb(c->bcaps, 1) - amp_cdb(c->bcaps, 0);
        cap_name(k, in.name, sizeof in.name);
        return ucopy_out(li->mm, li->arg, &in, sizeof in, 1) ? -EFAULT : 0;
    }
    case SNDCAP_SET: {
        struct sndcap_set s;
        if (ucopy_in(li->mm, &s, li->arg, sizeof s, 1)) return -EFAULT;
        return cap_set(&s);
    }
    case SNDCAP_START:
        return cap_start(f);
    case SNDCAP_STOP:
        if (f == cap_rec) cap_stop();
        return 0;
    case SNDCAP_POS: {
        struct sndcap_pos p;
        memset(&p, 0, sizeof p);
        if (f == cap_rec) {
            cap_update();
            p.pos = cap_pos();
            p.next = cap_next;
            p.lost = cap_lost;
            p.ns = cap_ns;
            p.recording = 1;
            p.stalled = clock_us() - cap_move_us > 200000;
        }
        p.gen = cap_gen;
        p.active = cap_act;
        return ucopy_out(li->mm, li->arg, &p, sizeof p, 1) ? -EFAULT : 0;
    }
    }
    return -ENOTTY;
}

/* ------------------------------------------------------------- /proc/hda */
static int cap_report(char *b, int cap)
{
    static const char *const port[4] = { "jack", "not connected", "built in", "jack and built in" };
    static const char *const dev[16] = { "line out", "speaker", "headphone", "CD", "S/PDIF out", "digital out", "modem line",
        "modem handset", "line in", "aux", "microphone", "telephone", "S/PDIF in", "digital in", "reserved", "other" };
    int o = 0, mic = -1;
#define P(...) do { if (o < cap) o += ksnprintf(b + o, (size_t)(cap - o), __VA_ARGS__); } while (0)
    P("controller %04x:%04x at %02x:%02x.%x, streams: %d in, %d out\n", pdev->vendor, pdev->device, pdev->bus, pdev->dev,
      pdev->fn, (gcap >> 8) & 15, (gcap >> 12) & 15);
    P("codec %d %04x:%04x, subsystem %08x\n", cad, (unsigned)(codec_id >> 16), (unsigned)(codec_id & 0xFFFF),
      (unsigned)cmd(afg, V_SUBSYS, 0));
    for (int i = 0; i < nwid; i++) {
        struct widget *x = &wid[i];
        if (x->type != WT_PIN)
            continue;
        P("pin 0x%02x config %08x caps %08x %s%s: %s", x->nid, (unsigned)x->config, (unsigned)x->pincaps,
          x->pincaps & (1u << 5) ? "in " : "", x->pincaps & (1u << 4) ? "out" : "", port[x->config >> 30]);
        if ((x->config >> 30) != 1)
            P(", %s%s", dev[(x->config >> 20) & 15], ((x->config >> 16) & 15) == 6 ? ", digital" : "");
        P("\n");
    }
    for (int i = 0; i < cap_n; i++) {
        const struct cap_in *c = &cin[i];
        char nm[48];
        cap_name(i, nm, sizeof nm);
        P("input %d: %s, route 0x%02x", i, nm, cap_pin(c)->nid);
        for (int k = c->p.n - 2; k >= 0; k--)
            P(" -> 0x%02x", cap_w(c, k)->nid);
        P(", gain %d (%d to %d), boost %d (to %d) hundredths of a dB%s%s\n", amp_cdb(c->gcaps, c->gain), amp_cdb(c->gcaps, 0),
          amp_cdb(c->gcaps, amp_steps(c->gcaps)), amp_cdb(c->bcaps, c->boost), amp_cdb(c->bcaps, amp_steps(c->bcaps)),
          !(c->flags & SNDCAPF_SENSE) ? "" : c->flags & SNDCAPF_PLUGGED ? ", plugged" : ", unplugged",
          i == cap_act ? ", chosen" : "");
        if (c->kind == SNDCAP_MIC_INTERNAL && mic < 0)
            mic = i;
    }
    P("recording: %s\n", cap_rec ? "yes" : "no");
    const struct pci_dev *acp = pci_find_id(0x1022, 0x15E2, 0);
    if (acp)
        P("AMD audio coprocessor 1022:15e2 at %02x:%02x.%x, revision %02x, class %02x%02x\n", acp->bus, acp->dev, acp->fn,
          pci_read8(acp, 8), pci_read8(acp, 11), pci_read8(acp, 10));
    if (mic >= 0)
        P("microphone: on the codec, %s pin 0x%02x\n", cin[mic].flags & SNDCAPF_DIGITAL ? "digital" : "analog", cap_pin(&cin[mic])->nid);
    else if (acp)
        P("microphone: not on the codec; AMD's audio coprocessor (ACP) is present and may have it\n");
    else
        P("microphone: none found%s\n", cap_n ? " built in; there are other inputs" : "");
#undef P
    return KMIN(o, cap - 1);
}

static ssize_t hdaf_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)ctx; (void)flags;
    if (!mmio)
        return -ENODEV;
    char *b = kmalloc(8192);
    if (!b)
        return -ENOMEM;
    if (!off && cap_sense())
        cap_choose();
    size_t len = (size_t)cap_report(b, 8192);
    size_t k = off >= len ? 0 : KMIN(n, len - (size_t)off);
    memcpy(buf, b + off, k);
    kmfree(b);
    return (ssize_t)k;
}

/* ------------------------------------------------------------ the module */
static const struct vfs_node_ops cap_ops = {
    .read = cap_read, .ioctl = cap_ioctl, .poll = cap_vpoll, .close = cap_close, .open_priv = cap_open,
};
static const struct vfs_node_ops hdaf_ops = { .read = hdaf_read };

/* the driver plays: find the inputs (settings: the previous instance's, or 0) and make the files */
static void cap_up(const struct cap_state *st)
{
    cap_sel = -1;
    cap_muted = 0;
    cap_discover();
    if (st) {
        cap_muted = st->muted != 0;
        for (int i = 0; i < cap_n; i++)
            for (int k = 0; k < st->n && k < CAP_MAXIN; k++)
                if (st->in[k].nid == cap_pin(&cin[i])->nid) {
                    cin[i].gain = (uint8_t)KMIN((int)st->in[k].gain, amp_steps(cin[i].gcaps));
                    cin[i].boost = (uint8_t)KMIN((int)st->in[k].boost, amp_steps(cin[i].bcaps));
                    if (st->selected == k)
                        cap_sel = i;
                }
        cap_act = cap_want();
    }
    int a = vfs_synth_node_mod(SNDCAP_DEV, S_IFCHR | 0600, (116u << 8) | 202, &cap_ops, 0, self_m);
    int b = vfs_synth_node_mod("/proc/hda", S_IFREG | 0444, 0, &hdaf_ops, 0, self_m);
    if (a || b)
        klog(KLOG_WARN, "hda: %s could not be made (%d)", a ? SNDCAP_DEV : "/proc/hda", a ? a : b);
}

static void cap_down(void)
{
    cap_stop();
    /* on a handover the next instance inherits what we still own and would never give this back */
    if (cap_ring && !(r32(CSD + SD_CTL) & 2)) {
        mod_dma_free(self_m, cap_ring);
        cap_ring = 0;
    }
    vfs_synth_remove(SNDCAP_DEV);
    vfs_synth_remove("/proc/hda");
}

static void cap_save(struct cap_state *st)
{
    st->selected = cap_sel;
    st->muted = cap_muted;
    st->n = cap_n;
    for (int i = 0; i < cap_n; i++) {
        st->in[i].nid = cap_pin(&cin[i])->nid;
        st->in[i].gain = cin[i].gain;
        st->in[i].boost = cin[i].boost;
    }
}
