"""Bridge a selected owned vphone USB NCM link to the owned QNX netdev."""
from __future__ import annotations

import argparse
import ctypes as c
import fcntl
import json
import os
import plistlib
import re
import select
import socket
import struct
import subprocess
import sys
import time

from . import lab
from .bridge_queues import Journal
from tests.carplay_lab.common import qnx_receiver

MAX_FRAME = 2048


def owned_interface(tree: list, udid: str, channel: str = "primary") -> dict:
    if channel not in ("primary", "auxiliary"):
        raise ValueError("expected an explicit owned NCM channel")
    if not re.fullmatch(r"0000FE01-[0-9A-F]{16}", udid):
        raise ValueError("expected research VM identity")
    matches = [d for d in tree if d.get("USB Serial Number", "").rstrip("\0") == udid.replace("-", "")]
    if len(matches) != 1 or matches[0].get("USB Product Name") != "iPhone Research Environment Virtual Machine" or \
            matches[0].get("idVendor") != 0x05AC or matches[0].get("idProduct") != 0x12A8:
        raise RuntimeError("expected exactly one owned virtual USB device")
    device = matches[0]
    data = [i for i in device.get("IORegistryEntryChildren", []) if i.get("IOObjectClass") == "IOUSBHostInterface"
            and i.get("IORegistryEntryName") == "NCM Data" and i.get("IORegistryEntryLocation") == ("2" if channel == "primary" else "4")]
    if len(data) != 1:
        raise RuntimeError("selected owned NCM interface is not available")
    def interfaces(node):
        found = [node] if node.get("IOObjectClass") == "IOEthernetInterface" else []
        for child in node.get("IORegistryEntryChildren", []):
            found.extend(interfaces(child))
        return found
    rows = interfaces(data[0])
    if len(rows) != 1 or not re.fullmatch(r"en[0-9]+", rows[0].get("IORegistryEntryName", "")):
        raise RuntimeError("selected owned NCM has no unique Ethernet interface")
    return {"udid": udid, "channel": channel, "interface": rows[0]["IORegistryEntryName"],
            "usb_registry_id": device["IORegistryEntryID"], "interface_registry_id": rows[0]["IORegistryEntryID"]}


def _linux_usb_ncm(channel: str) -> str | None:
    """Find the Apple research VM's USB cdc_ncm interface (primary=.1, auxiliary=.3)."""
    from pathlib import Path
    suffix = ":1.1" if channel == "primary" else ":1.3"
    net_root = Path("/sys/class/net")
    if not net_root.is_dir():
        return None
    matches = []
    for entry in sorted(net_root.iterdir()):
        try:
            driver = (entry / "device" / "driver").resolve().name
            if driver != "cdc_ncm":
                continue
            dev_path = (entry / "device").resolve()
            if not dev_path.name.endswith(suffix):
                continue
            usb_dev = dev_path.parent
            vid = (usb_dev / "idVendor").read_text().strip().lower()
            pid = (usb_dev / "idProduct").read_text().strip().lower()
            if vid == "05ac" and pid == "12a8":
                matches.append(entry.name)
        except OSError:
            continue
    return matches[0] if len(matches) == 1 else None


def discovery(udid: str, channel: str = "primary") -> dict:
    if sys.platform == "linux":
        if channel not in ("primary", "auxiliary"):
            raise ValueError("expected an explicit vphone Ethernet channel")
        interface = os.environ.get("VPHONE_NET_IFACE") or _linux_usb_ncm(channel) or "vphone0"
        try:
            index = socket.if_nametoindex(interface)
        except OSError as error:
            raise RuntimeError(f"vphone Ethernet interface {interface!r} is unavailable; set VPHONE_NET_IFACE") from error
        return {"udid": udid, "channel": channel, "interface": interface, "interface_index": index}
    tree = plistlib.loads(subprocess.run(["ioreg", "-a", "-r", "-c", "IOUSBHostDevice"],
                                        capture_output=True, check=True, timeout=10).stdout)
    return owned_interface(tree, udid, channel)


def frames(buffer: bytearray) -> list[bytes]:
    result = []
    while len(buffer) >= 4:
        size = struct.unpack_from(">I", buffer)[0]
        if not 14 <= size <= MAX_FRAME:
            raise ValueError("invalid QNX Ethernet record size")
        if len(buffer) < size + 4:
            break
        result.append(bytes(buffer[4:4 + size]))
        del buffer[:4 + size]
    return result


class Timeval(c.Structure):
    # Darwin has a 32-bit suseconds_t followed by alignment padding.
    _fields_ = [("seconds", c.c_long), ("microseconds", c.c_int32)]


