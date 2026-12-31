#!/bin/bash
# build.sh -- NVIDIA's driver as DeviOS add-ons, from the source of its Linux driver (docs/nvidia.md).
#
#   bash tools/nvidia/build.sh look            build/nvidia/look/nvidia.ko: the first four steps, without NVIDIA's core
#   bash tools/nvidia/build.sh [all]           build/nvidia/nvidia.ko: the core and our layer
#
# NVIDIA's source is not part of DeviOS: NVIDIA_SRC=<folder of nvidia-620.85.02>.  Without
# it this says so and ends well, and nothing else of the build needs it.  The source is only read; it is built in
# NVIDIA_OBJ (default $TMPDIR/devios-nvidia/core), never in this tree.
# KTREE=<another tree of DeviOS, built>: for that kernel instead of this tree's (its kabi.h and headers; only read);
# the add-on then goes to NVIDIA_OUT, which has to be given.
set -e -o pipefail
cd "$(dirname "$0")/../.."
T=$PWD; what=${1:-all}
SRC=${NVIDIA_SRC:-}
OBJ=${NVIDIA_OBJ:-${TMPDIR:-/tmp}/devios-nvidia/core}
OUT=${NVIDIA_OUT:-$T/build/nvidia}
[ ! -e "$OUT/nvidia.ko" ] || [ -w "$OUT/nvidia.ko" ] || { echo "nvidia: $OUT/nvidia.ko is write-protected (for a real computer?): give another folder with NVIDIA_OUT" >&2; exit 1; }
K=${KTREE:-$T}
[ "$K" = "$T" ] || [ -n "$NVIDIA_OUT" ] || { echo "nvidia: KTREE needs NVIDIA_OUT" >&2; exit 1; }
[ "$K" != "$T" ] || [ -f kernel/kabi.h ] || make -s kernel/kabi.h
[ -f "$K/kernel/kabi.h" ] || { echo "nvidia: $K is not built (no kernel/kabi.h)" >&2; exit 1; }
eval "$(make -s -f Makefile -f tools/nvidia/flags.mk nvidia-flags)"       # NV_KCC, NV_KCFLAGS: how the kernel's add-ons are compiled
A=$T/kernel/addons/nvidia
cc1() { (cd "$K/kernel" && $NV_KCC $NV_KCFLAGS -D_LIBC_LIMITS_H_ -Wall -Werror=implicit-function-declaration "$@"); }

if [ "$what" = look ]; then
    mkdir -p "$OUT/look"
    for f in mod look cards; do cc1 -DNVDV_LOOK -c "$A/nvdv_$f.c" -o "$OUT/look/$f.o"; done
    "$(gcc -print-prog-name=ld)" -r -o "$OUT/look/nvidia.ko" "$OUT/look/mod.o" "$OUT/look/look.o" "$OUT/look/cards.o"
    (cd "$K" && python3 tools/lkimports.py "$OUT/look/nvidia.ko" "$OUT/look/imports")
    echo "$OUT/look/nvidia.ko for the kernel $(sed -n 's/.*KABI_HASH "\(.*\)"/\1/p' "$K/kernel/kabi.h")"
    exit 0
fi

if [ ! -d "$SRC/src/nvidia" ]; then
    echo "nvidia: no source of NVIDIA's driver at $SRC (NVIDIA_SRC=): nvidia.ko is not built"
    exit 0
fi
grep -q '^NVIDIA_VERSION *= *620\.85\.02' "$SRC/version.mk" || { echo "nvidia: $SRC is another version than 620.85.02" >&2; exit 1; }

