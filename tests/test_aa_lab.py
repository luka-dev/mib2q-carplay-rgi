"""Host tests for tools/aa-lab (fake Android Auto phone). Loopback only.

SPDX-License-Identifier: GPL-3.0-or-later
"""
import contextlib
import io
import json
from pathlib import Path
import socket
import struct
import sys
import threading
import unittest
from unittest import mock

LAB = Path(__file__).resolve().parents[1] / "tools" / "aa-lab"
sys.path.insert(0, str(LAB))
import fake_phone as fp
import reference_hu as hu
import wireless_bootstrap as wb

SPS_PPS = b"\0\0\0\1\x67\x42\x00\x1f" + b"\0\0\0\1\x68\xce\x3c\x80"


def stream(count=10, size=50):
    """Synthetic Annex-B: structure only, not decodable video."""
    units = [b"\0\0\0\1" + (b"\x65" if i == 0 else b"\x41") + b"\x80" + bytes([0x55]) * size
             for i in range(count)]
    return SPS_PPS + b"".join(units), units


class Peer(threading.Thread):
    """Run a function in a thread and keep its result or exception."""

    def __init__(self, function):
        super().__init__(daemon=True)
        self.function, self.result, self.error = function, None, None
        self.start()

    def run(self):
        try:
            self.result = self.function()
        except Exception as error:  # reported to the test
            self.error = error

    def finish(self):
        self.join(8)
        assert not self.is_alive(), "peer hung"
        return self


