/* bt_hci.c -- dvbt's controller half: H4 packets on /dev/hciN (kernel/btctl.h), HCI commands and
 * events (Bluetooth Core 5.x Vol 4 Part E), LE scanning and connections as the central, ACL data with
 * its flow control, and L2CAP's LE fixed channels (Vol 3 Part A): ATT (4) goes to bt_att.c, the LE
 * signalling channel (5) and SMP (6) are answered here.
 * a lamp's link lives
 * only with a 30-50 ms connection interval and a 6 s supervision timeout; with 7.5 ms and 100 ms (what
 * Linux had kept for floor lamp 63) it died within 40 ms.  So every connection is made with 30-50 ms,
 * latency 0, 6 s, and a peripheral's L2CAP request for other values is refused unless its timeout is
 * at least 2 s and its longest interval at least 15 ms.  Nothing is ever paired or bonded: a
 * peripheral that asks for security is told "pairing not supported".
 *
 * The set-up at the start (hci_open) runs its commands one after the other and waits for each
 * (hci_sync); after that everything is a queue of commands (hci_cmd), one in flight at a time, and
 * events drive the state. */
#include "bt.h"
#include "klib.h"
#include "debug.h"
#include "dvsys.h"
#include "btctl.h"

#define NR_ioctl 16
#define O_RDWR_  2

struct bt_adapter bta = { .fd = -1 };
struct bt_seen bt_seen[BT_MAXDEV];
struct bt_conn bt_conns[BT_MAXCONN];
void (*hci_vendor_event)(const uint8_t *p, int n);

static int is_sock;                    /* a test controller on a Unix socket (--dev unix:PATH) */
static int next_id = 1;

/* ------------------------------------------------------------------- packets in */
static uint8_t h4[1100];
static int h4len;
static void hci_packet(uint8_t type, const uint8_t *p, int n);

static void h4_feed(const uint8_t *p, int n)
{
    while (n > 0) {
        if (!h4len && *p != BT_H4_EVT && *p != BT_H4_ACL) { p++; n--; continue; }     /* not a packet's start */
        int total, type = h4len ? h4[0] : *p;
        if (type == BT_H4_EVT) total = h4len < 3 ? 3 : 3 + h4[2];
        else total = h4len < 5 ? 5 : 5 + get_le16(h4 + 3);
        if (total > (int)sizeof h4) { h4len = 0; continue; }
        int k = total - h4len < n ? total - h4len : n;
        memcpy(h4 + h4len, p, (size_t)k);
        h4len += k; p += k; n -= k;
        if (h4len >= 3 && h4[0] == BT_H4_EVT && h4len == 3 + h4[2]) { h4len = 0; hci_packet(BT_H4_EVT, h4 + 1, 2 + h4[2]); }
        else if (h4len >= 5 && h4[0] == BT_H4_ACL && h4len == 5 + get_le16(h4 + 3)) { h4len = 0; hci_packet(BT_H4_ACL, h4 + 1, 4 + get_le16(h4 + 3)); }
    }
}

int hci_pump(int ms)
{
    if (bta.fd < 0) return -ENODEV;
    uint8_t b[4096];
    int waited = 0;
    for (int round = 0; round < 32; round++) {          /* then back to the loop: clients wait too */
        if (ms > 0 && !waited && is_sock) {
            struct dv_pollfd pf = { bta.fd, DV_POLLIN, 0 };
            if (dv_poll(&pf, 1, ms) <= 0) return 0;
        }
        long r = dv_read(bta.fd, b, sizeof b);
        if (r == -EAGAIN || r == -EINTR) {
            if (ms > 0 && !waited && !is_sock) {        /* a blocking read waits up to 250 ms in the kernel */
                struct dv_pollfd pf = { bta.fd, DV_POLLIN, 0 };
                dv_poll(&pf, 1, ms < 250 ? ms : 250);
                waited = 1;
                continue;
            }
            return 0;
        }
        if (r <= 0) return r == 0 ? -ENODEV : (int)r;
        h4_feed(b, (int)r);
        waited = 1;
        if (ms > 0) return 1;                           /* a waiting caller looks at what came */
    }
    return 1;
}

/* ------------------------------------------------------------------- commands */
static int raw_cmd(uint16_t op, const void *p, int plen)
{
    uint8_t b[4 + 255];
    if (bta.fd < 0) return -ENODEV;
    b[0] = BT_H4_CMD;
    put_le16(b + 1, op);
    b[3] = (uint8_t)plen;
    if (plen) memcpy(b + 4, p, (size_t)plen);
    long r = dv_write(bta.fd, b, (size_t)(4 + plen));
    return r < 0 ? (int)r : 0;
}

int hci_send(uint16_t op, const void *p, int plen) { return raw_cmd(op, p, plen); }

static struct { int active, done, len, err; uint16_t op; uint8_t *rsp; int cap; } sw;

