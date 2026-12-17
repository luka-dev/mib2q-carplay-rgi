#!/usr/bin/env python3
"""Bake AudiTypeDisplayHigh (vc-fonts) text and a procedural 16x-supersampled fuel-can icon."""

from pathlib import Path

from PIL import Image, ImageDraw, ImageFont


ROOT = Path(__file__).resolve().parents[1]
VC_FONTS = ROOT / "assets/vc-fonts/fonts"
OUTPUT = ROOT / "altscreen_render/vehicle_card_font.h"
# Digits, punctuation, gear letters, labels, and units from vehicle_card.h.
GLYPHS = " ,-./0123456789DGILNOPRTaghiklmp~"
FONT_STYLES = (
    (VC_FONTS / "AudiTypeDisplayHigh-Normal.ttf", 15),
    (VC_FONTS / "AudiTypeDisplayHigh-Bold.ttf", 20),
)
ICON_SIZE = 18


def packed_mask(image):
    pixels = [(value + 8) // 17 for value in image.getdata()]
    if len(pixels) % 2:
        pixels.append(0)
    return [a << 4 | b for a, b in zip(pixels[::2], pixels[1::2])]


def bake_font(font_path, size, masks):
    font = ImageFont.truetype(str(font_path), size)
    glyphs = []
    for char in GLYPHS:
        left, top, right, bottom = font.getbbox(char, anchor="ls")
        width, height = right - left, bottom - top
        mask = Image.new("L", (width, height))
        if width and height:
            ImageDraw.Draw(mask).text((-left, -top), char, font=font, anchor="ls", fill=255)
        glyphs.append((len(masks), width, height, left, top, round(font.getlength(char))))
        masks.extend(packed_mask(mask))
    return glyphs


def bake_icon():
    """Render a 16x-supersampled monochrome jerrycan silhouette (pure Pillow)."""
    s = 16
    w = ICON_SIZE * s  # 288
    img = Image.new("L", (w, w), 0)
    d = ImageDraw.Draw(img)

    # Spout neck + angled cap on top-left shoulder
    d.polygon([(38, 62), (76, 24), (108, 56), (70, 94)], fill=255)
    d.rounded_rectangle([24, 34, 82, 62], radius=10, fill=0)  # trim upper-left corner cleanly
    d.polygon([(34, 58), (64, 28), (82, 46), (52, 76)], fill=255)
    # Angled cap bar across spout
    d.line([(24, 48), (56, 16)], fill=255, width=22)

    # Main jerrycan body: chamfered top-left shoulder + rounded rectangle body
    body_l, body_t, body_r, body_b = 44, 42, 244, 272
    d.rounded_rectangle([body_l, body_t, body_r, body_b], radius=24, fill=255)
    # Cut chamfer at top-left so spout emerges naturally from sloped shoulder
    d.polygon([(body_l - 4, body_t - 4), (118, body_t - 4), (body_l - 4, 114)], fill=0)
    d.polygon([(114, body_t), (body_r - 20, body_t), (body_r, body_t + 20),
               (body_l, 112)], fill=255)
    # Re-add spout neck on top of chamfer
    d.polygon([(46, 70), (72, 44), (96, 68), (70, 94)], fill=255)

    # Top-right recessed handle cutout
    d.rounded_rectangle([126, 68, 214, 96], radius=12, fill=0)

    # Classic jerrycan X-rib cutout in lower body
    cx, cy = 144, 184
    rx, ry = 54, 46
    d.line([(cx - rx, cy - ry), (cx + rx, cy + ry)], fill=0, width=22)
    d.line([(cx + rx, cy - ry), (cx - rx, cy + ry)], fill=0, width=22)

    icon = img.resize((ICON_SIZE, ICON_SIZE), Image.Resampling.LANCZOS)
    return packed_mask(icon)


def emit_bytes(lines, name, values):
    lines.append(f"static const unsigned char {name}[] = {{")
    for start in range(0, len(values), 16):
        lines.append("    " + ", ".join(f"0x{byte:02x}" for byte in values[start:start + 16]) + ",")
    lines.extend(["};", ""])


def bake():
    masks = []
    fonts = [bake_font(font_path, size, masks) for font_path, size in FONT_STYLES]
    assert len(masks) <= 65535
    lines = [
        "/* Generated from AudiTypeDisplayHigh (assets/vc-fonts) by tools/bake_vehicle_card_font.py. */",
        "#ifndef ALTSCREEN_VEHICLE_CARD_FONT_H",
        "#define ALTSCREEN_VEHICLE_CARD_FONT_H",
        "",
        f"#define VEHICLE_FUEL_ICON_SIZE {ICON_SIZE}",
        "enum { VEHICLE_FONT_SMALL, VEHICLE_FONT_VALUE };",
        f'static const char vehicle_font_chars[] = "{GLYPHS}";',
        "static const struct {",
        "    unsigned short offset;",
        "    unsigned char width, height;",
        "    signed char left, top;",
        "    unsigned char advance;",
        "} vehicle_font_glyphs[][sizeof(vehicle_font_chars) - 1] = {",
    ]
    for glyphs in fonts:
        lines.append("    {")
        for char, glyph in zip(GLYPHS, glyphs):
            lines.append("        {" + ", ".join(map(str, glyph)) + f"}}, /* {ascii(char)} */")
        lines.append("    },")
    lines.extend(["};", ""])
    emit_bytes(lines, "vehicle_font_mask", masks)
    emit_bytes(lines, "vehicle_fuel_icon", bake_icon())
    lines.extend(["#endif", ""])
    OUTPUT.write_text("\n".join(lines), encoding="ascii")


if __name__ == "__main__":
    bake()
