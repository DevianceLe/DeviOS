# mk/smbd.mk -- package smb-share, dv-smbd (docs/smbd.md; user/smbd/smbd.h, its first comment): DeviOS's own read-only guest SMB2/3
# server, this computer's folders as network shares (/etc/devios/shares).  `make smbd` on the PC; build.dv's step `smbd` in the OS.
SMBD_ALL = user/smbd/smbd_main user/smbd/smbd_proto user/smbd/smbd_auth user/smbd/smbd_fs kernel/klib $(DVSYS_SRCS)
SMBD_CFLAGS = -Ikernel -Iuser/include -Iuser/smbd
SMBD_HDRS = $(wildcard kernel/*.h user/include/*.h user/smbd/*.h)
SMBD_OBJS = $(addprefix build/smbd/,$(addsuffix .o,$(notdir $(SMBD_ALL))))
$(call compile,smbd,$(SMBD_ALL),SMBD)
$(call program,dv-smbd,$(SMBD_OBJS))
smbd: build/apps/dv-smbd
.PHONY: smbd
