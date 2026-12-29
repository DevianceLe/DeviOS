/* uac_cap.c -- usbaudio2: recording in snd-usb-audio (included by uac.c): every capture interface of the device (the
 * A50's microphone, its "stream out") is an input of the device /dev/snd/dvcap1, which speaks exactly snd-hda's
 * /dev/snd/dvcap interface (sndcap.h, docs/sound-capture.md), so dv-sound's cap.c offers it beside the card's inputs.
 *
 *  - NOTHING RECORDS UNLESS ASKED: the isochronous IN stream runs from SNDCAP_START to SNDCAP_STOP, the close of that
 *    file, the device's end or the module's, never else; the interface is at setting 0 (no bandwidth) meanwhile.
 *  - One input records at a time (the one picked, else the first: the microphone).
 *  - The device's rate is the highest of 48, 24, 16, 12 and 8 kHz it has; each sample is repeated (on a straight
 *    line from the one before) up to 48 kHz; mono goes to both channels; 24/32-bit samples give their top 16 bits.
 *  - No gain of its own (the headset has its own; dv-sound has a volume for each input); the one mute gives zeros.
 * The node exists while such a device is plugged in.  Calls come from system calls and from the usb poller, both under
 * the big kernel lock: no lock of our own. */
#include "sndcap.h"
#include "proc.h"
#include "uproc.h"

#define RC_FILES 8
#define RC_NTD   16

typedef char rc_info_size[sizeof(struct sndcap_info) == ((SNDCAP_INFO >> 16) & 0x3FFF) ? 1 : -1];
typedef char rc_input_size[sizeof(struct sndcap_input) == ((SNDCAP_INPUT >> 16) & 0x3FFF) ? 1 : -1];
typedef char rc_pos_size[sizeof(struct sndcap_pos) == ((SNDCAP_POS >> 16) & 0x3FFF) ? 1 : -1];

struct rcf { int used, pid; uint32_t seen; };
static struct rcf rfile[RC_FILES];
static struct rcf *rc_rec;              /* the file that records, 0: nothing records */
static int rc_sel = -1, rc_act = -1, rc_muted, rc_node, rc_hw;
static uint32_t rc_gen = 1, rc_m = 1, rc_bpf = 2;
static int16_t *rc_ring, rc_prev[2];
static struct usb_ep *rc_ep;
static uint64_t rc_raw, rc_next, rc_lost, rc_silent, rc_ns, rc_move_us, rc_start_us, rc_bad;

static int rc_n(void) { return cur && rc_node && !cur->d->gone ? cur->nrec : 0; }
static int rc_want(void) { return rc_sel >= 0 && rc_sel < rc_n() ? rc_sel : rc_n() ? 0 : -1; }

static void in_cb(void *ctx, uint8_t *buf, uint32_t len, int status)
{
    (void)ctx;
    if (!rc_rec || !rc_ring || rc_act < 0 || !cur) return;
    if (status != 0) { rc_bad++; return; }
    const struct uac_alt *a = cur->rec[rc_act].a;
    uint32_t w = uac_take(rc_ring, SNDCAP_RING, rc_raw, buf, len / rc_bpf, a->ch, a->subslot, rc_m, rc_prev);
    rc_raw += w;
    if (w) rc_move_us = clock_us();
    rc_ns = clock_ns();
}

static void rc_hw_stop(void)
{
    if (!rc_hw || !cur) { rc_hw = 0; return; }
    rc_hw = 0;
    struct usb_dev *d = cur->d;
    if (d->gone) return;                /* xhci_dev_free lets the stream go with the slot */
    usb_iso_stop(rc_ep);
    xhci_configure_ep(d, 1u << rc_ep->dci, 0);
    usb_control(d, 0x01, USB_REQ_SET_INTERFACE, 0, cur->rec[rc_act].a->intf, 0, 0, 1000);
    usb_iso_free(rc_ep);
}

static int rc_hw_start(int k)
{
    struct uac *u = cur;
    struct usb_dev *d = u->d;
    const struct urec *c = &u->rec[k];
    const struct uac_alt *a = c->a;
    rc_act = k;
    rc_bpf = (uint32_t)a->ch * a->subslot;
    rc_m = UAC_RATE / c->rate;
    rc_prev[0] = rc_prev[1] = 0;
    rc_ep = ep_of(d, a->ep);
    ep_setup(d, rc_ep, a->ep, a->wmax, a->interval);
    int r = usb_iso_alloc(rc_ep, RC_NTD);
    if (!r) r = xhci_configure_ep(d, 0, 1u << rc_ep->dci);
    else return r;
    if (!r) {
        r = usb_control(d, 0x01, USB_REQ_SET_INTERFACE, a->alt, a->intf, 0, 0, 1000);
        r = r < 0 ? r : 0;
        if (r) xhci_configure_ep(d, 1u << rc_ep->dci, 0);
    }
    if (!r) {
        set_rate(u, a, c->rate);
        r = usb_iso_start(rc_ep, in_cb, 0);
        if (r) {
            xhci_configure_ep(d, 1u << rc_ep->dci, 0);
            usb_control(d, 0x01, USB_REQ_SET_INTERFACE, 0, a->intf, 0, 0, 1000);
        }
    }
    if (r) { usb_iso_free(rc_ep); return r; }
    rc_hw = 1;
    klog(KLOG_INFO, "snd-usb-audio: %s records from %s: interface %u setting %u, %u ch %u-bit %u Hz (x%u to 48000)",
         d->name, c->label, a->intf, a->alt, a->ch, a->bits ? a->bits : 8u * a->subslot, c->rate, rc_m);
    return 0;
}

