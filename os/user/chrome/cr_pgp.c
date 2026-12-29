/* cr_pgp.c -- Google's signature on its repository for Chrome, checked the way apt checks it with gpgv: the detached OpenPGP signature `Release.gpg` over
 * the file `Release` (RFC 4880, a version 4 signature of a binary document, RSA, SHA-256 or SHA-512), by one of the keys of Google's Linux package signing
 * key that cr_keys.h carries (tools/chrome/mkkeys.py writes it from Google's key file; docs/chrome.md says how that file was checked).
 *
 * What it takes: binary or ASCII-armoured, several signatures in one file (one good one is enough, as for gpgv).  What it refuses: another kind of signature,
 * another algorithm, a key it does not have, a key that had expired when it signed or has expired now (when the clock can be believed), a signature that has
 * expired, a critical part of the signature it does not know.  Everything it reads is looked at before it is used: the file comes from the network. */
#ifndef PGP_KEYS
#include "chrome.h"
#include "cr_keys.h"
#define PGP_KEYS  cr_keys
#define PGP_KEY   cr_key
#define PGP_WHO   "Google's"
#define PGP_CHECK cr_pgp_check
#endif
#include "crypto.h"

static int unb64(const uint8_t *s, size_t n, uint8_t *out, size_t cap, size_t *got)
{
    uint32_t acc = 0;
    int bits = 0;
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        int c = s[i], v;
        if (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
        else if (c >= '0' && c <= '9') v = c - '0' + 52;
        else if (c == '+') v = 62;
        else if (c == '/') v = 63;
        else if (c == '=' || c == '\r' || c == '\n' || c == ' ') continue;
        else return -1;
        acc = acc << 6 | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (k >= cap) return -1;
            out[k++] = (uint8_t)(acc >> bits);
        }
    }
    *got = k;
    return 0;
}

/* "-----BEGIN PGP SIGNATURE-----", headers and an empty line (or none), base64 lines, "=" and its checksum, "-----END ...": the base64 lines, decoded */
static int dearmour(const uint8_t *s, size_t n, uint8_t *out, size_t cap, size_t *got)
{
    static const char begin[] = "-----BEGIN PGP SIGNATURE-----";
    size_t i = 0, l, from = 0, to = 0;
    int line = 0, heads = 1;
    if (n < sizeof begin - 1 || memcmp(s, begin, sizeof begin - 1)) return -1;
    for (; i < n; i = l + 1, line++) {                          /* i: the start of a line, l: its end */
        for (l = i; l < n && s[l] != '\n'; l++) { }
        size_t e = l > i && s[l - 1] == '\r' ? l - 1 : l;
        if (!line) continue;
        if (heads) {
            int colon = 0;
            for (size_t j = i; j < e; j++) if (s[j] == ':') colon = 1;
            if (colon) continue;                                /* Version: ..., Hash: ... */
            heads = 0;
            if (e == i) continue;                               /* the empty line after them */
        }
        if (e == i) continue;
        if (s[i] == '=' || s[i] == '-') break;                  /* the checksum, the end */
        if (!from) from = i;
        to = e;
    }
    if (!from) return -1;
    return unb64(s + from, to - from, out, cap, got);           /* line ends between are skipped by unb64 */
}

static const struct crypto_hash *hash_of(int algo)
{
    return algo == 8 ? &crypto_sha256_desc : algo == 9 ? &crypto_sha384_desc : algo == 10 ? &crypto_sha512_desc : 0;
}

static void hexn(const uint8_t *b, int n, char *out)          /* out has room for 2n + 1 */
{
    static const char hx[] = "0123456789ABCDEF";
    for (int i = 0; i < n; i++) { out[2 * i] = hx[b[i] >> 4]; out[2 * i + 1] = hx[b[i] & 15]; }
    out[2 * n] = 0;
}

