# mk/buildtool.mk -- DeviOS's build tool (package pkg-build): user/build/dvmake.c (the build-file runner's portable
# core, also hostmake's on the PC), dvpatch.c (the core-patch maker) and dvbuild.c (the OS host: `dvmake`,
# `devios-rebuild`, the selfbuild=1 mode that the add-on selfbuild starts).  One program under two names:
# build/apps/devios-rebuild is a copy of build/apps/dvmake (the name it starts by picks the mode).  `make dvmake` on
# the PC; build.dv's step `build` in the OS.
DVB_ALL = user/build/dvbuild user/build/dvmake user/build/dvpatch kernel/klib lib/ui/inflate $(DVSYS_SRCS)
DVB_CFLAGS = -Ikernel -Iuser/include -Iuser/build
DVB_HDRS = $(wildcard kernel/*.h user/include/*.h user/build/*.h) kernel/kabi_canon.c
DVB_OBJS = $(addprefix build/dvbuild/,$(addsuffix .o,$(notdir $(DVB_ALL))))
$(call compile,dvbuild,$(DVB_ALL),DVB)
$(call program,dvmake,$(DVB_OBJS))
build/apps/devios-rebuild: build/apps/dvmake
	cp $< $@
dvmake: build/apps/dvmake build/apps/devios-rebuild
apps: build/apps/devios-rebuild
# the PC-built builder OS (the release tool's bootstrap) needs the build tool on its disk
SB_PROGS += build/apps/dvmake=/usr/bin/dvmake build/apps/devios-rebuild=/usr/bin/devios-rebuild
selfbuild-bootstrap: build/apps/dvmake build/apps/devios-rebuild
.PHONY: dvmake
