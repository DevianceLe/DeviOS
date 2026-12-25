/* kexports.c -- the core's exported symbols: everything a module may link
 * against (module.h).  The exports here, what their declarations reach and
 * module.h's contract ARE the module ABI: tools/kabi.py (the PC) and
 * dvmake's `kabi` (the OS) hash them into KABI_HASH (kernel/kabi.h, version
 * 2: kernel/kabi_canon.c), and a module built against another hash is
 * refused.  A new export goes in kexports_add.c (outside the hash: no new
 * hash, no restart); changing an export here, or a type it reaches, makes a
 * new hash (and the update a restart).
 *
 * Provider. */
#include "klib.h"
#include "io.h"
#include "debug.h"
#include "clock.h"
#include "task.h"
#include "pci.h"
#include "module.h"
#include "net.h"
#include "net_priv.h"
#include "sound.h"
#include "hda.h"
#include "vga.h"
#include "input.h"
#include "vfs.h"
#include "proc.h"
#include "uproc.h"
#include "r3apps.h"
#include "ui.h"

/* KABI_EPOCH: raise it to force a new KABI_HASH by hand (a constant that
 * modules pass to an export changed its value).  KABI_PIN_<n> "CANON LEGACY":
 * when the version-2 hash is CANON, KABI_HASH is LEGACY.  This interface is
 * called 960423bbed702925 in the field: Build 105 got that name from Build
 * 104's version-1 dvmake (build.dv now uses the tree's own tool), so the
 * same interface keeps it and the next core can still be a live patch.
 * (It was 35c10be207bbe6fe, Build 104's name,.) */
#define KABI_EPOCH 2          /* kexports_add.c and kexports_ux.c lost names */
#define KABI_PIN_1 "9e9dc23e0bc3956f 960423bbed702925"

#define KX(s) { #s, (const void *)&s },

const struct kexport kexports[] = {
    /* klib.h: memory, strings, formatting, the heap and the DMA pool */
    KX(memcpy) KX(memmove) KX(memset) KX(memcmp) KX(memchr)
    KX(strlen) KX(strcmp) KX(strncmp) KX(strlcpy) KX(strchr) KX(strrchr) KX(kstrdup)
    KX(ksnprintf) KX(kvsnprintf) KX(kstrtol) KX(kstrerror)
    KX(kmalloc) KX(kzalloc) KX(kcalloc) KX(krealloc) KX(kmfree) KX(heap_stats)
    KX(dma_alloc) KX(dma_free) KX(dma_stats)
    /* debug.h: the log and the command line */
    KX(klog) KX(klog_putc) KX(kcmdline) KX(kcmdline_get) KX(kcmdline_has) KX(kcmdline_int) KX(ksym_format)
    /* clock.h, io.h */
    KX(clock_ms) KX(clock_us) KX(clock_ns) KX(clock_tsc) KX(clock_tsc_hz) KX(delay_us)
    /* task.h: blocking and waiting (tasks and pollers go through module.h) */
    KX(task_yield) KX(task_sleep_ms) KX(task_self) KX(task_in_main) KX(task_wait_until)
    KX(task_stop_requested) KX(waitq_wait) KX(waitq_wait_ms) KX(waitq_wake_all)
    KX(smp_cpu_index)
    /* pci.h */
    KX(pci_count) KX(pci_get) KX(pci_find_id) KX(pci_find_class)
    KX(pci_read8) KX(pci_read16) KX(pci_read32) KX(pci_write8) KX(pci_write16) KX(pci_write32)
    KX(pci_enable) KX(pci_map_bar) KX(pci_find_cap) KX(mem_map_mmio)
    /* module.h */
    KX(mod_name) KX(mod_dma_alloc) KX(mod_dma_free) KX(mod_poller_add) KX(mod_task_spawn)
    KX(mod_get) KX(mod_put) KX(mod_symbol)
    /* net_priv.h: network drivers */
    KX(netp_attach) KX(netp_detach)
    /* hda.h: sound drivers (sound.ko has the DMA ring and /dev/snd/dvhw; devhook.c passes these on) */
    KX(sound_dma_ring) KX(sound_attach) KX(sound_detach)
    /* the amdgpu module (the Radeon: display, rings, GPU memory, /dev/dri) */
    /* vga.h: the display driver, the backlight, the screen it draws into */
    KX(vga_attach) KX(vga_set_restore) KX(vga_set_driver) KX(vga_driver) KX(backlight_register)
    KX(vga_fb) KX(vga_fb_pitch) KX(vga_backbuf) KX(vga_present_rect) KX(vga_w) KX(vga_h)
    /* debug.h: its self-test; input.h: the brightness keys, the self-test's input */
    KX(debug_selftest_register) KX(debug_selftest_register_mod) KX(debug_selftest_unregister)
    KX(input_add_filter_mod) KX(input_remove_filter) KX(input_pointer) KX(input_push_key) KX(input_push_mouse_abs)
    /* proc.h, r3apps.h: the gpuinfo command; the DRM fds (dma-buf, syncobj, sync_file) */
    KX(p_printf) KX(settings_launch)
    KX(p_open) KX(p_file) KX(p_getpid) KX(proc_fd_cloexec) KX(proc_spawn) KX(proc_wait)
    /* vfs.h: firmware files, /dev/dri and /sys nodes; uproc.h: program memory, GTT pages */
    KX(vfs_read_all) KX(vfs_synth_node) KX(vfs_synth_node_mod) KX(vfs_synth_remove) KX(vfs_ioctl)
    KX(ucopy_in) KX(ucopy_out) KX(pm_alloc) KX(pm_free) KX(pm_limit_pages) KX(pm_stats)
};

const int kexports_count = (int)(sizeof kexports / sizeof kexports[0]);
