# mk/recovery.mk -- dv-recovery, the Recovery screen (user/recovery/, package pkg-recovery;
# docs/recovery.md): the updater's own code inside (update.c, pkg.c and what they need, as mk/software.mk
# builds them) and the toolkit's drawing, but no windows.  `make dv-recovery` on the PC; build.dv's step `recovery`
# in the OS.
# own, own_rec: the owner's own builds go out again (apps/keeper/own.h)
REC_ALL = $(addprefix user/recovery/,rec_main rec_ui rec_ops rec_pkg rec_drive rec_move rec_keeplog rec_stub rec_undo) \
          $(addprefix user/software/,sw_kapi sw_hist sw_live) \
          apps/keeper/own apps/keeper/own_rec apps/keeper/own_conf kernel/update kernel/update_notes lib/pkg/apk_want lib/pkg/apk_fmt \
          lib/ui/ui_gfx kernel/ui_app kernel/font_data lib/ui/font_pack lib/ui/font_tt lib/ui/font_fb lib/ui/img_png lib/ui/inflate kernel/klib kernel/clock $(FETCH_SRCS) \
          user/libdvui/ui_ring3 $(DVSYS_SRCS) user/libdvsys/dvsys_net
REC_CFLAGS = -DUI_BACKEND_WAYLAND -DDV_RING3 -DUPD_RING3 -Ikernel -Iuser/include -Iuser/software -Iuser/recovery -Iapps/keeper
REC_HDRS = apps/keeper/own.h $(wildcard kernel/*.h user/include/*.h lib/*/*.h user/software/*.h user/recovery/*.h) user/recovery/rec_older.c
REC_OBJS = $(addprefix build/recovery/,$(addsuffix .o,$(notdir $(REC_ALL))))
$(call compile,recovery,$(REC_ALL),REC)
build/recovery/rec_pkg.o: lib/pkg/pkg.c
$(REC_OBJS): | kernel/kabi.h          # update.c needs it, and in a fresh folder it is not there yet
$(call program,dv-recovery,$(REC_OBJS))
dv-recovery: build/apps/dv-recovery
.PHONY: dv-recovery
