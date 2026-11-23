"""Check the wired vphone path from the stock MU1316 USB and network drivers."""
from contextlib import ExitStack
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
import signal
import socket
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import threading
import time

from ..vphone import ethernet, lab
from .engine_build import BINARY, LAB
from .fixture import DEFAULT_KIT, digest, validate
from .run import LIMIT, capture_menu, guest_command, has_menu_labels, payload, qmp_connection, screendump
from .usb4 import IapRelay, NcmRelay, enumerate_accessory, observe_iap_detection
from ..vphone.iap_stream import IapStream


# Uncomment the USB transports to resume the corresponding lab diagnostics.
ENABLED_TRANSPORTS = (
    "ncm", "mc",
    # "usb", "otg", "otg-ncm", "iap", "otg-host", "otg-phone",
)


# Stock MediaConnector hardware (models from mhi2q-emu W12/W33): hub 0424:4502 on the
# host EHCI root port 1, Hub Feature Controller 0424:2530 on hub port 3, the S2530
# USB->I2C bridge and the MFi chip behind it. Values are the mhi2q-emu mix-ins
# mediaconnector-mu1316 + mediaconnector-mfi30-diag (ASSUMED/DIAG there). The HFC
# serial is a lab value, not the fitted module's.
MC_DEVICES = [
    "-device", "mhi2q-usb-hub4502,bus=usb-bus.0,port=1,status-ep-address=0x81,"
               "status-ep-interval=12,port-reset-ns=10000000",
    "-device", "mhi2q-usb-fn,id=hfc,bus=usb-bus.0,port=1.3,function=hfc2530,"
               "iproduct-index=2,iserial-index=3,serial=MHI2QLAB0001",
    "-device", "mhi2q-s2530-bridge,usb-fn=hfc,id=br",
    # iPhone on hub port 1 until the role switch (engine apple_phone.c).
    "-device", "mhi2q-apple-phone,bus=usb-bus.0,port=1.1,serial=MHI2QLABPHONE0001",
    # After the switch the phone is USB host on the Audi OTG port (USB4).
    "-global", "mhi2q-hsusb.x-test-host=on",
    "-global", "mhi2q-s2530-bridge.por-dir=0", "-global", "mhi2q-s2530-bridge.por-out=0",
    "-global", "mhi2q-s2530-bridge.gpio-in-mask=0xffffff",
    "-global", "mhi2q-s2530-bridge.gpio-in=0x000400",
    "-global", "mhi2q-mfi-coproc.profile=3.0",
    "-global", "mhi2q-mfi-coproc.identity=0701030000000300",
    "-global", "mhi2q-mfi-coproc.auth-chardev=mfi",
]
MFI_BACKEND = Path(os.environ.get(
    "MHI2Q_MFI_BACKEND",
    str(Path(__file__).resolve().parents[5] / "mhi2q-emu/tests/work-packages/W33/mfi_auth_backend.py"),
))
_VENV_PYTHON = Path(__file__).resolve().parents[3] / "build/vphone-lab/venv/bin/python"
LAB_PYTHON = Path(os.environ.get(
    "MHI2Q_MFI_PYTHON",
    str(_VENV_PYTHON if _VENV_PYTHON.exists() else Path(sys.executable)),
))
CLUSTER_PLANE_PA = 0x0bc00000
CLUSTER_PLANE_SIZE = 0x300000
CLUSTER_WIDTH = 1440
CLUSTER_HEIGHT = 542
CLUSTER_PIXELS_SIZE = CLUSTER_WIDTH * CLUSTER_HEIGHT * 4
CLUSTER_TRAILER_OFFSET = 0x2ff000
CLUSTER_TRAILER_MAGIC = 0x434c5354


def phone_ip(settings):
    info = lab.rpc(settings, "device.network")
    addresses = info.get("result", {}).get("addresses", [])
    preferred = os.environ.get("VPHONE_GUEST_IFACE", "").strip()
    if preferred:
        prefixes = (preferred + " fe80:",)
    elif sys.platform == "darwin":
        prefixes = ("en2 fe80:",)
    else:
        prefixes = ("en2 fe80:", "en0 fe80:", "en1 fe80:", "en")
    for prefix in prefixes:
        if prefix == "en":
            ips = [row.split()[1].split("%")[0] for row in addresses
                   if row.startswith("en") and " fe80:" in row]
        else:
            ips = [row.split()[1].split("%")[0] for row in addresses if row.startswith(prefix)]
        if len(ips) == 1 and ipaddress.IPv6Address(ips[0]).is_link_local:
            return ips[0]
    raise ValueError("vphone has no unique primary NCM link-local address")


