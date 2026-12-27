// SPDX-License-Identifier: GPL-2.0-only
/* rtl8127_hw.c -- the RTL8127A's hardware side, included by rtl8127.c (module rtl8127).
 *
 * Taken from Linux 7.3 (tag v7.3, git.kernel.org torvalds/linux.git):
 *   drivers/net/ethernet/realtek/r8169_main.c, r8169_phy_config.c, r8169_firmware.c:
 *     Copyright (c) 2002 ShuChen <shuchen@realtek.com.tw>
 *     Copyright (c) 2003 - 2007 Francois Romieu <romieu@fr.zoreil.com>
 *     Copyright (c) a lot of people too. Please respect their work.
 *   drivers/net/phy/realtek/realtek_main.c (the "Realtek Internal NBASE-T PHY" entry: its status, abilities and
 *     negotiation), Copyright (c) 2004 Freescale Semiconductor, Inc.
 * GPL-2.0.  Only the RTL8127A's paths (RTL_GIGA_MAC_VER_80) are here, as functions of the same names where Linux has them;
 * phylib's generic parts (genphy_*) are written out for this one PHY.  What differs from Linux is said where it is.
 *
 * rtl8127.c defines r8/r16/r32/w8/w16/w32 (the registers), pdev, mac_rev and the log before it includes this file. */

/* ------------------------------------------------------------ registers (r8169_main.c) */
#define R_MAC0        0x00
#define R_MAC4        0x04
#define R_MAR0        0x08
#define R_CNT_LO      0x10            /* CounterAddrLow: the tally counters' address, bit 3 CounterDump */
#define R_CNT_HI      0x14
#define R_TXD_LO      0x20            /* TxDescStartAddrLow */
#define R_TXD_HI      0x24
#define R_INT_CFG0    0x34            /* INT_CFG0_8125, 8 bit */
#define R_CHIPCMD     0x37
#define R_IMR         0x38            /* IntrMask_8125, 32 bit */
#define R_ISR         0x3c            /* IntrStatus_8125, 32 bit */
#define R_TXCFG       0x40
#define R_RXCFG       0x44
#define R_9346        0x50
#define R_CONFIG1     0x52
#define R_CONFIG2     0x53
#define R_CONFIG3     0x54
#define R_CONFIG5     0x56
#define R_CSIDR       0x64
#define R_CSIAR       0x68
#define R_PHYSTATUS   0x6c
#define R_PMCH        0x6f
#define R_ERIDR       0x70
#define R_ERIAR       0x74
#define R_INT_CFG1    0x7a            /* INT_CFG1_8125, 16 bit */
#define R_TXPOLL      0x90            /* TxPoll_8125, 16 bit: bit 0 */
#define R_OCPDR       0xb0            /* the MAC's OCP registers */
#define R_GPHY_OCP    0xb8            /* the PHY's OCP registers */
#define R_MCU         0xd3
#define R_RXMAX       0xda
#define R_CPCMD       0xe0
#define R_INTRMIT     0xe2
#define R_RXD_LO      0xe4
#define R_RXD_HI      0xe8
#define R_MISC        0xf0
#define R_MAC0_BKP    0x19e0
#define R_RSS_CTRL    0x4500
#define R_Q_NUM_CTRL  0x4800
#define R_EEE_TXIDLE  0x6048

#define CMD_STOPREQ   0x80
#define CMD_RESET     0x10
#define CMD_RXENB     0x08
#define CMD_TXENB     0x04
#define MCU_NOW_IS_OOB 0x80
#define MCU_RXTX_EMPTY 0x30
#define MCU_LL_RDY    0x02
#define RXDV_GATED_EN (1u << 19)
#define INT_CFG0_CLKREQEN 0x08
#define CFG3_RDY_TO_L23 0x02
#define CFG3_LINKUP   0x10
#define CFG5_ASPM_EN  0x01
#define CFG5_LANWAKE  0x02
#define CFG5_UWF      0x10
#define CFG5_MWF      0x20
#define CFG5_BWF      0x40
#define CFG2_PME_SIGNAL 0x20
#define D3_NO_PLL_DOWN 0xc0
#define CPCMD_MASK    0x2063          /* Normal_mode | RxVlan | RxChkSum | INTT_MASK */
#define CPCMD_RXCSUM  0x0020
/* RxConfig: RX_FETCH_DFLT_8125 | RX_PAUSE_SLOT_ON | RX_DMA_BURST, then the accept bits */
#define RXCFG_BASE    ((8u << 27) | (1u << 11) | (7u << 8))
#define RX_VLAN_8125  (3u << 22)
#define ACCEPT_MASK   0x3f
#define ACCEPT_ALL    0x01
#define ACCEPT_MINE   0x02
#define ACCEPT_MULTI  0x04
#define ACCEPT_BCAST  0x08
#define TXCFG_VAL     ((7u << 8) | (3u << 24))   /* TX_DMA_BURST unlimited, the shortest gap */
/* interrupt causes (the low half of IntrStatus_8125 in one-vector mode) */
#define I_ROK         0x0001
#define I_RER         0x0002
#define I_TOK         0x0004
#define I_TER         0x0008
#define I_RDU         0x0010
#define I_LINKCHG     0x0020
#define I_FOVW        0x0040
#define I_TDU         0x0080
#define I_SYSERR      0x8000
#define IRQ_BITS      (I_ROK | I_RER | I_RDU | I_LINKCHG | I_FOVW)
/* descriptors */
#define D_OWN         0x80000000u
#define D_EOR         0x40000000u
#define D_FS          0x20000000u
#define D_LS          0x10000000u
#define RX_RES        (1u << 21)      /* an error: one of RWT, RUNT, CRC */
#define RX_RWT        (1u << 22)
#define RX_RUNT       (1u << 20)
#define RX_CRC        (1u << 19)

