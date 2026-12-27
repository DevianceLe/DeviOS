/* kexports_ux.c -- what the Linux layer's module (linux.ko,
 * linux_mod.c), and the network's (net.ko, net_mod.c), link against beyond kexports.c and kexports_add.c.
 * Additive and outside KABI_HASH, like kexports_add.c: never remove or
 * change an entry while a linux.ko that uses it may still be installed. A release with a new core, so a
 * restart, and the matching sys-linux ships with it.)
 *
 * The names are declared here without their types on purpose (no headers):
 * only their addresses go in the table.  After a change to linux.c or
 * linux_fs.c that calls something new of the core's, add it here; a missing
 * one fails linux.ko's load with "unresolved symbol" (module.c). */
struct kexport {                    /* module.h's (not included: its headers declare these names with types) */
    const char *name;
    const void *addr;
};

#define UXI(s) extern char s;
UXI(ahci_cmds) UXI(ahci_sleep_us) UXI(ahci_spin_us) UXI(ahci_wait_us) UXI(clock_time_ms)
UXI(clock_tsc_params) UXI(fpu_area_size) UXI(fpu_copy) UXI(fpu_init_thread) UXI(fpu_sanitize)
UXI(fpu_save_here) UXI(kloop_busy_text) UXI(kloop_top_text)
UXI(lptest_syscall)
UXI(mem_total_mb) UXI(mm_discard) UXI(mm_find_free) UXI(mm_fork) UXI(mm_insert_pages) UXI(mm_map)
UXI(mm_map_file) UXI(mm_new) UXI(mm_protect) UXI(mm_put) UXI(mm_reserve) UXI(mm_unmap) UXI(mm_vma)
UXI(mod_live_reason) UXI(p_abspath) UXI(p_chdir) UXI(p_close) UXI(p_dup) UXI(p_dup2)
UXI(percpu) UXI(p_fstat) UXI(p_getcwd) UXI(p_getpgrp) UXI(p_lseek) UXI(pm_frame) UXI(pm_get) UXI(p_pipe)
UXI(p_read) UXI(proc_alloc_pid) UXI(proc_count) UXI(proc_cur) UXI(proc_discard)
UXI(proc_exec_kind) UXI(proc_exec_reset) UXI(proc_fd_dupfrom) UXI(proc_fd_get) UXI(proc_fd_getcloexec)
UXI(proc_fd_getflags) UXI(proc_fd_kind) UXI(proc_fd_kobj) UXI(proc_fd_new_obj) UXI(proc_fd_ops)
UXI(proc_fd_path) UXI(proc_fd_pipe_avail) UXI(proc_fd_poll) UXI(proc_fd_setflags) UXI(proc_fd_slow)
UXI(proc_finish_status) UXI(proc_fork_new) UXI(proc_kill) UXI(proc_name) UXI(proc_pfile_put)
UXI(proc_pfile_vfs) UXI(proc_pid) UXI(proc_ppid) UXI(proc_set_ux) UXI(proc_signal)
UXI(proc_signame) UXI(proc_sigpend_ptr) UXI(proc_start_task) UXI(proc_ux) UXI(proc_ux_signal) UXI(p_setpgid)
UXI(p_setsid) UXI(p_sleep_ms) UXI(p_stat) UXI(pte_walk) UXI(p_umask) UXI(p_write) UXI(sched_ap_count)
UXI(sched_cpu_stats) UXI(sched_enqueue) UXI(sched_kick) UXI(sched_loop_stats) UXI(sched_to_cpu0)
UXI(smp_cpus) UXI(swap_totals) UXI(task_bkl_text) UXI(task_cpu_self_us) UXI(task_io_text)
UXI(task_set_movable) UXI(task_set_user) UXI(tlb_shootdown) UXI(ustr_in) UXI(uxc_register) UXI(uxc_task_exit)
UXI(uxc_unregister) UXI(ux_cur)

