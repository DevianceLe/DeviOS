/* ath10k_data.c -- the QCA9377's data path and the
 * station's firmware commands.  Included by ath10k.c after ath10k_wmi.c.
 *
 * RX.  One HTT receive ring (A_RX_RING slots of 32-bit buffer addresses,
 * HTT_H2T_RX_RING_CFG), each buffer A_RX_BUF bytes: the hardware's receive
 * descriptor (300 bytes, htt_rx_desc v1) then the frame.  The firmware tells
 * us what arrived either in order (HTT_T2H_RX_IN_ORD_PADDR_IND, with the
 * buffers' addresses: when the firmware offers full reorder offload, which
 * a_wmi_init turns on) or ring-ordered (HTT_T2H_RX_IND).  Frames are
 * "native wifi": an 802.11 header without QoS, then LLC/SNAP and the
 * payload, already decrypted by the hardware.
 *
 * TX.  HTT_H2T_TX_FRM: a descriptor plus the frame's first bytes through
 * copy engine 4; the frame itself in a DMA slot (A_TX_SLOTS of them) that
 * the firmware reads and gives back with HTT_T2H_TX_COMPL_IND.  Data
 * frames are native wifi with a fragment list; management frames (auth,
 * assoc) go the same way as packet type "mgmt", TID 17.
 *
 * WMI.  vdev start/up/down/stop, peer create/delete/assoc/set-param,
 * install key (CCMP in the firmware), power save off.
 *
 * Nothing here blocks the kernel: every wait is a_wait's (bounded, tasks only). */

/* rx descriptor (htt_rx_desc v1) offsets */
#define RXD_ATTN            4
#define RXD_MSDU_START      24
#define RXD_MSDU_END        40
#define RXD_SIZE            300
#define RXA_MSDU_DONE       (1u << 31)
#define RXA_FCS_ERR         (1u << 30)
#define RXA_DECRYPT_ERR     (1u << 29)
#define RXA_TKIP_MIC_ERR    (1u << 28)
#define RXA_MPDU_LEN_ERR    (1u << 27)
#define RXME_LAST_MSDU      (1u << 15)

#define A_RX_RING   256
#define A_RX_BUF    2048
#define A_RX_FWSZ   1920                        /* what the ring config tells the firmware */
#define A_TX_SLOTS  256                         /* 64 ran out under a TCP upload (tx errors) */
#define A_TX_SLOT   2048
#define A_TX_FRAME  64                          /* the frame's offset in a slot (the fragment list is first) */

#define HTT_TID_NON_QOS     16
#define HTT_TID_MGMT        17
#define HTT_PKT_NWIFI       1
#define HTT_PKT_MGMT        3

static uint32_t *a_rx_ring;
static volatile uint32_t *a_rx_alloc;
static uint8_t *a_rx_bufs;
static uint8_t *a_rx_slot[A_RX_RING];
static uint32_t a_rx_wr, a_rx_rd;
static int a_rx_ready, a_rx_inord;
static uint8_t *a_tx_pool;
static uint64_t a_tx_since[A_TX_SLOTS];
static uint8_t a_tx_mgmt[A_TX_SLOTS], a_tx_arp[A_TX_SLOTS];
static uint32_t a_rx_frames, a_rx_drops, a_tx_frames, a_tx_noack, a_tx_fail, a_rx_inds;
/* the data path's counters (wifi status, /proc/wifi, the log after a connect) */
static struct {
    uint32_t inord, inord_msdu, offload, bad_paddr, not_done, fcs, decrypt, mic, mpdu_len, bad_len;
    uint32_t tx_data, tx_mgmt, compl_ok, compl_discard, compl_noack, compl_postpone, compl_dlfail, compl_other;
    uint32_t mgmt_compl, ring_ind, htt_other;
    uint32_t tx_noslot, tx_noring;              /* why a send could not be queued */
    uint32_t arp_tx, arp_ok, arp_noack;         /* ARP apart: on bad days the AP acknowledges IP and not ARP */
} a_ds;
static uint8_t a_tx_st[A_TX_SLOTS];             /* the last completion status of each slot, 0xff pending */
static int a_tx_last = -1;                      /* the slot of the last frame sent */
static int a_tx_watch = -1;                     /* a slot whose completion is logged (message 4) */
static uint64_t a_tx_watch_t;
static int a_rx_dbg;                            /* dropped MSDUs logged so far */

