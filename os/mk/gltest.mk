# mk/gltest.mk -- the package gl-test (not installed by default): dv-gltest, the "3D test" app, a window of the
# toolkit around glspin, the OpenGL check program.  build.dv's step `gltest` makes dv-gltest the same.
$(call compile,dvui,user/gltest/gltest,DVUI)
$(call program,dv-gltest,build/dvui/gltest.o $(DVUI_OBJS))
# glspin is built with the PC's gcc against musl's names only (user/glspin/build.sh); it opens Mesa with dlopen
build/apps/glspin: user/glspin/glspin.c user/glspin/build.sh
	@mkdir -p build/apps
	bash user/glspin/build.sh $@
apps: build/apps/glspin
