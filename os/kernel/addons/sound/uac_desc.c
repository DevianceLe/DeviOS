/* uac_desc.c -- usbfix: the USB Audio Class descriptors (UAC 1.0 and 2.0) and the packet pacing of the add-on
 * snd-usb-audio (uac.c).  Plain C on bytes, no hardware.
 *
 * What is read: the Audio Control interface's header (its version, the interfaces it owns), its Input Terminals
 * (which one is "USB streaming", the host's sound going in), Feature Units (to unmute) and, in UAC 2, Clock Sources
 * (where the sample rate is set); then every Audio Streaming interface's alternate settings: the class header
 * (terminal link, PCM), the Type I format (channels, bytes per sample, bits, the rates), the isochronous endpoint
 * (direction, size, interval, synchronisation) and its feedback endpoint.  Names follow the USB Audio 1.0 and 2.0
 * specifications; Linux's sound/usb/ (card.c, stream.c, format.c, endpoint.c) does the same reading. */
#include <stdint.h>
#include <stddef.h>

#define UAC_MAX_ALT   16
#define UAC_MAX_RATES 8
#define UAC_MAX_FU    8

struct uac_alt {
    uint8_t  intf, alt;
    uint8_t  ep, ep_attr;              /* bEndpointAddress, bmAttributes (bits 3:2 sync: 1 async, 2 adaptive, 3 sync) */
    uint16_t wmax;
    uint8_t  interval;                 /* bInterval */
    uint8_t  fb_ep, fb_interval;       /* the explicit feedback endpoint (IN), 0 if none */
    uint16_t fb_wmax;
    uint8_t  ch, subslot, bits;        /* channels, bytes per sample, valid bits */
    uint8_t  terminal;                 /* bTerminalLink */
    uint8_t  istr;                     /* usbaudio2: the interface's iInterface (its name), 0 none */
    uint8_t  freq_ctl;                 /* UAC 1: the endpoint has the sampling frequency control */
    uint8_t  nrates;                   /* 0: continuous from rmin to rmax */
    uint32_t rates[UAC_MAX_RATES], rmin, rmax;
};

struct uac_desc {
    int      uac2;                     /* 0: UAC 1.0, 1: UAC 2.0 */
    uint8_t  ac_intf;
    uint8_t  clock;                    /* UAC 2: the clock source of the playback terminal (else the first one) */
    uint8_t  nfu, fu[UAC_MAX_FU];      /* feature units */
    uint8_t  usb_in_term[4], nusb_in;  /* Input Terminals of type 0x0101 (USB streaming): playback */
    uint8_t  term_clock[4];            /* UAC 2: each one's clock source */
    /* usbaudio2: the USB streaming terminals, both ways (Input Terminals 0x0101: playback, Output Terminals 0x0101:
     * recording): their id, UAC 2 clock source and iTerminal (name) */
    uint8_t  nterm, term_id[8], term_clk[8], term_str[8];
    int      nalt;
    struct uac_alt alts[UAC_MAX_ALT];  /* playback and recording, every alternate setting with an endpoint */
};

static uint16_t ud_le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t ud_le24(const uint8_t *p) { return (uint32_t)(p[0] | p[1] << 8 | p[2] << 16); }
static uint32_t ud_le32(const uint8_t *p) { return (uint32_t)(p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24); }

