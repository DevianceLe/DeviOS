/* uvc_v4l2.c -- the webcams for ring-3 programs, /dev/video0..3, with
 * the Linux V4L2 interface (linux/videodev2.h numbers and layouts, x86-64):
 * DeviOS's own Camera (dv-camera on libdvui) and Linux programs (Chromium and
 * what is built on it, Firefox) use the cameras usb_uvc.c drives.
 * docs/toolkit.md section 8.
 *
 * TWO WAYS TO GET FRAMES.
 *  read()  each call returns the next whole frame (MJPEG as the camera sent
 *          it, YUYV as is), truncated to the buffer given; it blocks until a
 *          frame newer than the last one this file handed out is ready
 *          (EAGAIN with O_NONBLOCK).  The first read() or STREAMON starts the
 *          camera; STREAMOFF stops it while the file stays open (a DeviOS
 *          extension: on Linux STREAMON needs buffers).
 *  mmap REQBUFS makes up to VBUF_MAX buffers, the program maps
 *          each (QUERYBUF says where), QBUF gives it to the driver, STREAMON
 *          starts the camera, DQBUF takes the oldest filled one (blocks, or
 *          EAGAIN with O_NONBLOCK; poll() says POLLIN when there is one).
 *          Each good frame goes into the buffer queued first, as it is
 *          complete (v_frame, from the USB poller); with no buffer queued it
 *          is dropped, which the sequence numbers show.
 *
 * THE BUFFERS' PAGES are frames of the programs' pool (pm_alloc) that count
 * their users: this file holds one reference, every mapping its own
 * (mm_insert_pages).  So REQBUFS, the last close, an unplugged camera or
 * another version of this add-on only drop the driver's reference: what a
 * program still has mapped stays its memory until it lets go, and is freed then.
 *
 * WHO MAY.  Any program may open a camera and ask about it.  The first file
 * that chooses a format, asks for buffers or reads has the camera; others get
 * EBUSY for these calls until it closes the file, gives its buffers back
 * (REQBUFS 0) or, without buffers, stops (STREAMOFF).
 *
 * linux_fs.c copies an ioctl's argument in and out by the size its number
 * encodes (type 'V'); what an argument points at (the lists of the extended
 * controls) is not read: there are no controls here, so those calls say EINVAL.
 *
 * Node k is the k-th camera attached now (uvc_get(k)); open fails ENODEV
 * when there is none, and every call on a file whose camera was pulled out
 * says ENODEV, poll() POLLERR | POLLHUP.
 *
 * Everything here runs with the kernel lock (task.h): only the calls that
 * sleep (uvc_start, uvc_stop, the waits) let others in.
 *
 * Markers: "uvc: video<k> stream <W>x<H> <fmt> <fps> fps, program <pid>",
 * "uvc: video<k> stop (<why>), program <pid>".  The log says no more than that
 * about who uses the camera. */
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "vfs.h"
#include "uvc.h"
#include "task.h"
#include "proc.h"
#include "uproc.h"
#include "clock.h"
#include "debug.h"
#ifdef MODULE
#include "module.h"
static struct module *uvc_self;       /* the uvcvideo module (uvcvideo.c): open files hold it */
#endif

#define VDEV_MAX  4
#define VBUF_MAX  32                  /* V4L2's VIDEO_MAX_FRAME */
#define VBUF_BYTES (64u << 20)        /* one file's buffers together */

#define V4L2_CAP_VIDEO_CAPTURE 0x00000001u
#define V4L2_CAP_EXT_PIX       0x00200000u
#define V4L2_CAP_READWRITE     0x01000000u
#define V4L2_CAP_STREAMING     0x04000000u
#define V4L2_CAP_DEVICE_CAPS   0x80000000u
#define V4L2_BUF_TYPE_CAPTURE  1u
#define V4L2_FIELD_NONE        1u
#define V4L2_COLORSPACE_SRGB   8u
#define V4L2_FMT_FLAG_COMPRESSED 1u
#define V4L2_CAP_TIMEPERFRAME  0x1000u
#define V4L2_MEMORY_MMAP       1u
#define V4L2_BUF_CAPS          0x11u  /* REQBUFS: MMAP; buffers still mapped may be given back (ORPHANED_BUFS) */
#define V4L2_BUF_FLAG_MAPPED   0x0001u
#define V4L2_BUF_FLAG_QUEUED   0x0002u
#define V4L2_BUF_FLAG_DONE     0x0004u
#define V4L2_BUF_FLAG_MONOTONIC 0x2000u
#define PIX_MJPEG 0x47504A4Du         /* 'MJPG' */
#define PIX_YUYV  0x56595559u         /* 'YUYV' */

