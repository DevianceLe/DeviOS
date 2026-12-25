/* vectors).  moved to ring 3 unchanged; included by dv-wifi
 * (user/wifi/dv_wifi.c, wifi_sup.c).
 *
 *   ws_pmk      PBKDF2-HMAC-SHA1(passphrase, SSID, 4096) -> the 32-byte PMK
 *   ws_prf      the 802.11i PRF (HMAC-SHA1 counter mode)
 *   ws_ptk      PMK + addresses + nonces -> KCK | KEK | TK (48 bytes, CCMP)
 *   ws_mic      an EAPOL-Key frame's MIC (key descriptor version 2: HMAC-SHA1-128)
 *   ws_unwrap   AES key unwrap (RFC 3394): the GTK in message 3 and group rekeys
 *  byte-oriented, tables computed once. */
#include "crypto.h"

/* --------------------------------------------------------------- HMAC */
static void ws_hmac_sha1(const uint8_t *key, size_t klen, const void *a, size_t alen, const void *b, size_t blen,
                         uint8_t out[20])
{
    struct crypto_hmac m;
    crypto_hmac_init(&m, &crypto_sha1_desc, key, klen);
    crypto_hmac_update(&m, a, alen);
    if (blen) crypto_hmac_update(&m, b, blen);
    crypto_hmac_final(&m, out);
}

/* PBKDF2-HMAC-SHA1, 4096 rounds, 32 bytes (IEEE 802.11 J.4.1) */
static void ws_pmk(const char *pass, const uint8_t *ssid, int ssid_len, uint8_t pmk[32])
{
    struct crypto_hmac base, m;
    size_t pl = strlen(pass);
    crypto_hmac_init(&base, &crypto_sha1_desc, pass, pl);
    for (int blk = 1; blk <= 2; blk++) {
        uint8_t u[20], t[20], cnt[4] = { 0, 0, 0, (uint8_t)blk };
        m = base;
        crypto_hmac_update(&m, ssid, (size_t)ssid_len);
        crypto_hmac_update(&m, cnt, 4);
        crypto_hmac_final(&m, u);
        memcpy(t, u, 20);
        for (int i = 1; i < 4096; i++) {
            m = base;
            crypto_hmac_update(&m, u, 20);
            crypto_hmac_final(&m, u);
            for (int j = 0; j < 20; j++) t[j] ^= u[j];
        }
        memcpy(pmk + (blk - 1) * 20, t, blk == 1 ? 20 : 12);
    }
    crypto_wipe(&base, sizeof base);
    crypto_wipe(&m, sizeof m);
}

/* PRF-n (IEEE 802.11 12.7.1.2): HMAC-SHA1(K, label || 0 || data || i) */
static void ws_prf(const uint8_t *k, int klen, const char *label, const uint8_t *data, int dlen, uint8_t *out, int olen)
{
    int ll = (int)strlen(label);
    for (int i = 0, o = 0; o < olen; i++) {
        struct crypto_hmac m;
        uint8_t z = 0, c = (uint8_t)i, h[20];
        crypto_hmac_init(&m, &crypto_sha1_desc, k, (size_t)klen);
        crypto_hmac_update(&m, label, (size_t)ll);
        crypto_hmac_update(&m, &z, 1);
        crypto_hmac_update(&m, data, (size_t)dlen);
        crypto_hmac_update(&m, &c, 1);
        crypto_hmac_final(&m, h);
        int n = olen - o < 20 ? olen - o : 20;
        memcpy(out + o, h, (size_t)n);
        o += n;
    }
}

/* PTK = PRF-384(PMK, "Pairwise key expansion", min(AA,SPA) || max(AA,SPA) || min(ANonce,SNonce) || max(...)) */
static void ws_ptk(const uint8_t pmk[32], const uint8_t aa[6], const uint8_t spa[6], const uint8_t an[32],
                   const uint8_t sn[32], uint8_t ptk[48])
{
    uint8_t d[76];
    int a_lo = memcmp(aa, spa, 6) < 0, n_lo = memcmp(an, sn, 32) < 0;
    memcpy(d, a_lo ? aa : spa, 6);
    memcpy(d + 6, a_lo ? spa : aa, 6);
    memcpy(d + 12, n_lo ? an : sn, 32);
    memcpy(d + 44, n_lo ? sn : an, 32);
    ws_prf(pmk, 32, "Pairwise key expansion", d, 76, ptk, 48);
}