class Session(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.context = fp.server_context()

    def session(self, hu_options=None, **options):
        """Phone and reference HU over loopback TCP; returns (phone peer, hu, hu peer)."""
        server = socket.create_server(("127.0.0.1", 0))
        server.settimeout(5)
        self.addCleanup(server.close)
        head = {}

        def serve():
            with server.accept()[0] as sock:
                head["hu"] = hu.HeadUnit(sock, **(hu_options or {}))
                head["hu"].serve()

        hu_peer = Peer(serve)
        sock = socket.create_connection(server.getsockname(), timeout=5)
        options.setdefault("timeout", 5)
        phone = Peer(lambda: fp.run(sock, self.context, **options))
        phone.finish()
        hu_peer.finish()
        return phone, head.get("hu"), hu_peer

    def ok(self, **options):
        phone, head, hu_peer = self.session(**options)
        self.assertIsNone(phone.error)
        self.assertIsNone(hu_peer.error)
        return phone.result, head

    def test_full_session_video_and_nav(self):
        data, units = stream(11)
        scenario = json.loads((LAB / "nav_scenario.json").read_text())
        scenario["steps"][-1]["delay_ms"] = 0
        result, head = self.ok(video=data, nav=scenario, fps=100, hu_options={"window": 3})
        services = {s["id"]: s for s in result["discovery"]["services"]}
        cluster = services[hu.CLUSTER_VIDEO]["media_sink"]
        self.assertEqual((cluster["display_id"], cluster["display_type"]), (1, 1))
        config = cluster["video_configs"][0]
        self.assertEqual(config["ui_config"]["margins"]["left"], 240)
        self.assertEqual(config["ui_config"]["car_ui_elements"], [5])
        self.assertEqual(services[hu.CLUSTER_INPUT]["input_source"]["display_id"], 1)
        json.dumps(result)
        self.assertEqual(head.version, (1, 7, 0))
        self.assertEqual(head.opened, [hu.NAVIGATION, hu.CLUSTER_VIDEO])
        self.assertEqual(head.codec_config, SPS_PPS)
        self.assertEqual([u for _, u in head.media], units)
        self.assertEqual(head.media[3][0], 30000)
        self.assertEqual(head.peak, 3)  # ack window reached and never exceeded
        self.assertEqual(head.pongs, 1)
        self.assertEqual([m for m, _ in head.nav], [0x8003, 0x8006, 0x8007, 0x8003])

    def test_fragmented_both_directions(self):
        data, units = stream(2, 40000)
        result, head = self.ok(video=data, chunk=1000,
                               hu_options={"chunk": 7})
        self.assertEqual([u for _, u in head.media], units)
        self.assertEqual(result["video_frames"], 2)

    def test_refuse_version(self):
        phone, head, hu_peer = self.session(fail="refuse-version")
        self.assertIsNone(phone.error)
        self.assertEqual(head.version[2], 0xFFFF)
        self.assertIsNone(hu_peer.error)

    def test_drop_during_handshake(self):
        phone, _, hu_peer = self.session(fail="drop-handshake")
        self.assertIsNone(phone.error)
        self.assertIsInstance(hu_peer.error, (fp.ProtocolError, ConnectionError))

    def test_truncated_frame(self):
        phone, _, hu_peer = self.session(fail="truncate")
        self.assertIsNone(phone.error)
        self.assertIsInstance(hu_peer.error, fp.ProtocolError)
        self.assertIn("inside a frame", str(hu_peer.error))

    def test_stall(self):
        phone, _, hu_peer = self.session(fail="stall", stall_seconds=0.5,
                                         hu_options={"timeout": 0.2})
        self.assertIsNone(phone.error)
        self.assertIsInstance(hu_peer.error, TimeoutError)

    def test_missing_display_and_bad_ids(self):
        with self.assertRaises(fp.ProtocolError):
            fp.find_video({"services": []}, "cluster")
        with self.assertRaises(fp.ProtocolError):
            fp.find_navigation({})


class Codec(unittest.TestCase):
    def test_wire_layout(self):
        frames = list(fp.encode_frames(5, b"\x80\x01abc", chunk=2))
        self.assertEqual(frames, [b"\x05\x01\x00\x02\x00\x00\x00\x05\x80\x01",
                                  b"\x05\x00\x00\x02ab", b"\x05\x02\x00\x01c"])
        self.assertEqual(list(fp.encode_frames(0, b"\x00\x07", control=True)),
                         [b"\x00\x07\x00\x02\x00\x07"])

    def test_interleaved_reassembly(self):
        a = fp.Assembler()
        self.assertIsNone(a.feed(1, fp.FIRST, 4, b"ab"))
        self.assertIsNone(a.feed(2, fp.FIRST, 2, b"x"))
        self.assertEqual(a.feed(1, fp.LAST, 0, b"cd"), b"abcd")
        self.assertEqual(a.feed(2, fp.LAST, 0, b"y"), b"xy")

    def test_cleartext_after_tls(self):
        for message, ok in ((fp.PING_REQUEST, True), (fp.DISCOVERY_RESPONSE, False)):
            left, right = socket.socketpair()
            with left, right, self.subTest(message=message):
                fp.Link(left, 1).send(0, message)
                link = fp.Link(right, 1)
                link.tls = object()
                if ok:
                    self.assertEqual(link.recv()[1], message)
                else:
                    with self.assertRaises(fp.ProtocolError):
                        link.recv()

    def test_bad_fragments(self):
        cases = [[(1, fp.LAST, 0, b"a")],
                 [(1, fp.FIRST, 11, b"a")],
                 [(1, fp.FIRST, 2, b"abc")],
                 [(1, fp.FIRST, 4, b"a"), (1, fp.LAST, 0, b"b")],
                 [(1, fp.FIRST, 4, b"a"), (1, fp.FIRST, 4, b"b")],
                 [(1, fp.FIRST, 4, b"a"), (1, fp.LAST | fp.CONTROL, 0, b"bcd")],
                 [(1, fp.FIRST, 4, b"a"), (1, 0, 0, b"")],
                 [(1, fp.FIRST | fp.LAST, 0, bytes(11))]]
        for frames in cases:
            assembler = fp.Assembler(limit=10)
            with self.subTest(frames=frames), self.assertRaises(fp.ProtocolError):
                for frame in frames:
                    assembler.feed(*frame)

    def test_bad_input_on_link(self):
        cases = [struct.pack(">BBHI", 0, fp.FIRST, 1, fp.MAX_MESSAGE + 1) + b"a",  # oversized
                 b"\x00\x0b\x00\x02ab",           # encrypted before TLS
                 b"\x00\x80\x00\x00",             # unknown flag
                 b"\x00\x03\x00\x01a",            # no message id
                 b"\x00\x03\x00"]                 # truncated header
        for raw in cases:
            left, right = socket.socketpair()
            with left, right, self.subTest(raw=raw):
                left.sendall(raw)
                left.shutdown(socket.SHUT_WR)
                with self.assertRaises(fp.ProtocolError):
                    fp.Link(right, 1).recv()
        with self.assertRaises(fp.ProtocolError):
            list(fp.encode_frames(0, bytes(fp.MAX_MESSAGE + 1)))

    def test_protobuf(self):
        self.assertEqual(fp.pb((1, 300), (2, "a"), (3, None)), b"\x08\xac\x02\x12\x01a")
        for bad in (b"\x08", b"\x12\x05a", b"\x00\x00", b"\x0b", b"\x08" + b"\xff" * 11):
            with self.subTest(bad=bad), self.assertRaises(fp.ProtocolError):
                fp.pb_parse(bad)

    def test_h264_split(self):
        data, units = stream(3)
        self.assertEqual(fp.split_h264(data), (SPS_PPS, units))
        aud = b"\0\0\1\x09\xf0"
        second_slice = b"\0\0\1\x41\x40"
        picture = aud + b"\0\0\1\x41\x80" + second_slice
        self.assertEqual(fp.split_h264(picture * 2)[1], [picture, picture])
        with self.assertRaises(fp.ProtocolError):
            fp.split_h264(b"not video")

    def test_nav_fields(self):
        message, body = fp.nav_message({"turn": {"type": 32, "exit": 2, "road": "R",
                                                 "destination": "D"}})
        self.assertEqual(message, fp.NAV_STATE)
        step = fp.pb_get(body, 1)
        self.assertEqual(fp.pb_parse(fp.pb_get(step, 1)), [(1, 32), (2, 2)])
        self.assertEqual(fp.pb_get(fp.pb_get(step, 2), 1), b"R")
        self.assertEqual(fp.pb_get(fp.pb_get(body, 2), 1), b"D")
        message, body = fp.nav_message({"distance": {"meters": 90, "seconds": 7,
                                                     "destination_meters": 1000}})
        self.assertEqual(message, fp.NAV_POSITION)
        self.assertEqual(fp.pb_get(fp.pb_get(body, 1), 2), 7)
        self.assertEqual(fp.pb_get(fp.pb_get(fp.pb_get(body, 2), 1), 1), 1000)
        with self.assertRaises(ValueError):
            fp.nav_message({})


class Wireless(unittest.TestCase):
    SECRET = "not-a-real-password"

    def test_exchange_never_logs_password(self):
        left, right = socket.socketpair()
        output = io.StringIO()
        with left, right:
            peer = Peer(lambda: hu.wireless(left, "lab-ap", self.SECRET))
            with contextlib.redirect_stdout(output), contextlib.redirect_stderr(output):
                result = wb.bootstrap(right, timeout=5)
            peer.finish()
        self.assertIsNone(peer.error)
        self.assertEqual(peer.result, (0, 0))
        self.assertEqual((result["ip"], result["port"], result["ssid"]),
                         ("10.0.0.1", 5277, "lab-ap"))
        self.assertNotIn(self.SECRET, repr(result) + output.getvalue())

    def test_ids_and_framing(self):
        self.assertEqual(wb.encode(wb.WIFI_INFO_REQUEST), b"\x00\x00\x00\x02")
        self.assertEqual((wb.WIFI_START_REQUEST, wb.WIFI_INFO_RESPONSE,
                          wb.WIFI_CONNECTION_STATUS, wb.WIFI_START_RESPONSE), (1, 3, 6, 7))

    def test_cli_over_tcp_and_bad_peer(self):
        for raw, code in ((None, 0), (b"\xff\xff\x00\x01", 1), (b"\x00\x00\x00\x01", 1)):
            server = socket.create_server(("127.0.0.1", 0))
            server.settimeout(5)

            def serve():
                with server.accept()[0] as sock:
                    if raw is None:
                        return hu.wireless(sock, "lab-ap", self.SECRET)
                    sock.sendall(raw)

            with server, self.subTest(raw=raw):
                peer = Peer(serve)
                output = io.StringIO()
                with contextlib.redirect_stdout(output), contextlib.redirect_stderr(output):
                    got = wb.main(["--tcp", "127.0.0.1:%d" % server.getsockname()[1],
                                   "--timeout", "5"])
                peer.finish()
                self.assertEqual(got, code)
                self.assertNotIn(self.SECRET, output.getvalue())


class Command(unittest.TestCase):
    def test_cli_prints_discovery_json(self):
        context = fp.server_context()
        server = socket.create_server(("127.0.0.1", 0))
        server.settimeout(5)

        def serve():
            with server.accept()[0] as sock:
                hu.HeadUnit(sock).serve()

        output, errors = io.StringIO(), io.StringIO()
        with server, mock.patch.object(fp, "server_context", return_value=context):
            peer = Peer(serve)
            with contextlib.redirect_stdout(output), contextlib.redirect_stderr(errors):
                code = fp.main(["--port", str(server.getsockname()[1]), "--timeout", "5"])
            peer.finish()
        self.assertEqual((code, peer.error), (0, None), errors.getvalue())
        self.assertIn("services", json.loads(output.getvalue()))


if __name__ == "__main__":
    unittest.main()
