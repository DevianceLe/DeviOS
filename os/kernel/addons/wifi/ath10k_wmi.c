#include <stdint.h>
#include <stddef.h>
#ifdef WLAN_HOST_TEST
#include <string.h>
#include <errno.h>
#else
#include "klib.h"             /* memcpy, strlen, errno codes: the OS's compiler has no libc headers */
#endif
/* ath10k_wmi.c -- talking to the running firmware.
 * HTC (endpoints and credits over the copy engines), WMI-TLV (commands and
 * events), HTT (the data path's control messages) and scanning.  Included
 * by ath10k.c after ath10k_pci.c and wlan_scan.c. */

struct a_ep {
    uint16_t svc;
    uint8_t  ul, dl;                            /* copy engines out and in */
    uint8_t  flow;                              /* credit flow control on */
    uint8_t  seq;
    int      credits;
    uint16_t max_msg;
};
static struct a_ep a_eps[HTC_EP_COUNT];
static int a_wmi_ep = -1, a_htt_ep = -1;
static int a_total_credits, a_credit_size;
static uint8_t a_ctl[64];                       /* the last EP0 control message */
static int a_ctl_len, a_ctl_got;
static int a_trailer_fmt;                       /* 0 unknown, 4 = 4-byte records, 2 = 2-byte */
static uint32_t a_ev_count, a_ev_unknown, a_htt_count, a_wmi_tx;

static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t le32(const uint8_t *p) { return fw_le32(p); }
static void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

static void a_service(void);
static int a_wmi_sta_event(uint32_t id, const uint8_t *d, uint32_t n);   /* ath10k_data.c */
static void a_htt_data_rx(const uint8_t *d, uint32_t n);
static void ws_rx_mgmt(const uint8_t *f, int len, int rssi);              /* wlan_sta.c */

/* ------------------------------------------------------------------- HTC */
static void a_htc_reset(void)
{
    memset(a_eps, 0, sizeof a_eps);
    a_eps[0].svc = SVC_RSVD_CTRL;
    a_eps[0].ul = 0;
    a_eps[0].dl = 1;
    a_wmi_ep = a_htt_ep = -1;
    a_total_credits = a_credit_size = 0;
    a_ctl_got = 0;
}

/* wait (servicing the rings) until cond() or the time is up; tasks only */
static int a_wait(int (*cond)(void), uint32_t ms)
{
    uint64_t t0 = clock_ms();
    for (;;) {
        a_service();
        if (cond()) return 0;
        if (a_dead) return -ENODEV;
        if (a_give_up || clock_ms() - t0 > ms) return -ETIMEDOUT;
        if (task_in_main()) return -EAGAIN;
        task_sleep_ms(1);
    }
}

static int a_htc_send(int eid, const uint8_t *data, uint32_t len)
{
    struct a_ep *ep = &a_eps[eid];
    uint32_t total = len + sizeof(struct htc_hdr);
    if (total > a_ces[ep->ul].src.bsz) return -EMSGSIZE;
    uint64_t t0 = clock_ms();
    if (ep->flow) {
        int need = (int)((total + (uint32_t)a_credit_size - 1) / (uint32_t)a_credit_size);
        while (ep->credits < need) {
            a_service();
            if (a_dead) return -ENODEV;
            if (a_give_up || task_in_main() || clock_ms() - t0 > 3000) {
                klog(KLOG_WARN, "ath10k: htc ep %d: no credits (%d, need %d)", eid, ep->credits, need);
                return -EAGAIN;
            }
            task_sleep_ms(1);
        }
        ep->credits -= need;
    }
    uint8_t *slot;
    while (!(slot = a_ce_slot(ep->ul))) {
        if (a_ce_reap(ep->ul)) continue;        /* the engine freed slots: use them (the main
                                                 * loop used to get -EAGAIN here every time the ring wrapped) */
        if (a_dead) return -ENODEV;
        if (a_give_up || task_in_main() || clock_ms() - t0 > 3000) return -EAGAIN;
        task_sleep_ms(1);
    }
    struct htc_hdr h;
    memset(&h, 0, sizeof h);
    h.eid = (uint8_t)eid;
    h.flags = ep->flow ? HTC_FLAG_NEED_CREDIT_UPDATE : 0;
    h.len = (uint16_t)len;
    h.ctl1 = ep->seq++;
    memcpy(slot, &h, sizeof h);
    memcpy(slot + sizeof h, data, len);
    return a_ce_send_slot(ep->ul, total, (uint32_t)eid);
}

