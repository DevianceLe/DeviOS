#!/usr/bin/env python3
"""mkicons.py -- draw the desktop's icon set (all original DeviOS artwork)
and write data/usr/share/icons/devios-ui.dvi, the file the toolkit loads
(kernel/icons.h has the format; it was the kernel's
icons_data.c until then).

Style: flat shapes with a slight vertical gradient, rounded, in the desktop's
purple family with one accent colour per kind.  Every icon is drawn from
vector shapes in a 48-unit design space at 8x supersampling and box-filtered
down, natively at 48 and 16 pixels (16 gets thicker strokes so it stays
legible).  The kernel derives 24 (2:1) and 32 (3:2) from the 48-pixel picture.

Storage: one shared palette of up to 255 ARGB colours (index 0 = transparent)
and, per icon and size, a run-length stream of (count, index) byte pairs,
rows top to bottom.

Usage:  python3 tools/mkicons.py        (writes data/usr/share/icons/devios-ui.dvi)
        python3 tools/mkicons.py --sheet out.png   (a preview sheet too)
Needs:  Pillow
"""
import math
import colorsys
import os
import struct
import sys

from PIL import Image, ImageDraw

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
S = 8                       # supersampling


def hx(h, a=255):
    h = h.lstrip("#")
    return teal(int(h[0:2], 16), int(h[2:4], 16), int(h[4:6], 16)) + (a,)


def teal(r, g, b):
    """the icons were drawn in violets; the interface is teal"""
    h, s, v = colorsys.rgb_to_hsv(r / 255, g / 255, b / 255)
    if not (0.68 < h < 0.95 and s > 0.05):
        return (r, g, b)
    h = (178 + (h * 360 - 270) * 0.2) / 360
    v *= 0.82 if v < 0.45 else 0.88 if s > 0.35 and v > 0.6 else 1
    return tuple(round(c * 255) for c in colorsys.hsv_to_rgb(h, s, v))


class Pen:
    """draws in 48-unit design coordinates onto an RGBA canvas of n pixels"""

    def __init__(self, n):
        self.n = n
        self.k = n * S / 48.0
        self.img = Image.new("RGBA", (n * S, n * S), (0, 0, 0, 0))
        self.small = n <= 16

    def p(self, v):
        return v * self.k

    def mask(self):
        return Image.new("L", self.img.size, 0)

    def fill_mask(self, m, top, bottom=None):
        """composite a vertical gradient top->bottom through mask m"""
        bottom = bottom or top
        W, H = self.img.size
        bb = m.getbbox()
        if not bb:
            return
        y0, y1 = bb[1], bb[3]
        g = Image.new("RGBA", (1, H))
        for y in range(H):
            t = 0 if y1 <= y0 else min(1, max(0, (y - y0) / (y1 - y0)))
            g.putpixel((0, y), tuple(int(round(top[i] + (bottom[i] - top[i]) * t)) for i in range(4)))
        g = g.resize((W, H))
        layer = Image.new("RGBA", (W, H), (0, 0, 0, 0))
        layer.paste(g, (0, 0), m)
        self.img = Image.alpha_composite(self.img, layer)

    def rrect(self, x0, y0, x1, y1, r, top, bottom=None):
        m = self.mask()
        ImageDraw.Draw(m).rounded_rectangle([self.p(x0), self.p(y0), self.p(x1) - 1, self.p(y1) - 1],
                                            radius=self.p(r), fill=255)
        self.fill_mask(m, top, bottom)

    def ellipse(self, x0, y0, x1, y1, top, bottom=None):
        m = self.mask()
        ImageDraw.Draw(m).ellipse([self.p(x0), self.p(y0), self.p(x1) - 1, self.p(y1) - 1], fill=255)
        self.fill_mask(m, top, bottom)

    def poly(self, pts, top, bottom=None):
        m = self.mask()
        ImageDraw.Draw(m).polygon([(self.p(x), self.p(y)) for x, y in pts], fill=255)
        self.fill_mask(m, top, bottom)

    def line(self, pts, w, col, small_w=None):
        if self.small and small_w:
            w = small_w
        m = self.mask()
        d = ImageDraw.Draw(m)
        pp = [(self.p(x), self.p(y)) for x, y in pts]
        d.line(pp, fill=255, width=max(1, int(self.p(w))), joint="curve")
        r = self.p(w) / 2
        for x, y in (pp[0], pp[-1]):
            d.ellipse([x - r, y - r, x + r, y + r], fill=255)
        self.fill_mask(m, col)

    def arc(self, cx, cy, r, a0, a1, w, col, small_w=None):
        if self.small and small_w:
            w = small_w
        m = self.mask()
        d = ImageDraw.Draw(m)
        box = [self.p(cx - r), self.p(cy - r), self.p(cx + r), self.p(cy + r)]
        d.arc(box, a0, a1, fill=255, width=max(1, int(self.p(w))))
        self.fill_mask(m, col)

    def ring(self, cx, cy, r0, r1, col):
        m = self.mask()
        d = ImageDraw.Draw(m)
        d.ellipse([self.p(cx - r1), self.p(cy - r1), self.p(cx + r1), self.p(cy + r1)], fill=255)
        d.ellipse([self.p(cx - r0), self.p(cy - r0), self.p(cx + r0), self.p(cy + r0)], fill=0)
        self.fill_mask(m, col)

    def done(self):
        return self.img.resize((self.n, self.n), Image.BOX)


