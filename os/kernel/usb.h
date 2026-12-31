/* usb.h -- the own header (not a contract): the xHCI host driver, the
 * USB device model, enumeration, hubs, and the class drivers (HID, mass
 * storage) that share it.  Everything here is CPU 0 only.
 *
 * Model: a struct xhci per controller (one USB bus each, "Bus 001" ...);
 * a struct usb_dev per attached device, root hubs excluded; a struct usb_ep
 * per endpoint with its own transfer ring.  Transfers are submitted with
 * usb_submit() and either waited for (usb_wait / the synchronous helpers)
 * or completed through a callback from the event poller.  Nothing ever
 * waits without a timeout.  Enumeration, hub port work, detach and endpoint
 * recovery run in the "usb" task (task.h), started by the kloop poller when
 * there is work. */
#ifndef USB_H
#define USB_H
#include <stdint.h>
#include <stddef.h>
#include "pci.h"

/* ---------------------------------------------------------------- xHCI */
struct xtrb {
    uint64_t param;
    uint32_t status;
    uint32_t control;
};

struct xring {
    struct xtrb *trb;          /* DMA, n entries, the last one a Link TRB */
    uint32_t n;
    uint32_t enq;
    uint32_t cycle;
};

#define XHCI_MAX_PORTS 64

struct usb_dev;
struct xhci_cmdwait;

struct xhci {
    const struct pci_dev *pci;
    volatile uint8_t *cap, *op, *rt, *db;
    int  bus;                   /* 1-based bus number */
    int  nports, nslots;
    int  csz;                   /* context size: 32 or 64 */
    int  ac64;
    int  dead;
    uint16_t version;
    uint64_t *dcbaa;
    struct xring cmd;
    struct xtrb *evt;           /* one event ring segment */
    uint32_t evt_n, evt_deq, evt_cycle;
    uint64_t *erst;
    uint8_t  port_proto[XHCI_MAX_PORTS];   /* 2 or 3 (USB major), 0 unknown */
    uint8_t  port_slot_type[XHCI_MAX_PORTS];
    uint64_t port_pending;      /* root ports with a change to look at */
    struct usb_dev *port_dev[XHCI_MAX_PORTS];
    struct usb_dev *slot_dev[256];
    struct xhci_cmdwait *cw[8];
    uint64_t sts_check_ms;
    int ndevnum;                /* next lsusb device number */
};

#define XHCI_MAX 8              /* usbcore only (rtl8157): room for more */
extern struct xhci *xhci_ctl[XHCI_MAX];
extern int xhci_nctl;

/* USB speeds (xHCI PORTSC speed IDs) */
#define USB_SPEED_FS 1
#define USB_SPEED_LS 2
#define USB_SPEED_HS 3
#define USB_SPEED_SS 4
#define USB_SPEED_SSP 5

/* ------------------------------------------------------------- devices */
struct usb_xfer;
typedef void (*usb_xfer_cb)(struct usb_xfer *x);

#define USB_XFER_MAXTRB 8
/* usbdeep: transfers an endpoint takes at once (usbcore before it: 4; usb_submit says -EBUSY past them, and when the
 * endpoint's ring has no room: on a bulk ring 119 TRBs in flight, i.e. 16 transfers of up to 7 TRBs, a 64 KiB buffer
 * takes 1 or 2) */
#define USB_EP_MAXPEND 16
struct usb_xfer {
    struct usb_ep *ep;
    uint64_t trb[USB_XFER_MAXTRB];   /* physical address of each TRB */
    uint32_t tlen[USB_XFER_MAXTRB];  /* bytes in each data TRB (0 for setup/status) */
    uint8_t  ntrb;
    uint8_t  control;           /* a control transfer (setup/data/status) */
    uint8_t  short_seen;
    uint8_t  cc;                /* xHCI completion code */
    volatile uint8_t done;
    int      status;            /* 0 or -errno */
    uint32_t len, actual;
    usb_xfer_cb cb;             /* called from the poller when done (may resubmit) */
    void    *ctx;
};

struct usb_ep {
    struct xring ring;
    uint8_t  addr;              /* bEndpointAddress (0 for EP0) */
    uint8_t  type;              /* 0 control, 1 isoch, 2 bulk, 3 interrupt */
    uint8_t  dci;
    uint8_t  interval;          /* xHCI interval exponent */
    uint16_t mps;
    uint8_t  burst;
    uint8_t  halted;            /* stalled / error: needs usb_ep_recover */
    uint16_t esit;
    /* transfers in flight: the first 4 here, the rest (up to USB_EP_MAXPEND) in xhci.c's own record of the endpoint.
     * usbcore's alone: a driver counts its own (the form of struct usb_ep is in the core's module.c and in every
     * USB add-on, through struct usb_dev, so it stays as it is) */
    struct usb_xfer *pend[4];
    struct usb_dev *dev;
    struct usb_iso *iso;        /* an isochronous stream (usb_iso_*), else 0 */
};