static int a_trailer_try(const uint8_t *t, int tl, int hl, int apply)
{
    int o = 0;
    while (o < tl) {
        if (o + hl > tl) return -1;
        int id = t[o], l = t[o + 1];
        if (o + hl + l > tl) return -1;
        if (id == HTC_RECORD_CREDITS && apply) {
            for (int r = 0; r + hl <= l; r += hl) {
                int eid = t[o + hl + r], cr = t[o + hl + r + 1];
                if (eid < HTC_EP_COUNT) a_eps[eid].credits += cr;
            }
        }
        o += hl + l;
    }
    return o == tl ? 0 : -1;
}

static void a_trailer(const uint8_t *t, int tl)
{
    static int logged;
    if (logged < 2) {
        logged++;
        klog(KLOG_INFO, "ath10k: htc trailer %d bytes: %02x %02x %02x %02x %02x %02x %02x %02x", tl,
             tl > 0 ? t[0] : 0, tl > 1 ? t[1] : 0, tl > 2 ? t[2] : 0, tl > 3 ? t[3] : 0,
             tl > 4 ? t[4] : 0, tl > 5 ? t[5] : 0, tl > 6 ? t[6] : 0, tl > 7 ? t[7] : 0);
    }
    if (!a_trailer_fmt) {
        if (a_trailer_try(t, tl, 4, 0) == 0) a_trailer_fmt = 4;
        else if (a_trailer_try(t, tl, 2, 0) == 0) a_trailer_fmt = 2;
        else return;
        klog(KLOG_INFO, "ath10k: htc credit records are %d-byte", a_trailer_fmt);
    }
    a_trailer_try(t, tl, a_trailer_fmt, 1);
}

static void a_wmi_rx(const uint8_t *d, uint32_t n);
static void a_htt_rx(const uint8_t *d, uint32_t n);

static void a_htc_rx(const uint8_t *b, uint32_t n)
{
    if (n < sizeof(struct htc_hdr)) return;
    int eid = b[0], flags = b[1];
    uint32_t plen = le16(b + 2);
    if (plen + sizeof(struct htc_hdr) > n || eid >= HTC_EP_COUNT) return;
    const uint8_t *p = b + sizeof(struct htc_hdr);
    if (flags & HTC_FLAG_TRAILER_PRESENT) {
        uint32_t tl = b[4];
        if (tl < 2 || tl > plen) return;
        a_trailer(p + plen - tl, (int)tl);
        plen -= tl;
    }
    if (!plen) return;
    if (eid == 0) {
        a_ctl_len = plen < sizeof a_ctl ? (int)plen : (int)sizeof a_ctl;
        memcpy(a_ctl, p, (size_t)a_ctl_len);
        a_ctl_got = 1;
    } else if (eid == a_wmi_ep) {
        a_wmi_rx(p, plen);
    } else if (eid == a_htt_ep) {
        a_htt_rx(p, plen);
    }
}

/* everything the copy engines finished: called by the poller and by waits */
static void a_service(void)
{
    if (!a_bar || a_dead) return;
    static const int in[] = { 1, 2 };
    for (unsigned i = 0; i < sizeof in / sizeof in[0]; i++) {
        int ce = in[i];
        uint8_t *p;
        uint32_t n;
        int k = 0;
        while ((p = a_ce_recv(ce, &n, 0)) && k++ < 64) a_htc_rx(p, n);
        a_ce_post_all(ce);
    }
    a_ce_reap(0);
    a_ce_reap(3);
    a_ce_reap(4);
}

