/* cdc_ncm_fmt.c -- the formats of the USB standard's network adapters, CDC-NCM 1.0 and CDC-ECM 1.2: the descriptors
 * that say where the adapter's interfaces and endpoints are, the 16-bit NCM transfer blocks (NTB16: an NTH16 header,
 * an NDP16 table, the Ethernet frames), the notifications on the interrupt endpoint and the MAC string.
 *
 * Pure functions on byte buffers, no kernel header:  The includer gives <stdint.h>'s types and memcpy/memset.
 * Written from the USB-IF's "Universal Serial Bus Communications Class Subclass Specification for Network Control
 * Model Devices" 1.0 and its ECM 1.2 counterpart; no code is taken from elsewhere. */

#define CN_NONE 0
#define CN_ECM  1
#define CN_NCM  2

#define CN_NTH16_SIGN  0x484D434Eu       /* "NCMH" */
#define CN_NDP16_NOCRC 0x304D434Eu       /* "NCM0": datagrams without a CRC (the only kind asked for) */
#define CN_NTH16_LEN   12
#define CN_ETH_MIN     14                /* an Ethernet header */
#define CN_ETH_HLEN    14
#define CN_TX_MAXN     32                /* datagrams in one NTB we send, at most */

/* class requests (bmRequestType 0x21 out, 0xA1 in, to the control interface) */
#define CN_SET_PACKET_FILTER   0x43
#define CN_GET_NTB_PARAMETERS  0x80
#define CN_SET_NTB_FORMAT      0x84
#define CN_SET_NTB_INPUT_SIZE  0x86
#define CN_SET_CRC_MODE        0x8A
#define CN_GET_MAX_DATAGRAM    0x87
#define CN_SET_MAX_DATAGRAM    0x88

static uint16_t cn_le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t cn_le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void cn_put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void cn_put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static int cn_pow2(uint32_t v) { return v && !(v & (v - 1)); }

/* ------------------------------------------------------------------ descriptors */
/* Where one NCM or ECM function sits in a configuration descriptor.  Offsets count from the configuration's first byte;
 * a "block" runs from an interface descriptor to the next one (its endpoints and class descriptors are inside). */
struct cn_desc {
    int      kind;                       /* CN_NCM, CN_ECM; CN_NONE: nothing usable */
    uint8_t  cfg_value;                  /* bConfigurationValue */
    uint8_t  ctrl_if, data_if, data_alt; /* the control interface, the data interface and its setting with the bulk pair */
    uint8_t  imac;                       /* iMACAddress (a string index; 0: none) */
    uint16_t max_seg;                    /* wMaxSegmentSize (1514 on most) */
    uint16_t ncm_version;                /* bcdNcmVersion (NCM only) */
    uint8_t  ncm_caps;                   /* bmNetworkCapabilities (NCM only) */
    uint8_t  ep_int, ep_in, ep_out;      /* endpoint addresses: notifications (0: none), data in, data out */
    uint16_t int_mps, in_mps, out_mps;
    uint32_t ctrl_off, ctrl_len;         /* the control interface's block (setting 0) */
    uint32_t data_off, data_len;         /* the data interface's block for data_alt */
};

/* the class of a configuration's first interface (0xFF: a vendor's own protocol), -1 if it has none */
static int cn_first_class(const uint8_t *cfg, uint32_t len)
{
    if (len < 9 || cfg[0] < 9 || cfg[1] != 2) return -1;
    if (cn_le16(cfg + 2) < len) len = cn_le16(cfg + 2);
    for (uint32_t p = cfg[0]; p + 2 <= len; p += cfg[p]) {
        if (cfg[p] < 2 || p + cfg[p] > len) break;
        if (cfg[p + 1] == 4 && cfg[p] >= 9) return cfg[p + 5];
    }
    return -1;
}

/* Find a CDC-NCM or CDC-ECM function in a configuration descriptor.  want_if: the control interface's number, or -1
 * for the first one.  Returns d->kind; d is all zero when nothing usable is there.  NCM's control interface is class 02
 * subclass 0d, ECM's 02/06; its data interface (the union descriptor's first subordinate, else the next number) is
 * class 0a, with setting 0 empty and another setting holding a bulk IN and a bulk OUT endpoint. */
