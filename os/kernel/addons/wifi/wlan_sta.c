/* wlan_sta.c -- split by the Wi-Fi
 * station's DRIVER half (like Linux's mac80211): joining an AP (channel,
 * peer, open authentication, association), the data path and wlan0, keys
 * into the card, the link's health, /dev/wifi and /proc/wifi.  Included by
 * ath10k.c after ath10k_data.c (it uses the a_* firmware commands).
 *
 * The SIGN-IN half (like wpa_supplicant) is the ring-3 program dv-wifi
 * (user/wifi): the saved networks (/etc/devios/wifi.conf), which network to
 * join, the security checks, the WPA2 4-way and group key handshakes
 * (user/wifi/wlan_sec.c), retrying and staying on.  The two talk over
 * /dev/wifi (kernel/wifictl.h); kernel/addons/net/netd.c starts dv-wifi while the node
 * exists.  The data path never waits for dv-wifi; a link stays up when it
 * ends.
 *
 * WHO RUNS WHAT.  The module's one task (ath10k.c's a_main_task) runs
 * ws_main(): it services the copy engines, carries out dv-wifi's requests
 * in order (scan, join, EAPOL out, keys, authorize, leave, probe) and hands
 * EAPOL frames and link events to dv-wifi.  The receive path (a_service,
 * inside that task) only queues.  /proc/wifi (Settings > Network) and the
 * `wifi` command: "on", "off" and "scan" are the driver's; "connect",
 * "disconnect", "forget" and "autoconnect" go to dv-wifi (WE_REQ).
 *
 * LOG MARKERS (the driver's; dv-wifi logs "connecting to", "FAILED to
 * connect", "disconnected", "trying again", the link check and the 4-way
 * handshake's lines through WQ_LOG)
 *   wifi: authenticated / associated (aid <n>) / message 4 ... / connected to "<ssid>" in <ms> ms
 *   wifi: dv-wifi is up (pid <n>) / wifi: dv-wifi closed /dev/wifi */
#include "net_priv.h"
#include "r3apps.h"             /* proc_block */
#include "wifictl.h"

static int a_was_user_off(void);

static int a_scan_run(void);
static void a_log_list(void);

static const char *const ws_state_name[] = { "idle", "connecting", "connecting", "connected", "failed" };

#define WS_SAVED_MAX   16
#define WS_RXQ   64
#define WS_RXF   1536
#define WS_EAPQ  4
#define WS_TXQ   128                            /* frames waiting for the card's queues */
#define WS_TXF   (24 + 8 + 1500)
#define WS_TXQ_ARP 8                            /* the queue's last places are ARP's */
#define WS_TX_BUSY 48                           /* frames in the card from which bulk senders hold back (NETP_LINK_BUSY) */
#define WS_REQQ  (16 * 1024)                    /* dv-wifi's requests waiting for the task */
#define WS_EVQ   (64 * 1024)                    /* events waiting for dv-wifi */

static struct {
    char msg[128];                              /* the status line the panel shows */
    /* dv-wifi's view (WQ_STATE), for /proc/wifi and the `wifi` command */
    int state, want, autoconnect, fails, nsaved, conf_loaded;
    uint64_t retry_at;
    uint8_t saved_len[WS_SAVED_MAX];
    char saved[WS_SAVED_MAX][33];
    /* the network being joined (WQ_JOIN) */
    int kst;                                    /* the driver's own WS_* */
    char ssid[33];
    int ssid_len;
    uint8_t bssid[6];
    uint16_t freq, bint, capab;
    int8_t rssi;
    int sec, group_tkip;
    uint8_t rates_ie[2 + 16], xrates_ie[2 + 16];
    uint8_t rsn_ie[40];
    int rsn_len;
    uint8_t gtk[32];
    int gtk_len, gtk_idx;
    /* progress */
    int vdev_started, peer_made, vdev_up, keys_in, link;
    uint16_t aid, seq;
    int got_auth, auth_status, got_assoc, assoc_status;
    int deauth, deauth_reason, deauth_told;
    uint64_t t0, connected_ms, link_next;
    /* requests (from the command and /proc/wifi) */
    int req_scan, req_connect, req_disconnect, req_stop;
    uint32_t req_seq, connect_seq;
    uint64_t last_scan_ms, panel_read_ms;
    int scanning, stopped_by_user;
    /* wlan0 */
    struct netp_if *nif;
    uint8_t *rxq;
    int rxq_len[WS_RXQ], rxq_h, rxq_t;
    uint8_t eapq[WS_EAPQ][512];
    int eapq_len[WS_EAPQ], eapq_h, eapq_t;
    uint32_t rx_ip, tx_ip, rx_eapol;
    /* where received data frames went, and what wlan0 sent */
    uint32_t gw_ans;                            /* ARP answers from the gateway to us */
    uint32_t rx_data, rx_not_data, rx_short, rx_own, rx_llc, rx_nolink, rx_qfull, rx_arp, rx_ipv4, rx_other;
    uint32_t rx_uni, rx_group;                  /* IP to us alone; broadcast and multicast */
    uint32_t tx_arp, tx_ipv4, tx_err, dbg_rx, dbg_tx;
    uint64_t stat_next;
    uint32_t reconnects;
    uint8_t *txq;
    int txq_len[WS_TXQ], txq_h, txq_t;
    uint32_t tx_queued, tx_drop;
    /* /dev/wifi */
    int cl_pid, cl_hello;
    uint8_t *reqq, *evq;
    uint32_t reqn, evn, ev_dropped;
    struct waitq q;
    kspinlock lk;
} ws;

static void ws_say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void ws_say(const char *fmt, ...)
{
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    kvsnprintf(ws.msg, sizeof ws.msg, fmt, ap);
    __builtin_va_end(ap);
}