#define VIDIOC(dir, nr, size) ((uint32_t)(dir) << 30 | (uint32_t)(size) << 16 | (uint32_t)'V' << 8 | (uint32_t)(nr))
#define IOC_R  2u
#define IOC_W  1u
#define IOC_RW 3u
#define VIDIOC_QUERYCAP            VIDIOC(IOC_R, 0, 104)
#define VIDIOC_ENUM_FMT            VIDIOC(IOC_RW, 2, 64)
#define VIDIOC_G_FMT               VIDIOC(IOC_RW, 4, 208)
#define VIDIOC_S_FMT               VIDIOC(IOC_RW, 5, 208)
#define VIDIOC_REQBUFS             VIDIOC(IOC_RW, 8, 20)
#define VIDIOC_QUERYBUF            VIDIOC(IOC_RW, 9, 88)
#define VIDIOC_QBUF                VIDIOC(IOC_RW, 15, 88)
#define VIDIOC_DQBUF               VIDIOC(IOC_RW, 17, 88)
#define VIDIOC_STREAMON            VIDIOC(IOC_W, 18, 4)
#define VIDIOC_STREAMOFF           VIDIOC(IOC_W, 19, 4)
#define VIDIOC_G_PARM              VIDIOC(IOC_RW, 21, 204)
#define VIDIOC_S_PARM              VIDIOC(IOC_RW, 22, 204)
#define VIDIOC_ENUMINPUT           VIDIOC(IOC_RW, 26, 80)
#define VIDIOC_G_CTRL              VIDIOC(IOC_RW, 27, 8)
#define VIDIOC_S_CTRL              VIDIOC(IOC_RW, 28, 8)
#define VIDIOC_QUERYCTRL           VIDIOC(IOC_RW, 36, 68)
#define VIDIOC_QUERYMENU           VIDIOC(IOC_RW, 37, 44)
#define VIDIOC_G_INPUT             VIDIOC(IOC_R, 38, 4)
#define VIDIOC_S_INPUT             VIDIOC(IOC_RW, 39, 4)
#define VIDIOC_TRY_FMT             VIDIOC(IOC_RW, 64, 208)
#define VIDIOC_G_PRIORITY          VIDIOC(IOC_R, 67, 4)
#define VIDIOC_S_PRIORITY          VIDIOC(IOC_W, 68, 4)
#define VIDIOC_G_EXT_CTRLS         VIDIOC(IOC_RW, 71, 32)
#define VIDIOC_S_EXT_CTRLS         VIDIOC(IOC_RW, 72, 32)
#define VIDIOC_TRY_EXT_CTRLS       VIDIOC(IOC_RW, 73, 32)
#define VIDIOC_ENUM_FRAMESIZES     VIDIOC(IOC_RW, 74, 44)
#define VIDIOC_ENUM_FRAMEINTERVALS VIDIOC(IOC_RW, 75, 52)
#define VIDIOC_DQEVENT             VIDIOC(IOC_R, 89, 136)
#define VIDIOC_SUBSCRIBE_EVENT     VIDIOC(IOC_W, 90, 32)
#define VIDIOC_UNSUBSCRIBE_EVENT   VIDIOC(IOC_W, 91, 32)
#define VIDIOC_QUERY_EXT_CTRL      VIDIOC(IOC_RW, 103, 232)

enum { VB_PROGRAM, VB_QUEUED, VB_FULL };      /* whose a buffer is: the program's, waiting for a frame, holding one */
struct vbuf {
    uint64_t *pa;               /* its pages */
    int state;
    uint32_t used, seq;         /* the frame's bytes and number */
    uint64_t us;                /* when it was complete, clock_us (CLOCK_MONOTONIC) */
    uint64_t order;             /* queued, or filled, before those with a higher one */
};

struct vdev;
struct vfh {                    /* one open file */
    struct vdev *v;
    struct uvc_cam *cam;        /* held while open */
    int nonblock, fd;           /* O_NONBLOCK at the open; the file's number when v_nonblock last looked */
    int inside, closed;         /* calls in progress; 1: closing, 2: closed, the last call frees it */
    int op;                     /* a start or stop is under way (they sleep) */
    int started, pid;           /* this file runs the camera; for that program */
    int streaming;              /* ... into the buffers */
    uint64_t seen;              /* read(): the last frame handed out */
    uint32_t nbuf, blen;        /* the buffers, their length */
    struct vbuf *buf;
    uint64_t order;
};

struct vdev {
    int k, opens;               /* files open on cam */
    struct uvc_cam *cam;        /* the camera those files are for */
    int frame;                  /* index into the camera's desc.frames: the format S_FMT chose */
    uint32_t ival;              /* 100 ns units; 0 = the frame's default */
    struct vfh *user;           /* the file that has the camera (WHO MAY) */
};
static struct vdev vdevs[VDEV_MAX];

static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static uint32_t get32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint32_t pix_of(int kind) { return kind == UVC_KIND_MJPEG ? PIX_MJPEG : PIX_YUYV; }