/* the PHY's standard registers (Clause 22) through the OCP window */
#define OCP_STD_PHY_BASE 0xa400
#define P_BMCR        0
#define P_BMSR        1
#define P_ID1         2
#define P_ID2         3
#define P_ANAR        4
#define P_ANLPAR      5
#define P_CTRL1000    9
#define P_STAT1000    10
#define P_ESTATUS     15
#define P_PHYSR       0x1a            /* RTL_PHYSR (MII_RESV2) */
#define BMCR_RESET    0x8000
#define BMCR_ANENABLE 0x1000
#define BMCR_PDOWN    0x0800
#define BMCR_ISOLATE  0x0400
#define BMCR_ANRESTART 0x0200
#define BMSR_LSTATUS  0x0004
#define BMSR_ANEGDONE 0x0020
#define ADV_10H       0x0020
#define ADV_10F       0x0040
#define ADV_100H      0x0080
#define ADV_100F      0x0100
#define ADV_100BASE4  0x0200
#define ADV_PAUSE     0x0400
#define ADV_ASYM      0x0800
#define ADV_1000F     0x0200          /* CTRL1000 */
#define ADV_1000H     0x0100
/* the NBASE-T registers in the PHY's vendor space (realtek_main.c) */
#define RTL_MDIO_AN_EEE_ADV     0xa5d0
#define RTL_MDIO_AN_10GBT_CTRL  0xa5d4
#define RTL_MDIO_AN_10GBT_STAT  0xa5d6
#define RTL_MDIO_PMA_SPEED      0xa616
#define RTL_MDIO_AN_EEE_ADV2    0xa6d4
#define ADV_2500      0x0080          /* MDIO_AN_10GBT_CTRL_ADV2_5G */
#define ADV_5000      0x0100          /* MDIO_AN_10GBT_CTRL_ADV5G */
#define ADV_10000     0x1000          /* MDIO_AN_10GBT_CTRL_ADV10G */
#define LP_2500       0x0020          /* MDIO_AN_10GBT_STAT_LP2_5G */
#define LP_5000       0x0040
#define LP_10000      0x0800
#define PMA_2500      0x2000          /* MDIO_PMA_SPEED_2_5G */
#define PMA_5000      0x4000
#define PMA_10000     0x0001          /* MDIO_SPEED_10G */

/* --------------------------------------------------------------- waits (rtl_loop_wait) */
/* reg's bits under mask all set (want 1) or all clear (want 0) within n looks us apart; width 8, 16 or 32 */
static int wait_bits(int reg, int width, uint32_t mask, int want, uint32_t us, int n)
{
    for (int i = 0; i < n; i++) {
        uint32_t v = width == 8 ? r8(reg) : width == 16 ? r16(reg) : r32(reg);
        if ((v & mask) == (want ? mask : 0)) return 1;
        delay_us(us);
    }
    waits_failed++;
    return 0;
}

/* --------------------------------------------- the MAC's and the PHY's OCP registers */
static int ocp_bad(uint32_t reg) { if (reg & 0xffff0001u) { ocp_errors++; return 1; } return 0; }   /* rtl_ocp_reg_failure */

static void mac_ocp_wr(uint32_t reg, uint16_t v)                 /* r8168_mac_ocp_write */
{
    if (ocp_bad(reg)) return;
    w32(R_OCPDR, 0x80000000u | reg << 15 | v);
}

static uint16_t mac_ocp_rd(uint32_t reg)                         /* r8168_mac_ocp_read */
{
    if (ocp_bad(reg)) return 0;
    w32(R_OCPDR, reg << 15);
    return (uint16_t)r32(R_OCPDR);
}

static void mac_ocp_mod(uint32_t reg, uint16_t mask, uint16_t set)   /* r8168_mac_ocp_modify */
{
    mac_ocp_wr(reg, (uint16_t)((mac_ocp_rd(reg) & ~mask) | set));
}

static void phy_ocp_wr(uint32_t reg, uint16_t v)                 /* r8168_phy_ocp_write */
{
    if (ocp_bad(reg)) return;
    w32(R_GPHY_OCP, 0x80000000u | reg << 15 | v);
    wait_bits(R_GPHY_OCP, 32, 0x80000000u, 0, 25, 10);
}

static int phy_ocp_rd(uint32_t reg)                              /* r8168_phy_ocp_read; -ETIMEDOUT as there (the firmware's loops see it) */
{
    if (ocp_bad(reg)) return 0;
    w32(R_GPHY_OCP, reg << 15);
    return wait_bits(R_GPHY_OCP, 32, 0x80000000u, 1, 25, 10) ? (int)(r32(R_GPHY_OCP) & 0xffff) : -ETIMEDOUT;
}

static void phy_ocp_mod(uint32_t reg, uint16_t mask, uint16_t set)
{
    int v = phy_ocp_rd(reg);
    phy_ocp_wr(reg, (uint16_t)(((v < 0 ? 0 : v) & ~mask) | set));
}

/* phylib's paged registers as r8168g_mdio_write maps them: page 0 is the standard block at 0xa400, page P's
 * registers 16-23 are at P * 16 + (reg - 16) * 2 */
static uint32_t pg_addr(int page, int reg) { return page ? (uint32_t)(page * 16 + (reg - 16) * 2) : (uint32_t)(OCP_STD_PHY_BASE + reg * 2); }
static int  phy_rd(int reg) { return phy_ocp_rd(pg_addr(0, reg)); }
static void phy_mod(int reg, uint16_t mask, uint16_t set) { phy_ocp_mod(pg_addr(0, reg), mask, set); }
static void phy_write_paged(int page, int reg, uint16_t v) { phy_ocp_wr(pg_addr(page, reg), v); }
static void phy_modify_paged(int page, int reg, uint16_t mask, uint16_t set) { phy_ocp_mod(pg_addr(page, reg), mask, set); }

static void r8168g_phy_param(uint16_t parm, uint16_t mask, uint16_t val)     /* page 0x0a43, registers 0x13 and 0x14 */
{
    phy_write_paged(0x0a43, 0x13, parm);
    phy_modify_paged(0x0a43, 0x14, mask, val);
}

static void rtl8125_phy_param(uint16_t parm, uint16_t mask, uint16_t val)    /* MMD VEND2 0xb87c / 0xb87e */
{
    phy_ocp_wr(0xb87c, parm);
    phy_ocp_mod(0xb87e, mask, val);
}