# ---- the core: a copy with our patches, only the tables of our chips (GB20x, AD10x)
stamp=$(cat tools/nvidia/*.patch tools/nvidia/ourchips.py | sha256sum | cut -c1-16)
CORE=$OBJ/src/nvidia/_out/Linux_x86_64/nv-kernel.o
if [ ! -f "$CORE" ] || [ "$(cat "$OBJ/.stamp" 2>/dev/null)" != "$stamp" ]; then
    case "$OBJ" in "${TMPDIR:-/tmp}"/devios-nvidia/?*) ;; *) echo "nvidia: NVIDIA_OBJ has to be below ${TMPDIR:-/tmp}/devios-nvidia" >&2; exit 1;; esac
    rm -rf "$OBJ"
    mkdir -p "$OBJ/src" "$OBJ/kernel-open/common"
    cp "$SRC/version.mk" "$SRC/utils.mk" "$OBJ/"
    [ ! -f "$SRC/nv-compiler.sh" ] || cp "$SRC/nv-compiler.sh" "$OBJ/"
    python3 -c 'import shutil,sys; shutil.copytree(sys.argv[1], sys.argv[2], dirs_exist_ok=True, symlinks=True, ignore=shutil.ignore_patterns("_out", "nvidia-modeset"))' "$SRC/src" "$OBJ/src"   # (GNU tar -C on DeviOS cannot set the folders' modes)
    cp -r "$SRC/kernel-open/common/inc" "$OBJ/kernel-open/common/"
    chmod -R u+w "$OBJ"
    for p in tools/nvidia/*.patch; do (cd "$OBJ" && GIT_CEILING_DIRECTORIES=$(dirname "$(realpath "$OBJ")") git apply -p1 "$T/$p"); done
    grep -q os_dv_breathe "$OBJ/src/nvidia/arch/nvalloc/unix/src/os.c" || { echo "nvidia: the patches did not go in" >&2; exit 1; }
    python3 -I tools/nvidia/ourchips.py "$OBJ/src/nvidia"
    make -s -C "$OBJ/src/nvidia" -j"$(nproc)" TARGET_OS=Linux TARGET_ARCH=x86_64 CC=gcc HOST_CC=gcc LD="$(gcc -print-prog-name=ld)" AR="$(dirname "$(gcc -print-prog-name=ld)")/ar" OBJCOPY=$(dirname "$(gcc -print-prog-name=ld)")/objcopy > "$OBJ/build.log" 2>&1 || { tail -30 "$OBJ/build.log" >&2; exit 1; }
    echo "$stamp" > "$OBJ/.stamp"
fi
size "$CORE"
[ "$what" != core ] || exit 0

# ---- our layer, against NVIDIA's headers; then what the core still asks for: functions that say "not supported"
I="-I$OUT/o/inc -I$OBJ/src/nvidia/arch/nvalloc/unix/include -I$OBJ/src/nvidia/inc/kernel -I$OBJ/src/common/sdk/nvidia/inc -I$OBJ/src/common/shared/inc -I$OBJ/src/common/inc -I$OBJ/kernel-open/common/inc -DNV_KERNEL_INTERFACE_LAYER -DNVRM"
mkdir -p "$OUT/o/inc"
echo "#define __aligned(n) __attribute__((aligned(n)))" > "$OUT/o/inc/conftest.h"
pids=()
# NVIDIA's own bridge to UVM, with our small Linux (kernel/addons/nvidia/uvm)
N=$OUT/o/uvminc; rm -rf "$N"; mkdir -p "$N"
cp "$OBJ"/kernel-open/common/inc/*.h "$N/"; cp "$SRC/kernel-open/nvidia/nv_uvm_interface.c" "$OUT/o/"; rm -f "$N"/{nv-linux,conftest}.h; : > "$N/conftest.h"
cc1 -w -fno-strict-aliasing -fwrapv -fno-delete-null-pointer-checks -D__KERNEL__ -DNVRM -DNV_KERNEL_INTERFACE_LAYER -I"$A/uvm" -I"$A" -I"$N" -I"$SRC/kernel-open/nvidia" $(echo $I | sed "s#-I$OUT/o/inc##;s#-I$OBJ/kernel-open/common/inc##") \
    -c "$OUT/o/nv_uvm_interface.c" -o "$OUT/o/uvmif.o"
for f in mod look cards ctx os pages mem dev names start link fake test uvm kapi power heat acpi; do
    cc1 -D_GNU_SOURCE $I -Wno-unused-function -c "$A/nvdv_$f.c" -o "$OUT/o/$f.o" & pids+=($!)
done
for p in "${pids[@]}"; do wait "$p"; done
L=("$OUT/o/uvmif.o"); for f in mod look cards ctx os pages mem dev names start link fake test uvm kapi power heat acpi; do L+=("$OUT/o/$f.o"); done
"$(gcc -print-prog-name=ld)" -r -o "$OUT/o/most.o" "${L[@]}" "$CORE"
nm -u "$OUT/o/most.o" | awk '{print $2}' | sort > "$OUT/o/asked"
grep -ohE '\b(KX|KXA|UXE)\(\w+\)' "$K"/kernel/kexports*.c | sed 's/.*(\(.*\))/\1/' | sort -u > "$OUT/o/kernel"
comm -23 "$OUT/o/asked" "$OUT/o/kernel" > "$OUT/o/missing"
grep -vE '^(os_|nv_|libspdm_|nvswitch_|nvlink_)' "$OUT/o/missing" > "$OUT/o/strange" || true
[ ! -s "$OUT/o/strange" ] || { echo "nvidia: neither the kernel nor the layer has: $(tr '\n' ' ' < "$OUT/o/strange")" >&2; exit 1; }
python3 -I tools/nvidia/stubs.py "$OUT/o/stubs.c" "$OUT/o/missing" "$OBJ"/kernel-open/common/inc/{nv,os-interface}.h "$SRC/kernel-open/nvidia/internal_crypt_lib.h" \
    "$OBJ/src/common/nvswitch/interface/export_nvswitch.h" "$OBJ"/src/common/nvlink/interface/*.h
cc1 -w -c "$OUT/o/stubs.c" -o "$OUT/o/stubs.o"
"$(gcc -print-prog-name=ld)" -r -o "$OUT/nvidia.ko" "$OUT/o/most.o" "$OUT/o/stubs.o"
(cd "$K" && python3 tools/lkimports.py "$OUT/nvidia.ko" "$OUT/imports")
strip --strip-debug "$OUT/nvidia.ko"
# no program's registers in the kernel: the core must not use SSE, x87 or MMX
if objdump -d --no-show-raw-insn "$OUT/nvidia.ko" | grep -qE '%(x|y|z)mm[0-9]|%st\b|%mm[0-9]'; then echo "nvidia: SSE or x87 in nvidia.ko" >&2; exit 1; fi
size "$OUT/nvidia.ko"
s=$(stat -c %s "$OUT/nvidia.ko")
[ "$s" -lt 16777216 ] || { echo "nvidia: $s bytes, an add-on may have 16 MiB" >&2; exit 1; }
echo "$OUT/nvidia.ko, $s bytes, for the kernel $(sed -n 's/.*KABI_HASH "\(.*\)"/\1/p' "$K/kernel/kabi.h")"