static int rc_start(struct rcf *f)
{
    if (rc_rec) return rc_rec == f ? 0 : -EBUSY;
    int k = rc_want();
    if (k < 0 || !cur || cur->d->gone) return -ENODEV;
    if (!rc_ring && !(rc_ring = kzalloc(SNDCAP_RING * 4))) return -ENOMEM;
    memset(rc_ring, 0, SNDCAP_RING * 4);
    rc_raw = rc_next = rc_lost = rc_silent = rc_bad = 0;
    rc_start_us = rc_move_us = clock_us();
    rc_ns = clock_ns();
    rc_rec = f;                         /* before the stream: in_cb looks at it */
    int r = rc_hw_start(k);
    if (r) {
        rc_rec = 0;
        klog(KLOG_WARN, "snd-usb-audio: %s: recording would not start: %s", cur->d->name, kstrerror(r));
        return r;
    }
    f->pid = proc_self();
    rc_gen++;
    return 0;
}

static void rc_stop(void)
{
    if (!rc_rec) return;
    rc_hw_stop();
    if (rc_ring) memset(rc_ring, 0, SNDCAP_RING * 4);      /* nothing recorded is kept */
    klog(KLOG_INFO, "snd-usb-audio: recording for pid %d ended after %llu ms", rc_rec->pid,
         (unsigned long long)((clock_us() - rc_start_us) / 1000));
    rc_rec = 0;
    rc_gen++;
}

/* ------------------------------------------------------- /dev/snd/dvcap1 */
static void *rc_open(void *ctx, int flags, int *err)
{
    (void)ctx; (void)flags;
    if (!rc_n()) { *err = -ENODEV; return 0; }
    for (int i = 0; i < RC_FILES; i++)
        if (!rfile[i].used) {
            rfile[i].used = 1;
            rfile[i].pid = proc_self();
            rfile[i].seen = 0;
            return &rfile[i];
        }
    *err = -EMFILE;
    return 0;
}

static void rc_close(void *ctx)
{
    struct rcf *f = ctx;
    if (f && f == rc_rec) rc_stop();
    if (f) f->used = 0;
}

static ssize_t rc_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)off; (void)flags;
    if (!rc_n()) return -ENODEV;
    if (ctx != rc_rec || n < 4) return -EINVAL;
    uint64_t pos = rc_raw;
    if (pos - rc_next > SNDCAP_RING - 2048) {           /* nobody read for a second: skip ahead */
        uint64_t to = pos - SNDCAP_RING / 2;
        rc_lost += to - rc_next;
        rc_next = to;
    }
    uint64_t k = KMIN(pos - rc_next, (uint64_t)(n / 4));
    if (!k) return -EAGAIN;
    int16_t *out = buf;
    for (uint64_t done = 0; done < k;) {
        uint32_t s = (uint32_t)((rc_next + done) % SNDCAP_RING);
        uint32_t m = (uint32_t)KMIN(k - done, (uint64_t)(SNDCAP_RING - s));
        memcpy(out + done * 2, rc_ring + s * 2, m * 4);
        done += m;
    }
    uint64_t z = rc_muted ? k : rc_silent > rc_next ? KMIN(rc_silent - rc_next, k) : 0;
    memset(out, 0, (size_t)z * 4);
    rc_next += k;
    return (ssize_t)(k * 4);
}

static int rc_vpoll(void *ctx)
{
    struct rcf *f = ctx;
    if (!rc_n()) return VFS_POLLIN | VFS_POLLHUP;
    if (f != rc_rec) return f->seen != rc_gen ? VFS_POLLIN : 0;
    return rc_raw > rc_next ? VFS_POLLIN : 0;
}