int hci_sync(uint16_t op, const void *p, int plen, uint8_t *rsp, int cap, int ms)
{
    memset(&sw, 0, sizeof sw);
    sw.active = 1; sw.op = op; sw.rsp = rsp; sw.cap = cap;
    int r = raw_cmd(op, p, plen);
    if (r < 0) { sw.active = 0; return r; }
    uint64_t end = bt_now() + (uint64_t)ms;
    while (!sw.done) {
        uint64_t now = bt_now();
        if (now >= end) { sw.active = 0; return -ETIMEDOUT; }
        r = hci_pump((int)(end - now));
        if (r < 0) { sw.active = 0; return r; }
    }
    sw.active = 0;
    return sw.err ? sw.err : sw.len;
}

struct hcmd {
    struct hcmd *next;
    uint16_t op;
    uint8_t plen, sent;
    uint8_t p[255];
    void (*done)(void *ctx, int st, const uint8_t *r, int n);
    void *ctx;
};
static struct hcmd *cq;
static uint64_t cq_deadline;

static void cq_kick(void)
{
    if (!cq || cq->sent || bta.fd < 0) return;
    if (raw_cmd(cq->op, cq->p, cq->plen) < 0) { hci_close("the controller does not take commands"); return; }
    cq->sent = 1;
    cq_deadline = bt_now() + 3000;
}

int hci_cmd(uint16_t op, const void *p, int plen, void (*done)(void *ctx, int st, const uint8_t *r, int n), void *ctx)
{
    struct hcmd *c = kzalloc(sizeof *c);
    if (!c) return -ENOMEM;
    c->op = op; c->plen = (uint8_t)plen; c->done = done; c->ctx = ctx;
    if (plen) memcpy(c->p, p, (size_t)plen);
    struct hcmd **pp = &cq;
    while (*pp) pp = &(*pp)->next;
    *pp = c;
    cq_kick();
    return 0;
}

static void cq_complete(uint16_t op, int st, const uint8_t *r, int n)
{
    if (!cq || !cq->sent || cq->op != op) return;
    struct hcmd *c = cq;
    cq = c->next;
    if (c->done) c->done(c->ctx, st, r, n);
    kmfree(c);
    cq_kick();
}

int hci_set_mode(int mode)
{
    if (is_sock || bta.fd < 0) return 0;
    long r = dv_syscall(NR_ioctl, bta.fd, BTCTL_MODE, mode, 0, 0, 0);
    return r < 0 ? (int)r : 0;
}

/* ------------------------------------------------------------------- ACL out, with the controller's buffers */
struct acltx { struct acltx *next; uint16_t handle; uint16_t n; uint8_t pkt[]; };   /* pkt: the H4 type and the ACL packet */
static struct acltx *txq;
static int acl_out[BT_MAXCONN];        /* packets each connection has in the controller */

static struct bt_conn *conn_by_handle(uint16_t h)
{
    for (int i = 0; i < BT_MAXCONN; i++)
        if (bt_conns[i].state == C_UP || bt_conns[i].state == C_CLOSING)
            if (bt_conns[i].handle == h) return &bt_conns[i];
    return 0;
}

static void tx_flush(void)
{
    while (txq && bta.acl_free > 0 && bta.fd >= 0) {
        struct acltx *t = txq;
        long r = dv_write(bta.fd, t->pkt, t->n);
        if (r < 0) { klog(KLOG_WARN, "dvbt: ACL data not taken (%ld)", r); }
        else {
            bta.acl_free--;
            struct bt_conn *k = conn_by_handle(t->handle);
            if (k) acl_out[k - bt_conns]++;
        }
        txq = t->next;
        kmfree(t);
    }
}

int l2cap_send(struct bt_conn *k, uint16_t cid, const uint8_t *p, int n)
{
    if (bta.state != HCI_UP || (k->state != C_UP && k->state != C_CLOSING)) return -ENOTCONN;
    int mtu = bta.acl_mtu ? bta.acl_mtu : 27, sent = 0, first = 1;
    uint8_t frame[4 + 600];
    if (n > 600) return -EMSGSIZE;
    put_le16(frame, (uint16_t)n);
    put_le16(frame + 2, cid);
    memcpy(frame + 4, p, (size_t)n);
    int total = n + 4;
    while (sent < total) {
        int k2 = total - sent < mtu ? total - sent : mtu;
        struct acltx *t = kmalloc(sizeof *t + 5 + (size_t)k2);
        if (!t) return -ENOMEM;
        t->next = 0;
        t->handle = k->handle;
        t->n = (uint16_t)(5 + k2);
        t->pkt[0] = BT_H4_ACL;
        put_le16(t->pkt + 1, (uint16_t)(k->handle | (first ? 0x0000 : 0x1000)));   /* PB 00 first (non-flushable), 01 continuing */
        put_le16(t->pkt + 3, (uint16_t)k2);
        memcpy(t->pkt + 5, frame + sent, (size_t)k2);
        struct acltx **pp = &txq;
        while (*pp) pp = &(*pp)->next;
        *pp = t;
        sent += k2;
        first = 0;
    }
    tx_flush();
    return 0;
}

