#!/usr/bin/env python3
"""kabi.py -- the module ABI hash (version 2.

  kabi.py kernel/kexports.c kernel/kabi.h
  kabi.py --print kernel/kexports.c          "HASH CANON" (no file written)
  kabi.py --outputs kernel/kabi.h kernel/mod/*.ko   (kernel/mod/outputs.txt)

KABI_HASH covers only what modules can use: kexports.c's exports, their
declarations and every type, macro and inline function those reach, plus
module.h's contract (kernel/kabi_canon.c says exactly).  New functions,
declarations and files do not change it.  The hash is kernel/kabi_canon.c,
the C file dvmake's `kabi` uses in the OS; on the PC this script builds it
with tools/kabi_host.c (gcc) into build/kabi-host and runs it.
"""
import os
import re
import subprocess
import sys


def outputs(kabi_h, kos):
    """kabi.py --outputs kernel/kabi.h kernel/mod/a.ko ...: the lines of
    kernel/mod/outputs.txt, "<repo path> /lib/modules/<KABI_HASH>/<file>"."""
    with open(kabi_h) as f:
        m = re.search(r'#define KABI_HASH "([0-9a-f]{16})"', f.read())
    if not m:
        sys.exit("kabi.py: no KABI_HASH in " + kabi_h)
    for ko in kos:
        print("%s /lib/modules/%s/%s" % (ko, m.group(1), os.path.basename(ko)))


def host_tool():
    """build/kabi-host, rebuilt when kabi_host.c or kabi_canon.c is newer"""
    root = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
    exe = os.path.join(root, "build", "kabi-host")
    srcs = [os.path.join(root, "tools", "kabi_host.c"), os.path.join(root, "kernel", "kabi_canon.c")]
    try:
        fresh = os.path.getmtime(exe) >= max(os.path.getmtime(s) for s in srcs)
    except OSError:
        fresh = False
    if not fresh:
        os.makedirs(os.path.dirname(exe), exist_ok=True)
        tmp = exe + ".%d" % os.getpid()
        # DeviOS's gcc (the test PC) has libc.a and crt1.o but no Scrt1.o, rcrt1.o, libc.so or libssp_nonshared: a PIE
        # does not link there, and builders copied kabi-host in by hand.  Then a static program without the default libraries
        if subprocess.run(["gcc", "-O1", "-o", tmp, srcs[0]], stderr=subprocess.DEVNULL).returncode and \
           subprocess.run(["gcc", "-O1", "-static", "-no-pie", "-nodefaultlibs", "-o", tmp, srcs[0], "-lc", "-lgcc"]).returncode:
            sys.exit("kabi.py: cannot build " + exe)
        os.replace(tmp, exe)
    return exe


def main():
    if len(sys.argv) >= 3 and sys.argv[1] == "--outputs":
        outputs(sys.argv[2], sys.argv[3:])
        return
    if len(sys.argv) == 3 and sys.argv[1] == "--print":
        sys.exit(subprocess.run([host_tool(), "--print", sys.argv[2]]).returncode)
    if len(sys.argv) != 3:
        sys.exit("usage: kabi.py kernel/kexports.c kernel/kabi.h")
    sys.exit(subprocess.run([host_tool(), sys.argv[1], sys.argv[2]]).returncode)


if __name__ == "__main__":
    main()
