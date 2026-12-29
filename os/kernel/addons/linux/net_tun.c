/* net_tun.c -- /dev/net/tun, a virtual machine's network cable (part of linux.ko, linux_mod.c includes it).
 *
 * The program's side of net.ko's bridge (netbr.h; addons/net/net_bridge.c says what a guest may do).  QEMU:
 *
 *   -netdev tap,id=lan,ifname=tap0,script=no,downscript=no -device virtio-net-pci,netdev=lan,mac=...,addr=0x3
 *
 * (no vhost=on, no queues=: there is neither).  TUNSETIFF puts the tap on the bridge at once: no script, no "br0".  When
 * the computer has no card for it, it answers EOPNOTSUPP, and the first line of /proc/vmnet is the sentence for the user.
 * The tap goes with the last descriptor of its open file, so also with a program that dies.
 *
 * Open: programs of the owner (root).  A program behind the fence cannot (ux_fence.c allows devices by name).
 *
 * WHAT IT IS: IFF_TAP | IFF_NO_PI, with or without IFF_VNET_HDR, one queue.  No packet information in front of a tap's
 * frames, no several queues, nothing that stays when the program has gone: EINVAL, and TUNGETFEATURES does not name them.
 *
 * IFF_TUN (windscribe): a VPN's interface, IPv4 packets without Ethernet, with the 4 bytes of packet information in front
 * or without them (IFF_NO_PI).  The interface is net.ko's (netvpn.h, addons/net/net_vpn.c): tun0 with an address of its
 * own, routes and rules (netlink: ux_netlink.c).  IFF_VNET_HDR is taken and left out: TUNGETIFF does not have it, so a
 * program that looks (wireguard-go) reads and writes whole packets.  A write of nothing answers EINVAL while the
 * interface is up and EIO while it is down (wireguard-go asks so).  Reads end with EIO when `ip link del` took it.
 *
 * IFF_VNET_HDR: a struct virtio_net_hdr (10 bytes, or 12 and more by TUNSETVNETHDRSZ) is in front of each frame.
 *  - From the guest it may ask for the two things that a network card does for a Linux guest: complete the checksum
 *    (NEEDS_CSUM), and cut a TCP piece of up to 64 KB into frames (GSO_TCPV4, GSO_TCPV6).  Both are done here, in memory.
 *    UDP pieces (UFO, USO) are not: TUNSETOFFLOAD with them is EINVAL, which is how QEMU finds out.
 *  - To the guest: whole frames with whole checksums, and it is zero.  When the guest takes pieces of TCP (it says so with
 *    TUNSETOFFLOAD), frames of one connection that wait together come as one piece of up to 64 KB (net_bridge.c,
 *    br_recv_big), with the header filled in as Linux does it: NEEDS_CSUM, GSO_TCPV4 or GSO_TCPV6.
 *
 * Reading gives one frame or piece per call, writing takes one; a frame that is refused is EINVAL and does nothing.  poll, select
 * and epoll wake at once: it is a kernel object (kobj.h), not a file. */
#include "netbr.h"
#include "netvpn.h"
#include "module.h"

#define TUN_DEV      "/dev/net/tun"
#define TF_TUN       0x0001u
#define TF_TAP       0x0002u
#define TF_NO_PI     0x1000u
#define TF_ONE_QUEUE 0x2000u              /* old, means nothing */
#define TF_VNET_HDR  0x4000u
#define TF_ALL       (TF_TUN | TF_TAP | TF_NO_PI | TF_ONE_QUEUE | TF_VNET_HDR)
#define TF_KINDS     16                    /* flags from this bit on: the pieces the guest takes (netbr.h, recv_big's kinds) */
#define TUN_HDR_MAX  64
#define TUN_EBADFD   77                                  /* EBADFD: no TUNSETIFF yet */
#define TUN_MAX      (TUN_HDR_MAX + 65536 + 64)          /* a TCP piece of 64 KB with its headers */
#define TUN_MSS_MIN  88                                  /* as Linux: 64 KB never become tens of thousands of frames */

