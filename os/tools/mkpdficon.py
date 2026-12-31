#!/usr/bin/env python3
"""mkpdficon.py -- the PDF Viewer's icon (original DeviOS artwork): a light sheet with its top corner folded over in the
desktop's teal (mkchaticon.py's V0..V1 stops), three lines of text and a teal band along its foot, a magnifier's ring
over the band's end.  Drawn in a 48-unit design space at 4x supersampling and box-filtered down, without Pillow (DeviOS's
own python3 has none): written as data/usr/share/icons/hicolor/<n>x<n>/apps/pdf-viewer.png for n in 48 and 128.
Usage: python3 tools/mkpdficon.py"""
import os
import struct
import zlib

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
S = 4
V0, V1 = (0x5C, 0xDD, 0xD0), (0x14, 0x9C, 0x98)
INK = (0x0B, 0x3A, 0x38)
PAPER = (0xF2, 0xFB, 0xF9)
EDGE = (0x9F, 0xCF, 0xCA)


def lerp(a, b, t):
    return tuple(a[i] + (b[i] - a[i]) * t for i in range(3))


def in_rrect(x, y, x0, y0, x1, y1, r):
    if x < x0 or x > x1 or y < y0 or y > y1:
        return False
    cx = min(max(x, x0 + r), x1 - r)
    cy = min(max(y, y0 + r), y1 - r)
    return (x - cx) ** 2 + (y - cy) ** 2 <= r * r


def sheet(x, y):
    """the colour at design point (x, y), or None (transparent)"""
    fold = 12.0
    # the magnifier: a ring and its handle, over everything
    dx, dy = x - 33.5, y - 34.5
    d2 = dx * dx + dy * dy
    if 4.6 ** 2 <= d2 <= 7.0 ** 2:
        return INK
    if d2 < 4.6 ** 2:
        return lerp((0xE6, 0xFF, 0xFB), V0, min(1, max(0, (y - 29) / 11)))
    hx, hy = x - 39.0, y - 40.0               # the handle, along the diagonal
    along, across = (hx + hy) / 1.4142, (hx - hy) / 1.4142
    if -1.5 <= along <= 5.0 and abs(across) <= 1.6:
        return INK
    # the sheet: a rounded rectangle without its top right corner
    x0, y0, x1, y1 = 9.0, 4.0, 39.0, 44.0
    if not in_rrect(x, y, x0, y0, x1, y1, 3.0):
        return None
    if x - (x1 - fold) > y - y0:              # cut off: the corner that is folded over
        return None
    if (x1 - fold) <= x <= x1 and y0 <= y <= y0 + fold and (x - (x1 - fold)) <= (y - y0) and x <= x1 - 0.5:
        if (x - (x1 - fold)) >= (y - y0) - 1.0:
            return INK                        # the fold's crease
        return lerp(V0, V1, (y - y0) / fold)
    if x < x0 + 1.0 or x > x1 - 1.0 or y < y0 + 1.0 or y > y1 - 1.0:
        return EDGE
    if 31.0 <= y <= 40.0:                     # the band along the foot
        return lerp(V0, V1, (y - 31.0) / 9.0)
    for ly, lx1 in ((12.5, 26.0), (18.0, 33.0), (23.5, 30.0)):
        if ly - 1.2 <= y <= ly + 1.2 and 14.0 <= x <= lx1:
            return INK
    return PAPER


def draw(n):
    k = 48.0 / (n * S)
    big = []
    for py in range(n * S):
        row = []
        for px in range(n * S):
            row.append(sheet((px + 0.5) * k, (py + 0.5) * k))
        big.append(row)
    out = bytearray()
    for y in range(n):
        out.append(0)
        for x in range(n):
            r = g = b = a = 0.0
            for sy in range(S):
                for sx in range(S):
                    c = big[y * S + sy][x * S + sx]
                    if c:
                        r += c[0]; g += c[1]; b += c[2]; a += 1
            if a:
                out += bytes((int(r / a + 0.5), int(g / a + 0.5), int(b / a + 0.5), int(255 * a / (S * S) + 0.5)))
            else:
                out += b"\0\0\0\0"
    return bytes(out)


def png(path, n, raw):
    def chunk(t, d):
        return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xFFFFFFFF)
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", n, n, 8, 6, 0, 0, 0)) +
                chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b""))


for n in (48, 128):
    out = os.path.join(ROOT, "data/usr/share/icons/hicolor/%dx%d/apps/pdf-viewer.png" % (n, n))
    os.makedirs(os.path.dirname(out), exist_ok=True)
    png(out, n, draw(n))
    print("wrote", os.path.relpath(out, ROOT))
