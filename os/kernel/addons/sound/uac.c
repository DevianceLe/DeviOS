/* uac.c -- usbfix: THE MODULE snd-usb-audio: USB speakers, DACs, microphones).
 *
 * How it plays: as snd-hda does, from sound.ko's one ring (sound_dma_ring(): stereo S16 at 48 kHz, mixed by
 * dv-sound).  Instead of a DMA engine reading it, the isochronous OUT stream's callback (xhci.c usb_iso_*, from the
 * usb poller) copies the next packet's frames out of the ring into each TD as it comes back, so the ring position
 * (pos()) is the frames taken so far, and sound.ko zeroes behind it as it does behind the HDA's DMA.  32 TDs of one
 * service interval each are on the controller: 32 ms at full speed.
 *
 * usbaudio2: EVERY PLAYBACK INTERFACE is its own output.  The A50 has two (Linux's hw:N,0 and hw:N,1; the headset's
 * dial mixes them): "Voice" (the first, chat) and "Game" (the second).  Each is attached to sound.ko as a driver of
 * its own (snddev.h, up to UAC_NPLAY), named by the device's strings (iInterface, else the terminal's iTerminal),
 * else by what the A50 is known to have, else "output N"; the mixer lists each and picks one ("usb", "usb2" ...).
 * Only one reads the ring at a time (sound.ko has one ring, dv-sound one mix); the others send silence and keep
 * their clock.  A voice or chat output comes after the others (its prio is lower), so the A50's Game plays first.
 * RECORDING: every capture interface (the A50's microphone, its "stream out") is an input on /dev/snd/dvcap1, the
 * same interface as snd-hda's /dev/snd/dvcap (sndcap.h; uac_cap.c), which dv-sound offers beside the card's.
 *
 * Rate: 48 kHz playback only (what the ring has); 16-bit, 24-bit and 32-bit samples, 1, 2 or more channels (left
 * and right go to the first two).  An adaptive or synchronous endpoint gets exactly 48 frames a millisecond
 * (47/48/49 on a fraction-free 16.16 count); an asynchronous one with a feedback endpoint gets what the device asks
 * for (uac_desc.c: uac_pace_*).  UAC 1: the rate goes to the endpoint (SET_CUR SAMPLING_FREQ); UAC 2: to the clock
 * source (SET_CUR CS_SAM_FREQ).  Feature Units are unmuted; the volume is dv-sound's.
 *
 * With sound.ko's list (snddev.h) it attaches beside the HDA card: plugged in, it plays and the card stops;
 * unplugged, the card plays again.  An older sound.ko without the list: the device waits (claimed, silent) and is
 * attached once a newer sound.ko is there (a poller looks every second), so the update's order does not matter.
 * One USB sound device at a time (the first).
 *
 * usbaudio3: NOT DURING THE BOOT.  So a device found before
 * snd-usb-audio.start_s seconds of uptime (default 90) is claimed and described at once but streams nothing (no
 * isochronous endpoint, no SET_INTERFACE, nothing attached to sound.ko: the card plays meanwhile) until then; the poller
 * starts it.  Found later (plugged in, a live update): at once.  snd-usb-audio=0 on the command line leaves USB sound
 * devices alone.
 * bootsettle: it no longer waits for 90 s.  dv-session holds the desktop back until usbcore's first pass and the card's
 * start (the nvidia boot job, with nvidia-heads) are over, and then writes BS_SETTLED (bootsettle.h); the poller starts
 * the device once that file is there and usbcore's first pass is done.  start_s stays the upper bound (a dv-session that
 * never says so: an older one, session.settle=0); start_s=0: at once.  BS_SETTLED waits for the card's start even when the
 * desktop came first (a cap ran out), so the A50 still never streams while the card is brought up.
 *
 * Log: "snd-usb-audio: <bus-port> ...", one line per streaming setting at the start (the device's layout). */
