# mk/jellyfin.mk -- package app-jellyfin, Jellyfin the media server (user/jellyfin, docs/jellyfin.md): dv-jellyfin, the service that keeps Alpine's
# Jellyfin running.  `make jellyfin` on the PC; build.dv's step `jellyfin` in the OS.
JELLYFIN_ALL = user/jellyfin/jf_main kernel/klib $(DVSYS_SRCS)
JELLYFIN_CFLAGS = -Ikernel -Iuser/include
JELLYFIN_HDRS = $(wildcard kernel/*.h user/include/*.h)
JELLYFIN_OBJS = $(addprefix build/jellyfin/,$(addsuffix .o,$(notdir $(JELLYFIN_ALL))))
$(call compile,jellyfin,$(JELLYFIN_ALL),JELLYFIN)
$(call program,dv-jellyfin,$(JELLYFIN_OBJS))
jellyfin: build/apps/dv-jellyfin
.PHONY: jellyfin
