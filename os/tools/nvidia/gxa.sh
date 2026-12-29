#!/bin/bash
# gxa.sh -- the add-on nvidia-gxa.ko (docs/gfxaccel.md, "NVIDIA"): our own files (and the card table nvdv_cards.c, and gfxaccel.c
# inside nvgxa.c), compiled against NVIDIA's SDK headers (classes and controls) from the copy of its source, which is only read.
# Not part of make or build.dv, like desk.sh.
#   bash tools/nvidia/gxa.sh          build/nvidia/nvidia-gxa.ko (NVIDIA_OUT= for another folder)
set -e -o pipefail
cd "$(dirname "$0")/../.."
T=$PWD
SRC=${NVIDIA_SRC:-}
OUT=${NVIDIA_OUT:-$T/build/nvidia}
K=${KTREE:-$T}
[ -d "$SRC/src/common/sdk/nvidia/inc" ] || { echo "nvidia: no source of NVIDIA's driver at $SRC (NVIDIA_SRC=): nvidia-gxa.ko is not built"; exit 0; }
[ "$K" != "$T" ] || [ -f kernel/kabi.h ] || make -s kernel/kabi.h
eval "$(make -s -f Makefile -f tools/nvidia/flags.mk nvidia-flags)"
A=$T/kernel/addons/nvidia; O=$OUT/gxa
mkdir -p "$O"
I="-I$SRC/src/common/sdk/nvidia/inc -I$SRC/src/nvidia/arch/nvalloc/unix/include -I$SRC/src/common/inc"
# DeviOS's cc speaks the GNU C that NVIDIA's headers test __GNUC__ for (attributes, long long), as tools/nvidia/cxxwrap.sh tells its c++
$NV_KCC --version 2>&1 | grep -q '^DeviOS cc' && I="$I -D__GNUC__=10 -D__GNUC_MINOR__=0"
for f in nvgxa nvgxa_eng nvgxa_sim nvgxa_fake nvdv_cards; do
    (cd "$K/kernel" && $NV_KCC $NV_KCFLAGS -Wall -Werror=implicit-function-declaration -Wno-unused-function $I -I"$A" -c "$A/$f.c" -o "$O/$f.o")
done
"$(gcc -print-prog-name=ld)" -r -o "$OUT/nvidia-gxa.ko" "$O/nvgxa.o" "$O/nvgxa_eng.o" "$O/nvgxa_sim.o" "$O/nvgxa_fake.o" "$O/nvdv_cards.o"
(cd "$K" && python3 tools/lkimports.py "$OUT/nvidia-gxa.ko" "$O/imports")
strip --strip-debug "$OUT/nvidia-gxa.ko"
if objdump -d --no-show-raw-insn "$OUT/nvidia-gxa.ko" | grep -qE '%(x|y|z)mm[0-9]|%st\b|%mm[0-9]'; then echo "nvidia: SSE or x87 in nvidia-gxa.ko" >&2; exit 1; fi
echo "$OUT/nvidia-gxa.ko, $(stat -c %s "$OUT/nvidia-gxa.ko") bytes, for the kernel $(sed -n 's/.*KABI_HASH "\(.*\)"/\1/p' "$K/kernel/kabi.h")"
