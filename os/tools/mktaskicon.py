#!/usr/bin/env python3
"""mktaskicon.py -- the Task Manager's icon (original DeviOS artwork): a screen with three load bars and
the line of the last minutes over them.  Pen and colours are mkchaticon.py's.  Needs Pillow."""
import os
import sys

sys.dont_write_bytecode = True
from mkchaticon import DOT, ROOT, SIZES, V0, V1, Pen, hx


def ic_tasks(p):
    p.rrect(4, 5, 44, 43, 9, V0, V1)
    p.rrect(8, 9, 40, 39, 6, hx("#0F4A48"), hx("#0B3A38"))
    for x, top in ((12, 28), (21, 21), (30, 25)):
        p.rrect(x, top, x + 6, 36, 2, V0, V1)
    line = [(11, 24), (17, 19), (24, 14), (31, 19), (37, 12)]
    for (x0, y0), (x1, y1) in zip(line, line[1:]):
        p.poly([(x0, y0 - 1.2), (x1, y1 - 1.2), (x1, y1 + 1.2), (x0, y0 + 1.2)], DOT)
    for x, y in line[1:-1]:
        p.ellipse(x - 1.3, y - 1.3, x + 1.3, y + 1.3, DOT)


for n in SIZES:
    pen = Pen(n)
    ic_tasks(pen)
    out = os.path.join(ROOT, "data/usr/share/icons/hicolor/%dx%d/apps/tasks.png" % (n, n))
    pen.done().save(out)
    print("wrote", os.path.relpath(out, ROOT))