UXI(ux_should_stop)
UXI(ux_thread_loop) UXI(ux_thread_task) UXI(uzero) UXI(vfs_fstat) UXI(vfs_fsync)
UXI(vfs_ftruncate) UXI(vfs_mkdir) UXI(vfs_pwrite) UXI(vfs_readlink) UXI(vfs_truncate) UXI(vm_fault)
UXI(vm_user_pa) UXI(vm_vfile_clean) UXI(vm_vfile_fill) UXI(vm_vfile_trim) UXI(wl_stats_text) UXI(wm_idle_us)
UXI(clock_set_time)                     /* clock_settime, settimeofday */
/* ux_sock.c, ux_event.c, ux_memfd.c moved into linux.ko */
UXI(ktimer_cancel) UXI(net_accept) UXI(net_bind) UXI(net_close) UXI(net_connect) UXI(net_icmp_send)
UXI(net_icmp_tap) UXI(net_listen) UXI(net_recv) UXI(net_recvfrom)
UXI(net_send) UXI(net_sendto) UXI(net_shutdown) UXI(net_sock_info) UXI(net_sock_poll) UXI(net_socket)
UXI(pm_alloc_contig) UXI(proc_fd_obj) UXI(proc_pfile_get) UXI(proc_pfile_install) UXI(proc_pfile_kind)
UXI(proc_pfile_kobj) UXI(proc_pfile_ops) UXI(proc_pfile_poll) UXI(proc_pfile_seq)
UXI(proc_pfile_slow) UXI(vm_file_truncated)
UXI(net_if_admin) UXI(net_if_dhcp) UXI(net_if_set_static) UXI(net_if_up) UXI(net_sock_list)
                     /* reboot(2) */
/* the network module (net.ko, net_mod.c) */
UXI(blk_count) UXI(blk_get) UXI(clock_netd_set) UXI(clock_ntp_adjust)
UXI(klog_end) UXI(klog_read) UXI(mod_call) UXI(mod_find) UXI(net_ops_register)
UXI(net_ops_unregister) UXI(proc_exit_status) UXI(proc_reap) UXI(proc_spawn_io)
UXI(strcasecmp) UXI(update_net_back) UXI(vfs_synth_lookup)
/* the installer (install.ko, install_mod.c) */
UXI(blk_adopt_boot_disk) UXI(blk_install_target) UXI(install_active) UXI(install_ops_set)
UXI(intro_status_detail) UXI(irq_pending)
UXI(vfs_switch_root) UXI(__core_ro_end) UXI(__image_end) UXI(__kernel_start)
/* sound.ko, swap.ko, acpi.ko (kernel/mk/lead-modules.mk) and install.ko's swap file */
UXI(devhook_set) UXI(fanguard_restore) UXI(intro_shutdown_end) UXI(intro_shutdown_level)
UXI(intro_shutdown_show) UXI(mem_top) UXI(mm_by_id) UXI(net_arm_wol) UXI(pm_alloc_row)
UXI(proc_list) UXI(sound_start_shutdown) UXI(thermal_fake) UXI(thermal_last_mc)
UXI(ux_first) UXI(vfs_bmap) UXI(vfs_freeze_all) UXI(vfs_prealloc) UXI(vfs_thaw_all) UXI(vm_cache_pages)
UXI(vm_drop_file) UXI(vm_foreground) UXI(vm_mem_summary) UXI(vm_mm_prot) UXI(vm_pool_low) UXI(vm_pte_bits)
UXI(vm_set_foreground) UXI(vm_set_owner) UXI(svc_kill)
/* writing updates (update.ko, update_mod.c) */
UXI(crashrec_prev) UXI(devwm_wl_clients) UXI(dmesg_read) UXI(dvci_block) UXI(handover_record)
UXI(kalloc_big_aligned) UXI(kdisp_in_recovery) UXI(kfwcfg_read)
UXI(livepatch_set_base) UXI(mod_quiesce_all) UXI(mod_sets_confirmed) UXI(power_reboot)
UXI(proc_alive) UXI(recovery_asked) UXI(session_end_all) UXI(session_launch) UXI(session_pending)
UXI(session_prepare_all) UXI(session_record) UXI(smp_lapic_base) UXI(ui_app_launch) UXI(upd_ops_register)
UXI(upd_started) UXI(update_progress_view) UXI(vga_dispi_mode)
/* selfbuild.ko (buildhook.c) */
UXI(power_off)
/* the boot image's modules (bootmods.h) */
UXI(crashrec_st) UXI(panic_ops_register)                                         /* panic.ko */
UXI(intro_ops_register)                                                          /* intro.ko */
UXI(blk_fault_take) UXI(blk_note_trouble) UXI(debug_heartbeat) UXI(task_main_disk_halt) UXI(task_main_waited) /* ata.ko, ahci.ko */
UXI(ramfs_add_backed_mode) UXI(ramfs_mount)                /* mediafs.ko */
UXI(devwm_live) UXI(font_glyph) UXI(font_mono) UXI(kcursor_after_present) /* rescue.ko */
UXI(kdisp_desktop_restart) UXI(kdisp_rescue_done) UXI(proc_spawn_on_tty)
UXI(rescue_ops_register) UXI(tty_input) UXI(tty_master_read) UXI(tty_path) UXI(tty_pty_open)
UXI(tty_set_winsize) UXI(vga_backbuf_rw) UXI(vga_mix) UXI(vga_present_begin) UXI(vga_present_end)
/* the desktop's links (desktop.ko), the daemons and /proc/devctl (now linux.ko) */
UXI(clock_choose_timezone) UXI(clock_fmt_time) UXI(clock_timegm) UXI(clock_hour12) UXI(clock_set_hour12) UXI(clock_timezone)
UXI(debug_desktop_up) UXI(desk_app_name) UXI(desk_gate) UXI(desk_live) UXI(desk_open_path)
UXI(desk_ops_register) UXI(desk_rescue_live) UXI(desk_stand_in) UXI(dmesg_clear)
UXI(input_next) UXI(input_set_bounds) UXI(input_set_layout) UXI(input_set_pointer)
UXI(input_set_repeat) UXI(intro_finish) UXI(intro_progress) UXI(klog_set_console_level) UXI(kstrtoll) UXI(kstrtoul)
UXI(mod_load) UXI(netpanel_wifi_signal) UXI(power_stopping)
UXI(proc_fd_install) UXI(proc_fd_ref) UXI(proc_fd_unref)
UXI(recovery_again) UXI(recovery_begin) UXI(recovery_pid) UXI(recovery_poll) UXI(recovery_safe) UXI(recovery_shown)
UXI(recovery_stage) UXI(recovery_wanted) UXI(recovery_worked) UXI(rescue_in_use) UXI(rescue_input) UXI(rescue_message)
UXI(rescue_redraw) UXI(rescue_show) UXI(rescue_shown) UXI(rescue_tick) UXI(sound_muted) UXI(sound_play_event)
UXI(sound_ready) UXI(sound_set_mute) UXI(sound_set_volume) UXI(sound_volume) UXI(strlcat) UXI(strncasecmp)
UXI(svc_add) UXI(svc_tab) UXI(task_go_cpu0)
UXI(vga_driver_in_module) UXI(vga_hw_cursor)
/* weak: core functions a parallel branch adds (they are 0, so unresolved, until it is merged) */
#define UXW(s) extern char s __attribute__((weak));
UXW(vfs_symlink) UXW(vfs_utime)                   /* symlink(at), utimensat */
#undef UXW
#undef UXI