/* ------------------------------------------------------------ formats */
/* the formats in descriptor order: the n-th distinct kind */
static int nth_kind(const struct uvc_desc *d, uint32_t n)
{
    int seen[3] = { 0, 0, 0 };
    uint32_t k = 0;
    for (int i = 0; i < d->nframes; i++) {
        int kind = d->frames[i].kind;
        if (kind < 1 || kind > 2 || seen[kind]) continue;
        seen[kind] = 1;
        if (k++ == n) return kind;
    }
    return 0;
}

/* the frames of one kind, skipping repeated sizes (some cameras list one twice) */
static int nth_frame(const struct uvc_desc *d, int kind, uint32_t n)
{
    uint32_t k = 0;
    for (int i = 0; i < d->nframes; i++) {
        const struct uvc_frame *f = &d->frames[i];
        if (f->kind != kind) continue;
        int dup = 0;
        for (int j = 0; j < i; j++)
            if (d->frames[j].kind == kind && d->frames[j].w == f->w && d->frames[j].h == f->h) dup = 1;
        if (dup) continue;
        if (k++ == n) return i;
    }
    return -1;
}

/* the frame nearest w x h of that pixel format (the first format when it has none) */
static int nearest(const struct uvc_desc *d, uint32_t pix, uint32_t w, uint32_t h)
{
    int kind = pix == PIX_MJPEG ? UVC_KIND_MJPEG : pix == PIX_YUYV ? UVC_KIND_YUY2 : 0;
    int any = 0;
    for (int i = 0; i < d->nframes; i++) if (d->frames[i].kind == kind) any = 1;
    if (!any) kind = nth_kind(d, 0);
    int best = -1;
    uint64_t bd = ~0ull;
    for (int i = 0; i < d->nframes; i++) {
        const struct uvc_frame *f = &d->frames[i];
        if (f->kind != kind) continue;
        int64_t dw = (int64_t)f->w - w, dh = (int64_t)f->h - h;
        uint64_t dist = (uint64_t)(dw * dw + dh * dh);
        if (dist < bd) { bd = dist; best = i; }
    }
    return best;
}

static void fill_pix(uint8_t *fmt, const struct uvc_frame *f)
{
    memset(fmt + 8, 0, 200);
    put32(fmt + 8, f->w);
    put32(fmt + 12, f->h);
    put32(fmt + 16, pix_of(f->kind));
    put32(fmt + 20, V4L2_FIELD_NONE);
    put32(fmt + 24, f->kind == UVC_KIND_YUY2 ? (uint32_t)f->w * 2 : 0);
    put32(fmt + 28, f->kind == UVC_KIND_YUY2 ? (uint32_t)f->w * f->h * 2 : (f->max_size ? f->max_size : (uint32_t)f->w * f->h * 2));
    put32(fmt + 32, V4L2_COLORSPACE_SRGB);
}

static uint32_t ival_of(const struct vdev *v, const struct uvc_frame *f)
{
    return v->ival ? v->ival : f->def_ival ? f->def_ival : 333333;
}

static int cur_frame(const struct vfh *h)
{
    return h->v->frame >= 0 ? h->v->frame : nearest(uvc_desc(h->cam), PIX_MJPEG, 640, 480);
}

static void v_frame(void *ctx, const uint8_t *data, uint32_t len, uint32_t nth);

/* ------------------------------------------------------------ who has the camera, O_NONBLOCK */
static int take(struct vfh *h)
{
    struct vdev *v = h->v;
    if (h->closed) return -EBADF;
    if (v->cam != h->cam) return -ENODEV;       /* pulled out, and another one plugged in */
    if (v->user && v->user != h) return -EBUSY;
    v->user = h;
    return 0;
}

/* O_NONBLOCK as the program's file has it now: fcntl and FIONBIO change it after the open, and an op is not told
 * (vfs.h).  So: the caller's file that is this one. */
#define V_WHO 0x56574F48u
static int v_nonblock(struct vfh *h)
{
    char want[24], p[24];
    ksnprintf(want, sizeof want, "/dev/video%d", h->v->k);
    for (int i = -1; i < PROC_FD_LIMIT; i++) {
        int fd = i < 0 ? h->fd : i;
        vfs_file *vf = fd >= 0 ? p_file(fd) : 0;
        struct vfh *x = 0;
        if (!vf || proc_fd_path(fd, p, sizeof p) || strcmp(p, want) || vfs_ioctl(vf, V_WHO, &x) || x != h) continue;
        h->fd = fd;
        return (proc_fd_getflags(fd) & O_NONBLOCK) != 0;
    }
    return h->nonblock;
}

/* ------------------------------------------------------------ the camera on and off */
static void op_begin(struct vfh *h)
{
    while (h->op) { task_yield(); task_sleep_ms(2); }      /* the sleep is none in a program that is being ended */
    h->op = 1;
}

