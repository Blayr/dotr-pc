"""loader/dotr.ico, the default program icon: a heraldic red rose (five notched petals, five inner petals, a seeded
centre, barbs) drawn from geometry here, so it is as CC0 as the rest of the port. Needs Pillow.
    python loader/make_icon.py            (rewrites loader/dotr.ico)
    python loader/make_icon.py out.png 512"""
import math, sys
from PIL import Image, ImageDraw, ImageFilter

S = 2048                       # drawn large, scaled down for smoothness
C = S / 2


def heart(cx, cy, size, angle, n=240):
    """A heart (petal) whose cleft points along `angle`, its point at the rose's centre side."""
    pts = []
    for i in range(n):
        t = 2 * math.pi * i / n
        x = 16 * math.sin(t) ** 3
        y = 13 * math.cos(t) - 5 * math.cos(2 * t) - 2 * math.cos(3 * t) - math.cos(4 * t)
        x, y = x / 17 * size, y / 17 * size          # cleft at +y
        ca, sa = math.cos(angle - math.pi / 2), math.sin(angle - math.pi / 2)
        pts.append((cx + x * ca - y * sa, cy + x * sa + y * ca))
    return pts


def barb(angle, r0, r1, half):
    a = angle
    tip = (C + r1 * math.cos(a), C + r1 * math.sin(a))
    l = (C + r0 * math.cos(a - half), C + r0 * math.sin(a - half))
    r = (C + r0 * math.cos(a + half), C + r0 * math.sin(a + half))
    m = (C + (r0 * 0.6) * math.cos(a), C + (r0 * 0.6) * math.sin(a))
    return [m, l, tip, r]


def outlined(d, pts, fill, line, width):
    d.polygon(pts, fill=line)
    # shrink towards the shape's own centroid for the fill
    cx = sum(p[0] for p in pts) / len(pts); cy = sum(p[1] for p in pts) / len(pts)
    inner = []
    for x, y in pts:
        dx, dy = x - cx, y - cy
        dist = math.hypot(dx, dy) or 1
        k = max(0.0, (dist - width) / dist)
        inner.append((cx + dx * k, cy + dy * k))
    d.polygon(inner, fill=fill)


def draw():
    im = Image.new('RGBA', (S, S), (0, 0, 0, 0))
    d = ImageDraw.Draw(im)
    dark = (70, 8, 16, 255)
    red = (196, 22, 40, 255)
    red2 = (226, 52, 62, 255)
    green = (38, 120, 56, 255)
    gold = (236, 188, 60, 255)
    lw = S * 0.012
    rot = -math.pi / 2                             # a petal straight up
    # barbs between the outer petals
    for k in range(5):
        a = rot + (k + 0.5) * 2 * math.pi / 5
        outlined(d, barb(a, S * 0.30, S * 0.485, 0.17), green, dark, lw)
    # outer petals
    for k in range(5):
        a = rot + k * 2 * math.pi / 5
        r = S * 0.215
        outlined(d, heart(C + r * math.cos(a), C + r * math.sin(a), S * 0.205, a), red, dark, lw)
    # inner petals, turned half a step
    for k in range(5):
        a = rot + (k + 0.5) * 2 * math.pi / 5
        r = S * 0.11
        outlined(d, heart(C + r * math.cos(a), C + r * math.sin(a), S * 0.125, a), red2, dark, lw)
    # seeded centre
    rc = S * 0.085
    d.ellipse((C - rc - lw, C - rc - lw, C + rc + lw, C + rc + lw), fill=dark)
    d.ellipse((C - rc, C - rc, C + rc, C + rc), fill=gold)
    for k in range(7):
        a = rot + k * 2 * math.pi / 7
        rs, ss = S * 0.05, S * 0.014
        x, y = C + rs * math.cos(a), C + rs * math.sin(a)
        d.ellipse((x - ss, y - ss, x + ss, y + ss), fill=(150, 90, 20, 255))
    ss = S * 0.016
    d.ellipse((C - ss, C - ss, C + ss, C + ss), fill=(150, 90, 20, 255))
    return im


if __name__ == '__main__':
    if len(sys.argv) > 1:
        size = int(sys.argv[2]) if len(sys.argv) > 2 else 512
        draw().resize((size, size), Image.LANCZOS).save(sys.argv[1])
    else:
        import os
        ico = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'dotr.ico')
        draw().resize((256, 256), Image.LANCZOS).save(ico, sizes=[(16, 16), (24, 24), (32, 32), (48, 48), (64, 64),
                                                                   (128, 128), (256, 256)])
