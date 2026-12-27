/* tls.c -- the TLS client of tls.h: TLS 1.3 (RFC 8446), and TLS 1.2
 * (RFC 5246) with ECDHE and AEAD suites only for servers that lack 1.3.
 *
 * One connection = one tls_conn on the heap: a receive buffer for whole
 * records, a handshake reassembly buffer, the transcript hash, the key
 * schedule and the two record-protection directions.
 *
 * ClientHello: SNI, ALPN http/1.1, supported_groups x25519, secp256r1, secp384r1,
 * signature_algorithms, an x25519 key_share, supported_versions 1.3 + 1.2,
 * a 32-byte legacy session id (middlebox compatibility), and for 1.2
 * ec_point_formats, extended_master_secret and renegotiation_info.
 * TLS 1.3: optional HelloRetryRequest (a P-256/P-384 share or a cookie),
 * ServerHello, EncryptedExtensions, optional CertificateRequest (answered
 * with an empty Certificate), Certificate, CertificateVerify, Finished;
 * then the client's CCS + Finished.  TLS 1.2: ServerHello (the downgrade
 * sentinel is refused), Certificate, ServerKeyExchange (x25519, P-256, P-384),
 * optional CertificateRequest, ServerHelloDone; the client's
 * ClientKeyExchange, CCS, Finished; the server's CCS, Finished.  No
 * resumption, no renegotiation, no CBC, no RSA key exchange.
 *
 * The certificate chain and the handshake signature are checked together
 * with task_offload (the big-number maths runs on another CPU while the
 * desktop keeps drawing); a bad chain is reported before a bad signature.
 * Every length from the peer is checked against its container before use;
 * all waits are bounded by the caller's timeout.
 */
#include "crypto.h"
#include "x509.h"
#include "rng.h"
#include "tls_int.h"
#include "debug.h"
#include "clock.h"
#include "task.h"
#include "vfs.h"

#define REC_PLAIN   16384
#define REC_CIPHER  (16384 + 256)
#define RX_CAP      (2 * (REC_CIPHER + 5))
#define HS_MAX      (64 * 1024)
#define MAX_CERTS   10
#define V13         0x0304
#define V12         0x0303

enum { CT_CCS = 20, CT_ALERT = 21, CT_HS = 22, CT_APP = 23 };
enum {
    HS_HELLO_REQUEST = 0, HS_CLIENT_HELLO = 1, HS_SERVER_HELLO = 2, HS_NEW_SESSION_TICKET = 4,
    HS_ENCRYPTED_EXTENSIONS = 8, HS_CERTIFICATE = 11, HS_SERVER_KEY_EXCHANGE = 12, HS_CERTIFICATE_REQUEST = 13,
    HS_SERVER_HELLO_DONE = 14, HS_CERTIFICATE_VERIFY = 15, HS_CLIENT_KEY_EXCHANGE = 16, HS_FINISHED = 20,
    HS_KEY_UPDATE = 24, HS_MESSAGE_HASH = 254,
};
enum {
    EXT_SERVER_NAME = 0, EXT_SUPPORTED_GROUPS = 10, EXT_POINT_FORMATS = 11, EXT_SIG_ALGS = 13, EXT_ALPN = 16,
    EXT_EMS = 23, EXT_SUPPORTED_VERSIONS = 43, EXT_COOKIE = 44, EXT_KEY_SHARE = 51, EXT_RENEGOTIATION = 0xff01,
};
enum {
    AL_CLOSE_NOTIFY = 0, AL_UNEXPECTED = 10, AL_BAD_MAC = 20, AL_OVERFLOW = 22, AL_HANDSHAKE = 40,
    AL_BAD_CERT = 42, AL_CERT_EXPIRED = 45, AL_ILLEGAL = 47, AL_UNKNOWN_CA = 48,
    AL_DECODE = 50, AL_DECRYPT = 51, AL_PROTOCOL_VERSION = 70, AL_INTERNAL = 80, AL_USER_CANCELED = 90,
};

#define GRP_X25519   0x001d
#define GRP_P256     0x0017
#define GRP_P384     0x0018

/* the suites in preference order.  auth (1.2): the certificate key type */
struct suite {
    uint16_t id;
    uint8_t v13, key, sha384, chacha, auth;
    const char *name;
};
static const struct suite SUITES[] = {
    { 0x1301, 1, 16, 0, 0, 0, "TLS_AES_128_GCM_SHA256" },
    { 0x1303, 1, 32, 0, 1, 0, "TLS_CHACHA20_POLY1305_SHA256" },
    { 0x1302, 1, 32, 1, 0, 0, "TLS_AES_256_GCM_SHA384" },
    { 0xc02b, 0, 16, 0, 0, X509_KEY_EC, "ECDHE-ECDSA-AES128-GCM-SHA256" },
    { 0xc02f, 0, 16, 0, 0, X509_KEY_RSA, "ECDHE-RSA-AES128-GCM-SHA256" },
    { 0xcca9, 0, 32, 0, 1, X509_KEY_EC, "ECDHE-ECDSA-CHACHA20-POLY1305" },
    { 0xcca8, 0, 32, 0, 1, X509_KEY_RSA, "ECDHE-RSA-CHACHA20-POLY1305" },
    { 0xc02c, 0, 32, 1, 0, X509_KEY_EC, "ECDHE-ECDSA-AES256-GCM-SHA384" },
    { 0xc030, 0, 32, 1, 0, X509_KEY_RSA, "ECDHE-RSA-AES256-GCM-SHA384" },
};

static const uint8_t HRR_RANDOM[32] = {
    0xcf, 0x21, 0xad, 0x74, 0xe5, 0x9a, 0x61, 0x11, 0xbe, 0x1d, 0x8c, 0x02, 0x1e, 0x65, 0xb8, 0x91,
    0xc2, 0xa2, 0x11, 0x16, 0x7a, 0xbb, 0x8c, 0x5e, 0x07, 0x9e, 0x09, 0xe2, 0xc8, 0xa8, 0x33, 0x9c,
};
/* the first five are the ones TLS 1.3 allows in CertificateVerify */
static const uint16_t SIGALGS[] = { 0x0403, 0x0503, 0x0804, 0x0805, 0x0806, 0x0401, 0x0501, 0x0601 };

void (*tls_fuzz_hs_hook)(uint8_t *msg, size_t len);

struct tls_dir {
    int on;
    uint8_t key[32], iv[12];
    uint64_t seq;
    struct crypto_gcm gcm;
};

struct tls_conn {
    net_sock sock;
    struct tls_io io;
    struct rng_drbg *drbg;
    int64_t now;
    int verify, quiet, state;          /* state: 0 handshake, 1 open, 2 closed (EOF), 3 failed */
    int err;
    char host[256];
    uint64_t deadline;                 /* clock_ms(); 0 = none */
    /* negotiated */
    uint16_t version, group, sigalg;
    const struct suite *suite;
    const struct crypto_hash *h;
    int chacha;
    int ems, ccs12;                    /* 1.2: extended master secret; the server's CCS is due */
    uint8_t crand[32], srand[32];
    /* key schedule */
    uint8_t c_secret[48], s_secret[48];
    struct tls_dir rd, wr;
    union crypto_hash_ctx th;
    int th_on;
    uint8_t *ch;                       /* ClientHello(s) until the hash is known */
    size_t ch_len;
    /* key shares */
    uint8_t x_priv[32], p_priv[48];
    /* the peer's data */
    uint8_t *rx;                       /* RX_CAP: raw records */
    size_t rx_off, rx_len;
    uint8_t *hs;                       /* handshake reassembly */
    size_t hs_len, hs_used, hs_cap;
    uint8_t *app;                      /* decrypted application data not yet read */
    size_t app_len;
    uint8_t *tx;                       /* one outgoing record */
    struct tls_info info;
    int chain_depth;
    char root_cn[64];
    char chain[256];
};

/* ---------------------------------------------------------------- utils */
static void tls_random(tls_conn *c, void *buf, size_t n)
{
    if (c->drbg)
        rng_drbg_bytes(c->drbg, buf, n);
    else
        rng_bytes(buf, n);
}

static uint32_t get24(const uint8_t *p)
{
    return (uint32_t)p[0] << 16 | (uint32_t)p[1] << 8 | p[2];
}

static void put24(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 16);
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)v;
}

const char *tls_strerror(int err)
{
    switch (err) {
    case 0: return "success";
    case TLS_E_HANDSHAKE: return "handshake failed (unexpected message)";
    case TLS_E_ALERT: return "the server sent a fatal alert";
    case TLS_E_UNSUPPORTED: return "no common version, cipher, group or signature scheme";
    case TLS_E_CERT_UNTRUSTED: return "certificate not trusted (no chain to a known root)";
    case TLS_E_CERT_DATE: return "certificate expired or not yet valid";
    case TLS_E_CERT_NAME: return "certificate does not match the host name";
    case TLS_E_CERT_BAD: return "bad certificate or signature";
    case TLS_E_MAC: return "record authentication failed";
    case TLS_E_CLOSED: return "connection closed";
    }
    return kstrerror(err);
}

