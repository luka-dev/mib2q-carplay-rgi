#!/usr/bin/env python3
"""Phone side of the Android Auto Wireless RFCOMM bootstrap.

Framing (u16 payload length, u16 message type, protobuf), message ids and the
fields used are taken from wireless/daemon/src/aa_wireless.rs in
kamgurgul/mib2q-carplay (which credits wasimlhr and chopinwong01).
The Wi-Fi password is received but never printed or logged.

SPDX-License-Identifier: GPL-3.0-or-later
"""
import argparse
import socket
import struct
import sys
import time

from fake_phone import ProtocolError, pb, pb_get

WIFI_START_REQUEST, WIFI_INFO_REQUEST, WIFI_INFO_RESPONSE = 1, 2, 3
WIFI_CONNECTION_STATUS, WIFI_START_RESPONSE = 6, 7
MAX_PAYLOAD = 4096


def encode(message, payload=b""):
    if len(payload) > MAX_PAYLOAD:
        raise ProtocolError("payload too large")
    return struct.pack(">HH", len(payload), message) + payload


def receive(sock, wanted, deadline):
    """Return the payload of the next `wanted` message, skipping a few others."""
    def read(size):
        data = bytearray()
        while len(data) < size:
            left = deadline - time.monotonic()
            if left <= 0:
                raise TimeoutError("bootstrap timed out")
            sock.settimeout(left)
            part = sock.recv(size - len(data))
            if not part:
                raise ProtocolError("connection closed")
            data += part
        return bytes(data)

    for _ in range(8):
        size, message = struct.unpack(">HH", read(4))
        if size > MAX_PAYLOAD:
            raise ProtocolError("payload too large")
        payload = read(size)
        if message == wanted:
            return payload
    raise ProtocolError("message %d not received" % wanted)


def _text(payload, field):
    value = pb_get(payload, field)
    if not isinstance(value, bytes):
        raise ProtocolError("missing text field %d" % field)
    return value.decode("utf-8", "replace")


def bootstrap(sock, timeout=10.0, status=0):
    """Run the exchange; returns where to connect and which network (no password)."""
    deadline = time.monotonic() + timeout
    start = receive(sock, WIFI_START_REQUEST, deadline)
    ip, port = _text(start, 1), pb_get(start, 2)
    if not isinstance(port, int) or not 0 < port < 65536:
        raise ProtocolError("bad port")
    sock.sendall(encode(WIFI_INFO_REQUEST))
    info = receive(sock, WIFI_INFO_RESPONSE, deadline)
    _text(info, 2)  # password: required, deliberately not kept
    result = {"ip": ip, "port": port, "ssid": _text(info, 1), "bssid": _text(info, 3),
              "security": pb_get(info, 4), "ap_type": pb_get(info, 5)}
    # The reference reads status from field 3 here and field 1 in the connection status.
    sock.sendall(encode(WIFI_START_RESPONSE, pb((3, status))))
    sock.sendall(encode(WIFI_CONNECTION_STATUS, pb((1, status))))
    return result


def main(argv=None):
    parser = argparse.ArgumentParser(description="Fake phone: Android Auto Wireless bootstrap")
    target = parser.add_mutually_exclusive_group(required=True)
    target.add_argument("--tcp", metavar="HOST:PORT")
    target.add_argument("--rfcomm", metavar="BDADDR", help="head unit Bluetooth address")
    parser.add_argument("--channel", type=int, default=1, help="RFCOMM channel (no SDP lookup)")
    parser.add_argument("--timeout", type=float, default=30)
    args = parser.parse_args(argv)
    try:
        if args.tcp:
            host, _, port = args.tcp.rpartition(":")
            sock = socket.create_connection((host, int(port)), timeout=args.timeout)
        else:
            if not hasattr(socket, "AF_BLUETOOTH") or not hasattr(socket, "BTPROTO_RFCOMM"):
                parser.error("this Python has no Bluetooth RFCOMM support")
            sock = socket.socket(socket.AF_BLUETOOTH, socket.SOCK_STREAM, socket.BTPROTO_RFCOMM)
            sock.settimeout(args.timeout)
            sock.connect((args.rfcomm, args.channel))
        with sock:
            print(bootstrap(sock, args.timeout))
    except (OSError, ProtocolError, ValueError) as error:
        print("wireless_bootstrap: %s: %s" % (type(error).__name__, error), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