static void ws_mac_str(const uint8_t *m, char *b)
{
    ksnprintf(b, 18, "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
}

/* the saved networks, as dv-wifi told (the `wifi` list's "(saved)", /proc/wifi) */
static int ws_saved_find(const char *ssid, int len)
{
    for (int i = 0; i < ws.nsaved; i++)
        if (ws.saved_len[i] == len && !memcmp(ws.saved[i], ssid, (size_t)len)) return 1;
    return 0;
}

/* ------------------------------------------------------------- /dev/wifi */
static void ws_put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static uint32_t ws_get32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

/* one event for dv-wifi; 0 or -ENOTCONN / -ENOBUFS */
static int ws_ev(uint32_t op, const void *a, uint32_t alen, const void *b, uint32_t blen)
{
    int rc = 0;
    kspin_lock(&ws.lk);
    if (!ws.cl_hello || !ws.evq) rc = -ENOTCONN;
    else if (ws.evn + 8 + alen + blen > WS_EVQ) {
        if (!ws.ev_dropped++) klog(KLOG_WARN, "wifi: dv-wifi is not reading its events: dropping");
        rc = -ENOBUFS;
    } else {
        uint8_t *p = ws.evq + ws.evn;
        ws_put32(p, op); ws_put32(p + 4, alen + blen);
        if (alen) memcpy(p + 8, a, alen);
        if (blen) memcpy(p + 8 + alen, b, blen);
        ws.evn += 8 + alen + blen;
    }
    kspin_unlock(&ws.lk);
    if (!rc) waitq_wake_all(&ws.q);
    return rc;
}

static int ws_card_state(void)
{
    return a_state == A_UP ? WC_UP : a_state == A_BOOTING ? WC_BOOTING : a_state == A_FAILED ? WC_FAILED :
           a_state == A_CRASHED ? WC_CRASHED : WC_OFF;
}
static void ws_card_ev(int st, int fresh)
{
    struct wifi_card c;
    memset(&c, 0, sizeof c);
    c.state = (uint8_t)st;
    c.fresh = (uint8_t)fresh;
    c.user_off = (uint8_t)a_was_user_off();
    c.stopped_by_user = (uint8_t)ws.stopped_by_user;
    c.joined = (uint8_t)(ws.kst == WS_CONNECTED);
    if (a_fw.ready) memcpy(c.mac, a_fw.mac, 6);
    if (c.joined) {
        memcpy(c.bssid, ws.bssid, 6);
        c.ssid_len = (uint8_t)ws.ssid_len;
        memcpy(c.ssid, ws.ssid, (size_t)ws.ssid_len);
        c.sec = (uint8_t)ws.sec;
    }
    ws_ev(WE_CARD, &c, sizeof c, 0, 0);
}

static int a_other_net_up(void);                /* ath10k.c */
static void ws_link_ev(void)
{
    struct wifi_link l;
    memset(&l, 0, sizeof l);
    l.rx_data = ws.rx_data;
    l.deauth = (uint8_t)ws.deauth;
    l.deauth_reason = (uint16_t)ws.deauth_reason;
    l.bmiss = (uint8_t)a_ev.bmiss;
    l.kickout = (uint8_t)a_ev.kickout;
    a_ev.bmiss = a_ev.kickout = 0;
    l.configured = (uint8_t)(ws.nif && ws.nif->i.configured);
    l.up = (uint8_t)ws.link;
    if (l.configured && ws.nif->i.gateway) l.gw = (uint8_t)(WL_GW | (ws.gw_ans & 0x7f));
    l.tx = a_ds.tx_data; l.tx_ok = a_ds.compl_ok; l.tx_noack = a_ds.compl_noack;
    l.arp_tx = a_ds.arp_tx; l.arp_ok = a_ds.arp_ok; l.arp_noack = a_ds.arp_noack;
    l.rx_uni = ws.rx_uni; l.rx_group = ws.rx_group;
    l.slots = (uint16_t)a_tx_in_card();
    l.queue = (uint16_t)((ws.txq_t - ws.txq_h + WS_TXQ) % WS_TXQ);
    l.alone = (uint8_t)!a_other_net_up();
    ws_ev(WE_LINK, &l, sizeof l, 0, 0);
}

/* the networks of the last scan, then "the scan is over" */
static void ws_scan_ev(int rc)
{
    struct wlan_bss *v[WLAN_MAX_BSS];
    int n = wlan_sorted(v, WLAN_MAX_BSS);
    uint64_t now = clock_ms();
    for (int i = 0; i < n; i++) {
        struct wifi_bss b;
        memset(&b, 0, sizeof b);
        memcpy(b.bssid, v[i]->bssid, 6);
        b.ssid_len = v[i]->ssid_len;
        memcpy(b.ssid, v[i]->ssid, sizeof b.ssid);
        b.chan = v[i]->chan; b.rssi = v[i]->rssi; b.sec = v[i]->sec; b.ccmp = v[i]->ccmp;
        b.freq = v[i]->freq; b.capab = v[i]->capab; b.beacon_int = v[i]->beacon_int;
        b.age_ms = now > v[i]->seen_ms ? (uint32_t)(now - v[i]->seen_ms) : 0;
        b.ie_len = v[i]->ie_len > WIFI_IE_MAX ? WIFI_IE_MAX : v[i]->ie_len;
        memcpy(b.ie, v[i]->ie, b.ie_len);
        ws_ev(WE_BSS, &b, (uint32_t)(sizeof b - WIFI_IE_MAX + b.ie_len), 0, 0);
    }
    int32_t r = rc;
    ws_ev(WE_SCAN, &r, 4, 0, 0);
}

static void *ws_d_open(void *ctx, int flags, int *err)
{
    (void)ctx; (void)flags;
    int pid = proc_self();
    if (pid <= 0) { *err = -EPERM; return 0; }
    if (ws.cl_pid) { *err = -EBUSY; return 0; }
    if (!ws.reqq) ws.reqq = kmalloc(WS_REQQ);
    if (!ws.evq) ws.evq = kmalloc(WS_EVQ);
    if (!ws.reqq || !ws.evq) { *err = -ENOMEM; return 0; }
    ws.cl_pid = pid;
    ws.cl_hello = 0;
    ws.reqn = ws.evn = 0;
    return &ws;
}
static void ws_d_close(void *ctx)
{
    (void)ctx;
    kspin_lock(&ws.lk);
    int was = ws.cl_hello;
    ws.cl_pid = ws.cl_hello = 0;
    ws.reqn = ws.evn = 0;
    kspin_unlock(&ws.lk);
    if (was) klog(KLOG_INFO, "wifi: dv-wifi closed %s%s", WIFI_DEV, ws.link ? " (the link stays up)" : "");
    ws.state = WS_IDLE;
    ws.req_connect = 0;
    ws.retry_at = 0;
    waitq_wake_all(&ws.q);
}
static ssize_t ws_d_write(void *ctx, const void *buf, size_t n, uint64_t off, int flags)
{
    (void)ctx; (void)off; (void)flags;
    const uint8_t *b = buf;
    size_t i = 0;
    while (i + 8 <= n) {
        uint32_t op = ws_get32(b + i), len = ws_get32(b + i + 4);
        if (len > WIFI_MAXREC || i + 8 + len > n) return -EINVAL;
        i += 8 + len;
    }
    if (i != n) return -EINVAL;
    for (i = 0; i < n;) {
        uint32_t op = ws_get32(b + i), len = ws_get32(b + i + 4);
        const uint8_t *p = b + i + 8;
        i += 8 + len;
        if (op == WQ_HELLO) {                   /* at once: the events start now */
            kspin_lock(&ws.lk);
            ws.cl_hello = 1;
            kspin_unlock(&ws.lk);
            klog(KLOG_INFO, "wifi: dv-wifi is up (pid %d, protocol %u)", ws.cl_pid, len >= 4 ? ws_get32(p) : 0);
            ws_card_ev(ws_card_state(), 0);
            if (ws.kst == WS_CONNECTED) ws_link_ev();
            continue;
        }
        if (op == WQ_LOG) {                     /* at once too: no need for the task */
            if (len > 4) {
                char t[300];
                uint32_t k = len - 4 < sizeof t - 1 ? len - 4 : (uint32_t)sizeof t - 1;
                memcpy(t, p + 4, k);
                t[k] = 0;
                int lv = (int)ws_get32(p);
                klog(lv < KLOG_EMERG || lv > KLOG_DEBUG ? KLOG_INFO : lv, "%s", t);
            }
            continue;
        }
        if (op == WQ_SAY) {
            uint32_t k = len < sizeof ws.msg - 1 ? len : (uint32_t)sizeof ws.msg - 1;
            memcpy(ws.msg, p, k);
            ws.msg[k] = 0;
            continue;
        }
        if (op == WQ_STATE && len >= sizeof(struct wifi_state)) {
            struct wifi_state s;
            memcpy(&s, p, sizeof s);
            ws.state = s.state; ws.want = s.want; ws.autoconnect = s.autoconnect; ws.fails = s.fails;
            ws.retry_at = s.retry_in_ms ? clock_ms() + s.retry_in_ms : 0;
            if (ws.req_connect && (int32_t)(s.done_seq - ws.connect_seq) >= 0 && !s.busy) ws.req_connect = 0;
            int ns = s.nsaved > WS_SAVED_MAX ? WS_SAVED_MAX : s.nsaved;
            const uint8_t *q = p + sizeof s;
            ws.nsaved = 0;
            for (int k = 0; k < ns && q + 33 <= p + len; k++, q += 33) {
                ws.saved_len[k] = q[0] > 32 ? 32 : q[0];
                memcpy(ws.saved[k], q + 1, 32);
                ws.saved[k][32] = 0;
                ws.nsaved = k + 1;
            }
            ws.conf_loaded = 1;
            continue;
        }
        if (op == WQ_NOTIFY) {
            char t[200];
            uint32_t k = len < sizeof t - 1 ? len : (uint32_t)sizeof t - 1;
            memcpy(t, p, k);
            t[k] = 0;
            ui_notify("Wi-Fi", t, UI_ICON_WARNING);
            continue;
        }
        kspin_lock(&ws.lk);                     /* the rest is the task's, in order */
        if (ws.reqn + 8 + len <= WS_REQQ) {
            memcpy(ws.reqq + ws.reqn, b + i - 8 - len, 8 + len);
            ws.reqn += 8 + len;
        } else klog(KLOG_WARN, "wifi: dv-wifi's request %u dropped (queue full)", op);
        kspin_unlock(&ws.lk);
    }
    return (ssize_t)n;
}
static ssize_t ws_d_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)ctx; (void)off;
    if (!ws.evn) {
        if (flags & O_NONBLOCK) return -EAGAIN;
        int r = proc_block(&ws.q, 250);
        if (r == -EINTR) return -EINTR;
        if (!ws.evn) return -EAGAIN;
    }
    kspin_lock(&ws.lk);
    uint32_t k = 0;
    while (k < ws.evn) {
        uint32_t l = 8 + ws_get32(ws.evq + k + 4);
        if (k + l > n) break;
        k += l;
    }
    if (k) {
        memcpy(buf, ws.evq, k);
        memmove(ws.evq, ws.evq + k, ws.evn - k);
        ws.evn -= k;
        if (!ws.evn) ws.ev_dropped = 0;
    }
    kspin_unlock(&ws.lk);
    return k ? (ssize_t)k : -EINVAL;
}
static int ws_d_poll(void *ctx) { (void)ctx; return VFS_POLLOUT | (ws.evn ? VFS_POLLIN : 0); }
static const struct vfs_node_ops ws_d_ops = { .read = ws_d_read, .write = ws_d_write, .poll = ws_d_poll,
                                              .close = ws_d_close, .open_priv = ws_d_open };