static int cn_parse_config(const uint8_t *cfg, uint32_t len, int want_if, struct cn_desc *d)
{
    memset(d, 0, sizeof *d);
    if (len < 9 || cfg[0] < 9 || cfg[1] != 2) return CN_NONE;
    if (cn_le16(cfg + 2) < len) len = cn_le16(cfg + 2);
    int kind = CN_NONE, in_ctrl = 0, data_if = -1;
    /* pass 1: the control interface, its class descriptors and its interrupt endpoint */
    for (uint32_t p = cfg[0]; p + 2 <= len; p += cfg[p]) {
        uint32_t l = cfg[p], t = cfg[p + 1];
        if (l < 2 || p + l > len) break;
        if (t == 4) {
            if (l < 9) break;
            if (in_ctrl) { d->ctrl_len = p - d->ctrl_off; in_ctrl = 0; }
            if (kind == CN_NONE && cfg[p + 3] == 0 && cfg[p + 5] == 2 && (cfg[p + 6] == 0x0D || cfg[p + 6] == 0x06) &&
                (want_if < 0 || want_if == cfg[p + 2])) {
                kind = cfg[p + 6] == 0x0D ? CN_NCM : CN_ECM;
                d->ctrl_if = cfg[p + 2];
                d->ctrl_off = p;
                in_ctrl = 1;
            }
            continue;
        }
        if (!in_ctrl) continue;
        if (t == 0x24 && l >= 3) {                                   /* CS_INTERFACE: the functional descriptors */
            uint32_t st = cfg[p + 2];
            if (st == 0x06 && l >= 5 && data_if < 0) data_if = cfg[p + 4];                       /* union */
            else if (st == 0x0F && l >= 13) { d->imac = cfg[p + 3]; d->max_seg = cn_le16(cfg + p + 8); }  /* Ethernet */
            else if (st == 0x1A && l >= 6) { d->ncm_version = cn_le16(cfg + p + 3); d->ncm_caps = cfg[p + 5]; }  /* NCM */
        } else if (t == 5 && l >= 7 && (cfg[p + 3] & 3) == 3 && (cfg[p + 2] & 0x80) && !d->ep_int) {
            d->ep_int = cfg[p + 2];
            d->int_mps = cn_le16(cfg + p + 4) & 0x7FF;
        }
    }
    if (kind == CN_NONE) { memset(d, 0, sizeof *d); return CN_NONE; }
    if (in_ctrl) d->ctrl_len = len - d->ctrl_off;
    if (data_if < 0) data_if = d->ctrl_if + 1;
    /* pass 2: the data interface's setting with both bulk endpoints */
    int cand = 0, found = 0;
    for (uint32_t p = cfg[0]; p + 2 <= len && !found; p += cfg[p]) {
        uint32_t l = cfg[p], t = cfg[p + 1];
        if (l < 2 || p + l > len) break;
        if (t == 4) {
            if (l < 9) break;
            if (cand && d->ep_in && d->ep_out) { d->data_len = p - d->data_off; found = 1; break; }
            cand = cfg[p + 2] == data_if && cfg[p + 5] == 0x0A;
            if (cand) { d->data_off = p; d->data_alt = cfg[p + 3]; d->ep_in = d->ep_out = 0; d->in_mps = d->out_mps = 0; }
            continue;
        }
        if (cand && t == 5 && l >= 7 && (cfg[p + 3] & 3) == 2) {
            if ((cfg[p + 2] & 0x80) && !d->ep_in) { d->ep_in = cfg[p + 2]; d->in_mps = cn_le16(cfg + p + 4) & 0x7FF; }
            else if (!(cfg[p + 2] & 0x80) && !d->ep_out) { d->ep_out = cfg[p + 2]; d->out_mps = cn_le16(cfg + p + 4) & 0x7FF; }
        }
    }
    if (!found && cand && d->ep_in && d->ep_out) { d->data_len = len - d->data_off; found = 1; }
    if (!found) { memset(d, 0, sizeof *d); return CN_NONE; }
    d->kind = kind;
    d->cfg_value = cfg[5];
    d->data_if = (uint8_t)data_if;
    return kind;
}

