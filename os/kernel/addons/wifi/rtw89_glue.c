/* rtw89_glue.c -- the rtw89 module's own part (DeviOS): the 8851BE's tables
 * as Linux fills them (rtw8851b.c, rtw8851be.c, mac.c, pci.c, phy.c: only
 * the members the port reads), the DMA rings, H2C sending, RX polling, the
 * bring-up, the passive scan, the `wifi` command and the entry points.
 * Included at the end of rtw89.c.
 */

/* ------------------------------------------------ the 8851BE's tables */
static const struct rtw89_hci_ops rtw89_pci_hci_ops = {
	.mac_pre_init = rtw89_pci_ops_mac_pre_init_ax,
	.mac_post_init = rtw89_pci_ops_mac_post_init_ax,
};

static const struct rtw89_pci_gen_def rtw89_pci_gen_ax = {
	.mac_pre_init = rtw89_pci_ops_mac_pre_init_ax,
	.mac_post_init = rtw89_pci_ops_mac_post_init_ax,
	.clr_idx_all = rtw89_pci_clr_idx_all_ax,
	.rst_bdram = rtw89_pci_rst_bdram_ax,
	.ctrl_txdma_ch = rtw89_pci_ctrl_txdma_ch_ax,
	.ctrl_txdma_fw_ch = rtw89_pci_ctrl_txdma_fw_ch_ax,
	.poll_txdma_ch_idle = rtw89_pci_poll_txdma_ch_idle_ax,
	.disable_eq = rtw89_pci_disable_eq_ax,
	.power_wake = rtw89_pci_power_wake_ax,
};

static const struct rtw89_pci_info rtw8851b_pci_info = {
	.gen_def		= &rtw89_pci_gen_ax,
	.txbd_trunc_mode	= MAC_AX_BD_TRUNC,
	.rxbd_trunc_mode	= MAC_AX_BD_TRUNC,
	.rxbd_mode		= MAC_AX_RXBD_PKT,
	.tag_mode		= MAC_AX_TAG_MULTI,
	.tx_burst		= MAC_AX_TX_BURST_2048B,
	.rx_burst		= MAC_AX_RX_BURST_128B,
	.wd_dma_idle_intvl	= MAC_AX_WD_DMA_INTVL_256NS,
	.wd_dma_act_intvl	= MAC_AX_WD_DMA_INTVL_256NS,
	.multi_tag_num		= MAC_AX_TAG_NUM_8,
	.lbc_en			= MAC_AX_PCIE_ENABLE,
	.lbc_tmr		= MAC_AX_LBC_TMR_2MS,
	.autok_en		= MAC_AX_PCIE_DISABLE,
	.io_rcy_en		= MAC_AX_PCIE_DISABLE,
	.io_rcy_tmr		= MAC_AX_IO_RCY_ANA_TMR_6MS,
	.rx_ring_eq_is_full	= false,
	.check_rx_tag		= false,
	.no_rxbd_fs		= false,
	.group_bd_addr		= false,
	.rpp_fmt_size		= sizeof(struct rtw89_pci_rpp_fmt),
	.init_cfg_reg		= R_AX_PCIE_INIT_CFG1,
	.txhci_en_bit		= B_AX_TXHCI_EN,
	.rxhci_en_bit		= B_AX_RXHCI_EN,
	.rxbd_mode_bit		= B_AX_RXBD_MODE,
	.exp_ctrl_reg		= R_AX_PCIE_EXP_CTRL,
	.max_tag_num_mask	= B_AX_MAX_TAG_NUM,
	.rxbd_rwptr_clr_reg	= R_AX_RXBD_RWPTR_CLR,
	.txbd_rwptr_clr2_reg	= 0,
	.dma_io_stop		= {R_AX_PCIE_DMA_STOP1, B_AX_STOP_PCIEIO},
	.dma_stop1		= {R_AX_PCIE_DMA_STOP1, B_AX_TX_STOP1_MASK_V1},
	.dma_stop2		= {0},
	.dma_busy1		= {R_AX_PCIE_DMA_BUSY1, DMA_BUSY1_CHECK_V1},
	.dma_busy2_reg		= 0,
	.dma_busy3_reg		= R_AX_PCIE_DMA_BUSY1,
	.rpwm_addr		= R_AX_PCIE_HRPWM,
	.cpwm_addr		= R_AX_CPWM,
	.mit_addr		= R_AX_INT_MIT_RX,
	.wp_sel_addr		= 0,
	.tx_dma_ch_mask		= BIT(RTW89_TXCH_ACH4) | BIT(RTW89_TXCH_ACH5) |
				  BIT(RTW89_TXCH_ACH6) | BIT(RTW89_TXCH_ACH7) |
				  BIT(RTW89_TXCH_CH10) | BIT(RTW89_TXCH_CH11),
	.dma_addr_set		= &rtw89_pci_ch_dma_addr_set,
	.bd_ram_table		= &rtw89_bd_ram_table_single,
	.ltr_set		= rtw89_pci_ltr_set,
	.fill_txaddr_info	= rtw89_pci_fill_txaddr_info,
	.parse_rpp		= rtw89_pci_parse_rpp,
};

