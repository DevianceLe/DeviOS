#!/bin/bash
# heads.sh -- the add-on nvidia-heads.ko (docs/multi-monitor.md): NVIDIA's nvidia-modeset core built from the copy of its open
# source, with our layer (nvkms_os.c) and our KAPI client (nvheads.c).  Not part of make or build.dv.
#   bash tools/nvidia/heads.sh          build/nvidia/nvidia-heads.ko (NVIDIA_OUT= for another folder)
#   bash tools/nvidia/heads.sh core     only NVIDIA's nv-modeset-kernel.o
# NVIDIA's source is only read (NVIDIA_SRC=); it is copied and built in NVIDIA_KMS (default $TMPDIR/devios-nvidia/modeset).
# The copy gets one change: the struct member "or" is called "or_" (a C++ operator name; g++ is given -fno-operator-names,
# DeviOS's C++ compiler has no such switch).  Its C files are built with gcc (as nvidia.ko's core), its C++ files with DeviOS's
# own c++ (tools/nvidia/cxxwrap.sh), as NVIDIA's own Makefile lists them.
set -e -o pipefail
cd "$(dirname "$0")/../.."
T=$PWD; what=${1:-all}
SRC=${NVIDIA_SRC:-}
KMS=${NVIDIA_KMS:-${TMPDIR:-/tmp}/devios-nvidia/modeset}
OUT=${NVIDIA_OUT:-$T/build/nvidia}
K=${KTREE:-$T}
[ -d "$SRC/src/nvidia-modeset" ] || { echo "nvidia: no source of NVIDIA's driver at $SRC (NVIDIA_SRC=): nvidia-heads.ko is not built"; exit 0; }
grep -q '^NVIDIA_VERSION *= *620\.85\.02' "$SRC/version.mk" || { echo "nvidia: $SRC is another version than 620.85.02" >&2; exit 1; }
# GNU binutils for the core (DeviOS's own ld makes no relocatable objects); gcc finds its own as and ld
BU=$(dirname "$(gcc -print-prog-name=ld)")
LDR=$BU/ld; [ -x "$LDR" ] || LDR=ld
OBJCOPY=$BU/objcopy; [ -x "$OBJCOPY" ] || OBJCOPY=objcopy
NM=$BU/nm; [ -x "$NM" ] || NM=nm

# ---- NVIDIA's core: the copy, then its own Makefile
stamp=$( (cat "$SRC/version.mk"; cat tools/nvidia/cxxwrap.sh; echo or-rename-1) | sha256sum | cut -c1-16)
CORE=$KMS/src/nvidia-modeset/_out/Linux_x86_64/nv-modeset-kernel.o
if [ ! -f "$CORE" ] || [ "$(cat "$KMS/.stamp" 2>/dev/null)" != "$stamp" ]; then
    case "$KMS" in "${TMPDIR:-/tmp}"/devios-nvidia/?*) ;; *) echo "nvidia: NVIDIA_KMS has to be below ${TMPDIR:-/tmp}/devios-nvidia" >&2; exit 1;; esac
    rm -rf "$KMS"
    mkdir -p "$KMS/src/nvidia/arch/nvalloc/unix"
    cp "$SRC/version.mk" "$SRC/utils.mk" "$KMS/"
    [ ! -f "$SRC/nv-compiler.sh" ] || cp "$SRC/nv-compiler.sh" "$KMS/"
    cp -r "$SRC/src/common" "$SRC/src/nvidia-modeset" "$KMS/src/"
    cp -r "$SRC/src/nvidia/arch/nvalloc/unix/include" "$KMS/src/nvidia/arch/nvalloc/unix/"
    cp -r "$SRC/src/nvidia/interface" "$KMS/src/nvidia/"
    chmod -R u+w "$KMS"
    rm -rf "$KMS/src/nvidia-modeset/_out"
    n=0
    for f in $(grep -rlE '(\.|->)or\b|\}\s*or;' "$KMS/src/nvidia-modeset" "$KMS/src/common"); do
        sed -i -E 's/(\.|->)or\b/\1or_/g; s/\}(\s*)or;/}\1or_;/' "$f"; n=$((n + 1))
    done
    [ "$n" -gt 5 ] || { echo "nvidia: the member \"or\" was not found where it was in 620.85.02" >&2; exit 1; }
    (cd "$KMS/src/nvidia-modeset" && make -j"$(nproc)" TARGET_OS=Linux TARGET_ARCH=x86_64 CC=gcc CXX="$T/tools/nvidia/cxxwrap.sh" \
        LD="$LDR" OBJCOPY="$OBJCOPY" > "$KMS/build.log" 2>&1) || { grep -v '^ \[' "$KMS/build.log" | tail -30 >&2; exit 1; }
    [ -f "$CORE" ] || { echo "nvidia: NVIDIA's Makefile ended without nv-modeset-kernel.o" >&2; exit 1; }
    echo "$stamp" > "$KMS/.stamp"
