# mk/notify.mk -- the desktop's notifications from a command line (user/notify/dv_notify.c; package pkg-shell, whose dv-shell shows
# them: user/shell/sh_note.c, the socket user/include/dvnotify.h): dv-notify, and the same program as devios-restart (it looks at
# argv[0]).  `make notify` on the PC; build.dv's step `shell` in the OS.
NOTIFY_ALL = user/notify/dv_notify kernel/klib $(DVSYS_SRCS)
NOTIFY_CFLAGS = -Ikernel -Iuser/include
NOTIFY_HDRS = $(wildcard kernel/*.h user/include/*.h)
NOTIFY_OBJS = $(addprefix build/notify/,$(addsuffix .o,$(notdir $(NOTIFY_ALL))))
$(call compile,notify,$(NOTIFY_ALL),NOTIFY)
$(call program,dv-notify devios-restart,$(NOTIFY_OBJS))
notify: build/apps/dv-notify build/apps/devios-restart
.PHONY: notify
