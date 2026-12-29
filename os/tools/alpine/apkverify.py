#!/usr/bin/env python3
"""apkverify.py -- check a cache of Alpine apks against the signed APKINDEX (apk v2 format).
  apkverify.py KEYDIR REPO_DIR [REPO_DIR...]
REPO_DIR holds APKINDEX.tar.gz and the .apk files (e.g. .../v3.25/main/x86_64).
1. The index: its first gzip stream is the signature (.SIGN.RSA.<key>), RSA/SHA-1 over the
   second stream's compressed bytes; checked with openssl and the named key from KEYDIR.
   Without an openssl program (the test PC) the same RSASSA-PKCS1-v1_5 check runs in Python
   (rsa_verify).
2. Each apk: the gzip streams are signature, control, data.  The index's C: is "Q1" +
   base64(SHA-1 of the control stream); the control's .PKGINFO has datahash = SHA-256 of
   the data stream.  Both must match.  Exit 1 on any mismatch.
"""
import base64
import hashlib
import io
import os
import shutil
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


def der(b, o):
    """(tag, content start, content end) of the DER element at o"""
    tag, n = b[o], b[o + 1]
    o += 2
    if n & 0x80:
        k = n & 0x7F
        n = int.from_bytes(b[o:o + k], "big")
        o += k
    return tag, o, o + n


def rsa_verify(keypath, sig, data, alg):
    """RSASSA-PKCS1-v1_5 (what openssl dgst -verify checks) with a PEM public key: None if good, else why"""
    pem = open(keypath).read()
    body = "".join(ln for ln in pem.splitlines() if ln and not ln.startswith("-----"))
    b = base64.b64decode(body)
    _, o, _ = der(b, 0)                         # SubjectPublicKeyInfo
    _, ao, ae = der(b, o)                       # AlgorithmIdentifier
    tag, bo, _ = der(b, ae)                     # BIT STRING: 0 unused bits, then RSAPublicKey
    if tag != 3:
        return "not an RSA public key"
    _, ko, _ = der(b, bo + 1)
    _, no, ne = der(b, ko)
    n = int.from_bytes(b[no:ne], "big")
    _, eo, ee = der(b, ne)
    e = int.from_bytes(b[eo:ee], "big")
    k = (n.bit_length() + 7) // 8
    if len(sig) != k:
        return "signature length %d, key %d" % (len(sig), k)
    em = pow(int.from_bytes(sig, "big"), e, n).to_bytes(k, "big")
    prefix = {"sha1": bytes.fromhex("3021300906052b0e03021a05000414"),
              "sha256": bytes.fromhex("3031300d060960864801650304020105000420")}[alg]
    t = prefix + hashlib.new(alg, data).digest()
    want = b"\x00\x01" + b"\xff" * (k - len(t) - 3) + b"\x00" + t
    return None if em == want else "Verification failure"


def check_index(keydir, path):
    s = streams(open(path, "rb").read())
    sig = members(s[0][1])
    (name, blob), = [(k, v) for k, v in sig.items() if k.startswith(".SIGN.RSA")]
    key = os.path.join(keydir, name.split(".", 3)[3])
    if not os.path.exists(key):                 # the tree's data/etc/apk/keys names them by their last part (6165ee59.rsa.pub)
        key = os.path.join(keydir, key.rsplit("-", 1)[-1])
    with tempfile.TemporaryDirectory() as td:
        open(os.path.join(td, "sig"), "wb").write(blob)
        open(os.path.join(td, "data"), "wb").write(b"".join(x[0] for x in s[1:]))
        alg = "-sha256" if name.startswith(".SIGN.RSA256.") else "-sha1"
        if shutil.which("openssl"):
            r = subprocess.run(["openssl", "dgst", alg, "-verify", key, "-signature",
                                os.path.join(td, "sig"), os.path.join(td, "data")], capture_output=True, text=True)
            why = (r.stdout.strip() or r.stderr.strip()) if r.returncode else None
        else:                                       # a PC without openssl (the test PC): the same check in Python
            why = rsa_verify(key, blob, b"".join(x[0] for x in s[1:]), alg[1:])
    if why:
        raise SystemExit("%s: index signature BAD (%s)" % (path, why))
    idx = members(b"".join(x[1] for x in s[1:]))["APKINDEX"].decode()
    pk = {}
    for blk in idx.split("\n\n"):
        f = dict((ln[0], ln[2:]) for ln in blk.split("\n") if len(ln) > 2 and ln[1] == ":")
        if "P" in f:
            pk["%s-%s.apk" % (f["P"], f["V"])] = f
    return pk


def check_apk(f, b):
    """None when the apk's bytes b match its index entry f (signed C: and the control's datahash), else why not"""
    if not f:
        return "not in the index"
    if int(f.get("S", -1)) != len(b):
        return "size %d, index %s" % (len(b), f.get("S"))
    s = streams(b)
    if len(s) != 3:
        return "%d gzip streams" % len(s)
    if "Q1" + base64.b64encode(hashlib.sha1(s[1][0]).digest()).decode() != f["C"]:
        return "control hash differs from C:"
    info = members(s[1][1]).get(".PKGINFO", b"").decode()
    dh = [ln.split(" = ", 1)[1] for ln in info.split("\n") if ln.startswith("datahash = ")]
    if not dh or hashlib.sha256(s[2][0]).hexdigest() != dh[0]:
        return "data hash differs from .PKGINFO datahash"
    return None


def main():
    keydir, dirs = sys.argv[1], sys.argv[2:]
    bad = n = 0
    for d in dirs:
        pk = check_index(keydir, os.path.join(d, "APKINDEX.tar.gz"))
        for fn in sorted(os.listdir(d)):
            if not fn.endswith(".apk"):
                continue
            n += 1
            why = check_apk(pk.get(fn), open(os.path.join(d, fn), "rb").read())
            if why:
                bad += 1
                print("BAD %s/%s: %s" % (d, fn, why))
    print("apkverify: %d apks, %d bad; indexes signed by Alpine's key" % (n, bad))
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