# ---------------------------------------------------------------- palette
INK = hx("#1A0E2A")
WHITE = hx("#FFFFFF")
PAPER0, PAPER1 = hx("#FBF8FF"), hx("#E4DCF2")
V0, V1 = hx("#B98CFF"), hx("#7B4BE0")          # violet
O0, O1 = hx("#D27CF0"), hx("#9A3FC8")          # orchid
M0, M1 = hx("#F470B8"), hx("#C8307E")          # magenta
T0, T1 = hx("#5FE0CF"), hx("#1E9A8B")          # teal
A0, A1 = hx("#F7C66A"), hx("#D98A1E")          # amber
D0, D1 = hx("#3B2A5C"), hx("#1E1430")          # dusk tile
R0, R1 = hx("#FF7A8A"), hx("#D8364F")          # red-pink (errors)


def tile(p, c0, c1, r=10):
    p.rrect(4, 4, 44, 44, r, c0, c1)


def ic_terminal(p):
    tile(p, D0, D1)
    p.rrect(4, 4, 44, 12, 0, hx("#4A3A6A"), hx("#3B2A5C"))
    p.rrect(4, 4, 44, 14, 10, hx("#4A3A6A"), hx("#41315F"))
    p.rrect(4, 10, 44, 14, 0, hx("#41315F"))
    for i, c in enumerate((M0, A0, T0)):
        p.ellipse(9 + i * 6, 7, 13 + i * 6, 11, c)
    p.line([(12, 21), (19, 27), (12, 33)], 3.2, T0, small_w=5)
    p.line([(23, 34), (34, 34)], 3.2, hx("#EDE6FA"), small_w=5)


def ic_editor(p):
    p.rrect(8, 3, 40, 45, 5, hx("#A99BC9"), hx("#8E7FB3"))
    p.rrect(9, 4, 39, 44, 4, PAPER0, PAPER1)
    for i in range(5):
        p.line([(14, 13 + i * 6), (34 - (i % 2) * 6, 13 + i * 6)], 2, hx("#B7A9D6"), small_w=3)
    p.poly([(26, 38), (40, 16), (44, 19), (30, 41), (25, 43)], M0, M1)
    p.poly([(25, 43), (26, 38), (30, 41)], hx("#3B2A5C"))


def ic_settings(p):
    tile(p, V0, V1)
    cx, cy = 24, 24
    pts = []
    for i in range(16):
        a = i * math.pi / 8
        r = 15 if i % 2 == 0 else 11.5
        a2 = a + (0.18 if i % 2 == 0 else -0.18)
        pts.append((cx + r * math.cos(a - 0.12), cy + r * math.sin(a - 0.12)))
        pts.append((cx + r * math.cos(a + 0.12), cy + r * math.sin(a + 0.12)))
    p.poly(pts, hx("#FBF8FF"), hx("#DCCEF7"))
    p.ellipse(18, 18, 30, 30, V1)