static const struct rtw89_mac_gen_def rtw89_mac_gen_ax = {
	.band1_offset = RTW89_MAC_AX_BAND_REG_OFFSET,
	.filter_model_addr = R_AX_FILTER_MODEL_ADDR,
	.indir_access_addr = R_AX_INDIR_ACCESS_ENTRY,
	.rx_fltr = R_AX_RX_FLTR_OPT,
	.default_rx_fltr = DEFAULT_AX_RX_FLTR,
	.agg_len_ht = R_AX_AGG_LEN_HT_0,
	.ps_status = R_AX_PPWRBIT_SETTING,
	.boot_dbg = R_AX_BOOT_DBG,
	.check_mac_en = rtw89_mac_check_mac_en_ax,
	.sys_init = sys_init_ax,
	.trx_init = trx_init_ax,
	.preload_init = preload_init_set_ax,
	.err_imr_ctrl = err_imr_ctrl_ax,
	.hci_func_en = rtw89_mac_hci_func_en_ax,
	.dmac_func_pre_en = rtw89_mac_dmac_func_pre_en_ax,
	.dle_func_en = dle_func_en_ax,
	.dle_clk_en = dle_clk_en_ax,
	.typ_fltr_opt = rtw89_mac_typ_fltr_opt_ax,
	.cfg_ppdu_status = rtw89_mac_cfg_ppdu_status_ax,
	.dle_mix_cfg = dle_mix_cfg_ax,
	.chk_dle_rdy = chk_dle_rdy_ax,
	.hfc_func_en = hfc_func_en_ax,
	.hfc_h2c_cfg = hfc_h2c_cfg_ax,
	.hfc_mix_cfg = hfc_mix_cfg_ax,
	.hfc_get_mix_info = hfc_get_mix_info_ax,
	.wde_quota_cfg = wde_quota_cfg_ax,
	.ple_quota_cfg = ple_quota_cfg_ax,
	.reset_pwr_state = rtw89_mac_reset_pwr_state_ax,
	.disable_cpu = rtw89_mac_disable_cpu_ax,
	.fwdl_enable_wcpu = rtw89_mac_enable_cpu_ax,
	.fwdl_get_status = rtw89_fw_get_rdy_ax,
	.fwdl_check_path_ready = rtw89_fwdl_check_path_ready_ax,
	.fwdl_secure_idmem_share_mode = rtw89_fwdl_secure_idmem_share_mode_ax,
	.parse_efuse_map = rtw89_parse_efuse_map_ax,
	.parse_phycap_map = rtw89_parse_phycap_map_ax,
	.cnv_efuse_state = rtw89_cnv_efuse_state_ax,
	.efuse_read_fw_secure = rtw89_efuse_read_fw_secure_ax,
	.get_txpwr_cr = rtw89_mac_get_txpwr_cr_ax,
	.write_xtal_si = rtw89_mac_write_xtal_si_ax,
	.read_xtal_si = rtw89_mac_read_xtal_si_ax,
};

static const struct rtw89_phy_gen_def rtw89_phy_gen_ax = {
	.cr_base = 0x10000,
	.phy0_phy1_offset = rtw89_phy0_phy1_offset_ax,
	.config_bb_gain = rtw89_phy_config_bb_gain_ax,
	.preinit_rf_nctl = rtw89_phy_preinit_rf_nctl_ax,
};

static const struct rtw89_chip_ops rtw8851b_chip_ops = {
	.enable_bb_rf		= rtw8851b_mac_enable_bb_rf,
	.disable_bb_rf		= rtw8851b_mac_disable_bb_rf,
	.bb_reset		= rtw8851b_bb_reset,
	.bb_sethw		= rtw8851b_bb_sethw,
	.read_rf		= rtw89_phy_read_rf_v1,
	.write_rf		= rtw89_phy_write_rf_v1,
	.set_channel		= rtw8851b_set_channel,
	.set_channel_help	= rtw8851b_set_channel_help,
	.read_efuse		= rtw8851b_read_efuse,
	.read_phycap		= rtw8851b_read_phycap,
	.rfe_gpio		= rtw8851b_rfe_gpio,
	.power_trim		= rtw8851b_power_trim,
	.set_txpwr_ctrl		= rtw8851b_set_txpwr_ctrl,
	.init_txpwr_unit	= rtw8851b_init_txpwr_unit,
	.get_thermal		= rtw8851b_get_thermal,
	.cfg_txrx_path		= rtw8851b_bb_cfg_txrx_path,
	.pwr_on_func		= rtw8851b_pwr_on_func,
	.pwr_off_func		= rtw8851b_pwr_off_func,
	.query_rxdesc		= rtw89_core_query_rxdesc,
	.fill_txdesc		= rtw89_core_fill_txdesc,
	.fill_txdesc_fwcmd	= rtw89_core_fill_txdesc,
	.get_ch_dma		= {rtw89_core_get_ch_dma, rtw89_core_get_ch_dma},
	.cfg_ctrl_path		= rtw89_mac_cfg_ctrl_path,
	.mac_cfg_gnt		= rtw89_mac_cfg_gnt,
	.stop_sch_tx		= rtw89_mac_stop_sch_tx,
	.resume_sch_tx		= rtw89_mac_resume_sch_tx,
	.btc_init_cfg		= rtw8851b_btc_init_cfg,
	.btc_set_wl_pri		= rtw8851b_btc_set_wl_pri,
};

