#!/usr/bin/env python3
"""vkpkg.py -- a card's Vulkan driver from Alpine's Mesa as a DeviOS package of its own (docs/gpu-unified.md, "Vulkan programs").
  vkpkg.py TREE CACHE [--card intel] [--store DIR] [--fetch [URL]] [--keys DIR]
Alpine's mesa-vulkan-<card> holds the driver (an ICD: one library and its JSON file in /usr/share/vulkan/icd.d, which
vulkan-loader in alpine-base reads).  Its libraries (libdrm, SPIRV-Tools, libwayland-client, xcb ...) are alpine-base's,
so the package holds the ICD, and what alpine-base lacks comes from more apks or packages (anv: lib-display-info); the driver does not link libgallium, so
another Mesa release than alpine-base's works with it.  Each card has its own package, for machines with that card: lib-vulkan-intel is anv (Gen9 and newer;
Gen7/8's hasvk is left out: no DeviOS machine has one).
CACHE is the mirror's layout (.../alpine/v3.25 with main/x86_64/APKINDEX.tar.gz, the signed index); --fetch downloads
the apk when it is missing (URL: the folder, default Alpine's mirror).  The apk is checked against the signed index
(apkverify.py) before a byte of it is used.  Writes:
  TREE/pkg/alpine-files.txt       their lines "<disk path> <size> <sha256> <mode> vk/<apk>" (alpinepkg.py keeps them)
  STORE/<sha256>                  the bytes (--store); a feed of your own needs them
"""
import argparse
import hashlib
import io
import os
import subprocess
import sys
import tarfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import apkverify  # noqa: E402

MIRROR = "https://dl-cdn.alpinelinux.org/alpine/v3.25/main/x86_64/"
# card -> (apk, package, what it is, the files taken from the apk, more apks: {apk: {file in it: disk path}}, more depends)
# (libdisplay-info, which anv and NVK both need, is the package lib-display-info: pkg/lib-display-info.pkg)
# (more apks: what the driver needs that alpine-base lacks; a library's real file goes at its SONAME's path, since
# DeviOS's packages hold no links)
CARDS = {
    "intel": ("mesa-vulkan-intel", "lib-vulkan-intel", "anv, for Intel graphics of Gen9 and newer (UHD 630 and newer)",
              ["usr/lib/libvulkan_intel.so", "usr/share/vulkan/icd.d/intel_icd.x86_64.json"],
              {}, "lib-display-info"),
}
HEAD = """\
# pkg/%(name)s.pkg -- written by tools/alpine/vkpkg.py from Alpine v3.25 (a verified apk): Vulkan for one kind of card.
# Mesa's %(what)s: %(apk)s %(ver)s's driver and its ICD file, which alpine-base's vulkan-loader finds; the libraries it
# needs are alpine-base's, and here the ones alpine-base lacks (%(more)s).  The files come from the release tool (pkg/alpine-files.txt, vk/%(apk)s), at Alpine's own paths.
# The card's add-on must offer /dev/dri (docs/gpu-unified.md); without it the driver finds no device and Vulkan programs
# get lavapipe or nothing, as before.
name     = %(name)s
kind     = lib
summary  = Vulkan for %(card)s graphics cards: Mesa's %(short)s %(ver)s from Alpine
section  = System
required = 0
default  = 0
depends  = core alpine-base%(deps)s
"""


