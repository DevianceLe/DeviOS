# mk/devbuild.mk -- /usr/bin/dv-build (user/devbuild, package devtools, docs/compile-on-devios.md): builds one source file or a
# folder (Makefile, CMake, Meson, configure, Cargo, Go, npm, Python) with the tools that work on this computer, says what it does in
# plain words, and runs the result with --run.
# `make devbuild` on the PC; build.dv's step `devbuild` in the OS.
DVBLD_LSRCS = kernel/klib $(DVSYS_SRCS)
DVBLD_ALL = user/devbuild/devbuild $(DVBLD_LSRCS)
DVBLD_CFLAGS = -Ikernel -Iuser/include
DVBLD_HDRS = $(wildcard kernel/*.h user/include/*.h)
DVBLD_OBJS = $(addprefix build/devbuild/,$(addsuffix .o,$(notdir $(DVBLD_ALL))))
$(call compile,devbuild,$(DVBLD_ALL),DVBLD)
$(call program,dv-build,$(DVBLD_OBJS))
devbuild: build/apps/dv-build
.PHONY: devbuild
