#!/usr/bin/env python3
"""Compare fine detail in registered, same-scale map frames. Requires Pillow.

Supply lossless captures from the same screen, scene, layout and zoom. Exclude
moving markers and UI with --roi LEFT TOP RIGHT BOTTOM. Confirm with --same-view.
The candidate/reference ratio compares adjacent-pixel luminance differences,
normalised by the contrast within each crop. Smaller means less fine detail.
Compression noise, sharpening, text and overlays can affect it. This is not a
blur diagnosis, a pacing measurement, or an estimate of on-panel sharpness.
"""
import argparse
import json
import math

from PIL import Image, ImageChops, ImageStat


def detail(image):
    contrast = ImageStat.Stat(image).stddev[0]
    if contrast < 4:
        raise ValueError("too little contrast for comparison")
    width, height = image.size
    dx = ImageChops.difference(image.crop((1, 0, width, height)), image.crop((0, 0, width - 1, height)))
    dy = ImageChops.difference(image.crop((0, 1, width, height)), image.crop((0, 0, width, height - 1)))
    return math.hypot(ImageStat.Stat(dx).rms[0], ImageStat.Stat(dy).rms[0]) / contrast


def compare(reference, candidate, roi=None):
    if reference.size != candidate.size:
        raise ValueError("dimensions differ; do not resize one frame to match the other")
    w, h = reference.size
    x, y, right, bottom = roi or (0, 0, w, h)
    if not (0 <= x < right <= w and 0 <= y < bottom <= h and right - x >= 32 and bottom - y >= 32):
        raise ValueError("the common ROI must be inside both frames and at least 32x32")
    box = (x, y, right, bottom)
    a, b = [image.crop(box).convert("L") for image in (reference, candidate)]
    scores = [detail(image) for image in (a, b)]
    # Coarse luminance agreement rejects gross scene/scale changes. It cannot
    # establish registration by itself, so the caller still confirms the view.
    size = (max(8, a.width // 12), max(8, a.height // 12))
    left, right = [image.resize(size, Image.Resampling.BOX) for image in (a, b)]
    mismatch = ImageStat.Stat(ImageChops.difference(left, right)).rms[0]
    if mismatch > 10:
        raise ValueError(f"coarse view mismatch (RMS {mismatch:.2f} > 10/255)")
    return {"roi": box, "coarse_rms": mismatch, "reference_detail": scores[0],
            "candidate_detail": scores[1], "ratio": scores[1] / scores[0]}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("reference")
    parser.add_argument("candidate")
    parser.add_argument("--same-view", action="store_true", help="confirm aligned scene, layout and scale")
    parser.add_argument("--roi", nargs=4, type=int, metavar=("LEFT", "TOP", "RIGHT", "BOTTOM"))
    args = parser.parse_args()
    if not args.same_view:
        parser.error("detail unknown: verify alignment, layout and scale before using --same-view")
    try:
        with Image.open(args.reference) as a, Image.open(args.candidate) as b:
            print(json.dumps(compare(a, b, args.roi), indent=2))
    except (OSError, ValueError, Image.DecompressionBombError) as error:
        parser.error(f"detail unknown: {error}")


if __name__ == "__main__":
    main()
