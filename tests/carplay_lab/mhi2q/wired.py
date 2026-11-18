"""Check the wired vphone path from the stock MU1316 USB and network drivers."""
import argparse
import fcntl
import io
import ipaddress
import json
import os
import plistlib
from pathlib import Path
import re
import select
import socket
import shutil
import struct
import subprocess
import tarfile
import tempfile
import time

from ..vphone import ethernet, lab
from .engine_build import BINARY, LAB
from .fixture import DEFAULT_KIT, digest, validate
from .run import LIMIT, guest_command, payload, screendump


def phone_ip(settings):
    info = lab.client("guest", "rpc", settings["machine"], "device.network", "{}", "--root", str(lab.LIBRARY))
    ips = [row.split()[1].split("%")[0] for row in info["result"]["addresses"] if row.startswith("en2 fe80:")]
    if len(ips) != 1 or not ipaddress.IPv6Address(ips[0]).is_link_local:
        raise ValueError("vphone has no unique primary NCM link-local address")
    return ips[0]



def verify_endpoint(vm, endpoint):
    # IORegistry can return a transient read error. Pause forwarding until the
    # same USB interface is positively identified again.
    for attempt in range(3):
        try:
            current = ethernet.discovery(vm["udid"])
        except subprocess.SubprocessError:
            if attempt == 2:
                raise
            time.sleep(.15)
            continue
        if current != endpoint:
            raise RuntimeError("owned vphone USB interface changed")
        return

def direct_device(udid):
    tree = plistlib.loads(subprocess.check_output(["ioreg", "-a", "-r", "-c", "IOUSBHostDevice"], timeout=10))
    owned = [row for row in tree if row.get("USB Serial Number", "").rstrip("\0") == udid.replace("-", "")
             and row.get("USB Product Name") == "iPhone Research Environment Virtual Machine"
             and (row.get("idVendor"), row.get("idProduct")) == (0x05ac, 0x12a8)]
    if len(owned) != 1:
        raise RuntimeError("The active Launchpad guest has no unique matching USB device")
    cmd = [BINARY, "-M", "virt", "-S", "-display", "none", "-nodefaults", "-monitor", "stdio"]
    output = subprocess.run(cmd, input="info usbhost\nquit\n", capture_output=True, text=True,
                            timeout=10, check=True).stdout
    matches = re.findall(r"Bus (\d+), Addr (\d+),[^\n]+\n\s*Class \w+: USB device 05ac:12a8, "
                         r"iPhone Research Environment Virtual Machine\s*(?=\n)", output)
    if len(matches) != 1:
        raise RuntimeError("QEMU did not find exactly one virtual iPhone")
    bus, addr = matches[0]
    if int(addr) != owned[0].get("USB Address"):
        raise RuntimeError("The virtual phone changed USB address during discovery; retry")
    return f"usb-host,hostbus={bus},hostaddr={addr},vendorid=0x05ac,productid=0x12a8,guest-reset=off"


def evidence(trace, peer):
    devices = trace.partition("MHI2Q_USB_LIST_BEGIN")[2].partition("MHI2Q_USB_LIST_END")[0]
    rows = devices.split("Device Address")[1:]
    iphone = any(re.search(r"Vendor\s*:\s*0x05ac\b", row, re.I) and
                 re.search(r"Product\s*:\s*0x12a8\b", row, re.I) for row in rows)
    replies = re.findall(r"bytes from ([a-fA-F0-9:]+)%ecm0, icmp_seq=(\d+)", trace) if peer else ()
    return {"ehci": bool(re.search(r"USB \d+ \(EHCI\)", devices, re.I)), "iphone_on_guest_usb": iphone,
            "unique_peer_replies": len({seq for addr, seq in replies if ipaddress.IPv6Address(addr) ==
                                        ipaddress.IPv6Address(peer)})}


