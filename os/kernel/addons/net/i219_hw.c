// SPDX-License-Identifier: GPL-2.0
/* Copyright(c) 1999 - 2018 Intel Corporation. */
/* i219_hw.c -- the Intel I219's hardware side: the PHY's bus, its sleep (ULP), the resets, what the MAC and the PHY
 * want at a start and at each link (part of i219.c, which includes it).
 *
 * Taken from Linux 7.3, drivers/net/ethernet/intel/e1000e: ich8lan.c, ich8lan.h, phy.c, mac.c, netdev.c, defines.h, regs.h.
 * Changed for DeviOS: cut down to e1000_pch_spt and e1000_pch_cnp with the I217-family PHY (100 to 400
 * series), on i219.c's register access and names, with log lines.  Each function says which of Linux's it is.
 *
 * Not taken: jumbo frames, wake-up and the sleep states, EEE and pause frames (both not offered), time stamps, LEDs. */

#define STRAP       0x000C
#define LTRV        0x00F8           /* what delay the port can bear, told to the chipset */
#define LEDCTL      0x0E00
#define EXTCNF_SIZE 0x0F08
#define FCRTL       0x2160
#define FCRTH       0x2168
#define GCR         0x5B00
#define FFLT_DBG    0x5F04
#define HSFSTS      0xE004           /* the flash: status (low half) and control (high half) */
#define FADDR       0xE008
#define FDATA0      0xE010
#define SW_CONFIG   (1u << 27)       /* FEXTNVM: the driver sets the PHY up from the flash */
#define PH_LED      768, 30
#define PH_RXPATH   769, 20
#define PH_KMRN     769, 16
#define PH_JUMBO    776, 23

static uint32_t phy_id;              /* 0: not reached */

/* wait until (register & mask) == want, up to t milliseconds; 0 or -ETIMEDOUT */
static int wait_reg(int r, uint32_t mask, uint32_t want, uint32_t t)
{
    uint64_t t0 = clock_ms();
    while ((rd(r) & mask) != want) {
        if (clock_ms() - t0 > t) return -ETIMEDOUT;
        delay_us(100);
    }
    return 0;
}

/* --------------------------------------------------- the PHY and its bus */
/* e1000_acquire_swflag_ich8lan.  Other than Linux, which gives up: a flag that is still set after 100 ms is what the
 * system before us left (only the host sets it), and it is taken over.  t: how long to wait for the engine (ms) */
static int own(uint32_t t)
{
    if (is_test) return -ENODEV;
    if (wait_reg(EXTCNF, E_SWFLAG, 0, 100)) klog(KLOG_WARN, "i219: the PHY's flag was left set: taken over");
    set(EXTCNF, E_SWFLAG);
    if (wait_reg(EXTCNF, E_SWFLAG, E_SWFLAG, t)) {
        clr(EXTCNF, E_SWFLAG);
        klog(KLOG_WARN, "i219: the management engine does not give the PHY's flag (%u ms, FWSM %08x, EXTCNF_CTRL %08x)", t, rd(FWSM), rd(EXTCNF));
        return -EBUSY;
    }
    return 0;
}
static void disown(void) { if (rd(EXTCNF) & E_SWFLAG) clr(EXTCNF, E_SWFLAG); }

/* e1000e_read_phy_reg_mdic, e1000e_write_phy_reg_mdic: op 1 writes, 2 reads */
static int mdic(int addr, int reg, int op, uint16_t *v)
{
    uint32_t m = 0;
    wr(MDIC, (op == 1 ? *v : 0u) | (uint32_t)reg << 16 | (uint32_t)addr << 21 | (uint32_t)op << 26);
    for (int i = 0; i < 640 * 3; i++) {
        delay_us(50);
        m = rd(MDIC);
        if (m & (1u << 28)) break;
    }
    if (!(m & (1u << 28))) return -ETIMEDOUT;
    if (m & (1u << 30) || (int)(m >> 16 & 31) != reg) return -EIO;
    if (op == 2) *v = (uint16_t)m;
    return 0;
}