/* what the station's events said (wlan_sta.c waits on these) */
static struct {
    int start_resp, start_status, stopped;
    int key_done, key_status;
    int kickout, bmiss;
    int peer_mapped;
    uint16_t peer_id;
    uint32_t mgmt_acked, mgmt_noack;
} a_ev;

static void ws_rx_data(const uint8_t *f, int len, int nwifi);   /* wlan_sta.c */
static void ws_rx_mgmt(const uint8_t *f, int len, int rssi);

/* ---------------------------------------------------------------- RX ring */
static void a_rx_post(uint8_t *b)
{
    memset(b, 0, 16);                           /* no stale "MSDU done" */
    a_rx_ring[a_rx_wr] = a_phys(b);
    a_rx_slot[a_rx_wr] = b;
    a_barrier();
    a_rx_wr = (a_rx_wr + 1) & (A_RX_RING - 1);
    *a_rx_alloc = a_rx_wr;
}

static int a_rx_alloc_all(void)
{
    if (!a_rx_ring) {
        a_rx_ring = mod_dma_alloc(a_self, A_RX_RING * 4, 4096);
        a_rx_alloc = mod_dma_alloc(a_self, 64, 64);
        a_rx_bufs = mod_dma_alloc(a_self, (size_t)A_RX_RING * A_RX_BUF, 4096);
        a_tx_pool = mod_dma_alloc(a_self, (size_t)A_TX_SLOTS * A_TX_SLOT, 4096);
        if (!a_rx_ring || !a_rx_alloc || !a_rx_bufs || !a_tx_pool) return -ENOMEM;
    }
    memset(a_rx_ring, 0, A_RX_RING * 4);
    memset(a_tx_since, 0, sizeof a_tx_since);
    a_rx_wr = a_rx_rd = 0;
    *a_rx_alloc = 0;
    for (int i = 0; i < A_RX_RING - 1; i++) a_rx_post(a_rx_bufs + (size_t)i * A_RX_BUF);
    return 0;
}

/* HTT_H2T_RX_RING_CFG: one ring, every descriptor part, every frame kind */
static int a_rx_ring_cfg(void)
{
    int rc = a_rx_alloc_all();
    if (rc) return rc;
    a_rx_inord = a_svc_has(WMI_SVC_RX_FULL_REORDER);
    uint8_t m[40];
    memset(m, 0, sizeof m);
    m[0] = HTT_H2T_RX_RING_CFG;
    m[1] = 1;                                   /* one ring */
    uint8_t *r = m + 4;
    put32(r, a_phys((const void *)a_rx_alloc));
    put32(r + 4, a_phys(a_rx_ring));
    put16(r + 8, A_RX_RING);
    put16(r + 10, A_RX_FWSZ);
    put16(r + 12, 0xffff);                      /* headers, payload, all descriptor parts, all frame types */
    put16(r + 14, a_rx_wr);
    static const uint16_t off[10] = { 236 / 4, RXD_SIZE / 4, 84 / 4, 124 / 4, 12 / 4, 80 / 4,
                                      RXD_MSDU_START / 4, RXD_MSDU_END / 4, RXD_ATTN / 4, 8 / 4 };
    for (int i = 0; i < 10; i++) put16(r + 16 + 2 * i, off[i]);
    if (a_htt_ep < 0) return -ENOTCONN;
    rc = a_htc_send(a_htt_ep, m, sizeof m);
    if (!rc) {
        a_rx_ready = 1;
        klog(KLOG_INFO, "ath10k: rx ring %d x %d bytes, %s", A_RX_RING, A_RX_BUF,
             a_rx_inord ? "in-order indications (reorder offload)" : "ring-ordered indications");
    }
    return rc;
}

