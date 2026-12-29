"""No static directory serving, general proxy, multipart paths or phone control RPC."""
from http.server import BaseHTTPRequestHandler
import json
from pathlib import Path
import socket
import socketserver
import subprocess
import threading

from manager import ERRORS, public
from media import LIMIT, Refused

HERE = Path(__file__).resolve().parent
MIME = {"css": "text/css", "js": "text/javascript", "html": "text/html"}


class Listener(socketserver.ThreadingTCPServer):
    daemon_threads = True
    allow_reuse_address = True
    request_queue_size = 8

    def __init__(self, address, manager, session=None, *, java=False):
        self.manager, self.session = manager, session
        self.slots = threading.BoundedSemaphore(8)
        self.peers = set()
        self.peers_lock = threading.Lock()
        self.current = threading.local()
        super().__init__(address, JavaControl if java else Request)
        self.origin = "http://%s:%s" % self.server_address
        self.worker = threading.Thread(target=self.serve_forever, args=(0.05,), daemon=True)
        self.worker.start()

    def process_request(self, request, client_address):
        if not self.slots.acquire(False):
            self.shutdown_request(request)
            return
        request.settimeout(8)
        with self.peers_lock:
            self.peers.add(request)
        super().process_request(request, client_address)

    def process_request_thread(self, request, client_address):
        self.current.request = request
        try:
            super().process_request_thread(request, client_address)
        finally:
            with self.peers_lock:
                self.peers.discard(request)
            self.slots.release()

    def close(self):
        self.shutdown()
        self.server_close()
        self.worker.join()
        # Wake partial headers and slow uploads, including a peer that connected
        # before cancellation. Only the closing request can finish its reply.
        with self.peers_lock:
            for peer in self.peers:
                if peer is not getattr(self.current, "request", None):
                    try:
                        peer.shutdown(socket.SHUT_RDWR)
                    except OSError:
                        pass


def phone_listener(ip):
    def start(manager, session):
        return Listener((ip, 0), manager, session)
    return start


