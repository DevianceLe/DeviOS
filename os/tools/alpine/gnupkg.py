#!/usr/bin/env python3
"""gnupkg.py -- the DeviOS package dev-gnu: Alpine's GNU toolchain that works out of the box (docs/devtools.md).
  Gnupkg.py TREE CACHE [--store DIR] [--fetch [URL]] [--keys DIR]
Alpine's gcc links against Alpine's musl-dev (Scrt1.o, rcrt1.o, libssp_nonshared.a, libc.so, a libc.a with 80-bit long
double and complex.h), but /usr/include and /usr/lib/{crt1.o,libc.a} belong to DeviOS's own musl-dev, which DeviOS's cc
and the self-build need (long double = double: ports/musl).  So dev-gnu puts Alpine's musl-dev where only gcc looks:
gcc's tool folder /usr/x86_64-alpine-linux-musl/{include,lib}, which gcc searches before /usr/include and /usr/lib
(after libstdc++'s headers).  Its usr/lib/libc.so link becomes tools/gnu/libc.so, a linker script (no symlinks in
DeviOS's packages).  The rest comes from Alpine's catalog when dev-gnu is installed (depends = apk:...).
CACHE is the mirror's layout (.../alpine/v3.25 with main/x86_64/APKINDEX.tar.gz); --fetch downloads musl-dev's apk
when it is missing (URL: the folder, default Alpine's mirror; on DeviOS http://127.0.0.1:8010/alpine/v3.25/main/x86_64/,
the release engine's relay, since DeviOS's python3 has no ssl).  The apk is checked against the signed index
(apkverify.py) before a byte of it is used.  Writes:
  TREE/pkg/alpine-files.txt    their lines "<disk path> <size> <sha256> <mode> gnu/musl-dev" (lines of other tools stay;
                               alpinepkg.py keeps the gnu/ lines as it keeps fonts/ and debian/)
  STORE/<sha256>               the bytes; the release engine needs them in
                               its Alpine store (/srv/devios-release/alpine/store on the test PC)
"""
import argparse
import hashlib
import io
import os
import sys
import tarfile
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import apkverify  # noqa: E402

MIRROR = "https://dl-cdn.alpinelinux.org/alpine/v3.25/main/x86_64/"
TOOL = "/usr/x86_64-alpine-linux-musl"          # gcc's tool folder (gcc -print-search-dirs)
APK = "musl-dev"
# Alpine's packages dev-gnu brings (lib/pkg/pkg.c reads at most 16 depends: core and sys-linux are two of them).
# build-base: gcc, g++, make, binutils, patch, file, fortify-headers; samurai is Alpine's ninja (meson needs it);
# meson and py3-pip bring Alpine's Python 3.14; sed and gawk: GNU's, for ./configure (DeviOS's sed is too small).
APKS = ["build-base", "cmake", "samurai", "meson", "autoconf", "automake", "libtool", "pkgconf", "py3-pip", "sed",
        "gawk"]
# DeviOS's own files of dev-gnu, from the tree
OWN = [("/usr/bin/dv-gnu", "tools/gnu/dv-gnu"),
       ("/usr/bin/meson", "tools/gnu/meson"),
       ("/usr/bin/pip3", "tools/gnu/pip3"),
       ("/usr/bin/pip", "tools/gnu/pip3"),
       ("/usr/share/devios/gnu-env.sh", "tools/gnu/gnu-env.sh"),
       ("/usr/share/devios/config.site", "tools/gnu/config.site"),
       (TOOL + "/lib/libc.so", "tools/gnu/libc.so")] + \
      [("/usr/lib/devios-gnu/bin/" + t, "tools/gnu/bin/" + t) for t in ("ar", "as", "c++", "cc", "ld", "sed")]
