# mk/apps.mk -- the apps that are one source file on the toolkit's objects (DVUI_OBJS, mk/lib.mk).  `make apps` on the PC; build.dv's step `apps` in the OS.  Static ELF64 programs on the
# Linux system calls only (PROG_FORMAT=elf).
# the app NAME is DVUI_SRC_NAME with a main() under UI_BACKEND_WAYLAND; it becomes /usr/bin/dv-NAME
DVUI_APPS = gallery editor files viewer about camera vm
DVUI_SRC_gallery = user/gallery/ui_gallery
DVUI_SRC_editor = user/editor/editor
DVUI_SRC_files = user/files/tracker
# one program, two apps (apps.c picks by its name); the Text Viewer is part of the Editor now
DVUI_SRC_viewer = user/about/apps
DVUI_SRC_about = user/about/apps
DVUI_SRC_camera = user/camera/camera
DVUI_SRC_vm = user/vm/vm
DVUI_APPSRCS = $(sort $(foreach a,$(DVUI_APPS),$(DVUI_SRC_$(a))))
# what only one app links: DVUI_XSRCS the sources, DVUI_X_NAME the objects
DVUI_XSRCS = kernel/uvc_parse user/libdvui/uvc_ring3 user/vm/vm_conf user/vm/vm_run user/vm/vm_off user/files/fcopy
DVUI_X_camera = build/dvui/uvc_parse.o build/dvui/uvc_ring3.o
DVUI_X_vm = build/dvui/vm_conf.o build/dvui/vm_run.o build/dvui/vm_off.o
DVUI_X_files = build/dvui/fcopy.o

$(call compile,dvui,$(DVUI_XSRCS) $(DVUI_APPSRCS),DVUI)
$(foreach a,$(DVUI_APPS),$(call program,dv-$(a),build/dvui/$(notdir $(DVUI_SRC_$(a))).o $(DVUI_X_$(a)) $(DVUI_OBJS)))