def ic_browser(p):
    p.ellipse(4, 4, 44, 44, T0, T1)
    w = hx("#E9FFFB", 230)
    p.arc(24, 24, 20, 0, 360, 2.4, w, small_w=3.5)
    p.line([(4, 24), (44, 24)], 2.2, w, small_w=3.5)
    p.line([(24, 4), (24, 44)], 2.2, w, small_w=3.5)
    if not p.small:
        p.arc(24, 24 - 26, 34, 50, 130, 2.2, w)
        p.arc(24, 24 + 26, 34, 230, 310, 2.2, w)
        m = p.mask()
        ImageDraw.Draw(m).ellipse([p.p(14), p.p(4), p.p(34), p.p(44)], outline=255, width=int(p.p(2.2)))
        p.fill_mask(m, w)


def ic_installer(p):
    p.poly([(6, 18), (24, 10), (42, 18), (42, 38), (24, 46), (6, 38)], O0, O1)
    p.poly([(6, 18), (24, 26), (42, 18), (24, 10)], hx("#E6B4FA"), hx("#C98AE8"))
    p.line([(24, 26), (24, 46)], 1.6, hx("#7A2FA6"), small_w=2)
    p.line([(24, 2), (24, 15)], 4, hx("#FFFFFF"), small_w=5)
    p.line([(18, 10), (24, 16), (30, 10)], 4, hx("#FFFFFF"), small_w=5)


def folder(p, c0, c1, tab0):
    p.rrect(4, 9, 22, 18, 3, tab0)
    p.rrect(4, 13, 44, 41, 4, c0, c1)
    p.rrect(4, 17, 44, 41, 4, hx("#C9A6FF") if c0 == V0 else c0, c1)


def ic_folder(p):
    p.rrect(4, 9, 22, 20, 3, hx("#8E61E8"))
    p.rrect(4, 13, 44, 41, 4, hx("#9A6CF0"), hx("#6E3FD2"))
    p.rrect(4, 17, 44, 41, 4, hx("#C3A2FF"), hx("#8657E6"))


def ic_files(p):
    tile(p, O0, O1)
    p.rrect(10, 14, 22, 20, 2, hx("#F3E2FF"))
    p.rrect(10, 17, 38, 36, 3, hx("#FFFFFF"), hx("#EAD7FA"))
    p.line([(15, 27), (33, 27)], 2.4, O1, small_w=3.5)


def paper(p, c0=PAPER0, c1=PAPER1):
    e = 1.6 if p.small else 1.0
    p.poly([(9 - e, 4 - e), (30 + e * 0.4, 4 - e), (39 + e, 13 - e * 0.4), (39 + e, 44 + e), (9 - e, 44 + e)],
           hx("#A99BC9"), hx("#8E7FB3"))
    p.poly([(9, 4), (30, 4), (39, 13), (39, 44), (9, 44)], c0, c1)
    p.poly([(30, 4), (39, 13), (30, 13)], hx("#CFC4E2"), hx("#B7A9D6"))


def ic_file(p):
    paper(p)


def ic_text(p):
    paper(p)
    for i in range(5):
        p.line([(14, 19 + i * 5), (34 - (i == 4) * 8, 19 + i * 5)], 2, hx("#9A8BC0"), small_w=3)


def ic_image(p):
    p.rrect(4, 8, 44, 40, 4, hx("#3B2A5C"), hx("#251A3B"))
    p.rrect(7, 11, 41, 37, 2, hx("#7C5CFF"), hx("#E0459B"))
    p.ellipse(28, 14, 36, 22, hx("#FFE3A8"))
    p.poly([(7, 37), (18, 22), (27, 32), (32, 27), (41, 37)], hx("#2A1450"), hx("#1A0F2E"))


def ic_audio(p):
    p.ellipse(4, 4, 44, 44, M0, M1)
    p.ellipse(14, 28, 23, 36, WHITE)
    p.line([(22, 32), (22, 13), (33, 10), (33, 16), (22, 19)], 2.8, WHITE, small_w=4)


def ic_program(p):
    p.rrect(4, 7, 44, 41, 5, hx("#EDE6FA"), hx("#CFC4E2"))
    p.rrect(4, 7, 44, 15, 5, V0, V1)
    p.rrect(4, 11, 44, 15, 0, V1)
    p.line([(16, 22), (11, 28), (16, 34)], 2.6, V1, small_w=4)
    p.line([(32, 22), (37, 28), (32, 34)], 2.6, V1, small_w=4)
    p.line([(26, 21), (22, 35)], 2.6, M1, small_w=4)