static int a_ctl_cond(void) { return a_ctl_got; }

static int a_htc_wait_ready(void)
{
    int rc = a_wait(a_ctl_cond, 3000);
    if (rc) return rc;
    if (a_ctl_len < 8 || le16(a_ctl) != HTC_MSG_READY) return -EPROTO;
    a_total_credits = le16(a_ctl + 2);
    a_credit_size = le16(a_ctl + 4);
    klog(KLOG_INFO, "ath10k: htc ready: %d credits of %d bytes, %d endpoints", a_total_credits,
         a_credit_size, a_ctl[6]);
    if (!a_total_credits || !a_credit_size) return -EPROTO;
    return 0;
}

static int a_htc_connect(uint16_t svc, uint8_t ul, uint8_t dl)
{
    uint8_t m[8];
    int wmi = svc == SVC_WMI_CONTROL;
    uint32_t flags = wmi ? ((uint32_t)a_total_credits << HTC_CONN_RECV_ALLOC_SHIFT) : HTC_CONN_FLAGS_DISABLE_CREDIT_FLOW;
    put16(m, HTC_MSG_CONNECT_SERVICE);
    put16(m + 2, svc);
    put16(m + 4, flags);
    m[6] = m[7] = 0;
    a_ctl_got = 0;
    int rc = a_htc_send(0, m, sizeof m);
    if (rc) return rc;
    if ((rc = a_wait(a_ctl_cond, 3000))) return rc;
    if (a_ctl_len < 8 || le16(a_ctl) != HTC_MSG_CONNECT_SERVICE_RESP || le16(a_ctl + 2) != svc) return -EPROTO;
    int status = a_ctl[4], eid = a_ctl[5];
    if (status != 0 || eid <= 0 || eid >= HTC_EP_COUNT) {
        klog(KLOG_WARN, "ath10k: htc connect %04x: status %d eid %d", svc, status, eid);
        return -EPROTO;
    }
    struct a_ep *ep = &a_eps[eid];
    memset(ep, 0, sizeof *ep);
    ep->svc = svc;
    ep->ul = ul;
    ep->dl = dl;
    ep->max_msg = le16(a_ctl + 6);
    ep->flow = (uint8_t)wmi;
    ep->credits = wmi ? a_total_credits : 0;
    if (wmi) a_wmi_ep = eid; else a_htt_ep = eid;
    klog(KLOG_INFO, "ath10k: htc service %04x on endpoint %d (max %d bytes)", svc, eid, ep->max_msg);
    return 0;
}

static int a_htc_setup_complete(void)
{
    uint8_t m[12];
    memset(m, 0, sizeof m);
    put16(m, HTC_MSG_SETUP_COMPLETE_EX);
    return a_htc_send(0, m, sizeof m);
}

/* ------------------------------------------------------------------- WMI */
static uint8_t a_cmd[2048];                     /* [0..4) the command id, then TLVs */
static int a_cmd_busy;

static uint8_t *a_cmd_begin(void)
{
    uint64_t t0 = clock_ms();
    while (a_cmd_busy && clock_ms() - t0 < 5000 && !task_in_main()) task_sleep_ms(1);
    if (a_cmd_busy) return 0;
    a_cmd_busy = 1;
    memset(a_cmd, 0, sizeof a_cmd);
    return a_cmd + 4;
}

static int a_cmd_send(uint32_t id, uint8_t *end)
{
    put32(a_cmd, id & 0xffffff);
    int rc = a_wmi_ep < 0 ? -ENOTCONN : a_htc_send(a_wmi_ep, a_cmd, (uint32_t)(end - a_cmd));
    if (rc) klog(KLOG_WARN, "ath10k: wmi command %04x not sent (%d)", id, rc);
    else a_wmi_tx++;
    a_cmd_busy = 0;
    return rc;
}