/* the MAC out of the iMACAddress string descriptor (12 hex digits in UTF-16LE): 0, or -1 when it is not one */
static int cn_mac_from_string(const uint8_t *s, uint32_t n, uint8_t mac[6])
{
    if (n < 2 + 24 || s[1] != 3 || s[0] < 2 + 24) return -1;
    uint8_t m[6] = { 0, 0, 0, 0, 0, 0 };
    for (int i = 0; i < 12; i++) {
        uint32_t c = cn_le16(s + 2 + 2 * i), v;
        if (c >= '0' && c <= '9') v = c - '0';
        else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
        else return -1;
        m[i / 2] = (uint8_t)(m[i / 2] << 4 | v);
    }
    if (!(m[0] | m[1] | m[2] | m[3] | m[4] | m[5]) || (m[0] & 1)) return -1;    /* zero, or a group address */
    memcpy(mac, m, 6);
    return 0;
}

/* ------------------------------------------------------------------ notifications */
/* A link speed in Mb/s from the bit rate of a CONNECTION_SPEED_CHANGE.  The field has 32 bits, so 5 and 10 Gbit/s do
 * not fit: a value that is a standard Ethernet speed less a multiple of 2^32 is taken as that speed (5000 Mb/s arrives
 * as 705032704).  0xFFFFFFFF (only "more than the field holds") and 0 give 0: unknown. */
static uint32_t cn_mbps(uint32_t bps)
{
    static const uint32_t std[] = { 10, 100, 1000, 2500, 5000, 10000, 20000, 25000 };
    if (!bps || bps == 0xFFFFFFFFu) return 0;
    for (uint32_t k = 0; k < 6; k++)
        for (uint32_t i = 0; i < sizeof std / sizeof std[0]; i++)
            if ((uint64_t)std[i] * 1000000u == (uint64_t)bps + ((uint64_t)k << 32)) return std[i];
    return bps / 1000000u;
}