class Request(BaseHTTPRequestHandler):
    server_version = "UpdateLab"
    sys_version = ""

    def log_message(self, *args):
        pass  # never log codes, URL fragments, tokens or local paths

    def handle(self):
        try:
            super().handle()
        except (ConnectionError, TimeoutError):
            pass  # client disconnected or its session was closed

    def _respond(self, data, mime="application/json", status=200):
        if not isinstance(data, bytes):
            data = json.dumps(data).encode()
        self.send_response(status)
        self.send_header("Content-Type", mime)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Connection", "close")
        self.send_header("Cache-Control", "no-store")
        self.send_header("Referrer-Policy", "same-origin")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.send_header("Cross-Origin-Resource-Policy", "same-origin")
        self.send_header("Content-Security-Policy",
                         "default-src 'self'; connect-src 'self' https://api.github.com; "
                         "frame-ancestors 'none'; form-action 'none'; base-uri 'none'; "
                         "style-src 'self' 'unsafe-inline'; img-src 'self' data:; object-src 'none'")
        self.end_headers()
        self.wfile.write(data)

    def _header(self, name):
        values = self.headers.get_all(name, [])
        if len(values) > 1:
            raise Refused("Duplicate header")
        return values[0] if values else ""

    def _json(self):
        if self.mime != "application/json" or not 1 <= self.size <= 1024:
            raise Refused("Expected a small JSON request")
        data = json.loads(self.rfile.read(self.size))
        if not isinstance(data, dict) or any(type(v) is not str for v in data.values()):
            raise Refused("Expected a string map")
        return data

    def _route(self):
        host = self._header("Host")
        origin = self._header("Origin")
        if self.server.origin != "http://" + host or (
            (self.command == "POST" or origin) and origin != self.server.origin
        ):
            raise Refused("Wrong origin")
        if "Transfer-Encoding" in self.headers or "Expect" in self.headers:
            raise Refused("Use a fixed request length")
        length = self._header("Content-Length") or "0"
        if len(length) > 8 or not length.isascii() or not length.isdecimal():
            raise Refused("Bad request length")
        self.size = int(length)
        self.mime = self._header("Content-Type").split(";")[0].strip().lower()
        manager, session = self.server.manager, self.server.session
        page = "phone" if session else "mmi"
        token = self._header("X-Session")
        if self.command == "GET":
            if self.size:
                raise Refused("Unexpected body")
            name = self.path[1:] if self.path != "/" else page + ".html"
            if name in (page + ".html", page + ".js", "style.css", "ui.js", "messages.js"):
                data = (HERE / "web" / name).read_bytes()
                return self._respond(data, MIME[name.split(".")[-1]] + "; charset=utf-8")
            if self.path == "/api/state":
                state = manager.phone(session, token, "state") if session else manager.state()
                return self._respond(state)
            if session and self.path == "/api/sample":
                return self._respond(manager.phone(session, token, "sample"), "application/zip")
            if not session and self.path.startswith("/qr.svg?"):
                state = manager.state()
                if not state["url"] or self.path.split("?", 1)[1] != state["nonce"]:
                    raise Refused("Pairing expired")
                return self._respond(qr(state["url"]), "image/svg+xml")
        elif not session and self.path == "/api/command":
            data = self._json()
            return self._respond(manager.command(
                data["command"], data["nonce"], background=data.get("async") == "1"))
        elif session:
            if self.path == "/api/pair":
                return self._respond(manager.pair(session, self._json()["code"]))
            if self.path == "/api/cancel":
                self._json()
                return self._respond(manager.phone(session, token, "cancel"))
            if self.path == "/api/upload":
                if self.mime != "application/octet-stream" or not 0 < self.size <= LIMIT:
                    raise Refused("Expected a bounded binary transfer")
                return self._respond(manager.upload(session, token, self.size, self.rfile.read1))
        self._respond({"error": "Not found"}, status=404)

    def do_GET(self):
        self.close_connection = True
        try:
            self._route()
        except (ConnectionError, TimeoutError):
            return
        except ERRORS as exc:
            self._respond({"error": public(exc)}, status=403)
        except (ValueError, KeyError, RecursionError):
            self._respond({"error": "Malformed request"}, status=400)

    do_POST = do_GET


def qr(url):
    try:
        # macOS only. Text address and PIN remain usable without Core Image.
        return subprocess.run(["/usr/bin/swift", HERE / "qr.swift"], timeout=20,
                              input=(url + "\n").encode(), check=True,
                              stdout=subprocess.PIPE, stderr=subprocess.DEVNULL).stdout
    except (OSError, subprocess.SubprocessError) as exc:
        raise Refused("QR unavailable. Use the address and code") from exc


class JavaControl(socketserver.StreamRequestHandler):
    """Optional loopback interface for J9 tests, never opened on a Wi-Fi address."""

    def handle(self):
        raw = self.rfile.readline(161)
        if len(raw) > 160 or not raw.endswith(b"\n") or not raw.isascii():
            return
        command = raw.decode("ascii").rstrip("\r\n")
        manager = self.server.manager
        if command == "STATE":
            result = manager.state()
            result["accepted"] = False
        else:
            action, _, nonce = command.rpartition(" ")
            if action.split(" ", 1)[0] not in (
                    "SD", "SELECT", "OPEN", "PAIR", "CHECK", "INSTALL",
                    "HISTORY", "RESULT", "ROLLBACK", "CANCEL"):
                return
            try:
                result = manager.command(action, nonce, background=True)
                result["accepted"] = True
            except Refused as exc:
                result = manager.state()
                result["message"] = str(exc)
                result["accepted"] = False
        lines = []
        for field, value in result.items():
            if field == "items":
                lines.extend("item=" + item["id"] + " " + item["label"] for item in value)
            elif field == "history":
                lines.extend("history=" + line for line in value)
            elif isinstance(value, bool):
                lines.append(f"{field}={int(value)}")
            elif isinstance(value, (str, int)):
                lines.append(f"{field}={value}")
        self.wfile.write(("\n".join(lines) + "\n\n").encode("ascii"))