/* the next queued request of dv-wifi (the task's); 0 = none.  *len, the payload in p (cap bytes) */
static uint32_t ws_req_take(uint8_t *p, uint32_t cap, uint32_t *len)
{
    uint32_t op = 0;
    kspin_lock(&ws.lk);
    if (ws.reqn >= 8) {
        op = ws_get32(ws.reqq);
        uint32_t l = ws_get32(ws.reqq + 4);
        *len = l < cap ? l : cap;
        memcpy(p, ws.reqq + 8, *len);
        memmove(ws.reqq, ws.reqq + 8 + l, ws.reqn - 8 - l);
        ws.reqn -= 8 + l;
    }
    kspin_unlock(&ws.lk);
    return op;
}

/* ------------------------------------------------------------- receiving */
/* a data frame from the AP (native wifi: its header padded to 4; else a plain 802.11 frame that the
 * firmware already decrypted): EAPOL to the handshake, the rest to wlan0 as Ethernet */
static void ws_rx_data(const uint8_t *f, int len, int nwifi)
{
    ws.rx_data++;
    if (ws.kst == WS_CONNECTED && ws.dbg_rx < 6) {    /* the first frames after a connect, for the log */
        ws.dbg_rx++;
        klog(KLOG_INFO, "wifi: rx %d bytes (%s), type %02x%02x", len, nwifi ? "native wifi" : "802.11", len > 1 ? f[0] : 0, len > 1 ? f[1] : 0);
    }
    if (len < 24 + 8) { ws.rx_short++; return; }
    uint8_t fc0 = f[0], fc1 = f[1];
    if ((fc0 & 0x0c) != 0x08) { ws.rx_not_data++; return; }    /* data frames only */
    if (fc0 & 0x40) { ws.rx_not_data++; return; }               /* null data and friends carry nothing */
    int hl = 24;
    if ((fc1 & 3) == 3) hl += 6;
    if (fc0 & 0x80) hl += 2;                    /* QoS (should be gone in native wifi) */
    if (fc1 & 0x80 && fc0 & 0x80) hl += 4;
    if (nwifi) hl = (hl + 3) & ~3;              /* this firmware pads the decapped header to 4 */
    if (len < hl + 8) { ws.rx_short++; return; }
    const uint8_t *da = f + 4, *sa = (fc1 & 2) ? f + 16 : f + 10;
    if ((fc1 & 3) == 3) sa = f + 24;
    if (!memcmp(sa, a_fw.mac, 6)) { ws.rx_own++; return; }      /* our own broadcast coming back */
    const uint8_t *llc = f + hl;
    if (llc[0] != 0xaa || llc[1] != 0xaa || llc[2] != 0x03 || llc[3] || llc[4] || (llc[5] && llc[5] != 0xf8)) {
        ws.rx_llc++;
        return;
    }
    uint16_t type = (uint16_t)(llc[6] << 8 | llc[7]);
    const uint8_t *pl = llc + 8;
    int pn = len - hl - 8;
    if (type == 0x888e) {                       /* EAPOL: the handshake's */
        int t = (ws.eapq_t + 1) % WS_EAPQ;
        if (t == ws.eapq_h || pn > 512) return;
        memcpy(ws.eapq[ws.eapq_t], pl, (size_t)pn);
        ws.eapq_len[ws.eapq_t] = pn;
        ws.eapq_t = t;
        ws.rx_eapol++;
        return;
    }
    if (!ws.link || !ws.rxq || pn + 14 > WS_RXF) { ws.rx_nolink++; return; }
    int t = (ws.rxq_t + 1) % WS_RXQ;
    if (t == ws.rxq_h) { ws.rx_qfull++; return; }               /* the IP stack is behind: drop */
    /* an ARP answer from the gateway to us: what we send gets through too */
    if (type == 0x0806 && pn >= 28 && pl[6] == 0 && pl[7] == 2 && !memcmp(da, a_fw.mac, 6) && ws.nif &&
        ws.nif->i.gateway && get_be32(pl + 14) == ws.nif->i.gateway) ws.gw_ans++;
    if (da[0] & 1) ws.rx_group++; else if (type != 0x0806) ws.rx_uni++;
    if (type == 0x0800) ws.rx_ipv4++; else if (type == 0x0806) ws.rx_arp++; else ws.rx_other++;
    uint8_t *e = ws.rxq + (size_t)ws.rxq_t * WS_RXF;
    memcpy(e, da, 6);
    memcpy(e + 6, sa, 6);
    e[12] = (uint8_t)(type >> 8); e[13] = (uint8_t)type;
    memcpy(e + 14, pl, (size_t)pn);
    ws.rxq_len[ws.rxq_t] = pn + 14;
    ws.rxq_t = t;
    ws.rx_ip++;
}

/* a management frame (WMI): the AP's answers, and its goodbyes */
static void ws_rx_mgmt(const uint8_t *f, int len, int rssi)
{
    (void)rssi;
    if (len < 24 || ws.kst == WS_IDLE || ws.kst == WS_FAILED) return;
    int st = f[0] >> 4;
    if (memcmp(f + 10, ws.bssid, 6) || memcmp(f + 4, a_fw.mac, 6)) return;    /* from our AP, to us */
    const uint8_t *b = f + 24;
    int bl = len - 24;
    if (st == 11 && bl >= 6) {                  /* authentication */
        if ((b[2] | b[3] << 8) != 2) return;
        ws.auth_status = b[4] | b[5] << 8;
        ws.got_auth = 1;
    } else if ((st == 1 || st == 3) && bl >= 6) {   /* (re)association response */
        ws.assoc_status = b[2] | b[3] << 8;
        ws.aid = (uint16_t)((b[4] | b[5] << 8) & 0x3fff);
        ws.got_assoc = 1;
    } else if ((st == 12 || st == 10) && bl >= 2) { /* deauthentication, disassociation */
        ws.deauth_reason = b[0] | b[1] << 8;
        ws.deauth = 1;
    }
}

