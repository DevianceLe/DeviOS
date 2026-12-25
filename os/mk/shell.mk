# mk/shell.mk -- dv-shell, the desktop shell (user/shell/*.c; protocol kernel/devshell.h; package pkg-shell).  It links
# the toolkit with user/shell/dv_shell.c in place of libdvui's Wayland backend: its layers are /dev/shell layers the
# kernel composites.  `make dv-shell` on the PC; build.dv's step `shell` in the OS.
SHELL_ALL = $(addprefix user/shell/,dv_shell sh_taskbar sh_desktop sh_wm sh_quick sh_vol) \
            $(TOOLKIT_SRCS) user/libdvui/ui_ring3 $(DVSYS_SRCS)
SHELL_CFLAGS = -DUI_BACKEND_WAYLAND -Ikernel -Iuser/include -Iuser/shell
SHELL_HDRS = $(wildcard kernel/*.h user/include/*.h user/shell/*.h)
SHELL_OBJS = $(addprefix build/shell/,$(addsuffix .o,$(notdir $(SHELL_ALL))))
$(call compile,shell,$(SHELL_ALL),SHELL)
$(call program,dv-shell,$(SHELL_OBJS))
dv-shell: build/apps/dv-shell
.PHONY: dv-shell