/* 0, or -1 when the configuration has no Audio Control interface */
static int uac_parse(const uint8_t *cfg, int len, struct uac_desc *u)
{
    const uint8_t *p = cfg, *end = cfg + len;
    int cls = -1, sub = -1, intf = -1, alt = -1, have_ac = 0, istr = 0;
    struct uac_alt *a = 0;
    for (int i = 0; i < (int)sizeof *u; i++) ((uint8_t *)u)[i] = 0;
    for (; p + 2 <= end && p[0] >= 2 && p + p[0] <= end; p += p[0]) {
        int n = p[0], t = p[1];
        if (t == 4 && n >= 9) {                                 /* interface */
            intf = p[2]; alt = p[3]; cls = p[5]; sub = p[6];
            istr = p[8];
            a = 0;
            if (cls == 1 && sub == 1 && !have_ac) {
                have_ac = 1;
                u->ac_intf = (uint8_t)intf;
                u->uac2 = p[7] == 0x20;
            }
            continue;
        }
        if (t == 0x24 && cls == 1 && sub == 1 && n >= 3) {     /* class-specific Audio Control */
            int st = p[2];
            if (st == 1 && n >= 5 && ud_le16(p + 3) >= 0x0200) u->uac2 = 1;
            else if (st == 2 && n >= 6 && ud_le16(p + 4) == 0x0101 && u->nusb_in < 4) {   /* Input Terminal, USB streaming */
                u->usb_in_term[u->nusb_in] = p[3];
                u->term_clock[u->nusb_in] = u->uac2 && n >= 8 ? p[7] : 0;
                u->nusb_in++;
            } else if (st == 6 && n >= 4 && u->nfu < UAC_MAX_FU) u->fu[u->nfu++] = p[3];  /* Feature Unit */
            else if (st == 0x0A && u->uac2 && !u->clock && n >= 4) u->clock = p[3];        /* Clock Source */
            if ((st == 2 || st == 3) && n >= 6 && ud_le16(p + 4) == 0x0101 && u->nterm < 8) {     /* usbaudio2: both ways */
                int si = st == 2 ? (u->uac2 ? 16 : 11) : (u->uac2 ? 11 : 8), ci = st == 2 ? 7 : 8;
                u->term_id[u->nterm] = p[3];
                u->term_clk[u->nterm] = u->uac2 && n > ci ? p[ci] : 0;
                u->term_str[u->nterm] = n > si ? p[si] : 0;
                u->nterm++;
            }
            continue;
        }
        if (cls != 1 || sub != 2 || alt == 0) continue;        /* only an Audio Streaming setting that carries sound */
        if (t == 0x24 && n >= 3) {                              /* class-specific Audio Streaming */
            int st = p[2];
            if (st == 1) {                                      /* AS_GENERAL */
                if (u->nalt >= UAC_MAX_ALT) continue;
                a = &u->alts[u->nalt++];
                a->intf = (uint8_t)intf; a->alt = (uint8_t)alt;
                a->terminal = n >= 4 ? p[3] : 0;
                a->istr = (uint8_t)istr;
                if (u->uac2 && n >= 16) { a->ch = p[10]; }      /* bNrChannels; bmFormats bit 0 PCM */
            } else if (st == 2 && a && n >= 4 && p[3] == 1) {  /* FORMAT_TYPE I */
                if (!u->uac2 && n >= 8) {
                    a->ch = p[4]; a->subslot = p[5]; a->bits = p[6];
                    int nf = p[7];
                    if (nf == 0 && n >= 14) { a->rmin = ud_le24(p + 8); a->rmax = ud_le24(p + 11); }
                    for (int k = 0; k < nf && k < UAC_MAX_RATES && 8 + 3 * k + 3 <= n; k++) a->rates[a->nrates++] = ud_le24(p + 8 + 3 * k);
                } else if (u->uac2 && n >= 6) {
                    a->subslot = p[4]; a->bits = p[5];
                }
            }
            continue;
        }
        if (t == 5 && n >= 7 && a && (p[3] & 3) == 1) {        /* isochronous endpoint */
            int fb = (p[3] >> 4 & 3) == 1;                      /* usage: feedback */
            if (!a->ep && !fb) {
                a->ep = p[2]; a->ep_attr = p[3]; a->wmax = ud_le16(p + 4); a->interval = p[6];
                if (n >= 9 && !u->uac2 && p[8]) a->fb_ep = p[8];          /* UAC 1: bSynchAddress */
            } else if (fb || (a->fb_ep && p[2] == a->fb_ep) || (a->ep && (p[2] & 0x80) && !(a->ep & 0x80))) {
                a->fb_ep = p[2]; a->fb_wmax = ud_le16(p + 4); a->fb_interval = p[6];
            }
            continue;
        }
        if (t == 0x25 && n >= 3 && a && p[2] == 1)              /* class-specific endpoint, EP_GENERAL */
            a->freq_ctl = !u->uac2 && (p[3] & 1);
    }
    /* UAC 2: a terminal's own clock source wins */
    if (u->uac2 && u->nusb_in && u->term_clock[0]) u->clock = u->term_clock[0];
    return have_ac ? 0 : -1;
}

static int uac_has_rate(const struct uac_alt *a, uint32_t r)
{
    if (!a->nrates) return a->rmin ? (r >= a->rmin && r <= a->rmax) : 1;    /* UAC 2: the clock decides */
    for (int i = 0; i < a->nrates; i++) if (a->rates[i] == r) return 1;
    return 0;
}

