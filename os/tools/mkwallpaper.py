#!/usr/bin/env python3
"""mkwallpaper.py -- draw DeviOS's three wallpapers (original art).

The default is teal, the extras purple.  Each is a deep gradient with a soft retro horizon grid: a sky that
deepens from the top down to a glowing horizon, a low soft orb behind it, and
a dark floor with a perspective grid running to the horizon, its lines
glowing faintly and fading into the distance.  Broad smooth areas only (no
grain or scanlines).
Everything is procedural and seeded: the same picture comes out every time.
It is drawn at twice the size and scaled down for smooth edges.

  dusk     "Teal Horizon": the default, data/pictures/wallpaper.bmp, 1920x1080
  tide     "Violet Tide": violet and teal, low hills on the horizon
  orchid   "Orchid Night": darker, magenta orb, a field of stars
  purple   "Dusk Horizon": the default before the teal one, the
           Purple accent's picture, 1920x1080 (the file in git is the one
           made then; its bytes, not a new drawing)

The two extras go to data/usr/share/wallpapers/ at 1280x720 (the desktop
scales them up smoothly) to keep the netboot RAM disk small.

Usage:  python3 tools/mkwallpaper.py [name [out.bmp [WxH]]]   (no args: all four)
Needs:  numpy, Pillow
"""
import os
import random
import sys

import numpy as np
from PIL import Image, ImageFilter

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
S = 2


def rgb(h):
    h = h.lstrip("#")
    return np.array([int(h[i:i + 2], 16) for i in (0, 2, 4)], dtype=np.float32)


THEMES = {
    "dusk": dict(top="#06191C", mid="#0B3A40", hor="#17A79F", floor0="#082629", floor1="#040F11",
                 orb="#7FF0DC", orb_r=0.20, grid="#22C4B8", glow="#2BD0BE", line="#C8FFF4", stars=40, hills=False,
                 out="data/pictures/wallpaper.bmp", size=(1920, 1080)),
    "tide": dict(top="#0C0A24", mid="#24145A", hor="#5B6BEA", floor0="#140C34", floor1="#070512",
                 orb="#62E0D2", orb_r=0.16, grid="#7C5CFF", glow="#2BB3A3", stars=25, hills=True,
                 out="data/usr/share/wallpapers/violet-tide.bmp", size=(1280, 720)),
    "orchid": dict(top="#07040F", mid="#1C0B33", hor="#8A2A9E", floor0="#12071F", floor1="#05030A",
                   orb="#E0459B", orb_r=0.24, grid="#A855D8", glow="#E0459B", stars=160, hills=False,
                   out="data/usr/share/wallpapers/orchid-night.bmp", size=(1280, 720)),
    "purple": dict(top="#120A22", mid="#2A1450", hor="#B04ACF", floor0="#1A0B30", floor1="#0B0614",
                   orb="#F07AC8", orb_r=0.20, grid="#C25BEA", glow="#E35FB8", stars=40, hills=False,
                   out="data/usr/share/wallpapers/dusk-horizon.bmp", size=(1920, 1080)),
}


