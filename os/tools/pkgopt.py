#!/usr/bin/env python3
"""pkgopt.py -- the files of the optional packages (pkg/*.pkg: neither required nor default), for media that install DeviOS.

An install copies what its medium carries onto the drive (user/install/dv_install.c), and a package counts as installed only
when all of its files are there.  So a medium that carries a few files of an optional package (its launcher, boot job or
program from data/) leaves them on the drive as strays: no package owns them, no update changes them (Discord's,
Prism Launcher's, Telegram's, Java's and the NVIDIA driver's files on ten computers).  tools/mkramimg.sh leaves such files out
of an image for a start from memory.

Their add-ons and firmware (/lib/modules/, /firmware/, /lib/firmware/) stay unless the package is named in --leave: a start may need them for
the network or the drive, and a package all of whose files are on the drive is taken for installed.

  python3 tools/pkgopt.py [--tree TREE] [--keep NAME,...] [--leave NAME,...]
      one disk path a line; KEEP's packages are left alone, LEAVE's go
      whole (also their add-ons, and also a default package)
"""
import glob
import os
import sys


def packages(tree):
    """{name: {"required": bool, "default": bool, "files": [(disk path, source)]}} of tree/pkg/*.pkg"""
    out = {}
    for p in sorted(glob.glob(os.path.join(tree, "pkg", "*.pkg"))):
        name = os.path.basename(p)[:-4]
        d = {"required": False, "default": False, "files": []}
        with open(p) as f:
            text = f.read().replace("\\\n", " ")
        for ln in text.split("\n"):
            if ln.startswith("#") or "=" not in ln:
                continue
            k, v = ln.split("=", 1)
            k, v = k.strip(), v.strip()
            if k in ("required", "default"):
                d[k] = v.split()[:1] == ["1"]
            elif k == "files":
                for w in v.split():
                    if w.startswith("/"):
                        dst, _, src = w.partition("=")
                        d["files"].append((dst, src))
        out[name] = d
    return out


def optional_paths(tree, keep=(), leave=()):
    """the disk paths (and data/ paths, by their place on the disk) of optional packages' files that a medium for an install
    leaves out (a package's folder: each file its source folder has)"""
    gone = set()
    for name, d in packages(tree).items():
        whole = name in leave
        if name in keep and not whole:
            continue
        if not whole and (d["required"] or d["default"]):
            continue
        for dst, src in d["files"]:
            if not whole and dst.startswith(("/lib/modules/", "/lib/firmware/", "/firmware/")):
                continue
            if dst.endswith("/"):           # a folder: the files its source folder has (the boot jobs), not all of dst
                sd = os.path.join(tree, src)
                for r, _, fs in os.walk(sd):
                    for f in fs:
                        rel = os.path.relpath(os.path.join(r, f), sd).replace(os.sep, "/")
                        gone.add(dst + rel)
                        if src.startswith("data/"):
                            gone.add(src[4:].rstrip("/") + "/" + rel)
                continue
            gone.add(dst)
            if src.startswith("data/"):
                gone.add(src[4:])
    return gone


def left_out(path, gone):
    """is path (a disk path) one of gone's"""
    return path in gone


def main(argv):
    tree, keep, leave = os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."), (), ()
    i = 0
    while i < len(argv):
        if argv[i] in ("--tree", "--keep", "--leave") and i + 1 < len(argv):
            v = argv[i + 1]
            if argv[i] == "--tree":
                tree = v
            elif argv[i] == "--keep":
                keep = tuple(x for x in v.replace(",", " ").split() if x)
            else:
                leave = tuple(x for x in v.replace(",", " ").split() if x)
            i += 2
            continue
        sys.stderr.write(__doc__)
        return 2
    for p in sorted(optional_paths(tree, keep, leave)):
        print(p)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
