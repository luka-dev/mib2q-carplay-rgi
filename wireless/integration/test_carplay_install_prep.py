#!/usr/bin/env python3
"""Host COMM V5 mock integration tests for carplay_install_prep.c."""
from __future__ import annotations

import os
import socket
import struct
import subprocess
import tempfile
import threading
import uuid
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SRC = ROOT / "wireless/integration/carplay_install_prep.c"

UUID_BROKER = uuid.UUID("8d4f7cec-be0c-49b7-b1b6-1e3e4c26b847").bytes
KEY_BROKER = uuid.UUID("8935d19b-313a-5d23-bf1f-64bc869ad5a7").bytes
UUID_AGENT = uuid.UUID("78a07e56-255a-4309-8bde-b1e1c73bc71c").bytes
UUID_PERS = uuid.UUID("e0f8829c-7990-5dd2-b13d-5d15671ccd6b").bytes
UUID_WLAN = uuid.UUID("cb957d6d-4fc4-57ce-9169-f70096df25aa").bytes
UUID_BT = uuid.UUID("7019ab65-bfac-5d07-8e83-e9a702af571a").bytes


def recv_exact(sock: socket.socket, n: int) -> bytes:
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise EOFError("short read")
        buf.extend(chunk)
    return bytes(buf)


def recv_frame(sock: socket.socket) -> bytes:
    (length,) = struct.unpack(">I", recv_exact(sock, 4))
    return recv_exact(sock, length)


def send_frame(sock: socket.socket, body: bytes) -> None:
    sock.sendall(struct.pack(">I", len(body)) + body)


def end_fmt(be: bool) -> str:
    return ">" if be else "<"


def read_opt_idl_instance(buf: bytes, off: int, be: bool) -> tuple[bytes, int, int]:
    ef = end_fmt(be)
    is_null = buf[off] != 0
    off += 1
    assert not is_null
    # uuid blob
    assert buf[off] == 0 and buf[off + 1] == 0
    (ulen,) = struct.unpack_from(ef + "i", buf, off + 2)
    assert ulen == 16
    u = buf[off + 6:off + 22]
    off += 22
    (handle,) = struct.unpack_from(ef + "I", buf, off)
    off += 4
    # key blob
    assert buf[off] == 0 and buf[off + 1] == 0
    (klen,) = struct.unpack_from(ef + "i", buf, off + 2)
    assert klen == 16
    off += 22
    return u, handle, off


def pack_opt_idl_instance(u: bytes, handle: int, k: bytes, be: bool) -> bytes:
    ef = end_fmt(be)
    return (
        b"\x00"
        + b"\x00\x00" + struct.pack(ef + "i", 16) + u
        + struct.pack(ef + "I", handle)
        + b"\x00\x00" + struct.pack(ef + "i", 16) + k
    )


def pack_opt_string(s: str | None, be: bool, enc: int = 0) -> bytes:
    if s is None:
        return b"\xff"
    ef = end_fmt(be)
    if enc == 0:
        raw = s.encode("utf-8")
        count = len(raw)
    elif enc == 1:
        raw = s.encode("utf-16-be" if be else "utf-16-le")
        count = len(raw) // 2
    else:
        raise ValueError(f"unsupported enc {enc}")
    return struct.pack(ef + "BBH", 0, enc, count) + raw


def pack_opt_profile(
    be: bool,
    *,
    identifier: int = 1,
    name: str | None = "Default WLAN Name",
    keys: list[str | None] | None = None,
    key_number: int = 0,
    ssid_broadcast: bool = False,
    ssid: str | None = "ION",
    crypto_model: int = 7,
    auth_model: int = 2,
    active: bool = True,
    channel: int = 11,
    enc: int = 0,
) -> bytes:
    ef = end_fmt(be)
    if keys is None:
        keys = ["SecretPass123", "", "", ""]
    out = bytearray()
    out.append(0x00)  # Profile non-null
    out += struct.pack(ef + "i", identifier)
    out += pack_opt_string(name, be, enc=enc)
    out.append(0x00)  # keys[] non-null
    out += struct.pack(ef + "i", len(keys))
    for k in keys:
        out += pack_opt_string(k, be, enc=enc)
    out += struct.pack(ef + "h", key_number)
    out.append(0xFF if ssid_broadcast else 0x00)
    out += pack_opt_string(ssid, be, enc=enc)
    out += struct.pack(ef + "ii", crypto_model, auth_model)
    out.append(0xFF if active else 0x00)
    out += struct.pack(ef + "i", channel)
    return bytes(out)


