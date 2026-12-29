#!/bin/bash
# uvm.sh -- NVIDIA's memory module UVM as the add-on nvidia-uvm.ko (docs/nvidia-uvm.md); after build.sh all, same settings.
#   bash tools/nvidia/uvm.sh [syntax]      syntax: only try all files and count what is missing
set -e -o pipefail
cd "$(dirname "$0")/../.."
T=$PWD
SRC=${NVIDIA_SRC:-}
OBJ=${NVIDIA_OBJ:-${TMPDIR:-/tmp}/devios-nvidia/core}
OUT=${NVIDIA_OUT:-$T/build/nvidia}
[ ! -e "$OUT/nvidia.ko" ] || [ -w "$OUT/nvidia.ko" ] || { echo "nvidia: $OUT/nvidia.ko is write-protected (for a real computer?): give another folder with NVIDIA_OUT" >&2; exit 1; }
K=${KTREE:-$T}
[ -d "$SRC/kernel-open/nvidia-uvm" ] || { echo "nvidia: no source of NVIDIA's driver at $SRC (NVIDIA_SRC=): nvidia-uvm.ko is not built"; exit 0; }
eval "$(make -s -f Makefile -f tools/nvidia/flags.mk nvidia-flags)"
A=$T/kernel/addons/nvidia; O=$OUT/uvm; G=$O/inc
rm -rf "$O"; mkdir -p "$G/linux/sched" "$G/asm" "$O/src"
cp -r "$SRC"/kernel-open/nvidia-uvm/. "$O/src/"; cp -r "$SRC/kernel-open/common/inc" "$O/nvinc"
rm -f "$O"/nvinc/{nv-linux,nv-time,nv-mm,nv-procfs,nv-procfs-utils,nv-pci,nv-lock,nv-timer,nv-kthread-q-os,conftest}.h    # ours: a header finds its neighbours first
chmod -R u+w "$O/src" "$O/nvinc"
for p in tools/nvidia/uvm/*.patch; do [ ! -f "$p" ] || (cd "$O/src" && GIT_CEILING_DIRECTORIES=$(dirname "$(realpath "$O/src")") git apply -p1 "$T/$p"); done
# every header of Linux that UVM asks for is ours
for h in $(grep -hoE '#include *[<"](linux|asm)/[^>"]+' "$O"/src/*.[ch] "$O"/nvinc/*.h | sed 's/.*[<"]//' | sort -u); do
    mkdir -p "$G/$(dirname "$h")"; echo '#include "lx.h"' > "$G/$h"
done
mkdir -p "$O/nvkq"; cp "$O/nvinc/nv-kthread-q.h" "$O/nvkq/"
mkdir -p "$G/conftest"
for h in $(grep -hoE '#include *"conftest/[^"]+' "$O"/src/*.[ch] "$O"/nvinc/*.h | sed 's/.*"//' | sort -u); do : > "$G/$h"; done
for h in nv-time nv-mm nv-procfs nv-procfs-utils nv-lock nv-timer nv-pci conftest; do echo '#include "nv-linux.h"' > "$G/$h.h"; done
I="-I$G -I$A/uvm -I$A -I$O/nvinc -I$OBJ/src/nvidia/arch/nvalloc/unix/include"
F="-D__KERNEL__ -DNVRM -DNV_KERNEL_INTERFACE_LAYER -DNV_BUILD_MODULE_INSTANCES=0 -DNV_VERSION_STRING=\"620.85.02\" -D_GNU_SOURCE"
W="-fno-strict-aliasing -fwrapv -fno-delete-null-pointer-checks -Wall -Wno-unused-function -Wno-unused-variable -Wno-unused-but-set-variable -Wno-unused-value -Wno-format -Wno-address -Wno-pointer-sign -Werror=implicit-function-declaration -Werror=incompatible-pointer-types -Werror=int-conversion"
# without the tests, dma-buf, ATS, HMM, migration to and from a program's own memory: lx_out.c answers for them
OUTF='_test\.c$|uvm_test\.c$|uvm_test_|nv-kthread-q|uvm_ats_sva\.c'
L=$(cd "$O/src" && ls *.c | grep -vE "$OUTF")
u1() { (cd "$O/src" && $NV_KCC $(echo $NV_KCFLAGS -D_LIBC_LIMITS_H_ | sed 's/-I\. //;s/-I\.$//') $F $W $I "$@"); }
export -f u1; export NV_KCC NV_KCFLAGS F W I O
if [ "${1:-}" = syntax ]; then
    echo "$L" | "$( [ -x /usr/alpine/bin/xargs ] && echo /usr/alpine/bin/xargs || echo xargs)" -P "$(nproc)" -I{} bash -c 'u1 -fsyntax-only {} 2> "$O/{}.err" || true'
    cat "$O"/*.err > "$O/errors"
    echo "$(echo "$L" | wc -l) files, $(grep -l 'error:' "$O"/*.err | wc -l) with errors, $(grep -c 'error:' "$O/errors") errors"
    grep 'error:' "$O/errors" | sed 's/.*error: //' | sort | uniq -c | sort -rn | head -"${2:-60}"
    exit 0
fi

echo "$L" | "$( [ -x /usr/alpine/bin/xargs ] && echo /usr/alpine/bin/xargs || echo xargs)" -P "$(nproc)" -I{} bash -c 'u1 -c {} -o "$O/{}.o" 2> "$O/{}.err" || { cat "$O/{}.err" >&2; exit 255; }'
cat "$O"/*.err > "$O/warnings"
u1 -Wextra -Wno-unused-parameter -c "$A/uvm/lx_plain.c" -o "$O/lx_plain.o"
u1 -I. -c "$A/uvm/lx.c" -o "$O/lx.o"
(cd "$K/kernel" && $NV_KCC $NV_KCFLAGS -Wall -Werror=implicit-function-declaration -I"$A/uvm" -I"$A" -I"$O/nvkq" -c "$A/uvm/uvmdv.c" -o "$O/uvmdv.o")
"$(gcc -print-prog-name=ld)" -r -o "$O/most.o" "$O"/*.c.o "$O/lx_plain.o" "$O/lx.o" "$O/uvmdv.o"
nm -u "$O/most.o" | awk '{print $2}' | sort -u > "$O/asked"
grep -ohE '\b(KX|KXA|UXE)\(\w+\)' "$K"/kernel/kexports*.c | sed 's/.*(\(.*\))/\1/' > "$O/there"
nm "$OUT/nvidia.ko" | sed -n 's/.* \(mod_export_\|lx_export_\)//p' >> "$O/there"
sort -u -o "$O/there" "$O/there"
M=$(comm -23 "$O/asked" "$O/there")
[ -z "$M" ] || { echo "nvidia: neither the kernel, nvidia.ko nor our Linux has $(echo "$M" | wc -l): $(echo $M)" >&2; exit 1; }
cp "$O/most.o" "$OUT/nvidia-uvm.ko"
strip --strip-debug "$OUT/nvidia-uvm.ko"
if objdump -d --no-show-raw-insn "$OUT/nvidia-uvm.ko" | grep -qE '%(x|y|z)mm[0-9]|%st\b|%mm[0-9]'; then echo "nvidia: SSE or x87 in nvidia-uvm.ko" >&2; exit 1; fi
size "$OUT/nvidia-uvm.ko"
echo "$OUT/nvidia-uvm.ko, $(stat -c %s "$OUT/nvidia-uvm.ko") bytes, for the kernel $(sed -n 's/.*KABI_HASH "\(.*\)"/\1/p' "$K/kernel/kabi.h")"
