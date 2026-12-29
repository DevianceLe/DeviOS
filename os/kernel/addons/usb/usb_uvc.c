/* usb_uvc.c -- webcams: the USB Video Class driver (uvc.h).
 *
 * Binds to a VideoControl interface (class 0x0E, subclass 1) and claims the
 * VideoStreaming interface its header names.  The descriptors are parsed
 * once (uvc_parse.c); streaming is started and stopped by the Camera app
 * from its task (uvc_start/uvc_stop): PROBE/COMMIT, the smallest
 * alternate setting that carries the payload the camera asked for, the
 * isochronous endpoint (xhci.c usb_iso_*), and the payload assembler,
 * which runs in the USB poller on CPU 0 and fills three frame buffers.
 * Bulk-streaming cameras are not handled (they are logged).
 *
 *
 * Command line: uvc.dump=1 logs the whole configuration descriptor in hex
 * when the camera is found (fw_cfg command lines only: a disk's
 * /etc/devios/cmdline is read after USB is up; the self-test "camera"
 * logs it through uvc_log_config). */
#include "usb.h"
#include "uvc.h"
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "task.h"

#define UVC_MAX_CAMS 4
#define UVC_NTD      480         /* TDs on the ring: 60 ms at one per microframe */

#define UVC_SET_CUR 0x01
#define UVC_GET_CUR 0x81
#define UVC_VS_PROBE  0x0100
#define UVC_VS_COMMIT 0x0200

struct uvc_cam {
    struct usb_dev *d;
    struct uvc_desc desc;
    int gone, holds, probe_len;
    int op;                      /* a start or stop is under way (they block) */
    /* streaming */
    int streaming, frame;
    uint32_t ival, payload, frame_max;
    struct usb_ep *ep;
    int alt;                     /* index into desc.alts */
    struct uvc_asm as;
    uint8_t *fb[3];
    uint32_t fb_cap, flen[3];
    uint64_t fseq[3], seq;
    int fill, ready, busy;
    struct waitq wq;
    uvc_sink_fn sink;            /* takes each good frame at once instead of the three buffers' "newest one" */
    void *sink_ctx;
    uint64_t fps_t0;
    uint32_t fps_n0, fps_x10;
    struct usb_iso_stats iso_last;
    /* a camera without a USB device (d is 0); never set in this source */
    int net;
    char net_name[32];
    uint32_t net_ids;
    uint32_t net_gen;            /* what it wants now (NCR_WANT): each change a new number */
    uint32_t net_seq;            /* the other computer's number of the picture being put together, or the last one */
    uint32_t net_got, net_total; /* its bytes so far, all of them */
    int net_asm, net_first;      /* a picture is being put together in fb[fill]; no picture since the start */
};

static struct uvc_cam *cams[UVC_MAX_CAMS];
/* uvcvideo.c */
static int  ncam_start(struct uvc_cam *c, int frame, uint32_t ival);
static void ncam_stop(struct uvc_cam *c);
static void ncam_free(struct uvc_cam *c);

/* ------------------------------------------------------------ the list */
int uvc_count(void)
{
    int n = 0;
    for (int i = 0; i < UVC_MAX_CAMS; i++) if (cams[i] && !cams[i]->gone) n++;
    return n;
}

struct uvc_cam *uvc_get(int k)
{
    for (int i = 0; i < UVC_MAX_CAMS; i++)
        if (cams[i] && !cams[i]->gone && k-- == 0) return cams[i];
    return 0;
}

void uvc_hold(struct uvc_cam *c) { c->holds++; if (c->d) c->d->busy++; }
void uvc_unhold(struct uvc_cam *c)
{
    c->holds--;
    if (c->d) c->d->busy--;
    else if (c->gone && !c->holds) ncam_free(c);        /* pulled out: its last user lets go */
}
int  uvc_gone(struct uvc_cam *c) { return c->gone; }
const struct uvc_desc *uvc_desc(struct uvc_cam *c) { return &c->desc; }
const char *uvc_name(struct uvc_cam *c) { return c->net ? c->net_name : c->d->product[0] ? c->d->product : "USB camera"; }
const char *uvc_devname(struct uvc_cam *c) { return c->net ? "netcam" : c->d->name; }
int  uvc_streaming(struct uvc_cam *c) { return c->streaming; }
uint32_t uvc_ids(struct uvc_cam *c)
{
    return c->net ? c->net_ids : (uint32_t)get_le16(c->d->dd + 8) << 16 | get_le16(c->d->dd + 10);
}
void uvc_set_sink(struct uvc_cam *c, uvc_sink_fn fn, void *ctx) { c->sink = fn; c->sink_ctx = ctx; }

