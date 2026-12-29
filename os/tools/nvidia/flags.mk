# for tools/nvidia/build.sh: how the kernel's add-ons are compiled
.PHONY: nvidia-flags
nvidia-flags:
	@echo 'NV_KCC="$(KCC)"; NV_KCFLAGS="$(KCFLAGS) $(R3_CFLAGS) $(LM_CFLAGS) -D_LIBC_LIMITS_H_"'