/* ------------------------------------------------------------ transport */
static ssize_t net_io_send(void *ctx, const void *buf, size_t n)
{
    return net_send((net_sock)(intptr_t)ctx, buf, n, 0);
}

static ssize_t net_io_recv(void *ctx, void *buf, size_t n, uint32_t timeout_ms)
{
    return net_recv((net_sock)(intptr_t)ctx, buf, n, 0, timeout_ms);
}

static int io_send_all(tls_conn *c, const uint8_t *p, size_t n)
{
    while (n) {
        ssize_t k = c->io.send(c->io.ctx, p, n);
        if (k <= 0)
            return k < 0 ? (int)k : -EPIPE;
        p += k;
        n -= (size_t)k;
    }
    return 0;
}

/* have at least n bytes of raw records buffered: 0, 1 at EOF, or -errno */
static int rx_fill(tls_conn *c, size_t n)
{
    while (c->rx_len < n) {
        ssize_t k;
        uint32_t t = 0;
        if (c->rx_off + n > RX_CAP) {          /* compact */
            memmove(c->rx, c->rx + c->rx_off, c->rx_len);
            c->rx_off = 0;
        }
        if (c->deadline) {
            uint64_t now = clock_ms();
            if (now >= c->deadline)
                return -ETIMEDOUT;
            t = (uint32_t)(c->deadline - now);
        }
        k = c->io.recv(c->io.ctx, c->rx + c->rx_off + c->rx_len, RX_CAP - c->rx_off - c->rx_len, t);
        if (k < 0)
            return (int)k;
        if (k == 0)
            return 1;
        c->rx_len += (size_t)k;
    }
    return 0;
}

/* --------------------------------------------------------------- records */
static void dir_keys(tls_conn *c, struct tls_dir *d, const uint8_t *key, const uint8_t *iv, size_t ivlen, int on)
{
    memcpy(d->key, key, c->suite->key);
    memset(d->iv, 0, sizeof d->iv);
    memcpy(d->iv, iv, ivlen);
    d->seq = 0;
    d->on = on;
    if (!c->chacha)
        crypto_gcm_init(&d->gcm, d->key, c->suite->key);
}

/* TLS 1.3: the key and iv of a traffic secret */
static void set_keys(tls_conn *c, struct tls_dir *d, const uint8_t *secret)
{
    uint8_t key[32], iv[12];
    crypto_hkdf_label(c->h, secret, "key", 0, 0, key, c->suite->key);
    crypto_hkdf_label(c->h, secret, "iv", 0, 0, iv, 12);
    dir_keys(c, d, key, iv, 12, 1);
    crypto_wipe(key, sizeof key);
}

static void make_nonce(const struct tls_dir *d, uint8_t nonce[12])
{
    memcpy(nonce, d->iv, 12);
    for (int i = 0; i < 8; i++)
        nonce[11 - i] ^= (uint8_t)(d->seq >> (8 * i));
}

/* TLS 1.2 AEAD: the additional data, and for GCM the explicit nonce part */
static void aead12(const tls_conn *c, const struct tls_dir *d, int type, size_t len, uint8_t aad[13],
                   uint8_t nonce[12])
{
    put_be64(aad, d->seq);
    aad[8] = (uint8_t)type;
    put_be16(aad + 9, V12);
    put_be16(aad + 11, (uint16_t)len);
    make_nonce(d, nonce);
    if (!c->chacha) {
        memcpy(nonce, d->iv, 4);
        put_be64(nonce + 4, d->seq);
    }
}

static void seal(tls_conn *c, const uint8_t *nonce, const uint8_t *aad, size_t alen, uint8_t *p, size_t n)
{
    if (c->chacha)
        crypto_chachapoly_seal(c->wr.key, nonce, aad, alen, p, n, p);
    else
        crypto_gcm_seal(&c->wr.gcm, nonce, aad, alen, p, n, p);
}

static int send_record(tls_conn *c, int type, const uint8_t *data, size_t len)
{
    uint8_t *b = c->tx, nonce[12], aad[13];
    size_t clen;
    if (len > REC_PLAIN)
        return -EINVAL;
    b[0] = (uint8_t)type;
    put_be16(b + 1, type == CT_HS && c->state == 0 && !c->th_on ? 0x0301 : V12);
    if (!c->wr.on) {
        put_be16(b + 3, (uint16_t)len);
        memcpy(b + 5, data, len);
        return io_send_all(c, b, 5 + len);
    }
    if (c->version == V13) {
        clen = len + 1 + 16;
        b[0] = CT_APP;
        put_be16(b + 3, (uint16_t)clen);
        memcpy(b + 5, data, len);
        b[5 + len] = (uint8_t)type;
        make_nonce(&c->wr, nonce);
        seal(c, nonce, b, 5, b + 5, len + 1);
    } else {
        size_t ex = c->chacha ? 0 : 8;
        clen = ex + len + 16;
        put_be16(b + 3, (uint16_t)clen);
        aead12(c, &c->wr, type, len, aad, nonce);
        memcpy(b + 5, nonce + 4, ex);
        memcpy(b + 5 + ex, data, len);
        seal(c, nonce, aad, 13, b + 5 + ex, len);
    }
    c->wr.seq++;
    return io_send_all(c, b, 5 + clen);
}

static void send_alert(tls_conn *c, int desc)
{
    uint8_t a[2] = { desc == AL_CLOSE_NOTIFY ? 1 : 2, (uint8_t)desc };
    if (c->state == 3 && desc != AL_CLOSE_NOTIFY)
        return;
    send_record(c, CT_ALERT, a, 2);
}

static int fail(tls_conn *c, int err, int alert)
{
    if (c->state != 3) {
        if (alert >= 0)
            send_alert(c, alert);
        c->state = 3;
        c->err = err;
    }
    return err;
}

/* one record: its (inner) type and plaintext, valid until the next call.
 * 0, or a negative error (fail() already called; not for a read timeout on
 * an open connection, which can be retried). */
static int read_record(tls_conn *c, int *type, uint8_t **data, size_t *len)
{
    uint8_t *hdr, *p;
    size_t l;
    int rc, t;
    if (c->rx_len == 0)
        c->rx_off = 0;
    rc = rx_fill(c, 5);
    if (rc)
        goto ioerr;
    hdr = c->rx + c->rx_off;
    t = hdr[0];
    l = get_be16(hdr + 3);
    if (hdr[1] != 3)
        return fail(c, TLS_E_HANDSHAKE, AL_DECODE);
    if (l > REC_CIPHER || (!c->rd.on && l > REC_PLAIN))
        return fail(c, TLS_E_HANDSHAKE, AL_OVERFLOW);
    rc = rx_fill(c, 5 + l);
    if (rc)
        goto ioerr;
    hdr = c->rx + c->rx_off;
    p = hdr + 5;
    c->rx_off += 5 + l;
    c->rx_len -= 5 + l;
    if (t == CT_CCS) {
        if (l != 1 || p[0] != 1 || c->state != 0)
            return fail(c, TLS_E_HANDSHAKE, AL_UNEXPECTED);
        *type = CT_CCS;
        *data = p;
        *len = 0;
        return 0;
    }
    if (c->rd.on) {
        uint8_t nonce[12], aad[13];
        if (c->version == V13) {
            size_t n;
            if (t != CT_APP || l < 17)
                return fail(c, TLS_E_HANDSHAKE, t != CT_APP ? AL_UNEXPECTED : AL_DECODE);
            make_nonce(&c->rd, nonce);
            if (c->chacha)
                rc = crypto_chachapoly_open(c->rd.key, nonce, hdr, 5, p, l - 16, p);
            else
                rc = crypto_gcm_open(&c->rd.gcm, nonce, hdr, 5, p, l - 16, p);
            if (rc)
                return fail(c, TLS_E_MAC, AL_BAD_MAC);
            n = l - 16;
            while (n && !p[n - 1])
                n--;
            if (!n)
                return fail(c, TLS_E_HANDSHAKE, AL_UNEXPECTED);
            t = p[n - 1];
            l = n - 1;
        } else {
            size_t ex = c->chacha ? 0 : 8;
            if ((t != CT_APP && t != CT_HS && t != CT_ALERT) || l < ex + 16)
                return fail(c, TLS_E_HANDSHAKE, l < ex + 16 ? AL_DECODE : AL_UNEXPECTED);
            l -= ex + 16;
            aead12(c, &c->rd, t, l, aad, nonce);
            memcpy(nonce + 4, p, ex);
            p += ex;
            if (c->chacha)
                rc = crypto_chachapoly_open(c->rd.key, nonce, aad, 13, p, l, p);
            else
                rc = crypto_gcm_open(&c->rd.gcm, nonce, aad, 13, p, l, p);
            if (rc)
                return fail(c, TLS_E_MAC, AL_BAD_MAC);
        }
        c->rd.seq++;
        if (l > REC_PLAIN)
            return fail(c, TLS_E_HANDSHAKE, AL_OVERFLOW);
    } else if (t != CT_HS && t != CT_ALERT) {
        return fail(c, TLS_E_HANDSHAKE, AL_UNEXPECTED);
    }
    if (l == 0 && t != CT_APP)
        return fail(c, TLS_E_HANDSHAKE, AL_DECODE);
    *type = t;
    *data = p;
    *len = l;
    return 0;
ioerr:
    if (rc == 1) {                             /* EOF */
        if (c->state == 1) {
            c->state = 2;
            *type = -1;
            *len = 0;
            return 0;
        }
        return fail(c, TLS_E_CLOSED, -1);
    }
    if (rc == -ETIMEDOUT && c->state == 1)
        return rc;
    return fail(c, rc, -1);
}

