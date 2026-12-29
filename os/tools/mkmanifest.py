#!/usr/bin/env python3
"""mkmanifest.py -- write the OSDESK manifest + file data into the disk image.

The kernel's media root (kernel/addons/disk/mediafs.c) reads a small manifest
from a free region of the bootable disk plus the raw file data behind it.
This script builds that manifest so the desktop can browse and load them, and
so the Stage-0 loader can read program images.

The file set is the union of:
  * every regular file under <srcdir> (walked recursively; hidden files/dirs
    are skipped), shipped at its path relative to <srcdir> with a leading "/";
  * any extra "MANIFEST_PATH=HOST_PATH" arguments, for build artifacts that do
    not live in the source tree (e.g. the loader stub, the cross-compiled
    compiler binary, hello.c, stdint.h).

Caps: at most 128 entries, a manifest of
at most 16384 bytes, paths of at most 63 bytes, no path twice.  Everything is
checked before the image is touched: a refused run writes nothing and exits 1.

Packed trees: when the files do not fit those caps
(the ported libraries' headers, Python's standard library), whole
directories are packed into one entry each.  Such an entry's path ends in
"/" (e.g. "/usr/include/") and its data is a ustar of the files under it
(regular files only, mode 0755, 0644 or 0600, every member's data 512-aligned);
kernel/addons/disk/mediafs.c shows each member as a file under that directory.  The
directories are chosen here: first an ancestor of every path over 63 bytes,
then, while there are more than 128 entries, the directory (two or more
levels deep, else one) that saves the most entries.  --list and --extract
see the members as ordinary files (their own sizes and data offsets).

Usage:
  python3 tools/mkmanifest.py <img> <srcdir> [MANIFEST_PATH=HOST_PATH]...
  python3 tools/mkmanifest.py --leave-optional TREE [--keep NAME,...] <img> <srcdir> [...]
      a medium that installs DeviOS (dv-install copies all of it onto the drive): the
      files of <srcdir> that belong to optional packages (TREE/pkg/*.pkg, neither
      required nor default; their add-ons and firmware aside) stay out, unless an
      extra argument brings one or --keep names its package (tools/pkgopt.py).
      Without it every file of <srcdir> goes in, as before.
  python3 tools/mkmanifest.py --list <img>
      one line per entry: path, size in bytes, data offset in sectors from
      the data LBA (4001000)
  python3 tools/mkmanifest.py --extract <img> <path> <out>
      copy one file's data out of the image

Examples:
  python3 tools/mkmanifest.py devios.img data
  python3 tools/mkmanifest.py devios.img data /usr/bin/devios-bootcheck=build/apps/bootcheck
  python3 tools/mkmanifest.py --list devios.img
  python3 tools/mkmanifest.py --extract devios.img /README.txt /tmp/README.txt
"""
import io
import os
import struct
import sys
import tarfile

MANIFEST_LBA = 4000000
DATA_LBA = 4001000
MAX_ENTRIES = 128         # the kernel's first reader had room for these
MANIFEST_CAP = 16384      # kernel/addons/disk/mediafs.c MAN_BYTES (32 sectors)
PATH_MAX = 63             # an entry's path field
MAGIC = b"OSDESKMT"


def walk_data(src):
    """Yield (manifest_path, host_path) for every regular file under src."""
    out = []
    for root, dirs, files in os.walk(src):
        dirs.sort()
        # skip hidden directories so .git and friends never ship
        dirs[:] = [d for d in dirs if not d.startswith(".")]
        for name in sorted(files):
            if name.startswith("."):
                continue
            host = os.path.join(root, name)
            rel = os.path.relpath(host, src).replace(os.sep, "/")
            out.append(("/" + rel, host))
    return out


def err(msg):
    sys.stderr.write("mkmanifest: %s\n" % msg)


def emit(text):
    """Write to stdout; a reader that quit early (`| head -1`) is fine."""
    try:
        sys.stdout.write(text)
        sys.stdout.flush()
    except BrokenPipeError:
        devnull = os.open(os.devnull, os.O_WRONLY)
        os.dup2(devnull, sys.stdout.fileno())


def read_manifest(img):
    """Parse the manifest in img: a list of (path, size, offset_sectors)."""
    with open(img, "rb") as f:
        f.seek(MANIFEST_LBA * 512)
        man = f.read(MANIFEST_CAP)
    if len(man) < 16 or man[:8] != MAGIC:
        raise ValueError("%s has no OSDESK manifest at LBA %d" % (img, MANIFEST_LBA))
    version, count = struct.unpack_from("<II", man, 8)
    if version != 1:
        raise ValueError("%s: unsupported manifest version %d" % (img, version))
    out = []
    off = 16
    for _ in range(count):
        if off + 2 > len(man):
            raise ValueError("%s: manifest truncated" % img)
        (plen,) = struct.unpack_from("<H", man, off)
        off += 2
        if off + plen + 12 > len(man):
            raise ValueError("%s: manifest truncated" % img)
        path = man[off:off + plen].decode("utf-8", "replace")
        off += plen
        dlen, doff, _disk = struct.unpack_from("<III", man, off)
        off += 12
        if path.endswith("/"):
            out += tree_members(img, path, dlen, doff)
        else:
            out.append((path, dlen, doff))
    return out


