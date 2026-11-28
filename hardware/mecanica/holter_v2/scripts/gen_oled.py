"""Draw the 128x64 monochrome screen shown on the OLED (pixel-accurate, then upscaled with a pixel grid)."""
import sys
import math
from PIL import Image, ImageDraw, ImageFont

out = sys.argv[1]
W, H = 128, 64
im = Image.new("1", (W, H), 0)
d = ImageDraw.Draw(im)


def font(sz, bold=True):
    return ImageFont.truetype("C:/Windows/Fonts/consolab.ttf" if bold else "C:/Windows/Fonts/consola.ttf", sz)


d.fontmode = "1"
d.text((1, -1), "HOLTER", font=font(10), fill=1)
d.text((52, -1), "12:45", font=font(10, False), fill=1)
# battery
d.rectangle((108, 1, 123, 8), outline=1)
d.rectangle((124, 3, 125, 6), fill=1)
d.rectangle((110, 3, 118, 6), fill=1)
d.line((0, 11, 127, 11), fill=1)
# pressure
d.text((0, 12), "118", font=font(30), fill=1)
d.line((51, 38, 59, 16), fill=1, width=2)
d.text((61, 12), "76", font=font(30), fill=1)
d.text((97, 14), "mmHg", font=font(10, False), fill=1)
# heart + rate
hx, hy = 98, 29
for (x, y) in [(1, 0), (2, 0), (5, 0), (6, 0), (0, 1), (3, 1), (4, 1), (7, 1), (0, 2), (7, 2), (0, 3), (7, 3), (1, 4), (6, 4),
               (2, 5), (5, 5), (3, 6), (4, 6)]:
    d.point((hx + x, hy + y), fill=1)
for y in range(1, 5):
    for x in range(1, 7):
        if not (y == 4 and x in (1, 6)):
            d.point((hx + x, hy + y), fill=1)
d.point((hx + 3, hy + 5), fill=1); d.point((hx + 4, hy + 5), fill=1)
d.text((108, 26), "72", font=font(12), fill=1)
# ECG trace
base = 55
pts = []
for x in range(0, W):
    t = (x % 34) / 34.0
    y = 0.0
    y += 1.6 * math.exp(-((t - 0.20) / 0.045) ** 2)          # P
    y -= 1.5 * math.exp(-((t - 0.36) / 0.012) ** 2)          # Q
    y += 9.5 * math.exp(-((t - 0.40) / 0.016) ** 2)          # R
    y -= 2.5 * math.exp(-((t - 0.44) / 0.014) ** 2)          # S
    y += 2.4 * math.exp(-((t - 0.66) / 0.07) ** 2)           # T
    pts.append((x, int(round(base - y))))
d.line(pts, fill=1)

S = 8
big = Image.new("RGB", (W * S, H * S), (0, 0, 0))
px = im.load()
bd = ImageDraw.Draw(big)
for y in range(H):
    for x in range(W):
        if px[x, y]:
            bd.rectangle((x * S + 1, y * S + 1, x * S + S - 2, y * S + S - 2), fill=(235, 245, 255))
big.save(out)
im.resize((W * 4, H * 4), Image.NEAREST).save(out.replace(".png", "_preview.png"))
