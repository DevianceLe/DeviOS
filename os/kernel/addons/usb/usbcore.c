/* usbcore.c -- the USB core as a module, "usbcore".
 *
 * The xHCI controller driver (xhci.c) and the USB core (usb.c: enumeration,
 * hubs, transfers, hot-plug, lsusb) are compiled into this one module.  The
 * core loads it from /lib/modules/<abi>/ when the PCI bus has a USB host
 * controller (class 0C/03; probe takes the xHCI ones, prog-if 30), right after
 * the root is mounted.  The rescue screen does not need it: the test laptop's own
 * keyboard is PS/2 (ps2.c, in the core).
 *
 * Its API (usb.h) is exported to the USB driver modules by name (MOD_EXPORT
 * below):  The names are the ones the core used to export, so
 * a driver module built before this one still links (once usbcore is loaded).
 *
 * Updating it: usbcore has MOD_F_CASCADE, so a reload (an update of its file,
 * or modreload usbcore) first unloads the driver modules that use it, then
 * reloads usbcore, then loads them again.  The controllers are reset and every
 * device is enumerated again (in QEMU: a 3 ms pause, the keyboard, tablet and
 * stick back 250 ms later; a mounted stick is unmounted and mounted again, as
 * on a re-plug).  A driver whose busy hook refuses, or a module that is used
 * by others, stops the reload: the update then takes over at the next start.
 *
 * Also here, from net_if.c: the re-check of empty root ports for the test laptop's
 * USB RTL8152 NIC ("net: usb rescan ..."). */
#define USB_MODULE 1
#include "module.h"
#include "drvmod.h"
#include "proc.h"

static struct module *usb_self;

#include "xhci.c"
#include "usb.c"

/* ------------------------------------------- from net_if.c
 * The test laptop's second NIC is a Realtek RTL8152 on USB.  The first enumeration
 * pass runs at boot; a device that becomes ready late, or a root port the first
 * pass saw empty, is re-checked here so it is not lost for the whole boot.  When
 * the device is simply not on the bus, say so once in plain English. */
static uint64_t nic_rescan_ms;
static int nic_rescan_passes, nic_absent_said;
static int usb_rescan_nics(void *arg)
{
    (void)arg;
    uint64_t now = clock_ms();
    if (!nic_rescan_ms) nic_rescan_ms = now;
    if (nic_rescan_passes < 2) {
        if (now - nic_rescan_ms < (nic_rescan_passes ? 30000 : 5000)) return 0;
    } else if (now - nic_rescan_ms < 60000) return 0;
    nic_rescan_ms = now;
    nic_rescan_passes++;
    int checked = 0, empty = 0;
    for (int i = 0; i < xhci_nctl; i++) {
        struct xhci *hc = xhci_ctl[i];
        if (!hc || hc->dead) continue;
        for (int p = 1; p <= hc->nports; p++) {
            if (hc->port_dev[p - 1]) continue;
            checked++;
            if (xhci_portsc(hc, p) & 1) { empty++; usb_mark_root_pending(hc, p); }
        }
    }
    static int was_checked = -1;                 /* sweep3: every minute for ever, the same line: now only what changed */
    if (nic_rescan_passes <= 2 || empty || checked != was_checked)
        klog(KLOG_INFO, "net: usb rescan %d: %d root port%s checked, %d connected without a device",
             nic_rescan_passes, checked, checked == 1 ? "" : "s", empty);
    was_checked = checked;
    if (!nic_absent_said) {
        int seen = 0;
        for (struct usb_dev *d = usb_devs; d; d = d->next)
            if (get_le16(d->dd + 8) == 0x0BDA && (get_le16(d->dd + 10) == 0xB720 || get_le16(d->dd + 10) == 0x8152))
                seen = 1;
        if (!seen) {
            nic_absent_said = 1;
            klog(KLOG_INFO, "net: the USB network card (RTL8152) is not on the USB bus: no eth1 can come up "
                 "until the controller reports the device (its root port shows nothing plugged)");
        }
    }
    return 0;
}

/* "init done" all the same, as the core's usb_init said */
static int usb_none(void *arg)
{
    (void)arg;
    if (!init_logged && !xhci_nctl && !enum_running && !usb_kick) {
        usb_first_ms = (uint32_t)(clock_ms() - init_t0);
        init_logged = 1;
        klog(KLOG_INFO, "usb: init done, no xHCI controller, %u ms", (unsigned)usb_first_ms);
    }
    return 0;
}

/* ------------------------------------------------------------ the module */
static int uc_init(struct module *self)
{
    usb_self = self;
    init_t0 = clock_ms();
    ptext_add(&lsusb_file, self);
    ptext_add(&usbstate_file, self);    /* bootsettle: /proc/usbcore */
    mod_poller_add(self, usb_poller, 0);
    mod_poller_add(self, usb_rescan_nics, 0);
    mod_poller_add(self, usb_none, 0);
    mod_on_gone(usb_mod_gone);          /* dropped by the core when usbcore goes (its code) */
    return 0;
}

