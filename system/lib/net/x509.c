/* x509.c -- X.509 certificates for TLS (RFC 5280 subset): parsing, the
 * signature check, host-name matching, chain building to the CA store, and
 * the store itself (PEM, loaded on first use from X509_CA_PATH).
 *
 * Chain building: from the leaf upwards, at each step first look for a root
 * in the store whose subject is the current issuer and whose key verifies
 * the signature; else take an unused certificate from the server's list
 * with that subject (the list may be out of order).  Names compare as exact
 * DER bytes.  Dates allow one day of slack (a wrong RTC before NTP).
 */
#include "x509.h"
#include "debug.h"
#include "vfs.h"
#include "task.h"

static const uint8_t OID_RSA[] = { 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x01 };
static const uint8_t OID_RSA_SHA256[] = { 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x0b };
static const uint8_t OID_RSA_SHA384[] = { 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x0c };
static const uint8_t OID_RSA_SHA512[] = { 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x0d };
static const uint8_t OID_RSA_PSS[] = { 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x0a };
static const uint8_t OID_EC[] = { 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02, 0x01 };
static const uint8_t OID_P256[] = { 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x03, 0x01, 0x07 };
static const uint8_t OID_P384[] = { 0x2b, 0x81, 0x04, 0x00, 0x22 };
static const uint8_t OID_ECDSA_SHA256[] = { 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x04, 0x03, 0x02 };
static const uint8_t OID_ECDSA_SHA384[] = { 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x04, 0x03, 0x03 };
static const uint8_t OID_ECDSA_SHA512[] = { 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x04, 0x03, 0x04 };
static const uint8_t OID_SHA256[] = { 0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x01 };
static const uint8_t OID_SHA384[] = { 0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x02 };
static const uint8_t OID_SHA512[] = { 0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x03 };
static const uint8_t OID_CN[] = { 0x55, 0x04, 0x03 };
static const uint8_t OID_SAN[] = { 0x55, 0x1d, 0x11 };
static const uint8_t OID_BC[] = { 0x55, 0x1d, 0x13 };
static const uint8_t OID_KU[] = { 0x55, 0x1d, 0x0f };
static const uint8_t OID_EKU[] = { 0x55, 0x1d, 0x25 };
static const uint8_t OID_SERVER_AUTH[] = { 0x2b, 0x06, 0x01, 0x05, 0x05, 0x07, 0x03, 0x01 };
static const uint8_t OID_ANY_EKU[] = { 0x55, 0x1d, 0x25, 0x00 };

#define OID_IS(o, v) asn1_oid_is(o, v, sizeof v)

const char *x509_sig_name(int sig_alg)
{
    static const char *const names[] = { "unsupported", "sha256WithRSAEncryption", "sha384WithRSAEncryption",
        "sha512WithRSAEncryption", "rsassaPss", "ecdsa-with-SHA256", "ecdsa-with-SHA384", "ecdsa-with-SHA512" };
    return sig_alg >= 0 && sig_alg <= 7 ? names[sig_alg] : names[0];
}

static const struct crypto_hash *hash_oid(const struct asn1 *oid)
{
    if (OID_IS(oid, OID_SHA256)) return &crypto_sha256_desc;
    if (OID_IS(oid, OID_SHA384)) return &crypto_sha384_desc;
    if (OID_IS(oid, OID_SHA512)) return &crypto_sha512_desc;
    return 0;
}