/* ---------------------------------------------------------------- probe */
static uint32_t fps10(uint32_t ival) { return ival ? 100000000u / ival : 0; }

static void log_desc(struct usb_dev *d, const struct uvc_desc *u)
{
    klog(KLOG_INFO, "uvc: %s camera \"%s\" UVC %x.%02x, interfaces %u+%u, %u formats, %d frame sizes, %d alternate settings",
         d->name, d->product, u->bcd_uvc >> 8, u->bcd_uvc & 0xFF, u->vc_intf, u->vs_intf, u->nformats, u->nframes,
         u->nalts);
    for (int i = 0; i < u->nframes; i++) {
        const struct uvc_frame *f = &u->frames[i];
        char iv[96];
        int k = 0;
        iv[0] = 0;
        if (f->nival)
            for (int j = 0; j < f->nival && k < (int)sizeof iv - 8; j++)
                k += ksnprintf(iv + k, sizeof iv - (size_t)k, "%s%u", j ? " " : "", (fps10(f->ival[j]) + 5) / 10);
        else
            ksnprintf(iv, sizeof iv, "%u..%u", (fps10(f->ival[1]) + 5) / 10, (fps10(f->ival[0]) + 5) / 10);
        klog(KLOG_INFO, "uvc: %s frame %d: %s %ux%u (format %u frame %u) default %u.%u fps, fps [%s], max %u bytes",
             d->name, i, uvc_kind_name(f->kind), f->w, f->h, f->fmt_index, f->frame_index, fps10(f->def_ival) / 10,
             fps10(f->def_ival) % 10, iv, f->max_size);
    }
    for (int i = 0; i < u->nalts; i++) {
        const struct uvc_alt *a = &u->alts[i];
        uint32_t us = d->speed >= USB_SPEED_HS ? 125u << (a->interval ? a->interval - 1 : 0) : 1000u << (a->interval ? a->interval - 1 : 0);
        klog(KLOG_INFO, "uvc: %s alt %u: ep %02x wMaxPacketSize %04x = %u bytes per %u us", d->name, a->alt, a->ep,
             a->wmax, a->bytes, us);
    }
}

static void dump_config(struct usb_dev *d)
{
    klog(KLOG_INFO, "uvc: %s configuration descriptor, %d bytes (vendor %04x product %04x):", d->name, d->config_len,
         get_le16(d->dd + 8), get_le16(d->dd + 10));
    char l[100];
    for (int off = 0; off < d->config_len; off += 32) {
        int k = 0;
        for (int j = off; j < off + 32 && j < d->config_len; j++)
            k += ksnprintf(l + k, sizeof l - (size_t)k, "%02x", d->config[j]);
        klog(KLOG_INFO, "uvc: %s config %03x: %s", d->name, off, l);
    }
}

void uvc_log_config(struct uvc_cam *c)
{
    if (c->net) return;                     /* no descriptors: the sizes came over the network */
    dump_config(c->d);
    log_desc(c->d, &c->desc);
}

static struct uvc_cam *cam_of(struct usb_dev *d)
{
    for (int i = 0; i < UVC_MAX_CAMS; i++) if (cams[i] && cams[i]->d == d) return cams[i];
    return 0;
}

static int uvc_probe(struct usb_dev *d, struct usb_intf *in)
{
    if (in->cls != 0x0E) return -ENODEV;
    if (in->sub == 2) {                     /* the streaming interface: ours when our camera names it */
        struct uvc_cam *c = cam_of(d);
        return c && c->desc.vs_intf == in->num ? 0 : -ENODEV;
    }
    if (in->sub != 1) return -ENODEV;
    if (kcmdline_has("uvc.dump")) dump_config(d);
    struct uvc_cam *c = kzalloc(sizeof *c);
    if (!c) return -ENOMEM;
    if (uvc_parse_config(d->config, d->config_len, in->num, &c->desc)) {
        int bulk = 0;
        for (int i = 0; i + 7 <= d->config_len && d->config[i] >= 2; i += d->config[i])
            if (d->config[i + 1] == USB_DT_ENDPOINT && (d->config[i + 3] & 3) == 2) bulk = 1;
        klog(KLOG_WARN, "uvc: %s video interface %u: no isochronous MJPEG or YUY2 stream%s: not used", d->name, in->num,
             bulk ? " (it streams over bulk)" : "");
        kmfree(c);
        return -ENODEV;
    }
    int slot = -1;
    for (int i = 0; i < UVC_MAX_CAMS; i++) if (!cams[i]) { slot = i; break; }
    if (slot < 0) { kmfree(c); return -ENOSPC; }
    c->d = d;
    c->probe_len = uvc_probe_len(c->desc.bcd_uvc);
    c->frame = -1;
    c->fill = 0;
    c->ready = c->busy = -1;
    cams[slot] = c;
    in->priv = c;
    log_desc(d, &c->desc);
    uvc_v4l2_init();                        /* /dev/video<k> for programs */
    return 0;
}