/* ------------------------------------------------- ERI and CSI (DASH, the ASPM latency) */
#define ERIAR_OOB     (2u << 16)
#define ERIAR_MASK_1111 (0xfu << 12)
static uint32_t eri_read(int addr, uint32_t type)                /* _rtl_eri_read */
{
    w32(R_ERIAR, type | ERIAR_MASK_1111 | (uint32_t)addr);
    return wait_bits(R_ERIAR, 32, 0x80000000u, 1, 100, 100) ? r32(R_ERIDR) : 0xffffffffu;
}

static void eri_write(int addr, uint32_t mask, uint32_t v, uint32_t type)   /* _rtl_eri_write */
{
    w32(R_ERIDR, v);
    w32(R_ERIAR, 0x80000000u | type | mask | (uint32_t)addr);
    wait_bits(R_ERIAR, 32, 0x80000000u, 0, 100, 100);
}

static void csi_mod(int addr, uint32_t mask, uint32_t set)       /* rtl_csi_read, rtl_csi_write */
{
    uint32_t fn = (uint32_t)pdev->fn << 16;
    w32(R_CSIAR, ((uint32_t)addr & 0xfff) | fn | 0xf000u);
    uint32_t v = wait_bits(R_CSIAR, 32, 0x80000000u, 1, 10, 100) ? r32(R_CSIDR) : 0xffffffffu;
    w32(R_CSIDR, (v & ~mask) | set);
    w32(R_CSIAR, 0x80000000u | ((uint32_t)addr & 0xfff) | 0xf000u | fn);
    wait_bits(R_CSIAR, 32, 0x80000000u, 0, 10, 100);
}

/* ------------------------------------------------------------------- DASH (rev 04 only) */
#define OOB_CMD_DRIVER_START 0x05
#define OOB_CMD_DRIVER_STOP  0x06
static int dash_type, dash_on;                                   /* rtl_get_dash_type: RTL_DASH_25_BP for revision 04 */
static void dash_driver(int cmd)                                 /* rtl8125bp_driver_start / _stop */
{
    if (!dash_type) return;
    eri_write(0x14, 0x1u << 12, (uint32_t)cmd, ERIAR_OOB);
    eri_write(0x18, 0x1u << 12, 0, ERIAR_OOB);
    eri_write(0x10, 0x1u << 12, 1, ERIAR_OOB);
}

/* -------------------------------------------------------------------- the MAC's start */
static void config_unlock(void) { w8(R_9346, 0xc0); }
static void config_lock(void) { w8(R_9346, 0x00); }
static void pci_commit(void) { (void)r8(R_CHIPCMD); }

static void irq_mask_and_ack(void)                               /* rtl8169_irq_mask_and_ack */
{
    w32(R_IMR, 0);
    w32(R_ISR, 0xffffffffu);
    pci_commit();
}

static void wait_txrx_fifo_empty(void)                           /* rtl_wait_txrx_fifo_empty, VER_63 and up */
{
    w8(R_CHIPCMD, (uint8_t)(r8(R_CHIPCMD) | CMD_STOPREQ));
    wait_bits(R_MCU, 8, MCU_RXTX_EMPTY, 1, 100, 42);              /* rtl_rxtx_empty_cond */
    wait_bits(R_INTRMIT, 16, 0x0103, 1, 100, 42);                /* rtl_rxtx_empty_cond_2 */
}

static void enable_rxdvgate(void)                                /* rtl_enable_rxdvgate */
{
    w32(R_MISC, r32(R_MISC) | RXDV_GATED_EN);
    delay_us(2000);
    wait_txrx_fifo_empty();
}

static void disable_rxdvgate(void) { w32(R_MISC, r32(R_MISC) & ~RXDV_GATED_EN); }

static int hw_reset(void)                                        /* rtl_hw_reset; 1 when the reset ended */
{
    w8(R_CHIPCMD, CMD_RESET);
    return wait_bits(R_CHIPCMD, 8, CMD_RESET, 0, 100, 100);
}

static void hw_init_8125(void)                                   /* rtl_hw_init_8125 */
{
    enable_rxdvgate();
    w8(R_CHIPCMD, (uint8_t)(r8(R_CHIPCMD) & ~(CMD_TXENB | CMD_RXENB)));
    delay_us(1000);
    w8(R_MCU, (uint8_t)(r8(R_MCU) & ~MCU_NOW_IS_OOB));
    mac_ocp_mod(0xe8de, 1u << 14, 0);
    wait_bits(R_MCU, 8, MCU_LL_RDY, 1, 100, 42);                 /* r8168g_wait_ll_share_fifo_ready */
    mac_ocp_wr(0xc0aa, 0x07d0);
    mac_ocp_wr(0xc0a6, 0x0150);
    mac_ocp_wr(0xc01e, 0x5555);
    wait_bits(R_MCU, 8, MCU_LL_RDY, 1, 100, 42);
}

/* rtl8169_cleanup: nothing in or out, then the reset */
static int cleanup(void)
{
    irq_mask_and_ack();
    w32(R_RXCFG, r32(R_RXCFG) & ~ACCEPT_MASK);                   /* rtl_rx_close */
    enable_rxdvgate();
    delay_us(2000);
    return hw_reset();
}

/* rtl_hw_aspm_clkreq_enable(tp, false): the way Linux goes when it may not manage ASPM, and the way taken here always
 * (DeviOS does not run the link's power states; the PCIe side is turned off in rtl8127.c) */
static void aspm_clkreq_off(void)
{
    mac_ocp_mod(0xe092, 0x00ff, 0);
    w8(R_INT_CFG0, (uint8_t)(r8(R_INT_CFG0) & ~INT_CFG0_CLKREQEN));
    w8(R_CONFIG5, (uint8_t)(r8(R_CONFIG5) & ~CFG5_ASPM_EN));
}

static void set_def_aspm_entry_latency(void)                     /* rtl_set_aspm_entry_latency(tp, 0x27): L0s 7 us, L1 16 us */
{
    if (pci_read32(pdev, 0x100) != 0xffffffffu) pci_write8(pdev, 0x070f, 0x27);    /* the extended space by ECAM */
    else csi_mod(0x070c, 0xff000000u, 0x27u << 24);
}

