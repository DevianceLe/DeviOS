#!/usr/bin/env python3
"""mkchaticon.py -- draw the icons of the apps that bring their own (original DeviOS
artwork): the chat bubble, the 3D test, DeviBuilder, the mixer and Virtual Machines, as the hicolor PNGs their packages install.

The chat bubble: a rounded chat bubble in the desktop's teal
gradient (the same V0..V1 stops tools/mkicons.py uses) with a tail and three
light "message" dots, drawn from vector shapes in a 48-unit design space at 8x
supersampling and box-filtered down.  Written to
    data/usr/share/icons/hicolor/<n>x<n>/apps/{chatbubble,gltest,devibuilder,dvmixer,virtual-machines}.png
for n in 48 and 128 (the icon lookup takes the smallest size at least the
drawn size, so 48 carries 16/24/32/48; 128 is the high-DPI copy).

Usage:  python3 tools/mkchaticon.py
Needs:  Pillow
"""

import os

from PIL import Image, ImageDraw

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
S = 8  # supersampling
SIZES = (48, 128)


def hx(h, a=255):
    h = h.lstrip("#")
    return (int(h[0:2], 16), int(h[2:4], 16), int(h[4:6], 16), a)


V0, V1 = hx("#5CDDD0"), hx("#149C98")  # teal (mkicons.py's stops)
INK = hx("#0B3A38")
DOT = hx("#E6FFFB")


class Pen:
    """draws in 48-unit design coordinates onto an RGBA canvas of n pixels"""

    def __init__(self, n):
        self.n = n
        self.k = n * S / 48.0
        self.img = Image.new("RGBA", (n * S, n * S), (0, 0, 0, 0))

    def p(self, v):
        return v * self.k

    def mask(self):
        return Image.new("L", self.img.size, 0)

    def fill_mask(self, m, top, bottom=None):
        bottom = bottom or top
        W, H = self.img.size
        bb = m.getbbox()
        if not bb:
            return
        y0, y1 = bb[1], bb[3]
        g = Image.new("RGBA", (1, H))
        for y in range(H):
            t = 0 if y1 <= y0 else min(1, max(0, (y - y0) / (y1 - y0)))
            g.putpixel(
                (0, y),
                tuple(int(round(top[i] + (bottom[i] - top[i]) * t)) for i in range(4)),
            )
        g = g.resize((W, H))
        layer = Image.new("RGBA", (W, H), (0, 0, 0, 0))
        layer.paste(g, (0, 0), m)
        self.img = Image.alpha_composite(self.img, layer)

    def rrect(self, x0, y0, x1, y1, r, top, bottom=None):
        m = self.mask()
        ImageDraw.Draw(m).rounded_rectangle(
            [self.p(x0), self.p(y0), self.p(x1) - 1, self.p(y1) - 1],
            radius=self.p(r),
            fill=255,
        )
        self.fill_mask(m, top, bottom)

    def poly(self, pts, top, bottom=None):
        m = self.mask()
        ImageDraw.Draw(m).polygon([(self.p(x), self.p(y)) for x, y in pts], fill=255)
        self.fill_mask(m, top, bottom)

    def ellipse(self, x0, y0, x1, y1, top, bottom=None):
        m = self.mask()
        ImageDraw.Draw(m).ellipse(
            [self.p(x0), self.p(y0), self.p(x1) - 1, self.p(y1) - 1], fill=255
        )
        self.fill_mask(m, top, bottom)

    def done(self):
        return self.img.resize((self.n, self.n), Image.BOX)


def ic_chatbubble(p):
    # the bubble body: a rounded rectangle in the violet gradient
    p.rrect(4, 6, 44, 36, 9, V0, V1)
    # its tail: a triangle at the bottom left
    p.poly([(12, 33), (12, 44), (22, 34)], V1, hx("#10807D"))
    # three message dots, light on the violet
    for i, cx in enumerate((15, 24, 33)):
        p.ellipse(cx - 3, 18, cx + 3, 24, DOT)


def ic_gltest(p):
    # a cube seen from above one edge: light top, two darker sides, a line along the edges
    top, mid, bot = (24, 4), (24, 24), (24, 44)
    l0, l1, r0, r1 = (6, 14), (6, 34), (42, 14), (42, 34)
    p.poly([top, r0, mid, l0], hx("#A8F4EA"), V0)
    p.poly([l0, mid, bot, l1], V0, V1)
    p.poly([mid, r0, r1, bot], V1, hx("#0C6B69"))
    # a small window of light on the left side
    p.poly([(11, 21.5), (19, 26), (19, 34.5), (11, 30)], DOT, hx("#A8F4EA"))


def ic_devibuilder(p):
    # three blocks, the third one just being set on the other two: light top edge, teal faces
    def block(x, y):
        p.rrect(x, y, x + 19, y + 17, 3.5, V0, V1)
        p.rrect(x + 3, y + 3, x + 16, y + 6, 1.5, hx("#A8F4EA"))
        p.rrect(x + 3, y + 9.5, x + 8, y + 14, 1.2, hx("#0C6B69"))
        p.rrect(x + 11, y + 9.5, x + 16, y + 14, 1.2, hx("#0C6B69"))
    block(4, 27)
    block(25, 27)
    block(14.5, 6)
    # what it stands on
    p.rrect(2, 44.5, 46, 46.5, 1, hx("#10807D"))


def ic_dvmixer(p):
    # a mixing desk: a rounded teal panel, three slots with light knobs at three heights
    p.rrect(4, 4, 44, 44, 9, V0, V1)
    for cx, ky in ((13, 27), (24, 14), (35, 21)):
        p.rrect(cx - 1.5, 10, cx + 1.5, 38, 1.5, INK)
        p.rrect(cx - 1.5, ky + 2, cx + 1.5, 38, 1.5, hx("#A8F4EA"))
        p.rrect(cx - 5, ky - 1, cx + 5, ky + 6, 2.5, DOT)
        p.rrect(cx - 3, ky + 1.8, cx + 3, ky + 3.2, 0.7, V1)


def ic_vm(p):
    # a computer in a computer: a big screen on its foot, a small one inside it
    p.poly([(19, 36), (29, 36), (32, 44), (16, 44)], V1, hx("#10807D"))
    p.rrect(12, 42.5, 36, 45.5, 1.5, V1, hx("#10807D"))
    p.rrect(3, 4, 45, 37, 5, V0, V1)
    p.rrect(6.5, 7.5, 41.5, 33.5, 2.5, INK)
    p.poly([(22, 26), (26, 26), (27.5, 30.5), (20.5, 30.5)], hx("#A8F4EA"))
    p.rrect(13, 11, 35, 27, 3, DOT, hx("#A8F4EA"))
    p.rrect(15.5, 13.5, 32.5, 24.5, 1.5, V1, hx("#0C6B69"))


def main():
    for n, name, draw in [(n, *i) for i in (("chatbubble", ic_chatbubble), ("gltest", ic_gltest), ("devibuilder", ic_devibuilder), ("dvmixer", ic_dvmixer), ("virtual-machines", ic_vm)) for n in SIZES]:
        p = Pen(n)
        draw(p)
        im = p.done()
        rel = os.path.join(
            "data",
            "usr",
            "share",
            "icons",
            "hicolor",
            "%dx%d" % (n, n),
            "apps",
            name + ".png",
        )
        out = os.path.join(ROOT, rel)
        os.makedirs(os.path.dirname(out), exist_ok=True)
        im.save(out)
        print("wrote %s (%dx%d)" % (rel, n, n))


if __name__ == "__main__":
    main()
