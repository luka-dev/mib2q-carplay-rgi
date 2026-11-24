"""Join only the owned QEMU vmnet member to the owned vphone NAT bridge."""
from __future__ import annotations
import json
import os
from pathlib import Path
import re
import select
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time

from . import ethernet, lab
from tests.carplay_lab.common import qnx_receiver

CONFIG="wireless-native-link-config.json"
STATE="wireless-native-link-state.json"


def topology(text: str) -> dict:
    """Parse ifconfig without assigning ownership to an unrelated member."""
    names=set();bridges={};cache={};current=None
    for line in text.splitlines():
        match=re.match(r"^(\w+):",line)
        if match:
            current=match[1];names.add(current)
            if re.fullmatch(r"bridge\d+",current):bridges[current]=set()
        elif current in bridges:
            match=re.search(r"\bmember: (\w+)\b",line)
            if match:bridges[current].add(match[1])
            match=re.match(r"\s+([0-9a-f:]+)\s+Vlan\d+\s+(vmenet\d+)\s",line)
            if match:
                mac=bytes(int(part,16) for part in match[1].split(":"))
                if len(mac)==6:cache[mac.hex()]=(current,match[2])
    return {"names":names,"bridges":bridges,"cache":cache}


def snapshot() -> dict:
    observed=topology(subprocess.run(["/sbin/ifconfig","-a"],capture_output=True,text=True,check=True).stdout)
    # Darwin omits the forwarding cache in `ifconfig -a`; query virtual
    # bridges explicitly to bind the guest MAC to its actual member.
    for bridge,members in observed["bridges"].items():
        if members and all(re.fullmatch(r"vmenet\d+",member) for member in members):
            detail=topology(subprocess.run(["/sbin/ifconfig",bridge],capture_output=True,text=True,check=True).stdout)
            observed["cache"].update(detail["cache"])
    return observed


def state() -> dict:
    path=lab.OUT/STATE
    return json.loads(path.read_text()) if path.exists() else {}


def save_state(value: dict) -> None:
    path=lab.OUT/STATE
    if path.is_symlink() or not path.is_file():raise ValueError("prepare network state as the VM owner first")
    owner=path.stat();temporary=None
    try:
        with tempfile.NamedTemporaryFile(mode="w",dir=lab.OUT,prefix=".wireless-link-",delete=False) as stream:
            temporary=Path(stream.name)
            json.dump(value,stream,indent=2);stream.write("\n")
        temporary.chmod(0o600)
        if os.geteuid()==0:os.chown(temporary,owner.st_uid,owner.st_gid)
        temporary.replace(path)
    finally:
        if temporary is not None:temporary.unlink(missing_ok=True)


def _linux_prepare(settings: dict, machine: dict, info: dict) -> dict:
    if info.get("model") not in ("iPhone99,11", "iPhone17,3") or info.get("ios_version") != "26.6.2":
        raise ValueError("owned native VM profile differs")
    addresses = [row.split()[1] for row in info["network"]["addresses"]
                 if re.fullmatch(r"en\d+ 192\.168\.64\.\d+", row)]
    if len(addresses) != 1:
        raise ValueError("owned VM has no unique 192.168.64.x address")
    iface = os.environ.get("VPHONE_WIRELESS_IFACE", "vphone0").strip() or "vphone0"
    sys_addr = Path("/sys/class/net") / iface / "address"
    if not sys_addr.is_file():
        raise ValueError(f"Linux wireless tap interface {iface} is not present")
    host_mac = sys_addr.read_text().strip().replace(":", "").lower()
    result = {
        "transport": "linux-socket",
        "udid": machine["udid"],
        "vm_ip": addresses[0],
        "host_iface": iface,
        "host_mac": host_mac,
        "qnx_socket": "127.0.0.1:32501",
    }
    lab.save(CONFIG, result)
    path = lab.OUT / STATE
    if not path.exists():
        path.write_text("{}\n")
        path.chmod(0o600)
    save_state({"status": "prepared", **result})
    return result