/* the playback setting to use: an OUT endpoint at 48 kHz; stereo, then 16-bit, then the fewest channels and bytes; -1 none */
static int uac_pick_play(const struct uac_desc *u, uint32_t rate)
{
    int best = -1, bs = -1;
    for (int i = 0; i < u->nalt; i++) {
        const struct uac_alt *a = &u->alts[i];
        if (!a->ep || (a->ep & 0x80) || !a->ch || a->subslot < 2 || a->subslot > 4 || !uac_has_rate(a, rate)) continue;
        int sc = (a->ch == 2 ? 1000 : a->ch == 1 ? 500 : 100) + (a->subslot == 2 ? 100 : 0) - a->ch - a->subslot;
        if (sc > bs) { bs = sc; best = i; }
    }
    return best;
}

/* usbaudio2: the streaming interfaces one way (dir_in 0: playback, 1: recording), in interface order (the order
 * Linux numbers the PCM devices in: hw:N,0 is the N-th of each way).  Up to max interface numbers into out. */
static int uac_intfs(const struct uac_desc *u, int dir_in, uint8_t *out, int max)
{
    int n = 0;
    for (int i = 0; i < u->nalt; i++) {
        const struct uac_alt *a = &u->alts[i];
        if (!a->ep || !!(a->ep & 0x80) != dir_in) continue;
        int k = 0;
        while (k < n && out[k] != a->intf) k++;
        if (k < n) continue;
        if (n == max) break;
        int j = n++;
        while (j > 0 && out[j - 1] > a->intf) { out[j] = out[j - 1]; j--; }
        out[j] = a->intf;
    }
    return n;
}

/* usbaudio2: the recording setting of interface intf: an IN endpoint at a rate that divides 48000 (48, 24, 16, 12,
 * 8 kHz: the driver repeats samples up to 48 kHz), the highest rate first, then 16-bit, then fewer channels; -1 none.
 * *rate: the rate picked */
static int uac_pick_rec(const struct uac_desc *u, int intf, uint32_t *rate)
{
    static const uint32_t rs[] = { 48000, 24000, 16000, 12000, 8000 };
    int best = -1, bs = -1;
    for (int i = 0; i < u->nalt; i++) {
        const struct uac_alt *a = &u->alts[i];
        if (a->intf != intf || !(a->ep & 0x80) || !a->ch || a->subslot < 2 || a->subslot > 4) continue;
        for (int r = 0; r < 5; r++) {
            if (!uac_has_rate(a, rs[r])) continue;
            int sc = (5 - r) * 10000 + (a->subslot == 2 ? 1000 : 0) + (a->ch <= 2 ? 500 : 0) - a->ch * 10 - a->subslot;
            if (sc > bs) { bs = sc; best = i; *rate = rs[r]; }
            break;
        }
    }
    return best;
}

/* usbaudio2: the playback setting of interface intf only (uac_pick_play's rules) */
static int uac_pick_play_intf(const struct uac_desc *u, int intf, uint32_t rate)
{
    struct uac_desc one;
    int map[UAC_MAX_ALT], n = 0;
    one = *u;
    one.nalt = 0;
    for (int i = 0; i < u->nalt; i++) if (u->alts[i].intf == intf) { one.alts[one.nalt++] = u->alts[i]; map[n++] = i; }
    int k = uac_pick_play(&one, rate);
    return k < 0 ? -1 : map[k];
}

/* usbaudio2: a terminal's iTerminal and UAC 2 clock source, 0 if not known */
static int uac_term_str(const struct uac_desc *u, int id) { for (int i = 0; i < u->nterm; i++) if (u->term_id[i] == id) return u->term_str[i]; return 0; }
static int uac_term_clk(const struct uac_desc *u, int id) { for (int i = 0; i < u->nterm; i++) if (u->term_id[i] == id) return u->term_clk[i]; return 0; }

/* usbaudio2: n frames of ch channels of subslot bytes at rate (48000 / rate = m, a whole number) to stereo S16 48 kHz:
 * every sample m times, the steps between them straight lines (from *prev: the last frame of the packet before).
 * Into ring (ring_frames long) from frame pos.  The frames written. */