/* the MIC of an EAPOL frame (its MIC field zeroed by the caller): HMAC-SHA1 truncated to 16 */
static void ws_mic(const uint8_t kck[16], const uint8_t *frame, int len, uint8_t mic[16])
{
    uint8_t h[20];
    ws_hmac_sha1(kck, 16, frame, (size_t)len, 0, 0, h);
    memcpy(mic, h, 16);
}

/* ---------------------------------------------------- AES-128 decryption */
static uint8_t ws_sbox[256], ws_isbox[256];
static int ws_tables;

static uint8_t ws_xt(uint8_t x) { return (uint8_t)((x << 1) ^ ((x & 0x80) ? 0x1b : 0)); }
static uint8_t ws_mul(uint8_t a, uint8_t b)
{
    uint8_t r = 0;
    while (b) { if (b & 1) r ^= a; a = ws_xt(a); b >>= 1; }
    return r;
}
static void ws_aes_tables(void)
{
    if (ws_tables) return;
    for (int i = 0; i < 256; i++) {
        uint8_t inv = 0;                        /* the multiplicative inverse in GF(2^8) */
        if (i) for (int j = 1; j < 256; j++) if (ws_mul((uint8_t)i, (uint8_t)j) == 1) { inv = (uint8_t)j; break; }
        uint8_t s = inv, x = inv;
        for (int k = 0; k < 4; k++) { x = (uint8_t)((x << 1) | (x >> 7)); s ^= x; }
        s ^= 0x63;
        ws_sbox[i] = s;
        ws_isbox[s] = (uint8_t)i;
    }
    ws_tables = 1;
}

static void ws_aes_expand(const uint8_t key[16], uint8_t rk[176])
{
    uint8_t rcon = 1;
    memcpy(rk, key, 16);
    for (int i = 16; i < 176; i += 4) {
        uint8_t t[4] = { rk[i - 4], rk[i - 3], rk[i - 2], rk[i - 1] };
        if (i % 16 == 0) {
            uint8_t u = t[0];
            t[0] = (uint8_t)(ws_sbox[t[1]] ^ rcon); t[1] = ws_sbox[t[2]]; t[2] = ws_sbox[t[3]]; t[3] = ws_sbox[u];
            rcon = ws_xt(rcon);
        }
        for (int j = 0; j < 4; j++) rk[i + j] = (uint8_t)(rk[i - 16 + j] ^ t[j]);
    }
}

/* one block, in place (state column-major as the standard: byte i = row i%4, column i/4) */
static void ws_aes_decrypt(const uint8_t rk[176], uint8_t b[16])
{
    for (int i = 0; i < 16; i++) b[i] ^= rk[160 + i];
    for (int r = 9; r >= 0; r--) {
        uint8_t t[16];
        for (int c = 0; c < 4; c++)             /* inverse shift rows: row i moves right by i */
            for (int i = 0; i < 4; i++) t[4 * ((c + i) % 4) + i] = b[4 * c + i];
        for (int i = 0; i < 16; i++) b[i] = (uint8_t)(ws_isbox[t[i]] ^ rk[16 * r + i]);
        if (r == 0) break;
        for (int c = 0; c < 4; c++) {           /* inverse mix columns */
            uint8_t *s = b + 4 * c, a0 = s[0], a1 = s[1], a2 = s[2], a3 = s[3];
            s[0] = (uint8_t)(ws_mul(a0, 14) ^ ws_mul(a1, 11) ^ ws_mul(a2, 13) ^ ws_mul(a3, 9));
            s[1] = (uint8_t)(ws_mul(a0, 9) ^ ws_mul(a1, 14) ^ ws_mul(a2, 11) ^ ws_mul(a3, 13));
            s[2] = (uint8_t)(ws_mul(a0, 13) ^ ws_mul(a1, 9) ^ ws_mul(a2, 14) ^ ws_mul(a3, 11));
            s[3] = (uint8_t)(ws_mul(a0, 11) ^ ws_mul(a1, 13) ^ ws_mul(a2, 9) ^ ws_mul(a3, 14));
        }
    }
}

/* RFC 3394 key unwrap: in is len bytes (a multiple of 8, >= 24), out gets len - 8.  0, or -1 when the
 * integrity check fails (wrong KEK or a damaged frame). */
