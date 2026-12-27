#!/usr/bin/env python3
"""mksolitaireicon.py -- Solitaire's icon (original DeviOS artwork): two cards fanned, the back one in the desktop's
teal with a light frame, the front one white with a big red heart.  Pen and colours are mkchaticon.py's.  Needs Pillow.
Writes data/usr/share/icons/hicolor/{48x48,128x128}/apps/solitaire.png."""
import os
import sys

sys.dont_write_bytecode = True
from mkchaticon import ROOT, SIZES, V0, V1, Pen, hx

EDGE = hx("#3A3A44")
RED = hx("#C8102E")


def ic_solitaire(p):
    # the back card, turned a little to the left
    p.poly([(5, 13), (24, 7), (33, 38), (14, 44)], EDGE)
    p.poly([(6.3, 13.8), (23.3, 8.4), (31.7, 37.2), (14.7, 42.6)], V0, V1)
    p.poly([(9.5, 15.5), (21.5, 11.6), (28.5, 35.5), (16.5, 39.4)], hx("#E6FFFB", 110))
    p.poly([(10.6, 16.3), (20.8, 13.0), (27.4, 34.7), (17.2, 38.0)], V0, V1)
    # the front card, upright
    p.rrect(19, 6, 44, 42, 4, EDGE)
    p.rrect(20.2, 7.2, 42.8, 40.8, 3, hx("#FFFFFF"))
    # its heart: two circles and a point
    p.ellipse(23.6, 15.4, 32.4, 24.2, RED)
    p.ellipse(30.6, 15.4, 39.4, 24.2, RED)
    p.poly([(23.9, 21.4), (39.1, 21.4), (31.5, 33.5)], RED)


for n in SIZES:
    pen = Pen(n)
    ic_solitaire(pen)
    out = os.path.join(ROOT, "data/usr/share/icons/hicolor/%dx%d/apps/solitaire.png" % (n, n))
    pen.done().save(out)
    print("wrote", os.path.relpath(out, ROOT))
