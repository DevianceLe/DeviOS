# mk/session.mk -- dv-session, the session manager (user/session/dv_session.c; the kernel's half is
# kernel/addons/desk/sessrelay.c, the link /dev/dvsessctl in kernel/sessctl.h; package pkg-session).  The kernel
# starts /usr/bin/dv-session --daemon at boot and again when it ends (kernel/addons/linux/svc.c).  The same program
# is the `app`, `dv-open` and `xdg-open` commands (#!/usr/bin/dv-session stubs).  `make dv-session` on the PC;
# build.dv's step `session` in the OS.
SESS_ALL = user/session/dv_session user/login/accounts user/login/simple kernel/klib $(DVSYS_SRCS)
SESS_CMDS = app dv-open xdg-open dv-firefox-open
SESS_CFLAGS = -Ikernel -Iuser/include
SESS_HDRS = $(wildcard kernel/*.h user/include/*.h user/login/*.h user/session/*.h)
SESS_OBJS = $(addprefix build/session/,$(addsuffix .o,$(notdir $(SESS_ALL))))
$(call compile,session,$(SESS_ALL),SESS)
$(call program,dv-session,$(SESS_OBJS))
$(call stubs,session,$(SESS_CMDS),user/session/cmd-stub)
dv-session: build/apps/dv-session $(addprefix build/session/bin/,$(SESS_CMDS))
.PHONY: dv-session
