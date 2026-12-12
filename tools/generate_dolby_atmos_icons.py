#!/usr/bin/env python3
"""
Generate Audi EVO High monochrome white-on-transparent audio format badge PNGs
staged to /mnt/app/eso/hmi/lsd/images/ via deploy/hmi/.

All icons are 16x-supersampled Lanczos-downscaled pure-white RGB=(255,255,255)
with anti-aliased alpha and 2px transparent margin on every edge so Audi's Kanzi
IconRendererHigh can tint/dim cleanly via setModulateColor() with zero edge bleed.

Outputs:
  deploy/hmi/carplay_dolby_atmos.png (30x22, optical 26x18 Dolby Double-D mark)
  deploy/hmi/carplay_badge_20.png    (38x22, optical 34x18 Audi-style 2.0 badge)
  deploy/hmi/carplay_badge_51.png    (38x22, optical 34x18 Audi-style 5.1 badge)
"""
import os
from PIL import Image, ImageChops, ImageDraw, ImageFont

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HMI_DIR = os.path.join(REPO_ROOT, "deploy", "hmi")
OUT_DOLBY = os.path.join(HMI_DIR, "carplay_dolby_atmos.png")
OUT_20 = os.path.join(HMI_DIR, "carplay_badge_20.png")
OUT_51 = os.path.join(HMI_DIR, "carplay_badge_51.png")

FONT_CANDIDATES = [
    os.environ.get("CARPLAY_BADGE_FONT", ""),
    "/mnt/shared/AUDI_2/Tools/kzb-repalyer/runtime/fonts/AudiTypeDisplayHigh-Bold_7.ttf",
    "/mnt/shared/AUDI_2/Refferences/performance_app/Payload/PerformanceApp.app/AudiType-Bold_4.03.ttf",
    "/usr/share/fonts/liberation/LiberationSans-Bold.ttf",
    "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf",
    "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
]


def find_badge_font():
    for path in FONT_CANDIDATES:
        if path and os.path.isfile(path):
            return path
    raise FileNotFoundError("No bold sans-serif TTF font found for format badges")


def _zero_outer_ring_ringing(alpha_img):
    """Clear tiny Lanczos negative-lobe ringing (<=6) on the 1px outer border."""
    px = alpha_img.load()
    w, h = alpha_img.size
    for x in range(w):
        if px[x, 0] <= 6:
            px[x, 0] = 0
        if px[x, h - 1] <= 6:
            px[x, h - 1] = 0
    for y in range(h):
        if px[0, y] <= 6:
            px[0, y] = 0
        if px[w - 1, y] <= 6:
            px[w - 1, y] = 0
    return alpha_img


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


def render_format_pill_badge(
    text,
    font_path,
    target_w=38,
    target_h=22,
    opt_h_1x=18,
    pad_x_1x=2.0,
    font_pt_1x=13.0,
    radius_1x=3.5,
    stroke_1x=1.35,
    sheen_top=46,
    sheen_bot=14,
    border_alpha=235,
):
    """
    Render a crisp 16x-supersampled monochrome Audi-style frosted rounded pill badge
    matching Audi's native [FM] badge and Dolby Double-D's 18px optical height.
    """
    s = 16
    W = target_w * s
    H = target_h * s
    pad_y_1x = (target_h - opt_h_1x) / 2.0
    x0 = round(pad_x_1x * s)
    y0 = round(pad_y_1x * s)
    x1 = W - x0 - 1
    y1 = H - y0 - 1
    box = [x0, y0, x1, y1]
    r = round(radius_1x * s)
    sw = max(1, round(stroke_1x * s))

    font = ImageFont.truetype(font_path, round(font_pt_1x * s))
    tmp = Image.new("L", (W * 2, H * 2), 0)
    ImageDraw.Draw(tmp).text((W // 2, H // 2), text, fill=255, font=font)
    tb = tmp.getbbox()
    tw, th = tb[2] - tb[0], tb[3] - tb[1]
    text_crop = tmp.crop(tb)

    text_layer = Image.new("L", (W, H), 0)
    tx = (W - tw) // 2
    ty = (H - th) // 2
    text_layer.paste(text_crop, (tx, ty))

    # Subtle vertical frosted sheen inside the pill (matches Audi's native [FM] badge)
    inner_mask = Image.new("L", (W, H), 0)
    ImageDraw.Draw(inner_mask).rounded_rectangle(box, radius=r, fill=255)
    grad = Image.new("L", (1, H), 0)
    span = max(1, y1 - y0)
    for y in range(H):
        t = max(0.0, min(1.0, (y - y0) / float(span)))
        grad.putpixel((0, y), round(sheen_top * (1.0 - t) + sheen_bot * t))
    grad = grad.resize((W, H), Image.Resampling.NEAREST)
    sheen = ImageChops.multiply(inner_mask, grad)

    border = Image.new("L", (W, H), 0)
    ImageDraw.Draw(border).rounded_rectangle(box, radius=r, outline=border_alpha, width=sw)

    alpha_hi = ImageChops.lighter(sheen, border)
    alpha_hi = ImageChops.lighter(alpha_hi, text_layer)
    alpha = _zero_outer_ring_ringing(alpha_hi.resize((target_w, target_h), Image.Resampling.LANCZOS))
    out = Image.new("RGBA", (target_w, target_h), (255, 255, 255, 255))
    out.putalpha(alpha)
    return out


def _save_and_report(icon, out_path):
    os.makedirs(os.path.dirname(out_path), exist_ok=True)
    icon.save(out_path, format="PNG", optimize=True)
    a = icon.split()[3]
    top_max = max(a.getpixel((x, 0)) for x in range(icon.width))
    bot_max = max(a.getpixel((x, icon.height - 1)) for x in range(icon.width))
    left_max = max(a.getpixel((0, y)) for y in range(icon.height))
    right_max = max(a.getpixel((icon.width - 1, y)) for y in range(icon.height))
    print(
        f"Wrote {out_path}: {icon.size} ({os.path.getsize(out_path)} bytes) "
        f"edge_alpha=(T:{top_max}, B:{bot_max}, L:{left_max}, R:{right_max})"
    )


def main():
    font_path = find_badge_font()
    print(f"Using badge font: {font_path}")
    _save_and_report(render_double_d_icon(30, 22, 18), OUT_DOLBY)
    _save_and_report(render_format_pill_badge("2.0", font_path), OUT_20)
    _save_and_report(render_format_pill_badge("5.1", font_path), OUT_51)


if __name__ == "__main__":
    main()
