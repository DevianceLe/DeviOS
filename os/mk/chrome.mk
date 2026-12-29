# mk/chrome.mk -- package app-chrome, Google Chrome (user/chrome, docs/chrome.md): dv-chrome, which brings Chrome from Google's own repository (signature
# checked) and starts it behind the fence for the account that asks.  The notices and the PulseAudio server are dv-discord's (user/discord/dc_wl, dc_pulse).
# `make chrome` on the PC; build.dv's step `chrome` in the OS.
CHROME_ALL = user/chrome/cr_main user/chrome/cr_repo user/chrome/cr_pgp user/discord/dc_wl user/discord/dc_pulse user/discord/dc_nobus lib/net/crypto_sha1 \
             kernel/crypto_sha256 lib/net/crypto_sha512 kernel/crypto_hash lib/net/crypto_rsa kernel/crypto_bn kernel/asn1 kernel/klib $(DVSYS_SRCS)
CHROME_CFLAGS = -Ikernel -Iuser/include
CHROME_HDRS = $(wildcard kernel/*.h user/include/*.h user/chrome/*.h user/discord/*.h)
CHROME_OBJS = $(addprefix build/chrome/,$(addsuffix .o,$(notdir $(CHROME_ALL))))
$(call compile,chrome,$(CHROME_ALL),CHROME)
$(call program,dv-chrome,$(CHROME_OBJS))
chrome: build/apps/dv-chrome
.PHONY: chrome