/* AlgorithmIdentifier of a signature -> sig_alg (0 unsupported), hash */
static int parse_sigalg(struct asn1 *a, int *alg, const struct crypto_hash **h)
{
    struct asn1 ai, oid;
    if (asn1_next(a, ASN1_SEQUENCE, &ai, 0, 0, 0) || asn1_next(&ai, ASN1_OID, &oid, 0, 0, 0))
        return -1;
    *alg = 0;
    *h = 0;
    if (OID_IS(&oid, OID_RSA_SHA256)) { *alg = X509_SIG_RSA_SHA256; *h = &crypto_sha256_desc; }
    else if (OID_IS(&oid, OID_RSA_SHA384)) { *alg = X509_SIG_RSA_SHA384; *h = &crypto_sha384_desc; }
    else if (OID_IS(&oid, OID_RSA_SHA512)) { *alg = X509_SIG_RSA_SHA512; *h = &crypto_sha512_desc; }
    else if (OID_IS(&oid, OID_ECDSA_SHA256)) { *alg = X509_SIG_ECDSA_SHA256; *h = &crypto_sha256_desc; }
    else if (OID_IS(&oid, OID_ECDSA_SHA384)) { *alg = X509_SIG_ECDSA_SHA384; *h = &crypto_sha384_desc; }
    else if (OID_IS(&oid, OID_ECDSA_SHA512)) { *alg = X509_SIG_ECDSA_SHA512; *h = &crypto_sha512_desc; }
    else if (OID_IS(&oid, OID_RSA_PSS)) {
        /* RSASSA-PSS-params: [0] hashAlgorithm (default SHA-1: unsupported) */
        struct asn1 prm, h0, hai, hoid;
        if (!asn1_next(&ai, ASN1_SEQUENCE, &prm, 0, 0, 0) &&
            !asn1_next(&prm, ASN1_CTX(0), &h0, 0, 0, 0) &&
            !asn1_next(&h0, ASN1_SEQUENCE, &hai, 0, 0, 0) &&
            !asn1_next(&hai, ASN1_OID, &hoid, 0, 0, 0) && (*h = hash_oid(&hoid)) != 0)
            *alg = X509_SIG_RSA_PSS;
    }
    return 0;
}

static void copy_string(char *dst, size_t cap, int tag, const struct asn1 *v)
{
    size_t k = 0;
    const uint8_t *p = v->p;
    int step = tag == ASN1_BMP ? 2 : 1;
    if (tag == ASN1_BMP)
        p++;                                   /* the low byte of each UCS-2 unit */
    for (; p < v->end && k + 1 < cap; p += step)
        dst[k++] = (*p >= 0x20 && *p != 0x7f) ? (char)*p : '?';
    dst[k] = 0;
}

/* the first commonName of a Name */
static void name_cn(const uint8_t *name, size_t len, char *dst, size_t cap)
{
    struct asn1 a, seq, rdn, atv, oid, val;
    int tag;
    dst[0] = 0;
    asn1_init(&a, name, len);
    if (asn1_next(&a, ASN1_SEQUENCE, &seq, 0, 0, 0))
        return;
    while (asn1_left(&seq)) {
        if (asn1_next(&seq, ASN1_SET, &rdn, 0, 0, 0))
            return;
        while (asn1_left(&rdn)) {
            if (asn1_next(&rdn, ASN1_SEQUENCE, &atv, 0, 0, 0) || asn1_next(&atv, ASN1_OID, &oid, 0, 0, 0) ||
                asn1_next(&atv, -1, &val, &tag, 0, 0))
                return;
            if (OID_IS(&oid, OID_CN)) {
                copy_string(dst, cap, tag, &val);
                return;
            }
        }
    }
}

