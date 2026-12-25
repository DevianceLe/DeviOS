/* uvc.h -- webcams: the USB Video Class driver (usb_uvc.c), its pure
 * helpers (uvc_parse.c: descriptors, the payload assembler, the MJPEG
 * Huffman-table fix) and the Camera app (camera.c).
 *
 * Model: one struct uvc_cam per bound camera (a VideoControl interface and
 * the VideoStreaming interface that goes with it).  uvc_start() selects a
 * format and frame size (PROBE/COMMIT), the smallest alternate setting of
 * the streaming interface whose isochronous IN endpoint carries the
 * payload the camera asked for, and starts the xHCI isochronous stream
 * (usb.h usb_iso_*).  Packets are assembled into frames on CPU 0 (the USB
 * poller) into three frame buffers: one filling, one ready, one held by
 * the consumer (uvc_get_frame .. uvc_put_frame).  uvc_stop() goes back to
 * alternate setting 0 (zero bandwidth: the camera's light goes off).
 *
 * Everything runs on CPU 0.  uvc_start/uvc_stop block (control transfers,
 * xHCI commands): call them from a task, never from task 0.
 *
 * Log markers:
 *   uvc: <dev> camera "<name>" UVC <x.yz>, <n> formats, <n> frame sizes, <n> alternate settings
 *   uvc: <dev> frame <i>: <MJPEG|YUY2> <w>x<h> ...       (one per frame size)
 *   uvc: <dev> alt <a>: ep <addr> <bytes> bytes per <interval>
 *   uvc: <dev> config <off>: <hex>          (uvc.dump=1, uvc_log_config)
 *   uvc: <dev> streaming <fmt> <w>x<h> @ <fps> alt <a> (<bytes> bytes/interval) frame max <n>
 *   uvc: <dev> stopped (alt 0) ...
 */
#ifndef UVC_H
#define UVC_H
#include <stdint.h>
#include <stddef.h>

/* ------------------------------------------------------------ formats */
#define UVC_KIND_MJPEG 1
#define UVC_KIND_YUY2  2

#define UVC_MAX_FRAMES 32
#define UVC_MAX_ALTS   16
#define UVC_MAX_IVALS  8

struct uvc_frame {
    uint8_t  fmt_index;        /* bFormatIndex */
    uint8_t  frame_index;      /* bFrameIndex */
    uint8_t  kind;             /* UVC_KIND_* */
    uint8_t  nival;            /* discrete intervals in ival[]; 0 = continuous (ival[0..2] = min, max, step) */
    uint16_t w, h;
    uint32_t max_size;         /* dwMaxVideoFrameBufferSize (bytes) */
    uint32_t def_ival;         /* dwDefaultFrameInterval (100 ns units) */
    uint32_t ival[UVC_MAX_IVALS];
};

struct uvc_alt {
    uint8_t  alt;              /* bAlternateSetting */
    uint8_t  ep;               /* bEndpointAddress (IN) */
    uint8_t  attr;             /* bmAttributes */
    uint8_t  interval;         /* bInterval */
    uint16_t wmax;             /* wMaxPacketSize as in the descriptor */
    uint32_t bytes;            /* per service interval: (wmax & 0x7FF) * (1 + (wmax >> 11 & 3)) */
};

struct uvc_desc {
    uint16_t bcd_uvc;          /* from the VideoControl header */
    uint8_t  vc_intf;          /* bInterfaceNumber of the VideoControl interface */
    uint8_t  vs_intf;          /* the (first) VideoStreaming interface it lists */
    uint8_t  vs_ep;            /* bEndpointAddress in the VS input header */
    uint8_t  nformats;
    int      nframes;
    struct uvc_frame frames[UVC_MAX_FRAMES];
    int      nalts;
    struct uvc_alt alts[UVC_MAX_ALTS];
};

/* Parse a whole configuration descriptor.  vc_intf: the VideoControl
 * interface to start from (-1: the first one).  0, or -EINVAL when there
 * is no VideoControl/VideoStreaming pair or no usable format.  Pure. */
int  uvc_parse_config(const uint8_t *cfg, size_t len, int vc_intf, struct uvc_desc *out);
/* Bytes of the PROBE/COMMIT structure for a UVC version (26, 34 or 48). */
int  uvc_probe_len(uint16_t bcd_uvc);
/* The smallest alternate setting carrying `payload` bytes per interval
 * (the largest when none does; payload 0 = the largest).  -1 if none. */
int  uvc_pick_alt(const struct uvc_desc *d, uint32_t payload);
const char *uvc_kind_name(int kind);

/* ------------------------------------------------- the payload assembler
 * Pure: fed one isochronous packet at a time (each starts with a UVC
 * payload header), it collects one frame in buf and calls done() at the
 * end of each (EOF bit, or the frame ID toggling).  done() may switch buf
 * to another buffer.  A frame with a lost packet, an error bit, an
 * overflow or (YUY2) the wrong size, or (MJPEG) no SOI is counted bad and
 * not delivered. */
struct uvc_asm {
    uint8_t *buf;
    uint32_t cap;              /* bytes buf holds */
    uint32_t len;              /* of the frame being filled */
    int      kind;             /* UVC_KIND_* */
    uint32_t expect;           /* YUY2: exact frame size; 0 = any */
    int      fid;              /* frame ID of the frame being filled, -1 = none yet */
    int      bad;
    void   (*done)(void *ctx, uint32_t len);
    void    *ctx;
    /* counters */
    uint32_t packets, empty, lost, hdr_err, err_bit, overflow;
    uint32_t frames_ok, frames_bad;
    uint64_t bytes;
};
void uvc_asm_reset(struct uvc_asm *a);
/* status < 0: the packet was lost (missed service, transaction error).
 * Returns 1 when a frame ended (delivered or not). */