fi
[ "$what" != core ] || { ls -la "$CORE"; exit 0; }

# ---- our two files and the card table, against the copy's headers; then all of it into one add-on
[ "$K" != "$T" ] || [ -f kernel/kabi.h ] || make -s kernel/kabi.h
eval "$(make -s -f Makefile -f tools/nvidia/flags.mk nvidia-flags)"     # NV_KCFLAGS: the add-ons' flags; compiled with gcc (NVH_CC=), as NVIDIA's headers want
A=$T/kernel/addons/nvidia; O=$OUT/heads
mkdir -p "$O"
S=$KMS/src
I="-I$S/nvidia-modeset/os-interface/include -I$S/nvidia-modeset/kapi/interface -I$S/nvidia-modeset/interface -I$S/common/sdk/nvidia/inc
   -I$S/common/unix/common/inc -I$S/common/inc -I$S/common/shared/inc -I$S/nvidia/arch/nvalloc/unix/include -I$A"
for f in nvheads nvkms_os nvdv_cards; do
    (cd "$K/kernel" && ${NVH_CC:-gcc} $NV_KCFLAGS -D_LIBC_LIMITS_H_ -Wall -Werror=implicit-function-declaration -Wno-unused-function $I -c "$A/$f.c" -o "$O/$f.o")
done
# the console memory as a KAPI object (nvheads_con.c): NVIDIA's flags and headers only, as NVIDIA's Makefile compiles the KAPI
(cd "$S/nvidia-modeset" && gcc -O2 -std=gnu11 -Wall -Wno-unused-parameter -DNV_LINUX -DNV_X86_64 -DNV_ARCH_BITS=64 -DNDEBUG -D_LANGUAGE_C -D__NO_CTYPE \
    -DNV_CPU_INTRINSICS_KERNEL -DNVT_USE_NVKMS -DNV_SMG_IN_NVKMS -include ../common/sdk/nvidia/inc/cpuopsys.h \
    -I ../common/sdk/nvidia/inc -I ../common/sdk/nvidia/inc/hw -I ../common/shared/inc -I ../common/inc -I ../common/unix/common/utils/interface \
    -I ../common/unix/common/inc -I ../common/modeset -I os-interface/include -I kapi/interface -I ../nvidia/arch/nvalloc/unix/include \
    -I interface -I include -I kapi/include -I generated -I ../common/unix/nvidia-push/interface -I ../common/unix/nvidia-3d/interface \
    -I ../common/unix/nvidia-push/include -I ../common/unix/nvidia-3d/include -I ../common/unix/xzminidec/interface -I ../common/unix/nvidia-headsurface \
    -I src/shaders -I ../common/displayport/inc -I ../common/inc/displayport -I ../common/softfloat/nvidia -I ../common/softfloat/source/include -DNV_PUSH_IN_KERNEL \
    -msoft-float -mno-red-zone -mcmodel=kernel -mgeneral-regs-only -fno-pic -fno-common -ffreestanding -fno-stack-protector \
    -c "$A/nvheads_con.c" -o "$O/nvheads_con.o")
"$LDR" -r --force-group-allocation -o "$OUT/nvidia-heads.ko" "$O/nvheads.o" "$O/nvheads_con.o" "$O/nvkms_os.o" "$O/nvdv_cards.o" "$CORE"
"$NM" -u "$OUT/nvidia-heads.ko" | awk '{print $2}' | sort > "$O/asked"
(cd "$K" && python3 tools/lkimports.py "$OUT/nvidia-heads.ko" "$O/imports")
strip --strip-debug "$OUT/nvidia-heads.ko"
if objdump -d --no-show-raw-insn "$OUT/nvidia-heads.ko" | grep -qE '%(x|y|z)mm[0-9]|%st\b|%mm[0-9]'; then echo "nvidia: SSE or x87 in nvidia-heads.ko" >&2; exit 1; fi
s=$(stat -c %s "$OUT/nvidia-heads.ko")
[ "$s" -lt 16777216 ] || { echo "nvidia: $s bytes, an add-on may have 16 MiB" >&2; exit 1; }
echo "$OUT/nvidia-heads.ko, $s bytes, $(wc -l < "$O/asked") imports, for the kernel $(sed -n 's/.*KABI_HASH "\(.*\)"/\1/p' "$K/kernel/kabi.h")"