static const struct rtw89_chip_info rtw8851b_chip_info = {
	.chip_id		= RTL8851B,
	.chip_gen		= RTW89_CHIP_AX,
	.ops			= &rtw8851b_chip_ops,
	.mac_def		= &rtw89_mac_gen_ax,
	.phy_def		= &rtw89_phy_gen_ax,
	.try_ce_fw		= true,
	.fifo_size		= 196608,
	.small_fifo_size	= true,
	.dle_scc_rsvd_size	= 98304,
	.rsvd_ple_ofst		= 0x2f800,
	.qta_def = {
		.hfc_param_ini	= {rtw8851b_hfc_param_ini_pcie, NULL, NULL},
		.dle_mem	= {rtw8851b_dle_mem_pcie, NULL, NULL},
	},
	.wde_qempty_acq_grpnum	= 4,
	.wde_qempty_mgq_grpsel	= 4,
	.rf_base_addr		= {0xe000},
	.nctl_post_table	= &rtw8851b_nctl_post_defs_tbl,
	.dig_regs		= &rtw8851b_dig_regs,
	.rf_path_num		= 1,
	.tx_nss			= 1,
	.rx_nss			= 1,
	.bacam_ver		= RTW89_BACAM_V0,
	.sec_ctrl_efuse_size	= 4,
	.physical_efuse_size	= 1216,
	.logical_efuse_size	= 2048,
	.limit_efuse_size	= 1280,
	.phycap_addr		= 0x580,
	.phycap_size		= 128,
	.hci_func_en_addr	= R_AX_HCI_FUNC_EN,
	.h2c_desc_size		= sizeof(struct rtw89_txwd_body),
	.txwd_body_size		= sizeof(struct rtw89_txwd_body),
	.txwd_info_size		= sizeof(struct rtw89_txwd_info),
	.h2c_ctrl_reg		= R_AX_H2CREG_CTRL,
	.h2c_counter_reg	= {R_AX_UDM1 + 1, B_AX_UDM1_HALMAC_H2C_DEQ_CNT_MASK >> 8},
	.h2c_regs		= rtw8851b_h2c_regs,
	.c2h_ctrl_reg		= R_AX_C2HREG_CTRL,
	.c2h_counter_reg	= {R_AX_UDM1 + 1, B_AX_UDM1_HALMAC_C2H_ENQ_CNT_MASK >> 8},
	.c2h_regs		= rtw8851b_c2h_regs,
	.page_regs		= &rtw8851b_page_regs,
	.imr_info		= &rtw8851b_imr_info,
	.rrsr_cfgs		= &rtw8851b_rrsr_cfgs,
	.dma_ch_mask		= BIT(RTW89_DMA_ACH4) | BIT(RTW89_DMA_ACH5) |
				  BIT(RTW89_DMA_ACH6) | BIT(RTW89_DMA_ACH7) |
				  BIT(RTW89_DMA_B1MG) | BIT(RTW89_DMA_B1HI),
	.xtal_info		= &rtw8851b_xtal_info,
};

/* ------------------------------------------------ the DMA rings */
#define RTW_TXCH_IN_USE(ch) (!(rtw8851b_pci_info.tx_dma_ch_mask & BIT(ch)))
static struct firmware r_fw;
static u8 *r_fwbuf;

static int rtw_ring_alloc(struct rtw89_dev *d)
{
	struct rtw89_pci *p = (struct rtw89_pci *)d->priv;
	const struct rtw89_pci_ch_dma_addr_set *set = rtw8851b_pci_info.dma_addr_set;
	for (int ch = 0; ch < RTW89_TXCH_NUM; ch++) {
		struct rtw89_pci_tx_ring *t = &p->tx.rings[ch];
		if (!RTW_TXCH_IN_USE(ch) || t->bd_ring.head) continue;
		u32 len = ch == RTW89_TXCH_CH12 ? RTW_TX_RING_LEN : 16;
		t->bd_ring.head = mod_dma_alloc(r_self, len * sizeof(struct rtw89_pci_tx_bd_32), 256);
		if (!t->bd_ring.head) return -ENOMEM;
		if (ch == RTW89_TXCH_CH12) {
			t->buf = mod_dma_alloc(r_self, (size_t)len * RTW_TX_BUF_SZ, 64);
			if (!t->buf) return -ENOMEM;
		}
		memset(t->bd_ring.head, 0, len * sizeof(struct rtw89_pci_tx_bd_32));
		t->bd_ring.dma = (dma_addr_t)(uintptr_t)t->bd_ring.head;
		t->bd_ring.len = len;
		t->bd_ring.desc_size = sizeof(struct rtw89_pci_tx_bd_32);
		t->bd_ring.addr = set->tx[ch];
		t->txch = ch;
	}
	for (int ch = 0; ch < RTW89_RXCH_NUM; ch++) {
		struct rtw89_pci_rx_ring *r = &p->rx.rings[ch];
		if (r->bd_ring.head) continue;
		u32 len = ch == RTW89_RXCH_RXQ ? RTW_RX_RING_LEN : 32;
		u32 bsz = ch == RTW89_RXCH_RXQ ? RTW_RX_BUF_SZ : 2048;
		r->bd_ring.head = mod_dma_alloc(r_self, len * sizeof(struct rtw89_pci_rx_bd_32), 256);
		r->buf = mod_dma_alloc(r_self, (size_t)len * bsz, 64);
		if (!r->bd_ring.head || !r->buf) return -ENOMEM;
		r->bd_ring.dma = (dma_addr_t)(uintptr_t)r->bd_ring.head;
		r->bd_ring.len = len;
		r->bd_ring.desc_size = sizeof(struct rtw89_pci_rx_bd_32);
		r->bd_ring.addr = set->rx[ch];
		r->buf_sz = bsz;
		struct rtw89_pci_rx_bd_32 *bd = r->bd_ring.head;
		for (u32 i = 0; i < len; i++) {
			u64 dma = (u64)(uintptr_t)(r->buf + (size_t)i * bsz);
			memset(&bd[i], 0, sizeof bd[i]);
			bd[i].buf_size = cpu_to_le16(bsz);
			bd[i].dma = cpu_to_le32((u32)dma);
			bd[i].opt = le16_encode_bits(upper_32_bits(dma), RTW89_PCI_RXBD_OPT_DMA_HI);
			*(volatile u32 *)(r->buf + (size_t)i * bsz) = 0;
		}
	}
	return 0;
}

