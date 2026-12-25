#!/usr/bin/env python3
"""mkcerts.py -- build DeviOS's CA bundle for TLS certificate checks.

  python3 tools/mkcerts.py [--src /etc/ssl/certs/ca-certificates.crt]
                           [--out data/etc/ssl/certs/ca-certificates.crt]

Reads the host's PEM bundle and keeps the roots the kernel can verify with:
RSA keys of 2048..4096 bits, or ECDSA keys on P-256 / P-384, that are valid
today.  Writes them as PEM (one "# <subject>" line before each), in the
host bundle's order, so the output only changes when the host bundle or the
date filter does.  The kernel (lib/net/x509.c) loads the file on first use.
"""
import argparse, datetime, os, re, sys, warnings
warnings.simplefilter("ignore")
from cryptography import x509
from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric import rsa, ec

ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
ap.add_argument("--src", default="/etc/ssl/certs/ca-certificates.crt")
here = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ap.add_argument("--out", default=os.path.join(here, "data/etc/ssl/certs/ca-certificates.crt"))
a = ap.parse_args()

pem = open(a.src, "rb").read()
blocks = re.findall(rb"-----BEGIN CERTIFICATE-----.+?-----END CERTIFICATE-----", pem, re.S)
now = datetime.datetime.now(datetime.timezone.utc)
kept, skipped, seen = [], {}, set()
for b in blocks:
    c = x509.load_pem_x509_certificate(b)
    k = c.public_key()
    why = None
    if isinstance(k, rsa.RSAPublicKey):
        if not 2048 <= k.key_size <= 4096:
            why = "rsa%d" % k.key_size
    elif isinstance(k, ec.EllipticCurvePublicKey):
        if k.curve.name not in ("secp256r1", "secp384r1"):
            why = k.curve.name
    else:
        why = type(k).__name__
    if not why and not (c.not_valid_before_utc <= now <= c.not_valid_after_utc):
        why = "expired" if now > c.not_valid_after_utc else "not yet valid"
    der = c.public_bytes(serialization.Encoding.DER)
    if not why and der in seen:
        why = "duplicate"
    if why:
        skipped[why] = skipped.get(why, 0) + 1
        continue
    seen.add(der)
    subj = c.subject.rfc4514_string().encode("ascii", "replace").decode()
    kept.append("# " + subj + "\n" + c.public_bytes(serialization.Encoding.PEM).decode())
os.makedirs(os.path.dirname(a.out), exist_ok=True)
with open(a.out, "w") as f:
    f.write("".join(kept))
print("mkcerts: kept %d of %d roots (%s skipped), %d bytes -> %s" % (
    len(kept), len(blocks), ", ".join("%d %s" % (n, w) for w, n in sorted(skipped.items())) or "none",
    os.path.getsize(a.out), a.out))