static int parse_extensions(struct x509_cert *c, struct asn1 *exts)
{
    struct asn1 list, ext, oid, val;
    if (asn1_next(exts, ASN1_SEQUENCE, &list, 0, 0, 0))
        return -1;
    while (asn1_left(&list)) {
        if (asn1_next(&list, ASN1_SEQUENCE, &ext, 0, 0, 0) || asn1_next(&ext, ASN1_OID, &oid, 0, 0, 0))
            return -1;
        if (asn1_skip_if(&ext, ASN1_BOOLEAN) < 0 || asn1_next(&ext, ASN1_OCTETS, &val, 0, 0, 0))
            return -1;
        if (OID_IS(&oid, OID_SAN)) {
            struct asn1 gn;
            if (asn1_next(&val, ASN1_SEQUENCE, &gn, 0, 0, 0))
                return -1;
            c->san = gn.p;
            c->san_len = (size_t)(gn.end - gn.p);
        } else if (OID_IS(&oid, OID_BC)) {
            struct asn1 bc, b, n;
            if (asn1_next(&val, ASN1_SEQUENCE, &bc, 0, 0, 0))
                return -1;
            c->has_bc = 1;
            if (asn1_peek(&bc) == ASN1_BOOLEAN) {
                if (asn1_next(&bc, ASN1_BOOLEAN, &b, 0, 0, 0) || b.end - b.p != 1)
                    return -1;
                c->is_ca = b.p[0] != 0;
            }
            if (asn1_peek(&bc) == ASN1_INTEGER) {
                if (asn1_next(&bc, ASN1_INTEGER, &n, 0, 0, 0) || n.end - n.p < 1 || n.end - n.p > 2)
                    return -1;
                c->pathlen = n.end - n.p == 1 ? n.p[0] : (n.p[0] << 8 | n.p[1]);
            }
        } else if (OID_IS(&oid, OID_KU)) {
            struct asn1 bits;
            if (asn1_next(&val, ASN1_BITSTRING, &bits, 0, 0, 0) || bits.end - bits.p < 1)
                return -1;
            c->key_usage = bits.end - bits.p >= 2 ? bits.p[1] : 0;
        } else if (OID_IS(&oid, OID_EKU)) {
            struct asn1 seq, p;
            if (asn1_next(&val, ASN1_SEQUENCE, &seq, 0, 0, 0))
                return -1;
            c->eku = 0;
            while (asn1_left(&seq)) {
                if (asn1_next(&seq, ASN1_OID, &p, 0, 0, 0))
                    return -1;
                if (OID_IS(&p, OID_SERVER_AUTH) || OID_IS(&p, OID_ANY_EKU))
                    c->eku = 1;
            }
        }
    }
    return 0;
}

