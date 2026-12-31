// SPDX-License-Identifier: MIT
/* nvdv_start.c -- steps 5 to 11: from the firmware's files to a running card, and back.
 *   5 firmware  both files are there           8 card   the core knows the card (first writes to it)
 *   6 layer     our side is tested              9 irq    MSI, its task
 *   7 core      NVIDIA's core is awake         10 start  the card's own firmware runs (GSP)
 *               /dev/nvidiactl                 11 ready  /dev/nvidia0 */
#include "nvdv_core.h"
#include "vga.h"

nv_state_t nv_card, nv_ctl;
static struct nv_dma_device dma;

static long do_core(void *a, void *b)
{
    (void)a; (void)b;
    if (!rm_init_rm(nv_stack())) return -EIO;
    memset(&nv_ctl, 0, sizeof nv_ctl);
    nv_ctl.os_state = &nv_ctl;
    nv_ctl.pci_info.domain = ~0u;
    nv_ctl.cpu_numa_node_id = -1;
    nv_ctl.flags = NV_FLAG_INITIALIZED | NV_FLAG_CONTROL;
    if (!rm_init_event_locks(nv_stack(), &nv_ctl)) { rm_shutdown_rm(nv_stack()); return -ENOMEM; }
    if (nv_uvm_start()) { rm_destroy_event_locks(nv_stack(), &nv_ctl); rm_shutdown_rm(nv_stack()); return -ENOMEM; }
    return 0;
}
static long undo_core(void *a, void *b)
{
    (void)a; (void)b;
    rm_destroy_event_locks(nv_stack(), &nv_ctl);
    rm_shutdown_rm(nv_stack());
    return 0;
}

static void aperture(nv_aperture_t *a, int bar, int i)
{
    a->cpu_address = nx.d->bar[bar];
    a->size = nx.d->bar_size[bar];
    a->offset = NVRM_PCICFG_BAR_OFFSET(i);
}
/* Every request of the card is snooped: the kernel's mappings of system memory are cached, also what the core asks for as
 * uncached (nvdv_mem.c), so a write past the caches (PCIe No Snoop, which an AMD root complex honours) leaves the CPU with
 * a stale line.  The firmware may have switched No Snoop on; NVIDIA's core is patched never to (tools/nvidia/nosnoop.patch). */
static void no_snoop_off(const char *when)
{
    const struct pci_dev *d = nx.d;
    int e = pci_find_cap(d, PCI_CAP_PCIE);
    if (!e || nv_is_fake(d)) return;
    uint16_t c = pci_read16(d, (uint16_t)(e + 8));
    if (!(c & 0x800)) return;
    pci_write16(d, (uint16_t)(e + 8), (uint16_t)(c & ~0x800));
    NVLOG(KLOG_INFO, "No Snoop switched off %s (device control %04x -> %04x): the card's requests are snooped", when, c, pci_read16(d, (uint16_t)(e + 8)));
}