struct usb_intf;
struct usb_driver {
    const char *name;
    /* 0 bound, -ENODEV not mine, other -errno failed.  May block (usb task). */
    int  (*probe)(struct usb_dev *d, struct usb_intf *in);
    void (*detach)(struct usb_dev *d, struct usb_intf *in);   /* the device is gone */
    void (*release)(struct usb_dev *d, struct usb_intf *in);  /* nobody uses it any more: free */
    void (*service)(struct usb_dev *d, struct usb_intf *in);  /* usb task: driver work flagged */
};

#define USB_MAX_INTF 8
struct usb_intf {
    uint8_t num, alt, cls, sub, proto, nep;
    const uint8_t *desc;        /* the interface descriptor inside dev->config */
    uint16_t desc_len;          /* up to the next interface descriptor */
    const struct usb_driver *drv;
    void *priv;
    uint8_t want_service;
};

#define USB_HUB_MAX_PORTS 15
struct usb_dev {
    struct xhci *hc;
    struct usb_dev *parent;     /* the hub it hangs on; 0 on a root port */
    uint8_t  port;              /* port on the parent (root port number for root) */
    uint8_t  root_port;
    uint8_t  depth;             /* 0 on a root port */
    uint8_t  speed;
    uint8_t  slot;
    uint8_t  devnum;
    uint8_t  tt_slot, tt_port, mtt;
    uint32_t route;
    void    *out_ctx, *in_ctx;
    struct usb_ep ep[32];       /* by DCI; ep[1] is EP0 */
    uint8_t  dd[18];            /* device descriptor */
    uint8_t *config;            /* kmalloc'd configuration descriptor */
    uint16_t config_len;
    uint8_t  config_value;
    char     mfr[32], product[48], serial[24];
    char     name[16];          /* "1-3.2" */
    int      nintf;
    struct usb_intf intf[USB_MAX_INTF];
    /* hub */
    uint8_t  is_hub, nports, hub_ttt;
    uint16_t hub_pending;       /* ports with a change (bit n = port n) */
    struct usb_dev *child[USB_HUB_MAX_PORTS + 1];
    /* life cycle */
    int      busy;              /* blocking users right now */
    int      gone;
    struct usb_dev *next;       /* all devices, zombies too */
};

extern struct usb_dev *usb_devs;

/* xhci.c */
int  xhci_start(const struct pci_dev *p, int bus);
int  xhci_poll(struct xhci *hc);              /* events processed */
uint32_t xhci_portsc(struct xhci *hc, int port);
int  xhci_port_reset(struct xhci *hc, int port, int warm);   /* 0 enabled, -errno */
void xhci_port_ack(struct xhci *hc, int port);             /* clear the change bits */
int  xhci_dev_setup(struct usb_dev *d);       /* Enable Slot + Address Device */
int  xhci_set_mps0(struct usb_dev *d, int mps);
int  xhci_configure(struct usb_dev *d, uint32_t add_dci_mask);
int  xhci_ep_recover(struct usb_ep *ep);      /* Reset EP + Set TR Dequeue */
void xhci_dev_disable(struct usb_dev *d);     /* Disable Slot */
void xhci_dev_free(struct usb_dev *d);        /* Disable Slot; rings and contexts freed */
void xhci_abort_xfer(struct usb_xfer *x);     /* a timed-out transfer: stop the endpoint, skip it */
int  xhci_ep_init(struct usb_ep *ep);         /* the ring */
int  usb_submit(struct usb_xfer *x, struct usb_ep *ep, int setup_valid,
                const uint8_t *setup, void *buf, uint32_t len);
void xhci_cancel_dev(struct usb_dev *d, int err);
int  xhci_ep_inflight(struct usb_ep *ep);     /* transfers on the endpoint now */
void xhci_ep_orphan(struct usb_ep *ep, int abort);   /* their callbacks dropped; abort: the endpoint stopped, they cancelled */
const char *xhci_cc_name(int cc);
/* Configure Endpoint with drop flags too (bit n = DCI n): an alternate
 * setting's endpoints out, another's in.  xhci_configure(d, add) is
 * xhci_configure_ep(d, 0, add). */
int  xhci_configure_ep(struct usb_dev *d, uint32_t drop_dci_mask, uint32_t add_dci_mask);

