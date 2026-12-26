# mk/compositor.mk -- dv-compositor, the window manager and the Wayland server (user/comp/; protocol kernel/devwm.h;
# package pkg-compositor).  It links the toolkit built -DUI_BACKEND_WAYLAND -DDV_COMPOSITOR with user/comp/wm.c as
# its window backend in place of libdvui's Wayland client backend: it is the compositor.  `make dv-compositor` on
# the PC; build.dv's step `compositor` in the OS.
COMP_ALL = $(addprefix user/comp/,comp_main comp_sys comp_shell comp_gxa wm wm_stats wl_server wl_keymap) \
           $(TOOLKIT_SRCS) user/libdvui/ui_ring3 $(DVSYS_SRCS)
COMP_CFLAGS = -DUI_BACKEND_WAYLAND -DDV_COMPOSITOR -Ikernel -Iuser/include -Iuser/comp
COMP_HDRS = $(wildcard kernel/*.h user/include/*.h user/comp/*.h) user/comp/wl_dmabuf.c
COMP_OBJS = $(addprefix build/comp/,$(addsuffix .o,$(notdir $(COMP_ALL))))
$(call compile,comp,$(COMP_ALL),COMP)
$(call program,dv-compositor,$(COMP_OBJS))
dv-compositor: build/apps/dv-compositor
.PHONY: dv-compositor