static int rc_set(const struct sndcap_set *s)
{
    if (s->what == SNDCAP_MUTE) {
        if (rc_muted == (s->value != 0)) return 0;
        rc_muted = s->value != 0;
        rc_silent = rc_raw;             /* what came in while muted stays silent */
        rc_gen++;
        return 0;
    }
    if (s->what != SNDCAP_SELECT) return -EINVAL;       /* no gain or boost of its own */
    if (s->input < -1 || s->input >= rc_n()) return -EINVAL;
    rc_gen += rc_sel != s->input;
    rc_sel = s->input;
    int k = rc_want();
    if (rc_rec && k != rc_act) {        /* another input while recording: the stream moves */
        rc_hw_stop();
        rc_silent = rc_raw;
        if (rc_hw_start(k)) {
            rc_rec = 0;                 /* the reader sees it stopped (POS: not recording) and starts again */
            rc_gen++;
            return -EIO;
        }
    } else if (!rc_rec) rc_act = k;
    return 0;
}

static int rc_ioctl(void *ctx, uint32_t req, void *arg)
{
    struct rcf *f = ctx;
    if (req != VFS_IOC_LINUX) return -ENOTTY;
    if (!rc_n()) return -ENODEV;
    struct vfs_linux_ioctl *li = arg;
    switch (li->req) {
    case SNDCAP_INFO: {
        struct sndcap_info in;
        memset(&in, 0, sizeof in);
        in.abi = SNDCAP_ABI;
        in.ninputs = rc_n();
        in.selected = rc_sel;
        in.active = rc_rec ? rc_act : rc_want();
        in.recording = rc_rec != 0;
        in.pid = rc_rec ? rc_rec->pid : 0;
        in.muted = rc_muted;
        in.gen = f->seen = rc_gen;
        in.rate = SNDCAP_RATE;
        in.channels = 2;
        in.ring_frames = SNDCAP_RING;
        return ucopy_out(li->mm, li->arg, &in, sizeof in, 1) ? -EFAULT : 0;
    }
    case SNDCAP_INPUT: {
        struct sndcap_input in;
        if (ucopy_in(li->mm, &in, li->arg, sizeof in, 1)) return -EFAULT;
        int k = in.index;
        if (k < 0 || k >= rc_n()) return -EINVAL;
        const struct urec *c = &cur->rec[k];
        memset(&in, 0, sizeof in);
        in.index = k;
        in.kind = c->a->ch == 1 || k == 0 ? SNDCAP_MIC_JACK : SNDCAP_LINE;
        in.flags = SNDCAPF_PLUGGED;
        in.nid = SNDCAP_USB_NID + c->a->intf;           /* dv-sound keeps the settings under it */
        strlcpy(in.name, c->label, sizeof in.name);
        return ucopy_out(li->mm, li->arg, &in, sizeof in, 1) ? -EFAULT : 0;
    }
    case SNDCAP_SET: {
        struct sndcap_set s;
        if (ucopy_in(li->mm, &s, li->arg, sizeof s, 1)) return -EFAULT;
        return rc_set(&s);
    }
    case SNDCAP_START:
        return rc_start(f);
    case SNDCAP_STOP:
        if (f == rc_rec) rc_stop();
        return 0;
    case SNDCAP_POS: {
        struct sndcap_pos p;
        memset(&p, 0, sizeof p);
        if (f == rc_rec) {
            p.pos = rc_raw;
            p.next = rc_next;
            p.lost = rc_lost;
            p.ns = rc_ns;
            p.recording = 1;
            p.stalled = clock_us() - rc_move_us > 200000;
        }
        p.gen = rc_gen;
        p.active = rc_rec ? rc_act : rc_want();
        return ucopy_out(li->mm, li->arg, &p, sizeof p, 1) ? -EFAULT : 0;
    }
    }
    return -ENOTTY;
}

static const struct vfs_node_ops rc_ops = {
    .read = rc_read, .ioctl = rc_ioctl, .poll = rc_vpoll, .close = rc_close, .open_priv = rc_open,
};

/* the device came: its inputs (uac.c ua_probe) */
static void rec_up(struct uac *u)
{
    rc_sel = -1;
    rc_act = u->nrec ? 0 : -1;
    rc_gen++;
    for (int k = 0; k < u->nrec; k++)
        klog(KLOG_INFO, "snd-usb-audio: %s input %d: %s (interface %u, %u ch, %u Hz)", u->d->name, k, u->rec[k].label,
             u->rec[k].a->intf, u->rec[k].a->ch, u->rec[k].rate);
    if (!rc_node) {
        int r = vfs_synth_node_mod(SNDCAP_USB_DEV, S_IFCHR | 0600, (116u << 8) | 206, &rc_ops, 0, self_m);
        if (r) klog(KLOG_WARN, "snd-usb-audio: %s could not be made (%d)", SNDCAP_USB_DEV, r);
        else rc_node = 1;
    }
}

/* the device went, or the module stops */
static void rec_down(struct uac *u)
{
    (void)u;
    rc_stop();
    if (rc_node) {
        vfs_synth_remove(SNDCAP_USB_DEV);
        rc_node = 0;
    }
    if (rc_ring) { kmfree(rc_ring); rc_ring = 0; }
    rc_gen++;
}