static int stream_on(struct vfh *h)
{
    struct vdev *v = h->v;
    if (uvc_streaming(h->cam)) return h->started ? 0 : -EBUSY;
    const struct uvc_desc *d = uvc_desc(h->cam);
    if (v->frame < 0 || v->frame >= d->nframes) v->frame = nearest(d, PIX_MJPEG, 640, 480);
    const struct uvc_frame *f = &d->frames[v->frame];
    uint32_t iv = ival_of(v, f);
    h->pid = p_getpid();
    uvc_set_sink(h->cam, h->streaming ? v_frame : 0, h);
    int r = uvc_start(h->cam, v->frame, v->ival);
    h->started = !r;
    if (r) {
        uvc_set_sink(h->cam, 0, 0);
        klog(KLOG_WARN, "uvc: video%d stream %ux%u %s: %s, program %d", v->k, f->w, f->h, uvc_kind_name(f->kind),
             kstrerror(r), h->pid);
    } else klog(KLOG_INFO, "uvc: video%d stream %ux%u %s %u.%u fps, program %d", v->k, f->w, f->h,
                uvc_kind_name(f->kind), 100000000u / iv / 10, 100000000u / iv % 10, h->pid);
    return r;
}

static void stream_off(struct vfh *h, const char *why)
{
    if (!h->started) return;
    h->started = 0;
    uvc_set_sink(h->cam, 0, 0);
    if (!uvc_streaming(h->cam)) return;
    uvc_stop(h->cam);
    klog(KLOG_INFO, "uvc: video%d stop (%s), program %d", h->v->k, why, h->pid);
}

/* ------------------------------------------------------------ buffers */
#define VBUF_STEP(h) (((uint64_t)(h)->blen + 4095) & ~4095ull)

/* the driver's references go; what a program has mapped stays until it unmaps it */
static void bufs_free(struct vfh *h)
{
    uint32_t np = (uint32_t)(VBUF_STEP(h) >> 12);
    for (uint32_t i = 0; i < h->nbuf; i++) {
        for (uint32_t p = 0; p < np; p++) pm_free(h->buf[i].pa[p]);
        kmfree(h->buf[i].pa);
    }
    kmfree(h->buf);
    h->buf = 0;
    h->nbuf = 0;
}

/* n buffers of blen bytes, or as many as there is memory for (two at least) */
static int bufs_make(struct vfh *h, uint32_t n, uint32_t blen)
{
    uint32_t np = (blen + 4095) >> 12, i;
    if (n > VBUF_MAX) n = VBUF_MAX;
    if (n > VBUF_BYTES / (np << 12)) n = VBUF_BYTES / (np << 12);
    struct vbuf *b = n ? kzalloc(n * sizeof *b) : 0;
    if (!b) return -ENOMEM;
    for (i = 0; i < n; i++) {
        uint32_t p = 0;
        if ((b[i].pa = kmalloc(np * sizeof(uint64_t))))
            while (p < np && (b[i].pa[p] = pm_alloc(0, 1))) p++;      /* zeroed, no owner: never swapped */
        if (p == np) continue;
        while (p) pm_free(b[i].pa[--p]);
        kmfree(b[i].pa);
        break;
    }
    h->buf = b;
    h->nbuf = i;
    h->blen = blen;
    if (i >= 2 || i == n) return 0;
    bufs_free(h);
    return -ENOMEM;
}

static struct vbuf *first(const struct vfh *h, int state)
{
    struct vbuf *b = 0;
    for (uint32_t i = 0; i < h->nbuf; i++)
        if (h->buf[i].state == state && (!b || h->buf[i].order < b->order)) b = &h->buf[i];
    return b;
}

/* usb_uvc.c: a frame is complete (the USB poller) */
static void v_frame(void *ctx, const uint8_t *data, uint32_t len, uint32_t nth)
{
    struct vfh *h = ctx;
    struct vbuf *b = first(h, VB_QUEUED);
    if (!b || len > h->blen) return;
    for (uint32_t off = 0; off < len; off += 4096)
        memcpy((void *)(uintptr_t)b->pa[off >> 12], data + off, len - off < 4096 ? len - off : 4096);
    b->used = len;
    b->seq = nth;
    b->us = clock_us();
    b->order = ++h->order;
    b->state = VB_FULL;
}

/* struct v4l2_buffer of buffer i */
static void fill_buf(const struct vfh *h, uint8_t *a, uint32_t i)
{
    const struct vbuf *b = &h->buf[i];
    const struct frame *fr = pm_frame(b->pa[0]);
    memset(a, 0, 88);
    put32(a, i);
    put32(a + 4, V4L2_BUF_TYPE_CAPTURE);
    put32(a + 8, b->used);
    put32(a + 12, V4L2_BUF_FLAG_MONOTONIC | (fr && fr->ref > 1 ? V4L2_BUF_FLAG_MAPPED : 0) |
                  (b->state == VB_QUEUED ? V4L2_BUF_FLAG_QUEUED : b->state == VB_FULL ? V4L2_BUF_FLAG_DONE : 0));
    put32(a + 16, V4L2_FIELD_NONE);
    uint64_t t[2] = { b->us / 1000000, b->us % 1000000 };
    memcpy(a + 24, t, 16);
    put32(a + 56, b->seq);
    put32(a + 60, V4L2_MEMORY_MMAP);
    put32(a + 64, (uint32_t)(VBUF_STEP(h) * i));                    /* m.offset: what mmap() wants */
    put32(a + 72, h->blen);
}

