#!/usr/bin/env python3
"""Fake Android Auto phone (GAL/AAP phone side over TCP) for head-unit lab tests.

Protocol facts taken from kamgurgul/mib2q-carplay (which credits wasimlhr and
chopinwong01): version message layout, TLS 1.2 over GAL, media and navigation
message ids, navigation protobuf fields, display id/type and UiConfig fields.
Everything marked "ASSUMPTION" below is not in that code: it follows the publicly
known AAP layout and has not been checked against a real head unit or phone.

SPDX-License-Identifier: GPL-3.0-or-later
"""
import argparse
import json
import os
import select
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import time

# ASSUMPTION: frame header flags and layout (channel, flags, u16 length, then u32
# total on the first fragment of a multi-frame message). Total is plaintext length.
FIRST, LAST, CONTROL, ENCRYPTED = 1, 2, 4, 8
MAX_CHUNK = 0x4000               # plaintext per frame (ASSUMPTION)
MAX_MESSAGE = 4 * 1024 * 1024    # local safety limits
MAX_PARTIAL = 2 * MAX_MESSAGE

# Control channel 0. 1/2 are in the reference; the rest are ASSUMPTIONS.
VERSION_REQUEST, VERSION_RESPONSE, SSL_HANDSHAKE, AUTH_COMPLETE = 1, 2, 3, 4
DISCOVERY_REQUEST, DISCOVERY_RESPONSE, OPEN_REQUEST, OPEN_RESPONSE = 5, 6, 7, 8
PING_REQUEST, PING_RESPONSE, BYEBYE_REQUEST, BYEBYE_RESPONSE = 0x0B, 0x0C, 0x0F, 0x10
# Media channel. DATA, CODEC_CONFIG, SETUP, START, STOP are in the reference;
# CONFIG, ACK and FOCUS numbers are ASSUMPTIONS.
MEDIA_DATA, CODEC_CONFIG = 0x0000, 0x0001
SETUP, START, STOP, CONFIG, ACK, FOCUS = 0x8000, 0x8001, 0x8002, 0x8003, 0x8004, 0x8008
# Navigation channel (reference).
NAV_STATUS, NAV_STATE, NAV_POSITION = 0x8003, 0x8006, 0x8007
NAV_STATUSES = {"unavailable": 0, "active": 1, "inactive": 2, "rerouting": 3}
CODEC_H264 = 3
FAILURES = ("drop-handshake", "stall", "truncate", "refuse-version")


class ProtocolError(Exception):
    pass


# ---- minimal protobuf --------------------------------------------------------

def varint(value):
    value &= (1 << 64) - 1
    out = bytearray()
    while value >= 0x80:
        out.append(value & 0x7F | 0x80)
        value >>= 7
    out.append(value)
    return bytes(out)


def pb(*fields):
    """pb((1, 5), (2, "text"), (3, b"sub")) -> protobuf bytes; None values are skipped."""
    out = bytearray()
    for number, value in fields:
        if value is None:
            continue
        if isinstance(value, int):
            out += varint(number << 3) + varint(value)
        else:
            raw = value.encode() if isinstance(value, str) else value
            out += varint(number << 3 | 2) + varint(len(raw)) + raw
    return bytes(out)


def _read_varint(data, pos):
    value = 0
    for shift in range(0, 70, 7):
        if pos >= len(data):
            break
        byte = data[pos]
        pos += 1
        value |= (byte & 0x7F) << shift
        if not byte & 0x80:
            return value, pos
    raise ProtocolError("bad varint")


