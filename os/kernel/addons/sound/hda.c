// SPDX-License-Identifier: GPL-2.0-or-later
/* The Realtek codec's settings (realtek_init) follow Linux's patch_realtek.c: Copyright (c) 2004 Kailang Yang, PeiSen Hou, Takashi Iwai. */
/* The rest: Copyright (c) 2026 DevianceLe. */
/* hda.c -- Intel High Definition Audio: the controller and the codec.
 *
 * Works with QEMU's intel-hda (8086:2668) + hda-duplex/hda-output/hda-micro
 * and with the test laptop's AMD HD audio (1022:15e3 at 03:00.6) and its Realtek
 * codec.  No interrupts: every wait polls a register against clock_us()
 * with a timeout.
 *
 *  - Controller: CRST reset, GCAP, codec discovery from STATESTS, the
 *    CORB/RIRB command rings (one verb in flight, RIRBSTS cleared after
 *    every response), falling back to the immediate command registers when
 *    the rings do not answer.
 *  - Codec: the audio function group's widget graph is read once; for each
 *    speaker, headphone and line-out pin a path pin -> (mixer|selector)* ->
 *    DAC is searched depth first.  Every node on a path is powered (D0), its
 *    amps unmuted at the 0 dB step, selectors and pins pointed along the
 *    path, the pin's OUT (and HP) drive and EAPD switched on.  All DACs
 *    listen to the one stream (tag 1), so speaker and headphone play the
 *    same audio; the speaker pin is switched off while headphones are in.
 *  - Realtek: the coefficient writes Linux does at every init for the
 *    ALC255/256/236 family (see realtek_init).
 *  - Stream: the first output stream descriptor, 48 kHz 16-bit stereo, a
 *    BDL of HDA_BDL_ENTRIES over the ring; position from LPIB, or from the
 *    DMA position buffer if LPIB does not move.
 *  - Recording: hda_cap.c, included below; only while a program
 *    asks for it.
 *
 * THE MODULE snd-hda.  The core (sound.c) owns the
 * DMA ring and offers it as /dev/snd/dvhw (dv-sound mixes into it); this driver plays it and
 * attaches its running stream (sound_attach).
 * On `modreload snd-hda` the old instance saves everything it knows about
 * the controller, the codec and the stream (struct hda_state) and leaves
 * the stream playing; the new instance adopts it (load_state + probe: the
 * same controller with its stream still running) and attaches warm, so the
 * ~200 ms dv-sound wrote ahead cover the switch and nothing is heard.  A
 * cold start (first load, modreload -c, a restart after a crash) resets the
 * controller and sets the codec up again. */
#include "hda.h"
#include "snddev.h"
#include "sound.h"
#include "pci.h"
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "module.h"
#include "vfs.h"

/* controller registers */
#define GCAP      0x00
#define GCTL      0x08
#define STATESTS  0x0E
#define INTCTL    0x20
#define CORBLBASE 0x40
#define CORBUBASE 0x44
#define CORBWP    0x48
#define CORBRP    0x4A
#define CORBCTL   0x4C
#define CORBSIZE  0x4E
#define RIRBLBASE 0x50
#define RIRBUBASE 0x54
#define RIRBWP    0x58
#define RINTCNT   0x5A
#define RIRBCTL   0x5C
#define RIRBSTS   0x5D
#define RIRBSIZE  0x5E
#define ICOI      0x60
#define ICII      0x64
#define ICIS      0x68
#define DPLBASE   0x70
#define DPUBASE   0x74
/* stream descriptor registers */
#define SD_CTL    0x00
#define SD_STS    0x03
#define SD_LPIB   0x04
#define SD_CBL    0x08
#define SD_LVI    0x0C
#define SD_FIFOS  0x10
#define SD_FMT    0x12
#define SD_BDPL   0x18
#define SD_BDPU   0x1C

#define STREAM_TAG 1
#define FMT_48K_16_2 0x0011

/* codec verbs (12-bit verbs >= 0x700; 4-bit verbs 0x2..0xD) */
#define V_SET_FMT    0x2
#define V_SET_AMP    0x3
#define V_SET_COEF   0x4
#define V_COEF_IDX   0x5
#define V_GET_COEF   0xC
#define V_SEL        0x701
#define V_POWER      0x705
#define V_STREAM     0x706
#define V_PINCTL     0x707
#define V_EAPD       0x70C
#define V_PARAM      0xF00
#define V_CONN       0xF02
#define V_GET_POWER  0xF05
#define V_SENSE      0xF09
#define V_CONFIG     0xF1C
#define V_SUBSYS     0xF20
/* GET_PARAM ids */
#define P_VENDOR     0x00
#define P_NODES      0x04
#define P_FGTYPE     0x05
#define P_WCAPS      0x09
#define P_PINCAPS    0x0C
#define P_INAMP      0x0D
#define P_CONNLEN    0x0E
#define P_OUTAMP     0x12
/* widget types */
#define WT_OUT 0
#define WT_MIX 2
#define WT_SEL 3
#define WT_PIN 4

static int16_t *ring;           /* the output ring: HDA_RING_FRAMES stereo frames (DMA) */
static uint8_t *dmapage;        /* CORB, RIRB, BDL and the position buffer (one DMA page) */
static struct module *self_m;
static int attached;            /* the stream is attached to the mixer */

static volatile uint8_t *mmio;
static const struct pci_dev *pdev;
static uint32_t *corb, *rirb, *bdl;
static volatile uint32_t *posbuf;
static uint16_t corb_n, rirb_n, corb_wp, rirb_rp, gcap;
static int imm;                 /* 1: immediate command interface */
static int sd;                  /* our stream descriptor's register offset */
static int sd_index;            /* its index (DMA position buffer slot) */
static int use_posbuf;
static int cad;                 /* the codec in use */
static uint32_t codec_id;

