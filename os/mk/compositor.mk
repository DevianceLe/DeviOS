# mk/compositor.mk -- dv-compositor, the window manager and the Wayland server (user/comp/; protocol kernel/devwm.h;
# package pkg-compositor).  It links the toolkit built -DUI_BACKEND_WAYLAND -DDV_COMPOSITOR with user/comp/wm.c as
# its window backend in place of libdvui's Wayland client backend: it is the compositor.  `make dv-compositor` on
# the PC; build.dv's step `compositor` in the OS.  lock.c is the sign-in screen and the lock, comp_sess.c the sessions
# of the accounts (docs/accounts.md), comp_ptr.c the larger pointer of an account; user/login/ has the accounts and their passwords.
# comp_wallgen.c draws the built-in wallpaper: the boot intro's horizon (kernel/addons/boot/universe.c) in the accent.
# comp_shot.c is Print Screen (docs/screenshots.md): its PNGs are appkit's writer's (apps/appkit/kit/app_png.c), as Settings' are.
COMP_ALL = $(addprefix user/comp/,comp_main comp_sys comp_shell comp_gxa lock comp_sess comp_ptr comp_out wm wm_stats wl_server wl_keymap comp_wallgen comp_shot) \
           user/login/accounts user/login/simple user/login/login_auth kernel/crypto_sha256 apps/appkit/kit/app_png $(TOOLKIT_SRCS) user/libdvui/ui_ring3 $(DVSYS_SRCS)
COMP_CFLAGS = -DUI_BACKEND_WAYLAND -DDV_COMPOSITOR -Ikernel -Iuser/include -Iuser/comp
COMP_HDRS = $(wildcard kernel/*.h user/include/*.h user/comp/*.h user/login/*.h) user/comp/wl_dmabuf.c kernel/addons/boot/universe.c
COMP_OBJS = $(addprefix build/comp/,$(addsuffix .o,$(notdir $(COMP_ALL))))
$(call compile,comp,$(COMP_ALL),COMP)
$(call program,dv-compositor,$(COMP_OBJS))
dv-compositor: build/apps/dv-compositor
.PHONY: dv-compositor