/* ------------------------------------------------------------------- L2CAP in */
static void le_sig(struct bt_conn *k, const uint8_t *p, int n)
{
    while (n >= 4) {
        uint8_t code = p[0], id = p[1];
        int len = get_le16(p + 2);
        if (len > n - 4) return;
        const uint8_t *d = p + 4;
        if (code == 0x12 && len >= 8) {                 /* Connection Parameter Update Request */
            uint16_t mn = get_le16(d), mx = get_le16(d + 2), lat = get_le16(d + 4), to = get_le16(d + 6);
            int ok = mn >= 6 && mn <= mx && mx <= 3200 && lat <= 499 && to >= 200 && to <= 3200 && mx >= 12 &&
                     (uint32_t)to * 4 > (uint32_t)(1 + lat) * mx;
            uint8_t r[6] = { 0x13, id, 2, 0, (uint8_t)(ok ? 0 : 1), 0 };
            l2cap_send(k, 5, r, 6);
            klog(KLOG_INFO, "dvbt: connection %d: the device asks for %u-%u ms, latency %u, timeout %u ms: %s", k->id,
                 mn * 5 / 4, mx * 5 / 4, lat, to * 10, ok ? "taken" : "refused (the lamps' links die with such values)");
            if (ok) {
                uint8_t c[14];
                put_le16(c, k->handle); put_le16(c + 2, mn); put_le16(c + 4, mx); put_le16(c + 6, lat); put_le16(c + 8, to);
                put_le16(c + 10, 0); put_le16(c + 12, 0);
                hci_cmd(0x2013, c, 14, 0, 0);           /* LE Connection Update */
            }
        } else if (code == 0x14 && len >= 10) {         /* LE Credit Based Connection Request: no such channels here */
            uint8_t r[14] = { 0x15, id, 10, 0 };
            put_le16(r + 12, 0x0002);                   /* LE_PSM not supported */
            l2cap_send(k, 5, r, 14);
        } else if (code != 0x01 && code != 0x07 && code != 0x13 && code != 0x15 && code != 0x16 && code != 0x18 && code != 0x1A) {
            uint8_t r[6] = { 0x01, id, 2, 0, 0, 0 };    /* Command Reject: not understood */
            l2cap_send(k, 5, r, 6);
        }
        p += 4 + len; n -= 4 + len;
    }
}

static void smp_input(struct bt_conn *k, const uint8_t *p, int n)
{
    if (n < 1) return;
    if (p[0] == 0x0B || p[0] == 0x01) {                 /* Security Request, Pairing Request */
        uint8_t r[2] = { 0x05, 0x05 };                  /* Pairing Failed: pairing not supported */
        l2cap_send(k, 6, r, 2);
        klog(KLOG_INFO, "dvbt: connection %d: the device asked to pair: refused (DeviOS never pairs)", k->id);
    }
}

static void l2cap_frame(struct bt_conn *k, const uint8_t *f, int n)
{
    int len = get_le16(f);
    uint16_t cid = get_le16(f + 2);
    if (len > n - 4) return;
    if (cid == 4) att_input(k, f + 4, len);
    else if (cid == 5) le_sig(k, f + 4, len);
    else if (cid == 6) smp_input(k, f + 4, len);
}

static void acl_input(const uint8_t *p, int n)
{
    if (n < 4) return;
    uint16_t hf = get_le16(p), dl = get_le16(p + 2);
    uint16_t h = hf & 0x0FFF;
    int pb = (hf >> 12) & 3;
    const uint8_t *d = p + 4;
    if (dl > n - 4) return;
    struct bt_conn *k = conn_by_handle(h);
    if (!k) return;
    if (!k->rx && !(k->rx = kmalloc(4 + 1024))) return;
    if (pb != 1) {                                      /* a frame starts */
        if (dl < 2) return;
        k->rxwant = 4u + get_le16(d);
        k->rxlen = 0;
        if (k->rxwant > 4 + 1024) { k->rxwant = 0; return; }
    } else if (!k->rxwant) return;
    if (k->rxlen + dl > k->rxwant) { k->rxwant = 0; return; }
    memcpy(k->rx + k->rxlen, d, dl);
    k->rxlen += dl;
    if (k->rxlen == k->rxwant && k->rxlen >= 4) { k->rxwant = 0; l2cap_frame(k, k->rx, (int)k->rxlen); }
}

/* ------------------------------------------------------------------- scanning */
static int scan_on, scan_busy, scan_active;
static struct bt_conn *creating;
static int cancelling;
static uint64_t cancel_at;

static int any_conn(int state)
{
    for (int i = 0; i < BT_MAXCONN; i++) if (bt_conns[i].state == state) return 1;
    return 0;
}

static void conn_step(void);

static void scan_done(void *ctx, int st, const uint8_t *r, int n)
{
    (void)r; (void)n;
    long want = (long)ctx;
    scan_busy = 0;
    if (!st) scan_on = (int)want;
    else klog(KLOG_WARN, "dvbt: scan %s refused (0x%02x)", want ? "on" : "off", st);
    if (!st || !want) { hci_scan_update(); conn_step(); }
}