/* __e1000_read_phy_reg_hv, __e1000_write_phy_reg_hv; only between own() and disown() */
static int phy_op(int page, int reg, int op, uint16_t *v)
{
    int addr = page >= 768 ? 1 : 2;
    if (page == 768) page = 0;
    if (reg > 15) {                                          /* registers 0-15 are the same on every page */
        uint16_t p = (uint16_t)(page << 5);
        int rc = mdic(1, 31, 1, &p);
        if (rc) return rc;
    }
    return mdic(addr, reg, op, v);
}
#define RPHY(r, p) phy_op(r, 2, p)
static uint16_t phy_rd(int page, int reg)                    /* 0xFFFF: it failed */
{
    uint16_t v = 0xFFFF;
    return phy_op(page, reg, 2, &v) ? 0xFFFF : v;
}
static int phy_wr(int page, int reg, uint16_t v) { return phy_op(page, reg, 1, &v); }
/* clear and set bits */
static int phy_mod(int page, int reg, uint16_t c, uint16_t s)
{
    uint16_t v;
    int rc = phy_op(page, reg, 2, &v);
    if (rc) return rc;
    v = (uint16_t)((v & ~c) | s);
    return phy_op(page, reg, 1, &v);
}

/* __e1000_access_emi_reg_locked */
static uint16_t emi_rd(uint16_t a) { return phy_wr(PH_EMI_ADDR, a) ? 0xFFFF : phy_rd(PH_EMI_DATA); }
static int emi_wr(uint16_t a, uint16_t v) { int rc = phy_wr(PH_EMI_ADDR, a); return rc ? rc : phy_wr(PH_EMI_DATA, v); }

/* __e1000_read_kmrn_reg, __e1000_write_kmrn_reg: the MAC's end of the link to the PHY */
static uint16_t kmrn_rd(uint32_t off)
{
    wr(KMRN, off << 16 | 1u << 21);
    (void)rd(STATUS);
    delay_us(2);
    return (uint16_t)rd(KMRN);
}
static void kmrn_wr(uint32_t off, uint16_t v)
{
    wr(KMRN, off << 16 | v);
    (void)rd(STATUS);
    delay_us(2);
}

/* e1000_check_reset_block_ich8lan: may the host reset the PHY?  The engine forbids it for a moment while it works on it,
 * and for good in a remote session */
static int phy_free(void) { return !is_test && !wait_reg(FWSM, F_RSPCIPHY, F_RSPCIPHY, 300); }

/* e1000_phy_is_accessible_pchlan (own() held) */
static int phy_there(void)
{
    uint16_t a = 0xFFFF, b = 0xFFFF;
    for (int i = 0; i < 2; i++) {
        if (RPHY(PH_ID1, &a) || a == 0xFFFF) continue;
        if (RPHY(PH_ID2, &b) || b == 0xFFFF) continue;
        break;
    }
    if (a == 0xFFFF || b == 0xFFFF || !(a | b)) return 0;
    phy_id = (uint32_t)a << 16 | b;
    if (!(rd(FWSM) & F_VALID)) {                             /* no engine: the bus back from SMBus, both ends */
        phy_mod(PH_SMB_CTRL, 1, 0);
        clr(CTRL_EXT, X_SMBUS);
    }
    return 1;
}

/* e1000_toggle_lanphypc_pch_lpt: the PHY's power off and on */
static void phy_power_cycle(void)
{
    wr(FEXTNVM3, (rd(FEXTNVM3) & ~0x0C000000u) | 0x08000000u);          /* 50 ms for its configuration */
    uint32_t c = (rd(CTRL) | C_PHYPC_OVR) & ~C_PHYPC_VAL;
    wr(CTRL, c);
    (void)rd(STATUS);
    delay_us(20);
    wr(CTRL, c & ~C_PHYPC_OVR);
    (void)rd(STATUS);
    int n = 20;
    do ms(5); while (!(rd(CTRL_EXT) & X_LPCD) && n--);
    ms(30);
}

/* --------------------------------------------------------------- the flash
 * e1000_flash_cycle_init_ich8lan, e1000_flash_cycle_ich8lan, e1000_read_flash_data32_ich8lan: reads only */
