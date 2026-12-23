# DeviOS, the parts inside the browser edition: the kernel, four kernel modules, the desktop and its programs.
# Needs gcc, binutils, nasm and Python 3 on x86-64 Linux.
#
#   make            build/image/kernel.bin and rdisk.bin
#   make page       ../docs/index.html with them (../image/ is replaced too)
#   make page WAD=/path/doom1.wad     and ../docs/doom.bin, after `make -C ../doom`

CC = gcc
BASE = -m64 -ffreestanding -nostdlib -fno-stack-protector -fno-pic -mcmodel=small -mno-red-zone -mgeneral-regs-only \
       -fno-omit-frame-pointer -fno-asynchronous-unwind-tables
O = build/obj

all: build/image/rdisk.bin

# ------------------------------------------------------------------ the kernel
K = $(BASE) -ffunction-sections -fdata-sections
OPT = -Os -fno-tree-loop-distribute-patterns
IPA = -fno-ipa-reference -fno-ipa-modref
FIRST = kern mem kdisp vga ata ps2 fat32 smp font_data rescue kcursor devwm power hwfacts
REST = ahci asn1 blk bootslot buildhook clock coreswap crashrec crypto_bn crypto_chacha crypto_ec crypto_hash crypto_sha1 \
       crypto_sha256 crypto_sha512 debug devctl devfb devfs devin devshell devupd fanguard heap input install intro irq \
       kexports kexports_add kexports_ux klib ksyms ksyms_data kui livepatch lptest mediafs modtrust module nethook panic \
       panic_art panic_font part pci powerd proc ramfs recovery rng rngdev session_dev sessrelay shells sound svc swap task \
       trywd tty uchr uentry ui_app update_notes update_progress uxcore vfs vm