static inline uint8_t  r8(int o)  { return *(volatile uint8_t *)(mmio + o); }
static inline uint16_t r16(int o) { return *(volatile uint16_t *)(mmio + o); }
static inline uint32_t r32(int o) { return *(volatile uint32_t *)(mmio + o); }
static inline void w8(int o, uint8_t v)   { *(volatile uint8_t *)(mmio + o) = v; }
static inline void w16(int o, uint16_t v) { *(volatile uint16_t *)(mmio + o) = v; }
static inline void w32(int o, uint32_t v) { *(volatile uint32_t *)(mmio + o) = v; }

/* wait until (reg & mask) == val; w = register width in bytes */
static int waitreg(int off, int w, uint32_t mask, uint32_t val, uint32_t us)
{
    uint64_t end = clock_us() + us;
    for (;;) {
        uint32_t v = w == 1 ? r8(off) : w == 2 ? r16(off) : r32(off);
        if ((v & mask) == val)
            return 0;
        if (clock_us() > end)
            return -ETIMEDOUT;
        __asm__ volatile ("pause");
    }
}

/* ------------------------------------------------------------ commands */
static int corb_send(uint32_t verb, uint32_t *res)
{
    corb_wp = (uint16_t)((corb_wp + 1) % corb_n);
    corb[corb_wp] = verb;
    sound_flush(&corb[corb_wp], 4);
    w8(RIRBSTS, 5);
    w16(CORBWP, corb_wp);
    uint64_t end = clock_us() + 10000;
    for (;;) {
        uint16_t wp = (uint16_t)(r16(RIRBWP) % rirb_n);
        while (rirb_rp != wp) {
            rirb_rp = (uint16_t)((rirb_rp + 1) % rirb_n);
            sound_flush(&rirb[rirb_rp * 2], 8);
            uint32_t r = rirb[rirb_rp * 2], ex = rirb[rirb_rp * 2 + 1];
            if (ex & 0x10)
                continue;               /* unsolicited */
            w8(RIRBSTS, 5);
            *res = r;
            return 0;
        }
        if (clock_us() > end)
            return -ETIMEDOUT;
        __asm__ volatile ("pause");
    }
}

static int imm_send(uint32_t verb, uint32_t *res)
{
    if (waitreg(ICIS, 2, 1, 0, 2000))
        return -ETIMEDOUT;
    w16(ICIS, 2);                       /* clear IRV */
    w32(ICOI, verb);
    w16(ICIS, 1);                       /* ICB: send */
    if (waitreg(ICIS, 2, 3, 2, 10000))
        return -ETIMEDOUT;
    *res = r32(ICII);
    return 0;
}

static int cmd_fails;

/* send one verb to node nid of the current codec; ~0u when it fails */
static uint32_t cmd(int nid, uint32_t verb, uint32_t payload)
{
    uint32_t v = (uint32_t)cad << 28 | (uint32_t)nid << 20 |
                 (verb < 0x10 ? verb << 16 | (payload & 0xFFFF) : verb << 8 | (payload & 0xFF));
    uint32_t r;
    for (int tries = 0; tries < 2; tries++) {
        if ((imm ? imm_send(v, &r) : corb_send(v, &r)) == 0)
            return r;
        cmd_fails++;
    }
    return ~0u;
}

static uint32_t param(int nid, int p) { return cmd(nid, V_PARAM, (uint32_t)p); }

/* ---------------------------------------------------------- controller */
static int ctl_reset(void)
{
    w8(CORBCTL, 0);
    w8(RIRBCTL, 0);
    for (int i = 0; i < 30; i++) {      /* stop every stream the firmware left running */
        int o = 0x80 + i * 0x20;
        if (i >= ((gcap >> 8) & 15) + ((gcap >> 12) & 15) + ((gcap >> 3) & 31))
            break;
        w32(o + SD_CTL, r32(o + SD_CTL) & 0x00FFFFE1u);
    }
    w32(DPLBASE, 0);
    w32(DPUBASE, 0);
    w32(INTCTL, 0);
    waitreg(CORBCTL, 1, 2, 0, 2000);
    waitreg(RIRBCTL, 1, 2, 0, 2000);
    w16(STATESTS, 0x7FFF);
    w32(GCTL, r32(GCTL) & ~1u);
    if (waitreg(GCTL, 4, 1, 0, 100000))
        return -EIO;
    delay_us(200);                      /* >= 100 us in reset */
    w32(GCTL, r32(GCTL) | 1u);
    if (waitreg(GCTL, 4, 1, 1, 100000))
        return -EIO;
    /* codecs announce themselves >= 521 us after the reset ends */
    uint64_t end = clock_us() + 25000;
    while (!(r16(STATESTS) & 0x7FFF) && clock_us() < end)
        __asm__ volatile ("pause");
    delay_us(1000);
    return 0;
}

static uint16_t ring_size(int reg, uint16_t *n)
{
    uint8_t c = r8(reg);
    uint8_t sel = (c & 0x40) ? 2 : (c & 0x20) ? 1 : 0;
    *n = sel == 2 ? 256 : sel == 1 ? 16 : 2;
    w8(reg, (uint8_t)((c & ~3) | sel));
    return *n;
}

static void cmd_setup(void)
{
    uint64_t a = (uintptr_t)corb, b = (uintptr_t)rirb;
    w8(CORBCTL, 0);
    waitreg(CORBCTL, 1, 2, 0, 2000);
    w32(CORBLBASE, (uint32_t)a);
    w32(CORBUBASE, (uint32_t)(a >> 32));
    ring_size(CORBSIZE, &corb_n);
    w16(CORBWP, 0);
    w16(CORBRP, 0x8000);                /* reset the read pointer (some controllers self-clear) */
    waitreg(CORBRP, 2, 0x8000, 0x8000, 1000);
    w16(CORBRP, 0);
    waitreg(CORBRP, 2, 0x8000, 0, 1000);
    corb_wp = 0;
    w8(CORBCTL, 2);
    w8(RIRBCTL, 0);
    waitreg(RIRBCTL, 1, 2, 0, 2000);
    w32(RIRBLBASE, (uint32_t)b);
    w32(RIRBUBASE, (uint32_t)(b >> 32));
    ring_size(RIRBSIZE, &rirb_n);
    w16(RIRBWP, 0x8000);
    w16(RINTCNT, 1);
    rirb_rp = 0;
    w8(RIRBSTS, 5);
    w8(RIRBCTL, 3);                     /* DMA on; RINTFL status (INTCTL stays 0: no interrupt) */
    waitreg(CORBCTL, 1, 2, 2, 2000);
}

