/* crypto_gcm.c -- AES-GCM (NIST SP 800-38D) with 96-bit nonces.
 *
 * GHASH is constant-time: 64x64 carry-less products come from integer
 * multiplications of operands with holes (every 4th bit kept, so carries
 * cannot reach the next kept bit), the high halves from bit-reversed
 * operands, combined Karatsuba-style, then reduced modulo
 * x^128 + x^7 + x^2 + x + 1 in GCM's reflected bit order.
 */
#include "crypto.h"

static inline uint64_t bmul64(uint64_t x, uint64_t y)
{
    uint64_t x0 = x & 0x1111111111111111ULL, x1 = x & 0x2222222222222222ULL;
    uint64_t x2 = x & 0x4444444444444444ULL, x3 = x & 0x8888888888888888ULL;
    uint64_t y0 = y & 0x1111111111111111ULL, y1 = y & 0x2222222222222222ULL;
    uint64_t y2 = y & 0x4444444444444444ULL, y3 = y & 0x8888888888888888ULL;
    uint64_t z0 = (x0 * y0) ^ (x1 * y3) ^ (x2 * y2) ^ (x3 * y1);
    uint64_t z1 = (x0 * y1) ^ (x1 * y0) ^ (x2 * y3) ^ (x3 * y2);
    uint64_t z2 = (x0 * y2) ^ (x1 * y1) ^ (x2 * y0) ^ (x3 * y3);
    uint64_t z3 = (x0 * y3) ^ (x1 * y2) ^ (x2 * y1) ^ (x3 * y0);
    z0 &= 0x1111111111111111ULL;
    z1 &= 0x2222222222222222ULL;
    z2 &= 0x4444444444444444ULL;
    z3 &= 0x8888888888888888ULL;
    return z0 | z1 | z2 | z3;
}

static inline uint64_t rev64(uint64_t x)
{
    x = ((x & 0x5555555555555555ULL) << 1) | ((x >> 1) & 0x5555555555555555ULL);
    x = ((x & 0x3333333333333333ULL) << 2) | ((x >> 2) & 0x3333333333333333ULL);
    x = ((x & 0x0F0F0F0F0F0F0F0FULL) << 4) | ((x >> 4) & 0x0F0F0F0F0F0F0F0FULL);
    x = ((x & 0x00FF00FF00FF00FFULL) << 8) | ((x >> 8) & 0x00FF00FF00FF00FFULL);
    x = ((x & 0x0000FFFF0000FFFFULL) << 16) | ((x >> 16) & 0x0000FFFF0000FFFFULL);
    return (x << 32) | (x >> 32);
}

void crypto_ghash(uint8_t y[16], const uint8_t h[16], const void *data, size_t len)
{
    const uint8_t *buf = (const uint8_t *)data;
    uint64_t y1 = get_be64(y), y0 = get_be64(y + 8);
    uint64_t h1 = get_be64(h), h0 = get_be64(h + 8);
    uint64_t h0r = rev64(h0), h1r = rev64(h1);
    uint64_t h2 = h0 ^ h1, h2r = h0r ^ h1r;
    while (len > 0) {
        const uint8_t *src;
        uint8_t tmp[16];
        uint64_t y0r, y1r, y2, y2r, z0, z1, z2, z0h, z1h, z2h, v0, v1, v2, v3;
        if (len >= 16) {
            src = buf;
            buf += 16;
            len -= 16;
        } else {
            memcpy(tmp, buf, len);
            memset(tmp + len, 0, 16 - len);
            src = tmp;
            len = 0;
        }
        y1 ^= get_be64(src);
        y0 ^= get_be64(src + 8);
        y0r = rev64(y0);
        y1r = rev64(y1);
        y2 = y0 ^ y1;
        y2r = y0r ^ y1r;
        z0 = bmul64(y0, h0);
        z1 = bmul64(y1, h1);
        z2 = bmul64(y2, h2);
        z0h = bmul64(y0r, h0r);
        z1h = bmul64(y1r, h1r);
        z2h = bmul64(y2r, h2r);
        z2 ^= z0 ^ z1;
        z2h ^= z0h ^ z1h;
        z0h = rev64(z0h) >> 1;
        z1h = rev64(z1h) >> 1;
        z2h = rev64(z2h) >> 1;
        v0 = z0;
        v1 = z0h ^ z2;
        v2 = z1 ^ z2h;
        v3 = z1h;
        v3 = (v3 << 1) | (v2 >> 63);
        v2 = (v2 << 1) | (v1 >> 63);
        v1 = (v1 << 1) | (v0 >> 63);
        v0 = (v0 << 1);
        v2 ^= v0 ^ (v0 >> 1) ^ (v0 >> 2) ^ (v0 >> 7);
        v1 ^= (v0 << 63) ^ (v0 << 62) ^ (v0 << 57);
        v3 ^= v1 ^ (v1 >> 1) ^ (v1 >> 2) ^ (v1 >> 7);
        v2 ^= (v1 << 63) ^ (v1 << 62) ^ (v1 << 57);
        y0 = v2;
        y1 = v3;
    }
    put_be64(y, y1);
    put_be64(y + 8, y0);
}

