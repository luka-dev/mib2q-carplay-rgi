#!/usr/bin/env python3
"""Render a recorded /tmp/carplay_pad_trace.csv into a side-by-side SVG plot:
  Left : Audi B9 45 mm circular touchpad (1024x1024 raw finger points & strokes)
  Right: CarPlay 1024x480 screen (dock, CV magnet targets, cursor path, clicks, 2f touches)

Zero third-party dependencies (standard library only).

Usage:
  python3 tools/plot_pad_trace.py <trace.csv> [out.svg]
  python3 tools/plot_pad_trace.py --self-test
"""
from __future__ import annotations

import math
import sys
import tempfile
from pathlib import Path


def parse_trace(path: Path) -> dict:
    data = {
        "w": 1024,
        "h": 480,
        "pad": 1024,
        "rhd": False,
        "pad_strokes": [],
        "cursor_strokes": [],
        "targets": [],
        "clicks": [],
        "touches": [],
        "knobs": [],
        "popups": [],
        "counts": {"PAD": 0, "CLICK": 0, "TOUCH": 0, "KNOB": 0, "TGT": 0, "HTAP": 0, "POPUP": 0},
    }
    cur_pad = []
    cur_cur = []

    def flush_stroke() -> None:
        nonlocal cur_pad, cur_cur
        if cur_pad:
            data["pad_strokes"].append(cur_pad)
            cur_pad = []
        if cur_cur:
            data["cursor_strokes"].append(cur_cur)
            cur_cur = []

    for raw in path.read_text(encoding="latin-1").splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        c = line.split(",")
        kind = c[0]
        if kind in data["counts"]:
            data["counts"][kind] += 1
        if kind == "INIT" and len(c) >= 6:
            data["w"] = int(c[2])
            data["h"] = int(c[3])
            data["pad"] = int(c[4])
            data["rhd"] = int(c[5]) != 0
        elif kind == "TGT" and len(c) >= 3:
            cnt = int(c[2])
            tgts = []
            for i in range(cnt):
                b = 3 + i * 4
                if b + 3 < len(c):
                    tgts.append((int(c[b]), int(c[b + 1]), int(c[b + 2]), int(c[b + 3])))
            data["targets"] = tgts
        elif kind == "PAD" and len(c) >= 17:
            phase = int(c[2])
            fingers = int(c[4])
            px, py = int(c[5]), int(c[6])
            palm = int(c[9]) != 0
            fg = int(c[11]) != 0
            cx, cy = int(c[12]), int(c[13])
            mw, mh = int(c[14]), int(c[15])
            if phase == 0:
                flush_stroke()
            cur_pad.append((px, py, fingers, phase, palm, fg))
            if fg and not palm and fingers <= 1:
                cur_cur.append((cx, cy, mw, mh, phase))
            if phase == 2:
                flush_stroke()
        elif kind == "CLICK" and len(c) >= 4:
            data["clicks"].append((int(c[2]), int(c[3]), int(c[1])))
        elif kind == "TOUCH" and len(c) >= 8:
            data["touches"].append((int(c[2]), int(c[3]), int(c[4]), int(c[5]), int(c[6]), int(c[7]) != 0))
        elif kind == "KNOB" and len(c) >= 6:
            data["knobs"].append((int(c[2]) != 0, int(c[4]), int(c[5])))
        elif kind == "POPUP" and len(c) >= 3:
            data["popups"].append((int(c[1]), c[2]))
    flush_stroke()
    return data


def render_svg(data: dict) -> str:
    pad_size = 480
    scr_w, scr_h = 1024, 480
    margin = 24
    gap = 36
    total_w = margin * 2 + pad_size + gap + scr_w
    total_h = margin * 2 + scr_h + 64
    sx = margin + pad_size + gap
    sy = margin + 40
    py0 = sy
    px0 = margin
    pad_scale = pad_size / float(max(1, data["pad"]))

    out = [
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{total_w}" height="{total_h}" '
        f'viewBox="0 0 {total_w} {total_h}" style="background:#0f1218;font-family:monospace">',
        f'<text x="{margin}" y="28" fill="#e6edf3" font-size="16" font-weight="bold">'
        f'Audi B9 Touchpad Trace — PAD={data["counts"]["PAD"]} CLICK={data["counts"]["CLICK"]} '
        f'TOUCH={data["counts"]["TOUCH"]} KNOB={data["counts"]["KNOB"]} TGT={data["counts"]["TGT"]} '
        f'POPUP={data["counts"]["POPUP"]}</text>',
        f'<text x="{px0}" y="{py0 - 8}" fill="#8b949e" font-size="12">Raw Touchpad (1024x1024 / 45 mm circle)</text>',
        f'<text x="{sx}" y="{sy - 8}" fill="#8b949e" font-size="12">CarPlay Screen (1024x480) + CV Magnet + Clicks</text>',
        # Touchpad frame & 45mm circle
        f'<rect x="{px0}" y="{py0}" width="{pad_size}" height="{pad_size}" rx="12" fill="#161b22" stroke="#30363d"/>',
        f'<circle cx="{px0 + pad_size/2:.1f}" cy="{py0 + pad_size/2:.1f}" r="{pad_size*0.47:.1f}" '
        f'fill="none" stroke="#30363d" stroke-dasharray="4 4"/>',
        f'<line x1="{px0}" y1="{py0 + pad_size/2:.1f}" x2="{px0 + pad_size}" y2="{py0 + pad_size/2:.1f}" stroke="#21262d"/>',
        f'<line x1="{px0 + pad_size/2:.1f}" y1="{py0}" x2="{px0 + pad_size/2:.1f}" y2="{py0 + pad_size}" stroke="#21262d"/>',
        # CarPlay screen frame + Dock bar
        f'<rect x="{sx}" y="{sy}" width="{scr_w}" height="{scr_h}" rx="8" fill="#161b22" stroke="#30363d"/>',
    ]

    dock_x = sx + (scr_w - 88 if data["rhd"] else 0)
    out.append(f'<rect x="{dock_x}" y="{sy}" width="88" height="{scr_h}" fill="#1f2937" opacity="0.5"/>')

    # Latest CV magnet target boxes
    for cx, cy, hw, hh in data["targets"]:
        out.append(
            f'<rect x="{sx + cx - hw}" y="{sy + cy - hh}" width="{hw * 2}" height="{hh * 2}" '
            f'rx="8" fill="#238636" fill-opacity="0.16" stroke="#3fb950" stroke-width="1.2"/>'
        )

    # Raw touchpad strokes
    for stroke in data["pad_strokes"]:
        if not stroke:
            continue
        is_2f = any(p[2] >= 2 for p in stroke)
        is_palm = all(p[4] for p in stroke)
        color = "#8b949e" if is_palm else ("#f0883e" if is_2f else "#58a6ff")
        pts = " ".join(f"{px0 + p[0] * pad_scale:.1f},{py0 + p[1] * pad_scale:.1f}" for p in stroke)
        out.append(f'<polyline points="{pts}" fill="none" stroke="{color}" stroke-width="2" opacity="0.85"/>')
        p0, p1 = stroke[0], stroke[-1]
        out.append(f'<circle cx="{px0 + p0[0] * pad_scale:.1f}" cy="{py0 + p0[1] * pad_scale:.1f}" r="4" fill="#3fb950"/>')
        out.append(f'<circle cx="{px0 + p1[0] * pad_scale:.1f}" cy="{py0 + p1[1] * pad_scale:.1f}" r="4" fill="#f85149"/>')

    # Cursor strokes on CarPlay screen
    for stroke in data["cursor_strokes"]:
        if not stroke:
            continue
        pts = " ".join(f"{sx + p[0]},{sy + p[1]}" for p in stroke)
        out.append(f'<polyline points="{pts}" fill="none" stroke="#79c0ff" stroke-width="2" opacity="0.85"/>')
        for cx, cy, mw, mh, _ in stroke:
            if mw > 0 and mh > 0:
                out.append(f'<circle cx="{sx + cx}" cy="{sy + cy}" r="2.2" fill="#3fb950" opacity="0.6"/>')

    # 2-finger emitted touches
    touch_pts = [(sx + t[1], sy + t[2]) for t in data["touches"] if t[0] > 0]
    if len(touch_pts) >= 2:
        pts = " ".join(f"{x},{y}" for x, y in touch_pts)
        out.append(f'<polyline points="{pts}" fill="none" stroke="#f0883e" stroke-width="2" stroke-dasharray="5 3"/>')

    # Emitted clicks & knob-press targets (red crosshair)
    markers = [(x, y, f"#{idx + 1}") for idx, (x, y, _t) in enumerate(data["clicks"])]
    knob_idx = 0
    for pressed, x, y in data["knobs"]:
        if pressed:
            knob_idx += 1
            markers.append((x, y, f"K{knob_idx}"))
    for x, y, label in markers:
        cx, cy = sx + x, sy + y
        out.append(f'<circle cx="{cx}" cy="{cy}" r="8" fill="none" stroke="#ff7b72" stroke-width="2"/>')
        out.append(f'<line x1="{cx - 11}" y1="{cy}" x2="{cx + 11}" y2="{cy}" stroke="#ff7b72" stroke-width="1.5"/>')
        out.append(f'<line x1="{cx}" y1="{cy - 11}" x2="{cx}" y2="{cy + 11}" stroke="#ff7b72" stroke-width="1.5"/>')
        out.append(f'<text x="{cx + 10}" y="{cy - 8}" fill="#ff7b72" font-size="11">{label} ({x},{y})</text>')

    out.append(
        f'<text x="{margin}" y="{total_h - 10}" fill="#8b949e" font-size="11">'
        f'Legend: blue=1f stroke, orange=2f stroke, green dot=press, red dot=release, green box=CV magnet, red target=CLICK</text>'
    )
    out.append("</svg>\n")
    return "\n".join(out)


def self_test() -> None:
    sample = "\n".join([
        "# v1 pad_trace",
        "INIT,1000,1024,480,1024,0,1,1",
        "TGT,1010,1,600,240,44,44",
        "PAD,1020,0,1,1,512,512,0,0,0,0,1,512,240,0,0,1",
        "PAD,1040,1,2,1,680,512,0,0,0,0,1,596,240,88,88,1",
        "CLICK,1060,600,240",
        "PAD,1080,2,3,0,680,512,0,0,0,0,1,600,240,88,88,1",
    ]) + "\n"
    with tempfile.TemporaryDirectory() as td:
        p = Path(td) / "trace.csv"
        p.write_text(sample, encoding="utf-8")
        data = parse_trace(p)
        svg = render_svg(data)
        assert data["counts"]["PAD"] == 3 and data["counts"]["CLICK"] == 1
        assert "<svg " in svg and "#1 (600,240)" in svg and "rx=\"8\"" in svg
    print("plot_pad_trace self-test: PASS")


def main() -> None:
    if len(sys.argv) < 2 or sys.argv[1] == "--self-test":
        self_test()
        return
    src = Path(sys.argv[1])
    dst = Path(sys.argv[2]) if len(sys.argv) >= 3 else src.with_suffix(".svg")
    data = parse_trace(src)
    dst.write_text(render_svg(data), encoding="utf-8")
    print(f"Wrote {dst} ({len(data['pad_strokes'])} strokes, {len(data['clicks'])} clicks)")


if __name__ == "__main__":
    main()
