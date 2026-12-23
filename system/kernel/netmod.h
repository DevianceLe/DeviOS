/* netmod.h -- the network as the module net.ko, and the core's side of it. The core keeps nethook.c: the
 * functions the core and the other modules call by name (the names of net.h, net_priv.h, netpanel.h that
 * kexports*.c export: the NIC drivers' netp_attach, linux.ko's sockets), each handing over to net.ko through
 * the table below, or answering "no network" while there is none. So a driver or a linux.ko built before
 * this one links as before, and the KABI is the same. module.c loads net.ko first of all modules, right
 * before the NIC drivers, from the same folder: the network starts when it always did. Without the file the
 * machine starts, logs and shows the rescue screen, with no network. It is a live module (modlive.h): a new
 * version takes over with the running one's data (addresses, sockets, the console), and one whose data
 * changed shape waits for the next start. RAISE state_version (net_mod.c) when a struct it keeps changes
 * (struct netp_if, struct sock, struct ncl ...) without changing the size of a variable. NETMOD_VERSION:
 * raise it when struct net_ops changes; a net.ko and a core that differ refuse each other (the module stays
 * out, the log says so). An update always brings the core and its modules together. */
#ifndef NETMOD_H
#define NETMOD_H
#include <stdint.h>
#include <stddef.h>
#include "net.h"
#include "net_priv.h"
#include "module.h"

#define NETMOD_VERSION 1

struct net_ops {
    uint32_t version, size;
    /* the NIC drivers (net_priv.h) */
    struct netp_if *(*attach)(const struct netp_drv *drv, const struct pci_dev *d, const uint8_t mac[6], struct module *owner);
    void (*detach)(struct netp_if *n);
    /* the core's own callers */
    void (*flush)(void);
    void (*flush_wait)(uint32_t ms);
    void (*panic_flush)(uint32_t max_ms);
    void (*arm_wol)(void);
    void (*screen_dirty)(int x, int y, int w, int h);
    void (*cmdline_reapply)(void);
    void (*clock_note)(const char *what);
    int  (*wifi_signal)(void);
    /* interfaces */
    int  (*if_count)(void);
    int  (*if_info)(int idx, struct net_ifinfo *out);
    int  (*if_admin)(int idx);
    int  (*if_up)(int idx, int up);
    int  (*if_set_static)(int idx, uint32_t addr, uint32_t netmask, uint32_t gateway, uint32_t dns);
    int  (*if_dhcp)(int idx);
    int  (*wait_configured)(uint32_t timeout_ms);
    /* sockets */
    int  (*icmp_send)(uint32_t dst, const void *icmp, int len);
    net_sock (*socket)(int type);
    int  (*bind)(net_sock s, uint32_t addr, uint16_t port);
    int  (*connect)(net_sock s, uint32_t addr, uint16_t port, uint32_t timeout_ms);
    ssize_t (*send)(net_sock s, const void *buf, size_t n, int flags);
    ssize_t (*recv)(net_sock s, void *buf, size_t n, int flags, uint32_t timeout_ms);
    ssize_t (*sendto)(net_sock s, const void *buf, size_t n, uint32_t addr, uint16_t port);
    ssize_t (*recvfrom)(net_sock s, void *buf, size_t n, int flags, uint32_t timeout_ms, uint32_t *addr, uint16_t *port);
    int  (*shutdown)(net_sock s, int how);
    int  (*close)(net_sock s);
    int  (*sock_poll)(net_sock s);
    int  (*listen)(net_sock s, int backlog);
    net_sock (*accept)(net_sock s, uint32_t *addr, uint16_t *port, uint32_t timeout_ms);
    int  (*sock_info)(net_sock s, struct net_sockinfo *out);
    int  (*sock_list)(net_sock *out, int max);
};

/* net.ko's init: ops (a const object of the module) from now on; 0 or -EPROTO */
int  net_ops_register(struct module *self, const struct net_ops *ops);
void net_ops_unregister(void);           /* it did not start */
#endif /* NETMOD_H */