int x509_parse(struct x509_cert *c, const uint8_t *der, size_t len)
{
    struct asn1 a, cert, tbs, v, t, spki, alg, oid, bits, sigv;
    int tag, outer_alg;
    const struct crypto_hash *outer_hash;
    memset(c, 0, sizeof *c);
    c->pathlen = -1;
    c->key_usage = -1;
    c->eku = -1;
    asn1_init(&a, der, len);
    if (asn1_next(&a, ASN1_SEQUENCE, &cert, 0, &c->der, &c->der_len) || asn1_left(&a))
        return TLS_E_CERT_BAD;
    if (asn1_next(&cert, ASN1_SEQUENCE, &tbs, 0, &c->tbs, &c->tbs_len))
        return TLS_E_CERT_BAD;
    if (asn1_peek(&tbs) == ASN1_CTX(0) && asn1_next(&tbs, ASN1_CTX(0), &v, 0, 0, 0))
        return TLS_E_CERT_BAD;
    if (asn1_next(&tbs, ASN1_INTEGER, 0, 0, 0, 0) ||          /* serial */
        parse_sigalg(&tbs, &c->sig_alg, &c->sig_hash) ||
        asn1_next(&tbs, ASN1_SEQUENCE, 0, 0, &c->issuer, &c->issuer_len) ||
        asn1_next(&tbs, ASN1_SEQUENCE, &v, 0, 0, 0))            /* validity */
        return TLS_E_CERT_BAD;
    if (asn1_next(&v, -1, &t, &tag, 0, 0) || asn1_time(&t, tag, &c->not_before) ||
        asn1_next(&v, -1, &t, &tag, 0, 0) || asn1_time(&t, tag, &c->not_after))
        return TLS_E_CERT_BAD;
    if (asn1_next(&tbs, ASN1_SEQUENCE, 0, 0, &c->subject, &c->subject_len) ||
        asn1_next(&tbs, ASN1_SEQUENCE, &spki, 0, 0, 0) ||
        asn1_next(&spki, ASN1_SEQUENCE, &alg, 0, 0, 0) ||
        asn1_next(&alg, ASN1_OID, &oid, 0, 0, 0) ||
        asn1_next(&spki, ASN1_BITSTRING, &bits, 0, 0, 0) || bits.end - bits.p < 1 || bits.p[0] != 0)
        return TLS_E_CERT_BAD;
    bits.p++;
    if (OID_IS(&oid, OID_RSA)) {
        struct asn1 rk, n, e;
        if (asn1_next(&bits, ASN1_SEQUENCE, &rk, 0, 0, 0) || asn1_next(&rk, ASN1_INTEGER, &n, 0, 0, 0) ||
            asn1_next(&rk, ASN1_INTEGER, &e, 0, 0, 0))
            return TLS_E_CERT_BAD;
        c->key_type = X509_KEY_RSA;
        c->key = n.p;
        c->key_len = (size_t)(n.end - n.p);
        c->exp = e.p;
        c->exp_len = (size_t)(e.end - e.p);
    } else if (OID_IS(&oid, OID_EC)) {
        struct asn1 curve;
        if (asn1_next(&alg, ASN1_OID, &curve, 0, 0, 0))
            return TLS_E_CERT_BAD;
        c->curve = OID_IS(&curve, OID_P256) ? CRYPTO_EC_P256 : OID_IS(&curve, OID_P384) ? CRYPTO_EC_P384 : 0;
        if (c->curve)
            c->key_type = X509_KEY_EC;
        c->key = bits.p;
        c->key_len = (size_t)(bits.end - bits.p);
    }
    /* issuerUniqueID [1], subjectUniqueID [2], extensions [3] */
    if (asn1_skip_if(&tbs, ASN1_CTXP(1)) < 0 || asn1_skip_if(&tbs, ASN1_CTX(1)) < 0 ||
        asn1_skip_if(&tbs, ASN1_CTXP(2)) < 0 || asn1_skip_if(&tbs, ASN1_CTX(2)) < 0)
        return TLS_E_CERT_BAD;
    if (asn1_peek(&tbs) == ASN1_CTX(3)) {
        struct asn1 exts;
        if (asn1_next(&tbs, ASN1_CTX(3), &exts, 0, 0, 0) || parse_extensions(c, &exts))
            return TLS_E_CERT_BAD;
    }
    if (asn1_left(&tbs))
        return TLS_E_CERT_BAD;
    /* signatureAlgorithm must repeat the TBS one; signatureValue */
    if (parse_sigalg(&cert, &outer_alg, &outer_hash) || outer_alg != c->sig_alg || outer_hash != c->sig_hash ||
        asn1_next(&cert, ASN1_BITSTRING, &sigv, 0, 0, 0) || sigv.end - sigv.p < 2 || sigv.p[0] != 0 ||
        asn1_left(&cert))
        return TLS_E_CERT_BAD;
    c->sig = sigv.p + 1;
    c->sig_len = (size_t)(sigv.end - sigv.p - 1);
    name_cn(c->subject, c->subject_len, c->cn, sizeof c->cn);
    name_cn(c->issuer, c->issuer_len, c->issuer_cn, sizeof c->issuer_cn);
    return 0;
}