struct tun {
    const struct netbr_ops *br;
    struct netbr_tap *tap;                /* 0 until TUNSETIFF */
    char name[16];
    uint32_t flags, hdr, seq_in;
    int need;                             /* the frames of a write that has to wait for a slow card (netbr.h: room) */
    int sndbuf;
    struct waitq q;
    int busy;                             /* buf is in use: a copy from the program can wait for the disk */
    uint8_t *buf;                         /* TUN_MAX: what a write brings */
    uint8_t seg[NETBR_FRAME];
    const struct netvpn_ops *vpn;         /* windscribe: IFF_TUN, a VPN's interface (netvpn.h); 0: a tap */
    struct netvpn_tun *vt;
    uint32_t pi;                          /* 4: packet information in front of each packet (no IFF_NO_PI) */
};
static int tun_set(const struct tun *t) { return t->tap || t->vt; }
/* tun_n (linux_fs.c): the open ones; ux_sys_file looks only then */

/* ---------------------------------------------------------- checksums */
/* the sum of len bytes, as the processor reads words; tun_fold makes the 16 bits that go into a packet as they are */
static uint64_t tun_sum(const uint8_t *p, int len, uint64_t s)
{
    uint32_t v;
    for (; len >= 4; p += 4, len -= 4) { memcpy(&v, p, 4); s += v; }
    if (len >= 2) { s += (uint32_t)p[0] | (uint32_t)p[1] << 8; p += 2; len -= 2; }
    if (len) s += p[0];
    return s;
}
static uint16_t tun_fold(uint64_t s)
{
    s = (s & 0xFFFFFFFFu) + (s >> 32);
    s = (s & 0xFFFFFFFFu) + (s >> 32);
    s = (s & 0xFFFF) + (s >> 16);
    s = (s & 0xFFFF) + (s >> 16);
    s = (s & 0xFFFF) + (s >> 16);
    return (uint16_t)~s;
}
static void tun_put_sum(uint8_t *p, uint16_t c) { p[0] = (uint8_t)c; p[1] = (uint8_t)(c >> 8); }

/* ------------------------------------------------------- a piece of TCP */
/* f: Ethernet, IP and TCP headers (hl bytes in all) and data; out it goes in frames of at most mss bytes of data */
static int tun_segments(struct tun *t, const uint8_t *f, int len, int v6, int ecn, int mss)
{
    int l3 = get_be16(f + 12) == 0x8100 ? 18 : 14;
    if (len < l3 + 40 || get_be16(f + l3 - 2) != (v6 ? 0x86DD : 0x0800) || (f[l3] >> 4) != (v6 ? 6 : 4)) return -EINVAL;
    int ihl = v6 ? 40 : (f[l3] & 15) * 4, l4 = l3 + ihl;
    if (ihl < 20 || (v6 ? f[l3 + 6] : f[l3 + 9]) != 6 || len < l4 + 20) return -EINVAL;
    int thl = (f[l4 + 12] >> 4) * 4, hl = l4 + thl;
    if (thl < 20 || len < hl || mss < TUN_MSS_MIN || hl + mss > l3 + 1500) return -EINVAL;
    uint32_t seq = get_be32(f + l4 + 4);
    uint16_t id = v6 ? 0 : get_be16(f + l3 + 4);
    uint8_t *s = t->seg, *ip = s + l3, *tcp = s + l4;
    int rc = 0;
    for (int off = hl, k = 0; k == 0 || off < len; off += mss, k++) {
        int d = len - off < mss ? len - off : mss, last = off + d >= len;
        memcpy(s, f, (size_t)hl);
        memcpy(s + hl, f + off, (size_t)d);
        if (v6) put_be16(ip + 4, (uint16_t)(thl + d));
        else {
            put_be16(ip + 2, (uint16_t)(ihl + thl + d));
            put_be16(ip + 4, (uint16_t)(id + k));
            put_be16(ip + 10, 0);
            tun_put_sum(ip + 10, tun_fold(tun_sum(ip, ihl, 0)));
        }
        put_be32(tcp + 4, seq + (uint32_t)(off - hl));
        if (!last) tcp[13] &= (uint8_t)~0x09;             /* FIN and PSH: with the last one */
        if (ecn && k) tcp[13] &= (uint8_t)~0x80;          /* CWR: with the first one */
        put_be16(tcp + 16, 0);
        uint8_t ps[4] = { 0, 6, (uint8_t)((thl + d) >> 8), (uint8_t)(thl + d) };
        uint64_t sum = tun_sum(ps, 4, tun_sum(v6 ? ip + 8 : ip + 12, v6 ? 32 : 8, 0));
        tun_put_sum(tcp + 16, tun_fold(tun_sum(tcp, thl + d, sum)));
        rc = t->br->send(t->tap, s, hl + d);
        if (rc) break;
    }
    return rc;
}

