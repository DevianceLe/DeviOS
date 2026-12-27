# DeviOS, the parts inside the browser edition: the kernel's core with its boot add-ons, the add-ons on the page's disk,
# the desktop and its programs.  Needs gcc, binutils, nasm and Python 3 on x86-64 Linux.
#
#   make            build/image/kernel.bin and rdisk.bin
#   make page       ../docs/index.html with them (../image/ is replaced too)
#   make page WAD=/path/doom1.wad     and ../docs/doom.bin, after `make -C ../doom`
#
# The rules below are the ones DeviOS's own build runs for these parts, flag for flag.

CC = gcc
NASM = nasm
K = -m64 -ffreestanding -nostdlib -fno-stack-protector -fno-pic -mcmodel=small -mno-red-zone -mgeneral-regs-only -fno-omit-frame-pointer -fno-asynchronous-unwind-tables -ffunction-sections -fdata-sections -DPUBLIC_EDITION
P = -m64 -ffreestanding -nostdlib -fno-stack-protector -fno-pic -mcmodel=small -mno-red-zone -mgeneral-regs-only -fno-omit-frame-pointer -fno-asynchronous-unwind-tables -fno-builtin -O2 -fno-tree-loop-distribute-patterns -DCC_HAVE_OPT -DRT_ABI_LINUX -DPUBLIC_EDITION
HDRS = $(wildcard kernel/*.h kernel/addons/*/*.h lib/*/*.h user/*/*.h compiler/*.h) kernel/kabi.h

all: build/image/rdisk.bin

# ------------------------------------------------------------------ the kernel: its core, in groups of the same flags
CORE0 = blk bundle clock crashrec crypto_sha256 debug deskhook devfs devhook fanguard handover input install irq kexports kexports_ux klib ksyms lphook modtrust module nethook panic part pci ptext ramfs recovery rescuehook rngdev task textscr trywd tty updhook uxcore vfs vga
$(CORE0:%=kernel/%.o): kernel/%.o: kernel/%.c $(HDRS)
	cd kernel && $(CC) $(K) -Os -fno-tree-loop-distribute-patterns -c $*.c -o $*.o
CORE1 = heap rng kern mem smp
$(CORE1:%=kernel/%.o): kernel/%.o: kernel/%.c $(HDRS)
	cd kernel && $(CC) $(K) -Os -fno-tree-loop-distribute-patterns -fno-ipa-reference -fno-ipa-modref -c $*.c -o $*.o
CORE2 = asn1 crypto_ec crypto_hash
$(CORE2:%=kernel/%.o): kernel/%.o: kernel/%.c $(HDRS)
	cd kernel && $(CC) $(K) -Os -fno-tree-loop-distribute-patterns -DCRYPTO_CORE -c $*.c -o $*.o
CORE3 = crypto_bn intro
$(CORE3:%=kernel/%.o): kernel/%.o: kernel/%.c $(HDRS)
	cd kernel && $(CC) $(K) -Os -fno-tree-loop-distribute-patterns -O2 -c $*.c -o $*.o
CORE4 = proc uentry
$(CORE4:%=kernel/%.o): kernel/%.o: kernel/%.c $(HDRS)
	cd kernel && $(CC) $(K) -Os -fno-tree-loop-distribute-patterns -Oz -fno-ipa-reference -fno-ipa-modref -c $*.c -o $*.o
CORE5 = crypto_chacha
$(CORE5:%=kernel/%.o): kernel/%.o: kernel/%.c $(HDRS)
	cd kernel && $(CC) $(K) -Os -fno-tree-loop-distribute-patterns -O2 -DCRYPTO_CORE -c $*.c -o $*.o
CORE6 = kexports_add
$(CORE6:%=kernel/%.o): kernel/%.o: kernel/%.c $(HDRS)
	cd kernel && $(CC) $(K) -Os -fno-tree-loop-distribute-patterns -DLPTEST_V=1 -c $*.c -o $*.o
CORE7 = lptest
$(CORE7:%=kernel/%.o): kernel/%.o: kernel/%.c $(HDRS)
	cd kernel && $(CC) $(K) -Os -fno-tree-loop-distribute-patterns -O0 -DLPTEST_V=1 -c $*.c -o $*.o
CORE8 = vm
$(CORE8:%=kernel/%.o): kernel/%.o: kernel/%.c $(HDRS)
	cd kernel && $(CC) $(K) -Os -fno-tree-loop-distribute-patterns -Oz -fomit-frame-pointer -fno-ipa-reference -fno-ipa-modref -c $*.c -o $*.o
CORE9 = font_data
$(CORE9:%=kernel/%.o): kernel/%.o: kernel/%.c $(HDRS)
	cd kernel && $(CC) $(K) -c $*.c -o $*.o
kernel/pm.o: kernel/pm.asm
	cd kernel && $(NASM) -f elf64 pm.asm -o pm.o
# the add-ons: one source each, which includes the rest of its add-on; the first ones go into the boot image, M their flags
M = -Os -fno-tree-loop-distribute-patterns -I. -DMODULE
kernel/mod/panic.ko: kernel/addons/boot/panic_mod.c $(wildcard kernel/addons/*/*.c) $(HDRS)
	@mkdir -p kernel/mod
	cd kernel && $(CC) $(K) $(M) -c addons/boot/panic_mod.c -o mod/panic.ko