static int uc_probe(struct module *self, const struct pci_dev *p)
{
    (void)self;
    if (p->prog_if != 0x30) {                           /* UHCI, OHCI, EHCI, a USB4 router: not driven */
        klog(KLOG_INFO, "usb: %02x:%02x.%u %04x:%04x is USB of another kind (prog-if %02x): not driven", p->bus, p->dev,
             p->fn, p->vendor, p->device, p->prog_if);
        return -ENODEV;
    }
    if (xhci_nctl >= XHCI_MAX) {
        klog(KLOG_WARN, "usb: %02x:%02x.%u %04x:%04x LEFT OUT: usbcore drives %d xHCI controllers at most; nothing on its "
             "ports works", p->bus, p->dev, p->fn, p->vendor, p->device, XHCI_MAX);
        return -ENOSPC;
    }
    int n0 = xhci_nctl, rc = xhci_start(p, xhci_nctl + 1);
    if (rc || xhci_nctl == n0) return rc ? rc : -ENODEV;
    struct xhci *hc = xhci_ctl[xhci_nctl - 1];
    hc->port_pending = hc->nports >= 64 ? ~0ull : (1ull << hc->nports) - 1;
    usb_kick = 1;                                       /* the poller starts the task */
    return 0;
}

/* a controller goes: halt it first (no DMA, no commands), then let its
 * devices go (their drivers' detach), then its memory */
static void uc_remove(struct module *self, const struct pci_dev *p, int handover)
{
    (void)self;
    (void)handover;
    for (int i = 0; i < xhci_nctl; i++) {
        struct xhci *hc = xhci_ctl[i];
        if (hc->pci != p) continue;
        int ndev = 0;
        if (!hc->dead) hc->dead = 2;                    /* no command reaches it from here on */
        for (int port = 0; port < hc->nports; port++)
            if (hc->port_dev[port]) { usb_detach(hc->port_dev[port], 0); ndev++; }
        xhci_stop(hc);
        klog(KLOG_INFO, "usb: bus %d let go (%d device%s on its root ports)", hc->bus, ndev, ndev == 1 ? "" : "s");
    }
}

static void uc_exit(struct module *self, int handover)
{
    (void)self;
    (void)handover;
    usb_reap();
    int left = 0;
    for (struct usb_dev *d = usb_devs; d; d = d->next) left++;
    for (int i = 0; i < xhci_nctl; i++) kmfree(xhci_ctl[i]);
    xhci_nctl = 0;
    if (left) klog(KLOG_WARN, "usb: %d device%s still in a call; their memory is kept", left, left == 1 ? "" : "s");
}

/* the API the USB driver modules link against (usb.h) */
MOD_EXPORT(usb_devs)
MOD_EXPORT(usb_add_driver)
MOD_EXPORT(usb_add_driver_mod)
MOD_EXPORT(usb_del_driver)
MOD_EXPORT(usb_bulk)
MOD_EXPORT(usb_control)
MOD_EXPORT(usb_submit)
MOD_EXPORT(usb_clear_halt)
MOD_EXPORT(usb_ep_open)
MOD_EXPORT(usb_find_ep)
MOD_EXPORT(usb_sleep)
MOD_EXPORT(usb_wait)
MOD_EXPORT(usb_dma)
MOD_EXPORT(usb_dmafree)
MOD_EXPORT(usb_service_kick)
MOD_EXPORT(usb_init_done)
MOD_EXPORT(usb_dev_count)
MOD_EXPORT(usb_lsusb)
MOD_EXPORT(usb_speed_name)
MOD_EXPORT(usb_iso_alloc)
MOD_EXPORT(usb_iso_free)
MOD_EXPORT(usb_iso_get_stats)
MOD_EXPORT(usb_iso_start)
MOD_EXPORT(usb_iso_stop)
MOD_EXPORT(usb_iso_set_len)              /* usbfix: isochronous OUT (snd-usb-audio) */
MOD_EXPORT(xhci_configure)
MOD_EXPORT(xhci_configure_ep)
MOD_EXPORT(xhci_abort_xfer)
MOD_EXPORT(xhci_ep_recover)
MOD_EXPORT(xhci_ctl)
MOD_EXPORT(xhci_nctl)

MOD_INFO_BEGIN("usbcore", "1.0", "USB: xHCI controllers, hubs, enumeration, hot-plug, lsusb")
    .flags = MOD_F_CASCADE,
    .npci = 1,
    .pci = { { MOD_ANY_ID, MOD_ANY_ID, 0x0C, 0x03, 0 } },
    .init = uc_init,
    .exit = uc_exit,
    .probe = uc_probe,
    .remove = uc_remove,
MOD_INFO_END
