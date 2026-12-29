#!/bin/bash
# desk.sh -- the add-on nvidia-desk.ko (docs/nvidia.md, "The picture through the card"): our own files (and the card table nvdv_cards.c), compiled against
# NVIDIA's SDK headers (classes and controls) from the copy of its source, which is only read.  Not part of make or build.dv.
#   bash tools/nvidia/desk.sh          build/nvidia/nvidia-desk.ko (NVIDIA_OUT= for another folder)
set -e -o pipefail
cd "$(dirname "$0")/../.."
T=$PWD
SRC=${NVIDIA_SRC:-}
OUT=${NVIDIA_OUT:-$T/build/nvidia}
K=${KTREE:-$T}
[ -d "$SRC/src/common/sdk/nvidia/inc" ] || { echo "nvidia: no source of NVIDIA's driver at $SRC (NVIDIA_SRC=): nvidia-desk.ko is not built"; exit 0; }
[ "$K" != "$T" ] || [ -f kernel/kabi.h ] || make -s kernel/kabi.h
eval "$(make -s -f Makefile -f tools/nvidia/flags.mk nvidia-flags)"
A=$T/kernel/addons/nvidia; O=$OUT/desk
mkdir -p "$O"
I="-I$SRC/src/common/sdk/nvidia/inc -I$SRC/src/nvidia/arch/nvalloc/unix/include -I$SRC/src/common/inc"
for f in nvdesk nvdesk_fake nvdv_cards; do
    (cd "$K/kernel" && $NV_KCC $NV_KCFLAGS -Wall -Werror=implicit-function-declaration -Wno-unused-function $I -I"$A" -c "$A/$f.c" -o "$O/$f.o")
done
"$(gcc -print-prog-name=ld)" -r -o "$OUT/nvidia-desk.ko" "$O/nvdesk.o" "$O/nvdesk_fake.o" "$O/nvdv_cards.o"
(cd "$K" && python3 tools/lkimports.py "$OUT/nvidia-desk.ko" "$O/imports")
strip --strip-debug "$OUT/nvidia-desk.ko"
if objdump -d --no-show-raw-insn "$OUT/nvidia-desk.ko" | grep -qE '%(x|y|z)mm[0-9]|%st\b|%mm[0-9]'; then echo "nvidia: SSE or x87 in nvidia-desk.ko" >&2; exit 1; fi
echo "$OUT/nvidia-desk.ko, $(stat -c %s "$OUT/nvidia-desk.ko") bytes, for the kernel $(sed -n 's/.*KABI_HASH "\(.*\)"/\1/p' "$K/kernel/kabi.h")"