static uint8_t *tlv_put(uint8_t *p, uint16_t tag, uint16_t len)
{
    put16(p, len);
    put16(p + 2, tag);
    return p + 4;
}

static const uint8_t *tlv_get(const uint8_t *p, uint32_t len, uint16_t tag, int nth, uint32_t *vlen)
{
    while (len >= 4) {
        uint32_t l = le16(p), t = le16(p + 2);
        if (l > len - 4) return 0;
        if (t == tag && nth-- == 0) { *vlen = l; return p + 4; }
        p += 4 + l;
        len -= 4 + l;
    }
    return 0;
}

/* what the service-ready and ready events told us */
struct a_mem_req { uint32_t id, unit, info, units; };
static struct {
    int svc_ready, ready, htt_conf;
    uint32_t fw_build, phy_cap, rf_chains, ht_cap, vht_cap, max_scan_chans;
    uint32_t eeprom_rd, low2, high2, low5, high5;
    uint32_t svc_map[8];
    struct a_mem_req mem[8];
    int nmem;
    uint8_t mac[6];
    int htt_major, htt_minor;
} a_fw;

static int a_svc_has(int bit) { return bit < 256 && (a_fw.svc_map[bit / 32] >> (bit % 32)) & 1; }

static void a_ev_service_ready(const uint8_t *d, uint32_t n)
{
    uint32_t l;
    const uint8_t *ev = tlv_get(d, n, TAG_SERVICE_READY_EVENT, 0, &l);
    if (!ev || l < 76) { klog(KLOG_WARN, "ath10k: service ready event without its fields"); return; }
    a_fw.fw_build = le32(ev);
    a_fw.phy_cap = le32(ev + 28);
    a_fw.rf_chains = le32(ev + 36);
    a_fw.ht_cap = le32(ev + 40);
    a_fw.vht_cap = le32(ev + 44);
    a_fw.max_scan_chans = le32(ev + 72);
    const uint8_t *r = tlv_get(d, n, TAG_HAL_REG_CAPABILITIES, 0, &l);
    if (r && l >= 36) {
        a_fw.eeprom_rd = le32(r);
        a_fw.low2 = le32(r + 20); a_fw.high2 = le32(r + 24);
        a_fw.low5 = le32(r + 28); a_fw.high5 = le32(r + 32);
    }
    const uint8_t *bm = tlv_get(d, n, TAG_ARRAY_UINT32, 0, &l);
    if (bm) for (uint32_t i = 0; i < 8 && 4 * i + 4 <= l; i++) a_fw.svc_map[i] = le32(bm + 4 * i);
    a_fw.nmem = 0;
    for (int k = 0; k < 4; k++) {
        const uint8_t *arr = tlv_get(d, n, TAG_ARRAY_STRUCT, k, &l);
        if (!arr) break;
        uint32_t ml;
        for (int j = 0; a_fw.nmem < 8; j++) {
            const uint8_t *m = tlv_get(arr, l, TAG_WLAN_HOST_MEM_REQ, j, &ml);
            if (!m || ml < 16) break;
            struct a_mem_req *q = &a_fw.mem[a_fw.nmem++];
            q->id = le32(m); q->unit = le32(m + 4); q->info = le32(m + 8); q->units = le32(m + 12);
        }
    }
    a_fw.svc_ready = 1;
}

static void a_ev_ready(const uint8_t *d, uint32_t n)
{
    uint32_t l;
    const uint8_t *ev = tlv_get(d, n, TAG_READY_EVENT, 0, &l);
    if (!ev || l < 36) { klog(KLOG_WARN, "ath10k: ready event without its fields"); return; }
    memcpy(a_fw.mac, ev + 24, 6);
    uint32_t st = le32(ev + 32);
    if (st) klog(KLOG_WARN, "ath10k: ready event status %u", st);
    a_fw.ready = 1;
}

/* scanning */
static struct {
    int running, done, failed;
    uint32_t started_ms, done_ms, last_freq;
} a_scan;

