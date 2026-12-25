/* crypto.h -- the internal cryptography (not a contract header).
 *
 * Integer-only portable C: it builds in the kernel (-mgeneral-regs-only,
 * no libc, no libgcc) and on the host.  64x64->128 bit
 * products use unsigned __int128 multiplication (gcc emits `mul`; no libgcc
 * call); nothing divides 128-bit values.
 *
 * Everything that touches secret data (AES, GHASH, ChaCha20, Poly1305,
 * X25519, the DRBG) is constant-time: no secret-dependent branches or table
 * indices.  Signature VERIFICATION (RSA, ECDSA) works on public data and is
 * not constant-time.
 *
 * Users:  sha256_* is in
 * tls.h (a contract name), the rest carries the crypto_ prefix. */
#ifndef CRYPTO_H
#define CRYPTO_H
#include <stdint.h>
#include <stddef.h>
#include "tls.h"

/* ----------------------------------------------------------------- hashes */
struct crypto_sha512_ctx { uint64_t h[8]; uint64_t len; uint8_t buf[128]; uint32_t n; };
void crypto_sha512_init(struct crypto_sha512_ctx *c);
void crypto_sha384_init(struct crypto_sha512_ctx *c);
void crypto_sha512_update(struct crypto_sha512_ctx *c, const void *data, size_t n);
void crypto_sha512_final(struct crypto_sha512_ctx *c, uint8_t out[64]);
void crypto_sha384_final(struct crypto_sha512_ctx *c, uint8_t out[48]);

#define CRYPTO_HASH_MAX   64          /* bytes of the largest digest */
#define CRYPTO_BLOCK_MAX  128         /* bytes of the largest block */
union crypto_hash_ctx {
    struct sha256_ctx s256;
    struct crypto_sha512_ctx s512;
};
struct crypto_hash {
    const char *name;                 /* "sha256" */
    uint32_t out_len, block_len;
    void (*init)(union crypto_hash_ctx *c);
    void (*update)(union crypto_hash_ctx *c, const void *data, size_t n);
    void (*final)(union crypto_hash_ctx *c, uint8_t *out);
};
extern const struct crypto_hash crypto_sha256_desc, crypto_sha384_desc, crypto_sha512_desc;
extern const struct crypto_hash crypto_sha1_desc;   /* crypto_sha1.c: Alpine's checksums only */
void crypto_hash(const struct crypto_hash *h, const void *data, size_t n, uint8_t *out);

/* HMAC (RFC 2104) over any of the hashes */
struct crypto_hmac {
    const struct crypto_hash *h;
    union crypto_hash_ctx inner, outer;
};
void crypto_hmac_init(struct crypto_hmac *m, const struct crypto_hash *h, const void *key, size_t klen);
void crypto_hmac_update(struct crypto_hmac *m, const void *data, size_t n);
void crypto_hmac_final(struct crypto_hmac *m, uint8_t *out);
void crypto_hmac(const struct crypto_hash *h, const void *key, size_t klen,
                 const void *data, size_t n, uint8_t *out);
/* HKDF (RFC 5869).  prk is h->out_len bytes. */
void crypto_hkdf_extract(const struct crypto_hash *h, const void *salt, size_t slen,
                         const void *ikm, size_t ilen, uint8_t *prk);
int  crypto_hkdf_expand(const struct crypto_hash *h, const uint8_t *prk,
                        const void *info, size_t ilen, uint8_t *out, size_t olen);

/* TLS 1.3 HKDF-Expand-Label (RFC 8446 7.1): label without "tls13 ". */
int  crypto_hkdf_label(const struct crypto_hash *h, const uint8_t *secret, const char *label,
                       const void *ctx, size_t clen, uint8_t *out, size_t olen);

/* constant-time compare: 0 when equal */
int crypto_memneq(const void *a, const void *b, size_t n);
/* wipe that the compiler keeps */
void crypto_wipe(void *p, size_t n);

/* -------------------------------------------------------------------- AES
 * Bitsliced, constant-time (no tables), 4 blocks at a time in 8 64-bit
 * words.  128- or 256-bit keys. */
struct crypto_aes {
    int rounds;                       /* 10 or 14 */
    uint64_t sk[15 * 8];              /* bitsliced round keys */
};
int  crypto_aes_init(struct crypto_aes *a, const uint8_t *key, size_t klen);   /* 0 / -EINVAL */
/* Encrypt nblocks (1..4) 16-byte blocks in place. */
void crypto_aes_encrypt4(const struct crypto_aes *a, uint8_t *blocks, int nblocks);

/* AES-GCM (NIST SP 800-38D), 96-bit nonces only. */
struct crypto_gcm {
    struct crypto_aes aes;
    uint8_t h[16];
};
int  crypto_gcm_init(struct crypto_gcm *g, const uint8_t *key, size_t klen);
/* out = ciphertext (len bytes) then the 16-byte tag; in and out may be equal. */
void crypto_gcm_seal(const struct crypto_gcm *g, const uint8_t nonce[12],
                     const void *aad, size_t alen, const void *in, size_t len, uint8_t *out);
/* in = ciphertext then tag (len = ciphertext bytes); 0 and the plaintext,
 * or -1 when the tag does not match (out is then zeroed). */
int  crypto_gcm_open(const struct crypto_gcm *g, const uint8_t nonce[12],
                     const void *aad, size_t alen, const void *in, size_t len, uint8_t *out);
void crypto_ghash(uint8_t y[16], const uint8_t h[16], const void *data, size_t len);