/* an alert record: 1 to ignore it (a warning), 0 after close_notify, else the error */
static int on_alert(tls_conn *c, const uint8_t *p, size_t l)
{
    if (l != 2)
        return fail(c, TLS_E_HANDSHAKE, AL_DECODE);
    if (p[1] == AL_CLOSE_NOTIFY) {
        if (c->state == 1) {
            c->state = 2;
            return 0;
        }
        return fail(c, TLS_E_CLOSED, -1);
    }
    if (p[0] == 1 && (p[1] == AL_USER_CANCELED || c->version == V12))
        return 1;
    if (!c->quiet)
        klog(KLOG_INFO, "tls: %s alert %d from the server", c->host, p[1]);
    c->state = 3;
    c->err = TLS_E_ALERT;
    return TLS_E_ALERT;
}

/* --------------------------------------------------------- handshake io */
/* p (old bytes in use) moved into a new n-byte block; p is freed.  Only
 * kmalloc/kmfree, so any heap behind them will do (no krealloc). */
static uint8_t *grow(uint8_t *p, size_t old, size_t n)
{
    uint8_t *q = (uint8_t *)kmalloc(n);
    if (!q)
        return 0;
    if (p) {
        memcpy(q, p, old < n ? old : n);
        kmfree(p);
    }
    return q;
}

static void th_add(tls_conn *c, const uint8_t *msg, size_t len)
{
    if (c->th_on) {
        c->h->update(&c->th, msg, len);
    } else {
        uint8_t *n = grow(c->ch, c->ch_len, c->ch_len + len);
        if (!n) {
            fail(c, -ENOMEM, AL_INTERNAL);     /* the next step sees state 3 */
            return;
        }
        memcpy(n + c->ch_len, msg, len);
        c->ch = n;
        c->ch_len += len;
    }
}

static void th_value(tls_conn *c, uint8_t *out)
{
    union crypto_hash_ctx t = c->th;
    c->h->final(&t, out);
}

static int hs_append(tls_conn *c, const uint8_t *p, size_t l)
{
    if (c->hs_len + l > c->hs_cap) {
        size_t cap = c->hs_cap * 2;
        uint8_t *n;
        while (cap < c->hs_len + l)
            cap *= 2;
        if (cap > HS_MAX + 4 + 2 * REC_PLAIN)
            return fail(c, TLS_E_HANDSHAKE, AL_OVERFLOW);
        n = grow(c->hs, c->hs_len, cap);
        if (!n)
            return fail(c, -ENOMEM, AL_INTERNAL);
        c->hs = n;
        c->hs_cap = cap;
    }
    memcpy(c->hs + c->hs_len, p, l);
    c->hs_len += l;
    return 0;
}

/* the next handshake message (header included in *msg, 4 + *len bytes) */
static int hs_next(tls_conn *c, uint8_t **msg, size_t *len)
{
    if (c->state == 3)
        return c->err;
    if (c->hs_used) {
        memmove(c->hs, c->hs + c->hs_used, c->hs_len - c->hs_used);
        c->hs_len -= c->hs_used;
        c->hs_used = 0;
    }
    for (;;) {
        int type, rc;
        uint8_t *p;
        size_t l;
        if (c->hs_len >= 4) {
            uint32_t ml = get24(c->hs + 1);
            if (ml > HS_MAX)
                return fail(c, TLS_E_HANDSHAKE, AL_OVERFLOW);
            if (c->hs_len >= 4 + ml) {
                *msg = c->hs;
                *len = ml;
                c->hs_used = 4 + ml;
                if (tls_fuzz_hs_hook)
                    tls_fuzz_hs_hook(c->hs, 4 + ml);
                return 0;
            }
        }
        rc = read_record(c, &type, &p, &l);
        if (rc)
            return rc;
        if (type == CT_CCS) {
            if (c->version == V12) {           /* 1.2: switches the server's direction on */
                if (!c->ccs12 || c->hs_len)
                    return fail(c, TLS_E_HANDSHAKE, AL_UNEXPECTED);
                c->ccs12 = 0;
                c->rd.on = 1;
            }
            continue;
        }
        if (type == CT_ALERT) {
            rc = on_alert(c, p, l);
            if (rc > 0)
                continue;
            return rc ? rc : fail(c, TLS_E_CLOSED, -1);
        }
        if (type != CT_HS)
            return fail(c, TLS_E_HANDSHAKE, AL_UNEXPECTED);
        rc = hs_append(c, p, l);
        if (rc)
            return rc;
    }
}

/* hs_next for a message of one type: its body (*body, *len) */
static int hs_expect(tls_conn *c, int type, uint8_t **msg, size_t *len)
{
    int rc = hs_next(c, msg, len);
    if (!rc && (*msg)[0] != type)
        rc = fail(c, TLS_E_HANDSHAKE, AL_UNEXPECTED);
    return rc;
}

static int send_hs(tls_conn *c, const uint8_t *msg, size_t len)
{
    th_add(c, msg, len);
    while (len) {
        size_t k = len < REC_PLAIN ? len : REC_PLAIN;
        int rc = send_record(c, CT_HS, msg, k);
        if (rc)
            return rc;
        msg += k;
        len -= k;
    }
    return 0;
}

/* ------------------------------------------------------- ClientHello */
static int is_ip_literal(const char *h)
{
    for (; *h; h++)
        if (!((*h >= '0' && *h <= '9') || *h == '.' || *h == ':'))
            return 0;
    return 1;
}

static size_t put_ext(uint8_t *b, size_t k, uint16_t type, const uint8_t *data, size_t len)
{
    put_be16(b + k, type);
    put_be16(b + k + 2, (uint16_t)len);
    memcpy(b + k + 4, data, len);
    return k + 4 + len;
}

static int group_ok(uint16_t g)
{
    return g == GRP_X25519 || g == GRP_P256 || g == GRP_P384;
}

/* our share for a group (x25519: of the key drawn at the start; P-256 and
 * P-384: a new key from the connection's random source) */
static int make_share(tls_conn *c, uint16_t group, uint8_t *pub, size_t *publen)
{
    size_t n = group == GRP_P256 ? 32 : 48;
    if (group == GRP_X25519) {
        crypto_x25519_base(pub, c->x_priv);
        *publen = 32;
        return 0;
    }
    for (int tries = 0; tries < 8; tries++) {
        tls_random(c, c->p_priv, n);
        if (!crypto_ec_pubkey(group == GRP_P256 ? CRYPTO_EC_P256 : CRYPTO_EC_P384, pub, c->p_priv)) {
            *publen = 1 + 2 * n;
            return 0;
        }
    }
    return -1;
}

/* the shared secret with the peer's share: its length, or -1; the private
 * keys are wiped either way */
static int ecdhe(tls_conn *c, uint16_t group, const uint8_t *peer, size_t plen, uint8_t *shared)
{
    int rc;
    if (group == GRP_X25519)
        rc = plen != 32 || crypto_x25519(shared, c->x_priv, peer) ? -1 : 32;
    else
        rc = crypto_ec_ecdh(group == GRP_P256 ? CRYPTO_EC_P256 : CRYPTO_EC_P384, shared, c->p_priv, peer, plen)
             ? -1 : group == GRP_P256 ? 32 : 48;
    crypto_wipe(c->x_priv, sizeof c->x_priv);
    crypto_wipe(c->p_priv, sizeof c->p_priv);
    return rc;
}