/* one received MSDU: desc = its buffer (0 for an offloaded frame: a plain 802.11 frame, not native
 * wifi), payload and length */
static void a_rx_msdu(const uint8_t *desc, const uint8_t *p, int len)
{
    if (desc) {
        uint32_t at = le32(desc + RXD_ATTN);
        if (!(at & RXA_MSDU_DONE) || (at & (RXA_FCS_ERR | RXA_DECRYPT_ERR | RXA_TKIP_MIC_ERR | RXA_MPDU_LEN_ERR))) {
            if (!(at & RXA_MSDU_DONE)) a_ds.not_done++;
            else if (at & RXA_FCS_ERR) a_ds.fcs++;
            else if (at & RXA_DECRYPT_ERR) a_ds.decrypt++;
            else if (at & RXA_TKIP_MIC_ERR) a_ds.mic++;
            else a_ds.mpdu_len++;
            if (a_rx_dbg < 6) {
                a_rx_dbg++;
                klog(KLOG_INFO, "wifi: rx dropped: attention %08x, %d bytes, fc %02x%02x", at, len, p[0], p[1]);
            }
            a_rx_drops++;
            return;
        }
    }
    if (len <= 0 || len > A_RX_BUF - RXD_SIZE) { a_ds.bad_len++; a_rx_drops++; return; }
    a_rx_frames++;
    ws_rx_data(p, len, desc != 0);
}

static uint8_t *a_rx_buf_of(uint32_t pa)
{
    uint32_t base = a_phys(a_rx_bufs);
    if (pa < base || pa >= base + A_RX_RING * A_RX_BUF || (pa - base) % A_RX_BUF) return 0;
    return a_rx_bufs + (pa - base);
}

/* HTT_T2H_RX_IN_ORD_PADDR_IND: msdu_count descriptors {paddr, len, fw_desc, -} */
static void a_rx_in_ord(const uint8_t *d, uint32_t n)
{
    if (n < 8) return;
    int offload = d[1] & 0x20, cnt = le16(d + 6);
    a_ds.inord++;
    const uint8_t *e = d + 8;
    for (int i = 0; i < cnt && (uint32_t)(e - d) + 8 <= n; i++, e += 8) {
        uint8_t *b = a_rx_buf_of(le32(e));
        int len = le16(e + 4);
        if (!b) { a_ds.bad_paddr++; a_rx_drops++; continue; }
        a_ds.inord_msdu++;
        if (offload) {
            a_ds.offload++;                          /* htt_rx_offload_msdu: len, peer, vdev, tid, fw_desc, frame */
            int ol = le16(b);
            if (ol <= A_RX_BUF - 7) a_rx_msdu(0, b + 7, ol);
        } else {
            a_rx_msdu(b, b + RXD_SIZE, len);
        }
        a_rx_post(b);
    }
}

/* HTT_T2H_RX_IND: the MPDUs are the next buffers on the ring, in order */
static void a_rx_ind(const uint8_t *d, uint32_t n)
{
    a_rx_inds++;
    if (a_rx_inord) a_ds.ring_ind++;
    if (a_rx_inord || n < 48) return;           /* in-order mode: the paddr indications carry the frames */
    uint32_t info1 = le32(d + 4);
    int nranges = (int)(info1 >> 24), fwb = le16(d + 44);
    const uint8_t *r = d + 48 + ((fwb + 3) & ~3);
    for (int i = 0; i < nranges && (uint32_t)(r - d) + 4 <= n; i++, r += 4) {
        for (int m = 0; m < r[0]; m++) {
            for (int k = 0; k < 8; k++) {       /* the MSDUs of one MPDU, up to its last */
                if (a_rx_rd == a_rx_wr) return;
                uint8_t *b = a_rx_slot[a_rx_rd];
                a_rx_rd = (a_rx_rd + 1) & (A_RX_RING - 1);
                int len = (int)(le32(b + RXD_MSDU_START) & 0x3fff);
                int last = (le32(b + RXD_MSDU_END + 16) & RXME_LAST_MSDU) != 0;
                if (r[1] == 1) a_rx_msdu(b, b + RXD_SIZE, len);    /* status OK */
                else a_rx_drops++;
                a_rx_post(b);
                if (last) break;
            }
        }
    }
}

