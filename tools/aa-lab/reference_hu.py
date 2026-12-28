"""Minimal reference head unit, used only by tests/test_aa_lab.py.

It shares the codec with fake_phone.py, so it checks session logic, not wire
compatibility. Facts and assumptions: see fake_phone.py (protocol facts from
kamgurgul/mib2q-carplay, which credits wasimlhr and chopinwong01).

SPDX-License-Identifier: GPL-3.0-or-later
"""
import select
import ssl
import struct

import fake_phone as fp
import wireless_bootstrap as wb

MAIN_VIDEO, CLUSTER_VIDEO, CLUSTER_INPUT, NAVIGATION = 3, 64, 65, 12


def discovery_response():
    def sink(display, resolution, ui=None):
        video = fp.pb((1, resolution), (2, 2), (3, 480), (4, 540), (5, 125), (11, ui))
        return fp.pb((1, fp.CODEC_H264), (4, video), (6, display), (7, display))

    insets = fp.pb((1, 270), (2, 270), (3, 240), (4, 240))
    ui = fp.pb((1, insets), (4, 2), (5, 5))
    services = [
        fp.pb((1, MAIN_VIDEO), (3, sink(0, 2))),
        fp.pb((1, CLUSTER_VIDEO), (3, sink(1, 3, ui))),
        fp.pb((1, CLUSTER_INPUT), (4, fp.pb((5, 1)))),
        fp.pb((1, NAVIGATION), (8, b"")),
    ]
    return fp.pb(*[(1, s) for s in services], (2, "aa-lab reference HU"))


class HeadUnit:
    def __init__(self, sock, timeout=5.0, window=4, chunk=fp.MAX_CHUNK):
        self.link = fp.Link(sock, timeout, chunk)
        self.window = window
        self.opened, self.media, self.nav = [], [], []
        self.codec_config = b""
        self.session = self.version = None
        self.outstanding = self.peak = 0
        self.pongs = 0

    def expect(self, message):
        _, got, body = self.link.recv()
        if got != message:
            raise fp.ProtocolError("expected 0x%04x, got 0x%04x" % (message, got))
        return body

    def ack(self):
        self.link.send(CLUSTER_VIDEO, fp.ACK, fp.pb((1, self.session), (2, self.outstanding)))
        self.outstanding = 0

    def serve(self):
        """Run one session until the phone says byebye."""
        link = self.link
        link.send(0, fp.VERSION_REQUEST, struct.pack(">HH", 4, 3))
        major, minor, status = struct.unpack(">HHH", self.expect(fp.VERSION_RESPONSE))
        self.version = (major, minor, status)
        if status:
            return
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        context.check_hostname = False
        context.verify_mode = ssl.CERT_NONE  # lab only: the phone cert is throwaway
        tls = fp.Tls(context, server_side=False)
        data, done = tls.handshake()
        while not done:
            link.send(0, fp.SSL_HANDSHAKE, data)
            data, done = tls.handshake(self.expect(fp.SSL_HANDSHAKE))
        if data:
            link.send(0, fp.SSL_HANDSHAKE, data)
        link.send(0, fp.AUTH_COMPLETE, fp.pb((1, 0)))
        link.tls = tls
        while True:
            if self.outstanding:
                # Hold acks until the window is full or the phone pauses.
                wait = 0.2 if self.outstanding >= self.window else 0.05
                quiet = not select.select([link.sock], [], [], wait)[0]
                if quiet:
                    self.ack()
                    continue
            if self.handle(*link.recv()):
                return

    def handle(self, channel, message, body):
        link = self.link
        if channel == 0:
            if message == fp.DISCOVERY_REQUEST:
                link.send(0, fp.PING_REQUEST, fp.pb((1, 1)))
                link.send(0, fp.DISCOVERY_RESPONSE, discovery_response())
            elif message == fp.PING_RESPONSE:
                self.pongs += 1
            elif message == fp.BYEBYE_REQUEST:
                link.send(0, fp.BYEBYE_RESPONSE)
                return True
        elif message == fp.OPEN_REQUEST:
            self.opened.append(fp.pb_get(body, 2))
            link.send(channel, fp.OPEN_RESPONSE, fp.pb((1, 0)), control=True)
        elif channel == NAVIGATION:
            self.nav.append((message, body))
        elif message == fp.SETUP:
            link.send(channel, fp.CONFIG, fp.pb((1, 2), (2, self.window), (3, 0)))
            link.send(channel, fp.FOCUS, fp.pb((1, 1), (2, 0)))
        elif message == fp.START:
            self.session = fp.pb_get(body, 1)
        elif message == fp.CODEC_CONFIG:
            self.codec_config = body
        elif message == fp.MEDIA_DATA:
            self.media.append((struct.unpack(">Q", body[:8])[0], body[8:]))
            self.outstanding += 1
            self.peak = max(self.peak, self.outstanding)
        return False


def wireless(sock, ssid, password, ip="10.0.0.1", port=5277, timeout=5.0):
    """Head-unit side of the bootstrap; returns (start status, connection status)."""
    import time
    deadline = time.monotonic() + timeout
    sock.settimeout(timeout)
    sock.sendall(wb.encode(wb.WIFI_START_REQUEST, fp.pb((1, ip), (2, port))))
    wb.receive(sock, wb.WIFI_INFO_REQUEST, deadline)
    info = fp.pb((1, ssid), (2, password), (3, "02:00:00:00:00:01"), (4, 8), (5, 0))
    sock.sendall(wb.encode(wb.WIFI_INFO_RESPONSE, info))
    started = fp.pb_get(wb.receive(sock, wb.WIFI_START_RESPONSE, deadline), 3)
    connected = fp.pb_get(wb.receive(sock, wb.WIFI_CONNECTION_STATUS, deadline), 1)
    return started, connected
