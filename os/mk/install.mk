# mk/install.mk -- dv-install, the automatic installer (user/install/dv_install.c; its device is kernel/instdev.h, the
# kernel half kernel/install.c; package pkg-install), mkfs.ext4, mkfs.xfs and xfs_info (user/install/xfs_tools.c), and drive-to-ext4
# (user/install/to_ext4.c, package pkg-recovery: docs/ext4-root.md section 5).  The
# formatters are kernel/mkfs_ext4.c and kernel/mkfs_xfs.c, -DMKFS_RING3.  `make dv-install` on the PC; build.dv's step `install` in the OS.
INST_LSRCS = kernel/klib kernel/mkfs_xfs kernel/mkfs_ext4 $(DVSYS_SRCS)
INST_ALL = user/install/dv_install user/install/beside user/install/fatadd user/install/xfs_tools user/install/to_ext4 \
           kernel/crypto_sha256 $(INST_LSRCS)
INST_CFLAGS = -Ikernel -Iuser/include -Iuser/install -DMKFS_RING3
INST_HDRS = $(wildcard kernel/*.h user/include/*.h) user/install/beside.h
INST_LIB = $(addprefix build/install/,$(addsuffix .o,$(notdir $(INST_LSRCS))))
INST_OBJS = build/install/dv_install.o build/install/beside.o build/install/fatadd.o $(INST_LIB)
XFST_OBJS = build/install/xfs_tools.o $(INST_LIB)
TOE4_OBJS = build/install/to_ext4.o $(INST_LIB)
$(call compile,install,$(INST_ALL),INST)
$(call program,dv-install,$(INST_OBJS))
$(call program,mkfs.ext4 mkfs.xfs xfs_info,$(XFST_OBJS))
$(call program,drive-to-ext4,$(TOE4_OBJS))
dv-install: build/apps/dv-install
.PHONY: dv-install