static int v_reqbufs(struct vfh *h, uint8_t *a)
{
    uint32_t n = get32(a);
    if (get32(a + 4) != V4L2_BUF_TYPE_CAPTURE || get32(a + 8) != V4L2_MEMORY_MMAP) return -EINVAL;
    int r = take(h);
    if (r) return r;
    if (h->started || h->op) return -EBUSY;                         /* streaming, or it reads */
    bufs_free(h);
    if (n) {
        const struct uvc_frame *f = &uvc_desc(h->cam)->frames[cur_frame(h)];
        uint8_t fmt[208];
        fill_pix(fmt, f);
        h->op = 1;                                                  /* pm_alloc may wait for memory */
        r = bufs_make(h, n, get32(fmt + 28));
        h->op = 0;
        if (r) return r;
    } else h->v->user = 0;
    memset(a + 12, 0, 8);
    put32(a, h->nbuf);
    put32(a + 12, V4L2_BUF_CAPS);
    return 0;
}

static int v_ready(void *arg)
{
    const struct vfh *h = arg;
    return h->closed || !h->streaming || uvc_gone(h->cam) || !uvc_streaming(h->cam) || first(h, VB_FULL) != 0;
}

static int v_dqbuf(struct vfh *h, uint8_t *a)
{
    if (get32(a + 4) != V4L2_BUF_TYPE_CAPTURE) return -EINVAL;
    for (int nb = -1, r = 0;;) {
        if (h->closed) return -EBADF;
        if (uvc_gone(h->cam)) return -ENODEV;
        if (!h->streaming) return -EINVAL;
        struct vbuf *b = first(h, VB_FULL);
        if (b) {
            b->state = VB_PROGRAM;
            fill_buf(h, a, (uint32_t)(b - h->buf));
            return 0;
        }
        if (!h->op && !uvc_streaming(h->cam)) return -EIO;
        if (nb < 0) nb = v_nonblock(h);
        if (nb) return -EAGAIN;
        if (r == -EINTR || p_signal_pending()) return -EINTR;
        r = task_wait_until(v_ready, h, 100);
    }
}

static int v_streamon(struct vfh *h)
{
    op_begin(h);
    int r = take(h);                                                /* after the wait: a STREAMOFF in it may have let another file in */
    if (r) ;
    else if (h->nbuf) {
        int was = h->streaming;
        h->streaming = 1;
        r = stream_on(h);
        if (r) h->streaming = was;
    } else r = stream_on(h);                                        /* the DeviOS extension: read() */
    h->op = 0;
    return r;
}

static void v_streamoff(struct vfh *h, const char *why)
{
    op_begin(h);
    h->streaming = 0;                                               /* a DQBUF that waits ends */
    stream_off(h, why);
    for (uint32_t i = 0; i < h->nbuf; i++) h->buf[i].state = VB_PROGRAM;
    if (!h->nbuf && h->v->user == h) h->v->user = 0;
    h->op = 0;
}

/* mmap(): the buffer whose offset this is */
static int v_mmap(struct vfh *h, struct vfs_mmap *m)
{
    uint64_t step = VBUF_STEP(h), n = (m->len + 4095) >> 12;
    m->err = -EINVAL;
    if (!h->nbuf || !(m->prot & PROT_READ) || m->off % step || m->off / step >= h->nbuf || !n || n > step >> 12) return 0;
    m->pages = kmalloc((size_t)n * 8);
    if (!m->pages) { m->err = -ENOMEM; return 0; }
    memcpy(m->pages, h->buf[m->off / step].pa, (size_t)n * 8);
    m->err = 0;
    return 0;
}

/* ------------------------------------------------------------ the node */
static void *v_open(void *ctx, int flags, int *err)
{
    struct vdev *v = ctx;
    struct uvc_cam *c = uvc_get(v->k);
    struct vfh *h = c ? kzalloc(sizeof *h) : 0;
    if (!h) { *err = c ? -ENOMEM : -ENODEV; return 0; }
    uvc_hold(c);
#ifdef MODULE
    mod_get(uvc_self);                      /* a reload waits until the camera is closed (MOD_F_RELOAD_IDLE) */
#endif
    if (v->cam != c) {                      /* the first file, or the first one since another camera is here */
        v->cam = c;
        v->opens = 0;
        v->user = 0;
        v->frame = -1;
        v->ival = 0;
    }
    v->opens++;
    h->v = v;
    h->cam = c;
    h->fd = -1;
    h->nonblock = (flags & O_NONBLOCK) != 0;
    return h;
}

static void h_free(struct vfh *h)
{
    uvc_unhold(h->cam);
    kmfree(h);
#ifdef MODULE
    mod_put(uvc_self);
#endif
}

