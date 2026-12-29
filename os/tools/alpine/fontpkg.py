#!/usr/bin/env python3
"""fontpkg.py -- DeviOS's font packages from Alpine's verified Noto apks (docs/fonts.md).
The owner, "need unicode font support and all that.  So we need more fonts for the os".
  fontpkg.py TREE CACHE [--store DIR] [--fetch] [--keys DIR] [--root DIR]
CACHE is the mirror's layout (.../alpine/v3.25 with community/x86_64/APKINDEX.tar.gz and the apks); --fetch first
downloads the apks it lacks from Alpine's mirror (the index must be there).  Every apk is checked against the signed
index the way apkverify.py does (index signature with Alpine's key from --keys, default the tree's data/etc/apk/keys;
control hash C:; .PKGINFO datahash) before a byte of it is used.  Writes:
  TREE/pkg/alpine-files.txt    their lines "<disk path> <size> <sha256> <mode> fonts/<apk>" (lines of other tools stay;
                               alpinepkg.py keeps the fonts/ lines as it keeps debian/'s)
  STORE/<sha256>               the bytes (--store); a feed of your own needs them
                               in its feed/files (relfeed.alpine_files)
  --root DIR                   also the files at their disk paths below DIR (a test system's fonts:  A symlink in an
  apk (fontconfig's conf.d) becomes a copy.  Left out: 58-noto.conf of font-noto-common,
which would make Noto the preferred face of every Linux program (sans-serif, serif, monospace); with the 45-*.conf
files Noto only joins the families as a fallback, so Firefox and Telegram keep the faces they have.
"""
import argparse
import hashlib
import io
import os
import re
import sys
import tarfile
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import apkverify  # noqa: E402

MIRROR = "https://dl-cdn.alpinelinux.org/alpine/v3.25/community/x86_64/"
SCRIPTS = ["arabic", "hebrew", "thai", "devanagari", "bengali", "tamil", "armenian", "georgian"]

# DeviOS package -> (summary, default, [(apk, pattern of the paths taken)])
PKGS = {
    "font-noto": (
        "Unicode fonts: Noto Sans, Serif and Mono (Latin, Greek, Cyrillic), symbols, mathematics, Arabic, Hebrew, Thai, "
        "Devanagari, Bengali, Tamil, Armenian, Georgian (Noto %s, from Alpine; SIL Open Font License 1.1)", 1,
        [("font-noto", r"usr/share/fonts/noto/.*\.ttf|etc/fonts/conf\.(avail|d)/45-noto\.conf"),
         ("font-noto-symbols", r"usr/share/fonts/noto/NotoSansSymbols(-Regular|-Bold|2-Regular)\.ttf|etc/fonts/conf\.(avail|d)/45-noto-symbols\.conf"),
         ("font-noto-math", r"usr/share/fonts/noto/NotoSansMath-Regular\.ttf|etc/fonts/conf\.(avail|d)/45-noto-math\.conf")] +
        [("font-noto-" + s, r"usr/share/fonts/noto/NotoSans%s-(Regular|Bold)\.ttf|etc/fonts/conf\.(avail|d)/45-noto-%s\.conf" % (s.capitalize(), s))
         for s in SCRIPTS]),
    "font-noto-emoji": (
        "Colour emoji: Noto Color Emoji (version %s, from Alpine; SIL Open Font License 1.1)", 1,
        [("font-noto-emoji", r"usr/share/fonts/noto/NotoColorEmoji\.ttf")]),
    "font-noto-cjk": (
        "Chinese, Japanese and Korean: Noto Sans CJK, regular and bold (%s, from Alpine; SIL Open Font License 1.1)", 1,
        [("font-noto-cjk", r"usr/share/fonts/noto/NotoSansCJK-(Regular|Bold)\.ttc")]),
}


def index(cache):
    d = os.path.join(cache, "community", "x86_64")
    return d, apkverify.check_index(KEYS, os.path.join(d, "APKINDEX.tar.gz"))


def apk_name(pk, name):
    for fn, f in pk.items():
        if f["P"] == name:
            return fn, f
    sys.exit("fontpkg: %s is not in Alpine's index" % name)