static uint32_t uac_take(int16_t *ring, uint32_t ring_frames, uint64_t pos, const uint8_t *in, uint32_t n, int ch, int subslot,
                         uint32_t m, int16_t prev[2])
{
    uint32_t w = 0;
    for (uint32_t k = 0; k < n; k++) {
        int16_t v[2];
        for (int c = 0; c < 2; c++) {
            int cc = ch == 1 ? 0 : c;
            const uint8_t *s = in + ((size_t)k * (size_t)ch + (size_t)cc) * (size_t)subslot;
            v[c] = (int16_t)(s[subslot - 2] | s[subslot - 1] << 8);       /* the top 16 bits */
        }
        for (uint32_t j = 1; j <= m; j++) {
            int16_t *o = ring + 2 * ((pos + w) % ring_frames);
            for (int c = 0; c < 2; c++) o[c] = (int16_t)(prev[c] + ((int32_t)v[c] - prev[c]) * (int32_t)j / (int32_t)m);
            w++;
        }
        prev[0] = v[0];
        prev[1] = v[1];
    }
    return w;
}

/* -------------------------------------------------------------- pacing
 * Frames per packet as a 16.16 fraction; an accumulator gives 47, 48, 48 ... so the average is exact.  An async
 * endpoint's feedback replaces the nominal value once it makes sense (within 1/8 of it): full speed sends 10.14
 * frames per 1 ms frame in 3 bytes, high speed 16.16 per microframe in 4 bytes (Linux's snd_usb_handle_sync_urb
 * takes either, by size and by which is closer). */
struct uac_pace {
    uint32_t nominal, cur;             /* frames per packet, 16.16 */
    uint32_t acc;
    uint32_t maxf;                     /* frames that fit in wMaxPacketSize */
    uint32_t fb_ok, fb_bad;
};

/* us: the time between two packets in microseconds (1000 << (bInterval-1) at full speed, 125 << ... at high) */
static void uac_pace_init(struct uac_pace *pc, uint32_t rate, uint32_t us, uint32_t maxf)
{
    pc->nominal = pc->cur = (uint32_t)(((uint64_t)rate * us << 16) / 1000000u);
    pc->acc = 0;
    pc->maxf = maxf;
    pc->fb_ok = pc->fb_bad = 0;
}

static uint32_t uac_pace_next(struct uac_pace *pc)
{
    pc->acc += pc->cur;
    uint32_t n = pc->acc >> 16;
    pc->acc &= 0xFFFF;
    if (n > pc->maxf) n = pc->maxf;
    return n;
}

/* a feedback packet of len bytes; hs: the device runs at high speed; per: packets per feedback unit (the service
 * interval of the data endpoint in frames or microframes).  1 taken, 0 ignored. */
static int uac_pace_feedback(struct uac_pace *pc, const uint8_t *b, int len, int hs, uint32_t per)
{
    if (len < 3) return 0;
    uint32_t v = len >= 4 ? ud_le32(b) : ud_le24(b), q;
    if (!per) per = 1;
    /* the two formats, as 16.16 frames per packet; take the one near the nominal value */
    uint32_t f1 = hs ? v : v << 2;                 /* 16.16 at high speed, 10.14 at full speed */
    uint32_t f2 = hs ? v << 2 : v;                 /* the other one (some devices send it) */
    f1 *= per; f2 *= per;
    uint32_t lo = pc->nominal - pc->nominal / 8, hi = pc->nominal + pc->nominal / 8;
    if (f1 >= lo && f1 <= hi) q = f1;
    else if (f2 >= lo && f2 <= hi) q = f2;
    else { pc->fb_bad++; return 0; }
    pc->cur = q;
    pc->fb_ok++;
    return 1;
}

/* n frames of the ring (stereo S16, ring_frames long, from frame pos) into a packet of ch channels of subslot bytes */
static void uac_fill(uint8_t *out, const int16_t *ring, uint32_t ring_frames, uint32_t pos, uint32_t n, int ch, int subslot)
{
    for (uint32_t k = 0; k < n; k++) {
        const int16_t *f = ring + 2 * ((pos + k) % ring_frames);
        for (int c = 0; c < ch; c++) {
            int32_t v = ch == 1 ? (f[0] + f[1]) / 2 : c < 2 ? f[c] : 0;
            uint32_t w = (uint32_t)v << (8 * (subslot - 2));            /* left-justified in the subslot */
            for (int b = 0; b < subslot; b++) *out++ = (uint8_t)(w >> (8 * b));
        }
    }
}