/* pci.c's rtw89_pci_ops_reset: our rings keep their buffers, only the indexes start over */
static void rtw89_pci_ops_reset(struct rtw89_dev *rtwdev)
{
	rtw89_pci_reset_trx_rings(rtwdev);
}

/* core.c's rtw89_h2c_tx with pci.c's fwcmd_submit and kick-off: the WD body,
 * then the command, copied into the CH12 ring's own buffer.  As in Linux, a
 * failure leaves the skb to the caller. */
static int rtw89_h2c_tx(struct rtw89_dev *rtwdev, struct sk_buff *skb, bool fwdl)
{
	struct rtw89_pci *p = (struct rtw89_pci *)rtwdev->priv;
	struct rtw89_pci_tx_ring *t = &p->tx.rings[RTW89_TXCH_CH12];
	struct rtw89_pci_dma_ring *bd = &t->bd_ring;
	struct rtw89_tx_desc_info di;
	u32 dsz = rtwdev->chip->h2c_desc_size;
	int ret = 0;

	if (!bd->head || skb->len + dsz > RTW_TX_BUF_SZ) { ret = -EINVAL; goto out; }
	/* room: the hardware's read index, bounded wait */
	uint64_t t0 = clock_ms();
	for (;;) {
		rtw89_pci_txbd_recalc(rtwdev, t);
		if (rtw89_pci_get_avail_txbd_num(t) > 0) break;
		if (clock_ms() - t0 > 500 || r_give_up) { rtw89_err(rtwdev, "no tx fwcmd resource"); ret = -ENOSPC; goto out; }
		delay_us(50);
	}
	memset(&di, 0, sizeof di);
	di.pkt_size = skb->len;
	di.ch_dma = RTW89_DMA_H2C;
	di.fw_dl = fwdl;
	u8 *buf = t->buf + (size_t)bd->wp * RTW_TX_BUF_SZ;
	memset(buf, 0, dsz);
	rtw89_core_fill_txdesc(rtwdev, &di, buf);
	memcpy(buf + dsz, skb->data, skb->len);
	u64 dma = (u64)(uintptr_t)buf;
	struct rtw89_pci_tx_bd_32 *txbd = (struct rtw89_pci_tx_bd_32 *)bd->head + bd->wp;
	txbd->opt = cpu_to_le16(RTW89_PCI_TXBD_OPT_LS) | le16_encode_bits(upper_32_bits(dma), RTW89_PCI_TXBD_OPT_DMA_HI);
	txbd->length = cpu_to_le16(skb->len + dsz);
	txbd->dma = cpu_to_le32((u32)dma);
	__asm__ volatile("mfence" ::: "memory");
	rtw89_pci_tx_bd_ring_update(rtwdev, t, 1);
	rtw89_write16(rtwdev, bd->addr.idx, bd->wp);
	dev_kfree_skb_any(skb);                 /* sent: ours to free (Linux frees it on the TX completion) */
out:
	return ret;                             /* not sent: the caller frees it, as with Linux */
}

/* ------------------------------------------------ RX */
static void rtw_rx_frame(struct rtw89_dev *d, u8 *buf, u32 room)
{
	struct rtw89_rx_desc_info di;
	u32 rxinfo = sizeof(struct rtw89_pci_rxbd_info);
	memset(&di, 0, sizeof di);
	rtw89_core_query_rxdesc(d, &di, buf, rxinfo);
	u32 off = di.offset + di.rxd_len;
	if (off >= room || di.pkt_size > room - off) return;
	r_rx_pkts++;
	if (di.pkt_type == RTW89_CORE_RX_TYPE_WIFI && !di.crc32_err && !di.icv_err) {
		const u8 *f = buf + off;
		int len = di.pkt_size;
		if (len >= 24 && (f[0] == 0x80 || f[0] == 0x50)) {   /* beacon, probe response */
			r_beacons++;
			wlan_rx_mgmt(f, len, (int)r_chan.freq, 0, clock_ms());
		}
	}
}