def tree_members(img, path, dlen, doff):
    """a packed tree's members: (path, size, offset_sectors from the data LBA)"""
    out = []
    with open(img, "rb") as f:
        f.seek((DATA_LBA + doff) * 512)
        data = f.read(dlen)
    with tarfile.open(fileobj=io.BytesIO(data), mode="r:") as t:
        for ti in t:
            if ti.isreg():
                assert ti.offset_data % 512 == 0
                out.append((path + ti.name, ti.size, doff + ti.offset_data // 512))
    return out


def plan_packs(paths):
    """the directories to pack so that paths fit the caps (section "Packed trees")"""
    packs = set()

    def covered(m):
        return any(m.startswith(p + "/") for p in packs)

    def add(d):
        for p in [p for p in packs if p.startswith(d + "/")]:
            packs.discard(p)
        packs.add(d)

    for m in paths:
        if len(m.encode()) > PATH_MAX and not covered(m):
            parts = m.split("/")[1:-1]
            fits = ["/" + "/".join(parts[:i]) for i in range(1, len(parts) + 1)
                    if len(("/" + "/".join(parts[:i]) + "/").encode()) <= PATH_MAX]
            if not fits:
                return None
            deep = [d for d in fits if d.count("/") >= 2]
            add(deep[-1] if deep else fits[-1])
    while len([m for m in paths if not covered(m)]) + len(packs) > MAX_ENTRIES:
        under = {}
        for m in paths:
            parts = m.split("/")[1:-1]
            for i in range(1, len(parts) + 1):
                d = "/" + "/".join(parts[:i])
                if not any(d == p or d.startswith(p + "/") for p in packs):
                    under.setdefault(d, set()).add(m)
        best = None
        for d, ms in under.items():
            n = len([m for m in ms if not covered(m)]) + len([p for p in packs if p.startswith(d + "/")])
            gain = n - 1
            key = (d.count("/") >= 2, gain, -len(d))
            if gain > 0 and len((d + "/").encode()) <= PATH_MAX and (best is None or key > best[0]):
                best = (key, d)
        if best is None:
            return None
        add(best[1])
    return packs


def pack_tree(d, members):
    """a ustar of members [(path under d, host path)]: bytes"""
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w", format=tarfile.USTAR_FORMAT) as t:
        for rel, host in members:
            st = os.stat(host)
            ti = tarfile.TarInfo(rel)
            ti.size, ti.mtime = st.st_size, 0
            ti.mode = 0o600 if not st.st_mode & 0o077 else 0o755 if st.st_mode & 0o111 else 0o644
            with open(host, "rb") as hf:
                t.addfile(ti, hf)
    return buf.getvalue()


def cmd_list(img):
    try:
        entries = read_manifest(img)
    except (OSError, ValueError) as e:
        err(str(e))
        return 1
    emit("".join("%s %d %d\n" % e for e in entries))
    return 0


def cmd_extract(img, path, out):
    try:
        entries = read_manifest(img)
    except (OSError, ValueError) as e:
        err(str(e))
        return 1
    for mpath, dlen, doff in entries:
        if mpath == path:
            with open(img, "rb") as f:
                f.seek((DATA_LBA + doff) * 512)
                data = f.read(dlen)
            if len(data) != dlen:
                err("%s: the data of %s runs past the end of the image" % (img, path))
                return 1
            with open(out, "wb") as o:
                o.write(data)
            return 0
    err("%s: no entry %s" % (img, path))
    return 1


def cmd_write(img, src, extra_args, leave=None):
    extras = []
    for a in extra_args:
        if "=" not in a:
            err("extra arg %r must be MANIFEST_PATH=HOST_PATH" % a)
            return 2
        mpath, hpath = a.split("=", 1)
        if not mpath.startswith("/"):
            mpath = "/" + mpath
        extras.append((mpath, hpath))

    walked = walk_data(src)
    if leave is not None:               # --leave-optional: a medium that installs; the optional packages' files of srcdir stay out
        sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
        import pkgopt
        gone = pkgopt.optional_paths(leave[0], keep=leave[1])
        kept = [(m, h) for m, h in walked if not pkgopt.left_out(m, gone)]     # an extra argument may still name one
        if len(kept) != len(walked):
            err("left out %d files of optional packages (%s)" % (len(walked) - len(kept), ", ".join(
                sorted(m for m, _ in walked if (m, _) not in kept)[:4]) + (" ..." if len(walked) - len(kept) > 4 else "")))
        walked = kept
    files_src = walked + extras

    # --- validate everything before the image is touched ---
    problems = []
    seen = set()
    for mpath, hpath in files_src:
        if mpath in seen:
            problems.append("path %s is listed twice" % mpath)
        seen.add(mpath)
        if not os.path.isfile(hpath):
            problems.append("%s: no such file %s" % (mpath, hpath))
    packs = set()
    if len(files_src) > MAX_ENTRIES or any(len(m.encode()) > PATH_MAX for m, _ in files_src):
        packs = plan_packs([m for m, _ in files_src])
        if packs is None:
            packs = set()
            problems.append("%d files do not fit the %d-entry cap even packed" % (len(files_src), MAX_ENTRIES))
    # a private file (mode 600 on the host) stays one: only a packed tree has modes, so its directory is packed
    for m, h in files_src:
        d = m.rsplit("/", 1)[0]
        if not problems and d and not os.stat(h).st_mode & 0o077 and not any(m.startswith(p + "/") for p in packs):
            packs = {p for p in packs if not p.startswith(d + "/")} | {d}
    entries_src = []        # (manifest path, host path or None, tree members or None)
    for d in sorted(packs):
        entries_src.append((d + "/", None, [(m[len(d) + 1:], h) for m, h in files_src if m.startswith(d + "/")]))
    for m, h in files_src:
        if not any(m.startswith(d + "/") for d in packs):
            entries_src.append((m, h, None))
    for mpath, _, members in entries_src:
        nb = len(mpath.encode())
        if nb > PATH_MAX:
            problems.append("path %s is %d bytes, over the %d-byte cap" % (mpath, nb, PATH_MAX))
        for rel, _ in members or ():
            if len(rel.encode()) > 255:
                problems.append("path %s%s is too long for a packed tree" % (mpath, rel))
    if len(entries_src) > MAX_ENTRIES:
        problems.append("%d entries exceed the %d-entry cap" % (len(entries_src), MAX_ENTRIES))
    man_len = 16 + sum(2 + len(m.encode()) + 12 for m, _, _ in entries_src)
    if man_len > MANIFEST_CAP:
        problems.append("manifest of %d bytes exceeds the %d-byte cap"
                        % (man_len, MANIFEST_CAP))
    if not os.path.isfile(img):
        problems.append("image %s does not exist" % img)
    datas = {}
    if not problems:
        for mpath, hpath, members in entries_src:
            if members is not None:
                try:
                    datas[mpath] = pack_tree(mpath, members)
                except (ValueError, OSError) as e:
                    problems.append("packed tree %s: %s" % (mpath, e))
    if not problems:
        need = DATA_LBA * 512 + sum(-(-(len(datas[m]) if m in datas else os.path.getsize(h)) // 512) * 512
                                    for m, h, _ in entries_src)
        if os.path.getsize(img) < need:
            problems.append("image %s is %d bytes, the data needs %d"
                            % (img, os.path.getsize(img), need))
    if problems:
        for p in problems:
            err(p)
        err("refused; the image was not modified")
        return 1

    blob = bytearray()
    entries = []
    for mpath, hpath, _ in entries_src:
        if mpath in datas:
            data = datas[mpath]
        else:
            with open(hpath, "rb") as hf:
                data = hf.read()
        if len(blob) % 512:
            blob += b"\x00" * (512 - len(blob) % 512)
        off_sec = len(blob) // 512
        blob += data
        entries.append((mpath, len(data), off_sec))
    if len(blob) % 512:
        blob += b"\x00" * (512 - len(blob) % 512)

    man = MAGIC + struct.pack("<II", 1, len(entries))
    for mpath, dlen, off in entries:
        pb = mpath.encode()
        man += struct.pack("<H", len(pb)) + pb + struct.pack("<III", dlen, off, dlen)

    with open(img, "r+b") as f:
        f.seek(MANIFEST_LBA * 512)
        f.write(man + b"\x00" * (MANIFEST_CAP - len(man)))
        f.seek(DATA_LBA * 512)
        f.write(blob)

    lines = ["manifest: %d entries, %d bytes; data: %d sectors at LBA %d\n"
             % (len(entries), len(man), len(blob) // 512, DATA_LBA)]
    lines += ["  %s (%d bytes%s)\n" % (mpath, dlen, ", packed tree of %d files"
                                         % len([1 for m, _, mb in entries_src if m == mpath for _ in mb])
                                         if mpath in datas else "") for mpath, dlen, _ in entries]
    emit("".join(lines))
    return 0


def main():
    argv = sys.argv[1:]
    if argv[:1] == ["--list"]:
        if len(argv) != 2:
            sys.stderr.write(__doc__)
            return 2
        return cmd_list(argv[1])
    if argv[:1] == ["--extract"]:
        if len(argv) != 4:
            sys.stderr.write(__doc__)
            return 2
        return cmd_extract(argv[1], argv[2], argv[3])
    leave = None
    while argv[:1] in (["--leave-optional"], ["--keep"]):
        if len(argv) < 2:
            sys.stderr.write(__doc__)
            return 2
        if argv[0] == "--leave-optional":
            leave = (argv[1], leave[1] if leave else ())
        else:
            leave = (leave[0] if leave else os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."),
                     tuple(x for x in argv[1].replace(",", " ").split() if x))
        argv = argv[2:]
    if len(argv) < 2 or argv[0].startswith("--"):
        sys.stderr.write(__doc__)
        return 2
    return cmd_write(argv[0], argv[1], argv[2:], leave)


if __name__ == "__main__":
    sys.exit(main())