def _ones_complement(data: bytes | memoryview) -> int:
    total = 0
    length = len(data)
    even = length & ~1
    if even:
        total = sum(struct.unpack_from(f"!{even // 2}H", data, 0))
    if length & 1:
        total += data[even] << 8
    while total >> 16:
        total = (total & 0xFFFF) + (total >> 16)
    return (~total) & 0xFFFF


def fix_offloaded_checksums(frame: bytes) -> bytes:
    """Complete virtio-net TX-offloaded TCP/UDP checksums before injecting into QNX."""
    if len(frame) < 34:
        return frame
    ethertype = struct.unpack_from("!H", frame, 12)[0]
    if ethertype == 0x0800:  # IPv4
        ihl = (frame[14] & 0x0F) * 4
        if ihl < 20 or len(frame) < 14 + ihl:
            return frame
        total_len = struct.unpack_from("!H", frame, 16)[0]
        if total_len < ihl or 14 + total_len > len(frame):
            return frame
        proto = frame[23]
        if proto not in (6, 17):
            return frame
        # Skip fragmented IPv4 packets
        if struct.unpack_from("!H", frame, 20)[0] & 0x3FFF:
            return frame
        l4_off = 14 + ihl
        l4_len = total_len - ihl
        csum_field = 16 if proto == 6 else 6
        if l4_len < csum_field + 2:
            return frame
        out = bytearray(frame)
        # Recompute IPv4 header checksum too in case it was offloaded
        out[24] = 0
        out[25] = 0
        struct.pack_into("!H", out, 24, _ones_complement(memoryview(out)[14:14 + ihl]))
        out[l4_off + csum_field] = 0
        out[l4_off + csum_field + 1] = 0
        pseudo = bytes(out[26:34]) + struct.pack("!BBH", 0, proto, l4_len)
        ck = _ones_complement(pseudo + bytes(out[l4_off:l4_off + l4_len]))
        if proto == 17 and ck == 0:
            ck = 0xFFFF
        struct.pack_into("!H", out, l4_off + csum_field, ck)
        return bytes(out)
    if ethertype == 0x86DD and len(frame) >= 54:  # IPv6 (no extension headers)
        payload_len = struct.unpack_from("!H", frame, 18)[0]
        proto = frame[20]
        if proto not in (6, 17) or 54 + payload_len > len(frame):
            return frame
        csum_field = 16 if proto == 6 else 6
        if payload_len < csum_field + 2:
            return frame
        out = bytearray(frame)
        out[54 + csum_field] = 0
        out[54 + csum_field + 1] = 0
        pseudo = bytes(out[22:54]) + struct.pack("!II", payload_len, proto)
        ck = _ones_complement(pseudo + bytes(out[54:54 + payload_len]))
        if proto == 17 and ck == 0:
            ck = 0xFFFF
        struct.pack_into("!H", out, 54 + csum_field, ck)
        return bytes(out)
    return frame


def should_forward_to_qnx(frame: bytes, qnx_mac: bytes) -> bool:
    """Forward unicast to QNX plus broadcast/multicast, dropping QNX's own reflections."""
    if len(frame) < 14:
        return False
    dst, src = frame[0:6], frame[6:12]
    if src == qnx_mac:
        return False
    return dst == qnx_mac or (dst[0] & 1) != 0


def run_linux_bridge(iface: str, qnx_mac_hex: str, host: str = "127.0.0.1", port: int = 32501) -> None:
    """Relay L2 Ethernet frames between Linux vphone0 tap and QEMU usb-net socket."""
    qnx_mac = bytes.fromhex(qnx_mac_hex.replace(":", ""))
    if len(qnx_mac) != 6:
        raise ValueError("invalid QNX MAC")
    stop = {"flag": False}

    def _stop(_sig, _frame):
        stop["flag"] = True

    signal.signal(signal.SIGTERM, _stop)
    signal.signal(signal.SIGINT, _stop)

    cap = ethernet.Capture(iface)
    sock = None
    try:
        deadline = time.monotonic() + 15
        while not stop["flag"] and time.monotonic() < deadline:
            try:
                sock = socket.create_connection((host, port), timeout=1.0)
                break
            except OSError:
                time.sleep(0.1)
        if sock is None:
            raise RuntimeError(f"QEMU socket {host}:{port} did not accept connection")
        sock.setblocking(False)
        pending = bytearray()
        while not stop["flag"]:
            ready = select.select([sock, cap.fd], [], [], 0.1)[0]
            if sock in ready:
                chunk = sock.recv(65536)
                if not chunk:
                    break
                pending.extend(chunk)
                for frame in ethernet.frames(pending):
                    cap.send(frame)
            if cap.fd in ready:
                for _ in range(64):
                    packet = cap.receive()
                    if packet is None:
                        break
                    frame = packet[1]
                    if should_forward_to_qnx(frame, qnx_mac):
                        frame = fix_offloaded_checksums(frame)
                        sock.sendall(struct.pack(">I", len(frame)) + frame)
    finally:
        if sock is not None:
            sock.close()
        cap.close()