/* ---------------------------------------------------------------- codec */
#define MAXW   64
#define MAXC   12
struct widget {
    uint8_t  nid, type, nconn;
    uint8_t  conn[MAXC];
    uint32_t caps, pincaps, config;
};
static struct widget wid[MAXW];
static int nwid, afg;
static uint32_t afg_inamp, afg_outamp;

struct path {
    uint8_t n;                          /* nodes, pin first, DAC last */
    uint8_t w[6];                       /* widget indexes */
    uint8_t sel[6];                     /* connection index taken at each node */
};
static struct path pspk, php, pline;
static int out_now = SOUND_OUT_NONE;
static int hp_sense;                    /* 1: the headphone pin can tell presence */
static int hp_in;

static int widx(int nid)
{
    for (int i = 0; i < nwid; i++)
        if (wid[i].nid == nid)
            return i;
    return -1;
}

static void read_conns(struct widget *x)
{
    uint32_t len = param(x->nid, P_CONNLEN);
    int lng = (len >> 7) & 1, n = (int)(len & 0x7F), per = lng ? 2 : 4, k = 0, prev = 0;
    if (!(x->caps & (1u << 8)) || len == ~0u)
        return;
    for (int i = 0; i < n && k < MAXC; i += per) {
        uint32_t r = cmd(x->nid, V_CONN, (uint32_t)i);
        for (int j = 0; j < per && i + j < n && k < MAXC; j++) {
            uint32_t e = lng ? (r >> (16 * j)) & 0xFFFF : (r >> (8 * j)) & 0xFF;
            uint32_t range = lng ? e & 0x8000 : e & 0x80, id = lng ? e & 0x7FFF : e & 0x7F;
            if (range && prev) {        /* a range prev+1..id */
                for (int v = prev + 1; v <= (int)id && k < MAXC; v++)
                    x->conn[k++] = (uint8_t)v;
            } else {
                x->conn[k++] = (uint8_t)id;
            }
            prev = (int)id;
        }
    }
    x->nconn = (uint8_t)k;
}

static int find_path(struct path *p, int w, int depth)
{
    struct widget *x = &wid[w];
    p->w[depth] = (uint8_t)w;
    if (x->type == WT_OUT && depth > 0) {
        p->n = (uint8_t)(depth + 1);
        return 1;
    }
    if (depth >= 5 || (depth > 0 && x->type != WT_MIX && x->type != WT_SEL))
        return 0;
    for (int i = 0; i < x->nconn; i++) {
        int c = widx(x->conn[i]), seen = 0;
        if (c < 0)
            continue;
        for (int d = 0; d <= depth; d++)
            seen |= p->w[d] == c;
        if (seen)
            continue;
        p->sel[depth] = (uint8_t)i;
        if (find_path(p, c, depth + 1))
            return 1;
    }
    return 0;
}

static uint32_t ampcaps(struct widget *x, int out)
{
    if (x->caps & (1u << 3))
        return param(x->nid, out ? P_OUTAMP : P_INAMP);
    return out ? afg_outamp : afg_inamp;
}

/* set an amp: out (1) or in (0), index idx, muted or at the 0 dB step */
static void amp(struct widget *x, int out, int idx, int mute)
{
    uint32_t g = ampcaps(x, out) & 0x7F;
    cmd(x->nid, V_SET_AMP, (out ? 0x8000u : 0x4000u) | 0x3000u | (uint32_t)idx << 8 |
                           (mute ? 0x80u : g));
}

static void pin_out(struct widget *x, int on)
{
    uint32_t ctl = 0;
    if (on)
        ctl = 0x40 | (((x->pincaps >> 3) & 1) && ((x->config >> 20) & 15) == 2 ? 0x80 : 0);
    cmd(x->nid, V_PINCTL, ctl);
}

static void path_setup(struct path *p)
{
    for (int i = 0; i < p->n; i++) {
        struct widget *x = &wid[p->w[i]];
        if (x->caps & (1u << 10))
            cmd(x->nid, V_POWER, 0);
        if (x->caps & (1u << 2))
            amp(x, 1, 0, 0);
        if (i == p->n - 1)
            break;                      /* the DAC: format and stream later */
        if (x->type == WT_MIX) {
            if (x->caps & (1u << 1))
                for (int c = 0; c < x->nconn; c++)
                    amp(x, 0, c, c != p->sel[i]);
        } else if (x->nconn > 1) {
            cmd(x->nid, V_SEL, p->sel[i]);
            if (x->type == WT_SEL && (x->caps & (1u << 1)))
                amp(x, 0, p->sel[i], 0);
        }
        if (x->type == WT_PIN) {
            pin_out(x, 1);
            if (x->pincaps & (1u << 16))
                cmd(x->nid, V_EAPD, 2);
        }
    }
}

static void path_stream(struct path *p)
{
    if (!p->n)
        return;
    struct widget *d = &wid[p->w[p->n - 1]];
    cmd(d->nid, V_SET_FMT, FMT_48K_16_2);
    cmd(d->nid, V_STREAM, STREAM_TAG << 4);
}

static void coef_update(int idx, uint32_t mask, uint32_t bits)
{
    cmd(0x20, V_COEF_IDX, (uint32_t)idx);
    uint32_t v = cmd(0x20, V_GET_COEF, 0);
    cmd(0x20, V_COEF_IDX, (uint32_t)idx);
    cmd(0x20, V_SET_COEF, (v & ~mask) | bits);
}