/* the data path's counters on one line */
static void ws_stats(char *b, int cap)
{
    ksnprintf(b, (size_t)cap,
              "tx data %u (ip %u, arp %u, errors %u), completions ok %u, no ack %u, discarded %u, other %u; "
              "rx in-order %u (%u frames, %u offloaded, %u bad address), data %u: to wlan0 ip %u arp %u other %u, "
              "eapol %u; dropped: not done %u, fcs %u, decrypt %u, mic %u, length %u, not data %u, short %u, own %u, "
              "llc %u, no link %u, queue full %u; ring indications %u, other htt %u; tx waited %u (no slot %u, "
              "ring full %u), reconnects %u; to us %u, group %u; arp acked %u, not %u",
              a_ds.tx_data, ws.tx_ipv4, ws.tx_arp, ws.tx_err, a_ds.compl_ok, a_ds.compl_noack, a_ds.compl_discard,
              a_ds.compl_postpone + a_ds.compl_dlfail + a_ds.compl_other, a_ds.inord, a_ds.inord_msdu, a_ds.offload,
              a_ds.bad_paddr, ws.rx_data, ws.rx_ipv4, ws.rx_arp, ws.rx_other, ws.rx_eapol, a_ds.not_done, a_ds.fcs,
              a_ds.decrypt, a_ds.mic, a_ds.mpdu_len + a_ds.bad_len, ws.rx_not_data, ws.rx_short, ws.rx_own, ws.rx_llc,
              ws.rx_nolink, ws.rx_qfull, a_ds.ring_ind, a_ds.htt_other, ws.tx_queued, a_ds.tx_noslot, a_ds.tx_noring,
              ws.reconnects, ws.rx_uni, ws.rx_group, a_ds.arp_ok, a_ds.arp_noack);
}

/* ------------------------------------------------------------- sending */
static int ws_hdr(uint8_t *f, int fc0, int fc1, const uint8_t *a1, const uint8_t *a3)
{
    memset(f, 0, 24);
    f[0] = (uint8_t)fc0;
    f[1] = (uint8_t)fc1;
    memcpy(f + 4, a1, 6);
    memcpy(f + 10, a_fw.mac, 6);
    memcpy(f + 16, a3, 6);
    uint16_t sc = (uint16_t)(ws.seq++ << 4);
    f[22] = (uint8_t)sc; f[23] = (uint8_t)(sc >> 8);
    return 24;
}

static int ws_send_auth(void)
{
    uint8_t f[30];
    int o = ws_hdr(f, 0xb0, 0, ws.bssid, ws.bssid);
    memset(f + o, 0, 6);
    f[o + 2] = 1;                               /* open system, transaction 1, status 0 */
    return a_htt_tx(f, o + 6, 1);
}

static int ws_send_deauth(int reason)
{
    uint8_t f[26];
    int o = ws_hdr(f, 0xc0, 0, ws.bssid, ws.bssid);
    f[o] = (uint8_t)reason; f[o + 1] = (uint8_t)(reason >> 8);
    return a_htt_tx(f, o + 2, 1);
}

static int ws_send_assoc(void)
{
    uint8_t f[160];
    int o = ws_hdr(f, 0x00, 0, ws.bssid, ws.bssid);
    uint16_t cap = (uint16_t)(0x0001 | (ws.capab & (0x0010 | 0x0020 | 0x0400)));
    f[o++] = (uint8_t)cap; f[o++] = (uint8_t)(cap >> 8);
    f[o++] = 10; f[o++] = 0;                    /* listen interval */
    f[o++] = 0; f[o++] = (uint8_t)ws.ssid_len;
    memcpy(f + o, ws.ssid, (size_t)ws.ssid_len); o += ws.ssid_len;
    if (ws.rates_ie[1]) { memcpy(f + o, ws.rates_ie, (size_t)ws.rates_ie[1] + 2); o += ws.rates_ie[1] + 2; }
    if (ws.xrates_ie[1]) { memcpy(f + o, ws.xrates_ie, (size_t)ws.xrates_ie[1] + 2); o += ws.xrates_ie[1] + 2; }
    if (ws.rsn_len) { memcpy(f + o, ws.rsn_ie, (size_t)ws.rsn_len); o += ws.rsn_len; }
    return a_htt_tx(f, o, 1);
}

/* a data frame's flags byte: to-DS, and Protected once the pairwise key is in.  The firmware encrypts
 * a native-wifi frame only when its header says Protected: Linux's mac80211 sets the bit for every
 * frame with a key (ieee80211_check_fast_xmit), and without it our frames went out in the clear
 * after the handshake, which the AP drops (the 20:21 laptop log: DHCP never answered). */
static int ws_data_fc1(void) { return 0x01 | (ws.keys_in && ws.sec != WSEC_OPEN ? 0x40 : 0); }

/* an EAPOL frame to the AP: native wifi (to-DS) + LLC/SNAP 888e */
static int ws_send_eapol(const uint8_t *e, int len)
{
    uint8_t f[24 + 8 + 512];
    if (len > 512) return -EMSGSIZE;
    int o = ws_hdr(f, 0x08, ws_data_fc1(), ws.bssid, ws.bssid);
    static const uint8_t snap[8] = { 0xaa, 0xaa, 0x03, 0, 0, 0, 0x88, 0x8e };
    memcpy(f + o, snap, 8);
    memcpy(f + o + 8, e, (size_t)len);
    return a_htt_tx(f, o + 8 + len, 0);
}

/* ------------------------------------------------------------- wlan0 */
/* frames the card could not take yet (its 256 slots or the copy engine's ring were
 * full: the "errors" of the 10 s lines, ~5% of a TCP upload) wait here, in order, and go out as
 * completions free room (ws_txq_pump, from ws_main and the next send); dropped only when full */
static void ws_txq_pump(void)
{
    while (ws.txq && ws.txq_h != ws.txq_t) {
        if (a_htt_tx(ws.txq + (size_t)ws.txq_h * WS_TXF, ws.txq_len[ws.txq_h], 0)) return;
        ws.txq_h = (ws.txq_h + 1) % WS_TXQ;
    }
}
static int ws_txq_add(const uint8_t *f, int len)
{
    int t = (ws.txq_t + 1) % WS_TXQ;
    if (!ws.txq || t == ws.txq_h || len > WS_TXF) return -ENOBUFS;
    int left = (ws.txq_h - t + WS_TXQ) % WS_TXQ;
    if (left <= WS_TXQ_ARP && !(len >= 32 && f[30] == 8 && f[31] == 6)) return -ENOBUFS;
    memcpy(ws.txq + (size_t)ws.txq_t * WS_TXF, f, (size_t)len);
    ws.txq_len[ws.txq_t] = len;
    ws.txq_t = t;
    ws.tx_queued++;
    return 0;
}

