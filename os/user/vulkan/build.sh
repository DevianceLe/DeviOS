#!/bin/bash
# user/vulkan/build.sh -- the present layer (libdvwsi.so), vkcheck and vkwindow (docs/vulkan.md).  OUT=DIR (needed): DIR/lib/libdvwsi.so,
# DIR/bin/vkcheck, DIR/bin/vkwindow; DIR/lib must hold libvulkan.so.1 (Khronos's loader) to link with.  Called by tools/vulkan/setup.sh.
# glibc programs: built with clang -target x86_64-linux-gnu, without glibc's crt files (our own _start) against the C library of
# lib-debian (DEB, /usr/lib/x86_64-linux-gnu), and they name its loader.  Headers: the sources declare by hand what differs between
# glibc and musl (threads), so the musl headers of DeviOS's devtools serve. Nothing needs AVX).
# vkcheck needs glslc for its shaders; without it only the layer and vkwindow are built.
set -e -o pipefail
cd "$(dirname "$0")"
OUT=${OUT:?OUT=DIR}; DEB=${DEB:-/usr/lib/x86_64-linux-gnu}
CC=${CC:-clang -target x86_64-linux-gnu -fuse-ld=lld}
[ -f "$OUT/lib/libvulkan.so.1" ] || { echo "build: $OUT/lib has no libvulkan.so.1" >&2; exit 1; }
for f in libc.so.6 libpthread.so.0 libwayland-client.so.0 ld-linux-x86-64.so.2; do
    [ -f "$DEB/$f" ] || { echo "build: $DEB has no $f (package lib-debian)" >&2; exit 1; }
done
mkdir -p "$OUT/bin" "$OUT/lib"
W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
F="-O2 -fno-stack-protector -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -Wno-missing-field-initializers -Wno-cast-function-type-mismatch"
L="-nostdlib -L$DEB -L$OUT/lib"
PROG="-fPIE -pie -Wl,--dynamic-linker=$DEB/ld-linux-x86-64.so.2"

$CC $F -fPIC -shared -fvisibility=hidden $L -o "$OUT/lib/libdvwsi.so" dvwsi.c -l:libc.so.6 -l:libpthread.so.0 -l:libwayland-client.so.0
$CC $F $PROG $L -o "$OUT/bin/vkwindow" vkwindow.c -l:libc.so.6 -l:libvulkan.so.1 -l:libwayland-client.so.0
if command -v glslc > /dev/null; then
    for s in fill.comp tri.vert tri.frag; do glslc --target-env=vulkan1.3 -O -o "$W/$s.spv" "$s"; done
    python3 -I - "$W"/fill.comp.spv "$W"/tri.vert.spv "$W"/tri.frag.spv > "$W/shaders.h" <<'PY'
import os, sys
for p in sys.argv[1:]:
    d = open(p, 'rb').read()
    words = [int.from_bytes(d[i:i + 4], 'little') for i in range(0, len(d), 4)]
    print('static const uint32_t %s_spv[] = {' % os.path.basename(p)[:-4].replace('.', '_'))
    for i in range(0, len(words), 8):
        print('    ' + ', '.join('0x%08x' % w for w in words[i:i + 8]) + ',')
    print('};')
PY
    $CC $F $PROG $L -I"$W" -o "$OUT/bin/vkcheck" vkcheck.c -l:libc.so.6 -l:libvulkan.so.1
else
    echo "build: no glslc, so no vkcheck (the layer and vkwindow are built)" >&2
fi
echo "build: $OUT/lib/libdvwsi.so $OUT/bin/vkwindow$( [ -f "$OUT/bin/vkcheck" ] && echo " $OUT/bin/vkcheck")"