def needed(data):
    """the DT_NEEDED names of an ELF library (readelf), or []"""
    import tempfile
    with tempfile.NamedTemporaryFile() as t:
        t.write(data)
        t.flush()
        r = subprocess.run(["readelf", "-dW", t.name], capture_output=True, text=True)
    return [ln.split("[", 1)[1].rstrip("]") for ln in r.stdout.splitlines() if "(NEEDED)" in ln]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("tree")
    ap.add_argument("cache")
    ap.add_argument("--card", default="intel", choices=sorted(CARDS))
    ap.add_argument("--store", required=True)
    ap.add_argument("--keys")
    ap.add_argument("--fetch", nargs="?", const=MIRROR)
    a = ap.parse_args()
    apk, name, what, take, more, deps = CARDS[a.card]
    keys = a.keys or os.path.join(a.tree, "data", "etc", "apk", "keys")
    d = os.path.join(a.cache, "main", "x86_64")
    pk = apkverify.check_index(keys, os.path.join(d, "APKINDEX.tar.gz"))

    def members(want):
        """the verified data stream of apk want: (tarfile, version)"""
        hits = [(fn, f) for fn, f in pk.items() if f["P"] == want]
        if not hits:
            sys.exit("vkpkg: %s is not in Alpine's index" % want)
        fn, f = hits[0]
        path = os.path.join(d, fn)
        if not os.path.exists(path):
            if not a.fetch:
                sys.exit("vkpkg: %s is not in %s (--fetch downloads it)" % (fn, d))
            import urllib.request
            with urllib.request.urlopen(a.fetch.rstrip("/") + "/" + fn) as r, open(path + ".part", "wb") as o:
                o.write(r.read())
            os.replace(path + ".part", path)
        b = open(path, "rb").read()
        why = apkverify.check_apk(f, b)
        if why:
            sys.exit("vkpkg: %s: %s" % (fn, why))
        return tarfile.open(fileobj=io.BytesIO(apkverify.streams(b)[2][1])), f["V"]

    got, origin = {}, {}
    for want, place in [(apk, {x: "/" + x for x in take})] + sorted(more.items()):
        t, v = members(want)
        if want == apk:
            ver = v
        for m in t.getmembers():
            if m.isfile() and m.name in place:
                got[place[m.name]] = (t.extractfile(m).read(), m.mode & 0o777)
                origin[place[m.name]] = want
        lack = [x for x in place if place[x] not in got]
        if lack:
            sys.exit("vkpkg: %s lacks %s" % (want, " ".join(lack)))
    # every library the driver names must be alpine-base's (or musl's loader)
    listed = os.path.join(a.tree, "pkg", "alpine-files.txt")
    with open(listed) as fh:
        lines_all = fh.readlines()
    base = {os.path.basename(ln.split()[0]) for ln in lines_all if ln.split()[0].startswith(("/usr/lib/", "/lib/"))
            and ln.split()[0].count("/") == 3 and " vk/" not in ln}
    base |= {os.path.basename(x) for x in got}
    for disk, (data, _) in got.items():
        if ".so" in disk:
            miss = [n for n in needed(data) if n not in base and n != "libc.musl-x86_64.so.1"]
            if miss:
                sys.exit("vkpkg: %s needs %s, which alpine-base does not have" % (disk, " ".join(miss)))
    os.makedirs(a.store, exist_ok=True)
    lines = []
    for disk, (data, mode) in sorted(got.items()):
        sha = hashlib.sha256(data).hexdigest()
        st = os.path.join(a.store, sha)
        if not os.path.exists(st) or os.path.getsize(st) != len(data):
            with open(st + ".part", "wb") as o:
                o.write(data)
            os.replace(st + ".part", st)
        lines.append("%s %d %s %04o vk/%s\n" % (disk, len(data), sha, mode, origin[disk]))
    body = HEAD % {"name": name, "what": what, "apk": apk, "ver": ver, "card": a.card.capitalize(),
                   "more": ", ".join(sorted(more)) or "none", "deps": " " + deps if deps else "",
                   "short": what.split(",")[0]} + \
        "files    = " + " \\\n           ".join("%s=@deployer" % p for p in sorted(got)) + "\n"
    with open(os.path.join(a.tree, "pkg", name + ".pkg"), "w") as o:
        o.write(body)
    with open(listed, "w") as fh:
        fh.writelines([ln for ln in lines_all if not any(" vk/%s\n" % x in ln for x in [apk] + list(more))] + lines)
    size = sum(len(x[0]) for x in got.values())
    print("vkpkg: %s: %s %s (with %s), %d files %.1f MB in %s; %d lines in pkg/alpine-files.txt" % (
        name, apk, ver, " ".join(sorted(more)) or "nothing else", len(got), size / 1e6, a.store, len(lines)))


if __name__ == "__main__":
    main()