static void uvc_detach(struct usb_dev *d, struct usb_intf *in)
{
    (void)d;
    struct uvc_cam *c = in->priv;
    if (!c) return;
    c->gone = 1;
    klog(KLOG_INFO, "uvc: %s camera unplugged%s", d->name, c->streaming ? " while streaming" : "");
    waitq_wake_all(&c->wq);
}

static void uvc_release(struct usb_dev *d, struct usb_intf *in)
{
    (void)d;
    struct uvc_cam *c = in->priv;
    if (!c) return;
    in->priv = 0;
    if (c->ep && c->ep->iso) usb_iso_free(c->ep);
    for (int i = 0; i < 3; i++) kmfree(c->fb[i]);
    for (int i = 0; i < UVC_MAX_CAMS; i++) if (cams[i] == c) cams[i] = 0;
    kmfree(c);
}

const struct usb_driver usb_uvc_driver = { "uvcvideo", uvc_probe, uvc_detach, uvc_release, 0 };

/* -------------------------------------------------------------- frames */
static void deliver(void *ctx, uint32_t len)
{
    struct uvc_cam *c = ctx;
    int f = c->fill, old = c->ready, nf = old;
    c->flen[f] = len;
    c->fseq[f] = ++c->seq;
    if (c->sink) {                          /* it copies the frame: the same buffer takes the next one */
        c->sink(c->sink_ctx, c->fb[f], len, c->as.frames_ok + c->as.frames_bad - 1);
        waitq_wake_all(&c->wq);
        return;
    }
    c->ready = f;
    if (nf < 0)
        for (nf = 0; nf < 3; nf++) if (nf != c->ready && nf != c->busy) break;
    c->fill = nf;
    c->as.buf = c->fb[nf];
    waitq_wake_all(&c->wq);
}

static void iso_cb(void *ctx, uint8_t *buf, uint32_t len, int status)
{
    struct uvc_cam *c = ctx;
    uvc_asm_packet(&c->as, buf, len, status);
}

int uvc_get_frame(struct uvc_cam *c, const uint8_t **data, uint32_t *len, uint64_t *seq)
{
    if (c->ready < 0 || c->fseq[c->ready] <= *seq) return 0;
    c->busy = c->ready;
    c->ready = -1;
    *data = c->fb[c->busy];
    *len = c->flen[c->busy];
    *seq = c->fseq[c->busy];
    return 1;
}

void uvc_put_frame(struct uvc_cam *c) { c->busy = -1; }
/* a complete frame newer than seq is ready; takes nothing */
int uvc_frame_ready(struct uvc_cam *c, uint64_t seq) { return c->ready >= 0 && c->fseq[c->ready] > seq; }

struct wait_arg { struct uvc_cam *c; uint64_t seq; };
static int frame_or_end(void *arg)
{
    struct wait_arg *w = arg;
    struct uvc_cam *c = w->c;
    return c->gone || !c->streaming || (c->ready >= 0 && c->fseq[c->ready] > w->seq);
}

int uvc_wait_frame(struct uvc_cam *c, uint64_t seq, uint32_t ms)
{
    struct wait_arg w = { c, seq };
    if (frame_or_end(&w)) return 0;
    return task_wait_until(frame_or_end, &w, ms);
}

void uvc_get_stats(struct uvc_cam *c, struct uvc_stats *st)
{
    memset(st, 0, sizeof *st);
    uint64_t now = clock_ms();
    if (!c->streaming) { c->fps_t0 = now; c->fps_n0 = c->as.frames_ok; c->fps_x10 = 0; }
    else if (now - c->fps_t0 >= 1000) {
        c->fps_x10 = (uint32_t)((uint64_t)(c->as.frames_ok - c->fps_n0) * 10000u / (now - c->fps_t0));
        c->fps_t0 = now;
        c->fps_n0 = c->as.frames_ok;
    }
    st->streaming = c->streaming;
    st->frame = c->frame;
    st->alt = c->streaming ? c->desc.alts[c->alt].alt : 0;
    st->payload = c->payload;
    st->alt_bytes = c->streaming ? c->desc.alts[c->alt].bytes : 0;
    st->frame_max = c->frame_max;
    st->fps_x10 = c->fps_x10;
    st->frames_ok = c->as.frames_ok;
    st->frames_bad = c->as.frames_bad;
    st->last_len = c->ready >= 0 ? c->flen[c->ready] : 0;
    st->packets = c->as.packets;
    st->lost = c->as.lost;
    st->hdr_err = c->as.hdr_err;
    st->err_bit = c->as.err_bit;
    st->overflow = c->as.overflow;
    st->bytes = c->as.bytes;
    struct usb_iso_stats is = c->iso_last;
    if (c->streaming && c->ep) usb_iso_get_stats(c->ep, &is);
    st->iso_missed = is.missed;
    st->iso_errors = is.errors;
    st->iso_overrun = is.overrun;
}