/* the last close; another thread of the program may still wait in a call (h->inside) */
static void v_close(void *ctx)
{
    struct vfh *h = ctx;
    struct vdev *v = h->v;
    h->closed = 1;
    v_streamoff(h, "closed");
    bufs_free(h);
    if (v->cam == h->cam) {
        if (v->user == h) v->user = 0;
        if (!--v->opens) v->cam = 0;
    }
    if (h->inside) h->closed = 2;
    else h_free(h);
}

static void leave(struct vfh *h) { if (!--h->inside && h->closed == 2) h_free(h); }

static ssize_t do_read(struct vfh *h, void *buf, size_t n)
{
    if (uvc_gone(h->cam)) return -ENODEV;
    if (h->nbuf) return -EBUSY;                                     /* its frames go into the buffers */
    int r = h->started && uvc_streaming(h->cam) ? 0 : v_streamon(h);
    if (r) return r;
    for (int nb = -1, w = 0;;) {
        const uint8_t *data;
        uint32_t len;
        uint64_t seq = h->seen;
        if (h->closed) return -EBADF;
        if (h->started && uvc_get_frame(h->cam, &data, &len, &seq)) {
            size_t c = len < n ? len : n;
            memcpy(buf, data, c);
            uvc_put_frame(h->cam);
            h->seen = seq;
            return (ssize_t)c;
        }
        if (uvc_gone(h->cam)) return -ENODEV;
        if (nb < 0) nb = v_nonblock(h);
        if (nb) return -EAGAIN;
        if (!uvc_streaming(h->cam)) return -EIO;
        if (w == -EINTR || p_signal_pending()) return -EINTR;
        w = uvc_wait_frame(h->cam, h->seen, 100);
    }
}

static ssize_t v_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)off; (void)flags;
    struct vfh *h = ctx;
    h->inside++;
    ssize_t r = do_read(h, buf, n);
    leave(h);
    return r;
}

static int v_poll(void *ctx)
{
    struct vfh *h = ctx;
    if (uvc_gone(h->cam)) return VFS_POLLHUP | 0x8;                 /* POLLERR */
    if (h->nbuf) return !h->streaming ? 0x8 : first(h, VB_FULL) ? VFS_POLLIN : 0;
    /* read(): a frame newer than the last one handed out; not started yet: STREAMON or a first read() does it */
    return h->started && uvc_streaming(h->cam) && uvc_frame_ready(h->cam, h->seen) ? VFS_POLLIN : 0;
}

