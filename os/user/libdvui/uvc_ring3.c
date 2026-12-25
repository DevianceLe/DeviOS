/* uvc_ring3.c -- uvc.h's camera calls for ring-3 programs, over the
 * kernel's /dev/video<k> (kernel/addons/usb/uvc_v4l2.c, the V4L2 read I/O), so the Camera
 * (user/camera/camera.c) builds as the program dv-camera almost unchanged.
 *
 * What maps to what: uvc_count opens /dev/video0..3 (a node whose camera was
 * unplugged answers ENODEV) and keeps each open one; the frame list comes from
 * ENUM_FMT, ENUM_FRAMESIZES and ENUM_FRAMEINTERVALS in the order the kernel
 * lists them (by format, repeated sizes once); uvc_start is S_FMT (+ S_PARM)
 * and STREAMON; uvc_get_frame is one non-blocking read() of a whole frame into
 * this file's buffer; uvc_wait_frame is poll().  The statistics are counted
 * here (frames, bytes, fps); the USB-level ones stay 0 (the kernel logs them).
 * usb_init_done and usb_dev_count answer for the camera as far as a program
 * can tell. */
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "uvc.h"
#include "dvsys.h"
#include "clock.h"
#include "debug.h"

#define NCAM 4
#define PIX_MJPEG 0x47504A4Du
#define PIX_YUYV  0x56595559u
#define VIDIOC(dir, nr, size) ((uint32_t)(dir) << 30 | (uint32_t)(size) << 16 | (uint32_t)'V' << 8 | (uint32_t)(nr))
#define VIDIOC_QUERYCAP            VIDIOC(2, 0, 104)
#define VIDIOC_ENUM_FMT            VIDIOC(3, 2, 64)
#define VIDIOC_S_FMT               VIDIOC(3, 5, 208)
#define VIDIOC_STREAMON            VIDIOC(1, 18, 4)
#define VIDIOC_STREAMOFF           VIDIOC(1, 19, 4)
#define VIDIOC_S_PARM              VIDIOC(3, 22, 204)
#define VIDIOC_ENUM_FRAMESIZES     VIDIOC(3, 74, 44)
#define VIDIOC_ENUM_FRAMEINTERVALS VIDIOC(3, 75, 52)

struct uvc_cam {
    int k, fd, holds, gone, streaming, frame;
    struct uvc_desc desc;
    char name[32], dev[32];
    uint8_t *buf;
    size_t cap;
    uint64_t seq;
    uint32_t frames_ok, last_len, fps_x10, fps_n0;
    uint64_t bytes, fps_t0;
};
static struct uvc_cam cams[NCAM];

static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static uint32_t get32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static int xioctl(struct uvc_cam *c, uint32_t req, void *arg)
{
    long r = dv_syscall(16, c->fd, (long)req, (long)arg, 0, 0, 0);
    if (r == -ENODEV) c->gone = 1;
    return (int)r;
}

static void load_desc(struct uvc_cam *c)
{
    struct uvc_desc *d = &c->desc;
    memset(d, 0, sizeof *d);
    for (uint32_t fi = 0; fi < 8; fi++) {
        uint8_t f[64];
        memset(f, 0, sizeof f);
        put32(f, fi);
        put32(f + 4, 1);
        if (xioctl(c, VIDIOC_ENUM_FMT, f)) break;
        uint32_t pix = get32(f + 44);
        int kind = pix == PIX_MJPEG ? UVC_KIND_MJPEG : pix == PIX_YUYV ? UVC_KIND_YUY2 : 0;
        if (!kind) continue;
        d->nformats++;
        for (uint32_t si = 0; d->nframes < UVC_MAX_FRAMES; si++) {
            uint8_t s[44];
            memset(s, 0, sizeof s);
            put32(s, si);
            put32(s + 4, pix);
            if (xioctl(c, VIDIOC_ENUM_FRAMESIZES, s) || get32(s + 8) != 1) break;
            struct uvc_frame *fr = &d->frames[d->nframes++];
            fr->fmt_index = (uint8_t)(fi + 1);
            fr->frame_index = (uint8_t)(si + 1);
            fr->kind = (uint8_t)kind;
            fr->w = (uint16_t)get32(s + 12);
            fr->h = (uint16_t)get32(s + 16);
            fr->max_size = (uint32_t)fr->w * fr->h * 2;
            for (uint32_t ii = 0; ii < UVC_MAX_IVALS; ii++) {
                uint8_t v[52];
                memset(v, 0, sizeof v);
                put32(v, ii);
                put32(v + 4, pix);
                put32(v + 8, fr->w);
                put32(v + 12, fr->h);
                if (xioctl(c, VIDIOC_ENUM_FRAMEINTERVALS, v) || get32(v + 16) != 1) break;
                uint32_t num = get32(v + 20), den = get32(v + 24);
                if (!den) break;
                uint32_t iv = (uint32_t)((uint64_t)num * 10000000u / den);
                fr->ival[fr->nival++] = iv;
                if (!fr->def_ival || iv < fr->def_ival) fr->def_ival = iv;     /* the fastest, as cameras default */
            }
            if (!fr->def_ival) fr->def_ival = 333333;
        }
    }
}

