#!/usr/bin/env python3
"""apkverify.py -- check a cache of Alpine apks against the signed APKINDEX (apk v2 format).
  apkverify.py KEYDIR REPO_DIR [REPO_DIR...]
REPO_DIR holds APKINDEX.tar.gz and the .apk files (e.g. .../v3.25/main/x86_64).
1. The index: its first gzip stream is the signature (.SIGN.RSA.<key>), RSA/SHA-1 over the
   second stream's compressed bytes; checked with openssl and the named key from KEYDIR.
2. Each apk: the gzip streams are signature, control, data.  The index's C: is "Q1" +
   base64(SHA-1 of the control stream); the control's .PKGINFO has datahash = SHA-256 of
   the data stream.  Both must match.  Exit 1 on any mismatch.
"""
import base64
import hashlib
import io
import os
import subprocess
import sys
import tarfile
import tempfile
import zlib


def streams(b):
    out, off = [], 0
    while off < len(b):
        d = zlib.decompressobj(31)
        raw = d.decompress(b[off:])
        if not d.eof:
            raise ValueError("truncated gzip stream")
        end = len(b) - len(d.unused_data)
        out.append((b[off:end], raw))
        off = end
    return out


def members(raw):
    # control/signature segments are tars without an end marker: read what is there
    t = tarfile.open(fileobj=io.BytesIO(raw + b"\0" * 1024), mode="r:")
    return {m.name: t.extractfile(m).read() for m in t.getmembers() if m.isfile()}


def check_index(keydir, path):
    s = streams(open(path, "rb").read())
    sig = members(s[0][1])
    (name, blob), = [(k, v) for k, v in sig.items() if k.startswith(".SIGN.RSA")]
    key = os.path.join(keydir, name.split(".", 3)[3])
    with tempfile.TemporaryDirectory() as td:
        open(os.path.join(td, "sig"), "wb").write(blob)
        open(os.path.join(td, "data"), "wb").write(b"".join(x[0] for x in s[1:]))
        alg = "-sha256" if name.startswith(".SIGN.RSA256.") else "-sha1"
        r = subprocess.run(["openssl", "dgst", alg, "-verify", key, "-signature",
                            os.path.join(td, "sig"), os.path.join(td, "data")], capture_output=True, text=True)
    if r.returncode:
        raise SystemExit("%s: index signature BAD (%s)" % (path, r.stdout.strip() or r.stderr.strip()))
    idx = members(b"".join(x[1] for x in s[1:]))["APKINDEX"].decode()
    pk = {}
    for blk in idx.split("\n\n"):
        f = dict((ln[0], ln[2:]) for ln in blk.split("\n") if len(ln) > 2 and ln[1] == ":")
        if "P" in f:
            pk["%s-%s.apk" % (f["P"], f["V"])] = f
    return pk


def main():
    keydir, dirs = sys.argv[1], sys.argv[2:]
    bad = n = 0
    for d in dirs:
        pk = check_index(keydir, os.path.join(d, "APKINDEX.tar.gz"))
        for fn in sorted(os.listdir(d)):
            if not fn.endswith(".apk"):
                continue
            n += 1
            f = pk.get(fn)
            b = open(os.path.join(d, fn), "rb").read()
            why = None
            if not f:
                why = "not in the index"
            elif int(f.get("S", -1)) != len(b):
                why = "size %d, index %s" % (len(b), f.get("S"))
            else:
                s = streams(b)
                if len(s) != 3:
                    why = "%d gzip streams" % len(s)
                elif "Q1" + base64.b64encode(hashlib.sha1(s[1][0]).digest()).decode() != f["C"]:
                    why = "control hash differs from C:"
                else:
                    info = members(s[1][1]).get(".PKGINFO", b"").decode()
                    dh = [ln.split(" = ", 1)[1] for ln in info.split("\n") if ln.startswith("datahash = ")]
                    if not dh or hashlib.sha256(s[2][0]).hexdigest() != dh[0]:
                        why = "data hash differs from .PKGINFO datahash"
            if why:
                bad += 1
                print("BAD %s/%s: %s" % (d, fn, why))
    print("apkverify: %d apks, %d bad; indexes signed by Alpine's key" % (n, bad))
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