static int flash_rd(uint32_t word, uint32_t *v)
{
    for (int n = 0; n <= 10; n++) {
        delay_us(1);
        uint32_t s = rd(HSFSTS) & 0xFFFF;
        if (!(s & 1u << 14)) return -EIO;                    /* no valid descriptor */
        s |= 2 | 4;                                          /* old errors away */
        wr(HSFSTS, s);
        if (s & 1u << 5 && wait_reg(HSFSTS, 1u << 5, 0, 1000)) return -EBUSY;
        wr(HSFSTS, (rd(HSFSTS) & 0xFFFF) | 1);
        uint32_t c = rd(HSFSTS) >> 16;
        c = (c & ~(3u << 8 | 3u << 1)) | 3u << 8;            /* 4 bytes, a read */
        wr(HSFSTS, c << 16);
        wr(FADDR, word * 2 & 0xFFFFFF);
        c = rd(HSFSTS) >> 16;
        wr(HSFSTS, (c | 1) << 16);                           /* go */
        if (wait_reg(HSFSTS, 1, 1, 1000)) return -ETIMEDOUT;
        if (!(rd(HSFSTS) & 2)) { *v = rd(FDATA0); return 0; }
    }
    return -EIO;
}

/* e1000_valid_nvm_bank_detect_ich8lan, e1000_init_nvm_params_ich8lan: where the valid half begins, in words */
static uint32_t nvm_bank(void)
{
    uint32_t half = ((rd(STRAP) >> 1 & 0x1F) + 1) * 4096 / 2 / 2, v;
    if (!flash_rd(0x13, &v) && (v >> 8 & 0xC0) == 0x80) return 0;
    if (!flash_rd(0x13 + half, &v) && (v >> 8 & 0xC0) == 0x80) return half;
    klog(KLOG_WARN, "i219: no valid half in the flash: the first one is taken");
    return 0;
}

/* e1000_read_nvm_spt */
static int nvm_rd(uint32_t bank, uint32_t word, uint16_t *v)
{
    uint32_t a = bank + word, d;
    int rc = flash_rd(a & ~1u, &d);
    if (!rc) *v = (uint16_t)(a & 1 ? d >> 16 : d);
    return rc;
}

/* ------------------------------------------------- the PHY after its reset */
/* e1000_write_smbus_addr */
static int smbus_addr(void)
{
    uint32_t strap = rd(STRAP), f = strap >> 12 & 3;
    uint16_t v;
    int rc = RPHY(PH_SMB_ADDR, &v);
    if (rc) return rc;
    v = (uint16_t)((v & ~0x7F) | (strap >> 17 & 0x7F) | 0x200 | 0x80);
    if (f--) v = (uint16_t)((v & ~0x1100) | (f & 1) << 8 | (f & 2) << 11);
    return phy_wr(PH_SMB_ADDR, v);
}

/* e1000_sw_lcd_config_ich8lan, e1000_oem_bits_config_ich8lan (own() held): some boards leave it to the driver to bring
 * the PHY's settings from the flash */
static void phy_from_flash(void)
{
    uint32_t n = rd(EXTCNF_SIZE) >> 16 & 0xFF, at = (rd(EXTCNF) >> 16 & 0xFFF) * 2, bank, done = 0, skip = 0;
    int page = 0, rc = 0;
    if (n) {
        rc = smbus_addr();
        if (!rc) rc = phy_wr(PH_LED, (uint16_t)rd(LEDCTL));
        bank = nvm_bank();
        for (uint32_t i = 0; i < n && !rc; i++) {
            uint16_t val, reg;
            if ((rc = nvm_rd(bank, at + i * 2, &val)) || (rc = nvm_rd(bank, at + i * 2 + 1, &reg))) break;
            if (reg == 31) { page = val >> 5; continue; }
            if (page == 800 || (page && page < 768)) { skip++; continue; }      /* wake-up and debugging: other ways in, not taken */
            rc = phy_wr(page, reg & 31, val);
            done++;
        }
    }
    uint32_t pc = rd(PHY_CTRL);
    phy_mod(PH_OEM, 0x44, (uint16_t)((pc & P_GBE_DIS ? 0x40 : 0) | (pc & P_D0_LPLU ? 4 : 0) | (rd(FWSM) & F_RSPCIPHY ? 0x400 : 0)));
    klog(rc ? KLOG_WARN : KLOG_INFO, "i219: the PHY set up from the flash: %u of %u entries, %u left out (%d)", done, n, skip, rc);
}

