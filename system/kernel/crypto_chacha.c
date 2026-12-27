/* crypto_chacha.c -- ChaCha20, Poly1305 and the ChaCha20-Poly1305 AEAD
 * (RFC 8439).  Poly1305 uses three 44/44/42-bit limbs with 64x64->128
 * products. */
#include "crypto.h"

#define ROTL32(x, n) (((x) << (n)) | ((x) >> (32 - (n))))
#define QR(a, b, c, d) do {                                 \
        a += b; d ^= a; d = ROTL32(d, 16);                  \
        c += d; b ^= c; b = ROTL32(b, 12);                  \
        a += b; d ^= a; d = ROTL32(d, 8);                   \
        c += d; b ^= c; b = ROTL32(b, 7);                   \
    } while (0)

void crypto_chacha20_block(const uint8_t key[32], uint32_t counter, const uint8_t nonce[12], uint8_t out[64])
{
    uint32_t s[16], x[16];
    s[0] = 0x61707865; s[1] = 0x3320646e; s[2] = 0x79622d32; s[3] = 0x6b206574;
    for (int i = 0; i < 8; i++)
        s[4 + i] = get_le32(key + 4 * i);
    s[12] = counter;
    s[13] = get_le32(nonce);
    s[14] = get_le32(nonce + 4);
    s[15] = get_le32(nonce + 8);
    for (int i = 0; i < 16; i++)
        x[i] = s[i];
    for (int i = 0; i < 10; i++) {
        QR(x[0], x[4], x[8], x[12]);
        QR(x[1], x[5], x[9], x[13]);
        QR(x[2], x[6], x[10], x[14]);
        QR(x[3], x[7], x[11], x[15]);
        QR(x[0], x[5], x[10], x[15]);
        QR(x[1], x[6], x[11], x[12]);
        QR(x[2], x[7], x[8], x[13]);
        QR(x[3], x[4], x[9], x[14]);
    }
    for (int i = 0; i < 16; i++)
        put_le32(out + 4 * i, x[i] + s[i]);
}

#ifndef CRYPTO_CORE        /* the core has only the DRBG's block function (rng.c) */
void crypto_chacha20_xor(const uint8_t key[32], uint32_t counter, const uint8_t nonce[12],
                         uint8_t *buf, size_t len)
{
    uint8_t ks[64];
    while (len) {
        size_t n = len < 64 ? len : 64;
        crypto_chacha20_block(key, counter++, nonce, ks);
        for (size_t i = 0; i < n; i++)
            buf[i] ^= ks[i];
        buf += n;
        len -= n;
    }
    crypto_wipe(ks, sizeof ks);
}

typedef unsigned __int128 u128;
#define M44 0xfffffffffffULL
#define M42 0x3ffffffffffULL

void crypto_poly1305_init(struct crypto_poly1305 *p, const uint8_t key[32])
{
    uint64_t t0 = get_le64(key), t1 = get_le64(key + 8);
    p->r[0] = t0 & 0xffc0fffffffULL;
    p->r[1] = ((t0 >> 44) | (t1 << 20)) & 0xfffffc0ffffULL;
    p->r[2] = (t1 >> 24) & 0x00ffffffc0fULL;
    p->h[0] = p->h[1] = p->h[2] = 0;
    p->pad[0] = get_le64(key + 16);
    p->pad[1] = get_le64(key + 24);
    p->n = 0;
}

static void poly_blocks(struct crypto_poly1305 *p, const uint8_t *m, size_t len, uint64_t hibit)
{
    uint64_t r0 = p->r[0], r1 = p->r[1], r2 = p->r[2];
    uint64_t h0 = p->h[0], h1 = p->h[1], h2 = p->h[2];
    uint64_t s1 = r1 * (5 << 2), s2 = r2 * (5 << 2);
    while (len >= 16) {
        uint64_t t0 = get_le64(m), t1 = get_le64(m + 8), c;
        u128 d0, d1, d2;
        h0 += t0 & M44;
        h1 += ((t0 >> 44) | (t1 << 20)) & M44;
        h2 += ((t1 >> 24) & M42) | hibit;
        d0 = (u128)h0 * r0 + (u128)h1 * s2 + (u128)h2 * s1;
        d1 = (u128)h0 * r1 + (u128)h1 * r0 + (u128)h2 * s2;
        d2 = (u128)h0 * r2 + (u128)h1 * r1 + (u128)h2 * r0;
        c = (uint64_t)(d0 >> 44); h0 = (uint64_t)d0 & M44;
        d1 += c; c = (uint64_t)(d1 >> 44); h1 = (uint64_t)d1 & M44;
        d2 += c; c = (uint64_t)(d2 >> 42); h2 = (uint64_t)d2 & M42;
        h0 += c * 5; c = h0 >> 44; h0 &= M44;
        h1 += c;
        m += 16;
        len -= 16;
    }
    p->h[0] = h0; p->h[1] = h1; p->h[2] = h2;
}