int x509_check_signature(const struct x509_cert *c, const struct x509_cert *issuer)
{
    uint8_t h[CRYPTO_HASH_MAX];
    int rc;
    if (!c->sig_alg || !c->sig_hash)
        return TLS_E_CERT_BAD;
    crypto_hash(c->sig_hash, c->tbs, c->tbs_len, h);
    if (issuer->key_type == X509_KEY_RSA) {
        int pad;
        if (c->sig_alg == X509_SIG_RSA_PSS)
            pad = CRYPTO_RSA_PSS_ANY;
        else if (c->sig_alg >= X509_SIG_RSA_SHA256 && c->sig_alg <= X509_SIG_RSA_SHA512)
            pad = CRYPTO_RSA_PKCS1;
        else
            return TLS_E_CERT_BAD;
        rc = crypto_rsa_verify(issuer->key, issuer->key_len, issuer->exp, issuer->exp_len, pad,
                               c->sig_hash, h, c->sig, c->sig_len);
    } else if (issuer->key_type == X509_KEY_EC) {
        if (c->sig_alg < X509_SIG_ECDSA_SHA256)
            return TLS_E_CERT_BAD;
        rc = crypto_ecdsa_verify(issuer->curve, issuer->key, issuer->key_len, h, c->sig_hash->out_len,
                                 c->sig, c->sig_len);
    } else {
        return TLS_E_CERT_BAD;
    }
    return rc ? TLS_E_CERT_BAD : 0;
}

/* ---------------------------------------------------------- host names */
static int lower(int ch)
{
    return ch >= 'A' && ch <= 'Z' ? ch + 32 : ch;
}

static int eq_nocase(const uint8_t *a, size_t al, const char *b, size_t bl)
{
    if (al != bl)
        return 0;
    for (size_t i = 0; i < al; i++)
        if (lower(a[i]) != lower((uint8_t)b[i]))
            return 0;
    return 1;
}

/* pattern from the certificate against host (no trailing dot); a "*" only as
 * the whole leftmost label, matching one non-empty label, never "*.tld" */
static int name_match(const uint8_t *pat, size_t pl, const char *host, size_t hl)
{
    if (pl >= 2 && pat[0] == '*' && pat[1] == '.') {
        const char *dot = 0;
        int dots = 0;
        for (size_t i = 2; i < pl; i++)
            if (pat[i] == '.')
                dots++;
        if (!dots)
            return 0;
        for (size_t i = 0; i < hl; i++)
            if (host[i] == '.') {
                dot = host + i;
                break;
            }
        if (!dot || dot == host)
            return 0;
        return eq_nocase(pat + 1, pl - 1, dot, hl - (size_t)(dot - host));
    }
    for (size_t i = 0; i < pl; i++)
        if (pat[i] == '*')
            return 0;                          /* partial-label wildcards: no */
    return eq_nocase(pat, pl, host, hl);
}

static int parse_ipv4(const char *s, uint8_t ip[4])
{
    int part = 0, val = -1;
    for (;; s++) {
        if (*s >= '0' && *s <= '9') {
            val = (val < 0 ? 0 : val) * 10 + (*s - '0');
            if (val > 255)
                return -1;
        } else if ((*s == '.' || !*s) && val >= 0 && part < 4) {
            ip[part++] = (uint8_t)val;
            val = -1;
            if (!*s)
                return part == 4 ? 0 : -1;
        } else {
            return -1;
        }
    }
}

int x509_check_name(const struct x509_cert *leaf, const char *host)
{
    size_t hl = strlen(host);
    uint8_t ip[4];
    int is_ip = parse_ipv4(host, ip) == 0;
    if (hl && host[hl - 1] == '.')
        hl--;
    if (!hl)
        return TLS_E_CERT_NAME;
    if (leaf->san) {
        struct asn1 a, v;
        int tag;
        asn1_init(&a, leaf->san, leaf->san_len);
        while (asn1_left(&a)) {
            if (asn1_next(&a, -1, &v, &tag, 0, 0))
                return TLS_E_CERT_NAME;
            if (!is_ip && tag == ASN1_CTXP(2) && name_match(v.p, (size_t)(v.end - v.p), host, hl))
                return 0;
            if (is_ip && tag == ASN1_CTXP(7) && v.end - v.p == 4 && !memcmp(v.p, ip, 4))
                return 0;
        }
        return TLS_E_CERT_NAME;
    }
    if (!is_ip && leaf->cn[0] && name_match((const uint8_t *)leaf->cn, strlen(leaf->cn), host, hl))
        return 0;
    return TLS_E_CERT_NAME;
}

