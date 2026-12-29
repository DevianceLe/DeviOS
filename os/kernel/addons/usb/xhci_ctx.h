/* xhci_ctx.h -- usbfix: what usbcore writes into the xHCI Slot and Endpoint
 * Contexts, and how it gets there (the route string, the Transaction
 * Translator fields of a low/full-speed device behind a high-speed hub, the
 * endpoint's interval exponent).
 * Xhci_setup_addressable_virt_dev, xhci_get_endpoint_interval,
 * xhci_get_max_esit_payload, xhci_endpoint_init; xhci.c: xhci_update_hub_device;
 * drivers/usb/core/hub.c: hub_configure, hub_port_init).
 * Included by xhci.c and usb.c (one translation unit: usbcore.c). */
#ifndef XHCI_CTX_H
#define XHCI_CTX_H
#include "usb.h"

/* Slot Context dwords 0-3 (xHCI 1.2, 6.2.2).  entries: Context Entries. */
static void xctx_slot(const struct usb_dev *d, uint32_t *s, int entries)
{
    s[0] = (d->route & 0xFFFFF) | (uint32_t)(d->speed & 15) << 20 | (d->mtt ? 1u << 25 : 0) |
           (d->is_hub ? 1u << 26 : 0) | (uint32_t)(entries & 31) << 27;
    s[1] = (uint32_t)d->root_port << 16 | (d->is_hub ? (uint32_t)d->nports << 24 : 0);
    s[2] = d->tt_slot | (uint32_t)d->tt_port << 8 |
           (d->is_hub && d->speed == USB_SPEED_HS ? (uint32_t)(d->hub_ttt & 3) << 16 : 0);
    s[3] = 0;
}

/* Endpoint Context dwords 0-4 (6.2.3), the TR dequeue pointer `dq` with its cycle bit */
static void xctx_ep(const struct usb_ep *ep, uint64_t dq, uint32_t *c)
{
    static const uint8_t xtype[2][4] = { { 4, 1, 2, 3 }, { 4, 5, 6, 7 } };
    int in = (ep->addr & 0x80) || ep->type == 0;
    c[0] = (uint32_t)ep->interval << 16;
    c[1] = (ep->type == 1 ? 0 : 3u << 1) | (uint32_t)xtype[in][ep->type & 3] << 3 |
           (uint32_t)ep->burst << 8 | (uint32_t)ep->mps << 16;
    c[2] = (uint32_t)dq;
    c[3] = (uint32_t)(dq >> 32);
    c[4] = (ep->type == 0 ? 8u : ep->type == 2 ? 3072u : ep->esit) | (uint32_t)ep->esit << 16;
}

/* The Interval field (2^n x 125 us) of a periodic endpoint: type 1 isochronous, 3 interrupt; bInterval as the
 * descriptor has it.  High/SuperSpeed: bInterval is already an exponent (+1).  Full/low-speed interrupt:
 * bInterval is in frames, so fls(8 x bInterval) - 1, kept in 3..10 (Linux: xhci_parse_frame_interval).
 * Full-speed isochronous: an exponent in frames, so bInterval - 1 + 3. */
static uint8_t usb_ep_interval(int speed, int type, int bi)
{
    if (type != 1 && type != 3) return 0;
    /* a bInterval out of range becomes what Linux's usb_parse_endpoint (drivers/usb/core/config.c) makes it */
    if (type == 3 && speed >= USB_SPEED_HS && (bi < 1 || bi > 16)) {
        int n = 0;
        for (int v = bi * 8; v; v >>= 1) n++;          /* fls(bInterval * 8) */
        bi = n ? n : 7;
    } else if (type == 3 && speed < USB_SPEED_HS && bi < 1) bi = 10;
    else if (type == 1 && (bi < 1 || bi > 16)) bi = speed >= USB_SPEED_HS ? 7 : 4;
    if (speed >= USB_SPEED_HS || speed == 0) {
        int e = bi ? bi - 1 : 0;
        return (uint8_t)(e > 15 ? 15 : e);
    }
    if (type == 3) {
        int fr = (bi ? bi : 1) * 8, iv = 0;
        while ((fr >> (iv + 1)) > 0) iv++;          /* iv = fls(fr) - 1 */
        return (uint8_t)(iv < 3 ? 3 : iv > 10 ? 10 : iv);
    }
    int e = bi ? bi - 1 : 0;
    if (e > 15) e = 15;
    return (uint8_t)(e + 3 > 18 ? 18 : e + 3);
}

/* A new device on port `port` of hub `parent` (0: a root port): its route string, its root port and the
 * Transaction Translator it is reached through.  A low/full-speed device right below a high-speed hub uses that
 * hub's TT (the hub's slot, the port it hangs on); one further down (below a full-speed hub there) inherits it.
 * MTT: the hub runs one TT per port (its alternate setting 1 is on, usb.c hub_probe). */
static void usb_dev_place(struct usb_dev *d, const struct usb_dev *parent, int port, int speed)
{
    d->port = (uint8_t)port;
    d->speed = (uint8_t)speed;
    if (!parent) {
        d->root_port = (uint8_t)port;
        d->depth = 0;
        d->route = 0;
        d->tt_slot = d->tt_port = d->mtt = 0;
        return;
    }
    d->root_port = parent->root_port;
    d->depth = (uint8_t)(parent->depth + 1);
    d->route = parent->route | (uint32_t)(port > 15 ? 15 : port) << (4 * parent->depth);
    if (parent->speed == USB_SPEED_HS && (speed == USB_SPEED_FS || speed == USB_SPEED_LS)) {
        d->tt_slot = parent->slot;
        d->tt_port = (uint8_t)port;
        d->mtt = parent->mtt;
    } else if (speed == USB_SPEED_FS || speed == USB_SPEED_LS) {
        d->tt_slot = parent->tt_slot;
        d->tt_port = parent->tt_port;
        d->mtt = parent->tt_slot ? parent->mtt : 0;
    } else {
        d->tt_slot = d->tt_port = d->mtt = 0;
    }
}

/* The Max ESIT Payload of a periodic endpoint below SuperSpeed: wMaxPacketSize's size x its transactions */
static uint16_t usb_ep_esit(int speed, uint16_t wmax)
{
    uint32_t mps = wmax & 0x7FF, mult = speed == USB_SPEED_HS ? ((wmax >> 11) & 3) + 1u : 1u;
    return (uint16_t)(mps * mult);
}
#endif