def pb_parse(data):
    """Return [(field, int or bytes)]; raises ProtocolError on anything malformed."""
    fields, pos = [], 0
    while pos < len(data):
        tag, pos = _read_varint(data, pos)
        number, wire = tag >> 3, tag & 7
        if not number:
            raise ProtocolError("protobuf field 0")
        if wire == 0:
            value, pos = _read_varint(data, pos)
        else:
            if wire == 2:
                size, pos = _read_varint(data, pos)
            elif wire in (1, 5):
                size = 8 if wire == 1 else 4
            else:
                raise ProtocolError("unsupported wire type %d" % wire)
            if size > len(data) - pos:
                raise ProtocolError("truncated protobuf field")
            value, pos = bytes(data[pos:pos + size]), pos + size
        fields.append((number, value))
    return fields


def pb_get(data, number, default=None):
    return next((v for n, v in reversed(pb_parse(data)) if n == number), default)


# ---- service discovery -> JSON ----------------------------------------------

def _named(data, schema):
    """schema: field -> (name, sub-schema or None/str, repeated). Unknown fields are kept."""
    out = {}
    for number, value in pb_parse(data):
        name, sub, repeated = schema.get(number, ("field_%d" % number, None, False))
        if isinstance(value, bytes):
            if isinstance(sub, dict):
                value = _named(value, sub)
            elif sub == "str":
                value = value.decode("utf-8", "replace")
            else:
                value = {"hex": value.hex()}
        if repeated or (number not in schema and name in out):
            previous = out.get(name, [])
            out[name] = (previous if isinstance(previous, list) else [previous]) + [value]
        else:
            out[name] = value
    return out


def _fields(**items):
    return {int(k[1:]): (v if isinstance(v, tuple) else (v, None, False)) for k, v in items.items()}


_INSETS = _fields(f1="top", f2="bottom", f3="left", f4="right")
# UiConfig 1..5 and VideoConfiguration 11 are from the reference; VideoConfiguration
# 1..5 names are ASSUMPTIONS.
_UI = _fields(f1=("margins", _INSETS, False), f2=("content_insets", _INSETS, False),
              f3=("stable_insets", _INSETS, False), f4="theme", f5=("car_ui_elements", None, True))
_VIDEO = _fields(f1="resolution", f2="frame_rate", f3="width_margin", f4="height_margin",
                 f5="density", f11=("ui_config", _UI, False))
# display_id 6 / display_type 7 are from the reference; 1 and 4 are ASSUMPTIONS.
_SINK = _fields(f1="codec", f4=("video_configs", _VIDEO, True), f6="display_id", f7="display_type")
_INPUT = _fields(f5="display_id")
# Service id 1 and input_source 4 are from the reference; 3 and 8 are ASSUMPTIONS.
_SERVICE = _fields(f1="id", f3=("media_sink", _SINK, False), f4=("input_source", _INPUT, False),
                   f8=("navigation_status", {}, False))


def decode_discovery(body):
    return _named(body, {1: ("services", _SERVICE, True)})


def find_video(discovery, display):
    """Service id of the H.264 sink for 'cluster' (display_type 1) or 'main' (0 / absent)."""
    wanted = 1 if display == "cluster" else 0
    for service in discovery.get("services", []):
        sink = service.get("media_sink")
        if sink is not None and "video_configs" in sink and sink.get("display_type", 0) == wanted:
            return service["id"]
    raise ProtocolError("head unit advertises no %s video display" % display)


def find_navigation(discovery):
    for service in discovery.get("services", []):
        if "navigation_status" in service:
            return service["id"]
    raise ProtocolError("head unit advertises no navigation status service")


# ---- framing and TLS ---------------------------------------------------------

def encode_frames(channel, data, control=False, encrypt=None, chunk=MAX_CHUNK):
    """Yield wire frames for one message (data = u16 message id + body)."""
    if not data or len(data) > MAX_MESSAGE:
        raise ProtocolError("message size out of range")
    for offset in range(0, len(data), chunk):
        part = data[offset:offset + chunk]
        flags = (CONTROL if control else 0) | (FIRST if offset == 0 else 0)
        flags |= LAST if offset + chunk >= len(data) else 0
        if encrypt:
            part, flags = encrypt(part), flags | ENCRYPTED
        head = struct.pack(">BBH", channel, flags, len(part))
        if flags & (FIRST | LAST) == FIRST:
            head += struct.pack(">I", len(data))
        yield head + part


