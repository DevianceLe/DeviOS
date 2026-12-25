#!/usr/bin/env python3
"""lkimports.py KO STAMP -- fail the build when linux.ko
imports a core symbol no export table names (kexports.c, kexports_add.c,
kexports_ux.c, MOD_EXPORT): such a module would not load at boot, and
Linux programs could not run.  Writes STAMP when all is well."""
import glob, re, subprocess, sys
ko, stamp = sys.argv[1], sys.argv[2]
und = {l.split()[-1] for l in subprocess.run(["nm", "-u", ko], capture_output=True, text=True, check=True).stdout.splitlines() if l.strip()}
have = set()
for f in ["kernel/kexports.c", "kernel/kexports_add.c", "kernel/kexports_ux.c"]:
    have |= set(re.findall(r"\b(?:KX|KXA|UXE)\((\w+)\)", open(f).read()))
for f in glob.glob("kernel/*.c") + glob.glob("kernel/addons/*/*.c"):
    have |= set(re.findall(r"\bMOD_EXPORT\((\w+)\)", open(f, errors="replace").read()))
miss = sorted(und - have)
if miss:
    sys.exit("lkimports: %s uses core symbols no export table has; add them to kernel/kexports_ux.c: %s" % (ko, " ".join(miss)))
open(stamp, "w").write("%d imports\n" % len(und))