/* ------------------------------------------------------------ the store */
static struct x509_cert *roots;
static int nroots, store_state;              /* 0 not loaded, 1 loading, 2 loaded */
static uint8_t *store_der;

static int b64val(int ch)
{
    if (ch >= 'A' && ch <= 'Z') return ch - 'A';
    if (ch >= 'a' && ch <= 'z') return ch - 'a' + 26;
    if (ch >= '0' && ch <= '9') return ch - '0' + 52;
    if (ch == '+') return 62;
    if (ch == '/') return 63;
    return -1;
}

static const char *find(const char *s, const char *end, const char *needle)
{
    size_t nl = strlen(needle);
    for (; s + nl <= end; s++)
        if (*s == needle[0] && !memcmp(s, needle, nl))
            return s;
    return 0;
}

int x509_pem_each(const char *pem, size_t len, int (*fn)(void *arg, const uint8_t *der, size_t dlen), void *arg)
{
    static const char BEGIN[] = "-----BEGIN CERTIFICATE-----", END[] = "-----END CERTIFICATE-----";
    const char *p = pem, *end = pem + len;
    int count = 0;
    for (;;) {
        const char *b = find(p, end, BEGIN), *e;
        uint8_t *der;
        size_t n = 0;
        uint32_t acc = 0;
        int bitsn = 0;
        if (!b)
            break;
        b += sizeof BEGIN - 1;
        e = find(b, end, END);
        if (!e)
            break;
        der = (uint8_t *)kmalloc((size_t)(e - b) * 3 / 4 + 4);
        if (!der)
            return -ENOMEM;
        for (const char *q = b; q < e; q++) {
            int v = b64val((uint8_t)*q);
            if (v < 0)
                continue;                      /* newlines, '=' padding */
            acc = acc << 6 | (uint32_t)v;
            bitsn += 6;
            if (bitsn >= 8) {
                bitsn -= 8;
                der[n++] = (uint8_t)(acc >> bitsn);
            }
        }
        if (fn(arg, der, n) == 0)
            count++;
        kmfree(der);
        p = e + sizeof END - 1;
    }
    return count;
}

struct load_ctx { size_t used, cap; int n, max; };

static int count_cb(void *arg, const uint8_t *der, size_t dlen)
{
    struct load_ctx *l = (struct load_ctx *)arg;
    (void)der;
    l->used += dlen;
    l->n++;
    return 0;
}

static int add_cb(void *arg, const uint8_t *der, size_t dlen)
{
    struct load_ctx *l = (struct load_ctx *)arg;
    uint8_t *copy;
    if (l->n >= l->max || l->used + dlen > l->cap)
        return -1;
    copy = store_der + l->used;
    memcpy(copy, der, dlen);
    if (x509_parse(&roots[l->n], copy, dlen))
        return -1;                             /* unparsable roots are skipped */
    l->used += dlen;
    l->n++;
    return 0;
}

int x509_store_load_pem(const char *pem, size_t len)
{
    struct load_ctx l;
    memset(&l, 0, sizeof l);
    if (x509_pem_each(pem, len, count_cb, &l) < 0)
        return -ENOMEM;
    kmfree(roots);
    kmfree(store_der);
    roots = (struct x509_cert *)kcalloc((size_t)l.n + 1, sizeof *roots);
    store_der = (uint8_t *)kmalloc(l.used + 1);
    if (!roots || !store_der) {
        kmfree(roots);
        kmfree(store_der);
        roots = 0;
        store_der = 0;
        nroots = 0;
        return -ENOMEM;
    }
    l.cap = l.used;
    l.max = l.n;
    l.used = 0;
    l.n = 0;
    x509_pem_each(pem, len, add_cb, &l);
    nroots = l.n;
    store_state = 2;
    return nroots;
}

