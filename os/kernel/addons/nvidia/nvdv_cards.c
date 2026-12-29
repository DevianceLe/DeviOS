// SPDX-License-Identifier: MIT
/* nvdv_cards.c -- the NVIDIA cards DeviOS knows (nvdv_cards.h, docs/nvidia.md "The cards").  No kernel in here.
 *
 * The names are NVIDIA's own (its list of supported cards for 620.85.02).  The boards and VBIOS versions are what the test
 * machines said under Linux; a VBIOS that is not listed is only a line in the log. */
#include "nvdv_cards.h"

static const struct nvcard cards[] = {
    /* GB206, desktop: a board of its own first, then any board.  The power limit is the board's: the card says it. */
    { 0x2d04, 0x196e, 0x1441, "GeForce RTX 5060 Ti", "GB206", "PNY", NVC_FAM_GB20X, 120, NVC_DESK | NVC_POWER | NVC_KMS | NVC_KMS_RAN, 0 },
    { 0x2d04, 0x19da, 0x1772, "GeForce RTX 5060 Ti", "GB206", "ZOTAC", NVC_FAM_GB20X, 120, NVC_DESK | NVC_POWER | NVC_KMS | NVC_KMS_RAN, "98.06.39.00.e3" },
    { 0x2d04, 0, 0, "GeForce RTX 5060 Ti", "GB206", 0, NVC_FAM_GB20X, 120, NVC_DESK | NVC_POWER | NVC_KMS | NVC_KMS_RAN, 0 },
    /* GB206 in a laptop, beside the processor's own graphics.  No power limit from here: the test laptop's firmware runs
     * it. */
    { 0x2d59, 0, 0, "GeForce RTX 5060 Laptop GPU", "GB206", 0, NVC_FAM_GB20X, 120, NVC_DESK | NVC_LAPTOP | NVC_FRAGILE | NVC_KMS, "98.06.34.40.04" },
    /* AD107 (Ada).  Its display engine is the older kind (NVC770, window channel NVC67E): nvidia-desk does not speak it,
     * nvidia-modeset does (nvidia-heads.ko); not run on it yet, so stage 2 only when asked. */
    { 0x2882, 0, 0, "GeForce RTX 4060", "AD107", 0, NVC_FAM_AD10X, 89, NVC_KMS, "95.07.36.40.2c" },
};
#define NCARDS ((int)(sizeof cards / sizeof *cards))

int nvcard_count(void) { return NCARDS; }
const struct nvcard *nvcard_get(int i) { return i >= 0 && i < NCARDS ? &cards[i] : 0; }

const struct nvcard *nvcard_find(uint16_t vendor, uint16_t device, uint16_t sub_vendor, uint16_t sub_id)
{
    const struct nvcard *any = 0;
    if (vendor != 0x10de) return 0;
    for (int i = 0; i < NCARDS; i++) {
        const struct nvcard *c = &cards[i];
        if (c->device != device) continue;
        if (!c->sub_vendor) { if (!any) any = c; continue; }
        if (c->sub_vendor == sub_vendor && c->sub_id == sub_id) return c;
    }
    return any;
}

static int low(int ch) { return ch >= 'A' && ch <= 'Z' ? ch + 32 : ch; }

int nvcard_vbios_seen(const struct nvcard *c, const char *v)
{
    if (!c || !c->vbios || !v || !*v) return 0;
    for (const char *p = c->vbios; *p; ) {
        int k = 0;
        while (p[k] && p[k] != ' ' && v[k] && low(p[k]) == low(v[k])) k++;
        if ((!p[k] || p[k] == ' ') && !v[k]) return 1;
        while (*p && *p != ' ') p++;
        while (*p == ' ') p++;
    }
    return 0;
}

const char *nvcard_fam_name(int fam)
{
    return fam == NVC_FAM_GB20X ? "gb20x" : fam == NVC_FAM_AD10X ? "ad10x" : "?";
}

/* ------------------------------------------------------------ config space */
static uint16_t rd16(nvc_rd rd, void *ctx, int i, uint16_t off) { return (uint16_t)(rd(ctx, i, (uint16_t)(off & ~3)) >> ((off & 2) * 8)); }
static uint8_t rd8(nvc_rd rd, void *ctx, int i, uint16_t off) { return (uint8_t)(rd(ctx, i, (uint16_t)(off & ~3)) >> ((off & 3) * 8)); }

int nvc_cap(nvc_rd rd, void *ctx, int i, uint8_t id)
{
    if (!(rd16(rd, ctx, i, 6) & 0x10)) return 0;                /* no list */
    int o = rd8(rd, ctx, i, 0x34) & 0xFC;
    for (int n = 0; o >= 0x40 && n < 48; n++) {
        if (rd8(rd, ctx, i, (uint16_t)o) == id) return o;
        o = rd8(rd, ctx, i, (uint16_t)(o + 1)) & 0xFC;
    }
    return 0;
}