class Header(c.Structure):
    _fields_ = [("timestamp", Timeval), ("captured", c.c_uint32), ("length", c.c_uint32)]


class CaptureStats(c.Structure):
    _fields_=[('received',c.c_uint32),('dropped',c.c_uint32),('interface_dropped',c.c_uint32)]


class _BpfCapture:
    def __init__(self, interface: str, immediate: bool = True):
        self.lib = c.CDLL("/usr/lib/libpcap.A.dylib")
        signatures = {
            "pcap_create": (c.c_void_p, [c.c_char_p, c.c_char_p]),
            "pcap_set_snaplen": (c.c_int, [c.c_void_p, c.c_int]),
            "pcap_set_promisc": (c.c_int, [c.c_void_p, c.c_int]),
            "pcap_set_timeout": (c.c_int, [c.c_void_p, c.c_int]),
            "pcap_set_immediate_mode": (c.c_int, [c.c_void_p, c.c_int]),
            "pcap_activate": (c.c_int, [c.c_void_p]),
            "pcap_setdirection": (c.c_int, [c.c_void_p, c.c_int]),
            "pcap_setnonblock": (c.c_int, [c.c_void_p, c.c_int, c.c_char_p]),
            "pcap_get_selectable_fd": (c.c_int, [c.c_void_p]),
            "pcap_datalink": (c.c_int, [c.c_void_p]),
            "pcap_next_ex": (c.c_int, [c.c_void_p, c.POINTER(c.POINTER(Header)), c.POINTER(c.POINTER(c.c_ubyte))]),
            "pcap_inject": (c.c_int, [c.c_void_p, c.c_void_p, c.c_size_t]),
            "pcap_geterr": (c.c_char_p, [c.c_void_p]),
            "pcap_close": (None, [c.c_void_p]),
            "pcap_stats": (c.c_int,[c.c_void_p,c.POINTER(CaptureStats)]),
        }
        for name, (returns, args) in signatures.items():
            function = getattr(self.lib, name); function.restype = returns; function.argtypes = args
        error = c.create_string_buffer(256)
        self.handle = self.lib.pcap_create(interface.encode(), error)
        if not self.handle:
            raise RuntimeError(error.value.decode())
        try:
            for name,value in [('pcap_set_snaplen',MAX_FRAME),('pcap_set_promisc',0),
                               ('pcap_set_timeout',50),('pcap_set_immediate_mode',int(immediate))]:
                if getattr(self.lib,name)(self.handle,value): raise RuntimeError('cannot configure owned BPF capture')
            if self.lib.pcap_activate(self.handle)<0: raise RuntimeError('cannot activate owned BPF capture')
            if self.lib.pcap_datalink(self.handle) != 1:
                raise RuntimeError("owned NCM capture is not Ethernet")
            # Do not reflect frames injected from QNX back into its socket.
            if self.lib.pcap_setdirection(self.handle, 1) or self.lib.pcap_setnonblock(self.handle, 1, error):
                raise RuntimeError("cannot isolate incoming owned NCM frames")
            self.fd = self.lib.pcap_get_selectable_fd(self.handle)
            if self.fd < 0:
                raise RuntimeError("owned capture is not selectable")
        except Exception:
            self.close(); raise

    def receive(self):
        header = c.POINTER(Header)(); data = c.POINTER(c.c_ubyte)()
        status = self.lib.pcap_next_ex(self.handle, c.byref(header), c.byref(data))
        if status == 0:
            return None
        if status != 1:
            raise RuntimeError("owned NCM capture failed")
        h = header.contents
        if not 14 <= h.length <= MAX_FRAME or h.captured != h.length:
            raise ValueError("truncated or oversized NCM frame")
        if not 0 <= h.timestamp.microseconds < 1000000:
            raise ValueError("invalid host PCAP timestamp")
        return h.timestamp.seconds + h.timestamp.microseconds / 1e6, c.string_at(data, h.length)

    def send(self, frame):
        if self.lib.pcap_inject(self.handle, frame, len(frame)) != len(frame):
            raise RuntimeError("short NCM injection")

    def statistics(self):
        stats=CaptureStats()
        if self.lib.pcap_stats(self.handle,c.byref(stats)):
            return {'available':False}
        return {'available':True,**{name:getattr(stats,name) for name,_ in stats._fields_}}

    def close(self):
        if self.handle:
            self.lib.pcap_close(self.handle); self.handle = None


