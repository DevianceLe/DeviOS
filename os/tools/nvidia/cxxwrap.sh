#!/bin/sh
# cxxwrap.sh -- DeviOS's own C++ compiler (/bin/c++) for the C++ files of NVIDIA's nvidia-modeset (its DisplayPort library),
# called by NVIDIA's Makefile as CXX (tools/nvidia/heads.sh).  It gives what that compiler does not take by itself: the GNU
# macros NVIDIA's headers test, paths made absolute (it looks for -include files beside the source), and an empty
# dependency file where the Makefile asks for one (-MF).
mf=""; prev=""; a=""
for x in "$@"; do
  [ "$prev" = "-MF" ] && mf="$x"
  case "$x" in ../*|./*) [ -e "$x" ] && x="$(realpath "$x")";; esac
  prev="$x"
  a="$a '$(printf %s "$x" | sed "s/'/'\\\\''/g")'"
done
eval "${DEVIOS_CXX:-c++}" -D__GNUC__=10 -D__GNUC_MINOR__=0 -D__x86_64__=1 -D__LP64__=1 $a || exit 1
[ -z "$mf" ] || : > "$mf"