def ic_network(p):
    p.rrect(4, 4, 44, 44, 10, T0, T1)
    for i, h in enumerate((8, 15, 22, 29)):
        x = 10 + i * 8
        p.rrect(x, 38 - h, x + 5, 38, 1.5, hx("#FFFFFF", 240 if i < 4 else 120))


def ic_volume(p):
    p.poly([(6, 18), (14, 18), (24, 9), (24, 39), (14, 30), (6, 30)], hx("#EDE6FA"), hx("#CFC4E2"))
    p.arc(24, 24, 8, -50, 50, 3, hx("#EDE6FA"), small_w=4)
    p.arc(24, 24, 15, -50, 50, 3, hx("#EDE6FA"), small_w=4)


def ic_disk(p):
    p.rrect(4, 12, 44, 38, 5, hx("#9C8CC4"), hx("#5E4C88"))
    p.rrect(4, 12, 44, 22, 5, hx("#C9BCE8"), hx("#A796D2"))
    p.ellipse(34, 28, 39, 33, T0)
    p.line([(9, 31), (26, 31)], 2, hx("#3B2A5C"), small_w=3)


def ic_usb(p):
    p.rrect(14, 4, 34, 18, 2, hx("#CFC4E2"), hx("#B7A9D6"))
    p.rrect(18, 8, 22, 12, 0, hx("#4A3A6A"))
    p.rrect(26, 8, 30, 12, 0, hx("#4A3A6A"))
    p.rrect(10, 17, 38, 44, 6, V0, V1)
    p.line([(24, 24), (24, 38)], 2.4, WHITE, small_w=3.5)
    p.line([(24, 32), (18, 28)], 2.4, WHITE, small_w=3.5)
    p.line([(24, 30), (30, 26)], 2.4, WHITE, small_w=3.5)


def circle_badge(p, c0, c1):
    p.ellipse(4, 4, 44, 44, c0, c1)


def ic_info(p):
    circle_badge(p, hx("#9C7CFF"), hx("#5B3CD6"))
    p.ellipse(21, 11, 27, 17, WHITE)
    p.rrect(21, 20, 27, 37, 2, WHITE)


def ic_warning(p):
    p.poly([(24, 4), (45, 42), (3, 42)], A0, A1)
    p.rrect(21.5, 16, 26.5, 31, 2, INK)
    p.ellipse(21.5, 33, 26.5, 38, INK)


def ic_error(p):
    circle_badge(p, R0, R1)
    p.line([(16, 16), (32, 32)], 4.5, WHITE, small_w=6)
    p.line([(32, 16), (16, 32)], 4.5, WHITE, small_w=6)


def ic_question(p):
    circle_badge(p, hx("#9C7CFF"), hx("#5B3CD6"))
    p.arc(24, 18, 7, 180, 360 + 40, 4, WHITE, small_w=5.5)
    p.line([(29.4, 22.5), (24, 27), (24, 30)], 4, WHITE, small_w=5.5)
    p.ellipse(21.5, 33, 26.5, 38, WHITE)


def ic_lock(p):
    p.arc(24, 18, 9, 180, 360, 4, hx("#5FE0CF"), small_w=5)
    p.line([(15, 18), (15, 22)], 4, hx("#5FE0CF"), small_w=5)
    p.line([(33, 18), (33, 22)], 4, hx("#5FE0CF"), small_w=5)
    p.rrect(9, 21, 39, 44, 5, T0, T1)
    p.rrect(22, 28, 26, 37, 2, hx("#0E4F47"))


def arrow_icon(p, pts, head):
    p.line(pts, 4.2, hx("#EDE6FA"), small_w=5.5)
    p.line(head, 4.2, hx("#EDE6FA"), small_w=5.5)


def ic_back(p):
    arrow_icon(p, [(38, 24), (11, 24)], [(22, 13), (11, 24), (22, 35)])


def ic_forward(p):
    arrow_icon(p, [(10, 24), (37, 24)], [(26, 13), (37, 24), (26, 35)])