/* e1000_get_cfg_done_ich8lan, e1000_lan_init_done_ich8lan */
static int cfg_done(void)
{
    ms(10);
    int rc = wait_reg(STATUS, S_INIT_DONE, S_INIT_DONE, 300);
    clr(STATUS, S_INIT_DONE);
    if (rd(STATUS) & S_PHYRA) clr(STATUS, S_PHYRA);
    return rc;
}

/* e1000_post_phy_reset_ich8lan */
static void post_phy_reset(void)
{
    if (!phy_free()) return;
    ms(10);
    if (own(1000)) return;
    phy_mod(PH_PORT_GEN, 0x10, 0);                           /* the host's wake-up registers closed */
    if (rd(FEXTNVM) & SW_CONFIG) phy_from_flash();
    disown();
}

/* e1000e_phy_hw_reset_generic: the PHY alone */
static int phy_reset(void)
{
    if (!phy_free()) return 0;
    if (own(1000)) return -EBUSY;
    uint32_t c = rd(CTRL);
    wr(CTRL, c | C_PHY_RST);
    (void)rd(STATUS);
    delay_us(100);
    wr(CTRL, c);
    (void)rd(STATUS);
    delay_us(300);
    disown();
    return cfg_done();
}

/* e1000_disable_ulp_lpt_lp(force): the PHY out of its deepest sleep.  With an engine the engine does it */
static int ulp_off(void)
{
    uint64_t t0 = clock_ms();
    if (rd(FWSM) & F_VALID) {
        uint32_t f = rd(FWSM);
        wr(H2ME, (rd(H2ME) & ~H_ULP) | H_ENFORCE);
        int rc = wait_reg(FWSM, F_ULP_DONE, 0, 2500);
        clr(H2ME, H_ENFORCE);
        klog(rc ? KLOG_WARN : KLOG_INFO, "i219: [2 sleep] %s (FWSM %08x, after %u ms %08x)", rc ? "the management engine did NOT wake the PHY" :
             f & F_ULP_DONE ? "the management engine woke the PHY from its deepest sleep" : "the PHY was not in its deepest sleep", f,
             (uint32_t)(clock_ms() - t0), rd(FWSM));
        return rc;
    }
    int rc = own(1000);
    if (rc) return rc;
    uint16_t was = 0xFFFF;
    phy_power_cycle();
    uint16_t smb;
    if (RPHY(PH_SMB_CTRL, &smb)) {                           /* the MAC may talk PCIe and the PHY SMBus */
        set(CTRL_EXT, X_SMBUS);
        ms(50);
        rc = RPHY(PH_SMB_CTRL, &smb);
    }
    if (!rc) {
        phy_wr(PH_SMB_CTRL, smb & ~1);                       /* always reports an error: the bus changes under it */
        clr(CTRL_EXT, X_SMBUS);
        rc = phy_mod(PH_PM, 0, 0x4000);                      /* that sleep had switched K1 off */
    }
    if (!rc && !(rc = RPHY(PH_ULP, &was))) {
        phy_wr(PH_ULP, was & ~0x1D74);
        phy_wr(PH_ULP, (uint16_t)((was & ~0x1D74) | 1));     /* take it */
        clr(FEXTNVM7, 1u << 5);
    }
    disown();
    phy_reset();
    post_phy_reset();
    ms(50);
    klog(rc ? KLOG_WARN : KLOG_INFO, "i219: [2 sleep] no management engine: the PHY's power off and on, its deepest sleep off (register %04x, %u ms, %d)",
         was, (uint32_t)(clock_ms() - t0), rc);
    return rc;
}

