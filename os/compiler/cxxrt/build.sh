#!/bin/bash
# build.sh OUT.a -- compiles DeviOS's C++ runtime (this folder) into a library.
#
#   compiler/cxxrt/build.sh /tmp/x/libcxx.a                  with g++, for this PC's C library (tests)
#   MUSL=/path/to/musl compiler/cxxrt/build.sh OUT.a         with g++, for DeviOS's C library (static programs)
#   CXX="compiler/hostcc -x c++" CC=compiler/hostcc ...      with DeviOS's own compiler
#
# Only what is older than its source or a header is compiled again; objects go to OUT.a.d/.
set -u
here=$(cd "$(dirname "$0")" && pwd); C=$(dirname "$here")
out=$(realpath -m "${1:?which library?}"); O=$out.d; mkdir -p "$O"
export C O here CXX=${CXX:-g++} CC=${CC:-gcc} AS=${AS:-$C/hostas} AR=${AR:-ar} RTFLAGS=${RTFLAGS:--O2 -Wall -Wextra} N=${N:-15}
if [ -n "${MUSL:-}" ]; then
    export CINC="-mlong-double-64 -fno-pie -fno-stack-protector -U_FORTIFY_SOURCE -nostdinc"
    export CXXINC="$CINC -isystem $C/include/c++ -isystem $MUSL/include -isystem $C/include -I$here"
    CINC="$CINC -isystem $MUSL/include -isystem $C/include"
else
    mkdir -p "$O/inc"; cp -u "$C/include/unwind.h" "$O/inc/"
    export CINC="-I$O/inc" CXXINC="-nostdinc++ -isystem $C/include/c++ -I$here -I$O/inc"
fi
newest=$(find "$C/include" "$here" -name '*.o' -prune -o -type f \( -path '*/include/*' -o -name '*.h' -o -name '*.tcc' \) -printf '%T@ %p\n' | sort -n | tail -1 | cut -d' ' -f2-); export newest
one() {
    f=$1; o=$O/$(basename "$f").o
    [ -f "$o" ] && [ "$o" -nt "$f" ] && [ "$o" -nt "$newest" ] && return 0
    case $f in
    *.c)   $CC $RTFLAGS $CINC -c "$f" -o "$o.new" 2>"$o.err";;
    *.asm) $AS -f elf64 "$f" -o "$o.new" 2>"$o.err";;
    *.cpp) $CXX -std=c++20 $RTFLAGS $CXXINC -c "$f" -o "$o.new" 2>"$o.err";;
    esac && mv "$o.new" "$o" || { echo "FAILED $(basename "$f")"; bad=1; }
    [ -s "$o.err" ] && grep -E "error|warning|required from" "$o.err" | head -$N
    return ${bad:-0}
}
export -f one
ls "$here"/*.c "$here"/*.cpp "$here"/*.asm | xargs -P "$(nproc)" -I{} bash -c 'one {}' || exit 1
rm -f "$out.new"; $AR rcs "$out.new" $(ls "$here"/*.c "$here"/*.cpp "$here"/*.asm | sed "s|.*/|$O/|; s|$|.o|") && mv "$out.new" "$out"