/* ------------------------------------------------------------ the object */
static void tun_kick(void *arg)
{
    struct tun *t = arg;
    t->seq_in++;
    waitq_wake_all(&t->q);
    kpoll_kick_obj(t);
}

/* b is the kernel's own copy, and may be changed */
static ssize_t tun_write(void *o, const void *b, size_t n, int ff)
{
    struct tun *t = o;
    uint8_t *h = (uint8_t *)(uintptr_t)b, *f = h + t->hdr;
    if (t->vt) {                                          /* windscribe: an IPv4 packet for DeviOS */
        int st = t->vpn->state(t->vt);
        if (st < 0) return -EIO;
        if (n <= t->pi) return st ? -EINVAL : -EIO;
        if (n > t->pi + NETVPN_MTU_MAX) return -EINVAL;
        int rc = t->vpn->send(t->vt, h + t->pi, (int)(n - t->pi));
        return rc ? rc : (ssize_t)n;
    }
    if (!t->tap) return -TUN_EBADFD;
    if (n < t->hdr + 14u || n > TUN_MAX) return -EINVAL;
    int len = (int)(n - t->hdr), gso = 0, rc, k = 1;
    if (t->hdr && h[1] && get_le16(h + 4) >= TUN_MSS_MIN) k = len / get_le16(h + 4) + 1;
    while (!t->br->room(t->tap, t->need = k)) {
        if (ff & O_NONBLOCK) return -EAGAIN;
        rc = ux_wait(&t->q, 2);
        if (rc == -EINTR) return rc;
    }
    t->need = 1;
    if (t->hdr) {
        uint32_t start = get_le16(h + 6), at = start + get_le16(h + 8);
        gso = h[1] & 0x7F;
        if (gso != 0 && gso != 1 && gso != 4) return -EINVAL;
        if (gso) rc = tun_segments(t, f, len, gso == 4, h[1] & 0x80, get_le16(h + 4));
        else if (h[0] & 1) {                              /* NEEDS_CSUM: the field holds the sum of what is not in the packet's own part */
            if (len > NETBR_FRAME || start < 14 || at + 2 > (uint32_t)len) return -EINVAL;
            uint16_t c = tun_fold(tun_sum(f + start, len - (int)start, 0));
            tun_put_sum(f + at, c ? c : 0xFFFF);
        }
    }
    if (!gso) rc = t->br->send(t->tap, f, len);
    return rc ? rc : (ssize_t)n;
}

static ssize_t tun_read(void *o, void *b, size_t n, int ff)
{
    struct tun *t = o;
    if (t->vt) {                                          /* windscribe: DeviOS's next IPv4 packet */
        uint8_t *p = b;
        if (n <= t->pi) return -EINVAL;
        for (;;) {
            int len = t->vpn->recv(t->vt, p + t->pi, n - t->pi > NETVPN_MTU_MAX ? NETVPN_MTU_MAX : (int)(n - t->pi));
            if (len < 0) return len;
            if (len) {
                if (t->pi) { p[0] = p[1] = 0; p[2] = 0x08; p[3] = 0; }      /* flags 0, ETH_P_IP */
                return (ssize_t)(t->pi + (uint32_t)len);
            }
            if (ff & O_NONBLOCK) return -EAGAIN;
            int r = ux_wait(&t->q, 0);
            if (r == -EINTR || r == -EAGAIN) return r;
        }
    }
    if (!t->tap) return -TUN_EBADFD;
    if (n < t->hdr + 14u) return -EINVAL;
    for (;;) {
        uint8_t *h = b;
        struct netbr_gso g = { 1, 0, 0, 0, 0, 0 };
        int kinds = t->hdr ? (int)(t->flags >> TF_KINDS) : 0;
        int len = kinds && n > t->hdr + NETBR_FRAME ? t->br->recv_big(t->tap, h + t->hdr, n > TUN_MAX ? TUN_MAX - (int)t->hdr : (int)(n - t->hdr), kinds, &g)
                : t->br->recv(t->tap, h + t->hdr, n - t->hdr > NETBR_FRAME ? NETBR_FRAME : (int)(n - t->hdr));
        if (len) {
            memset(h, 0, t->hdr);
            if (g.frames > 1) {
                h[0] = 1;                                 /* NEEDS_CSUM */
                h[1] = g.v6 ? 4 : 1;
                put_le16(h + 2, (uint16_t)g.hdr_len);
                put_le16(h + 4, (uint16_t)g.size);
                put_le16(h + 6, (uint16_t)g.csum_start);
                put_le16(h + 8, (uint16_t)g.csum_off);
            }
            return (ssize_t)t->hdr + len;
        }
        if (ff & O_NONBLOCK) return -EAGAIN;
        int r = ux_wait(&t->q, 0);
        if (r == -EINTR || r == -EAGAIN) return r;
    }
}

