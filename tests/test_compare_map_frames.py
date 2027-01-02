"""Reproducible same-view controls for the optional Pillow-based comparison."""
from pathlib import Path
import sys
import tempfile
import unittest

from PIL import Image, ImageChops, ImageDraw, ImageFilter

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from compare_map_frames import compare


def grid(size=(384, 192)):
    image = Image.new("L", size, 228)
    draw = ImageDraw.Draw(image)
    for x in range(10, size[0], 24):
        draw.line((x, 0, x + 7, size[1]), fill=78, width=3)
    for y in range(8, size[1], 28):
        draw.line((0, y, size[0], y - 10), fill=130, width=3)
    draw.line((0, 0, *size), fill=5, width=7)
    return image


class CompareFrames(unittest.TestCase):
    def setUp(self):
        self.ref = grid()
        self.candidate = self.ref.filter(ImageFilter.GaussianBlur(1.5))

    def test_comparison(self):
        same = compare(self.ref, self.ref)
        self.assertAlmostEqual(same["ratio"], 1)
        blurred = compare(self.ref, self.candidate)
        self.assertLess(blurred["ratio"], 0.75)
        self.assertAlmostEqual(compare(self.candidate, self.ref)["ratio"] * blurred["ratio"], 1)

    def test_crop_before_measurement(self):
        img = self.ref.copy()
        img.paste(0, (0, 0, 64, 192))
        self.assertEqual(compare(self.ref, img, (80, 8, 320, 180))["ratio"], 1)

    def test_unrelated_or_unusable(self):
        for other in (Image.new("L", self.ref.size), ImageChops.offset(self.ref, 15, 2),
                      self.ref.resize((192, 96)), self.ref.crop((25, 25, 300, 180)).resize(self.ref.size)):
            with self.assertRaises(ValueError):
                compare(self.ref, other)
        for roi in ((-1, 0, 200, 190), (0, 0, 5, 5), (0, 0, 385, 192)):
            with self.assertRaises(ValueError):
                compare(self.ref, self.ref, roi)

    def test_cli_no_guess(self):
        import subprocess
        command = [sys.executable, str(Path(__file__).resolve().parents[1] / "tools/compare_map_frames.py")]
        with tempfile.TemporaryDirectory() as td:
            a = Path(td) / "reference.png"
            b = Path(td) / "candidate.png"
            self.ref.save(a)
            for args in ([a, b, "--same-view"], [a, a]):
                result = subprocess.run(command + args, capture_output=True, text=True)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("unknown", result.stderr)
            self.candidate.save(b)
            result = subprocess.run(command + [a, b, "--same-view"], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("ratio", result.stdout)


if __name__ == "__main__":
    unittest.main()
