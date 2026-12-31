#!/bin/bash
# drm.sh -- nvdrm: the add-on nvidia-drm.ko (docs/nvidia-drm.md): nouveau's DRM interface over NVIDIA's core, for Mesa's
# NVK.  Our own files (and the card table nvdv_cards.c), compiled against NVIDIA's SDK headers from the copy of its source, which is
# only read.  Not part of make or build.dv, like gxa.sh and desk.sh.
#   bash tools/nvidia/drm.sh          build/nvidia/nvidia-drm.ko (NVIDIA_OUT= for another folder)
set -e -o pipefail
cd "$(dirname "$0")/../.."
T=$PWD
SRC=${NVIDIA_SRC:-}
OUT=${NVIDIA_OUT:-$T/build/nvidia}
K=${KTREE:-$T}
[ -d "$SRC/src/common/sdk/nvidia/inc" ] || { echo "nvidia: no source of NVIDIA's driver at $SRC (NVIDIA_SRC=): nvidia-drm.ko is not built"; exit 0; }
[ "$K" != "$T" ] || [ -f kernel/kabi.h ] || make -s kernel/kabi.h
eval "$(make -s -f Makefile -f tools/nvidia/flags.mk nvidia-flags)"
A=$T/kernel/addons/nvidia; O=$OUT/drm
G=${GPUDRI:-$K/kernel/addons/gpu}             # gpudri.c (and gpudri.h beside it, or in kernel/): the nodes every card shares
[ -f "$G/gpudri.c" ] || { echo "nvidia: no gpudri.c at $G (GPUDRI=): nvidia-drm.ko is not built" >&2; exit 1; }
mkdir -p "$O"
I="-I$SRC/src/common/sdk/nvidia/inc -I$SRC/src/nvidia/arch/nvalloc/unix/include -I$SRC/src/common/inc"
$NV_KCC --version 2>&1 | grep -q '^DeviOS cc' && I="$I -D__GNUC__=10 -D__GNUC_MINOR__=0"
for f in nvdrm nvdrm_rm nvdv_cards; do
    (cd "$K/kernel" && $NV_KCC $NV_KCFLAGS -Wall -Werror=implicit-function-declaration -Wno-unused-function $I -I"$A" -I"$G" -c "$A/$f.c" -o "$O/$f.o")
done
"$(gcc -print-prog-name=ld)" -r -o "$OUT/nvidia-drm.ko" "$O/nvdrm.o" "$O/nvdrm_rm.o" "$O/nvdv_cards.o"
(cd "$K" && python3 tools/lkimports.py "$OUT/nvidia-drm.ko" "$O/imports")
strip --strip-debug "$OUT/nvidia-drm.ko"
if objdump -d --no-show-raw-insn "$OUT/nvidia-drm.ko" | grep -qE '%(x|y|z)mm[0-9]|%st\b|%mm[0-9]'; then echo "nvidia: SSE or x87 in nvidia-drm.ko" >&2; exit 1; fi
echo "$OUT/nvidia-drm.ko, $(stat -c %s "$OUT/nvidia-drm.ko") bytes, for the kernel $(sed -n 's/.*KABI_HASH "\(.*\)"/\1/p' "$K/kernel/kabi.h")"
