#!/bin/bash
# build.sh OUT -- glspin on the PC with gcc, linked against a stand-in for musl's libc.so
# (names only), so nothing of Alpine is needed to build it and /lib/ld-musl-x86_64.so.1 runs it.
set -e
here=$(cd "$(dirname "$0")" && pwd)
out=${1:?usage: build.sh OUT}
t=$(mktemp -d); trap 'rm -rf "$t"' EXIT
CF="-O2 -Wall -Wextra -Wno-unused-parameter -std=gnu11 -ffreestanding -fno-stack-protector -fPIE -fcf-protection=none -U_FORTIFY_SOURCE"
gcc $CF -c "$here/glspin.c" -o "$t/glspin.o"
# every undefined name becomes a dummy in the stand-in
nm -u "$t/glspin.o" | awk '$2 != "_GLOBAL_OFFSET_TABLE_" { print "void " $2 "(void){}" }' > "$t/libc.c"
gcc -shared -fPIC -nostdlib -fno-builtin -w -Wl,-soname,libc.musl-x86_64.so.1 "$t/libc.c" -o "$t/libc.so"
gcc -pie -nostdlib -Wl,--dynamic-linker=/lib/ld-musl-x86_64.so.1 -Wl,-z,noexecstack -Wl,--build-id=none -s \
    "$t/glspin.o" "$t/libc.so" -o "$out"
echo "$out: $(stat -c %s "$out") bytes"
