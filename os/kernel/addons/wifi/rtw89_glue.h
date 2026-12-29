/* rtw89_glue.h -- what the ported files expect before they start: Linux's
 * kernel helpers they call (as DeviOS functions or harmless stand-ins for the
 * parts we leave out: coexistence notifications, power save, debugfs) and the
 * prototypes of everything they define (rtw89_protos.h, generated).
 * Included by rtw89.c. */
#define U8_MAX  0xffu
#define U16_MAX 0xffffu
#define U32_MAX 0xffffffffu
#define S8_MAX  127
#define S8_MIN  (-128)
#define kfree(p) kmfree((void *)(p))
#define GFP_KERNEL 0
#define GFP_ATOMIC 0
#define kmalloc(n, ...) (kmalloc)(n)
#define EXPORT_SYMBOL(x)
#define rtw89_io_udelay(d, us) udelay(us)
#define rtw89_io_mdelay(d, ms) mdelay(ms)
#define ewma_thermal_read(e) 0
#define rtw89_io_pack(d)   ((void)0)
#define rtw89_io_unpack(d) ((void)0)
#define rtw89_set_entity_state(d, p, a) ((void)0)
#define kzalloc(n, f) kzalloc_((n))
static void *kzalloc_(size_t n) { void *p = kmalloc(n); if (p) memset(p, 0, n); return p; }
#define kzalloc_obj(x, ...) ((typeof(&(x)))kzalloc_(sizeof(x)))
#define kzalloc_objs(x, n, ...) ((typeof(&(x)))kzalloc_(sizeof(x) * (n)))
#define struct_size(p, m, n) (sizeof(*(p)) + sizeof((p)->m[0]) * (n))
#define snprintf ksnprintf
#define scnprintf ksnprintf
#define ether_addr_copy(d, s) memcpy((d), (s), 6)
#define str_on_off(b) ((b) ? "on" : "off")
static inline int ilog2(u32 v) { return 31 - __builtin_clz(v); }
static inline int hweight16(u16 v) { return __builtin_popcount(v); }
static inline int hweight32(u32 v) { return __builtin_popcount(v); }
static inline s32 sign_extend32(u32 v, int idx) { u8 sh = 31 - idx; return (s32)(v << sh) >> sh; }
#define spin_lock_bh(l)   ((void)(l))
#define spin_unlock_bh(l) ((void)(l))
#define skb_queue_len(q)  0
#define fallthrough       __attribute__((fallthrough))
#define DECLARE_BITMAP(n, b) unsigned long n[((b) + 63) / 64]

/* the Linux parts we leave out */
struct ieee80211_hw { int wiphy; };
static inline void rtw89_btc_ntfy_wl_rfk(struct rtw89_dev *d, u8 phy_map, u8 type, u8 state) { (void)d; (void)phy_map; (void)type; (void)state; }
static inline void __rtw89_leave_ps_mode(struct rtw89_dev *d) { (void)d; }
#define rtw89_hex_dump(d, m, p, b, l) do { } while (0)
static inline void skb_trim(struct sk_buff *s, u32 len) { if (s->len > len) s->len = len; }
/* the parts of the firmware's offload we leave out answer "done" */
static inline int rtw89_fw_send_all_early_h2c(struct rtw89_dev *d) { (void)d; return 0; }
static inline int rtw89_fw_h2c_set_ofld_cfg(struct rtw89_dev *d) { (void)d; return 0; }
static inline int rtw89_fw_h2c_init_ba_cam_users(struct rtw89_dev *d, u8 users, u8 offset, u8 mac) { (void)d; (void)users; (void)offset; (void)mac; return 0; }
static inline bool rtw89_pci_dev_ltr_enabled(struct rtw89_dev *d) { (void)d; return false; }
static inline int rtw89_efuse_recognize_mss_info_v1(struct rtw89_dev *d, u8 b1, u8 b2) { (void)d; (void)b1; (void)b2; return -ENOENT; }
static inline int rtw89_efuse_recognize_mss_index_v0(struct rtw89_dev *d, u8 b1, u8 b2) { (void)d; (void)b1; (void)b2; return -ENOENT; }
static inline int __check_secure_blacklist(struct rtw89_dev *d, struct rtw89_fw_bin_info *i, struct rtw89_fw_hdr_section_info *s, const void *c) { (void)d; (void)i; (void)s; (void)c; return 0; }
static inline int __parse_formatted_mssc(struct rtw89_dev *d, struct rtw89_fw_bin_info *i, struct rtw89_fw_hdr_section_info *s, const void *c, u32 *l) { (void)d; (void)i; (void)s; (void)c; (void)l; return -ENOENT; }
static inline int dbcc_enable_ax(struct rtw89_dev *d, bool en) { (void)d; (void)en; return -EOPNOTSUPP; }
/* one channel at a time: the one rtw_tune set */
static struct rtw89_chan r_chan;
static inline const struct rtw89_chan *rtw89_chan_get(struct rtw89_dev *d, enum rtw89_chanctx_idx i) { (void)d; (void)i; return &r_chan; }
static inline u8 rtw89_btc_phymap(struct rtw89_dev *d, enum rtw89_phy_idx p, u8 paths, enum rtw89_chanctx_idx i) { (void)d; (void)p; (void)paths; (void)i; return 1; }
static inline struct rtw89_fw_suit *rtw89_fw_suit_get(struct rtw89_dev *d, enum rtw89_fw_type t) { (void)t; return &d->fw.normal; }
static inline const struct rtw89_qta_def *rtw89_chip_get_qta_def(struct rtw89_dev *d) { return &d->chip->qta_def; }
static inline void rtw89_mac_set_vcore_reset(struct rtw89_dev *d) { (void)d; }

#include "rtw89_protos.h"
/* rtw89_glue.c's, used by the ported files */
static int rtw89_h2c_tx(struct rtw89_dev *rtwdev, struct sk_buff *skb, bool fwdl);
static void rtw89_pci_ops_reset(struct rtw89_dev *rtwdev);
#include "rtw89_inline.h"
