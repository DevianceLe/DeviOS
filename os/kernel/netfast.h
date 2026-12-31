/* netfast.h -- smp-net: TCP without the kernel's lock, between net.ko and linux.ko (both add-ons; not part of
 * the KABI: no core file includes it).  docs/smp-net.md has the design, the lock order and the numbers.
 *
 * net.ko keeps its state under one lock of its own, the network's lock (net_fast.c).  The kernel-task world (the main loop's
 * pass, the old way of every system call, the pollers) takes it inside every entry into net.ko, after the kernel's lock.
 * The calls below take it WITHOUT the kernel's lock, from the CPU of the thread that asks (linux.ko's lanes, ux_lane.c):
 *   LOCK ORDER: the kernel's lock, the network's lock, ln_lock, fw_lock.  Nobody takes the kernel's lock while holding the
 *   network's lock, and nobody calls one of these while holding ln_lock or fw_lock.
 * Each call answers NF_BUSY when it cannot do the call now (the lock stayed taken for a while, the socket is not one for this
 * way, the fast way is switched off, the route leaves through a VPN, a virtual machines' bridge or a card that is not on the
 * fast list): the caller then does the whole call the old way, nothing happened yet.
 *
 * Who wakes whom: net.ko calls the kick function (kick_set) for a socket whose data, room or state changed, with the
 * network's lock held, from whatever CPU took the frame in (its own CPU for the network, or the main loop).  It must be
 * short and take no lock but ln_lock/fw_lock (linux.ko: ln_wake). */
#ifndef NETFAST_H
#define NETFAST_H
#include <stdint.h>
#include <stddef.h>

#define NETFAST_VERSION 1
#define NETFAST_SYMBOL  "netp_fast_tab"           /* net.ko's table (MOD_EXPORT): a live net.ko keeps its address */
#define NETFAST_SETTER  "ux_set_netfast"          /* linux.ko's: net.ko hands its table over at each start, 0 when it goes */
#define NF_BUSY         (-1000)

struct netp_fast {
    uint32_t version, size;
    /* the connection ns now stands for, to be named in the other calls: a socket slot can be another connection later.
     * 0: not a connected TCP socket (or NF_BUSY). Then only
     * empty answers, the other calls say NF_BUSY at once (without the lock, for a second after a look found it so) */
    uint64_t (*ident)(int ns);
    /* up to n bytes into buf (a kernel buffer): how many, -EAGAIN when none wait, NF_BUSY for the old way (an error, the
     * end of the stream, another connection).  all (MSG_WAITALL): n bytes or -EAGAIN, unless the stream has ended */
    long (*recv)(int ns, uint64_t id, void *buf, size_t n, int all);
    /* n bytes from buf into the send ring; all: everything or nothing (-EAGAIN) */
    long (*send)(int ns, uint64_t id, const void *buf, size_t n, int all);
    /* NET_POLL* bits (net.h), or NF_BUSY */
    int  (*poll)(int ns, uint64_t id);
    /* who hears that a socket changed (0: nobody) */
    void (*kick_set)(void (*fn)(int ns));
    /* take what the cards received, now (a CPU that would wait anyway); 1 if something came */
    int  (*rx_now)(void);
    /* without the lock: 1 when there is certainly nothing to read now (a program that asks again and again without waiting
     * need not take the lock each time), 0 when it does not know */
    int  (*empty)(int ns, uint64_t id);
    /* 1 when recv(n, all) would answer now (n bytes wait, the stream ended, an error), 0 when not, NF_BUSY: a thread parked
     * in MSG_WAITALL looks with it, so that a part already there does not wake it again and again */
    int  (*will)(int ns, uint64_t id, size_t n);
};
#endif
