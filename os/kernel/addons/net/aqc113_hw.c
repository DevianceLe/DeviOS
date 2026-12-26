// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (C) 2014-2019 aQuantia Corporation
 * Copyright (C) 2019-2020 Marvell International Ltd. */
/* aqc113_hw.c -- the AQC113 family's hardware side: its firmware's mailbox, the reset, the packet buffers, the receive
 * filters, the rings' registers, interrupts (part of aqc113.c, which includes it).
 *
 * Taken from Linux 7.3, drivers/net/ethernet/aquantia/atlantic: hw_atl2/ (hw_atl2.c, hw_atl2_utils.c, hw_atl2_utils_fw.c,
 * hw_atl2_utils.h, hw_atl2_llh.c, hw_atl2_llh_internal.h), hw_atl/ (hw_atl_b0.c, hw_atl_llh.c, hw_atl_llh_internal.h),
 * aq_hw_utils.c, aq_nic.c.
 * Changed for DeviOS: cut down to one queue each way in one traffic class, on aqc113.c's register access,
 * with the waits as steps (aqc113.c) and log lines.  Each function says which of Linux's it is.
 *
 * Not taken: time stamps (PTP), MACsec, RSS, VLAN and flow filters, rate limits, EEE (not offered, as in Linux). */

/* ------------------------------------------------------------ registers */
#define R_ALIVE     0x0010           /* never all ones while the card is there */
#define R_MIF_ID    0x001C
#define R_HW_VER    0x00F4
#define R_SEM_ART   0x03AC           /* the lock of the filters' action table, shared with the firmware: reading 1 takes it */
#define R_FW_WROTE  0x0E00           /* 1: we have written the mailbox */
#define R_FW_BUSY   0x0E04           /* bit 0: the firmware has not read it yet */
#define R_FW_REQ    0x0F00           /* bit 0: the card asks for a firmware from us: it has none of its own */
#define R_FW_REQCLR 0x0F08
#define R_PCI_CTL   0x1000           /* bit 5: extended tags */
#define R_ISR       0x2000           /* interrupt causes; clear, mask set, mask clear, masked by itself */
#define R_ISCR      0x2050
#define R_IMSR      0x2060
#define R_IMCR      0x2070
#define R_IAMR      0x2090
#define R_IMAP      0x2100           /* ring 0: receive bits 0-15, send bits 16-31 */
#define R_IMAP_GEN  0x2180
#define R_IGCR      0x2300           /* how interrupts leave the card */
#define R_BOOT      0x3040
#define  B_REBOOT     (1u << 0)
#define  B_STARTED    (1u << 24)
#define  B_CRASH      (1u << 27)
#define  B_BOOTFAIL   (1u << 28)
#define  B_FWFAIL     (1u << 29)
#define  B_DONE       (1u << 31)
#define  B_BAD        (B_CRASH | B_BOOTFAIL | B_FWFAIL)
#define R_RPB_LBK   0x5000
#define R_L2_BC_TAG 0x50F0
#define R_L2        0x5100           /* bit 0 broadcasts, bit 3 every frame */
#define R_RPF2      0x5104           /* bit 11: the second generation's filters */
#define R_UC_LO(i)  (0x5110 + (i) * 8)
#define R_UC_HI(i)  (0x5114 + (i) * 8)
#define R_MC(i)     (0x5250 + (i) * 4)
#define R_MC_MASK   0x5270
#define R_VLAN      0x5280
#define R_VLAN_TYPE 0x5284
#define R_VLAN_F(i) (0x5290 + (i) * 4)
#define R_RSS_CTL   0x54C0
#define R_UP_TC     0x54C4
#define R_RSS_TYPE  0x54C8
#define R_KEY_CTL   0x54D0
#define R_KEY_DATA  0x54D4
#define R_RPO       0x5580           /* receive checksums */
#define R_LRO_EN    0x5590
#define R_LRO_CTL   0x5594
#define R_LRO_MAX   0x5598
#define R_LRO_DESC  0x55A0
#define R_LRO_TIME  0x5620
#define R_RPB       0x5700           /* bit 0: the receive buffer is on */
#define R_RPB_SIZE  0x5710
#define R_RPB_XOFF  0x5714           /* bit 31: ask the other side to pause when it fills up */
#define R_RX_TC     0x5900
#define R_RX_CACHE  0x5A00
#define R_RX_CDONE  0x5A10
#define R_RX_INT    0x5A30
#define R_RX_ITR    0x5A40
#define R_RX_LO(q)  (0x5B00 + (q) * 0x20)
#define R_RX_HI     0x5B04
#define R_RX_CTL(q) (0x5B08 + (q) * 0x20)
#define R_RX_HEAD   0x5B0C
#define R_RX_TAIL   0x5B10
#define R_RX_BUF    0x5B18
#define R_RX_DCA    0x6100
#define R_RX_DCAC   0x6180
#define R_REDIR(i)  (0x6200 + (i) * 4)
#define R_L3_SEL    0x6500
#define R_RX_FRAMES 0x6800           /* the DMA's own counts */
#define R_RX_DROP   0x6818           /* no descriptor free */
#define R_ART_EN    0x6FF0
#define R_TPB_LBK   0x7000
#define R_TPS_ARB   0x7100
#define R_TPS_DATA  0x7110
#define R_TPS_DARB  0x7200
#define R_TPS_DESC  0x7210
#define R_TPS_VM    0x7300
#define R_TPS_LIM   0x7310
#define R_TPS_RATE(q) (0x7408 + (q) * 0x10)
#define R_TPO       0x7800           /* send checksums */
#define R_LSO_EN    0x7810
#define R_LSO_F1    0x7820
#define R_LSO_F2    0x7824
#define R_TPB       0x7900           /* bit 0: the send buffer is on */
#define R_TPB_SIZE  0x7910
#define R_TPB_WM    0x7914
#define R_TX_TC     0x799C
#define R_LT_CTL    0x7A1C
#define R_TDM_LIM   0x7B04
#define R_TX_INT    0x7B40
#define R_TX_LO(q)  (0x7C00 + (q) * 0x40)
#define R_TX_HI     0x7C04
#define R_TX_CTL(q) (0x7C08 + (q) * 0x40)
#define R_TX_HEAD   0x7C0C
#define R_TX_TAIL   0x7C10
#define R_TX_WB     0x7C18
#define R_TX_ITR    0x7C28
#define R_TX_DCA    0x8400
#define R_TX_DCAC   0x8480
#define R_TX_FRAMES 0x8800
#define R_ART(i)    (0x14000 + (i) * 16)     /* what to do with a frame: wanted tag, mask, action */