class _PacketCapture:
    # Linux packet and timestamp options that Python does not expose.
    ETH_P_ALL = 0x0003
    SOL_PACKET = 263
    PACKET_ADD_MEMBERSHIP = 1
    PACKET_MR_PROMISC = 1
    PACKET_STATISTICS = 6
    PACKET_IGNORE_OUTGOING = 23
    SO_TIMESTAMPNS_NEW = 64
    MREQ = struct.Struct("=iHH8s")
    TIMESPEC = struct.Struct("=qq")
    STATS = struct.Struct("=II")

    def __init__(self, interface: str, immediate: bool = True):
        self.socket = socket.socket(socket.AF_PACKET, socket.SOCK_RAW)
        try:
            # Match the BPF incoming-only capture so injected frames cannot loop.
            self.socket.setsockopt(self.SOL_PACKET, self.PACKET_IGNORE_OUTGOING, 1)
            self.socket.setsockopt(socket.SOL_SOCKET, self.SO_TIMESTAMPNS_NEW, 1)
            self.socket.bind((interface, self.ETH_P_ALL))
            # Receive frames addressed to the guest virtual MAC on the bridged USB NCM link.
            self.socket.setsockopt(
                self.SOL_PACKET,
                self.PACKET_ADD_MEMBERSHIP,
                self.MREQ.pack(socket.if_nametoindex(interface), self.PACKET_MR_PROMISC, 0, b""),
            )
            self.socket.setblocking(False)
            self.fd = self.socket.fileno()
        except BaseException:
            self.close()
            raise

    def receive(self):
        try:
            frame, control, flags, _ = self.socket.recvmsg(MAX_FRAME, socket.CMSG_SPACE(self.TIMESPEC.size))
        except BlockingIOError:
            return None
        if flags & socket.MSG_TRUNC or not 14 <= len(frame) <= MAX_FRAME:
            raise ValueError("truncated or oversized vphone Ethernet frame")
        for level, option, data in control:
            if level == socket.SOL_SOCKET and option == self.SO_TIMESTAMPNS_NEW:
                seconds, nanoseconds = self.TIMESPEC.unpack(data)
                return seconds + nanoseconds / 1e9, frame
        return time.time(), frame

    def send(self, frame):
        if self.socket.send(frame) != len(frame):
            raise RuntimeError("short vphone Ethernet injection")

    def statistics(self):
        try:
            data = self.socket.getsockopt(self.SOL_PACKET, self.PACKET_STATISTICS, self.STATS.size)
        except OSError:
            return {"available": False}
        received, dropped = self.STATS.unpack(data)
        return {"available": True, "received": received, "dropped": dropped}

    def close(self):
        self.socket.close()


Capture = _PacketCapture if sys.platform == "linux" else _BpfCapture