/* one signature packet's body: 0 good, else why not */
static const char *one(const uint8_t *msg, size_t n, const uint8_t *p, size_t len)
{
    char fpr[41] = "", kid[17] = "";
    int64_t made = 0, lasts = 0;
    if (len < 10 || p[0] != 4) return "a signature of another version";
    if (p[1] != 0x00) return "a signature of another kind";
    if (p[2] != 1 && p[2] != 3) return "a signature with another algorithm";
    const struct crypto_hash *h = hash_of(p[3]);
    if (!h) return "a signature with another hash";
    size_t hl = (size_t)p[4] << 8 | p[5];
    if (6 + hl + 2 > len) return "a broken signature";
    for (int part = 0; part < 2; part++) {                      /* the hashed subpackets, then the others */
        const uint8_t *s = part ? p + 8 + hl : p + 6;
        size_t sl = part ? (size_t)p[6 + hl] << 8 | p[7 + hl] : hl;
        if ((size_t)(s - p) + sl > len) return "a broken signature";
        for (size_t i = 0; i < sl; ) {
            size_t l = s[i++];
            if (l >= 192 && l < 255) { if (i >= sl) return "a broken signature"; l = ((l - 192) << 8) + s[i++] + 192; }
            else if (l == 255) { if (i + 4 > sl) return "a broken signature"; l = (size_t)s[i] << 24 | (size_t)s[i + 1] << 16 | (size_t)s[i + 2] << 8 | s[i + 3]; i += 4; }
            if (!l || l > sl - i) return "a broken signature";
            int type = s[i] & 127, crit = s[i] & 128;
            const uint8_t *d = s + i + 1;
            size_t dl = l - 1;
            if (type == 2 && dl == 4 && !part) made = (int64_t)((uint32_t)d[0] << 24 | (uint32_t)d[1] << 16 | (uint32_t)d[2] << 8 | d[3]);
            else if (type == 3 && dl == 4 && !part) lasts = (int64_t)((uint32_t)d[0] << 24 | (uint32_t)d[1] << 16 | (uint32_t)d[2] << 8 | d[3]);
            else if (type == 33 && dl == 21 && d[0] == 4) hexn(d + 1, 20, fpr);
            else if (type == 16 && dl == 8) hexn(d, 8, kid);
            else if (crit && !part) return "a signature with a critical part that is not known";
            i += l;
        }
    }
    size_t o = 8 + hl + ((size_t)p[6 + hl] << 8 | p[7 + hl]);
    if (o + 4 > len) return "a broken signature";
    const uint8_t *left = p + o;
    size_t bits = (size_t)p[o + 2] << 8 | p[o + 3], sl = (bits + 7) / 8;
    const uint8_t *sig = p + o + 4;
    if (!sl || o + 4 + sl > len || sl > 512) return "a broken signature";
    if (!made) return "a signature without a date";

    const struct PGP_KEY *k = 0;
    for (unsigned i = 0; i < KARRAY_SIZE(PGP_KEYS) && !k; i++) {
        if (fpr[0] && !strcmp(fpr, PGP_KEYS[i].fpr)) k = &PGP_KEYS[i];
        else if (!fpr[0] && kid[0] && !strcmp(kid, PGP_KEYS[i].fpr + 24)) k = &PGP_KEYS[i];
    }
    if (!k) return "signed with a key that is not " PGP_WHO;
    int64_t now = clock_time();
    if (made < k->made) return "signed before " PGP_WHO " key was made";
    if (k->expires && made > k->expires) return "signed with an expired key of " PGP_WHO;
    if (now > k->made && k->expires && now > k->expires) return "signed with a key of " PGP_WHO " that has expired";       /* a clock far behind: not believed */
    if (lasts && now > made && now > made + lasts) return "the signature has expired";

    union crypto_hash_ctx c;
    uint8_t dig[CRYPTO_HASH_MAX], tail[6] = { 4, 0xFF, (uint8_t)((6 + hl) >> 24), (uint8_t)((6 + hl) >> 16), (uint8_t)((6 + hl) >> 8), (uint8_t)(6 + hl) };
    h->init(&c);
    h->update(&c, msg, n);
    h->update(&c, p, 6 + hl);
    h->update(&c, tail, 6);
    h->final(&c, dig);
    if (dig[0] != left[0] || dig[1] != left[1]) return "the signature does not fit the file";
    if (crypto_rsa_verify(k->n, k->nlen, k->e, k->elen, CRYPTO_RSA_PKCS1, h, dig, sig, sl)) return "the signature does not fit the file";
    return 0;
}

const char *PGP_CHECK(const uint8_t *msg, size_t n, const uint8_t *sig, size_t slen)
{
    static uint8_t bin[16384];
    const char *why = "no signature";
    if (slen > sizeof bin * 2) return "the signature file is too big";
    if (slen && sig[0] == '-') {
        size_t got = 0;
        if (dearmour(sig, slen, bin, sizeof bin, &got)) return "the signature file is broken";
        sig = bin;
        slen = got;
    } else if (slen > sizeof bin) return "the signature file is too big";
    for (size_t i = 0; i < slen; ) {
        uint8_t c = sig[i++];
        size_t len, tag;
        if (!(c & 0x80)) return "the signature file is broken";
        if (c & 0x40) {
            tag = c & 63;
            if (i >= slen) return "the signature file is broken";
            len = sig[i++];
            if (len >= 192 && len < 224) { if (i >= slen) return "the signature file is broken"; len = ((len - 192) << 8) + sig[i++] + 192; }
            else if (len == 255) { if (i + 4 > slen) return "the signature file is broken"; len = (size_t)sig[i] << 24 | (size_t)sig[i + 1] << 16 | (size_t)sig[i + 2] << 8 | sig[i + 3]; i += 4; }
            else if (len >= 224) return "the signature file is broken";
        } else {
            tag = (c >> 2) & 15;
            int lt = c & 3;
            if (lt == 3) return "the signature file is broken";
            size_t w = lt == 0 ? 1 : lt == 1 ? 2 : 4;
            if (i + w > slen) return "the signature file is broken";
            len = 0;
            for (size_t j = 0; j < w; j++) len = len << 8 | sig[i + j];
            i += w;
        }
        if (len > slen - i) return "the signature file is broken";
        if (tag == 2) {
            const char *r = one(msg, n, sig + i, len);
            if (!r) return 0;
            why = r;
        }
        i += len;
    }
    return why;
}