/* ---------------------------------------------------------------- TX */
static int a_tx_next;                           /* where the search for a free slot starts */
static int a_tx_slot_get(void)
{
    uint64_t now = clock_ms();
    for (int k = 0; k < A_TX_SLOTS; k++) {
        int i = (a_tx_next + k) % A_TX_SLOTS;
        if (!a_tx_since[i] || now - a_tx_since[i] > 4000) {
            a_tx_since[i] = now ? now : 1;
            a_tx_next = (i + 1) % A_TX_SLOTS;
            return i;
        }
    }
    return -1;
}

/* the frames in the card now (one the firmware never gave back counts for 4 s, as in a_tx_slot_get) */
static int a_tx_in_card(void)
{
    uint64_t now = clock_ms();
    int k = 0;
    for (int i = 0; i < A_TX_SLOTS; i++) k += a_tx_since[i] && now - a_tx_since[i] <= 4000;
    return k;
}

/* send one 802.11 frame (native wifi for data, a whole management frame for mgmt) */
static int a_htt_tx(const uint8_t *f, int len, int mgmt)
{
    if (a_state != A_UP || !a_tx_pool || a_htt_ep < 0) return -ENETDOWN;
    if (len <= 0 || len > A_TX_SLOT - A_TX_FRAME) return -EMSGSIZE;
    int id = a_tx_slot_get();
    if (id < 0) { a_tx_fail++; a_ds.tx_noslot++; return -ENOBUFS; }
    uint8_t *s = a_tx_pool + (size_t)id * A_TX_SLOT, *fr = s + A_TX_FRAME;
    memcpy(fr, f, (size_t)len);
    put32(s, a_phys(fr));                       /* the fragment list: one fragment, then the end */
    put32(s + 4, (uint32_t)len);
    put32(s + 8, 0);
    put32(s + 12, 0);
    a_tx_mgmt[id] = (uint8_t)mgmt;
    a_tx_arp[id] = (uint8_t)(!mgmt && len >= 32 && f[30] == 8 && f[31] == 6);
    uint8_t m[16 + 52];
    int pf = len < 52 ? len : 52;
    m[0] = HTT_H2T_TX_FRM;
    m[1] = (uint8_t)(((mgmt ? HTT_PKT_MGMT : HTT_PKT_NWIFI) << 5) | 1);   /* the MAC header is in the frame */
    /* vdev 0, the TID; "postponed": no tx-inspection requests, a plain completion instead (as Linux) */
    put16(m + 2, (uint32_t)((mgmt ? HTT_TID_MGMT : HTT_TID_NON_QOS) << 6) | (1u << 11));
    put16(m + 4, (uint32_t)len);
    put16(m + 6, (uint32_t)id);
    put32(m + 8, mgmt ? a_phys(fr) : a_phys(s));
    put32(m + 12, 0x0000ffff);                  /* no peer id, no off-channel frequency */
    memcpy(m + 16, fr, (size_t)pf);
    a_tx_st[id] = 0xff;
    int rc = a_htc_send(a_htt_ep, m, (uint32_t)(16 + pf));
    if (rc) { a_tx_since[id] = 0; a_tx_fail++; a_ds.tx_noring++; return rc; }
    a_tx_frames++;
    if (mgmt) a_ds.tx_mgmt++; else a_ds.tx_data++;
    a_ds.arp_tx += a_tx_arp[id];
    a_tx_last = id;
    return 0;
}

