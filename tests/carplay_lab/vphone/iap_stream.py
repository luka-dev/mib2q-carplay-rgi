"""Host end of the in-guest CoreAccessories iAP2 byte stream (`usb iap-stream`)."""
import os
from ipaddress import IPv4Address
import secrets
import socket
import struct
import threading
import time

from . import usb

ADDRESS = ("192.168.64.1", 32505)  # Launchpad NAT gateway and Linux vphone0 tap


class IapStream:
    """Raw iAP2 packets to and from iOS accessoryd. No USB device is involved."""

    def __init__(self, seconds=570):
        self.seconds, self.state, self.pending = seconds, {}, bytearray()

    def __enter__(self):
        host = IPv4Address(os.environ.get("VPHONE_IAP_HOST") or ADDRESS[0])
        guest_host = None if host.is_unspecified or str(host) == ADDRESS[0] else str(host)
        nonce = secrets.token_hex(8)
        self.listener = socket.socket()
        self.listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        try:
            self.listener.bind((str(host), ADDRESS[1]))
        except OSError:
            self.listener.close()
            raise
        self.listener.listen(1)
        self.listener.settimeout(.5)

        def helper():
            try:
                self.state["native"] = usb.run("iap-stream", peer_nonce=nonce, peer_seconds=self.seconds,
                                               on_launch=lambda log: self.state.update(launched=time.monotonic()),
                                               iap_host=guest_host)
            except Exception as error:
                self.state["error"] = str(error)

        self.thread = threading.Thread(target=helper)
        self.thread.start()
        deadline = time.monotonic() + 180  # helper build and staging through guest RPC
        while True:
            if "error" in self.state:
                raise RuntimeError(self.state["error"])
            if "launched" in self.state:
                deadline = min(deadline, self.state["launched"] + 40)
            try:
                self.peer = self.listener.accept()[0]
                break
            except socket.timeout:
                if time.monotonic() >= deadline:
                    raise TimeoutError("iAP2 stream helper did not connect")
        self.peer.settimeout(3)
        token = b""
        while len(token) < 16:
            part = self.peer.recv(16 - len(token))
            if not part:
                raise EOFError("iAP2 stream helper closed before its nonce")
            token += part
        if token != nonce.encode():
            raise ValueError("iAP2 stream nonce mismatch")
        self.peer.setblocking(False)
        return self

    def fileno(self):
        return self.peer.fileno()

    def send(self, packet):
        self.peer.setblocking(True)
        self.peer.sendall(struct.pack(">I", len(packet)) + packet)
        self.peer.setblocking(False)

    def receive(self):
        """Return the complete packets that have arrived so far."""
        try:
            while True:
                part = self.peer.recv(65536)
                if not part:
                    raise EOFError("iAP2 stream helper disconnected")
                self.pending += part
        except BlockingIOError:
            pass
        packets = []
        while len(self.pending) >= 4:
            size = struct.unpack(">I", self.pending[:4])[0]
            if not 0 < size <= 8192:
                raise ValueError("invalid iAP2 stream frame")
            if len(self.pending) < 4 + size:
                break
            packets.append(bytes(self.pending[4:4 + size]))
            del self.pending[:4 + size]
        return packets

    def __exit__(self, *exc):
        # EOF makes the helper destroy its endpoint and connection and exit 0.
        for item in (getattr(self, "peer", None), self.listener):
            if item:
                item.close()
        self.thread.join(timeout=30)
