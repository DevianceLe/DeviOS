# Doom for DeviOS: `make` builds dv-doom, a static x86-64 program on the Linux system calls, integer instructions only
CF = -m64 -ffreestanding -nostdlib -fno-stack-protector -fno-pic -mcmodel=small -mno-red-zone -mgeneral-regs-only -fno-omit-frame-pointer \
     -fno-asynchronous-unwind-tables -fno-builtin -O2 -fno-tree-loop-distribute-patterns -DCC_HAVE_OPT -DRT_ABI_LINUX -fcommon -fwrapv \
     -fno-strict-aliasing -ffunction-sections -fdata-sections -Idv/include -Idv -Isrc
DV = dv/dv-doom.c dv/dv_io.c dv/libc.c
LIB = devios/user/libdvwl/dvwl.c devios/user/libdvwl/dvwl_protocols.c devios/user/libdvsys/dvsys_linux.c devios/user/libdvsys/dvsys_heap.c devios/user/libdvsys/dvsys_kapi.c devios/kernel/klib.c
SRC = $(wildcard src/*.c)
O = $(patsubst %.c,build/%.o,$(DV) $(SRC) $(LIB))
dv-doom: $(O)
	ld -static --gc-sections -s -e _start $(O) -o $@
build/src/%.o: src/%.c
	@mkdir -p $(@D)
	$(CC) $(CF) -w -c $< -o $@
build/devios/kernel/klib.o: CF += -DUI_BACKEND_WAYLAND
build/%.o: %.c
	@mkdir -p $(@D)
	$(CC) $(CF) -Idevios/kernel -Idevios/user/include -c $< -o $@
clean:
	rm -rf build dv-doom