#include "usb.h"
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "module.h"
#include "drvmod.h"
#include "hda.h"
#include "sound.h"
#include "snddev.h"
#include "vfs.h"
#include "bootsettle.h"
#include "../usb/xhci_ctx.h"
#include "uac_desc.c"

#define UAC_NTD     32
#define UAC_FB_NTD  8
#define UAC_RATE    48000
#define UAC_NPLAY   3                   /* playback interfaces used (sound.ko has SND_NDEV slots, one is the card's) */
#define UAC_NREC    2
#define UAC_START_S 90                  /* usbaudio3: no stream before this much uptime (snd-usb-audio.start_s=), unless
                                         * the boot has settled sooner (bootsettle) */

struct uac;
struct ustr {                           /* one playback interface */
    struct uac *u;
    int k;                              /* its index: the set of functions sound.ko calls for it */
    const struct uac_alt *a;
    struct usb_ep *ep, *fb;
    struct uac_pace pc;
    uint32_t pos;                       /* frames taken from the ring, mod HDA_RING_FRAMES */
    uint32_t bpf, per;                  /* bytes per frame; packets per feedback unit */
    volatile int active;
    int16_t *volatile side;             /* app-audio: while not active, the ring sound.ko gave it for this output alone */
    int streaming, attached, said;
    uint64_t packets, lost;
    uint32_t fb_tds, fb_empty, fb_err;  /* usbaudio3: the feedback endpoint's TDs: all, empty (under 3 bytes), lost */
    char name[24], label[48];
    struct sound_drv drv;
    struct sound_drv_ext ext;
};

struct urec {                           /* one recording interface */
    const struct uac_alt *a;
    uint32_t rate;
    char name[24], label[48];
};

struct uac {
    struct usb_dev *d;
    struct usb_intf *in;
    struct uac_desc u;
    char product[48];
    int nplay, nrec, waiting;           /* waiting: for a sound.ko with sound_attach_ex */
    int deferred;                       /* usbaudio3: claimed during the boot; the poller starts it at start_s */
    struct ustr play[UAC_NPLAY];
    struct urec rec[UAC_NREC];
};

static struct uac *cur;                 /* the device (one at a time) */
static struct module *self_m;
static int16_t *ring;
static int poller_on;

/* ------------------------------------------------------------ sound.ko's side: a set of functions per output */
static int ua_describe(struct ustr *s, char *buf, int cap)
{
    if (!s || !cur) return ksnprintf(buf, (size_t)cap, "USB audio (gone)");
    const struct uac_alt *a = s->a;
    return ksnprintf(buf, (size_t)cap, "USB %04x:%04x %s (UAC %d, interface %u, %u ch %u-bit)", get_le16(cur->d->dd + 8),
                     get_le16(cur->d->dd + 10), s->label, cur->u.uac2 ? 2 : 1, a->intf, a->ch, a->bits ? a->bits : 8u * a->subslot);
}
static int ua_active(struct ustr *s, int on)
{
    if (!s || !cur) return -ENODEV;
    if (on) s->side = 0;                /* app-audio: sound.ko stops the side first; never both */
    s->active = on;
    klog(KLOG_INFO, "snd-usb-audio: %s %s %s", cur->d->name, s->label, on ? "plays the ring" :
         s->side ? "plays its own ring (another output plays the main one)" : "sends silence (another output plays)");
    return 0;
}
/* app-audio (snddev.h side): while not active, play r from pos on (0: silence again) */
static int ua_side(struct ustr *s, int16_t *r)
{
    if (!s || !cur) return -ENODEV;
    if (r && s->active) return -EBUSY;
    if (r && !s->streaming) return -EAGAIN;      /* usbaudio3: not started yet; dv-sound tries again */
    s->side = r;
    klog(KLOG_INFO, "snd-usb-audio: %s %s %s", cur->d->name, s->label, r ? "plays its own ring beside the main output" :
         "sends silence again");
    return 0;
}
static struct ustr *slot_of(int k) { return cur && k < cur->nplay ? &cur->play[k] : 0; }
static int ua_jack(void) { return SOUND_OUT_HEADPHONE; }
static int ua_output(void) { return SOUND_OUT_HEADPHONE; }
#define UA_SLOT(k) \
    static uint32_t ua_pos##k(void) { struct ustr *s = slot_of(k); return s ? s->pos % HDA_RING_FRAMES : 0; } \
    static int ua_desc##k(char *b, int cap) { return ua_describe(slot_of(k), b, cap); } \
    static int ua_act##k(int on) { return ua_active(slot_of(k), on); } \
    static int ua_side##k(int16_t *r) { return ua_side(slot_of(k), r); }
