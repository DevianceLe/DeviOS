#!/usr/bin/env python3
"""mesadebs.py DIR TREE -- Debian 13 (trixie)'s Mesa for lib-debian-gpu (docs/gpu-unified.md): fetch, check and unpack, nothing run.

1. dists/{trixie,trixie-updates}/InRelease from deb.debian.org and trixie-security's from security.debian.org.  Each must carry a good
   signature by a key in KEYS (Debian's archive keys and security archive keys, 12 and 13).  The keys are DIR/keys/*.asc
   (https://ftp-master.debian.org/keys/); the fingerprints below are what https://ftp-master.debian.org/keys.html states, and the
   archive keys' agree with docs/discord-files.md (checked with gpgv). The check is this file's own (OpenPGP v4,
   RSA with PKCS#1 v1.5; a subkey counts only with a good binding signature by its primary key, unexpired at the signature's time).
2. main/binary-amd64/Packages.xz of each, by the SHA-256 and size in its InRelease; a package's newest version of the three wins.
3. The packages: SEEDS and what they depend on (Depends, Pre-Depends), except data-only ones (SKIP) and the ones whose library lib-debian
   carries already (pkg/lib-debian.pkg names the file).  Each .deb by the SHA-256 in Packages, and, where docs/discord-files.md has
   the same version, by the hash there too.
4. Each one's data.tar unpacked into DIR/x/<package>/ by Python's tarfile (members with absolute paths or ".." refused).
DIR/list.tsv: package, version, bytes, SHA-256, suite.  Downloads with curl, at most once (a .deb that is there is checked again)."""
import base64, hashlib, io, os, re, struct, subprocess, sys, tarfile, time

DIR, TREE = sys.argv[1:3]
KEYS = {"archive": {"B8B80B5B623EAB6AD8775C45B7C5D7D6350947F8": "Debian 12/bookworm archive signing key",
                    "04B54C3CDCA79751B16BC6B5225629DF75B188BD": "Debian 13/trixie archive signing key"},
        "security": {"05AB90340C0C5E797F44A8C8254CF3B5AEC0A8F0": "Debian 12/bookworm security archive signing key",
                     "5E04A1E3223A19A20706E20F9904613D4CCE68C6": "Debian 13/trixie security archive signing key"}}
SUITES = [("trixie", "https://deb.debian.org/debian", "archive"), ("trixie-updates", "https://deb.debian.org/debian", "archive"),
          ("trixie-security", "https://security.debian.org/debian-security", "security")]
SEEDS = "libegl1 libgles2 libglvnd0 libegl-mesa0 libgbm1 mesa-libgallium libgl1-mesa-dri mesa-vulkan-drivers libvulkan1".split()
SKIP = set("""debconf debconf-2.0 dpkg perl-base libdrm-common libgl1-mesa-dri-dummy libglvnd0-dummy gcc-14-base libsensors-config
libsensors4 libc6 libgcc-s1 libstdc++6 zlib1g libx11-6 libx11-data libxcb1 libwayland-client0 libexpat1 libdrm2 libffi8 libudev1 libgbm1-dummy""".split())
DER = {2: bytes.fromhex("3021300906052b0e03021a05000414"), 8: bytes.fromhex("3031300d060960864801650304020105000420"),
       10: bytes.fromhex("3051300d060960864801650304020305000440")}
HASH = {2: hashlib.sha1, 8: hashlib.sha256, 10: hashlib.sha512}


def curl(url, out):
    subprocess.run(["curl", "-sS", "--fail", "-o", out + ".part", url], check=True)
    os.replace(out + ".part", out)


# ------------------------------------------------------------------ OpenPGP, only what Debian's InRelease needs
def packets(b):
    i = 0
    while i < len(b):
        h = b[i]; i += 1
        if not h & 0x80:
            raise ValueError("not OpenPGP")
        if h & 0x40:
            tag, l = h & 63, b[i]; i += 1
            if 192 <= l < 224:
                l = ((l - 192) << 8) + b[i] + 192; i += 1
            elif l == 255:
                l = struct.unpack(">I", b[i:i + 4])[0]; i += 4
            elif l >= 224:
                raise ValueError("partial lengths")
        else:
            tag, n = (h >> 2) & 15, [1, 2, 4][h & 3]
            l = int.from_bytes(b[i:i + n], "big"); i += n
        yield tag, b[i:i + l]
        i += l


def dearmor(t, what):
    a = t.split("-----BEGIN PGP %s-----" % what)[1].split("-----END PGP %s-----" % what)[0].strip().split("\n")
    a = [x.strip() for x in a if x.strip() and ": " not in x]          # (the armor's header lines, Comment: Version:)
    return base64.b64decode("".join(x for x in a if not x.startswith("=")))


def mpi(b, i):
    n = (struct.unpack(">H", b[i:i + 2])[0] + 7) // 8
    return int.from_bytes(b[i + 2:i + 2 + n], "big"), i + 2 + n


def subpackets(b):
    i, out = 0, []
    while i < len(b):
        l = b[i]; i += 1
        if 192 <= l < 255:
            l = ((l - 192) << 8) + b[i] + 192; i += 1
        elif l == 255:
            l = struct.unpack(">I", b[i:i + 4])[0]; i += 4
        out.append((b[i] & 127, b[i + 1:i + l]))
        i += l
    return out


def sig_parse(p):
    if p[0] != 4:
        return None
    hl = struct.unpack(">H", p[4:6])[0]
    ul = struct.unpack(">H", p[6 + hl:8 + hl])[0]
    s = {"type": p[1], "pk": p[2], "hash": p[3], "hashed": p[:6 + hl], "sub": dict(subpackets(p[6:6 + hl])),
         "unsub": dict(subpackets(p[8 + hl:8 + hl + ul]))}
    s["left"] = p[8 + hl + ul:10 + hl + ul]
    s["s"] = mpi(p, 10 + hl + ul)[0] if p[2] == 1 else None
    fp = s["sub"].get(33)
    s["issuer"] = fp[1:].hex().upper() if fp else None
    s["created"] = struct.unpack(">I", s["sub"][2])[0] if 2 in s["sub"] else 0
    return s


def sig_ok(s, data, key):
    """data: what is hashed before the signature's own part; key: (n, e)"""
    if s["pk"] != 1 or s["hash"] not in HASH or not key:
        return False
    h = HASH[s["hash"]](data + s["hashed"] + b"\x04\xff" + struct.pack(">I", len(s["hashed"]))).digest()
    if h[:2] != s["left"]:
        return False
    n, e = key
    k = (n.bit_length() + 7) // 8
    t = DER[s["hash"]] + h
    want = b"\x00\x01" + b"\xff" * (k - 3 - len(t)) + b"\x00" + t
    return pow(s["s"], e, n).to_bytes(k, "big") == want


def keyring(path):
    """{fingerprint: {"key": (n, e), "primary": fpr, "created": t, "expires": t or 0}} of the keys in an .asc that are good: the
    primary key, and each subkey with a good binding signature (type 0x18) by it"""
    out, prim, last = {}, None, None
    for tag, p in packets(dearmor(open(path).read(), "PUBLIC KEY BLOCK")):
        if tag in (6, 14):
            pre = b"\x99" + struct.pack(">H", len(p)) + p
            fpr = hashlib.sha1(pre).hexdigest().upper()
            key = None
            if p[0] == 4 and p[5] == 1:
                n, i = mpi(p, 6)
                key = (n, mpi(p, i)[0])
            created = struct.unpack(">I", p[1:5])[0]
            if tag == 6:
                prim = (fpr, pre, key)
                out[fpr] = {"key": key, "primary": fpr, "created": created, "expires": 0}
                last = None
            else:
                last = (fpr, pre, key, created)
        elif tag == 2 and last and prim:
            s = sig_parse(p)
            if s and s["type"] == 0x18 and sig_ok(s, prim[1] + last[1], prim[2]):
                exp = struct.unpack(">I", s["sub"][9])[0] if 9 in s["sub"] else 0
                flags = s["sub"].get(27, b"\x02")
                if flags and flags[0] & 0x02:                            # may sign
                    out[last[0]] = {"key": last[2], "primary": prim[0], "created": last[3], "expires": last[3] + exp if exp else 0}
    return out


def inrelease(path, keys, want):
    """the signed text of an InRelease file if one of its signatures is good and by one of want's keys, else exit"""
    t = open(path, newline="").read()
    body = t.split("-----BEGIN PGP SIGNED MESSAGE-----\n", 1)[1].split("\n\n", 1)[1].split("\n-----BEGIN PGP SIGNATURE-----", 1)[0]
    lines = [l[2:] if l.startswith("- ") else l for l in body.split("\n")]
    canon = "\r\n".join(l.rstrip(" \t\r") for l in lines).encode()
    good = []
    for tag, p in packets(dearmor(t, "SIGNATURE")):
        s = sig_parse(p) if tag == 2 else None
        k = keys.get(s["issuer"]) if s else None
        if not s or s["type"] != 1 or not k or k["primary"] not in want:
            continue
        if k["expires"] and s["created"] > k["expires"]:
            continue
        if sig_ok(s, canon, k["key"]):
            good.append("%s (subkey %s), signed %s" % (want[k["primary"]], s["issuer"], time.strftime("%Y-%m-%d %H:%M", time.gmtime(s["created"]))))
    if not good:
        sys.exit("mesadebs: %s: no good signature by %s" % (path, ", ".join(want.values())))
    return "\n".join(lines), good


# ------------------------------------------------------------------ Debian versions (dpkg's order)
def _order(c):
    return 0 if c.isdigit() else ord(c) if c.isalpha() else -1 if c == "~" else ord(c) + 256 if c else 0


def _cmp_part(a, b):
    while a or b:
        na = re.match(r"[^\d]*", a).group(); nb = re.match(r"[^\d]*", b).group()
        for i in range(max(len(na), len(nb))):
            x = _order(na[i]) if i < len(na) else 0
            y = _order(nb[i]) if i < len(nb) else 0
            if x != y:
                return -1 if x < y else 1
        a, b = a[len(na):], b[len(nb):]
        da = re.match(r"\d*", a).group(); db = re.match(r"\d*", b).group()
        if int(da or 0) != int(db or 0):
            return -1 if int(da or 0) < int(db or 0) else 1
        a, b = a[len(da):], b[len(db):]
    return 0


def vcmp(a, b):
    def split(v):
        e, v = v.split(":", 1) if ":" in v else ("0", v)
        u, r = v.rsplit("-", 1) if "-" in v else (v, "0")
        return int(e), u, r
    ea, ua, ra = split(a); eb, ub, rb = split(b)
    if ea != eb:
        return -1 if ea < eb else 1
    return _cmp_part(ua, ub) or _cmp_part(ra, rb)


# ------------------------------------------------------------------ the packages
def soname_key(so):
    """libfoo.so.3 -> libfoo3, libx11.so.6 -> libx11-6, libdrm_amdgpu.so.1 -> libdrm-amdgpu1: how Debian names a library's package"""
    m = re.match(r"(.+?)\.so\.(\d+)", so.lower())
    if not m:
        return None
    name = m.group(1).replace("_", "-")
    return name + ("-" if name[-1].isdigit() else "") + m.group(2)


def main():
    os.makedirs(os.path.join(DIR, "index"), exist_ok=True)
    os.makedirs(os.path.join(DIR, "pool"), exist_ok=True)
    keys = {}
    for f in sorted(os.listdir(os.path.join(DIR, "keys"))):
        if f.endswith(".asc"):
            keys.update(keyring(os.path.join(DIR, "keys", f)))
    P = {}
    for suite, base, kind in SUITES:
        ir = os.path.join(DIR, "index", suite + ".InRelease")
        if not os.path.exists(ir):
            curl("%s/dists/%s/InRelease" % (base, suite), ir)
        text, good = inrelease(ir, keys, KEYS[kind])
        print("mesadebs: %s: %s" % (suite, "; ".join(good)))
        m = re.search(r"^SHA256:\n((?: .*\n)+)", text + "\n", re.M)
        ent = {l.split()[2]: (l.split()[0], int(l.split()[1])) for l in m.group(1).splitlines()}
        sha, size = ent["main/binary-amd64/Packages.xz"]
        px = os.path.join(DIR, "index", suite + ".Packages.xz")
        if not os.path.exists(px) or hashlib.sha256(open(px, "rb").read()).hexdigest() != sha:
            curl("%s/dists/%s/main/binary-amd64/Packages.xz" % (base, suite), px)
        b = open(px, "rb").read()
        if hashlib.sha256(b).hexdigest() != sha or len(b) != size:
            sys.exit("mesadebs: %s: Packages.xz is not the one InRelease names" % suite)
        print("mesadebs: %s: Packages.xz %s (%d bytes) as InRelease says" % (suite, sha, size))
        for s in subprocess.run(["xz", "-dc", px], capture_output=True, check=True).stdout.decode().split("\n\n"):
            d = dict(re.findall(r"^(\S+?): (.*)$", s, re.M))
            n = d.get("Package")
            if n and (n not in P or vcmp(d["Version"], P[n]["Version"]) > 0):
                d["base"], d["suite"] = base, suite
                P[n] = d
    have = set()
    for ln in open(os.path.join(TREE, "pkg", "lib-debian.pkg")):
        m = re.search(r"/usr/lib/x86_64-linux-gnu/(\S+)=@deployer", ln)
        if m and soname_key(os.path.basename(m.group(1))):
            have.add(soname_key(os.path.basename(m.group(1))))
    doc = {}
    for ln in open(os.path.join(TREE, "docs", "discord-files.md")):
        f = [x.strip().strip("`") for x in ln.split("|")]
        if len(f) == 6 and re.fullmatch(r"[0-9a-f]{64}", f[4]):
            doc[(f[1], f[2])] = f[4]
    out, st, seen, carried = [], list(SEEDS), set(), []
    while st:
        n = st.pop()
        if n in seen or n in SKIP:
            continue
        seen.add(n)
        if n not in P:
            sys.exit("mesadebs: no package %s" % n)
        if n not in SEEDS and (n in have or n.replace("t64", "") in have):
            carried.append(n)
            continue
        out.append(n)
        for f in ("Depends", "Pre-Depends"):
            for g in P[n].get(f, "").split(","):
                alts = [re.split(r"[ (:]", x.strip())[0] for x in g.split("|")]
                if alts[0]:
                    st.append(next((x for x in alts if x in P), alts[0]))
    out.sort()
    print("mesadebs: lib-debian carries already: %s" % " ".join(sorted(carried)))
    rows, total = [], 0
    for n in out:
        d = P[n]
        deb = os.path.join(DIR, "pool", n + ".deb")
        if not os.path.exists(deb) or hashlib.sha256(open(deb, "rb").read()).hexdigest() != d["SHA256"]:
            curl("%s/%s" % (d["base"], d["Filename"]), deb)
        b = open(deb, "rb").read()
        h = hashlib.sha256(b).hexdigest()
        if h != d["SHA256"] or len(b) != int(d["Size"]):
            sys.exit("mesadebs: %s is not the package Packages names" % n)
        if (n, d["Version"]) in doc and doc[(n, d["Version"])] != h:
            sys.exit("mesadebs: %s %s differs from docs/discord-files.md" % (n, d["Version"]))
        rows.append((n, d["Version"], len(b), h, d["suite"], "same as discord-files.md" if (n, d["Version"]) in doc else "new"))
        total += len(b)
        x = os.path.join(DIR, "x", n)
        if not os.path.isdir(x):
            unpack(b, x + ".part")
            os.replace(x + ".part", x)
    with open(os.path.join(DIR, "list.tsv"), "w") as f:
        for r in rows:
            f.write("%s\t%s\t%d\t%s\t%s\t%s\n" % r)
    print("mesadebs: %d packages, %d bytes, each by its SHA-256 in Packages (%d also by discord-files.md)" %
          (len(rows), total, sum(1 for r in rows if r[5] != "new")))


def unpack(b, to):
    if b[:8] != b"!<arch>\n":
        sys.exit("mesadebs: not a Debian package")
    o = 8
    while o + 60 <= len(b):
        name, size = b[o:o + 16].decode().strip().rstrip("/"), int(b[o + 48:o + 58].decode())
        if name.startswith("data.tar"):
            data = b[o + 60:o + 60 + size]
            if name.endswith((".xz", ".zst")):
                data = subprocess.run(["xz" if name.endswith(".xz") else "zstd", "-dc"], input=data, capture_output=True, check=True).stdout
            t = tarfile.open(fileobj=io.BytesIO(data))
            for m in t.getmembers():
                n = os.path.normpath(m.name)
                if n.startswith(("/", "..")) or not (m.isfile() or m.isdir() or m.issym() or m.islnk()):
                    continue
                p = os.path.join(to, n)
                if m.isdir():
                    os.makedirs(p, exist_ok=True)
                elif m.issym():
                    os.makedirs(os.path.dirname(p), exist_ok=True)
                    if not os.path.lexists(p):
                        os.symlink(m.linkname, p)
                else:                                                    # a file, or a hard link: a copy of its bytes
                    os.makedirs(os.path.dirname(p), exist_ok=True)
                    open(p, "wb").write(t.extractfile(m).read())
                    os.chmod(p, 0o755 if m.mode & 0o111 else 0o644)
            return
        o += 60 + size + (size & 1)
    sys.exit("mesadebs: a package without data")


main()