/* ------------------------------------------------------- start and stop */
static int vs_ctrl(struct uvc_cam *c, uint8_t req, uint16_t sel, uint8_t *buf)
{
    uint8_t rt = req & 0x80 ? 0xA1 : 0x21;
    return usb_control(c->d, rt, req, sel, c->desc.vs_intf, buf, (uint16_t)c->probe_len, 1000);
}

static int set_alt(struct uvc_cam *c, int alt)
{
    int r = usb_control(c->d, 0x01, USB_REQ_SET_INTERFACE, (uint16_t)alt, c->desc.vs_intf, 0, 0, 1000);
    return r < 0 ? r : 0;
}

static void op_lock(struct uvc_cam *c)
{
    while (c->op) task_sleep_ms(5);
    c->op = 1;
}

static int start_locked(struct uvc_cam *c, int frame, uint32_t ival);
static void stop_locked(struct uvc_cam *c);

int uvc_start(struct uvc_cam *c, int frame, uint32_t ival)
{
    if (c->net) return ncam_start(c, frame, ival);
    if (task_in_main()) return -EAGAIN;
    op_lock(c);
    int r = start_locked(c, frame, ival);
    c->op = 0;
    return r;
}

void uvc_stop(struct uvc_cam *c)
{
    if (c->net) { ncam_stop(c); return; }
    if (task_in_main()) {
        if (c->streaming && !c->gone)
            klog(KLOG_WARN, "uvc: %s uvc_stop called on task 0: ignored (the stream keeps running)", c->d->name);
        return;
    }
    op_lock(c);
    stop_locked(c);
    c->op = 0;
}