def draw(t, W, H):
    w, h = W * S, H * S
    hy = int(h * 0.64)                         # horizon row
    y = np.arange(h, dtype=np.float32)[:, None]
    x = np.arange(w, dtype=np.float32)[None, :]
    img = np.zeros((h, w, 3), dtype=np.float32)
    # sky: top -> mid -> horizon colour, eased
    top, mid, hor = rgb(t["top"]), rgb(t["mid"]), rgb(t["hor"])
    s = np.clip(y / hy, 0, 1)
    a = np.clip(s / 0.62, 0, 1)
    b = np.clip((s - 0.62) / 0.38, 0, 1) ** 2.2
    sky = top * (1 - a)[..., None] * 1 + mid * a[..., None]
    sky = sky * (1 - b)[..., None] + hor * b[..., None]
    img[:hy] = np.broadcast_to(sky[:hy], (hy, 1, 3))
    # stars (upper sky only), soft points
    rnd = random.Random(7 + len(t["out"]))
    star = np.zeros((h, w), dtype=np.float32)
    for _ in range(t["stars"]):
        sx, sy = rnd.randrange(w), rnd.randrange(int(hy * 0.7))
        r = rnd.choice((1.2, 1.6, 2.2)) * S
        v = rnd.uniform(0.35, 0.9) * (1 - sy / hy)
        y0, y1, x0, x1 = max(0, int(sy - 3 * r)), min(h, int(sy + 3 * r)), max(0, int(sx - 3 * r)), min(w, int(sx + 3 * r))
        yy, xx = np.mgrid[y0:y1, x0:x1]
        star[y0:y1, x0:x1] += v * np.exp(-((yy - sy) ** 2 + (xx - sx) ** 2) / (r * r))
    img += np.clip(star, 0, 1)[..., None] * np.array([235, 220, 255], dtype=np.float32)
    # the orb: a soft disc low behind the horizon, plus its halo
    cx, cy = w * 0.5, hy - h * 0.03
    R = h * t["orb_r"]
    d = np.sqrt((x - cx) ** 2 + (y - cy) ** 2)
    orb = rgb(t["orb"])
    disc = np.clip((R - d) / (S * 1.5), 0, 1)
    shade = np.clip(1 - (y - (cy - R)) / (2 * R), 0.35, 1)          # brighter at the top
    halo = np.exp(-np.maximum(d - R, 0) / (h * 0.16)) * 0.55
    above = (y < hy).astype(np.float32)
    img += (halo * above)[..., None] * orb * 0.6
    img = img * (1 - (disc * above)[..., None] * 0.85) + ((disc * above)[..., None] * 0.85) * \
        (orb * shade[..., None] + rgb(t.get("line", "#FFE6F6")) * (1 - shade[..., None]) * 0.3)
    # hills on the horizon (tide)
    if t["hills"]:
        xs = np.arange(w, dtype=np.float32)
        ridge = hy - (np.sin(xs / w * 7.1 + 0.6) * 0.5 + 0.5) ** 2 * h * 0.06 \
            - (np.sin(xs / w * 15.3 + 2.0) * 0.5 + 0.5) * h * 0.018
        hill = (y >= ridge[None, :]) & (y < hy)
        hc = rgb("#1C1240") * 0.9 + rgb(t["hor"]) * 0.1
        img[hill] = img[hill] * 0.15 + hc * 0.85
    # floor: dark gradient below the horizon
    f0, f1 = rgb(t["floor0"]), rgb(t["floor1"])
    fl = np.clip((y - hy) / (h - hy), 0, 1) ** 0.7
    floor = f0 * (1 - fl[..., None]) + f1 * fl[..., None]
    img[hy:] = np.broadcast_to(floor[hy:], (h - hy, w, 3))
    # the perspective grid
    grid = np.zeros((h, w), dtype=np.float32)
    depth = np.maximum(y - hy, 0.5)                 # rows below the horizon
    z = (h * 0.42) / depth                          # world depth of each row
    lw = S * 1.1
    # horizontal lines at z = 1, 2, 3 ... (in world units)
    zz = z * 1.0
    frac = np.abs(zz - np.round(zz))
    pix = frac / np.maximum(np.abs(-(h * 0.42) / depth ** 2), 1e-6)   # distance in pixels
    hl = np.clip(1 - pix / lw, 0, 1) * (y > hy)
    grid += np.broadcast_to(hl, (h, w))
    # vertical lines: world x = k * 0.9 across the floor
    wx = (x - cx) * z / (h * 0.42) * 2.4
    fr = np.abs(wx - np.round(wx))
    dpx = fr / np.maximum(z / (h * 0.42) * 2.4, 1e-6)
    vl = np.clip(1 - dpx / lw, 0, 1) * (y > hy)
    grid = np.maximum(grid, vl)
    fog = np.clip((y - hy) / (h * 0.30), 0, 1) ** 0.8                 # fades at the horizon
    edge = 1 - 0.55 * np.clip(np.abs(x - cx) / (w * 0.55), 0, 1) ** 2
    grid *= fog * edge * 0.75
    gimg = Image.fromarray(np.clip(grid * 255, 0, 255).astype(np.uint8))
    soft = np.asarray(gimg.filter(ImageFilter.GaussianBlur(S * 5)), dtype=np.float32) / 255
    gc, glc = rgb(t["grid"]), rgb(t["glow"])
    img += grid[..., None] * gc * 0.9 + soft[..., None] * glc * 1.1
    # the horizon line and its glow
    hd = np.abs(y - hy)
    img += (np.exp(-hd / (S * 1.2)) * 0.9)[..., None] * rgb(t.get("line", "#FFC4F0")) * \
        np.clip(1 - np.abs(x - cx) / (w * 0.75), 0, 1)[..., None] ** 0.8
    img += (np.exp(-hd / (h * 0.035)) * 0.35)[..., None] * rgb(t["glow"])
    # a gentle vignette
    vx = (x - cx) / (w * 0.75)
    vy = (y - h * 0.5) / (h * 0.9)
    img *= (1 - 0.35 * np.clip(vx ** 2 + vy ** 2, 0, 1))[..., None]
    out = Image.fromarray(np.clip(img, 0, 255).astype(np.uint8), "RGB")
    return out.resize((W, H), Image.LANCZOS)


def main():
    names = [sys.argv[1]] if len(sys.argv) > 1 else list(THEMES)
    for n in names:
        t = THEMES[n]
        out = sys.argv[2] if len(sys.argv) > 2 else os.path.join(ROOT, t["out"])
        W, H = t["size"]
        if len(sys.argv) > 3:
            W, H = (int(v) for v in sys.argv[3].lower().split("x"))
        os.makedirs(os.path.dirname(out), exist_ok=True)
        draw(t, W, H).save(out, "BMP")
        print("%s: %s %dx%d (%d bytes)" % (n, out, W, H, os.path.getsize(out)))


if __name__ == "__main__":
    main()
