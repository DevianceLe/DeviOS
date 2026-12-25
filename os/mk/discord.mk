# mk/discord.mk -- package app-discord, Discord's own Linux app (user/discord): dv-discord, which fetches Discord's installer from Discord and
# starts Discord behind the fence.  The same program is /usr/lib/discord/xdg-open.
# `make discord` on the PC; build.dv's step `discord` in the OS.
DISCORD_ALL = user/discord/dc_main user/discord/dc_get user/discord/dc_link user/discord/dc_wl user/discord/dc_pulse lib/pkg/apk_fmt lib/ui/inflate lib/net/crypto_sha1 \
              kernel/crypto_sha256 lib/net/crypto_sha512 kernel/crypto_hash lib/net/crypto_rsa kernel/crypto_bn kernel/asn1 kernel/klib $(DVSYS_SRCS) user/libdvsys/dvsys_net
DISCORD_CFLAGS = -Ikernel -Iuser/include
DISCORD_HDRS = $(wildcard kernel/*.h user/include/*.h user/discord/*.h)
DISCORD_OBJS = $(addprefix build/discord/,$(addsuffix .o,$(notdir $(DISCORD_ALL))))
$(call compile,discord,$(DISCORD_ALL),DISCORD)
$(call program,dv-discord,$(DISCORD_OBJS))
build/discord/xdg-open: build/apps/dv-discord
	cp $< $@
apps: build/discord/xdg-open
discord: build/apps/dv-discord build/discord/xdg-open
.PHONY: discord