struct cn_note {
    int      code;                       /* 0x00 NETWORK_CONNECTION, 0x2A CONNECTION_SPEED_CHANGE, else another */
    int      up;                         /* NETWORK_CONNECTION: 1 connected, 0 not */
    uint32_t down_bps, up_bps;           /* CONNECTION_SPEED_CHANGE: DLBitRate, ULBitRate */
};
/* one notification from the interrupt endpoint: 1 understood (n filled), 0 another kind, -1 too short or not one */
static int cn_parse_note(const uint8_t *b, uint32_t len, struct cn_note *n)
{
    memset(n, 0, sizeof *n);
    if (len < 8 || b[0] != 0xA1) return -1;
    n->code = b[1];
    if (b[1] == 0x00) { n->up = cn_le16(b + 2) != 0; return 1; }
    if (b[1] == 0x2A) {
        if (len < 16 || cn_le16(b + 6) < 8) return -1;
        n->down_bps = cn_le32(b + 8);
        n->up_bps = cn_le32(b + 12);
        return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ NTB parameters */
struct cn_ntb {                          /* GET_NTB_PARAMETERS' answer (28 bytes) */
    uint16_t formats;                    /* bit 0 NTB16, bit 1 NTB32 */
    uint32_t in_max;                     /* dwNtbInMaxSize: the largest block the adapter sends */
    uint16_t in_div, in_rem, in_align;
    uint32_t out_max;                    /* dwNtbOutMaxSize: the largest block it takes */
    uint16_t out_div, out_rem, out_align, out_maxd;
};
static int cn_parse_ntb(const uint8_t *b, uint32_t len, struct cn_ntb *p)
{
    memset(p, 0, sizeof *p);
    if (len < 28) return -1;
    p->formats = cn_le16(b + 2);
    p->in_max = cn_le32(b + 4);
    p->in_div = cn_le16(b + 8); p->in_rem = cn_le16(b + 10); p->in_align = cn_le16(b + 12);
    p->out_max = cn_le32(b + 16);
    p->out_div = cn_le16(b + 20); p->out_rem = cn_le16(b + 22); p->out_align = cn_le16(b + 24);
    p->out_maxd = cn_le16(b + 26);
    return (p->formats & 1) ? 0 : -1;    /* NTB16 is required of every NCM adapter */
}

/* how we build the blocks we send, from the adapter's parameters and our buffer's size; nonsense gets the
 * specification's minimum (alignment 4).
 * wNdpOutPayloadRemainder is where a datagram's PAYLOAD must start (offset mod wNdpOutDivisor), the payload being what
 * follows the 14-byte Ethernet header (NCM 1.0, 3.3.4 and table 6-3; Linux's cdc_ncm_fix_modulus "adjust TX-remainder
 * according to NCM specification" does the same).  So the frame itself starts at (remainder - 14) mod divisor:  rem
 * below is the frame's.  (Build 292.5-295 placed the frame itself at the remainder: the RTL8157 took those blocks and
 * sent nothing.) */
struct cn_txp {
    uint32_t cap;                        /* bytes in a block, at most */
    uint16_t div, rem, ndp_al, maxn;     /* rem: where a FRAME starts, mod div */
    uint16_t payload_rem;                /* the adapter's wNdpOutPayloadRemainder, as it said it (or 0) */
};
static void cn_tx_params(const struct cn_ntb *p, uint32_t bufsize, struct cn_txp *t)
{
    t->cap = p->out_max && p->out_max < bufsize ? p->out_max : bufsize;
    if (t->cap > 65535) t->cap = 65535;                      /* wBlockLength has 16 bits */
    t->div = cn_pow2(p->out_div) && p->out_div >= 4 && p->out_div <= 256 ? p->out_div : 4;
    t->payload_rem = p->out_rem < t->div ? p->out_rem : 0;
    t->rem = (uint16_t)((t->payload_rem - CN_ETH_HLEN) & (t->div - 1u));
    t->ndp_al = cn_pow2(p->out_align) && p->out_align >= 4 && p->out_align <= 64 ? p->out_align : 4;
    t->maxn = p->out_maxd && p->out_maxd < CN_TX_MAXN ? p->out_maxd : CN_TX_MAXN;
    /* the table, one full frame and its alignment must fit */
    while (t->maxn > 1 && 16 + 8 + 4u * (t->maxn + 1u) + t->div + 1514 + 1 > t->cap) t->maxn--;
}

/* ------------------------------------------------------------------ the blocks we send */
struct cn_tx {
    uint8_t *b;
    struct cn_txp p;
    uint32_t len;                        /* bytes so far */
    uint32_t ndp;                        /* the table's offset */
    uint16_t n;                          /* datagrams so far */
};
static void cn_tx_begin(struct cn_tx *t, uint8_t *buf, const struct cn_txp *p)
{
    t->b = buf;
    t->p = *p;
    t->ndp = (CN_NTH16_LEN + p->ndp_al - 1) & ~(uint32_t)(p->ndp_al - 1);
    t->len = t->ndp + 8 + 4u * (p->maxn + 1u);               /* room for maxn entries and the closing one */
    t->n = 0;
    memset(buf, 0, t->len);
}
/* one frame into the block: 0, or -1 when it does not fit (the block is unchanged) */
static int cn_tx_add(struct cn_tx *t, const void *f, uint32_t flen)
{
    if (t->n >= t->p.maxn || !flen) return -1;
    uint32_t o = t->len, m = o & (t->p.div - 1u);
    o += (t->p.rem + t->p.div - m) & (t->p.div - 1u);       /* o % div == rem */
    if (o + flen + 1 > t->p.cap) return -1;                  /* + 1: the byte that may have to end the transfer */
    memset(t->b + t->len, 0, o - t->len);
    memcpy(t->b + o, f, flen);
    cn_put16(t->b + t->ndp + 8 + 4u * t->n, o);
    cn_put16(t->b + t->ndp + 10 + 4u * t->n, flen);
    t->n++;
    t->len = o + flen;
    return 0;
}
/* the headers: the block's length.  A transfer whose length is a multiple of the endpoint's packet size would not end
 * (no short packet), so such a block gets one byte more (counted in wBlockLength; cn_tx_add kept room for it). */
static uint32_t cn_tx_end(struct cn_tx *t, uint16_t seq, uint32_t mps)
{
    uint8_t *b = t->b;
    cn_put32(b, CN_NTH16_SIGN);
    cn_put16(b + 4, CN_NTH16_LEN);
    cn_put16(b + 6, seq);
    cn_put16(b + 10, t->ndp);
    cn_put32(b + t->ndp, CN_NDP16_NOCRC);
    cn_put16(b + t->ndp + 4, 8 + 4u * (t->n + 1u));
    cn_put16(b + t->ndp + 6, 0);
    cn_put32(b + t->ndp + 8 + 4u * t->n, 0);                 /* the closing entry */
    if (mps && t->len % mps == 0) b[t->len++] = 0;
    cn_put16(b + 8, t->len);
    return t->len;
}

/* ------------------------------------------------------------------ the blocks we receive */
struct cn_rx {
    const uint8_t *b;
    uint32_t len;                        /* bytes that count: what came, or less if wBlockLength says so */
    uint32_t ndp;                        /* the table being read (0: none left) */
    uint32_t ent, ent_end;               /* its next entry, its end */
    uint32_t ndps;                       /* tables read: a chain that goes round in a circle stops */
    uint32_t bad;                        /* entries skipped */
    uint16_t seq;                        /* wSequence */
};
static int cn_rx_ndp(struct cn_rx *r, uint32_t off)
{
    r->ndp = 0;
    if (off < CN_NTH16_LEN || off + 16 > r->len) return -1;
    if (cn_le32(r->b + off) != CN_NDP16_NOCRC) return -1;
    uint32_t l = cn_le16(r->b + off + 4);
    if (l < 16 || off + l > r->len) return -1;
    r->ndp = off;
    r->ent = off + 8;
    r->ent_end = off + l;
    return 0;
}
/* a block that came in: 0 good so far (cn_rx_next walks it), -1 not an NTB16 */
static int cn_rx_begin(struct cn_rx *r, const uint8_t *b, uint32_t len)
{
    memset(r, 0, sizeof *r);
    if (len < CN_NTH16_LEN + 16) return -1;
    if (cn_le32(b) != CN_NTH16_SIGN || cn_le16(b + 4) != CN_NTH16_LEN) return -1;
    uint32_t bl = cn_le16(b + 8);
    r->b = b;
    r->len = bl && bl < len ? bl : len;
    r->seq = cn_le16(b + 6);
    return cn_rx_ndp(r, cn_le16(b + 10));
}
/* the next frame: 1 (at *off, *flen bytes), 0 no more, -1 the rest of the block is damaged (a table that is not one,
 * or a chain of more than 8).  An entry whose frame lies outside the block, or is shorter than an Ethernet header, is
 * skipped and counted (bad). */
static int cn_rx_next(struct cn_rx *r, uint32_t *off, uint32_t *flen)
{
    while (r->ndp) {
        if (r->ent + 4 <= r->ent_end) {
            uint32_t o = cn_le16(r->b + r->ent), l = cn_le16(r->b + r->ent + 2);
            r->ent += 4;
            if (!o || !l) { r->ent = r->ent_end; continue; }                 /* the closing entry */
            if (l < CN_ETH_MIN || o < CN_NTH16_LEN || o + l > r->len) { r->bad++; continue; }
            *off = o;
            *flen = l;
            return 1;
        }
        uint32_t next = cn_le16(r->b + r->ndp + 6);
        r->ndp = 0;
        if (!next) break;
        if (++r->ndps >= 8 || cn_rx_ndp(r, next)) return -1;
    }
    return 0;
}