def check(args):
    validate(args.kit)
    settings = lab.profile()
    vm = lab.require_machine(settings, "running")
    endpoint = ethernet.discovery(vm["udid"]) if args.transport == "ncm" else None
    ip = phone_ip(settings) if endpoint else ""
    directory = Path(tempfile.mkdtemp(prefix="wired-" + args.transport + "-", dir=LAB))
    print(directory, flush=True)
    patch = directory / "patch.tar"
    hashes = payload(args.installer, patch)
    with tarfile.open(patch, "a", format=tarfile.USTAR_FORMAT) as archive:
        address = (ip + "\n").encode()
        item = tarfile.TarInfo("wired-peer")
        item.size = len(address)
        archive.addfile(item, io.BytesIO(address))
    if patch.stat().st_size > LIMIT:
        raise ValueError("Wired test payload exceeds the guest slot")
    with tempfile.TemporaryDirectory(prefix="mu1316-link-", dir="/tmp") as tmp:
        monitor, stream = Path(tmp) / "qmp", Path(tmp) / "net"
        devices = ["-chardev", "null,id=keypad"]
        if args.transport == "usb":
            devices += ["-nic", "none", "-device", direct_device(vm["udid"])]
        else:
            devices += ["-netdev", f"stream,id=phone,addr.type=unix,addr.path={stream},server=on",
                        "-device", "usb-net,id=nic,netdev=phone,mac=52:54:00:31:16:25"]
        # Pin this inode for the run even if wired-prepare installs a newer build.
        image = directory / "boot.ifs"
        try:
            os.link(args.image, image)
        except OSError:
            shutil.copyfile(args.image, image)
        persist = args.image.with_suffix(".persist.img").resolve(strict=True)
        if persist.stat().st_size != 8388608:
            raise ValueError("Rebuild the 8 MiB wired guest volume with wired-prepare")
        devices.extend(["-device", f"loader,file={str(persist).replace(',', ',,')},addr=0xd2200000,force-raw=on"])
        cmd = guest_command(directory, args.kit, BINARY, monitor, "virt,mhi2q-ehci=on", image, devices)
        counts = {"guest_to_ncm": 0, "ncm_to_guest": 0}
        capture = ethernet.Capture(endpoint["interface"]) if args.transport == "ncm" else None
        connection = None
        trace = ""
        error = None
        menu_visible = False
        env = dict(os.environ)
        for key, name in (("GLP_TEX_DUMP_DIR", "textures"), ("GLP_SHADER_DUMP_DIR", "shaders"),
                          ("GLP_TEXSWAP_DIR", "texswap")):
            (directory / name).mkdir()
            env[key] = str(directory / name)
        try:
            with (directory / "host.log").open("wb") as log, subprocess.Popen(
                    cmd, cwd=directory, stdout=log, stderr=subprocess.STDOUT, env=env) as proc:
                try:
                    deadline = time.monotonic() + args.timeout
                    verify = 0
                    incoming = bytearray()
                    while time.monotonic() < deadline and proc.poll() is None:
                        if endpoint and time.monotonic() >= verify:
                            verify_endpoint(vm, endpoint)
                            verify = time.monotonic() + 2
                        serial = directory / "serial.log"
                        trace = serial.read_text(errors="replace") if serial.exists() else ""
                        if any(marker in trace for marker in ("Unrecoverable HMI Error", "MHI2Q_STOCK_SI_EXITED", "Shutdown[0,")):
                            break
                        if "MHI2Q_PING_END" in trace:
                            if not args.menu:
                                break
                            if ("HMI STARTUP FINISHED" in trace and "MHI2Q_DIO_PRELOAD_PASS" in trace
                                    and "MHI2Q_STOCK_SI_STARTED" in trace
                                    and screendump(directory, monitor)):
                                menu_visible = True
                                break
                        if capture is None or not stream.exists():
                            time.sleep(.1)
                            continue
                        if connection is None:
                            connection = socket.socket(socket.AF_UNIX)
                            connection.settimeout(2)
                            connection.connect(str(stream))
                        ready = select.select([connection, capture.fd], [], [], .05)[0]
                        if connection in ready:
                            chunk = connection.recv(65536)
                            if not chunk:
                                break
                            incoming.extend(chunk)
                            for frame in ethernet.frames(incoming):
                                capture.send(frame)
                                counts["guest_to_ncm"] += 1
                        if capture.fd in ready:
                            for _ in range(64):
                                packet = capture.receive()
                                if packet is None:
                                    break
                                frame = packet[1]
                                connection.sendall(struct.pack(">I", len(frame)) + frame)
                                counts["ncm_to_guest"] += 1
                finally:
                    proc.terminate()
                    try:
                        proc.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        proc.kill()
        except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as exc:
            error = str(exc)
        finally:
            if connection is not None:
                connection.close()
            if capture:
                capture.close()
    result = dict(transport=args.transport, interface=endpoint["interface"] if endpoint else None, peer=ip or None, **counts, **evidence(trace, ip),
                  qemu_sha256=digest(BINARY), ifs_sha256=digest(image), installer_payload=hashes,
                  stock_si_started="MHI2Q_STOCK_SI_STARTED" in trace,
                  stock_si_exited="MHI2Q_STOCK_SI_EXITED" in trace,
                  probe_finished="MHI2Q_PING_END" in trace, menu_requested=args.menu, menu_visible=menu_visible,
                  usb_access_denied=" -3 [ACCESS]" in (directory / "host.log").read_text(errors="replace"))
    result["transport_pass"] = result["ehci"] and result["probe_finished"] and (
        result["iphone_on_guest_usb"] if args.transport == "usb" else result["unique_peer_replies"] > 0)
    if error:
        result["error"] = error
    menu_pass = menu_visible and result["stock_si_started"] and not result["stock_si_exited"]
    result["pass"] = not error and result["transport_pass"] and (not args.menu or menu_pass)
    (directory / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result))
    return result["pass"]


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("transport", choices=("usb", "ncm"))
    parser.add_argument("--installer", type=Path, required=True)
    parser.add_argument("--image", type=Path, default=LAB / "wired.ifs")
    parser.add_argument("--kit", type=Path, default=DEFAULT_KIT)
    parser.add_argument("--menu", action="store_true", help="keep the link open until the stock home menu is visible")
    parser.add_argument("--timeout", type=int, default=300)
    options = parser.parse_args()
    if options.timeout < 1:
        parser.error("timeout must be positive")
    options.image, options.kit = options.image.resolve(strict=True), options.kit.resolve(strict=True)
    with (LAB / ".vphone-link.lock").open("a") as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            parser.exit(2, "Another wired test owns the vphone USB link. Wait for it to finish.\n")
        raise SystemExit(0 if check(options) else 1)