def prepare() -> dict:
    if os.geteuid()==0:raise PermissionError("prepare-link must run as the vphone owner")
    if state().get("status") in ("joined","moving"):raise RuntimeError("restore the previous owned link first")
    settings=lab.profile();machine=lab.require_machine(settings,"running")
    info=lab.rpc(settings,"device.info")["result"]
    if sys.platform == "linux":
        return _linux_prepare(settings, machine, info)
    if info.get("model")!="iPhone99,11" or info.get("ios_version")!="26.6.2":raise ValueError("owned native VM profile differs")
    addresses=[row.split()[1] for row in info["network"]["addresses"] if re.fullmatch(r"en0 192\.168\.64\.\d+",row)]
    if len(addresses)!=1:raise ValueError("owned VM has no unique NAT address")
    arp=subprocess.run(["arp","-n",addresses[0]],capture_output=True,text=True,check=True).stdout
    match=re.search(r" at ([0-9a-f:]+) on (bridge\d+) ",arp)
    if not match:raise ValueError("owned VM has no NAT MAC mapping")
    mac=bytes(int(part,16) for part in match[1].split(":"))
    observed=snapshot()["cache"].get(mac.hex())
    if len(mac)!=6 or mac[0]&1 or not observed or observed[0]!=match[2]:raise ValueError("owned VM bridge member differs")
    result={"udid":machine["udid"],"vm_ip":addresses[0],"vm_mac":mac.hex(),"target_bridge":observed[0],"vm_member":observed[1]}
    lab.save(CONFIG,result)
    path=lab.OUT/STATE
    if not path.exists():path.write_text("{}\n");path.chmod(0o600)
    save_state({"status":"prepared",**result})
    return result


def validate_target(config: dict, observed: dict) -> None:
    machine=json.loads((lab.OUT/"machine.json").read_text())
    target=config.get("target_bridge","")
    if (machine.get("udid")!=config.get("udid") or machine.get("name")!=lab.profile()["machine"] or
        not re.fullmatch(r"bridge\d+",target) or not re.fullmatch(r"vmenet\d+",config.get("vm_member","")) or
        observed["cache"].get(config.get("vm_mac"))!=(target,config["vm_member"])):
        raise ValueError("owned vphone NAT bridge changed")
    if any(not re.fullmatch(r"vmenet\d+",member) for member in observed["bridges"].get(target,set())):
        raise ValueError("refusing a bridge with physical network members")


def new_member(before: dict, after: dict) -> tuple[str,str]:
    candidates={name for name in after["names"]-before["names"] if re.fullmatch(r"vmenet\d+",name)}
    if len(candidates)!=1:raise ValueError("expected one newly created QEMU vmnet member")
    member=candidates.pop()
    sources=[bridge for bridge,members in after["bridges"].items() if member in members]
    if len(sources)!=1 or after["bridges"][sources[0]]!={member}:raise ValueError("new QEMU member is not on its own virtual bridge")
    return sources[0],member


def change(bridge: str, operation: str, member: str) -> None:
    if not re.fullmatch(r"bridge\d+",bridge) or not re.fullmatch(r"vmenet\d+",member) or operation not in ("addm","deletem"):
        raise ValueError("only owned virtual bridge operations are allowed")
    subprocess.run(["/sbin/ifconfig",bridge,operation,member],check=True)


