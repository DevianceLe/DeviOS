#!/usr/bin/env python3
"""tools/lkcompat.py OLD.ko NEW.ko -- will NEW take over OLD's data when it is swapped in (docs/linux-update.md)?

A live add-on (MOD_F_LIVE: linux.ko) adopts the running version's variables by their section names (.data.X, .bss.X; modlive.h).
  - a variable whose size changed makes the new version INCOMPATIBLE: it waits until no Linux program runs (in practice: the next start);
  - a static local is named X.N, N counted over the whole file: one new static local before it renumbers the rest, and those then
    start from zero in the new version (no error, silently);
  - mod_info.state_version must be the same (LINUXKO_STATE in linux_mod.c).
It prints what would not be adopted and exits 1 when anything is.  Get OLD from the feed: the sys-linux manifest's linux.ko sha256 in
Uses readelf (binutils) only.
"""
import re
import subprocess
import sys


def sections(path):
    out = subprocess.run(["readelf", "-S", "-W", path], capture_output=True, text=True, check=True).stdout
    d = {}
    for line in out.splitlines():
        m = re.match(r"\s*\[\s*\d+\]\s+(\S+)\s+\S+\s+\S+\s+\S+\s+([0-9a-f]+)", line)
        if m and m.group(1).startswith((".data", ".bss")):
            d[m.group(1)] = int(m.group(2), 16)
    return d


def locals_(path):
    out = subprocess.run(["readelf", "-s", "-W", path], capture_output=True, text=True, check=True).stdout
    names = []
    for line in out.splitlines():
        f = line.split()
        if len(f) >= 8 and f[3] == "OBJECT" and re.search(r"\.\d+$", f[7]):
            names.append(f[7])
    return sorted(names, key=lambda n: int(n.rsplit(".", 1)[1]))


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        return 2
    old, new = sys.argv[1], sys.argv[2]
    a, b = sections(old), sections(new)
    bad = 0
    for k in sorted(a):
        if k in b and a[k] != b[k]:
            print("INCOMPATIBLE: %s changes size (%d -> %d bytes): the new version waits until no Linux program runs" % (k, a[k], b[k]))
            bad = 1
    lo, ln = locals_(old), locals_(new)
    gone = [n for n in lo if n not in ln]
    for n in gone:
        print("fresh data: the static local %s is not in the new version (renumbered or removed)" % n)
    if gone:
        bad = 1
        moved = [n for n in ln if n not in lo]
        print("  the new version's static locals that are not in the old one: %s" % " ".join(moved[:20]))
        print("  put the new ones at file level with a name of their own")
    print("lkcompat: %d data sections in both, %d new; %s" % (len([k for k in a if k in b]), len([k for k in b if k not in a]),
                                                           "everything is adopted" if not bad else "see above"))
    return bad


if __name__ == "__main__":
    sys.exit(main())
