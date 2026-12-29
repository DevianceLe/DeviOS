/* btctl.h -- the Bluetooth controllers' device, /dev/hci0 .. /dev/hci3: what the btusb add-on
 * (kernel/addons/usb/btusb.c) and the Bluetooth daemon dvbt (user/bt) share.  docs/bluetooth.md.
 *
 * The node carries HCI packets in H4 framing: one packet type byte, then the packet as the
 * Bluetooth Core specification (Vol 4 Part E, section 5.4) lays it out.
 *   write()  one packet a call: BT_H4_CMD goes to the controller on USB endpoint 0, BT_H4_ACL on the
 *            bulk OUT endpoint.  Synchronous: it returns when the controller took it (the packet's
 *            length) or with -errno (-ETIMEDOUT, -EPIPE a stall, -ENODEV unplugged).
 *   read()   whole packets, BT_H4_EVT and BT_H4_ACL, as many as fit in the buffer.  It blocks up to
 *            250 ms (then -EAGAIN), not at all with O_NONBLOCK; poll() says POLLIN while one waits.
 *   ioctl    BTCTL_INFO and BTCTL_MODE below (Linux numbering, type 'B').
 * One program may have a node open at a time (-EBUSY); mode 0600 (root).  An unplugged controller's
 * open file gets -ENODEV from every call, and poll() POLLHUP.
 */
#ifndef BTCTL_H
#define BTCTL_H
#include <stdint.h>

#define BT_H4_CMD 0x01
#define BT_H4_ACL 0x02
#define BT_H4_EVT 0x04

#define BTCTL_MAX 4                       /* /dev/hci0 .. hci3 */

struct btctl_info {
    uint16_t vendor, product;             /* USB ids */
    uint8_t  bus, speed;                  /* "Bus 001"; USB_SPEED_* (usb.h) */
    uint8_t  mode, pad;                   /* BTCTL_M_* in force */
    char     place[16];                   /* the USB place, "1-3.2" */
    char     product_name[48];            /* the device's own name for itself, may be empty */
    uint32_t rx_events, rx_acl, tx_cmds, tx_acl;
    uint32_t dropped;                     /* packets lost because nobody read them in time */
    uint32_t errors;                      /* transfer errors (each one recovered) */
};

/* Intel's bootloader (Linux btusb: INTEL_BOOTLOADER): during the firmware download the controller
 * sends its events on the bulk IN endpoint too, and takes command FC09 (Secure Send) on bulk OUT. */
#define BTCTL_M_BULKEVT 0x01
#define BTCTL_M_BULKCMD 0x02

#define BTCTL_IOC(dir, nr, sz) (((uint32_t)(dir) << 30) | ((uint32_t)(sz) << 16) | ((uint32_t)'B' << 8) | (nr))
#define BTCTL_INFO BTCTL_IOC(2, 1, sizeof(struct btctl_info))    /* _IOR: struct btctl_info */
#define BTCTL_MODE BTCTL_IOC(0, 2, 0)                            /* _IO: arg = BTCTL_M_* */

#endif /* BTCTL_H */