static void a_ev_scan(const uint8_t *d, uint32_t n)
{
    uint32_t l;
    const uint8_t *ev = tlv_get(d, n, TAG_SCAN_EVENT, 0, &l);
    if (!ev || l < 24) return;
    uint32_t type = le32(ev), reason = le32(ev + 4), freq = le32(ev + 8);
    if (type & WMI_SCAN_EV_FOREIGN_CHANNEL) a_scan.last_freq = freq;
    if (type & (WMI_SCAN_EV_START_FAILED)) {
        klog(KLOG_WARN, "ath10k: scan could not start (reason %u)", reason);
        a_scan.failed = 1;
    }
    if (type & (WMI_SCAN_EV_COMPLETED | WMI_SCAN_EV_START_FAILED)) {
        if (reason && !(type & WMI_SCAN_EV_START_FAILED))
            klog(KLOG_INFO, "ath10k: scan ended early (reason %u)", reason);
        a_scan.running = 0;
        a_scan.done = 1;
        a_scan.done_ms = (uint32_t)clock_ms();
    }
}

static void a_ev_mgmt_rx(const uint8_t *d, uint32_t n)
{
    uint32_t l, fl;
    const uint8_t *h = tlv_get(d, n, TAG_MGMT_RX_HDR, 0, &l);
    const uint8_t *f = tlv_get(d, n, TAG_ARRAY_BYTE, 0, &fl);
    if (!h || l < 24 || !f) return;
    uint32_t chan = le32(h), snr = le32(h + 4), blen = le32(h + 16), status = le32(h + 20);
    if (status & (0x01 | 0x08 | 0x10)) return;             /* CRC, decrypt or MIC error */
    if (blen > fl) blen = fl;
    int freq = chan >= 2000 ? (int)chan : wlan_chan_freq((int)chan);
    wlan_rx_mgmt(f, (int)blen, freq, (int)snr - 95, clock_ms());
    ws_rx_mgmt(f, (int)blen, (int)snr - 95);   /* the AP's answers while joining */
}

static void a_wmi_rx(const uint8_t *d, uint32_t n)
{
    if (n < 4) return;
    uint32_t id = le32(d) & 0xffffff;
    d += 4; n -= 4;
    a_ev_count++;
    switch (id) {
    case WMI_EV_SERVICE_READY: a_ev_service_ready(d, n); break;
    case WMI_EV_READY: a_ev_ready(d, n); break;
    case WMI_EV_SCAN: a_ev_scan(d, n); break;
    case WMI_EV_MGMT_RX: a_ev_mgmt_rx(d, n); break;
    case WMI_EV_CHAN_INFO: break;
    default:
        if (a_wmi_sta_event(id, d, n)) break;  /* vdev, keys, kickout, roam */
        if (a_ev_unknown++ < 8) klog(KLOG_INFO, "ath10k: wmi event %04x (%u bytes)", id, n);
        break;
    }
}

static void a_htt_rx(const uint8_t *d, uint32_t n)
{
    if (!n) return;
    a_htt_count++;
    if (d[0] == HTT_T2H_VERSION_CONF && n >= 3) {
        a_fw.htt_minor = d[1];
        a_fw.htt_major = d[2];
        a_fw.htt_conf = 1;
    } else {
        a_htt_data_rx(d, n);                    /* frames, tx completions, peers */
    }
}

static int a_svc_ready_cond(void) { return a_fw.svc_ready; }
static int a_ready_cond(void) { return a_fw.ready; }
static int a_htt_cond(void) { return a_fw.htt_conf; }