int nvc_ext_cap(nvc_rd rd, void *ctx, int i, uint16_t id)
{
    uint32_t o = 0x100;
    for (int n = 0; o >= 0x100 && o < 4096 && n < 96; n++) {
        uint32_t h = rd(ctx, i, (uint16_t)o);
        if (!h || h == 0xFFFFFFFFu) return 0;
        if ((h & 0xFFFF) == id) return (int)o;
        o = (h >> 20) & 0xFFC;
    }
    return 0;
}

int nvc_pcie_type(nvc_rd rd, void *ctx, int i)
{
    int c = nvc_cap(rd, ctx, i, 0x10);
    return c ? (rd16(rd, ctx, i, (uint16_t)(c + 2)) >> 4) & 0xF : -1;
}

int nvc_root_port(nvc_rd rd, void *ctx, int n, uint8_t bus)
{
    int best = -1, best_sec = -1;
    for (int i = 0; i < n; i++) {
        uint32_t id = rd(ctx, i, 0);
        if ((id & 0xFFFF) == 0xFFFF) continue;
        if ((rd(ctx, i, 0x0C) >> 16 & 0x7F) != 1 || rd(ctx, i, 8) >> 16 != 0x0604) continue;     /* a PCI-to-PCI bridge */
        uint32_t b = rd(ctx, i, 0x18);
        int sec = (int)(b >> 8 & 0xFF), sub = (int)(b >> 16 & 0xFF);
        if (!sec || bus < sec || bus > sub) continue;
        if (nvc_pcie_type(rd, ctx, i) != 4) continue;
        if (sec > best_sec) { best = i; best_sec = sec; }        /* the nearest, should there be two */
    }
    return best;
}

uint32_t nvc_aer_mask_value(uint32_t was) { return was | NVC_AER_UR | NVC_AER_ACS; }

const char *nvc_cfg_refused(int pcie, uint32_t off, uint32_t v, uint32_t n)
{
    if (!pcie || (n != 1 && n != 2 && n != 4)) return 0;
    for (uint32_t k = 0; k < n; k++) {
        uint32_t at = off + k, b = v >> (8 * k) & 0xFF;
        if (at == (uint32_t)pcie + 9 && (b & 0x80)) return "a function level reset of the card";
        if (at == (uint32_t)pcie + 0x10 && (b & 0x10)) return "switching the card's link off";
        if (at == (uint32_t)pcie + 0x10 && (b & 0x20)) return "a retraining of the card's link";
    }
    return 0;
}

/* ------------------------------------------------------------ ACPI: DMAR (Intel) and IVRS (AMD) */
static uint32_t le16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static uint32_t le32(const uint8_t *p) { return le16(p) | le16(p + 2) << 16; }
static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }

static int sig(const uint8_t *t, uint32_t n, const char *s)
{
    if (n < 48 || le32(t + 4) < 48) return 0;
    for (int i = 0; i < 4; i++) if (t[i] != (uint8_t)s[i]) return 0;
    return 1;
}

/* DMAR: a header of 48 bytes, then structures (type 16 bits, length 16 bits); a DRHD (type 0) has its register base at 8 */
int nvc_dmar_units(const uint8_t *t, uint32_t n, uint64_t *base, int max)
{
    int k = 0;
    if (!t || !sig(t, n, "DMAR")) return 0;
    uint32_t len = le32(t + 4) < n ? le32(t + 4) : n;
    for (uint32_t o = 48; o + 4 <= len; ) {
        uint32_t ty = le16(t + o), l = le16(t + o + 2);
        if (l < 4 || o + l > len) break;
        if (ty == 0 && l >= 16 && k < max) base[k++] = le64(t + o + 8);
        o += l;
    }
    return k;
}

/* IVRS: a header of 48 bytes, then blocks (type 8 bits, flags 8, length 16 at 2); an IVHD (types 0x10, 0x11, 0x40) has its
 * register base at 8 */
int nvc_ivrs_units(const uint8_t *t, uint32_t n, uint64_t *base, int max)
{
    int k = 0;
    if (!t || !sig(t, n, "IVRS")) return 0;
    uint32_t len = le32(t + 4) < n ? le32(t + 4) : n;
    for (uint32_t o = 48; o + 4 <= len; ) {
        uint32_t ty = t[o], l = le16(t + o + 2);
        if (l < 4 || o + l > len) break;
        if ((ty == 0x10 || ty == 0x11 || ty == 0x40) && l >= 16) {
            uint64_t b = le64(t + o + 8);
            int dup = 0;                                        /* one IOMMU is often listed as 0x10 and again as 0x11 */
            for (int j = 0; j < k; j++) dup |= base[j] == b;
            if (!dup && k < max) base[k++] = b;
        }
        o += l;
    }
    return k;
}