def files_of(b, pattern):
    """{path: (bytes, mode)} of the apk's data stream b whose path matches; a symlink becomes a copy of its target"""
    t = tarfile.open(fileobj=io.BytesIO(apkverify.streams(b)[2][1]))
    mem = {m.name: m for m in t.getmembers()}
    out = {}
    for name, m in mem.items():
        if not re.fullmatch(pattern, name):
            continue
        src, hops = m, 0
        while src.issym() and hops < 4:
            src = mem.get(os.path.normpath(os.path.join(os.path.dirname(src.name), src.linkname)))
            hops += 1
            if src is None:
                sys.exit("fontpkg: %s points nowhere" % name)
        if src.isfile():
            out[name] = (t.extractfile(src).read(), src.mode & 0o777)
    return out


def main():
    global KEYS
    ap = argparse.ArgumentParser()
    ap.add_argument("tree")
    ap.add_argument("cache")
    ap.add_argument("--store", required=True)
    ap.add_argument("--keys")
    ap.add_argument("--fetch", action="store_true")
    ap.add_argument("--root")
    a = ap.parse_args()
    KEYS = a.keys or os.path.join(a.tree, "data", "etc", "apk", "keys")
    d, pk = index(a.cache)
    os.makedirs(a.store, exist_ok=True)
    lines, sums = [], []
    for name, (summary, default, parts) in PKGS.items():
        disk, ver = [], None
        for apk, pattern in parts:
            fn, f = apk_name(pk, apk)
            path = os.path.join(d, fn)
            if not os.path.exists(path):
                if not a.fetch:
                    sys.exit("fontpkg: %s is not in %s (--fetch downloads it)" % (fn, d))
                with urllib.request.urlopen(MIRROR + fn) as r, open(path + ".part", "wb") as o:
                    o.write(r.read())
                os.replace(path + ".part", path)
            b = open(path, "rb").read()
            why = apkverify.check_apk(f, b)
            if why:
                sys.exit("fontpkg: %s: %s" % (fn, why))
            ver = ver or f["V"].split("-r")[0]
            got = files_of(b, pattern)
            if not got:
                sys.exit("fontpkg: nothing of %s matches %s" % (fn, pattern))
            for p, (data, mode) in sorted(got.items()):
                sha = hashlib.sha256(data).hexdigest()
                st = os.path.join(a.store, sha)
                if not os.path.exists(st) or os.path.getsize(st) != len(data):
                    with open(st + ".part", "wb") as o:
                        o.write(data)
                    os.replace(st + ".part", st)
                if a.root:
                    out = os.path.join(a.root, p)
                    os.makedirs(os.path.dirname(out), exist_ok=True)
                    with open(out, "wb") as o:
                        o.write(data)
                lines.append("/%s %d %s %04o fonts/%s\n" % (p, len(data), sha, mode, apk))
                sums.append((sha, len(data), "/" + p))
                disk.append("/" + p)
        body = ["# pkg/%s.pkg -- written by tools/alpine/fontpkg.py from Alpine v3.25 (verified apks; docs/fonts.md);" % name,
                "# its files come from the deployer (pkg/alpine-files.txt, tagged fonts/), at Alpine's own paths.",
                "name     = " + name, "kind     = data", "summary  = " + summary % ver, "section  = Data",
                "required = 0", "default  = %d" % default,
                "files    = " + " \\\n           ".join("%s=@deployer" % p for p in sorted(disk))]
        with open(os.path.join(a.tree, "pkg", name + ".pkg"), "w") as o:
            o.write("\n".join(body) + "\n")
        size = sum(n for _, n, p in sums if p in disk)
        print("fontpkg: %-16s %3d files %6.1f MB  default=%d" % (name, len(disk), size / 1e6, default))
    listed = os.path.join(a.tree, "pkg", "alpine-files.txt")
    with open(listed) as f:
        keep = [ln for ln in f if " fonts/" not in ln]
    with open(listed, "w") as f:
        f.writelines(keep + sorted(lines))
    print("fontpkg: %d files in %s, %d lines in pkg/alpine-files.txt" % (len(sums), a.store, len(lines)))


if __name__ == "__main__":
    main()
