/* crypto_aes.c -- AES-128/256 encryption (FIPS 197), bitsliced and
 * constant-time: no lookup tables, no secret-dependent branches.
 *
 * Layout: four blocks at once in eight 64-bit words q[0..7].  q[i] holds bit
 * i of every state byte; within q[i], 16-bit lane `blk` holds block blk and
 * the byte in row r, column c (AES byte index 4c+r) sits at lane bit 4r+c.
 * With rows in nibbles, ShiftRows rotates each nibble and MixColumns rotates
 * each lane by whole nibbles.  The S-box is Boyar and Peralta's 113-gate
 * circuit ("A new combinational logic minimization technique with
 * applications to cryptology", 2009), evaluated on the eight bit planes.
 * Loading transposes 8x8 bit blocks with three swap-move stages.
 */
#include "crypto.h"

#define SWAPN(cl, ch, s, x, y) do {                                         \
        uint64_t a_ = (x), b_ = (y);                                         \
        (x) = (a_ & (uint64_t)(cl)) | ((b_ & (uint64_t)(cl)) << (s));       \
        (y) = ((a_ & (uint64_t)(ch)) >> (s)) | (b_ & (uint64_t)(ch));       \
    } while (0)
#define SWAP2(x, y) SWAPN(0x5555555555555555ULL, 0xAAAAAAAAAAAAAAAAULL, 1, x, y)
#define SWAP4(x, y) SWAPN(0x3333333333333333ULL, 0xCCCCCCCCCCCCCCCCULL, 2, x, y)
#define SWAP8(x, y) SWAPN(0x0F0F0F0F0F0F0F0FULL, 0xF0F0F0F0F0F0F0F0ULL, 4, x, y)

/* transpose: q[i] bit 8k+j <-> q[j] bit 8k+i (an involution) */
static void ortho(uint64_t *q)
{
    SWAP2(q[0], q[1]); SWAP2(q[2], q[3]); SWAP2(q[4], q[5]); SWAP2(q[6], q[7]);
    SWAP4(q[0], q[2]); SWAP4(q[1], q[3]); SWAP4(q[4], q[6]); SWAP4(q[5], q[7]);
    SWAP8(q[0], q[4]); SWAP8(q[1], q[5]); SWAP8(q[2], q[6]); SWAP8(q[3], q[7]);
}

/* lane bit of AES byte index b (row b&3, column b>>2) */
static const uint8_t POS[16] = { 0, 4, 8, 12, 1, 5, 9, 13, 2, 6, 10, 14, 3, 7, 11, 15 };

static void load4(uint64_t q[8], const uint8_t *in, int nb)
{
    for (int i = 0; i < 8; i++)
        q[i] = 0;
    for (int blk = 0; blk < nb; blk++)
        for (int b = 0; b < 16; b++) {
            int pos = 16 * blk + POS[b];
            q[pos & 7] |= (uint64_t)in[16 * blk + b] << (8 * (pos >> 3));
        }
    ortho(q);
}

static void store4(uint64_t q[8], uint8_t *out, int nb)
{
    ortho(q);
    for (int blk = 0; blk < nb; blk++)
        for (int b = 0; b < 16; b++) {
            int pos = 16 * blk + POS[b];
            out[16 * blk + b] = (uint8_t)(q[pos & 7] >> (8 * (pos >> 3)));
        }
}