/* the firmware's mailbox: struct fw_interface_in (ours to write) and fw_interface_out (its own), byte offsets */
#define IN(o)       (0x12000 + (o))
#define  I_MTU        0
#define  I_MAC        8
#define  I_CONTROL    16             /* bits 0-3: what the computer wants of it */
#define   MODE_ACTIVE   1
#define   MODE_PROXY    2            /* asleep, listens for wake-up packets */
#define   MODE_SHUTDOWN 4
#define  I_LINK       24             /* struct link_options_s: */
#define   L_UP          (1u << 0)
#define   L_AGAIN       (1u << 1)
#define   L_RATES       0x0000FF00u  /* 10M 100M 1G 2.5G (two kinds) 5G (two kinds) 10G; half duplex is in bits 5-7 */
#define   L_PAUSE_RX    (1u << 24)
#define   L_PAUSE_TX    (1u << 25)
#define   L_OURS        0xFB1FFFFFu  /* also: lowest speed, loops (2-4), EEE (16-20), fewer speeds on a bad cable (27-31): all off */
#define  I_WOL        40
#define OUT(o)      (0x13000 + (o))
#define  O_TID        0              /* two counters: equal when nothing is being written */
#define  O_VERSION    4              /* bundle, MAC, PHY: major, minor, build(16); then the interface's version */
#define  O_LINK       20             /* state(4), rate(4), pause tx, rx, EEE, full duplex */
#define  O_MAC_HEALTH 1552           /* ready, fault; degrees; heart beat(16); fault code(16) */
#define  O_PHY_HEALTH 1568
#define  O_CAPS       1608
#define  O_PARTNER    1632           /* what the other side offers */
#define  O_STATS      1792
#define  O_FILTERS    1908