int crypto_gcm_init(struct crypto_gcm *g, const uint8_t *key, size_t klen)
{
    int rc = crypto_aes_init(&g->aes, key, klen);
    if (rc)
        return rc;
    memset(g->h, 0, 16);
    crypto_aes_encrypt4(&g->aes, g->h, 1);
    return 0;
}

/* out = in ^ AES-CTR keystream from counter block nonce||ctr */
static void gcm_ctr(const struct crypto_gcm *g, const uint8_t nonce[12], uint32_t ctr,
                    const uint8_t *in, uint8_t *out, size_t len)
{
    uint8_t ks[64];
    while (len) {
        size_t n = len < 64 ? len : 64;
        int nb = (int)((n + 15) / 16);
        for (int b = 0; b < nb; b++) {
            memcpy(ks + 16 * b, nonce, 12);
            put_be32(ks + 16 * b + 12, ctr++);
        }
        crypto_aes_encrypt4(&g->aes, ks, nb);
        for (size_t i = 0; i < n; i++)
            out[i] = in[i] ^ ks[i];
        in += n;
        out += n;
        len -= n;
    }
    crypto_wipe(ks, sizeof ks);
}

static void gcm_tag(const struct crypto_gcm *g, const uint8_t nonce[12], const void *aad, size_t alen,
                    const uint8_t *ct, size_t len, uint8_t tag[16])
{
    uint8_t y[16], lens[16], j0[16];
    memset(y, 0, 16);
    crypto_ghash(y, g->h, aad, alen);
    crypto_ghash(y, g->h, ct, len);
    put_be64(lens, (uint64_t)alen << 3);
    put_be64(lens + 8, (uint64_t)len << 3);
    crypto_ghash(y, g->h, lens, 16);
    memcpy(j0, nonce, 12);
    put_be32(j0 + 12, 1);
    crypto_aes_encrypt4(&g->aes, j0, 1);
    for (int i = 0; i < 16; i++)
        tag[i] = y[i] ^ j0[i];
}

void crypto_gcm_seal(const struct crypto_gcm *g, const uint8_t nonce[12],
                     const void *aad, size_t alen, const void *in, size_t len, uint8_t *out)
{
    gcm_ctr(g, nonce, 2, (const uint8_t *)in, out, len);
    gcm_tag(g, nonce, aad, alen, out, len, out + len);
}

int crypto_gcm_open(const struct crypto_gcm *g, const uint8_t nonce[12],
                    const void *aad, size_t alen, const void *in, size_t len, uint8_t *out)
{
    uint8_t tag[16];
    const uint8_t *ct = (const uint8_t *)in;
    gcm_tag(g, nonce, aad, alen, ct, len, tag);
    if (crypto_memneq(tag, ct + len, 16)) {
        memset(out, 0, len);
        return -1;
    }
    gcm_ctr(g, nonce, 2, ct, out, len);
    return 0;
}