static int build_client_hello(tls_conn *c, uint8_t *b, size_t cap, const uint8_t *sid, uint16_t group,
                              const uint8_t *cookie, size_t cookie_len)
{
    static const uint8_t groups[] = { 0, 6, 0x00, 0x1d, 0x00, 0x17, 0x00, 0x18 };
    static const uint8_t alpn[] = { 0, 9, 8, 'h', 't', 't', 'p', '/', '1', '.', '1' };
    static const uint8_t versions[] = { 4, 0x03, 0x04, 0x03, 0x03 };
    static const uint8_t formats[] = { 1, 0 };
    static const uint8_t reneg[] = { 0 };
    size_t k = 4, ext_start, hl = strlen(c->host), publen;
    uint8_t pub[97], tmp[2 + 2 * KARRAY_SIZE(SIGALGS)];
    if (cap < 300 + hl + cookie_len || make_share(c, group, pub, &publen))   /* 290 + host + cookie at most */
        return -1;
    b[0] = HS_CLIENT_HELLO;
    put_be16(b + k, V12); k += 2;
    memcpy(b + k, c->crand, 32); k += 32;
    b[k++] = 32;
    memcpy(b + k, sid, 32); k += 32;
    put_be16(b + k, (uint16_t)(2 * KARRAY_SIZE(SUITES))); k += 2;
    for (size_t i = 0; i < KARRAY_SIZE(SUITES); i++, k += 2)
        put_be16(b + k, SUITES[i].id);
    b[k++] = 1;
    b[k++] = 0;                                /* null compression */
    ext_start = k;
    k += 2;
    if (hl && !is_ip_literal(c->host)) {       /* no SNI for address literals (RFC 6066) */
        put_be16(b + k, EXT_SERVER_NAME);
        put_be16(b + k + 2, (uint16_t)(hl + 5));
        put_be16(b + k + 4, (uint16_t)(hl + 3));
        b[k + 6] = 0;
        put_be16(b + k + 7, (uint16_t)hl);
        memcpy(b + k + 9, c->host, hl);
        k += 9 + hl;
    }
    k = put_ext(b, k, EXT_SUPPORTED_GROUPS, groups, sizeof groups);
    k = put_ext(b, k, EXT_POINT_FORMATS, formats, sizeof formats);
    put_be16(tmp, (uint16_t)(2 * KARRAY_SIZE(SIGALGS)));
    for (size_t i = 0; i < KARRAY_SIZE(SIGALGS); i++)
        put_be16(tmp + 2 + 2 * i, SIGALGS[i]);
    k = put_ext(b, k, EXT_SIG_ALGS, tmp, sizeof tmp);
    k = put_ext(b, k, EXT_ALPN, alpn, sizeof alpn);
    k = put_ext(b, k, EXT_EMS, 0, 0);
    k = put_ext(b, k, EXT_SUPPORTED_VERSIONS, versions, sizeof versions);
    k = put_ext(b, k, EXT_RENEGOTIATION, reneg, sizeof reneg);
    if (cookie_len) {
        put_be16(b + k, EXT_COOKIE);
        put_be16(b + k + 2, (uint16_t)(cookie_len + 2));
        put_be16(b + k + 4, (uint16_t)cookie_len);
        memcpy(b + k + 6, cookie, cookie_len);
        k += 6 + cookie_len;
    }
    put_be16(b + k, EXT_KEY_SHARE);
    put_be16(b + k + 2, (uint16_t)(publen + 6));
    put_be16(b + k + 4, (uint16_t)(publen + 4));
    put_be16(b + k + 6, group);
    put_be16(b + k + 8, (uint16_t)publen);
    memcpy(b + k + 10, pub, publen);
    k += 10 + publen;
    put_be16(b + ext_start, (uint16_t)(k - ext_start - 2));
    put24(b + 1, (uint32_t)(k - 4));
    return (int)k;
}

/* ------------------------------------------------------- ServerHello */
struct sh_info {
    int hrr;
    uint16_t suite, version, group;
    const uint8_t *share;
    size_t share_len;
    const uint8_t *cookie;
    size_t cookie_len;
};

/* the ALPN extension body (ServerHello in 1.2, EncryptedExtensions in 1.3) */
static int check_alpn(tls_conn *c, const uint8_t *p, size_t l)
{
    if (l != 11 || get_be16(p) != 9 || p[2] != 8 || memcmp(p + 3, "http/1.1", 8))
        return fail(c, TLS_E_HANDSHAKE, AL_ILLEGAL);
    strlcpy(c->info.alpn, "http/1.1", sizeof c->info.alpn);
    return 0;
}

static int parse_server_hello(tls_conn *c, const uint8_t *b, size_t len, const uint8_t *sid, struct sh_info *s)
{
    size_t k, el, sl;
    uint64_t seen = 0;
    int rc;
    memset(s, 0, sizeof *s);
    if (len < 2 + 32 + 1 + 2 + 1)
        return fail(c, TLS_E_HANDSHAKE, AL_DECODE);
    if (get_be16(b) != V12)
        return fail(c, TLS_E_UNSUPPORTED, AL_PROTOCOL_VERSION);
    s->hrr = !memcmp(b + 2, HRR_RANDOM, 32);
    memcpy(c->srand, b + 2, 32);
    sl = b[34];
    if (sl > 32 || len < 35 + sl + 3)
        return fail(c, TLS_E_HANDSHAKE, AL_DECODE);
    k = 35 + sl;
    s->suite = get_be16(b + k);
    if (b[k + 2] != 0)
        return fail(c, TLS_E_HANDSHAKE, AL_ILLEGAL);
    k += 3;
    s->version = V12;                          /* without supported_versions */
    if (k < len) {
        if (len - k < 2 || (el = get_be16(b + k)) + k + 2 != len)
            return fail(c, TLS_E_HANDSHAKE, AL_DECODE);
        k += 2;
    }
    while (k < len) {
        uint16_t et, l;
        const uint8_t *p;
        if (len - k < 4)
            return fail(c, TLS_E_HANDSHAKE, AL_DECODE);
        et = get_be16(b + k);
        l = get_be16(b + k + 2);
        p = b + k + 4;
        k += 4;
        if (len - k < l)
            return fail(c, TLS_E_HANDSHAKE, AL_DECODE);
        k += l;
        if (et < 64) {
            if (seen & ((uint64_t)1 << et))
                return fail(c, TLS_E_HANDSHAKE, AL_ILLEGAL);     /* a duplicate extension */
            seen |= (uint64_t)1 << et;
        }
        if (et == EXT_SUPPORTED_VERSIONS) {
            if (l != 2)
                return fail(c, TLS_E_HANDSHAKE, AL_DECODE);
            s->version = get_be16(p);
        } else if (et == EXT_KEY_SHARE) {
            if (s->hrr) {
                if (l != 2)
                    return fail(c, TLS_E_HANDSHAKE, AL_DECODE);
                s->group = get_be16(p);
            } else {
                if (l < 4 || (size_t)get_be16(p + 2) + 4 != l)
                    return fail(c, TLS_E_HANDSHAKE, AL_DECODE);
                s->group = get_be16(p);
                s->share = p + 4;
                s->share_len = l - 4u;
            }
        } else if (et == EXT_COOKIE) {
            if (l < 3 || get_be16(p) + 2u != l)
                return fail(c, TLS_E_HANDSHAKE, AL_DECODE);
            s->cookie = p + 2;
            s->cookie_len = l - 2u;
        } else if (et == EXT_ALPN) {
            rc = check_alpn(c, p, l);
            if (rc)
                return rc;
        } else if (et == EXT_EMS) {
            if (l)
                return fail(c, TLS_E_HANDSHAKE, AL_DECODE);
            c->ems = 1;
        } else if (et == EXT_RENEGOTIATION) {
            if (l != 1 || p[0])
                return fail(c, TLS_E_HANDSHAKE, AL_HANDSHAKE);
        }
    }
    if (s->version == V13) {
        if (sl != 32 || memcmp(b + 35, sid, 32) || c->info.alpn[0] || c->ems || !s->suite ||
            (s->suite >> 8) != 0x13 || (!s->hrr && s->cookie))
            return fail(c, TLS_E_HANDSHAKE, AL_ILLEGAL);
    } else if (s->version == V12 && !s->hrr) {
        /* a 1.3 server that was pushed down to 1.2 says so in its random */
        if (!memcmp(c->srand + 24, "DOWNGRD\x01", 8) || s->share || s->cookie || (s->suite >> 8) == 0x13)
            return fail(c, TLS_E_HANDSHAKE, AL_ILLEGAL);
    } else {
        return fail(c, TLS_E_UNSUPPORTED, AL_PROTOCOL_VERSION);
    }
    for (size_t i = 0; i < KARRAY_SIZE(SUITES); i++)
        if (SUITES[i].id == s->suite)
            return 0;
    return fail(c, TLS_E_UNSUPPORTED, AL_ILLEGAL);
}

static void choose_suite(tls_conn *c, uint16_t id)
{
    for (size_t i = 0; i < KARRAY_SIZE(SUITES); i++)
        if (SUITES[i].id == id)
            c->suite = &SUITES[i];
    c->h = c->suite->sha384 ? &crypto_sha384_desc : &crypto_sha256_desc;
    c->chacha = c->suite->chacha;
}

