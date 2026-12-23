/* pci.h -- round-3 contract: PCI enumeration, configuration space and BAR
 * mapping for every round-3 driver.
 *
 *
 * Config space through ports 0xCF8/0xCFC for offsets < 256, and through
 * Every bus reachable through PCI-to-PCI bridges is scanned once, at
 * pci_scan (idempotent; kern_main calls it before the drivers).
 *
 * MMIO: everything below 4 GiB is identity-mapped by mem.c, but as
 * write-back RAM; the firmware's MTRRs usually make the PCI hole uncached
 * anyway.  pci_map_bar() makes sure: it marks the BAR's 2 MiB pages
 * uncached (PCD|PWT) and maps BARs above 4 GiB.  Always use it (and
 * volatile accesses) for device registers.
 *
 * Interrupts: none this round (polling; see task.h).  irq_line is what the
 * BIOS programmed for the 8259 (task.h's irq_unmask can wake the idle hlt).
 *
 * STUB before integration: a ~60-line brute-force scan of buses 0-255
 * through 0xCF8 is fine; pci_map_bar returns the BAR address (below 4 GiB). */
#ifndef PCI_H
#define PCI_H
#include <stdint.h>
#include <stddef.h>

struct pci_dev {
    uint8_t  bus, dev, fn;
    uint16_t vendor, device;
    uint8_t  class_code, subclass, prog_if, revision;
    uint8_t  header_type;
    uint8_t  irq_line, irq_pin;
    uint16_t subsys_vendor, subsys_id;
    uint64_t bar[6];            /* base addresses (I/O: the port base) */
    uint64_t bar_size[6];       /* sized at scan time; 0 = unused */
    uint8_t  bar_io[6];         /* 1 = I/O space */
    uint8_t  bar_64[6];         /* 1 = the lower half of a 64-bit BAR */
};

#define PCI_EN_IO      0x1
#define PCI_EN_MEM     0x2
#define PCI_EN_MASTER  0x4      /* bus mastering (DMA) */

#define PCI_CAP_PM     0x01
#define PCI_CAP_MSI    0x05
#define PCI_CAP_PCIE   0x10
#define PCI_CAP_MSIX   0x11

int pci_scan(void);                                  /* number of functions found */
int pci_count(void);
const struct pci_dev *pci_get(int i);
/* The index-th function (0 = first) with this id, or 0. */
const struct pci_dev *pci_find_id(uint16_t vendor, uint16_t device, int index);
/* The index-th function of this class/subclass (prog_if -1 = any), or 0. */
const struct pci_dev *pci_find_class(uint8_t class_code, uint8_t subclass, int prog_if, int index);

uint8_t  pci_read8(const struct pci_dev *d, uint16_t off);
uint16_t pci_read16(const struct pci_dev *d, uint16_t off);
uint32_t pci_read32(const struct pci_dev *d, uint16_t off);
void     pci_write8(const struct pci_dev *d, uint16_t off, uint8_t v);
void     pci_write16(const struct pci_dev *d, uint16_t off, uint16_t v);
void     pci_write32(const struct pci_dev *d, uint16_t off, uint32_t v);

/* Turn on I/O and/or memory decoding and bus mastering (command register). */
void pci_enable(const struct pci_dev *d, uint32_t what);
/* The BAR as an uncached identity mapping; 0 for I/O BARs or unused BARs. */
volatile void *pci_map_bar(const struct pci_dev *d, int bar);
/* Config offset of a capability, or 0. */
int  pci_find_cap(const struct pci_dev *d, uint8_t cap_id);
/* "00:03.0 8086:100e Ethernet controller" -- class names for lspci. */
int  pci_describe(const struct pci_dev *d, char *buf, size_t cap);

/* Config offset of a PCIe extended capability (ECAM only), or 0. */
int  pci_find_ext_cap(const struct pci_dev *d, uint16_t cap_id);
/* Physical address of the ECAM window in use (bus 0's start), or 0 when the
 * extended config space is not reachable. */
uint64_t pci_ecam_base(void);

/* mem.c, additive : mark [phys, phys+len) uncached and mapped. 0 or -EINVAL. */
int  mem_map_mmio(uint64_t phys, uint64_t len);

#endif /* PCI_H */
