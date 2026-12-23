/* crypto_rsa.c -- RSA signature verification (RFC 8017): RSASSA-PKCS1-v1_5
 * and RSASSA-PSS with MGF1, for 2048..4096-bit moduli.  Public data only. */
#include "crypto.h"

/* DigestInfo prefixes (with the NULL parameters; the form without NULL is
 * accepted too, see below) */
static const uint8_t DI_SHA256[] = { 0x30, 0x31, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01,
                                     0x65, 0x03, 0x04, 0x02, 0x01, 0x05, 0x00, 0x04, 0x20 };
static const uint8_t DI_SHA384[] = { 0x30, 0x41, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01,
                                     0x65, 0x03, 0x04, 0x02, 0x02, 0x05, 0x00, 0x04, 0x30 };
static const uint8_t DI_SHA512[] = { 0x30, 0x51, 0x30, 0x0d, 0x06, 0x09, 0x60, 0x86, 0x48, 0x01,
                                     0x65, 0x03, 0x04, 0x02, 0x03, 0x05, 0x00, 0x04, 0x40 };
/* SHA-1, for Alpine's package signatures only (apk.c passes
 * crypto_sha1_desc; TLS and X.509 never map anything to it) */
static const uint8_t DI_SHA1[] = { 0x30, 0x21, 0x30, 0x09, 0x06, 0x05, 0x2b, 0x0e, 0x03, 0x02,
                                   0x1a, 0x05, 0x00, 0x04, 0x14 };

static int pkcs1_check(const uint8_t *em, size_t k, const struct crypto_hash *h, const uint8_t *hash)
{
    const uint8_t *di;
    uint8_t alt[19];
    size_t dlen = 19, hl = h->out_len, ps;
    int pass;
    if (h == &crypto_sha256_desc) di = DI_SHA256;
    else if (h == &crypto_sha384_desc) di = DI_SHA384;
    else if (h == &crypto_sha512_desc) di = DI_SHA512;
    else if (h == &crypto_sha1_desc) { di = DI_SHA1; dlen = 15; }
    else return -1;
    for (pass = 0; pass < 2; pass++) {
        const uint8_t *d = di;
        if (pass == 1) {                        /* parameters absent: 30 2f 30 0b 06 09 ... 04 20 */
            if (di == DI_SHA1) break;           /* SHA-1: the form with NULL only (what OpenSSL signs) */
            memcpy(alt, di, 15);
            alt[1] = (uint8_t)(di[1] - 2);
            alt[3] = 0x0b;
            alt[15] = 0x04;
            alt[16] = (uint8_t)hl;
            d = alt;
            dlen = 17;
        }
        if (k < dlen + hl + 11)
            continue;
        ps = k - 3 - dlen - hl;
        if (em[0] != 0 || em[1] != 1)
            return -1;
        {
            size_t i;
            int ok = 1;
            for (i = 0; i < ps; i++)
                if (em[2 + i] != 0xff)
                    ok = 0;
            if (ok && em[2 + ps] == 0 && !memcmp(em + 3 + ps, d, dlen) &&
                !memcmp(em + 3 + ps + dlen, hash, hl))
                return 0;
        }
    }
    return -1;
}

static void mgf1_xor(const struct crypto_hash *h, const uint8_t *seed, size_t slen, uint8_t *out, size_t olen)
{
    uint8_t ctr[4], t[CRYPTO_HASH_MAX];
    uint32_t c = 0;
    size_t done = 0;
    while (done < olen) {
        union crypto_hash_ctx hc;
        size_t k;
        put_be32(ctr, c++);
        h->init(&hc);
        h->update(&hc, seed, slen);
        h->update(&hc, ctr, 4);
        h->final(&hc, t);
        k = olen - done < h->out_len ? olen - done : h->out_len;
        for (size_t i = 0; i < k; i++)
            out[done + i] ^= t[i];
        done += k;
    }
}

/* em = the k-byte value; modbits = the modulus bit length */
static int pss_check(uint8_t *em, size_t k, size_t modbits, const struct crypto_hash *h,
                     const uint8_t *hash, int saltlen)
{
    size_t embits = modbits - 1, emlen = (embits + 7) / 8, hl = h->out_len, dblen, i;
    uint8_t *db, hp[CRYPTO_HASH_MAX], zeros[8];
    union crypto_hash_ctx hc;
    uint8_t topmask = (uint8_t)(0xff >> (8 * emlen - embits));
    if (emlen < k) {                            /* modbits = 8x+1: a leading zero byte */
        if (em[0])
            return -1;
        em++;
    }
    if (emlen < hl + 2 || em[emlen - 1] != 0xbc)
        return -1;
    dblen = emlen - hl - 1;
    db = em;
    if (db[0] & ~topmask)
        return -1;
    mgf1_xor(h, em + dblen, hl, db, dblen);
    db[0] &= topmask;
    for (i = 0; i < dblen && db[i] == 0; i++)
        ;
    if (i == dblen || db[i] != 1)
        return -1;
    i++;                                        /* the salt starts here */
    if (saltlen >= 0 && dblen - i != (size_t)saltlen)
        return -1;
    memset(zeros, 0, 8);
    h->init(&hc);
    h->update(&hc, zeros, 8);
    h->update(&hc, hash, hl);
    h->update(&hc, db + i, dblen - i);
    h->final(&hc, hp);
    return memcmp(hp, em + dblen, hl) ? -1 : 0;
}

int crypto_rsa_verify(const uint8_t *n, size_t nlen, const uint8_t *e, size_t elen,
                      int padding, const struct crypto_hash *h, const uint8_t *hash,
                      const uint8_t *sig, size_t slen)
{
    struct crypto_mont *M;
    crypto_limb *s, *m;
    uint8_t *em;
    size_t k, modbits;
    int rc = -1;
    while (nlen && !*n) { n++; nlen--; }
    while (elen && !*e) { e++; elen--; }
    if (nlen < 256 || nlen > 512 || !elen || elen > nlen)
        return -EINVAL;
    k = nlen;
    modbits = 8 * k;
    for (uint8_t top = n[0]; !(top & 0x80); top <<= 1)
        modbits--;
    if (modbits < 2048)
        return -EINVAL;
    if (slen > k)
        return -1;
    M = (struct crypto_mont *)kmalloc(sizeof *M + 2 * CRYPTO_BN_MAX_LIMBS * sizeof(crypto_limb) + 512);
    if (!M)
        return -ENOMEM;
    s = (crypto_limb *)(M + 1);
    m = s + CRYPTO_BN_MAX_LIMBS;
    em = (uint8_t *)(m + CRYPTO_BN_MAX_LIMBS);
    if (crypto_mont_init(M, n, nlen)) {
        rc = -EINVAL;
        goto out;
    }
    if (crypto_bn_from_bytes(s, M->n, sig, slen) || crypto_bn_cmp(s, M->m, M->n) >= 0)
        goto out;
    crypto_bn_modexp(M, m, s, e, elen);
    crypto_bn_to_bytes(m, M->n, em, k);
    if (padding == CRYPTO_RSA_PKCS1)
        rc = pkcs1_check(em, k, h, hash);
    else
        rc = pss_check(em, k, modbits, h, hash, padding == CRYPTO_RSA_PSS ? (int)h->out_len : -1);
out:
    kmfree(M);
    return rc;
}