UA_SLOT(0) UA_SLOT(1) UA_SLOT(2)
static const struct { uint32_t (*pos)(void); int (*desc)(char *, int); int (*act)(int); int (*side)(int16_t *); } ua_fn[UAC_NPLAY] = {
    { ua_pos0, ua_desc0, ua_act0, ua_side0 }, { ua_pos1, ua_desc1, ua_act1, ua_side1 }, { ua_pos2, ua_desc2, ua_act2, ua_side2 },
};

/* for a newer sound.ko that took over from an older one (snddev.h SND_EXT_PREFIX) */
const struct sound_drv_ext *snd_ext_snd_usb_audio(const struct sound_drv *d);
const struct sound_drv_ext *snd_ext_snd_usb_audio(const struct sound_drv *d)
{
    for (int k = 0; cur && k < cur->nplay; k++) if (d == &cur->play[k].drv) return &cur->play[k].ext;
    return 0;
}

/* ------------------------------------------------------------ the streams */
static void out_cb(void *ctx, uint8_t *buf, uint32_t len, int status)
{
    (void)len;
    struct ustr *c = ctx;
    if (status < 0 && status != USB_ISO_FILL) c->lost++;
    uint32_t n = uac_pace_next(&c->pc), bytes = n * c->bpf;
    const int16_t *src = c->active ? ring : c->side;     /* app-audio: its own ring while another output plays the main */
    if (src) {
        uac_fill(buf, src, HDA_RING_FRAMES, c->pos, n, c->a->ch, c->a->subslot);
        c->pos = (c->pos + n) % HDA_RING_FRAMES;
    } else {
        memset(buf, 0, bytes);
    }
    usb_iso_set_len(c->ep, buf, bytes);
    if (status != USB_ISO_FILL && ++c->packets == 5000 && !c->said) {     /* once, about 5 s in */
        c->said = 1;
        uint32_t f = c->pc.cur;
        klog(KLOG_INFO, "snd-usb-audio: %s %s: %llu packets, %u.%03u frames a packet (%u feedback values taken, "
             "%u ignored), %llu lost", c->u->d->name, c->label, (unsigned long long)c->packets, f >> 16,
             (unsigned)(((f & 0xFFFF) * 1000u) >> 16), c->pc.fb_ok, c->pc.fb_bad, (unsigned long long)c->lost);
        if (c->fb && c->fb->iso) {      /* usbaudio3: nothing taken) */
            struct usb_iso_stats st;
            usb_iso_get_stats(c->fb, &st);
            klog(c->pc.fb_ok ? KLOG_INFO : KLOG_WARN, "snd-usb-audio: %s %s feedback endpoint %02x: %u TDs back (%u empty, "
                 "%u lost); usbcore: %u missed, %u errors (last cc %u), ran dry %u times, %u stale", c->u->d->name,
                 c->label, c->fb->addr, c->fb_tds, c->fb_empty, c->fb_err, st.missed, st.errors, st.last_cc, st.overrun,
                 st.stale);
        }
    }
}

static void fb_cb(void *ctx, uint8_t *buf, uint32_t len, int status)
{
    struct ustr *c = ctx;
    c->fb_tds++;
    if (status < 0) c->fb_err++;
    else if (len < 3) c->fb_empty++;
    if (status == 0 && len >= 3) uac_pace_feedback(&c->pc, buf, (int)len, c->u->d->speed >= USB_SPEED_HS, c->per);
}

