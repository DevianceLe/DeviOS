/* crypto_sha1.c -- SHA-1 (FIPS 180-4), for Alpine's package checksums and
 * index signatures (docs/packages-alpine.md section 2): the
 * index's "C:Q1..." is the SHA-1 of a package's control member, and
 * ".SIGN.RSA.<key>" signs the SHA-1 of the index.  SHA-1 is not used for
 * anything DeviOS signs itself.
 *
 * crypto_sha1_desc is a struct crypto_hash like crypto_sha256_desc; its
 * state lives inside union crypto_hash_ctx (no change to that union's
 * layout: the core stays live-patchable). */
#include "crypto.h"
#include "klib.h"

struct sha1_state {
    uint32_t h[5];
    uint64_t len;
    uint8_t buf[64];
    uint32_t n;
};
typedef char sha1_state_fits[sizeof(struct sha1_state) <= sizeof(union crypto_hash_ctx) ? 1 : -1];

static uint32_t rol32(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }

static void sha1_block(uint32_t st[5], const uint8_t *p)
{
    uint32_t w[16];
    uint32_t a = st[0], b = st[1], c = st[2], d = st[3], e = st[4];
    for (int i = 0; i < 80; i++) {
        uint32_t wi, f, k;
        if (i < 16) wi = w[i] = get_be32(p + 4 * i);
        else wi = w[i & 15] = rol32(w[(i - 3) & 15] ^ w[(i - 8) & 15] ^ w[(i - 14) & 15] ^ w[i & 15], 1);
        if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999; }
        else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
        else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
        else { f = b ^ c ^ d; k = 0xCA62C1D6; }
        uint32_t t = rol32(a, 5) + f + e + k + wi;
        e = d; d = c; c = rol32(b, 30); b = a; a = t;
    }
    st[0] += a; st[1] += b; st[2] += c; st[3] += d; st[4] += e;
}

static void h1_init(union crypto_hash_ctx *u)
{
    struct sha1_state *c = (struct sha1_state *)(void *)u;
    c->h[0] = 0x67452301; c->h[1] = 0xEFCDAB89; c->h[2] = 0x98BADCFE; c->h[3] = 0x10325476; c->h[4] = 0xC3D2E1F0;
    c->len = 0;
    c->n = 0;
}

static void h1_update(union crypto_hash_ctx *u, const void *data, size_t n)
{
    struct sha1_state *c = (struct sha1_state *)(void *)u;
    const uint8_t *p = (const uint8_t *)data;
    c->len += n;
    if (c->n) {
        while (n && c->n < 64) { c->buf[c->n++] = *p++; n--; }
        if (c->n < 64) return;
        sha1_block(c->h, c->buf);
        c->n = 0;
    }
    while (n >= 64) { sha1_block(c->h, p); p += 64; n -= 64; }
    while (n) { c->buf[c->n++] = *p++; n--; }
}

static void h1_final(union crypto_hash_ctx *u, uint8_t *out)
{
    struct sha1_state *c = (struct sha1_state *)(void *)u;
    uint64_t bits = c->len * 8;
    uint8_t pad = 0x80, z = 0, l[8];
    h1_update(u, &pad, 1);
    while (c->n != 56) h1_update(u, &z, 1);
    put_be64(l, bits);
    h1_update(u, l, 8);
    for (int i = 0; i < 5; i++) put_be32(out + 4 * i, c->h[i]);
}

const struct crypto_hash crypto_sha1_desc = { "sha1", 20, 64, h1_init, h1_update, h1_final };
