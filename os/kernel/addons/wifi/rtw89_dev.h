/* rtw89_dev.h -- the rtw89 port's own, trimmed versions of Linux's big state
 * structs (rtw89_dev, rtw89_hal, rtw89_mac_info, rtw89_fw_info, rtw89_pci and
 * its rings): only the members the ported functions touch.  Member names and
 * types follow Linux v7.3 drivers/net/wireless/realtek/rtw89/core.h, mac.h,
 * pci.h (GPL-2.0 OR BSD-3-Clause, Copyright(c) Realtek Corporation), so the
 * ported bodies compile unchanged.  Included by rtw89_hw.h.
 */
#ifndef RTW89_DEV_H
#define RTW89_DEV_H

/* the tables of mac.c's rtw89_mac_size that the 8851B uses */
struct rtw89_mac_size_set {
	const struct rtw89_hfc_prec_cfg hfc_preccfg_pcie;
	const struct rtw89_dle_size wde_size6;
	const struct rtw89_dle_size wde_size9;
	const struct rtw89_dle_size ple_size6;
	const struct rtw89_dle_size ple_size8;
	const struct rtw89_wde_quota wde_qt4;
	const struct rtw89_wde_quota wde_qt6;
	const struct rtw89_ple_quota ple_qt13;
	const struct rtw89_ple_quota ple_qt18;
	const struct rtw89_ple_quota ple_qt58;
	const struct rtw89_ple_quota ple_qt_51b_wow;
};

static const struct rtw89_mac_size_set rtw89_mac_size = {
	.hfc_preccfg_pcie = {2, 40, 0, 0, 1, 0, 0, 0},
	.wde_size6 = {RTW89_WDE_PG_64, 512, 0,},
	.wde_size9 = {RTW89_WDE_PG_64, 0, 1024,},
	.ple_size6 = {RTW89_PLE_PG_128, 496, 16,},
	.ple_size8 = {RTW89_PLE_PG_128, 64, 960,},
	.wde_qt4 = {0, 0, 0, 0,},
	.wde_qt6 = {448, 48, 0, 16,},
	.ple_qt13 = {0, 0, 16, 48, 0, 0, 0, 0, 0, 0, 0,},
	.ple_qt18 = {147, 0, 16, 20, 17, 13, 89, 0, 32, 14, 8, 0,},
	.ple_qt58 = {147, 0, 16, 20, 157, 13, 229, 0, 172, 14, 24, 0,},
	.ple_qt_51b_wow = {147, 0, 16, 20, 157, 13, 133, 0, 172, 14, 24, 0,},
};

/* phy.c's rtw89_phy_gen_def, the members the port uses */
struct rtw89_phy_gen_def {
	u32 cr_base;
	u32 (*phy0_phy1_offset)(struct rtw89_dev *rtwdev, u32 addr);
	void (*config_bb_gain)(struct rtw89_dev *rtwdev,
			       const struct rtw89_reg2_def *reg,
			       enum rtw89_rf_path rf_path, void *data);
	void (*preinit_rf_nctl)(struct rtw89_dev *rtwdev);
};

struct rtw89_hal {
	u32 rx_fltr;
	u8 cv;
	u8 cid;
	u8 acv;
	u16 aid;
	u32 antenna_tx;
	u32 antenna_rx;
	u8 tx_nss;
	u8 rx_nss;
	bool tx_path_diversity;
	bool ant_diversity;
};

struct rtw89_mac_info {
	struct rtw89_dle_info dle_info;
	struct rtw89_hfc_param hfc_param;
	enum rtw89_qta_mode qta_mode;
	u8 rpwm_seq_num;
	u8 cpwm_seq_num;
};

struct firmware {
	const u8 *data;
	size_t size;
};
struct rtw89_fw_req_info {
	const struct firmware *firmware;   /* the whole file as read (vfs_read_all) */
};

struct rtw89_hci_ops {
	int (*mac_pre_init)(struct rtw89_dev *rtwdev);
	int (*mac_post_init)(struct rtw89_dev *rtwdev);
};

struct rtw89_fw_info {
	struct rtw89_fw_req_info req;
	int fw_format;
	u8 h2c_seq;
	u8 rec_seq;
	u8 h2c_counter;
	u8 c2h_counter;
	struct rtw89_fw_suit normal;
	struct rtw89_fw_elm_info elm_info;
	struct rtw89_fw_secure sec;
};

struct rtw89_hci_info {
	const struct rtw89_hci_ops *ops;
	enum rtw89_hci_type type;
	enum rtw89_hci_dle_type dle_type;
};

struct rtw89_btc {
	u8 ant_type;
	u8 btg_pos;
	struct rtw89_btc_module mdinfo;
};

struct rtw89_phy_stat {
	u8 avg_thermal[RF_PATH_MAX];
};

struct rtw89_dev {
	const struct rtw89_chip_info *chip;
	const struct rtw89_pci_info *pci_info;
	struct rtw89_hci_info hci;
	struct rtw89_hal hal;
	struct rtw89_mac_info mac;
	struct rtw89_fw_info fw;
	struct rtw89_efuse efuse;
	struct rtw89_phy_efuse_gain efuse_gain;
	struct rtw89_phy_bb_gain_info_ax_wrap { struct rtw89_phy_bb_gain_info ax; } bb_gain;
	struct rtw89_power_trim_info pwr_trim;
	struct rtw89_tssi_info tssi;
	struct rtw89_dack_info dack;
	struct rtw89_iqk_info iqk;
	struct rtw89_rx_dck_info rx_dck;
	struct rtw89_lck_info lck;
	struct rtw89_btc btc;
	struct rtw89_phy_stat phystat;
	bool is_tssi_mode[RF_PATH_MAX];
	bool dbcc_en;
	unsigned long flags[2];
	unsigned long quirks[1];
	void *hw;
	u8 priv[] __attribute__((aligned(8)));
};

/* the PCI side: our own rings (Linux's buffer descriptors, simpler bookkeeping) */
#define RTW_TX_RING_LEN   64
#define RTW_RX_RING_LEN   64
#define RTW_RX_BUF_SZ     11520     /* RTW89_PCI_RX_BUF_SIZE 11498, rounded up */
#define RTW_TX_BUF_SZ     2304      /* the TX WD (body+info 48) + a frame, also a 2020-byte FW part */

struct rtw89_pci_tx_ring {
	struct rtw89_pci_dma_ring bd_ring;
	u8 *buf;                       /* RTW_TX_RING_LEN buffers of RTW_TX_BUF_SZ */
	u32 txch;
};

struct rtw89_pci_rx_ring {
	struct rtw89_pci_dma_ring bd_ring;
	u8 *buf;                       /* RTW_RX_RING_LEN buffers of RTW_RX_BUF_SZ */
	u32 buf_sz;
	void *diliver_skb;             /* Linux's names, reset by rtw89_pci_reset_trx_rings */
	struct rtw89_rx_desc_info diliver_desc;
	u8 target_rx_tag;
};

struct rtw89_pci_tx_rings_wrap { struct rtw89_pci_tx_ring rings[RTW89_TXCH_NUM]; };
struct rtw89_pci_rx_rings_wrap { struct rtw89_pci_rx_ring rings[RTW89_RXCH_NUM]; };

struct rtw89_pci {
	struct pci_dev *pdev;
	volatile u8 *mmap;
	int trx_lock;
	int h2c_queue;
	struct rtw89_pci_tx_rings_wrap tx;
	struct rtw89_pci_rx_rings_wrap rx;
};

#endif /* RTW89_DEV_H */