static void rtw_rx_ring_poll(struct rtw89_dev *d, int ch)
{
	struct rtw89_pci *p = (struct rtw89_pci *)d->priv;
	struct rtw89_pci_rx_ring *r = &p->rx.rings[ch];
	struct rtw89_pci_dma_ring *bd = &r->bd_ring;
	if (!bd->head) return;
	u32 cnt = rtw89_pci_rxbd_recalc(d, r);
	if (!cnt) return;
	if (cnt > bd->len) cnt = bd->len;
	for (u32 n = 0; n < cnt; n++) {
		u8 *buf = r->buf + (size_t)bd->wp * r->buf_sz;
		u32 info = *(volatile u32 *)buf;
		u32 wlen = FIELD_GET(RTW89_PCI_RXBD_WRITE_SIZE, info);
		if (ch == RTW89_RXCH_RXQ && FIELD_GET(RTW89_PCI_RXBD_FS, info) && FIELD_GET(RTW89_PCI_RXBD_LS, info))
			rtw_rx_frame(d, buf, wlen + 4 < r->buf_sz ? wlen + 4 : r->buf_sz);
		*(volatile u32 *)buf = 0;
		bd->wp = bd->wp + 1 < bd->len ? bd->wp + 1 : 0;
	}
	rtw89_write16(d, bd->addr.idx, bd->wp);
}

static void rtw_rx_poll(struct rtw89_dev *d)
{
	rtw_rx_ring_poll(d, RTW89_RXCH_RXQ);
	rtw_rx_ring_poll(d, RTW89_RXCH_RPQ);
}

/* ------------------------------------------------ firmware file elements (fw.c's handler table, the ones the 8851B needs) */
static int rtw_fw_elements(struct rtw89_dev *d)
{
	const struct firmware *fw = d->fw.req.firmware;
	u32 off = ALIGN(rtw89_mfw_get_size(d), RTW89_FW_ELEMENT_ALIGN);
	u32 need = BIT(RTW89_FW_ELEMENT_ID_BB_REG) | BIT(RTW89_FW_ELEMENT_ID_BB_GAIN) |
		   BIT(RTW89_FW_ELEMENT_ID_RADIO_A) | BIT(RTW89_FW_ELEMENT_ID_RF_NCTL);
	union rtw89_fw_element_arg arg;
	struct rtw89_fw_elm_info *e = &d->fw.elm_info;
	memset(&arg, 0, sizeof arg);
	if (e->bb_tbl && e->bb_gain && e->rf_radio[RF_PATH_A] && e->rf_nctl) return 0;   /* a second start keeps them */
	if (!off) return -EINVAL;
	while (off + sizeof(struct rtw89_fw_element_hdr) < fw->size) {
		const struct rtw89_fw_element_hdr *h = (const void *)(fw->data + off);
		u32 sz = le32_to_cpu(h->size), id = le32_to_cpu(h->id);
		if (off + sz >= fw->size) break;
		if (id < 32 && (need & BIT(id))) {
			int ret = rtw89_build_phy_tbl_from_elm(d, h, arg);
			if (ret < 0) return ret;
			if (ret == 0) need &= ~BIT(id);
		}
		off = ALIGN(off + (u32)sizeof(*h) + sz, RTW89_FW_ELEMENT_ALIGN);
	}
	if (need) { rtw89_err(d, "firmware file lacks elements %#x", need); return -ENOENT; }
	return 0;
}

/* ------------------------------------------------ channels (chan.c's rtw89_chan_create, without mac80211) */
static void rtw_chan_make(struct rtw89_chan *c, u8 ch)
{
	enum rtw89_band band = ch <= 14 ? RTW89_BAND_2G : RTW89_BAND_5G;
	memset(c, 0, sizeof *c);
	c->channel = ch;
	c->primary_channel = ch;
	c->band_type = band;
	c->band_width = RTW89_CHANNEL_WIDTH_20;
	c->freq = band == RTW89_BAND_2G ? (ch == 14 ? 2484 : 2407 + 5 * ch) : 5000 + 5 * ch;
	if (band == RTW89_BAND_2G) c->subband_type = RTW89_CH_2G;
	else if (ch <= 64) c->subband_type = RTW89_CH_5G_BAND_1;
	else if (ch <= 144) c->subband_type = RTW89_CH_5G_BAND_3;
	else c->subband_type = RTW89_CH_5G_BAND_4;
	c->tx_comp_band = band == RTW89_BAND_2G ? RTW89_TX_COMP_BAND_2GHZ :
			  ch < 149 ? RTW89_TX_COMP_BAND_5GHZ_L : RTW89_TX_COMP_BAND_5GHZ_H;
	c->pri_ch_idx = RTW89_SC_DONT_CARE;
	c->pri_sb_idx = 0;
	c->rfsi_band = band == RTW89_BAND_2G ? RFSI_CTRL_BAND_2GHZ : RFSI_CTRL_BAND_5_6GHZ;
}

/* core.c's __rtw89_set_channel, one PHY, no TX power tables (we only listen) */
static void rtw_tune(struct rtw89_dev *d, u8 ch)
{
	const struct rtw89_chip_info *chip = d->chip;
	struct rtw89_channel_help_params bak;
	rtw_chan_make(&r_chan, ch);
	chip->ops->set_channel_help(d, true, &bak, &r_chan, RTW89_MAC_0, RTW89_PHY_0);
	chip->ops->set_channel(d, &r_chan, RTW89_MAC_0, RTW89_PHY_0);
	chip->ops->set_channel_help(d, false, &bak, &r_chan, RTW89_MAC_0, RTW89_PHY_0);
}

/* ------------------------------------------------ bring-up */
static int r_fail(const char *why, int rc)
{
	klog(KLOG_ERR, "rtw89: FAILED at %s: %d", why, rc);
	return rc ? rc : -EIO;
}

static void rtw_power_off(struct rtw89_dev *d)
{
	if (d) rtw89_mac_pwr_off(d);
}

