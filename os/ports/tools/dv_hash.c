/* dv_hash.c -- dvtar's checks: CRC32 (gzip, xz headers), CRC64 (xz's
 * ECMA-182 check) and SHA-256 (--sha256 and xz's SHA-256 check).
 * The CRCs are table-driven, four bytes per step (slicing-by-4), because the
 * OS's compiler builds this at -O0-like speed and a 134 MB tarball goes
 * through CRC64 once. */
#include "dvtar.h"

static u32 crc32_tab[4][256];
static u64 crc64_tab[4][256];
static int crc32_ready, crc64_ready;

static void crc32_init(void)
{
    u32 i, k;
    for (i = 0; i < 256; i++) {
        u32 c = i;
        for (k = 0; k < 8; k++) c = (c & 1) ? (c >> 1) ^ 0xEDB88320u : c >> 1;
        crc32_tab[0][i] = c;
    }
    for (i = 0; i < 256; i++) {
        u32 c = crc32_tab[0][i];
        for (k = 1; k < 4; k++) {
            c = crc32_tab[0][c & 0xFF] ^ (c >> 8);
            crc32_tab[k][i] = c;
        }
    }
    crc32_ready = 1;
}

u32 crc32_update(u32 crc, const u8 *p, u64 n)
{
    if (!crc32_ready) crc32_init();
    crc = ~crc;
    while (n >= 4) {
        crc ^= (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
        crc = crc32_tab[3][crc & 0xFF] ^ crc32_tab[2][(crc >> 8) & 0xFF] ^
              crc32_tab[1][(crc >> 16) & 0xFF] ^ crc32_tab[0][crc >> 24];
        p += 4;
        n -= 4;
    }
    while (n > 0) {
        crc = crc32_tab[0][(crc ^ *p) & 0xFF] ^ (crc >> 8);
        p++;
        n--;
    }
    return ~crc;
}

static void crc64_init(void)
{
    u32 i, k;
    for (i = 0; i < 256; i++) {
        u64 c = i;
        for (k = 0; k < 8; k++) c = (c & 1) ? (c >> 1) ^ 0xC96C5795D7870F42ul : c >> 1;
        crc64_tab[0][i] = c;
    }
    for (i = 0; i < 256; i++) {
        u64 c = crc64_tab[0][i];
        for (k = 1; k < 4; k++) {
            c = crc64_tab[0][c & 0xFF] ^ (c >> 8);
            crc64_tab[k][i] = c;
        }
    }
    crc64_ready = 1;
}

u64 crc64_update(u64 crc, const u8 *p, u64 n)
{
    if (!crc64_ready) crc64_init();
    crc = ~crc;
    while (n >= 4) {
        crc ^= (u64)((u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24));
        crc = crc64_tab[3][crc & 0xFF] ^ crc64_tab[2][(crc >> 8) & 0xFF] ^
              crc64_tab[1][(crc >> 16) & 0xFF] ^ crc64_tab[0][(crc >> 24) & 0xFF] ^ (crc >> 32);
        p += 4;
        n -= 4;
    }
    while (n > 0) {
        crc = crc64_tab[0][(crc ^ *p) & 0xFF] ^ (crc >> 8);
        p++;
        n--;
    }
    return ~crc;
}

/* ------------------------------------------------------------------ */
/* SHA-256 (FIPS 180-4) */
static const u32 sha_k[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
};

#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha256_block(u32 *h, const u8 *p)
{
    u32 w[64];
    u32 a, b, c, d, e, f, g, hh, t1, t2;
    int i;
    for (i = 0; i < 16; i++)
        w[i] = ((u32)p[4 * i] << 24) | ((u32)p[4 * i + 1] << 16) | ((u32)p[4 * i + 2] << 8) | (u32)p[4 * i + 3];
    for (i = 16; i < 64; i++) {
        u32 x = w[i - 15], y = w[i - 2];
        u32 s0 = ROR(x, 7) ^ ROR(x, 18) ^ (x >> 3);
        u32 s1 = ROR(y, 17) ^ ROR(y, 19) ^ (y >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = h[0]; b = h[1]; c = h[2]; d = h[3]; e = h[4]; f = h[5]; g = h[6]; hh = h[7];
    for (i = 0; i < 64; i++) {
        t1 = hh + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + sha_k[i] + w[i];
        t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        hh = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

void sha256_init(struct sha256 *s)
{
    s->h[0] = 0x6a09e667; s->h[1] = 0xbb67ae85; s->h[2] = 0x3c6ef372; s->h[3] = 0xa54ff53a;
    s->h[4] = 0x510e527f; s->h[5] = 0x9b05688c; s->h[6] = 0x1f83d9ab; s->h[7] = 0x5be0cd19;
    s->len = 0;
}

void sha256_update(struct sha256 *s, const u8 *p, u64 n)
{
    u64 have = s->len & 63;
    s->len += n;
    if (have) {
        while (n > 0 && have < 64) { s->blk[have++] = *p++; n--; }
        if (have < 64) return;
        sha256_block(s->h, s->blk);
    }
    while (n >= 64) {
        sha256_block(s->h, p);
        p += 64;
        n -= 64;
    }
    have = 0;
    while (n > 0) { s->blk[have++] = *p++; n--; }
}

void sha256_final(struct sha256 *s, u8 out[32])
{
    u64 bits = s->len * 8;
    u64 have = s->len & 63;
    int i;
    s->blk[have++] = 0x80;
    if (have > 56) {
        while (have < 64) s->blk[have++] = 0;
        sha256_block(s->h, s->blk);
        have = 0;
    }
    while (have < 56) s->blk[have++] = 0;
    for (i = 0; i < 8; i++) s->blk[56 + i] = (u8)(bits >> (56 - 8 * i));
    sha256_block(s->h, s->blk);
    for (i = 0; i < 8; i++) {
        out[4 * i] = (u8)(s->h[i] >> 24);
        out[4 * i + 1] = (u8)(s->h[i] >> 16);
        out[4 * i + 2] = (u8)(s->h[i] >> 8);
        out[4 * i + 3] = (u8)s->h[i];
    }
}