def _run(seconds: int, channel: str = "primary", trace_queues: bool = False, buffered_capture: bool = False) -> dict:
    if type(seconds) is not int or not 1 <= seconds <= 120 or channel not in ("primary", "auxiliary"):
        raise ValueError("bounded link duration is 1..120 seconds")
    if sys.platform == "linux":
        recorded = lab.require_machine(lab.profile(), "running")
    else:
        # Root is needed for BPF only. No Launchpad command is run as root.
        recorded = json.loads((lab.OUT / "machine.json").read_text())
        if recorded.get("name") != lab.profile()["machine"] or recorded.get("bundle") != lab.profile()["bundle"]:
            raise RuntimeError("machine ledger does not match the laboratory profile")
        if os.geteuid() != 0:
            lab.require_machine(lab.profile(), "running")
    owned = discovery(recorded["udid"], channel)
    qnx_receiver.set_output(lab.OUT / "qnx-network")
    pid = qnx_receiver.running()
    if not pid or (qnx_receiver.OUT / "transport.txt").read_text().strip() != "socket":
        raise RuntimeError("owned QNX socket receiver must already be running")
    immediate = sys.platform == "linux" or not buffered_capture
    capture = Capture(owned["interface"], immediate=immediate)
    journal = None
    started = time.monotonic()
    result = {**owned, "qnx_pid": pid, "rx_frames": 0, "tx_frames": 0, "seconds": seconds,
              "complete": False, "pcap_clock": "host realtime",
              "capture_immediate": immediate, "socket_nodelay": True, "trace_queues": trace_queues}
    buffer = bytearray()
    try:
        with socket.create_connection(("127.0.0.1", 32501), timeout=2) as peer, \
                open(os.open(lab.OUT / "ethernet.pcap", os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600), "wb") as pcap:
            peer.setsockopt(socket.IPPROTO_TCP,socket.TCP_NODELAY,1)
            if trace_queues:
                journal=Journal(lab.OUT / 'bridge-queues.jsonl',{'qnx_pid':pid,'interface':owned['interface'],
                    'capture_immediate':immediate,'socket_nodelay':True,'clock':'host monotonic; capture age uses host realtime'})
            os.chmod(lab.OUT / "ethernet.pcap", 0o600)
            pcap.write(struct.pack("<IHHIIII", 0xA1B2C3D4, 2, 4, 0, 0, MAX_FRAME, 1))
            def record(frame, stamp, direction):
                pcap.write(struct.pack("<IIII", int(stamp), int((stamp % 1) * 1e6), len(frame), len(frame)) + frame)
                result[direction + "_frames"] += 1
            print(json.dumps({"ethernet_ready": True, **owned}), flush=True)
            end = time.monotonic() + seconds
            check = time.monotonic() + 5
            drain_capture = False
            while time.monotonic() < end:
                if time.monotonic() >= check:
                    check_started = time.monotonic_ns()
                    if discovery(recorded["udid"], channel) != owned or qnx_receiver.running() != pid:
                        raise RuntimeError("owned endpoints changed during capture")
                    if journal: journal.check(check_started,time.monotonic_ns())
                    pcap.flush()
                    print(json.dumps(result), flush=True); check = time.monotonic() + 5
                ready = select.select([capture.fd, peer], [], [], 0 if drain_capture else .1)[0]
                if capture.fd in ready or drain_capture:
                    drain_capture = False
                    for _ in range(64):
                        item = capture.receive()
                        if item is None or time.monotonic() >= end:
                            break
                        stamp, frame = item
                        read_ns,wall_ns=time.monotonic_ns(),time.time_ns()
                        encoded=struct.pack(">I",len(frame))+frame
                        send_started=time.monotonic_ns()
                        peer.sendall(encoded)
                        send_ended=time.monotonic_ns()
                        if journal: journal.packet('rx',frame,round(stamp*1e9),wall_ns,read_ns,send_started,send_ended)
                        record(frame, stamp, "rx")
                    else:
                        # libpcap can have buffered packets after the BPF fd
                        # stops being readable. Drain them without a wait.
                        drain_capture = True
                if peer in ready:
                    part = peer.recv(8192)
                    if not part:
                        raise EOFError("owned QNX Ethernet socket closed")
                    read_ns,wall_ns=time.monotonic_ns(),time.time_ns()
                    buffer.extend(part)
                    for frame in frames(buffer):
                        send_started=time.monotonic_ns()
                        capture.send(frame)
                        send_ended=time.monotonic_ns()
                        if journal: journal.packet('tx',frame,wall_ns,wall_ns,read_ns,send_started,send_ended)
                        record(frame, time.time(), "tx")
            if buffer:
                raise ValueError("incomplete QNX frame at capture deadline")
            result["complete"] = True
    except BaseException as error:
        result["error"] = type(error).__name__ + ": " + str(error)
        raise
    finally:
        result['bpf_statistics']=capture.statistics()
        try:
            if journal: journal.close(result["complete"])
        finally:
            capture.close()
        result["elapsed_seconds"] = time.monotonic() - started
        lab.save("ethernet.json", result)
        # Leave artifacts usable by the invoking workspace owner after sudo.
        if os.geteuid() == 0 and os.environ.get("SUDO_UID") and os.environ.get("SUDO_GID"):
            for name in ("ethernet.json", "ethernet.pcap", "bridge-queues.jsonl"):
                file = lab.OUT / name
                if file.exists():
                    os.chown(file, int(os.environ["SUDO_UID"]), int(os.environ["SUDO_GID"]))
    return result


def run(seconds: int, channel: str = "primary", trace_queues: bool = False, buffered_capture: bool = False) -> dict:
    if sys.platform == "linux":
        lab.OUT.mkdir(parents=True, exist_ok=True)
    with open(os.open(lab.OUT / ".ethernet.lock", os.O_RDWR | os.O_CREAT, 0o600), "r+") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        return _run(seconds, channel, trace_queues, buffered_capture)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--seconds", type=int, default=30)
    parser.add_argument("--trace-queues",action="store_true")
    parser.add_argument("--buffered-capture",action="store_true",help="retain 50ms BPF buffering for comparison")
    parser.add_argument("--inspect", action="store_true")
    parser.add_argument("--channel", choices=("primary", "auxiliary"), default="primary")
    args = parser.parse_args()
    if args.inspect:
        machine = lab.require_machine(lab.profile(), "running")
        print(json.dumps(discovery(machine["udid"], args.channel), indent=2))
    else:
        print(json.dumps(run(args.seconds, args.channel, args.trace_queues, args.buffered_capture), indent=2))