static void derive(tls_conn *c, const uint8_t *secret, const char *label, const uint8_t *hash, uint8_t *out)
{
    crypto_hkdf_label(c->h, secret, label, hash, hash ? c->h->out_len : 0, out, c->h->out_len);
}

static void derive_empty(tls_conn *c, const uint8_t *secret, const char *label, uint8_t *out)
{
    uint8_t e[CRYPTO_HASH_MAX];
    crypto_hash(c->h, "", 0, e);
    derive(c, secret, label, e, out);
}

/* TLS 1.2 PRF (P_hash with the suite's hash): out = PRF(secret, label, s1 || s2) */
static void prf12(tls_conn *c, const uint8_t *secret, size_t slen, const char *label, const uint8_t *s1,
                  size_t l1, const uint8_t *s2, size_t l2, uint8_t *out, size_t olen)
{
    struct crypto_hmac m;
    uint8_t a[CRYPTO_HASH_MAX], t[CRYPTO_HASH_MAX];
    size_t hl = c->h->out_len, ll = strlen(label);
    crypto_hmac_init(&m, c->h, secret, slen);         /* A(1) */
    crypto_hmac_update(&m, label, ll);
    crypto_hmac_update(&m, s1, l1);
    crypto_hmac_update(&m, s2, l2);
    crypto_hmac_final(&m, a);
    while (olen) {
        size_t k = olen < hl ? olen : hl;
        crypto_hmac_init(&m, c->h, secret, slen);
        crypto_hmac_update(&m, a, hl);
        crypto_hmac_update(&m, label, ll);
        crypto_hmac_update(&m, s1, l1);
        crypto_hmac_update(&m, s2, l2);
        crypto_hmac_final(&m, t);
        memcpy(out, t, k);
        out += k;
        olen -= k;
        crypto_hmac(c->h, secret, slen, a, hl, a);    /* A(i+1) */
    }
    crypto_wipe(t, sizeof t);
    crypto_wipe(&m, sizeof m);
}

/* ------------------------------------------------------- verification */
struct verify_job {
    tls_conn *c;
    struct x509_cert *certs;
    int ncerts;
    const uint8_t *content;            /* what the handshake signature covers */
    size_t content_len;
    uint16_t scheme;
    const uint8_t *sig;
    size_t sig_len;
    int chain_rc, sig_rc;
};

static int verify_sig(const tls_conn *c, const struct x509_cert *leaf, uint16_t scheme, const uint8_t *content,
                      size_t clen, const uint8_t *sig, size_t slen)
{
    const struct crypto_hash *h;
    uint8_t hash[CRYPTO_HASH_MAX];
    int rsa_pad = CRYPTO_RSA_PSS;
    switch (scheme) {
    case 0x0401: rsa_pad = CRYPTO_RSA_PKCS1; /* fall through */
    case 0x0403: case 0x0804: h = &crypto_sha256_desc; break;
    case 0x0501: rsa_pad = CRYPTO_RSA_PKCS1; /* fall through */
    case 0x0503: case 0x0805: h = &crypto_sha384_desc; break;
    case 0x0601: rsa_pad = CRYPTO_RSA_PKCS1; /* fall through */
    case 0x0806: h = &crypto_sha512_desc; break;
    default: return TLS_E_UNSUPPORTED;
    }
    crypto_hash(h, content, clen, hash);
    if ((scheme & 0xff) == 0x03) {
        /* 1.3 ties the curve to the scheme; 1.2 only the hash */
        if (leaf->key_type != X509_KEY_EC ||
            (c->version == V13 && leaf->curve != (scheme == 0x0403 ? CRYPTO_EC_P256 : CRYPTO_EC_P384)))
            return TLS_E_CERT_BAD;
        return crypto_ecdsa_verify(leaf->curve, leaf->key, leaf->key_len, hash, h->out_len, sig, slen)
               ? TLS_E_CERT_BAD : 0;
    }
    if (leaf->key_type != X509_KEY_RSA)
        return TLS_E_CERT_BAD;
    return crypto_rsa_verify(leaf->key, leaf->key_len, leaf->exp, leaf->exp_len, rsa_pad, h, hash, sig, slen)
           ? TLS_E_CERT_BAD : 0;
}

static void verify_worker(void *arg)
{
    struct verify_job *j = (struct verify_job *)arg;
    tls_conn *c = j->c;
    j->chain_rc = 0;
    if (c->verify == TLS_VERIFY_PEER)
        j->chain_rc = x509_verify_chain(j->certs, j->ncerts, c->host[0] ? c->host : 0, c->now,
                                        &c->chain_depth, c->root_cn, sizeof c->root_cn);
    j->sig_rc = verify_sig(c, &j->certs[0], j->scheme, j->content, j->content_len, j->sig, j->sig_len);
}

static int cert_alert(int rc)
{
    switch (rc) {
    case TLS_E_CERT_DATE: return AL_CERT_EXPIRED;
    case TLS_E_CERT_UNTRUSTED: return AL_UNKNOWN_CA;
    case TLS_E_UNSUPPORTED: return AL_HANDSHAKE;
    }
    return AL_BAD_CERT;
}

/* a Certificate message body (1.3: with the context byte and per-entry
 * extensions) into certs[] */
static int parse_certs(tls_conn *c, const uint8_t *m, size_t len, struct x509_cert *certs, int *ncerts)
{
    size_t k = c->version == V13 ? 1 : 0, ext = c->version == V13 ? 2 : 0;
    *ncerts = 0;
    if (len < k + 3 || (k && m[0] != 0) || get24(m + k) + k + 3 != len)
        return fail(c, TLS_E_HANDSHAKE, AL_DECODE);
    k += 3;
    while (k < len) {
        uint32_t cl;
        size_t el = 0;
        if (len - k < 3 || (cl = get24(m + k)) == 0 || len - k - 3 < cl + ext)
            return fail(c, TLS_E_HANDSHAKE, AL_DECODE);
        if (ext) {
            el = get_be16(m + k + 3 + cl);
            if (len - k - 3 - cl - 2 < el)
                return fail(c, TLS_E_HANDSHAKE, AL_DECODE);
        }
        if (*ncerts < MAX_CERTS) {
            if (x509_parse(&certs[*ncerts], m + k + 3, cl)) {
                if (*ncerts == 0 || c->verify == TLS_VERIFY_PEER)
                    return fail(c, TLS_E_CERT_BAD, AL_BAD_CERT);
            } else {
                (*ncerts)++;
            }
        }
        k += 3 + cl + ext + el;
    }
    if (!*ncerts)
        return fail(c, TLS_E_CERT_BAD, AL_DECODE);
    return 0;
}

/* the chain and the handshake signature, on another CPU; fills info */
static int check_peer(tls_conn *c, struct x509_cert *certs, int ncerts, uint16_t scheme,
                      const uint8_t *content, size_t clen, const uint8_t *sig, size_t slen)
{
    struct verify_job j;
    int offered = 0;
    size_t n = c->version == V13 ? 5 : KARRAY_SIZE(SIGALGS);
    for (size_t i = 0; i < n; i++)
        if (SIGALGS[i] == scheme)
            offered = 1;
    if (!offered)
        return fail(c, TLS_E_UNSUPPORTED, AL_ILLEGAL);
    if (c->verify == TLS_VERIFY_PEER && x509_store_load() <= 0)
        return fail(c, TLS_E_CERT_UNTRUSTED, AL_UNKNOWN_CA);
    memset(&j, 0, sizeof j);
    j.c = c;
    j.certs = certs;
    j.ncerts = ncerts;
    j.content = content;
    j.content_len = clen;
    j.scheme = scheme;
    j.sig = sig;
    j.sig_len = slen;
    task_offload(verify_worker, &j);
    if (j.chain_rc)
        return fail(c, j.chain_rc, cert_alert(j.chain_rc));
    if (c->suite->auth && certs[0].key_type != c->suite->auth)
        return fail(c, TLS_E_UNSUPPORTED, AL_HANDSHAKE);
    if (j.sig_rc && c->verify == TLS_VERIFY_PEER)
        return fail(c, j.sig_rc == TLS_E_UNSUPPORTED ? TLS_E_UNSUPPORTED : TLS_E_CERT_BAD, AL_DECRYPT);
    c->sigalg = scheme;
    c->info.verified = c->verify == TLS_VERIFY_PEER;
    strlcpy(c->info.subject, certs[0].cn, sizeof c->info.subject);
    strlcpy(c->info.issuer, certs[0].issuer_cn, sizeof c->info.issuer);
    c->info.not_before = certs[0].not_before;
    c->info.not_after = certs[0].not_after;
    {
        size_t k = 0;
        for (int i = 0; i < ncerts && k + 2 < sizeof c->chain; i++) {
            k += (size_t)ksnprintf(c->chain + k, sizeof c->chain - k, "%s%s [%s %s]", i ? " < " : "",
                                   certs[i].cn[0] ? certs[i].cn : "?",
                                   certs[i].key_type == X509_KEY_RSA ? "RSA" :
                                   certs[i].curve == CRYPTO_EC_P256 ? "P-256" : "P-384",
                                   x509_sig_name(certs[i].sig_alg));
            if (k >= sizeof c->chain)
                k = sizeof c->chain - 1;
        }
    }
    return 0;
}