/* aq_hw_write_reg_bit: writes only what changes */
static void fld(int r, uint32_t mask, int shift, uint32_t v)
{
    uint32_t o = rd(r), n = (o & ~mask) | v << shift;
    if (n != o) wr(r, n);
}

/* wait until (register & mask) == want, up to t microseconds; 0 or -ETIMEDOUT */
static int wait_reg(int r, uint32_t mask, uint32_t want, uint32_t t, uint32_t step)
{
    for (uint32_t w = 0; (rd(r) & mask) != want; w += step) {
        if (w >= t) return -ETIMEDOUT;
        delay_us(step);
    }
    return 0;
}

/* --------------------------------------------------- the firmware's mailbox */
static int fw_late;                  /* requests it did not answer in time */

/* hw_atl2_shared_buffer_read_block: n words that belong together, while the firmware writes them; 0 or -ETIMEDOUT */
static int fw_read(int off, uint32_t *d, int n)
{
    for (int t = 0; t < 200; t++) {
        uint32_t a = rd(OUT(O_TID));
        if ((a & 0xFFFF) == a >> 16) {
            for (int i = 0; i < n; i++) d[i] = rd(OUT(off + 4 * i));
            if (rd(OUT(O_TID)) == a) return 0;
        }
        delay_us(100);
    }
    memset(d, 0, (size_t)n * 4);
    return -ETIMEDOUT;
}

/* hw_atl2_shared_buffer_finish_ack: the firmware takes what we have written */
static int fw_go(const char *what)
{
    fld(R_FW_WROTE, 1, 0, 1);
    int rc = wait_reg(R_FW_BUSY, 1, 0, 100000, 100);
    if (rc && fw_late++ < 8) klog(KLOG_ERR, "aqc113: the firmware did not take \"%s\" within 100 ms (BOOT %08x)", what, rd(R_BOOT));
    return rc;
}

/* aq_a2_fw_set_state, _set_link_speed, _set_mpi_flow_control, _set_downshift and _set_phyloopback in one: all speeds, no
 * EEE.  Pause frames: we stop when the other side asks; we never ask it to stop (a computer that hangs with a full ring
 * would stop its switch) */
static int fw_link_on(void)
{
    wr(IN(I_LINK), (rd(IN(I_LINK)) & ~L_OURS) | L_UP | L_RATES | L_PAUSE_RX);
    return fw_go("link on");
}

/* aq_a2_fw_renegotiate */
static void fw_again(void)
{
    uint32_t v = rd(IN(I_LINK));
    wr(IN(I_LINK), v | L_AGAIN);
    fw_go("negotiate again");
    wr(IN(I_LINK), v & ~L_AGAIN);
}

/* aq_a2_fw_deinit: what Linux does when the interface goes down */
static void fw_down(void)
{
    wr(IN(I_CONTROL), (rd(IN(I_CONTROL)) & ~15u) | MODE_SHUTDOWN);
    fw_go("shutdown");
}

/* aq_a2_fw_set_wol_params: what Linux does when the computer goes off */
static void fw_sleep(const uint8_t *m)
{
    wr(IN(I_MAC), get_le32(m));
    wr(IN(I_MAC + 4), get_le16(m + 4));
    wr(IN(I_WOL), 1);                                        /* by a magic packet */
    for (int i = 4; i < 16; i += 4) wr(IN(I_WOL + i), 0);
    wr(IN(I_CONTROL), (rd(IN(I_CONTROL)) & ~15u) | MODE_PROXY);
    fw_go("sleep");
}

/* ------------------------------------------------------- the receive filters */
static int art_base, uc_base;        /* the first entries that are ours, not the firmware's */
#define ART_L2      0                /* the rules, from art_base on: enum HW_ATL2_RPF_ART_INDEX */
#define ART_VLAN    1
#define ART_VUSER   40
#define ART_PCP     56
#define NUC         38
#define TAG_L2      0x7Fu            /* the tag's bits: our address, any group address */
#define TAG_VLAN    0x7C00u          /* VLAN, untagged */
#define ACT_NONE    0u
#define ACT_DROP    1u
#define ACT_TC0     0x181u           /* traffic class 0, its queue by the redirection table */