/* The Realtek ALC255/256/236 family (Dell calls them ALC3234/ALC3246/
 * ALC3204).  Linux's patch_realtek.c does these at every init:
 *  - alc_fill_eapd_coef: coefficient 0x10 bit 9 cleared, so the EAPD verb
 *    (which powers the speaker's class-D amp) is obeyed;
 *  - alc256_init (0256, 0236): coefficient 0x46 bits 13:12 cleared (the
 *    headset jack's 3k pull-down, which shutdown sets), and 0x36 = 0x5757
 *    (PC beep moved off the outputs: no beep loopback into the speaker). */
static void realtek_init(void)
{
    uint32_t d = codec_id & 0xFFFF;
    if (d != 0x0255 && d != 0x0256 && d != 0x0236 && d != 0x0230 && d != 0x0233 &&
        d != 0x0235 && d != 0x0257)
        return;
    coef_update(0x10, 1u << 9, 0);
    if (d == 0x0256 || d == 0x0236) {
        coef_update(0x46, 3u << 12, 0);
        coef_update(0x36, 0xFFFF, 0x5757);
    }
    klog(KLOG_INFO, "hda: realtek ALC%x: coef 0x10 bit 9 cleared%s", (unsigned)d,
         d == 0x0256 || d == 0x0236 ? ", 0x46 pull-down off, 0x36=0x5757" : "");
}

static const char *devname(uint32_t cfg)
{
    switch ((cfg >> 20) & 15) {
    case 0: return "line";
    case 1: return "speaker";
    default: return "headphone";
    }
}

/* Read codec c's audio function group; 1 when it has an output path */
static int codec_probe(int c)
{
    cad = c;
    codec_id = param(0, P_VENDOR);
    if (codec_id == ~0u || codec_id == 0)
        return 0;
    uint32_t nodes = param(0, P_NODES);
    afg = 0;
    for (int n = (nodes >> 16) & 0xFF, e = n + (int)(nodes & 0xFF); n < e; n++)
        if ((param(n, P_FGTYPE) & 0xFF) == 1) {
            afg = n;
            break;
        }
    const char *nm = (codec_id >> 16) == 0x10EC ? "Realtek ALC" : (codec_id >> 16) == 0x1AF4 ? "QEMU" : "";
    if (*nm == 'R')
        klog(KLOG_INFO, "hda: codec %d %04x:%04x %s%x, subsystem %08x", c, (unsigned)(codec_id >> 16),
             (unsigned)(codec_id & 0xFFFF), nm, (unsigned)(codec_id & 0xFFFF),
             (unsigned)cmd(afg ? afg : 1, V_SUBSYS, 0));
    else
        klog(KLOG_INFO, "hda: codec %d %04x:%04x %s", c, (unsigned)(codec_id >> 16),
             (unsigned)(codec_id & 0xFFFF), *nm ? nm : (afg ? "audio" : "no audio function"));
    if (!afg)
        return 0;
    cmd(afg, V_POWER, 0);
    uint64_t end = clock_us() + 50000;
    while (((cmd(afg, V_GET_POWER, 0) >> 4) & 15) != 0 && clock_us() < end)
        delay_us(500);
    afg_inamp = param(afg, P_INAMP);
    afg_outamp = param(afg, P_OUTAMP);
    nodes = param(afg, P_NODES);
    nwid = 0;
    for (int n = (nodes >> 16) & 0xFF, e = n + (int)(nodes & 0xFF); n < e && nwid < MAXW; n++) {
        struct widget *x = &wid[nwid++];
        memset(x, 0, sizeof *x);
        x->nid = (uint8_t)n;
        x->caps = param(n, P_WCAPS);
        x->type = (uint8_t)((x->caps >> 20) & 15);
        if (x->type == WT_PIN) {
            x->pincaps = param(n, P_PINCAPS);
            x->config = cmd(n, V_CONFIG, 0);
        }
        read_conns(x);
    }
    memset(&pspk, 0, sizeof pspk);
    memset(&php, 0, sizeof php);
    memset(&pline, 0, sizeof pline);
    for (int i = 0; i < nwid; i++) {
        struct widget *x = &wid[i];
        uint32_t dev = (x->config >> 20) & 15;
        struct path *p = dev == 0 ? &pline : dev == 1 ? &pspk : dev == 2 ? &php : 0;
        if (x->type != WT_PIN || !(x->pincaps & (1u << 4)) || (x->config >> 30) == 1 || !p || p->n)
            continue;
        struct path t;
        memset(&t, 0, sizeof t);
        if (!find_path(&t, i, 0))
            continue;
        *p = t;
        char via[40];
        int o = 0;
        for (int k = 1; k < t.n; k++)
            o += ksnprintf(via + o, sizeof via - (size_t)o, " <- 0x%02x", wid[t.w[k]].nid);
        klog(KLOG_INFO, "hda: output 0x%02x (%s)%s%s, config %08x", x->nid, devname(x->config), via,
             x->pincaps & (1u << 16) ? ", EAPD" : "", (unsigned)x->config);
    }
    return pspk.n || php.n || pline.n;
}

static void codec_setup(void)
{
    if ((codec_id >> 16) == 0x10EC)
        realtek_init();
    path_setup(&pline);
    path_setup(&php);
    path_setup(&pspk);
    if (php.n) {
        struct widget *h = &wid[php.w[0]];
        hp_sense = (h->pincaps & (1u << 2)) && !(h->config & (1u << 8));
    }
    out_now = pspk.n ? SOUND_OUT_SPEAKER : php.n ? SOUND_OUT_HEADPHONE : SOUND_OUT_LINE;
}

/* ---- speaker or headphones by hand.  /dev/snd/dvout: reading gives "now N want N have M sense S
 * plugged P" (N: SOUND_OUT_*, want 0: the jack decides; M: bit N set for each output there is), writing a
 * number sets want.  A change at the jack makes it 0 again.  dv-sound is the user (docs/sound-control.md). */
#define SNDOUT_DEV "/dev/snd/dvout"
static int out_want;                    /* SOUND_OUT_NONE: by itself */
static int hp_off = -1;                 /* the headphone pin is off because the speaker was chosen; -1: not known (a reload) */