def join(before: dict | None = None) -> dict:
    if state().get("status")!="prepared":raise ValueError("run prepare-link before starting the native QNX VM")
    config=json.loads((lab.OUT/CONFIG).read_text())
    if config.get("transport") == "linux-socket":
        pid = qnx_receiver.running()
        if not pid:
            raise RuntimeError("owned QNX VM exited before Linux wireless bridge join")
        record_path = qnx_receiver.OUT / "build-record.json"
        qnx_mac = json.loads(record_path.read_text()).get("qnx_mac", "40:54:00:12:34:56") if record_path.exists() else "40:54:00:12:34:56"
        log = (lab.OUT / "wireless-linux-bridge.log").open("w")
        bridge = subprocess.Popen(
            [sys.executable, "-m", "tests.carplay_lab.vphone.wireless_link",
             "bridge", config["host_iface"], qnx_mac],
            stdout=log, stderr=subprocess.STDOUT, start_new_session=True,
        )
        time.sleep(0.4)
        if bridge.poll() is not None:
            raise RuntimeError("Linux wireless L2 bridge exited immediately; see wireless-linux-bridge.log")
        record = {**config, "qnx_pid": pid, "qnx_mac": qnx_mac, "bridge_pid": bridge.pid, "status": "joined"}
        save_state(record)
        return record
    if os.geteuid()!=0:raise PermissionError("vmnet link setup requires sudo")
    deadline=time.monotonic()+10
    while True:
        observed=snapshot()
        if any(re.fullmatch(r"vmenet\d+",name) for name in observed["names"]-before["names"]):break
        if time.monotonic()>=deadline:raise RuntimeError("QEMU vmnet interface did not appear")
        time.sleep(.1)
    validate_target(config,observed)
    source,member=new_member(before,observed)
    pid=qnx_receiver.running()
    if not pid:raise RuntimeError("owned QNX VM exited before network join")
    record={**config,"qnx_pid":pid,"source_bridge":source,"qnx_member":member,"status":"moving"}
    save_state(record)
    try:
        change(source,"deletem",member)
        change(config["target_bridge"],"addm",member)
    except BaseException:
        leave()
        raise
    record["status"]="joined";save_state(record)
    return record


def leave() -> dict:
    record=state()
    if record.get("status") not in ("joined","moving"):return record
    if record.get("transport") == "linux-socket":
        bpid = record.get("bridge_pid")
        if bpid:
            try:
                os.kill(int(bpid), signal.SIGTERM)
            except ProcessLookupError:
                pass
        record["status"] = "restored"
        save_state(record)
        return record
    if os.geteuid()!=0:raise PermissionError("restoring the owned vmnet link requires sudo")
    observed=snapshot();member=record["qnx_member"];source=record["source_bridge"];target=record["target_bridge"]
    pid=qnx_receiver.running()
    if pid is None and member not in observed["names"]:
        # vmnet removed its own adapter after an exited QEMU; no host mutation
        # is needed. A still-present member requires manual ownership review.
        record["status"]="restored";record["qnx_exited"]=True;save_state(record)
        return record
    if pid!=record["qnx_pid"]:raise RuntimeError("owned QNX process changed; link recovery needs review")
    if member not in observed["names"] or member==record["vm_member"]:
        raise RuntimeError("owned QNX virtual member disappeared or differs")
    memberships={bridge for bridge,members in observed["bridges"].items() if member in members}
    if memberships-{source,target}:raise RuntimeError("owned QNX member moved to an unexpected bridge")
    if record["vm_member"] not in observed["bridges"].get(target,set()):
        raise RuntimeError("owned vphone member moved")
    for bridge in (source,target):
        if bridge not in observed["bridges"] or any(not re.fullmatch(r"vmenet\d+",item) for item in observed["bridges"][bridge]):
            raise RuntimeError("refusing restoration through a physical or missing bridge")
    if member in observed["bridges"].get(target,set()):change(target,"deletem",member)
    if member not in observed["bridges"].get(source,set()):change(source,"addm",member)
    record["status"]="restored";save_state(record)
    return record


if __name__ == "__main__":
    if len(sys.argv) == 4 and sys.argv[1] == "bridge":
        run_linux_bridge(sys.argv[2], sys.argv[3])
    else:
        raise SystemExit("usage: wireless_link.py bridge <iface> <qnx_mac>")
