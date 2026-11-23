"""USB4 enumeration from the emulated host side of the MU1316 OTG port."""
from collections import deque
import os
import struct
import time

from .run import qmp_connection
from ..legacy_ios.ncm_link import decode_ntb, encode_ntb

USB_OP = {"path": "/machine/usb4", "property": "x-test-op"}


def descriptors(config):
    offset = 0
    while offset < len(config):
        size = config[offset]
        if size < 2 or offset + size > len(config):
            raise ValueError("Truncated USB descriptor")
        desc = config[offset:offset + size]
        if desc[1] == 4 and size < 9:
            raise ValueError("Truncated USB interface")
        if desc[1] == 5 and size < 7:
            raise ValueError("Truncated USB endpoint")
        yield desc
        offset += size


def ncm_data_interface(config):
    data_interface = None
    has_ncm = False
    for desc in descriptors(config):
        if desc[1] == 4:
            if desc[5:7] == b"\x02\x0d":
                has_ncm = True
            if desc[3:8] == bytes.fromhex("01020a0001"):
                data_interface = desc[2]
    if not has_ncm or data_interface is None:
        raise ValueError("QNX configuration has no active NCM data interface")
    return data_interface


def enumerate_accessory(monitor, deadline, log, enable_ncm=False):
    """Act as a USB test host. The guest driver must answer EP0 from its own DMA queues."""
    with qmp_connection(monitor) as execute:

        def transaction(op, retry=()):
            print(op, file=log, flush=True)
            while time.monotonic() < deadline:
                execute("qom-set", **USB_OP, value=op)
                reply = execute("qom-get", **USB_OP)
                status, _, data = reply.partition(" ")
                if status == "ack":
                    print(reply, file=log, flush=True)
                    return bytes.fromhex(data)
                if status not in retry:
                    raise RuntimeError(f"USB4 {op} returned {reply}")
                time.sleep(.02)
            registers = []
            for offset in (0x1a8, 0x140, 0xa0, 0x1ac, 0x1bc, 0x1b8, 0x144):
                registers.append(execute("human-monitor-command",
                                         **{"command-line": f"xp /1wx {0x12530000 + offset:#x}"}).strip())
            raise TimeoutError(f"USB4 timed out at {op}: {', '.join(registers)}")

        address = 0

        def control(request_type, request, value, index=0, length=0, payload=b""):
            # Guest time runs independently of the QMP client. Let the QNX ISR
            # consume the preceding EP0 completion before issuing the next SETUP.
            while time.monotonic() < deadline:
                state = execute("human-monitor-command", **{"command-line": "xp /1wx 0x125301bc"})
                if not int(state.split()[-1], 16) & 0x10001:
                    break
                time.sleep(.01)
            if payload:
                length = len(payload)
            setup = struct.pack("<BBHHH", request_type, request, value, index, length)
            transaction(f"setup {address} {setup.hex()}")
            if not request_type & 0x80:
                if payload:
                    transaction(f"out {address} 0 {payload.hex()}", ("nak",))
                if transaction(f"in {address} 0 64", ("nak",)):
                    raise ValueError("Expected empty control status packet")
                return b""
            response = bytearray()
            while len(response) < length:
                part = transaction(f"in {address} 0 64", ("nak",))
                response.extend(part)
                if len(part) < 64:
                    break
            transaction(f"out {address} 0", ("nak",))
            if len(response) != length:
                raise ValueError(f"USB4 request {setup.hex()} returned {len(response)} bytes")
            return bytes(response)

        transaction("attach hs")
        transaction("reset", ("timeout",))
        time.sleep(.05)
        transaction("reset-end")
        device = control(0x80, 6, 0x100, length=18)
        if device[:2] != b"\x12\x01" or device[7:12] != bytes.fromhex("40961a1820"):
            raise ValueError(f"Unexpected USB4 accessory descriptor: {device.hex()}")
        control(0, 5, 1)  # SET_ADDRESS takes effect after the status transaction.
        address = 1
        header = control(0x80, 6, 0x200, length=9)
        total = int.from_bytes(header[2:4], "little")
        if header[:2] != b"\x09\x02" or not 9 <= total <= 4096:
            raise ValueError("Invalid USB configuration descriptor")
        config = control(0x80, 6, 0x200, length=total)
        if config[:9] != header:
            raise ValueError("USB configuration descriptor changed during enumeration")
        data_interface = ncm_data_interface(config)
        control(0, 9, header[5])
        ncm = {}
        if enable_ncm:
            ncm = ncm_endpoints(config, data_interface)
            params = control(0xa1, 0x80, 0, ncm["control"], 28)
            values = struct.unpack("<HHIHHHHIHHHH", params)
            if values[0] != 28 or not values[1] & 1 or min(values[2], values[7]) < 2048:
                raise ValueError("Guest does not support NCM16 Ethernet")
            ncm.update(input_size=min(16384, values[2]), output_size=values[7],
                       divisor=values[8], remainder=values[9], alignment=values[10])
            control(0x21, 0x86, 0, ncm["control"], payload=struct.pack("<I", ncm["input_size"]))
        control(1, 11, 1, data_interface)
        if control(0x80, 8, 0, length=1) != header[5:6]:
            raise ValueError("QNX did not select the requested configuration")
        if control(0x81, 10, 0, data_interface, 1) != b"\x01":
            raise ValueError("QNX did not select the NCM data interface")
        return {"device_descriptor": device.hex(), "configuration_descriptor": config.hex(),
                "configuration": header[5], "ncm_interface": data_interface, "alternate_setting": 1, **({"ncm": ncm} if enable_ncm else {})}