static int ws_nd_tx(struct netp_if *n, const void *frame, int len)
{
    (void)n;
    const uint8_t *e = frame;
    if (!ws.link) return -ENETDOWN;
    if (len < 14 || len > 1514) return -EINVAL;
    uint8_t f[24 + 8 + 1500];
    int o = ws_hdr(f, 0x08, ws_data_fc1(), ws.bssid, e);    /* to the AP; addr3 = the final destination */
    memcpy(f + 10, e + 6, 6);
    static const uint8_t snap[6] = { 0xaa, 0xaa, 0x03, 0, 0, 0 };
    memcpy(f + o, snap, 6);
    memcpy(f + o + 6, e + 12, 2);
    memcpy(f + o + 8, e + 14, (size_t)(len - 14));
    ws_txq_pump();
    int rc = ws.txq_h != ws.txq_t ? -ENOBUFS : a_htt_tx(f, o + 8 + len - 14, 0);
    if ((rc == -ENOBUFS || rc == -EAGAIN) && !ws_txq_add(f, o + 8 + len - 14)) rc = 0;
    if (!rc) {
        ws.tx_ip++;
        if (e[12] == 8 && e[13] == 0) ws.tx_ipv4++; else if (e[12] == 8 && e[13] == 6) ws.tx_arp++;
    } else {
        ws.tx_err++;
    }
    if (ws.dbg_tx < 4) {                        /* the first frames wlan0 sends, for the log */
        ws.dbg_tx++;
        klog(KLOG_INFO, "wifi: tx %d bytes, type %02x%02x, to ..%02x: %s", o + 8 + len - 14, e[12], e[13], e[5], rc ? kstrerror(rc) : "queued");
    }
    return rc ? -ENOBUFS : 0;
}
static int ws_nd_rx(struct netp_if *n, uint8_t *buf, int cap)
{
    (void)n;
    if (ws.rxq_h == ws.rxq_t) return 0;
    int l = ws.rxq_len[ws.rxq_h];
    if (l > cap) l = cap;
    memcpy(buf, ws.rxq + (size_t)ws.rxq_h * WS_RXF, (size_t)l);
    ws.rxq_h = (ws.rxq_h + 1) % WS_RXQ;
    return l;
}
static int ws_nd_rx_ready(struct netp_if *n) { (void)n; return ws.rxq_h != ws.rxq_t; }
static int ws_nd_link(struct netp_if *n)
{
    (void)n;
    if (!ws.link) return 0;
    int busy = ws.txq_h != ws.txq_t || a_tx_in_card() >= WS_TX_BUSY;
    return NETP_LINK_UP | NETP_LINK_FD | (busy ? NETP_LINK_BUSY : 0) | (54 << 8);
}
static void ws_nd_wol(struct netp_if *n) { (void)n; }
static const struct netp_drv ws_drv = {
    .name = "ath10k", .tx = ws_nd_tx, .rx = ws_nd_rx, .rx_ready = ws_nd_rx_ready, .link = ws_nd_link, .wol = ws_nd_wol,
};

static void ws_link_up(void)
{
    if (!ws.rxq) ws.rxq = kmalloc((size_t)WS_RXQ * WS_RXF);
    if (!ws.txq) ws.txq = kmalloc((size_t)WS_TXQ * WS_TXF);
    ws.rxq_h = ws.rxq_t = 0;
    ws.txq_h = ws.txq_t = 0;
    ws.link = 1;
    if (!ws.nif) {
        ws.nif = netp_attach(&ws_drv, a_pdev, a_fw.mac, a_self);
        if (ws.nif) {
            strlcpy(ws.nif->i.name, "wlan0", sizeof ws.nif->i.name);
            klog(KLOG_INFO, "wifi: wlan0 is up (DHCP next)");
        } else {
            klog(KLOG_WARN, "wifi: no room for another network interface");
        }
    }
}

static void ws_link_down(void)
{
    ws.link = 0;
    ws.rxq_h = ws.rxq_t = 0;
    ws.txq_h = ws.txq_t = 0;                    /* built for the old keys and AP */
}

/* -------------------------------------------------------------- keys */
static int ws_install_gtk(void)
{
    uint8_t k[32];
    int klen = ws.gtk_len, mic = 0;
    uint32_t cipher = WMI_CIPHER_AES_CCM;
    memcpy(k, ws.gtk, (size_t)klen);
    if (ws.group_tkip) {                        /* swap the Michael keys: we receive with the AP's tx key */
        if (klen != 32) return -EINVAL;
        memcpy(k + 16, ws.gtk + 24, 8);
        memcpy(k + 24, ws.gtk + 16, 8);
        cipher = WMI_CIPHER_TKIP;
        mic = 8;
    } else if (klen != 16) {
        return -EINVAL;
    }
    int rc = a_install_key(ws.bssid, ws.gtk_idx, WMI_KEY_GROUP, cipher, k, klen, mic);
    crypto_wipe(k, sizeof k);
    if (!rc) rc = a_wait(a_key_cond, 2000);
    if (!rc && a_ev.key_status) rc = -EIO;
    return rc;
}

/* WQ_KEY.  Pairwise: message 4 must be on the air before the key goes in, or the firmware encrypts
 * it and the AP never sees it: wait for the last EAPOL frame's completion (as wpa_supplicant waits
 * for the tx status), 500 ms */
static int ws_key(const struct wifi_key *q)
{
    if (q->kind == WK_GROUP) {
        if (q->len > 32) return -EINVAL;
        memcpy(ws.gtk, q->key, q->len);
        ws.gtk_len = q->len;
        ws.gtk_idx = q->idx;
        ws.group_tkip = q->tkip;
        int rc = ws_install_gtk();
        crypto_wipe(ws.gtk, sizeof ws.gtk);
        return rc;
    }
    if (q->len != 16) return -EINVAL;
    int m4 = a_tx_last;
    uint64_t t = clock_ms();
    a_tx_watch = m4;
    a_tx_watch_t = t;
    while (clock_ms() - t < 500 && m4 >= 0 && a_tx_st[m4] == 0xff) { a_service(); task_sleep_ms(1); }
    klog(KLOG_INFO, "wifi: message 4 %s after %u ms", m4 < 0 ? "not queued" : a_tx_st[m4] == 0 ? "acked" :
         a_tx_st[m4] == 0xff ? "not completed" : a_tx_st[m4] == 2 ? "not acked" : "dropped",
         (unsigned)(clock_ms() - t));
    int rc = a_install_key(ws.bssid, 0, WMI_KEY_PAIRWISE, WMI_CIPHER_AES_CCM, q->key, 16, 0);
    if (!rc) rc = a_wait(a_key_cond, 2000);
    if (!rc && a_ev.key_status) rc = -EIO;
    if (rc) { klog(KLOG_ERR, "wifi: the pairwise key did not go in: %s", kstrerror(rc)); ws_say("The card refused the key."); return rc; }
    ws.keys_in = 1;
    return 0;
}

/* EAPOL frames from the AP go to dv-wifi (open networks have none) */
static void ws_eapol_pump(void)
{
    while (ws.eapq_h != ws.eapq_t) {
        int i = ws.eapq_h;
        ws.eapq_h = (ws.eapq_h + 1) % WS_EAPQ;
        if (!ws.sec || (ws.kst != WS_HANDSHAKE && ws.kst != WS_CONNECTED)) continue;
        ws_ev(WE_EAPOL, ws.eapq[i], (uint32_t)ws.eapq_len[i], 0, 0);
    }
}

/* wait for cond (servicing the card) at most ms; 0, -ETIMEDOUT, -ENODEV, -EINTR */
static int ws_wait(int (*cond)(void), uint32_t ms)
{
    uint64_t t0 = clock_ms();
    for (;;) {
        a_service();
        if (cond()) return 0;
        if (a_dead || a_state != A_UP) return -ENODEV;
        if (ws.req_stop || task_stop_requested()) return -EINTR;
        if (clock_ms() - t0 > ms) return -ETIMEDOUT;
        task_sleep_ms(1);
    }
}

static int ws_auth_cond(void) { return ws.got_auth || ws.deauth; }
static int ws_assoc_cond(void) { return ws.got_assoc || ws.deauth; }

