# mk/browser.mk -- dv-browser, DeviOS's own simple Browser (user/browser/: the window and the web engine).  Only the web edition
# (web2mb, a web page with no Chrome or Firefox) has it: the full OS opens web pages in Chrome, else Firefox (dv-session's
# `open`, dv-shell's web tiles), so this is neither in `make apps`, PROGRAMS, build.dv nor a package.  It links the toolkit,
# the fetcher and its own copy of the TLS client and crypto (-DDV_RING3: rng.c takes getrandom) on user/libdvsys/dvsys_net.c,
# the kernel's net.h over Linux sockets.  `make dv-browser` (build/apps/dv-browser); its manifest is user/browser/browser.desktop.
# dv-login keeps using the engine (mk/login.mk).
BROWSER_ALL = $(addprefix user/browser/,dv_browser browser_page html css layout layout_paint) \
              $(TOOLKIT_SRCS) $(FETCH_SRCS) $(WINDOW_SRCS) $(DVSYS_SRCS) user/libdvsys/dvsys_net
BROWSER_CFLAGS = -DUI_BACKEND_WAYLAND -DUI_CLIP_SHARED -DDV_RING3 -Ikernel -Iuser/include
BROWSER_HDRS = $(wildcard kernel/*.h user/include/*.h lib/*/*.h)
BROWSER_OBJS = $(addprefix build/browser/,$(addsuffix .o,$(notdir $(BROWSER_ALL))))
$(call compile,browser,$(BROWSER_ALL),BROWSER)
# by hand, not $(call program,...): that would put it in `make apps` and PROGRAMS
build/apps/dv-browser: $(BROWSER_OBJS)
	@mkdir -p build/apps
	$(LD) -static -e _start $^ -o $@
dv-browser: build/apps/dv-browser
.PHONY: dv-browser
