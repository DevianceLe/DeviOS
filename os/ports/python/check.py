# check.py -- DeviOS: python3, built by the OS, runs in the OS
# (build.dv step python-check).  Prints "python-check: ok ..." or raises.
import sys, zlib, json, re, os, hashlib, math, struct, itertools, collections, datetime

data = json.dumps({"os": "DeviOS", "n": list(range(50)), "pi": math.pi}).encode() * 20
packed = zlib.compress(data, 9)
assert zlib.decompress(packed) == data
assert zlib.crc32(b"DeviOS") == zlib.crc32(b"Devi" + b"OS")
m = re.match(r"(\w+)-(\d+)\.(\d+)", "python-3.15")
assert m and m.group(1, 2, 3) == ("python", "3", "15")
assert json.loads(data[:len(data) // 20])["n"][-1] == 49
assert hashlib.sha256(b"abc").hexdigest().startswith("ba7816bf")
assert struct.pack("<d", 1.5) == b"\x00\x00\x00\x00\x00\x00\xf8?"
assert sum(itertools.islice(itertools.count(1), 100)) == 5050
assert collections.Counter("devios")["o"] == 1
assert f"{2 ** 100:,}".count(",") == 10 and f"{math.sqrt(2):.6f}" == "1.414214"
print("python-check: ok", sys.version.split()[0], sys.platform, os.getcwd(),
      "zlib %d -> %d bytes" % (len(data), len(packed)), datetime.date(2026, 12, 10).isoformat())