/* the output for what is wanted, what is in the jack and what there is */
static int out_pick(int want, int plugged, int has_spk, int has_hp)
{
    if (!has_hp || !has_spk)
        return has_spk ? SOUND_OUT_SPEAKER : has_hp ? SOUND_OUT_HEADPHONE : SOUND_OUT_LINE;
    if (want == SOUND_OUT_SPEAKER || want == SOUND_OUT_HEADPHONE)
        return want;
    return plugged ? SOUND_OUT_HEADPHONE : SOUND_OUT_SPEAKER;
}

static void out_apply(void)
{
    out_now = out_pick(out_want, hp_in, pspk.n != 0, php.n != 0);
    if (!php.n || !pspk.n)
        return;
    int off = out_want == SOUND_OUT_SPEAKER;
    pin_out(&wid[pspk.w[0]], out_now == SOUND_OUT_SPEAKER);
    if (off != hp_off)
        pin_out(&wid[php.w[0]], !off);
    hp_off = off;
}

static ssize_t out_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)ctx; (void)flags;
    char b[80];
    int have = (pspk.n ? 1 << SOUND_OUT_SPEAKER : 0) | (php.n ? 1 << SOUND_OUT_HEADPHONE : 0);
    if (!have)
        have = 1 << SOUND_OUT_LINE;
    size_t len = mmio ? (size_t)ksnprintf(b, sizeof b, "now %d want %d have %d sense %d plugged %d\n", out_now, out_want,
                                          have, hp_sense != 0, hp_in) : 0;
    if (off >= len)
        return 0;
    if (n > len - off)
        n = len - off;
    memcpy(buf, b + off, n);
    return (ssize_t)n;
}

static ssize_t out_write(void *ctx, const void *buf, size_t n, uint64_t off, int flags)
{
    (void)ctx; (void)off; (void)flags;
    int w = n ? *(const char *)buf - '0' : -1;
    if (!mmio || w < SOUND_OUT_NONE || w > SOUND_OUT_HEADPHONE || (w == SOUND_OUT_SPEAKER && !pspk.n) ||
        (w == SOUND_OUT_HEADPHONE && !php.n))
        return -EINVAL;
    out_want = w;
    out_apply();
    klog(KLOG_INFO, "hda: output %s -> %s", w ? "chosen" : "by the jack", out_now == SOUND_OUT_HEADPHONE ? "headphone" :
         out_now == SOUND_OUT_SPEAKER ? "speaker" : "line");
    return (ssize_t)n;
}

static const struct vfs_node_ops out_ops = { .read = out_read, .write = out_write };

static int hda_jack_poll(void)
{
    if (!hp_sense)
        return out_now;
    struct widget *h = &wid[php.w[0]];
    if ((h->pincaps >> 1) & 1)          /* trigger required */
        cmd(h->nid, 0x709, 0);
    uint32_t s = cmd(h->nid, V_SENSE, 0);
    if (s == ~0u)
        return out_now;
    int in = (int)(s >> 31);
    int was = hp_in;
    if (in != hp_in)
        out_want = SOUND_OUT_NONE;      /* something was plugged or unplugged: by itself again */
    hp_in = in;
    out_apply();
    if (in != was)
        klog(KLOG_INFO, "hda: jack headphone %s -> %s", in ? "plugged" : "unplugged",
             out_now == SOUND_OUT_HEADPHONE ? "headphone" : "speaker");
    return out_now;
}

static int hda_output(void) { return out_now; }

/* --------------------------------------------------------------- stream */
static uint32_t hda_pos(void)
{
    if (!mmio)
        return 0;
    uint32_t b = use_posbuf ? posbuf[sd_index * 2] : r32(sd + SD_LPIB);
    if (b >= HDA_RING_BYTES)
        b = 0;
    return b / 4;
}

/* stop and reset the stream at o, then point it at a ring of n entries of
 * bytes each (48 kHz, 16-bit, stereo); the caller sets RUN */
static int sd_prepare(int o, uint32_t *list, int n, int16_t *mem, uint32_t bytes, uint32_t tag)
{
    w32(o + SD_CTL, r32(o + SD_CTL) & 0x00FFFFE1u);   /* stop */
    waitreg(o + SD_CTL, 4, 2, 0, 2000);
    w32(o + SD_CTL, (r32(o + SD_CTL) & 0x00FFFFFFu) | 1);
    if (waitreg(o + SD_CTL, 4, 1, 1, 10000))
        return -EIO;
    delay_us(10);
    w32(o + SD_CTL, r32(o + SD_CTL) & 0x00FFFFFEu);
    if (waitreg(o + SD_CTL, 4, 1, 0, 10000))
        return -EIO;
    w8(o + SD_STS, 0x1C);
    for (int i = 0; i < n; i++) {
        uint64_t a = (uintptr_t)mem + (uint64_t)i * bytes;
        list[i * 4] = (uint32_t)a;
        list[i * 4 + 1] = (uint32_t)(a >> 32);
        list[i * 4 + 2] = bytes;
        list[i * 4 + 3] = 0;            /* no interrupt on completion */
    }
    sound_flush(list, (size_t)n * 16);
    sound_flush(mem, (size_t)n * bytes);
    w32(o + SD_CBL, (uint32_t)n * bytes);
    w16(o + SD_LVI, (uint16_t)(n - 1));
    w16(o + SD_FMT, FMT_48K_16_2);
    w32(o + SD_BDPL, (uint32_t)(uintptr_t)list);
    w32(o + SD_BDPU, (uint32_t)((uint64_t)(uintptr_t)list >> 32));
    w32(o + SD_CTL, (r32(o + SD_CTL) & 0x000FFFFFu) | tag << 20);
    return 0;
}