static long do_card(void *a, void *b)
{
    nvidia_stack_t *sp = nv_stack();
    nv_state_t *nv = &nv_card;
    const struct pci_dev *d = nx.d;
    (void)a; (void)b;
    if (!rm_wait_for_bar_firewall(sp, 0, d->bus, d->dev, d->fn, d->device, d->subsys_id))
        return nx_step_fail(ST_CARD, "the card does not open its windows (firewall)"), -EIO;
    if (!rm_is_supported_pci_device(d->class_code, d->subclass, d->vendor, d->device, d->subsys_vendor, d->subsys_id, NV_FALSE))
        return nx_step_fail(ST_CARD, "NVIDIA's core does not know this card"), -ENODEV;
    nv_cfg_write(d, 4, nv_cfg_read(d, 4, 2) | PCI_EN_MEM, 2);
    no_snoop_off("before the card starts");
    memset(nv, 0, sizeof *nv);
    strlcpy(nv->cached_gpu_info.vbios_version, "??.??.??.??.??", sizeof nv->cached_gpu_info.vbios_version);
    aperture(&nv->bars[NV_GPU_BAR_INDEX_REGS], nx.bar_regs, nx.bar_regs);
    aperture(&nv->bars[NV_GPU_BAR_INDEX_FB], nx.bar_fb, nx.bar_fb);
    aperture(&nv->bars[NV_GPU_BAR_INDEX_IMEM], nx.bar_imem, nx.bar_imem);
    nv->regs = &nv->bars[NV_GPU_BAR_INDEX_REGS];
    dma.d = d;
    nv->dma_dev = &dma;
    nv->os_state = nv;
    nv->handle = (void *)(uintptr_t)d;
    nv->pci_info.vendor_id = d->vendor;
    nv->pci_info.device_id = d->device;
    nv->pci_info.bus = d->bus;
    nv->pci_info.slot = d->dev;
    nv->pci_info.function = d->fn;
    nv->subsystem_id = d->subsys_id;
    nv->subsystem_vendor = d->subsys_vendor;
    nv->interrupt_line = d->irq_line;
    nv->cpu_numa_node_id = -1;
    if (!rm_init_event_locks(sp, nv)) return -ENOMEM;
    NV_STATUS s = rm_is_supported_device(sp, nv);
    if (s != NV_OK) { rm_destroy_event_locks(sp, nv); return nx_step_fail(ST_CARD, "not supported (status %x)", s), -ENODEV; }
    if (!rm_init_private_state(sp, nv)) { rm_destroy_event_locks(sp, nv); return nx_step_fail(ST_CARD, "no private state"), -EIO; }
    nv->fb = &nv->bars[NV_GPU_BAR_INDEX_FB];
    /* "Primary VGA" stands for an old VGA BIOS in low memory, which the core would then run in an emulator (vbioscall.c).
     * The picture is the firmware's (UEFI): the core asks nv_get_screen_info for it and keeps its place in the card's memory */
    nv->primary_vga = NV_FALSE;
    nv_cfg_write(d, 4, nv_cfg_read(d, 4, 2) | PCI_EN_MASTER, 2);
    rm_init_dynamic_power_management(sp, nv, NV_FALSE);
    rm_get_gpu_uuid_raw(sp, nv);
    rm_set_rm_firmware_requested(sp, nv);
    rm_notify_gpu_addition(sp, nv);
    rm_enable_dynamic_power_management(sp, nv);
    NVLOG(KLOG_INFO, "[8 card] %s, gpu id %x", rm_get_device_name(d->device, d->subsys_vendor, d->subsys_id), nv->gpu_id);
    return 0;
}
static long undo_card(void *a, void *b)
{
    nvidia_stack_t *sp = nv_stack();
    (void)a; (void)b;
    rm_notify_gpu_removal(sp, &nv_card);
    rm_cleanup_dynamic_power_management(sp, &nv_card);
    rm_free_private_state(sp, &nv_card);
    rm_destroy_event_locks(sp, &nv_card);
    return 0;
}

static long do_irq(void *a, void *b)
{
    (void)a; (void)b;
    if (rm_ref_dynamic_power(nv_stack(), &nv_card, NV_DYNAMIC_PM_COARSE) != NV_OK) return -EIO;
    int r = nv_irq_start();
    if (r) { rm_unref_dynamic_power(nv_stack(), &nv_card, NV_DYNAMIC_PM_COARSE); return r; }
    nv_card.flags |= NV_FLAG_USES_MSI;
    nv_card.queue = &nv_q_card;
    return 0;
}
static long do_start(void *a, void *b)
{
    nvidia_stack_t *sp = nv_stack();
    (void)a; (void)b;
    no_snoop_off("before the card's firmware starts");
    if (!rm_init_adapter(sp, &nv_card)) return -EIO;
    no_snoop_off("after the card's firmware started (the core had switched it on)");
    rm_get_gpu_uuid_raw(sp, &nv_card);
    nv_card.flags |= NV_FLAG_INITIALIZED;
    rm_request_dnotifier_state(sp, &nv_card);
    nv_dnotify_start(sp);                                       /* nvdv_acpi.c: no ACPI events here, so the firmware's D1 is given */
    rm_unref_dynamic_power(sp, &nv_card, NV_DYNAMIC_PM_FINE);
    return 0;
}
static long undo_start(void *a, void *b) { (void)a; (void)b; rm_disable_adapter(nv_stack(), &nv_card); return 0; }
static long undo_irq(void *a, void *b)
{
    if (a) rm_shutdown_adapter(nv_stack(), &nv_card);
    (void)b;
    nv_card.queue = 0;
    nv_card.flags = 0;
    rm_unref_dynamic_power(nv_stack(), &nv_card, NV_DYNAMIC_PM_COARSE);
    return 0;
}