static int rtw_boot(void)
{
	struct rtw89_dev *d = r_dev;
	struct rtw89_pci *p = (struct rtw89_pci *)d->priv;
	const struct rtw89_mac_gen_def *mac = d->chip->mac_def;
	uint64_t t0 = clock_ms();
	int rc;

	r_step("map", 2000);
	pci_enable(r_pdev, PCI_EN_MEM | PCI_EN_MASTER);
	p->mmap = (volatile u8 *)pci_map_bar(r_pdev, 2);
	if (!p->mmap) return r_fail("map", -ENODEV);

	r_step("rings", 2000);
	if ((rc = rtw_ring_alloc(d))) return r_fail("rings", rc);

	r_step("firmware file", 5000);
	if (!r_fwbuf) {
		void *buf = 0;
		size_t len = 0;
		rc = vfs_read_all(RTW_FW_PATH, &buf, &len, 4u << 20);
		if (rc < 0 || !buf) return r_fail("firmware file", rc ? rc : -ENOENT);
		r_fwbuf = buf;
		r_fw.data = buf;
		r_fw.size = len;
	}
	d->fw.req.firmware = &r_fw;

	r_step("chip version", 1000);
	rtw89_read_chip_ver(d);
	klog(KLOG_INFO, "rtw89: RTL8851BE at %02x:%02x.%x cv %u", r_pdev->bus, r_pdev->dev, r_pdev->fn, d->hal.cv);

	/* core.c's rtw89_chip_info_setup */
	r_step("power on", 3000);
	if ((rc = rtw89_mac_pwr_on(d))) return r_fail("power on", rc);
	r_step("firmware recognize", 1000);
	rc = __rtw89_fw_recognize(d, RTW89_FW_NORMAL_CE, true);
	if (rc) rc = __rtw89_fw_recognize(d, RTW89_FW_NORMAL, false);
	if (rc) { rtw_power_off(d); return r_fail("firmware recognize", rc); }
	r_step("firmware download (efuse)", 8000);
	if ((rc = rtw89_mac_partial_init(d, false, false))) { rtw_power_off(d); return r_fail("firmware download", rc); }
	r_step("efuse", 3000);
	if ((rc = mac->parse_efuse_map(d))) { rtw_power_off(d); return r_fail("efuse", rc); }
	if ((rc = mac->parse_phycap_map(d))) { rtw_power_off(d); return r_fail("phycap", rc); }
	d->hal.tx_nss = d->hal.rx_nss = 1;
	d->hal.antenna_tx = d->hal.antenna_rx = BIT(RF_PATH_A);
	r_step("firmware elements", 1000);
	if ((rc = rtw_fw_elements(d))) { rtw_power_off(d); return r_fail("firmware elements", rc); }
	rtw_power_off(d);
	klog(KLOG_INFO, "rtw89: firmware %u.%u.%u.%u up in %llu ms, MAC %02x:%02x:%02x:%02x:%02x:%02x, rfe %u",
	     d->fw.normal.major_ver, d->fw.normal.minor_ver, d->fw.normal.sub_ver, d->fw.normal.sub_idex,
	     (unsigned long long)(clock_ms() - t0), d->efuse.addr[0], d->efuse.addr[1], d->efuse.addr[2],
	     d->efuse.addr[3], d->efuse.addr[4], d->efuse.addr[5], d->efuse.rfe_type);

	/* core.c's rtw89_core_start */
	r_step("mac preinit", 3000);
	if ((rc = rtw89_mac_preinit(d))) return r_fail("mac preinit", rc);
	r_step("mac init", 10000);
	if ((rc = rtw89_mac_init(d))) return r_fail("mac init", rc);
	r_step("bb/rf reset", 1000);
	if ((rc = rtw89_chip_reset_bb_rf(d))) { rtw_power_off(d); return r_fail("bb/rf reset", rc); }
	r_step("bb tables", 3000);
	rtw89_phy_init_bb_reg(d);
	r_step("rf tables", 3000);
	rtw89_phy_init_rf_reg(d, false);

	/* coex.c, Wi-Fi only: the radio is ours, BT gets no grant */
	r_step("coexistence", 1000);
	d->btc.ant_type = BTC_ANT_SHARED;
	d->btc.btg_pos = RF_PATH_A;
	d->btc.mdinfo.ant.stream_cnt = 1;
	d->btc.mdinfo.ant.single_pos = RF_PATH_A;
	d->chip->ops->btc_init_cfg(d);
	{
		struct rtw89_mac_ax_coex_gnt g;
		memset(&g, 0, sizeof g);
		for (int i = 0; i < 2; i++) {
			g.band[i].gnt_bt_sw_en = 1;
			g.band[i].gnt_bt = 0;
			g.band[i].gnt_wl_sw_en = 1;
			g.band[i].gnt_wl = 1;
		}
		rtw89_mac_cfg_gnt(d, &g);
		rtw89_mac_cfg_ctrl_path(d, true);
	}

	/* phy.c's rtw89_phy_dm_init, the parts a listening radio needs */
	r_step("dm init", 5000);
	d->chip->ops->bb_sethw(d);
	d->chip->ops->rfe_gpio(d);
	rtw89_phy_init_rf_nctl(d);
	r_step("rf calibration", 8000);
	rtw_tune(d, 1);
	d->is_tssi_mode[RF_PATH_A] = false;
	rtw8851b_lck_init(d);
	rtw8851b_aack(d);
	rtw8851b_rck(d);
	rtw8851b_dack(d);
	rtw8851b_rx_dck(d, RTW89_PHY_0, RTW89_CHANCTX_0);
	d->chip->ops->set_txpwr_ctrl(d, RTW89_PHY_0);
	d->chip->ops->power_trim(d);
	d->chip->ops->cfg_txrx_path(d);

	r_step("rx on", 1000);
	d->hal.rx_fltr = DEFAULT_AX_RX_FLTR & ~(B_AX_A_BCN_CHK_EN | B_AX_A_BC | B_AX_A_A1_MATCH);
	rtw89_mac_set_rx_fltr(d, RTW89_MAC_0, d->hal.rx_fltr);
	klog(KLOG_INFO, "rtw89: radio up in %llu ms", (unsigned long long)(clock_ms() - t0));
	return 0;
}

