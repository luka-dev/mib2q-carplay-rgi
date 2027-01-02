"""Headless MU1316 QEMU UI end-to-end verification harness.

Boots the real MU1316 QNX image with carplay_hook.jar and libcarplay_hook.so
taken straight from an installer ZIP, attaches the QEMU virt-keypad UNIX
chardev (-chardev socket,id=keypad,...), then:
  1. Waits for MHI2Q_J9_PATCH_PASS + HMI STARTUP FINISHED + visible Audi HMI
     home menu labels via QMP 1024x480 screendump (avoiding QMP stalls while
     J9 bundles are still starting).
  2. When running on wired-stocksi.ifs (which includes /proc/boot/kpsend),
     drives real MMI rotary/hard keys over the virt-keypad UNIX socket and
     verifies both [DSIStub] KP delivery and a non-zero framebuffer pixel diff
     between before/after QMP screendumps.
  3. Audits serial.log for zero Java linkage/NPE/HMI-reset errors.
"""
import argparse
import json
import os
from pathlib import Path
import re
import shutil
import socket
import subprocess
import tempfile
import time

from . import profiles
from .engine_build import BINARY, LAB
from .fixture import digest, validate
from .live_viewer import KEYPANEL
from .run import ROOT, guest_command, has_menu_labels, payload, qmp_connection
from .wired import wired_payload

# Fatal/linkage/regression patterns in J9 serial output.
FATAL_SERIAL_PATTERNS = (
    re.compile(r"Unrecoverable HMI Error"),
    re.compile(r"java\.lang\.(NoSuchMethodError|NoClassDefFoundError|AbstractMethodError|VerifyError|UnsatisfiedLinkError)"),
    re.compile(r"(NullPointerException|ClassCastException|ArrayIndexOutOfBoundsException).*(com\.luka\.carplay|TerminalModeBapCombi|AppConnectorTerminalMode|SoundControlUi|SoundProcessing)"),
)

# Stock MU1316 lab fixture intentionally omits eCall and WirelessCharging swdiagnosis bundles.
KNOWN_STOCK_LAB_OMISSIONS = (
    "de.mib.swdiagnosis.ecall.EcallDiagnosis",
    "de.mib.swdiagnosis.wirelesscharging.WirelessChargingDiag",
)

_RE_UPMIX = re.compile(r"\[UPMIX\] upmix level (\S+) \(from CarplayBus\)")
_RE_SPATIAL = re.compile(r"\[UPMIX\] spatial audio (\S+) \(from CarplayBus\)")
_RE_AUDIO_CFG = re.compile(r"\[UPMIX\] audio height cfg ([^\r\n]+)\(from CarplayBus\)")
_RE_KEYPANEL_DELIVERED = re.compile(r"\[DSIStub\] KP: (updateEncoder2|updateKey2|injectHmiKey)")


def parse_ppm(path: Path) -> bytes:
    with path.open("rb") as f:
        magic = f.readline().strip()
        dims = f.readline().split()
        maxv = f.readline().strip()
        if magic != b"P6" or dims != [b"1024", b"480"] or maxv != b"255":
            raise ValueError(f"Unexpected PPM header in {path}: {magic!r} {dims!r} {maxv!r}")
        pixels = f.read()
    if len(pixels) != 1024 * 480 * 3:
        raise ValueError(f"Unexpected PPM size {len(pixels)} in {path}")
    return pixels


def frame_diff_ratio(pixels_a: bytes, pixels_b: bytes) -> float:
    if len(pixels_a) != len(pixels_b) or not pixels_a:
        raise ValueError("Mismatched or empty frame buffers")
    # Sample every 4th pixel for fast, deterministic change detection.
    step = 12
    changed = 0
    total = 0
    for i in range(0, len(pixels_a), step):
        total += 1
        if (abs(pixels_a[i] - pixels_b[i]) > 12 or
                abs(pixels_a[i + 1] - pixels_b[i + 1]) > 12 or
                abs(pixels_a[i + 2] - pixels_b[i + 2]) > 12):
            changed += 1
    return changed / total if total else 0.0


def scan_serial_log(text: str) -> list[str]:
    findings = []
    lines = text.splitlines()
    for idx, line in enumerate(lines):
        window = line
        if idx + 1 < len(lines) and ("Exception" in line or "Error" in line):
            window = line + " | " + lines[idx + 1]
        if any(om in window for om in KNOWN_STOCK_LAB_OMISSIONS):
            continue
        for pat in FATAL_SERIAL_PATTERNS:
            if pat.search(window):
                findings.append(f"L{idx + 1}: {window[:220]}")
                break
    return findings