def inspect_cluster_dumps(directory):
    """Parse cluster-NNN.rgba dumps, emit cluster-NNN.ppm, and summarize frame trailers."""
    dumps = sorted(directory.glob("cluster-*.rgba"))
    counters = []
    coded_size = None
    for dump in dumps:
        data = dump.read_bytes()
        if len(data) < CLUSTER_TRAILER_OFFSET + 16:
            continue
        magic, count, coded_w, coded_h = struct.unpack_from("<4I", data, CLUSTER_TRAILER_OFFSET)
        if magic != CLUSTER_TRAILER_MAGIC or count == 0:
            continue
        counters.append(count)
        if coded_w and coded_h:
            coded_size = [coded_w, coded_h]
        rgb = bytearray(CLUSTER_WIDTH * CLUSTER_HEIGHT * 3)
        px = memoryview(data)[:CLUSTER_PIXELS_SIZE]
        rgb[0::3] = px[0::4]
        rgb[1::3] = px[1::4]
        rgb[2::3] = px[2::4]
        ppm = dump.with_suffix(".ppm")
        ppm.write_bytes(f"P6\n{CLUSTER_WIDTH} {CLUSTER_HEIGHT}\n255\n".encode() + rgb)
    return {
        "cluster_dumps_valid": len(counters),
        "alt_trailer_frames": counters[-1] if counters else 0,
        "alt_coded_size": coded_size,
        "alt_frames_advancing": len(counters) >= 2 and counters[-1] > counters[0],
    }



def verify_endpoint(vm, endpoint):
    # IORegistry can return a transient read error. Pause forwarding until the
    # same USB interface is positively identified again.
    for attempt in range(3):
        try:
            current = ethernet.discovery(vm["udid"])
        except (subprocess.SubprocessError, ValueError):  # ValueError: truncated ioreg plist
            if attempt == 2:
                raise
            time.sleep(.15)
            continue
        if current != endpoint:
            raise RuntimeError("owned vphone USB interface changed")
        return

def direct_device(udid, guest_bus="usb-bus.0"):
    if sys.platform != "darwin":
        raise RuntimeError("direct USB passthrough via ioreg is macOS-only")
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
    return f"usb-host,bus={guest_bus},hostbus={bus},hostaddr={addr},vendorid=0x05ac,productid=0x12a8,guest-reset=off"


def usb_device_ids(listing):
    ids = set()
    for block in re.split(r"^\s*Device Address\s*:", listing, flags=re.M)[1:]:
        vendor = re.search(r"^\s*Vendor\s*:\s*0x([0-9a-f]{4})\b", block, re.I | re.M)
        product = re.search(r"^\s*Product\s*:\s*0x([0-9a-f]{4})\b", block, re.I | re.M)
        if vendor and product:
            ids.add(f"{vendor[1]}:{product[1]}".lower())
    return ids


def evidence(trace, peer, interface="ecm0"):
    lines = set(trace.splitlines())
    devices = trace.partition("MHI2Q_USB_LIST_BEGIN")[2].partition("MHI2Q_USB_LIST_END")[0]
    iphone = "05ac:12a8" in usb_device_ids(devices)
    replies = re.findall(rf"bytes from ([a-fA-F0-9:]+)%{re.escape(interface)}, icmp_seq=(\d+)", trace) if peer else ()
    return {"ehci": bool(re.search(r"USB \d+ \(EHCI\)", devices, re.I)), "iphone_on_guest_usb": iphone,
            "main_display_configured": ("[wfd] wfdSetPortMode port 4 -> 1024x480" in lines
                                        and "[wfd] bind pipeline 2 -> port 4" in lines),
            "unique_peer_replies": len({seq for addr, seq in replies if ipaddress.IPv6Address(addr) ==
                                        ipaddress.IPv6Address(peer)})}


def dio_otg_snapshot(trace, after_hmi):
    if after_hmi:
        trace = trace.partition("HMI STARTUP FINISHED")[2]
    for part in trace.split("MHI2Q_IAP_DIO_BEGIN")[1:]:
        snapshot, end, _ = part.partition("MHI2Q_IAP_DIO_END")
        if end and re.search(r"^\s*\d+\s+\S*dio_manager[ \t]*$", snapshot, re.M):
            return bool(re.search(r"^[ \t]*\d+s?\s+\d+[^\n]*/dev/otg-cinemo[ \t]*$", snapshot, re.M))
    return None


