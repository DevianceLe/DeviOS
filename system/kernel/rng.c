/* rng.c -- the kernel's random numbers (tls.h): a ChaCha20 DRBG with fast
 * key erasure, seeded from RDSEED/RDRAND when CPUID has them, else from
 * TSC jitter, the RTC, the NICs' MAC addresses and boot timing; reseeded
 * from RDRAND as it runs.  Any CPU (one spinlock).
 *
 * Each request runs ChaCha20 under the current key with a zero nonce from
 * block 0; the first 32 bytes of keystream become the next key, the rest is
 * output.  So a key is never used twice and old outputs cannot be
 * recomputed from the state.
 *
 * Log: "rng: seeded from RDSEED" / "rng: seeded from RDRAND" /
 *      "rng: no RDRAND, seeded from jitter (weak)".
 */
#include "crypto.h"
#include "rng.h"
#include "debug.h"
#include "clock.h"
#include "net.h"

#ifndef DV_RING3      /* ring-3 builds (dv-browser) take getrandom, below */
static struct rng_drbg g_rng;
static kspinlock rng_lock = KSPINLOCK_INIT;
static int rng_seeded, rng_hw_src;      /* rng_hw_src: 0 none, 1 RDRAND, 2 RDSEED */
static int has_rdrand, has_rdseed;
static uint32_t rng_calls;