int x509_store_load(void)
{
    void *data = 0;
    size_t len = 0;
    int rc;
    while (store_state == 1 && !task_in_main())
        task_yield();                          /* another task is loading it */
    if (store_state == 2)
        return nroots;
    store_state = 1;
    rc = vfs_read_all(X509_CA_PATH, &data, &len, 4u << 20);
    if (rc < 0) {
        store_state = 0;
        klog(KLOG_ERR, "tls: cannot read %s: %s", X509_CA_PATH, tls_strerror(rc));
        return rc;
    }
    rc = x509_store_load_pem((const char *)data, len);
    kmfree(data);
    if (rc < 0) {
        store_state = 0;
        return rc;
    }
    klog(KLOG_INFO, "tls: CA store %d roots from %s", nroots, X509_CA_PATH);
    return nroots;
}

int x509_store_count(void)
{
    return store_state == 2 ? nroots : 0;
}

/* ------------------------------------------------------------ the chain */
#define DAY 86400

static int date_ok(const struct x509_cert *c, int64_t now)
{
    return now >= c->not_before - DAY && now <= c->not_after + DAY;
}

static int same_name(const uint8_t *a, size_t al, const uint8_t *b, size_t bl)
{
    return al == bl && !memcmp(a, b, al);
}

int x509_verify_chain(const struct x509_cert *certs, int n, const char *host, int64_t now,
                      int *depth, char *root_cn, size_t root_cap)
{
    const struct x509_cert *cur = &certs[0];
    uint8_t used[16];
    int d = 1, rc;
    if (n < 1)
        return TLS_E_CERT_BAD;
    if (n > 16)
        n = 16;
    memset(used, 0, sizeof used);
    if (!date_ok(cur, now))
        return TLS_E_CERT_DATE;
    if (host && (rc = x509_check_name(cur, host)))
        return rc;
    if (cur->key_usage >= 0 && !(cur->key_usage & X509_KU_DIGITAL_SIGNATURE))
        return TLS_E_CERT_BAD;
    if (cur->eku == 0)
        return TLS_E_CERT_BAD;
    if (x509_store_load() <= 0)
        return TLS_E_CERT_UNTRUSTED;
    while (d <= 10) {
        int found = 0;
        for (int r = 0; r < nroots; r++) {
            if (!same_name(roots[r].subject, roots[r].subject_len, cur->issuer, cur->issuer_len))
                continue;
            if (x509_check_signature(cur, &roots[r]) == 0) {
                if (depth)              /* the root counts, unless the server sent it */
                    *depth = same_name(cur->der, cur->der_len, roots[r].der, roots[r].der_len) ? d : d + 1;
                if (root_cn)
                    strlcpy(root_cn, roots[r].cn[0] ? roots[r].cn : "(no CN)", root_cap);
                return 0;
            }
        }
        for (int i = 1; i < n; i++) {
            const struct x509_cert *c = &certs[i];
            if (used[i] || !same_name(c->subject, c->subject_len, cur->issuer, cur->issuer_len))
                continue;
            if (x509_check_signature(cur, c))
                continue;
            if (!c->has_bc || !c->is_ca)
                return TLS_E_CERT_BAD;
            if (c->key_usage >= 0 && !(c->key_usage & X509_KU_KEY_CERT_SIGN))
                return TLS_E_CERT_BAD;
            if (c->pathlen >= 0 && d - 1 > c->pathlen)
                return TLS_E_CERT_BAD;
            if (!date_ok(c, now))
                return TLS_E_CERT_DATE;
            used[i] = 1;
            cur = c;
            d++;
            found = 1;
            break;
        }
        if (!found)
            return TLS_E_CERT_UNTRUSTED;
    }
    return TLS_E_CERT_UNTRUSTED;
}