/* the Certificate message: a private copy (the reassembly buffer moves) */
static int read_certs(tls_conn *c, uint8_t **copy, struct x509_cert **certs, int *ncerts)
{
    uint8_t *msg;
    size_t len;
    int rc = hs_expect(c, HS_CERTIFICATE, &msg, &len);
    if (rc)
        return rc;
    *copy = (uint8_t *)kmalloc(len + 1);
    *certs = (struct x509_cert *)kcalloc(MAX_CERTS, sizeof **certs);
    if (!*copy || !*certs)
        return fail(c, -ENOMEM, AL_INTERNAL);
    memcpy(*copy, msg + 4, len);
    th_add(c, msg, 4 + len);
    return parse_certs(c, *copy, len, *certs, ncerts);
}

/* the empty Certificate a CertificateRequest gets (1.3: with its context) */
static int send_empty_cert(tls_conn *c, const uint8_t *ctx, size_t ctx_len)
{
    uint8_t cm[4 + 1 + 255 + 3];
    size_t k = 4;
    cm[0] = HS_CERTIFICATE;
    if (c->version == V13) {
        cm[k++] = (uint8_t)ctx_len;
        memcpy(cm + k, ctx, ctx_len);
        k += ctx_len;
    }
    put24(cm + k, 0);
    k += 3;
    put24(cm + 1, (uint32_t)(k - 4));
    return send_hs(c, cm, k);
}

/* ------------------------------------------------- TLS 1.3 after ServerHello */
static int hs13(tls_conn *c, const uint8_t *shared, size_t shared_len)
{
    uint8_t hash[CRYPTO_HASH_MAX], secret[CRYPTO_HASH_MAX], *msg, *certmsg = 0, cert_ctx[256];
    size_t len, hl = c->h->out_len, cert_ctx_len = 0;
    struct x509_cert *certs = 0;
    int rc, ncerts = 0, cert_req = 0;
    /* key schedule: early -> handshake secret */
    {
        uint8_t zero[CRYPTO_HASH_MAX], early[CRYPTO_HASH_MAX], d[CRYPTO_HASH_MAX];
        memset(zero, 0, sizeof zero);
        crypto_hkdf_extract(c->h, 0, 0, zero, hl, early);
        derive_empty(c, early, "derived", d);
        crypto_hkdf_extract(c->h, d, hl, shared, shared_len, secret);       /* handshake secret */
        th_value(c, hash);
        derive(c, secret, "c hs traffic", hash, c->c_secret);
        derive(c, secret, "s hs traffic", hash, c->s_secret);
        derive_empty(c, secret, "derived", d);
        crypto_hkdf_extract(c->h, d, hl, zero, hl, secret);                 /* master secret */
        crypto_wipe(early, sizeof early);
    }
    if (c->hs_len != c->hs_used)               /* no message may span the key change */
        return fail(c, TLS_E_HANDSHAKE, AL_UNEXPECTED);
    set_keys(c, &c->rd, c->s_secret);
    set_keys(c, &c->wr, c->c_secret);

    /* EncryptedExtensions */
    rc = hs_expect(c, HS_ENCRYPTED_EXTENSIONS, &msg, &len);
    if (rc)
        goto out;
    if (len < 2 || get_be16(msg + 4) + 2u != len) {
        rc = fail(c, TLS_E_HANDSHAKE, AL_DECODE);
        goto out;
    }
    for (size_t k = 6; k < 4 + len;) {
        uint16_t et, l;
        if (4 + len - k < 4 || 4 + len - k - 4 < (l = get_be16(msg + k + 2))) {
            rc = fail(c, TLS_E_HANDSHAKE, AL_DECODE);
            goto out;
        }
        et = get_be16(msg + k);
        if (et == EXT_ALPN)
            rc = check_alpn(c, msg + k + 4, l);
        else if (et == EXT_KEY_SHARE || et == EXT_SUPPORTED_VERSIONS || et == EXT_EMS)
            rc = fail(c, TLS_E_HANDSHAKE, AL_ILLEGAL);
        if (rc)
            goto out;
        k += 4 + l;
    }
    th_add(c, msg, 4 + len);

    /* CertificateRequest? */
    rc = hs_next(c, &msg, &len);
    if (rc)
        goto out;
    if (msg[0] == HS_CERTIFICATE_REQUEST) {
        if (len < 1 || msg[4] + 1u > len) {
            rc = fail(c, TLS_E_HANDSHAKE, AL_DECODE);
            goto out;
        }
        cert_ctx_len = msg[4];
        memcpy(cert_ctx, msg + 5, cert_ctx_len);
        cert_req = 1;
        th_add(c, msg, 4 + len);
    } else {
        c->hs_used = 0;                        /* not consumed: read it again below */
    }
    rc = read_certs(c, &certmsg, &certs, &ncerts);
    if (rc)
        goto out;
    /* CertificateVerify */
    th_value(c, hash);
    rc = hs_expect(c, HS_CERTIFICATE_VERIFY, &msg, &len);
    if (rc)
        goto out;
    if (len < 4 || get_be16(msg + 6) + 4u != len) {
        rc = fail(c, TLS_E_HANDSHAKE, AL_DECODE);
        goto out;
    }
    {
        uint8_t content[64 + 34 + CRYPTO_HASH_MAX];
        memset(content, 0x20, 64);
        memcpy(content + 64, "TLS 1.3, server CertificateVerify", 34);   /* with its NUL */
        memcpy(content + 98, hash, hl);
        rc = check_peer(c, certs, ncerts, get_be16(msg + 4), content, 98 + hl, msg + 8, len - 4);
        if (rc)
            goto out;
    }
    th_add(c, msg, 4 + len);

    /* Finished */
    th_value(c, hash);
    rc = hs_expect(c, HS_FINISHED, &msg, &len);
    if (rc)
        goto out;
    if (len != hl) {
        rc = fail(c, TLS_E_HANDSHAKE, AL_DECODE);
        goto out;
    }
    {
        uint8_t fk[CRYPTO_HASH_MAX], vd[CRYPTO_HASH_MAX];
        crypto_hkdf_label(c->h, c->s_secret, "finished", 0, 0, fk, hl);
        crypto_hmac(c->h, fk, hl, hash, hl, vd);
        if (crypto_memneq(vd, msg + 4, hl)) {
            rc = fail(c, TLS_E_HANDSHAKE, AL_DECRYPT);
            goto out;
        }
    }
    th_add(c, msg, 4 + len);
    if (c->hs_len != c->hs_used) {
        rc = fail(c, TLS_E_HANDSHAKE, AL_UNEXPECTED);
        goto out;
    }
    /* application secrets from the transcript through the server Finished */
    th_value(c, hash);
    {
        uint8_t c_ap[CRYPTO_HASH_MAX], s_ap[CRYPTO_HASH_MAX], fk[CRYPTO_HASH_MAX], fin[4 + CRYPTO_HASH_MAX];
        static const uint8_t ccs[1] = { 1 };
        derive(c, secret, "c ap traffic", hash, c_ap);
        derive(c, secret, "s ap traffic", hash, s_ap);
        /* compatibility CCS, then (empty Certificate,) Finished under the handshake key */
        c->wr.on = 0;
        rc = send_record(c, CT_CCS, ccs, 1);
        c->wr.on = 1;
        if (!rc && cert_req)
            rc = send_empty_cert(c, cert_ctx, cert_ctx_len);
        if (!rc) {
            th_value(c, hash);
            crypto_hkdf_label(c->h, c->c_secret, "finished", 0, 0, fk, hl);
            fin[0] = HS_FINISHED;
            put24(fin + 1, (uint32_t)hl);
            crypto_hmac(c->h, fk, hl, hash, hl, fin + 4);
            rc = send_hs(c, fin, 4 + hl);
        }
        if (rc) {
            rc = fail(c, rc, -1);
            goto out;
        }
        memcpy(c->c_secret, c_ap, hl);
        memcpy(c->s_secret, s_ap, hl);
        set_keys(c, &c->rd, c->s_secret);
        set_keys(c, &c->wr, c->c_secret);
        crypto_wipe(c_ap, sizeof c_ap);
        crypto_wipe(s_ap, sizeof s_ap);
    }
    rc = 0;
out:
    crypto_wipe(secret, sizeof secret);
    kmfree(certs);
    kmfree(certmsg);
    return rc;
}