/* WMI_INIT with the resource configuration and the host memory the firmware asked for */
static int a_wmi_init(void)
{
    static void *chunk[8];
    static uint32_t chunk_len[8];
    int nchunk = 0;
    for (int i = 0; i < a_fw.nmem; i++) {
        struct a_mem_req *q = &a_fw.mem[i];
        uint32_t units = q->units;
        if (q->info & 6) units = 33 + 1;        /* per peer (or active peer) */
        else if (q->info & 1) units = 4 + 1;    /* per vdev */
        uint32_t sz = units * ((q->unit + 3) & ~3u);
        klog(KLOG_INFO, "ath10k: firmware asks for host memory %u: %u x %u bytes", q->id, units, q->unit);
        if (!sz || sz > 8u * 1024 * 1024) continue;
        if (!chunk[nchunk] || chunk_len[nchunk] < sz) {
            chunk[nchunk] = mod_dma_alloc(a_self, sz, 4096);
            chunk_len[nchunk] = sz;
        }
        if (!chunk[nchunk]) return -ENOMEM;
        memset(chunk[nchunk], 0, sz);
        nchunk++;
    }
    uint8_t *p = a_cmd_begin();
    if (!p) return -EBUSY;
    uint8_t *v = tlv_put(p, TAG_INIT_CMD, 28);
    put32(v, WMI_ABI_VER0); put32(v + 4, WMI_ABI_VER1); put32(v + 8, WMI_ABI_NS0);
    put32(v + 12, WMI_ABI_NS1); put32(v + 16, 0); put32(v + 20, 0);
    put32(v + 24, (uint32_t)nchunk);
    p = v + 28;
    v = tlv_put(p, TAG_RESOURCE_CONFIG, 44 * 4);
    static const uint32_t cfg[44] = {
        4,          /* num_vdevs */
        33,         /* num_peers */
        0, 0,       /* offload peers, reorder buffers (set below) */
        2,          /* num_peer_keys */
        66,         /* num_tids */
        0x10,       /* ast_skid_limit */
        0x7, 0x7,   /* tx, rx chain mask */
        0x64, 0x64, 0x64, 0x28,   /* rx_timeout_pri */
        1,          /* rx_decap_mode: native wifi */
        4,          /* scan_max_pending_reqs */
        4, 4, 8,    /* bmiss offload vdevs, roam offload vdevs, roam AP profiles */
        0, 0, 0,    /* mcast groups, mcast table, mcast2ucast */
        0x400,      /* tx_dbg_log_size */
        0x20,       /* num_wds_entries */
        0, 0, 0, 0, /* dma burst, mac aggr delim, rx dup check, vow */
        2,          /* gtk_offload_max_vdev */
        1056,       /* num_msdu_desc */
        2,          /* max_frag_entries */
        1, 0x20,    /* tdls vdevs, tdls connections */
        2,          /* beacon_tx_offload_max_vdev */
        5,          /* num_multicast_filter_entries */
        22,         /* num_wow_filters */
        6, 0,       /* keep-alive patterns, size */
        1, 1,       /* tdls sleep sta, buffer sta */
        0, 0, 0, 0, /* wmi_send_separate, ocb vdevs, channels, schedules */
        0,          /* host_capab */
    };
    for (int i = 0; i < 44; i++) put32(v + 4 * i, cfg[i]);
    if (a_svc_has(WMI_SVC_RX_FULL_REORDER)) { put32(v + 8, 4); put32(v + 12, 4); }
    p = v + 44 * 4;
    v = tlv_put(p, TAG_ARRAY_STRUCT, (uint16_t)(nchunk * (4 + 12)));
    for (int i = 0; i < nchunk; i++) {
        uint8_t *c = tlv_put(v, TAG_WLAN_HOST_MEMORY_CHUNK, 12);
        put32(c, a_fw.mem[i].id);
        put32(c + 4, a_phys(chunk[i]));
        put32(c + 8, chunk_len[i]);
        v = c + 12;
    }
    return a_cmd_send(WMI_CMD_INIT, v);
}

static int a_htt_version(void)
{
    uint8_t m[4] = { HTT_H2T_VERSION_REQ, 0, 0, 0 };
    if (a_htt_ep < 0) return -ENOTCONN;
    return a_htc_send(a_htt_ep, m, sizeof m);
}

