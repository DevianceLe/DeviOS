# mk/netd.mk -- the network daemons (package pkg-netd).
#   dv-netd  DHCP client, DNS resolver and cache, NTP, the clock's settings and
#            time zones (user/netd; the kernel side is kernel/addons/net/netd.c,
#            protocol kernel/netctl.h)
#   dv-wifi  the Wi-Fi sign-in: saved networks, choosing the network, the
#            WPA2 4-way and group handshakes, staying on (user/wifi; the driver
#            side is kernel/addons/wifi/wlan_sta.c, protocol kernel/wifictl.h)
# `make dv-netd dv-wifi` on the PC; build.dv's step `netd` in the OS.  No dvsys_kapi (netd_sys.c has klog etc.).
NETD_ALL = user/netd/dv_netd user/netd/net_dhcp user/netd/net_dns user/netd/net_direct kernel/klib kernel/clock \
           user/libdvsys/dvsys_linux user/libdvsys/dvsys_heap user/netd/netd_sys
WIFI_ALL = user/wifi/dv_wifi kernel/klib lib/net/crypto_sha1 kernel/crypto_hash kernel/crypto_sha256 lib/net/crypto_sha512 \
           user/libdvsys/dvsys_linux user/libdvsys/dvsys_heap user/netd/netd_sys
NETD_CFLAGS = -DUI_BACKEND_WAYLAND -DDV_RING3 -Ikernel -Iuser/include -Iuser/netd -Iuser/wifi
NETD_HDRS = $(wildcard kernel/*.h user/include/*.h user/netd/*.h user/wifi/*.h) user/wifi/wifi_sup.c user/wifi/wlan_sec.c
NETD_OBJS = $(addprefix build/netd/,$(addsuffix .o,$(notdir $(NETD_ALL))))
WIFI_OBJS = $(addprefix build/wifi/,$(addsuffix .o,$(notdir $(WIFI_ALL))))
$(call compile,netd,$(NETD_ALL),NETD)
$(call compile,wifi,$(WIFI_ALL),NETD)
$(call program,dv-netd,$(NETD_OBJS))
$(call program,dv-wifi,$(WIFI_OBJS))
dv-netd: build/apps/dv-netd
dv-wifi: build/apps/dv-wifi
.PHONY: dv-netd dv-wifi
