# mk/print.mk -- the package print: dv-print, DeviOS's own driverless printing (user/print, docs/printing.md): IPP Everywhere
# printers found by mDNS or added by address, PDF sent as it is, PWG raster through MuPDF's mutool (package mupdf-tools), its
# window `dv-print --dialog FILE`, on the toolkit with the fetcher's TLS for ipps.  `make dv-print` on the PC; build.dv's step
# `print` makes the same.
PRINT_ALL = $(addprefix user/print/,print pr_net pr_doc pr_dialog pr_core pr_serve) \
            $(TOOLKIT_SRCS) $(FETCH_SRCS) $(WINDOW_SRCS) $(DVSYS_SRCS) user/libdvsys/dvsys_net
PRINT_CFLAGS = -DUI_BACKEND_WAYLAND -DUI_CLIP_SHARED -DDV_RING3 -Ikernel -Iuser/include -Iuser/print
PRINT_HDRS = $(wildcard kernel/*.h user/include/*.h lib/*/*.h user/print/*.h)
PRINT_OBJS = $(addprefix build/print/,$(addsuffix .o,$(notdir $(PRINT_ALL))))
$(call compile,print,$(PRINT_ALL),PRINT)
$(call program,dv-print,$(PRINT_OBJS))
dv-print: build/apps/dv-print
.PHONY: dv-print
