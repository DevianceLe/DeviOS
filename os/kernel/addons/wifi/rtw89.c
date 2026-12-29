/* rtw89.c -- THE MODULE rtw89:  A port of Linux v7.3 drivers/net/wireless/realtek/rtw89
 * (GPL-2.0 OR BSD-3-Clause, Copyright(c) 2019-2025 Realtek Corporation): the
 * chip bring-up keeps Linux's function bodies, in these files, which this one
 * includes:
 *   rtw89_compat.h    the Linux helpers in DeviOS's terms
 *   rtw89_defs.h      Linux's register names and enums (generated: tools/rtw89/gen_defs.py)
 *   rtw89_hw.h        Linux's structs; rtw89_dev.h the trimmed big ones
 *   rtw89_pci.c       pci.c: the PCIe MAC setup, the DMA rings' registers
 *   rtw89_mac.c       mac.c: power, DLE/HFC, DMAC/CMAC init, efuse
 *   rtw89_fw.c        fw.c: firmware file, download, elements; core.c: TX/RX descriptors
 *   rtw89_phy.c       phy.c: BB/RF register tables, RF access
 *   rtw89_8851b.c     rtw8851b.c: the chip's own parts
 *   rtw89_8851b_rfk.c rtw8851b_rfk.c: channel tuning and RF calibration
 *   wlan_scan.c       DeviOS's generic beacon parser and network list (from ath10k)
 * and this file: the DMA rings (our own, Linux's descriptor formats), H2C
 * sending, RX polling, the bring-up task, a passive scan, the `wifi` command.
 *
 * BRING-UP (a task, so the desktop keeps running), Linux's order:
 * chip_info_setup (power on, firmware file, efuse: MAC address, power off),
 * then core_start: mac_preinit (power on), mac_init (DLE for the download,
 * HFC, PCIe MAC, firmware download, sys/trx init), BB/RF reset, BB and RF
 * tables from the firmware file's elements, NCTL, DM init with RF
 * calibration, Wi-Fi-only coexistence, RX on.  Every step is logged
 * ("rtw89: step <name>") and bounded; a failure powers the chip off and
 * leaves bus mastering off ("rtw89: FAILED at <step>: <errno>").
 *
 * SCAN: passive, the driver's own: it tunes each channel (set_channel),
 * listens RTW_DWELL_MS and hands beacons and probe responses to
 * wlan_rx_mgmt.  `wifi scan` shows the list in the terminal; the log gets
 * only the count (no network names in the log).
 *
 * NOT YET: joining a network (wlan_sta.c is ath10k's; the station side needs
 * the firmware's role/CAM/join H2Cs and TX descriptors), signal strength
 * (the PPDU status packets), interrupts (we poll).
 *
 * LOG MARKERS
 *   rtw89: RTL8851BE at <bdf> cv <n>
 *   rtw89: firmware <ver> up in <ms> ms, MAC <mac>
 *   rtw89: radio up in <ms> ms
 *   rtw89: scan done in <ms> ms: <n> networks (<b> beacons)
 *   rtw89: FAILED at <step>: <errno>
 *
 * Command line: `rtw89=0` keeps the driver off the card.  Firmware:
 * /firmware/rtw89/rtw8851b_fw-1.bin (package firmware-rtw89), from
 * linux-firmware, redistributable under LICENCE.rtlwifi_firmware.txt. */
#include <stdint.h>
#include <stddef.h>
#include "klib.h"
#include "debug.h"
#include "clock.h"
#include "task.h"
#include "pci.h"
#include "vfs.h"
#include "proc.h"
#include "modcmd.h"
#include "module.h"

#define RTW_FW_PATH  "/firmware/rtw89/rtw8851b_fw-1.bin"
#define RTW_DWELL_MS 120