kernel/mod/ata.ko: kernel/addons/disk/ata.c $(wildcard kernel/addons/*/*.c) $(HDRS)
	@mkdir -p kernel/mod
	cd kernel && $(CC) $(K) $(M) -c addons/disk/ata.c -o mod/ata.ko
kernel/mod/ps2.ko: kernel/addons/boot/ps2.c $(wildcard kernel/addons/*/*.c) $(HDRS)
	@mkdir -p kernel/mod
	cd kernel && $(CC) $(K) $(M) -c addons/boot/ps2.c -o mod/ps2.ko
kernel/mod/mediafs.ko: kernel/addons/disk/mediafs.c $(wildcard kernel/addons/*/*.c) $(HDRS)
	@mkdir -p kernel/mod
	cd kernel && $(CC) $(K) $(M) -c addons/disk/mediafs.c -o mod/mediafs.ko
kernel/mod/rescue.ko: kernel/addons/boot/rescue.c $(wildcard kernel/addons/*/*.c) $(HDRS)
	@mkdir -p kernel/mod
	cd kernel && $(CC) $(K) $(M) -c addons/boot/rescue.c -o mod/rescue.ko
kernel/mod/intro.ko: kernel/addons/boot/intro_mod.c $(wildcard kernel/addons/*/*.c) $(HDRS)
	@mkdir -p kernel/mod
	cd kernel && $(CC) $(K) $(M) -c addons/boot/intro_mod.c -o mod/intro.ko
kernel/mod/linux.ko: kernel/addons/linux/linux_mod.c $(wildcard kernel/addons/*/*.c) $(HDRS)
	@mkdir -p kernel/mod
	cd kernel && $(CC) $(K) $(M) -c addons/linux/linux_mod.c -o mod/linux.ko
kernel/mod/net.ko: kernel/addons/net/net_mod.c $(wildcard kernel/addons/*/*.c) $(HDRS)
	@mkdir -p kernel/mod
	cd kernel && $(CC) $(K) $(M) -c addons/net/net_mod.c -o mod/net.ko
kernel/mod/e1000.ko: kernel/addons/net/e1000.c $(wildcard kernel/addons/*/*.c) $(HDRS)
	@mkdir -p kernel/mod
	cd kernel && $(CC) $(K) $(M) -c addons/net/e1000.c -o mod/e1000.ko
kernel/mod/desktop.ko: kernel/addons/desk/desk_mod.c $(wildcard kernel/addons/*/*.c) $(HDRS)
	@mkdir -p kernel/mod
	cd kernel && $(CC) $(K) $(M) -c addons/desk/desk_mod.c -o mod/desktop.ko
kernel/mod/acpi.ko: kernel/addons/power/acpi_mod.c $(wildcard kernel/addons/*/*.c) $(HDRS)
	@mkdir -p kernel/mod
	cd kernel && $(CC) $(K) $(M) -c addons/power/acpi_mod.c -o mod/acpi.ko