/* ------------------------------------------------------------ teardown */
static void ws_teardown(void)
{
    ws_link_down();
    if (a_state == A_UP && !a_dead) {
        if (ws.vdev_up) { ws_send_deauth(3); task_sleep_ms(10); a_vdev_word(WMI_CMD_VDEV_DOWN, TAG_VDEV_DOWN_CMD); }
        if (ws.peer_made) a_peer_delete(ws.bssid);
        if (ws.vdev_started) {
            a_ev.stopped = 0;
            a_vdev_word(WMI_CMD_VDEV_STOP, TAG_VDEV_STOP_CMD);
            a_wait(a_stopped_cond, 1000);
        }
    }
    ws.vdev_up = ws.peer_made = ws.vdev_started = ws.keys_in = 0;
    ws.kst = WS_IDLE;
    crypto_wipe(ws.gtk, sizeof ws.gtk);
}

static const char *ws_status_text(int s)
{
    switch (s) {
    case 1: return "unspecified failure";
    case 10: return "the AP cannot support our capabilities";
    case 12: return "refused for another reason";
    case 13: return "the AP does not support open authentication";
    case 17: return "the AP has too many clients";
    case 18: return "our rates are not the AP's";
    case 23: case 24: case 27: return "the AP wants features this driver does not have yet (HT)";
    case 40: case 41: case 42: return "the security settings do not match";
    case 43: case 44: case 45: case 46: return "the security settings do not match";
    default: return "refused";
    }
}

/* the join failed: undo, and tell dv-wifi why (it logs "FAILED to connect") */
static void ws_join_fail(int status, const char *why)
{
    struct wifi_joined j;
    memset(&j, 0, sizeof j);
    j.rc = -EIO;
    j.status = (uint16_t)status;
    strlcpy(j.why, why, sizeof j.why);
    ws_teardown();
    ws_ev(WE_JOIN, &j, sizeof j, 0, 0);
}

static int ws_ie(const struct wlan_bss *b, int id, const uint8_t **v)
{
    for (int o = 0; o + 2 <= b->ie_len;) {
        int l = b->ie[o + 1];
        if (o + 2 + l > b->ie_len) break;
        if (b->ie[o] == id) { *v = b->ie + o + 2; return l; }
        o += 2 + l;
    }
    return -1;
}

static int ws_scan_now(void)
{
    ws.scanning = 1;
    int rc = a_scan_run();
    ws.scanning = 0;
    ws.last_scan_ms = clock_ms();
    ws_scan_ev(rc);
    return rc;
}

/* --------------------------------------------------------------- join */
/* WQ_JOIN: the AP dv-wifi picked (from the scan table) -> channel, peer, open authentication,
 * association, peer assoc, vdev up.  Open: the link comes up when dv-wifi says WQ_AUTHORIZE;
 * WPA2: the handshake's EAPOL frames go between the AP and dv-wifi first. */
static void ws_join(const struct wifi_join *q)
{
    if (ws.kst != WS_IDLE && ws.kst != WS_FAILED) ws_teardown();
    memset(&ws.vdev_started, 0, (size_t)((uint8_t *)&ws.t0 - (uint8_t *)&ws.vdev_started));
    ws.eapq_h = ws.eapq_t = 0;
    a_ev.kickout = a_ev.bmiss = 0;
    ws.ssid_len = q->ssid_len > 32 ? 32 : q->ssid_len;
    memcpy(ws.ssid, q->ssid, (size_t)ws.ssid_len);
    ws.ssid[ws.ssid_len] = 0;
    memcpy(ws.bssid, q->bssid, 6);
    ws.kst = WS_CONNECTING;
    ws.t0 = clock_ms() - q->t0_ms;
    struct wlan_bss *b = 0;
    for (int i = 0; i < WLAN_MAX_BSS && !b; i++)
        if (wlan_bss[i].used && !memcmp(wlan_bss[i].bssid, q->bssid, 6)) b = &wlan_bss[i];
    if (!b) { ws_join_fail(0, "the network is not in range"); return; }
    ws.freq = b->freq;
    ws.bint = b->beacon_int;
    ws.capab = b->capab;
    ws.rssi = b->rssi;
    ws.sec = q->sec;
    const uint8_t *v;
    int l;
    memset(ws.rates_ie, 0, sizeof ws.rates_ie);
    memset(ws.xrates_ie, 0, sizeof ws.xrates_ie);
    if ((l = ws_ie(b, 1, &v)) > 0 && l <= 8) { ws.rates_ie[0] = 1; ws.rates_ie[1] = (uint8_t)l; memcpy(ws.rates_ie + 2, v, (size_t)l); }
    if ((l = ws_ie(b, 50, &v)) > 0 && l <= 16) { ws.xrates_ie[0] = 50; ws.xrates_ie[1] = (uint8_t)l; memcpy(ws.xrates_ie + 2, v, (size_t)l); }
    ws.rsn_len = q->rsn_len <= sizeof ws.rsn_ie ? q->rsn_len : 0;
    memcpy(ws.rsn_ie, q->rsn_ie, (size_t)ws.rsn_len);
    int mode = ws.freq >= 5000 ? WMI_MODE_11A : WMI_MODE_11G;
    if (q->flags & WJ_NEW_VDEV) {               /* joining again did not help; nothing of the old link is left */
        a_vdev_word(WMI_CMD_VDEV_DELETE, TAG_VDEV_DELETE_CMD);
        task_sleep_ms(50);
        int vr = a_vdev_create(0, a_fw.mac);
        klog(KLOG_INFO, "wifi: the card's station interface was made anew: %s", vr ? kstrerror(vr) : "ok");
    }
    int rc = a_vdev_start(ws.freq, mode, ws.bint, ws.ssid, ws.ssid_len);
    if (!rc) rc = ws_wait(a_start_cond, 3000);
    if (rc || a_ev.start_status) {
        klog(KLOG_WARN, "wifi: vdev start: %s, status %d", kstrerror(rc), a_ev.start_status);
        ws_join_fail(0, "the card would not tune to its channel");
        return;
    }
    ws.vdev_started = 1;
    a_ps_off();
    if ((rc = a_peer_create(ws.bssid))) { ws_join_fail(0, "the card refused the AP's entry"); return; }
    ws.peer_made = 1;
    if (ws_wait(a_peer_cond, 1000)) klog(KLOG_WARN, "wifi: no peer map for the AP (going on)");
    for (int i = 0; i < 3 && !ws.got_auth; i++) {
        ws_send_auth();
        ws_wait(ws_auth_cond, 600);
    }
    if (!ws.got_auth) {
        klog(KLOG_WARN, "wifi: no authentication answer (%u acked, %u not acked)", a_ev.mgmt_acked, a_ev.mgmt_noack);
        ws_join_fail(0, "the AP did not answer");
        return;
    }
    if (ws.auth_status) { klog(KLOG_WARN, "wifi: authentication status %d", ws.auth_status); ws_join_fail(ws.auth_status, ws_status_text(ws.auth_status)); return; }
    klog(KLOG_INFO, "wifi: authenticated");
    for (int i = 0; i < 3 && !ws.got_assoc && !ws.deauth; i++) {
        ws_send_assoc();
        ws_wait(ws_assoc_cond, 1000);
    }
    if (!ws.got_assoc) { ws_join_fail(0, ws.deauth ? "the AP sent us away" : "the AP did not answer the association"); return; }
    if (ws.assoc_status) { klog(KLOG_WARN, "wifi: association status %d", ws.assoc_status); ws_join_fail(ws.assoc_status, ws_status_text(ws.assoc_status)); return; }
    klog(KLOG_INFO, "wifi: associated (aid %u)", ws.aid);
    /* the AP's rates for the firmware's rate control: CCK marked with bit 7 */
    uint8_t rates[24];
    int nr = 0;
    const uint8_t *ies[2] = { ws.rates_ie, ws.xrates_ie };
    int cck_only = 1;
    for (int j = 0; j < 2; j++)
        for (int i = 0; i < ies[j][1] && nr < 24; i++) {
            int r = ies[j][2 + i] & 0x7f;
            int cck = r == 2 || r == 4 || r == 11 || r == 22;
            if (!cck) cck_only = 0;
            if (ws.freq >= 5000 && cck) continue;
            rates[nr++] = (uint8_t)(r | (cck ? 0x80 : 0));
        }
    if (mode == WMI_MODE_11G && cck_only) mode = WMI_MODE_11B;
    uint32_t pf = WMI_PEER_F_AUTH | (ws.sec != WSEC_OPEN ? WMI_PEER_F_PTK_4_WAY : 0);
    if ((rc = a_peer_assoc(ws.bssid, ws.aid, ws.capab, pf, mode, rates, nr))) { ws_join_fail(0, "the card refused the association"); return; }
    if ((rc = a_vdev_up(ws.aid, ws.bssid))) { ws_join_fail(0, "the card would not bring the link up"); return; }
    ws.vdev_up = 1;
    ws.kst = ws.sec != WSEC_OPEN ? WS_HANDSHAKE : WS_CONNECTING;
    ws.deauth_told = 0;
    struct wifi_joined j;
    memset(&j, 0, sizeof j);
    j.aid = ws.aid;
    ws_ev(WE_JOIN, &j, sizeof j, 0, 0);
    ws.link_next = clock_ms() + 1000;
}