void crypto_poly1305_update(struct crypto_poly1305 *p, const void *data, size_t n)
{
    const uint8_t *m = (const uint8_t *)data;
    if (p->n) {
        while (n && p->n < 16) {
            p->buf[p->n++] = *m++;
            n--;
        }
        if (p->n < 16)
            return;
        poly_blocks(p, p->buf, 16, (uint64_t)1 << 40);
        p->n = 0;
    }
    if (n >= 16) {
        size_t k = n & ~(size_t)15;
        poly_blocks(p, m, k, (uint64_t)1 << 40);
        m += k;
        n -= k;
    }
    while (n--)
        p->buf[p->n++] = *m++;
}

void crypto_poly1305_final(struct crypto_poly1305 *p, uint8_t mac[16])
{
    uint64_t h0, h1, h2, g0, g1, g2, c, t0, t1;
    if (p->n) {
        size_t i = p->n;
        p->buf[i++] = 1;
        while (i < 16)
            p->buf[i++] = 0;
        poly_blocks(p, p->buf, 16, 0);
    }
    h0 = p->h[0]; h1 = p->h[1]; h2 = p->h[2];
    c = h1 >> 44; h1 &= M44;
    h2 += c; c = h2 >> 42; h2 &= M42;
    h0 += c * 5; c = h0 >> 44; h0 &= M44;
    h1 += c; c = h1 >> 44; h1 &= M44;
    h2 += c; c = h2 >> 42; h2 &= M42;
    h0 += c * 5; c = h0 >> 44; h0 &= M44;
    h1 += c;
    /* h + -p */
    g0 = h0 + 5; c = g0 >> 44; g0 &= M44;
    g1 = h1 + c; c = g1 >> 44; g1 &= M44;
    g2 = h2 + c - ((uint64_t)1 << 42);
    /* select h if h < p, else h - p */
    c = (g2 >> 63) - 1;
    g0 &= c; g1 &= c; g2 &= c;
    c = ~c;
    h0 = (h0 & c) | g0;
    h1 = (h1 & c) | g1;
    h2 = (h2 & c) | g2;
    /* h + pad */
    t0 = p->pad[0]; t1 = p->pad[1];
    h0 += t0 & M44; c = h0 >> 44; h0 &= M44;
    h1 += (((t0 >> 44) | (t1 << 20)) & M44) + c; c = h1 >> 44; h1 &= M44;
    h2 += ((t1 >> 24) & M42) + c; h2 &= M42;
    put_le64(mac, h0 | (h1 << 44));
    put_le64(mac + 8, (h1 >> 20) | (h2 << 24));
    crypto_wipe(p, sizeof *p);
}

static void chachapoly_mac(const uint8_t otk[32], const void *aad, size_t alen,
                           const uint8_t *ct, size_t len, uint8_t tag[16])
{
    struct crypto_poly1305 p;
    static const uint8_t zero[16];
    uint8_t lens[16];
    crypto_poly1305_init(&p, otk);
    crypto_poly1305_update(&p, aad, alen);
    crypto_poly1305_update(&p, zero, (16 - (alen & 15)) & 15);
    crypto_poly1305_update(&p, ct, len);
    crypto_poly1305_update(&p, zero, (16 - (len & 15)) & 15);
    put_le64(lens, alen);
    put_le64(lens + 8, len);
    crypto_poly1305_update(&p, lens, 16);
    crypto_poly1305_final(&p, tag);
}

void crypto_chachapoly_seal(const uint8_t key[32], const uint8_t nonce[12],
                            const void *aad, size_t alen, const void *in, size_t len, uint8_t *out)
{
    uint8_t blk[64];
    crypto_chacha20_block(key, 0, nonce, blk);
    if (out != in)
        memmove(out, in, len);
    crypto_chacha20_xor(key, 1, nonce, out, len);
    chachapoly_mac(blk, aad, alen, out, len, out + len);
    crypto_wipe(blk, sizeof blk);
}

int crypto_chachapoly_open(const uint8_t key[32], const uint8_t nonce[12],
                           const void *aad, size_t alen, const void *in, size_t len, uint8_t *out)
{
    uint8_t blk[64], tag[16];
    const uint8_t *ct = (const uint8_t *)in;
    crypto_chacha20_block(key, 0, nonce, blk);
    chachapoly_mac(blk, aad, alen, ct, len, tag);
    crypto_wipe(blk, sizeof blk);
    if (crypto_memneq(tag, ct + len, 16)) {
        memset(out, 0, len);
        return -1;
    }
    if (out != ct)
        memmove(out, ct, len);
    crypto_chacha20_xor(key, 1, nonce, out, len);
    return 0;
}
#endif