void hci_scan_update(void)
{
    if (bta.state != HCI_UP || scan_busy) return;
    int cw = cl_scan_wanted();
    int want = (cw || any_conn(C_FINDING)) && !creating && !any_conn(C_QUEUED);
    int act = cw > 1;
    if (want == scan_on && (!want || act == scan_active)) return;
    scan_busy = 1;
    if (want) {
        if (scan_on) {                                  /* active <-> passive: off first */
            uint8_t e[2] = { 0, 0 };
            hci_cmd(0x200C, e, 2, scan_done, (void *)0L);
            return;
        }
        uint8_t prm[7] = { (uint8_t)act, 0x60, 0x00, 0x30, 0x00, 0x00, 0x00 };   /* 60 ms every, 30 ms long, public, all */
        scan_active = act;
        hci_cmd(0x200B, prm, 7, 0, 0);
        uint8_t e[2] = { 1, 0 };                        /* on, every report (the daemon thins them) */
        hci_cmd(0x200C, e, 2, scan_done, (void *)1L);
    } else {
        uint8_t e[2] = { 0, 0 };
        hci_cmd(0x200C, e, 2, scan_done, (void *)0L);
    }
}

static void adv_report(const uint8_t *p, int n)
{
    if (n < 1) return;
    int num = p[0], o = 1;
    for (int r = 0; r < num; r++) {
        if (o + 9 > n) return;
        uint8_t ev = p[o], at = p[o + 1];
        const uint8_t *a = p + o + 2;
        int dl = p[o + 8];
        if (o + 9 + dl + 1 > n) return;
        const uint8_t *d = p + o + 9;
        int8_t rssi = (int8_t)p[o + 9 + dl];
        o += 10 + dl;
        struct bt_seen *s = 0, *old = &bt_seen[0];
        for (int i = 0; i < BT_MAXDEV && !s; i++)
            if (bt_seen[i].used && !memcmp(bt_seen[i].addr, a, 6)) s = &bt_seen[i];
        if (!s) {
            for (int i = 0; i < BT_MAXDEV; i++) {
                if (!bt_seen[i].used) { old = &bt_seen[i]; break; }
                if (bt_seen[i].seen < old->seen) old = &bt_seen[i];
            }
            s = old;
            memset(s, 0, sizeof *s);
            s->used = 1;
            memcpy(s->addr, a, 6);
        }
        s->type = at & 1;
        s->rssi = rssi;
        s->evtype = ev;
        s->seen = bt_now();
        if (ev != 4 || !s->dlen) { memcpy(s->data, d, (size_t)(dl > 31 ? 31 : dl)); s->dlen = (uint8_t)(dl > 31 ? 31 : dl); }
        for (int i = 0; i + 1 < dl; ) {                 /* AD structures: the name */
            int l = d[i];
            if (!l || i + 1 + l > dl) break;
            if ((d[i + 1] == 0x09 || (d[i + 1] == 0x08 && !s->name[0])) && l > 1) {
                int m = l - 1 < (int)sizeof s->name - 1 ? l - 1 : (int)sizeof s->name - 1;
                memcpy(s->name, d + i + 2, (size_t)m);
                s->name[m] = 0;
            }
            i += 1 + l;
        }
        for (int i = 0; i < BT_MAXCONN; i++) {
            struct bt_conn *k = &bt_conns[i];
            if (k->state == C_FINDING && !memcmp(k->addr, a, 6)) { k->atype = s->type; k->state = C_QUEUED; }
        }
        cl_adv_all(s);
    }
    if (any_conn(C_QUEUED)) { hci_scan_update(); conn_step(); }
}

/* ------------------------------------------------------------------- connections */
struct bt_conn *bt_conn_by_id(int id)
{
    for (int i = 0; i < BT_MAXCONN; i++)
        if (bt_conns[i].state != C_FREE && bt_conns[i].id == id) return &bt_conns[i];
    return 0;
}

static void conn_free(struct bt_conn *k)
{
    for (struct acltx **pp = &txq; *pp;) {
        if ((*pp)->handle == k->handle && k->state >= C_UP) { struct acltx *t = *pp; *pp = t->next; kmfree(t); }
        else pp = &(*pp)->next;
    }
    bta.acl_free += acl_out[k - bt_conns];
    if (bta.acl_free > bta.acl_pkts) bta.acl_free = bta.acl_pkts;
    acl_out[k - bt_conns] = 0;
    att_drop(k, "disconnected");
    if (k->downer && k->dtag[0]) cl_reply(k->downer, k->dtag, "ok");
    kmfree(k->rx);
    if (creating == k) { creating = 0; cancelling = 0; }
    memset(k, 0, sizeof *k);
    tx_flush();
}

/* a connection that never came up: answer its connect request and forget it */
void bt_conn_failed(struct bt_conn *k, const char *code, const char *msg)
{
    if (k->owner && k->tag[0]) cl_reply(k->owner, k->tag, "err %s %s", code, msg);
    if (k->state >= C_UP && k->handle != 0xFFFF) {
        uint8_t d[3];
        put_le16(d, k->handle);
        d[2] = 0x13;
        hci_cmd(0x0406, d, 3, 0, 0);
        k->owner = 0;
        k->tag[0] = 0;
        k->state = C_CLOSING;                           /* freed by its Disconnection Complete */
        return;
    }
    conn_free(k);
    hci_scan_update();
    conn_step();
}