class Assembler:
    """Bounded per-channel reassembly of plaintext fragments."""

    def __init__(self, limit=MAX_MESSAGE):
        self.limit, self.partial = limit, {}

    def feed(self, channel, flags, total, part):
        kind = flags & (CONTROL | ENCRYPTED)
        if flags & FIRST:
            if channel in self.partial:
                raise ProtocolError("new first fragment inside a message")
            if flags & LAST:
                if len(part) > self.limit:
                    raise ProtocolError("message too large")
                return part
            if total > self.limit or sum(p[0] for p in self.partial.values()) + total > MAX_PARTIAL:
                raise ProtocolError("message too large")
            self.partial[channel] = (total, kind, bytearray())
        elif channel not in self.partial:
            raise ProtocolError("continuation without first fragment")
        total, first_kind, buffer = self.partial[channel]
        buffer += part
        if kind != first_kind or len(buffer) > total or not part:
            raise ProtocolError("inconsistent fragment")
        if not flags & LAST:
            return None
        del self.partial[channel]
        if len(buffer) != total:
            raise ProtocolError("message shorter than announced")
        return bytes(buffer)


class Tls:
    """TLS over memory BIOs; records travel inside GAL messages and frames."""

    def __init__(self, context, server_side):
        self.incoming, self.outgoing = ssl.MemoryBIO(), ssl.MemoryBIO()
        self.object = context.wrap_bio(self.incoming, self.outgoing, server_side=server_side)

    def handshake(self, data=b""):
        """Feed peer bytes; return (bytes to send, finished)."""
        self.incoming.write(data)
        try:
            self.object.do_handshake()
            done = True
        except ssl.SSLWantReadError:
            done = False
        return self.outgoing.read(), done

    def encrypt(self, data):
        self.object.write(data)
        return self.outgoing.read()

    def decrypt(self, data):
        self.incoming.write(data)
        out = bytearray()
        try:
            while True:
                part = self.object.read(65536)
                if not part:
                    break
                out += part
        except ssl.SSLWantReadError:
            pass
        return bytes(out)


def server_context():
    """TLS server context with a throwaway self-signed certificate (openssl CLI)."""
    with tempfile.TemporaryDirectory() as folder:
        key, cert = os.path.join(folder, "key.pem"), os.path.join(folder, "cert.pem")
        subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
                        "-subj", "/CN=aa-lab-fake-phone", "-keyout", key, "-out", cert],
                       check=True, capture_output=True, timeout=30)
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.minimum_version = context.maximum_version = ssl.TLSVersion.TLSv1_2
        context.load_cert_chain(cert, key)
    return context


