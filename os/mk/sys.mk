# mk/sys.mk -- /usr/bin/dvsys (user/sys), the system commands that were built into the kernel, as one ring-3
# program, and /usr/bin/<command>, a copy of user/sys/cmd-stub ("#!/usr/bin/dvsys") for each; package pkg-sys.
# `make dvsys` on the PC; build.dv's step `sys` in the OS.
#
# A new command: its main in user/sys/<area>.c (every .c there is compiled in), its line in user/sys/cmds.h, its
# name here.
SYS_CMDS = irqstat lspci lsblk blkid blkfault modload modunload modreload modlist modinfo ksym bootinstall
SYS_CMDS += poweroff swapon swapoff memstat memfg
SYS_CMDS += bootslot coreswap restart-to
SYS_CMDS += livepatch
# the add-ons' commands:
SYS_CMDS += gpu gpuinfo intelinfo gfxaccel sensors lights wifi lsusb lptest nvmeinfo
SYS_CMDS += netmount storage
SYS_CMDS += machine-color
SYS_SRCS := $(sort $(patsubst %.c,%,$(wildcard user/sys/*.c)))
# these have a folder of their own (build/sys/lib): user/sys/irq.c and kernel/irq.c may have the same name
# storage (user/sys/storage.c) erases a drive with the installer's partition table code and the ext4 formatter
SYS_LSRCS = kernel/klib kernel/mkfs_ext4 user/install/beside user/install/fatadd $(DVSYS_SRCS)
SYS_CFLAGS = -Ikernel -Iuser/include -Iuser/sys -Iuser/install -DMKFS_RING3
SYS_HDRS = $(wildcard kernel/*.h user/include/*.h user/sys/*.h) user/install/beside.h
SYS_OBJS = $(addprefix build/sys/,$(addsuffix .o,$(notdir $(SYS_SRCS)))) $(addprefix build/sys/lib/,$(addsuffix .o,$(notdir $(SYS_LSRCS))))
$(call compile,sys,$(SYS_SRCS),SYS)
$(call compile,sys/lib,$(SYS_LSRCS),SYS)
build/sys/modules.o: kernel/kabi.h      # module.h has the module ABI's name
$(call program,dvsys,$(SYS_OBJS))
$(call stubs,sys,$(SYS_CMDS),user/sys/cmd-stub)
# /usr/bin/sh: bash when it is installed, else dvsh
$(call compile,sys/sh,user/sys/sh/sh,SYSSH)
$(call program,sh,build/sys/sh/sh.o)
dvsys: build/apps/dvsys build/apps/sh $(addprefix build/sys/bin/,$(SYS_CMDS))
.PHONY: dvsys
