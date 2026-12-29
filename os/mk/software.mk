# mk/software.mk -- dv-software, the updater and the Software app as one program (package app-software).  It is the
# update daemon the kernel starts at boot (`dv-software --daemon`: the feed, automatic mode, the restart offer), the
# Software window (no arguments, app id `update`) and the commands devios-update, pkg and apk (`dv-software
# devios-update ...`; /usr/bin/devios-update, pkg and apk are two-line scripts that run it).  `make dv-software` on
# the PC; build.dv's step `software` in the OS.
#
# The updater is kernel/update.c (the core's kernel/modtrust.c needs its manifest parser and signature check too),
# lib/pkg/ is the package code, both built here with -DUPD_RING3; the window is in user/software/.  The kernel
# primitives they need (the boot area, kernel slots, the core swap, live patches, modules, the session, the tray,
# the log) go through /dev/dvupdate (kernel/addons/update/devupd.c, protocol kernel/devupd.h), in
# user/software/sw_kapi.c.
# own, own_rec: an update goes in over the owner's own builds (apps/keeper/own.h).  sw_check has pkg.c in it (through user/recovery/rec_pkg.c, Recovery's check and repair)
SW_ALL = $(addprefix user/software/,sw_main sw_kapi sw_hist sw_hold sw_lxkeep sw_back sw_check sw_live sw_window sw_ui sw_pg_updates \
           sw_pg_history sw_progs sw_names sw_pg_programs) \
         kernel/update kernel/update_notes lib/pkg/apk lib/pkg/apk_put lib/pkg/apk_after lib/pkg/apk_want lib/pkg/apk_fmt lib/pkg/trees lib/pkg/efi \
         apps/keeper/own apps/keeper/own_rec lib/net/browser_cmd $(TOOLKIT_SRCS) $(FETCH_SRCS) $(WINDOW_SRCS) $(DVSYS_SRCS) user/libdvsys/dvsys_net
SW_CFLAGS = -DUI_BACKEND_WAYLAND -DUI_CLIP_SHARED -DDV_RING3 -DUPD_RING3 -Ikernel -Iuser/include -Iuser/software -Iapps/keeper
SW_HDRS = apps/keeper/own.h $(wildcard kernel/*.h user/include/*.h lib/*/*.h user/software/*.h) lib/pkg/pkg.c user/recovery/rec_pkg.c user/recovery/rec_older.c user/recovery/rec.h
SW_OBJS = $(addprefix build/software/,$(addsuffix .o,$(notdir $(SW_ALL))))
$(call compile,software,$(SW_ALL),SW)
$(SW_OBJS): | kernel/kabi.h          # update.c needs it, and in a fresh folder it is not there yet
# Settings > Updates says some of Software's words
build/term/settings/pg_updates.o: user/software/sw_words.h
$(call program,dv-software,$(SW_OBJS))
dv-software: build/apps/dv-software
.PHONY: dv-software