/* WQ_AUTHORIZE: the handshake is done (or the network is open): data flows */
static void ws_authorize(void)
{
    if (!ws.vdev_up) return;
    a_peer_param(ws.bssid, WMI_PEER_AUTHORIZE, 1);
    ws.kst = WS_CONNECTED;
    ws.connected_ms = clock_ms();
    ws.stat_next = ws.connected_ms + 10000;
    ws.dbg_rx = ws.dbg_tx = 0;
    a_rx_dbg = 0;
    a_ev.kickout = a_ev.bmiss = 0;
    ws_link_up();
    ws_say("Connected to %s.", ws.ssid);
    klog(KLOG_INFO, "wifi: connected in %u ms", (unsigned)(clock_ms() - ws.t0));
    a_rescue_done();
    ws_ev(WE_UP, 0, 0, 0, 0);
}

/* an ARP request for the gateway on wlan0: its answer (ws.gw_ans) shows the link works both ways */
static void ws_probe_send(void)
{
    if (!ws.nif || !ws.nif->i.configured || !ws.nif->i.gateway) return;
    uint8_t f[42];
    /* beside another working interface ask as nobody (an ARP probe): that one may hold our address
     * now (net_switch.c), and the gateway must not learn our MAC for it again */
    uint32_t me = a_other_net_up() ? 0 : ws.nif->i.addr, gw = ws.nif->i.gateway;
    memset(f, 0xff, 6);
    memcpy(f + 6, a_fw.mac, 6);
    f[12] = 0x08; f[13] = 0x06;
    f[14] = 0; f[15] = 1; f[16] = 0x08; f[17] = 0; f[18] = 6; f[19] = 4; f[20] = 0; f[21] = 1;
    memcpy(f + 22, a_fw.mac, 6);
    f[28] = (uint8_t)(me >> 24); f[29] = (uint8_t)(me >> 16); f[30] = (uint8_t)(me >> 8); f[31] = (uint8_t)me;
    memset(f + 32, 0, 6);
    f[38] = (uint8_t)(gw >> 24); f[39] = (uint8_t)(gw >> 16); f[40] = (uint8_t)(gw >> 8); f[41] = (uint8_t)gw;
    ws_nd_tx(ws.nif, f, 42);
}

/* dv-wifi's queued requests, in order (the task) */
static void ws_reqs(void)
{
    static uint8_t p[WIFI_MAXREC];
    uint32_t len = 0, op;
    while ((op = ws_req_take(p, sizeof p, &len))) {
        if (op == WQ_SCAN) ws_scan_now();
        else if (op == WQ_JOIN && len >= sizeof(struct wifi_join)) {
            struct wifi_join q;
            memcpy(&q, p, sizeof q);
            ws_join(&q);
        } else if (op == WQ_EAPOL && ws.vdev_up) ws_send_eapol(p, (int)len);
        else if (op == WQ_KEY && len >= sizeof(struct wifi_key)) {
            struct wifi_key k;
            memcpy(&k, p, sizeof k);
            int32_t rc = ws.vdev_up ? ws_key(&k) : -ENOTCONN;
            crypto_wipe(&k, sizeof k);
            ws_ev(WE_KEY, &rc, 4, 0, 0);
        } else if (op == WQ_AUTHORIZE) ws_authorize();
        else if (op == WQ_LEAVE) { if (ws.kst != WS_IDLE) ws_teardown(); }
        else if (op == WQ_PROBE) ws_probe_send();
        crypto_wipe(p, len);
    }
}

/* --------------------------------------------------------- the main loop */
/* ath10k.c's task, once the firmware is up: until stop (or the card fails) */
static void ws_main(void)
{
    kspin_lock(&ws.lk);
    ws.reqn = 0;                                /* requests for an earlier card */
    kspin_unlock(&ws.lk);
    ws.kst = WS_IDLE;
    ws.stopped_by_user = 0;
    ws_say("Wi-Fi is on.");
    ws_card_ev(WC_UP, 1);
    if (!ws_scan_now()) a_log_list();           /* "wifi: <ssid> ch ..." lines for the log */
    if (!ws.cl_hello) ws_say("Wi-Fi is on; the sign-in (dv-wifi) is not running.");
    while (!ws.req_stop && !task_stop_requested() && a_state == A_UP && !a_dead) {
        a_service();
        ws_eapol_pump();
        ws_txq_pump();
        ws_reqs();
        uint64_t now = clock_ms();
        if (ws.kst == WS_CONNECTED && now >= ws.stat_next && now - ws.connected_ms < 65000) {
            ws.stat_next = now + 10000;         /* the first minute: the data path's counters every 10 s */
            char sl[600];
            ws_stats(sl, sizeof sl);
            klog(KLOG_INFO, "wifi: %s", sl);
        }
        if (ws.deauth && !ws.cl_hello && ws.kst != WS_IDLE) {   /* nobody to reconnect: let the link go */
            klog(KLOG_INFO, "wifi: the AP ended the link (reason %d) and dv-wifi is not running", ws.deauth_reason);
            ws_teardown();
            ws.state = WS_IDLE;
            ws_say("Disconnected; the Wi-Fi sign-in (dv-wifi) is not running.");
        }
        if (ws.vdev_up) {                       /* the link's health, for dv-wifi's link check */
            int now_ev = (ws.deauth && !ws.deauth_told) || a_ev.bmiss || a_ev.kickout;
            if (ws.deauth) ws.deauth_told = 1;
            if (now_ev || now >= ws.link_next) { ws.link_next = now + 1000; ws_link_ev(); }
        }
        if (ws.req_scan || (ws.kst != WS_CONNECTED && ws.kst != WS_HANDSHAKE && ws.panel_read_ms &&
                            now - ws.panel_read_ms < 5000 && now - ws.last_scan_ms > 30000)) {
            ws.req_scan = 0;
            ws_scan_now();
        }
        task_sleep_ms(ws.txq_h != ws.txq_t ? 1 : 2);
    }
    ws_teardown();
    ws.stopped_by_user = ws.req_stop;
    if (ws.req_stop) ws.want = 0;               /* turned off; a crash keeps the wish (ath10k.c's rescue) */
    ws.req_stop = 0;
    ws_card_ev(ws.stopped_by_user ? WC_OFF : a_state == A_UP ? WC_FAILED : ws_card_state(), 0);
    ws_say(a_state == A_UP ? "Wi-Fi is off." : "The Wi-Fi card stopped.");
}

