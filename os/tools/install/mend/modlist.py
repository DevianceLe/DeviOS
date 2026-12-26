"""modlist.py TREE BUILD SUMS OUT -- the list that vouches for a core's kept add-ons, to be signed with your feed's key: openssl dgst -sha256 -sign update-signing-key.pem -out OUT.sig OUT.
SUMS: what `sha256sum /lib/modules/core-<id>/*.ko` says on the drive.  Every one of them has to be, byte for byte, an add-on that TREE has built; otherwise nothing is written."""
import hashlib, json, os, re, sys
tree, build, sums, out = sys.argv[1:]
abi = re.search(r'KABI_HASH "(\w+)"', open(tree + "/kernel/kabi.h").read()).group(1)
files, bad = [], []
for l in open(sums):
    if not l.strip(): continue
    h, p = l.split(); n = os.path.basename(p); f = tree + "/kernel/mod/" + n
    b = open(f, "rb").read() if os.path.exists(f) else b""
    if hashlib.sha256(b).hexdigest() != h: bad.append(n)
    files.append({"path": "/lib/modules/%s/%s" % (abi, n), "size": len(b), "sha256": h, "kind": "data"})
if bad or not files: sys.exit("not the add-ons that this tree has built: %s" % (" ".join(bad) or "none named"))
json.dump({"format": 1, "build": build, "files": sorted(files, key=lambda x: x["path"])}, open(out, "w"), indent=1)
print("%d add-ons, all as built: %s" % (len(files), out))