static void hw_start_8125_common(void)                           /* rtl_hw_start_8125_common, VER_80's branches */
{
    w8(R_CONFIG3, (uint8_t)(r8(R_CONFIG3) & ~CFG3_RDY_TO_L23));  /* rtl_pcie_state_l2l3_disable */
    w16(0x382, 0x221b);
    w32(R_RSS_CTRL, 0);
    w16(R_Q_NUM_CTRL, 0);
    mac_ocp_mod(0xd40a, 0x0010, 0x0000);                         /* UPS off */
    w8(R_CONFIG1, (uint8_t)(r8(R_CONFIG1) & ~0x10));
    mac_ocp_wr(0xc140, 0xffff);
    mac_ocp_wr(0xc142, 0xffff);
    mac_ocp_mod(0xd3e2, 0x0fff, 0x03a9);
    mac_ocp_mod(0xd3e4, 0x00ff, 0x0000);
    mac_ocp_mod(0xe860, 0x0000, 0x0080);
    mac_ocp_mod(0xeb58, 0x0001, 0x0000);                         /* the old transmit descriptors */
    w8(0xd8, (uint8_t)(r8(0xd8) & ~0x02));                       /* VER_70, VER_80: the old receive descriptors */
    mac_ocp_mod(0xe614, 0x0f00, 0x0f00);                         /* VER_80 */
    mac_ocp_mod(0xe63e, 0x0c30, 0x0020);
    mac_ocp_mod(0xc0b4, 0x0000, 0x000c);
    mac_ocp_mod(0xeb6a, 0x00ff, 0x0033);
    mac_ocp_mod(0xeb50, 0x03e0, 0x0040);
    mac_ocp_mod(0xe056, 0x00f0, 0x0000);
    mac_ocp_mod(0xe040, 0x1000, 0x0000);
    mac_ocp_mod(0xea1c, 0x0003, 0x0001);
    mac_ocp_mod(0xea1c, 0x0300, 0x0000);                         /* VER_70, VER_80 */
    mac_ocp_mod(0xe0c0, 0x4f0f, 0x4403);
    mac_ocp_mod(0xe052, 0x0080, 0x0068);
    mac_ocp_mod(0xd430, 0x0fff, 0x047f);
    mac_ocp_mod(0xea1c, 0x0004, 0x0000);
    mac_ocp_mod(0xeb54, 0x0000, 0x0001);
    delay_us(1);
    mac_ocp_mod(0xeb54, 0x0001, 0x0000);
    w16(0x1880, (uint16_t)(r16(0x1880) & ~0x0030));
    mac_ocp_wr(0xe098, 0xc302);
    for (int i = 0; i < 10 && mac_ocp_rd(0xe00e) & (1u << 13); i++) delay_us(1000);   /* rtl_mac_ocp_e00e_cond */
    disable_rxdvgate();
}

/* rtl_hw_start with rtl_hw_start_8125 and rtl_hw_start_8127a; rings, size of a frame and the accept bits are the caller's */
static void hw_start(uint16_t cpc, uint64_t txd, uint64_t rxd, int rx_max, int mtu, int promisc)
{
    config_unlock();
    aspm_clkreq_off();
    w16(R_CPCMD, cpc);
    w16(R_EEE_TXIDLE, (uint16_t)(mtu + 14 + 0x20));              /* rtl_set_eee_txidle_timer */
    w8(R_INT_CFG0, 0x00);                                        /* rtl_hw_start_8125 */
    for (int i = 0xa00; i < 0xb00; i += 4) w32(i, 0);            /* no interrupt coalescing */
    w16(R_INT_CFG1, 0x0000);
    mac_ocp_mod(0xea84, 0, 0x0003);                              /* the extended tally counters */
    set_def_aspm_entry_latency();                                /* rtl_hw_start_8127a */
    hw_start_8125_common();
    mac_ocp_mod(0xc0ac, 0, 0x1f80);                              /* rtl_enable_exit_l1 */
    aspm_clkreq_off();                                           /* rtl_hw_aspm_clkreq_enable(tp, true) without ASPM */
    w16(R_RXMAX, (uint16_t)rx_max);                              /* rtl_set_rx_max_size */
    w32(R_TXD_HI, (uint32_t)(txd >> 32));                        /* rtl_set_rx_tx_desc_registers */
    w32(R_TXD_LO, (uint32_t)txd);
    w32(R_RXD_HI, (uint32_t)(rxd >> 32));
    w32(R_RXD_LO, (uint32_t)rxd);
    config_lock();
    pci_commit();                                                /* rtl_jumbo_config: nothing for VER_80 but the read request size (rtl8127.c) */
    w8(R_CHIPCMD, CMD_TXENB | CMD_RXENB);
    w32(R_RXCFG, RXCFG_BASE);                                    /* rtl_init_rxcfg */
    w32(R_TXCFG, TXCFG_VAL);                                     /* rtl_set_tx_config_registers */
    w32(R_RXCFG, r32(R_RXCFG) & ~(RX_VLAN_8125 | 0x30u));        /* rtl_set_rx_config_features: VLAN tags stay in the frame */
    w32(R_MAR0 + 4, 0xffffffffu);                                /* rtl_set_rx_mode: every group */
    w32(R_MAR0, 0xffffffffu);
    w32(R_RXCFG, (r32(R_RXCFG) & ~0x0fu) | ACCEPT_BCAST | ACCEPT_MINE | ACCEPT_MULTI | (promisc ? ACCEPT_ALL : 0));
}

static void rar_set(const uint8_t *a)                            /* rtl_rar_set */
{
    config_unlock();
    w32(R_MAC4, (uint32_t)a[4] | (uint32_t)a[5] << 8);
    pci_commit();
    w32(R_MAC0, (uint32_t)a[0] | (uint32_t)a[1] << 8 | (uint32_t)a[2] << 16 | (uint32_t)a[3] << 24);
    pci_commit();
    config_lock();
}