/* ------------------------------------------------- TLS 1.2 after ServerHello */
static int hs12(tls_conn *c)
{
    uint8_t *msg, *certmsg = 0, *ske = 0, pub[97], pms[48], master[48], hash[CRYPTO_HASH_MAX];
    uint8_t kb[2 * 32 + 2 * 12], m[4 + 98];
    size_t len, hl = c->h->out_len, publen, pl, kl = c->suite->key, ivl = c->chacha ? 12 : 4;
    struct x509_cert *certs = 0;
    int rc, ncerts = 0, cert_req = 0, pms_len = 0;
    uint16_t group;

    rc = read_certs(c, &certmsg, &certs, &ncerts);
    if (rc)
        goto out;
    /* ServerKeyExchange: named curve, point, signature */
    rc = hs_expect(c, HS_SERVER_KEY_EXCHANGE, &msg, &len);
    if (rc)
        goto out;
    if (len < 4 || msg[4] != 3 || len < 4u + msg[7] + 4) {
        rc = fail(c, TLS_E_HANDSHAKE, AL_DECODE);
        goto out;
    }
    group = get_be16(msg + 5);
    pl = msg[7];
    if (!((group == GRP_X25519 && pl == 32) || (group == GRP_P256 && pl == 65) || (group == GRP_P384 && pl == 97))) {
        rc = fail(c, TLS_E_UNSUPPORTED, AL_ILLEGAL);
        goto out;
    }
    if (get_be16(msg + 10 + pl) + 8u + pl != len) {
        rc = fail(c, TLS_E_HANDSHAKE, AL_DECODE);
        goto out;
    }
    ske = (uint8_t *)kmalloc(64 + len);
    if (!ske) {
        rc = fail(c, -ENOMEM, AL_INTERNAL);
        goto out;
    }
    memcpy(ske, c->crand, 32);
    memcpy(ske + 32, c->srand, 32);
    memcpy(ske + 64, msg + 4, len);            /* params at 64, then scheme and signature */
    th_add(c, msg, 4 + len);
    rc = check_peer(c, certs, ncerts, get_be16(ske + 68 + pl), ske, 68 + pl, ske + 72 + pl, len - 8 - pl);
    if (rc)
        goto out;
    c->group = group;
    rc = make_share(c, group, pub, &publen);
    pms_len = ecdhe(c, group, ske + 68, pl, pms);
    if (rc || pms_len < 0) {
        rc = fail(c, TLS_E_HANDSHAKE, AL_ILLEGAL);
        goto out;
    }
    /* CertificateRequest?  ServerHelloDone */
    rc = hs_next(c, &msg, &len);
    if (!rc && msg[0] == HS_CERTIFICATE_REQUEST) {
        cert_req = 1;
        th_add(c, msg, 4 + len);
        rc = hs_next(c, &msg, &len);
    }
    if (rc)
        goto out;
    if (msg[0] != HS_SERVER_HELLO_DONE || len || c->hs_len != c->hs_used) {
        rc = fail(c, TLS_E_HANDSHAKE, msg[0] != HS_SERVER_HELLO_DONE ? AL_UNEXPECTED : AL_DECODE);
        goto out;
    }
    th_add(c, msg, 4);
    /* the client's flight: (Certificate,) ClientKeyExchange, CCS, Finished */
    rc = cert_req ? send_empty_cert(c, 0, 0) : 0;
    m[0] = HS_CLIENT_KEY_EXCHANGE;
    put24(m + 1, (uint32_t)(publen + 1));
    m[4] = (uint8_t)publen;
    memcpy(m + 5, pub, publen);
    if (!rc)
        rc = send_hs(c, m, 5 + publen);
    if (c->ems) {
        th_value(c, hash);                     /* the session hash, through ClientKeyExchange */
        prf12(c, pms, (size_t)pms_len, "extended master secret", hash, hl, 0, 0, master, 48);
    } else {
        prf12(c, pms, (size_t)pms_len, "master secret", c->crand, 32, c->srand, 32, master, 48);
    }
    prf12(c, master, 48, "key expansion", c->srand, 32, c->crand, 32, kb, 2 * kl + 2 * ivl);
    dir_keys(c, &c->wr, kb, kb + 2 * kl, ivl, 0);
    dir_keys(c, &c->rd, kb + kl, kb + 2 * kl + ivl, ivl, 0);
    if (!rc) {
        static const uint8_t ccs[1] = { 1 };
        rc = send_record(c, CT_CCS, ccs, 1);
    }
    c->wr.on = 1;
    th_value(c, hash);
    m[0] = HS_FINISHED;
    put24(m + 1, 12);
    prf12(c, master, 48, "client finished", hash, hl, 0, 0, m + 4, 12);
    if (!rc)
        rc = send_hs(c, m, 16);
    if (rc) {
        rc = fail(c, rc, -1);
        goto out;
    }
    /* the server's CCS (hs_next turns the read keys on) and Finished */
    th_value(c, hash);
    prf12(c, master, 48, "server finished", hash, hl, 0, 0, m, 12);
    c->ccs12 = 1;
    rc = hs_expect(c, HS_FINISHED, &msg, &len);
    if (rc)
        goto out;
    if (!c->rd.on || len != 12 || crypto_memneq(m, msg + 4, 12) || c->hs_len != c->hs_used) {
        rc = fail(c, TLS_E_HANDSHAKE, !c->rd.on ? AL_UNEXPECTED : AL_DECRYPT);
        goto out;
    }
    rc = 0;
out:
    crypto_wipe(pms, sizeof pms);
    crypto_wipe(master, sizeof master);
    crypto_wipe(kb, sizeof kb);
    kmfree(ske);
    kmfree(certs);
    kmfree(certmsg);
    return rc;
}

/* -------------------------------------------------------- the handshake */
static int handshake(tls_conn *c)
{
    uint8_t sid[32], chbuf[1024], shared[48], *msg;
    size_t len;
    struct sh_info sh;
    int n, rc, hrr_done = 0;
    uint16_t group = GRP_X25519;

    tls_random(c, c->crand, 32);
    tls_random(c, sid, 32);
    tls_random(c, c->x_priv, 32);
    n = build_client_hello(c, chbuf, sizeof chbuf, sid, group, 0, 0);
    if (n < 0)
        return fail(c, -EINVAL, -1);
    rc = send_hs(c, chbuf, (size_t)n);
    if (rc)
        return fail(c, rc, -1);
again:
    rc = hs_expect(c, HS_SERVER_HELLO, &msg, &len);
    if (rc)
        return rc;
    rc = parse_server_hello(c, msg + 4, len, sid, &sh);
    if (rc)
        return rc;
    if (sh.hrr) {
        uint8_t h1[CRYPTO_HASH_MAX], mh[4] = { HS_MESSAGE_HASH, 0, 0, 0 };
        /* a retry must change something: a new group we offered, or a cookie */
        if (hrr_done || (!sh.group && !sh.cookie_len) ||
            (sh.group && (!group_ok(sh.group) || sh.group == group)))
            return fail(c, TLS_E_UNSUPPORTED, AL_ILLEGAL);
        hrr_done = 1;
        choose_suite(c, sh.suite);
        /* transcript = message_hash(Hash(CH1)) || HRR || ... */
        crypto_hash(c->h, c->ch, c->ch_len, h1);
        c->h->init(&c->th);
        c->th_on = 1;
        mh[3] = (uint8_t)c->h->out_len;
        c->h->update(&c->th, mh, 4);
        c->h->update(&c->th, h1, c->h->out_len);
        th_add(c, msg, 4 + len);
        if (sh.group)
            group = sh.group;
        n = build_client_hello(c, chbuf, sizeof chbuf, sid, group, sh.cookie, sh.cookie_len);
        if (n < 0)
            return fail(c, TLS_E_UNSUPPORTED, AL_INTERNAL);
        rc = send_hs(c, chbuf, (size_t)n);
        if (rc)
            return fail(c, rc, -1);
        goto again;
    }
    if (hrr_done && (sh.suite != c->suite->id || sh.version != V13))
        return fail(c, TLS_E_HANDSHAKE, AL_ILLEGAL);
    c->version = sh.version;
    if (!hrr_done) {
        choose_suite(c, sh.suite);
        c->h->init(&c->th);
        c->th_on = 1;
        c->h->update(&c->th, c->ch, c->ch_len);
    }
    kmfree(c->ch);
    c->ch = 0;
    th_add(c, msg, 4 + len);
    if (c->version == V12)
        return hs12(c);
    if (sh.group != group || !sh.share)
        return fail(c, TLS_E_HANDSHAKE, AL_ILLEGAL);
    c->group = group;
    n = ecdhe(c, group, sh.share, sh.share_len, shared);
    if (n < 0)
        return fail(c, TLS_E_HANDSHAKE, AL_ILLEGAL);
    rc = hs13(c, shared, (size_t)n);
    crypto_wipe(shared, sizeof shared);
    return rc;
}

