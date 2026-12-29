#!/bin/sh
# regen.sh -- rtw89_hw.h, rtw89_protos.h and rtw89_defs.h (kernel/addons/wifi/) from the ported files, then a gcc syntax
# check that prints the errors left.  Run after a Linux function was added to or dropped from the ported files:
#   sh tools/rtw89/regen.sh
# Inputs: structs/*.h are the Linux 7.3 rtw89 structs the port uses (taken from core.h, fw.h, mac.h, rtw8851b.h ...,
# unchanged);
# git.kernel.org).  The other tools: ext.py/body.py take function bodies out of a Linux file, closure.py all that
# a set of functions calls, drop.py removes functions that the glue replaces, inl.py the static inlines of a header.
T=$(cd "$(dirname "$0")" && pwd)
W=${W:-${TMPDIR:-/tmp}/rtw89}
mkdir -p "$W"
cd "$T/../../kernel/addons/wifi" || exit 1
python3 $T/mkhw.py $T/structs rtw89_hw.h
python3 $T/protos.py rtw89_protos.h rtw89_inline.h rtw89_pci.c rtw89_mac.c rtw89_phy.c rtw89_fw.c rtw89_8851b_rfk.c rtw89_8851b.c
python3 $T/gen_defs.py rtw89_defs.h rtw89.c rtw89_hw.h rtw89_dev.h rtw89_glue.h rtw89_inline.h rtw89_pci.c rtw89_mac.c rtw89_phy.c rtw89_fw.c rtw89_8851b_rfk.c rtw89_8851b.c rtw89_glue.c
cd ../.. && gcc -m64 -ffreestanding -mgeneral-regs-only -Os -I. -DMODULE -fsyntax-only -fmax-errors=0 addons/wifi/rtw89.c > $W/err.txt 2>&1
grep -c "error" $W/err.txt
grep -o "implicit declaration of function '[a-zA-Z0-9_]*'" $W/err.txt | sort -u | awk -F"'" '{print $2}' | tr '\n' ' '; echo
grep "error" $W/err.txt | grep -v "implicit declaration" | sed 's/^addons\/wifi\///' | awk -F: '{$3="";print}' | sort -t' ' -k1,1 -u | head -${N:-60}