#define UXE(s) { #s, (const void *)&s },
const struct kexport kexports_ux[] = {
    UXE(ahci_cmds) UXE(ahci_sleep_us) UXE(ahci_spin_us) UXE(ahci_wait_us) UXE(clock_time_ms)
    UXE(clock_tsc_params) UXE(fpu_area_size) UXE(fpu_copy) UXE(fpu_init_thread) UXE(fpu_sanitize)
    UXE(fpu_save_here) UXE(kloop_busy_text) UXE(kloop_top_text)
    UXE(lptest_syscall)
    UXE(mem_total_mb) UXE(mm_discard) UXE(mm_find_free) UXE(mm_fork) UXE(mm_insert_pages)
    UXE(mm_map) UXE(mm_map_file) UXE(mm_new) UXE(mm_protect) UXE(mm_put) UXE(mm_reserve) UXE(mm_unmap)
    UXE(mm_vma) UXE(mod_live_reason) UXE(p_abspath) UXE(p_chdir) UXE(p_close)
    UXE(p_dup) UXE(p_dup2) UXE(percpu) UXE(p_fstat) UXE(p_getcwd) UXE(p_getpgrp) UXE(p_lseek) UXE(pm_frame)
    UXE(pm_get) UXE(p_pipe) UXE(p_read) UXE(proc_alloc_pid) UXE(proc_count) UXE(proc_cur)
    UXE(proc_discard) UXE(proc_exec_kind) UXE(proc_exec_reset) UXE(proc_fd_dupfrom) UXE(proc_fd_get)
    UXE(proc_fd_getcloexec) UXE(proc_fd_getflags) UXE(proc_fd_kind) UXE(proc_fd_kobj) UXE(proc_fd_new_obj)
    UXE(proc_fd_ops) UXE(proc_fd_path) UXE(proc_fd_pipe_avail) UXE(proc_fd_poll) UXE(proc_fd_setflags)
    UXE(proc_fd_slow) UXE(proc_finish_status) UXE(proc_fork_new) UXE(proc_kill) UXE(proc_name)
    UXE(proc_pfile_put) UXE(proc_pfile_vfs) UXE(proc_pid) UXE(proc_ppid) UXE(proc_set_ux)
    UXE(proc_signal) UXE(proc_signame) UXE(proc_sigpend_ptr) UXE(proc_start_task) UXE(proc_ux)
    UXE(proc_ux_signal) UXE(p_setpgid) UXE(p_setsid) UXE(p_sleep_ms) UXE(p_stat) UXE(pte_walk) UXE(p_umask)
    UXE(p_write) UXE(sched_ap_count) UXE(sched_cpu_stats) UXE(sched_enqueue) UXE(sched_kick)
    UXE(sched_loop_stats) UXE(sched_to_cpu0) UXE(smp_cpus) UXE(swap_totals) UXE(task_bkl_text)
    UXE(task_cpu_self_us) UXE(task_io_text) UXE(task_set_movable) UXE(task_set_user) UXE(tlb_shootdown)
    UXE(ustr_in) UXE(uxc_register) UXE(uxc_task_exit) UXE(uxc_unregister) UXE(ux_cur)

    UXE(ux_should_stop)
    UXE(ux_thread_loop) UXE(ux_thread_task)
    UXE(uzero) UXE(vfs_fstat) UXE(vfs_fsync) UXE(vfs_ftruncate) UXE(vfs_mkdir) UXE(vfs_pwrite)
    UXE(vfs_readlink) UXE(vfs_truncate) UXE(vm_fault) UXE(vm_user_pa) UXE(vm_vfile_clean) UXE(vm_vfile_fill)
    UXE(vm_vfile_trim) UXE(wl_stats_text) UXE(wm_idle_us)
    UXE(clock_set_time)                     /* clock_settime, settimeofday */
    /* ux_sock.c, ux_event.c, ux_memfd.c moved into linux.ko */
    UXE(ktimer_cancel) UXE(net_accept) UXE(net_bind) UXE(net_close) UXE(net_connect) UXE(net_icmp_send)
    UXE(net_icmp_tap) UXE(net_listen) UXE(net_recv)
    UXE(net_recvfrom) UXE(net_send) UXE(net_sendto) UXE(net_shutdown) UXE(net_sock_info) UXE(net_sock_poll)
    UXE(net_socket) UXE(pm_alloc_contig) UXE(proc_fd_obj) UXE(proc_pfile_get) UXE(proc_pfile_install)
    UXE(proc_pfile_kind) UXE(proc_pfile_kobj) UXE(proc_pfile_ops) UXE(proc_pfile_poll)
    UXE(proc_pfile_seq) UXE(proc_pfile_slow) UXE(vm_file_truncated)
    UXE(net_if_admin) UXE(net_if_dhcp) UXE(net_if_set_static) UXE(net_if_up) UXE(net_sock_list)
                         /* reboot(2) */
    /* the network module (net.ko, net_mod.c) */
    UXE(blk_count) UXE(blk_get) UXE(clock_netd_set) UXE(clock_ntp_adjust)
    UXE(klog_end) UXE(klog_read) UXE(mod_call) UXE(mod_find) UXE(net_ops_register)
    UXE(net_ops_unregister) UXE(proc_exit_status) UXE(proc_reap) UXE(proc_spawn_io)
    UXE(strcasecmp) UXE(update_net_back) UXE(vfs_synth_lookup)
    /* the installer (install.ko, install_mod.c) */
    UXE(blk_adopt_boot_disk) UXE(blk_install_target) UXE(install_active)
    UXE(install_ops_set) UXE(intro_status_detail) UXE(irq_pending)
    UXE(vfs_switch_root) UXE(__core_ro_end) UXE(__image_end)
    UXE(__kernel_start)
    /* writing updates (update.ko, update_mod.c) */
    UXE(crashrec_prev) UXE(devwm_wl_clients) UXE(dmesg_read) UXE(dvci_block) UXE(handover_record)
    UXE(kalloc_big_aligned) UXE(kdisp_in_recovery) UXE(kfwcfg_read)
    UXE(livepatch_set_base) UXE(mod_quiesce_all) UXE(mod_sets_confirmed) UXE(power_reboot)
    UXE(proc_alive) UXE(recovery_asked) UXE(session_end_all) UXE(session_launch) UXE(session_pending)
    UXE(session_prepare_all) UXE(session_record) UXE(smp_lapic_base) UXE(ui_app_launch) UXE(upd_ops_register)
    UXE(upd_started) UXE(update_progress_view) UXE(vga_dispi_mode)
    UXE(vfs_symlink) UXE(vfs_utime)         /* weak above */
    UXE(devhook_set) UXE(fanguard_restore) UXE(intro_shutdown_end) UXE(intro_shutdown_level)
    UXE(intro_shutdown_show) UXE(mem_top) UXE(mm_by_id) UXE(net_arm_wol) UXE(pm_alloc_row)
    UXE(proc_list) UXE(sound_start_shutdown) UXE(thermal_fake) UXE(thermal_last_mc)
    UXE(ux_first) UXE(vfs_bmap) UXE(vfs_freeze_all) UXE(vfs_prealloc) UXE(vfs_thaw_all) UXE(vm_cache_pages)
    UXE(vm_drop_file) UXE(vm_foreground) UXE(vm_mem_summary) UXE(vm_mm_prot) UXE(vm_pool_low) UXE(vm_pte_bits)
    UXE(vm_set_foreground) UXE(vm_set_owner)
    UXE(svc_add) UXE(svc_kill)              /* acpi.ko, sound.ko: the table of ring-3 daemons (deskhook.c) */
    UXE(power_off)
    /* the boot image's modules (bootmods.h) */
    UXE(crashrec_st) UXE(panic_ops_register)                                     /* panic.ko */
    UXE(intro_ops_register)                                                      /* intro.ko */
    UXE(blk_fault_take) UXE(blk_note_trouble) UXE(debug_heartbeat) UXE(task_main_disk_halt) /* ata.ko, ahci.ko */
    UXE(task_main_waited)
    UXE(ramfs_add_backed_mode) UXE(ramfs_mount)            /* mediafs.ko */
    UXE(devwm_live) UXE(font_glyph) UXE(font_mono) UXE(kcursor_after_present) /* rescue.ko */
    UXE(kdisp_desktop_restart) UXE(kdisp_rescue_done)
    UXE(proc_spawn_on_tty) UXE(rescue_ops_register) UXE(tty_input) UXE(tty_master_read)
    UXE(tty_path) UXE(tty_pty_open) UXE(tty_set_winsize) UXE(vga_backbuf_rw) UXE(vga_mix) UXE(vga_present_begin)
    UXE(vga_present_end)
    /* the desktop's links (desktop.ko), the daemons and /proc/devctl (now linux.ko) */
    UXE(clock_choose_timezone) UXE(clock_fmt_time) UXE(clock_timegm) UXE(clock_hour12) UXE(clock_set_hour12) UXE(clock_timezone)
    UXE(debug_desktop_up) UXE(desk_app_name) UXE(desk_gate) UXE(desk_live)
    UXE(desk_open_path) UXE(desk_ops_register) UXE(desk_rescue_live) UXE(desk_stand_in)
    UXE(dmesg_clear) UXE(input_next) UXE(input_set_bounds) UXE(input_set_layout)
    UXE(input_set_pointer) UXE(input_set_repeat) UXE(intro_finish) UXE(intro_progress) UXE(klog_set_console_level)
    UXE(kstrtoll) UXE(kstrtoul) UXE(mod_load) UXE(netpanel_wifi_signal)
    UXE(power_stopping) UXE(proc_fd_install) UXE(proc_fd_ref) UXE(proc_fd_unref)
    UXE(recovery_again) UXE(recovery_begin) UXE(recovery_pid)
    UXE(recovery_poll) UXE(recovery_safe) UXE(recovery_shown) UXE(recovery_stage) UXE(recovery_wanted)
    UXE(recovery_worked) UXE(rescue_in_use) UXE(rescue_input) UXE(rescue_message) UXE(rescue_redraw) UXE(rescue_show)
    UXE(rescue_shown) UXE(rescue_tick) UXE(sound_muted) UXE(sound_play_event) UXE(sound_ready) UXE(sound_set_mute)
    UXE(sound_set_volume) UXE(sound_volume) UXE(strlcat) UXE(strncasecmp) UXE(svc_tab) UXE(task_go_cpu0)
    UXE(vga_driver_in_module) UXE(vga_hw_cursor)
};
const int kexports_ux_count = (int)(sizeof kexports_ux / sizeof kexports_ux[0]);
