/* crypto_hash.c -- the hash descriptors, HMAC (RFC 2104), HKDF (RFC 5869),
 * constant-time compare and wipe.
 * CRYPTO_CORE (the core's build: mk/kernel.mk) keeps only the
 * last two; CRYPTO_HMAC_ONLY is net.ko's own copy of the HMAC (net_mod.c). */
#include "crypto.h"

#if !defined(CRYPTO_CORE) && !defined(CRYPTO_HMAC_ONLY)
static void h256_init(union crypto_hash_ctx *c) { sha256_init(&c->s256); }
static void h256_update(union crypto_hash_ctx *c, const void *d, size_t n) { sha256_update(&c->s256, d, n); }
static void h256_final(union crypto_hash_ctx *c, uint8_t *o) { sha256_final(&c->s256, o); }
static void h384_init(union crypto_hash_ctx *c) { crypto_sha384_init(&c->s512); }
static void h512_init(union crypto_hash_ctx *c) { crypto_sha512_init(&c->s512); }
static void h512_update(union crypto_hash_ctx *c, const void *d, size_t n) { crypto_sha512_update(&c->s512, d, n); }
static void h384_final(union crypto_hash_ctx *c, uint8_t *o) { crypto_sha384_final(&c->s512, o); }
static void h512_final(union crypto_hash_ctx *c, uint8_t *o) { crypto_sha512_final(&c->s512, o); }

const struct crypto_hash crypto_sha256_desc = { "sha256", 32, 64, h256_init, h256_update, h256_final };
const struct crypto_hash crypto_sha384_desc = { "sha384", 48, 128, h384_init, h512_update, h384_final };
const struct crypto_hash crypto_sha512_desc = { "sha512", 64, 128, h512_init, h512_update, h512_final };
#endif

#ifndef CRYPTO_CORE
void crypto_hash(const struct crypto_hash *h, const void *data, size_t n, uint8_t *out)
{
    union crypto_hash_ctx c;
    h->init(&c);
    h->update(&c, data, n);
    h->final(&c, out);
}

void crypto_hmac_init(struct crypto_hmac *m, const struct crypto_hash *h, const void *key, size_t klen)
{
    uint8_t k[CRYPTO_BLOCK_MAX];
    uint32_t i;
    m->h = h;
    memset(k, 0, sizeof k);
    if (klen > h->block_len)
        crypto_hash(h, key, klen, k);
    else if (klen)
        memcpy(k, key, klen);
    for (i = 0; i < h->block_len; i++)
        k[i] ^= 0x36;
    h->init(&m->inner);
    h->update(&m->inner, k, h->block_len);
    for (i = 0; i < h->block_len; i++)
        k[i] ^= 0x36 ^ 0x5c;
    h->init(&m->outer);
    h->update(&m->outer, k, h->block_len);
    crypto_wipe(k, sizeof k);
}

void crypto_hmac_update(struct crypto_hmac *m, const void *data, size_t n)
{
    m->h->update(&m->inner, data, n);
}

void crypto_hmac_final(struct crypto_hmac *m, uint8_t *out)
{
    uint8_t ih[CRYPTO_HASH_MAX];
    m->h->final(&m->inner, ih);
    m->h->update(&m->outer, ih, m->h->out_len);
    m->h->final(&m->outer, out);
    crypto_wipe(ih, sizeof ih);
}
#endif

#if !defined(CRYPTO_CORE) && !defined(CRYPTO_HMAC_ONLY)
void crypto_hmac(const struct crypto_hash *h, const void *key, size_t klen,
                 const void *data, size_t n, uint8_t *out)
{
    struct crypto_hmac m;
    crypto_hmac_init(&m, h, key, klen);
    crypto_hmac_update(&m, data, n);
    crypto_hmac_final(&m, out);
    crypto_wipe(&m, sizeof m);
}

void crypto_hkdf_extract(const struct crypto_hash *h, const void *salt, size_t slen,
                         const void *ikm, size_t ilen, uint8_t *prk)
{
    uint8_t zero[CRYPTO_HASH_MAX];
    if (!salt || !slen) {
        memset(zero, 0, sizeof zero);
        salt = zero;
        slen = h->out_len;
    }
    crypto_hmac(h, salt, slen, ikm, ilen, prk);
}

int crypto_hkdf_expand(const struct crypto_hash *h, const uint8_t *prk,
                       const void *info, size_t ilen, uint8_t *out, size_t olen)
{
    uint8_t t[CRYPTO_HASH_MAX];
    size_t tl = 0, done = 0;
    uint8_t ctr = 1;
    if (olen > 255 * (size_t)h->out_len)
        return -EINVAL;
    while (done < olen) {
        struct crypto_hmac m;
        size_t k;
        crypto_hmac_init(&m, h, prk, h->out_len);
        crypto_hmac_update(&m, t, tl);
        crypto_hmac_update(&m, info, ilen);
        crypto_hmac_update(&m, &ctr, 1);
        crypto_hmac_final(&m, t);
        tl = h->out_len;
        k = olen - done < tl ? olen - done : tl;
        memcpy(out + done, t, k);
        done += k;
        ctr++;
    }
    crypto_wipe(t, sizeof t);
    return 0;
}

int crypto_hkdf_label(const struct crypto_hash *h, const uint8_t *secret, const char *label,
                      const void *ctx, size_t clen, uint8_t *out, size_t olen)
{
    uint8_t info[2 + 1 + 6 + 64 + 1 + CRYPTO_HASH_MAX];
    size_t ll = strlen(label), k = 0;
    if (ll > 64 || clen > CRYPTO_HASH_MAX)
        return -EINVAL;
    put_be16(info, (uint16_t)olen);
    info[2] = (uint8_t)(6 + ll);
    memcpy(info + 3, "tls13 ", 6);
    memcpy(info + 9, label, ll);
    k = 9 + ll;
    info[k++] = (uint8_t)clen;
    if (clen)
        memcpy(info + k, ctx, clen);
    k += clen;
    return crypto_hkdf_expand(h, secret, info, k, out, olen);
}

#endif

#ifndef CRYPTO_HMAC_ONLY
int crypto_memneq(const void *a, const void *b, size_t n)
{
    const volatile uint8_t *x = (const volatile uint8_t *)a, *y = (const volatile uint8_t *)b;
    uint8_t d = 0;
    for (size_t i = 0; i < n; i++)
        d |= x[i] ^ y[i];
    return d != 0;
}

void crypto_wipe(void *p, size_t n)
{
    volatile uint8_t *q = (volatile uint8_t *)p;
    while (n--)
        *q++ = 0;
}
#endif