static void conn_free(tls_conn *c)
{
    if (!c)
        return;
    kmfree(c->rx);
    kmfree(c->hs);
    kmfree(c->tx);
    kmfree(c->ch);
    crypto_wipe(c, sizeof *c);
    kmfree(c);
}

static const char *sigalg_name(uint16_t s)
{
    switch (s) {
    case 0x0403: return "ecdsa_secp256r1_sha256";
    case 0x0503: return "ecdsa_secp384r1_sha384";
    case 0x0804: return "rsa_pss_rsae_sha256";
    case 0x0805: return "rsa_pss_rsae_sha384";
    case 0x0806: return "rsa_pss_rsae_sha512";
    case 0x0401: return "rsa_pkcs1_sha256";
    case 0x0501: return "rsa_pkcs1_sha384";
    case 0x0601: return "rsa_pkcs1_sha512";
    }
    return "none";
}

tls_conn *tls_connect_ex(net_sock s, const char *host_name, int verify, uint32_t timeout_ms,
                         const struct tls_opts *o, int *err)
{
    tls_conn *c;
    int rc;
    if (err)
        *err = 0;
    if ((!host_name || !host_name[0]) && verify != TLS_VERIFY_NONE) {
        if (err)
            *err = -EINVAL;
        return 0;
    }
    if (task_in_main() && !(o && o->io)) {
        if (err)
            *err = -EAGAIN;
        return 0;
    }
    c = (tls_conn *)kzalloc(sizeof *c);
    if (!c || !(c->rx = (uint8_t *)kmalloc(RX_CAP)) || !(c->tx = (uint8_t *)kmalloc(REC_CIPHER + 8)) ||
        !(c->hs = (uint8_t *)kmalloc(8192))) {
        conn_free(c);
        if (err)
            *err = -ENOMEM;
        return 0;
    }
    c->hs_cap = 8192;
    c->sock = s;
    if (o && o->io) {
        c->io = *o->io;
    } else {
        c->io.ctx = (void *)(intptr_t)s;
        c->io.send = net_io_send;
        c->io.recv = net_io_recv;
    }
    c->drbg = o ? o->drbg : 0;
    c->now = o && o->now ? o->now : clock_time();
    c->quiet = o ? o->quiet : 0;
    c->verify = verify;
    if (host_name)
        strlcpy(c->host, host_name, sizeof c->host);
    if (verify == TLS_VERIFY_NONE && !c->quiet)
        klog(KLOG_WARN, "tls: WARNING verification off for %s", c->host[0] ? c->host : "(no name)");
    c->deadline = timeout_ms ? clock_ms() + timeout_ms : 0;
    rc = handshake(c);
    c->deadline = 0;
    if (rc) {
        if (!c->quiet)
            klog(KLOG_INFO, "tls: %s failed: %s", c->host[0] ? c->host : "(no name)", tls_strerror(rc));
        if (err)
            *err = rc;
        conn_free(c);
        return 0;
    }
    c->state = 1;
    c->hs_len = c->hs_used = 0;
    c->info.version = c->version;
    strlcpy(c->info.cipher, c->suite->name, sizeof c->info.cipher);
    strlcpy(c->info.group, c->group == GRP_X25519 ? "x25519" : c->group == GRP_P256 ? "secp256r1" : "secp384r1",
            sizeof c->info.group);
    strlcpy(c->info.sigalg, sigalg_name(c->sigalg), sizeof c->info.sigalg);
    if (!c->quiet)
        klog(KLOG_INFO, "tls: %s TLS1.%c %s %s cert %s %s", c->host[0] ? c->host : "(no name)",
             c->version == V13 ? '3' : '2', c->info.cipher, c->info.group,
             c->info.subject[0] ? c->info.subject : "(no CN)", c->info.verified ? "ok" : "UNVERIFIED");
    return c;
}

tls_conn *tls_connect(net_sock s, const char *host_name, int verify, uint32_t timeout_ms, int *err)
{
    return tls_connect_ex(s, host_name, verify, timeout_ms, 0, err);
}

ssize_t tls_write(tls_conn *c, const void *buf, size_t n)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t left = n;
    if (!c)
        return TLS_E_CLOSED;
    if (c->state == 3)
        return c->err;
    if (c->state != 1)
        return TLS_E_CLOSED;
    while (left) {
        size_t k = left < REC_PLAIN ? left : REC_PLAIN;
        int rc = send_record(c, CT_APP, p, k);
        if (rc)
            return fail(c, rc, -1);
        p += k;
        left -= k;
    }
    return (ssize_t)n;
}

/* post-handshake messages: NewSessionTicket (ignored), KeyUpdate (1.3);
 * HelloRequest (1.2: ignored, no renegotiation) */
static int post_handshake(tls_conn *c, const uint8_t *p, size_t l)
{
    int rc = hs_append(c, p, l);
    if (rc)
        return rc;
    while (c->hs_len >= 4) {
        uint32_t ml = get24(c->hs + 1);
        size_t hl = c->h->out_len;
        int t = c->hs[0];
        if (ml > HS_MAX)
            return fail(c, TLS_E_HANDSHAKE, AL_OVERFLOW);
        if (c->hs_len < 4 + ml)
            break;
        if (c->version == V13 && t == HS_KEY_UPDATE) {
            uint8_t ns[CRYPTO_HASH_MAX];
            if (ml != 1 || c->hs[4] > 1)
                return fail(c, TLS_E_HANDSHAKE, AL_DECODE);
            crypto_hkdf_label(c->h, c->s_secret, "traffic upd", 0, 0, ns, hl);
            memcpy(c->s_secret, ns, hl);
            set_keys(c, &c->rd, c->s_secret);
            if (c->hs[4] == 1) {               /* update_requested: answer, then rekey our side */
                uint8_t ku[5] = { HS_KEY_UPDATE, 0, 0, 1, 0 };
                rc = send_record(c, CT_HS, ku, 5);
                if (rc)
                    return fail(c, rc, -1);
                crypto_hkdf_label(c->h, c->c_secret, "traffic upd", 0, 0, ns, hl);
                memcpy(c->c_secret, ns, hl);
                set_keys(c, &c->wr, c->c_secret);
            }
            crypto_wipe(ns, sizeof ns);
        } else if (t != (c->version == V13 ? HS_NEW_SESSION_TICKET : HS_HELLO_REQUEST)) {
            return fail(c, TLS_E_HANDSHAKE, AL_UNEXPECTED);
        }
        memmove(c->hs, c->hs + 4 + ml, c->hs_len - 4 - ml);
        c->hs_len -= 4 + ml;
    }
    return 0;
}

ssize_t tls_read(tls_conn *c, void *buf, size_t n, uint32_t timeout_ms)
{
    if (!c)
        return TLS_E_CLOSED;
    if (c->state == 3)
        return c->err;
    c->deadline = timeout_ms ? clock_ms() + timeout_ms : 0;
    while (!c->app_len) {
        int type, rc;
        uint8_t *p;
        size_t l;
        if (c->state == 2)
            return 0;
        rc = read_record(c, &type, &p, &l);
        if (rc)
            return rc;
        if (c->state == 2)
            return 0;
        if (type == CT_APP) {
            c->app = p;
            c->app_len = l;
        } else if (type == CT_HS) {
            rc = post_handshake(c, p, l);
            if (rc)
                return rc;
        } else if (type == CT_ALERT) {
            rc = on_alert(c, p, l);
            if (rc <= 0)
                return rc;
        } else {
            return fail(c, TLS_E_HANDSHAKE, AL_UNEXPECTED);
        }
    }
    {
        size_t k = n < c->app_len ? n : c->app_len;
        memcpy(buf, c->app, k);
        c->app += k;
        c->app_len -= k;
        return (ssize_t)k;
    }
}

int tls_close(tls_conn *c)
{
    if (!c)
        return 0;
    if (c->state == 1 || c->state == 2)
        send_alert(c, AL_CLOSE_NOTIFY);
    conn_free(c);
    return 0;
}

int tls_get_info(tls_conn *c, struct tls_info *out)
{
    if (!c || !out)
        return -EINVAL;
    *out = c->info;
    return 0;
}

int tls_chain_info(tls_conn *c, int *depth, char *root, size_t cap, char *chain, size_t chain_cap)
{
    if (!c)
        return -EINVAL;
    if (depth)
        *depth = c->chain_depth;
    if (root)
        strlcpy(root, c->root_cn, cap);
    if (chain)
        strlcpy(chain, c->chain, chain_cap);
    return 0;
}

#ifndef DV_RING3       /* dv-browser's copy has no self-tests */
int tls_init(void)
{
    int rc = rng_init();
    return rc;
}
#endif