/* ------------------------------------------------ passive scan */
static const u8 rtw_scan_ch[] = {
	1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13,
	36, 40, 44, 48, 52, 56, 60, 64, 100, 104, 108, 112, 116, 120, 124, 128,
	132, 136, 140, 144, 149, 153, 157, 161, 165,
};

static void rtw_scan(struct rtw89_dev *d)
{
	uint64_t t0 = clock_ms();
	u32 b0 = r_beacons;
	r_state = R_SCANNING;
	for (u32 i = 0; i < ARRAY_SIZE(rtw_scan_ch) && !r_give_up; i++) {
		rtw_tune(d, rtw_scan_ch[i]);
		uint64_t c0 = clock_ms();
		while (clock_ms() - c0 < RTW_DWELL_MS && !r_give_up) {
			rtw_rx_poll(d);
			task_sleep_ms(5);
		}
	}
	rtw_tune(d, 1);
	wlan_expire(clock_ms(), 120000);
	struct wlan_bss *list[WLAN_MAX_BSS];
	int n = wlan_sorted(list, WLAN_MAX_BSS);
	r_scan_ms = (u32)(clock_ms() - t0);
	klog(KLOG_INFO, "rtw89: scan done in %u ms: %d networks (%u beacons)", r_scan_ms, n, r_beacons - b0);
	r_state = R_UP;
}

static void r_task(void *arg)
{
	(void)arg;
	r_state = R_BOOTING;
	int rc = rtw_boot();
	if (rc) {
		r_state = R_FAILED;
		if (r_pdev) pci_enable(r_pdev, PCI_EN_MEM);   /* bus mastering off */
		r_step_lim = 0;
		r_task_running = 0;
		return;
	}
	r_state = R_UP;
	r_step("scan", 15000);
	rtw_scan(r_dev);
	r_step("idle", 0);
	while (!r_give_up) {
		if (r_scan_req) { r_step("scan", 15000); r_scan_req = 0; rtw_scan(r_dev); r_step("idle", 0); }
		rtw_rx_poll(r_dev);
		task_sleep_ms(20);
	}
	rtw_power_off(r_dev);
	pci_enable(r_pdev, PCI_EN_MEM);
	r_state = R_OFF;
	r_task_running = 0;
}

static int r_start(void)
{
	if (r_task_running) return -EBUSY;
	if (!r_pdev) return -ENODEV;
	if (!r_dev) {
		r_dev = kzalloc_(sizeof(struct rtw89_dev) + sizeof(struct rtw89_pci));
		if (!r_dev) return -ENOMEM;
		r_dev->chip = &rtw8851b_chip_info;
		r_dev->pci_info = &rtw8851b_pci_info;
		r_dev->hci.ops = &rtw89_pci_hci_ops;
		r_dev->hci.type = RTW89_HCI_TYPE_PCIE;
		r_dev->hci.dle_type = RTW89_HCI_DLE_TYPE_PCIE;
		((struct rtw89_pci *)r_dev->priv)->pdev = (struct pci_dev *)r_pdev;
	}
	r_give_up = 0;
	r_task_running = 1;
	r_state = R_BOOTING;
	int rc = mod_task_spawn(r_self, "rtw89", r_task, 0, 64 * 1024);
	if (rc < 0) { r_task_running = 0; r_state = R_FAILED; return rc; }
	return 0;
}

static void r_stop(void)
{
	if (!r_task_running) return;
	r_give_up = 1;
	uint64_t t0 = clock_ms();
	while (r_task_running && clock_ms() - t0 < 10000) task_sleep_ms(20);
}

/* the step watchdog: a step past its limit makes every wait give up */
static int r_poll(void *arg)
{
	(void)arg;
	if (r_task_running && r_step_lim && clock_ms() - r_step_t0 > r_step_lim && !r_give_up) {
		klog(KLOG_WARN, "rtw89: step %s ran past %u ms: giving up", r_step_name, r_step_lim);
		r_give_up = 1;
	}
	return 0;
}