static void cpuid(uint32_t leaf, uint32_t sub, uint32_t r[4])
{
    __asm__ volatile ("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(leaf), "c"(sub));
}

static inline uint64_t rdtsc64(void)
{
    uint32_t lo, hi;
    __asm__ volatile ("rdtsc" : "=a"(lo), "=d"(hi));
    return (uint64_t)hi << 32 | lo;
}

static int rdrand64(uint64_t *v)
{
    for (int i = 0; i < 10; i++) {
        uint8_t ok;
        __asm__ volatile ("rdrand %0; setc %1" : "=r"(*v), "=qm"(ok) :: "cc");
        if (ok)
            return 1;
    }
    return 0;
}

static int rdseed64(uint64_t *v)
{
    for (int i = 0; i < 100; i++) {
        uint8_t ok;
        __asm__ volatile ("rdseed %0; setc %1" : "=r"(*v), "=qm"(ok) :: "cc");
        if (ok)
            return 1;
        __asm__ volatile ("pause");
    }
    return 0;
}

#endif /* !DV_RING3 */

/* ---------------------------------------------------------------- DRBG */
void rng_drbg_seed(struct rng_drbg *d, const void *seed, size_t n)
{
    struct sha256_ctx c;
    sha256_init(&c);
    sha256_update(&c, "deviance-rng-v1", 15);
    sha256_update(&c, seed, n);
    sha256_final(&c, d->key);
    crypto_wipe(&c, sizeof c);
}

void rng_drbg_mix(struct rng_drbg *d, const void *data, size_t n)
{
    struct sha256_ctx c;
    sha256_init(&c);
    sha256_update(&c, d->key, 32);
    sha256_update(&c, data, n);
    sha256_final(&c, d->key);
    crypto_wipe(&c, sizeof c);
}

void rng_drbg_bytes(struct rng_drbg *d, void *buf, size_t n)
{
    static const uint8_t nonce[12];
    uint8_t blk[64], *out = (uint8_t *)buf;
    uint32_t ctr = 0;
    crypto_chacha20_block(d->key, ctr++, nonce, blk);
    memcpy(d->key, blk, 32);
    {
        size_t k = n < 32 ? n : 32;
        memcpy(out, blk + 32, k);
        out += k;
        n -= k;
    }
    while (n) {
        size_t k = n < 64 ? n : 64;
        crypto_chacha20_block(d->key, ctr++, nonce, blk);
        /* the new key above came from block 0 of the OLD key; these blocks
         * use the new key from counter 1 on, so key 0 and these never meet */
        memcpy(out, blk, k);
        out += k;
        n -= k;
        if (ctr == 0x10000) {                  /* rekey every 4 MiB */
            crypto_chacha20_block(d->key, 0, nonce, blk);
            memcpy(d->key, blk, 32);
            ctr = 1;
        }
    }
    /* never leave the key used for this output in the state */
    crypto_chacha20_block(d->key, 0, nonce, blk);
    memcpy(d->key, blk, 32);
    crypto_wipe(blk, sizeof blk);
}

#ifdef DV_RING3
/* ring 3 : the kernel's getrandom (its own DRBG) */
#include "dvsys.h"
int rng_init(void) { return 0; }
void rng_bytes(void *buf, size_t n)
{
    uint8_t *p = (uint8_t *)buf;
    while (n) {
        long r = dv_syscall(318, (long)p, (long)(n > 256 ? 256 : n), 0, 0, 0, 0);
        if (r <= 0) continue;
        p += r;
        n -= (size_t)r;
    }
}
uint32_t rng_u32(void) { uint32_t v; rng_bytes(&v, sizeof v); return v; }
int rng_hw(void) { return 1; }
const char *rng_source(void) { return "getrandom"; }
void rng_add_entropy(const void *data, size_t n) { (void)data; (void)n; }
#else
/* ------------------------------------------------------------ seeding */
static uint8_t cmos_read(uint8_t reg)
{
#ifndef RNG_HOST
    uint8_t v;
    __asm__ volatile ("outb %0, $0x70" :: "a"(reg));
    __asm__ volatile ("inb $0x71, %0" : "=a"(v));
    return v;
#else
    (void)reg;
    return 0;
#endif
}

/* TSC deltas around a small memory-touching loop: the low bits vary with
 * caches, interrupts, SMIs and the host (weak, but better than nothing) */
static void gather_jitter(struct sha256_ctx *pool, int samples)
{
    static volatile uint8_t scratch[4096];
    uint64_t prev = rdtsc64(), acc = 0;
    for (int i = 0; i < samples; i++) {
        for (int k = 0; k < 64; k++)
            scratch[(k * 67 + i * 13 + (int)(prev & 63)) & 4095] += (uint8_t)k;
        uint64_t now = rdtsc64();
        acc = (acc << 5 | acc >> 59) ^ (now - prev);
        prev = now;
        if ((i & 7) == 7)
            sha256_update(pool, &acc, sizeof acc);
    }
}

int rng_init(void)
{
    struct sha256_ctx pool;
    uint32_t r[4];
    uint64_t v;
    int got = 0, src = 0;
    if (rng_seeded)
        return 0;
    cpuid(0, 0, r);
    if (r[0] >= 1) {
        cpuid(1, 0, r);
        has_rdrand = (r[2] >> 30) & 1;
    }
    cpuid(0, 0, r);
    if (r[0] >= 7) {
        cpuid(7, 0, r);
        has_rdseed = (r[1] >> 18) & 1;
    }
    sha256_init(&pool);
    v = rdtsc64();
    sha256_update(&pool, &v, sizeof v);
    if (has_rdseed) {
        for (int i = 0; i < 8; i++)
            if (rdseed64(&v)) {
                sha256_update(&pool, &v, sizeof v);
                got++;
            }
        if (got >= 4)
            src = 2;
    }
    if (!src && has_rdrand) {
        got = 0;
        for (int i = 0; i < 8; i++)
            if (rdrand64(&v)) {
                sha256_update(&pool, &v, sizeof v);
                got++;
            }
        if (got >= 4)
            src = 1;
    }
    /* always mixed in: the RTC, MACs, the clocks, jitter */
    {
        uint8_t rtc[10];
        static const uint8_t regs[10] = { 0, 2, 4, 6, 7, 8, 9, 0x0a, 0x0b, 0x32 };
        for (int i = 0; i < 10; i++)
            rtc[i] = cmos_read(regs[i]);
        sha256_update(&pool, rtc, sizeof rtc);
    }
    for (int i = 0; i < net_if_count() && i < NET_IF_MAX; i++) {
        struct net_ifinfo inf;
        if (!net_if_info(i, &inf))
            sha256_update(&pool, inf.mac, 6);
    }
    v = clock_ns();
    sha256_update(&pool, &v, sizeof v);
    gather_jitter(&pool, src ? 256 : 8192);
    v = rdtsc64();
    sha256_update(&pool, &v, sizeof v);
    {
        uint8_t seed[32];
        sha256_final(&pool, seed);
        kspin_lock(&rng_lock);
        rng_drbg_seed(&g_rng, seed, sizeof seed);
        rng_hw_src = src;
        rng_seeded = 1;
        kspin_unlock(&rng_lock);
        crypto_wipe(seed, sizeof seed);
    }
    crypto_wipe(&pool, sizeof pool);
    if (src == 2)
        klog(KLOG_INFO, "rng: seeded from RDSEED");
    else if (src == 1)
        klog(KLOG_INFO, "rng: seeded from RDRAND");
    else
        klog(KLOG_WARN, "rng: no RDRAND, seeded from jitter (weak)");
    return 0;
}

void rng_bytes(void *buf, size_t n)
{
    if (!rng_seeded)
        rng_init();
    kspin_lock(&rng_lock);
    if (++rng_calls % 256 == 0 || n >= 65536) {
        uint64_t v[4];
        int k = 0;
        if (has_rdrand)
            for (int i = 0; i < 4; i++)
                k += rdrand64(&v[i]);
        if (k < 4) {
            v[0] = rdtsc64();
            k = 1;
        }
        rng_drbg_mix(&g_rng, v, (size_t)k * 8);
        crypto_wipe(v, sizeof v);
    }
    rng_drbg_bytes(&g_rng, buf, n);
    kspin_unlock(&rng_lock);
}

uint32_t rng_u32(void)
{
    uint32_t v;
    rng_bytes(&v, sizeof v);
    return v;
}

int rng_hw(void)
{
    return rng_hw_src != 0;
}

const char *rng_source(void)
{
    return rng_hw_src == 2 ? "RDSEED" : rng_hw_src == 1 ? "RDRAND" : "jitter";
}

/* /dev/random and /dev/urandom writes: mixed in, credited nothing */
void rng_add_entropy(const void *data, size_t n)
{
    kspin_lock(&rng_lock);
    rng_drbg_mix(&g_rng, data, n);
    kspin_unlock(&rng_lock);
}
#endif /* DV_RING3 */
