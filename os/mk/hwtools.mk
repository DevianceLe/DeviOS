# mk/hwtools.mk -- package hw-tools (user/hwinfo):
#  - /usr/bin/hwinfo (hwinfo.c): the hardware report; it reads the read-only
#    /sys files of the add-on hwfacts (kernel/addons/power/hwfacts.c).
#  - /usr/bin/netboot-once and /usr/bin/reboot (netboot_once.c): they use
#    /proc/netonce (kernel/addons/net/netonce.c keeps the sector and the
#    reboot) and Linux reboot(2).
# `make hwtools` on the PC; build.dv's step `hwtools` in the OS.
HWT_LSRCS = kernel/klib $(DVSYS_SRCS)
HWT_ALL = user/hwinfo/hwinfo user/hwinfo/netboot_once $(HWT_LSRCS)
HWT_CFLAGS = -Ikernel -Iuser/include
HWT_HDRS = $(wildcard kernel/*.h user/include/*.h)
HWT_LIB = $(addprefix build/hwtools/,$(addsuffix .o,$(notdir $(HWT_LSRCS))))
$(call compile,hwtools,$(HWT_ALL),HWT)
$(call program,hwinfo,build/hwtools/hwinfo.o $(HWT_LIB))
$(call program,netboot-once reboot,build/hwtools/netboot_once.o $(HWT_LIB))
hwtools: build/apps/hwinfo build/apps/netboot-once build/apps/reboot
.PHONY: hwtools