/* rtl_init_mac_address: the backup copy for the 8125 family, then MAC0; 1 = a real one */
static int mac_valid(const uint8_t *m) { return !(m[0] & 1) && (m[0] | m[1] | m[2] | m[3] | m[4] | m[5]); }
static int read_mac(uint8_t *m, int *from)
{
    for (int i = 0; i < 6; i++) m[i] = r8(R_MAC0_BKP + i);
    *from = 0;
    if (mac_valid(m)) return 1;
    for (int i = 0; i < 6; i++) m[i] = r8(R_MAC0 + i);
    *from = 1;
    return mac_valid(m);
}

/* tally counters (rtl8169_do_counters): 1 when the card wrote them */
static int counters_dump(uint64_t addr)
{
    if (!(r8(R_CHIPCMD) & CMD_RXENB) || r8(R_CHIPCMD) == 0xff) return 0;
    w32(R_CNT_HI, (uint32_t)(addr >> 32));
    pci_commit();
    w32(R_CNT_LO, (uint32_t)addr);
    w32(R_CNT_LO, (uint32_t)addr | 0x08);
    return wait_bits(R_CNT_LO, 32, 0x09, 0, 10, 1000);
}

/* rtl_enable_tx_lpi(tp, false) at each link-up, VER_63 and up: EEE is not negotiated, so the MAC sends no idle */
static void tx_lpi_off(void) { mac_ocp_mod(0xe040, 0x0003, 0); }

/* magic packet (__rtl8169_set_wol for the 8125 family, WAKE_MAGIC only), then rtl_wol_enable_rx */
static void wol_magic(void)
{
    config_unlock();
    mac_ocp_mod(0xc0b6, 0, 0x0001);
    w8(R_CONFIG3, (uint8_t)(r8(R_CONFIG3) & ~CFG3_LINKUP));
    mac_ocp_mod(0xe0c6, 0x3f, 0);
    w8(R_CONFIG5, (uint8_t)((r8(R_CONFIG5) & ~(CFG5_UWF | CFG5_BWF | CFG5_MWF)) | CFG5_LANWAKE));
    w8(R_CONFIG2, (uint8_t)(r8(R_CONFIG2) | CFG2_PME_SIGNAL));
    config_lock();
    w32(R_RXCFG, r32(R_RXCFG) | ACCEPT_BCAST | ACCEPT_MULTI | ACCEPT_MINE);
    disable_rxdvgate();
}

/* ------------------------------------------------- the PHY's firmware (r8169_firmware.c) */
/* the "MDIO" that the firmware's opcodes write: rtl_writephy (r8168g_mdio_write) or mac_mcu_write; ocp_base is shared by
 * both, as tp->ocp_base is in Linux */
static uint32_t ocp_base = OCP_STD_PHY_BASE;
static void fw_phy_write(int reg, int v)                         /* r8168g_mdio_write */
{
    if (reg == 0x1f) { ocp_base = v ? (uint32_t)v << 4 : OCP_STD_PHY_BASE; return; }
    if (ocp_base != OCP_STD_PHY_BASE) reg -= 0x10;
    phy_ocp_wr(ocp_base + (uint32_t)reg * 2, (uint16_t)v);
}
static int fw_phy_read(int reg)                                  /* r8168g_mdio_read */
{
    if (reg == 0x1f) return ocp_base == OCP_STD_PHY_BASE ? 0 : (int)(ocp_base >> 4);
    if (ocp_base != OCP_STD_PHY_BASE) reg -= 0x10;
    return phy_ocp_rd(ocp_base + (uint32_t)reg * 2);
}
static void fw_mcu_write(int reg, int v)                         /* mac_mcu_write */
{
    if (reg == 0x1f) { ocp_base = (uint32_t)v << 4; return; }
    mac_ocp_wr(ocp_base + (uint32_t)reg, (uint16_t)v);
}
static int fw_mcu_read(int reg) { return mac_ocp_rd(ocp_base + (uint32_t)reg); }

enum { PHY_READ = 0x0, PHY_DATA_OR = 0x1, PHY_DATA_AND = 0x2, PHY_BJMPN = 0x3, PHY_MDIO_CHG = 0x4, PHY_CLEAR_READCOUNT = 0x7,
       PHY_WRITE = 0x8, PHY_READCOUNT_EQ_SKIP = 0x9, PHY_COMP_EQ_SKIPN = 0xa, PHY_COMP_NEQ_SKIPN = 0xb, PHY_WRITE_PREVIOUS = 0xc,
       PHY_SKIPN = 0xd, PHY_DELAY_MS = 0xe };

/* rtl_fw_format_ok and rtl_fw_data_ok: where the opcodes are and how many; 0 or a reason */
static const char *fw_check(const uint8_t *d, size_t len, uint32_t *start, uint32_t *n, char ver[33])
{
    ver[0] = 0;
    if (len < 4) return "too short";
    if (!get_le32(d)) {                                          /* struct fw_info: magic, version[32], fw_start, fw_len, chksum */
        uint8_t sum = 0;
        if (len < 45) return "too short for its header";
        for (size_t i = 0; i < len; i++) sum = (uint8_t)(sum + d[i]);
        if (sum) return "its checksum is wrong";
        *start = get_le32(d + 36);
        *n = get_le32(d + 40);
        if (*start > len || *n > (len - *start) / 4) return "its header points outside it";
        memcpy(ver, d + 4, 32);
        ver[32] = 0;
    } else {
        if (len % 4) return "not a whole number of opcodes";
        *start = 0;
        *n = (uint32_t)(len / 4);
    }
    for (uint32_t i = 0; i < *n; i++) {
        uint32_t a = get_le32(d + *start + 4 * i), val = a & 0xffff, regno = (a & 0x0fff0000u) >> 16;
        switch (a >> 28) {
        case PHY_READ: case PHY_DATA_OR: case PHY_DATA_AND: case PHY_CLEAR_READCOUNT: case PHY_WRITE: case PHY_WRITE_PREVIOUS:
        case PHY_DELAY_MS: break;
        case PHY_MDIO_CHG: if (val > 1) return "an opcode out of range"; break;
        case PHY_BJMPN: if (regno > i) return "an opcode out of range"; break;
        case PHY_READCOUNT_EQ_SKIP: if (i + 2 >= *n) return "an opcode out of range"; break;
        case PHY_COMP_EQ_SKIPN: case PHY_COMP_NEQ_SKIPN: case PHY_SKIPN: if (i + 1 + regno >= *n) return "an opcode out of range"; break;
        default: return "an unknown opcode";
        }
    }
    return 0;
}

