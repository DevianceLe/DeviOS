# mk/windscribe.mk -- package app-windscribe, the Windscribe app of DeviOS (user/windscribe, docs/vpn.md): /usr/bin/dv-windscribe connects with the
# WireGuard or OpenVPN files Windscribe's site makes for an account.  `make windscribe` on the PC; build.dv's step `windscribe` in the OS.
WINDSCRIBE_ALL = user/windscribe/ws_main user/windscribe/ws_vpn $(TOOLKIT_SRCS) $(WINDOW_SRCS) $(DVSYS_SRCS) user/libdvsys/dvsys_net
WINDSCRIBE_CFLAGS = $(DVUI_CFLAGS)
WINDSCRIBE_HDRS = $(wildcard kernel/*.h user/include/*.h user/windscribe/*.h)
WINDSCRIBE_OBJS = $(addprefix build/windscribe/,$(addsuffix .o,$(notdir $(WINDSCRIBE_ALL))))
$(call compile,windscribe,$(WINDSCRIBE_ALL),WINDSCRIBE)
$(call program,dv-windscribe,$(WINDSCRIBE_OBJS))
windscribe: build/apps/dv-windscribe
.PHONY: windscribe