int  uvc_asm_packet(struct uvc_asm *a, const uint8_t *p, uint32_t n, int status);

/* ---------------------------------------------------- MJPEG frames
 * UVC MJPEG frames usually leave out the Huffman tables (DHT): the decoder
 * then needs the standard ones (ITU T.81 K.3).  uvc_mjpeg_fix copies the
 * frame from SOI to EOI into out with those tables inserted after SOI when
 * it has none; returns its length, or 0 when the frame is not a JPEG or
 * cap is too small (cap >= len + UVC_DHT_BYTES always suffices). */
#define UVC_DHT_BYTES 420
int    uvc_mjpeg_has_dht(const uint8_t *p, size_t len);
size_t uvc_mjpeg_fix(const uint8_t *p, size_t len, uint8_t *out, size_t cap);
extern const uint8_t uvc_std_dht[UVC_DHT_BYTES];

/* YUY2 (Y0 U Y1 V) to 0xFFRRGGBB, scaled (nearest) to dw x dh, mirrored
 * when mirror.  Pure (runs on an AP). */
void uvc_yuy2_scale(const uint8_t *src, int sw, int sh, uint32_t *dst, int dw, int dh, int dstride, int mirror);
/* 0xAARRGGBB image to dw x dh (bilinear), mirrored when mirror.  Pure. */
void uvc_rgb_scale(const uint32_t *src, int sw, int sh, int sstride, uint32_t *dst, int dw, int dh, int dstride,
                   int mirror);

/* ------------------------------------------------------------- driver */
struct uvc_cam;
struct uvc_stats {
    int      streaming;
    int      frame;            /* index into desc.frames, -1 */
    uint8_t  alt;
    uint32_t payload;          /* bytes per interval the camera asked for */
    uint32_t alt_bytes;        /* ... and the chosen alternate setting carries */
    uint32_t frame_max;        /* dwMaxVideoFrameSize */
    uint32_t fps_x10;          /* complete good frames per second over the last second, x10 */
    uint32_t frames_ok, frames_bad, last_len;
    uint32_t packets, lost, hdr_err, err_bit, overflow;
    uint32_t iso_missed, iso_errors, iso_overrun;  /* xHCI: missed service, other errors, ring ran dry */
    uint64_t bytes;
};

int   uvc_count(void);                               /* cameras attached now */
struct uvc_cam *uvc_get(int i);                      /* 0 past the end */
/* Keep the camera's memory (and its usb_dev) alive while the app uses it,
 * even after it is unplugged; uvc_unhold lets it go. */
void  uvc_hold(struct uvc_cam *c);
void  uvc_unhold(struct uvc_cam *c);
int   uvc_gone(struct uvc_cam *c);                   /* 1 once unplugged */
const struct uvc_desc *uvc_desc(struct uvc_cam *c);
const char *uvc_name(struct uvc_cam *c);             /* "Integrated Webcam" */
const char *uvc_devname(struct uvc_cam *c);          /* "1-4" */
/* Start streaming frame size `frame` (index into desc.frames) at interval
 * ival (100 ns units; 0 = the frame's default).  Task only.  0 or -errno. */
int   uvc_start(struct uvc_cam *c, int frame, uint32_t ival);
void  uvc_stop(struct uvc_cam *c);                   /* task only; no-op when stopped */
int   uvc_streaming(struct uvc_cam *c);
uint32_t uvc_ids(struct uvc_cam *c);                 /* USB vendor << 16 | product */
/* Every good frame goes to fn as it is complete, in place of uvc_get_frame's "the newest one" (V4L2 streaming:
 * uvc_v4l2.c).  fn runs in the USB poller and must not block; data is only valid in the call; nth counts the
 * camera's frames since uvc_start from 0, the damaged ones that were dropped too.  fn 0: back to uvc_get_frame. */
typedef void (*uvc_sink_fn)(void *ctx, const uint8_t *data, uint32_t len, uint32_t nth);
void  uvc_set_sink(struct uvc_cam *c, uvc_sink_fn fn, void *ctx);
/* The newest complete frame newer than *seq: 1 and *data, *len and *seq set; the
 * buffer stays the caller's until uvc_put_frame.  0 when there is none. */
int   uvc_get_frame(struct uvc_cam *c, const uint8_t **data, uint32_t *len, uint64_t *seq);
void  uvc_put_frame(struct uvc_cam *c);
int   uvc_frame_ready(struct uvc_cam *c, uint64_t seq);   /* a frame newer than seq is ready */
/* Block until a frame newer than seq is ready or ms pass. */
int   uvc_wait_frame(struct uvc_cam *c, uint64_t seq, uint32_t ms);
void  uvc_get_stats(struct uvc_cam *c, struct uvc_stats *st);
void  uvc_log_config(struct uvc_cam *c);            /* the descriptors, in hex and parsed */

/* camera.c */
void camera_app_register(void);   /* ring 3 now (dv-camera); not in the core */
/* uvc_v4l2.c: /dev/video0..3 for programs (V4L2: read() and mapped buffers) */
void uvc_v4l2_init(void);

#endif /* UVC_H */