static struct usb_ep *ep_of(struct usb_dev *d, uint8_t addr) { return &d->ep[(addr & 15) * 2 + (addr & 0x80 ? 1 : 0)]; }

static void ep_setup(struct usb_dev *d, struct usb_ep *ep, uint8_t addr, uint16_t wmax, uint8_t bi)
{
    if (ep->iso) usb_iso_free(ep);
    ep->addr = addr;
    ep->type = 1;
    ep->dci = (uint8_t)((addr & 15) * 2 + (addr & 0x80 ? 1 : 0));
    ep->mps = wmax & 0x7FF;
    ep->burst = d->speed == USB_SPEED_HS ? (uint8_t)((wmax >> 11) & 3) : 0;
    ep->interval = usb_ep_interval(d->speed, 1, bi);
    ep->esit = usb_ep_esit(d->speed, wmax);
    ep->halted = 0;
}

/* the rate (48000 for playback; the recording's own) to the endpoint (UAC 1) or the terminal's clock (UAC 2) */
static void set_rate(struct uac *u, const struct uac_alt *a, uint32_t rate)
{
    struct usb_dev *d = u->d;
    uint8_t b[4] = { (uint8_t)rate, (uint8_t)(rate >> 8), (uint8_t)(rate >> 16), 0 };
    int r = 0;
    if (u->u.uac2) {
        int clk = uac_term_clk(&u->u, a->terminal);
        if (!clk) clk = u->u.clock;
        if (clk) r = usb_control(d, 0x21, 0x01, 0x0100, (uint16_t)(clk << 8 | u->u.ac_intf), b, 4, 1000);
    } else if (a->freq_ctl || a->nrates != 1) {
        r = usb_control(d, 0x22, 0x01, 0x0100, a->ep, b, 3, 1000);
    }
    if (r < 0) klog(KLOG_WARN, "snd-usb-audio: %s setting %u Hz: %s (going on anyway)", d->name, rate, kstrerror(r));
}

static void unmute(struct uac *u)
{
    for (int i = 0; i < u->u.nfu; i++) {                /* MUTE_CONTROL of the master channel */
        uint8_t z = 0;
        usb_control(u->d, 0x21, 0x01, 0x0100, (uint16_t)(u->u.fu[i] << 8 | u->u.ac_intf), &z, 1, 1000);
    }
}

static void stop(struct ustr *c)
{
    struct usb_dev *d = c->u->d;
    if (c->attached) {
        sound_detach(&c->drv);              /* first: sound.ko asks pos() no more */
        c->attached = 0;
    }
    c->side = 0;                            /* app-audio: sound.ko's side ring is not read after this */
    if (!c->streaming) return;
    c->streaming = 0;
    if (d->gone) return;                    /* xhci_dev_free lets the streams go with the slot */
    uint32_t mask = 1u << c->ep->dci | (c->fb ? 1u << c->fb->dci : 0);
    usb_iso_stop(c->ep);
    if (c->fb) usb_iso_stop(c->fb);
    xhci_configure_ep(d, mask, 0);
    usb_control(d, 0x01, USB_REQ_SET_INTERFACE, 0, c->a->intf, 0, 0, 1000);
    usb_iso_free(c->ep);
    if (c->fb) usb_iso_free(c->fb);
    klog(KLOG_INFO, "snd-usb-audio: %s %s stopped after %llu packets (%llu lost)", d->name, c->label,
         (unsigned long long)c->packets, (unsigned long long)c->lost);
}