/* HTT_T2H_TX_COMPL_IND: flags (status in bits 0-2), count, -, then the ids */
static void a_tx_compl(const uint8_t *d, uint32_t n)
{
    if (n < 4) return;
    int st = d[1] & 7, cnt = d[2];
    for (int i = 0; i < cnt && 4u + 2u * (uint32_t)i + 2 <= n; i++) {
        int id = le16(d + 4 + 2 * i);
        if (id >= A_TX_SLOTS) continue;
        if (a_tx_mgmt[id]) { if (st == 0) a_ev.mgmt_acked++; else a_ev.mgmt_noack++; }
        else if (st == 0) a_ds.compl_ok++;
        else if (st == 1) a_ds.compl_discard++;
        else if (st == 2) a_ds.compl_noack++;
        else if (st == 3) a_ds.compl_postpone++;
        else if (st == 4) a_ds.compl_dlfail++;
        else a_ds.compl_other++;
        if (a_tx_arp[id]) { if (st == 0) a_ds.arp_ok++; else a_ds.arp_noack++; }
        if (st == 2) a_tx_noack++;
        a_tx_st[id] = (uint8_t)st;
        a_tx_since[id] = 0;
        if (id == a_tx_watch) {
            a_tx_watch = -1;
            klog(KLOG_INFO, "wifi: message 4 completion: status %d, %u ms after it was sent", st,
                 (unsigned)(clock_ms() - a_tx_watch_t));
        }
    }
}

/* the HTT messages from the firmware (ath10k_wmi.c's a_htt_rx calls this for all but the version) */
static void a_htt_data_rx(const uint8_t *d, uint32_t n)
{
    switch (d[0]) {
    case HTT_T2H_RX_IND: a_rx_ind(d, n); break;
    case HTT_T2H_RX_IN_ORD_PADDR_IND: a_rx_in_ord(d, n); break;
    case HTT_T2H_TX_COMPL_IND: a_tx_compl(d, n); break;
    case HTT_T2H_PEER_MAP:
        if (n >= 10) {
            a_ev.peer_id = le16(d + 2);
            a_ev.peer_mapped = 1;
            klog(KLOG_INFO, "ath10k: peer ..%02x is peer %u", d[9], a_ev.peer_id);
        }
        break;
    case HTT_T2H_PEER_UNMAP: a_ev.peer_mapped = 0; break;
    case HTT_T2H_SEC_IND:                       /* flags (type, unicast bit 7), peer id */
        if (n >= 4) klog(KLOG_INFO, "ath10k: security indication peer %u type %u (%s)", le16(d + 2), d[1] & 0x7f,
                         d[1] & 0x80 ? "pairwise" : "group");
        break;
    case HTT_T2H_MGMT_TX_COMPL_IND: a_ds.mgmt_compl++; break;
    default:
        a_ds.htt_other++;
        if (a_ds.htt_other <= 8) klog(KLOG_INFO, "ath10k: htt message type %u (%u bytes) not handled", d[0], n);
        break;
    }
}

/* ---------------------------------------------------------------- WMI */
static uint8_t *a_mac8(uint8_t *p, const uint8_t mac[6]) { memcpy(p, mac, 6); p[6] = p[7] = 0; return p + 8; }

static uint8_t *a_put_chan(uint8_t *p, uint16_t f, int mode)
{
    uint8_t *c = tlv_put(p, TAG_CHANNEL, 24);
    int ch = wlan_freq_chan(f);
    uint32_t flags = 0;
    if (f > 5000 && ch >= 52 && ch <= 144) flags |= WMI_CHAN_FLAG_DFS | WMI_CHAN_FLAG_PASSIVE;
    put32(c, f);
    put32(c + 4, f);
    put32(c + 8, 0);
    put32(c + 12, (uint32_t)mode | flags);
    c[16] = 0; c[17] = 40; c[18] = 40; c[19] = 0; c[20] = 0; c[21] = 40;
    return c + 24;
}