/* -------------------------------------------------------------- /proc/wifi */
static const char *ws_sec_word(int s) { return s == WSEC_OPEN ? "open" : wlan_sec_name[s]; }

static void ws_clean(char *o, const char *s, int n)
{
    for (int i = 0; i < n; i++) o[i] = ((uint8_t)s[i] < 0x20 || s[i] == 0x7f) ? '?' : s[i];
    o[n] = 0;
}

static int ws_text(char *b, int cap)
{
    const char *st = a_state == A_UP ? "on" : a_state == A_BOOTING ? "starting" : a_state == A_OFF ? "off" : "failed";
    int o = ksnprintf(b, (size_t)cap, "card %s\nstate %s\nmessage %s\nautoconnect %d\n", st,
                      ws.scanning ? "scanning" : ws_state_name[ws.state], ws.msg, ws.autoconnect);
    uint64_t now = clock_ms();
    o += ksnprintf(b + o, (size_t)(cap - o), "keep %d\nretry_in %u\n", ws.want,
                   ws.retry_at > now ? (unsigned)((ws.retry_at - now + 999) / 1000) : 0);
    char name[40], bs[18];
    if (ws.state != WS_IDLE && ws.kst != WS_IDLE) {
        ws_clean(name, ws.ssid, ws.ssid_len);
        ws_mac_str(ws.bssid, bs);
        o += ksnprintf(b + o, (size_t)(cap - o), "ssid %s\nbssid %s\nsignal %d\nchannel %d\nsecurity %s\n", name, bs,
                       ws.rssi, wlan_freq_chan(ws.freq), ws_sec_word(ws.sec));
    }
    if (a_fw.ready) {
        ws_mac_str(a_fw.mac, bs);
        o += ksnprintf(b + o, (size_t)(cap - o), "mac %s\n", bs);
        char sl[600];
        ws_stats(sl, sizeof sl);
        o += ksnprintf(b + o, (size_t)(cap - o), "stats %s\n", sl);
    }
    struct wlan_bss *v[WLAN_MAX_BSS];
    int n = wlan_sorted(v, WLAN_MAX_BSS);
    for (int i = 0; i < n && o < cap - 100; i++) {
        if (!v[i]->ssid_len || !v[i]->ssid[0]) continue;
        int dup = 0;                            /* one line per name: its strongest AP */
        for (int j = 0; j < i && !dup; j++) dup = v[j]->ssid_len == v[i]->ssid_len && !memcmp(v[j]->ssid, v[i]->ssid, v[i]->ssid_len);
        if (dup) continue;
        ws_clean(name, v[i]->ssid, v[i]->ssid_len);
        o += ksnprintf(b + o, (size_t)(cap - o), "net %s\t%d\t%s\t%d\t%d\n", name, v[i]->rssi, ws_sec_word(v[i]->sec),
                       ws_saved_find(v[i]->ssid, v[i]->ssid_len), v[i]->chan);
    }
    for (int i = 0; i < ws.nsaved && o < cap - 60; i++) {
        ws_clean(name, ws.saved[i], ws.saved_len[i]);
        o += ksnprintf(b + o, (size_t)(cap - o), "saved %s\n", name);
    }
    return o;
}

static ssize_t ws_f_read(void *ctx, void *buf, size_t n, uint64_t off, int flags)
{
    (void)ctx; (void)flags;
    char *t = kmalloc(8192);
    if (!t) return -ENOMEM;
    int l = ws_text(t, 8192);
    ws.panel_read_ms = clock_ms();
    ssize_t r = 0;
    if (off < (uint64_t)l) {
        r = (ssize_t)((uint64_t)l - off < n ? (uint64_t)l - off : n);
        memcpy(buf, t + off, (size_t)r);
    }
    kmfree(t);
    return r;
}

static int a_start_task(void);
static int a_probe(struct module *self, const struct pci_dev *d);

/* one request to dv-wifi (WE_REQ); -ENOTCONN when it is not running */
static int ws_forward(const char *b, int n, uint32_t *seq)
{
    uint32_t s = ++ws.req_seq;
    int rc = ws_ev(WE_REQ, &s, 4, b, (uint32_t)n);
    if (rc == -ENOTCONN) ws_say("The Wi-Fi sign-in (dv-wifi) is not running.");
    if (!rc && seq) *seq = s;
    return rc;
}

/* request: "on", "off", "scan", "connect <ssid>\n<password>", "disconnect", "forget <ssid>", "autoconnect 0|1" */
static int ws_request(const char *c, int n)
{
    char b[160];
    if (n <= 0 || n >= (int)sizeof b) return -EINVAL;
    memcpy(b, c, (size_t)n);
    b[n] = 0;
    while (n && (b[n - 1] == '\n' || b[n - 1] == '\r') && strncmp(b, "connect ", 8)) b[--n] = 0;
    if (!strcmp(b, "on")) {
        if (!a_pdev) {
            const struct pci_dev *d = pci_find_id(0x168c, 0x0042, 0);
            if (!d) { ws_say("There is no Wi-Fi card this driver knows."); return -ENODEV; }
            return a_probe(a_self, d);
        }
        if (a_state == A_UP || a_state == A_BOOTING) return 0;
        return a_start_task();
    }
    if (!strcmp(b, "off")) { a_mark_user_off(); ws.req_stop = 1; return 0; }
    if (!strcmp(b, "scan")) { ws.req_scan = 1; return 0; }
    if (!strcmp(b, "disconnect") || !strncmp(b, "forget ", 7) || !strncmp(b, "autoconnect ", 12))
        return ws_forward(b, n, 0);
    if (!strncmp(b, "connect ", 8)) {
        char *nl = strchr(b + 8, '\n');
        int sl = nl ? (int)(nl - (b + 8)) : (int)strlen(b + 8);
        if (!sl || sl > 32) { crypto_wipe(b, sizeof b); return -EINVAL; }
        /* the network we are on or joining: nothing to do */
        if ((ws.state == WS_CONNECTING || ws.state == WS_HANDSHAKE || ws.state == WS_CONNECTED) &&
            sl == ws.ssid_len && !memcmp(b + 8, ws.ssid, (size_t)sl) && !(nl && nl[1])) {
            crypto_wipe(b, sizeof b);
            return 0;
        }
        int rc = ws_forward(b, n, &ws.connect_seq);
        if (!rc) {
            ws.req_connect = 1;
            char name[33];
            memcpy(name, b + 8, (size_t)sl);
            name[sl] = 0;
            ws_say("Connecting to %s...", name);
            if (a_state != A_UP && a_state != A_BOOTING) ws_request("on", 2);
        }
        crypto_wipe(b, sizeof b);
        return rc;
    }
    return -EINVAL;
}

static ssize_t ws_f_write(void *ctx, const void *buf, size_t n, uint64_t off, int flags)
{
    (void)ctx; (void)off; (void)flags;
    int rc = ws_request(buf, (int)n);
    return rc < 0 ? rc : (ssize_t)n;
}
static const struct vfs_node_ops ws_f_ops = { .read = ws_f_read, .write = ws_f_write };

/* the module's nodes (ath10k.c's a_init) and their memory (a_exit) */
static void ws_nodes_init(struct module *self)
{
    vfs_synth_node_mod("/proc/wifi", S_IFREG | 0600, 0, &ws_f_ops, 0, self);   /* Settings > Network */
    vfs_synth_node_mod(WIFI_DEV, S_IFCHR | 0600, (10u << 8) | 221, &ws_d_ops, 0, self);   /* dv-wifi */
}
static void ws_nodes_exit(void)
{
    kmfree(ws.reqq); ws.reqq = 0;
    kmfree(ws.evq); ws.evq = 0;
}