/* e1000_init_phy_workarounds_pchlan: reach the PHY, whatever the system before us left; 0 or -EIO, -EBUSY */
static int phy_reach(void)
{
    const char *how = "at once";
    uint64_t t0 = clock_ms();
    set(EXTCNF, E_GATE_PHY);                                 /* the MAC does not set the PHY up by itself meanwhile */
    ulp_off();
    int rc = own(1000);
    if (rc) return rc;
    klog(KLOG_INFO, "i219: [3 flag] the PHY's flag is ours (%u ms, EXTCNF_CTRL %08x)", (uint32_t)(clock_ms() - t0), rd(EXTCNF));
    phy_id = 0;
    if (!phy_there()) {
        set(CTRL_EXT, X_SMBUS);                              /* does it talk SMBus? */
        ms(50);
        how = "by SMBus";
        if (!phy_there()) {
            if (!phy_free()) {
                how = "- no: the management engine forbids its power pin";
                rc = -EIO;
            } else {
                how = "after its power went off and on";
                phy_power_cycle();
                if (!phy_there()) {
                    clr(CTRL_EXT, X_SMBUS);                  /* the pin ends SMBus at the PHY */
                    if (!phy_there()) { how = "- no: neither by SMBus nor after its power pin"; rc = -EIO; }
                }
            }
        }
    }
    klog(rc ? KLOG_ERR : KLOG_INFO, "i219: [4 PHY] the PHY answers %s (id %08x, MDIC %08x, CTRL_EXT %08x, %u ms)", how, phy_id, rd(MDIC),
         rd(CTRL_EXT), (uint32_t)(clock_ms() - t0));
    disown();
    if (!rc) {
        if (!phy_free()) klog(KLOG_WARN, "i219: the management engine forbids a reset of the PHY (FWSM %08x)", rd(FWSM));
        else if (phy_reset()) klog(KLOG_INFO, "i219: the MAC did not report the PHY's configuration after its reset (STATUS %08x): it is off here", rd(STATUS));
    }
    return rc;
}

/* -------------------------------------------------------- the reset of all */
/* e1000_reset_hw_ich8lan, e1000e_disable_pcie_master: MAC and PHY in one, or the way between them is not reset.  The
 * rings must be empty (rings_flush) */
static void reset_hw(void)
{
    uint64_t t0 = clock_ms();
    int cfg = 0;
    set(CTRL, C_GIO_DIS);
    if (wait_reg(STATUS, S_GIO_EN, 0, 160)) klog(KLOG_WARN, "i219: bus mastering did not stop (STATUS %08x)", rd(STATUS));
    wr(IMC, 0xFFFFFFFF);
    wr(RCTL, 0);
    wr(TCTL, 8);
    (void)rd(STATUS);
    ms(10);
    uint32_t c = rd(CTRL);
    int phy = phy_free();
    if (phy) c |= C_PHY_RST;
    if (!is_test) own(1000);                                 /* the reset gives it back */
    wr(CTRL, c | C_RST);
    ms(20);                                                  /* no register may be read before: it hangs the card */
    if (wait_reg(CTRL, C_RST, 0, 100)) klog(KLOG_WARN, "i219: the reset does not end (CTRL %08x)", rd(CTRL));
    if (!is_test) disown();
    if (phy) {
        cfg = cfg_done();
        post_phy_reset();
    }
    wr(IMC, 0xFFFFFFFF);
    (void)rd(ICR);
    if (is_test) return;
    set(KABGTXD, 0x00050000);
    klog(KLOG_INFO, "i219: [5 reset] MAC%s reset in %u ms%s (CTRL %08x STATUS %08x EXTCNF_CTRL %08x FEXTNVM %08x)",
         phy ? " and PHY" : " alone (the engine forbids the PHY's)", (uint32_t)(clock_ms() - t0),
         cfg ? ", the PHY's configuration not reported (Linux goes on too)" : "", rd(CTRL), rd(STATUS), rd(EXTCNF), rd(FEXTNVM));
}

/* e1000_configure_k1_ich8lan(false) (own() held) */
static void k1_off(void)
{
    kmrn_wr(7, kmrn_rd(7) & ~2);
    delay_us(40);
    uint32_t x = rd(CTRL_EXT), c = rd(CTRL);                 /* the MAC takes it with a change of speed */
    wr(CTRL, (c & ~0x300u) | C_FRCSPD);
    wr(CTRL_EXT, x | X_SPD_BYPS);
    (void)rd(STATUS);
    delay_us(40);
    wr(CTRL, c);
    wr(CTRL_EXT, x);
    (void)rd(STATUS);
    delay_us(40);
    klog(KLOG_INFO, "i219: K1 off");
}

