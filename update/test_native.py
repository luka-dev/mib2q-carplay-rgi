"""Exercise actual native executables. Uses only synthetic data and ephemeral keys."""
import argparse
import contextlib
import http.client
import json
import os
import sys
from pathlib import Path
import socket
import subprocess
import tempfile
import time
import unittest
from urllib.parse import urlsplit

import release

ROOT = Path(__file__).resolve().parents[1]
WEB = ROOT / "tools/update_manager/web"
BASE = bytes(release.SIZE)
TARGET = b"\x7f" * release.SIZE


class NativeTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()
        self.key = self.root / "private.pem"
        self.data = self.root / "data"
        self.data.mkdir(mode=0o700)
        self.atlas = self.data / release.ATLAS
        self.atlas.write_bytes(BASE)
        self.card = self.data / "sd1/install_sample.zip"
        for slot in ("sd1", "sd2"):
            (self.data / slot).mkdir()
        for name in ("carplay_hook.jar", "maneuver_render"):
            (self.data / name).write_bytes(b"synthetic " + name.encode())
        subprocess.run(["openssl", "genpkey", "-algorithm", "Ed25519", "-out", self.key], check=True)
        (self.data / "public.key").write_bytes(release.public_key(self.key))
        self.package = release.build(self.key, self.data, 1, TARGET)
        self.card.write_bytes(self.package)
        (self.data / "sd2/install_sample.zip").write_bytes(self.package)
        self.command("init", release.sha(BASE))
        self.state = {}

    def executable(self, name="shadow", port=0):
        return [args.out / name, self.data, WEB, str(port)]

    def command(self, *cmd, expected=0, name="shadow"):
        self.assertEqual(subprocess.run(self.executable(name) + list(cmd)).returncode, expected)

    @contextlib.contextmanager
    def server(self, name="shadow", port=0):
        with subprocess.Popen(self.executable(name, port) + ["serve"], stdout=subprocess.PIPE,
                              text=True) as proc:
            try:
                line = proc.stdout.readline()
                self.assertTrue(line.startswith("PORT="), "receiver failed to start")
                self.port = int(line.partition("=")[2])
                self.send("STATE")
                yield
            finally:
                proc.terminate()
                self.assertEqual(proc.wait(timeout=10), 0)

    def send(self, command, accepted=None, nonce=None):
        if accepted is None:
            accepted = command != "STATE"
        if command != "STATE":
            command += " " + (nonce or self.state["nonce"])
        with socket.create_connection(("127.0.0.1", self.port), timeout=6) as sock:
            sock.sendall((command + "\n").encode())
            with sock.makefile("rb") as stream:
                rows = stream.read(32768)
        self.assertTrue(rows.endswith(b"\n\n"))
        self.state = dict(line.split("=", 1) for line in rows.decode("ascii").strip().splitlines())
        self.assertEqual(self.state["accepted"], str(int(accepted)), self.state["phase"])
        return self.state

    def wait(self, phase):
        end = time.monotonic() + 8
        while self.state["phase"] != phase and time.monotonic() < end:
            time.sleep(.025)
            self.send("STATE")
        self.assertEqual(self.state["phase"], phase)

    def select(self, accepted=True):
        self.send("SD 2 A")  # second HMI slot, first mount
        self.send("SELECT " + self.state["item"][:16])
        self.assertEqual(self.state["phase"], "selected")
        self.send("CHECK", accepted)

    def phone(self, path, body=None, expected=200):
        h = http.client.HTTPConnection(self.address.hostname, self.address.port, timeout=12)
        headers = {"Origin": "http://" + self.address.netloc}
        if self.token:
            headers["X-Session"] = self.token
        if body is not None:
            headers["Content-Type"] = "application/octet-stream" if isinstance(body, bytes) else "application/json"
        try:
            h.request("GET" if body is None else "POST", "/api/" + path, body, headers)
            r = h.getresponse()
            self.assertEqual(r.status, expected)
            return json.loads(r.read())
        finally:
            h.close()

    def pair(self, command):
        self.send(command)
        self.address = urlsplit(self.state["url"])
        self.token = None
        issued = self.state["nonce"]
        self.token = self.phone("pair", '{"code":"' + self.state["code"] + '"}')["token"]
        self.wait("approve")
        self.send("PAIR", False, issued)
        self.assertEqual(self.phone("state")["phase"], "approve")
        self.send("PAIR")
        return self.phone("state")

    def test_phone_install_restart_history_and_rollback(self):
        with self.server():
            self.assertEqual(self.state["phase"], "idle")
            self.send("INSTALL", False)
            for storage in ("internal", "sd1 B", "sd2 A"):
                self.assertFalse(self.pair("OPEN " + storage)["sample"])
                self.phone("upload", self.package)
                self.wait("selected")
                self.assertEqual(self.atlas.read_bytes(), BASE)
                self.assertEqual(self.card.read_bytes(), self.package)
                if storage != "sd2 A":
                    self.send("CANCEL")
            stale = self.state["nonce"]
            self.send("CHECK")
            self.assertEqual(self.state["sha256"], release.sha(self.package))
            self.send("INSTALL", False, stale)
            self.assertEqual(self.atlas.read_bytes(), BASE)
            self.send("INSTALL")
            self.wait("reboot")
            self.assertEqual(self.atlas.read_bytes(), TARGET)
            self.send("BOOT", False)
            self.send("SD 1 A", False)
        with self.server():
            self.assertEqual(self.state["phase"], "reboot")
        self.command("ack", release.sha(BASE), expected=1)
        self.command("ack", release.sha(TARGET))
        with self.server():
            self.assertEqual(self.state["phase"], "complete")
            self.select(False)  # obsolete transition
            self.send("HISTORY")
            state = self.pair("RESULT")
            self.assertTrue(state["readonly"])
            self.assertIn("installed", state["history"][-1])
            self.phone("upload", b"x", 403)
            self.send("ROLLBACK", False)
            self.send("CANCEL")
            self.send("HISTORY")
            self.send("ROLLBACK")
            self.wait("reboot")
        self.command("ack", release.sha(BASE))
        with self.server():
            self.assertEqual(self.state["rollback"], "0")
            self.assertIn("rolled back", self.state["history"])
            self.assertEqual(self.atlas.read_bytes(), BASE)
        self.assertFalse(list(self.data.rglob(".carplay-*")))
        self.assertEqual(self.card.read_bytes(), self.package)

    def test_result_rechecks_live_and_backup(self):
        with self.server():
            self.select()
            self.send("INSTALL")
            self.wait("reboot")
        self.command("ack", release.sha(TARGET))
        backup, = self.data.glob(".atlas.backup.*")
        for path, action in ((self.atlas, "STATE"), (backup, "RESULT")):
            before = path.read_bytes()
            with self.server():
                self.assertEqual(self.state["phase"], "complete")
                if action == "RESULT":
                    self.send("HISTORY")
                path.write_bytes(b"damaged")
                self.send(action, False)
                self.assertEqual(self.state["phase"], "recovery")
                self.assertEqual(self.state["rollback"], "0")
                self.assertEqual(self.state["safe"], "0")
            path.write_bytes(before)

    def test_completed_copy_before_new_operation(self):
        with self.server():
            self.select()
            self.send("INSTALL")
            self.wait("reboot")
        self.command("ack", release.sha(TARGET))
        backup, = self.data.glob(".atlas.backup.*")
        for cmd in ("SD 1 A", "OPEN internal"):
            with self.subTest(command=cmd):
                before = backup.read_bytes()
                try:
                    with self.server():
                        self.assertEqual(self.state["phase"], "complete")
                        backup.write_bytes(b"damaged")
                        self.send(cmd, False)
                        self.assertEqual(self.state["phase"], "recovery")
                        self.assertEqual(self.state["safe"], "0")
                        self.assertNotIn("url", self.state)
                finally:
                    backup.write_bytes(before)

    def test_return_and_shared_results_recheck(self):
        with self.server():
            self.select()
            self.send("INSTALL")
            self.wait("reboot")
        self.command("ack", release.sha(TARGET))
        backup, = self.data.glob(".atlas.backup.*")
        for route in ("cancel", "phone"):
            with self.subTest(route=route):
                before = backup.read_bytes()
                try:
                    with self.server():
                        if route == "cancel":
                            self.send("SD 1 A")
                            backup.write_bytes(b"damaged")
                            self.send("CANCEL")
                        else:
                            self.send("HISTORY")
                            self.assertTrue(self.pair("RESULT")["readonly"])
                            backup.write_bytes(b"damaged")
                            self.phone("state", expected=403)
                            self.wait("recovery")
                        self.assertEqual(self.state["phase"], "recovery")
                        self.assertEqual(self.state["rollback"], "0")
                        self.assertEqual(self.state["safe"], "0")
                finally:
                    backup.write_bytes(before)

    def test_probe_never_switches(self):
        before = set(self.data.iterdir())
        self.command("init", release.sha(BASE), name="probe", expected=2)
        with self.server("probe"):
            self.assertEqual(self.state["safe"], "0")
            self.assertEqual(self.state["simulation"], "0")
            self.select()
            self.send("INSTALL", False)
            self.send("CANCEL")
            self.send("HISTORY")
            self.send("ROLLBACK", False)
        self.assertEqual(before, set(self.data.iterdir()))
        self.assertEqual(self.atlas.read_bytes(), BASE)

    def test_changed_card_profile_and_key(self):
        with self.server():
            self.select()
            self.card.rename(self.card.with_suffix(".old"))
            self.card.write_bytes(self.package)
            self.send("INSTALL")
            self.wait("failed")
            self.assertEqual(self.atlas.read_bytes(), BASE)
            for name in ("public.key", "maneuver_render", "carplay_hook.jar"):
                self.select()
                path = self.data / name
                original = path.read_bytes()
                path.write_bytes(bytes(len(original)))
                self.send("INSTALL")
                self.wait("failed")
                path.write_bytes(original)
                self.assertEqual(self.atlas.read_bytes(), BASE)

    def test_signed_and_unsigned_rejections(self):
        import io
        import zipfile
        with zipfile.ZipFile(io.BytesIO(self.package)) as z:
            members = [z.read(name) for name in release.NAMES]
        original, sig, _ = members

        def signed(**changes):
            manifest = dict(json.loads(original), **changes)
            data = (json.dumps(manifest, separators=(",", ":"), sort_keys=True) + "\n").encode()
            return release.encode(zip(release.NAMES, (data, release.sign(self.key, data), TARGET)))

        tests = {
            "extra bytes": self.package + b"!",
            "truncated end": self.package[:-1],
            "missing central": self.package[:-250],
            "legacy": release.encode([("metainfo2.txt", b"fixture")]),
            "central name": self.package[:-72] + b"?" + self.package[-71:],
            "unknown entry": release.encode(list(zip(release.NAMES, members)) + [("extra", b"a")]),
            "path": self.package.replace(b"mod/update/", b"../update./"),
            "wrong signature": release.encode(zip(release.NAMES, (original, sig[::-1], TARGET))),
            "different bytes": release.encode(zip(release.NAMES, (original, sig, BASE))),
            "other author profile": signed(profile="0"*64),
            "other engine": signed(engine=2),
            "other role": signed(role="boot_image.rgba"),
            "other source": signed(from_sha256="b"*64),
            "wrong target": signed(to="atlas-3"),
            "wrong hash": signed(sha256="e"*64),
        }
        with self.server():
            for case, package in tests.items():
                with self.subTest(case=case):
                    self.card.write_bytes(package)
                    self.select(False)
                    self.assertEqual(self.state["phase"], "failed")
                    self.assertEqual(self.state["sha256"], release.sha(package))
                    self.send("INSTALL", False)
                    self.assertEqual(self.atlas.read_bytes(), BASE)
            self.card.write_bytes(self.package)
            self.select()
            self.send("CANCEL")

    def test_cancellation_between_polls(self):
        with self.server():
            self.pair("OPEN internal")
            old = self.state["nonce"]
            self.phone("upload", self.package)
            self.wait("selected")
            self.send("CANCEL", nonce=old)
            self.send("OPEN internal")
            self.send("CANCEL", False, old)
            self.assertEqual(self.state["phase"], "pairing")
            self.send("CANCEL")
            self.assertEqual(self.atlas.read_bytes(), BASE)

    def test_webkit(self):
        if not args.webkit:
            self.skipTest("pass --webkit on macOS")
        with self.server("probe"):
            self.send("OPEN internal")
            with subprocess.Popen(["/usr/bin/swift", ROOT / "update/test_phone.swift", self.card],
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as browser:
                try:
                    browser.stdin.write(self.state["url"] + "\n" + self.state["code"] + "\n")
                    browser.stdin.close()
                    self.assertEqual(browser.stdout.readline().strip(), "MATCH")
                    self.wait("approve")
                    self.send("PAIR")
                    self.assertEqual(browser.wait(timeout=45), 0)
                    self.assertIn("PASS", browser.stdout.read())
                finally:
                    if browser.poll() is None:
                        browser.terminate()
            self.wait("selected")
            self.send("CHECK")
            self.assertEqual(self.state["sha256"], release.sha(self.package))
            self.send("INSTALL", False)
            self.assertEqual(self.atlas.read_bytes(), BASE)

    def test_bench_material_and_publisher(self):
        import bench
        import io
        out = self.root / "kit"
        published = self.root / "install_signed.zip"
        target = self.root / "target"
        target.write_bytes(TARGET)
        with contextlib.redirect_stdout(io.StringIO()):
            bench.prepare(self.data, out)
        subprocess.run([sys.executable, "-B", ROOT / "update/release.py",
                        "--base", self.data, "--key", self.key, "--sequence", "1",
                        "--atlas", target, "--output", published], check=True, stdout=subprocess.PIPE)
        self.assertEqual(published.read_bytes(), self.package)
        self.assertEqual({p.name for p in (out / "private").iterdir()},
                         {"public.key", "web", release.ATLAS})
        for asset in bench.ASSETS:
            self.assertEqual((out / "private/web" / asset).read_bytes(), (WEB / asset).read_bytes())
        self.card.write_bytes((out / "install_atlas_fixture.zip").read_bytes())
        with self.server("probe"):
            self.select(False)
        (self.data / "public.key").write_bytes((out / "private/public.key").read_bytes())
        with self.server("probe"):
            self.select()
            self.assertEqual(self.state["phase"], "verified")

    def test_java(self):
        if not args.java:
            self.skipTest("pass --java with JAVA8_HOME after building both Java variants")
        jdk = Path(os.environ["JAVA8_HOME"]) / "bin"
        cp = ":".join(str(p) for p in (self.root, ROOT / "build/carplay_hook.jar",
                      ROOT / "java_stock/EU_MU1329_lsd.jar", *sorted((ROOT / "toolchain/java").glob("org.osgi*.jar"))))
        subprocess.run([jdk / "javac", "-extdirs", "", "-encoding", "UTF-8", "-cp", cp,
                        "-d", self.root, ROOT / "tests/ModUpdateMenuTest.java"], check=True)
        with self.server(port=19872):
            subprocess.run([jdk / "java", "-Djava.ext.dirs=", "-cp", cp,
                            "com.luka.carplay.connectivity.ModUpdateMenuTest", "--native-live"],
                           timeout=45, check=True)
            self.wait("reboot")
            self.assertEqual(self.atlas.read_bytes(), TARGET)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path)
    parser.add_argument("--webkit", action="store_true")
    parser.add_argument("--java", action="store_true")
    args = parser.parse_args()
    args.out = args.out.resolve()
    unittest.main(argv=["native"], verbosity=2)