static int stream_start(void)
{
    int iss = (gcap >> 8) & 15;
    if (!((gcap >> 12) & 15))
        return -ENODEV;
    sd_index = iss;
    sd = 0x80 + iss * 0x20;
    int rc = sd_prepare(sd, bdl, HDA_BDL_ENTRIES, ring, HDA_ENTRY_FRAMES * 4, STREAM_TAG);
    if (rc)
        return rc;
    w32(DPUBASE, (uint32_t)((uint64_t)(uintptr_t)posbuf >> 32));
    w32(DPLBASE, (uint32_t)(uintptr_t)posbuf | 1);
    path_stream(&pline);
    path_stream(&php);
    path_stream(&pspk);
    w32(sd + SD_CTL, (r32(sd + SD_CTL) & 0x00FFFFFFu) | 2);   /* RUN */
    /* the position must move: LPIB, else the DMA position buffer */
    uint32_t l0 = r32(sd + SD_LPIB), p0 = posbuf[sd_index * 2], s[3];
    uint64_t end = clock_us() + 60000;
    int k = 0;
    while (clock_us() < end && k < 3) {
        delay_us(4000);
        s[k++] = r32(sd + SD_LPIB);
    }
    if (s[2] == l0 && posbuf[sd_index * 2] != p0)
        use_posbuf = 1;
    klog(KLOG_INFO, "hda: lpib %u %u %u %u, posbuf %u (%s)", (unsigned)l0, (unsigned)s[0],
         (unsigned)s[1], (unsigned)s[2], (unsigned)posbuf[sd_index * 2],
         s[2] != l0 ? "lpib advancing" : use_posbuf ? "using the position buffer" : "NOT MOVING");
    return s[2] != l0 || use_posbuf ? 0 : -EIO;
}

/* ------------------------------------------------------------- recording */
#include "hda_cap.c"

/* the core's poller, twice a second */
static int hda_poll(void)
{
    cap_tick();
    return hda_jack_poll();
}

/* ----------------------------------------------------------------- init */
static int try_controller(const struct pci_dev *d)
{
    volatile void *base = pci_map_bar(d, 0);
    klog(KLOG_INFO, "hda: controller %04x:%04x at %02x:%02x.%x", d->vendor, d->device,
         d->bus, d->dev, d->fn);
    if (!base)
        return -ENODEV;
    int pm = pci_find_cap(d, PCI_CAP_PM);
    if (pm && (pci_read16(d, (uint16_t)(pm + 4)) & 3)) {     /* power state D3..D1 -> D0 */
        pci_write16(d, (uint16_t)(pm + 4), (uint16_t)(pci_read16(d, (uint16_t)(pm + 4)) & ~3));
        delay_us(10000);
    }
    pci_enable(d, PCI_EN_MEM | PCI_EN_MASTER);
    if (d->vendor == 0x1022 || d->vendor == 0x1002)    /* ATI/AMD: turn DMA snooping on */
        pci_write8(d, 0x42, (uint8_t)((pci_read8(d, 0x42) & ~7) | 2));
    mmio = base;
    pdev = d;
    gcap = r16(GCAP);
    if (gcap == 0xFFFF || ctl_reset())
        return -EIO;
    uint16_t codecs = r16(STATESTS) & 0x7FFF;
    gcap = r16(GCAP);
    klog(KLOG_INFO, "hda: GCAP %04x (%d out, %d in streams, %s), codecs %04x", gcap,
         (gcap >> 12) & 15, (gcap >> 8) & 15, gcap & 1 ? "64-bit" : "32-bit", codecs);
    if (!codecs || (!(gcap & 1) && ((uint64_t)(uintptr_t)ring >> 32 || (uint64_t)(uintptr_t)corb >> 32)))
        return -ENODEV;
    imm = 0;
    cmd_setup();
    for (int c = 0; c < 15; c++) {
        if (!(codecs & (1u << c)))
            continue;
        cad = c;
        if (!imm && param(0, P_VENDOR) == ~0u) {
            klog(KLOG_WARN, "hda: CORB/RIRB silent, using immediate commands");
            imm = 1;
        }
        if (codec_probe(c))
            return 0;
    }
    w8(CORBCTL, 0);                     /* no use: stop its command DMA */
    w8(RIRBCTL, 0);
    return -ENODEV;
}

static int hda_describe(char *buf, int cap)
{
    if (!mmio)
        return ksnprintf(buf, (size_t)cap, "no sound hardware");
    return ksnprintf(buf, (size_t)cap, "HDA %04x:%04x codec %04x:%04x", pdev->vendor, pdev->device,
                     (unsigned)(codec_id >> 16), (unsigned)(codec_id & 0xFFFF));
}

static const struct sound_drv drv = {
    "snd-hda", 0, hda_pos, hda_poll, hda_output, hda_describe
};
static struct sound_drv drv_now;        /* drv with the ring filled in */

/* the DMA memory: CORB 1 KiB, RIRB 2 KiB, BDL, the position buffer; the ring */
static int dma_get(void)
{
    if (!dmapage && !(dmapage = mod_dma_alloc(self_m, 4096, 4096)))
        return -ENOMEM;
    if (!ring && !(ring = sound_dma_ring()))   /* the core's: mapped into dv-sound, it outlives us */
        return -ENOMEM;
    corb = (uint32_t *)dmapage;
    rirb = (uint32_t *)(dmapage + 1024);
    bdl = (uint32_t *)(dmapage + 3072);
    posbuf = (volatile uint32_t *)(dmapage + 3584);
    return 0;
}

/* usbfix: sound.ko plays another device (a USB headset): stop the stream where it is (0), or run it again (1).  The
 * position stands still while it is stopped; sound.ko starts over from it (snddev.h). */
static int hda_active(int on)
{
    if (!mmio)
        return -ENODEV;
    uint32_t c = r32(sd + SD_CTL);
    if (on && !(c & 2))
        w32(sd + SD_CTL, (c & 0x00FFFFFFu) | 2);
    else if (!on && (c & 2)) {
        w32(sd + SD_CTL, c & 0x00FFFFFDu);
        waitreg(sd + SD_CTL, 4, 2, 0, 2000);
    }
    klog(KLOG_INFO, "hda: stream %s", on ? "runs (it plays again)" : "stopped (another device plays)");
    return 0;
}
static const struct sound_drv_ext hda_ext = { sizeof(struct sound_drv_ext), SND_PRIO_CARD, hda_active, 0 };
/* usbaudio2: sound.ko asks for the extras of a driver attached the old way (an update reloaded us before sound.ko, so
 * the older sound.ko had no sound_attach_ex yet): SND_EXT_PREFIX + the module's name (snddev.h) */
