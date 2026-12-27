#!/usr/bin/env python3
"""mkpkg.py DEBS TREE STORE -- package app-chrome: the Debian files it carries besides dv-chrome, their lines in pkg/alpine-files.txt
(the list of files the release tool adds, tagged debian/app-chrome) and the files themselves in STORE, by SHA-256.  Then pkg/app-chrome.pkg's list of files.

DEBS holds Debian's packages, each checked against the signed InRelease -> Packages -> SHA-256: fonts-liberation, fonts-dejavu-core and
fonts-noto-color-emoji (the fonts Chrome draws pages and its own window with: DeviOS has none for glibc's fontconfig) and libgtk-3-common (GTK's settings
schemas: Chrome's file chooser is GTK's, and GTK ends the program without org.gtk.Settings.FileChooser).  The schemas are compiled here with
glib-compile-schemas, the way Debian's trigger does it on a Debian computer.  The packages are read as data; nothing of them is run.

The glibc set itself (the libraries) is package lib-debian's, shared with app-discord (tools/discord/mkpkg.py)."""
import hashlib, io, os, shutil, subprocess, sys, tarfile, tempfile

DEBS, TREE, STORE = sys.argv[1:4]
OUT = "/usr/lib/dv-chrome"
OWN = ["/usr/bin/dv-chrome=build/apps/dv-chrome", "/usr/lib/dv-chrome/alsa.conf=data/usr/lib/dv-chrome/alsa.conf",
       "/usr/lib/dv-chrome/fonts.conf=data/usr/lib/dv-chrome/fonts.conf", "/usr/share/applications/chrome.desktop=data/usr/share/applications/chrome.desktop"]
FONTS = {"fonts-liberation": "usr/share/fonts/truetype/liberation/", "fonts-dejavu-core": "usr/share/fonts/truetype/dejavu/",
         "fonts-noto-color-emoji": "usr/share/fonts/truetype/noto/"}
SCHEMAS = ("libgtk-3-common", "usr/share/glib-2.0/schemas/")


def data_tar(deb):
    b = open(deb, "rb").read()
    if b[:8] != b"!<arch>\n":
        sys.exit("mkpkg: %s is not a Debian package" % deb)
    o = 8
    while o + 60 <= len(b):
        name, size = b[o:o + 16].decode().strip().rstrip("/"), int(b[o + 48:o + 58].decode())
        if name.startswith("data.tar"):
            return tarfile.open(fileobj=io.BytesIO(b[o + 60:o + 60 + size]))
        o += 60 + size + (size & 1)
    sys.exit("mkpkg: %s has no data" % deb)


def files_of(pkg, below, ends):
    t = data_tar(os.path.join(DEBS, pkg + ".deb"))
    out = []
    for m in t.getmembers():
        n = m.name[2:] if m.name.startswith("./") else m.name
        if m.isfile() and n.startswith(below) and n.endswith(ends) and "/" not in n[len(below):]:
            out.append((os.path.basename(n), t.extractfile(m).read()))
    if not out:
        sys.exit("mkpkg: nothing in %s" % pkg)
    return out


def main():
    want = []                                           # (disk path, bytes)
    for pkg, below in FONTS.items():
        want += [(OUT + "/fonts/" + n, b) for n, b in files_of(pkg, below, (".ttf", ".otf"))]
    with tempfile.TemporaryDirectory() as t:
        for n, b in files_of(SCHEMAS[0], SCHEMAS[1], ".gschema.xml"):
            open(os.path.join(t, n), "wb").write(b)
        subprocess.run(["glib-compile-schemas", "--strict", t], check=True)
        want.append((OUT + "/schemas/gschemas.compiled", open(os.path.join(t, "gschemas.compiled"), "rb").read()))
    os.makedirs(STORE, exist_ok=True)
    lines, total = [], 0
    for disk, b in sorted(want):
        h = hashlib.sha256(b).hexdigest()
        if not os.path.exists(os.path.join(STORE, h)):
            open(os.path.join(STORE, h + ".tmp"), "wb").write(b)
            os.replace(os.path.join(STORE, h + ".tmp"), os.path.join(STORE, h))
        lines.append("%s %d %s 0644 debian/app-chrome\n" % (disk, len(b), h))
        total += len(b)
    path = os.path.join(TREE, "pkg", "alpine-files.txt")
    keep = [l for l in open(path) if not l.rstrip().endswith(" debian/app-chrome")]
    open(path, "w").writelines(keep + lines)
    pkgf = os.path.join(TREE, "pkg", "app-chrome.pkg")
    head = open(pkgf).read().split("files    =")[0]
    files = OWN + ["%s=@deployer" % d for d, _ in sorted(want)]
    open(pkgf, "w").write(head + "files    = " + " \\\n           ".join(files) + "\n")
    print("mkpkg: %d files, %.1f MB" % (len(want), total / 1e6))


main()
