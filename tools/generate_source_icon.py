#!/usr/bin/env python3
"""Generate deploy/hmi/carplay_source.png, CarPlay's icon in the MEDIA key's source popup.

Drawn to sit next to Audi's own source icons there (USB, SD, AUX, Bluetooth): golden body with
an orange side, brown panel, cream to gold symbol, faint reflection below.  The screen shows
colours redder and less yellow than they are in the file (measured on photos of an earlier version
and of the AUX icon), so they are yellower here than they should look.  The popup neither scales nor tints
the image, so size and colours are final here.  An own drawing: a play mark in a screen, and the
name.
"""
import os
from PIL import Image, ImageChops, ImageDraw, ImageFont, ImageOps

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "deploy", "hmi", "carplay_source.png")
FONTS = ["/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
         "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf",
         "/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf"]
W, H, S = 160, 190, 8
FLOOR = 148                     # the icon stands here, the reflection starts below
GOLD = ((255, 228, 44), (250, 194, 24))
SIDE = ((238, 158, 20), (214, 122, 12))
RIM = ((255, 246, 170), (255, 226, 110))
PANEL = ((122, 84, 12), (62, 40, 4))
SYMBOL = ((255, 244, 196), (253, 214, 84))


def box(*v):
    return [x * S for x in v]


def mask(draw_it):
    m = Image.new("L", (W * S, H * S), 0)
    draw_it(ImageDraw.Draw(m))
    return m


def shift(m, x, y):
    out = Image.new("L", m.size, 0)
    out.paste(m, (x, y))
    return out


def paint(img, m, colours, y0, y1, opacity=255):
    """Fill a mask with a vertical gradient between two heights."""
    ramp = Image.new("RGB", (1, H * S))
    for y in range(H * S):
        t = min(1.0, max(0.0, (y / S - y0) / float(y1 - y0)))
        ramp.putpixel((0, y), tuple(int(a + (b - a) * t + 0.5) for a, b in zip(*colours)))
    layer = ramp.resize(m.size).convert("RGBA")
    layer.putalpha(m.point(lambda v: v * opacity // 255))
    img.alpha_composite(layer)


def solid(img, m, y0, y1, depth):
    """A shape with depth to the right and a lit left/top edge."""
    side = m
    for i in range(1, depth * S + 1):
        side = ImageChops.lighter(side, shift(m, i, -i // 4))
    paint(img, side, SIDE, y0, y1)
    paint(img, m, GOLD, y0, y1)
    paint(img, ImageChops.subtract(m, shift(m, S, S)), RIM, y0, y1, 170)


def main():
    img = Image.new("RGBA", (W * S, H * S), (0, 0, 0, 0))
    screen = mask(lambda d: d.rounded_rectangle(box(27, 32, 127, 107), radius=13 * S, fill=255))
    panel = mask(lambda d: d.rounded_rectangle(box(34, 39, 120, 100), radius=7 * S, fill=255))
    play = mask(lambda d: d.polygon(box(64, 51, 64, 88, 97, 69.5), fill=255))
    solid(img, screen, 32, 107, 6)
    paint(img, panel, PANEL, 39, 100)
    paint(img, play, SYMBOL, 51, 88)
    font = ImageFont.truetype(next(f for f in FONTS if os.path.isfile(f)), 25 * S)
    name = mask(lambda d: d.text((W * S // 2 - S, FLOOR * S), "CarPlay", font=font, fill=255, anchor="mb"))
    solid(img, name, 122, FLOOR, 2)

    img = img.resize((W, H), Image.LANCZOS)
    img.paste((0, 0, 0, 0), (0, FLOOR, W, H))
    glass = ImageOps.flip(img.crop((0, 2 * FLOOR - H, W, FLOOR)))
    fade = Image.new("L", (1, H - FLOOR))
    for y in range(H - FLOOR):
        fade.putpixel((0, y), max(0, int(70 * (1 - y / 42.0))))
    glass.putalpha(ImageChops.multiply(glass.getchannel("A"), fade.resize(glass.size)))
    img.alpha_composite(glass, (0, FLOOR))
    img.save(OUT, optimize=True)


if __name__ == "__main__":
    main()
