# mk/kgdb.mk -- package kgdb, dv-kgdb (user/kgdb/kgdb.h, its first comment): the kernel debugger's
# program, gdb's remote protocol over TCP for the add-on kgdb.ko.  `make kgdb` on the PC; build.dv's step `kgdb` in the OS.
KGDB_ALL = user/kgdb/kgdb_main user/kgdb/kgdb_rsp user/kgdb/kgdb_elf user/kgdb/kgdb_kern kernel/klib $(DVSYS_SRCS)
KGDB_CFLAGS = -Ikernel -Iuser/include -Iuser/kgdb
KGDB_HDRS = $(wildcard kernel/*.h user/include/*.h user/kgdb/*.h) kernel/addons/debug/kgdb_insn.c user/kgdb/kgdb_fake.c
KGDB_OBJS = $(addprefix build/kgdb/,$(addsuffix .o,$(notdir $(KGDB_ALL))))
$(call compile,kgdb,$(KGDB_ALL),KGDB)
$(call program,dv-kgdb,$(KGDB_OBJS))
kgdb: build/apps/dv-kgdb
.PHONY: kgdb