const struct sound_drv_ext *snd_ext_snd_hda(const struct sound_drv *d);
const struct sound_drv_ext *snd_ext_snd_hda(const struct sound_drv *d) { return d == &drv_now ? &hda_ext : 0; }
#ifdef MODULE
MOD_EXPORT(snd_ext_snd_hda);
#endif

static int attach(int resumed)
{
    drv_now = drv;
    drv_now.ring = ring;
    sound_attach_ex_fn ax = (sound_attach_ex_fn)(uintptr_t)mod_symbol(SOUND_ATTACH_EX);   /* an older sound.ko has none */
    int rc = ax ? ax(&drv_now, self_m, resumed, &hda_ext) : sound_attach(&drv_now, self_m, resumed);
    attached = rc == 0;
    return rc;
}

/* usbaudio3: a controller we do not use after all (no codec with an output, a failed start): everything it could still
 * do stopped and waited for -- every stream, the command DMA, the position buffer, interrupts --, into reset, and bus
 * mastering off, so it reads and writes no memory any more (its CORB/RIRB pointed at the same DMA page the next
 * controller then uses). */
static void ctl_abandon(const struct pci_dev *d)
{
    if (!mmio)
        return;
    int ns = ((gcap >> 8) & 15) + ((gcap >> 12) & 15) + ((gcap >> 3) & 31);
    for (int i = 0; i < ns && i < 30; i++) {
        int o = 0x80 + i * 0x20;
        if (r32(o + SD_CTL) & 2) {
            w32(o + SD_CTL, r32(o + SD_CTL) & 0x00FFFFE1u);
            waitreg(o + SD_CTL, 4, 2, 0, 2000);
        }
    }
    w8(CORBCTL, 0);
    w8(RIRBCTL, 0);
    waitreg(CORBCTL, 1, 2, 0, 2000);
    waitreg(RIRBCTL, 1, 2, 0, 2000);
    w32(DPLBASE, 0);
    w32(DPUBASE, 0);
    w32(INTCTL, 0);
    w32(GCTL, r32(GCTL) & ~1u);
    waitreg(GCTL, 4, 1, 0, 100000);
    pci_write16(d, 4, (uint16_t)(pci_read16(d, 4) & ~PCI_EN_MASTER));
}

/* a cold start on controller d */
static int start_cold(const struct pci_dev *d)
{
    int rc = dma_get();
    if (rc)
        return rc;
    memset(dmapage, 0, 4096);
    memset(ring, 0, HDA_RING_BYTES);
    sound_flush(dmapage, 4096);
    cmd_fails = 0;
    use_posbuf = 0;
    rc = try_controller(d);
    if (rc == 0) {
        codec_setup();
        rc = stream_start();
    }
    if (rc) {
        ctl_abandon(d);                 /* usbaudio3: stopped, in reset, no bus mastering */
        mmio = 0;
        pdev = 0;
        return rc;
    }
    if (php.n) {
        hda_jack_poll();
        klog(KLOG_INFO, "hda: jack headphone %s%s", hp_in ? "plugged" : "unplugged",
             hp_sense ? "" : " (no presence detect)");
    }
    if (cmd_fails)
        klog(KLOG_WARN, "hda: %d codec commands timed out", cmd_fails);
    return 0;
}

/* ------------------------------------------------- the module: state */
#define HDA_STATE_VERSION 2             /* 2: struct hda_state2; 1 (up to Build 250) is taken too */
#define HDA_STATE_MAGIC   0x53414448u   /* "HDAS" */
struct hda_state {
    uint32_t magic, size;
    uint8_t  bus, dev, fn, pad;
    uint16_t vendor, device;
    uint64_t dmapage, ring;
    uint16_t corb_n, rirb_n, corb_wp, rirb_rp, gcap, pad2;
    int32_t  imm, sd, sd_index, use_posbuf, cad;
    uint32_t codec_id;
    struct widget wid[MAXW];
    int32_t  nwid, afg;
    uint32_t afg_inamp, afg_outamp;
    struct path pspk, php, pline;
    int32_t  out_now, hp_sense, hp_in, cmd_fails;
};
struct hda_state2 { struct hda_state a; struct cap_state c; };
static struct hda_state *adopt;         /* load_state's, until probe takes it */
static struct cap_state cap_adopt;      /* with it: recording's settings */
static int cap_adopted;
static struct hda_state adopt_buf;

static long hda_save(struct module *self, void *buf, size_t cap)
{
    (void)self;
    struct hda_state *s = buf;
    struct hda_state2 *s2 = buf;
    if (!mmio || !pdev || cap < sizeof *s2)
        return -1;                      /* nothing running: the next instance starts cold */
    memset(s2, 0, sizeof *s2);
    cap_save(&s2->c);
    s->magic = HDA_STATE_MAGIC;
    s->size = sizeof *s;
    s->bus = pdev->bus; s->dev = pdev->dev; s->fn = pdev->fn;
    s->vendor = pdev->vendor; s->device = pdev->device;
    s->dmapage = (uintptr_t)dmapage; s->ring = (uintptr_t)ring;
    s->corb_n = corb_n; s->rirb_n = rirb_n; s->corb_wp = corb_wp; s->rirb_rp = rirb_rp; s->gcap = gcap;
    s->imm = imm; s->sd = sd; s->sd_index = sd_index; s->use_posbuf = use_posbuf; s->cad = cad;
    s->codec_id = codec_id;
    memcpy(s->wid, wid, sizeof wid);
    s->nwid = nwid; s->afg = afg; s->afg_inamp = afg_inamp; s->afg_outamp = afg_outamp;
    s->pspk = pspk; s->php = php; s->pline = pline;
    s->out_now = out_now; s->hp_sense = hp_sense; s->hp_in = hp_in; s->cmd_fails = cmd_fails;
    return (long)sizeof *s2;
}

