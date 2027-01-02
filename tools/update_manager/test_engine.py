"""Local executor checks. No system targets, head unit, network, or installer."""
from dataclasses import replace
import io
import os
from pathlib import Path
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import zipfile

import demo_package as package
import engine
from engine import Engine, UpdateError, LIVE, SLOTS, STAGED


def safe():
    return True


class PowerCut(BaseException):
    """Stop without running transaction error handlers."""


class ExecutorTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.directory = Path(temporary.name)
        self.root = self.directory / "state"
        self.path = self.directory / "sample"
        self.e = Engine(self.root)
        self.sample = self.e.sample()
        self.path.write_bytes(self.sample)
        self.live = self.root / LIVE

    def snapshot(self):
        return {p.name: p.read_bytes() for p in self.root.iterdir()}

    def install(self):
        self.path.write_bytes(self.e.sample())
        plan = self.e.verify(self.path)
        self.e.install(self.path, plan, safe)

    def test_signed_transitions_and_explicit_boot(self):
        self.assertEqual(self.e.status, "idle")
        settings = self.root / "settings"
        settings.write_bytes(b"untouched")
        for version in ("demo-2", "demo-3"):
            before = self.snapshot()
            self.path.write_bytes(self.e.sample())
            plan = self.e.verify(self.path)
            self.assertEqual(before, self.snapshot())
            self.assertEqual(plan.target, version)
            self.e.install(self.path, plan, safe)
            self.path.unlink()
            self.e = Engine(self.root)
            self.assertEqual(self.e.status, "reboot")
            self.assertEqual(self.e.version, version)
            self.assertFalse(self.e.can_rollback)
            with self.assertRaises(UpdateError):
                self.e.verify(self.path)
            self.e.boot()
            self.assertEqual(self.e.status, "complete")
            self.assertEqual(self.e.version, version)
            self.assertTrue(self.e.can_rollback)
            self.assertEqual(settings.read_bytes(), b"untouched")
            self.assertEqual(len([s for s in self.snapshot() if s.startswith("rollback-")]), 1)
            with self.assertRaises(UpdateError):
                self.e.boot()
        with self.assertRaisesRegex(UpdateError, "No newer"):
            self.e.sample()
        self.e.rollback(safe)
        self.assertEqual(self.e.status, "reboot")
        self.e.boot()
        self.assertEqual(self.e.version, "demo-2")
        self.assertFalse(self.e.can_rollback)
        self.assertEqual(set(self.snapshot()), {*SLOTS, LIVE, "settings"})

    def test_anonymous_snapshot_only(self):
        with self.path.open("rb") as named, self.assertRaises(UpdateError):
            self.e.verify(named.fileno())
        with tempfile.TemporaryFile(dir=self.directory) as copy:
            copy.write(self.sample)
            copy.flush()
            plan = self.e.verify(copy.fileno())
        with tempfile.TemporaryFile(dir=self.directory) as copy:
            copy.write(self.sample)
            copy.flush()
            self.e.install(copy.fileno(), plan, safe)
            self.assertFalse(copy.closed)
        self.assertEqual(self.e.status, "reboot")

    def test_archive_shape_and_limits(self):
        entries = package._entries(io.BytesIO(self.sample))
        malformed = [b"", b"invalid", self.sample[1:], self.sample[:-1],
                     self.sample + b"extra", b"a" * (package.MAX_PACKAGE + 1),
                     self.sample.replace(b"mod/", b"MOD/", 1),
                     package.archive({**entries, "../extra": b"x"}),
                     package.archive({**entries, package.BANNER.upper(): b"x"}),
                     package.archive({**entries, package.BANNER: b"x" * 257})]
        for mode in ("symlink", "compressed"):
            buf = io.BytesIO()
            with zipfile.ZipFile(buf, "w") as archive:
                for name, body in entries.items():
                    info = zipfile.ZipInfo(name)
                    if mode == "symlink":
                        info.external_attr = 0o120777 << 16
                    else:
                        info.compress_type = zipfile.ZIP_DEFLATED
                    archive.writestr(info, body)
            malformed.append(buf.getvalue())
        before = self.snapshot()
        for index, value in enumerate(malformed):
            with self.subTest(case=index), self.assertRaises(UpdateError):
                self.path.write_bytes(value)
                self.e.verify(self.path)
        self.assertEqual(self.snapshot(), before)
        self.assertFalse((self.directory / "extra").exists())

    def test_signature_profile_and_equal_size_resource(self):
        entries = package._entries(io.BytesIO(self.sample))
        for key, reason in [(package.SIGNATURE, "Signature"), (package.MANIFEST, "Signature"),
                            (package.BANNER, "Resource")]:
            with self.subTest(entry=key), self.assertRaisesRegex(UpdateError, reason):
                bad = b"!" + entries[key][1:]
                self.path.write_bytes(package.archive({**entries, key: bad}))
                self.e.verify(self.path)
        self.path.write_bytes(self.sample)
        with patch.object(package, "PROFILE", "other"), self.assertRaisesRegex(UpdateError, "profile"):
            self.e.verify(self.path)
        with patch.object(package, "OPENSSL", ()), self.assertRaisesRegex(UpdateError, "OpenSSL"):
            self.e.verify(self.path)
        self.path.write_bytes(package.sample("demo-2"))
        with self.assertRaisesRegex(UpdateError, "build"):
            self.e.verify(self.path)

    def test_no_named_aliases_or_devices(self):
        other = self.directory / "other"
        other.symlink_to(self.path)
        with self.assertRaises(UpdateError):
            self.e.verify(other)
        other.unlink()
        os.mkfifo(other)
        with self.assertRaises(UpdateError):
            self.e.verify(other)
        other.unlink()
        os.link(self.path, other)
        with self.assertRaises(UpdateError):
            self.e.verify(other)

    def test_consent_consumed_and_package_rechecked(self):
        stale = self.e.verify(self.path)
        current = self.e.verify(self.path)
        for plan in (stale, current, None):
            with self.assertRaises(UpdateError):
                self.e.install(self.path, plan, safe)
        plan = self.e.verify(self.path)
        with self.assertRaises(UpdateError):
            self.e.install(self.path, replace(plan), safe)
        plan = self.e.verify(self.path)
        self.path.write_bytes(package.sample("demo-2"))
        with self.assertRaises(UpdateError):
            self.e.install(self.path, plan, safe)
        self.path.write_bytes(self.sample)
        with self.assertRaises(UpdateError):
            self.e.install(self.path, plan, safe)
        self.install()
        self.e.boot()
        with self.assertRaises(UpdateError):
            self.e.verify(self.path)

    def test_space_rechecked_and_io_failure(self):
        full = SimpleNamespace(f_frsize=4096, f_bavail=0)
        with patch("os.fstatvfs", return_value=full), self.assertRaisesRegex(UpdateError, "bytes"):
            self.e.verify(self.path)
        plan = self.e.verify(self.path)
        available = os.fstatvfs(self.e._fd)
        with patch("os.fstatvfs", side_effect=[available, available, full]):
            with self.assertRaisesRegex(UpdateError, "bytes"):
                self.e.install(self.path, plan, safe)
        self.assertEqual(self.e.status, "failed")
        plan = self.e.verify(self.path)
        with patch.object(self.e, "_put", side_effect=OSError("private details")):
            with self.assertRaisesRegex(UpdateError, "^Installation failed$"):
                self.e.install(self.path, plan, safe)
        self.assertEqual(self.live.read_bytes(), package.banner("demo-1"))
        self.assertEqual(set(self.snapshot()), {*SLOTS, LIVE})

    def test_conditions_or_preparation_lost_at_switch(self):
        for fault in ("guard", "raise", "corrupt", "missing", "backup"):
            def guard():
                staged = self.root / STAGED
                if not staged.exists():
                    return True
                if fault == "guard":
                    return False
                if fault == "raise":
                    raise RuntimeError("private details")
                if fault == "corrupt":
                    staged.write_bytes(b"?" * staged.stat().st_size)
                elif fault == "missing":
                    staged.unlink()
                else:
                    (self.root / "rollback-demo-1").write_bytes(b"bad")
                return True

            plan = self.e.verify(self.path)
            with self.subTest(fault=fault), self.assertRaises(UpdateError):
                self.e.install(self.path, plan, guard)
            self.assertEqual(self.live.read_bytes(), package.banner("demo-1"))
            self.assertEqual(self.e.status, "failed")
            self.assertEqual(set(self.snapshot()), {*SLOTS, LIVE})
        self.assertEqual(len(self.e.history()), 4)
        self.assertEqual(self.e.history(), Engine(self.root).history())
        self.assertTrue(all(event.isascii() for event in self.e.history()))

    def test_silent_rename_failure_cannot_report_success(self):
        rename = os.replace

        def drop(src, dst, **kwargs):
            if dst != LIVE:
                rename(src, dst, **kwargs)

        with patch("os.replace", side_effect=drop), self.assertRaises(UpdateError):
            self.install()
        self.assertEqual(self.e.status, "failed")
        self.assertEqual(self.live.read_bytes(), package.banner("demo-1"))

    def test_corruption_blocks_boot_and_preserves_backup(self):
        self.install()
        self.live.write_bytes(b"?" * self.live.stat().st_size)
        before = self.snapshot()
        with self.assertRaises(UpdateError):
            self.e.boot()
        reopened = Engine(self.root)
        self.assertEqual((reopened.status, reopened.version), ("recovery", "unknown"))
        self.assertFalse(reopened.can_rollback)
        with self.assertRaises(UpdateError):
            reopened.verify(self.path)
        self.assertEqual(before, self.snapshot())
        self.assertEqual(before["rollback-demo-1"], package.banner("demo-1"))

    def test_rollback_rechecks_backup_and_guard(self):
        self.install()
        self.e.boot()
        votes = iter((True, False))
        with self.assertRaises(UpdateError):
            self.e.rollback(lambda: next(votes))
        self.assertTrue(self.e.can_rollback)
        (self.root / "rollback-demo-1").write_bytes(b"bad")
        with self.assertRaises(UpdateError):
            self.e.rollback(safe)
        self.assertEqual(self.e.status, "recovery")
        self.assertEqual(self.live.read_bytes(), package.banner("demo-2"))

    def test_torn_newest_journal_and_no_valid_generations(self):
        self.install()
        newest = SLOTS[self.e._record.generation % 2]
        (self.root / newest).write_bytes(b"torn")
        recovered = Engine(self.root)
        self.assertEqual(recovered.status, "reboot")
        recovered.boot()
        for name in SLOTS:
            (self.root / name).write_bytes(b"bad")
        before = self.snapshot()
        unknown = Engine(self.root)
        self.assertEqual(unknown.status, "recovery")
        with self.assertRaises(UpdateError):
            unknown.rollback(safe)
        self.assertEqual(self.snapshot(), before)

    def test_cleanup_error_visible_and_retried_on_restart(self):
        self.install()
        with patch.object(self.e, "_cleanup", side_effect=OSError()), self.assertRaises(UpdateError):
            self.e.boot()
        self.assertEqual(self.e.status, "recovery")
        self.assertEqual(Engine(self.root).status, "complete")

    def test_completed_fallback_needs_no_retired_backup(self):
        self.install()
        self.e.boot()
        self.install()
        self.e.boot()
        for expected in ("demo-3", "demo-2"):
            newest = SLOTS[self.e._record.generation % 2]
            (self.root / newest).write_bytes(b"torn")
            self.e = Engine(self.root)
            self.assertEqual((self.e.status, self.e.version), ("complete", expected))
            if expected == "demo-3":
                self.e.rollback(safe)
                self.e.boot()

    def test_process_exit_on_either_side_of_rename(self):
        child = """
from pathlib import Path
import os
import sys
from engine import Engine, LIVE
root, source, side = sys.argv[1:]
e = Engine(Path(root))
rename = os.replace
def interrupt(src, dst, **kwargs):
    if dst == LIVE:
        if side == 'after':
            rename(src, dst, **kwargs)
        os._exit(79)
    rename(src, dst, **kwargs)
os.replace = interrupt
e.install(Path(source), e.verify(Path(source)), lambda: True)
"""
        for side, expected in (("before", "failed"), ("after", "reboot")):
            with self.subTest(side=side):
                self.path.write_bytes(self.sample)
                result = subprocess.run([sys.executable, "-B", "-E", "-s", "-c", child,
                                         self.root, self.path, side],
                                        cwd=Path(__file__).parent, timeout=15)
                self.assertEqual(result.returncode, 79)
                self.path.unlink()
                resumed = Engine(self.root)
                self.assertEqual(resumed.status, expected)
                if expected == "reboot":
                    resumed.boot()
                    self.assertTrue(resumed.can_rollback)

    def test_cuts_at_every_sync_for_upgrade_and_rollback(self):
        sync = engine._sync
        for undo in (False, True):
            target = "demo-1" if undo else "demo-3"
            for cut in range(1, 21):
                with self.subTest(rollback=undo, cut=cut):
                    self.root = self.directory / f"case-{undo}-{cut}"
                    self.e = Engine(self.root)
                    self.install()
                    self.e.boot()
                    count = 0

                    def interrupt(fd):
                        nonlocal count
                        sync(fd)
                        count += 1
                        if count == cut:
                            raise PowerCut()

                    try:
                        with patch.object(engine, "_sync", side_effect=interrupt):
                            if undo:
                                self.e.rollback(safe)
                            else:
                                self.install()
                            self.e.boot()
                    except PowerCut:
                        pass
                    self.path.unlink()
                    resumed = Engine(self.root)
                    actual = (self.root / LIVE).read_bytes()
                    if actual == package.banner("demo-2"):
                        self.assertIn(resumed.status, ("failed", "complete"))
                        self.assertTrue(resumed.can_rollback)
                        self.assertEqual(resumed.version, "demo-2")
                    else:
                        self.assertEqual(actual, package.banner(target))
                        self.assertIn(resumed.status, ("reboot", "complete"))
                        if resumed.status == "reboot":
                            resumed.boot()
                        self.assertEqual(resumed.version, target)
                        self.assertEqual(resumed.can_rollback, not undo)
                    self.assertFalse(any(name.startswith(".") for name in self.snapshot()))
                    if count < cut:
                        self.assertGreaterEqual(count, 10)
                        break
            else:
                self.fail("Did not reach the uninterrupted control")


if __name__ == "__main__":
    unittest.main()