HEAD = """\
# pkg/dev-gnu.pkg -- written by tools/alpine/gnupkg.py (docs/devtools.md): Alpine's GNU toolchain that works out of the box.
# gcc and g++ get Alpine's musl-dev %(ver)s in gcc's own tool folder %(tool)s (from pkg/alpine-files.txt, tagged gnu/),
# so DeviOS's musl-dev (/usr/include, /usr/lib/libc.a: DeviOS's cc and the self-build) stays as it is.  The tools come
# from Alpine's catalog (apk:).  /etc/profile reads gnu-env.sh: CC=gcc, CXX=g++, CONFIG_SITE for ./configure.
name     = dev-gnu
kind     = program
summary  = GNU toolchain from Alpine: gcc, g++, make, cmake, ninja, meson, autoconf, automake, libtool, pkg-config, pip
section  = Commands
required = 0
default  = 0
depends  = core sys-linux %(apks)s
"""


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("tree")
    ap.add_argument("cache")
    ap.add_argument("--store", required=True)
    ap.add_argument("--keys")
    ap.add_argument("--fetch", nargs="?", const=MIRROR)
    a = ap.parse_args()
    keys = a.keys or os.path.join(a.tree, "data", "etc", "apk", "keys")
    d = os.path.join(a.cache, "main", "x86_64")
    pk = apkverify.check_index(keys, os.path.join(d, "APKINDEX.tar.gz"))
    hits = [(fn, f) for fn, f in pk.items() if f["P"] == APK]
    if not hits:
        sys.exit("gnupkg: %s is not in Alpine's index" % APK)
    fn, f = hits[0]
    path = os.path.join(d, fn)
    if not os.path.exists(path):
        if not a.fetch:
            sys.exit("gnupkg: %s is not in %s (--fetch downloads it)" % (fn, d))
        with urllib.request.urlopen(a.fetch.rstrip("/") + "/" + fn) as r, open(path + ".part", "wb") as o:
            o.write(r.read())
        os.replace(path + ".part", path)
    b = open(path, "rb").read()
    why = apkverify.check_apk(f, b)
    if why:
        sys.exit("gnupkg: %s: %s" % (fn, why))
    ver = f["V"]
    t = tarfile.open(fileobj=io.BytesIO(apkverify.streams(b)[2][1]))
    got = {}
    for m in t.getmembers():
        if not m.isfile():
            if m.issym() and m.name != "usr/lib/libc.so":
                sys.exit("gnupkg: %s has a link %s this tool does not know" % (fn, m.name))
            continue
        if m.name.startswith("usr/include/"):
            disk = TOOL + "/include/" + m.name[len("usr/include/"):]
        elif m.name.startswith("usr/lib/") and "/" not in m.name[len("usr/lib/"):]:
            disk = TOOL + "/lib/" + m.name[len("usr/lib/"):]
        else:
            sys.exit("gnupkg: %s has %s, which this tool does not place" % (fn, m.name))
        got[disk] = (t.extractfile(m).read(), m.mode & 0o777)
    os.makedirs(a.store, exist_ok=True)
    lines = []
    for disk, (data, mode) in sorted(got.items()):
        sha = hashlib.sha256(data).hexdigest()
        st = os.path.join(a.store, sha)
        if not os.path.exists(st) or os.path.getsize(st) != len(data):
            with open(st + ".part", "wb") as o:
                o.write(data)
            os.replace(st + ".part", st)
        lines.append("%s %d %s %04o gnu/%s\n" % (disk, len(data), sha, mode, APK))
    for disk, src in OWN:
        if not os.path.exists(os.path.join(a.tree, src)):
            sys.exit("gnupkg: %s is not in the tree" % src)
    files = ["%s=@deployer" % p for p in sorted(got)] + ["%s=%s" % x for x in OWN]
    body = HEAD % {"ver": ver, "tool": TOOL, "apks": " ".join("apk:" + x for x in APKS)} + \
        "files    = " + " \\\n           ".join(files) + "\n"
    if 2 + len(APKS) > 16:
        sys.exit("gnupkg: %d depends; the updater reads 16" % (2 + len(APKS)))
    with open(os.path.join(a.tree, "pkg", "dev-gnu.pkg"), "w") as o:
        o.write(body)
    listed = os.path.join(a.tree, "pkg", "alpine-files.txt")
    with open(listed) as fh:
        keep = [ln for ln in fh if " gnu/" not in ln]
    with open(listed, "w") as fh:
        fh.writelines(keep + lines)
    size = sum(len(x[0]) for x in got.values())
    print("gnupkg: dev-gnu: %s %s, %d files %.1f MB in %s; %d of DeviOS's own; %d lines in pkg/alpine-files.txt" % (
        APK, ver, len(got), size / 1e6, a.store, len(OWN), len(lines)))


if __name__ == "__main__":
    main()