def parse_hook_bus_log(text: str) -> dict:
    """Extract live CarplayBus handshake & keypad evidence from serial.log."""
    upmix = _RE_UPMIX.findall(text)
    spatial = _RE_SPATIAL.findall(text)
    audio_cfg = [m.strip() for m in _RE_AUDIO_CFG.findall(text)]
    kp_hits = len(_RE_KEYPANEL_DELIVERED.findall(text))
    return {
        "bus_started": "bus initialised" in text or "connector thread started" in text,
        "upmix_cmds": upmix,
        "spatial_cmds": spatial,
        "audio_cfg_cmds": audio_cfg,
        "has_v2_trims": any("hbm=" in s and "c20=" in s and "r20=" in s for s in audio_cfg),
        "keypanel_events": kp_hits,
    }


def send_virt_keypad(keypad_sock: Path, keys: list[str], delay_s: float = 0.7) -> bool:
    """Send 1-byte DSIStub keypanel codes over QEMU's virt-keypad UNIX socket."""
    deadline = time.monotonic() + 5.0
    while not keypad_sock.exists() and time.monotonic() < deadline:
        time.sleep(0.1)
    if not keypad_sock.exists():
        return False
    try:
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
            s.settimeout(3.0)
            s.connect(str(keypad_sock))
            for k in keys:
                s.sendall(bytes([KEYPANEL[k]]))
                time.sleep(delay_s)
        return True
    except OSError:
        return False


def capture_step(directory: Path, monitor: Path, name: str) -> bytes:
    with qmp_connection(monitor) as execute:
        execute("screendump", filename=name)
    return parse_ppm(directory / name)