/* e1000_initialize_hw_bits_ich8lan */
static void hw_bits(void)
{
    set(CTRL_EXT, 1u << 22 | (is_test ? 0 : X_PHYPDEN));
    set(TXDCTL, 1u << 22);
    set(RFCTL, 0xC0);                                        /* no NFS filters */
    if (is_test) return;
    set(TXDCTL1, 1u << 22);
    set(TARC0, 1u << 23 | 1u << 24 | 1u << 26 | 1u << 27);
    uint32_t t1 = rd(TARC1);
    t1 = rd(TCTL) & 1u << 28 ? t1 & ~(1u << 28) : t1 | 1u << 28;
    wr(TARC1, t1 | 1u << 24 | 1u << 26 | 1u << 30);
    set(PBECCSTS, 1u << 16);
    set(CTRL, C_MEHE);
}

/* e1000_setup_link_ich8lan, e1000_setup_copper_link_pch_lpt, e1000_copper_link_setup_82577, e1000_phy_setup_autoneg,
 * e1000_copper_link_autoneg: what we offer, then negotiate.  No pause frames, no EEE */
static int setup_link(void)
{
    wr(FCRTL, 0);
    wr(FCRTH, 0);
    wr(CTRL, (rd(CTRL) | C_SLU) & ~(C_FRCSPD | C_FRCDPX | C_RFCE | C_TFCE));
    if (is_test) return 0;
    if (own(1000)) return -EBUSY;
    int rc = phy_mod(PH_BMCR, 0x0800, 0);                    /* e1000_power_up_phy_copper */
    if (phy_free()) {                                        /* else the link stays the engine's */
        rc |= phy_mod(PH_CFG, 0, 0x8C00);                    /* a slower speed on a bad cable; carrier while sending */
        rc |= phy_mod(PH_MDIX, 0x600, 0x400);                /* crossed or straight: by itself */
        emi_wr(EMI_EEE_ADV, 0);
        rc |= phy_mod(PH_ANAR, 0x0DE0, 0x01E0);              /* 10 and 100 */
        rc |= phy_mod(PH_GCTL, 0x0300, 0x0200);              /* 1000 full duplex */
        /* not Linux's: a PHY whose own bits hold it at 10 Mbit/s although nobody asked for that (iPXE knows of such) */
        uint16_t oem = phy_rd(PH_OEM);
        if (oem != 0xFFFF && oem & 0x44) {
            klog(KLOG_WARN, "i219: the PHY was told to stay slow (OEM %04x, PHY_CTRL %08x): not any more", oem, rd(PHY_CTRL));
            clr(PHY_CTRL, P_D0_LPLU | P_GBE_DIS);
            phy_wr(PH_OEM, (uint16_t)((oem & ~0x44) | 0x400));
        }
        rc |= phy_mod(PH_BMCR, 0, 0x1200);
    }
    disown();
    return rc;
}

/* e1000_init_hw_ich8lan (after setup_link): the sender's descriptors, the bus */
static void init_hw(void)
{
    uint32_t v = (rd(TXDCTL) & ~0x003F003Fu) | 0x0101001F;   /* fetch at 31 left, each reported when sent */
    wr(TXDCTL, v);
    if (is_test) return;
    wr(TXDCTL1, v);
    wr(GCR, (rd(GCR) & ~0x3Fu) | ~0x3Fu);                    /* e1000e_set_pcie_no_snoop: the caches see its writes */
    set(CTRL_EXT, X_RO_DIS);
}

/* e1000_configure_tx (its registers; the ring is i219.c's).  The sender stays off until there is a link (link_tune) */
static void tx_setup(void)
{
    if (!is_test) wr(TXDCTL1, rd(TXDCTL));
    wr(TCTL, (rd(TCTL) & ~0x003FFFF2u) | 8 | 15u << 4 | 63u << 12 | 1u << 24);
    if (!is_spt) return;
    set(IOSFPC, 1u << 16);                                   /* 100 and 200 series: else data can go wrong */
    wr(TARC0, (rd(TARC0) & ~(3u << 28)) | 2u << 28);
}