/* rtl_fw_write_firmware.  The file's waits for the PHY (PHY_BJMPN back to a PHY_READ) end by themselves: rtl8127a-1.fw
 * reads 0xb800 up to 100 times (PHY_READCOUNT_EQ_SKIP).  A damaged file could loop for ever, in Linux too; here it ends
 * after 200000 jumps back, and the caller says so.  Returns how many writes were done, or -1 for such an end. */
static int fw_write(const uint8_t *code, uint32_t n)
{
    int predata = 0, count = 0, writes = 0, back = 0, mcu = 0;
    for (uint32_t index = 0; index < n; index++) {
        uint32_t action = get_le32(code + 4 * index), data = action & 0xffff, regno = (action & 0x0fff0000u) >> 16;
        switch (action >> 28) {
        case PHY_READ: predata = mcu ? fw_mcu_read((int)regno) : fw_phy_read((int)regno); count++; break;
        case PHY_DATA_OR: predata |= (int)data; break;
        case PHY_DATA_AND: predata &= (int)data; break;
        case PHY_BJMPN: index -= regno + 1; if (++back > 200000) return -1; break;
        case PHY_MDIO_CHG: mcu = data != 0; break;
        case PHY_CLEAR_READCOUNT: count = 0; break;
        case PHY_WRITE: if (mcu) fw_mcu_write((int)regno, (int)data); else fw_phy_write((int)regno, (int)data); writes++; break;
        case PHY_READCOUNT_EQ_SKIP: if (count == (int)data) index++; break;
        case PHY_COMP_EQ_SKIPN: if (predata == (int)data) index += regno; break;
        case PHY_COMP_NEQ_SKIPN: if (predata != (int)data) index += regno; break;
        case PHY_WRITE_PREVIOUS: if (mcu) fw_mcu_write((int)regno, predata); else fw_phy_write((int)regno, predata); writes++; break;
        case PHY_SKIPN: index += regno; break;
        case PHY_DELAY_MS: delay_us(data * 1000); break;
        }
    }
    return writes;
}

/* ------------------------------------------------------------- the PHY (r8169_phy_config.c) */
static void rtl8125_common_config_eee_phy(void)
{
    phy_modify_paged(0xa6d, 0x14, 0x0010, 0x0000);
    phy_modify_paged(0xa42, 0x14, 0x0080, 0x0000);
    phy_modify_paged(0xa4a, 0x11, 0x0200, 0x0000);
}