class Link:
    """Messages over a stream socket, with a per-operation timeout."""

    def __init__(self, sock, timeout=10.0, chunk=MAX_CHUNK):
        sock.settimeout(timeout)
        self.sock, self.timeout, self.chunk = sock, timeout, chunk
        self.tls, self.assembler = None, Assembler()

    def read(self, size):
        data, deadline = bytearray(), time.monotonic() + self.timeout
        while len(data) < size:
            left = deadline - time.monotonic()
            if left <= 0:
                raise TimeoutError("timed out inside a frame")
            self.sock.settimeout(left)
            part = self.sock.recv(size - len(data))
            if not part:
                raise ProtocolError("connection closed" + (" inside a frame" if data else ""))
            data += part
        self.sock.settimeout(self.timeout)
        return bytes(data)

    def send(self, channel, message, body=b"", control=False):
        # Everything after the handshake is encrypted (ASSUMPTION).
        encrypt = self.tls.encrypt if self.tls else None
        data = struct.pack(">H", message) + body
        for frame in encode_frames(channel, data, control, encrypt, self.chunk):
            self.sock.sendall(frame)

    def recv(self):
        """Return (channel, message id, body)."""
        while True:
            channel, flags, size = struct.unpack(">BBH", self.read(4))
            total = struct.unpack(">I", self.read(4))[0] if flags & (FIRST | LAST) == FIRST else 0
            if flags & ~(FIRST | LAST | CONTROL | ENCRYPTED):
                raise ProtocolError("unknown frame flags")
            part = self.read(size)
            if flags & ENCRYPTED:
                if not self.tls:
                    raise ProtocolError("encrypted frame before TLS")
                try:
                    part = self.tls.decrypt(part)
                except ssl.SSLError as error:
                    raise ProtocolError("TLS decrypt failed") from error
            data = self.assembler.feed(channel, flags, total, part)
            if data is not None:
                if len(data) < 2:
                    raise ProtocolError("message without id")
                message = struct.unpack(">H", data[:2])[0]
                # ASSUMPTION: some head units leave pings in cleartext; nothing else may be.
                ping = channel == 0 and message in (PING_REQUEST, PING_RESPONSE)
                if self.tls and not flags & ENCRYPTED and not ping:
                    raise ProtocolError("cleartext message after TLS")
                return channel, message, data[2:]


# ---- H.264 and navigation ----------------------------------------------------

def split_h264(data):
    """Annex-B -> (codec config = leading SPS/PPS, [access units])."""
    starts, pos = [], data.find(b"\x00\x00\x01")
    while pos >= 0:
        starts.append((pos - 1 if pos and data[pos - 1] == 0 else pos, pos + 3))
        pos = data.find(b"\x00\x00\x01", pos + 3)
    if not starts:
        raise ProtocolError("not an Annex-B H.264 stream")
    config, units, current, has_picture = b"", [], b"", False
    for index, (begin, payload) in enumerate(starts):
        end = starts[index + 1][0] if index + 1 < len(starts) else len(data)
        if payload >= end:
            continue
        nal, kind = data[begin:end], data[payload] & 0x1F
        if kind in (7, 8) and not units and not current:
            config += nal
            continue
        picture = kind in (1, 5)
        new_picture = picture and payload + 1 < end and data[payload + 1] & 0x80
        if has_picture and (kind in (6, 7, 8, 9) or new_picture):
            units.append(current)
            current, has_picture = b"", False
        current += nal
        has_picture |= picture
    if current:
        units.append(current)
    return config, units


def nav_message(step):
    """One scenario step -> (message id, body)."""
    if "status" in step:
        return NAV_STATUS, pb((1, NAV_STATUSES[step["status"]]))
    if "turn" in step:
        turn = step["turn"]
        maneuver = pb((1, turn.get("type", 0)), (2, turn.get("exit")), (3, turn.get("angle")))
        lanes = [(3, pb(*[(1, pb((1, shape), (2, int(hl)))) for shape, hl in lane]))
                 for lane in turn.get("lanes", [])]
        road = pb((1, turn["road"])) if "road" in turn else None
        fields = [(1, pb((1, maneuver), (2, road), *lanes))]
        if "destination" in turn:
            fields.append((2, pb((1, turn["destination"]))))
        return NAV_STATE, pb(*fields)
    if "distance" in step:
        item = step["distance"]
        distance = pb((1, item["meters"]), (2, item.get("display")), (3, item.get("unit")))
        fields = [(1, pb((1, distance), (2, item.get("seconds", 0))))]
        if "destination_meters" in item:
            fields.append((2, pb((1, pb((1, item["destination_meters"]))),
                                 (3, item.get("destination_seconds")))))
        if "road" in item:
            fields.append((3, pb((1, item["road"]))))
        return NAV_POSITION, pb(*fields)
    raise ValueError("scenario step needs status, turn or distance")


# ---- the phone ---------------------------------------------------------------

