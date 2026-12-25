# mk/browser.mk -- dv-browser, the Browser (user/browser/: the window and the web engine; package app-browser).  It
# links the toolkit, the fetcher and its own copy of the TLS client and crypto (-DDV_RING3: rng.c takes getrandom) on
# user/libdvsys/dvsys_net.c, the kernel's net.h over Linux sockets.  `make dv-browser` on the PC; build.dv's step
# `browser` in the OS.
BROWSER_ALL = $(addprefix user/browser/,dv_browser browser_page html css layout layout_paint) \
              $(TOOLKIT_SRCS) $(FETCH_SRCS) $(WINDOW_SRCS) $(DVSYS_SRCS) user/libdvsys/dvsys_net
BROWSER_CFLAGS = -DUI_BACKEND_WAYLAND -DUI_CLIP_SHARED -DDV_RING3 -Ikernel -Iuser/include
BROWSER_HDRS = $(wildcard kernel/*.h user/include/*.h lib/*/*.h)
BROWSER_OBJS = $(addprefix build/browser/,$(addsuffix .o,$(notdir $(BROWSER_ALL))))
$(call compile,browser,$(BROWSER_ALL),BROWSER)
$(call program,dv-browser,$(BROWSER_OBJS))
dv-browser: build/apps/dv-browser
.PHONY: dv-browser