static int start(struct ustr *c)
{
    struct usb_dev *d = c->u->d;
    const struct uac_alt *a = c->a;
    c->bpf = (uint32_t)a->ch * a->subslot;
    c->ep = ep_of(d, a->ep);
    ep_setup(d, c->ep, a->ep, a->wmax, a->interval);
    int r = usb_iso_alloc(c->ep, UAC_NTD);
    uint32_t mask = 1u << c->ep->dci;
    c->fb = 0;
    int sync = (a->ep_attr >> 2) & 3;
    if (!r && a->fb_ep && sync == 1) {                  /* asynchronous: the device says how fast */
        c->fb = ep_of(d, a->fb_ep | 0x80);
        ep_setup(d, c->fb, a->fb_ep | 0x80, a->fb_wmax ? a->fb_wmax : 3, a->fb_interval ? a->fb_interval : 1);
        if (usb_iso_alloc(c->fb, UAC_FB_NTD)) c->fb = 0;
        else mask |= 1u << c->fb->dci;
    }
    if (!r) r = xhci_configure_ep(d, 0, mask);
    if (!r) {
        r = usb_control(d, 0x01, USB_REQ_SET_INTERFACE, a->alt, a->intf, 0, 0, 1000);
        r = r < 0 ? r : 0;
        if (r) xhci_configure_ep(d, mask, 0);
    }
    if (r) {
        if (c->ep->iso) usb_iso_free(c->ep);
        if (c->fb && c->fb->iso) usb_iso_free(c->fb);
        return r;
    }
    set_rate(c->u, a, UAC_RATE);
    uint32_t bi = a->interval ? a->interval : 1, us = (d->speed >= USB_SPEED_HS ? 125u : 1000u) << (bi - 1);
    uint32_t room = (uint32_t)usb_ep_esit(d->speed, a->wmax);
    uac_pace_init(&c->pc, UAC_RATE, us, room / c->bpf);
    c->per = 1u << (bi - 1);
    c->fb_tds = c->fb_empty = c->fb_err = 0;
    c->streaming = 1;
    r = usb_iso_start(c->ep, out_cb, c);
    if (!r && c->fb) usb_iso_start(c->fb, fb_cb, c);
    if (r) { stop(c); return r; }
    klog(KLOG_INFO, "snd-usb-audio: %s \"%s\" UAC %d: interface %u setting %u, %u ch %u-bit 48000 Hz, endpoint %02x "
         "(%s, %u bytes every %u us)%s", d->name, c->label, c->u->u.uac2 ? 2 : 1, a->intf, a->alt, a->ch,
         a->bits ? a->bits : 8u * a->subslot, a->ep, sync == 1 ? "asynchronous" : sync == 2 ? "adaptive" : sync == 3 ?
         "synchronous" : "no sync", a->wmax & 0x7FF, us, c->fb ? ", with feedback" : "");
    return 0;
}

#include "uac_cap.c"

/* ------------------------------------------------------------ names */
/* string descriptor idx in US English as plain ASCII ('?' for the rest); "" when there is none */
static void get_str(struct usb_dev *d, int idx, char *out, int cap)
{
    uint8_t b[128];
    out[0] = 0;
    if (!idx || cap < 2) return;
    int r = usb_control(d, 0x80, 6, (uint16_t)(0x0300 | idx), 0x0409, b, sizeof b, 1000);
    if (r < 4 || b[1] != 3) return;
    int n = KMIN(KMIN(r, (int)b[0]), (int)sizeof b), k = 0;
    for (int i = 2; i + 1 < n && k < cap - 1; i += 2) out[k++] = (char)(b[i + 1] || b[i] < 32 || b[i] > 126 ? '?' : b[i]);
    while (k && out[k - 1] == ' ') k--;
    out[k] = 0;
}

static int same_ci(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) if ((*a | 32) != (*b | 32)) return 0;
    return *a == *b;
}

