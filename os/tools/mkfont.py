#!/usr/bin/env python3
"""mkfont.py -- render the interface fonts into the anti-aliased glyph tables the
kernel draws its text with (see kernel/font.h).

Every glyph is cropped to its ink and stored as 8-bit coverage (one byte per
pixel, rows packed back to back), with its offset from the pen position and
its advance.  The kernel blends the coverage over whatever is underneath, so
text is smooth on any background.

Every face (BODY, the interface; MONO, terminal and editor; and the other
roles) lives in ONE file on the OS disk, data/usr/share/fonts/devios-ui.dvf,
which the toolkit loads at start-up (lib/ui/font_pack.c; format below).
the kernel keeps only a small rescue face in
kernel/font_data.c: MONO's ASCII (U+0020-U+007E), the rescue terminal's and
everything's fallback until (or unless) the file loads; font_body starts as a
copy of it and becomes the file's BODY face.

Coverage: ASCII, Latin-1, U+2010-U+2027, U+20AC and the arrows U+2190-U+21FF
the face has.  The mono faces also carry box drawing (U+2500-U+257F) and block
elements (U+2580-U+259F), synthesised here so they fill the cell exactly and
join up from row to row.  Characters a face lacks are left out: programs draw
them from the installed fonts (Noto: Greek, Cyrillic, CJK, colour emoji ...)
through the toolkit's fallback chain (lib/ui/font_fb.c, docs/fonts.md), and a
box only when no font has them; the kernel's own screens draw a box.

Fonts (all freely licensed, installed on the build host):
  Fira Sans (Regular, Medium, SemiBold, Light): Copyright (c) 2012-2015, The
      Mozilla Foundation and Telefonica S.A.  SIL Open Font License 1.1.
  Noto Sans Mono (Regular, Bold): Copyright 2022 The Noto Project Authors.
      SIL Open Font License 1.1.
Only rasterised glyph bitmaps are shipped (the OFL allows embedding).

The .dvf pack (little-endian):
  "DVFN" u32 version(1) u32 nfaces, then per face:
    u32 role (UI_FONT_*) u16 px u8 line_h u8 ascent u8 flags u8 nranges
    u16 nglyphs u32 abytes
    nranges x { u32 first, u16 count, u16 base }
    nglyphs x { u32 off, u8 w, u8 h, i8 bx, i8 by, u8 adv, u8 pad, u16 pad2 }
    abytes coverage bytes, then padding to 4 bytes

Display scaling: devios-ui-<pct>.dvf (pct 125 150 175 200) has the same faces rendered at
px * pct / 100, same format, same roles and characters.  The toolkit keeps laying out with the 100 % faces
(logical pixels) and draws each glyph from the larger face (lib/ui/font_pack.c, ui_font_hi).

Usage:  python3 tools/mkfont.py      (writes kernel/font_data.c and the .dvf)
        python3 tools/mkfont.py --scales [PCT ...]   (only the scaled packs; default 125 150 175 200)
Needs:  Pillow
"""
import os
import struct
import sys

from PIL import Image, ImageDraw, ImageFont

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
FIRA = "/usr/share/fonts/TTF/FiraSans-"
NOTO = "/usr/share/fonts/noto/NotoSansMono-"

BASE = list(range(0x20, 0x7F)) + list(range(0xA0, 0x100)) + list(range(0x2010, 0x2028)) + [0x20AC]
ARROWS = list(range(0x2190, 0x2200))
BOX = list(range(0x2500, 0x2580))
BLOCK = list(range(0x2580, 0x25A0))

# role, C name (None = file only), font file, px, mono: every face goes to the file; the
# compiled-in rescue face is RESCUE below
UI_FONT_BODY, UI_FONT_BOLD, UI_FONT_SMALL, UI_FONT_MONO, UI_FONT_MONO_BOLD, UI_FONT_HEADING, UI_FONT_TITLE = range(7)
FACES = [
    (UI_FONT_BODY,      None,        FIRA + "Regular.ttf",  15, False),
    (UI_FONT_MONO,      None,        NOTO + "Regular.ttf",  15, True),
    (UI_FONT_BOLD,      None,        FIRA + "SemiBold.ttf", 15, False),
    (UI_FONT_SMALL,     None,        FIRA + "Regular.ttf",  13, False),
    (UI_FONT_MONO_BOLD, None,        NOTO + "Bold.ttf",     15, True),
    (UI_FONT_HEADING,   None,        FIRA + "Medium.ttf",   22, False),
    (UI_FONT_TITLE,     None,        FIRA + "Light.ttf",    40, False),
]
FLAG_MONO, FLAG_BOLD = 1, 2
GAMMA = 0.9           # a touch heavier than linear coverage: reads better on dark


