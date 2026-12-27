# kernel/mk/lead-modules.mk -- the add-ons (kernel/addons/<group>/): one C source each, which includes the others of its
# add-on, compiled with the kernel's flags plus -DMODULE into kernel/mod/<name>.ko; and the ABI hash (kernel/kabi.h,
# tools/kabi.py).  build.dv's `modules` step takes its lists from here.  An add-on's package is pkg/mod-<name>.pkg.
# (This file keeps its old name and place: the release tool, looks for it.  The other fragments are in mk/.)
#
# kernel/mod/outputs.txt lists "<repo path> <disk path>" for each add-on: the disk path is
# /lib/modules/<KABI_HASH>/<name>.ko.
R3_DEPS += kernel/kabi.h
kernel/kabi.h: kernel/kexports.c $(filter-out kernel/kabi.h,$(wildcard kernel/*.h)) tools/kabi.py tools/kabi_host.c kernel/kabi_canon.c
	python3 tools/kabi.py kernel/kexports.c kernel/kabi.h

# LM_SRC_<name>: the source; LM_DEPS_<name>: the files it includes.  Paths from kernel/, where they are compiled.
LM_MODULES := snd-hda e1000 i219 aqc113 rtl81xx amdgpu sensors powerplan ath10k usb-hid usb-storage uvcvideo vfat nvme
LM_SRC_snd-hda := addons/sound/hda.c
LM_DEPS_snd-hda := addons/sound/hda_cap.c
LM_SRC_e1000 := addons/net/e1000.c
LM_SRC_i219 := addons/net/i219.c
LM_DEPS_i219 := addons/net/i219_hw.c
LM_SRC_aqc113 := addons/net/aqc113.c
LM_DEPS_aqc113 := addons/net/aqc113_hw.c
LM_SRC_rtl81xx := addons/net/net_rtl.c
# the Realtek RTL8127A, 10 Gbit/s (the test PC); not the test laptop's card, which stays rtl81xx's
LM_MODULES += rtl8127
LM_SRC_rtl8127 := addons/net/rtl8127.c
LM_DEPS_rtl8127 := addons/net/rtl8127_hw.c
# the Radeon: display, VBIOS and engines, the GFX and compute rings, GPU memory, the Linux DRM interface (/dev/dri)
LM_SRC_amdgpu := addons/gpu/amdgpu.c
LM_DEPS_amdgpu := $(addprefix addons/gpu/,gfxaccel.c gpu.c gpu_atom.c gpu_dcn.c gpu_eng.c gpu_gfx.c gpu_vm.c gpu_hang.c gpu_fake.c gpu_gl.c gpu_drm.c)
# Intel Gen9 graphics: page flips, cursor plane, blitter; /etc/devios/intel.off switches it off
LM_MODULES += intelgfx
LM_SRC_intelgfx := addons/gpu/intelgfx.c
LM_DEPS_intelgfx := $(addprefix addons/gpu/,gfxaccel.c igfx.h igfx_core.c igfx_disp.c igfx_blt.c igfx_fake.c)
LM_SRC_sensors := addons/power/sensors.c
LM_DEPS_sensors := addons/power/sensors_coretemp.c addons/power/sensors_nct.c addons/power/sensors_ite.c
LM_SRC_powerplan := addons/power/powerplan.c
# Wi-Fi (QCA9377)
LM_SRC_ath10k := addons/wifi/ath10k.c
LM_DEPS_ath10k := $(addprefix addons/wifi/,ath10k_fwfile.c wlan_scan.c ath10k_pci.c ath10k_wmi.c ath10k_data.c wlan_sta.c) wifictl.h
LM_SRC_usb-hid := addons/usb/usb_hid.c
LM_SRC_usb-storage := addons/usb/usb_msc.c
# webcams; the Camera app (user/camera) has uvc_parse.c too
LM_SRC_uvcvideo := addons/usb/uvcvideo.c
LM_DEPS_uvcvideo := addons/usb/usb_uvc.c uvc_parse.c addons/usb/uvc_v4l2.c
LM_SRC_vfat := addons/disk/vfat.c
# other computers' SMB2/3 shares, read only (the command netmount)
LM_MODULES += smbfs
LM_SRC_smbfs := addons/net/smbfs.c
LM_DEPS_smbfs := addons/net/smb2.c addons/net/smb2.h
# NVMe drives; nvme_info.c is its command nvmeinfo (with the reading test)
LM_SRC_nvme := addons/disk/nvme.c
LM_DEPS_nvme := addons/disk/nvme_info.c addons/disk/nvme_own.c addons/disk/nvme_img.c imgmap.h
# Windows' NTFS volumes: read; written only where the owner allows it in Settings (ntfs_mod.c says the rules)
LM_MODULES += ntfs
LM_SRC_ntfs := addons/disk/ntfs_mod.c
LM_DEPS_ntfs := $(addprefix addons/disk/,ntfs.c ntfs_write.c ntfs_int.h)

# BOOT_MODULES: what a start needs before the drive can be read.  The core's boot image carries them (mk/kernel.mk,
# kernel/bootmods.asm lists the same names; bootmods.h says when each is loaded); they are not installed in /lib/modules
BOOT_MODULES := xfs ext4 panic ata ahci ps2 mediafs rescue intro
LM_MODULES += xfs ext4 panic ata ahci ps2 mediafs rescue intro
LM_SRC_xfs := addons/disk/xfs_mod.c
LM_DEPS_xfs := $(addprefix addons/disk/,xfs.c xfs_cache.c xfs_alloc.c xfs_write.c) xfs_int.h
LM_SRC_ext4 := addons/disk/ext4_mod.c
LM_DEPS_ext4 := $(addprefix addons/disk/,ext4.c ext4_cache.c ext4_dir.c ext4_alloc.c ext4_write.c) ext4_int.h
LM_SRC_panic := addons/boot/panic_mod.c
LM_DEPS_panic := addons/boot/panicscr.c panic_art.c addons/boot/panic_font.c addons/boot/crashrec_boot.c
LM_SRC_ata := addons/disk/ata.c
LM_SRC_ahci := addons/disk/ahci.c
LM_SRC_ps2 := addons/boot/ps2.c
LM_SRC_mediafs := addons/disk/mediafs.c
LM_SRC_rescue := addons/boot/rescue.c
# the boot intro's look (intro-universe): the core's intro.c plays it (introops.h)
LM_SRC_intro := addons/boot/intro_mod.c
LM_DEPS_intro := addons/boot/universe.c introops.h

# the USB core and the RTL8152 USB network adapter
LM_MODULES += usbcore r8152
LM_SRC_usbcore := addons/usb/usbcore.c
LM_DEPS_usbcore := addons/usb/usb.c addons/usb/xhci.c
LM_SRC_r8152 := addons/net/r8152.c
# USB network adapters that speak CDC-NCM or CDC-ECM; RTL8157, 5 Gbit/s).
LM_MODULES += cdc-ncm
LM_SRC_cdc-ncm := addons/net/cdc_ncm.c
LM_DEPS_cdc-ncm := addons/net/cdc_ncm_fmt.c
# the network: IP, TCP, UDP, sockets, dv-netd's channel, network boot once
LM_MODULES += net
LM_SRC_net := addons/net/net_mod.c
LM_DEPS_net := $(addprefix addons/net/,net_ip.c net_big.c net_sock.c net_if.c net_why.c net_switch.c net_bridge.c netd.c netonce.c)
# the installer's kernel half (/dev/install); only install media load it
LM_MODULES += install
LM_SRC_install := addons/update/install_mod.c
# writing updates (/dev/dvupdate, the boot area, the kernel slots, the core swap): kernel/updmod.h
LM_MODULES += update
LM_SRC_update := addons/update/update_mod.c
LM_DEPS_update := $(addprefix addons/update/,bootslot.c bootonce.c bootarea.c coreswap.c devupd.c) ../apps/keeper/own.h
# the desktop's links (deskmod.h): the screen, the pointer, /dev/wm, /dev/shell, the session, the apps
LM_MODULES += desktop
LM_SRC_desktop := addons/desk/desk_mod.c
LM_DEPS_desktop := ui_app.c update_notes.c $(addprefix addons/desk/,kui.c kcursor.c devfb.c devin.c devwm.c devshell.c session_dev.c sessrelay.c update_progress.c kdisp.c)

# starts the build tool for selfbuild=1 and selfbuild.rebuild= on the command line
LM_MODULES += selfbuild
LM_SRC_selfbuild := addons/update/buildhook.c
# the live patcher (the core's side: kernel/lphook.c)
LM_MODULES += livepatch
LM_SRC_livepatch := addons/update/livepatch.c
# the Linux program layer (package sys-linux): system calls, ELF loading, sockets, epoll, memfd, /proc/net, the seat,
# ALSA's shared pages, fences, the settings channel (devctl.c), the services (svc.c)
LM_MODULES += linux
LM_SRC_linux := addons/linux/linux_mod.c
LM_DEPS_linux := $(addprefix addons/linux/,linux.c ux_bigmap.c ux_trace.c ux_lane.h ux_lane.c linux_fs.c ux_lock.c elf.c ux_event.c ux_memfd.c ux_sock.c net_linux.c net_tun.c dvseat.c ux_pcm.c ux_itimer.c ux_cage.c ux_cage.h ux_fence.c \
                 ux_fence.h devctl.c svc.c) ../user/include/fence.h
# devices and power; module.c's autoload loads them first, devhook.c is the core's side (devhook.h)
LM_MODULES += hwfacts sound swap acpi
LM_SRC_hwfacts := addons/power/hwfacts.c
LM_SRC_sound := addons/sound/sound_mod.c
LM_DEPS_sound := addons/sound/sound.c addons/sound/uchr.c
LM_SRC_swap := addons/disk/swap_mod.c
LM_DEPS_swap := addons/disk/swap.c
LM_SRC_acpi := addons/power/acpi_mod.c
LM_DEPS_acpi := addons/power/power.c addons/power/powerd.c
# virtual machines at the processor's speed: /dev/kvm, Intel VT-x and AMD-V (kernel/addons/kvm/kvm_int.h)
LM_MODULES += kvm
LM_SRC_kvm := addons/kvm/kvm_mod.c
LM_DEPS_kvm := $(addprefix addons/kvm/,kvm_main.c kvm_lapic.c kvm_clock.c kvm_emul.c kvm_vmx.c kvm_svm.c)

LM_KOS := $(addprefix kernel/mod/,$(addsuffix .ko,$(LM_MODULES)))
# -I.: the headers of kernel/ for the files in kernel/addons/GROUP/
LM_CFLAGS := -I. -DMODULE

define LM_MOD_RULE
kernel/mod/$(1).ko: kernel/$(2) $$(addprefix kernel/,$$(LM_DEPS_$(1))) $$(wildcard kernel/*.h kernel/addons/*/*.h) kernel/kabi.h kernel/.kcc $$(KCC_DEP)
	@mkdir -p kernel/mod
	cd kernel && $$(KCC) $$(KCFLAGS) $$(R3_CFLAGS) $$(LM_CFLAGS) -c $(2) -o mod/$(1).ko
endef
$(foreach m,$(LM_MODULES),$(eval $(call LM_MOD_RULE,$(m),$(LM_SRC_$(m)))))

# the owner's drawing for the panic screen (tools/art/panic.png), 1 bit per pixel as runs; its font,
# addons/boot/panic_font.c, is committed (tools/mkpanicfont.py)
kernel/panic_art.c: tools/art/panic.png tools/art/mkpanicart.py
	python3 tools/art/mkpanicart.py tools/art/panic.png $@

# every core symbol these import must be in an export table: a missing one would show at the start only
LM_CHECKED := $(BOOT_MODULES) net install update desktop livepatch linux hwfacts sound swap acpi kvm ntfs
LM_IMPORTS := $(addprefix kernel/mod/,$(addsuffix .imports,$(LM_CHECKED)))
$(LM_IMPORTS): kernel/mod/%.imports: kernel/mod/%.ko kernel/kexports.c kernel/kexports_add.c kernel/kexports_ux.c tools/lkimports.py
	python3 tools/lkimports.py $< $@

kernel/mod/outputs.txt: $(LM_KOS) $(LM_IMPORTS) kernel/kabi.h tools/kabi.py
	python3 tools/kabi.py --outputs kernel/kabi.h $(filter-out $(addprefix kernel/mod/,$(addsuffix .ko,$(BOOT_MODULES))),$(LM_KOS)) > $@

.PHONY: modules
modules: $(LM_KOS) kernel/mod/outputs.txt