def run_ui_e2e(args, directory: Path, kit: Path, engine: str, monitor: Path, keypad_sock: Path,
               use_wired: bool) -> dict:
    if use_wired:
        wired_img = args.wired_image.expanduser().resolve(strict=True)
        persist = wired_img.with_suffix(".persist.img").resolve(strict=True)
        image = directory / "boot.ifs"
        shutil.copyfile(wired_img, image)
        devices = [
            "-chardev", f"socket,id=keypad,path={keypad_sock},server=on,wait=off",
            "-nic", "none",
            "-device", f"loader,file={str(persist).replace(',', ',,')},addr=0xd2200000,force-raw=on",
        ]
        machine = "virt,mhi2q-ehci=on,mhi2q-usb4=on"
        markers = {
            "j9": b"MHI2Q_J9_PATCH_PASS",
            "kpsend": b"MHI2Q_KPSEND_STARTED",
            "hmi": b"HMI STARTUP FINISHED",
        }
    else:
        image = kit / "menu.ifs"
        devices = [
            "-chardev", "null,id=keypad",
            "-netdev", "user,id=n0,restrict=on",
            "-device", "usb-net,netdev=n0",
        ]
        machine = "virt"
        markers = {
            "j9": b"MHI2Q_J9_PATCH_PASS",
            "dio": b"MHI2Q_DIO_PRELOAD_PASS",
            "hmi": b"HMI STARTUP FINISHED",
        }

    command = guest_command(directory, kit, engine, monitor, machine, image, devices)
    env = dict(os.environ)
    for key, name in (("GLP_TEX_DUMP_DIR", "textures"), ("GLP_SHADER_DUMP_DIR", "shaders"),
                      ("GLP_TEXSWAP_DIR", "texswap")):
        (directory / name).mkdir()
        env[key] = str(directory / name)

    start = time.monotonic()
    deadline = start + args.timeout

    with (directory / "host.log").open("wb") as log:
        proc = subprocess.Popen(command, cwd=directory, stdout=log, stderr=subprocess.STDOUT, env=env)
        try:
            serial = directory / "serial.log"
            trace = b""
            home_pixels = None
            while time.monotonic() < deadline:
                trace = serial.read_bytes() if serial.exists() else b""
                if b"Unrecoverable HMI Error" in trace:
                    raise RuntimeError(f"HMI requested a reset; see {directory}")
                if all(m in trace for m in markers.values()):
                    pixels = capture_step(directory, monitor, "step_00_home.ppm")
                    if has_menu_labels(pixels):
                        home_pixels = pixels
                        break
                    time.sleep(1.5)
                    continue
                if proc.poll() is not None or b"MHI2Q_PROBE_RETURNED" in trace:
                    raise RuntimeError(f"Guest exited before menu ready; see {directory}")
                time.sleep(0.5)
            if home_pixels is None:
                missing = [k for k, m in markers.items() if m not in trace] or ["visible menu labels"]
                raise TimeoutError(f"Timed out waiting for {missing}; see {directory}")

            kp_ok = False
            rot_diff = 0.0
            if use_wired:
                time.sleep(1.5)
                kp_ok = send_virt_keypad(keypad_sock, ["WHEEL_CW", "WHEEL_CW"], delay_s=0.7)
                # Poll up to 10 s for Kanzi to present the rotated carousel frame under -icount.
                rot_deadline = time.monotonic() + 10.0
                while time.monotonic() < rot_deadline:
                    time.sleep(1.0)
                    rot_pixels = capture_step(directory, monitor, "step_01_rotate.ppm")
                    rot_diff = frame_diff_ratio(home_pixels, rot_pixels)
                    if rot_diff >= 0.01:
                        break

                send_virt_keypad(keypad_sock, ["MENU"], delay_s=0.7)
                time.sleep(1.5)
                capture_step(directory, monitor, "step_02_menu.ppm")

            final_trace = serial.read_bytes().decode("utf-8", errors="replace") if serial.exists() else ""
            serial_errors = scan_serial_log(final_trace)
            bus_info = parse_hook_bus_log(final_trace)
            return {
                "elapsed_seconds": round(time.monotonic() - start, 2),
                "image_profile": "wired-stocksi" if use_wired else "menu",
                "keypad_sent": kp_ok,
                "rotate_frame_diff": round(rot_diff, 4),
                "bus": bus_info,
                "serial_errors": serial_errors,
            }
        finally:
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--installer", required=True, type=Path)
    ap.add_argument("--profile", default=profiles.DEFAULT_PROFILE, choices=profiles.names())
    ap.add_argument("--kit", type=Path, help="default: ~/.local/share/mhi2-carplay/<profile>")
    ap.add_argument("--qemu", help="explicit QEMU executable override")
    ap.add_argument("--out", type=Path, default=ROOT / "build/mhi2q-lab")
    ap.add_argument("--timeout", type=int, default=360)
    ap.add_argument("--menu-only", action="store_true",
                    help="force kit menu.ifs (skipping wired-stocksi.ifs virt-keypad test)")
    ap.add_argument("--wired-image", type=Path, default=LAB / "wired-stocksi.ifs")
    args = ap.parse_args()

    engine = shutil.which(args.qemu or str(BINARY))
    if not engine:
        ap.error("Missing MU1316 engine. Run tests/carplay_lab/mhi2q/lab.sh build first")
    kit = (args.kit or profiles.DATA / args.profile).expanduser().resolve()
    profile = validate(kit, args.profile)
    args.out.mkdir(parents=True, exist_ok=True)
    directory = Path(tempfile.mkdtemp(prefix="ui-e2e-", dir=args.out)).resolve()

    wired_img = args.wired_image.expanduser()
    # The wired image embeds MU1316 components, so other trains use their own menu image.
    use_wired = (not args.menu_only and args.profile == profiles.DEFAULT_PROFILE and wired_img.exists()
                 and wired_img.with_suffix(".persist.img").exists())
    if use_wired:
        hashes = wired_payload(args.installer, directory / "patch.tar", "", "mc")
    else:
        hashes = payload(args.installer, directory / "patch.tar")

    print(f"{profile.train} ui-e2e ({'wired-stocksi' if use_wired else 'menu'}): {directory}", flush=True)
    with tempfile.TemporaryDirectory(prefix="mu1316-ui-", dir="/tmp") as control:
        ctrl = Path(control)
        res = run_ui_e2e(args, directory, kit, str(Path(engine).resolve()),
                         ctrl / "qmp", ctrl / "keypad", use_wired)

    report = {
        "machine": "virt",
        "train": profile.train,
        "pins_source": profile.pins_source,
        "qemu_sha256": digest(Path(engine)),
        "mode": "ui-e2e",
        "payload_sha256": hashes,
        **res,
    }
    (directory / "result.json").write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps(report, indent=2))
    if report["serial_errors"]:
        raise SystemExit(f"FAIL: fatal J9 serial errors: {report['serial_errors']}")
    if use_wired:
        if not report["keypad_sent"] or report["bus"]["keypanel_events"] < 1:
            raise SystemExit("FAIL: virt-keypad events were not delivered to J9 DSIStub")
        if report["rotate_frame_diff"] < 0.01:
            raise SystemExit(f"FAIL: HMI framebuffer did not respond to rotary input (diff={report['rotate_frame_diff']})")


if __name__ == "__main__":
    main()