def rasterise(f, ch, pad):
    """(mask image, ink bbox) of one character drawn at (pad, pad) with the
    ascender line at the top"""
    w = int(f.getlength(ch)) + 3 * pad
    img = Image.new("L", (max(w, 4), f.size * 3 + 2 * pad), 0)
    ImageDraw.Draw(img).text((pad, pad), ch, font=f, fill=255, anchor="la")
    return img, img.getbbox()


def synth_box(cp, cw, ch):
    """box drawing / block elements drawn to fill a cw x ch cell exactly
    (4x supersampled, then box-filtered down)"""
    S = 4
    W, H = cw * S, ch * S
    img = Image.new("L", (W, H), 0)
    d = ImageDraw.Draw(img)
    cx, cy = (cw // 2) * S, (ch // 2) * S          # top-left of the centre pixel

    def vline(x0, x1, y0, y1):
        if x1 > x0 and y1 > y0:
            d.rectangle([x0, y0, x1 - 1, y1 - 1], fill=255)

    if 0x2580 <= cp <= 0x259F:
        o = cp - 0x2580
        e8 = lambda n, tot: (tot * n + 4) // 8
        if o == 0:  vline(0, W, 0, e8(4, ch) * S)
        elif 1 <= o <= 8: vline(0, W, H - e8(o, ch) * S, H)
        elif 9 <= o <= 15: vline(0, e8(8 - (o - 8), cw) * S, 0, H)
        elif o == 16: vline(e8(4, cw) * S, W, 0, H)
        elif 17 <= o <= 19:
            lvl = (64, 128, 192)[o - 17]
            img = Image.new("L", (W, H), lvl)
        elif o == 20: vline(0, W, 0, max(S, e8(1, ch) * S))
        elif o == 21: vline(W - max(S, e8(1, cw) * S), W, 0, H)
        else:
            q = {22: "l", 23: "r", 24: "L", 25: "Llr", 26: "Lr", 27: "LRl", 28: "LRr", 29: "R", 30: "Rl", 31: "Rlr"}[o]
            hx, hy = (cw // 2) * S, (ch // 2) * S
            for c in q:
                if c == "L": vline(0, hx, 0, hy)
                if c == "R": vline(hx, W, 0, hy)
                if c == "l": vline(0, hx, hy, H)
                if c == "r": vline(hx, W, hy, H)
        return img.resize((cw, ch), Image.BOX)

    ARMS = {
        0x2500: "0101", 0x2501: "0202", 0x2502: "1010", 0x2503: "2020",
        0x250C: "0110", 0x250D: "0210", 0x250E: "0120", 0x250F: "0220",
        0x2510: "0011", 0x2511: "0012", 0x2512: "0021", 0x2513: "0022",
        0x2514: "1100", 0x2515: "1200", 0x2516: "2100", 0x2517: "2200",
        0x2518: "1001", 0x2519: "1002", 0x251A: "2001", 0x251B: "2002",
        0x251C: "1110", 0x251D: "1210", 0x251E: "2110", 0x251F: "1120",
        0x2520: "2120", 0x2521: "2210", 0x2522: "1220", 0x2523: "2220",
        0x2524: "1011", 0x2525: "1012", 0x2526: "2011", 0x2527: "1021",
        0x2528: "2021", 0x2529: "2012", 0x252A: "1022", 0x252B: "2022",
        0x252C: "0111", 0x252D: "0112", 0x252E: "0211", 0x252F: "0212",
        0x2530: "0121", 0x2531: "0122", 0x2532: "0221", 0x2533: "0222",
        0x2534: "1101", 0x2535: "1102", 0x2536: "1201", 0x2537: "1202",
        0x2538: "2101", 0x2539: "2102", 0x253A: "2201", 0x253B: "2202",
        0x253C: "1111", 0x253D: "1112", 0x253E: "1211", 0x253F: "1212",
        0x2540: "2111", 0x2541: "1121", 0x2542: "2121", 0x2543: "2112",
        0x2544: "2211", 0x2545: "1122", 0x2546: "1221", 0x2547: "2212",
        0x2548: "1222", 0x2549: "2122", 0x254A: "2221", 0x254B: "2222",
        0x2550: "0303", 0x2551: "3030", 0x2552: "0310", 0x2553: "0130",
        0x2554: "0330", 0x2555: "0013", 0x2556: "0031", 0x2557: "0033",
        0x2558: "1300", 0x2559: "3100", 0x255A: "3300", 0x255B: "1003",
        0x255C: "3001", 0x255D: "3003", 0x255E: "1310", 0x255F: "3130",
        0x2560: "3330", 0x2561: "1013", 0x2562: "3031", 0x2563: "3033",
        0x2564: "0313", 0x2565: "0131", 0x2566: "0333", 0x2567: "1303",
        0x2568: "3101", 0x2569: "3303", 0x256A: "1313", 0x256B: "3131",
        0x256C: "3333",
        0x2574: "0001", 0x2575: "1000", 0x2576: "0100", 0x2577: "0010",
        0x2578: "0002", 0x2579: "2000", 0x257A: "0200", 0x257B: "0020",
        0x257C: "0201", 0x257D: "1020", 0x257E: "0102", 0x257F: "2010",
    }
    L, Hv = S, 2 * S                      # light 1 px, heavy 2 px

    def band(weight, centre):
        """(start, end) pairs across the line for this weight"""
        if weight == 1: return [(centre, centre + L)]
        if weight == 2: return [(centre - S, centre - S + Hv)]
        if weight == 3: return [(centre - S, centre), (centre + S, centre + 2 * S)]
        return []

    if cp in ARMS:
        u, r, dn, l = (int(c) for c in ARMS[cp])
        for (a, b) in band(u, cx): vline(a, b, 0, cy + (2 * S if u == 3 else S))
        for (a, b) in band(dn, cx): vline(a, b, cy - (S if dn == 3 else 0), H)
        for (a, b) in band(l, cy): vline(0, cx + (2 * S if l == 3 else S), a, b)
        for (a, b) in band(r, cy): vline(cx - (S if r == 3 else 0), W, a, b)
    elif cp in (0x2504, 0x2505, 0x2508, 0x2509, 0x254C, 0x254D):
        n = {0x2504: 3, 0x2505: 3, 0x2508: 4, 0x2509: 4, 0x254C: 2, 0x254D: 2}[cp]
        heavy = cp in (0x2505, 0x2509, 0x254D)
        seg = W / n
        for i in range(n):
            x0 = int(i * seg + seg * 0.15)
            x1 = int((i + 1) * seg - seg * 0.15)
            for (a, b) in band(2 if heavy else 1, cy): vline(x0, x1, a, b)
    elif cp in (0x2506, 0x2507, 0x250A, 0x250B, 0x254E, 0x254F):
        n = {0x2506: 3, 0x2507: 3, 0x250A: 4, 0x250B: 4, 0x254E: 2, 0x254F: 2}[cp]
        heavy = cp in (0x2507, 0x250B, 0x254F)
        seg = H / n
        for i in range(n):
            y0 = int(i * seg + seg * 0.15)
            y1 = int((i + 1) * seg - seg * 0.15)
            for (a, b) in band(2 if heavy else 1, cx): vline(a, b, y0, y1)
    elif 0x256D <= cp <= 0x2570:
        # rounded corners: a quarter circle joining the two arms
        mx, my = cx + S // 2, cy + S // 2           # centre of the line
        rad = min(cw, ch) * S // 2
        sx = 1 if cp in (0x256D, 0x2570) else -1    # arm goes right (+1) or left
        sy = 1 if cp in (0x256D, 0x256E) else -1    # arm goes down (+1) or up
        ox, oy = mx + sx * rad, my + sy * rad       # arc centre
        box = [ox - rad, oy - rad, ox + rad, oy + rad]
        start = {(1, 1): 180, (-1, 1): 270, (-1, -1): 0, (1, -1): 90}[(sx, sy)]
        d.arc(box, start, start + 90, fill=255, width=S)
        if sx > 0: vline(ox, W, my - S // 2, my + S // 2)
        else: vline(0, ox, my - S // 2, my + S // 2)
        if sy > 0: vline(mx - S // 2, mx + S // 2, oy, H)
        else: vline(mx - S // 2, mx + S // 2, 0, oy)
    elif cp in (0x2571, 0x2572, 0x2573):
        if cp in (0x2571, 0x2573): d.line([(W, 0), (0, H)], fill=255, width=S)
        if cp in (0x2572, 0x2573): d.line([(0, 0), (W, H)], fill=255, width=S)
    return img.resize((cw, ch), Image.BOX)


def build(role, path, px, mono, cps=None):
    f = ImageFont.truetype(path, px)
    ascent, descent = f.getmetrics()
    line_h = ascent + descent
    pad = px
    if cps is None:
        cps = BASE + ARROWS + (BOX + BLOCK if mono else [])
    # the face's "missing glyph" picture, to leave out what it lacks
    miss_img, miss_bb = rasterise(f, "\U000F0000", pad)
    miss = miss_img.crop(miss_bb).tobytes() if miss_bb else None
    adv_mono = round(f.getlength("0")) if mono else 0
    glyphs = {}
    for cp in cps:
        if mono and 0x2500 <= cp <= 0x259F:
            m = synth_box(cp, adv_mono, line_h)
            bb = m.getbbox()
            if not bb:
                continue
            ink = m.crop(bb)
            glyphs[cp] = (ink, bb[0], bb[1], adv_mono)
            continue
        ch = chr(cp)
        img, bb = rasterise(f, ch, pad)
        adv = adv_mono if mono else int(round(f.getlength(ch)))
        if bb is None:
            if cp in (0x20, 0xA0, 0x2002, 0x2003, 0x2009) or 0x2000 <= cp <= 0x200B:
                glyphs[cp] = (None, 0, 0, adv)
            elif cp == 0x20:
                glyphs[cp] = (None, 0, 0, adv)
            continue
        ink = img.crop(bb)
        if miss is not None and cp >= 0x80 and ink.tobytes() == miss:
            continue
        glyphs[cp] = (ink, bb[0] - pad, bb[1] - pad, adv)
    # runs of consecutive code points
    keys = sorted(glyphs)
    ranges = []
    for cp in keys:
        if ranges and ranges[-1][0] + ranges[-1][1] == cp:
            ranges[-1][1] += 1
        else:
            ranges.append([cp, 1])
    table, cov = [], bytearray()
    gamma = [min(255, round(255 * (v / 255) ** GAMMA)) for v in range(256)]
    for cp in keys:
        ink, bx, by, adv = glyphs[cp]
        if ink is None:
            table.append((0, 0, 0, 0, 0, adv))
            continue
        w, h = ink.size
        table.append((len(cov), w, h, bx, by, adv))
        cov += bytes(gamma[b] for b in ink.tobytes())
    base = 0
    rng = []
    for first, count in ranges:
        rng.append((first, count, base))
        base += count
    flags = (FLAG_MONO if mono else 0) | (FLAG_BOLD if ("Bold" in path or "SemiBold" in path) else 0)
    return dict(role=role, px=px, line_h=line_h, ascent=ascent, flags=flags,
                ranges=rng, glyphs=table, cov=bytes(cov))


def c_face(name, fc, out):
    out.append("static const struct font_range %s_r[] = {" % name)
    for first, count, base in fc["ranges"]:
        out.append("    { 0x%04X, %d, %d }," % (first, count, base))
    out.append("};")
    out.append("static const struct font_glyph %s_g[] = {" % name)
    for off, w, h, bx, by, adv in fc["glyphs"]:
        out.append("    { %d, %d, %d, %d, %d, %d, 0, 0 }," % (off, w, h, bx, by, adv))
    out.append("};")
    out.append("static const uint8_t %s_a[%d] = {" % (name, len(fc["cov"])))
    c = fc["cov"]
    for i in range(0, len(c), 24):
        out.append("    " + ",".join(str(b) for b in c[i:i + 24]) + ",")
    out.append("};")
    out.append("const struct font %s = { %d, %d, %d, %d, %d, %d, %s_r, %s_g, %s_a };" % (
        name, fc["px"], fc["line_h"], fc["ascent"], fc["flags"], len(fc["ranges"]), len(fc["glyphs"]),
        name, name, name))


def dvf_face(fc):
    b = bytearray()
    b += struct.pack("<IHBBBBHI", fc["role"], fc["px"], fc["line_h"], fc["ascent"], fc["flags"],
                     len(fc["ranges"]), len(fc["glyphs"]), len(fc["cov"]))
    for first, count, base in fc["ranges"]:
        b += struct.pack("<IHH", first, count, base)
    for off, w, h, bx, by, adv in fc["glyphs"]:
        b += struct.pack("<IBBbbBBH", off, w, h, bx, by, adv, 0, 0)
    b += fc["cov"]
    while len(b) % 4:
        b += b"\0"
    return bytes(b)


def main():
    out = ["/* font_data.c -- GENERATED by tools/mkfont.py; do not edit.",
           " * The rescue face: Noto Sans Mono Regular 15 px, ASCII only (Copyright 2022 The Noto",
           " * Project Authors, SIL Open Font License 1.1).  The full faces are in",
           " * /usr/share/fonts/devios-ui.dvf (lib/ui/font_pack.c loads them).",
           " * 8-bit coverage per pixel; see kernel/font.h. */",
           "#include \"font.h\"", ""]
    pack = []
    # the rescue face: MONO's ASCII, compiled in; font_body is a copy until the file loads
    fc = build(UI_FONT_MONO, NOTO + "Regular.ttf", 15, True, list(range(0x20, 0x7F)))
    print("%-10s %-40s %2d px: %3d glyphs, %6d coverage bytes, line %d" % (
        "font_mono", "NotoSansMono-Regular.ttf (ASCII)", 15, len(fc["glyphs"]), len(fc["cov"]), fc["line_h"]))
    c_face("font_mono", fc, out)
    out.append("struct font font_body = { %d, %d, %d, %d, %d, %d, font_mono_r, font_mono_g, font_mono_a };" % (
        fc["px"], fc["line_h"], fc["ascent"], fc["flags"], len(fc["ranges"]), len(fc["glyphs"])))
    out.append("")
    for role, cname, path, px, mono in FACES:
        fc = build(role, path, px, mono)
        print("%-10s %-40s %2d px: %3d glyphs, %6d coverage bytes, line %d" % (
            cname or "(file)", os.path.basename(path), px, len(fc["glyphs"]), len(fc["cov"]), fc["line_h"]))
        if cname:
            c_face(cname, fc, out)
            out.append("")
        else:
            pack.append(dvf_face(fc))
    with open(os.path.join(ROOT, "kernel", "font_data.c"), "w") as f:
        f.write("\n".join(out) + "\n")
    d = os.path.join(ROOT, "data", "usr", "share", "fonts")
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, "devios-ui.dvf"), "wb") as f:
        f.write(b"DVFN" + struct.pack("<II", 1, len(pack)) + b"".join(pack))
    print("wrote kernel/font_data.c and data/usr/share/fonts/devios-ui.dvf (%d bytes)" %
          os.path.getsize(os.path.join(d, "devios-ui.dvf")))


def scaled(pcts):
    d = os.path.join(ROOT, "data", "usr", "share", "fonts")
    for pct in pcts:
        pack = []
        for role, cname, path, px, mono in FACES:
            pack.append(dvf_face(build(role, path, (px * pct + 50) // 100, mono)))
        name = os.path.join(d, "devios-ui-%d.dvf" % pct)
        with open(name, "wb") as f:
            f.write(b"DVFN" + struct.pack("<II", 1, len(pack)) + b"".join(pack))
        print("wrote %s (%d bytes)" % (os.path.relpath(name, ROOT), os.path.getsize(name)))


if __name__ == "__main__":
    if len(sys.argv) > 1 and sys.argv[1] == "--scales":
        scaled([int(a) for a in sys.argv[2:]] or [125, 150, 175, 200])
    else:
        main()