def iap_input_endpoint(config, direction=0x80):
    """Find one bulk pipe (IN by default) of the Audi iAP2 interface in the live descriptor."""
    active = False
    matches = []
    for desc in descriptors(config):
        if desc[1] == 4:
            active = desc[3] == 0 and desc[5:8] == bytes.fromhex("fff000")
        elif active and desc[1] == 5 and desc[2] & 0x80 == direction and desc[3] & 3 == 2:
            matches.append((desc[2] & 15, int.from_bytes(desc[4:6], "little")))
    if len(matches) != 1 or not matches[0][0] or matches[0][1] != 512:
        raise ValueError("Expected one high-speed iAP2 bulk endpoint per direction")
    return matches[0]


def observe_iap_detection(monitor, config, deadline):
    """Read the first accessory link announcement. Leave authentication to the peers."""
    endpoint, size = iap_input_endpoint(config)
    result = {"in_endpoint": endpoint, "in_bytes": 0, "nak_count": 0, "detection_seen": False}
    with qmp_connection(monitor) as execute:
        while time.monotonic() < deadline:
            execute("qom-set", **USB_OP, value=f"in 1 {endpoint} {size}")
            status, _, data = execute("qom-get", **USB_OP).partition(" ")
            if status == "ack":
                packet = bytes.fromhex(data)
                result["in_bytes"] += len(packet)
                if packet == bytes.fromhex("ff550200ee10"):
                    result["detection_seen"] = True
                    break
            elif status == "nak":
                result["nak_count"] += 1
            else:
                raise RuntimeError(f"iAP2 bulk IN returned {status}")
            time.sleep(.02)
    return result


def ncm_endpoints(config, data_interface):
    active = False
    endpoints = {}
    for desc in descriptors(config):
        if desc[1] == 4:
            active = desc[2] == data_interface and desc[3] == 1
            if desc[5:7] == bytes.fromhex("020d"):
                endpoints["control"] = desc[2]
        if active and desc[1] == 5 and desc[3] & 3 == 2:
            direction = "in" if desc[2] & 0x80 else "out"
            endpoints[direction] = desc[2] & 15
            endpoints[direction + "_packet"] = int.from_bytes(desc[4:6], "little")
    if set(endpoints) != {"control", "in", "out", "in_packet", "out_packet"} or any(
            endpoints[d + "_packet"] != 512 for d in ("in", "out")):
        raise ValueError("Missing high-speed NCM bulk endpoints")
    return endpoints


def token(execute, op):
    """One bulk transaction as the test host. None means the guest answered NAK."""
    execute("qom-set", **USB_OP, value=op)
    reply = execute("qom-get", **USB_OP)
    status, _, data = reply.partition(" ")
    # timeout: no device answers right now (SI restarting the device stack).
    if status in ("nak", "timeout"):
        return None
    if status != "ack":
        raise RuntimeError(f"USB {op.split()[0]} returned {status}")
    return bytes.fromhex(data)


def iap_packets(data):
    """Split one bulk transfer into iAP2 link packets (or the six-byte detect sequence)."""
    packets = []
    while data:
        size = 6 if data[:2] == b"\xff\x55" else int.from_bytes(data[2:4], "big") if data[:2] == b"\xff\x5a" else 0
        if not 6 <= size <= len(data):
            raise ValueError("Audi iAP2 pipe returned a partial or foreign packet: " + bytes(data[:16]).hex())
        packets.append(bytes(data[:size]))
        data = data[size:]
    return packets


def control_params(body):
    """Parameters of an iAP2 control message, in order, repeats allowed."""
    out, pos = [], 6
    while pos < len(body):
        size, kind = struct.unpack_from(">HH", body, pos)
        if size < 4 or pos + size > len(body):
            raise ValueError("truncated iAP2 parameter")
        out.append((kind, body[pos + 4:pos + size]))
        pos += size
    return out


def pack_params(items):
    return b"".join(struct.pack(">HH", len(v) + 4, k) + v for k, v in items)


def translate_identification(body, carplay_interface=2):
    """Adapt the head unit's USB transport to vphone's real USB role.

    In the car the iPhone becomes USB host after the role switch, so stock DIO
    identifies a USBHostTransportComponent (16) whose CarPlay interface is the
    Audi gadget's NCM. vphone stays a USB device of the Mac and carries CarPlay
    on its own NCM function, so iOS needs a USBDeviceTransportComponent (15) and
    the phone's NCM data interface. Nothing else in the message changes.
    """
    items = [(k, v) for k, v in control_params(body) if k != 15]
    host = [i for i, (k, _) in enumerate(items) if k == 16]
    if len(host) != 1:
        return body
    subs = [(k, struct.pack(">B", carplay_interface) if k == 3 else v) for k, v in control_params(b"\0" * 6 + items[host[0]][1])]
    items[host[0]] = (16, pack_params(subs))
    device = pack_params([(0, b"\0\0"), (1, b"USBDeviceTransport\0"), (2, b"")])
    items.insert(host[0], (15, device))
    params = pack_params(items)
    return struct.pack(">HHH", 0x4040, len(params) + 6, 0x1D01) + params