/* rtl8127a_1_hw_phy_config after r8169_apply_firmware (rtl8127.c) */
static void rtl8127a_1_hw_phy_config(void)
{
    phy_modify_paged(0x0a44, 0x11, 0, 1u << 11);                 /* rtl8168g_enable_gphy_10m */

    r8168g_phy_param(0x8415, 0xff00, 0x9300);
    r8168g_phy_param(0x81a3, 0xff00, 0x0f00);
    r8168g_phy_param(0x81ae, 0xff00, 0x0f00);
    r8168g_phy_param(0x81b9, 0xff00, 0xb900);
    rtl8125_phy_param(0x83b0, 0x0e00, 0x0000);
    rtl8125_phy_param(0x83C5, 0x0e00, 0x0000);
    rtl8125_phy_param(0x83da, 0x0e00, 0x0000);
    rtl8125_phy_param(0x83ef, 0x0e00, 0x0000);
    phy_modify_paged(0x0bf3, 0x14, 0x01f0, 0x0160);
    phy_modify_paged(0x0bf3, 0x15, 0x001f, 0x0014);
    phy_modify_paged(0x0bf2, 0x14, 0x6000, 0x0000);
    phy_modify_paged(0x0bf2, 0x16, 0xc000, 0x0000);
    phy_modify_paged(0x0bf2, 0x14, 0x1fff, 0x0187);
    phy_modify_paged(0x0bf2, 0x15, 0x003f, 0x0003);

    r8168g_phy_param(0x8173, 0xffff, 0x8620);
    r8168g_phy_param(0x8175, 0xffff, 0x8671);
    r8168g_phy_param(0x817c, 0x0000, 0x2000);
    r8168g_phy_param(0x8187, 0x0000, 0x2000);
    r8168g_phy_param(0x8192, 0x0000, 0x2000);
    r8168g_phy_param(0x819d, 0x0000, 0x2000);
    r8168g_phy_param(0x81a8, 0x2000, 0x0000);
    r8168g_phy_param(0x81b3, 0x2000, 0x0000);
    r8168g_phy_param(0x81be, 0x0000, 0x2000);
    r8168g_phy_param(0x817d, 0xff00, 0xa600);
    r8168g_phy_param(0x8188, 0xff00, 0xa600);
    r8168g_phy_param(0x8193, 0xff00, 0xa600);
    r8168g_phy_param(0x819e, 0xff00, 0xa600);
    r8168g_phy_param(0x81a9, 0xff00, 0x1400);
    r8168g_phy_param(0x81b4, 0xff00, 0x1400);
    r8168g_phy_param(0x81bf, 0xff00, 0xa600);

    phy_modify_paged(0x0aea, 0x15, 0x0028, 0x0000);

    rtl8125_phy_param(0x84f0, 0xffff, 0x201c);
    rtl8125_phy_param(0x84f2, 0xffff, 0x3117);

    phy_write_paged(0x0aec, 0x13, 0x0000);
    phy_write_paged(0x0ae2, 0x10, 0xffff);
    phy_write_paged(0x0aec, 0x17, 0xffff);
    phy_write_paged(0x0aed, 0x11, 0xffff);
    phy_write_paged(0x0aec, 0x14, 0x0000);
    phy_modify_paged(0x0aed, 0x10, 0x0001, 0x0000);
    phy_write_paged(0x0adb, 0x14, 0x0150);
    rtl8125_phy_param(0x8197, 0xff00, 0x5000);
    rtl8125_phy_param(0x8231, 0xff00, 0x5000);
    rtl8125_phy_param(0x82cb, 0xff00, 0x5000);
    rtl8125_phy_param(0x82cd, 0xff00, 0x5700);
    rtl8125_phy_param(0x8233, 0xff00, 0x5700);
    rtl8125_phy_param(0x8199, 0xff00, 0x5700);

    rtl8125_phy_param(0x815a, 0xffff, 0x0150);
    rtl8125_phy_param(0x81f4, 0xffff, 0x0150);
    rtl8125_phy_param(0x828e, 0xffff, 0x0150);
    rtl8125_phy_param(0x81b1, 0xffff, 0x0000);
    rtl8125_phy_param(0x824b, 0xffff, 0x0000);
    rtl8125_phy_param(0x82e5, 0xffff, 0x0000);

    rtl8125_phy_param(0x84f7, 0xff00, 0x2800);
    phy_modify_paged(0x0aec, 0x11, 0x0000, 0x1000);
    rtl8125_phy_param(0x81b3, 0xff00, 0xad00);
    rtl8125_phy_param(0x824d, 0xff00, 0xad00);
    rtl8125_phy_param(0x82e7, 0xff00, 0xad00);
    phy_modify_paged(0x0ae4, 0x17, 0x000f, 0x0001);
    rtl8125_phy_param(0x82ce, 0xf000, 0x4000);

    rtl8125_phy_param(0x84ac, 0xffff, 0x0000);
    rtl8125_phy_param(0x84ae, 0xffff, 0x0000);
    rtl8125_phy_param(0x84b0, 0xffff, 0xf818);
    rtl8125_phy_param(0x84b2, 0xff00, 0x6000);

    rtl8125_phy_param(0x8ffc, 0xffff, 0x6008);
    rtl8125_phy_param(0x8ffe, 0xffff, 0xf450);

    rtl8125_phy_param(0x8015, 0x0000, 0x0200);
    rtl8125_phy_param(0x8016, 0x0800, 0x0000);
    rtl8125_phy_param(0x8fe6, 0xff00, 0x0800);
    rtl8125_phy_param(0x8fe4, 0xffff, 0x2114);

    rtl8125_phy_param(0x8647, 0xffff, 0xa7b1);
    rtl8125_phy_param(0x8649, 0xffff, 0xbbca);
    rtl8125_phy_param(0x864b, 0xff00, 0xdc00);

    rtl8125_phy_param(0x8154, 0xc000, 0x4000);
    rtl8125_phy_param(0x8158, 0xc000, 0x0000);

    rtl8125_phy_param(0x826c, 0xffff, 0xffff);
    rtl8125_phy_param(0x826e, 0xffff, 0xffff);

    rtl8125_phy_param(0x8872, 0xff00, 0x0e00);
    r8168g_phy_param(0x8012, 0x0000, 0x0800);
    r8168g_phy_param(0x8012, 0x0000, 0x4000);
    phy_modify_paged(0x0b57, 0x13, 0x0000, 0x0001);
    r8168g_phy_param(0x834a, 0xff00, 0x0700);
    rtl8125_phy_param(0x8217, 0x3f00, 0x2a00);
    r8168g_phy_param(0x81b1, 0xff00, 0x0b00);
    rtl8125_phy_param(0x8fed, 0xff00, 0x4e00);

    rtl8125_phy_param(0x88ac, 0xff00, 0x2300);
    phy_modify_paged(0x0bf0, 0x16, 0x0000, 0x3800);
    rtl8125_phy_param(0x88de, 0xff00, 0x0000);
    rtl8125_phy_param(0x80b4, 0xffff, 0x5195);

    r8168g_phy_param(0x8370, 0xffff, 0x8671);
    r8168g_phy_param(0x8372, 0xffff, 0x86c8);

    r8168g_phy_param(0x8401, 0xffff, 0x86c8);
    r8168g_phy_param(0x8403, 0xffff, 0x86da);
    r8168g_phy_param(0x8406, 0x1800, 0x1000);
    r8168g_phy_param(0x8408, 0x1800, 0x1000);
    r8168g_phy_param(0x840a, 0x1800, 0x1000);
    r8168g_phy_param(0x840c, 0x1800, 0x1000);
    r8168g_phy_param(0x840e, 0x1800, 0x1000);
    r8168g_phy_param(0x8410, 0x1800, 0x1000);
    r8168g_phy_param(0x8412, 0x1800, 0x1000);
    r8168g_phy_param(0x8414, 0x1800, 0x1000);
    r8168g_phy_param(0x8416, 0x1800, 0x1000);

    r8168g_phy_param(0x82bd, 0xffff, 0x1f40);

    phy_modify_paged(0x0bfb, 0x12, 0x07ff, 0x0328);
    phy_write_paged(0x0bfb, 0x13, 0x3e14);

    r8168g_phy_param(0x81c4, 0xffff, 0x003b);
    r8168g_phy_param(0x81c6, 0xffff, 0x0086);
    r8168g_phy_param(0x81c8, 0xffff, 0x00b7);
    r8168g_phy_param(0x81ca, 0xffff, 0x00db);
    r8168g_phy_param(0x81cc, 0xffff, 0x00fe);
    r8168g_phy_param(0x81ce, 0xffff, 0x00fe);
    r8168g_phy_param(0x81d0, 0xffff, 0x00fe);
    r8168g_phy_param(0x81d2, 0xffff, 0x00fe);
    r8168g_phy_param(0x81d4, 0xffff, 0x00c3);
    r8168g_phy_param(0x81d6, 0xffff, 0x0078);
    r8168g_phy_param(0x81d8, 0xffff, 0x0047);
    r8168g_phy_param(0x81da, 0xffff, 0x0023);

    rtl8125_phy_param(0x88d7, 0xffff, 0x01a0);
    rtl8125_phy_param(0x88d9, 0xffff, 0x01a0);
    rtl8125_phy_param(0x8ffa, 0xffff, 0x002a);

    rtl8125_phy_param(0x8fee, 0xffff, 0xffdf);
    rtl8125_phy_param(0x8ff0, 0xffff, 0xffff);
    rtl8125_phy_param(0x8ff2, 0xffff, 0x0a4a);
    rtl8125_phy_param(0x8ff4, 0xffff, 0xaa5a);
    rtl8125_phy_param(0x8ff6, 0xffff, 0x0a4a);

    rtl8125_phy_param(0x8ff8, 0xffff, 0xaa5a);
    rtl8125_phy_param(0x88d5, 0xff00, 0x0200);

    r8168g_phy_param(0x84bb, 0xff00, 0x0a00);
    r8168g_phy_param(0x84c0, 0xff00, 0x1600);

    phy_modify_paged(0x0a43, 0x10, 0x0000, 0x0003);

    phy_modify_paged(0xa5b, 0x12, 1u << 15, 0);                  /* rtl8125_legacy_force_mode */
    phy_modify_paged(0x0a43, 0x10, 1u << 2, 0);                  /* rtl8168g_disable_aldps */
    rtl8125_common_config_eee_phy();
}

