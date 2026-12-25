/* x509.h -- internal: a DER reader (asn1.c), X.509 certificate
 * parsing, chain building and verification, and the CA store (x509.c).
 * Not a contract header. */
#ifndef X509_H
#define X509_H
#include <stdint.h>
#include <stddef.h>
#include "crypto.h"

/* ------------------------------------------------------------- DER (asn1.c) */
struct asn1 { const uint8_t *p, *end; };
#define ASN1_BOOLEAN   0x01
#define ASN1_INTEGER   0x02
#define ASN1_BITSTRING 0x03
#define ASN1_OCTETS    0x04
#define ASN1_NULL      0x05
#define ASN1_OID       0x06
#define ASN1_UTF8      0x0c
#define ASN1_PRINTABLE 0x13
#define ASN1_T61       0x14
#define ASN1_IA5       0x16
#define ASN1_UTCTIME   0x17
#define ASN1_GENTIME   0x18
#define ASN1_BMP       0x1e
#define ASN1_SEQUENCE  0x30
#define ASN1_SET       0x31
#define ASN1_CTX(n)    (0xa0 | (n))     /* [n] constructed */
#define ASN1_CTXP(n)   (0x80 | (n))     /* [n] primitive */

void asn1_init(struct asn1 *a, const uint8_t *p, size_t len);
int  asn1_left(const struct asn1 *a);                  /* bytes left (> 0 = more) */
int  asn1_peek(const struct asn1 *a);                  /* next tag or -1 */
/* Read one TLV.  tag < 0 accepts any tag (written to *got if got).  On
 * success fills *in with the contents, *tlv and *tlvlen (if tlv) with the whole
 * element, and returns 0; -1 on malformed DER or a tag mismatch. */
int  asn1_next(struct asn1 *a, int tag, struct asn1 *in, int *got,
               const uint8_t **tlv, size_t *tlvlen);
int  asn1_skip_if(struct asn1 *a, int tag);            /* 1 skipped, 0 not there, -1 bad */
int  asn1_oid_is(const struct asn1 *oid, const uint8_t *val, size_t len);
/* UTCTime / GeneralizedTime contents to UNIX seconds: 0 or -1 */
int  asn1_time(const struct asn1 *t, int tag, int64_t *out);
int64_t asn1_days_from_civil(int y, int m, int d);

/* ------------------------------------------------------------- certificates */
#define X509_KEY_RSA 1
#define X509_KEY_EC  2

#define X509_SIG_RSA_SHA256   1
#define X509_SIG_RSA_SHA384   2
#define X509_SIG_RSA_SHA512   3
#define X509_SIG_RSA_PSS      4        /* hash in sig_hash */
#define X509_SIG_ECDSA_SHA256 5
#define X509_SIG_ECDSA_SHA384 6
#define X509_SIG_ECDSA_SHA512 7

#define X509_KU_DIGITAL_SIGNATURE 0x80
#define X509_KU_KEY_CERT_SIGN     0x04

struct x509_cert {
    const uint8_t *der;     size_t der_len;
    const uint8_t *tbs;     size_t tbs_len;
    const uint8_t *issuer;  size_t issuer_len;     /* the whole Name TLV */
    const uint8_t *subject; size_t subject_len;
    int64_t not_before, not_after;
    int key_type, curve;                           /* X509_KEY_*, CRYPTO_EC_* */
    const uint8_t *key;     size_t key_len;        /* RSA modulus or EC point */
    const uint8_t *exp;     size_t exp_len;        /* RSA public exponent */
    int sig_alg;                                   /* X509_SIG_*, 0 = unsupported */
    const struct crypto_hash *sig_hash;
    const uint8_t *sig;     size_t sig_len;
    int has_bc, is_ca, pathlen;                    /* pathlen -1 = none */
    int key_usage;                                 /* bits, -1 = absent */
    int eku;                                       /* -1 absent, 1 serverAuth/any, 0 neither */
    const uint8_t *san;     size_t san_len;        /* GeneralNames contents, 0 = absent */
    char cn[128];                                  /* subject commonName (printable) */
    char issuer_cn[128];
};

/* Parse a DER certificate (pointers stay into der).  0 or TLS_E_CERT_BAD. */
int x509_parse(struct x509_cert *c, const uint8_t *der, size_t len);
/* Verify that `issuer`'s key signed `c`.  0 or TLS_E_CERT_BAD. */
int x509_check_signature(const struct x509_cert *c, const struct x509_cert *issuer);
/* Host name (or dotted quad) against SAN dNSName/iPAddress (CN only when
 * there is no SAN).  0 or TLS_E_CERT_NAME. */
int x509_check_name(const struct x509_cert *leaf, const char *host);
/* certs[0] is the leaf, the rest in any order.  Builds a chain to a root of
 * the CA store; checks signatures, dates (now +- 1 day), CA flags, key
 * usage, the leaf's EKU and (host != 0) its name.  0 or TLS_E_CERT_*.
 * *depth gets the chain length including the root. */
int x509_verify_chain(const struct x509_cert *certs, int n, const char *host, int64_t now,
                      int *depth, char *root_cn, size_t root_cap);
/* The signature-algorithm name of a certificate ("ecdsa-with-SHA384") */
const char *x509_sig_name(int sig_alg);

/* the CA store: /etc/ssl/certs/ca-certificates.crt, loaded on first use */
#define X509_CA_PATH "/etc/ssl/certs/ca-certificates.crt"
int x509_store_load(void);                         /* roots loaded, or -errno */
int x509_store_count(void);
/* Tests: load the store from a PEM buffer instead (copied). */
int x509_store_load_pem(const char *pem, size_t len);
/* PEM -> DER for every CERTIFICATE block: calls fn for each; returns the count */
int x509_pem_each(const char *pem, size_t len, int (*fn)(void *arg, const uint8_t *der, size_t dlen), void *arg);

#endif /* X509_H */