/* The card may not reach the computer's memory any more, and what was under way has arrived.  The GSP itself may go on. */
int nv_card_quiet(void)
{
    if (!nx.d || nx.id_vendor) return 1;                        /* a stand-in never writes */
    pci_write16(nx.d, 4, pci_read16(nx.d, 4) & (uint16_t)~4u);
    int cap = pci_find_cap(nx.d, PCI_CAP_PCIE), ms = 0, busy = 1;
    while (cap && ms < 1000 && (busy = (pci_read16(nx.d, (uint16_t)(cap + 10)) >> 5) & 1)) { task_sleep_ms(1); ms++; }   /* requests without an answer */
    uint32_t id = *(volatile uint32_t *)(uintptr_t)nx.d->bar[nx.bar_regs];      /* an answer of the card pushes its writes before it */
    task_sleep_ms(20);
    int off = !(pci_read16(nx.d, 4) & 4);
    NVLOG(off && !busy ? KLOG_INFO : KLOG_ERR, "the card's way to memory is %s, %s after %d ms (register 0: %08x)", off ? "closed" : "STILL OPEN", busy ? "requests are still under way" : "nothing is under way", ms, id);
    return off && !busy;
}

/* NVC_FRAGILE (a laptop's card whose link Linux's AER recovery once cut off for good):  A masked error is still noted in the
 * status register.  DeviOS has no AER recovery at all; this keeps the firmware from hearing of these two errors as well.  Every
 * other error is reported as before. */
static uint32_t rd_cfg(void *ctx, int i, uint16_t off)
{
    const struct pci_dev *p = pci_get(i);
    (void)ctx;
    return p ? pci_read32(p, off) : 0xFFFFFFFFu;
}
static void fragile_link(void)
{
    if (!nx.card || !(nx.card->flags & NVC_FRAGILE) || nx.id_vendor) return;
    int i = nvc_root_port(rd_cfg, 0, pci_count(), nx.d->bus);
    const struct pci_dev *rp = pci_get(i);
    if (!rp) { NVLOG(KLOG_NOTICE, "[8 card] no root port above the card: no AER mask"); return; }
    int aer = nvc_ext_cap(rd_cfg, 0, i, 0x0001);
    if (!aer) { NVLOG(KLOG_NOTICE, "[8 card] the root port %02x:%02x.%u shows no AER: nothing to mask", rp->bus, rp->dev, rp->fn); return; }
    uint16_t m = (uint16_t)(aer + NVC_AER_UNCOR_MASK);
    uint32_t was = pci_read32(rp, m), st = pci_read32(rp, (uint16_t)(aer + 4));
    if (nvc_aer_mask_value(was) != was) pci_write32(rp, m, nvc_aer_mask_value(was));
    NVLOG(KLOG_INFO, "[8 card] root port %02x:%02x.%u: AER uncorrectable mask %08x -> %08x, status %08x: an Unsupported Request and an ACS violation are no longer reported",
          rp->bus, rp->dev, rp->fn, was, pci_read32(rp, m), st);
}

/* the VBIOS the core read at step 10, against what Linux showed on that board: only a line */
static void card_line(void)
{
    const char *v = nv_card.cached_gpu_info.vbios_version;
    if (!nx.card) return;
    if (!v[0] || v[0] == '?') { NVLOG(KLOG_INFO, "[11 ready] %s: the core did not tell its VBIOS version", nx.card->name); return; }
    NVLOG(KLOG_INFO, "[11 ready] %s, VBIOS %s%s", nx.card->name, v, nvcard_vbios_seen(nx.card, v) ? " (as seen on this board under Linux)"
          : nx.card->vbios ? " (not the one seen under Linux: only noted)" : "");
}

static int firmware(void)
{
    static const struct { const char *n; uint64_t size; } f[] = { { "gsp_ga10x.bin", 18290840 }, { "ucodes_ga10x.bin", 56128512 } };
    for (int i = 0; i < 2; i++) {
        char p[200];
        struct vfs_stat st;
        ksnprintf(p, sizeof p, "%s/%s", nx.fw, f[i].n);
        int r = vfs_stat(p, &st);
        if (r) return nx_step_fail(ST_FIRMWARE, "%s is not there (%d); nvidia.fw=FOLDER says where it is", p, r);
        if (st.size != f[i].size) return nx_step_fail(ST_FIRMWARE, "%s has %llu bytes, version 620.85.02 has %llu", p, (unsigned long long)st.size, (unsigned long long)f[i].size);
        NVLOG(KLOG_INFO, "[5 firmware] %s, %llu bytes%s%s", p, (unsigned long long)st.size, nx.card ? ", for the family " : "", nx.card ? nvcard_fam_name(nx.card->fam) : "");
    }
    return 0;
}

