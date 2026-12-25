#!/bin/sh
# build the Wayland demo client (apps/wldemo/wldemo.c) on the PC,
# twice, into OUTDIR (default build/wldemo-pc):
#   wldemo.hostcc  compiled by compiler/hostcc, the OS's own C compiler
#   wldemo.gcc     compiled by gcc (with -Wall -Wextra on wldemo.c)
# Both link with compiler/runtime.c (-DRT_ABI_LINUX) the way the OS links its
# programs (ld -static -e _start): static ELF64s at 0x400000 on Linux system
# calls, so they run on the PC as well as in DeviOS.
set -e
here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../.." && pwd)
out=${1:-build/wldemo-pc}
mkdir -p "$out"

# the Makefile's PCFLAGS (without -DCC_HAVE_OPT, which only the compiler uses) + PROG_CFLAGS
FLAGS="-m64 -ffreestanding -nostdlib -fno-stack-protector -fno-pic -mcmodel=small -mno-red-zone \
-mgeneral-regs-only -fno-omit-frame-pointer -fno-asynchronous-unwind-tables -fno-builtin \
-O2 -fno-tree-loop-distribute-patterns -DRT_ABI_LINUX"

[ -x "$top/compiler/hostcc" ] || make -C "$top" -s compiler/hostcc

for cc in hostcc gcc; do
    if [ "$cc" = hostcc ]; then CC="$top/compiler/hostcc"; WARN=""; else CC=gcc; WARN="-Wall -Wextra"; fi
    "$CC" $FLAGS -c "$top/compiler/runtime.c" -o "$out/runtime.$cc.o"
    "$CC" $FLAGS $WARN -c "$here/wldemo.c" -o "$out/wldemo.$cc.o"
    ld -static -e _start "$out/wldemo.$cc.o" "$out/runtime.$cc.o" -o "$out/wldemo.$cc"
    echo "built $out/wldemo.$cc"
done