static void sbox(uint64_t *q)
{
    uint64_t x0, x1, x2, x3, x4, x5, x6, x7;
    uint64_t y1, y2, y3, y4, y5, y6, y7, y8, y9, y10, y11, y12, y13, y14, y15, y16, y17, y18, y19, y20, y21;
    uint64_t z0, z1, z2, z3, z4, z5, z6, z7, z8, z9, z10, z11, z12, z13, z14, z15, z16, z17;
    uint64_t t0, t1, t2, t3, t4, t5, t6, t7, t8, t9, t10, t11, t12, t13, t14, t15, t16, t17, t18, t19;
    uint64_t t20, t21, t22, t23, t24, t25, t26, t27, t28, t29, t30, t31, t32, t33, t34, t35, t36, t37, t38, t39;
    uint64_t t40, t41, t42, t43, t44, t45, t46, t47, t48, t49, t50, t51, t52, t53, t54, t55, t56, t57, t58, t59;
    uint64_t t60, t61, t62, t63, t64, t65, t66, t67;
    uint64_t s0, s1, s2, s3, s4, s5, s6, s7;

    x0 = q[7]; x1 = q[6]; x2 = q[5]; x3 = q[4];
    x4 = q[3]; x5 = q[2]; x6 = q[1]; x7 = q[0];

    /* top linear transformation */
    y14 = x3 ^ x5; y13 = x0 ^ x6; y9 = x0 ^ x3; y8 = x0 ^ x5;
    t0 = x1 ^ x2; y1 = t0 ^ x7; y4 = y1 ^ x3; y12 = y13 ^ y14;
    y2 = y1 ^ x0; y5 = y1 ^ x6; y3 = y5 ^ y8; t1 = x4 ^ y12;
    y15 = t1 ^ x5; y20 = t1 ^ x1; y6 = y15 ^ x7; y10 = y15 ^ t0;
    y11 = y20 ^ y9; y7 = x7 ^ y11; y17 = y10 ^ y11; y19 = y10 ^ y8;
    y16 = t0 ^ y11; y21 = y13 ^ y16; y18 = x0 ^ y16;

    /* non-linear section */
    t2 = y12 & y15; t3 = y3 & y6; t4 = t3 ^ t2; t5 = y4 & x7;
    t6 = t5 ^ t2; t7 = y13 & y16; t8 = y5 & y1; t9 = t8 ^ t7;
    t10 = y2 & y7; t11 = t10 ^ t7; t12 = y9 & y11; t13 = y14 & y17;
    t14 = t13 ^ t12; t15 = y8 & y10; t16 = t15 ^ t12; t17 = t4 ^ t14;
    t18 = t6 ^ t16; t19 = t9 ^ t14; t20 = t11 ^ t16; t21 = t17 ^ y20;
    t22 = t18 ^ y19; t23 = t19 ^ y21; t24 = t20 ^ y18;

    t25 = t21 ^ t22; t26 = t21 & t23; t27 = t24 ^ t26; t28 = t25 & t27;
    t29 = t28 ^ t22; t30 = t23 ^ t24; t31 = t22 ^ t26; t32 = t31 & t30;
    t33 = t32 ^ t24; t34 = t23 ^ t33; t35 = t27 ^ t33; t36 = t24 & t35;
    t37 = t36 ^ t34; t38 = t27 ^ t36; t39 = t29 & t38; t40 = t25 ^ t39;

    t41 = t40 ^ t37; t42 = t29 ^ t33; t43 = t29 ^ t40; t44 = t33 ^ t37;
    t45 = t42 ^ t41;
    z0 = t44 & y15; z1 = t37 & y6; z2 = t33 & x7; z3 = t43 & y16;
    z4 = t40 & y1; z5 = t29 & y7; z6 = t42 & y11; z7 = t45 & y17;
    z8 = t41 & y10; z9 = t44 & y12; z10 = t37 & y3; z11 = t33 & y4;
    z12 = t43 & y13; z13 = t40 & y5; z14 = t29 & y2; z15 = t42 & y9;
    z16 = t45 & y14; z17 = t41 & y8;

    /* bottom linear transformation */
    t46 = z15 ^ z16; t47 = z10 ^ z11; t48 = z5 ^ z13; t49 = z9 ^ z10;
    t50 = z2 ^ z12; t51 = z2 ^ z5; t52 = z7 ^ z8; t53 = z0 ^ z3;
    t54 = z6 ^ z7; t55 = z16 ^ z17; t56 = z12 ^ t48; t57 = t50 ^ t53;
    t58 = z4 ^ t46; t59 = z3 ^ t54; t60 = t46 ^ t57; t61 = z14 ^ t57;
    t62 = t52 ^ t58; t63 = t49 ^ t58; t64 = z4 ^ t59; t65 = t61 ^ t62;
    t66 = z1 ^ t63; s0 = t59 ^ t63; s6 = t56 ^ ~t62; s7 = t48 ^ ~t60;
    t67 = t64 ^ t65; s3 = t53 ^ t66; s4 = t51 ^ t66; s5 = t47 ^ t65;
    s1 = t64 ^ ~s3; s2 = t55 ^ ~t67;

    q[7] = s0; q[6] = s1; q[5] = s2; q[4] = s3;
    q[3] = s4; q[2] = s5; q[1] = s6; q[0] = s7;
}

