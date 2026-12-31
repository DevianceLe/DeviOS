# mk/chat.mk -- dv-builder, DeviBuilder's window (apps/builder), with the conversation it shares from apps/chat, and the
# administrative actions (apps/actions, docs/actions.md), which mk/keeper.mk links.  chat.h and builder.h list their files; the
# conversation (chat_view, chat_talk, chat_util) is the same object in both.  DeviBuilder's window runs behind the fence (unless the owner switched that off) as
# /usr/lib/devibuilder/dv-builder and asks the keeper (mk/keeper.mk) for everything that needs a right: no network, no actions in it.  Chat runs on /dev/dvsession (the session's window protocol, which the
# bubble's slide needs), DeviBuilder is an ordinary toolkit window; both link the toolkit's objects (mk/lib.mk).
# `make dv-builder` on the PC; build.dv's step `chat` in the OS.
CHAT_SHARED = $(addprefix apps/chat/,chat_view chat_gui chat_talk chat_net chat_util)
# The chat bubble app (dv-chat) is gone: DeviBuilder does what it did. Its talk stays here.
CHAT_SRCS = $(CHAT_SHARED)
BUILDER_SRCS = $(addprefix apps/builder/,dv-builder bld_looks bld_link bld_self bld_model bld_ask bld_attach bld_view bld_side bld_chview bld_about \
                 bld_aboutos bld_spec bld_tools bld_calls bld_lookup bld_files bld_build bld_osbuild bld_run bld_look bld_letters bld_fence bld_proj bld_changes bld_steps bld_cmds bld_undo bld_todo bld_gui bld_chat bld_sess)
CHAT_CFLAGS = -DUI_BACKEND_WAYLAND -Iapps/chat -Iapps/actions -Iapps/keeper -Ikernel -Iuser/include
CHAT_HDRS = $(wildcard kernel/*.h user/include/*.h apps/chat/*.h apps/builder/*.h apps/keeper/*.h apps/actions/*.h)
CHAT_OBJS = $(addprefix build/chat/,$(addsuffix .o,$(notdir $(CHAT_SRCS))))
BUILDER_OBJS = $(addprefix build/chat/,$(addsuffix .o,$(notdir $(BUILDER_SRCS)) chat_view chat_gui chat_talk chat_util)) build/keeper/kp_pipe.o
$(call compile,chat,$(CHAT_SRCS) $(BUILDER_SRCS),CHAT)

ACT_SRCS = $(addprefix apps/actions/,act_table act_never act_full act_shell act_card act_run)
ACT_CFLAGS = -DUI_BACKEND_WAYLAND -Iapps/actions -Iapps/chat -Iapps/builder -Ikernel -Iuser/include
ACT_HDRS = $(CHAT_HDRS)
ACT_OBJS = $(addprefix build/actions/,$(addsuffix .o,$(notdir $(ACT_SRCS)) crypto_sha256))
$(call compile,actions,$(ACT_SRCS) apps/actions/dv-actions,ACT,-DACT_BUILDER)
$(call compile,actions,kernel/crypto_sha256,ACT)

$(call program,dv-builder,$(BUILDER_OBJS) $(DVUI_OBJS))
dv-builder: build/apps/dv-builder
# `make dv-actions`: the actions' command line for tests, in build/actions/ and never in build/apps/ (it approves its
# own cards, so it is not shipped); secret_path, secret_text and redact are the keeper's
ACT_T_OBJS = build/actions/dv-actions.o build/chat/chat_util.o build/keeper/kp_facts.o build/keeper/kp_pic.o
build/actions/dv-actions: $(ACT_OBJS) $(ACT_T_OBJS) $(DVUI_OBJS)
	$(LD) -static -e _start $^ -o $@
dv-actions: build/actions/dv-actions
.PHONY: dv-builder dv-actions
