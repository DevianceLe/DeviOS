#!/usr/bin/env python3
"""mkjellyfinicon.py -- draw the icon of the Jellyfin package (original DeviOS artwork, not Jellyfin's logo) with mkchaticon.py's pen: a screen on a
stand with a play triangle on it and a row of film holes along its foot.  Writes data/usr/share/icons/hicolor/<n>x<n>/apps/jellyfin.png for n in 48
and 128.   Needs: Pillow"""
import os

from mkchaticon import DOT, INK, ROOT, SIZES, V0, V1, Pen

for n in SIZES:
    p = Pen(n)
    p.rrect(20, 37, 28, 42, 1.5, V1)                    # the stand
    p.rrect(13, 41, 35, 44, 1.5, V1)
    p.rrect(4, 7, 44, 38, 6, V0, V1)                    # the screen
    p.rrect(7.5, 10.5, 40.5, 34.5, 3.5, INK)
    p.poly([(19.5, 15), (19.5, 30), (32, 22.5)], DOT)   # play
    for i in range(6):                                  # film holes
        x = 10 + i * 5.3
        p.rrect(x, 31, x + 2.4, 32.8, 0.6, V0)
    p.done().save(os.path.join(ROOT, "data/usr/share/icons/hicolor/%dx%d/apps/jellyfin.png" % (n, n)))