static void create_done(void *ctx, int st, const uint8_t *r, int n)
{
    (void)r; (void)n;
    struct bt_conn *k = ctx;
    if (k != creating) return;
    if (st) {
        creating = 0;
        char m[64];
        ksnprintf(m, sizeof m, "the controller refused to connect (HCI 0x%02x)", st);
        bt_conn_failed(k, "hci", m);
    }
}

static void conn_step(void)
{
    if (creating || bta.state != HCI_UP || scan_on || scan_busy) return;
    for (int i = 0; i < BT_MAXCONN; i++) {
        struct bt_conn *k = &bt_conns[i];
        if (k->state != C_QUEUED) continue;
        uint8_t c[25];
        put_le16(c, 0x0060); put_le16(c + 2, 0x0060);   /* scan 60 ms of every 60 ms for it */
        c[4] = 0;                                       /* not the accept list: this address */
        c[5] = k->atype;
        memcpy(c + 6, k->addr, 6);
        c[12] = 0;                                      /* our public address */
        put_le16(c + 13, 24); put_le16(c + 15, 40);     /* 30-50 ms */
        put_le16(c + 17, 0);                            /* latency */
        put_le16(c + 19, 600);                          /* 6 s supervision timeout */
        put_le16(c + 21, 0); put_le16(c + 23, 0);
        k->state = C_CREATING;
        k->handle = 0xFFFF;
        creating = k;
        cancelling = 0;
        hci_cmd(0x200D, c, 25, create_done, k);
        return;
    }
}

int bt_connect(struct client *c, const char *tag, const uint8_t *addr, int atype, int ms)
{
    if (bta.state != HCI_UP) {
        cl_reply(c, tag, "err noadapter Bluetooth adapter is not available or not powered on (%s)", bta.why[0] ? bta.why : "no controller");
        return -ENODEV;
    }
    for (int i = 0; i < BT_MAXCONN; i++)
        if (bt_conns[i].state != C_FREE && !memcmp(bt_conns[i].addr, addr, 6)) {
            cl_reply(c, tag, "err busy Operation already in progress: this device is connected or connecting already");
            return -EBUSY;
        }
    struct bt_conn *k = 0;
    for (int i = 0; i < BT_MAXCONN && !k; i++) if (bt_conns[i].state == C_FREE) k = &bt_conns[i];
    if (!k) { cl_reply(c, tag, "err busy too many connections (%d)", BT_MAXCONN); return -ENOSPC; }
    memset(k, 0, sizeof *k);
    k->id = next_id++;
    k->owner = c;
    strlcpy(k->tag, tag, sizeof k->tag);
    memcpy(k->addr, addr, 6);
    k->handle = 0xFFFF;
    k->mtu = 23;
    k->deadline = bt_now() + (uint64_t)(ms > 0 ? ms : 10000);
    k->state = C_FINDING;
    if (atype >= 0) { k->atype = (uint8_t)atype; k->state = C_QUEUED; }
    else
        for (int i = 0; i < BT_MAXDEV; i++)                    /* seen in the last 5 s: no new scan */
            if (bt_seen[i].used && !memcmp(bt_seen[i].addr, addr, 6) && bt_now() - bt_seen[i].seen < 5000) {
                k->atype = bt_seen[i].type;
                k->state = C_QUEUED;
            }
    hci_scan_update();
    conn_step();
    return 0;
}

int bt_disconnect(struct bt_conn *k)
{
    if (k->state == C_FINDING || k->state == C_QUEUED) { bt_conn_failed(k, "cancelled", "disconnect asked for"); return 0; }
    if (k->state == C_CREATING) {
        if (!cancelling) { hci_cmd(0x200E, 0, 0, 0, 0); cancelling = 1; cancel_at = bt_now(); }
        return 0;
    }
    if (k->state == C_UP) {
        uint8_t d[3];
        put_le16(d, k->handle);
        d[2] = 0x13;                                    /* remote user terminated connection */
        hci_cmd(0x0406, d, 3, 0, 0);
        k->state = C_CLOSING;
    }
    return 0;
}

void bt_client_gone(struct client *c)
{
    for (int i = 0; i < BT_MAXCONN; i++) {
        struct bt_conn *k = &bt_conns[i];
        if (k->state == C_FREE) continue;
        att_client_gone(k, c);
        if (k->downer == c) { k->downer = 0; k->dtag[0] = 0; }
        if (k->owner != c) continue;
        k->owner = 0;
        k->tag[0] = 0;
        bt_disconnect(k);
    }
    hci_scan_update();
}