static int ws_unwrap(const uint8_t kek[16], const uint8_t *in, int len, uint8_t *out)
{
    if (len < 24 || len % 8) return -1;
    ws_aes_tables();
    uint8_t rk[176], a[8], b[16];
    int n = len / 8 - 1;
    ws_aes_expand(kek, rk);
    memcpy(a, in, 8);
    memcpy(out, in + 8, (size_t)(len - 8));
    for (int j = 5; j >= 0; j--)
        for (int i = n; i >= 1; i--) {
            uint64_t t = (uint64_t)n * (uint64_t)j + (uint64_t)i;
            memcpy(b, a, 8);
            for (int k = 0; k < 8; k++) b[7 - k] ^= (uint8_t)(t >> (8 * k));
            memcpy(b + 8, out + 8 * (i - 1), 8);
            ws_aes_decrypt(rk, b);
            memcpy(a, b, 8);
            memcpy(out + 8 * (i - 1), b + 8, 8);
        }
    crypto_wipe(rk, sizeof rk);
    for (int k = 0; k < 8; k++) if (a[k] != 0xa6) return -1;
    return 0;
}

/* ------------------------------------------------------- EAPOL-Key frames */
#define EK_VER_MASK     0x0007
#define EK_PAIRWISE     0x0008
#define EK_INSTALL      0x0040
#define EK_ACK          0x0080
#define EK_MIC          0x0100
#define EK_SECURE       0x0200
#define EK_ERROR        0x0400
#define EK_REQUEST      0x0800
#define EK_ENCDATA      0x1000
#define EK_HDR          99                      /* EAPOL header (4) + key descriptor up to the key data */

struct ws_key {                                 /* a parsed EAPOL-Key frame (pointers into it) */
    uint16_t info, key_len, data_len;
    const uint8_t *replay, *nonce, *rsc, *mic, *data;
};

static uint16_t ws_be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }

/* frame = the EAPOL frame (from its version byte).  0 = an RSN/WPA key frame, parsed */
static int ws_parse(const uint8_t *f, int len, struct ws_key *k)
{
    if (len < EK_HDR || f[1] != 3) return -1;
    int body = ws_be16(f + 2);
    if (body + 4 > len || body < EK_HDR - 4) return -1;
    if (f[4] != 2 && f[4] != 254) return -1;
    k->info = ws_be16(f + 5);
    k->key_len = ws_be16(f + 7);
    k->replay = f + 9;
    k->nonce = f + 17;
    k->rsc = f + 65;
    k->mic = f + 81;
    k->data_len = ws_be16(f + 97);
    if (EK_HDR + k->data_len > body + 4) return -1;
    k->data = f + EK_HDR;
    return 0;
}

/* check a received frame's MIC (the frame is copied: its MIC field is zeroed in the copy) */
static int ws_mic_ok(const uint8_t kck[16], const uint8_t *f, int len)
{
    uint8_t c[512], m[16];
    if (len > (int)sizeof c) return 0;
    memcpy(c, f, (size_t)len);
    memset(c + 81, 0, 16);
    ws_mic(kck, c, len, m);
    return crypto_memneq(m, f + 81, 16) == 0;
}

/* build a reply into out (version 1 or 2 as the AP used): returns the length; MIC filled when kck */
static int ws_build(uint8_t *out, int ver, int desc, uint16_t info, const uint8_t replay[8], const uint8_t *nonce,
                    const uint8_t *data, int dlen, const uint8_t *kck)
{
    int len = EK_HDR + dlen;
    memset(out, 0, (size_t)len);
    out[0] = (uint8_t)ver;
    out[1] = 3;
    out[2] = (uint8_t)((len - 4) >> 8); out[3] = (uint8_t)(len - 4);
    out[4] = (uint8_t)desc;
    out[5] = (uint8_t)(info >> 8); out[6] = (uint8_t)info;
    memcpy(out + 9, replay, 8);
    if (nonce) memcpy(out + 17, nonce, 32);
    out[97] = (uint8_t)(dlen >> 8); out[98] = (uint8_t)dlen;
    if (dlen) memcpy(out + EK_HDR, data, (size_t)dlen);
    if (kck) ws_mic(kck, out, len, out + 81);
    return len;
}

/* the GTK KDE (dd len 00-0f-ac 01 keyid reserved GTK) in decrypted key data: its length, key id in *idx */
static int ws_find_gtk(const uint8_t *d, int len, uint8_t *gtk, int *idx)
{
    for (int o = 0; o + 2 <= len;) {
        int id = d[o], l = d[o + 1];
        if (id == 0xdd && l == 0) break;        /* padding */
        if (o + 2 + l > len) break;
        const uint8_t *v = d + o + 2;
        if (id == 0xdd && l >= 6 && v[0] == 0x00 && v[1] == 0x0f && v[2] == 0xac && v[3] == 1) {
            int gl = l - 6;
            if (gl > 32) return -1;
            *idx = v[4] & 3;
            memcpy(gtk, v + 6, (size_t)gl);
            return gl;
        }
        o += 2 + l;
    }
    return -1;
}