/* ------------------------------------------------------ ChaCha20-Poly1305 */
void crypto_chacha20_block(const uint8_t key[32], uint32_t counter, const uint8_t nonce[12], uint8_t out[64]);
/* XOR the keystream starting at block `counter` into buf. */
void crypto_chacha20_xor(const uint8_t key[32], uint32_t counter, const uint8_t nonce[12],
                         uint8_t *buf, size_t len);
struct crypto_poly1305 {
    uint64_t r[3], h[3], pad[2];
    uint8_t buf[16];
    size_t n;
};
void crypto_poly1305_init(struct crypto_poly1305 *p, const uint8_t key[32]);
void crypto_poly1305_update(struct crypto_poly1305 *p, const void *data, size_t n);
void crypto_poly1305_final(struct crypto_poly1305 *p, uint8_t mac[16]);
void crypto_chachapoly_seal(const uint8_t key[32], const uint8_t nonce[12],
                            const void *aad, size_t alen, const void *in, size_t len, uint8_t *out);
int  crypto_chachapoly_open(const uint8_t key[32], const uint8_t nonce[12],
                            const void *aad, size_t alen, const void *in, size_t len, uint8_t *out);

/* ----------------------------------------------------------------- X25519 */
/* out = scalar * point (RFC 7748).  Returns -1 when the result is all
 * zeros (a low-order point), else 0. */
int  crypto_x25519(uint8_t out[32], const uint8_t scalar[32], const uint8_t point[32]);
void crypto_x25519_base(uint8_t out[32], const uint8_t scalar[32]);

/* --------------------------------------------------------- big integers
 * Unsigned, little-endian 64-bit limbs.  Only what RSA and ECC verification
 * need: Montgomery multiplication for odd moduli. */
#define CRYPTO_BN_MAX_LIMBS 64        /* 4096 bits */
typedef uint64_t crypto_limb;
struct crypto_mont {
    int n;                            /* limbs */
    crypto_limb m[CRYPTO_BN_MAX_LIMBS];
    crypto_limb rr[CRYPTO_BN_MAX_LIMBS];   /* R^2 mod m */
    crypto_limb m0inv;                /* -m^-1 mod 2^64 */
};
/* m: big-endian bytes, must be odd and > 1.  0 / -EINVAL. */
int  crypto_mont_init(struct crypto_mont *M, const uint8_t *m, size_t mlen);
void crypto_mont_mul(const struct crypto_mont *M, crypto_limb *r, const crypto_limb *a, const crypto_limb *b);
/* big-endian bytes <-> limbs (n limbs); from_bytes returns -1 if it does not fit */
int  crypto_bn_from_bytes(crypto_limb *r, int n, const uint8_t *b, size_t len);
void crypto_bn_to_bytes(const crypto_limb *a, int n, uint8_t *b, size_t len);
int  crypto_bn_cmp(const crypto_limb *a, const crypto_limb *b, int n);   /* -1 0 1 */
int  crypto_bn_is_zero(const crypto_limb *a, int n);
/* r = a^e mod m, a < m; e big-endian bytes.  a, r in normal (not Montgomery) form. */
void crypto_bn_modexp(const struct crypto_mont *M, crypto_limb *r, const crypto_limb *a,
                      const uint8_t *e, size_t elen);

/* -------------------------------------------------------------------- RSA */
#define CRYPTO_RSA_PKCS1 1
#define CRYPTO_RSA_PSS   2            /* salt length = hash length (TLS 1.3) */
#define CRYPTO_RSA_PSS_ANY 3          /* any salt length (certificates) */
/* Verify sig over the message hash `hash` (h->out_len bytes).  n, e
 * big-endian.
 * 0 = valid, -1 = invalid, -EINVAL = unsupported key. */
int crypto_rsa_verify(const uint8_t *n, size_t nlen, const uint8_t *e, size_t elen,
                      int padding, const struct crypto_hash *h, const uint8_t *hash,
                      const uint8_t *sig, size_t slen);

/* ------------------------------------------------------------- EC, ECDSA */
#define CRYPTO_EC_P256 1
#define CRYPTO_EC_P384 2
/* pub: uncompressed point 04||X||Y.  sig: DER ECDSA-Sig-Value.  hash: any
 * length (truncated to the order's bit length).  0 valid, -1 invalid,
 * -EINVAL bad key or curve. */
int crypto_ecdsa_verify(int curve, const uint8_t *pub, size_t publen,
                        const uint8_t *hash, size_t hlen, const uint8_t *sig, size_t slen);
/* ECDH on P-256 / P-384 (key shares).  priv: a big-endian scalar of the
 * curve's size (32 / 48 bytes), 1 <= priv < n; pub: 04||X||Y (65 / 97
 * bytes); shared: the X coordinate (32 / 48 bytes).  0, or -1 for a bad
 * scalar, a point off the curve or the point at infinity. */
int crypto_ec_pubkey(int curve, uint8_t *pub, const uint8_t *priv);
int crypto_ec_ecdh(int curve, uint8_t *shared, const uint8_t *priv, const uint8_t *peer, size_t plen);
#define crypto_p256_ecdh(shared, priv, peer, plen) crypto_ec_ecdh(CRYPTO_EC_P256, shared, priv, peer, plen)
/* a fresh P-256 key pair from rng_bytes (tests) */
int crypto_p256_keygen(uint8_t pub[65], uint8_t priv[32]);

#endif /* CRYPTO_H */