static void conn_complete(const uint8_t *p, int n)
{
    if (n < 18) return;
    uint8_t st = p[0];
    uint16_t h = get_le16(p + 1) & 0x0FFF;
    struct bt_conn *k = creating;
    if (!k) {                                           /* not ours (cannot happen as central): let it go */
        if (!st) { uint8_t d[3]; put_le16(d, h); d[2] = 0x13; hci_cmd(0x0406, d, 3, 0, 0); }
        return;
    }
    creating = 0;
    if (st) {
        int was = cancelling;
        cancelling = 0;
        if (!k->owner) { conn_free(k); }
        else if (was || st == 0x02) bt_conn_failed(k, "timeout", "the device did not answer in time");
        else {
            char m[80];
            ksnprintf(m, sizeof m, "failed to connect (HCI 0x%02x)", st);
            bt_conn_failed(k, st == 0x3E ? "dropped" : "hci", m);
        }
        hci_scan_update();
        conn_step();
        return;
    }
    k->handle = h;
    k->state = C_UP;
    klog(KLOG_INFO, "dvbt: connection %d up (handle %u, %u ms, timeout %u ms)", k->id, h, get_le16(p + 11) * 5 / 4,
         get_le16(p + 15) * 10);
    cancelling = 0;                                     /* came up as it was being cancelled: use it all the same */
    if (!k->owner) bt_disconnect(k);
    else att_start(k);
    hci_scan_update();
    conn_step();
}

static void disconn_complete(const uint8_t *p, int n)
{
    if (n < 4 || p[0]) return;
    struct bt_conn *k = conn_by_handle(get_le16(p + 1) & 0x0FFF);
    if (!k) return;
    uint8_t reason = p[3];
    klog(KLOG_INFO, "dvbt: connection %d down (reason 0x%02x)", k->id, reason);
    if (k->owner && k->tag[0] && !k->ready) {
        char m[96];
        ksnprintf(m, sizeof m, "failed to discover services, device disconnected (reason 0x%02x)", reason);
        cl_reply(k->owner, k->tag, "err dropped %s", m);
    } else if (k->owner) cl_event(k->owner, "gone %d 0x%02x", k->id, reason);
    conn_free(k);
    hci_scan_update();
    conn_step();
}

/* ------------------------------------------------------------------- events */
static void hci_event(uint8_t code, const uint8_t *p, int n)
{
    switch (code) {
    case 0x0E:                                          /* Command Complete */
        if (n < 3) return;
        if (sw.active && get_le16(p + 1) == sw.op) {
            int k = n - 3 < sw.cap ? n - 3 : sw.cap;
            if (k > 0 && sw.rsp) memcpy(sw.rsp, p + 3, (size_t)k);
            sw.len = n - 3;
            sw.done = 1;
            return;
        }
        cq_complete(get_le16(p + 1), n > 3 ? p[3] : 0, p + 3, n - 3);
        return;
    case 0x0F:                                          /* Command Status */
        if (n < 4) return;
        if (sw.active && get_le16(p + 2) == sw.op) {
            sw.done = 1;
            sw.err = p[0] ? -EIO : 0;
            sw.len = 0;
            return;
        }
        cq_complete(get_le16(p + 2), p[0], 0, 0);
        return;
    }
    if (bta.state != HCI_UP && code != 0xFF) return;    /* setting up: only the answers and Intel's events */
    switch (code) {
    case 0x05: disconn_complete(p, n); return;
    case 0x13:                                          /* Number Of Completed Packets */
        if (n < 1) return;
        for (int i = 0; i < p[0] && 1 + 4 * i + 4 <= n; i++) {
            uint16_t h = get_le16(p + 1 + 4 * i) & 0x0FFF, cnt = get_le16(p + 3 + 4 * i);
            struct bt_conn *k = conn_by_handle(h);
            bta.acl_free += cnt;
            if (k) { acl_out[k - bt_conns] -= cnt; if (acl_out[k - bt_conns] < 0) acl_out[k - bt_conns] = 0; }
        }
        if (bta.acl_free > bta.acl_pkts) bta.acl_free = bta.acl_pkts;
        tx_flush();
        return;
    case 0x3E:                                          /* LE Meta */
        if (n < 1) return;
        if (p[0] == 0x01) conn_complete(p + 1, n - 1);
        else if (p[0] == 0x02) adv_report(p + 1, n - 1);
        else if (p[0] == 0x03 && n >= 10) {
            struct bt_conn *k = conn_by_handle(get_le16(p + 2) & 0x0FFF);
            if (k && !p[1]) klog(KLOG_INFO, "dvbt: connection %d now %u ms, latency %u, timeout %u ms", k->id,
                                 get_le16(p + 4) * 5 / 4, get_le16(p + 6), get_le16(p + 8) * 10);
        }
        return;
    case 0x10: klog(KLOG_WARN, "dvbt: the controller reports a hardware error (0x%02x)", n ? p[0] : 0); return;
    case 0x1A: klog(KLOG_WARN, "dvbt: the controller's buffers overflowed"); return;
    case 0xFF: if (hci_vendor_event) hci_vendor_event(p, n); return;
    default: return;
    }
}

static void hci_packet(uint8_t type, const uint8_t *p, int n)
{
    if (type == BT_H4_EVT) hci_event(p[0], p + 2, n - 2);
    else if (type == BT_H4_ACL && bta.state == HCI_UP) acl_input(p, n);
}

