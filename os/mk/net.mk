# mk/net.mk -- the network commands, /usr/bin/dvnet (user/net): ip, ifconfig, ping, host, nslookup, ntpdate, ss,
# netstat, vpn, resolvconf, iptables-restore (wg-quick's rules only).  /usr/bin/<command> is a copy of user/net/cmd-stub ("#!/usr/bin/dvnet").  `make dvnet` on the PC;
# build.dv's step `net` in the OS.  (The daemons dv-netd and dv-wifi: mk/netd.mk.)
NET_CMDS = ip ifconfig ping host nslookup ntpdate ss netstat vpn resolvconf iptables-restore ip6tables-restore
NET_ALL = user/net/dvnet kernel/klib kernel/clock $(DVSYS_SRCS)
NET_CFLAGS = -DUI_BACKEND_WAYLAND -Ikernel -Iuser/include
NET_HDRS = $(wildcard kernel/*.h user/include/*.h)
NET_OBJS = $(addprefix build/net/,$(addsuffix .o,$(notdir $(NET_ALL))))
$(call compile,net,$(NET_ALL),NET)
$(call program,dvnet,$(NET_OBJS))
$(call stubs,net,$(NET_CMDS),user/net/cmd-stub)
dvnet: build/apps/dvnet $(addprefix build/net/bin/,$(NET_CMDS))
.PHONY: dvnet
