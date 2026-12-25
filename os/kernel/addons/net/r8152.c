/* r8152.c -- the module r8152, Realtek RTL8152 USB Ethernet
 * (0bda:8152, 0bda:b720: the test laptop's second NIC), split out of net_rtl.c
 * (rtl81xx) so that the PCI driver needs no USB.  It needs usbcore; the core
 * loads it when the device is on the bus (its USB ids), or when usbcore finds
 * an interface no driver took.  Log lines as before ("usb: rtl8152 ..."). */
#include <stdint.h>
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "net_priv.h"
#include "module.h"
#include "usb.h"
#include "drvmod.h"         /* usb_add_driver_mod, usb_del_driver */

/* ================================================ the USB side: RTL8152 */
/* The test laptop's second NIC is a Realtek RTL8152 on USB, not on PCI: no built-in
 * driver claimed it and the PCI-only id table below never matched, so it never
 * came up.  This is its driver: it matches the device at USB enumeration (or
 * the moment r_init registers it through usb_add_driver), reads the MAC out of
 * the chip over the Realtek OCP register requests, and hands the interface to
 * net_if like the PCI card does -- eth1, link, DHCP, all of it. */
#define U8152_REQ_GET_REGS 0x05           /* Realtek: read a chip register */
#define U8152_REQT_READ    0xC0
#define U8152_MCU_PLA      0x0100         /* the MAC lives in the PLA space */
#define U8152_PLA_BACKUP   0xD000         /* where a running chip keeps its MAC */
#define U8152_PLA_IDR      0xC000         /* ...and where a cold one has it */

struct u8152 {
    struct usb_ep *rx, *tx;
    uint8_t stash[16384];
    int len, off;
    uint64_t polled_ms;
    struct netp_if *nif;
};
static struct u8152 u8;

static int u8152_ocp_read(struct usb_dev *d, uint16_t reg, void *buf, uint16_t n)
{
    return usb_control(d, U8152_REQT_READ, U8152_REQ_GET_REGS, reg, U8152_MCU_PLA, buf, n, 1000);
}

static int u8152_read_mac(struct usb_dev *d, uint8_t mac[6])
{
    uint8_t b[8];
    if (u8152_ocp_read(d, U8152_PLA_BACKUP, b, 8) == 8) { memcpy(mac, b, 6); return 0; }
    if (u8152_ocp_read(d, U8152_PLA_IDR, b, 8) == 8) { memcpy(mac, b, 6); return 0; }
    return -EIO;
}

static int u8152_tx(struct netp_if *n, const void *frame, int len)
{
    (void)n;
    if (!u8.tx) return -ENOBUFS;
    uint32_t act = 0;
    uint8_t hdr[2] = { 0, 0 };            /* the bulk TX carries a 2-byte header */
    if (usb_bulk(u8.tx, hdr, 2, &act, 1000) < 0) return -EIO;
    if (usb_bulk(u8.tx, (void *)frame, len, &act, 4000) < 0) return -EIO;
    return 0;
}

static int u8152_rx(struct netp_if *n, uint8_t *buf, int cap)
{
    (void)n;
    if (u8.off >= u8.len) return 0;
    int take = u8.len - u8.off;
    if (take > cap) take = cap;
    memcpy(buf, u8.stash + u8.off, take);
    u8.off += take;
    return take;
}

static int u8152_rx_ready(struct netp_if *n) { (void)n; return u8.off < u8.len; }
static int u8152_link(struct netp_if *n) { (void)n; return 1; }

static const struct netp_drv u8152_drv = {
    .name = "rtl8152", .tx = u8152_tx, .rx = u8152_rx, .rx_ready = u8152_rx_ready, .link = u8152_link,
};

static int u8152_probe(struct usb_dev *d, struct usb_intf *in)
{
    uint16_t vid = get_le16(d->dd + 8), pid = get_le16(d->dd + 10);
    if (vid != 0x0BDA || (pid != 0xB720 && pid != 0x8152)) return -ENODEV;
    if (u8.nif) return -EBUSY;                            /* one USB card */
    u8.rx = usb_find_ep(d, in, 2, 1);                     /* bulk IN */
    u8.tx = usb_find_ep(d, in, 2, 0);                     /* bulk OUT */
    if (!u8.rx || !u8.tx) return -ENODEV;
    uint8_t mac[6];
    if (u8152_read_mac(d, mac)) {
        klog(KLOG_WARN, "usb: rtl8152: the MAC would not read out of the chip");
        return -EIO;
    }
    if (usb_ep_open(d, in, u8.rx) || usb_ep_open(d, in, u8.tx)) return -EIO;
    xhci_configure(d, (1u << u8.rx->dci) | (1u << u8.tx->dci));
    u8.len = u8.off = 0;
    u8.nif = netp_add_if(&u8152_drv, 0, mac);
    if (!u8.nif) return -ENOSPC;
    klog(KLOG_INFO, "usb: rtl8152 attached as %s", u8.nif->i.name);
    return 0;
}

static void u8152_detach(struct usb_dev *d, struct usb_intf *in)
{
    (void)d; (void)in;
    if (u8.nif) { netp_detach(u8.nif); u8.nif = 0; }
    u8.rx = u8.tx = 0;
}

static void u8152_service(struct usb_dev *d, struct usb_intf *in)
{
    (void)d;
    uint64_t now = clock_ms();
    if (now - u8.polled_ms >= 50) {
        u8.polled_ms = now;
        uint8_t b[2048];
        uint32_t act = 0;
        if (usb_bulk(u8.rx, b, sizeof b, &act, 50) > 0 && act > 2) {
            /* each bulk packet is a 2-byte status header then the frame */
            int room = (int)sizeof u8.stash - u8.len;
            int n = (int)act - 2;
            if (n > room) n = room;
            if (n > 0) {
                memcpy(u8.stash + u8.len, b + 2, n);
                u8.len += n;
                if (u8.off > u8.len) u8.off = u8.len;
            }
        }
    }
    in->want_service = 1;                                 /* keep polling the RX endpoint */
}

static const struct usb_driver rtl8152_usb_driver = { "rtl8152", u8152_probe, u8152_detach, 0, u8152_service };

static int u_init(struct module *self)
{
    usb_add_driver_mod(&rtl8152_usb_driver, self);
    return 0;
}

static void u_exit(struct module *self, int handover)
{
    (void)self;
    (void)handover;
    usb_del_driver(&rtl8152_usb_driver);                  /* detach: its interface leaves net_if */
}

MOD_INFO_BEGIN("r8152", "1.0", "Realtek RTL8152 USB Ethernet")
    .depends = "usbcore",
    .nusb = 2,
    .usb = { { 0x0BDA, 0xB720, MOD_ANY_CLASS, MOD_ANY_CLASS, 0 },
             { 0x0BDA, 0x8152, MOD_ANY_CLASS, MOD_ANY_CLASS, 0 } },
    .init = u_init,
    .exit = u_exit,
MOD_INFO_END
