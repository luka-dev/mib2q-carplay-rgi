from concurrent.futures import ThreadPoolExecutor
import io
import json
import os
from pathlib import Path
import socket
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import MagicMock, call, patch

from tests.carplay_lab.common import qnx_receiver
from tests.carplay_lab.vphone import ethernet, iap_stream, lab, wireless_link


def http_response(value, status="200 OK"):
    body = json.dumps(value).encode()
    return f"HTTP/1.1 {status}\r\nContent-Length: {len(body)}\r\n\r\n".encode() + body


class LinuxLabTests(unittest.TestCase):
    def setUp(self):
        self.settings = lab.profile()
        directory = self.enterContext(tempfile.TemporaryDirectory())
        self.vm = Path(directory) / self.settings["machine"]
        self.vm.mkdir()
        self.enterContext(patch.object(lab, "LINUX_VM", self.vm))
        self.enterContext(patch.object(lab, "sys", SimpleNamespace(platform="linux")))
        self.enterContext(patch.dict(os.environ, {"VSOCK_DIR": directory}, clear=True))

    @unittest.skipUnless(hasattr(socket, "AF_VSOCK"), "Linux vsock socket constants required")
    def test_default_file_and_explicit_cid(self):
        self.assertEqual(lab._linux_cid(), 3)
        (self.vm / "cid").write_text("47\n")
        self.assertEqual(lab._linux_cid(), 47)
        with patch.dict(os.environ, {"VPHONE_CID": "49"}):
            self.assertEqual(lab._linux_cid(), 49)
        for invalid in ("", "2", str(socket.VMADDR_CID_ANY), "not-numeric"):
            with self.subTest(invalid=invalid), patch.dict(os.environ, {"VPHONE_CID": invalid}):
                with self.assertRaises(ValueError):
                    lab._linux_cid()

    @unittest.skipUnless(hasattr(socket, "AF_VSOCK"), "Linux vsock socket constants required")
    def test_af_vsock_raises_credit_before_connect_and_preserves_error_message(self):
        connection = MagicMock()
        connection.__enter__.return_value = connection
        connection.makefile.return_value = io.BytesIO(http_response(
            {"error": {"code": "bad_request", "message": "missing path"}}, "400 Bad Request"))
        with patch.object(socket, "socket", return_value=connection) as create:
            with self.assertRaisesRegex(RuntimeError, "missing path"):
                lab.client("guest", "rpc", self.settings["machine"], "files.read", "{}")
        create.assert_called_once_with(socket.AF_VSOCK, socket.SOCK_STREAM)
        credit = 4 * 1024**2
        self.assertEqual(connection.method_calls[:4], [
            call.settimeout(30),
            call.setsockopt(socket.AF_VSOCK, socket.SO_VM_SOCKETS_BUFFER_MAX_SIZE, credit),
            call.setsockopt(socket.AF_VSOCK, socket.SO_VM_SOCKETS_BUFFER_SIZE, credit),
            call.connect((3, 1339)),
        ])
        connection.shutdown.assert_not_called()

    @unittest.skipUnless(hasattr(socket, "AF_VSOCK"), "Linux vsock socket constants required")
    def test_unix_vsock_handshake_and_launchpad_rpc_compatibility(self):
        parameters = {"path": "/var/tmp/café", "content": "x" * (300 * 1024)}
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as listener, ThreadPoolExecutor(1) as pool:
            listener.bind(str(self.vm.parent / "3.sock"))
            listener.listen(1)
            listener.settimeout(3)

            def serve():
                with listener.accept()[0] as peer, peer.makefile("rb") as request:
                    peer.settimeout(3)
                    self.assertEqual(request.readline(), b"CONNECT 1339\n")
                    peer.sendall(b"OK ")
                    peer.sendall(b"32963\n")
                    self.assertEqual(request.readline(), b"POST /v1/rpc HTTP/1.1\r\n")
                    headers = {}
                    for line in iter(request.readline, b"\r\n"):
                        self.assertTrue(line)
                        name, value = line.split(b":", 1)
                        headers[name] = value.strip()
                    self.assertEqual(headers[b"Host"], b"localhost")
                    self.assertEqual(headers[b"Content-Type"], b"application/json")
                    self.assertEqual(json.loads(request.read(int(headers[b"Content-Length"]))),
                                     {"method": "files.write", "params": parameters, "id": 1})
                    peer.sendall(http_response({"type": "response", "id": 1, "result": {"written": True}}))
                    # The client must finish when it has read Content-Length.
                    self.assertEqual(request.read(1), b"")

            server = pool.submit(serve)
            reply = lab.client("guest", "rpc", self.settings["machine"], "files.write",
                               json.dumps(parameters), "--root", str(lab.LIBRARY))
            server.result()
        self.assertEqual(reply, {"ok": True, "result": {"written": True}})

    @unittest.skipUnless(hasattr(socket, "AF_VSOCK"), "Linux vsock socket constants required")
    def test_require_machine_and_batch_pin_cid(self):
        (self.vm / "ecid").write_text("0x0123456789abcdef\n")
        health = {"status": "ok", "ios": self.settings["ios"]}
        with patch.object(lab, "_vphoned", side_effect=[health] + [{"result": {}}] * 3) as vphoned:
            with lab.rpc_batch(self.settings) as machine, patch.dict(os.environ, {"VPHONE_CID": "47"}):
                self.assertEqual(machine["udid"], "0000FE01-0123456789ABCDEF")
                self.assertEqual(machine["state"], "running")
                lab.rpc(self.settings, "services.status", {"label": "test"})
                lab.rpc(self.settings, "logs.syslog", {"seconds": 2})
                lab.client("guest", "unlock", *lab.machine_arguments(self.settings))
                with self.assertRaisesRegex(RuntimeError, "different profile"):
                    lab.rpc(dict(self.settings, machine="other"), "device.info")
            self.assertEqual(vphoned.call_args_list[0], call(3, "GET", "/v1/health", 10))
            self.assertEqual([args.args[0] for args in vphoned.call_args_list], [3] * 4)
            self.assertEqual([json.loads(args.args[4])["method"] for args in vphoned.call_args_list[1:]],
                             ["services.status", "logs.syslog", "screen.unlock"])
        with patch.object(lab, "_vphoned", return_value={"status": "ok", "ios": "wrong"}):
            with self.assertRaisesRegex(RuntimeError, "unexpected iOS version"):
                lab.require_machine(self.settings, "running")