static int rtw_dbg;
static void rtw_log(int lvl, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

#include "rtw89_compat.h"
#include "rtw89_hw.h"

static struct module *r_self;
static const struct pci_dev *r_pdev;
static struct rtw89_dev *r_dev;
static volatile int r_state;                   /* R_* */
static volatile int r_task_running;
static const char *volatile r_step_name = "";
static volatile uint64_t r_step_t0;
static volatile uint32_t r_step_lim;
static volatile int r_give_up;
static volatile int r_scan_req;
static uint32_t r_beacons, r_rx_pkts, r_scan_ms;
enum { R_OFF, R_BOOTING, R_UP, R_SCANNING, R_FAILED };
static const char *const r_state_name[] = { "off", "starting", "up", "scanning", "failed" };

static void rtw_log(int lvl, const char *fmt, ...)
{
    char b[200];
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    int n = kvsnprintf(b, sizeof b, fmt, ap);
    __builtin_va_end(ap);
    while (n > 0 && n < (int)sizeof b && (b[n - 1] == '\n' || b[n - 1] == ' ')) b[--n] = 0;
    klog(lvl, "rtw89: %s", b);
}

static void r_step(const char *name, uint32_t lim_ms)
{
    r_step_name = name;
    r_step_lim = lim_ms;
    r_step_t0 = clock_ms();
    klog(KLOG_INFO, "rtw89: step %s", name);
}

/* ------------------------------------------------ register access (core.h's inlines) */
static u8 rtw89_pci_ops_read8(struct rtw89_dev *rtwdev, u32 addr);
static u16 rtw89_pci_ops_read16(struct rtw89_dev *rtwdev, u32 addr);
static u32 rtw89_pci_ops_read32(struct rtw89_dev *rtwdev, u32 addr);
static void rtw89_pci_ops_write8(struct rtw89_dev *rtwdev, u32 addr, u8 data);
static void rtw89_pci_ops_write16(struct rtw89_dev *rtwdev, u32 addr, u16 data);
static void rtw89_pci_ops_write32(struct rtw89_dev *rtwdev, u32 addr, u32 data);
#define readb(p)     (*(volatile u8 *)(p))
#define readw(p)     (*(volatile u16 *)(p))
#define readl(p)     (*(volatile u32 *)(p))
#define writeb(v, p) (*(volatile u8 *)(p) = (v))
#define writew(v, p) (*(volatile u16 *)(p) = (v))
#define writel(v, p) (*(volatile u32 *)(p) = (v))
#define upper_32_bits(x) ((u32)((u64)(x) >> 32))
#define lower_32_bits(x) ((u32)(x))

static inline u8 rtw89_read8(struct rtw89_dev *d, u32 a) { return rtw89_pci_ops_read8(d, a); }
static inline u16 rtw89_read16(struct rtw89_dev *d, u32 a) { return rtw89_pci_ops_read16(d, a); }
static inline u32 rtw89_read32(struct rtw89_dev *d, u32 a) { return rtw89_pci_ops_read32(d, a); }
static inline void rtw89_write8(struct rtw89_dev *d, u32 a, u8 v) { rtw89_pci_ops_write8(d, a, v); }
static inline void rtw89_write16(struct rtw89_dev *d, u32 a, u16 v) { rtw89_pci_ops_write16(d, a, v); }
static inline void rtw89_write32(struct rtw89_dev *d, u32 a, u32 v) { rtw89_pci_ops_write32(d, a, v); }
static inline void rtw89_write8_set(struct rtw89_dev *d, u32 a, u8 b) { rtw89_write8(d, a, rtw89_read8(d, a) | b); }
static inline void rtw89_write16_set(struct rtw89_dev *d, u32 a, u16 b) { rtw89_write16(d, a, rtw89_read16(d, a) | b); }
static inline void rtw89_write32_set(struct rtw89_dev *d, u32 a, u32 b) { rtw89_write32(d, a, rtw89_read32(d, a) | b); }
static inline void rtw89_write8_clr(struct rtw89_dev *d, u32 a, u8 b) { rtw89_write8(d, a, rtw89_read8(d, a) & (u8)~b); }
static inline void rtw89_write16_clr(struct rtw89_dev *d, u32 a, u16 b) { rtw89_write16(d, a, rtw89_read16(d, a) & (u16)~b); }
static inline void rtw89_write32_clr(struct rtw89_dev *d, u32 a, u32 b) { rtw89_write32(d, a, rtw89_read32(d, a) & ~b); }
static inline u32 rtw89_read32_mask(struct rtw89_dev *d, u32 a, u32 m) { return (rtw89_read32(d, a) & m) >> __ffs(m); }
static inline u16 rtw89_read16_mask(struct rtw89_dev *d, u32 a, u32 m) { return (u16)((rtw89_read16(d, a) & m) >> __ffs(m)); }
static inline u8 rtw89_read8_mask(struct rtw89_dev *d, u32 a, u32 m) { return (u8)((rtw89_read8(d, a) & m) >> __ffs(m)); }
static inline void rtw89_write32_mask(struct rtw89_dev *d, u32 a, u32 m, u32 v)
{
    u32 s = __ffs(m);
    rtw89_write32(d, a, (rtw89_read32(d, a) & ~m) | ((v << s) & m));
}
static inline void rtw89_write16_mask(struct rtw89_dev *d, u32 a, u32 m, u16 v)
{
    m &= 0xffff;
    u32 s = __ffs(m);
    rtw89_write16(d, a, (u16)((rtw89_read16(d, a) & ~m) | (((u32)v << s) & m)));
}
static inline void rtw89_write8_mask(struct rtw89_dev *d, u32 a, u32 m, u8 v)
{
    m &= 0xff;
    u32 s = __ffs(m);
    rtw89_write8(d, a, (u8)((rtw89_read8(d, a) & ~m) | (((u32)v << s) & m)));
}
/* phy.h's: the BB registers sit at cr_base (0x10000) in the window */
#define RTW_PHY_BASE 0x10000u
static inline void rtw89_phy_write8(struct rtw89_dev *d, u32 a, u8 v) { rtw89_write8(d, a + RTW_PHY_BASE, v); }
static inline void rtw89_phy_write16(struct rtw89_dev *d, u32 a, u16 v) { rtw89_write16(d, a + RTW_PHY_BASE, v); }
static inline void rtw89_phy_write32(struct rtw89_dev *d, u32 a, u32 v) { rtw89_write32(d, a + RTW_PHY_BASE, v); }
static inline void rtw89_phy_write32_set(struct rtw89_dev *d, u32 a, u32 b) { rtw89_write32_set(d, a + RTW_PHY_BASE, b); }
static inline void rtw89_phy_write32_clr(struct rtw89_dev *d, u32 a, u32 b) { rtw89_write32_clr(d, a + RTW_PHY_BASE, b); }
static inline void rtw89_phy_write32_mask(struct rtw89_dev *d, u32 a, u32 m, u32 v) { rtw89_write32_mask(d, a + RTW_PHY_BASE, m, v); }
static inline u8 rtw89_phy_read8(struct rtw89_dev *d, u32 a) { return rtw89_read8(d, a + RTW_PHY_BASE); }
static inline u16 rtw89_phy_read16(struct rtw89_dev *d, u32 a) { return rtw89_read16(d, a + RTW_PHY_BASE); }
static inline u32 rtw89_phy_read32(struct rtw89_dev *d, u32 a) { return rtw89_read32(d, a + RTW_PHY_BASE); }
static inline u32 rtw89_phy_read32_mask(struct rtw89_dev *d, u32 a, u32 m) { return rtw89_read32_mask(d, a + RTW_PHY_BASE, m); }
static u32 rtw89_phy_read_rf_v1(struct rtw89_dev *rtwdev, enum rtw89_rf_path rf_path, u32 addr, u32 mask);
static bool rtw89_phy_write_rf_v1(struct rtw89_dev *rtwdev, enum rtw89_rf_path rf_path, u32 addr, u32 mask, u32 data);
static inline u32 rtw89_read_rf(struct rtw89_dev *d, enum rtw89_rf_path p, u32 a, u32 m) { return rtw89_phy_read_rf_v1(d, p, a, m); }
static inline void rtw89_write_rf(struct rtw89_dev *d, enum rtw89_rf_path p, u32 a, u32 m, u32 v) { rtw89_phy_write_rf_v1(d, p, a, m, v); }

/* PCI config space (pci.c uses Linux's names) */
#define pci_read_config_dword(p, o, v) (*(v) = pci_read32((p), (uint16_t)(o)), 0)
#define pci_read_config_byte(p, o, v)  (*(v) = pci_read8((p), (uint16_t)(o)), 0)
#define pci_write_config_byte(p, o, v) (pci_write8((p), (uint16_t)(o), (v)), 0)
#define pci_write_config_dword(p, o, v) (pci_write32((p), (uint16_t)(o), (v)), 0)

/* bitmaps (rtwdev->flags) */
#define test_bit(n, a)  (((a)[(n) / 64] >> ((n) % 64)) & 1)
#define set_bit(n, a)   ((a)[(n) / 64] |= 1UL << ((n) % 64))
#define clear_bit(n, a) ((a)[(n) / 64] &= ~(1UL << ((n) % 64)))

/* ------------------------------------------------ sk_buff, as much as fw.c needs */
struct sk_buff {
    u8 *head, *data;
    u32 len, size;
};
static struct sk_buff *dev_alloc_skb(u32 size)
{
    struct sk_buff *s = kmalloc(sizeof *s + size + 64);
    if (!s) return 0;
    s->head = (u8 *)(s + 1);
    s->data = s->head;
    s->len = 0;
    s->size = size + 64;
    return s;
}
static void dev_kfree_skb_any(struct sk_buff *s) { if (s) kmfree(s); }
#define dev_kfree_skb(s) dev_kfree_skb_any(s)
static void skb_reserve(struct sk_buff *s, u32 n) { s->data += n; }
static void *skb_put(struct sk_buff *s, u32 n) { u8 *p = s->data + s->len; s->len += n; return p; }
static void *skb_put_data(struct sk_buff *s, const void *d, u32 n) { void *p = skb_put(s, n); memcpy(p, d, n); return p; }
static void *skb_push(struct sk_buff *s, u32 n) { s->data -= n; s->len += n; return s->data; }

#include "rtw89_glue.h"
#include "rtw89_pci.c"
#include "rtw89_mac.c"
#include "rtw89_phy.c"
#include "rtw89_fw.c"
#include "rtw89_8851b_rfk.c"
#include "rtw89_8851b.c"
#include "wlan_scan.c"
#include "rtw89_glue.c"
