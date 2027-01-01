# mk/kernel.mk -- the core: the objects of kernel.bin beside the Makefile's own (KOBJS), and their flags.  The core's
# files are kernel/*.c.  The add-ons (kernel/addons/) are listed in kernel/mk/lead-modules.mk.

# base: klib, the heap, tasks, the kernel log and command line, the fault path and panic, the symbol table
R3_KOBJS += klib.o heap.o task.o debug.o panic.o ksyms.o
# the export table (kexports*.c; kexports_add.c: additive exports a live patch can add to) and the module loader;
# modtrust.c checks the signed module list with kernel/update.c's manifest parser
R3_KOBJS += module.o kexports.o kexports_add.o kexports_ux.o modtrust.o
# what the core keeps of the parts in its boot image: the image's archive (bundle.c), plain text on the screen
# (textscr.c), the rescue screen's names (rescuehook.c)
R3_KOBJS += bundle.o textscr.o rescuehook.o
# device interrupts (MSI, MSI-X, 8259 lines) that wake the main loop; the stubs are in pm.asm, irq.h has the model
R3_KOBJS += irq.o pci.o
# crash reports that survive the restart; the restart of a new core whose try hangs; when Recovery comes up
R3_KOBJS += crashrec.o trywd.o recovery.o
# live patches (lphook.c is the core's side, the patcher is the add-on livepatch.ko), the quick core swap (handover.c
# is the new core's half, the old one's is in update.ko), and lptest.c, the probe the live-patch tests replace
R3_KOBJS += lphook.o lptest.o handover.o
# the kernel debugger's core side (kdbhook.c): fault_report hands it ring-0 breakpoints and steps; the debugger is the
# add-on kgdb.ko (kernel/addons/debug/), loaded only when asked for
R3_KOBJS += kdbhook.o
# processes: programs in their own address spaces on every CPU, demand paging; uxcore.c is the core's side of linux.ko
R3_KOBJS += proc.o uentry.o vm.o uxcore.o
# input, the terminal devices, text and command files in /proc (the system commands themselves: user/sys, mk/sys.mk)
R3_KOBJS += input.o tty.o ptext.o
# the clock; block devices and partitions, the VFS (ramfs, synthetic nodes), the automatic installer's kernel half
R3_KOBJS += clock.o blk.o part.o vfs.o ramfs.o devfs.o install.o
# the core's side of the add-ons net, desktop, update, and of hwfacts, sound, swap and acpi
R3_KOBJS += nethook.o deskhook.o updhook.o devhook.o
# the guard for manual fan control: the fans go back to the BIOS on shutdown, restart, panic, or a silent module
R3_KOBJS += fanguard.o
# the boot intro (pixel loops: speed over size)
R3_KOBJS += intro.o
R3_CFLAGS_intro := -O2
# the DRBG (rng: getrandom, the network, XFS, ELF; rngdev: /dev/random), SHA-2 and the HMAC table, and ECDSA P-256 over
# ASN.1 (modtrust).  CRYPTO_CORE leaves out of a file what only the ring-3 programs use.  ChaCha20 and the big-number
# core are worth -O2.
R3_KOBJS += crypto_sha256.o crypto_hash.o crypto_chacha.o crypto_bn.o crypto_ec.o asn1.o rng.o rngdev.o
R3_CFLAGS_crypto_hash := -DCRYPTO_CORE
R3_CFLAGS_crypto_ec := -DCRYPTO_CORE
R3_CFLAGS_asn1 := -DCRYPTO_CORE
R3_CFLAGS_crypto_chacha := -O2 -DCRYPTO_CORE
R3_CFLAGS_crypto_bn := -O2
# the self-test bootpad reads it)
R3_STUBS += r4pad.o

# the probe's version: make LPTEST_V=2 (or 3) builds the cores the tests patch to
LPTEST_V ?= 1
R3_CFLAGS_lptest := -O0 -DLPTEST_V=$(LPTEST_V)
R3_CFLAGS_kexports_add := -DLPTEST_V=$(LPTEST_V)

# built for size.  -fno-ipa-*: with kspin_lock out of line, gcc otherwise reads lock-protected statics before taking
# the lock (klib.h); heap.c and rng.c call it out of line too.
R4_PROC_SMALL := -Oz -fomit-frame-pointer -fno-ipa-reference -fno-ipa-modref
# uentry.c and proc.c are on the stack of every program that waits.  With frame pointers the live patcher sees which
# calls are in use there (livepatch.c, calls()); 1.4 KiB
R4_PROC_FRAMES := -Oz -fno-ipa-reference -fno-ipa-modref
R3_CFLAGS_uentry := $(R4_PROC_FRAMES)
R3_CFLAGS_proc := $(R4_PROC_FRAMES)
R3_CFLAGS_vm := $(R4_PROC_SMALL)
R3_CFLAGS_heap := -fno-ipa-reference -fno-ipa-modref
R3_CFLAGS_rng := -fno-ipa-reference -fno-ipa-modref
# kern.c, mem.c and smp.c are base objects (compiled in the kernel.bin recipe)
R4_PROC_KOPT := -Os -fno-tree-loop-distribute-patterns -fno-ipa-reference -fno-ipa-modref

# make DEBUG=1 ...: -g -DDEBUG for every kernel object: assert() active, heap poisoning and red zones, the crash
# triggers (`debug` command, Ctrl+Alt+Shift+F12, debug.trigger=).  The choice is remembered in kernel/.debug-flags,
# and flipping it rebuilds the whole kernel.
DEBUG ?= 0
ifeq ($(DEBUG),1)
KCFLAGS += -g -DDEBUG
endif
R3_DEBUG_FLAGS := kernel/.debug-flags
r3_debug_dummy := $(shell f=$(R3_DEBUG_FLAGS); v='DEBUG=$(DEBUG)'; [ "`cat $$f 2>/dev/null`" = "$$v" ] || echo "$$v" > $$f)
R3_DEPS += $(R3_DEBUG_FLAGS)

# the symbol table: an empty one for the first link; tools/mksyms.py, run as the Makefile's R3_POSTLINK right after
# the kernel.elf link, fills it from that link, puts it into the boot image's archive (bootmods.asm) and links again
kernel/ksyms.bin:
	python3 tools/mksyms.py --placeholder $@
R3_POSTLINK = python3 tools/mksyms.py --postlink --kdir kernel --ld "$(LD)" --asm "$(ASM)" --objs "$(KOBJS) $(R3_ALL)"

# the boot image: BOOT_MODULES (kernel/mk/lead-modules.mk) are built like every add-on; bootmods.asm puts their bytes in
# the section .bootmods, which linker.ld places after the core, so they end kernel.bin and stage 2 loads them with it.
# module.c's mod_boot_init loads them before the root is mounted (bootmods.h).
KOBJS += bootmods.o
kernel/bootmods.o: kernel/bootmods.asm $(addprefix kernel/mod/,$(addsuffix .ko,$(BOOT_MODULES))) kernel/ksyms.bin
	cd kernel && $(ASM) -f elf64 bootmods.asm -o bootmods.o
kernel/kernel.bin: kernel/bootmods.o
# every kernel build builds the add-ons too (order only: a change in one does not relink the kernel)
kernel/kernel.bin: | $(LM_KOS) kernel/mod/outputs.txt