static void shift_rows(uint64_t *q)
{
    for (int i = 0; i < 8; i++) {
        uint64_t x = q[i];
        q[i] = (x & 0x000F000F000F000FULL)
             | ((x >> 1) & 0x0070007000700070ULL) | ((x << 3) & 0x0080008000800080ULL)
             | ((x >> 2) & 0x0300030003000300ULL) | ((x << 2) & 0x0C000C000C000C00ULL)
             | ((x >> 3) & 0x1000100010001000ULL) | ((x << 1) & 0xE000E000E000E000ULL);
    }
}

/* each 16-bit lane rotated so nibble r gets nibble r+1 (resp. r+2) */
static inline uint64_t rot1(uint64_t x)
{
    return ((x >> 4) & 0x0FFF0FFF0FFF0FFFULL) | ((x << 12) & 0xF000F000F000F000ULL);
}
static inline uint64_t rot2(uint64_t x)
{
    return ((x >> 8) & 0x00FF00FF00FF00FFULL) | ((x << 8) & 0xFF00FF00FF00FF00ULL);
}

static void mix_columns(uint64_t *q)
{
    uint64_t t[8], u[8];
    for (int i = 0; i < 8; i++) {
        uint64_t a = q[i], b = rot1(a), c = rot2(a), d = rot1(c);
        t[i] = a ^ b;
        u[i] = b ^ c ^ d;
    }
    /* out = 2*(a[r]^a[r+1]) ^ a[r+1] ^ a[r+2] ^ a[r+3]; 2* is xtime on the planes */
    q[0] = t[7] ^ u[0];
    q[1] = t[0] ^ t[7] ^ u[1];
    q[2] = t[1] ^ u[2];
    q[3] = t[2] ^ t[7] ^ u[3];
    q[4] = t[3] ^ t[7] ^ u[4];
    q[5] = t[4] ^ u[5];
    q[6] = t[5] ^ u[6];
    q[7] = t[6] ^ u[7];
}

static inline void add_round_key(uint64_t *q, const uint64_t *sk)
{
    for (int i = 0; i < 8; i++)
        q[i] ^= sk[i];
}

/* SubWord through the same circuit: byte k of x in plane bit k */
static uint32_t sub_word(uint32_t x)
{
    uint64_t q[8];
    uint32_t r = 0;
    for (int i = 0; i < 8; i++) {
        uint64_t v = 0;
        for (int k = 0; k < 4; k++)
            v |= (uint64_t)((x >> (8 * k + i)) & 1) << k;
        q[i] = v;
    }
    sbox(q);
    for (int i = 0; i < 8; i++)
        for (int k = 0; k < 4; k++)
            r |= (uint32_t)((q[i] >> k) & 1) << (8 * k + i);
    return r;
}

int crypto_aes_init(struct crypto_aes *a, const uint8_t *key, size_t klen)
{
    uint32_t w[60];
    int nk, nr, total;
    uint8_t rcon = 1;
    if (klen != 16 && klen != 32)
        return -EINVAL;
    nk = (int)klen / 4;
    nr = nk + 6;
    total = 4 * (nr + 1);
    for (int i = 0; i < nk; i++)
        w[i] = get_le32(key + 4 * i);           /* byte 0 in the low bits */
    for (int i = nk; i < total; i++) {
        uint32_t t = w[i - 1];
        if (i % nk == 0) {
            t = sub_word((t >> 8) | (t << 24)) ^ rcon;   /* RotWord in this byte order */
            rcon = (uint8_t)((rcon << 1) ^ (0x1b & -(rcon >> 7)));
        } else if (nk > 6 && i % nk == 4) {
            t = sub_word(t);
        }
        w[i] = w[i - nk] ^ t;
    }
    a->rounds = nr;
    for (int r = 0; r <= nr; r++) {
        uint8_t blk[64];
        for (int c = 0; c < 4; c++)
            put_le32(blk + 4 * c, w[4 * r + c]);
        for (int k = 1; k < 4; k++)
            memcpy(blk + 16 * k, blk, 16);
        load4(a->sk + 8 * r, blk, 4);
        crypto_wipe(blk, sizeof blk);
    }
    crypto_wipe(w, sizeof w);
    return 0;
}

void crypto_aes_encrypt4(const struct crypto_aes *a, uint8_t *blocks, int nb)
{
    uint64_t q[8];
    load4(q, blocks, nb);
    add_round_key(q, a->sk);
    for (int r = 1; r < a->rounds; r++) {
        sbox(q);
        shift_rows(q);
        mix_columns(q);
        add_round_key(q, a->sk + 8 * r);
    }
    sbox(q);
    shift_rows(q);
    add_round_key(q, a->sk + 8 * a->rounds);
    store4(q, blocks, nb);
}