/* the name of the n-th streaming interface one way: the device's strings, else what a known device has, else by number */
static void name_of(struct uac *u, const struct uac_alt *a, int rec, int n, char *out, int cap)
{
    static const char *const a50[2][2] = { { "Voice", "Game" }, { "Mic", "Stream out" } };    /* Linux's hw:N,0 and hw:N,1 */
    get_str(u->d, a->istr, out, cap);
    if (!out[0] || same_ci(out, u->product)) get_str(u->d, uac_term_str(&u->u, a->terminal), out, cap);
    if (out[0] && !same_ci(out, u->product)) return;
    if (get_le16(u->d->dd + 8) == 0x046d && get_le16(u->d->dd + 10) == 0x0b1c && n < 2) { strlcpy(out, a50[rec][n], (size_t)cap); return; }
    if (rec) ksnprintf(out, (size_t)cap, n ? "input %d" : "microphone", n + 1);
    else if (n) ksnprintf(out, (size_t)cap, "output %d", n + 1);
    else out[0] = 0;
}

static void label_of(struct uac *u, const char *name, char *out, int cap)
{
    if (name[0]) ksnprintf(out, (size_t)cap, "%s %s", u->product, name);
    else strlcpy(out, u->product, (size_t)cap);
}

/* ------------------------------------------------------------ attaching */
static void attach_all(struct uac *u, sound_attach_ex_fn ax)
{
    for (int k = 0; k < u->nplay; k++) {
        struct ustr *s = &u->play[k];
        if (s->attached || !s->streaming) continue;
        int r = ax(&s->drv, self_m, 0, &s->ext);
        if (r) klog(KLOG_WARN, "snd-usb-audio: %s: sound would not take %s: %s", u->d->name, s->label, kstrerror(r));
        else s->attached = 1;
    }
}

static int go(struct uac *u);

/* usbaudio3: the earliest uptime (ms) at which a stream starts; bootsettle: the latest, unless usbcore is not done */
static uint64_t start_at_ms(void)
{
    long s = kcmdline_int("snd-usb-audio.start_s", UAC_START_S);
    return s <= 0 ? 0 : (uint64_t)s * 1000u;
}

/* bootsettle: dv-session said the boot has settled (bootsettle.h; /tmp is a RAM file system: no disk is asked) */
static int boot_settled(void)
{
    struct vfs_stat st;
    return vfs_stat(BS_SETTLED, &st) == 0;
}

/* an older sound.ko had no sound_attach_ex at the start: look every second until a newer one is there.
 * usbaudio3: also starts a device claimed during the boot, once start_s has come and usbcore's first pass is done. */
static uint64_t poll_next;
static int ua_poll(void *arg)
{
    (void)arg;
    if (!cur || cur->d->gone) return 0;
    uint64_t now = clock_ms();
    if (now < poll_next) return 0;
    poll_next = now + (cur->deferred ? 250 : 1000);
    if (cur->deferred) {
        if (!usb_init_done()) return 0;
        int settled = boot_settled();
        if (!settled && now < start_at_ms()) return 0;
        struct uac *u = cur;
        u->deferred = 0;
        klog(KLOG_INFO, "snd-usb-audio: %s \"%s\": %s (%llu.%01llu s since the start): its streams start now", u->d->name,
             u->product, settled ? "the boot has settled" : "snd-usb-audio.start_s has come",
             (unsigned long long)(now / 1000), (unsigned long long)(now % 1000 / 100));
        u->d->busy++;
        int r = go(u);
        u->d->busy--;
        if (r) klog(KLOG_WARN, "snd-usb-audio: %s \"%s\" plays nothing: %s", u->d->name, u->product, kstrerror(r));
        return 0;
    }
    if (!cur->waiting) return 0;
    sound_attach_ex_fn ax = (sound_attach_ex_fn)(uintptr_t)mod_symbol(SOUND_ATTACH_EX);
    if (!ax) return 0;
    cur->waiting = 0;
    klog(KLOG_INFO, "snd-usb-audio: %s: the newer sound module is there: attaching", cur->d->name);
    attach_all(cur, ax);
    return 0;
}

