import json
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest import mock
from zipfile import ZipFile

from . import fixture, profiles


def firmware(root, jxe_size):
    """A directory tree shaped like an extracted firmware, with placeholder bytes."""
    images, extracted = root / "images", root / "firmware"
    images.mkdir()
    for name in profiles.IMAGES:
        (images / name).write_bytes(name.encode() * 512)
    for name in profiles.LIBRARIES:
        (extracted / name).parent.mkdir(parents=True, exist_ok=True)
        (extracted / name).write_bytes(name.encode())
    jxe = extracted / profiles.LSD_JXE
    jxe.parent.mkdir(parents=True)
    with jxe.open("wb") as stream:
        stream.truncate(jxe_size)
    return images, extracted


class ProfileTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.data = self.root / "data"

    def test_every_profile_names_a_train_the_installer_accepts(self):
        installer = (profiles.HERE.parents[2] / "install_MoreIncredibleBash/mod/custom.sh").read_text()
        accepted = installer.split("train_verified() {", 1)[1].split("}", 1)[0]
        for name in profiles.names():
            train = json.loads((profiles.PROFILES / f"{name}.json").read_text())["train"]
            self.assertIn(train, accepted, name)

    def test_unpinned_firmware_is_refused_until_recorded(self):
        with self.assertRaisesRegex(ValueError, "lab.sh pin --profile mu1329-p5092"):
            profiles.load("mu1329-p5092", self.data)
        images, extracted = firmware(self.root, 60608471)
        profiles.pin("mu1329-p5092", images, extracted, self.data)
        profile = profiles.load("mu1329-p5092", self.data)
        self.assertEqual((profile.train, profile.pins_source), ("MHI2Q_ER_AUG22_P5092", "local"))
        self.assertEqual(profile.pins["app.img"], profiles.digest(images / "app.img"))
        with self.assertRaisesRegex(ValueError, "No pins"):
            profiles.load("mu1329-p5152", self.data)

    def test_pin_refuses_another_train_and_changed_files(self):
        images, extracted = firmware(self.root, 60604861)       # the US P5087 archive size
        with self.assertRaisesRegex(ValueError, "expected 60608471"):
            profiles.pin("mu1329-p5092", images, extracted, self.data)
        with self.assertRaisesRegex(ValueError, "already pinned"):
            profiles.pin("mu1316", images, extracted, self.data)
        profiles.pin("mu1329-p5152", images, extracted, self.data)
        (images / "app.img").write_bytes(b"other")
        with self.assertRaisesRegex(ValueError, "different files"):
            profiles.pin("mu1329-p5152", images, extracted, self.data)

    def test_mu1316_mount_script_is_unchanged(self):
        text = (profiles.HERE / "mount.boot").read_text()
        sizes = {"app.img": 1019215872, "hmi.img": 72163328, "system.img": 8388608}
        self.assertEqual(profiles.mount_script(text, sizes), text)

    def test_mount_script_uses_the_real_sizes_and_enforces_the_windows(self):
        text = (profiles.HERE / "mount.boot").read_text()
        sizes = {"app.img": 1 << 30, "hmi.img": 4096, "system.img": 16 << 20}
        out = profiles.mount_script(text, sizes)
        self.assertIn("shmphys 0x80000000 1073741824 /app.img &", out)
        self.assertIn("shmphys2 0xc0000000 4096 /hmi.img &", out)
        self.assertIn("shmphys3 0xd0000000 16777216 /system.img &", out)
        with self.assertRaisesRegex(ValueError, "app.img is 1073741825 bytes"):
            profiles.mount_script(text, sizes | {"app.img": (1 << 30) + 1})

    def test_kit_is_tied_to_its_profile_and_recipe(self):
        kit = self.root / "kit"
        kit.mkdir()
        profile = profiles.load("mu1316")
        for name in (*profiles.IMAGES, "fast.ifs", "menu.ifs"):
            (kit / name).write_bytes(name.encode())
        files = {p.name: profiles.digest(p) for p in kit.iterdir()}
        manifest = {"schema": 2, "profile": "mu1316", "train": profile.train,
                    "recipe": fixture.recipe_hash(profile), "files": files}
        (kit / "manifest.json").write_text(json.dumps(manifest))
        with self.assertRaisesRegex(ValueError, "SHA-256 mismatch"):     # placeholder, not the pinned firmware
            fixture.validate(kit)
        with self.assertRaisesRegex(ValueError, "prepared for mu1316"):
            fixture.validate(kit, "mu1329-p5092")
        with mock.patch.object(profiles, "load", return_value=profiles.Profile(
                "mu1316", "MU1316", profile.train, None, {}, "local")):
            with self.assertRaisesRegex(ValueError, "recipe changed"):
                fixture.validate(kit)

    def test_prepare_builds_an_er_kit_from_locally_pinned_files(self):
        """Everything prepare does except the QNX tools themselves (dumpifs, mkifs, javac)."""
        images, extracted = firmware(self.root, 60608471)
        profiles.pin("mu1329-p5092", images, extracted, self.data)
        build = "[virtual=armle-v7/raw] .bootstrap = {\n}\n[+script] .script = {\nold script\n}\n/proc/boot/pidin=/donor/pidin\n"
        members = {"guest/startup-virt": b"startup", "guest/libstartup.a": b"lib",
                   "boot.build": build.encode(), "boot.ifs": b"....pidin-bytes"}
        bsp = self.root / "bsp.zip"
        with ZipFile(bsp, "w") as z:
            for name, data in members.items():
                z.writestr("mhi2q-qemu/out/" + name, data)
        pins = {Path(name).name: profiles.hashlib.sha256(data).hexdigest() for name, data in members.items()}
        scripts = {}

        def docker(work, image, command):
            if command.startswith("dumpifs"):
                (work / "offsets").write_text("  4  b proc/boot/pidin\n")
            else:
                for mode in ("fast", "menu"):
                    scripts[mode] = (work / f"{mode}.build").read_text()
                    (work / f"{mode}.ifs").write_bytes(mode.encode())
                self.assertEqual((work / "files/proc/boot/pidin").read_bytes(), b"pidin-bytes")

        kit = self.root / "kit"
        argv = ["fixture", "--profile", "mu1329-p5092", "--bsp", str(bsp), "--images", str(images),
                "--firmware", str(extracted), "--jdk", str(self.root), "--kit", str(kit)]
        load = profiles.load
        with mock.patch.object(fixture, "docker", docker), mock.patch.object(subprocess, "run"), \
                mock.patch.object(profiles, "bsp_pins", return_value=pins), \
                mock.patch.object(profiles, "load", lambda name: load(name, self.data)), \
                mock.patch("sys.argv", argv), mock.patch("builtins.print"):
            fixture.main()
            self.assertEqual(fixture.validate(kit, "mu1329-p5092").train, "MHI2Q_ER_AUG22_P5092")
        size = (images / "app.img").stat().st_size
        for mode in ("fast", "menu"):
            self.assertIn(f"shmphys 0x80000000 {size} /app.img &", scripts[mode])
            self.assertIn(f"/lab/probe.sh {mode}", scripts[mode])
            self.assertNotIn("old script", scripts[mode])


if __name__ == "__main__":
    unittest.main()