# the hash of everything an add-on may use: an add-on only loads into the core it was built for
kernel/kabi.h: kernel/kexports.c $(filter-out kernel/kabi.h,$(wildcard kernel/*.h)) tools/kabi.py tools/kabi_host.c kernel/kabi_canon.c
	python3 tools/kabi.py kernel/kexports.c kernel/kabi.h
kernel/mod/outputs.txt: kernel/mod/linux.ko kernel/mod/net.ko kernel/mod/e1000.ko kernel/mod/desktop.ko kernel/mod/acpi.ko kernel/kabi.h
	python3 tools/kabi.py --outputs kernel/kabi.h $(filter %.ko,$^) > $@
kernel/mod/panic.ko: kernel/panic_art.c
kernel/panic_art.c: tools/art/panic.png tools/art/mkpanicart.py
	python3 tools/art/mkpanicart.py tools/art/panic.png $@
kernel/ksyms.bin:
	python3 tools/mksyms.py --placeholder $@
kernel/bootmods.o: kernel/bootmods.asm kernel/mod/panic.ko kernel/mod/ata.ko kernel/mod/ps2.ko kernel/mod/mediafs.ko kernel/mod/rescue.ko kernel/mod/intro.ko kernel/ksyms.bin
	cd kernel && $(NASM) -f elf64 bootmods.asm -o bootmods.o
# linked twice: the second time with the table of all symbols, for readable crash reports
KOBJS = pm.o kern.o mem.o vga.o smp.o font_data.o bootmods.o asn1.o blk.o bundle.o clock.o crashrec.o crypto_bn.o crypto_chacha.o crypto_ec.o crypto_hash.o crypto_sha256.o debug.o deskhook.o devfs.o devhook.o fanguard.o handover.o heap.o input.o install.o intro.o irq.o kexports.o kexports_add.o kexports_ux.o klib.o ksyms.o lphook.o lptest.o modtrust.o module.o nethook.o panic.o part.o pci.o proc.o ptext.o ramfs.o recovery.o rescuehook.o rng.o rngdev.o task.o textscr.o trywd.o tty.o uentry.o updhook.o uxcore.o vfs.o vm.o
kernel/kernel.bin: $(addprefix kernel/,$(KOBJS)) kernel/linker.ld
	cd kernel && ld -m elf_x86_64 -T linker.ld $(KOBJS) -o kernel.elf
	python3 tools/mksyms.py --postlink --kdir kernel --ld ld --asm "$(NASM)" --objs "$(KOBJS)"
	cd kernel && objcopy -O binary kernel.elf kernel.bin

# ---------------------------------------------------------------- the programs
# $(call compile,FOLDER,SOURCES,FLAGS): build/FOLDER/<name>.o from each source
define COMPILE_RULE
build/$(1)/$(notdir $(2)).o: $(2).c $$(HDRS)
	@mkdir -p build/$(1)
	$$(CC) $$(P) $(3) -c $$< -o $$@
endef
compile = $(foreach s,$(2),$(eval $(call COMPILE_RULE,$(1),$(s),$(3))))
$(call compile,comp,user/comp/comp_main user/comp/comp_sys user/comp/comp_shell user/comp/comp_gxa user/comp/lock user/comp/comp_sess user/comp/comp_ptr user/comp/wm user/comp/wm_stats user/comp/wl_server user/comp/wl_keymap user/comp/comp_wallgen user/login/accounts user/login/simple user/login/login_auth kernel/crypto_sha256 lib/ui/ui_gfx lib/ui/ui_widgets lib/ui/ui_menu lib/ui/ui_dialog kernel/ui_app kernel/font_data lib/ui/font_pack lib/ui/image lib/ui/img_png lib/ui/img_bmp lib/ui/img_jpeg lib/ui/img_gif lib/ui/inflate kernel/klib kernel/clock user/libdvui/ui_ring3 user/libdvsys/dvsys_linux user/libdvsys/dvsys_heap user/libdvsys/dvsys_kapi,-DUI_BACKEND_WAYLAND -DDV_COMPOSITOR -Ikernel -Iuser/include -Iuser/comp)
$(call compile,session,user/session/dv_session user/login/accounts user/login/simple kernel/klib user/libdvsys/dvsys_linux user/libdvsys/dvsys_heap user/libdvsys/dvsys_kapi,-Ikernel -Iuser/include)
$(call compile,shell,user/shell/dv_shell user/shell/sh_taskbar user/shell/sh_desktop user/shell/sh_wm user/shell/sh_quick user/shell/sh_vol user/shell/sh_home user/shell/sh_icons user/shell/sh_arrive user/login/accounts user/login/simple user/login/login_ask user/login/login_pic lib/ui/ui_gfx lib/ui/ui_widgets lib/ui/ui_menu lib/ui/ui_dialog kernel/ui_app kernel/font_data lib/ui/font_pack lib/ui/image lib/ui/img_png lib/ui/img_bmp lib/ui/img_jpeg lib/ui/img_gif lib/ui/inflate kernel/klib kernel/clock user/libdvui/ui_ring3 user/libdvsys/dvsys_linux user/libdvsys/dvsys_heap user/libdvsys/dvsys_kapi,-DUI_BACKEND_WAYLAND -Ikernel -Iuser/include -Iuser/shell)
$(call compile,term/win,user/term/term user/term/term_vt user/term/shells,-DUI_BACKEND_WAYLAND -Ikernel -Iuser/include)
$(call compile,dvui,lib/ui/ui_gfx lib/ui/ui_widgets lib/ui/ui_menu lib/ui/ui_dialog kernel/ui_app kernel/font_data lib/ui/font_pack lib/ui/image lib/ui/img_png lib/ui/img_bmp lib/ui/img_jpeg lib/ui/img_gif lib/ui/inflate kernel/klib kernel/clock user/libdvui/ui_backend_wl user/libdvui/ui_clip user/libdvui/ui_ring3 user/libdvwl/dvwl user/libdvwl/dvwl_protocols user/libdvsys/dvsys_linux user/libdvsys/dvsys_heap user/libdvsys/dvsys_kapi user/files/tracker user/files/fcopy user/editor/editor user/about/apps,-DUI_BACKEND_WAYLAND -DUI_CLIP_SHARED -Ikernel -Iuser/include)
$(call compile,term,user/term/dvsh user/term/pshim user/term/cmdutil user/term/sh_parse user/term/sh_expand user/term/sh_exec user/term/sh_builtin user/term/sh_edit user/term/cmd_file user/term/cmd_text user/term/cmd_sys user/term/regex user/libdvsys/dvsys_linux user/libdvsys/dvsys_heap user/libdvsys/dvsys_kapi,-Ikernel -Iuser/include -Iuser/term)
$(call compile,term,kernel/klib kernel/clock kernel/crypto_sha256,-Ikernel -Iuser/include -Iuser/term -DUI_BACKEND_WAYLAND)
$(call compile,browser,user/browser/dv_browser user/browser/browser_page user/browser/html user/browser/css user/browser/layout user/browser/layout_paint lib/ui/ui_gfx lib/ui/ui_widgets lib/ui/ui_menu lib/ui/ui_dialog kernel/ui_app kernel/font_data lib/ui/font_pack lib/ui/image lib/ui/img_png lib/ui/img_bmp lib/ui/img_jpeg lib/ui/img_gif lib/ui/inflate kernel/klib kernel/clock lib/net/browser_util lib/net/url lib/net/http lib/net/tls lib/net/crypto_sha1 kernel/crypto_sha256 lib/net/crypto_sha512 kernel/crypto_hash lib/net/crypto_aes lib/net/crypto_gcm kernel/crypto_chacha lib/net/crypto_x25519 kernel/crypto_bn lib/net/crypto_rsa kernel/crypto_ec kernel/asn1 lib/net/x509 kernel/rng user/libdvui/ui_backend_wl user/libdvui/ui_clip user/libdvui/ui_ring3 user/libdvwl/dvwl user/libdvwl/dvwl_protocols user/libdvsys/dvsys_linux user/libdvsys/dvsys_heap user/libdvsys/dvsys_kapi user/libdvsys/dvsys_net,-DUI_BACKEND_WAYLAND -DUI_CLIP_SHARED -DDV_RING3 -Ikernel -Iuser/include)
$(call compile,netd,user/netd/dv_netd user/netd/net_dhcp user/netd/net_dns kernel/klib kernel/clock user/libdvsys/dvsys_linux user/libdvsys/dvsys_heap user/netd/netd_sys,-DUI_BACKEND_WAYLAND -DDV_RING3 -Ikernel -Iuser/include -Iuser/netd -Iuser/wifi)
$(call compile,net,user/net/dvnet kernel/klib kernel/clock user/libdvsys/dvsys_linux user/libdvsys/dvsys_heap user/libdvsys/dvsys_kapi,-DUI_BACKEND_WAYLAND -Ikernel -Iuser/include)
$(call compile,bootcheck,user/bootcheck/bootcheck compiler/runtime,-Icompiler)
$(call compile,sys/sh,user/sys/sh/sh,)
$(call compile,sys,user/sys/addon user/sys/bootinstall user/sys/disks user/sys/irqstat user/sys/ksym user/sys/livepatch user/sys/look user/sys/lspci user/sys/main user/sys/mem user/sys/modules user/sys/netmount user/sys/power user/sys/slots user/sys/storage user/sys/sys_lib,-Ikernel -Iuser/include -Iuser/sys -Iuser/install -DMKFS_RING3)
$(call compile,sys/lib,kernel/klib kernel/mkfs_ext4 user/install/beside user/install/fatadd user/libdvsys/dvsys_linux user/libdvsys/dvsys_heap user/libdvsys/dvsys_kapi,-Ikernel -Iuser/include -Iuser/sys -Iuser/install -DMKFS_RING3)
build/apps/dv-compositor: build/comp/comp_main.o build/comp/comp_sys.o build/comp/comp_shell.o build/comp/comp_gxa.o build/comp/lock.o build/comp/comp_sess.o build/comp/comp_ptr.o build/comp/wm.o build/comp/wm_stats.o build/comp/wl_server.o build/comp/wl_keymap.o build/comp/comp_wallgen.o build/comp/accounts.o build/comp/simple.o build/comp/login_auth.o build/comp/crypto_sha256.o build/comp/ui_gfx.o build/comp/ui_widgets.o build/comp/ui_menu.o build/comp/ui_dialog.o build/comp/ui_app.o build/comp/font_data.o build/comp/font_pack.o build/comp/image.o build/comp/img_png.o build/comp/img_bmp.o build/comp/img_jpeg.o build/comp/img_gif.o build/comp/inflate.o build/comp/klib.o build/comp/clock.o build/comp/ui_ring3.o build/comp/dvsys_linux.o build/comp/dvsys_heap.o build/comp/dvsys_kapi.o
	@mkdir -p build/apps
	ld -static -e _start $^ -o $@
build/apps/dv-session: build/session/dv_session.o build/session/accounts.o build/session/simple.o build/session/klib.o build/session/dvsys_linux.o build/session/dvsys_heap.o build/session/dvsys_kapi.o
	@mkdir -p build/apps
	ld -static -e _start $^ -o $@
build/apps/dv-shell: build/shell/dv_shell.o build/shell/sh_taskbar.o build/shell/sh_desktop.o build/shell/sh_wm.o build/shell/sh_quick.o build/shell/sh_vol.o build/shell/sh_home.o build/shell/sh_icons.o build/shell/sh_arrive.o build/shell/accounts.o build/shell/simple.o build/shell/login_ask.o build/shell/login_pic.o build/shell/ui_gfx.o build/shell/ui_widgets.o build/shell/ui_menu.o build/shell/ui_dialog.o build/shell/ui_app.o build/shell/font_data.o build/shell/font_pack.o build/shell/image.o build/shell/img_png.o build/shell/img_bmp.o build/shell/img_jpeg.o build/shell/img_gif.o build/shell/inflate.o build/shell/klib.o build/shell/clock.o build/shell/ui_ring3.o build/shell/dvsys_linux.o build/shell/dvsys_heap.o build/shell/dvsys_kapi.o
	@mkdir -p build/apps
	ld -static -e _start $^ -o $@
build/apps/dv-term: build/term/win/term.o build/term/win/term_vt.o build/term/win/shells.o build/dvui/ui_gfx.o build/dvui/ui_widgets.o build/dvui/ui_menu.o build/dvui/ui_dialog.o build/dvui/ui_app.o build/dvui/font_data.o build/dvui/font_pack.o build/dvui/image.o build/dvui/img_png.o build/dvui/img_bmp.o build/dvui/img_jpeg.o build/dvui/img_gif.o build/dvui/inflate.o build/dvui/klib.o build/dvui/clock.o build/dvui/ui_backend_wl.o build/dvui/ui_clip.o build/dvui/ui_ring3.o build/dvui/dvwl.o build/dvui/dvwl_protocols.o build/dvui/dvsys_linux.o build/dvui/dvsys_heap.o build/dvui/dvsys_kapi.o
	@mkdir -p build/apps
	ld -static -e _start $^ -o $@
build/apps/dvsh: build/term/dvsh.o build/term/pshim.o build/term/cmdutil.o build/term/sh_parse.o build/term/sh_expand.o build/term/sh_exec.o build/term/sh_builtin.o build/term/sh_edit.o build/term/cmd_file.o build/term/cmd_text.o build/term/cmd_sys.o build/term/regex.o build/term/klib.o build/term/clock.o build/term/crypto_sha256.o build/term/dvsys_linux.o build/term/dvsys_heap.o build/term/dvsys_kapi.o
	@mkdir -p build/apps
	ld -static -e _start $^ -o $@
build/apps/dv-files: build/dvui/tracker.o build/dvui/fcopy.o build/dvui/ui_gfx.o build/dvui/ui_widgets.o build/dvui/ui_menu.o build/dvui/ui_dialog.o build/dvui/ui_app.o build/dvui/font_data.o build/dvui/font_pack.o build/dvui/image.o build/dvui/img_png.o build/dvui/img_bmp.o build/dvui/img_jpeg.o build/dvui/img_gif.o build/dvui/inflate.o build/dvui/klib.o build/dvui/clock.o build/dvui/ui_backend_wl.o build/dvui/ui_clip.o build/dvui/ui_ring3.o build/dvui/dvwl.o build/dvui/dvwl_protocols.o build/dvui/dvsys_linux.o build/dvui/dvsys_heap.o build/dvui/dvsys_kapi.o
	@mkdir -p build/apps
	ld -static -e _start $^ -o $@
build/apps/dv-editor: build/dvui/editor.o build/dvui/ui_gfx.o build/dvui/ui_widgets.o build/dvui/ui_menu.o build/dvui/ui_dialog.o build/dvui/ui_app.o build/dvui/font_data.o build/dvui/font_pack.o build/dvui/image.o build/dvui/img_png.o build/dvui/img_bmp.o build/dvui/img_jpeg.o build/dvui/img_gif.o build/dvui/inflate.o build/dvui/klib.o build/dvui/clock.o build/dvui/ui_backend_wl.o build/dvui/ui_clip.o build/dvui/ui_ring3.o build/dvui/dvwl.o build/dvui/dvwl_protocols.o build/dvui/dvsys_linux.o build/dvui/dvsys_heap.o build/dvui/dvsys_kapi.o
	@mkdir -p build/apps
	ld -static -e _start $^ -o $@
build/apps/dv-about: build/dvui/apps.o build/dvui/ui_gfx.o build/dvui/ui_widgets.o build/dvui/ui_menu.o build/dvui/ui_dialog.o build/dvui/ui_app.o build/dvui/font_data.o build/dvui/font_pack.o build/dvui/image.o build/dvui/img_png.o build/dvui/img_bmp.o build/dvui/img_jpeg.o build/dvui/img_gif.o build/dvui/inflate.o build/dvui/klib.o build/dvui/clock.o build/dvui/ui_backend_wl.o build/dvui/ui_clip.o build/dvui/ui_ring3.o build/dvui/dvwl.o build/dvui/dvwl_protocols.o build/dvui/dvsys_linux.o build/dvui/dvsys_heap.o build/dvui/dvsys_kapi.o
	@mkdir -p build/apps
	ld -static -e _start $^ -o $@
build/apps/dv-browser: build/browser/dv_browser.o build/browser/browser_page.o build/browser/html.o build/browser/css.o build/browser/layout.o build/browser/layout_paint.o build/browser/ui_gfx.o build/browser/ui_widgets.o build/browser/ui_menu.o build/browser/ui_dialog.o build/browser/ui_app.o build/browser/font_data.o build/browser/font_pack.o build/browser/image.o build/browser/img_png.o build/browser/img_bmp.o build/browser/img_jpeg.o build/browser/img_gif.o build/browser/inflate.o build/browser/klib.o build/browser/clock.o build/browser/browser_util.o build/browser/url.o build/browser/http.o build/browser/tls.o build/browser/crypto_sha1.o build/browser/crypto_sha256.o build/browser/crypto_sha512.o build/browser/crypto_hash.o build/browser/crypto_aes.o build/browser/crypto_gcm.o build/browser/crypto_chacha.o build/browser/crypto_x25519.o build/browser/crypto_bn.o build/browser/crypto_rsa.o build/browser/crypto_ec.o build/browser/asn1.o build/browser/x509.o build/browser/rng.o build/browser/ui_backend_wl.o build/browser/ui_clip.o build/browser/ui_ring3.o build/browser/dvwl.o build/browser/dvwl_protocols.o build/browser/dvsys_linux.o build/browser/dvsys_heap.o build/browser/dvsys_kapi.o build/browser/dvsys_net.o
	@mkdir -p build/apps
	ld -static -e _start $^ -o $@
build/apps/dv-netd: build/netd/dv_netd.o build/netd/net_dhcp.o build/netd/net_dns.o build/netd/klib.o build/netd/clock.o build/netd/dvsys_linux.o build/netd/dvsys_heap.o build/netd/netd_sys.o
	@mkdir -p build/apps
	ld -static -e _start $^ -o $@
build/apps/dvnet: build/net/dvnet.o build/net/klib.o build/net/clock.o build/net/dvsys_linux.o build/net/dvsys_heap.o build/net/dvsys_kapi.o
	@mkdir -p build/apps
	ld -static -e _start $^ -o $@
build/apps/bootcheck: build/bootcheck/bootcheck.o build/bootcheck/runtime.o
	@mkdir -p build/apps
	ld -static -e _start $^ -o $@
build/apps/sh: build/sys/sh/sh.o
	@mkdir -p build/apps
	ld -static -e _start $^ -o $@
build/apps/dvsys: build/sys/addon.o build/sys/bootinstall.o build/sys/disks.o build/sys/irqstat.o build/sys/ksym.o build/sys/livepatch.o build/sys/look.o build/sys/lspci.o build/sys/main.o build/sys/mem.o build/sys/modules.o build/sys/netmount.o build/sys/power.o build/sys/slots.o build/sys/storage.o build/sys/sys_lib.o build/sys/lib/klib.o build/sys/lib/mkfs_ext4.o build/sys/lib/beside.o build/sys/lib/fatadd.o build/sys/lib/dvsys_linux.o build/sys/lib/dvsys_heap.o build/sys/lib/dvsys_kapi.o
	@mkdir -p build/apps
	ld -static -e _start $^ -o $@
PROGRAMS = build/apps/dv-compositor build/apps/dv-session build/apps/dv-shell build/apps/dv-term build/apps/dvsh build/apps/dv-files build/apps/dv-editor build/apps/dv-about build/apps/dv-browser build/apps/dv-netd build/apps/dvnet build/apps/bootcheck build/apps/sh build/apps/dvsys

# ---------------------------------------------------------------- programs of your own (manual/programs.md)
# $(eval $(call program,NAME,FLAGS,SOURCES)): build/apps/NAME from SOURCES (without .c, in link order); its name in mkimg.py's APPS
INC = -Ikernel -Iuser/include
WL = -DUI_BACKEND_WAYLAND $(INC)
SYS = user/libdvsys/dvsys_linux user/libdvsys/dvsys_heap user/libdvsys/dvsys_kapi
DRAW = lib/ui/ui_gfx lib/ui/ui_widgets lib/ui/ui_menu lib/ui/ui_dialog kernel/ui_app kernel/font_data lib/ui/font_pack lib/ui/image lib/ui/img_png lib/ui/img_bmp lib/ui/img_jpeg lib/ui/img_gif lib/ui/inflate kernel/klib kernel/clock
WIN = user/libdvui/ui_backend_wl user/libdvui/ui_clip user/libdvui/ui_ring3 user/libdvwl/dvwl user/libdvwl/dvwl_protocols
define program
$(patsubst %,build/obj/$(1)/%.o,$(3)): build/obj/$(1)/%.o: %.c $$(HDRS)
	@mkdir -p $$(@D)
	$$(CC) $$(P) $(2) -c $$< -o $$@
build/apps/$(1): $(patsubst %,build/obj/$(1)/%.o,$(3))
	@mkdir -p build/apps
	ld -static -e _start $$^ -o $$@
PROGRAMS += build/apps/$(1)
endef
# your own programs:

# --------------------------------------------------------------------- the disk
build/image/rdisk.bin: kernel/kernel.bin kernel/mod/outputs.txt $(PROGRAMS) mkimg.py $(shell find data -type f)
	python3 mkimg.py build/image
page: all
	cp build/image/kernel.bin build/image/rdisk.bin ../image/
	python3 ../emulator/pack.py ../image ../docs/index.html
ifdef WAD
	rm -rf build/doom && sh ../doom/files.sh build/doom ../doom/dv-doom $(WAD)
	python3 mkimg.py build/image-doom build/doom
	python3 ../emulator/pack.py --add build/image build/image-doom ../docs/doom.bin
endif
clean:
	rm -rf build kernel/*.o kernel/*.elf kernel/kernel.bin kernel/mod kernel/kabi.h kernel/ksyms.bin kernel/panic_art.c
.PHONY: all page clean
.DELETE_ON_ERROR:
