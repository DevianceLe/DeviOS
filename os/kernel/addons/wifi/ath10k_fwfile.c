#include <stdint.h>
#include <stddef.h>
#ifdef WLAN_HOST_TEST
#include <string.h>
#include <errno.h>
#else
#include "klib.h"             /* memcpy, strlen, errno codes: the OS's compiler has no libc headers */
#endif
#include "ath10k_hw.h"
/* ath10k_fwfile.c -- reading firmware-N.bin and
 * board-2.bin, the two containers of linux-firmware's ath10k directory.  Included by ath10k.c.
 *
 *   firmware-N.bin  "QCA-ATH10K\0" padded to 4, then IEs {le32 id, le32 len,
 *                   data padded to 4}: version string, features, the OTP and
 *                   firmware images, the WMI and HTT interface versions.
 *   board-2.bin     "QCA-ATH10K-BOARD\0" padded to 4, then IEs; each BOARD
 *                   IE holds a BOARD_NAME and a BOARD_DATA sub-IE. */

struct fw_parts {
    const uint8_t *fw;   uint32_t fw_len;       /* FW_IMAGE */
    const uint8_t *otp;  uint32_t otp_len;      /* OTP_IMAGE */
    char     version[48];
    uint32_t features;                          /* bits 0..31 of the FEATURES IE */
    uint32_t timestamp;
    int      wmi_op, htt_op;                    /* -1 = absent */
};

static uint32_t fw_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* offset of the first IE after a NUL-terminated magic, or 0 */
static size_t fw_magic(const uint8_t *b, size_t len, const char *magic)
{
    size_t m = strlen(magic) + 1;
    if (len < m || memcmp(b, magic, m)) return 0;
    return (m + 3) & ~(size_t)3;
}

/* 0, or -1 with *why set */
static int fw_parse(const uint8_t *b, size_t len, struct fw_parts *p, const char **why)
{
    memset(p, 0, sizeof *p);
    p->wmi_op = p->htt_op = -1;
    size_t o = fw_magic(b, len, FW_MAGIC);
    if (!o) { *why = "not an ath10k firmware file (magic)"; return -1; }
    while (o + 8 <= len) {
        uint32_t id = fw_le32(b + o), l = fw_le32(b + o + 4);
        o += 8;
        if (l > len - o) { *why = "an IE runs past the end of the file"; return -1; }
        const uint8_t *d = b + o;
        switch (id) {
        case FW_IE_FW_VERSION: {
            uint32_t n = l < sizeof p->version - 1 ? l : (uint32_t)sizeof p->version - 1;
            memcpy(p->version, d, n);
            p->version[n] = 0;
            break;
        }
        case FW_IE_TIMESTAMP: if (l >= 4) p->timestamp = fw_le32(d); break;
        case FW_IE_FEATURES:
            for (uint32_t i = 0; i < l && i < 4; i++) p->features |= (uint32_t)d[i] << (8 * i);
            break;
        case FW_IE_FW_IMAGE: p->fw = d; p->fw_len = l; break;
        case FW_IE_OTP_IMAGE: p->otp = d; p->otp_len = l; break;
        case FW_IE_WMI_OP_VERSION: if (l >= 4) p->wmi_op = (int)fw_le32(d); break;
        case FW_IE_HTT_OP_VERSION: if (l >= 4) p->htt_op = (int)fw_le32(d); break;
        default: break;
        }
        o += (l + 3) & ~(uint32_t)3;
    }
    if (!p->fw || !p->fw_len) { *why = "no firmware image in the file"; return -1; }
    return 0;
}

/* The board data whose BOARD_NAME is exactly name: 0 (data, dlen set), or -1. */
static int bd_find(const uint8_t *b, size_t len, const char *name, const uint8_t **data, uint32_t *dlen)
{
    size_t o = fw_magic(b, len, BD_MAGIC), nl = strlen(name);
    if (!o) return -1;
    while (o + 8 <= len) {
        uint32_t id = fw_le32(b + o), l = fw_le32(b + o + 4);
        o += 8;
        if (l > len - o) return -1;
        if (id == BD_IE_BOARD) {
            const uint8_t *s = b + o;
            size_t so = 0;
            int match = 0;
            const uint8_t *bd = 0;
            uint32_t bl = 0;
            while (so + 8 <= l) {
                uint32_t sid = fw_le32(s + so), sl = fw_le32(s + so + 4);
                so += 8;
                if (sl > l - so) break;
                if (sid == BD_IE_BOARD_NAME && sl == nl && !memcmp(s + so, name, nl)) match = 1;
                if (sid == BD_IE_BOARD_DATA) { bd = s + so; bl = sl; }
                so += (sl + 3) & ~(uint32_t)3;
            }
            if (match && bd) { *data = bd; *dlen = bl; return 0; }
        }
        o += (l + 3) & ~(uint32_t)3;
    }
    return -1;
}