static int tun_poll(void *o)
{
    struct tun *t = o;
    if (t->vt) return t->vpn->state(t->vt) < 0 ? KP_ERR | KP_IN | KP_RDNORM : KP_OUT | KP_WRNORM | (t->vpn->waiting(t->vt) ? KP_IN | KP_RDNORM : 0);
    if (!t->tap) return KP_ERR;
    return (t->br->room(t->tap, t->need) ? KP_OUT | KP_WRNORM : 0) | (t->br->waiting(t->tap) ? KP_IN | KP_RDNORM : 0);
}
static int tun_slow(void *o)              /* nothing tells when a card has room again: who waits for that looks every few ms */
{
    struct tun *t = o;
    return t->tap && !t->br->room(t->tap, t->need);
}
static uint32_t tun_seq(void *o, int out) { return out ? 0 : ((struct tun *)o)->seq_in; }
static int tun_stat(void *o, struct vfs_stat *st) { (void)o; st->mode = S_IFCHR | 0600; st->rdev = (10u << 8) | 200; return 0; }
static void tun_release(void *o)
{
    struct tun *t = o;
    if (t->tap) t->br->close(t->tap);
    if (t->vt) t->vpn->close(t->vt);
    tun_n--;
    kmfree(t->buf);
    kmfree(t);
}
const struct kobj_ops tun_ops = {
    .name = TUN_DEV, .kind = KO_EVENTFD,                  /* as eventfd: a kick names the object, so only its waiters wake (proc_pfile_kobj) */
    .read = tun_read, .write = tun_write, .poll = tun_poll, .stat = tun_stat, .release = tun_release, .seq = tun_seq, .slow = tun_slow,
};

/* linux_fs.c: open("/dev/net/tun") */
static long tun_open(int kf, int cloexec)
{
    if ((kf & O_ACCMODE) != O_RDWR) return -EACCES;
    struct tun *t = kzalloc(sizeof *t);
    if (t) t->buf = kmalloc(TUN_MAX);
    if (!t || !t->buf) { kmfree(t); return -ENOMEM; }
    t->sndbuf = 0x7FFFFFFF;
    int fd = proc_fd_new_obj(&tun_ops, t, kf & (O_RDWR | O_NONBLOCK), cloexec);
    if (fd < 0) { kmfree(t->buf); kmfree(t); }
    else tun_n++;
    return fd;
}

