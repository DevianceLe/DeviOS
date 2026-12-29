#!/usr/bin/env python3
"""mkkeys.py KEYFILE OUT.h [signal] -- the RSA keys of Google's Linux package signing key as a C table for dv-chrome (user/chrome/cr_pgp.c, docs/chrome.md);
with `signal`, Signal's apt signing key for dv-signal (user/signal/sg_keys.h, docs/signal.md).

KEYFILE is https://dl.google.com/linux/linux_signing_key.pub as fetched.  Before this is run, import it into a keyring of its own and compare the primary key's
fingerprint with the one Google states on https://www.google.com/linuxrepositories/ (EB4C 1BFD 4F04 2F6D DDCC EC91 7721 F63B D38B 4796); gpg checks the
subkeys' binding signatures when it imports them.  For `signal` the file is
https://updates.signal.org/desktop/apt/keys.asc, the one https://signal.org/download/linux/ names (DBA3 6B51 81D0 C816 F630 E889 D980 A174 57F6 FB06;
docs/signal.md says how it was checked).  This reads the file as data: the public key packets (tags 6 and 14, version 4, RSA), the key expiry and the
key flags of the self-signature that follows each; a key whose flags say it may not sign (Signal's encryption subkey) is left out.  Nothing is run."""
import base64, hashlib, struct, sys, time

MODE = (sys.argv[3:4] or ["chrome"])[0]
SIGNAL = MODE == "signal"
PRIMARY = {"signal": "DBA36B5181D0C816F630E889D980A17457F6FB06"}.get(MODE, "EB4C1BFD4F042F6DDDCCEC917721F63BD38B4796")
P, WHO = {"signal": ("sg", "Signal's")}.get(MODE, ("cr", "Google's"))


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


def subpacket(sig, kind):                              # subpacket KIND of a v4 signature's hashed area, None: none
    if sig[0] != 4:
        return None
    n = struct.unpack_from(">H", sig, 4)[0]
    s, i = sig[6:6 + n], 0
    while i < len(s):
        l = s[i]; i += 1
        if l >= 192 and l < 255:
            l = ((l - 192) << 8) + s[i] + 192; i += 1
        elif l == 255:
            l = struct.unpack_from(">I", s, i)[0]; i += 4
        if s[i] & 127 == kind:
            return s[i + 1:i + l]
        i += l
    return None


def expiry(sig):                                       # subpacket 9: the key's life in seconds, 0: none
    x = subpacket(sig, 9)
    return struct.unpack(">I", x)[0] if x and len(x) == 4 else 0


def may_sign(sig):                                     # subpacket 27, key flags: 0x02 is "may sign data"; without the subpacket, as before
    x = subpacket(sig, 27)
    return not x or bool(x[0] & 0x02)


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
            last = {"fpr": fpr, "n": n, "e": e, "made": struct.unpack_from(">I", p, 1)[0], "exp": 0, "sub": tag == 14, "seen": False, "sign": True}
            keys.append(last)
        elif tag == 2 and last is not None and p[0] == 4 and p[1] in (0x13, 0x18) and not last["exp"]:
            x = expiry(p)
            last["exp"] = last["made"] + x if x else 0
            if not last["seen"]:
                last["sign"], last["seen"] = may_sign(p), True
    keys = [k for k in keys if not k["exp"] or k["exp"] > time.time()]      # the ones that expired before today are left out
    keys = [k for k in keys if k["sign"]]                                   # and the ones that may not sign (encryption subkeys)
    if not any(k["fpr"] == PRIMARY for k in keys):
        sys.exit("mkkeys: %s primary key %s is not in this file" % (WHO, PRIMARY))
    if SIGNAL:
        o = ["/* sg_keys.h -- written by tools/chrome/mkkeys.py (signal) from https://updates.signal.org/desktop/apt/keys.asc: the RSA key of Signal's apt",
             " * signing key \"Open Whisper Systems\" (%s), which signs Signal Desktop's apt repository (docs/signal.md).  Its encryption" % PRIMARY,
             " * subkey is left out: it signs nothing.  Public data. */"]
    else:
        o = ["/* cr_keys.h -- written by tools/chrome/mkkeys.py from https://dl.google.com/linux/linux_signing_key.pub: the RSA keys of Google's Linux package",
             " * signing key (primary %s and its signing subkeys), which sign Google's repository for Chrome (docs/chrome.md).  Public data. */" % PRIMARY]
    o.append("struct %s_key { const char *fpr; int64_t made, expires; uint32_t nlen, elen; const uint8_t *n, *e; };" % P)
    for j, k in enumerate(keys):
        for w in ("n", "e"):
            hx = ", ".join("0x%02x" % c for c in k[w])
            o.append("static const uint8_t key%d_%s[] = { %s };" % (j, w, hx))
    o.append("static const struct %s_key %s_keys[] = {" % (P, P))
    for j, k in enumerate(keys):
        o.append('    { "%s", %d, %d, %d, %d, key%d_n, key%d_e },     /* %s %s */' % (k["fpr"], k["made"], k["exp"], len(k["n"]), len(k["e"]), j, j,
                 "subkey" if k["sub"] else "primary", "no expiry" if not k["exp"] else "expires %d" % k["exp"]))
    o.append("};")
    open(sys.argv[2], "w").write("\n".join(o) + "\n")
    for k in keys:
        print("mkkeys: %s %s, %d bits, expires %s" % ("subkey " if k["sub"] else "primary", k["fpr"], len(k["n"]) * 8, k["exp"] or "never"))


main()