/* ------------------------------------------------------------------- open, set up, close */
static int open_dev(const char *dev)
{
    if (!strncmp(dev, "unix:", 5)) {
        struct dv_sockaddr_un u;
        memset(&u, 0, sizeof u);
        u.family = DV_AF_UNIX;
        strlcpy(u.path, dev + 5, sizeof u.path);
        int fd = dv_socket(DV_AF_UNIX, DV_SOCK_STREAM | DV_SOCK_CLOEXEC, 0);
        if (fd < 0) return fd;
        int r = dv_connect(fd, &u, sizeof u);
        if (r < 0) { dv_close(fd); return r; }
        is_sock = 1;
        return fd;
    }
    is_sock = 0;
    return dv_open(dev, O_RDWR_ | DV_O_CLOEXEC, 0);    /* blocking while it is set up; non-blocking after */
}

static int init_cmd(uint16_t op, const void *p, int plen, uint8_t *rsp, int cap, int must)
{
    int r = hci_sync(op, p, plen, rsp, cap, 3000);
    if (r < 0 || (r > 0 && rsp && rsp[0])) {
        if (must) {
            ksnprintf(bta.why, sizeof bta.why, "the controller did not take command %04x (%d/%02x)", op, r, r > 0 && rsp ? rsp[0] : 0);
            return r < 0 ? r : -EIO;
        }
        return 0;
    }
    return r;
}

int hci_open(const char *dev)
{
    uint8_t r[260];
    memset(&bta, 0, sizeof bta);
    bta.fd = -1;
    strlcpy(bta.dev, dev, sizeof bta.dev);
    int fd = open_dev(dev);
    if (fd < 0) { ksnprintf(bta.why, sizeof bta.why, "no Bluetooth controller (%s)", kstrerror(fd)); return fd; }
    bta.fd = fd;
    h4len = 0;
    bta.state = HCI_SETUP;
    if (!is_sock) {
        struct btctl_info in;
        memset(&in, 0, sizeof in);
        if (dv_syscall(NR_ioctl, fd, BTCTL_INFO, (long)&in, 0, 0, 0) == 0) { bta.vendor = in.vendor; bta.product = in.product; }
    } else {
        const char *v = dv_getenv("DVBT_TEST_VENDOR");
        if (v) bta.vendor = (uint16_t)kstrtoul(v, 0, 16);
    }
    int e = 0;
    if (bta.vendor == 0x8087) e = intel_setup();
    if (!e) e = init_cmd(0x0C03, 0, 0, r, sizeof r, 1);                               /* Reset */
    if (e >= 0 && init_cmd(0x1001, 0, 0, r, sizeof r, 0) >= 9) {                      /* Read Local Version */
        bta.hci_ver = r[1]; bta.lmp_ver = r[4]; bta.manufacturer = get_le16(r + 5); bta.lmp_sub = get_le16(r + 7);
    }
    if (e >= 0 && init_cmd(0x1009, 0, 0, r, sizeof r, 0) >= 7) memcpy(bta.addr, r + 1, 6);   /* Read BD_ADDR */
    if (e >= 0 && init_cmd(0x1003, 0, 0, r, sizeof r, 0) >= 9) memcpy(bta.features, r + 1, 8);
    int have_features = (bta.features[0] | bta.features[4]) != 0;
    if (e >= 0 && have_features && !(bta.features[4] & 0x40)) {
        ksnprintf(bta.why, sizeof bta.why, "the controller has no Bluetooth Low Energy");
        e = -EOPNOTSUPP;
    }
    if (e >= 0) {
        static const uint8_t mask[8] = { 0xFF, 0xFF, 0xFB, 0xFF, 0x07, 0xF8, 0xBF, 0x3D };   /* Linux's, with LE Meta */
        e = init_cmd(0x0C01, mask, 8, r, sizeof r, 1);
    }
    if (e >= 0 && !(bta.features[4] & 0x20)) {          /* BR/EDR too: say the host does LE */
        static const uint8_t le[2] = { 1, 0 };
        init_cmd(0x0C6D, le, 2, r, sizeof r, 0);
    }
    if (e >= 0) {
        static const uint8_t lemask[8] = { 0x1F, 0, 0, 0, 0, 0, 0, 0 };   /* connection, reports, update, features, LTK */
        e = init_cmd(0x2001, lemask, 8, r, sizeof r, 1);
    }
    if (e >= 0 && init_cmd(0x2002, 0, 0, r, sizeof r, 0) >= 4) { bta.acl_mtu = get_le16(r + 1); bta.acl_pkts = r[3]; }
    if (e >= 0 && (!bta.acl_mtu || !bta.acl_pkts) && init_cmd(0x1005, 0, 0, r, sizeof r, 0) >= 8) {
        bta.acl_mtu = get_le16(r + 1); bta.acl_pkts = get_le16(r + 4);               /* shared with BR/EDR */
    }
    if (e >= 0 && (!bta.acl_mtu || !bta.acl_pkts)) { bta.acl_mtu = 27; bta.acl_pkts = 1; }
    if (bta.acl_mtu > 251) bta.acl_mtu = 251;
    bta.acl_free = bta.acl_pkts;
    if (e < 0) {
        char why[96];
        strlcpy(why, bta.why[0] ? bta.why : "the controller did not start", sizeof why);
        dv_close(bta.fd);
        bta.fd = -1;
        bta.state = HCI_FAILED;
        strlcpy(bta.why, why, sizeof bta.why);
        klog(KLOG_WARN, "dvbt: %s: %s", dev, bta.why);
        return e;
    }
    if (!is_sock) {
        /* from here on the loop polls it: open it again non-blocking (on DeviOS fcntl's O_NONBLOCK does not reach a
         * device's read, and a blocking read under a stream of advertisements would never come back to the clients) */
        dv_close(fd);
        bta.fd = fd = dv_open(dev, O_RDWR_ | DV_O_NONBLOCK | DV_O_CLOEXEC, 0);
        if (fd < 0) {
            ksnprintf(bta.why, sizeof bta.why, "the controller could not be opened again (%s)", kstrerror(fd));
            bta.fd = -1;
            bta.state = HCI_FAILED;
            return fd;
        }
    } else dv_fcntl(fd, DV_F_SETFL, DV_O_NONBLOCK | O_RDWR_);
    bta.state = HCI_UP;
    bta.why[0] = 0;
    klog(KLOG_INFO, "dvbt: %s %04x:%04x up: Bluetooth %s, maker %u, LE buffers %u x %d%s%s", dev, bta.vendor, bta.product,
         bta.hci_ver >= 13 ? "5.4+" : bta.hci_ver >= 9 ? "5" : bta.hci_ver >= 6 ? "4" : "3 or older", bta.manufacturer,
         bta.acl_mtu, bta.acl_pkts, bta.fw[0] ? ", firmware " : "", bta.fw);
    return 0;
}