/* e1000_lv_jumbo_workaround_ich8lan(false): the MAC-PHY settings for frames of 1500 bytes */
static int normal_frames(void)
{
    if (own(1000)) return -EBUSY;
    uint16_t rxp;
    int rc = RPHY(PH_RXPATH, &rxp);
    if (!rc) rc = phy_wr(PH_RXPATH, rxp | 0x4000);           /* the way in shut meanwhile */
    if (!rc) {
        clr(FFLT_DBG, 0xFu << 14);
        kmrn_wr(1, kmrn_rd(1) & ~1);
        kmrn_wr(0x10, (uint16_t)((kmrn_rd(0x10) & ~0xF00) | 0xB00));
        rc |= phy_mod(PH_SMB_CTRL, 0x7F << 5, 0);
        rc |= phy_mod(PH_KMRN, 0, 0x2000);
        rc |= phy_mod(PH_PTR_GAP, 0x3FF << 2, 8 << 2);
        rc |= phy_wr(PH_JUMBO, 0x7E00);
        rc |= phy_mod(PH_PM, 0x400, 0);
        rc |= phy_wr(PH_RXPATH, rxp & ~0x4000);
    }
    disown();
    return rc;
}

/* ------------------------------------------------------------- the link */
/* e1000_platform_pm_pch_lpt: how long the chipset may keep the port waiting (its receive memory at this speed), or it
 * sleeps so deep that frames are lost.  mbit 0: no link, no demand */
static void latency(uint32_t mbit)
{
    uint32_t v = 0, scale = 0, r = 1u << 30;
    if (mbit) {
        uint32_t rxa = (rd(PBA) & 0xFFFF) * 512;
        v = rxa > 1522 ? (rxa - 1522) * (16000 / mbit) : 0;
        while (v > 0x3FF) { scale++; v = (v + 31) / 32; }
        if (scale > 5) return;
        v |= scale << 10;
        uint32_t a = pci_read16(pdev, 0xA8), b = pci_read16(pdev, 0xAA), max = a > b ? a : b;       /* the platform's most */
        if ((uint64_t)(v & 0x3FF) << 5 * (v >> 10 & 7) > (uint64_t)(max & 0x3FF) << 5 * (max >> 10 & 7)) v = max;
        r |= 1u << 31 | 1u << 15;
    }
    wr(LTRV, r | v | v << 16);
}

/* e1000_check_for_copper_link_ich8lan: what the MAC and the PHY need for the speed they agreed on; 0 = done.
 * force: without the PHY, whose flag the engine does not give */
static int link_tune(uint32_t s, int force)
{
    int gig = (s & 0xC0) >= 0x80, fd = s & 1, ten = !(s & 0xC0);
    wr(TIPG, (rd(TIPG) & ~0x3FFu) | (ten && !fd ? 0xFF : fd && !gig ? 0x0C : 0x08));
    if (!is_test) {
        if (!force) {
            if (own(50)) return -EBUSY;
            emi_wr(EMI_RX_CFG, ten && !fd ? 0 : 1);
            phy_mod(PH_PLL_GATE, 0x7FF, gig ? 0xFA : 0x3E8);
            if (gig) {
                phy_mod(PH_PM, 0, 0x200);
                uint16_t v = phy_rd(PH_PTR_GAP);
                if (v != 0xFFFF && (v >> 2 & 0x3FF) < 0x18) phy_wr(PH_PTR_GAP, (uint16_t)((v & ~(0x3FF << 2)) | 0x18 << 2));
            } else phy_wr(PH_PTR_GAP, 0xC023);
            phy_mod(PH_LPI, 0x6000, 0);                      /* e1000_set_eee_pchlan, off */
            disown();
        }
        wr(FEXTNVM4, (rd(FEXTNVM4) & ~7u) | 7);              /* beacons of 8 us, or frames get lost */
        latency(gig ? 1000 : ten ? 10 : 100);
        if (is_spt) wr(FEXTNVM6, (rd(FEXTNVM6) & ~(1u << 31)) | (rd(PCIEANA) & 1u << 31));
    }
    wr(TCTL, (rd(TCTL) & ~0x003FF000u) | 63u << 12);         /* e1000e_config_collision_dist_generic */
    set(TCTL, 2);                                            /* e1000_watchdog_task: the sender on only now */
    return 0;
}
