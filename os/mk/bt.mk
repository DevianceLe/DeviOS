# mk/bt.mk -- package pkg-bluetooth: dvbt, DeviOS's Bluetooth (user/bt, docs/bluetooth.md): the daemon that holds the controller
# (/dev/hciN from the btusb add-on) and does Intel's firmware download, HCI, LE scanning and connections, L2CAP and the GATT client;
# and its command line tool (scan, services, read, write, listen).  The Python module bleak (data/usr/lib/python3/bleak) talks to it.
# `make dvbt` on the PC; build.dv's step `bt` in the OS.
BT_ALL = user/bt/dvbt user/bt/bt_hci user/bt/bt_att user/bt/bt_intel kernel/klib $(DVSYS_SRCS)
BT_CFLAGS = -Ikernel -Iuser/include -Iuser/bt
BT_HDRS = $(wildcard kernel/*.h user/include/*.h user/bt/*.h)
BT_OBJS = $(addprefix build/bt/,$(addsuffix .o,$(notdir $(BT_ALL))))
$(call compile,bt,$(BT_ALL),BT)
$(call program,dvbt,$(BT_OBJS))
dvbt: build/apps/dvbt
.PHONY: dvbt