class Phone:
    def __init__(self, sock, context, *, timeout=10.0, fail=None, stall_seconds=30.0,
                 version=(1, 7), chunk=MAX_CHUNK):
        self.link, self.context = Link(sock, timeout, chunk), context
        self.fail, self.stall_seconds, self.version = fail, stall_seconds, version
        self.byebye = False
        self.session, self.unacked, self.video_channel = 1, 0, None

    def receive(self):
        """Next message; pings, byebye and media acks are handled here."""
        channel, message, body = self.link.recv()
        if channel == 0 and message == PING_REQUEST:
            self.link.send(0, PING_RESPONSE, body)
        elif channel == 0 and message == BYEBYE_REQUEST:
            self.link.send(0, BYEBYE_RESPONSE)
            self.byebye = True
            raise ProtocolError("head unit said byebye")
        elif channel == self.video_channel and message == ACK:
            count = pb_get(body, 2, 1)
            if pb_get(body, 1) != self.session or not 0 < count <= self.unacked:
                raise ProtocolError("unexpected media ack")
            self.unacked -= count
        return channel, message, body

    def expect(self, channel, message):
        # Other traffic (focus, unknown services) is skipped, but not forever.
        for _ in range(64):
            got_channel, got, body = self.receive()
            if (got_channel, got) == (channel, message):
                return body
        raise ProtocolError("expected message 0x%04x on channel %d" % (message, channel))

    def idle(self, seconds):
        """Wait, while still answering what the head unit sends (pings, acks)."""
        deadline = time.monotonic() + seconds
        while True:
            left = max(0, deadline - time.monotonic())
            if not select.select([self.link.sock], [], [], left)[0]:
                return
            self.receive()

    def connect(self):
        """Version, TLS, auth and service discovery. Returns decoded discovery or None."""
        body = self.expect(0, VERSION_REQUEST)
        if len(body) < 4:
            raise ProtocolError("short version request")
        status = 0xFFFF if self.fail == "refuse-version" else 0  # ASSUMPTION: nonzero refuses
        self.link.send(0, VERSION_RESPONSE, struct.pack(">HHH", *self.version, status))
        if status:
            return None
        if self.fail == "stall":
            time.sleep(self.stall_seconds)
            return None
        tls, done = Tls(self.context, server_side=True), False
        while not done:
            data = self.expect(0, SSL_HANDSHAKE)
            if self.fail == "drop-handshake":
                return None
            if self.fail == "truncate":
                self.link.sock.sendall(struct.pack(">BBH", 0, FIRST | LAST, 100) + bytes(10))
                return None
            reply, done = tls.handshake(data)
            if reply:
                self.link.send(0, SSL_HANDSHAKE, reply)
        if pb_get(self.expect(0, AUTH_COMPLETE), 1, 0) != 0:
            raise ProtocolError("head unit reported authentication failure")
        self.link.tls = tls
        # ASSUMPTION: field 4 is the device name.
        self.link.send(0, DISCOVERY_REQUEST, pb((4, "aa-lab fake phone")))
        return decode_discovery(self.expect(0, DISCOVERY_RESPONSE))

    def open(self, service):
        if not 0 < service < 256:
            raise ProtocolError("service id cannot be a channel")
        # ASSUMPTIONS: channel = service id; request {1: priority, 2: service}; status 0 = ok.
        self.link.send(service, OPEN_REQUEST, pb((1, 0), (2, service)), control=True)
        if pb_get(self.expect(service, OPEN_RESPONSE), 1, 0) != 0:
            raise ProtocolError("channel open refused for service %d" % service)
        return service

    def play(self, service, stream, fps=30):
        config, units = split_h264(stream)
        channel = self.video_channel = self.open(service)
        self.link.send(channel, SETUP, pb((1, CODEC_H264)))
        reply = self.expect(channel, CONFIG)
        # ASSUMPTION: {1: status (2 = ready, per reference), 2: max unacked, 3: config index}.
        window, index = pb_get(reply, 2, 1), pb_get(reply, 3, 0)
        if pb_get(reply, 1) != 2 or not 0 < window <= 1024:
            raise ProtocolError("video setup refused")
        self.link.send(channel, START, pb((1, self.session), (2, index)))
        if config:
            self.link.send(channel, CODEC_CONFIG, config)
        began = time.monotonic()
        for number, unit in enumerate(units):
            self.idle(began + number / fps - time.monotonic())
            while self.unacked >= window:
                self.expect(channel, ACK)
            stamp = struct.pack(">Q", number * 1000000 // fps)  # microseconds
            self.link.send(channel, MEDIA_DATA, stamp + unit)
            self.unacked += 1
        while self.unacked:
            self.expect(channel, ACK)
        self.link.send(channel, STOP)
        return len(units)

    def navigate(self, service, scenario):
        channel = self.open(service)
        for step in scenario["steps"]:
            self.link.send(channel, *nav_message(step))
            self.idle(min(step.get("delay_ms", 0), 5000) / 1000)
        return len(scenario["steps"])

    def close(self):
        # ASSUMPTION: field 1 = reason, 1 = user selection.
        self.link.send(0, BYEBYE_REQUEST, pb((1, 1)))
        self.expect(0, BYEBYE_RESPONSE)


def run(sock, context, *, video=None, nav=None, display="cluster", fps=30, on_discovery=None,
        **options):
    """One full session on a connected socket. Always closes the socket."""
    with sock:
        phone = Phone(sock, context, **options)
        discovery = phone.connect()
        if discovery is None:
            return {"injected": phone.fail}
        if on_discovery:
            on_discovery(discovery)
        result = {"discovery": discovery, "video_frames": 0, "nav_messages": 0}
        try:
            if nav:
                result["nav_messages"] = phone.navigate(find_navigation(discovery), nav)
            if video:
                result["video_frames"] = phone.play(find_video(discovery, display), video, fps)
            phone.close()
        except ProtocolError:
            if not phone.byebye:
                raise
        return result


def main(argv=None):
    parser = argparse.ArgumentParser(description="Fake Android Auto phone for head-unit lab tests")
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=5277)
    parser.add_argument("--listen", action="store_true", help="wait for the head unit to connect")
    parser.add_argument("--video", help="H.264 Annex-B file to stream")
    parser.add_argument("--display", choices=("cluster", "main"), default="cluster")
    parser.add_argument("--fps", type=int, default=30, help="frame rate for pacing and timestamps")
    parser.add_argument("--nav", help="navigation scenario JSON file")
    parser.add_argument("--fail", choices=FAILURES, help="inject a failure")
    parser.add_argument("--stall-seconds", type=float, default=30)
    parser.add_argument("--timeout", type=float, default=10)
    args = parser.parse_args(argv)
    if args.fps <= 0:
        parser.error("--fps must be positive")
    try:
        video = nav = None
        if args.video:
            with open(args.video, "rb") as handle:
                video = handle.read()
        if args.nav:
            with open(args.nav, encoding="utf-8") as handle:
                nav = json.load(handle)
        context = server_context()
        if args.listen:
            with socket.create_server((args.host, args.port)) as server:
                server.settimeout(max(args.timeout, 60))
                sock = server.accept()[0]
        else:
            sock = socket.create_connection((args.host, args.port), timeout=args.timeout)
        result = run(sock, context, video=video, nav=nav, display=args.display, fps=args.fps,
                     fail=args.fail, stall_seconds=args.stall_seconds, timeout=args.timeout,
                     on_discovery=lambda d: print(json.dumps(d, indent=2), flush=True))
    except (OSError, ProtocolError, ValueError, KeyError, TypeError,
            subprocess.SubprocessError) as error:
        print("fake_phone: %s: %s" % (type(error).__name__, error), file=sys.stderr)
        return 1
    result.pop("discovery", None)
    print("fake_phone: done %s" % json.dumps(result), file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