def iap2_link(control, sequence, acknowledgement, session, payload):
    header = struct.pack(">HHBBBB", 0xFF5A, len(payload) + (10 if payload else 9),
                         control, sequence, acknowledgement, session)
    frame = header + bytes((-sum(header) & 255,))
    return frame + payload + bytes((-sum(payload) & 255,)) if payload else frame


class IapRelay:
    """Carry raw iAP2 between the Audi vendor bulk pipes and the phone's accessory stream.

    Both ends keep their own link state: stock DIO on one side, iOS accessoryd on the other.
    """
    def __init__(self, execute, config, stream, log):
        self.execute, self.stream, self.log = execute, stream, log
        (self.in_ep, self.size), (self.out_ep, _) = iap_input_endpoint(config), iap_input_endpoint(config, 0)
        self.received = bytearray()
        self.pending = deque()
        self.to_phone = self.to_audi = 0

    def pump(self):
        for _ in range(16):
            part = token(self.execute, f"in 1 {self.in_ep} {self.size}")
            if part is None:
                break
            self.received.extend(part)
            if len(part) < self.size:
                for packet in iap_packets(bytes(self.received)):
                    if packet[:2] == b"\xff\x5a" and len(packet) > 15 and packet[9:11] == b"\x40\x40" \
                            and packet[13:15] == b"\x1d\x01":
                        cp_if = int(os.environ.get("MHI2Q_CARPLAY_INTERFACE", "2"))
                        payload = translate_identification(packet[9:-1], carplay_interface=cp_if)
                        packet = iap2_link(packet[4], packet[5], packet[6], packet[7], payload)
                        print(f"audi>phone identification translated to vphone's USB device role (carplay_interface={cp_if})",
                              file=self.log, flush=True)
                    print("audi>phone", packet.hex(), file=self.log, flush=True)
                    self.stream.send(packet)
                    self.to_phone += 1
                self.received.clear()
        for packet in self.stream.receive():
            print("phone>audi", packet.hex(), file=self.log, flush=True)
            self.pending.extend(packet[i:i + self.size] for i in range(0, len(packet), self.size))
            if len(packet) % self.size == 0:
                self.pending.append(b"")
            self.to_audi += 1
        while self.pending and token(self.execute, f"out 1 {self.out_ep} {self.pending[0].hex()}") is not None:
            self.pending.popleft()


class NcmRelay:
    """Forward NCM16 on the Audi controller's bulk pipes to the owned phone NIC."""
    def __init__(self, execute, ncm, capture, pcap=None):
        self.execute = execute
        self.ncm = ncm
        self.capture = capture
        self.pcap = pcap
        if pcap:
            pcap.write(struct.pack("<IHHiIII", 0xa1b2c3d4, 2, 4, 0, 0, 65535, 1))
        self.pending = deque()
        self.received = bytearray()
        self.sequence = 0
        self.sent_frames = 0
        self.received_frames = 0

    def record(self, frame):
        if self.pcap:
            now = time.time()
            self.pcap.write(struct.pack("<IIII", int(now), int(now % 1 * 1e6), len(frame), len(frame)) + frame)
            self.pcap.flush()

    def token(self, op):
        return token(self.execute, op)

    def pump(self):
        n = self.ncm
        for _ in range(32):
            part = self.token(f"in 1 {n['in']} {n['in_packet']}")
            if part is None:
                break
            self.received.extend(part)
            if len(self.received) > n["input_size"]:
                raise ValueError("USB receive exceeded negotiated NTB size")
            if len(part) < n["in_packet"] or len(self.received) == n["input_size"]:
                if self.received:
                    for frame in decode_ntb(bytes(self.received)):
                        self.record(frame)
                        self.capture.send(frame)
                        self.received_frames += 1
                    self.received.clear()
        for _ in range(32):
            if not self.pending:
                packet = self.capture.receive()
                if packet is None:
                    break
                self.record(packet[1])
                block = encode_ntb(packet[1], self.sequence, n["divisor"], n["remainder"], n["alignment"])
                if len(block) > n["output_size"]:
                    raise ValueError("USB transmit exceeded negotiated NTB size")
                self.sequence += 1
                size = n["out_packet"]
                self.pending.extend(block[i:i + size] for i in range(0, len(block), size))
                if len(block) < n["output_size"] and len(block) % size == 0:
                    self.pending.append(b"")
            if self.token(f"out 1 {n['out']} {self.pending[0].hex()}") is None:
                break
            self.pending.popleft()
            if not self.pending:
                self.sent_frames += 1