static int a_vdev_create(int vdev, const uint8_t mac[6])
{
    uint8_t *p = a_cmd_begin();
    if (!p) return -EBUSY;
    uint8_t *v = tlv_put(p, TAG_VDEV_CREATE_CMD, 20);
    put32(v, (uint32_t)vdev);
    put32(v + 4, WMI_VDEV_TYPE_STA);
    put32(v + 8, 0);
    memcpy(v + 12, mac, 6);
    return a_cmd_send(WMI_CMD_VDEV_CREATE, v + 20);
}

/* the channels we may use (world rules: 2.4 GHz 1 to 11 active, 12, 13 and all of 5 GHz passive) */
static const uint16_t a_chans[] = {
    2412, 2417, 2422, 2427, 2432, 2437, 2442, 2447, 2452, 2457, 2462, 2467, 2472,
    5180, 5200, 5220, 5240, 5260, 5280, 5300, 5320,
    5500, 5520, 5540, 5560, 5580, 5600, 5620, 5640, 5660, 5680, 5700, 5720,
    5745, 5765, 5785, 5805, 5825,
};
static uint16_t a_scan_freqs[sizeof a_chans / sizeof a_chans[0]];
static int a_nfreqs;

/* the board's own ranges (MHz) when they look like ranges; 5 GHz only on an 11a-capable board */
static int a_chan_ok(uint16_t f)
{
    if (f < 3000) {
        if (a_fw.low2 >= 2000 && a_fw.high2 >= a_fw.low2) return f >= a_fw.low2 && f <= a_fw.high2;
        return 1;
    }
    if (a_fw.low5 >= 4900 && a_fw.high5 >= a_fw.low5) return f >= a_fw.low5 && f <= a_fw.high5;
    return (a_fw.phy_cap & 1) != 0;
}

static int a_chan_list(void)
{
    a_nfreqs = 0;
    for (unsigned i = 0; i < sizeof a_chans / sizeof a_chans[0]; i++)
        if (a_chan_ok(a_chans[i]) && (a_fw.max_scan_chans < 8 || a_fw.max_scan_chans > 256 ||
                                      (uint32_t)a_nfreqs < a_fw.max_scan_chans))
            a_scan_freqs[a_nfreqs++] = a_chans[i];
    uint8_t *p = a_cmd_begin();
    if (!p) return -EBUSY;
    uint8_t *v = tlv_put(p, TAG_SCAN_CHAN_LIST_CMD, 4);
    put32(v, (uint32_t)a_nfreqs);
    p = v + 4;
    v = tlv_put(p, TAG_ARRAY_STRUCT, (uint16_t)(a_nfreqs * (4 + 24)));
    for (int i = 0; i < a_nfreqs; i++) {
        uint16_t f = a_scan_freqs[i];
        uint8_t *c = tlv_put(v, TAG_CHANNEL, 24);
        int g = f < 3000, ch = wlan_freq_chan(f);
        uint32_t flags = WMI_CHAN_FLAG_ALLOW_HT | WMI_CHAN_FLAG_ALLOW_VHT;
        if (g && ch <= 11) flags |= WMI_CHAN_FLAG_ADHOC_ALLOWED;
        else flags |= WMI_CHAN_FLAG_PASSIVE;
        if (!g && ch >= 52 && ch <= 144) flags |= WMI_CHAN_FLAG_DFS;
        put32(c, f);                            /* mhz */
        put32(c + 4, f);                        /* band_center_freq1 */
        put32(c + 8, 0);
        put32(c + 12, (g ? WMI_MODE_11G : WMI_MODE_11A) | flags);
        c[16] = 0;                              /* min_power (0.5 dBm units) */
        c[17] = 40;                             /* max_power: 20 dBm */
        c[18] = 40;                             /* reg_power */
        c[19] = 0;                              /* reg_classid */
        c[20] = 0;                              /* antenna_max */
        c[21] = 40;                             /* max_tx_power */
        v = c + 24;
    }
    return a_cmd_send(WMI_CMD_SCAN_CHAN_LIST, v);
}

