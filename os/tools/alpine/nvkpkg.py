#!/usr/bin/env python3
"""nvkpkg.py -- the DeviOS package mesa-nvk: Mesa's NVK (Vulkan on NVIDIA cards) from Alpine, for nvidia-drm.ko
(docs/nvidia-drm.md).
  nvkpkg.py TREE CACHE --dl DIR [--store DIR] [--keys DIR]
CACHE is the mirror's layout (.../alpine/v3.25 with main/x86_64/APKINDEX.tar.gz); DIR holds the apks below, downloaded
beforehand (on DeviOS: curl, DeviOS's python3 has no ssl).  Each apk is checked against the signed index (apkverify.py)
before a byte of it is used.  NVK is its own Vulkan driver (an ICD the loader finds in /usr/share/vulkan/icd.d): its
library needs no file of the mesa package, so DeviOS's Mesa (26.3.1 in alpine-base) stays as it is, and nothing here
may lie on a path another package of DeviOS ships.  What it needs besides libdisplay-info is in alpine-base.
Writes:
  TREE/pkg/alpine-files.txt    their lines "<disk path> <size> <sha256> <mode> nvk/<apk>" (lines of other tools stay;
                               alpinepkg.py keeps the nvk/ lines as it keeps gnu/ and fonts/)
  STORE/<sha256>               the bytes (--store); a feed of your own needs them
"""
import argparse
import hashlib
import io
import os
import posixpath
import sys
import tarfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import apkverify  # noqa: E402

# the apks: what of each goes into the package (a link becomes a copy of its target under the link's name)
APKS = {
    "mesa-vulkan-nouveau": ("usr/lib/libvulkan_nouveau.so", "usr/share/vulkan/icd.d/"),
    "libdisplay-info": ("usr/lib/libdisplay-info.so.3",),
}
HEAD = """\
# pkg/mesa-nvk.pkg -- written by tools/alpine/nvkpkg.py (docs/nvidia-drm.md): Mesa's NVK, Vulkan on NVIDIA cards through
# nvidia-drm.ko (nouveau's interface over NVIDIA's core).  From Alpine v3.25: %(vers)s, checked against Alpine's signed
# index; files from the release tool (pkg/alpine-files.txt, tagged nvk/).  DeviOS's Mesa (alpine-base) stays as it is: NVK
# is its own Vulkan driver.  OpenGL on it is Mesa's zink (MESA_LOADER_DRIVER_OVERRIDE=zink).
name     = mesa-nvk
kind     = lib
summary  = Vulkan on NVIDIA cards with Mesa's NVK (nouveau's interface over NVIDIA's driver)
section  = On request
required = 0
default  = 0
depends  = core alpine-base
"""


def wanted(apk, name):
    return any(name == w or (w.endswith("/") and name.startswith(w)) for w in APKS[apk])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("tree")
    ap.add_argument("cache")
    ap.add_argument("--dl", required=True)
    ap.add_argument("--store", required=True)
    ap.add_argument("--keys")
    a = ap.parse_args()
    keys = a.keys or os.path.join(a.tree, "data", "etc", "apk", "keys")
    pk = apkverify.check_index(keys, os.path.join(a.cache, "main", "x86_64", "APKINDEX.tar.gz"))
    listed = os.path.join(a.tree, "pkg", "alpine-files.txt")
    with open(listed) as fh:
        lines = fh.readlines()
    others = {ln.split()[0] for ln in lines if not ln.startswith("#") and " nvk/" not in ln}
    got, vers = {}, []
    for apk in APKS:
        hits = [(fn, f) for fn, f in pk.items() if f["P"] == apk]
        if not hits:
            sys.exit("nvkpkg: %s is not in Alpine's index" % apk)
        fn, f = hits[0]
        path = os.path.join(a.dl, fn)
        if not os.path.exists(path):
            sys.exit("nvkpkg: %s is not in %s (download it from Alpine's mirror, main/x86_64)" % (fn, a.dl))
        b = open(path, "rb").read()
        why = apkverify.check_apk(f, b)
        if why:
            sys.exit("nvkpkg: %s: %s" % (fn, why))
        vers.append("%s %s" % (apk, f["V"]))
        t = tarfile.open(fileobj=io.BytesIO(apkverify.streams(b)[2][1]))
        mem = {m.name: m for m in t.getmembers()}
        for name, m in mem.items():
            if not wanted(apk, name) or m.isdir():
                continue
            seen = 0
            while m.issym() and seen < 8:                       # a link: its target's bytes under the link's name
                m = mem.get(posixpath.normpath(posixpath.join(posixpath.dirname(m.name), m.linkname)))
                seen += 1
                if m is None:
                    sys.exit("nvkpkg: %s: %s points nowhere" % (fn, name))
            if not m.isfile():
                sys.exit("nvkpkg: %s: %s is not a file" % (fn, name))
            disk = "/" + name
            if disk in others:
                sys.exit("nvkpkg: %s is shipped by another package of DeviOS: not over it" % disk)
            got[disk] = (t.extractfile(m).read(), m.mode & 0o777, apk)
        for w in APKS[apk]:
            if not any(d == "/" + w or (w.endswith("/") and d.startswith("/" + w)) for d in got):
                sys.exit("nvkpkg: %s has no %s" % (fn, w))
    os.makedirs(a.store, exist_ok=True)
    new = []
    for disk, (data, mode, apk) in sorted(got.items()):
        sha = hashlib.sha256(data).hexdigest()
        st = os.path.join(a.store, sha)
        if not os.path.exists(st) or os.path.getsize(st) != len(data):
            with open(st + ".part", "wb") as o:
                o.write(data)
            os.replace(st + ".part", st)
        new.append("%s %d %s %04o nvk/%s\n" % (disk, len(data), sha, mode, apk))
    body = HEAD % {"vers": ", ".join(vers)} + "files    = " + " \\\n           ".join("%s=@deployer" % d for d in sorted(got)) + "\n"
    with open(os.path.join(a.tree, "pkg", "mesa-nvk.pkg"), "w") as o:
        o.write(body)
    with open(listed, "w") as fh:
        fh.writelines([ln for ln in lines if " nvk/" not in ln] + new)
    print("nvkpkg: mesa-nvk: %s; %d files %.1f MB in %s:" % ("; ".join(vers), len(got), sum(len(x[0]) for x in got.values()) / 1e6, a.store))
    for ln in new:
        print("  " + ln.rstrip())


if __name__ == "__main__":
    main()