/* hw_atl2_utils_get_filter_caps, as far as we need it */
static int filter_caps(uint32_t *raw)
{
    int rc = fw_read(O_FILTERS, raw, 3);
    int b = (int)(raw[2] >> 16 & 0xFF) * 8;
    uc_base = (int)(raw[0] & 0x3F);
    if (uc_base >= NUC) uc_base = 0;
    art_base = b + ART_PCP + 8 <= 128 ? b : 0;
    return rc;
}

/* hw_atl2_act_rslvr_table_set */
static int art_set(int i, uint32_t tag, uint32_t mask, uint32_t act)
{
    int rc = wait_reg(R_SEM_ART, ~0u, 1, 10000, 1);
    if (rc) return rc;
    i += art_base;
    wr(R_ART(i), tag);
    wr(R_ART(i) + 4, mask);
    wr(R_ART(i) + 8, act);
    wr(R_SEM_ART, 1);
    return 0;
}

/* hw_atl2_hw_init_new_rx_filters */
static int filters_init(void)
{
    uint32_t raw[3];
    int rc = filter_caps(raw), first = art_base / 8, n = (int)(raw[2] >> 24), last;
    last = first + (n ? n : 16);
    if (last > 16) last = 16;
    uint32_t mask = ((1u << last) - 1) & ~((1u << first) - 1);
    fld(R_ART_EN, 0xFFFF, 0, (rd(R_ART_EN) & 0xFFFF) | mask);
    fld(R_L3_SEL, 1u << 23, 23, 1);
    fld(R_UC_HI(uc_base), 0x3Fu << 22, 22, 1);
    fld(R_L2_BC_TAG, 0x3F, 0, 1);
    rc |= art_set(ART_L2, 0, TAG_L2, ACT_DROP);
    rc |= art_set(ART_VLAN, 0, TAG_VLAN, ACT_DROP);
    for (int i = 0; i < 8; i++) rc |= art_set(ART_PCP + i, (uint32_t)i << 29, 7u << 29, ACT_TC0);
    return rc;
}

/* hw_atl2_hw_mac_addr_set */
static void mac_set(const uint8_t *m)
{
    int i = uc_base;
    fld(R_UC_HI(i), 1u << 31, 31, 0);
    wr(R_UC_LO(i), (uint32_t)m[2] << 24 | (uint32_t)m[3] << 16 | (uint32_t)m[4] << 8 | m[5]);
    fld(R_UC_HI(i), 0xFFFF, 0, (uint32_t)m[0] << 8 | m[1]);
    fld(R_UC_HI(i), 7u << 16, 16, 1);
    fld(R_UC_HI(i), 0x3Fu << 22, 22, 1);
    fld(R_UC_HI(i), 1u << 31, 31, 1);
}

/* hw_atl2_hw_packet_filter_set: ours and broadcasts, or every frame (all) */
static int filter_set(int all)
{
    int rc = art_set(ART_L2, 0, TAG_L2, all ? ACT_NONE : ACT_DROP);
    rc |= art_set(ART_VLAN, 0, TAG_VLAN, ACT_NONE);
    fld(R_L2, 1u << 3, 3, (uint32_t)!!all);
    fld(R_VLAN, 1u << 1, 1, 1);
    fld(R_MC(0), 1u << 31, 31, 0);
    fld(R_MC_MASK, 1u << 14, 14, 0);
    fld(R_L2, 1, 0, 1);
    for (int i = 0; i < 33; i++) if (i != uc_base) fld(R_UC_HI(i), 1u << 31, 31, 0);
    return rc;
}