/* ------------------------------------------------------------ the driver */
static void log_layout(struct uac *u)
{
    for (int i = 0; i < u->u.nalt; i++) {
        const struct uac_alt *a = &u->u.alts[i];
        if (!a->ep) continue;
        char rates[48];
        int k = 0;
        rates[0] = 0;
        if (!a->nrates) k = ksnprintf(rates, sizeof rates, a->rmin ? "%u-%u Hz" : "rates from the clock", a->rmin, a->rmax);
        for (int r = 0; r < a->nrates && k < (int)sizeof rates - 8; r++) k += ksnprintf(rates + k, sizeof rates - (size_t)k, "%s%u", r ? "/" : "", a->rates[r]);
        klog(KLOG_INFO, "snd-usb-audio: %s interface %u setting %u: %s, %u ch %u/%u-bit, %s, endpoint %02x (%u bytes, sync %d)%s, "
             "terminal %u, strings %u/%u", u->d->name, a->intf, a->alt, a->ep & 0x80 ? "recording" : "playback", a->ch,
             8u * a->subslot, a->bits, rates, a->ep, a->wmax & 0x7FF, (a->ep_attr >> 2) & 3, a->fb_ep ? ", feedback" : "",
             a->terminal, a->istr, uac_term_str(&u->u, a->terminal));
    }
}

static int ua_probe(struct usb_dev *d, struct usb_intf *in)
{
    if (in->cls != 1) return -ENODEV;
    if (in->sub == 2 && cur && cur->d == d) return 0;   /* its streaming interfaces: ours too (no priv) */
    if (in->sub != 1) return -ENODEV;
    if (kcmdline_int("snd-usb-audio", 1) == 0) {      /* usbaudio3: the switch */
        klog(KLOG_INFO, "snd-usb-audio: %s: left alone (snd-usb-audio=0 on the command line)", d->name);
        return -ENODEV;
    }
    if (cur) {
        klog(KLOG_INFO, "snd-usb-audio: %s: %s is in use already; one USB sound device at a time", d->name, cur->d->name);
        return -ENODEV;
    }
    struct uac *u = kzalloc(sizeof *u);
    if (!u) return -ENOMEM;
    in->priv = u;
    u->d = d;
    u->in = in;
    strlcpy(u->product, d->product[0] ? d->product : "USB audio", sizeof u->product);
    if (uac_parse(d->config, d->config_len, &u->u)) return -ENODEV;
    log_layout(u);
    uint8_t ifs[8];
    int np = uac_intfs(&u->u, 0, ifs, 8);
    for (int i = 0; i < np && u->nplay < UAC_NPLAY; i++) {
        int ai = uac_pick_play_intf(&u->u, ifs[i], UAC_RATE);
        if (ai < 0) continue;
        struct ustr *s = &u->play[u->nplay];
        s->u = u;
        s->k = u->nplay;
        s->a = &u->u.alts[ai];
        name_of(u, s->a, 0, i, s->name, sizeof s->name);
        label_of(u, s->name, s->label, sizeof s->label);
        u->nplay++;
    }
    int nr = uac_intfs(&u->u, 1, ifs, 8);
    for (int i = 0; i < nr && u->nrec < UAC_NREC; i++) {
        uint32_t rate = 0;
        int ai = uac_pick_rec(&u->u, ifs[i], &rate);
        if (ai < 0) continue;
        struct urec *c = &u->rec[u->nrec++];
        c->a = &u->u.alts[ai];
        c->rate = rate;
        name_of(u, c->a, 1, i, c->name, sizeof c->name);
        label_of(u, c->name, c->label, sizeof c->label);
    }
    if (!u->nplay && !u->nrec) {
        klog(KLOG_INFO, "snd-usb-audio: %s \"%s\": nothing at 48000 Hz that DeviOS can send or take (%d streaming settings)",
             d->name, u->product, u->u.nalt);
        return -ENODEV;
    }
    ring = sound_dma_ring();
    if (!ring) return -ENOMEM;
    /* prios: a voice or chat output after the others; otherwise in interface order */
    for (int k = 0; k < u->nplay; k++) {
        struct ustr *s = &u->play[k];
        int voice = same_ci(s->name, "voice") || same_ci(s->name, "chat");
        s->ext = (struct sound_drv_ext){ sizeof(struct sound_drv_ext), SND_PRIO_USB - k - (voice ? UAC_NPLAY : 0), ua_fn[k].act, s->label,
                                         ua_fn[k].side };
        s->drv = (struct sound_drv){ "snd-usb-audio", ring, ua_fn[k].pos, ua_jack, ua_output, ua_fn[k].desc };
    }
    d->busy++;
    cur = u;
    /* usbaudio3: during the boot only claimed; the poller starts it (the comment at the top) */
    uint64_t at = start_at_ms(), now = clock_ms();
    if (now < at && !(usb_init_done() && boot_settled())) {
        u->deferred = 1;
        poll_next = 0;
        if (!poller_on && mod_poller_add(self_m, ua_poll, 0) == 0) poller_on = 1;
        klog(KLOG_INFO, "snd-usb-audio: %s \"%s\": %d output%s, %d input%s; it plays once the boot has settled, %llu s after "
             "the start at the latest (now %llu s; snd-usb-audio.start_s=)", d->name, u->product, u->nplay,
             u->nplay == 1 ? "" : "s", u->nrec, u->nrec == 1 ? "" : "s", (unsigned long long)(at / 1000),
             (unsigned long long)(now / 1000));
        if (!poller_on) {               /* no poller: start now rather than never */
            u->deferred = 0;
        } else {
            d->busy--;
            return 0;
        }
    }
    int r = go(u);
    if (r) cur = 0;
    d->busy--;
    return r;
}

