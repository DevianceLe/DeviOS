# mk/wsgui.mk -- package app-windscribe-gui, Windscribe's own Linux app (user/wsgui, docs/vpn.md "Windscribe's own Linux app"):
#   dv-windscribe-gui     fetches Windscribe's package from Windscribe's GitHub release at the first start, keeps its helper running (the boot job)
#                         and starts its window; the notices are dv-discord's (user/discord/dc_wl.c)
#   libnftables.so.1      DeviOS's stand-in for the library the helper builds its firewall with: the rules become net.ko's kill switch
#                         (user/wsgui/nftstub.c).  Made with this PC's gcc like devios.efi (DeviOS's ld makes no shared libraries); it lies in
#                         the tree (git ignores it) and the build takes it from there.
# `make wsgui` on the PC; build.dv's step `wsgui` in the OS.
WSGUI_ALL = user/wsgui/wsg_main user/discord/dc_wl kernel/crypto_sha256 kernel/klib $(DVSYS_SRCS)
WSGUI_CFLAGS = -Ikernel -Iuser/include -Iuser/discord
WSGUI_HDRS = $(wildcard kernel/*.h user/include/*.h user/discord/discord.h)
WSGUI_OBJS = $(addprefix build/wsgui/,$(addsuffix .o,$(notdir $(WSGUI_ALL))))
$(call compile,wsgui,$(WSGUI_ALL),WSGUI)
$(call program,dv-windscribe-gui,$(WSGUI_OBJS))
# no libc (system calls only), so it loads under any glibc; plain x86-64 without vector registers; no executable stack (glibc 2.41 refuses one)
NFTSTUB_CFLAGS = -std=gnu11 -O2 -Wall -Wextra -fPIC -shared -nostdlib -ffreestanding -fno-builtin -fno-stack-protector -fcf-protection=none \
                 -fno-asynchronous-unwind-tables -fvisibility=hidden -march=x86-64 -mtune=generic -mgeneral-regs-only \
                 -Wl,-soname,libnftables.so.1 -Wl,-z,noexecstack -Wl,-z,relro -Wl,-z,now -Wl,--hash-style=both
user/wsgui/libnftables.so.1: user/wsgui/nftstub.c
	gcc $(NFTSTUB_CFLAGS) $< -o $@
apps: user/wsgui/libnftables.so.1
wsgui: build/apps/dv-windscribe-gui user/wsgui/libnftables.so.1
.PHONY: wsgui