static int cam_open(struct uvc_cam *c, int k)
{
    char path[24];
    ksnprintf(path, sizeof path, "/dev/video%d", k);
    int fd = dv_open(path, DV_O_NONBLOCK | DV_O_CLOEXEC, 0);
    if (fd < 0) return fd;
    memset(c, 0, sizeof *c);
    c->k = k;
    c->fd = fd;
    c->frame = -1;
    uint8_t q[104];
    memset(q, 0, sizeof q);
    if (!xioctl(c, VIDIOC_QUERYCAP, q)) {
        q[47] = 0;
        q[79] = 0;
        strlcpy(c->name, (const char *)q + 16, sizeof c->name);
        strlcpy(c->dev, !strncmp((const char *)q + 48, "usb-", 4) ? (const char *)q + 52 : (const char *)q + 48,
                sizeof c->dev);
    }
    if (!c->name[0]) strlcpy(c->name, "USB camera", sizeof c->name);
    load_desc(c);
    return 0;
}

static void cam_close(struct uvc_cam *c)
{
    if (c->fd > 0) dv_close(c->fd);
    kmfree(c->buf);
    memset(c, 0, sizeof *c);
}

int uvc_count(void)
{
    int n = 0;
    for (int k = 0; k < NCAM; k++) {
        struct uvc_cam *c = &cams[k];
        if (c->fd > 0 && c->gone && !c->holds) cam_close(c);
        if (c->fd <= 0 && cam_open(c, k)) continue;
        if (!c->gone) n++;
    }
    return n;
}

struct uvc_cam *uvc_get(int i)
{
    for (int k = 0; k < NCAM; k++)
        if (cams[k].fd > 0 && !cams[k].gone && i-- == 0) return &cams[k];
    return 0;
}

void uvc_hold(struct uvc_cam *c) { c->holds++; }
void uvc_unhold(struct uvc_cam *c)
{
    if (--c->holds <= 0) cam_close(c);              /* the device file closes: the kernel stops the stream */
}
int uvc_gone(struct uvc_cam *c) { return c->gone; }
const struct uvc_desc *uvc_desc(struct uvc_cam *c) { return &c->desc; }
const char *uvc_name(struct uvc_cam *c) { return c->name; }
const char *uvc_devname(struct uvc_cam *c) { return c->dev; }
int uvc_streaming(struct uvc_cam *c) { return c->streaming && !c->gone; }