/* Isochronous streams (xhci.c; the webcam driver uses them).
 *  1. fill the usb_ep (addr, type 1, dci, mps, burst, interval, esit; the
 *     device's ep[dci]) and usb_iso_alloc it: ntd TDs of esit bytes (2..511);
 *  2. xhci_configure_ep(d, 0, 1 << dci), then SET_INTERFACE;
 *  3. usb_iso_start: every TD goes on the ring; cb runs from the poller for
 *     each TD in order (IN: the bytes received, len may be 0, status 0; or
 *     status < 0 when the TD was lost; OUT: after it went out, buf may be
 *     refilled) and the TD goes back on the ring at once;
 *  4. usb_iso_stop (Stop Endpoint), xhci_configure_ep(d, 1 << dci, 0),
 *     usb_iso_free.  xhci_dev_free frees a stream left behind. */
struct usb_iso;
struct usb_iso_stats {
    uint32_t tds;               /* TDs given back */
    uint32_t missed;            /* skipped by the controller (missed service) */
    uint32_t errors;            /* other errors (transaction, babble ...) */
    uint32_t overrun;           /* the ring ran dry (the poller fell behind) */
    uint32_t stale;
    uint8_t  last_cc;           /* the last error's completion code */
};
typedef void (*usb_iso_cb)(void *ctx, uint8_t *buf, uint32_t len, int status);
int  usb_iso_alloc(struct usb_ep *ep, int ntd);
int  usb_iso_start(struct usb_ep *ep, usb_iso_cb cb, void *ctx);
void usb_iso_stop(struct usb_ep *ep);
void usb_iso_free(struct usb_ep *ep);
void usb_iso_get_stats(struct usb_ep *ep, struct usb_iso_stats *st);
/* usbfix: OUT streams (USB audio).  usb_iso_start first calls cb(ctx, buf, 0, USB_ISO_FILL) for every TD: fill it;
 * each completion's cb (status 0 or < 0) refills the same buf, which goes out again n - 1 TDs later.  Each TD
 * sends what usb_iso_set_len last said for its buf (at most the stream's bytes per TD, its esit). */
#define USB_ISO_FILL 1
int  usb_iso_set_len(struct usb_ep *ep, const uint8_t *buf, uint32_t len);

/* usb.c */
void usb_poll_all(void);
int  usb_wait(struct usb_xfer *x, uint32_t timeout_ms);
void usb_sleep(uint32_t ms);
int  usb_control(struct usb_dev *d, uint8_t rt, uint8_t req, uint16_t val,
                 uint16_t idx, void *buf, uint16_t len, uint32_t timeout_ms);
int  usb_bulk(struct usb_ep *ep, void *buf, uint32_t len, uint32_t *actual, uint32_t timeout_ms);
int  usb_clear_halt(struct usb_dev *d, struct usb_ep *ep);
struct usb_ep *usb_find_ep(struct usb_dev *d, struct usb_intf *in, int type, int dir_in);
int  usb_ep_open(struct usb_dev *d, struct usb_intf *in, struct usb_ep *ep);
void usb_service_kick(void);
const char *usb_speed_name(int s);
void usb_lsusb(int tree, void (*out)(const char *line, void *ctx), void *ctx);
int  usb_dev_count(void);
void usb_mark_root_pending(struct xhci *hc, int port);
void *usb_dma(size_t n);        /* zeroed DMA memory (dma_alloc, 64-byte aligned) */
void usb_dmafree(void *p, size_t n);

/* drivers */
extern const struct usb_driver usb_hub_driver;
extern const struct usb_driver usb_hid_driver;
extern const struct usb_driver usb_msc_driver;
extern const struct usb_driver usb_uvc_driver;      /* usb_uvc.c: webcams */
int  usb_hub_probe_dev(struct usb_dev *d);
/* A module registers its USB driver at load time (net_rtl.c does, for the
 * test laptop's USB RTL8152): matched after the built-ins, and interfaces already
 * on the bus that no built-in claimed are probed at once. */
void usb_add_driver(const struct usb_driver *d);

/* self-tests */
void usb_selftests_register(void);
uint32_t pci_ecam_read32(const struct pci_dev *d, uint16_t off);
int  usb_init_done(void);

/* standard requests */
#define USB_REQ_GET_STATUS        0
#define USB_REQ_CLEAR_FEATURE     1
#define USB_REQ_SET_FEATURE       3
#define USB_REQ_SET_ADDRESS       5
#define USB_REQ_GET_DESCRIPTOR    6
#define USB_REQ_SET_CONFIGURATION 9
#define USB_REQ_SET_INTERFACE     11
#define USB_DT_DEVICE     1
#define USB_DT_CONFIG     2
#define USB_DT_STRING     3
#define USB_DT_INTERFACE  4
#define USB_DT_ENDPOINT   5
#define USB_DT_HID        0x21
#define USB_DT_REPORT     0x22
#define USB_DT_HUB        0x29
#define USB_DT_SS_HUB     0x2A
#define USB_DT_SS_EP_COMP 0x30

#endif /* USB_H */
