/* rng.h -- internal: the DRBG behind tls.h's rng_bytes, exposed so
 * TLS replay tests can run a connection on a private, seeded generator.
 * (Not a contract header; rng_bytes/rng_u32/rng_hw are in tls.h.) */
#ifndef RNG_H
#define RNG_H
#include <stdint.h>
#include <stddef.h>

struct rng_drbg { uint8_t key[32]; };
void rng_drbg_seed(struct rng_drbg *d, const void *seed, size_t n);
void rng_drbg_mix(struct rng_drbg *d, const void *data, size_t n);
void rng_drbg_bytes(struct rng_drbg *d, void *buf, size_t n);

int  rng_init(void);                  /* seeds the global DRBG; logs the source */
const char *rng_source(void);         /* "RDSEED", "RDRAND" or "jitter" */
void rng_add_entropy(const void *data, size_t n);

#endif /* RNG_H */