static int do_ioctl(struct vfh *h, uint32_t req, uint8_t *a)
{
    struct vdev *v = h->v;
    if (uvc_gone(h->cam)) return -ENODEV;
    const struct uvc_desc *d = uvc_desc(h->cam);
    int r;
    switch (req) {
    case VIDIOC_QUERYCAP: {
        memset(a, 0, 104);
        strlcpy((char *)a, "uvcvideo", 16);
        strlcpy((char *)a + 16, uvc_name(h->cam), 32);
        ksnprintf((char *)a + 48, 32, "usb-%s", uvc_devname(h->cam));
        put32(a + 80, 0x00060600);                                  /* version 6.6.0, as uname says */
        uint32_t caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_READWRITE | V4L2_CAP_STREAMING | V4L2_CAP_EXT_PIX;
        put32(a + 84, caps | V4L2_CAP_DEVICE_CAPS);
        put32(a + 88, caps);
        return 0; }
    case VIDIOC_ENUM_FMT: {
        if (get32(a + 4) != V4L2_BUF_TYPE_CAPTURE) return -EINVAL;
        int kind = nth_kind(d, get32(a));
        if (!kind) return -EINVAL;
        memset(a + 8, 0, 56);
        put32(a + 8, kind == UVC_KIND_MJPEG ? V4L2_FMT_FLAG_COMPRESSED : 0);
        strlcpy((char *)a + 12, kind == UVC_KIND_MJPEG ? "Motion-JPEG" : "YUYV 4:2:2", 32);
        put32(a + 44, pix_of(kind));
        return 0; }
    case VIDIOC_ENUM_FRAMESIZES: {
        uint32_t pix = get32(a + 4);
        int kind = pix == PIX_MJPEG ? UVC_KIND_MJPEG : pix == PIX_YUYV ? UVC_KIND_YUY2 : 0;
        int i = kind ? nth_frame(d, kind, get32(a)) : -1;
        if (i < 0) return -EINVAL;
        memset(a + 8, 0, 36);
        put32(a + 8, 1);                                            /* V4L2_FRMSIZE_TYPE_DISCRETE */
        put32(a + 12, d->frames[i].w);
        put32(a + 16, d->frames[i].h);
        return 0; }
    case VIDIOC_ENUM_FRAMEINTERVALS: {
        uint32_t pix = get32(a + 4), idx = get32(a);
        int i = nearest(d, pix, get32(a + 8), get32(a + 12));
        if (i < 0 || d->frames[i].w != get32(a + 8) || d->frames[i].h != get32(a + 12) ||
            pix_of(d->frames[i].kind) != pix) return -EINVAL;
        const struct uvc_frame *f = &d->frames[i];
        uint32_t iv;
        if (f->nival) { if (idx >= f->nival) return -EINVAL; iv = f->ival[idx]; }
        else { if (idx) return -EINVAL; iv = f->def_ival ? f->def_ival : 333333; }
        memset(a + 16, 0, 36);
        put32(a + 16, 1);                                           /* V4L2_FRMIVAL_TYPE_DISCRETE */
        put32(a + 20, iv);                                          /* iv / 10^7 s */
        put32(a + 24, 10000000);
        return 0; }
    case VIDIOC_G_FMT: case VIDIOC_S_FMT: case VIDIOC_TRY_FMT: {
        if (get32(a) != V4L2_BUF_TYPE_CAPTURE) return -EINVAL;
        int i = req == VIDIOC_G_FMT ? cur_frame(h) : nearest(d, get32(a + 16), get32(a + 8), get32(a + 12));
        if (i < 0) return -EINVAL;
        if (req == VIDIOC_S_FMT) {
            if ((r = take(h))) return r;
            if (h->nbuf) return -EBUSY;                             /* they have the old format's size */
            if (i != v->frame) {
                if (h->started) { v_streamoff(h, "new format"); if ((r = take(h))) return r; }
                v->frame = i;
                v->ival = 0;
            }
        }
        fill_pix(a, &d->frames[i]);
        return 0; }
    case VIDIOC_G_PARM: case VIDIOC_S_PARM: {
        if (get32(a) != V4L2_BUF_TYPE_CAPTURE) return -EINVAL;
        int i = cur_frame(h);
        if (i < 0) return -EINVAL;
        const struct uvc_frame *f = &d->frames[i];
        if (req == VIDIOC_S_PARM) {
            if ((r = take(h))) return r;
            if (h->streaming) return -EBUSY;
            uint32_t num = get32(a + 12), den = get32(a + 16);
            uint32_t want = num && den ? (uint32_t)((uint64_t)num * 10000000u / den) : 0, best = 0;
            for (int k = 0; k < f->nival && want; k++) {
                uint32_t dk = f->ival[k] > want ? f->ival[k] - want : want - f->ival[k];
                uint32_t db = best > want ? best - want : want - best;
                if (!best || dk < db) best = f->ival[k];
            }
            if (best != v->ival && h->started) { v_streamoff(h, "new frame rate"); if ((r = take(h))) return r; }
            v->ival = best;
        }
        memset(a + 4, 0, 200);
        put32(a + 4, V4L2_CAP_TIMEPERFRAME);
        put32(a + 12, ival_of(v, f));
        put32(a + 16, 10000000);
        put32(a + 24, 1);                                           /* readbuffers */
        return 0; }
    case VIDIOC_REQBUFS:
        return v_reqbufs(h, a);
    case VIDIOC_QUERYBUF: case VIDIOC_QBUF: {
        uint32_t i = get32(a);
        if (get32(a + 4) != V4L2_BUF_TYPE_CAPTURE || i >= h->nbuf) return -EINVAL;
        if (req == VIDIOC_QBUF) {
            if (get32(a + 60) != V4L2_MEMORY_MMAP || h->buf[i].state != VB_PROGRAM) return -EINVAL;
            h->buf[i].order = ++h->order;
            h->buf[i].state = VB_QUEUED;
        }
        fill_buf(h, a, i);
        return 0; }
    case VIDIOC_DQBUF:
        return v_dqbuf(h, a);
    case VIDIOC_STREAMON:
        return get32(a) == V4L2_BUF_TYPE_CAPTURE ? v_streamon(h) : -EINVAL;
    case VIDIOC_STREAMOFF:
        if (get32(a) != V4L2_BUF_TYPE_CAPTURE) return -EINVAL;
        if (v->cam == h->cam && v->user && v->user != h) return -EBUSY;
        v_streamoff(h, "STREAMOFF");
        return 0;
    case VIDIOC_ENUMINPUT:                                          /* the one input: the camera */
        if (get32(a)) return -EINVAL;
        memset(a, 0, 80);
        strlcpy((char *)a + 4, "Camera 1", 32);
        put32(a + 36, 2);                                           /* V4L2_INPUT_TYPE_CAMERA */
        return 0;
    case VIDIOC_G_INPUT:
        put32(a, 0);
        return 0;
    case VIDIOC_S_INPUT:
        return get32(a) ? -EINVAL : 0;
    case VIDIOC_G_PRIORITY:
        put32(a, 2);                                                /* V4L2_PRIORITY_INTERACTIVE, the default */
        return 0;
    case VIDIOC_S_PRIORITY:
        return get32(a) - 1 < 3 ? 0 : -EINVAL;
    /* brightness and the like: none yet.  EINVAL is "not this one", which programs go on from */
    case VIDIOC_QUERYCTRL: case VIDIOC_QUERY_EXT_CTRL: case VIDIOC_QUERYMENU: case VIDIOC_G_CTRL: case VIDIOC_S_CTRL:
    case VIDIOC_G_EXT_CTRLS: case VIDIOC_S_EXT_CTRLS: case VIDIOC_TRY_EXT_CTRLS: case VIDIOC_SUBSCRIBE_EVENT:
        return -EINVAL;
    case VIDIOC_UNSUBSCRIBE_EVENT:
        return 0;
    case VIDIOC_DQEVENT:
        return -ENOENT;                                             /* none is waiting */
    }
    return -ENOTTY;
}

