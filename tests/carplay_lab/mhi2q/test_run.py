import tempfile
import unittest
from pathlib import Path
from zipfile import ZipFile

from . import run


class InstallerTest(unittest.TestCase):
    def test_uninstall_copy_cannot_replace_live_hook(self):
        with tempfile.TemporaryDirectory() as tmp:
            archive = Path(tmp) / "install.zip"
            with ZipFile(archive, "w") as z:
                z.writestr(run.PREFIX + run.PAYLOAD["carplay_hook.jar"], b"jar")
                z.writestr("un" + run.LEGACY_PREFIX + run.PAYLOAD["libcarplay_hook.so"], b"other")
            with self.assertRaisesRegex(ValueError, "libcarplay_hook"):
                run.payload(archive, Path(tmp) / "patch.tar")

    def test_accepts_flat_and_legacy_installer_prefixes(self):
        for prefix in (run.PREFIX, run.LEGACY_PREFIX):
            with tempfile.TemporaryDirectory() as tmp:
                archive = Path(tmp) / "install.zip"
                with ZipFile(archive, "w") as z:
                    z.writestr(prefix + run.PAYLOAD["carplay_hook.jar"], b"jar")
                    z.writestr(prefix + run.PAYLOAD["libcarplay_hook.so"], b"hook")
                hashes = run.payload(archive, Path(tmp) / "patch.tar")
                self.assertEqual(set(hashes), set(run.PAYLOAD))

    def test_loading_background_and_red_status_are_insufficient(self):
        pixels = bytearray(bytes(range(32, 80)) * (1024 * 480 * 3 // 48))
        pixels[:600] = b"\xff\x00\x00" * 200
        self.assertFalse(run.has_menu_labels(pixels))
        for top in (40, 125, 215):
            for y in range(top, top + 12):
                offset = (y * 1024 + 450) * 3
                pixels[offset:offset + 60] = b"\xff" * 60
        self.assertTrue(run.has_menu_labels(pixels))