KOBJS = pm.o $(addsuffix .o,$(FIRST)) bootmods.o $(addsuffix .o,$(REST))
FLAGS := $(OPT)
$(patsubst %,kernel/%.o,$(FIRST)): FLAGS :=
kernel/vga.o: FLAGS := -O2 -fno-tree-loop-distribute-patterns
kernel/mem.o kernel/smp.o kernel/heap.o kernel/rng.o: FLAGS := $(OPT) $(IPA)
kernel/proc.o kernel/swap.o kernel/uentry.o kernel/vm.o: FLAGS := $(OPT) -Oz -fomit-frame-pointer $(IPA)
kernel/crypto_bn.o kernel/crypto_chacha.o kernel/intro.o: FLAGS := $(OPT) -O2
kernel/lptest.o: FLAGS := $(OPT) -O0 -DLPTEST_V=1
kernel/kexports_add.o: FLAGS := $(OPT) -DLPTEST_V=1
HDRS = $(wildcard kernel/*.h user/*/*.h compiler/*.h) kernel/kabi.h

kernel/%.o: kernel/%.c $(HDRS)
	cd kernel && $(CC) $(K) $(FLAGS) -c $*.c -o $*.o
kernel/%.o: kernel/%.asm
	cd kernel && nasm -f elf64 $*.asm -o $*.o
kernel/bootmods.o: kernel/mod/xfs.ko
# the hash of everything a module may use: a module only loads into the kernel it was built for
kernel/kabi.h: kernel/kexports.c $(filter-out kernel/kabi.h,$(wildcard kernel/*.h)) tools/kabi_host.c kernel/kabi_canon.c
	@mkdir -p build
	python3 tools/kabi.py kernel/kexports.c kernel/kabi.h
kernel/ksyms_data.c: tools/mksyms.py
	python3 tools/mksyms.py --placeholder $@
kernel/panic_art.c: tools/art/panic.png
	python3 tools/art/mkpanicart.py $< $@

# the modules: XFS is inside kernel.bin, the others are files on the disk
kernel/mod/%.ko: kernel/%_mod.c $(wildcard kernel/*.c) $(HDRS)
	@mkdir -p kernel/mod
	cd kernel && $(CC) $(K) $(OPT) -DMODULE -c $*_mod.c -o mod/$*.ko
kernel/mod/e1000.ko: kernel/e1000.c $(HDRS)
	@mkdir -p kernel/mod
	cd kernel && $(CC) $(K) $(OPT) -DMODULE -c e1000.c -o mod/e1000.ko
kernel/mod/outputs.txt: kernel/mod/linux.ko kernel/mod/net.ko kernel/mod/e1000.ko
	python3 tools/kabi.py --outputs kernel/kabi.h $^ > $@

# linked twice: the second time with the table of all symbols, for readable crash reports
kernel/kernel.bin: $(addprefix kernel/,$(KOBJS)) kernel/linker.ld
	cd kernel && ld -m elf_x86_64 -T linker.ld $(KOBJS) -o kernel.elf
	python3 tools/mksyms.py --postlink --kdir kernel --ld ld --cc $(CC) --cflags "$(K) $(OPT)" --objs "$(KOBJS)"
	cd kernel && objcopy -O binary kernel.elf kernel.bin

# ---------------------------------------------------------------- the programs
U = $(BASE) -fno-builtin -O2 -fno-tree-loop-distribute-patterns -DRT_ABI_LINUX
INC = -Ikernel -Iuser/include
WL = -DUI_BACKEND_WAYLAND $(INC)

SYS = user/libdvsys/dvsys_linux user/libdvsys/dvsys_heap user/libdvsys/dvsys_kapi
DRAW = $(addprefix kernel/,ui_gfx ui_widgets ui_menu ui_dialog ui_app font_data font_pack image img_png img_bmp img_jpeg img_gif inflate klib clock)
WIN = user/libdvui/ui_backend_wl user/libdvui/ui_clip user/libdvui/ui_ring3 user/libdvwl/dvwl user/libdvwl/dvwl_protocols
CRYPTO = $(addprefix kernel/,tls crypto_sha1 crypto_sha256 crypto_sha512 crypto_hash crypto_aes crypto_gcm crypto_chacha crypto_x25519 \
         crypto_bn crypto_rsa crypto_ec asn1 x509 rng)

# $(call program,NAME,FLAGS,SOURCES): the sources in link order, compiled for this program
define program
$(patsubst %,$(O)/$(1)/%.o,$(3)): $(O)/$(1)/%.o: %.c $$(HDRS)
	@mkdir -p $$(@D)
	$$(CC) $$(U) $(2) -c $$< -o $$@
build/apps/$(1): $(patsubst %,$(O)/$(1)/%.o,$(3))
	@mkdir -p build/apps
	ld -static -e _start $$^ -o $$@
PROGRAMS += build/apps/$(1)
endef
$(eval $(call program,dv-compositor,-DDV_COMPOSITOR $(WL) -Iuser/comp,$(addprefix user/comp/,comp_main comp_sys comp_shell wm wm_stats wl_server wl_keymap) $(DRAW) user/libdvui/ui_ring3 $(SYS)))
$(eval $(call program,dv-session,$(INC),user/session/dv_session kernel/klib $(SYS)))
$(eval $(call program,dv-shell,$(WL) -Iuser/shell,$(addprefix user/shell/,dv_shell sh_taskbar sh_desktop sh_wm sh_quick) $(DRAW) user/libdvui/ui_ring3 $(SYS)))
$(eval $(call program,dv-term,-DUI_CLIP_SHARED $(WL),kernel/term kernel/term_vt kernel/shells $(DRAW) $(WIN) $(SYS)))
$(eval $(call program,dv-files,-DUI_CLIP_SHARED $(WL),kernel/tracker $(DRAW) $(WIN) $(SYS)))
$(eval $(call program,dv-editor,-DUI_CLIP_SHARED $(WL),kernel/editor $(DRAW) $(WIN) $(SYS)))
$(eval $(call program,dv-about,-DUI_CLIP_SHARED $(WL),kernel/apps $(DRAW) $(WIN) $(SYS)))
$(eval $(call program,dv-browser,-DUI_CLIP_SHARED -DDV_RING3 $(WL),$(addprefix user/browser/,dv_browser browser_page html css layout layout_paint) $(DRAW) kernel/browser_util kernel/url kernel/http $(CRYPTO) $(WIN) $(SYS) user/libdvsys/dvsys_net))
$(eval $(call program,dvsh,-DUI_BACKEND_WAYLAND $(INC) -Iuser/term,$(addprefix user/term/,dvsh pshim cmdutil sh_parse sh_expand sh_exec sh_builtin sh_edit cmd_file cmd_text cmd_sys regex) kernel/klib kernel/clock kernel/crypto_sha256 $(SYS)))
$(eval $(call program,dv-netd,-DDV_RING3 $(WL) -Iuser/netd -Iuser/wifi,user/netd/dv_netd user/netd/net_dhcp user/netd/net_dns kernel/klib kernel/clock user/libdvsys/dvsys_linux user/libdvsys/dvsys_heap user/netd/netd_sys))
$(eval $(call program,dvnet,$(WL),user/net/dvnet kernel/klib kernel/clock $(SYS)))
$(eval $(call program,dv-ntp,$(WL),user/net/dv_ntp kernel/klib kernel/clock $(SYS)))
$(eval $(call program,bootcheck,-Icompiler,user/bootcheck/bootcheck compiler/runtime))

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
	rm -rf build kernel/*.o kernel/*.elf kernel/kernel.bin kernel/mod kernel/kabi.h kernel/ksyms_data.c kernel/panic_art.c
.PHONY: all page clean
.DELETE_ON_ERROR:
