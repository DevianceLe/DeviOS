#!/usr/bin/env python3
"""mkkeys.py KEYFILE OUT.h -- the RSA keys of Google's Linux package signing key as a C table for dv-chrome (user/chrome/cr_pgp.c).

KEYFILE is https://dl.google.com/linux/linux_signing_key.pub as fetched.  Before this is run, import it into a keyring of its own and compare the primary key's
fingerprint with the one Google states on https://www.google.com/linuxrepositories/ (EB4C 1BFD 4F04 2F6D DDCC EC91 7721 F63B D38B 4796); gpg checks the
subkeys' binding signatures when it imports them.  This reads the file as data: the public key packets (tags 6 and 14, version 4, RSA) and the key expiry
of the self-signature that follows each.  Nothing is run."""
import base64, hashlib, struct, sys, time

PRIMARY = "EB4C1BFD4F042F6DDDCCEC917721F63BD38B4796"


def packets(b):
    i = 0
    while i < len(b):
        c = b[i]; i += 1
        if not c & 0x80:
            sys.exit("mkkeys: not an OpenPGP packet")
        if c & 0x40:                                   # new format
            tag, l = c & 63, b[i]; i += 1
            if l >= 192 and l < 224:
                l = ((l - 192) << 8) + b[i] + 192; i += 1
            elif l == 255:
                l = struct.unpack_from(">I", b, i)[0]; i += 4
            elif l >= 224:
                sys.exit("mkkeys: partial lengths")
        else:
            tag, lt = (c >> 2) & 15, c & 3
            l = b[i] if lt == 0 else struct.unpack_from(">H" if lt == 1 else ">I", b, i)[0]
            i += (1, 2, 4)[lt]
        yield tag, b[i:i + l]
        i += l


def mpi(b, i):
    n = (struct.unpack_from(">H", b, i)[0] + 7) // 8
    return b[i + 2:i + 2 + n], i + 2 + n


def expiry(sig):                                       # subpacket 9 of a v4 signature's hashed area, 0: none
    if sig[0] != 4:
        return 0
    n = struct.unpack_from(">H", sig, 4)[0]
    s, i = sig[6:6 + n], 0
    while i < len(s):
        l = s[i]; i += 1
        if l >= 192 and l < 255:
            l = ((l - 192) << 8) + s[i] + 192; i += 1
        elif l == 255:
            l = struct.unpack_from(">I", s, i)[0]; i += 4
        if s[i] & 127 == 9:
            return struct.unpack_from(">I", s, i + 1)[0]
        i += l
    return 0


def main():
    t = open(sys.argv[1]).read()
    raw = b""
    for blk in t.split("-----BEGIN PGP PUBLIC KEY BLOCK-----")[1:]:      # armour headers, if any, end at an empty line
        body = blk.split("-----END PGP PUBLIC KEY BLOCK-----")[0].strip().split("\n")
        if any(":" in l for l in body[:3]) and "" in body:
            body = body[body.index("") + 1:]
        raw += base64.b64decode("".join(l.strip() for l in body if l.strip() and not l.startswith("=")))
    keys, last = [], None
    for tag, p in packets(raw):
        if tag in (6, 14):
            last = None
            if p[0] != 4 or p[5] != 1:
                continue                               # the old DSA key and anything else: not used
            n, i = mpi(p, 6)
            e, i = mpi(p, i)
            fpr = hashlib.sha1(b"\x99" + struct.pack(">H", len(p)) + p).hexdigest().upper()
            last = {"fpr": fpr, "n": n, "e": e, "made": struct.unpack_from(">I", p, 1)[0], "exp": 0, "sub": tag == 14}
            keys.append(last)
        elif tag == 2 and last is not None and p[0] == 4 and p[1] in (0x13, 0x18) and not last["exp"]:
            x = expiry(p)
            last["exp"] = last["made"] + x if x else 0
    keys = [k for k in keys if not k["exp"] or k["exp"] > time.time()]      # the ones that expired before today are left out
    if not any(k["fpr"] == PRIMARY for k in keys):
        sys.exit("mkkeys: Google's primary key %s is not in this file" % PRIMARY)
    o = ["/* cr_keys.h -- written by tools/chrome/mkkeys.py from https://dl.google.com/linux/linux_signing_key.pub: the RSA keys of Google's Linux package",
         " * signing key (primary %s and its signing subkeys), which sign Google's repository for Chrome (docs/chrome.md).  Public data. */" % PRIMARY,
         "struct cr_key { const char *fpr; int64_t made, expires; uint32_t nlen, elen; const uint8_t *n, *e; };"]
    for j, k in enumerate(keys):
        for w in ("n", "e"):
            hx = ", ".join("0x%02x" % c for c in k[w])
            o.append("static const uint8_t key%d_%s[] = { %s };" % (j, w, hx))
    o.append("static const struct cr_key cr_keys[] = {")
    for j, k in enumerate(keys):
        o.append('    { "%s", %d, %d, %d, %d, key%d_n, key%d_e },     /* %s %s */' % (k["fpr"], k["made"], k["exp"], len(k["n"]), len(k["e"]), j, j,
                 "subkey" if k["sub"] else "primary", "no expiry" if not k["exp"] else "expires %d" % k["exp"]))
    o.append("};")
    open(sys.argv[2], "w").write("\n".join(o) + "\n")
    for k in keys:
        print("mkkeys: %s %s, %d bits, expires %s" % ("subkey " if k["sub"] else "primary", k["fpr"], len(k["n"]) * 8, k["exp"] or "never"))


main()