/* ------------------------------------------------------------ the ioctls */
static long tun_set_if(struct tun *t, uint8_t *r)
{
    uint32_t fl = get_le16(r + 16);
    char want[17];
    int e = 0;
    if (tun_set(t)) return -EINVAL;
    memcpy(want, r, 16);
    want[16] = 0;
    if ((fl & (TF_TUN | TF_TAP)) == TF_TUN && !(fl & ~TF_ALL)) {         /* windscribe: a VPN's interface */
        const struct netvpn_ops *vp = mod_symbol(NETVPN_SYMBOL);
        if (!vp || vp->version != NETVPN_VERSION || vp->size < sizeof *vp) return -EOPNOTSUPP;
        t->vt = vp->open(want, t->name, tun_kick, t, &e);
        if (!t->vt) return e ? e : -ENOMEM;
        t->vpn = vp;
        t->flags = fl & (TF_TUN | TF_NO_PI);              /* IFF_VNET_HDR left out: whole packets (TUNGETIFF says so) */
        t->hdr = 0;
        t->pi = fl & TF_NO_PI ? 0 : 4;
        memset(r, 0, 16);
        strlcpy((char *)r, t->name, 16);
        kpoll_kick_obj(t);
        return 0;
    }
    if ((fl & (TF_TAP | TF_NO_PI)) != (TF_TAP | TF_NO_PI) || (fl & ~TF_ALL) || (fl & TF_TUN)) return -EINVAL;
    const struct netbr_ops *br = mod_symbol(NETBR_SYMBOL);      /* netbr.h: what is in it never moves */
    if (!br || br->version != NETBR_VERSION || br->size < offsetof(struct netbr_ops, recv_big)) return -EOPNOTSUPP;
    t->tap = br->open(want, t->name, tun_kick, t, &e);
    if (!t->tap) return e;
    t->br = br;
    t->flags = fl;
    t->hdr = fl & TF_VNET_HDR ? 10 : 0;
    memset(r, 0, 16);
    strlcpy((char *)r, t->name, 16);
    kpoll_kick_obj(t);
    return 0;
}

/* linux_fs.c: an ioctl on an object; -ENOSYS: not a tap's */
long tun_ioctl(struct uthread *ut, int fd, uint32_t req, uint64_t arg)
{
    void *o = 0;
    if (!tun_n || proc_fd_ops(fd, &o) != &tun_ops || (req >> 8 & 0xFF) != 'T' || (req & 0xFF) < 200) return -ENOSYS;
    struct tun *t = o;
    struct mm *mm = MM(ut);
    uint8_t r[40];
    int v = 0;
    switch (req) {
    case 0x400454CA:                                      /* TUNSETIFF */
    case 0x800454D2: {                                    /* TUNGETIFF */
        long e = 0;
        if (ucopy_in(mm, r, arg, sizeof r, 1)) return -EFAULT;
        if (proc_fd_ops(fd, &o) != &tun_ops || o != t) return -EBADF;       /* closed while the copy waited */
        if (req == 0x400454CA) e = tun_set_if(t, r);
        else if (!tun_set(t)) e = -TUN_EBADFD;
        else {
            memset(r, 0, sizeof r);
            strlcpy((char *)r, t->name, 16);
            put_le16(r + 16, (uint16_t)t->flags);
        }
        return e ? e : ucopy_out(mm, arg, r, sizeof r, 1) ? -EFAULT : 0; }
    case 0x800454CF: v = (int)TF_ALL; goto out;           /* TUNGETFEATURES */
    case 0x800454D7: v = (int)t->hdr; goto out;           /* TUNGETVNETHDRSZ */
    case 0x800454D3: v = t->sndbuf; goto out;             /* TUNGETSNDBUF */
    case 0x800454DD: v = 1; goto out;                     /* TUNGETVNETLE */
    case 0x400454D0:                                      /* TUNSETOFFLOAD: checksums, TCPv4, TCPv6, ECN */
        if (!tun_set(t)) return -TUN_EBADFD;
        if (arg & ~0xFull) return -EINVAL;
        if (t->vt) return 0;                              /* a VPN's packets come whole: nothing to do */
        v = (arg & 1) && t->br->size >= sizeof *t->br ? (int)(arg >> 1 & 3) : 0;
        t->flags = (t->flags & 0xFFFF) | (uint32_t)v << TF_KINDS;
        return 0;
    case 0x400454C8: return 0;                            /* TUNSETNOCSUM: nothing on Linux too */
    case 0x400454CB: return arg ? -EINVAL : 0;            /* TUNSETPERSIST: a tap goes with its program */
    case 0x400454CC: case 0x400454CE: return 0;           /* TUNSETOWNER, TUNSETGROUP (openvpn --user): the owner's anyway */
    case 0x400454D8: case 0x400454D4: case 0x400454DC:
        if (ucopy_in(mm, &v, arg, 4, 1)) return -EFAULT;
        if (proc_fd_ops(fd, &o) != &tun_ops || o != t) return -EBADF;
        if (req == 0x400454D8) {                          /* TUNSETVNETHDRSZ */
            if (!tun_set(t)) return -TUN_EBADFD;
            if (!(t->flags & TF_VNET_HDR) || v < 10 || v > TUN_HDR_MAX) return -EINVAL;
            t->hdr = (uint32_t)v;
        } else if (req == 0x400454D4) {                   /* TUNSETSNDBUF: a frame is out when write returns, nothing piles up */
            if (v <= 0) return -EINVAL;
            t->sndbuf = v;
        } else if (req == 0x400454DC) return v ? 0 : -EINVAL;               /* TUNSETVNETLE: the header is little-endian, always */
        return 0;
    }
    return -ENOTTY;
out:
    return ucopy_out(mm, arg, &v, 4, 1) ? -EFAULT : 0;
}

