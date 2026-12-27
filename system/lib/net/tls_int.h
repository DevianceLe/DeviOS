/* Not a contract header (tls.h is). tls_connect_ex() runs the same handshake as tls_connect() but lets a
 * test supply the transport (a recorded server, a fuzzer), a private seeded DRBG (so a replayed ClientHello
 * is byte-identical to the recorded one) and a fixed time for certificate dates. */
#ifndef TLS_INT_H
#define TLS_INT_H
#include "tls.h"
#include "rng.h"

struct tls_io {
    void *ctx;
    /* all n bytes, n or -errno */
    ssize_t (*send)(void *ctx, const void *buf, size_t n);
    /* > 0 bytes, 0 at EOF, -ETIMEDOUT after timeout_ms (0 = forever), -errno */
    ssize_t (*recv)(void *ctx, void *buf, size_t n, uint32_t timeout_ms);
};

struct tls_opts {
    const struct tls_io *io;          /* 0: the net_sock */
    struct rng_drbg *drbg;            /* 0: rng_bytes */
    int64_t now;                      /* 0: clock_time() */
    int quiet;                        /* 1: no "tls: ..." log lines */
};

tls_conn *tls_connect_ex(net_sock s, const char *host_name, int verify, uint32_t timeout_ms,
                         const struct tls_opts *o, int *err);

/* What the last handshake of c saw, for tlsget's report: chain length and
 * the root's CN. */
int tls_chain_info(tls_conn *c, int *depth, char *root, size_t cap, char *chain, size_t chain_cap);

/* host fuzzing (test/tls/host only): when set, called on every
 * complete handshake message (header included) before it is parsed */
extern void (*tls_fuzz_hs_hook)(uint8_t *msg, size_t len);

/* /dev/random, /dev/urandom, the in-OS self-tests and the tlsclient
 * command (tls_test.c); tls_init calls it */
void tls_selftests_register(void);

/* a recorded session (tls_test.c; format there) */
struct tls_replay {
    int64_t now;
    const uint8_t *seed;  size_t seed_len;
    char host[256];
    const uint8_t *req;   size_t req_len;
    const uint8_t *srv;   size_t srv_len;
    uint8_t client_hash[32];
    uint32_t pt_len;
    uint8_t pt_hash[32];
};
struct tls_replay_result {
    int rc;
    uint64_t handshake_us;
    struct tls_info info;
    int depth;
    char root[64], chain[256];
    uint32_t pt_len;
    int pt_match, client_match;
    char first_line[64];
};
int tls_replay_parse(const uint8_t *b, size_t n, struct tls_replay *r);
/* full = 0: handshake only; 1: also send the request and read to the end */
int tls_replay_run(const struct tls_replay *r, int full, int quiet, struct tls_replay_result *res);

#endif /* TLS_INT_H */
