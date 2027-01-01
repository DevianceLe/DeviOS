/* kexports_add.c -- the core's additive exports.
 * kexports_add.h has the rules: these are NOT in KABI_HASH, so a live patch
 * that adds an entry here adds an export to the running core. */
#include "module.h"
#include "kexports_add.h"
/* what the updater package (updater.ko) links against */
#include "update.h"
#include "update_int.h"
#include "vfs.h"
int vfs_chown(const char *path, uint32_t uid, uint32_t gid);   /* ext4-chown: vfs.c (not in vfs.h: no KABI change) */
#include "blk.h"
#include "bootslot.h"
#include "browser.h"
#include "clock.h"
#include "crypto.h"
#include "debug.h"
#include "handover.h"
#include "klib.h"
#include "livepatch.h"
#include "mem.h"                          /* mem_arena_free for updater.ko */
#include "net.h"
#include "net_priv.h"                     /* rtl81xx: netp_add_if */
#include "proc.h"
#include "session.h"
#include "task.h"
#include "tls.h"
#include "ui.h"
#include "x509.h"
#include "smp.h"                         /* smp_run */
#include "vga.h"                         /* backlight_get/set */
#include "vfs.h"                         /* vfs_open/write/close/write_all/mkdir_p */
#include "irq.h"                         /* device interrupts for driver modules */
#include "r3apps.h"                      /* proc_block (ath10k's /dev/wifi) */
#include "drvmod.h"                      /* USB drivers and FAT as modules */
#include "disk_int.h"                    /* blk_pread (vfat) */
#include "input.h"
#include "image.h"                       /* the uvc self-test decodes a JPEG */
#include "ptext.h"                       /* text and command files in /proc */
#include "trywd.h"
#include "updmod.h"
#include "debug_int.h"                   /* the stacks */
#include "modlive.h"                     /* mod_addr_format */
#include "modset.h"                      /* mod_core_id */
#include "kdbhook.h"                     /* kgdb: the kernel debugger (kgdb.ko) */

#define KXA(s) { #s, (const void *)&s },