static int hda_load(struct module *self, const void *buf, size_t len, uint32_t version)
{
    (void)self;
    const struct hda_state *s = buf;
    if (!(version == 2 && len == sizeof(struct hda_state2)) && !(version == 1 && len == sizeof *s))
        return -EPROTO;
    if (s->magic != HDA_STATE_MAGIC || s->size != sizeof *s)
        return -EPROTO;
    adopt_buf = *s;
    adopt = &adopt_buf;
    cap_adopted = version == 2;
    if (cap_adopted)
        cap_adopt = ((const struct hda_state2 *)buf)->c;
    dmapage = (uint8_t *)(uintptr_t)s->dmapage;
    ring = sound_dma_ring();            /* the core's ring: take_over checks the stream plays it */
    return 0;                           /* its DMA memory is ours now */
}

/* the previous instance's stream on d, still playing: take it over */
static int take_over(const struct pci_dev *d)
{
    const struct hda_state *s = adopt;
    adopt = 0;
    if (s->bus != d->bus || s->dev != d->dev || s->fn != d->fn || s->vendor != d->vendor)
        return -ENODEV;
    if ((int16_t *)(uintptr_t)s->ring != ring)
        return -EIO;                    /* an older instance's own ring (): start cold */
    volatile void *base = pci_map_bar(d, 0);
    if (!base || dma_get())
        return -ENODEV;
    mmio = base;
    pdev = d;
    corb_n = s->corb_n; rirb_n = s->rirb_n; corb_wp = s->corb_wp; rirb_rp = s->rirb_rp; gcap = s->gcap;
    imm = s->imm; sd = s->sd; sd_index = s->sd_index; use_posbuf = s->use_posbuf; cad = s->cad;
    codec_id = s->codec_id;
    memcpy(wid, s->wid, sizeof wid);
    nwid = s->nwid; afg = s->afg; afg_inamp = s->afg_inamp; afg_outamp = s->afg_outamp;
    pspk = s->pspk; php = s->php; pline = s->pline;
    out_now = s->out_now; hp_sense = s->hp_sense; hp_in = s->hp_in; cmd_fails = s->cmd_fails;
    if (!imm) {                         /* the old instance may have sent commands after it saved its state */
        corb_wp = (uint16_t)(r16(CORBWP) % corb_n);
        rirb_rp = (uint16_t)(r16(RIRBWP) % rirb_n);
    }
    /* usbfix: a stream stopped because another device plays (hda_active) is taken over stopped; sound.ko runs it */
    if (r32(sd + SD_BDPL) != (uint32_t)(uintptr_t)bdl) {
        klog(KLOG_WARN, "hda: the stream was not running any more; starting cold");
        mmio = 0;
        pdev = 0;
        return -EIO;
    }
    klog(KLOG_INFO, "hda: took over the running stream on %02x:%02x.%x (position %u)", d->bus, d->dev, d->fn,
         (unsigned)hda_pos());
    return 0;
}

/* --------------------------------------------- the module: entry points */
static int hda_mod_init(struct module *self)
{
    self_m = self;
    vfs_synth_node_mod(SNDOUT_DEV, S_IFCHR | 0666, (116u << 8) | 204, &out_ops, 0, self);
    return 0;
}

static int hda_probe(struct module *self, const struct pci_dev *d)
{
    (void)self;
    /* usbaudio3: an NVIDIA card's HDMI/DisplayPort sound function is left untouched (DeviOS plays nothing through it,
     * and nvidia.ko brings the card up, with this function, right after us;
     * snd-hda.nvidia=1 tries it all the same. */
    if (d->vendor == 0x10de && !kcmdline_int("snd-hda.nvidia", 0)) {
        klog(KLOG_INFO, "hda: %02x:%02x.%x %04x:%04x is the graphics card's HDMI sound: left alone", d->bus, d->dev,
             d->fn, d->vendor, d->device);
        return -ENODEV;
    }
    if (mmio)
        return -EBUSY;                  /* one controller plays; the others stay free */
    if (adopt && take_over(d) == 0) {
        if (attach(1) == 0) {
            cap_up(cap_adopted ? &cap_adopt : 0);
            return 0;
        }
    }
    if (start_cold(d))
        return -ENODEV;
    if (attach(0)) {
        w32(sd + SD_CTL, r32(sd + SD_CTL) & 0x00FFFFFDu);
        w32(GCTL, r32(GCTL) & ~1u);
        mmio = 0;
        pdev = 0;
        return -EBUSY;
    }
    cap_up(cap_adopted ? &cap_adopt : 0);
    return 0;
}

static void hda_remove(struct module *self, const struct pci_dev *d, int handover)
{
    (void)self;
    if (d != pdev)
        return;
    cap_down();                         /* recording ends with this instance */
    if (attached)
        sound_detach(&drv_now);
    attached = 0;
    if (!handover && mmio) {            /* stop the stream and the command DMA; the controller into reset */
        w32(sd + SD_CTL, r32(sd + SD_CTL) & 0x00FFFFFDu);
        waitreg(sd + SD_CTL, 4, 2, 0, 2000);
        w8(CORBCTL, 0);
        w8(RIRBCTL, 0);
        w32(DPLBASE, 0);
        w32(DPUBASE, 0);
        w32(GCTL, r32(GCTL) & ~1u);
    }
    mmio = 0;
    pdev = 0;
}

MOD_INFO_BEGIN("snd-hda", "1.1", "Intel High Definition Audio (playing and recording)")
    .depends = "sound",                 /* the ring and the output device */
    .state_version = HDA_STATE_VERSION,
    .npci = 1,
    .pci = { { MOD_ANY_ID, MOD_ANY_ID, 0x04, 0x03, 0 } },
    .init = hda_mod_init,
    .probe = hda_probe,
    .remove = hda_remove,
    .save_state = hda_save,
    .load_state = hda_load,
MOD_INFO_END
