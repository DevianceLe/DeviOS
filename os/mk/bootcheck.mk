# mk/bootcheck.mk -- the boot's ring-3 check, /usr/bin/devios-bootcheck (user/bootcheck; static ELF64 with
# compiler/runtime.c, PROG_FORMAT=elf).  The kernel runs it at boot and logs "loader: returned code=0" when it
# exits 0.  `make bootcheck` on the PC; build.dv's step `bootcheck` in the OS.
BOOTCHECK_SRCS = user/bootcheck/bootcheck compiler/runtime
BOOTCHECK_CFLAGS = -Icompiler
BOOTCHECK_HDRS = compiler/rt.h
$(call compile,bootcheck,$(BOOTCHECK_SRCS),BOOTCHECK)
$(call program,bootcheck,build/bootcheck/bootcheck.o build/bootcheck/runtime.o)
bootcheck: build/apps/bootcheck
.PHONY: bootcheck