/* ------------------------------------------------------------ whole frames */
/* read, write, readv and writev: a call is one frame, however many parts the program has it in (do_iov would make each
 * part a frame of its own).  -ENOSYS: not a tap */
long tun_rw(struct uthread *ut, int nr, int fd, uint64_t a1, uint64_t a2)
{
    void *o = 0;
    if (proc_fd_ops(fd, &o) != &tun_ops) return -ENOSYS;
    struct tun *t = o;
    struct mm *mm = MM(ut);
    int wr = nr == 1 || nr == 20;
    uint64_t one[2] = { a1, a2 }, *iov = one, total = 0;
    long cnt = 1, res = 0;
    if (nr >= 19) {
        cnt = (long)a2;
        if (cnt < 0 || cnt > 1024) return -EINVAL;
        if (!cnt) return 0;
        iov = kmalloc((size_t)cnt * 16);
        if (!iov) return -ENOMEM;
        if (ucopy_in(mm, iov, a1, (size_t)cnt * 16, 1)) { kmfree(iov); return -EFAULT; }
    }
    struct pfile *pin = proc_fd_get(fd);                  /* t stays while we wait */
    for (long i = 0; i < cnt; i++) { if (iov[2 * i + 1] > (1u << 30)) { res = -EINVAL; break; } total += iov[2 * i + 1]; }
    int own = !t->busy;                                   /* another thread is in the middle of its write: a buffer of our own */
    int big = !wr && !t->vt && t->flags >> TF_KINDS && t->tap && t->br->waiting(t->tap);    /* it will not wait: t->buf will do */
    if (wr && !total && !res && t->vt) res = t->vpn->state(t->vt) > 0 ? -EINVAL : -EIO;     /* windscribe: wireguard-go's question */
    size_t most = big && own ? TUN_MAX : TUN_HDR_MAX + NETBR_FRAME, need = wr || total < most ? (size_t)total : most;
    uint8_t *b = 0;
    if (!pin) res = -EBADF;
    else if (!res && wr && total > TUN_MAX) res = -EINVAL;
    if (!res && total) {
        if (own && (wr || big)) { t->busy = 1; b = t->buf; }
        else { own = 0; b = kmalloc(need); if (!b) res = -ENOMEM; }
        size_t at = 0;
        if (!res && wr) {
            for (long i = 0; i < cnt && !res; at += (size_t)iov[2 * i + 1], i++)
                if (iov[2 * i + 1] && ucopy_in(mm, b + at, iov[2 * i], (size_t)iov[2 * i + 1], 1)) res = -EFAULT;
            if (!res) res = p_write(fd, b, need);
        } else if (!res) {
            res = p_read(fd, b, need);
            size_t left = res > 0 ? (size_t)res : 0;
            for (long i = 0; i < cnt && left; i++) {
                size_t c = iov[2 * i + 1] < left ? (size_t)iov[2 * i + 1] : left;
                if (c && ucopy_out(mm, iov[2 * i], b + at, c, 1)) { res = -EFAULT; break; }
                at += c;
                left -= c;
            }
        }
        if (own) t->busy = 0;
        else kmfree(b);
    }
    if (pin) proc_pfile_put(pin);
    if (iov != one) kmfree(iov);
    return res;
}

static int tun_node_open(void *ctx, int flags) { (void)ctx; (void)flags; return -ENXIO; }     /* the kernel's own open: not there */
static const struct vfs_node_ops tun_node_ops = { .open = tun_node_open };      /* not inside tun_init: a new static in a function shifts the names of the later ones, and a live update loses them */
static void tun_init(void)
{
    vfs_synth_node(TUN_DEV, S_IFCHR | 0600, (10u << 8) | 200, &tun_node_ops, 0);     /* for ls and stat; do_open has the rest */
}
