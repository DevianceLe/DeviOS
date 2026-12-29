# mk/lib.mk -- the sources programs share, and the rules every program is built with.  The Makefile reads it
# before the other fragments; build.dv takes the lists from here too.  Lists are source paths without ".c", in
# link order.
#
#   lib/ui   the toolkit (drawing, widgets, menus, dialogs), pictures, inflate, the font pack, the font engine and its fallback chain
#   lib/net  the fetcher (url, http), TLS, X.509, the ciphers, curl and wget
#   lib/pkg  packages: pkg.c and Alpine's apk
#   user/libdvui, libdvwl, libdvsys: the toolkit's windows, the Wayland client, the kernel's API over Linux calls
# What the core or an add-on needs as well stays in kernel/ (klib, clock, ui_app, font_data, crypto_sha256 ...).
TOOLKIT_SRCS = lib/ui/ui_gfx lib/ui/ui_widgets lib/ui/ui_menu lib/ui/ui_dialog kernel/ui_app kernel/font_data lib/ui/font_pack \
               lib/ui/font_tt lib/ui/font_fb lib/ui/image lib/ui/img_png lib/ui/img_bmp lib/ui/img_jpeg lib/ui/img_gif lib/ui/inflate kernel/klib kernel/clock
FETCH_SRCS = lib/net/browser_util lib/net/url lib/net/http lib/net/tls lib/net/crypto_sha1 kernel/crypto_sha256 lib/net/crypto_sha512 \
             kernel/crypto_hash lib/net/crypto_aes lib/net/crypto_gcm kernel/crypto_chacha lib/net/crypto_x25519 kernel/crypto_bn \
             lib/net/crypto_rsa kernel/crypto_ec kernel/asn1 lib/net/x509 kernel/rng
WINDOW_SRCS = user/libdvui/ui_backend_wl user/libdvui/ui_clip user/libdvui/ui_ring3 user/libdvwl/dvwl user/libdvwl/dvwl_protocols
DVSYS_SRCS = user/libdvsys/dvsys_linux user/libdvsys/dvsys_heap user/libdvsys/dvsys_kapi

# $(call compile,FOLDER,SOURCES,NAME,MORE FLAGS): build/FOLDER/<name>.o from each source, with NAME_CFLAGS (and
# NAME_PCFLAGS in place of PCFLAGS, where a program has its own); made again when a file of NAME_HDRS changes
define COMPILE_RULE
build/$(1)/$(notdir $(2)).o: $(2).c $$($(3)_HDRS)
	@mkdir -p build/$(1)
	$$(CC) $$(or $$($(3)_PCFLAGS),$$(PCFLAGS)) $$(PROG_CFLAGS) $$($(3)_CFLAGS) $(4) -c $$< -o $$@
endef
compile = $(foreach s,$(2),$(eval $(call COMPILE_RULE,$(1),$(s),$(3),$(4))))

# $(call program,NAMES,OBJECTS): build/apps/<name>, a static program; `make apps` makes them all
# (PROGRAMS is their list)
define PROGRAM_RULE
build/apps/$(1): $(2)
	@mkdir -p build/apps
	$$(LD) -static -e _start $$^ -o $$@
apps: build/apps/$(1)
PROGRAMS += build/apps/$(1)
endef
program = $(foreach p,$(1),$(eval $(call PROGRAM_RULE,$(p),$(2))))

# $(call stubs,FOLDER,COMMANDS,STUB): build/FOLDER/bin/<command>, a copy of the script STUB for each command
define STUB_RULE
build/$(1)/bin/$(2): $(3)
	@mkdir -p build/$(1)/bin
	cp $$< $$@
	chmod 755 $$@
apps: build/$(1)/bin/$(2)
endef
stubs = $(foreach c,$(2),$(eval $(call STUB_RULE,$(1),$(c),$(3))))
.PHONY: apps

# the toolkit's objects with its windows, in build/dvui/: most window programs link them (DVUI_OBJS)
DVUI_ALL = $(TOOLKIT_SRCS) $(WINDOW_SRCS) $(DVSYS_SRCS)
DVUI_CFLAGS = -DUI_BACKEND_WAYLAND -DUI_CLIP_SHARED -Ikernel -Iuser/include
DVUI_HDRS = $(wildcard kernel/*.h user/include/*.h lib/*/*.h)
DVUI_OBJS = $(addprefix build/dvui/,$(addsuffix .o,$(notdir $(DVUI_ALL))))
$(call compile,dvui,$(DVUI_ALL),DVUI)