static int start_locked(struct uvc_cam *c, int frame, uint32_t ival)
{
    struct usb_dev *d = c->d;
    if (c->gone) return -ENODEV;
    if (frame < 0 || frame >= c->desc.nframes) return -EINVAL;
    if (c->streaming) stop_locked(c);
    const struct uvc_frame *f = &c->desc.frames[frame];
    if (!ival) ival = f->def_ival;
    uint8_t pr[48];
    memset(pr, 0, sizeof pr);
    put_le16(pr, 1);                             /* bmHint: keep dwFrameInterval */
    pr[2] = f->fmt_index;
    pr[3] = f->frame_index;
    put_le32(pr + 4, ival);
    d->busy++;
    int r = vs_ctrl(c, UVC_SET_CUR, UVC_VS_PROBE, pr);
    if (r >= 0) r = vs_ctrl(c, UVC_GET_CUR, UVC_VS_PROBE, pr);
    if (r >= 0 && r < 26) r = -EIO;
    if (r < 0) {
        klog(KLOG_WARN, "uvc: %s probe %s %ux%u failed: %s", d->name, uvc_kind_name(f->kind), f->w, f->h, kstrerror(r));
        d->busy--;
        return r;
    }
    if (pr[2] != f->fmt_index || pr[3] != f->frame_index)
        klog(KLOG_WARN, "uvc: %s probe: asked for format %u frame %u, the camera offers %u/%u", d->name, f->fmt_index,
             f->frame_index, pr[2], pr[3]);
    r = vs_ctrl(c, UVC_SET_CUR, UVC_VS_COMMIT, pr);
    if (r < 0) {
        klog(KLOG_WARN, "uvc: %s commit failed: %s", d->name, kstrerror(r));
        d->busy--;
        return r;
    }
    c->payload = get_le32(pr + 22);
    c->ival = get_le32(pr + 4) ? get_le32(pr + 4) : ival;
    uint32_t fmax = get_le32(pr + 18), need = (uint32_t)f->w * f->h * 2;
    if (!fmax) fmax = f->max_size;
    if (fmax < need && f->kind == UVC_KIND_YUY2) fmax = need;
    if (!fmax || fmax > 64u << 20) fmax = need;
    c->frame_max = fmax;
    /* three frame buffers */
    if (c->fb_cap < fmax) {
        for (int i = 0; i < 3; i++) { kmfree(c->fb[i]); c->fb[i] = 0; }
        c->fb_cap = 0;
        for (int i = 0; i < 3; i++) {
            c->fb[i] = kmalloc(fmax);
            if (!c->fb[i]) { for (int k = 0; k < 3; k++) { kmfree(c->fb[k]); c->fb[k] = 0; } d->busy--; return -ENOMEM; }
        }
        c->fb_cap = fmax;
    }
    memset(&c->as, 0, sizeof c->as);
    c->fill = 0;
    c->ready = c->busy = -1;
    c->as.buf = c->fb[0];
    c->as.cap = c->fb_cap;
    c->as.kind = f->kind;
    c->as.expect = f->kind == UVC_KIND_YUY2 ? need : 0;
    c->as.done = deliver;
    c->as.ctx = c;
    uvc_asm_reset(&c->as);
    memset(&c->iso_last, 0, sizeof c->iso_last);
    /* the endpoint of the smallest alternate setting that carries the payload */
    int ai = uvc_pick_alt(&c->desc, c->payload);
    const struct uvc_alt *a = &c->desc.alts[ai];
    int dci = (a->ep & 15) * 2 + 1;
    struct usb_ep *ep = &d->ep[dci];
    if (ep->iso) usb_iso_free(ep);
    ep->addr = a->ep;
    ep->type = 1;
    ep->dci = (uint8_t)dci;
    ep->mps = a->wmax & 0x7FF;
    ep->burst = d->speed == USB_SPEED_HS ? (uint8_t)((a->wmax >> 11) & 3) : 0;
    if (d->speed >= USB_SPEED_HS) ep->interval = (uint8_t)(a->interval ? (a->interval > 16 ? 15 : a->interval - 1) : 0);
    else ep->interval = (uint8_t)(a->interval + 2);
    ep->esit = (uint16_t)(ep->mps * (ep->burst + 1u));
    ep->halted = 0;
    r = usb_iso_alloc(ep, UVC_NTD);
    if (!r) {
        r = xhci_configure_ep(d, 0, 1u << dci);
        if (r) klog(KLOG_WARN, "uvc: %s alt %u (%u bytes per interval): the controller refused the endpoint", d->name,
                    a->alt, a->bytes);
    }
    if (!r) r = set_alt(c, a->alt);
    if (!r) {
        c->ep = ep;
        c->alt = ai;
        c->frame = frame;
        c->streaming = 1;
        c->fps_t0 = clock_ms();                  /* the camera's fps: frames per whole second from here */
        c->fps_n0 = 0;
        c->fps_x10 = 0;
        r = usb_iso_start(ep, iso_cb, c);
        if (r) c->streaming = 0;
    }
    if (r) {
        klog(KLOG_WARN, "uvc: %s could not start %s %ux%u: %s", d->name, uvc_kind_name(f->kind), f->w, f->h, kstrerror(r));
        if (ep->iso) {
            if (!c->gone) xhci_configure_ep(d, 1u << dci, 0);
            usb_iso_free(ep);
        }
        set_alt(c, 0);
        c->ep = 0;
        d->busy--;
        return r;
    }
    klog(KLOG_INFO, "uvc: %s streaming %s %ux%u at %u.%u fps, alt %u (%u bytes per interval, the camera asked for %u), "
         "frames up to %u bytes", d->name, uvc_kind_name(f->kind), f->w, f->h, fps10(c->ival) / 10, fps10(c->ival) % 10,
         a->alt, a->bytes, c->payload, fmax);
    d->busy--;
    return 0;
}

static void stop_locked(struct uvc_cam *c)
{
    struct usb_dev *d = c->d;
    if (!c->streaming) return;
    c->streaming = 0;
    struct usb_ep *ep = c->ep;
    c->ep = 0;
    if (!ep) return;
    usb_iso_get_stats(ep, &c->iso_last);
    d->busy++;
    int r = 0;
    if (!c->gone) {
        usb_iso_stop(ep);
        r = xhci_configure_ep(d, 1u << ep->dci, 0);
        if (!r) r = set_alt(c, 0);
    }
    usb_iso_free(ep);
    waitq_wake_all(&c->wq);
    klog(KLOG_INFO, "uvc: %s stopped (alt 0%s): %u frames, %u bad, %u packets lost, %u missed, %u errors, %u overruns",
         d->name, r ? ", not confirmed" : "", c->as.frames_ok, c->as.frames_bad, c->as.lost, c->iso_last.missed,
         c->iso_last.errors, c->iso_last.overrun);
    d->busy--;
}