/* r8127_sfp_init_10g (the RTL8127ATF, an SFP+ cage instead of copper) */
static void r8127_sfp_sds_phy_reset(void)
{
    w8(0x2350, (uint8_t)(r8(0x2350) & ~1u));
    delay_us(1);
    w16(0x233a, 0x801f);
    w8(0x2350, (uint8_t)(r8(0x2350) | 1u));
    delay_us(20);
}

static void r8127_sfp_init_10g(void)
{
    r8127_sfp_sds_phy_reset();
    w16(0x233a, 0x801a);
    w16(0x233e, (uint16_t)((r16(0x233e) & ~0x3003) | 0x1000));
    phy_ocp_wr(0xc40a, 0x0000);
    phy_ocp_wr(0xc466, 0x0003);
    phy_ocp_wr(0xc808, 0x0000);
    phy_ocp_wr(0xc80a, 0x0000);
    phy_ocp_mod(0xc804, 0x000f, 0x000c);
}

/* genphy_resume and rtlgen_resume's 20 ms */
static void phy_resume(void)
{
    phy_mod(P_BMCR, BMCR_PDOWN, 0);
    delay_us(20000);
}

/* genphy_soft_reset (an: autonegotiation on, not on an SFP+ cage): 1 when the PHY came out of its reset */
static int phy_soft_reset(int an)
{
    phy_mod(P_BMCR, BMCR_ISOLATE, (uint16_t)(BMCR_RESET | (an ? BMCR_ANRESTART : 0)));
    for (int i = 0; i < 50; i++) {                               /* phy_poll_reset: 600 ms at most */
        delay_us(12000);
        int v = phy_rd(P_BMCR);
        if (v >= 0 && !(v & BMCR_RESET)) { delay_us(1000); return 1; }
    }
    return 0;
}

/* rtl822x_config_aneg and __genphy_config_aneg for the speeds in adv (Mbit/s, the highest one offered) and pause.
 * Linux offers what the PHY can (rtl822x_get_features: RTL_MDIO_PMA_SPEED and the C22 abilities); the same here, cut at
 * adv.  EEE is not offered: DeviOS has no use for it and it costs latency (Linux offers it). */
static void phy_config_aneg(int adv, int pause, int restart)
{
    int pma = phy_ocp_rd(RTL_MDIO_PMA_SPEED), est = phy_rd(P_ESTATUS);
    uint16_t a10g = 0;
    if (pma < 0) pma = PMA_2500 | PMA_5000 | PMA_10000;
    if (adv >= 2500 && pma & PMA_2500) a10g |= ADV_2500;
    if (adv >= 5000 && pma & PMA_5000) a10g |= ADV_5000;
    if (adv >= 10000 && pma & PMA_10000) a10g |= ADV_10000;
    phy_ocp_mod(RTL_MDIO_AN_10GBT_CTRL, ADV_2500 | ADV_5000 | ADV_10000, a10g);
    phy_ocp_mod(RTL_MDIO_AN_EEE_ADV, 0x007e, 0);                 /* EEE: nothing offered (genphy_c45_write_eee_adv's masks) */
    phy_ocp_mod(RTL_MDIO_AN_EEE_ADV2, 0x0003, 0);
    phy_mod(P_ANAR, ADV_10H | ADV_10F | ADV_100H | ADV_100F | ADV_100BASE4 | ADV_PAUSE | ADV_ASYM,  /* genphy_config_advert */
            (uint16_t)(ADV_10H | ADV_10F | ADV_100H | ADV_100F | (pause ? ADV_PAUSE | ADV_ASYM : 0)));
    phy_mod(P_CTRL1000, ADV_1000F | ADV_1000H, (uint16_t)(adv >= 1000 && (est < 0 || est & 0x2000) ? ADV_1000F : 0));
    int bmcr = phy_rd(P_BMCR);
    if (restart || bmcr < 0 || !(bmcr & BMCR_ANENABLE) || bmcr & BMCR_ISOLATE)                    /* genphy_restart_aneg */
        phy_mod(P_BMCR, BMCR_ISOLATE, BMCR_ANENABLE | BMCR_ANRESTART);
}

/* genphy_update_link and rtlgen_decode_physr: the speed in Mbit/s, 0 without a link; *full: full duplex; fiber: SFP+ */
static int phy_link(int *full, int fiber)
{
    int bmcr = phy_rd(P_BMCR), s;
    *full = 0;
    if (bmcr < 0 || bmcr & BMCR_ANRESTART) return 0;             /* negotiating */
    (void)phy_rd(P_BMSR);                                        /* latched low: the second read is now */
    s = phy_rd(P_BMSR);
    if (s < 0 || !(s & BMSR_LSTATUS) || (!fiber && !(s & BMSR_ANEGDONE))) return 0;
    int v = phy_rd(P_PHYSR);
    if (v < 0) return 0;
    *full = !!(v & 0x0008);
    switch (v & 0x0630) {
    case 0x0000: return 10;
    case 0x0010: return 100;
    case 0x0020: return 1000;
    case 0x0200: return 10000;
    case 0x0210: return 2500;
    case 0x0220: return 5000;
    default: return 1;                                           /* a link at a speed it does not name */
    }
}