def ic_up(p):
    arrow_icon(p, [(24, 38), (24, 11)], [(13, 22), (24, 11), (35, 22)])


def ic_reload(p):
    p.arc(24, 24, 14, 40, 330, 4.2, hx("#EDE6FA"), small_w=5.5)
    p.poly([(36, 6), (38.5, 20), (25, 16)], hx("#EDE6FA"))


def ic_home(p):
    p.poly([(24, 6), (44, 24), (39, 24), (39, 42), (9, 42), (9, 24), (4, 24)], O0, O1)
    p.rrect(20, 28, 28, 42, 1.5, hx("#3B2A5C"))


def ic_gallery(p):
    tile(p, M0, M1)
    for i in range(2):
        for j in range(2):
            p.rrect(11 + i * 14, 11 + j * 14, 23 + i * 14, 23 + j * 14, 3,
                    hx("#FFFFFF", 250 if (i + j) % 2 == 0 else 170))


def ic_trash(p):
    p.rrect(8, 9, 40, 14, 2, hx("#CFC4E2"), hx("#B7A9D6"))
    p.rrect(19, 5, 29, 10, 2, hx("#B7A9D6"))
    p.poly([(11, 15), (37, 15), (35, 44), (13, 44)], hx("#9C8CC4"), hx("#6E5F8E"))
    for x in (18, 24, 30):
        p.line([(x, 20), (x, 39)], 2, hx("#4A3A6A"), small_w=2.5)


def ic_newfolder(p):
    ic_folder(p)
    p.line([(30, 25), (30, 37)], 3.4, WHITE, small_w=4.5)
    p.line([(24, 31), (36, 31)], 3.4, WHITE, small_w=4.5)


def ic_power(p):
    p.arc(24, 25, 15, -60, 240, 4.2, hx("#EDE6FA"), small_w=5.5)
    p.line([(24, 6), (24, 22)], 4.2, hx("#EDE6FA"), small_w=5.5)


def ic_restart(p):
    p.arc(24, 25, 15, -30, 270, 4.2, hx("#EDE6FA"), small_w=5.5)
    p.poly([(23, 3), (34, 10), (23, 17)], hx("#EDE6FA"))


def ic_search(p):
    p.ring(20, 20, 9, 13.5, hx("#EDE6FA"))
    p.line([(30, 30), (41, 41)], 5, hx("#EDE6FA"), small_w=6)


def ic_logo(p):
    """the "D" monogram: a neon D on a dusk tile"""
    p.rrect(3, 3, 45, 45, 12, hx("#3A1670"), hx("#160A2C"))
    w = 5.2
    col = hx("#F28BE0")
    pts = [(23, 36), (16, 36), (16, 12), (23, 12)]
    for k in range(1, 18):
        a = -math.pi / 2 + math.pi * k / 18
        pts.append((23 + 12 * math.cos(a), 24 + 12 * math.sin(a)))
    pts.append((23, 36))
    p.line(pts, w, col, small_w=6.5)


def ic_viewer(p):
    ic_image(p)


ICONS = [
    # (UI_ICON name, function); the order is the icon number
    ("NONE", None), ("TERMINAL", ic_terminal), ("EDITOR", ic_editor), ("SETTINGS", ic_settings),
    ("BROWSER", ic_browser), ("INSTALLER", ic_installer), ("FILES", ic_files), ("FOLDER", ic_folder),
    ("FILE", ic_file), ("TEXT", ic_text), ("IMAGE", ic_image), ("AUDIO", ic_audio),
    ("PROGRAM", ic_program), ("NETWORK", ic_network), ("VOLUME", ic_volume), ("DISK", ic_disk),
    ("USB", ic_usb), ("INFO", ic_info), ("WARNING", ic_warning), ("ERROR", ic_error),
    ("QUESTION", ic_question), ("LOCK", ic_lock), ("BACK", ic_back), ("FORWARD", ic_forward),
    ("RELOAD", ic_reload), ("HOME", ic_home),
    # extras (kernel/icons.h ICON_X_*)
    ("X_GALLERY", ic_gallery), ("X_TRASH", ic_trash), ("X_UP", ic_up), ("X_NEWFOLDER", ic_newfolder),
    ("X_POWER", ic_power), ("X_RESTART", ic_restart), ("X_SEARCH", ic_search), ("X_LOGO", ic_logo),
]
SIZES = (48, 16)