static int a_scan_start(void)
{
    if (a_scan.running) return 0;
    uint8_t *p = a_cmd_begin();
    if (!p) return -EBUSY;
    static const uint8_t ies[16] = { 1, 8, 0x02, 0x04, 0x0b, 0x16, 0x0c, 0x12, 0x18, 0x24,
                                     50, 4, 0x30, 0x48, 0x60, 0x6c };
    uint8_t *v = tlv_put(p, TAG_START_SCAN_CMD, 100);
    put32(v + 0, WMI_SCAN_ID_PREFIX | 0);       /* scan_id */
    put32(v + 4, WMI_SCAN_ID_PREFIX | 1);       /* scan_req_id */
    put32(v + 8, 0);                            /* vdev */
    put32(v + 12, 1);                           /* priority: low */
    put32(v + 16, WMI_SCAN_EV_STARTED | WMI_SCAN_EV_COMPLETED | WMI_SCAN_EV_BSS_CHANNEL |
                  WMI_SCAN_EV_FOREIGN_CHANNEL | WMI_SCAN_EV_FOREIGN_EXIT | WMI_SCAN_EV_DEQUEUED);
    put32(v + 20, 50);                          /* dwell active */
    put32(v + 24, 150);                         /* dwell passive */
    put32(v + 28, 50);                          /* min rest */
    put32(v + 32, 500);                         /* max rest */
    put32(v + 36, 0); put32(v + 40, 0); put32(v + 44, 0);
    put32(v + 48, 20000);                       /* max scan time */
    put32(v + 52, 5);                           /* probe delay */
    put32(v + 56, WMI_SCAN_CHAN_STAT_EVENT ^ WMI_SCAN_FILTER_PROBE_REQ);
    put32(v + 60, 0);                           /* burst duration */
    put32(v + 64, (uint32_t)a_nfreqs);
    put32(v + 68, 1);                           /* bssids */
    put32(v + 72, 1);                           /* ssids */
    put32(v + 76, sizeof ies);
    put32(v + 80, 3);                           /* probes */
    p = v + 100;
    v = tlv_put(p, TAG_ARRAY_UINT32, (uint16_t)(a_nfreqs * 4));
    for (int i = 0; i < a_nfreqs; i++) put32(v + 4 * i, a_scan_freqs[i]);
    p = v + 4 * a_nfreqs;
    v = tlv_put(p, TAG_ARRAY_FIXED_STRUCT, 36);  /* one wildcard SSID */
    p = v + 36;
    v = tlv_put(p, TAG_ARRAY_FIXED_STRUCT, 8);   /* the broadcast BSSID */
    memset(v, 0xff, 6);
    p = v + 8;
    v = tlv_put(p, TAG_ARRAY_BYTE, sizeof ies);
    memcpy(v, ies, sizeof ies);
    p = v + sizeof ies;
    wlan_expire(clock_ms(), 120000);
    a_scan.running = 1;
    a_scan.done = a_scan.failed = 0;
    a_scan.started_ms = (uint32_t)clock_ms();
    wlan_beacons = 0;
    int rc = a_cmd_send(WMI_CMD_START_SCAN, p);
    if (rc) a_scan.running = 0;
    return rc;
}

static int a_scan_stop(void)
{
    uint8_t *p = a_cmd_begin();
    if (!p) return -EBUSY;
    uint8_t *v = tlv_put(p, TAG_STOP_SCAN_CMD, 16);
    put32(v, WMI_SCAN_ID_PREFIX | 1);           /* requestor */
    put32(v + 4, WMI_SCAN_ID_PREFIX | 0);       /* scan id */
    put32(v + 8, 0);                            /* type: one scan */
    put32(v + 12, 0);                           /* vdev */
    return a_cmd_send(WMI_CMD_STOP_SCAN, v + 16);
}