void hci_close(const char *why)
{
    if (bta.fd < 0) return;
    klog(KLOG_WARN, "dvbt: %s gone: %s", bta.dev, why);
    for (int i = 0; i < BT_MAXCONN; i++) {
        struct bt_conn *k = &bt_conns[i];
        if (k->state == C_FREE) continue;
        if (k->owner && k->tag[0] && !k->ready) cl_reply(k->owner, k->tag, "err noadapter the Bluetooth adapter went away");
        else if (k->owner) cl_event(k->owner, "gone %d 0x%02x", k->id, 0x08);
        k->owner = 0;
        k->tag[0] = 0;
        k->state = C_FINDING;                           /* conn_free must not look for its packets */
        conn_free(k);
    }
    while (cq) { struct hcmd *c = cq; cq = c->next; kmfree(c); }
    while (txq) { struct acltx *t = txq; txq = t->next; kmfree(t); }
    dv_close(bta.fd);
    bta.fd = -1;
    bta.state = HCI_DOWN;
    strlcpy(bta.why, why, sizeof bta.why);
    scan_on = scan_busy = 0;
    creating = 0;
    cancelling = 0;
    bta.next_try = bt_now() + 2000;
}

/* ------------------------------------------------------------------- time */
uint64_t hci_next_deadline(void)
{
    uint64_t t = ~0ull;
    for (int i = 0; i < BT_MAXCONN; i++) {
        struct bt_conn *k = &bt_conns[i];
        if (k->state == C_FINDING || k->state == C_QUEUED || k->state == C_CREATING) if (k->deadline < t) t = k->deadline;
        if (k->op_sent && k->op_deadline < t) t = k->op_deadline;
    }
    if (cq && cq->sent && cq_deadline < t) t = cq_deadline;
    if (cancelling && cancel_at + 2000 < t) t = cancel_at + 2000;
    return t;
}

void hci_tick(void)
{
    uint64_t now = bt_now();
    if (bta.fd < 0) return;
    if (cq && cq->sent && now >= cq_deadline) {
        klog(KLOG_WARN, "dvbt: the controller did not answer command %04x", cq->op);
        struct hcmd *c = cq;
        cq = c->next;
        if (c->done) c->done(c->ctx, 0xFF, 0, 0);
        kmfree(c);
        cq_kick();
    }
    for (int i = 0; i < BT_MAXCONN; i++) {
        struct bt_conn *k = &bt_conns[i];
        if ((k->state == C_FINDING || k->state == C_QUEUED) && now >= k->deadline) {
            char a[18], m[96];
            bt_addr_str(a, k->addr);
            ksnprintf(m, sizeof m, "Device with address %s was not found.", a);
            bt_conn_failed(k, k->state == C_FINDING ? "notfound" : "timeout", m);
        } else if (k->state == C_CREATING && now >= k->deadline && !cancelling) {
            hci_cmd(0x200E, 0, 0, 0, 0);                /* LE Create Connection Cancel: its Connection Complete says 0x02 */
            cancelling = 1;
            cancel_at = now;
        } else if (k->state == C_CREATING && cancelling && now >= cancel_at + 2000) {
            creating = 0;
            cancelling = 0;
            bt_conn_failed(k, "timeout", "the device did not answer in time");
        }
        if (k->state == C_UP) att_tick(k);
    }
    hci_scan_update();
    conn_step();
}