def run_case(
    be: bool,
    *,
    fail_wifi: bool = False,
    ssid_broadcast: bool = False,
    send_invalid_first: bool = False,
    fail_set_profile: bool = False,
    str_enc: int = 0,
) -> None:
    ef = end_fmt(be)
    calls: list[str] = []
    seen_set_profiles: list[bytes] = []
    srv_stop = threading.Event()
    # clearNotification and unregister get no reply, so the program goes on (or exits) while the
    # mock is still reading them.
    wlan_unsubscribed = threading.Event()
    unregistered = threading.Event()
    expected_hidden = pack_opt_profile(be, ssid_broadcast=False, enc=str_enc)
    expected_visible = pack_opt_profile(be, ssid_broadcast=True, enc=str_enc)
    initial_profile = expected_visible if ssid_broadcast else expected_hidden

    def make_peer(agent_id: int, handler):
        ls = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        ls.bind(("127.0.0.1", 0))
        ls.listen(4)
        port = ls.getsockname()[1]

        def loop():
            while not srv_stop.is_set():
                ls.settimeout(0.2)
                try:
                    c, _ = ls.accept()
                except socket.timeout:
                    continue
                with c:
                    init = recv_frame(c)
                    assert init[0] == 0  # MSG_INIT (initial LE for TCP)
                    send_frame(c, struct.pack("<BHBH", 1, agent_id, 1 if be else 0, 1))
                    sf = recv_frame(c)
                    assert sf == bytes([2, 1 if be else 0])
                    cr = recv_frame(c)
                    assert cr[0] == 12  # MSG_CREATE_RRSTUB
                    send_frame(c, struct.pack(ef + "Bhhh", 13, 1, 11, 22))
                    alive = recv_frame(c)
                    assert alive[0] == 7
                    while True:
                        try:
                            msg = recv_frame(c)
                        except EOFError:
                            break
                        if msg[0] == 5:  # DESTROY_STUB
                            break
                        assert msg[0] == 6  # MSG_CALL_METHOD
                        stub_id, meth_id = struct.unpack_from(ef + "hh", msg, 1)
                        assert stub_id == 11
                        handler(c, ef, meth_id, msg[5:])

        t = threading.Thread(target=loop, daemon=True)
        t.start()
        return ls, f"tcp://127.0.0.1:{port}"

    def h_bt(c, ef_s, meth, args):
        assert meth == 17 and args == b""
        calls.append("bt:restore")
        send_frame(c, struct.pack(ef_s + "Bhhi", 6, 1, 31, 0))

    def h_wlan(c, ef_s, meth, args):
        if meth == 19:
            (role,) = struct.unpack(ef_s + "i", args)
            assert role == 1
            calls.append("wlan:role=1")
            send_frame(c, struct.pack(ef_s + "Bhhi", 6, 1, 54, 0))
        elif meth == 17:
            assert args == b"\xff"
            calls.append("wlan:rf=1")
            if fail_wifi:
                msg_b = b"WLAN disabled by coding"
                send_frame(
                    c,
                    struct.pack(ef_s + "Bhhi", 6, 1, 2, -6)
                    + struct.pack(ef_s + "BBh", 0, 0, len(msg_b)) + msg_b
                    + struct.pack(ef_s + "i", 1003),
                )
            else:
                send_frame(c, struct.pack(ef_s + "Bhhi", 6, 1, 53, 0))
        elif meth == 13:  # setNotification(int[])
            assert args == struct.pack(ef_s + "BIi", 0, 1, 22), args.hex()
            calls.append("wlan:sub=22")
            if send_invalid_first:
                # Unrelated updateRole + INVALID updateProfile before VALID one
                send_frame(c, struct.pack(ef_s + "Bhhii", 6, 1, 34, 1, 1))
                send_frame(c, struct.pack(ef_s + "Bhh", 6, 1, 57) + initial_profile + struct.pack(ef_s + "i", 2))
            send_frame(c, struct.pack(ef_s + "Bhh", 6, 1, 57) + initial_profile + struct.pack(ef_s + "i", 1))
        elif meth == 4:  # clearNotification(int[])
            assert args == struct.pack(ef_s + "BIi", 0, 1, 22), args.hex()
            calls.append("wlan:unsub=22")
            wlan_unsubscribed.set()
        elif meth == 16:  # setProfile(Profile)
            seen_set_profiles.append(args)
            calls.append("wlan:setProfile")
            rc_code = 2 if fail_set_profile else 0
            send_frame(c, struct.pack(ef_s + "Bhhi", 6, 1, 52, rc_code))
        else:
            raise AssertionError(f"unexpected wlan meth {meth}")

    def h_pers(c, ef_s, meth, args):
        assert meth == 7 and args == b""
        if "wlan:sub=22" in calls:
            wlan_unsubscribed.wait(5)
        calls.append("pers:flush")
        send_frame(c, struct.pack(ef_s + "Bhhi", 6, 1, 35, 0))

    s_bt, ep_bt = make_peer(312, h_bt)
    s_wl, ep_wl = make_peer(316, h_wlan)
    s_ps, ep_ps = make_peer(104, h_pers)

    # Mock broker
    lb = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    lb.bind(("127.0.0.1", 0))
    lb.listen(2)
    bport = lb.getsockname()[1]

    def broker_loop():
        while not srv_stop.is_set():
            lb.settimeout(0.2)
            try:
                c, _ = lb.accept()
            except socket.timeout:
                continue
            with c:
                init = recv_frame(c)
                assert init[0] == 0
                proto, req_id, req_epoch = struct.unpack_from("<Bhh", init, 1)
                assert proto == 5 and req_id == -32768 and req_epoch == 1
                send_frame(c, struct.pack("<BHBH", 1, 100, 1 if be else 0, 1))
                sf = recv_frame(c)
                assert sf == bytes([2, 1 if be else 0])
                ack = struct.pack(ef + "Bh", 9, 100) + UUID_BROKER + struct.pack(ef + "I", 0) + KEY_BROKER + struct.pack(ef + "hh", 31001, 4)
                send_frame(c, ack)
                cs = recv_frame(c)
                assert cs[0] == 3  # CREATE_STUB
                send_frame(c, struct.pack(ef + "Bhh", 4, 1, 77))
                reg = recv_frame(c)
                assert reg[0] == 6
                ann = recv_frame(c)
                assert ann[0] == 6
                alive = recv_frame(c)
                assert alive[0] == 7
                # Broker creates agent callback stub
                send_frame(c, struct.pack(ef + "Bhh", 3, 100, 31) + UUID_AGENT + struct.pack(ef + "I", 31001))
                sc = recv_frame(c)
                assert sc == struct.pack(ef + "Bhh", 4, 31, 1)
                send_frame(c, struct.pack(ef + "Bh", 7, 1))
                while True:
                    try:
                        m = recv_frame(c)
                    except EOFError:
                        break
                    assert m[0] == 6
                    stub, meth = struct.unpack_from(ef + "hh", m, 1)
                    assert stub == 77
                    if meth == 3:  # unregister
                        calls.append("broker:unregister")
                        unregistered.set()
                        break
                    assert meth == 1  # lookupService
                    u, handle, _ = read_opt_idl_instance(m[5:], 0, be)
                    home = {UUID_BT: 312, UUID_WLAN: 316, UUID_PERS: 104}[u]
                    upd = (
                        struct.pack(ef + "BhhBiBii", 6, 1, 2, 0, 1, 0, 0, 0)
                        + pack_opt_idl_instance(u, handle, b"\x00" * 16, be)
                        + struct.pack(ef + "H", home)
                    )
                    send_frame(c, upd)

    tb = threading.Thread(target=broker_loop, daemon=True)
    tb.start()

    with tempfile.TemporaryDirectory() as td:
        exe = Path(td) / "carplay_install_prep"
        subprocess.run(["gcc", "-std=c99", "-O2", "-Wall", "-Wextra", "-Werror", str(SRC), "-o", str(exe)], check=True)
        env = dict(os.environ)
        env["CARPLAY_BROKER_ADDR"] = f"tcp://127.0.0.1:{bport}"
        env["CARPLAY_PEER_ENDPOINTS"] = f"312={ep_bt},316={ep_wl},104={ep_ps}"
        res = subprocess.run([str(exe), "--reset-bt", "1", "--enable-wifi", "1", "--flush-db", "1"],
                             env=env, capture_output=True, text=True)
        if fail_wifi:
            assert res.returncode == 1, res.stderr
            assert "asyncException" in res.stderr, res.stderr
            assert "wlan:sub=22" not in calls, calls
            assert not seen_set_profiles
        elif fail_set_profile:
            assert res.returncode == 1, res.stderr
            assert "setProfile(sSIDBroadcast=1) failed" in res.stderr, res.stderr
            assert seen_set_profiles == [expected_visible]
        else:
            assert res.returncode == 0, res.stderr
            assert unregistered.wait(5), calls
            if ssid_broadcast:
                assert calls == ["bt:restore", "wlan:role=1", "wlan:rf=1", "wlan:sub=22", "wlan:unsub=22", "pers:flush", "broker:unregister"], calls
                assert not seen_set_profiles
            else:
                assert calls == ["bt:restore", "wlan:role=1", "wlan:rf=1", "wlan:sub=22", "wlan:unsub=22", "wlan:setProfile", "pers:flush", "broker:unregister"], calls
                assert seen_set_profiles == [expected_visible], (seen_set_profiles, expected_visible)

    srv_stop.set()
    for s in (lb, s_bt, s_wl, s_ps):
        s.close()


def main() -> None:
    run_case(be=False, ssid_broadcast=False)
    run_case(be=True, ssid_broadcast=False)
    run_case(be=True, ssid_broadcast=False, send_invalid_first=True, str_enc=1)
    run_case(be=True, ssid_broadcast=True)
    run_case(be=False, ssid_broadcast=True)
    run_case(be=True, fail_set_profile=True)
    run_case(be=True, fail_wifi=True)
    print("carplay_install_prep host tests: PASS")


if __name__ == "__main__":
    main()
