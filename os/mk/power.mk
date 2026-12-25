# mk/power.mk -- dv-power, power management's policy (user/power/dv_power.c; the kernel side is
# kernel/addons/power/: powerd.c, powerplan.c, sensors.c; package pkg-power).  The kernel starts
# /usr/bin/dv-power --daemon when the desktop is up; the same program, linked again as build/apps/powerplan, is the
# `powerplan` command (it looks at argv[0]).  `make dv-power` on the PC; build.dv's step `power` in the OS.
POWER_ALL = user/power/dv_power kernel/klib $(DVSYS_SRCS)
POWER_CFLAGS = -Ikernel -Iuser/include
POWER_HDRS = $(wildcard kernel/*.h user/include/*.h)
POWER_OBJS = $(addprefix build/power/,$(addsuffix .o,$(notdir $(POWER_ALL))))
$(call compile,power,$(POWER_ALL),POWER)
$(call program,dv-power powerplan,$(POWER_OBJS))
dv-power: build/apps/dv-power build/apps/powerplan
.PHONY: dv-power
