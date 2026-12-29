// SPDX-License-Identifier: MIT
/* nvdv_uvm.c -- the core's side of UVM (docs/nvidia-uvm.md): what nvidia-uvm.ko may call.  The functions nvUvmInterface* are
 * NVIDIA's own file nv_uvm_interface.c, compiled with our headers; what that file asks for is here. */
#include "nvdv_core.h"

int  nv_uvm_init(void);                                         /* nv_uvm_interface.c */
NV_STATUS nv_uvm_event_interrupt(const NvU8 *uuid);
void lx_wrong(const char *what, const char *file, int line) { NVLOG(KLOG_ERR, "%s in %s, line %d", what, file, line); }

static int ready, users, held;
int nv_uvm_start(void) { if (!ready) ready = !nv_uvm_init(); return ready ? 0 : -ENOMEM; }
int nv_uvm_users(void) { return users + held; }
int nv_uvm_isr(void) { return ready && nv_card.nv_uuid_cache.valid && nv_uvm_event_interrupt(nv_card.nv_uuid_cache.uuid) == NV_OK; }
int nv_core_awake(void) { return nx.at >= ST_CORE && !nx.running && !nx.down; }
void nv_uvm_loaded(int on) { users = on; }

/* the card as UVM sees it: lx.h's struct pci_dev, made there.  UVM asks by the card's own number (uuid) */
static const void *(*card_of)(const struct pci_dev *d);
void nv_uvm_card_of(const void *(*fn)(const struct pci_dev *d)) { card_of = fn; }
static int is_ours(const NvU8 *uuid)
{
    const NvU8 *u = nx.at >= ST_READY && !nx.down ? rm_get_gpu_uuid_raw(nv_stack(), &nv_card) : 0;
    return u && !memcmp(u, uuid, 16);
}
int nvidia_dev_get_uuid(const NvU8 *uuid, nvidia_stack_t *sp) { (void)sp; if (!is_ours(uuid)) return -ENODEV; held++; return 0; }
void nvidia_dev_put_uuid(const NvU8 *uuid, nvidia_stack_t *sp) { (void)uuid; (void)sp; if (held > 0) held--; }
int nvidia_dev_get_pci_info(const NvU8 *uuid, const void **d, NvU64 *from, NvU64 *to)
{
    if (!is_ours(uuid) || !card_of || !(*d = card_of(nx.d))) return -ENODEV;
    *from = 0;
    *to = ~0ull;
    return 0;
}
/* the card does not sleep here (DynamicPowerManagement 0): only counted, as under Linux */
int nvidia_dev_block_gc6(const NvU8 *uuid, nvidia_stack_t *sp) { return is_ours(uuid) && rm_ref_dynamic_power(sp, &nv_card, NV_DYNAMIC_PM_FINE) != NV_OK ? -EIO : 0; }
int nvidia_dev_unblock_gc6(const NvU8 *uuid, nvidia_stack_t *sp) { if (is_ours(uuid)) rm_unref_dynamic_power(sp, &nv_card, NV_DYNAMIC_PM_FINE); return 0; }
NvBool nv_ats_supported = NV_FALSE, nv_non_ats_device_present = NV_TRUE;
extern NvBool os_cc_enabled;
const NvU32 NVreg_EnableNUMA = 0;

MOD_EXPORT(nv_enter_for) MOD_EXPORT(nv_driver_down) MOD_EXPORT(nv_is_down) MOD_EXPORT(nv_end_call) MOD_EXPORT(nv_ctx_of)
MOD_EXPORT(nv_mm) MOD_EXPORT(nv_set_mm) MOD_EXPORT(nv_stack) MOD_EXPORT(nv_core_awake) MOD_EXPORT(nv_uvm_loaded) MOD_EXPORT(nv_uvm_card_of)
MOD_EXPORT(nv_wait) MOD_EXPORT(nv_breathe) MOD_EXPORT(nv_inside) MOD_EXPORT(nv_may_sleep) MOD_EXPORT(nv_in_isr) MOD_EXPORT(nv_isr_wait)
MOD_EXPORT(nv_sem_down) MOD_EXPORT(nv_sem_try) MOD_EXPORT(nv_sem_up) MOD_EXPORT(nv_spin_lock) MOD_EXPORT(nv_spin_unlock)
MOD_EXPORT(nv_rw_take) MOD_EXPORT(nv_rw_try) MOD_EXPORT(nv_rw_give) MOD_EXPORT(nv_rw_downgrade) MOD_EXPORT(nv_stack_text)
MOD_EXPORT(nv_row) MOD_EXPORT(nv_frame_get) MOD_EXPORT(nv_frame_put) MOD_EXPORT(nv_fails)
MOD_EXPORT(os_alloc_mem) MOD_EXPORT(os_free_mem) MOD_EXPORT(os_delay_us)
