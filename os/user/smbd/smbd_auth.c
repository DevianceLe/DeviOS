/* smbd_auth.c -- dv-smbd's sign-in (smbd.h): NTLMSSP (MS-NLMP) as anonymous or guest, raw (as Linux's cifs and our smbfs send it) or inside
 * SPNEGO (MS-SPNG, RFC 4178: smbclient, Windows).  Nothing is checked and nothing is kept: every sign-in becomes the guest, a session
 * without a key, so nothing is signed or sealed.  No user name, domain or workstation is read out of the messages, let alone logged.
 * The challenge carries no MsvAvTimestamp, so clients do not add a MIC (which would want a key this server never has). */
#include "smbd.h"

static const uint8_t ntlm_oid[12] = { 0x06, 0x0a, 0x2b, 0x06, 0x01, 0x04, 0x01, 0x82, 0x37, 0x02, 0x02, 0x0a };   /* 1.3.6.1.4.1.311.2.2.10 */
/* NegTokenInit: the SPNEGO OID and [0] { [0] mechTypes { NTLMSSP } } */
static const uint8_t hint[30] = { 0x60, 0x1c, 0x06, 0x06, 0x2b, 0x06, 0x01, 0x05, 0x05, 0x02, 0xa0, 0x12, 0x30, 0x10, 0xa0, 0x0e, 0x30, 0x0c,
                                  0x06, 0x0a, 0x2b, 0x06, 0x01, 0x04, 0x01, 0x82, 0x37, 0x02, 0x02, 0x0a };

size_t smbd_spnego_hint(uint8_t *out) { memcpy(out, hint, sizeof hint); return sizeof hint; }

static size_t lenlen(size_t n) { return n < 128 ? 1 : n < 256 ? 2 : 3; }
static size_t tlv(uint8_t *o, uint8_t tag, size_t n)            /* a DER tag and length: the bytes written */
{
    o[0] = tag;
    if (n < 128) { o[1] = (uint8_t)n; return 2; }
    if (n < 256) { o[1] = 0x81; o[2] = (uint8_t)n; return 3; }
    o[1] = 0x82; o[2] = (uint8_t)(n >> 8); o[3] = (uint8_t)n;
    return 4;
}
/* negTokenResp { [0] negState, [1] supportedMech NTLMSSP (mech), [2] responseToken (tok) } */
static size_t neg_resp(uint8_t *o, size_t cap, int state, int mech, const uint8_t *tok, size_t tl)
{
    size_t oct = tok ? 1 + lenlen(tl) + tl : 0, a2 = tok ? 1 + lenlen(oct) + oct : 0;
    size_t seq = 5 + (mech ? 2 + sizeof ntlm_oid : 0) + a2, all = 1 + lenlen(seq) + seq, total = 1 + lenlen(all) + all;
    if (total > cap) return 0;
    size_t n = tlv(o, 0xa1, all);
    n += tlv(o + n, 0x30, seq);
    o[n++] = 0xa0; o[n++] = 3; o[n++] = 0x0a; o[n++] = 1; o[n++] = (uint8_t)state;
    if (mech) { n += tlv(o + n, 0xa1, sizeof ntlm_oid); memcpy(o + n, ntlm_oid, sizeof ntlm_oid); n += sizeof ntlm_oid; }
    if (tok) { n += tlv(o + n, 0xa2, oct); n += tlv(o + n, 0x04, tl); memmove(o + n, tok, tl); n += tl; }
    return n;
}
static const uint8_t *find_ntlm(const uint8_t *b, size_t n)
{
    for (size_t i = 0; i + 12 <= n; i++) if (b[i] == 'N' && !memcmp(b + i, "NTLMSSP", 8)) return b + i;
    return 0;
}
static size_t av(uint8_t *o, uint16_t id, const char *ascii)    /* an AV pair with an ASCII value as UTF-16 */
{
    size_t l = strlen(ascii);
    put_le16(o, id);
    put_le16(o + 2, (uint16_t)(2 * l));
    for (size_t i = 0; i < l; i++) put_le16(o + 4 + 2 * i, (uint8_t)ascii[i]);
    return 4 + 2 * l;
}
/* the CHALLENGE message (type 2) for a NEGOTIATE with these flags: its length */
static size_t challenge_msg(uint8_t *t, uint32_t cf, const uint8_t ch[8])
{
    uint32_t f = 0x00000004u | 0x00000200u | 0x00008000u | 0x00020000u | 0x00800000u;    /* target, NTLM, always sign, server, target info */
    f |= (cf & 1) ? 0x1u : 0x2u;                                    /* unicode, else OEM */
    f |= cf & (0x00000010u | 0x00000020u | 0x00080000u | 0x02000000u | 0x20000000u | 0x40000000u | 0x80000000u);
    memset(t, 0, 56);
    memcpy(t, "NTLMSSP", 8);
    put_le32(t + 8, 2);
    size_t at = 56, tn = 12;                                        /* the target's name: "DEVIOS" */
    for (int i = 0; i < 6; i++) put_le16(t + at + 2 * i, (uint8_t)"DEVIOS"[i]);
    put_le16(t + 12, (uint16_t)tn); put_le16(t + 14, (uint16_t)tn); put_le32(t + 16, (uint32_t)at);
    put_le32(t + 20, f);
    memcpy(t + 24, ch, 8);
    at += tn;
    size_t ti = at;
    at += av(t + at, 2, "DEVIOS");                                  /* NetBIOS domain, computer; DNS domain, computer; the end */
    at += av(t + at, 1, "DEVIOS");
    at += av(t + at, 4, "devios");
    at += av(t + at, 3, "devios");
    put_le32(t + at, 0);
    at += 4;
    put_le16(t + 40, (uint16_t)(at - ti)); put_le16(t + 42, (uint16_t)(at - ti)); put_le32(t + 44, (uint32_t)ti);
    t[48] = 10; t[49] = 0; put_le16(t + 50, 0); t[55] = 15;         /* version 10.0, NTLM revision 15 */
    return at;
}

int smbd_auth_step(const uint8_t *in, size_t ilen, uint8_t *out, size_t cap, size_t *olen, int *spnego, int *anon, const uint8_t ch[8])
{
    uint8_t t[256];
    *olen = 0;
    if (ilen && (in[0] == 0x60 || in[0] == 0xa1)) *spnego = 1;
    const uint8_t *m = find_ntlm(in, ilen);
    if (!m) {
        if (*spnego && ilen && in[0] == 0x60) {                     /* a NegTokenInit without an NTLMSSP token (Kerberos's first): ask for NTLMSSP */
            *olen = neg_resp(out, cap, 1, 1, 0, 0);
            return *olen ? 1 : -1;
        }
        return -1;
    }
    size_t left = ilen - (size_t)(m - in);
    uint32_t type = get_le32(m + 8);
    if (type == 1) {
        uint32_t cf = left >= 16 ? get_le32(m + 12) : 0x1u;
        size_t n = challenge_msg(t, cf, ch);
        if (*spnego) *olen = neg_resp(out, cap, 1, 1, t, n);
        else if (n <= cap) { memcpy(out, t, n); *olen = n; }
        return *olen ? 1 : -1;
    }
    if (type == 3 && left >= 52) {
        *anon = get_le16(m + 36) == 0;                              /* no user name: a null session; any other: the guest */
        if (*spnego) *olen = neg_resp(out, cap, 0, 0, 0, 0);
        return 0;
    }
    return -1;
}