static int v_ioctl(void *ctx, uint32_t req, void *arg)
{
    struct vfh *h = ctx;
    if (!arg) return -ENOTTY;                                       /* linux_fs.c's last question about a request it does not know */
    if (req == V_WHO) { *(struct vfh **)arg = h; return 0; }
    if (req == VFS_IOC_LINUX) return -ENOTTY;
    if (req == VFS_IOC_MMAP) {
        if (uvc_gone(h->cam)) { ((struct vfs_mmap *)arg)->err = -ENODEV; return 0; }
        return v_mmap(h, arg);
    }
    h->inside++;
    int r = do_ioctl(h, req, arg);
    leave(h);
    return r;
}

static const struct vfs_node_ops v_ops = { .read = v_read, .ioctl = v_ioctl, .poll = v_poll, .close = v_close,
                                           .open_priv = v_open };

/* ------------------------------------------------------------ /sys/class/video4linux/video<k>
 * Chromium reads device/interface, device/../idVendor and idProduct (".." goes by the name here, so they lie
 * beside device/); other programs the rest.  None of them needs these files to find the camera. */
static const char *const sys_name[] = { "name", "dev", "index", "uevent", "idVendor", "idProduct", "device/interface" };
#define SYS_N 7
struct vsys { int k, what; };
static struct vsys vsys[VDEV_MAX][SYS_N];

static int sys_text(const struct vsys *y, char *b, size_t cap)
{
    struct uvc_cam *c = uvc_get(y->k);
    if (!c) return -ENODEV;
    switch (y->what) {
    case 1: return ksnprintf(b, cap, "81:%d\n", y->k);
    case 2: return ksnprintf(b, cap, "0\n");
    case 3: return ksnprintf(b, cap, "MAJOR=81\nMINOR=%d\nDEVNAME=video%d\n", y->k, y->k);
    case 4: return ksnprintf(b, cap, "%04x\n", uvc_ids(c) >> 16);
    case 5: return ksnprintf(b, cap, "%04x\n", uvc_ids(c) & 0xFFFF);
    }
    return ksnprintf(b, cap, "%s\n", uvc_name(c));
}

static ssize_t sys_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)flags;
    char b[96];
    int l = sys_text(ctx, b, sizeof b);
    if (l < 0) return l;
    if (off >= (uint64_t)l) return 0;
    if (n > (uint64_t)l - off) n = (size_t)((uint64_t)l - off);
    memcpy(buf, b + off, n);
    return (ssize_t)n;
}
static uint64_t sys_size(void *ctx)
{
    char b[96];
    int l = sys_text(ctx, b, sizeof b);
    return l < 0 ? 0 : (uint64_t)l;
}
static const struct vfs_node_ops sys_ops = { .read = sys_read, .size = sys_size };

static int v_node(const char *path, uint32_t mode, uint32_t rdev, const struct vfs_node_ops *ops, void *ctx)
{
#ifdef MODULE
    return vfs_synth_node_mod(path, mode, rdev, ops, ctx, uvc_self);
#else
    return vfs_synth_node(path, mode, rdev, ops, ctx);
#endif
}

/* usb_uvc.c calls this when it attaches a camera: /dev/video<k> appears for each camera there has
 * been (as on Linux, the nodes come with the cameras; an unplugged one's node answers ENODEV) */
void uvc_v4l2_init(void)
{
    static int made;
    for (int k = made; k < VDEV_MAX && k < uvc_count(); k++) {
        char p[64];
        vdevs[k].k = k;
        ksnprintf(p, sizeof p, "/dev/video%d", k);
        if (v_node(p, S_IFCHR | 0666, (81u << 8) | (uint32_t)k, &v_ops, &vdevs[k])) break;
        for (int i = 0; i < SYS_N; i++) {
            vsys[k][i].k = k;
            vsys[k][i].what = i;
            ksnprintf(p, sizeof p, "/sys/class/video4linux/video%d/%s", k, sys_name[i]);
            v_node(p, S_IFREG | 0444, 0, &sys_ops, &vsys[k][i]);
        }
        made = k + 1;
        klog(KLOG_INFO, "uvc: /dev/video%d is %s", k, uvc_name(uvc_get(k)));
    }
}
