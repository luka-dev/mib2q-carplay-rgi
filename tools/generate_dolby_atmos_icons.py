#!/usr/bin/env python3
"""
Generate Audi EVO High monochrome white-on-transparent Dolby Double-D PNG icon
bundled into carplay_hook.jar at java_resources/com/luka/carplay/tone/dolby_atmos.png.

Pure mathematical geometry (16x supersampled Lanczos downscale, no external font
dependencies) with pure white RGB=(255,255,255) and anti-aliased alpha so Audi's
Kanzi IconRendererHigh can tint/dim cleanly via setModulateColor().

Output:
  java_resources/com/luka/carplay/tone/dolby_atmos.png (30x22, optical 26x18 mark)
"""
import os
from PIL import Image, ImageChops, ImageDraw

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT_PATH = os.path.join(
    REPO_ROOT, "java_resources", "com", "luka", "carplay", "tone", "dolby_atmos.png"
)


def render_double_d_icon(target_w=30, target_h=22, mark_h_1x=18):
    """
    Render crisp 16x-supersampled pure-white RGBA Dolby Double-D mark centered
    inside target_w x target_h with 2px transparent padding on every edge.
    """
    s = 16
    W = target_w * s
    H = target_h * s
    h = mark_h_1x * s
    r = h / 2.0
    stem = round(h * 0.16)
    gap = round(h * 0.14)
    half_w = round(stem + r)
    total_w = half_w * 2 + gap

    x0 = (W - total_w) // 2
    y0 = (H - h) // 2

    # Left solid D: vertical stem on left + tangent semicircle bulging right
    l_img = Image.new("L", (W, H), 0)
    ld = ImageDraw.Draw(l_img)
    ld.ellipse([x0 + stem - r, y0, x0 + stem + r, y0 + h], fill=255)
    ld.rectangle([0, 0, x0 + stem, H], fill=0)
    ld.rectangle([x0, y0, x0 + stem, y0 + h], fill=255)

    # Right mirrored D: tangent semicircle bulging left + vertical stem on right
    r_img = Image.new("L", (W, H), 0)
    rd = ImageDraw.Draw(r_img)
    rx = x0 + total_w
    rd.ellipse([rx - stem - r, y0, rx - stem + r, y0 + h], fill=255)
    rd.rectangle([rx - stem, 0, W, H], fill=0)
    rd.rectangle([rx - stem, y0, rx, y0 + h], fill=255)

    mask = ImageChops.lighter(l_img, r_img)
    alpha = mask.resize((target_w, target_h), Image.Resampling.LANCZOS)
    out = Image.new("RGBA", (target_w, target_h), (255, 255, 255, 255))
    out.putalpha(alpha)
    return out


def main():
    os.makedirs(os.path.dirname(OUT_PATH), exist_ok=True)
    icon = render_double_d_icon(30, 22, 18)
    icon.save(OUT_PATH, format="PNG", optimize=True)
    a = icon.split()[3]
    top_max = max(a.getpixel((x, 0)) for x in range(icon.width))
    bot_max = max(a.getpixel((x, icon.height - 1)) for x in range(icon.width))
    left_max = max(a.getpixel((0, y)) for y in range(icon.height))
    right_max = max(a.getpixel((icon.width - 1, y)) for y in range(icon.height))
    print(
        f"Wrote {OUT_PATH}: {icon.size} ({os.path.getsize(OUT_PATH)} bytes) "
        f"edge_alpha=(T:{top_max}, B:{bot_max}, L:{left_max}, R:{right_max})"
    )


if __name__ == "__main__":
    main()