/* ------------------------------------------------------------ the set-up */
/* hw_atl2_init_launchtime, hw_atl2_hw_init_tx_path */
static void tx_path(void)
{
    uint32_t v = rd(R_HW_VER);
    fld(R_LT_CTL, 0xFF00, 8, v < 0x01000000u ? 1 : v >= 0x01005502u ? 2 : 4);
    fld(R_TPB, 1u << 8, 8, 0);                               /* 8 classes of 4 queues */
    fld(R_LSO_F1, 0x00000FFF, 0, 0x0FF6);
    fld(R_LSO_F1, 0x0FFF0000, 16, 0x0FF6);
    fld(R_LSO_F2, 0x00000FFF, 0, 0x0F7F);
    fld(R_TX_INT, 1u << 1, 1, 1);
    fld(R_TX_DCAC, 1u << 31, 31, 0);
    fld(R_TX_DCAC, 15, 0, 0);
    fld(R_TPB, 1u << 2, 2, 1);
    fld(R_TPB, 1u << 5, 5, 0);
    if (rd(R_PCI_CTL) & 1u << 5) { fld(R_TDM_LIM, 0xFF00, 8, 0x7F); fld(R_TDM_LIM, 0x1F, 0, 0x0F); }
}

/* hw_atl2_hw_init_rx_path */
static int rx_path(void)
{
    fld(R_RPB, 1u << 8, 8, 0);
    fld(R_RPB, 3u << 4, 4, 1);
    fld(R_RSS_TYPE, 0x1FF, 0, 0x1FF);
    wr(R_RSS_CTL, 0);
    for (int i = NUC; i--;) {
        fld(R_UC_HI(i), 1u << 31, 31, i == uc_base);
        fld(R_UC_HI(i), 7u << 16, 16, 1);
    }
    wr(R_MC_MASK, 0);
    wr(R_MC(0), 0x00010FFF);
    fld(R_VLAN_TYPE, 0xFFFF0000u, 16, 0x88A8);
    fld(R_VLAN_TYPE, 0x0000FFFFu, 0, 0x8100);
    fld(R_VLAN, 1u << 1, 1, 1);
    fld(R_VLAN, 1u << 2, 2, 1);
    fld(R_VLAN, 7u << 3, 3, 1);
    int rc = filters_init();
    fld(R_RX_INT, 1u << 2, 2, 1);
    fld(R_L2, 7u << 12, 12, 1);
    fld(R_L2, 0xFFFF0000u, 16, 0xFFFF);
    fld(R_RX_DCAC, 1u << 31, 31, 0);
    fld(R_RX_DCAC, 15, 0, 0);
    return rc;
}

/* hw_atl2_hw_qos_set and hw_atl2_hw_queue_to_tc_map_set: the packet buffers, all of them for class 0 */
static void buffers(void)
{
    uint32_t tx = 128, rx = 172;                             /* KiB */
    fld(R_TPS_LIM, 1u << 31, 31, 0);
    fld(R_TPS_LIM, 0x7FF, 0, 0xA);
    fld(R_TPS_VM, 1, 0, 0);
    fld(R_TPB_SIZE, 0xFF, 0, tx);
    fld(R_TPB_WM, 0x1FFF0000, 16, tx * 32 * 66 / 100);
    fld(R_TPB_WM, 0x00001FFF, 0, tx * 32 * 50 / 100);
    fld(R_RPB_SIZE, 0x1FF, 0, rx);
    fld(R_RPB_XOFF, 0x3FFF0000, 16, rx * 32 * 66 / 100);
    fld(R_RPB_XOFF, 0x00003FFF, 0, rx * 32 * 50 / 100);
    fld(R_RPB_XOFF, 1u << 31, 31, 0);
    for (int i = 0; i < 8; i++) fld(R_UP_TC, 7u << 4 * i, 4 * i, 0);
    fld(R_TPB, 1u << 9, 9, 1);
    for (int i = 0; i < 4; i++) wr(R_RX_TC + 4 * i, (uint32_t)(2 * i) * 0x1111u | (uint32_t)(2 * i + 1) * 0x11110000u);
    for (int i = 0; i < 8; i++) wr(R_TX_TC + 4 * i, (uint32_t)i * 0x01010101u);
}

/* hw_atl2_hw_rss_set and hw_atl_b0_hw_rss_hash_set: each class to its first queue, no hash */
static int queues(void)
{
    fld(R_RSS_TYPE, 1u << 12, 12, 1);
    for (int i = 64; i--;) {
        fld(R_REDIR(i), 0xFFFFF, 0, 0 | 4u << 5 | 8u << 10 | 12u << 15);
        fld(R_REDIR(i) + 0x100, 0xFFFFF, 0, 16 | 20u << 5 | 24u << 10 | 28u << 15);
    }
    for (int i = 0; i < 10; i++) {
        wr(R_KEY_DATA, 0);
        fld(R_KEY_CTL, 0x1F, 0, (uint32_t)i);
        fld(R_KEY_CTL, 1u << 5, 5, 1);
        if (wait_reg(R_KEY_CTL, 1u << 5, 0, 10000, 10)) return -ETIMEDOUT;
    }
    return 0;
}