static const struct kexport kx_add[] = {
    KXA(kexports_add)                     /* always there: the table is never empty */
    /* oldest first; an entry is never removed or changed (kexports_add.h) */
#if defined(LPTEST_V) && LPTEST_V >= 2
    KXA(lptest_export_probe)              /* the live-patch tests */
#endif
    KXA(fanguard_beat)                    /* the sensors module's fan control */
    KXA(vfs_write_all)                    /* its /etc/devios/sensors.conf */
    /* the powerplan module (per-CPU P-states, the screen, power.conf); vfs_write_all is above */
    KXA(smp_run) KXA(backlight_get) KXA(backlight_set)
    KXA(vfs_open) KXA(vfs_write) KXA(vfs_close) KXA(vfs_mkdir_p)
    KXA(update_progress)                  /* the updater's progress (updater.ko: mod_symbol) */
    /* the updater package (kernel/updater_mod.c, updmod.c) */
    KXA(blk_booted_from_disk)
    KXA(blk_trouble)
    KXA(clock_localtime)
    KXA(clock_time)
    KXA(debug_build_id)
    KXA(debug_build_number)
    KXA(kqsort)
    KXA(kstrtoull)
    KXA(ktimer_start)
    KXA(livepatch_apply_path)
    KXA(mod_unload)
    KXA(mod_update_hook)
    KXA(net_if_count)
    KXA(net_if_info)
    KXA(net_wait_configured)
    KXA(p_dprintf)
    KXA(power_request)
    KXA(p_signal_pending)
    KXA(session_app_close)
    KXA(session_app_restart)
    KXA(session_apps_changed)
    KXA(sha256)
    KXA(sha256_final)
    KXA(sha256_init)
    KXA(sha256_update)
    KXA(strstr)
    KXA(taskbar_set_update_badge)
    KXA(task_spawn)
    KXA(ui_app_set_hidden)
    KXA(ui_notify)
    KXA(utf8_encode)
    KXA(vfs_chmod)
    KXA(vfs_chown)                        /* ext4-chown: linux.ko's chown calls (by name) */
    KXA(vfs_lstat)
    KXA(vfs_read)
    KXA(vfs_readdir)
    KXA(vfs_rename)
    KXA(vfs_rmdir)
    KXA(vfs_root_kind)
    KXA(vfs_stat)
    KXA(vfs_statfs)
    KXA(vfs_sync)
    KXA(vfs_unlink)
    KXA(xfs_check_disk)
    KXA(upd_trust_reset_core)
    /* updater-archive repo: the updater package (updater.ko) links against these;
     * apk.c owns apk_init/apk_want, vfs.c owns vfs_pread, mem.c owns mem_arena_free.
     * Without them updater.ko is refused at load and the core's own updater runs instead. */
    KXA(vfs_pread)
    KXA(mem_arena_free)
    /* rtl81xx.ko: the Realtek NIC module links against these core symbols */
    KXA(netp_add_if)
    /* usb_add_driver, usb_bulk, usb_control, usb_ep_open, usb_find_ep and
     * xhci_configure (and the usb_* and xhci_* below) left the core with usb.c and xhci.c:
     * the module usbcore exports them under the same names (MOD_EXPORT), so a module built
     * against them still links while usbcore is loaded */
    /* update_app_offer/refresh, apk_init/want and apk_gunzip/apk_tars_*
     * went with the updater to ring 3 (dv-software); no module used them but updater.ko */
    /* the ath10k module's keys, the DRBG and wifi status (the HMAC and SHA-1 left the core) */
    KXA(crypto_wipe) KXA(crypto_memneq) KXA(rng_bytes) KXA(net_format_ip)
    /* every update is a new build: the running build follows the release file (updater.ko: mod_symbol) */
    KXA(debug_build_reload)
    /* device interrupts (irq.h); e1000.ko and rtl81xx.ko look them up with mod_symbol */
    KXA(irq_request) KXA(irq_free)
    /* power management's core side (powerd.c); the modules look them up with mod_symbol */
    KXA(thermal_sample) KXA(thermal_throttled)     /* (powerd_post, powerd_daemon_up: acpi.ko's) */
    /* the ath10k module's /dev/wifi (dv-wifi's device: a blocking read, one client process) */
    KXA(proc_block) KXA(proc_self)
    /* usb-hid, usb-storage, uvcvideo and vfat (drvmod.h, usb.h, blk.h, vfs.h) */
    KXA(input_mods) KXA(input_push_mouse_rel) KXA(blk_register) KXA(blk_unregister)
    KXA(blk_read) KXA(blk_pread) KXA(vfs_dev_open_files) KXA(vfs_fstype_register) KXA(vfs_fstype_unregister)
    KXA(vfs_fstype_open_files) KXA(vfs_mount) KXA(vfs_umount) KXA(vfs_mounts)
    /* the xfs module (the boot image's: xfs_mod.c) -- block writes, the disk-wait locks, mkfs */
    KXA(blk_write) KXA(blk_flush) KXA(blk_find) KXA(blk_allow_write) KXA(blk_rescan) KXA(kmutex_lock)
    KXA(kmutex_unlock) KXA(task_disk_locks) KXA(task_io_wait) KXA(rng_u32) KXA(strnlen)
    KXA(vfs_probe_describe)
    /* the usbcore module (usbcore.c): drivers for interfaces nobody took, its gone hook */
    KXA(mod_check_usb_intf) KXA(mod_on_gone)
    /* an add-on's text and command files in /proc, for its commands in user/sys */
    KXA(ptext_add) KXA(ptext_printf) KXA(ptext_words)
    /* what other add-ons call of the updater's hooks and the core swap (updhook.c, handover.c) */
    KXA(upd_enter) KXA(upd_leave) KXA(upd_get_status) KXA(bootslot_shutdown) KXA(pkg_rollback) KXA(coreswap_desktop_up)
    KXA(handover_active) KXA(trywd_off) KXA(trywd_watching)
    /* the live patcher (livepatch.ko) */
    KXA(livepatch_core) KXA(livepatch_provide) KXA(livepatch_code_add) KXA(livepatch_effective)
    KXA(mod_patch_info) KXA(mod_patch_import) KXA(mod_sec_layout) KXA(mod_op_begin) KXA(mod_op_end) KXA(mod_addr_format)
    KXA(ksym_find) KXA(task_stack_ranges) KXA(smp_ap_running) KXA(smp_send_nmi) KXA(debug_ist_cpu)
    KXA(ap_stack_lo) KXA(ap_stack_hi) KXA(__stack_top) KXA(mod_core_id) KXA(pkg_state_core)
    /* update.ko and livepatch.ko ask it with mod_symbol: a file of the signed list, or of the owner's own one */
    KXA(upd_module_trusted)
    /* p1-ipc: pipes without the kernel's lock (linux.ko's lane asks with mod_symbol) */
    KXA(proc_pipe_lane) KXA(proc_pipe_wake)
    /* wine-files: where write(fd) puts its next byte (linux.ko's sm_place) */
    KXA(vfs_seek)
    /* kgdb: the kernel debugger (kgdb.ko; kdbhook.c, task.c) */
    KXA(kdb_provide) KXA(kdb_park) KXA(kdb_bps) KXA(kdb_bp_restore) KXA(task_dbg) KXA(task_list)
    { 0, 0 }
};

const struct kexport *kexports_add(void)
{
    return kx_add;
}