static int a_vdev_start(uint16_t freq, int mode, uint16_t bint, const char *ssid, int ssid_len)
{
    uint8_t *p = a_cmd_begin();
    if (!p) return -EBUSY;
    uint8_t *v = tlv_put(p, TAG_VDEV_START_REQUEST_CMD, 72);
    put32(v, 0);                                /* vdev */
    put32(v + 8, bint ? bint : 100);
    put32(v + 12, 1);                           /* dtim period */
    put32(v + 20, (uint32_t)ssid_len);
    memcpy(v + 24, ssid, (size_t)ssid_len);
    p = a_put_chan(v + 72, freq, mode);
    p = tlv_put(p, TAG_ARRAY_STRUCT, 0);        /* no NoA descriptors */
    a_ev.start_resp = 0;
    return a_cmd_send(WMI_CMD_VDEV_START, p);
}

static int a_vdev_word(uint32_t cmd, uint16_t tag)
{
    uint8_t *p = a_cmd_begin();
    if (!p) return -EBUSY;
    uint8_t *v = tlv_put(p, tag, 4);
    put32(v, 0);
    return a_cmd_send(cmd, v + 4);
}

static int a_vdev_up(uint16_t aid, const uint8_t bssid[6])
{
    uint8_t *p = a_cmd_begin();
    if (!p) return -EBUSY;
    uint8_t *v = tlv_put(p, TAG_VDEV_UP_CMD, 16);
    put32(v, 0);
    put32(v + 4, aid);
    return a_cmd_send(WMI_CMD_VDEV_UP, a_mac8(v + 8, bssid));
}

static int a_peer_cmd(uint32_t cmd, uint16_t tag, const uint8_t mac[6], int extra_words, uint32_t w0, uint32_t w1)
{
    uint8_t *p = a_cmd_begin();
    if (!p) return -EBUSY;
    uint8_t *v = tlv_put(p, tag, (uint16_t)(12 + 4 * extra_words));
    put32(v, 0);
    p = a_mac8(v + 4, mac);
    if (extra_words > 0) { put32(p, w0); p += 4; }
    if (extra_words > 1) { put32(p, w1); p += 4; }
    return a_cmd_send(cmd, p);
}
static int a_peer_create(const uint8_t mac[6]) { a_ev.peer_mapped = 0; return a_peer_cmd(WMI_CMD_PEER_CREATE, TAG_PEER_CREATE_CMD, mac, 1, 0, 0); }
static int a_peer_delete(const uint8_t mac[6]) { return a_peer_cmd(WMI_CMD_PEER_DELETE, TAG_PEER_DELETE_CMD, mac, 0, 0, 0); }
static int a_peer_param(const uint8_t mac[6], uint32_t id, uint32_t val)
{
    return a_peer_cmd(WMI_CMD_PEER_SET_PARAM, TAG_PEER_SET_PARAM_CMD, mac, 2, id, val);
}

#define WMI_PEER_F_AUTH         0x00000001u
#define WMI_PEER_F_PTK_4_WAY    0x00000004u
#define WMI_PEER_AUTHORIZE      3
/* key flags as the firmware has them (Linux ath10k_set_key: pairwise 0, group 1; 0x02 is "default tx
 * key", static WEP only).  Build 165 sent 1 and 2: the PTK went in as a group key and the GTK as the
 * pairwise one, so after the handshake nothing decrypted either way. */
#define WMI_KEY_PAIRWISE        0x00u
#define WMI_KEY_GROUP           0x01u
#define WMI_CIPHER_NONE         0
#define WMI_CIPHER_TKIP         2
#define WMI_CIPHER_AES_CCM      4
#define WMI_MODE_11B            2

/* WMI_PEER_ASSOC: the AP as a legacy (non-HT) peer */
static int a_peer_assoc(const uint8_t mac[6], uint16_t aid, uint16_t caps, uint32_t flags, int mode,
                        const uint8_t *rates, int nrates)
{
    uint8_t *p = a_cmd_begin();
    if (!p) return -EBUSY;
    uint8_t *v = tlv_put(p, TAG_PEER_ASSOC_COMPLETE_CMD, 76);
    a_mac8(v, mac);
    put32(v + 8, 0);                            /* vdev */
    put32(v + 12, 1);                           /* a new association */
    put32(v + 16, aid);
    put32(v + 20, flags);
    put32(v + 24, caps);
    put32(v + 28, 10);                          /* listen interval */
    put32(v + 48, 1);                           /* one spatial stream */
    put32(v + 56, (uint32_t)mode);
    put32(v + 68, (uint32_t)nrates);
    int rl = (nrates + 3) & ~3;
    p = tlv_put(v + 76, TAG_ARRAY_BYTE, (uint16_t)rl);
    memcpy(p, rates, (size_t)nrates);
    p = tlv_put(p + rl, TAG_ARRAY_BYTE, 0);     /* no HT rates */
    v = tlv_put(p, TAG_VHT_RATE_SET, 16);       /* no VHT */
    return a_cmd_send(WMI_CMD_PEER_ASSOC, v + 16);
}