/* the streams, the inputs and sound.ko's side: at the probe, or from the poller once the boot has settled */
static int go(struct uac *u)
{
    struct usb_dev *d = u->d;
    unmute(u);
    int started = 0;
    for (int k = 0; k < u->nplay; k++) {
        int r = start(&u->play[k]);
        if (r) klog(KLOG_WARN, "snd-usb-audio: %s %s could not start: %s", d->name, u->play[k].label, kstrerror(r));
        else started++;
    }
    if (u->nrec) rec_up(u);
    if (!started && !u->nrec)
        return -EIO;
    sound_attach_ex_fn ax = (sound_attach_ex_fn)(uintptr_t)mod_symbol(SOUND_ATTACH_EX);
    if (ax) attach_all(u, ax);
    else if (started) {
        u->waiting = 1;
        poll_next = 0;
        if (!poller_on && mod_poller_add(self_m, ua_poll, 0) == 0) poller_on = 1;
        klog(KLOG_WARN, "snd-usb-audio: %s: the sound module is older than this driver; it plays once the newer one is loaded", d->name);
    }
    return 0;
}

static void ua_detach(struct usb_dev *d, struct usb_intf *in)
{
    (void)d;
    struct uac *u = in->priv;
    if (!u) return;
    u->waiting = 0;
    u->deferred = 0;
    rec_down(u);
    for (int k = 0; k < u->nplay; k++) stop(&u->play[k]);
}

static void ua_release(struct usb_dev *d, struct usb_intf *in)
{
    (void)d;
    struct uac *u = in->priv;
    if (!u) return;
    if (cur == u) cur = 0;
    kmfree(u);
    in->priv = 0;
}

static const struct usb_driver uac_driver = { "snd-usb-audio", ua_probe, ua_detach, ua_release, 0 };

#ifdef MODULE
MOD_EXPORT(snd_ext_snd_usb_audio);
static int ua_init(struct module *self) { self_m = self; usb_add_driver_mod(&uac_driver, self); return 0; }
static void ua_exit(struct module *self, int handover) { (void)self; (void)handover; usb_del_driver(&uac_driver); }
MOD_INFO_BEGIN("snd-usb-audio", "1.1", "USB headsets, speakers, microphones (USB Audio Class 1, 2)")
    .depends = "usbcore sound",
    .nusb = 1, .usb = { { MOD_ANY_ID, MOD_ANY_ID, 1, MOD_ANY_CLASS, 0 } },
    .init = ua_init,
    .exit = ua_exit,
MOD_INFO_END
#endif