def main():
    pics = {}
    for i, (name, fn) in enumerate(ICONS):
        for n in SIZES:
            if fn is None:
                pics[(i, n)] = Image.new("RGBA", (n, n), (0, 0, 0, 0))
                continue
            p = Pen(n)
            fn(p)
            pics[(i, n)] = p.done()
    # one shared palette: quantise every opaque-ish pixel colour together
    allpx = []
    for im in pics.values():
        allpx += [px for px in im.get_flattened_data() if px[3] >= 8]
    uniq = {}
    for px in allpx:
        q = (px[0] & 0xF8, px[1] & 0xF8, px[2] & 0xF8, px[3] & 0xF0)
        uniq[q] = uniq.get(q, 0) + 1
    # median-ish reduction: k-means over the quantised colours, weighted
    cols = sorted(uniq.items(), key=lambda kv: -kv[1])
    centres = [list(c) for c, _ in cols[:255]]
    if len(cols) > 255:
        for _ in range(6):
            acc = [[0, 0, 0, 0, 0] for _ in centres]
            for c, w in cols:
                best = min(range(len(centres)), key=lambda k: sum((c[j] - centres[k][j]) ** 2 * (2 if j == 3 else 1) for j in range(4)))
                a = acc[best]
                for j in range(4):
                    a[j] += c[j] * w
                a[4] += w
            for k, a in enumerate(acc):
                if a[4]:
                    centres[k] = [a[j] / a[4] for j in range(4)]
    pal = [tuple(int(round(v)) for v in c) for c in centres]
    cache = {}

    def index(px):
        if px[3] < 8:
            return 0
        if px in cache:
            return cache[px]
        best = min(range(len(pal)), key=lambda k: sum((px[j] - pal[k][j]) ** 2 * (2 if j == 3 else 1) for j in range(4)))
        cache[px] = best + 1
        return best + 1

    streams, table = bytearray(), []
    for i in range(len(ICONS)):
        row = []
        for n in SIZES:
            idx = [index(px) for px in pics[(i, n)].get_flattened_data()]
            off = len(streams)
            k = 0
            while k < len(idx):
                v = idx[k]
                c = 1
                while k + c < len(idx) and idx[k + c] == v and c < 255:
                    c += 1
                streams += bytes((c, v))
                k += c
            row.append(off)
        table.append(row)
    # the pack (kernel/icons.h): "DVIC" u32 version 1, u32 icons, u32 stream bytes, then
    # u32 palette[256] (0xAARRGGBB, [0] transparent), u32 {off48, off16} per icon, the streams
    blob = bytearray(b"DVIC") + struct.pack("<III", 1, len(ICONS), len(streams))
    blob += struct.pack("<I", 0)
    for c in pal:
        blob += struct.pack("<I", c[3] << 24 | c[0] << 16 | c[1] << 8 | c[2])
    blob += bytes(4 * (255 - len(pal)))
    for i in range(len(ICONS)):
        blob += struct.pack("<II", table[i][0], table[i][1])
    blob += streams
    d = os.path.join(ROOT, "data", "usr", "share", "icons")
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, "devios-ui.dvi"), "wb") as f:
        f.write(blob)
    print("icons: %d, palette %d colours, %d stream bytes" % (len(ICONS), len(pal), len(streams)))
    if "--sheet" in sys.argv:
        sheet = Image.new("RGBA", (len(ICONS) * 52, 52 + 20 + 52), hx("#1E1430"))
        lil = Image.new("RGBA", (len(ICONS) * 52, 72), hx("#F4F0FA"))
        for i in range(len(ICONS)):
            sheet.alpha_composite(pics[(i, 48)], (i * 52 + 2, 2))
            sheet.alpha_composite(pics[(i, 16)], (i * 52 + 18, 56))
            lil.alpha_composite(pics[(i, 48)], (i * 52 + 2, 2))
            lil.alpha_composite(pics[(i, 16)], (i * 52 + 18, 52))
        sheet.paste(lil, (0, 52 + 20 + 52 - 72))
        sheet.save(sys.argv[sys.argv.index("--sheet") + 1])


if __name__ == "__main__":
    main()
