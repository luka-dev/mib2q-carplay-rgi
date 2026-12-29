"""Exercise both sides of the actual loopback transport with no external I/O."""
import hashlib
from http.client import HTTPConnection
from io import BytesIO
import json
from pathlib import Path
import socket
import tempfile
import threading
import unittest
from unittest.mock import patch
from urllib.parse import urlsplit

from manager import Manager, SESSION_SECONDS
from media import LIMIT, Refused
from transport import Listener, phone_listener


class Bench(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.now = 1.0
        self.manager = Manager(self.root, phone_listener("127.0.0.1"), lambda: self.now)
        self.addCleanup(self.manager.close)
        self.manager.seed_cards()
        self.card = self.root / "sd1"
        self.package = self.card / "install_sample.zip"
        self.original = self.package.read_bytes()

    def command(self, name):
        return self.manager.command(name, self.manager.nonce)

    def verify(self):
        item = self.command("SD 1")["items"][0]
        self.assertEqual(self.command("SELECT " + item["id"])["phase"], "selected")
        self.assertEqual(self.command("CHECK")["phase"], "verified")


class Local(Bench):
    def test_invalidate_while_preparing(self):
        import executor
        for action in ("CANCEL", "SAFE 0", "replace", "reconnect"):
            with self.subTest(action=action):
                self.command("SAFE 1")
                self.verify()
                at_guard, resume = threading.Event(), threading.Event()
                receive = executor.receive
                count = 0

                def barrier(channel):
                    nonlocal count
                    reply = receive(channel)
                    if reply == "guard":
                        count += 1
                        if count == 2:
                            at_guard.set()
                            resume.wait(2)
                    return reply

                outcomes = []

                def invoke(cmd, nonce):
                    try:
                        outcomes.append(self.manager.command(cmd, nonce)["phase"])
                    except Refused:
                        outcomes.append("refused")

                nonce = self.manager.nonce
                with patch.object(executor, "receive", barrier):
                    worker = threading.Thread(target=invoke, args=("INSTALL", nonce))
                    worker.start()
                    try:
                        self.assertTrue(at_guard.wait(3))
                        if action == "replace":
                            self.card.rename(self.root / "old-card")
                            self.card.mkdir()
                            self.package.write_bytes(self.original)
                        elif action == "reconnect":
                            self.manager.vehicle.pending = True
                        else:
                            control = threading.Thread(target=invoke, args=(action, nonce))
                            control.start()
                            control.join(1)
                            self.assertFalse(control.is_alive(), "control blocked during preparation")
                    finally:
                        resume.set()
                        worker.join(4)
                self.manager.vehicle.pending = False
                self.assertEqual(self.manager.engine.version, "demo-1")
                self.assertFalse(self.manager.vehicle.inhibit)
                self.assertIn("refused", outcomes)

    def test_result_rechecks_live_resource_and_backup(self):
        for name in ("rollback-demo-1", "banner.txt", "after-rollback"):
            with self.subTest(name=name):
                self.verify()
                self.command("INSTALL")
                self.command("BOOT")
                if name == "after-rollback":
                    self.command("HISTORY")
                    self.command("ROLLBACK")
                    self.command("BOOT")
                    name = "banner.txt"
                path = self.root / "state" / name
                original = path.read_bytes()
                path.write_bytes(b"unexpected")
                try:
                    for _ in range(2):
                        s = self.manager.state()
                        self.assertEqual(s["phase"], "recovery")
                        self.assertTrue(s["recovery"])
                        self.assertEqual(s["version"], "unknown")
                        self.assertFalse(s["rollback"])
                finally:
                    path.write_bytes(original)
                    self.manager = Manager(self.root, phone_listener("127.0.0.1"))
                    self.addCleanup(self.manager.close)
                    if self.manager.engine.version == "demo-2":
                        self.command("HISTORY")
                        self.command("ROLLBACK")
                        self.command("BOOT")

    def test_lost_reply_after_write_still_requires_boot(self):
        import executor

        def lost(*args, **kwargs):
            executor.execute(*args, **kwargs)
            raise Refused("Connection lost after write")

        self.verify()
        with patch("manager.execute", lost), self.assertRaises(Refused):
            self.command("INSTALL")
        state = self.manager.state()
        self.assertEqual(state["phase"], "reboot")
        self.assertFalse(state["carplay"])
        self.assertFalse(self.command("BOOT")["carplay"])

    def test_failed_reopen_after_real_executor(self):
        from engine import UpdateError

        self.verify()
        for step, expected in (("INSTALL", "reboot"), ("BOOT", "complete")):
            with patch("manager.Engine", side_effect=UpdateError("Storage unavailable")):
                try:
                    self.manager.command(step, self.manager.nonce, background=True)
                except Refused:
                    pass
                with self.manager.finished:
                    self.assertTrue(self.manager.finished.wait_for(lambda: not self.manager.job, 4))
            state = self.manager.state()
            self.assertEqual(state["phase"], "recovery")
            self.assertTrue(state["recovery"])
            self.assertFalse(state["carplay"])
            self.assertFalse(state["cleanup"])
            self.assertEqual(state["version"], "unknown")
            self.assertIsNone(self.manager.volume)
            with self.assertRaises(Refused):
                self.command("CARPLAY 1")
            self.manager.close()
            self.manager = Manager(self.root, phone_listener("127.0.0.1"))
            self.addCleanup(self.manager.close)
            self.assertEqual(self.manager.phase, expected)
            self.assertEqual(self.manager.engine.version, "demo-2")

    def test_empty_persistent_state_cannot_reinitialize(self):
        (self.root / "state").rename(self.root / "unmounted")
        directory = self.root / "state"
        missing = Manager(self.root, phone_listener("127.0.0.1"), initialize=False)
        self.addCleanup(missing.close)
        self.assertEqual(missing.phase, "recovery")
        self.assertFalse(directory.exists())
        directory.mkdir(mode=0o700)
        m = Manager(self.root, phone_listener("127.0.0.1"), initialize=False)
        self.addCleanup(m.close)
        self.assertEqual(m.phase, "recovery")
        self.assertEqual(m.engine.version, "unknown")
        self.assertFalse(list(directory.iterdir()))

    def test_explicit_and_version_bound(self):
        self.assertIsNone(self.manager.session)
        self.assertEqual(self.command("HISTORY")["history"], [])
        self.verify()
        nonce = self.manager.nonce
        self.assertTrue(self.manager.vehicle.online)
        self.assertEqual(self.manager.engine.version, "demo-1")
        self.assertEqual(self.command("INSTALL")["phase"], "reboot")
        self.assertFalse(self.manager.vehicle.online)
        with self.assertRaises(Refused):
            self.manager.command("INSTALL", nonce)
        self.manager.close()
        self.manager = Manager(self.root, phone_listener("127.0.0.1"))
        self.addCleanup(self.manager.close)
        self.assertEqual(self.manager.phase, "reboot")
        self.assertFalse(self.manager.vehicle.online)
        with self.assertRaises(Refused):
            self.command("CARPLAY 1")
        self.assertEqual(self.command("BOOT")["phase"], "complete")
        self.assertFalse(self.manager.vehicle.online)
        self.assertEqual(self.command("HISTORY")["version"], "demo-2")
        self.assertEqual(self.command("ROLLBACK")["phase"], "reboot")
        self.assertEqual(self.command("BOOT")["version"], "demo-1")
        self.assertEqual(self.package.read_bytes(), self.original)

    def test_slot_replaced_after_check(self):
        self.verify()
        self.card.rename(self.root / "old")
        self.card.mkdir()
        self.package.write_bytes(self.original)
        with self.assertRaises(Refused):
            self.command("INSTALL")
        self.assertEqual(self.manager.engine.version, "demo-1")
        self.assertEqual(self.manager.phase, "failed")
        self.assertTrue(self.manager.vehicle.online)

    def test_root_only_and_file_changed(self):
        (self.card / "install_other.zip").symlink_to(self.package)
        (self.card / "install_folder.zip").mkdir()
        (self.card / "uninstall_a.zip").touch()
        (self.card / "install_folder.zip/install_x.zip").touch()
        self.assertEqual(len(self.command("SD 1")["items"]), 1)
        self.verify()
        self.package.write_bytes(self.original[:-1] + b"X")
        with self.assertRaises(Refused):
            self.command("INSTALL")
        self.assertEqual(self.manager.engine.version, "demo-1")

    def test_receiver_failures_and_suspension(self):
        v = self.manager.vehicle
        for key in ("usb", "pending", "owner", "safe", "fresh", "ack", "epoch"):
            with self.subTest(key=key):
                self.verify()
                value = getattr(v, key)
                setattr(v, key, not value)
                with self.assertRaises(Refused):
                    self.command("INSTALL")
                setattr(v, key, value)
                self.assertEqual(self.manager.engine.version, "demo-1")
                self.assertTrue(v.online)
                self.assertFalse(v.inhibit)
        self.verify()
        self.now += 11
        self.assertEqual(self.manager.state()["phase"], "failed")

    def test_receiver_loss_during_write_preparation(self):
        self.verify()
        v = self.manager.vehicle
        # First guard is valid, then the SI epoch is lost.
        with patch.object(v, "eligible", side_effect=[True, True, False]):
            with self.assertRaises(Refused):
                self.command("INSTALL")
        self.assertEqual(self.manager.engine.version, "demo-1")
        self.assertTrue(v.online)
        self.assertFalse(v.inhibit)

    def test_space_before_snapshot(self):
        with patch("media.available", return_value=0):
            with self.assertRaises(Refused):
                self.verify()
        self.assertEqual(self.manager.engine.version, "demo-1")
        self.assertEqual(self.package.read_bytes(), self.original)


class Network(Bench):
    def setUp(self):
        super().setUp()
        self.ui = Listener(("127.0.0.1", 0), self.manager)
        self.addCleanup(self.ui.close)
        self.token = ""

    def request(self, origin, path, body=None, *, status=200, headers=None):
        target = urlsplit(origin)
        c = HTTPConnection(target.hostname, target.port, timeout=5)
        h = {"Origin": origin}
        if origin != self.ui.origin and self.token:
            h["X-Session"] = self.token
        if isinstance(body, dict):
            body = json.dumps(body).encode()
            h["Content-Type"] = "application/json"
        elif body is not None:
            h["Content-Type"] = "application/octet-stream"
        h.update(headers or {})
        try:
            c.request("GET" if body is None else "POST", path, body, h)
            r = c.getresponse()
            data = r.read()
            self.assertEqual(r.status, status, data[:128])
            self.assertEqual(r.getheader("Cache-Control"), "no-store")
            self.assertIsNone(r.getheader("Access-Control-Allow-Origin"))
            return json.loads(data) if r.getheader("Content-Type") == "application/json" else data
        finally:
            c.close()

    def control(self, action):
        state = self.request(self.ui.origin, "/api/state")
        return self.request(self.ui.origin, "/api/command", {"command": action, "nonce": state["nonce"]})

    def start(self, action="OPEN internal"):
        self.token = ""
        s = self.control(action)
        self.remote, secret = s["url"].split("/#")
        self.assertNotEqual(self.ui.origin, self.remote)
        reply = self.phone("pair", {"code": secret})
        self.assertEqual(reply["code"], s["code"])
        self.token = reply["token"]
        self.assertEqual(self.phone("state")["phase"], "approve")
        self.phone("upload", b"x", status=403)
        self.control("PAIR")

    def phone(self, path, body=None, **options):
        return self.request(self.remote, "/api/" + path, body, **options)

    def closed(self):
        with self.assertRaises(OSError):
            with socket.create_connection(("127.0.0.1", urlsplit(self.remote).port), timeout=1):
                pass

    def test_cancel_between_phone_event_and_next_menu_poll(self):
        for event in ("pair", "receive"):
            s = self.command("OPEN internal")
            session = self.manager.session
            token = self.manager.pair(session, s["code"])["token"]
            if event == "receive":
                s = self.command("PAIR")
                self.manager.upload(session, token, len(self.original), BytesIO(self.original).read)
            nonce = s["nonce"]
            with self.assertRaises(Refused):
                self.manager.command("CHECK", nonce)
            self.manager.command("CANCEL", nonce)
            self.assertIsNone(self.manager.session)
            self.assertEqual(self.manager.phase, "idle")
            self.command("OPEN internal")
            with self.assertRaises(Refused):
                self.manager.command("CANCEL", nonce)
            self.command("CANCEL")

    def test_timeout_reporting(self):
        self.start()
        def silent(size):
            raise TimeoutError
        with self.assertRaisesRegex(Refused, "Transfer timed out"):
            self.manager.upload(self.manager.session, self.token, 1, silent)
        self.closed()

    def test_async_rollback_cancel(self):
        import executor
        self.verify()
        self.command("INSTALL")
        self.command("BOOT")
        history = self.control("HISTORY")
        release = threading.Event()
        reached = threading.Event()
        receive = executor.receive

        def barrier(channel):
            reply = receive(channel)
            if reply == "guard":
                reached.set()
                release.wait(5)
            return reply

        with patch.object(executor, "receive", barrier):
            try:
                state = self.request(self.ui.origin, "/api/command", {
                    "command": "ROLLBACK", "async": "1", "nonce": history["nonce"]})
                self.assertEqual(state["operation"], history["operation"])
                self.assertEqual(state["phase"], "installing")
                self.assertTrue(state["abortable"])
                self.assertTrue(reached.wait(3))
                self.assertFalse(self.control("CANCEL")["abortable"])
            finally:
                release.set()
                with self.manager.finished:
                    self.assertTrue(self.manager.finished.wait_for(lambda: not self.manager.job, 4))
        self.assertEqual(self.manager.engine.version, "demo-2")
        self.assertEqual(self.manager.phase, "failed")
        self.assertTrue(self.command("HISTORY")["rollback"])

    def test_delivery_paths_and_readonly(self):
        for slot in ("internal", "sd1", "sd2"):
            with self.subTest(slot=slot):
                self.start("OPEN " + slot)
                data = self.phone("sample")
                self.assertEqual(self.original, data)
                self.assertEqual(self.phone("upload", data), {"received": True})
                self.closed()
                self.assertEqual(self.manager.phase, "selected")
                self.assertTrue(self.manager.vehicle.online)
                self.assertEqual(self.control("CHECK")["target"], "demo-2")
                self.assertEqual(self.manager.plan.package_hash, hashlib.sha256(data).hexdigest())
                if slot != "sd2":
                    self.control("CANCEL")
        self.control("INSTALL")
        self.control("BOOT")
        self.start("RESULT")
        self.assertTrue(self.phone("state")["history"])
        self.phone("sample", status=403)
        self.phone("upload", self.original, status=403)
        self.phone("command", {"command": "ROLLBACK"}, status=404)
        self.phone("cancel", {})
        self.closed()
        self.assertEqual(self.manager.engine.version, "demo-2")
        self.assertFalse(list(self.root.rglob("*.part")))

    def test_wrong_origin_limits_and_second_client(self):
        self.start()
        self.phone("pair", {"code": "000000"}, status=403)
        for key, value in (("Host", "example.invalid"), ("Origin", "null"),
                           ("X-Session", "wrong"), ("Transfer-Encoding", "chunked")):
            self.phone("state", status=403, headers={key: value})
        self.phone("upload", b"x", status=403, headers={"Content-Length": str(LIMIT + 1)})
        self.phone("upload", b"x", status=403, headers={"Content-Type": "text/plain"})
        self.request(self.remote, "/mmi.js", status=404)
        self.request(self.remote, "/../engine.py", status=404)
        self.phone("command", {"command": "INSTALL"}, status=404)
        self.assertEqual(self.manager.phase, "ready")
        self.now += SESSION_SECONDS
        self.manager.tick()
        self.closed()

    def test_cancel_closes_partial_header(self):
        self.start("OPEN internal")
        with socket.create_connection(("127.0.0.1", urlsplit(self.remote).port), timeout=1) as peer:
            peer.sendall(b"GET / HTTP/1.1\r\n")
            self.assertEqual(self.phone("state")["phase"], "ready")
            self.control("CANCEL")
            self.assertEqual(peer.recv(1), b"")

    def test_cleanup_refusal_is_visible(self):
        self.start("OPEN internal")
        with patch("media.os.unlink", side_effect=OSError):
            self.phone("upload", b"x", status=403)
        self.closed()
        self.assertFalse(self.manager.state()["cleanup"])
        self.assertEqual(self.manager.engine.version, "demo-1")

    def test_pairing_budget(self):
        s = self.control("OPEN sd1")
        self.remote = s["url"].split("/#")[0]
        for _ in range(5):
            self.phone("pair", {"code": "!"}, status=403)
        self.closed()
        self.assertEqual(self.manager.phase, "failed")

    def test_stream_and_cancel_race(self):
        self.start("OPEN sd1")
        s, errors = self.manager.session, []
        reading, resume = threading.Event(), threading.Event()

        def slow_read(n):
            reading.set()
            resume.wait(4)
            return b"x"

        def run():
            try:
                self.manager.upload(s, self.token, 1, slow_read)
            except Refused as e:
                errors.append(e)

        worker = threading.Thread(target=run)
        worker.start()
        try:
            self.assertTrue(reading.wait(3))
            self.phone("upload", b"x", status=403)
            self.control("CANCEL")
            self.closed()
            self.control("SD 2")
        finally:
            resume.set()
            worker.join(4)
        self.assertEqual(len(errors), 1)
        self.assertEqual(self.manager.phase, "browse")
        self.assertEqual(self.package.read_bytes(), self.original)
        self.assertFalse(list(self.card.glob("*.part")))

    def test_truncated_and_out_of_space(self):
        for data in (b"", b"partial"):
            self.start("OPEN sd2")
            with self.assertRaises(Refused):
                self.manager.upload(self.manager.session, self.token, 100, BytesIO(data).read)
            self.closed()
        self.start()
        with patch("media.available", return_value=0):
            self.phone("upload", self.original, status=403)
        self.closed()

    def test_realistic_body_rejected_only_on_explicit_check(self):
        self.start("OPEN sd2")
        data = b"fixture!" * 560016
        self.assertEqual(self.phone("upload", data), {"received": True})
        self.assertEqual(self.manager.phase, "selected")
        self.assertEqual(self.manager.volume.digest, hashlib.sha256(data).digest())
        self.assertEqual(self.manager.filesize, len(data))
        with self.assertRaises(Refused):
            self.command("CHECK")
        self.assertEqual(self.manager.engine.version, "demo-1")
        self.assertFalse(list(self.root.rglob("*.part")))


if __name__ == "__main__":
    unittest.main()