int uvc_start(struct uvc_cam *c, int frame, uint32_t ival)
{
    if (c->gone) return -ENODEV;
    if (frame < 0 || frame >= c->desc.nframes) return -EINVAL;
    const struct uvc_frame *fr = &c->desc.frames[frame];
    uint8_t f[208];
    memset(f, 0, sizeof f);
    put32(f, 1);
    put32(f + 8, fr->w);
    put32(f + 12, fr->h);
    put32(f + 16, fr->kind == UVC_KIND_MJPEG ? PIX_MJPEG : PIX_YUYV);
    int r = xioctl(c, VIDIOC_S_FMT, f);
    if (r) return r;
    size_t need = get32(f + 28);
    if (need < (size_t)fr->w * fr->h * 2) need = (size_t)fr->w * fr->h * 2;
    if (c->cap < need) {
        kmfree(c->buf);
        c->buf = kmalloc(need);
        c->cap = c->buf ? need : 0;
        if (!c->buf) return -ENOMEM;
    }
    if (ival) {
        uint8_t p[204];
        memset(p, 0, sizeof p);
        put32(p, 1);
        put32(p + 12, ival);
        put32(p + 16, 10000000);
        xioctl(c, VIDIOC_S_PARM, p);
    }
    int type = 1;                                   /* V4L2_BUF_TYPE_VIDEO_CAPTURE */
    r = xioctl(c, VIDIOC_STREAMON, &type);
    if (r) return r;
    c->streaming = 1;
    c->frame = frame;
    c->seq = 0;
    c->fps_t0 = clock_ms();
    c->fps_n0 = c->frames_ok;
    c->fps_x10 = 0;
    return 0;
}

void uvc_stop(struct uvc_cam *c)
{
    if (!c->streaming) return;
    int type = 1;
    if (!c->gone) xioctl(c, VIDIOC_STREAMOFF, &type);
    c->streaming = 0;
}

int uvc_get_frame(struct uvc_cam *c, const uint8_t **data, uint32_t *len, uint64_t *seq)
{
    if (!c->streaming || c->gone || !c->buf) return 0;
    long n = dv_read(c->fd, c->buf, c->cap);
    if (n <= 0) {
        if (n == -ENODEV) c->gone = 1;
        else if (n != -EAGAIN && n != -EINTR) c->streaming = 0;      /* the kernel stopped it (EIO) */
        return 0;
    }
    *data = c->buf;
    *len = (uint32_t)n;
    *seq = ++c->seq;
    c->frames_ok++;
    c->last_len = (uint32_t)n;
    c->bytes += (uint64_t)n;
    uint64_t now = clock_ms();
    if (now - c->fps_t0 >= 1000) {
        c->fps_x10 = (uint32_t)((uint64_t)(c->frames_ok - c->fps_n0) * 10000u / (now - c->fps_t0));
        c->fps_t0 = now;
        c->fps_n0 = c->frames_ok;
    }
    return 1;
}

void uvc_put_frame(struct uvc_cam *c) { (void)c; }

int uvc_frame_ready(struct uvc_cam *c, uint64_t seq)
{
    (void)seq;
    struct dv_pollfd p = { c->fd, DV_POLLIN, 0 };
    return dv_poll(&p, 1, 0) > 0 && (p.revents & DV_POLLIN);
}

int uvc_wait_frame(struct uvc_cam *c, uint64_t seq, uint32_t ms)
{
    (void)seq;
    struct dv_pollfd p = { c->fd, DV_POLLIN, 0 };
    int r = dv_poll(&p, 1, (int)ms);
    if (r > 0 && (p.revents & (DV_POLLHUP | DV_POLLERR))) c->gone = 1;
    return r > 0 ? 0 : -ETIMEDOUT;
}

void uvc_get_stats(struct uvc_cam *c, struct uvc_stats *st)
{
    memset(st, 0, sizeof *st);
    st->streaming = uvc_streaming(c);
    st->frame = c->streaming ? c->frame : -1;
    st->fps_x10 = c->fps_x10;
    st->frames_ok = c->frames_ok;
    st->last_len = c->last_len;
    st->bytes = c->bytes;
}

void uvc_log_config(struct uvc_cam *c)
{
    const struct uvc_desc *d = &c->desc;
    klog(KLOG_INFO, "uvc: /dev/video%d \"%s\" (%s): %d frame sizes", c->k, c->name, c->dev, d->nframes);
    for (int i = 0; i < d->nframes; i++)
        klog(KLOG_INFO, "uvc:   %d: %ux%u %s, %u intervals, fastest %u.%u fps", i, d->frames[i].w, d->frames[i].h,
             uvc_kind_name(d->frames[i].kind), d->frames[i].nival, 100000000u / d->frames[i].def_ival / 10,
             100000000u / d->frames[i].def_ival % 10);
}

/* usb.h, as a program sees it: the kernel has set the ports up by the time a program runs */
int usb_init_done(void) { return 1; }
int usb_dev_count(void) { return -1; }
