/* tls.h -- contract: TLS clients over net.h TCP sockets, the
 * kernel's random numbers, and the hashes other packages may want.
 *
 * Provider: lib/net/tls.c, kernel/crypto_*.c, lib/net/x509.c,
 *           tools/mkcerts.py -> data/etc/ssl/certs/ca-certificates.crt.
 * Users:    https:, curl/wget, rng for TCP initial
 *           sequence numbers, DNS ids, DHCP xids, /dev/urandom via
 *           the own device node, anyone needing SHA-256.
 *
 * PROTOCOL: TLS 1.3 (RFC 8446) client: X25519 key share (secp256r1 too if
 * cheap), TLS_AES_128_GCM_SHA256, TLS_CHACHA20_POLY1305_SHA256 and
 * TLS_AES_256_GCM_SHA384; certificate signatures RSA PKCS#1 v1.5 and
 * RSA-PSS (2048-4096 bit) and ECDSA P-256 and P-384 (Let's Encrypt's
 * ECDSA chains have P-384 intermediates); SNI; ALPN "http/1.1".  TLS 1.2
 * (ECDHE + AES-GCM) only if cheap.  No session resumption, no 0-RTT, no
 * client certificates.
 *
 * VERIFICATION: the chain must end at a root in
 * /etc/ssl/certs/ca-certificates.crt (PEM, filtered from the host's bundle
 * by tools/mkcerts.py, loaded on first use); signatures, validity dates
 * (clock_time(); before an NTP sync a wrong RTC can make this fail with
 * TLS_E_CERT_DATE, so allow 1 day of slack), basicConstraints CA:TRUE on
 * issuers, the host name against subjectAltName DNS names (one leftmost
 * "*" label) or IP addresses.
 *
 * Blocking like net.h: task context only (-EAGAIN on task 0).
 * Everything here is integer-only C (-mgeneral-regs-only): no AES-NI or
 * other SIMD this round. */
#ifndef TLS_H
#define TLS_H
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "net.h"

/* errors (negative; also -errno values from net.h may come back) */
#define TLS_E_HANDSHAKE     (-1000)   /* the peer's messages made no sense */
#define TLS_E_ALERT         (-1001)   /* the peer sent a fatal alert */
#define TLS_E_UNSUPPORTED   (-1002)   /* no common version / cipher / group / signature scheme */
#define TLS_E_CERT_UNTRUSTED (-1003)  /* chain does not reach a trusted root */
#define TLS_E_CERT_DATE     (-1004)   /* expired or not yet valid */
#define TLS_E_CERT_NAME     (-1005)   /* host name not in the certificate */
#define TLS_E_CERT_BAD      (-1006)   /* unparsable certificate or bad signature */
#define TLS_E_MAC           (-1007)   /* record authentication failed */
#define TLS_E_CLOSED        (-1008)   /* use after close */

#define TLS_VERIFY_PEER  1            /* the default: full verification */
#define TLS_VERIFY_NONE  0            /* curl -k only; logs "tls: WARNING verification off" */

typedef struct tls_conn tls_conn;

/* Seed the RNG, nothing else (the CA store loads on first use).  Logs
 * "rng: seeded from RDSEED|RDRAND|jitter".  Called from kern_main. */
int tls_init(void);

/* Handshake over an already connected TCP socket.  host_name goes into SNI
 * and is checked against the certificate (0 = no SNI, no name check; only
 * with TLS_VERIFY_NONE).  Returns a connection, or 0 with *err set.  Logs
 * "tls: <host> TLS1.3 <cipher> <group> cert <subject CN> ok" or
 * "tls: <host> failed: <tls_strerror>". */
tls_conn *tls_connect(net_sock s, const char *host_name, int verify, uint32_t timeout_ms, int *err);
/* Write all n bytes (records of up to 16 KiB): n or a negative error. */
ssize_t tls_write(tls_conn *c, const void *buf, size_t n);
/* > 0 bytes, 0 at close_notify or a clean TCP close, or a negative error
 * (-ETIMEDOUT after timeout_ms; 0 = forever). */
ssize_t tls_read(tls_conn *c, void *buf, size_t n, uint32_t timeout_ms);
/* Send close_notify and free c.  The socket stays open (net_close it). */
int  tls_close(tls_conn *c);

struct tls_info {
    int  version;                     /* 0x0304 TLS 1.3, 0x0303 TLS 1.2 */
    char cipher[40];                  /* "TLS_AES_128_GCM_SHA256" */
    char group[16];                   /* "x25519" */
    char sigalg[32];                  /* "ecdsa_secp256r1_sha256" */
    char subject[128];                /* the leaf's subject CN */
    char issuer[128];                 /* the leaf's issuer CN */
    int64_t not_before, not_after;    /* UNIX seconds */
    int  verified;                    /* 1 if verification ran and passed */
    char alpn[16];
};
int  tls_get_info(tls_conn *c, struct tls_info *out);
const char *tls_strerror(int err);    /* also handles -errno */

/* -------------------------------------------------------------- randomness
 * A ChaCha20 DRBG, seeded from RDSEED/RDRAND when the CPU has them (the
 * test laptop does; QEMU's default CPU does not), else from TSC jitter, the RTC,
 * the MAC addresses and boot timing; reseeded from RDRAND when present.
 * Any CPU (one spinlock). */
void     rng_bytes(void *buf, size_t n);
uint32_t rng_u32(void);
int      rng_hw(void);               /* 1 if a hardware source seeded it */

/* ------------------------------------------------------------- hashes */
struct sha256_ctx { uint32_t h[8]; uint64_t len; uint8_t buf[64]; uint32_t n; };
void sha256_init(struct sha256_ctx *c);
void sha256_update(struct sha256_ctx *c, const void *data, size_t n);
void sha256_final(struct sha256_ctx *c, uint8_t out[32]);
void sha256(const void *data, size_t n, uint8_t out[32]);

#endif /* TLS_H */