def wired_payload(installer, patch, ip, probe=""):
    hashes = payload(installer, patch)
    with tarfile.open(patch, "a", format=tarfile.USTAR_FORMAT) as archive:
        address = (ip + "\n" + probe + "\n").encode()
        item = tarfile.TarInfo("wired-peer")
        item.size = len(address)
        archive.addfile(item, io.BytesIO(address))
    if patch.stat().st_size > LIMIT:
        raise ValueError("Wired test payload exceeds the guest slot")
    return hashes


def check(args):
    mc = args.transport == "mc"
    otg = args.transport in ("otg", "otg-ncm", "iap")
    relay_phone = args.transport == "otg-ncm"
    host_port = args.transport in ("otg-host", "otg-phone")
    finished = "MHI2Q_OTG_PING_END" if relay_phone else "MHI2Q_PING_END"
    if host_port:
        finished = "MHI2Q_USB4_HOST_END"
    if mc:
        finished = "MHI2Q_MC_END"
    validate(args.kit)
    no_phone = getattr(args, "no_phone", False)
    settings = lab.profile()
    vm = lab.require_machine(settings, "running") if (not no_phone and args.transport not in ("otg", "iap", "otg-host")) else None
    # mc finds the phone's NCM interface only when the relay starts: the owned
    # vphone USB device re-enumerates on the Mac between runs.
    endpoint = ethernet.discovery(vm["udid"]) if args.transport in ("ncm", "otg-ncm") else None
    ip = phone_ip(settings) if endpoint else ""
    directory = Path(tempfile.mkdtemp(prefix="wired-" + args.transport + "-", dir=LAB))
    print(directory, flush=True)
    probe = "iap" if args.transport == "iap" else "otg" if otg else args.transport
    if args.transport == "iap" and args.menu:
        probe = "iap-menu"
    if host_port:
        probe = "host"
    if mc:
        probe = "mc"
    hashes = wired_payload(args.installer, directory / "patch.tar", ip, probe)
    with tempfile.TemporaryDirectory(prefix="mu1316-link-", dir="/tmp") as tmp:
        monitor, stream = Path(tmp) / "qmp", Path(tmp) / "net"
        live = getattr(args, "live", False)
        keypad_sock = Path(tmp) / "keypad"
        labctl_sock = Path(tmp) / "labctl"
        audio_sock = Path(tmp) / "audio"
        live_fb = (directory / "live.fb") if live else None
        if live:
            devices = [
                "-chardev", f"socket,id=keypad,path={keypad_sock},server=on,wait=off",
                "-chardev", f"socket,id=labctl,path={labctl_sock},server=on,wait=off",
                "-chardev", f"socket,id=audio,path={audio_sock},server=on,wait=off",
            ]
        else:
            devices = ["-chardev", "null,id=keypad"]
        backend = None
        if mc:
            sock = Path(tmp) / "mfi"
            backend = subprocess.Popen([str(LAB_PYTHON), "-I", str(MFI_BACKEND), "--socket", str(sock)],
                                       stdout=(directory / "mfi-backend.log").open("w"), stderr=subprocess.STDOUT)
            for _ in range(50):
                if sock.exists():
                    break
                time.sleep(.1)
            else:
                backend.kill()
                raise RuntimeError("MFi backend did not open its socket")
            devices += ["-nic", "none", "-chardev", f"socket,id=mfi,path={sock}", *MC_DEVICES]
        elif args.transport in ("usb", "otg-phone"):
            bus = "usb-bus.1" if host_port else "usb-bus.0"
            devices += ["-nic", "none", "-device", direct_device(vm["udid"], bus)]
        elif host_port:
            disk = directory / "test-disk.raw"
            with disk.open("wb") as stream_disk:
                stream_disk.truncate(1024 * 1024)
            devices += ["-nic", "none", "-drive", "if=none,id=trial,format=raw,readonly=on,file=test-disk.raw",
                        "-device", "usb-storage,bus=usb-bus.1,drive=trial"]
        elif otg:
            devices += ["-nic", "none", "-global", "mhi2q-hsusb.x-test-host=on"]
        else:
            devices += ["-netdev", f"stream,id=phone,addr.type=unix,addr.path={stream},server=on",
                        "-device", "usb-net,bus=usb-bus.0,id=nic,netdev=phone,mac=52:54:00:31:16:25"]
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
        machine = "virt,mhi2q-ehci=on"
        if otg or host_port or mc:
            machine += ",mhi2q-usb4=on"
        cmd = guest_command(directory, args.kit, BINARY, monitor, machine, image, devices)
        counts = {"guest_to_ncm": 0, "ncm_to_guest": 0}
        capture = ethernet.Capture(endpoint["interface"]) if endpoint else None
        relay = None
        iap_relay = None
        mc_wait = 0
        next_screen = 0
        connection = None
        trace = ""
        error = None
        inventory_error = None
        menu_visible = False
        enumeration = None
        iap_observation = None
        env = dict(os.environ)
        if live and live_fb is not None:
            directory.chmod(0o755)
            Path(tmp).chmod(0o755)
            env["MHI2Q_LIVE_SHM"] = str(live_fb)
            session_info = {
                "directory": str(directory),
                "live_fb": str(live_fb),
                "keypad_sock": str(keypad_sock),
                "labctl_sock": str(labctl_sock),
                "audio_sock": str(audio_sock),
                "qmp_sock": str(monitor),
                "transport": args.transport,
                "pid": os.getpid(),
            }
            session_path = directory / "session.json"
            session_path.write_text(json.dumps(session_info, indent=2) + "\n")
            latest_session = LAB / "live-session.json"
            latest_session.write_text(json.dumps(session_info, indent=2) + "\n")
            print(f"LIVE_SESSION {session_path}", flush=True)
        for key, name in (("GLP_TEX_DUMP_DIR", "textures"), ("GLP_SHADER_DUMP_DIR", "shaders"),
                          ("GLP_TEXSWAP_DIR", "texswap")):
            (directory / name).mkdir()
            env[key] = str(directory / name)
        stop_requested = {"flag": False}
        prev_sigint = prev_sigterm = None
        if live:
            def _handle_stop(signum, frame):
                stop_requested["flag"] = True
            prev_sigint = signal.signal(signal.SIGINT, _handle_stop)
            prev_sigterm = signal.signal(signal.SIGTERM, _handle_stop)
        try:
            with ExitStack() as stack, (directory / "host.log").open("wb") as log, subprocess.Popen(
                    cmd, cwd=directory, stdout=log, stderr=subprocess.STDOUT, env=env) as proc:
                try:
                    deadline = (float("inf") if live else time.monotonic() + args.timeout)
                    verify = 0
                    incoming = bytearray()
                    while time.monotonic() < deadline and proc.poll() is None and not stop_requested["flag"]:
                        if live:
                            for sock_p in (keypad_sock, labctl_sock, audio_sock):
                                if sock_p.exists() and (sock_p.stat().st_mode & 0o777) != 0o666:
                                    try:
                                        sock_p.chmod(0o666)
                                    except OSError:
                                        pass
                        if endpoint and not mc and time.monotonic() >= verify:
                            verify_endpoint(vm, endpoint)
                            verify = time.monotonic() + 2
                        serial = directory / "serial.log"
                        trace = serial.read_text(errors="replace") if serial.exists() else ""
                        if any(marker in trace for marker in ("Unrecoverable HMI Error", "MHI2Q_STOCK_SI_EXITED", "Shutdown[0,")):
                            break
                        # Boot race in the kit's ctul graft (servicemgr host): when it
                        # finishes registering before persistence connects, the service
                        # manager stalls and this boot cannot reach CarPlay. Fail fast.
                        if mc and re.search(r"persistence_mi\S*\s.*SM connect from IBundleLoader missed", trace):
                            error = "boot race: persistence missed the service manager (kit ctul graft)"
                            break
                        # The central screen and cluster plane every 20 s once the HMI is up (mc).
                        if mc and not live and "HMI STARTUP FINISHED" in trace and time.monotonic() >= next_screen:
                            idx = len(list(directory.glob("screen-*.ppm")))
                            name = f"screen-{idx:03d}.ppm"
                            cname = f"cluster-{idx:03d}.rgba"
                            if relay:
                                relay.execute("screendump", filename=name)
                                relay.execute("pmemsave", val=CLUSTER_PLANE_PA, size=CLUSTER_PLANE_SIZE, filename=cname)
                            else:
                                with qmp_connection(monitor) as screen:
                                    screen("screendump", filename=name)
                                    screen("pmemsave", val=CLUSTER_PLANE_PA, size=CLUSTER_PLANE_SIZE, filename=cname)
                            next_screen = time.monotonic() + 20
                        # Audi allows eight guest seconds to configure the accessory.
                        # Start on the OTG device node, independently of SI/J9 startup.
                        if otg and enumeration is None and "MHI2Q_OTG_DEVICE_NODE" in trace:
                            with (directory / "usb4.log").open("w") as log_usb:
                                enumeration = enumerate_accessory(monitor, min(deadline, time.monotonic() + 55), log_usb, relay_phone)
                            if relay_phone:
                                relay = NcmRelay(stack.enter_context(qmp_connection(monitor)), enumeration["ncm"], capture)
                        # After the role switch the phone is USB host on the Audi OTG port:
                        # enumerate the stock gadget, then carry its iAP2 and NCM functions
                        # to the owned vphone (accessoryd stream and NCM interface).
                        if mc and not no_phone and enumeration is None and "MHI2Q_OTG_DEVICE_NODE" in trace:
                            with (directory / "usb4.log").open("w") as log_usb:
                                enumeration = enumerate_accessory(monitor, min(deadline, time.monotonic() + 55),
                                                                  log_usb, True)
                            execute = stack.enter_context(qmp_connection(monitor))
                            endpoint = ethernet.discovery(vm["udid"])
                            capture = ethernet.Capture(endpoint["interface"])
                            relay = NcmRelay(execute, enumeration["ncm"], capture,
                                             stack.enter_context((directory / "ncm-relay.pcap").open("wb")))
                            # The phone's own view of the session (accessory, CarPlay
                            # discovery, video encoder): capture in parallel right as iAP2 starts.
                            def phone_logs():
                                from concurrent.futures import ThreadPoolExecutor
                                procs = ("airplayd", "videocodecd", "CarPlay", "carkitd", "accessoryd")
                                def grab(process):
                                    try:
                                        return process, lab.rpc(settings, "logs.syslog", {
                                            "seconds": 45, "process": process, "max_lines": 1500})
                                    except Exception as exc:  # diagnostic only
                                        return process, {"error": str(exc)}
                                with ThreadPoolExecutor(max_workers=len(procs)) as pool:
                                    out = dict(pool.map(grab, procs))
                                (directory / "phone-logs.json").write_text(json.dumps(out, indent=1))
                            threading.Thread(target=phone_logs, daemon=True).start()
                            stream_iap = IapStream(seconds=570)
                            # Runs after the stream closes: the iOS-side helper's own log.
                            stack.callback(lambda: (directory / "iap-native.json").write_text(
                                json.dumps(stream_iap.state, indent=1, default=str)))
                            stack.enter_context(stream_iap)
                            iap_relay = IapRelay(execute, bytes.fromhex(enumeration["configuration_descriptor"]),
                                                 stream_iap, stack.enter_context((directory / "iap2.log").open("w")))
                        if iap_relay:
                            iap_relay.pump()
                            counts.update(iap2_to_phone=iap_relay.to_phone, iap2_to_audi=iap_relay.to_audi)
                        if relay:
                            relay.pump()
                            counts.update(guest_to_ncm=relay.received_frames, ncm_to_guest=relay.sent_frames)
                        # After the connect request let SI switch roles, start the Audi
                        # device stack and carry the session through the relays.
                        if mc and finished in trace and "MHI2Q_SI_CONNECT_SENT" in trace:
                            if no_phone:
                                mc_wait = mc_wait or time.monotonic() + 75
                                if "MHI2Q_DIO_STATE_END" not in trace and time.monotonic() < mc_wait:
                                    time.sleep(.1)
                                    continue
                            else:
                                mc_wait = mc_wait or time.monotonic() + 150
                                if live or relay or time.monotonic() < mc_wait:
                                    time.sleep(.002 if relay else .1)
                                    continue
                        if finished in trace:
                            if otg and (enumeration is None or "MHI2Q_STOCK_SI_STARTED" not in trace
                                                            or "g_otg.hostConfigured = true" not in trace):
                                time.sleep(.1)
                                continue
                            if args.transport == "iap" and iap_observation is None:
                                if dio_otg_snapshot(trace, args.menu) is None:
                                    time.sleep(.1)
                                    continue
                                config = bytes.fromhex(enumeration["configuration_descriptor"])
                                start = time.monotonic()
                                iap_observation = observe_iap_detection(monitor, config, min(deadline, start + 15))
                                iap_observation["poll_seconds"] = round(time.monotonic() - start, 3)
                            if not args.menu:
                                break
                            if ("HMI STARTUP FINISHED" in trace and ("MHI2Q_DIO_PRELOAD_PASS" in trace or "MHI2Q_DIO_OWNED_BY_SI" in trace)
                                    and "MHI2Q_STOCK_SI_STARTED" in trace
                                    and (capture_menu(directory, relay.execute) if relay else screendump(directory, monitor))):
                                menu_visible = True
                                if endpoint:
                                    # Once the menu is visible, record what iOS itself enumerated
                                    # while both VMs are still up. The Ethernet relay only proves IP.
                                    try:
                                        inventory = lab.rpc(settings, "device.ioreg", {"plane": "IOUSB"})
                                    except (OSError, RuntimeError, ValueError, subprocess.SubprocessError) as exc:
                                        if relay_phone:
                                            raise
                                        inventory_error = str(exc)
                                    else:
                                        (directory / "ios-usb.json").write_text(
                                            json.dumps(inventory["result"], indent=2) + "\n")
                                break
                        if relay:
                            time.sleep(.002)
                            continue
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
        except (OSError, RuntimeError, ValueError, EOFError, subprocess.SubprocessError) as exc:
            error = f"{type(exc).__name__}: {exc}"
        finally:
            if prev_sigint is not None:
                signal.signal(signal.SIGINT, prev_sigint)
            if prev_sigterm is not None:
                signal.signal(signal.SIGTERM, prev_sigterm)
            if connection is not None:
                connection.close()
            if capture:
                capture.close()
            if backend:
                backend.terminate()
    serial = directory / "serial.log"
    if serial.exists():
        trace = serial.read_text(errors="replace")
    if mc and args.menu and not menu_visible:
        for ppm in sorted(directory.glob("screen-*.ppm")):
            with ppm.open("rb") as f:
                if f.readline().strip() == b"P6" and f.readline().split() == [b"1024", b"480"] and f.readline().strip() == b"255":
                    if has_menu_labels(f.read()):
                        menu_visible = True
                        break
    result = dict(transport=args.transport, interface=endpoint["interface"] if endpoint else None, peer=ip or None, **counts, **evidence(trace, ip, "carplay0" if relay_phone else "ecm0"),
                  qemu_sha256=digest(BINARY), ifs_sha256=digest(image), installer_payload=hashes,
                  stock_usb_controls_ready="MHI2Q_STOCK_USB_CONTROLS_READY" in trace,
                  stock_si_started="MHI2Q_STOCK_SI_STARTED" in trace,
                  stock_si_exited="MHI2Q_STOCK_SI_EXITED" in trace,
                  probe_finished=finished in trace, menu_requested=args.menu, menu_visible=menu_visible,
                  usb_access_denied=" -3 [ACCESS]" in (directory / "host.log").read_text(errors="replace"))
    if mc:
        section = trace.partition("MHI2Q_MC_BEGIN")[2].partition(finished)[0]
        # GPU trace lines can interleave with the listing; read every enumeration in the log.
        found = usb_device_ids(re.sub(r"[^\n]*?(Device Address\s*:)", r"\n\1", trace))
        result.update(mc_usb_devices=sorted(found),
                      hub_4502="0424:4502" in found, hfc_2530="0424:2530" in found,
                      media_con_ctrl="/dev/media-con-ctrl" in section,
                      i2c8_published=bool(re.search(r"^\S.*\s/dev/i2c8\s*$", section, re.M)),
                      bridge_2530="bridgeType=2530" in trace or "2530_GEN25" in trace,
                      mc_log=[line for line in section.splitlines() if line.strip()][:200])
        host = (directory / "host.log").read_text(errors="replace")
        vdec_counts = {}
        for stream_id, frame_cnt in re.findall(r"MHI2Q_VDEC stream=(\d+) frames=(\d+)", host):
            vdec_counts[int(stream_id)] = int(frame_cnt)
        cluster_info = inspect_cluster_dumps(directory)
        result.update(apple_on_hub="05ac:12a8" in found,
                      apple_capability_answered="MHI2Q_APPLE_CARPLAY_CAPABILITY" in host,
                      apple_role_switch="MHI2Q_APPLE_ROLE_SWITCH phone leaves" in host,
                      otg_device_node="MHI2Q_OTG_DEVICE_NODE" in trace,
                      si_connect_sent="MHI2Q_SI_CONNECT_SENT" in trace,
                      alt_renderer_started="MHI2Q_ALT_RENDERER_STARTED" in trace,
                      alt_first_frame="MHI2Q_ALT_FIRST_FRAME" in trace,
                      main_video_frames=vdec_counts.get(0, 0),
                      alt_video_frames=vdec_counts.get(1, 0),
                      **cluster_info,
                      si_trace=[line for line in trace.splitlines() if "smartphone_int" in line][:120])
        result["transport_pass"] = bool(result["probe_finished"] and result["hub_4502"]
                                        and result["hfc_2530"] and result["media_con_ctrl"])
    elif host_port:
        listing = trace.partition("MHI2Q_USB4_HOST_BEGIN")[2].partition(finished)[0]
        found = usb_device_ids(listing)
        result["otg_host_devices"] = sorted(found)
        expected = "05ac:12a8" if args.transport == "otg-phone" else "46f4:0001"
        result["iphone_on_guest_usb"] |= "05ac:12a8" in found
        result["transport_pass"] = bool(result["probe_finished"] and expected in found)
    elif otg:
        result["usb4_enumeration"] = enumeration
        result["carplay0_up"] = bool(re.search(r"^carplay0: flags=[0-9a-f]+<[^>]*\bUP\b", trace, re.M))
        result["stock_otg_helper"] = bool(re.search(r"^\s*\d+ /armle/usr/sbin/io-otg-cinemo ", trace, re.M))
        result["guest_configured"] = "g_otg.hostConfigured = true" in trace
        result["transport_pass"] = bool(enumeration and result["carplay0_up"] and result["stock_otg_helper"]
                                        and result["guest_configured"])
        if args.transport == "iap":
            result["iap2_link"] = iap_observation
            result["iap_probe_phase"] = "after_hmi_startup" if args.menu else "after_si_startup"
            result["dio_otg_open_at_snapshot"] = dio_otg_snapshot(trace, args.menu)
            result["transport_pass"] = bool(result["transport_pass"] and iap_observation
                                            and iap_observation["detection_seen"])
        if relay_phone:
            result["transport_pass"] = (result["transport_pass"] and result["probe_finished"]
                                        and result["unique_peer_replies"] > 0)
    else:
        connected = result["iphone_on_guest_usb"] if args.transport == "usb" else result["unique_peer_replies"] > 0
        result["transport_pass"] = result["ehci"] and result["probe_finished"] and connected
    if endpoint:
        result["bonjour_browse_started"] = "Browsing for _carplay-ctrl._tcp.local." in trace
        result["bonjour_service_added"] = bool(re.search(r"^.*?\bAdd\s+[^\r\n]*?_carplay-ctrl\._tcp\b", trace, re.M))
    if error:
        result["error"] = error
    if inventory_error is not None:
        result["ios_usb_inventory_error"] = inventory_error
    menu_pass = menu_visible and result["stock_si_started"] and not result["stock_si_exited"]
    result["pass"] = not error and result["transport_pass"] and (not args.menu or menu_pass)
    (directory / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result))
    return result["pass"]


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("transport", nargs="?", default="ncm", choices=ENABLED_TRANSPORTS)
    parser.add_argument("--installer", type=Path, required=True)
    parser.add_argument("--image", type=Path, default=LAB / "wired.ifs")
    parser.add_argument("--kit", type=Path, default=DEFAULT_KIT)
    parser.add_argument("--menu", action="store_true", help="keep the link open until the stock home menu is visible")
    parser.add_argument("--live", action="store_true", help="run interactively with live framebuffer mirror, keypad, labctl, and audio sockets")
    parser.add_argument("--no-phone", action="store_true", help="boot mc without attaching vphone (offline V3/V4 check)")
    parser.add_argument("--timeout", type=int, default=300)
    options = parser.parse_args()
    if options.timeout < 1:
        parser.error("timeout must be positive")
    options.image, options.kit = options.image.resolve(strict=True), options.kit.resolve(strict=True)
    if options.transport in ("otg", "iap", "otg-host") or (options.transport == "mc" and options.no_phone):
        raise SystemExit(0 if check(options) else 1)
    with (LAB / ".vphone-link.lock").open("a") as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            parser.exit(2, "Another wired test owns the vphone USB link. Wait for it to finish.\n")
        raise SystemExit(0 if check(options) else 1)