class LinuxIOTests(unittest.TestCase):
    def test_discovery_uses_vphone0_or_the_configured_interface(self):
        with patch.object(ethernet, "sys", SimpleNamespace(platform="linux")), \
                patch.object(ethernet, "_linux_usb_ncm", return_value=None), \
                patch.dict(os.environ, {}, clear=True), \
                patch.object(socket, "if_nametoindex", return_value=8) as index:
            default = ethernet.discovery("guest")
            self.assertEqual(default["interface"], "vphone0")
            index.assert_called_once_with("vphone0")
            with patch.object(ethernet, "_linux_usb_ncm", return_value="enu1i1"):
                ncm = ethernet.discovery("guest")
                self.assertEqual(ncm["interface"], "enu1i1")
            with patch.dict(os.environ, {"VPHONE_NET_IFACE": "lab-br"}):
                chosen = ethernet.discovery("guest")
                self.assertEqual(chosen["interface"], "lab-br")
                self.assertEqual(chosen["interface_index"], 8)
                index.side_effect = OSError("unknown interface")
                with self.assertRaisesRegex(RuntimeError, "lab-br"):
                    ethernet.discovery("guest")

    def test_iap_stream_binds_and_passes_the_override_to_the_guest(self):
        stream = iap_stream.IapStream()

        def helper(action, *, peer_nonce, iap_host, on_launch, peer_seconds):
            self.assertEqual(action, "iap-stream")
            self.assertEqual(iap_host, "127.0.0.1")
            self.assertEqual(stream.listener.getsockname()[0], iap_host)
            on_launch("helper.log")
            with socket.create_connection(stream.listener.getsockname(), timeout=2) as peer:
                peer.sendall(peer_nonce.encode())

        with patch.dict(os.environ, {"VPHONE_IAP_HOST": "127.0.0.1"}), \
                patch.object(iap_stream, "ADDRESS", ("192.168.64.1", 0)), \
                patch.object(iap_stream.usb, "run", side_effect=helper):
            with stream:
                self.assertGreaterEqual(stream.fileno(), 0)
        self.assertNotIn("error", stream.state)

    def test_linux_wireless_frame_filter_and_qnx_command(self):
        qnx_mac = bytes.fromhex("405400123456")
        phone_mac = bytes.fromhex("525400aabb01")
        bcast = b"\xff" * 6
        mcast = bytes.fromhex("01005e0000fb")
        other = bytes.fromhex("123456789abc")
        self.assertTrue(wireless_link.should_forward_to_qnx(qnx_mac + phone_mac + b"\x08\x00", qnx_mac))
        self.assertTrue(wireless_link.should_forward_to_qnx(bcast + phone_mac + b"\x08\x06", qnx_mac))
        self.assertTrue(wireless_link.should_forward_to_qnx(mcast + phone_mac + b"\x08\x00", qnx_mac))
        self.assertFalse(wireless_link.should_forward_to_qnx(bcast + qnx_mac + b"\x08\x06", qnx_mac))
        self.assertFalse(wireless_link.should_forward_to_qnx(other + phone_mac + b"\x08\x00", qnx_mac))
        with tempfile.TemporaryDirectory() as directory:
            out = Path(directory)
            (out / "build-record.json").write_text(json.dumps({"native_api_daemon": True}))
            with patch.object(qnx_receiver, "OUT", out):
                cmd = qnx_receiver.command("linux")
            self.assertIn("socket,id=n0,listen=127.0.0.1:32501", cmd)
            self.assertIn("usb-net,netdev=n0,mac=40:54:00:12:34:56", cmd)