/* ------------------------------------------------ the `wifi` command */
static int r_cmd_main(int argc, char **argv)
{
	const char *sub = argc > 1 ? argv[1] : "status";
	if (!r_pdev) { p_printf("wifi: no RTL8851BE card\n"); return 1; }
	if (!strcmp(sub, "start") || !strcmp(sub, "on")) {
		int rc = r_start();
		if (rc && rc != -EBUSY) { p_printf("wifi: %s\n", kstrerror(rc)); return 1; }
		uint64_t t0 = clock_ms();
		while (r_state == R_BOOTING && r_task_running && clock_ms() - t0 < 30000) task_sleep_ms(50);
		p_printf("wifi: the card is %s\n", r_state_name[r_state]);
		return r_state == R_UP || r_state == R_SCANNING ? 0 : 1;
	}
	if (!strcmp(sub, "stop") || !strcmp(sub, "off")) {
		r_stop();
		p_printf("wifi: the card is %s\n", r_state_name[r_state]);
		return 0;
	}
	if (!strcmp(sub, "debug")) {
		rtw_dbg = argc > 2 && !strcmp(argv[2], "on");
		p_printf("wifi: driver debug log %s\n", rtw_dbg ? "on" : "off");
		return 0;
	}
	if (!strcmp(sub, "scan") || !strcmp(sub, "list")) {
		if (!strcmp(sub, "scan")) {
			if (r_state != R_UP) { p_printf("wifi: the card is %s (wifi start first)\n", r_state_name[r_state]); return 1; }
			r_scan_req = 1;
			uint64_t t0 = clock_ms();
			while (r_scan_req && clock_ms() - t0 < 2000) task_sleep_ms(20);
			while (r_state == R_SCANNING && clock_ms() - t0 < 20000) task_sleep_ms(50);
		}
		struct wlan_bss *list[WLAN_MAX_BSS];
		int n = wlan_sorted(list, WLAN_MAX_BSS);
		char line[160];
		for (int i = 0; i < n; i++) {
			wlan_bss_line(list[i], line, sizeof line);
			p_printf("%s\n", line);
		}
		p_printf("%d networks (signal strength not measured yet)\n", n);
		return 0;
	}
	if (!strcmp(sub, "status")) {
		struct rtw89_dev *d = r_dev;
		p_printf("card:     Realtek RTL8851BE at %02x:%02x.%x\n", r_pdev->bus, r_pdev->dev, r_pdev->fn);
		p_printf("state:    %s%s%s\n", r_state_name[r_state], r_task_running ? ", step " : "", r_task_running ? r_step_name : "");
		if (d && (d->fw.normal.major_ver | d->fw.normal.minor_ver))
			p_printf("firmware: %u.%u.%u.%u\n", d->fw.normal.major_ver, d->fw.normal.minor_ver,
				 d->fw.normal.sub_ver, d->fw.normal.sub_idex);
		if (d && d->efuse.valid)
			p_printf("address:  %02x:%02x:%02x:%02x:%02x:%02x\n", d->efuse.addr[0], d->efuse.addr[1],
				 d->efuse.addr[2], d->efuse.addr[3], d->efuse.addr[4], d->efuse.addr[5]);
		if (d && r_chan.channel)
			p_printf("channel:  %u (%u MHz)\n", r_chan.channel, r_chan.freq);
		p_printf("received: %u packets, %u beacons; last scan %u ms\n", r_rx_pkts, r_beacons, r_scan_ms);
		return 0;
	}
	p_printf("usage: wifi [status|start|stop|scan|list|debug on|off]\n");
	return 2;
}
MODCMD(wifi, r_cmd_main)

/* ------------------------------------------------ entry points */
static int r_init(struct module *self)
{
	r_self = self;
	ptext_add(&wifi_file, self);
	mod_poller_add(self, r_poll, 0);
	return 0;
}

static int r_probe(struct module *self, const struct pci_dev *d)
{
	(void)self;
	if (d->vendor != 0x10ec || d->device != 0xb851) return -ENODEV;
	if (r_pdev) return -EBUSY;
	const char *off = kcmdline_get("rtw89");
	if (off && !strcmp(off, "0")) {
		klog(KLOG_INFO, "rtw89: rtw89=0 on the command line: leaving the card alone");
		return -ENODEV;
	}
	r_pdev = d;
	return r_start();
}

static void r_remove(struct module *self, const struct pci_dev *d, int handover)
{
	(void)self; (void)handover;
	if (d != r_pdev) return;
	r_stop();
	if (r_task_running) klog(KLOG_WARN, "rtw89: the task did not stop");
	pci_enable(d, PCI_EN_MEM);
	r_state = R_OFF;
	r_pdev = 0;
}

static void rtw_free_tbl(struct rtw89_phy_table *t)
{
	if (!t) return;
	kfree(t->regs);
	kfree(t);
}

static void r_exit(struct module *self, int handover)
{
	if (r_pdev) r_remove(self, r_pdev, handover);
	if (r_fwbuf) { kmfree(r_fwbuf); r_fwbuf = 0; }
	if (r_dev) {
		for (int i = 0; i < RF_PATH_MAX; i++) rtw_free_tbl(r_dev->fw.elm_info.rf_radio[i]);
		rtw_free_tbl(r_dev->fw.elm_info.bb_tbl);
		rtw_free_tbl(r_dev->fw.elm_info.bb_gain);
		rtw_free_tbl(r_dev->fw.elm_info.rf_nctl);
		kmfree(r_dev);
		r_dev = 0;
	}
}

MOD_INFO_BEGIN("rtw89", "0.1", "Realtek RTL8851BE Wi-Fi")
	.state_version = 1,
	.npci = 1, .pci = { { 0x10ec, 0xb851, MOD_ANY_CLASS, MOD_ANY_CLASS, 0 } },
	.init = r_init,
	.probe = r_probe,
	.remove = r_remove,
	.exit = r_exit,
MOD_INFO_END