/* hw_atl_b0_hw_offload_set: checksums on, frames are not put together (LRO) */
static void offloads(void)
{
    fld(R_TPO, 1u << 1, 1, 1);
    fld(R_TPO, 1u << 0, 0, 1);
    fld(R_RPO, 1u << 1, 1, 1);
    fld(R_RPO, 1u << 0, 0, 1);
    wr(R_LSO_EN, 0xFFFFFFFF);
    fld(R_RPO, 1u << 2, 2, 1);
    for (int i = 0; i < 4; i++) fld(R_LRO_DESC + 4 * i, 0x33333333, 0, 0x33333333);
    fld(R_LRO_TIME, 0xFFF00000u, 20, 0x61A);
    fld(R_LRO_TIME, 0x000FFC00u, 10, 0);
    fld(R_LRO_TIME, 0x000003FFu, 0, 50);
    fld(R_LRO_CTL, 0x3000, 12, 1);
    fld(R_LRO_CTL, 0x60, 5, 2);
    fld(R_LRO_CTL, 0x8000, 15, 1);
    fld(R_LRO_CTL, 0x1F, 0, 10);
    wr(R_LRO_MAX, 1);
    wr(R_LRO_EN, 0);
    wr(0x2200, 0);
    fld(0x2204, 15, 0, 1);
}

/* hw_atl2_hw_init: what comes after the reset; 0, or a part that did not answer */
static int chip_init(const uint8_t *m)
{
    int bad = 0;
    tx_path();
    if (rx_path()) bad |= 1;
    mac_set(m);
    if (fw_link_on()) bad |= 2;
    buffers();
    if (queues()) bad |= 4;
    fld(R_RPF2, 1u << 11, 11, 1);
    wr(R_IGCR, 0x20000000);
    wr(R_IAMR, 0xFFFFFFFF);
    wr(R_IMAP_GEN, 8u << 24 | 1u << 31 | 8u << 16 | 1u << 23);
    offloads();
    return bad;
}

/* hw_atl_b0_hw_ring_tx_init, hw_atl_b0_hw_ring_rx_init: ring 0 each way, interrupt 0 for what comes in */
static void ring_regs(uint64_t rx, int nrx, uint64_t tx, int ntx, int bufkb)
{
    fld(R_TX_CTL(0), 1u << 31, 31, 0);
    wr(R_TX_LO(0), (uint32_t)tx);
    wr(R_TX_HI, (uint32_t)(tx >> 32));
    fld(R_TX_CTL(0), 0x1FF8, 3, (uint32_t)ntx / 8);
    wr(R_TX_TAIL, 0);
    fld(R_TX_WB, 0x7F00, 8, 0);
    fld(R_IMAP, 0x1F000000, 24, 0);
    fld(R_IMAP, 1u << 31, 31, 0);                            /* not for frames that are out: the ring is looked at when it is needed */
    fld(R_TX_DCA, 0xFF, 0, 0);
    fld(R_TX_DCA, 1u << 31, 31, 0);

    fld(R_RX_CTL(0), 1u << 31, 31, 0);
    fld(R_RX_CTL(0), 1u << 28, 28, 0);
    wr(R_RX_LO(0), (uint32_t)rx);
    wr(R_RX_HI, (uint32_t)(rx >> 32));
    fld(R_RX_CTL(0), 0x1FF8, 3, (uint32_t)nrx / 8);
    fld(R_RX_BUF, 0x1F, 0, (uint32_t)bufkb);
    fld(R_RX_BUF, 0x1F00, 8, 0);
    fld(R_RX_CTL(0), 1u << 29, 29, 0);
    fld(R_IMAP, 0x1F00, 8, 0);
    fld(R_IMAP, 1u << 15, 15, 1);
    fld(R_RX_DCA, 0xFF, 0, 0);
    fld(R_RX_DCA, 7u << 29, 29, 0);
}

