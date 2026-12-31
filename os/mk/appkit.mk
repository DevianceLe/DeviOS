# mk/appkit.mk -- the kit that builds apps inside DeviOS (docs/appkit.md): /usr/bin/appkit and /usr/lib/appkit:
# libapp.a (the toolkit's objects of mk/lib.mk and the kit's own, made once), headers, the guide, the examples.
# `make appkit` on the PC; build.dv's step `appkit` in the OS makes the same.
# src_*: `appkit devios`, DeviOS's own source as a project (docs/self-kit.md): the build file is read by dvmake's own code; own.h says what protects
APPKIT_SRCS = $(addprefix apps/appkit/,appkit ak_util ak_check ak_build ak_fence ak_run ak_look ak_start ak_icon ak_test src_tree src_diff src_plan src_obj src_build src_find ctext) \
              user/build/dvmake user/build/dvpatch apps/keeper/own_rec
APPKIT_CFLAGS = -DUI_BACKEND_WAYLAND -Iapps/appkit -Iapps/keeper -Iuser/build -Ikernel -Iuser/include
# the kit's own files in libapp.a: app_rt.c and app_kit.c have floating point (PCFLAGS without -mgeneral-regs-only);
# app_ui.c is the toolkit's window backend with `appkit look` in it and stands in for DVUI_OBJS' ui_backend_wl.o, app_gfx.c for ui_gfx.o
APPRT_SRCS = $(addprefix apps/appkit/kit/,app_rt app_kit app_png app_ui app_gfx app_json app_net) user/sound/sndlib
APPRT_PCFLAGS = $(filter-out -mgeneral-regs-only,$(PCFLAGS))
APPRT_CFLAGS = -DUI_BACKEND_WAYLAND -DUI_CLIP_SHARED -Iapps/appkit/kit -Iapps/appkit -Ikernel -Ilib/ui -Iuser/include -Iuser/sound -Iuser/libdvui
# app_fetch (app_net.c): the browser's fetcher and TLS.  An app that does not fetch gets none of these
APPNET_SRCS = lib/net/http lib/net/url lib/net/browser_util lib/net/tls lib/net/crypto_sha1 kernel/crypto_sha256 lib/net/crypto_sha512 \
              kernel/crypto_hash lib/net/crypto_aes lib/net/crypto_gcm kernel/crypto_chacha lib/net/crypto_x25519 kernel/crypto_bn \
              lib/net/crypto_rsa kernel/crypto_ec kernel/asn1 lib/net/x509 kernel/rng user/libdvsys/dvsys_net
APPNET_CFLAGS = -DDV_RING3 -Dklog=app_kit_quiet -Ikernel -Iuser/include
APPKIT_HDRS = $(wildcard kernel/*.h user/include/*.h lib/*/*.h user/sound/*.h user/build/*.h apps/appkit/*.h apps/appkit/kit/*.h apps/keeper/*.h) kernel/kabi_canon.c
APPRT_HDRS = $(APPKIT_HDRS) user/libdvui/ui_backend_wl.c lib/ui/ui_gfx.c
APPNET_HDRS = $(APPKIT_HDRS)
# what /usr/lib/appkit/include holds (pkg/appkit.pkg)
APPKIT_INCLUDE = $(wildcard apps/appkit/kit/*.h) kernel/ui.h kernel/input.h kernel/image.h kernel/klib.h
APPKIT_EXAMPLES = counter timer notes paint snake calculator weather
APPKIT_OBJS = $(addprefix build/appkit/,$(addsuffix .o,$(notdir $(APPKIT_SRCS))))
APPRT_OBJS = $(addprefix build/appkit/,$(addsuffix .o,$(notdir $(APPRT_SRCS))))
APPNET_OBJS = $(addprefix build/appkit/,$(addsuffix .o,$(notdir $(APPNET_SRCS))))
APPKIT_LIBOBJS = $(APPRT_OBJS) $(APPNET_OBJS) $(filter-out %/ui_backend_wl.o %/ui_gfx.o,$(DVUI_OBJS))
AR ?= ar

$(call compile,appkit,$(APPKIT_SRCS),APPKIT)
$(call compile,appkit,$(APPNET_SRCS),APPNET)
$(call compile,appkit,$(APPRT_SRCS),APPRT)
build/appkit/libapp.a: $(APPKIT_LIBOBJS)
	rm -f $@
	$(AR) rcs $@ $(APPKIT_LIBOBJS)
$(call program,appkit,$(APPKIT_OBJS) build/appkit/libapp.a)
appkit: build/apps/appkit
.PHONY: appkit
