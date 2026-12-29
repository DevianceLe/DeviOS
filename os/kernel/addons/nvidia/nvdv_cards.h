/* nvdv_cards.h -- the NVIDIA cards DeviOS knows, and the few config-space rules that depend on the card (docs/nvidia.md,
 * "The cards").  nvdv_cards.c is plain C without the kernel.
 *
 * A card that is not in the table is found and looked at (steps 1 to 4 only read), and left there: nvidia.ko does not go on to
 * step 5, nvidia-desk.ko and nvidia-heads.ko do nothing, and the screen stays the firmware's picture. */
#ifndef NVDV_CARDS_H
#define NVDV_CARDS_H
#include <stdint.h>

enum { NVC_FAM_GB20X = 1, NVC_FAM_AD10X };      /* the firmware's family: both take gsp_ga10x.bin and ucodes_ga10x.bin */

#define NVC_DESK    0x01    /* nvidia-desk.ko knows its display engine (the GB20x classes NVCA70, NVCA7D, NVCA7E) */
#define NVC_POWER   0x02    /* the two requests of the power limit were recorded on this chip (nvdv_power.c) */
#define NVC_LAPTOP  0x04    /* a laptop's chip beside another graphics chip: the screen may be the other one's */
#define NVC_FRAGILE 0x08    /* its link must never see a recovery: before the first write the root port above it stops
                             * reporting the two non-fatal errors that set it off (nvc_aer_mask), and no write may reset the
                             * card or retrain or switch off its link (nvc_cfg_refused) */
#define NVC_KMS     0x10    /* NVIDIA's nvidia-modeset (nvidia-heads.ko) drives its display engine: its own table (nvkms-hal.c)
                             * has Ada's NVC770 (window channel NVC67E, the HAL nvEvoC6) and Blackwell's NVCA70 (nvEvoCA) */
#define NVC_KMS_RAN 0x20    /* loaded without
                             * nvidia-heads.on it goes up to stage 2 by itself; a card without it stops after stage 1 (look)
                             * until "stage 2" is written there by hand, while somebody looks at the monitor */

struct nvcard {
    uint16_t device;                /* 10de:device */
    uint16_t sub_vendor, sub_id;    /* the board; 0: any board with this chip */
    const char *name;               /* NVIDIA's name for it */
    const char *chip;
    const char *board;              /* who made the board, 0: any */
    uint8_t fam;                    /* NVC_FAM_* */
    uint8_t sm;                     /* what CUDA calls its compute capability, times ten: 89 is sm_89 */
    uint16_t flags;                 /* NVC_* */
    const char *vbios;              /* the VBIOS versions seen on that board, as NVIDIA writes them, blank between; 0: none */
};

/* the row for this card: the board's own row first, else the chip's; 0: not a card we know */
const struct nvcard *nvcard_find(uint16_t vendor, uint16_t device, uint16_t sub_vendor, uint16_t sub_id);
int nvcard_count(void);
const struct nvcard *nvcard_get(int i);
/* 1: this VBIOS version ("98.06.39.00.e3", any case) was seen on that board; 0: another or none recorded */
int nvcard_vbios_seen(const struct nvcard *c, const char *v);
const char *nvcard_fam_name(int fam);           /* "gb20x", "ad10x" */

/* ---- config space.  rd(ctx, i, off) is the i-th PCI function's config dword at off (a multiple of 4); all ones when there
 * is none.  The kernel passes pci_get(i), the test a few made-up functions. */
typedef uint32_t (*nvc_rd)(void *ctx, int i, uint16_t off);
int nvc_cap(nvc_rd rd, void *ctx, int i, uint8_t id);              /* a capability's offset, 0: none */
int nvc_ext_cap(nvc_rd rd, void *ctx, int i, uint16_t id);         /* an extended capability's offset (from 0x100), 0: none */
int nvc_pcie_type(nvc_rd rd, void *ctx, int i);                    /* the PCIe device/port type (4: root port), -1: not PCIe */
/* the root port above a card on bus `bus` among n functions: its index, -1 when there is none */
int nvc_root_port(nvc_rd rd, void *ctx, int n, uint8_t bus);

#define NVC_AER_UNCOR_MASK  8           /* in the AER capability */
#define NVC_AER_UR          (1u << 20)  /* Unsupported Request */
#define NVC_AER_ACS         (1u << 21)  /* ACS Violation */
/* the value for the AER uncorrectable error mask: what was there, plus the Unsupported Request and the ACS violation */
uint32_t nvc_aer_mask_value(uint32_t was);

/* NVC_FRAGILE: why a write of n bytes (1, 2 or 4) of v at config offset off of the card is refused, 0: it may go.  pcie is
 * the card's PCIe capability (0: none).  Refused: Initiate Function Level Reset (device control bit 15), Link Disable
 * and Retrain Link (link control bits 4 and 5). */
const char *nvc_cfg_refused(int pcie, uint32_t off, uint32_t v, uint32_t n);

/* ---- ACPI tables of the IOMMU, read only.  A remapping unit that the firmware left on would put its own addresses between
 * the card and memory; NVIDIA's core here hands the card the computer's own (nvdv_mem.c). */
int nvc_dmar_units(const uint8_t *t, uint32_t n, uint64_t *base, int max);    /* Intel: DMAR's DRHD register bases */
int nvc_ivrs_units(const uint8_t *t, uint32_t n, uint64_t *base, int max);    /* AMD: IVRS's IVHD register bases */
#define NVC_VTD_GSTS        0x1C        /* VT-d global status: bit 31 translation on */
#define NVC_VTD_PMEN        0x64        /* VT-d protected memory: bit 0 a protected region is on */
#define NVC_AMDVI_CTRL      0x18        /* AMD-Vi control: bit 0 the IOMMU is on */

#endif