static int a_install_key(const uint8_t mac[6], int idx, uint32_t flags, uint32_t cipher, const uint8_t *key,
                         int klen, int miclen)
{
    uint8_t *p = a_cmd_begin();
    if (!p) return -EBUSY;
    uint8_t *v = tlv_put(p, TAG_VDEV_INSTALL_KEY_CMD, 92);
    put32(v, 0);
    a_mac8(v + 4, mac);
    put32(v + 12, (uint32_t)idx);
    put32(v + 16, flags);
    put32(v + 20, cipher);
    put32(v + 80, (uint32_t)klen);
    put32(v + 84, (uint32_t)miclen);
    put32(v + 88, (uint32_t)miclen);
    int kl = (klen + 3) & ~3;
    p = tlv_put(v + 92, TAG_ARRAY_BYTE, (uint16_t)kl);
    if (klen) memcpy(p, key, (size_t)klen);
    a_ev.key_done = 0;
    int rc = a_cmd_send(WMI_CMD_VDEV_INSTALL_KEY, p + kl);
    crypto_wipe(a_cmd, sizeof a_cmd);
    return rc;
}

static int a_ps_off(void)
{
    uint8_t *p = a_cmd_begin();
    if (!p) return -EBUSY;
    uint8_t *v = tlv_put(p, TAG_STA_PS_MODE_CMD, 8);
    put32(v, 0);
    put32(v + 4, 0);                            /* power save disabled */
    return a_cmd_send(WMI_CMD_STA_PS_MODE, v + 8);
}

/* the station's WMI events (a_wmi_rx calls this for the ids it does not handle) */
static int a_wmi_sta_event(uint32_t id, const uint8_t *d, uint32_t n)
{
    uint32_t l;
    const uint8_t *e;
    switch (id) {
    case WMI_EV_VDEV_START_RESP:
        e = tlv_get(d, n, TAG_VDEV_START_RESP_EVENT, 0, &l);
        a_ev.start_status = e && l >= 16 ? (int)le32(e + 12) : -1;
        a_ev.start_resp = 1;
        return 1;
    case WMI_EV_VDEV_STOPPED: a_ev.stopped = 1; return 1;
    case WMI_EV_INSTALL_KEY_DONE:
        e = tlv_get(d, n, TAG_INSTALL_KEY_DONE_EVENT, 0, &l);
        a_ev.key_status = e && l >= 24 ? (int)le32(e + 20) : 0;
        a_ev.key_done = 1;
        return 1;
    case WMI_EV_PEER_STA_KICKOUT:
        klog(KLOG_WARN, "ath10k: firmware: the AP stopped answering (kickout)");
        a_ev.kickout = 1;
        return 1;
    case WMI_EV_ROAM:
        e = tlv_get(d, n, TAG_ROAM_EVENT, 0, &l);
        if (e && l >= 12) {
            uint32_t why = le32(e + 4);
            klog(KLOG_INFO, "ath10k: roam event reason %u rssi %d", why, (int)le32(e + 8));
            if (why == 2) a_ev.bmiss = 1;       /* beacons missed */
        }
        return 1;
    default: return 0;
    }
}

static int a_start_cond(void) { return a_ev.start_resp; }
static int a_stopped_cond(void) { return a_ev.stopped; }
static int a_key_cond(void) { return a_ev.key_done; }
static int a_peer_cond(void) { return a_ev.peer_mapped; }
