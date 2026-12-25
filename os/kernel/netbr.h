/* netbr.h -- the bridge between virtual machines and the network card.
 *
 * net.ko has the bridge (addons/net/net_bridge.c: what it does and what it refuses), linux.ko the programs' side,
 * /dev/net/tun (addons/linux/net_tun.c).  linux.ko finds the table below with mod_symbol(NETBR_SYMBOL): the core knows
 * nothing of either, and with an older net.ko there is no symbol and a program is told that it cannot be done.
 *
 * A tap is a virtual machine's cable: whole Ethernet frames without checksum at the end, 14 to NETBR_FRAME bytes.
 * Everything here runs on CPU 0 and never sleeps.
 *
 * AN UPDATE WHILE A MACHINE RUNS: its tap keeps the table that it was opened with (of the older net.ko, whose code stays
 * in memory), also when linux.ko is the newer one.  So: never move or change a member of struct netbr_ops.  A new one goes
 * to the end, and is called only when t->br->size reaches that far.  (Moved once, in a test: linux.ko crashed at the next
 * frame and the module loader went back to the version before.) */
#ifndef NETBR_H
#define NETBR_H
#include <stdint.h>
#include <stddef.h>

#define NETBR_SYMBOL  "netp_bridge_ops"
#define NETBR_VERSION 1
#define NETBR_FRAME   1518               /* 1514, and 4 more with a VLAN tag */
#define NETBR_STATUS  "/proc/vmnet"      /* text: "card eth0", or "no SENTENCE" for the window; a line for each tap */

struct netbr_tap;
/* several frames of one TCP connection as one piece (recv_big): what struct virtio_net_hdr says about it.  frames 1: a frame as it came */
struct netbr_gso { int frames, v6, hdr_len, size, csum_start, csum_off; };
struct netbr_ops {
    uint32_t version, size;
    /* a new tap on the wired card; the first one switches the bridge on.  want: its name, or "" or "tap%d" for the next
     * free one; name (16 bytes) gets it.  kick(arg): the first frame waits in an empty queue.
     * 0 and *err: -EOPNOTSUPP (no card for it: NETBR_STATUS says why), -EBUSY (the name is taken, or all taps are),
     * -EINVAL (the name), -ENOMEM */
    struct netbr_tap *(*open)(const char *want, char *name, void (*kick)(void *arg), void *arg, int *err);
    void (*close)(struct netbr_tap *t);  /* the last one switches the bridge off */
    int  (*room)(const struct netbr_tap *t, int frames);                 /* 0: a slow card is behind: so many frames later */
    int  (*send)(struct netbr_tap *t, const uint8_t *frame, int len);    /* from the guest: 0, or -EINVAL: not sent */
    int  (*recv)(struct netbr_tap *t, uint8_t *frame, int cap);          /* the guest's next frame: its length, 0: none */
    int  (*waiting)(const struct netbr_tap *t);                          /* frames for the guest */
    /* as recv, but what waits for the same TCP connection comes in one piece, of at most cap bytes (up to 64 KB and headers).
     * kinds: 1 the guest takes pieces of TCP over IPv4, 2 over IPv6.  The sum in the piece's TCP header is that of the pseudo header alone. */
    int  (*recv_big)(struct netbr_tap *t, uint8_t *frame, int cap, int kinds, struct netbr_gso *g);
};
#endif /* NETBR_H */