int core_step(int s)
{
    long r = 0;
    char w[24];
    uint64_t t0 = clock_us();
    if (nx.down) return nx_step_fail(s, "the driver is down");
    if (s >= ST_CARD && nx.id_vendor && !nv_is_fake(nx.d)) return nx_step_fail(s, "a device in the card's place cannot be started");
    NVLOG(KLOG_INFO, "[%d] begins, at most %u s", s, nx.limit_s);
    ksnprintf(w, sizeof w, "step %d", s);
    switch (s) {
    case ST_FIRMWARE: return firmware();
    case ST_LAYER: r = core_test(0, "layer"); break;
    case ST_CORE:  r = nv_enter(w, CX_TASK, 0, do_core, 0, 0); break;
    case ST_CARD:  fragile_link(); r = nv_enter(w, CX_TASK, 0, do_card, 0, 0); break;
    case ST_IRQ:   r = nv_enter(w, CX_TASK, 0, do_irq, 0, 0); break;
    case ST_START:
        nv_hold();
        r = nv_enter(w, CX_TASK, 0, do_start, 0, 0);
        if (r) { nx.spoiled = 1; nv_card_quiet(); }
        nv_ctx_line();
        nv_hold_end(!r || nv_is_fake(nx.d));                    /* after a failure the GSP may run on: nothing goes back */
        break;
    case ST_READY: r = nv_dev_add(); if (!r) card_line(); break;
    }
    if (!r && s == ST_CORE) { nx.at = s; r = nv_dev_add(); }
    if (!r) return 0;
    if (nx.failed) return (int)r;
    return nx_step_fail(s, r == -ETIMEDOUT ? "not done after %llu ms (or the driver went down), error %ld%s" : "error of the core after %llu ms: %ld%s", (unsigned long long)((clock_us() - t0) / 1000), r,
                        nx.spoiled ? "; no second try: the card may need a restart of the computer" : "");
}

/* back to step 4: everything the driver holds is given back */
int core_stop(void)
{
    if (nx.running) return -EBUSY;
    if (nv_dev_open_files()) { NVLOG(KLOG_NOTICE, "not stopped: %d files are open", nv_dev_open_files()); return -EBUSY; }
    if (nv_uvm_users()) { NVLOG(KLOG_NOTICE, "not stopped: nvidia-uvm.ko is loaded"); return -EBUSY; }
    if (nx.at < ST_LAYER) return 0;
    if (nx.at >= ST_READY) nv_heat_end();        /* our client of the page of figures goes first (nvdv_heat.c) */
    nv_dev_remove();
    if (nx.at >= ST_CARD) nv_hold();
    if (!nx.down) {
        if (nx.at >= ST_START) nv_enter("stop", CX_TASK, 0, undo_start, 0, 0);
        if (nx.at >= ST_IRQ) { nv_irq_stop(); nv_enter("stop", CX_TASK, 0, undo_irq, (void *)(uintptr_t)(nx.at >= ST_START), 0); }
        if (nx.at >= ST_CARD) { nv_enter("stop", CX_TASK, 0, undo_card, 0, 0); nv_hold_end(nv_card_quiet() && !nx.spoiled && !nx.down); }
        if (nx.at >= ST_CORE) nv_enter("stop", CX_TASK, 0, undo_core, 0, 0);
    }
    nv_tasks_stop();
    if (nx.down) return -EIO;
    nx.at = ST_LOOK;
    if (!nx.spoiled) nx.failed = 0;
    NVLOG(nv_mem_pages() || nv_big_bytes() ? KLOG_WARN : KLOG_INFO, "stopped; %llu pages and %ld KiB of the core's are left, %ld small blocks", (unsigned long long)nv_mem_pages(), nv_big_bytes() >> 10, nv_small_blocks());
    return 0;
}

void core_text(struct ptext *t)
{
    nv_ctx_text(t);
    nv_mem_text(t);
    nv_pages_text(t);
    nv_os_text(t);
    ptext_printf(t, "files %d\n", nv_dev_open_files());
    nv_acpi_text(t);
}