/* aq_nic_start from the rings on: aq_vec_start, aq_nic_set_loopback (all off), hw_atl_b0_hw_start */
static void rings_go(void)
{
    fld(R_TX_CTL(0), 1u << 31, 31, 1);
    fld(R_RX_CTL(0), 1u << 31, 31, 1);
    fld(R_TPB_LBK, 1u << 6 | 1u << 7 | 1u << 4, 0, 0);
    fld(R_RPB_LBK, 1u << 6 | 1u << 8 | 1u << 4, 0, 0);
    fld(R_TPB, 1u << 4, 4, 1);
    fld(R_TPB, 1, 0, 1);
    fld(R_RPB, 1, 0, 1);
}

/* hw_atl2_hw_interrupt_moderation_set, "auto": the shortest and the longest wait after a frame, in 2 us */
static void itr_set(int mbps)
{
    uint32_t lo = 0x06, hi = 0x38;                           /* 10 Gbit/s, and before a link */
    long us = kcmdline_int("aqc113.usecs", 0);               /* a fixed wait as `ethtool -C rx-usecs N` sets it */
    if (us > 0 && us <= 510 && (mbps == 10000 || !mbps)) lo = hi = (uint32_t)(us / 2 ? us / 2 : 1);
    else if (mbps == 5000) { lo = 0x0C; hi = 0x70; }
    else if (mbps == 2500) { lo = 0x18; hi = 0xE0; }
    else if (mbps == 1000) { lo = 0x30; hi = 0x80; }
    else if (mbps && mbps <= 100) { lo = 0x04; hi = 0x50; }
    fld(R_TX_INT, 1u << 1, 1, 0);
    fld(R_TX_INT, 1u << 4, 4, 1);
    fld(R_RX_INT, 1u << 2, 2, 0);
    fld(R_RX_INT, 1u << 3, 3, 1);
    for (int i = 32; i--;) {
        wr(R_TX_ITR + 0x40 * i, 2 | 0x0F << 8 | 0x1FF << 16);
        wr(R_RX_ITR + 4 * i, 2 | lo << 8 | hi << 16);
    }
}

/* hw_atl2_hw_init_tx_tc_rate_limit without limits: Linux does it at each link */
static void tx_shares(void)
{
    fld(R_TPS_ARB, 3, 0, 0);
    fld(R_TPS_DARB, 3, 0, 0);
    fld(R_TPB, 1u << 7, 7, 0);
    fld(R_TPS_DESC, 0x0FFF0000, 16, 16352 / 64);
    fld(R_TPS_DESC, 0x1FF, 0, 0x1E);
    fld(R_TPS_DATA, 0x7FFF, 0, 0x640);
    fld(R_TPS_DATA, 0xFFFF0000u, 16, 0xFFF0);
    for (int tc = 0; tc < 8; tc++) {
        fld(R_TPS_RATE(tc * 4), 1u << 31, 31, 0);
        fld(R_TPS_RATE(tc * 4), 0x03FF0000, 16, 1);
        fld(R_TPS_RATE(tc * 4), 0x3FFF, 0, 0);
    }
}

/* aq_nic_stop: hw_atl2_hw_stop and the rings of whoever used the card (all: another system's too); then what the card has
 * under way in memory must end */
static void rings_stop(int all)
{
    wr(R_IMCR, 0xFFFFFFFF);
    wr(R_ISCR, 0xFFFFFFFF);
    for (int i = 0; i < (all ? 32 : 1); i++) {
        fld(R_TX_CTL(i), 1u << 31, 31, 0);
        fld(R_RX_CTL(i), 1u << 31, 31, 0);
    }
    wr(R_RX_CACHE, rd(R_RX_CACHE) ^ 1);                      /* aq_hw_invalidate_descriptor_cache */
    wait_reg(R_RX_CDONE, 1, 1, 10000, 100);
    int c = pci_find_cap(pdev, PCI_CAP_PCIE);
    for (int t = 0; c && pci_read16(pdev, (uint16_t)(c + 10)) & 0x20 && t < 100; t++) delay_us(100);
}
