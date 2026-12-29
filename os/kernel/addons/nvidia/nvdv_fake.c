// SPDX-License-Identifier: MIT
/* nvdv_fake.c -- a card made of memory, for guests: `test start` and `test failing`.
 * NVIDIA's core runs its real steps 7 to 10 against it, as far as that goes without a chip that answers: it knows the card,
 * reads the firmware's files, takes the memory for them and builds what the card would read.  Then the chip stays silent.
 * Only in the place of QEMU's edu device (nvidia.id=1234:11e8): never beside a real card. */
#include "nvdv_core.h"

static struct pci_dev fake;
static uint8_t *cfg;
static uint64_t ram;
#define REGS 16384u                     /* pages: 64 MiB of registers, 32 of the card's memory, 32 for page tables */
#define WINS 8192u
int nv_is_fake(const struct pci_dev *d) { return cfg && d == &fake; }

/* the core's clock beside this card: 40 times as fast, so that waiting for a chip that never answers is short */
uint64_t nv_fake_ns(void)
{
    static uint64_t from;
    uint64_t t = clock_ns();
    if (!from) from = t;
    return from + (t - from) * 40;
}

static void w16(uint32_t o, uint16_t v) { memcpy(cfg + o, &v, 2); }
static void w32(uint32_t o, uint32_t v) { memcpy(cfg + o, &v, 4); }
/* what the second test PC's card said in steps 1 to 4 */
int nv_fake_on(void)
{
    static uint64_t wins;
    if (cfg || nx.id_vendor != 0x1234 || nx.id_device != 0x11e8) return cfg ? 0 : -ENODEV;
    if (!(ram = pm_alloc_contig(REGS)) || !(wins = pm_alloc_contig(2 * WINS)) || !(cfg = kzalloc(4096))) return -ENOMEM;
    fake = (struct pci_dev){ .bus = 1, .vendor = 0x10de, .device = 0x2d04, .class_code = 3, .revision = 0xa1, .irq_line = 11, .irq_pin = 1,
                             .subsys_vendor = 0x196e, .subsys_id = 0x1441,
                             .bar = { ram, wins, 0, wins + WINS * 4096ull }, .bar_size = { REGS * 4096ull, WINS * 4096ull, 0, WINS * 4096ull }, .bar_64 = { 0, 1, 0, 1 } };
    w16(0, 0x10de); w16(2, 0x2d04); w16(4, 7); w16(6, 0x10); w32(8, 0x030000a1);
    w32(0x10, (uint32_t)fake.bar[0]); w32(0x14, (uint32_t)fake.bar[1] | 0xc); w32(0x18, (uint32_t)(fake.bar[1] >> 32)); w32(0x1c, (uint32_t)fake.bar[3] | 0xc); w32(0x20, (uint32_t)(fake.bar[3] >> 32));
    w16(0x2c, 0x196e); w16(0x2e, 0x1441); cfg[0x34] = 0x40; cfg[0x3c] = 11; cfg[0x3d] = 1;
    w32(0x40, 0x00034801); w32(0x44, 8);                        /* power, MSI, PCI Express: x8, generation 3 */
    w32(0x48, 0x00806005);
    w32(0x60, 0x00020010); w32(0x64, 0x012c8de1); w32(0x68, 0x00092930); w32(0x6c, 0x00475083); w32(0x70, 0x10830040);
    nx.d = &fake;
    nx.bar_regs = 0; nx.bar_fb = 1; nx.bar_imem = 3;
    NVLOG(KLOG_NOTICE, "a card made of memory stands in: registers at %llx", (unsigned long long)ram);
    return 0;
}
/* new for each round: empty registers but for the chip's identity */
void nv_fake_reset(void)
{
    volatile uint32_t *r = (volatile uint32_t *)(uintptr_t)ram;
    memset((void *)(uintptr_t)ram, 0, REGS * 4096ull);
    r[0] = 0x1b6000a1;
    r[0xa00 / 4] = 0x1b6a1000;
}

uint32_t nv_cfg_read(const struct pci_dev *d, uint32_t o, int n)
{
    uint32_t v = 0;
    if (!nv_is_fake(d)) return n == 1 ? pci_read8(d, (uint16_t)o) : n == 2 ? pci_read16(d, (uint16_t)o) : pci_read32(d, (uint16_t)o);
    if (o + (uint32_t)n <= 4096) memcpy(&v, cfg + o, (size_t)n);
    return v;
}
void nv_cfg_write(const struct pci_dev *d, uint32_t o, uint32_t v, int n)
{
    if (nv_is_fake(d)) { if (o + (uint32_t)n <= 4096) memcpy(cfg + o, &v, (size_t)n); return; }
    if (o <= 4 && o + (uint32_t)n > 4 && (nx.spoiled || nx.down)) v &= ~(4u << 8 * (4 - o));      /* never again until the restart */
    if (n == 1) pci_write8(d, (uint16_t)o, (uint8_t)v); else if (n == 2) pci_write16(d, (uint16_t)o, (uint16_t)v); else pci_write32(d, (uint16_t)o, v);
}
