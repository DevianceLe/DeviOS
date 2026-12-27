# mk/solitaire.mk -- the package app-solitaire: dv-solitaire, Klondike patience with big cards and one-click moves
# (user/solitaire/solitaire.c), on the toolkit.  `make dv-solitaire` on the PC; build.dv's step `solitaire` makes the same.
SOLITAIRE_SRCS = user/solitaire/solitaire
SOLITAIRE_CFLAGS = $(DVUI_CFLAGS)
SOLITAIRE_HDRS = $(DVUI_HDRS)
SOLITAIRE_OBJS = $(addprefix build/solitaire/,$(addsuffix .o,$(notdir $(SOLITAIRE_SRCS))))
$(call compile,solitaire,$(SOLITAIRE_SRCS),SOLITAIRE)
$(call program,dv-solitaire,$(SOLITAIRE_OBJS) $(DVUI_OBJS))
dv-solitaire: build/apps/dv-solitaire
.PHONY: dv-solitaire
