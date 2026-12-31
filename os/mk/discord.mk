# mk/discord.mk -- package app-discord, Discord's own Linux app (user/discord, docs/discord.md): dv-discord, which fetches Discord's installer from Discord and
# starts Discord behind the fence.  The same program is /usr/lib/discord/xdg-open.
# `make discord` on the PC; build.dv's step `discord` in the OS.
DISCORD_ALL = user/discord/dc_main user/discord/dc_get user/discord/dc_link user/discord/dc_wl user/discord/dc_pulse user/discord/dc_bus user/discord/dc_portal user/discord/dc_notify user/discord/dc_tray lib/pkg/apk_fmt lib/ui/inflate lib/net/crypto_sha1 \
              kernel/crypto_sha256 lib/net/crypto_sha512 kernel/crypto_hash lib/net/crypto_rsa kernel/crypto_bn kernel/asn1 kernel/klib $(DVSYS_SRCS) user/libdvsys/dvsys_net
# DC_SESSION_V3: dv_session_v1 version 3 when the desktop has it (show_fence: one Discord at a time, user/discord/dc_main.c)
DISCORD_CFLAGS = -Ikernel -Iuser/include -DDC_SESSION_V3
DISCORD_HDRS = $(wildcard kernel/*.h user/include/*.h user/discord/*.h)
DISCORD_OBJS = $(addprefix build/discord/,$(addsuffix .o,$(notdir $(DISCORD_ALL))))
$(call compile,discord,$(DISCORD_ALL),DISCORD)
$(call program,dv-discord,$(DISCORD_OBJS))
build/discord/xdg-open: build/apps/dv-discord
	cp $< $@
# screen-share: libpipewire-0.3.so.0 for Discord (user/discord/pw/pw.h, docs/screen-sharing.md), DeviOS's own: our ld lays it out
# as one flat file from address 0 (pw.ld), pw_elf.asm gives its ELF parts.  -fPIE: with gcc too every address is relative.
DCPW_ALL = user/discord/pw/pw_base user/discord/pw/pw_loop user/discord/pw/pw_core user/discord/pw/pw_stream
DCPW_CFLAGS = -fPIE -Iuser/include
DCPW_HDRS = user/discord/pw/pw.h
DCPW_OBJS = $(addprefix build/discord-pw/,$(addsuffix .o,$(notdir $(DCPW_ALL))))     # a folder of their own: tests link all of build/discord/*.o
$(call compile,discord-pw,$(DCPW_ALL),DCPW)
build/discord-pw/pw_elf.o: user/discord/pw/pw_elf.asm
	@mkdir -p build/discord-pw
	$(ASM) -f elf64 $< -o $@
build/discord/libpipewire-0.3.so.0: build/discord-pw/pw_elf.o $(DCPW_OBJS) user/discord/pw/pw.ld
	@mkdir -p build/discord
	$(LD) -T user/discord/pw/pw.ld --oformat binary build/discord-pw/pw_elf.o $(DCPW_OBJS) -o $@
apps: build/discord/xdg-open build/discord/libpipewire-0.3.so.0
discord: build/apps/dv-discord build/discord/xdg-open build/discord/libpipewire-0.3.so.0
.PHONY: discord
