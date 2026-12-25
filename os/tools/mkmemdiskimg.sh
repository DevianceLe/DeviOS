#!/usr/bin/env bash
# mkmemdiskimg.sh -- a compact (a few MiB) network-boot image for MEMDISK.
#
# usage: tools/mkmemdiskimg.sh <base.img> <out.img>
#
# MEMDISK (syslinux) loads the WHOLE disk image into RAM and serves int 13h
# from there, so the 150 GB layout (files at LBA 4000000) will not do.  This
# writes a small image with the same boot chain:
#   LBA 0       the base image's MBR (stage 1), partition table cleared
#               (there is no FAT32 partition in this image)
#   LBA 1-16    stage 2 built -DREALHW -DRD_SRC_LBA=2048 (see anim.asm):
#               anim-memdisk.bin (`make anim-memdisk.bin`; a self-built tree
#               brings its own, made by the OS)
#   LBA 17-     kernel/kernel.bin (make kernel/kernel.bin)
#   LBA F-      the base image's LBAs 4000000 .. end of the file data
#               (manifest + data; the kernel still calls them 4000000..),
#               where F = max(2048, roundup(17 + kernel sectors, 2048)): stage 2 computes the same
#               F)
# rounded up to whole MiB.  It prints the MEMDISK geometry to boot it with
# (64 heads x 32 sectors = 1 MiB per cylinder).  The base image is only read.
set -euo pipefail
cd "$(dirname "$0")/.."

base=${1:?usage: tools/mkmemdiskimg.sh <base.img> <out.img>}
out=${2:?usage: tools/mkmemdiskimg.sh <base.img> <out.img>}
[ "$(realpath -m "$base")" != "$(realpath -m "$out")" ] || { echo "out must differ from base" >&2; exit 1; }

MANIFEST_LBA=4000000          # = kernel/addons/disk/mediafs.c
DATA_LBA=4001000
MIN_LBA=2048                  # = -DRD_SRC_LBA (the Makefile's anim-memdisk.bin)

if grep -q '^anim-memdisk.bin:' Makefile; then
    make -s anim-memdisk.bin kernel/kernel.bin
else
    nasm -DREALHW -DRD_SRC_LBA=$MIN_LBA -f bin anim.asm -o anim-memdisk.bin
    make -s kernel/kernel.bin
fi
ksize=$(stat -c %s kernel/kernel.bin)
kmax=$(tail -c 4 anim-memdisk.bin | od -An -t u4 | tr -d ' ')
[ "$ksize" -le "$kmax" ] || { echo "kernel.bin ($ksize) > stage 2 load limit ($kmax)" >&2; exit 1; }
# the sectors stage 2 loads: the layout-2 header ("DVKL" at byte 4) gives the
# exact size; an older kernel always gets 2031
if [ "$(dd if=kernel/kernel.bin bs=1 skip=4 count=4 status=none)" = "DVKL" ]; then
    ksec=$(( (ksize + 511) / 512 ))
else
    ksec=2031
fi
DST_LBA=$(( (17 + ksec + 2047) / 2048 * 2048 ))
[ $DST_LBA -ge $MIN_LBA ] || DST_LBA=$MIN_LBA

# sectors from MANIFEST_LBA to the end of the file data (the manifest says)
nsec=$(python3 -I - "$base" $MANIFEST_LBA $DATA_LBA <<'EOF'
import struct, sys
f = open(sys.argv[1], 'rb'); mlba, dlba = int(sys.argv[2]), int(sys.argv[3])
f.seek(mlba * 512); m = f.read(16384)
assert m[:8] == b'OSDESKMT', 'no manifest at LBA %d' % mlba
n = struct.unpack_from('<I', m, 12)[0]; o = 16; end = 0
for _ in range(n):
    pl = struct.unpack_from('<H', m, o)[0]; o += 2 + pl
    ln, off, dl = struct.unpack_from('<III', m, o); o += 12
    end = max(end, off + (dl + 511) // 512)
print(dlba - mlba + end)
EOF
)
total=$(( (DST_LBA + nsec + 2047) / 2048 * 2048 ))      # whole MiB

tmp="$out.tmp.$$"
rm -f "$tmp"
truncate -s $((total * 512)) "$tmp"
dd if="$base" of="$tmp" bs=512 count=1 conv=notrunc status=none                  # MBR
dd if=/dev/zero of="$tmp" bs=1 seek=446 count=64 conv=notrunc status=none          # no partitions
dd if=anim-memdisk.bin of="$tmp" bs=512 seek=1 conv=notrunc status=none
dd if=kernel/kernel.bin of="$tmp" bs=512 seek=17 conv=notrunc status=none
dd if="$base" of="$tmp" bs=512 skip=$MANIFEST_LBA seek=$DST_LBA count="$nsec" conv=notrunc status=none
mv "$tmp" "$out"
echo "$out: $((total / 2048)) MiB; files: $nsec sectors at LBA $DST_LBA; kernel $ksize bytes"
echo "MEMDISK: harddisk edd c=$((total / 2048)) h=64 s=32"
