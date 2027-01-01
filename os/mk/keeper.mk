# mk/keeper.mk -- dv-keeper, DeviBuilder's keeper (apps/keeper, docs/keeper.md; kp_int.h says which file does what).  It becomes
# /usr/bin/dv-builder: it asks the owner, does what needs a right, and starts the window (dv-builder, mk/chat.mk) behind the fence, or outside it when the owner switched that on.
# kp_pipe is in the window too.  own and own_rec, the record of the owner's own builds (own.h), are also in dv-software, dv-recovery
# and appkit, each built with that program's own flags.
KEEPER_SRCS = $(addprefix apps/keeper/,kp_main kp_ver kp_ask kp_os kp_card kp_facts kp_find kp_pic kp_job kp_pipe own_rec own own_conf kp_talks kp_diag kp_folders)
KP_CFLAGS = -DUI_BACKEND_WAYLAND -Iapps/keeper -Iapps/actions -Iapps/chat -Ikernel -Iuser/include
KP_HDRS = $(wildcard apps/keeper/*.h apps/actions/*.h apps/chat/*.h kernel/*.h user/include/*.h)
KEEPER_OBJS = $(addprefix build/keeper/,$(addsuffix .o,$(notdir $(KEEPER_SRCS)))) build/chat/chat_net.o build/chat/chat_util.o
$(call compile,keeper,$(KEEPER_SRCS),KP)
$(call program,dv-keeper,$(KEEPER_OBJS) $(ACT_OBJS) $(DVUI_OBJS))
dv-keeper: build/apps/dv-keeper
.PHONY: dv-keeper
