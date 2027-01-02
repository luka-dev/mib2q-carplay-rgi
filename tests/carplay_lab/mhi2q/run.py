"""Boot a prepared head-unit kit with artifacts taken directly from an installer ZIP."""
from contextlib import contextmanager
import argparse
import hashlib
import io
import json
import os
from pathlib import Path
import shutil
import socket
import subprocess
import tarfile
import tempfile
import time
from zipfile import ZipFile

from .engine_build import BINARY
from . import profiles
from .fixture import digest, validate

ROOT = Path(__file__).resolve().parents[3]
PAYLOAD = {
    "carplay_hook.jar": "mnt/app/eso/hmi/lsd/jars/carplay_hook.jar",
    "libcarplay_hook.so": "mnt/app/root/hooks/libcarplay_hook.so",
}
OPTIONAL_PAYLOAD = {
    "libcarplay_apac.so": "mnt/app/root/hooks/libcarplay_apac.so",
    "scene_masknet_v2.bin": "mnt/app/root/hooks/scene_masknet_v2.bin",
}
PREFIX = "mod/carplay/root/"
LEGACY_PREFIX = "install_MoreIncredibleBash/mod/carplay/root/"
PREFIXES = (PREFIX, LEGACY_PREFIX)
LIMIT = 16 * 1024 * 1024


def payload(installer, target):
    hashes = {}
    with ZipFile(installer) as z, tarfile.open(target, "w", format=tarfile.USTAR_FORMAT) as tar:
        for name, location in PAYLOAD.items():
            matches = [i for i in z.infolist() if any(i.filename == p + location for p in PREFIXES)]
            if len(matches) != 1 or not 0 < matches[0].file_size < LIMIT:
                raise ValueError(f"Expected one bounded {name} in installer")
            data = z.read(matches[0])
            item = tarfile.TarInfo(name)
            item.size = len(data)
            tar.addfile(item, io.BytesIO(data))
            hashes[name] = hashlib.sha256(data).hexdigest()
        for name, location in OPTIONAL_PAYLOAD.items():
            matches = [i for i in z.infolist() if any(i.filename == p + location for p in PREFIXES)]
            if len(matches) == 1 and 0 < matches[0].file_size < LIMIT:
                data = z.read(matches[0])
                item = tarfile.TarInfo(name)
                item.size = len(data)
                tar.addfile(item, io.BytesIO(data))
                hashes[name] = hashlib.sha256(data).hexdigest()
    if target.stat().st_size > LIMIT:
        raise ValueError("Installer patch exceeds the 16 MiB guest payload slot")
    return hashes


@contextmanager
def qmp_connection(monitor):
    with socket.socket(socket.AF_UNIX) as client:
        client.settimeout(5)
        client.connect(str(monitor))
        with client.makefile("rwb") as stream:
            if "QMP" not in json.loads(stream.readline()):
                raise ValueError("Invalid QMP greeting")

            def execute(name, **arguments):
                stream.write(json.dumps({"execute": name, "arguments": arguments}).encode() + b"\n")
                stream.flush()
                while True:
                    event = json.loads(stream.readline())
                    if "error" in event:
                        raise RuntimeError(str(event["error"]))
                    if "return" in event:
                        return event["return"]

            execute("qmp_capabilities")
            yield execute


def screendump(directory, monitor):
    with qmp_connection(monitor) as execute:
        return capture_menu(directory, execute)


def capture_menu(directory, execute):
    execute("screendump", filename="menu.ppm")
    with (directory / "menu.ppm").open("rb") as f:
        if f.readline().strip() != b"P6" or f.readline().split() != [b"1024", b"480"] or f.readline().strip() != b"255":
            raise ValueError("Unexpected menu screenshot dimensions or color format")
        pixels = f.read()
    return has_menu_labels(pixels)


def has_menu_labels(pixels):
    """Look for bright neutral glyphs on multiple rows of the MU1316 home menu.

    Kanzi can present the floor texture and red diagnostic text for many frames
    before drawing the wheel. Pixel range alone accepts that intermediate frame.
    """
    if len(pixels) != 1024 * 480 * 3:
        return False
    rows_with_text = 0
    for top in (40, 125, 215, 300):
        bright = 0
        for y in range(top, top + 70, 2):
            row = pixels[(y * 1024 + 360) * 3:(y * 1024 + 860) * 3]
            bright += sum(min(r, g, b) > 140 and max(r, g, b) - min(r, g, b) < 30
                          for r, g, b in zip(row[0::6], row[1::6], row[2::6]))
        if bright >= 50:
            rows_with_text += 1
    return rows_with_text >= 3


def guest_command(directory, kit, engine, monitor, machine, image, devices):
    icount = os.environ.get("MHI2Q_ICOUNT", "shift=auto,sleep=off")
    command = [engine, "-M", machine, "-cpu", "cortex-a15,cntfrq=12500000", "-m", "3072",
               "-icount", icount, "-display", "none", "-serial", "file:serial.log"]
    if monitor is None:
        command.extend(["-monitor", "stdio"])
    else:
        command.extend(["-monitor", "none", "-qmp", f"unix:{monitor},server=on,wait=off"])
    command.extend(devices)
    for path, address in [(image, "0x40200000"), (kit / "app.img", "0x80000000"),
                          (kit / "hmi.img", "0xc0000000"), (kit / "system.img", "0xd0000000"),
                          (directory / "patch.tar", "0xd1000000")]:
        escaped = str(path).replace(",", ",,")
        entry = f"loader,file={escaped},addr={address},force-raw=on"
        command.extend(["-device", entry + (",cpu-num=0" if address == "0x40200000" else "")])
    return command


def boot(args, directory, kit, engine, monitor):
    if args.mode == "menu":
        devices = ["-chardev", "null,id=keypad", "-netdev", "user,id=n0,restrict=on",
                   "-device", "usb-net,netdev=n0"]
    else:
        devices = ["-nic", "none"]
    command = guest_command(directory, kit, engine, monitor, "virt", kit / (args.mode + ".ifs"), devices)
    env = dict(os.environ)
    if args.mode == "menu":
        for key, name in (("GLP_TEX_DUMP_DIR", "textures"), ("GLP_SHADER_DUMP_DIR", "shaders"),
                          ("GLP_TEXSWAP_DIR", "texswap")):
            (directory / name).mkdir()
            env[key] = str(directory / name)
    start = time.monotonic()
    deadline = start + args.timeout
    markers = {"j9": b"MHI2Q_J9_PATCH_PASS", "dio": b"MHI2Q_DIO_PRELOAD_PASS"}
    if args.mode == "menu":
        markers["kanzi"] = b"Lastmode application is active!"
    with (directory / "host.log").open("wb") as log:
        proc = subprocess.Popen(command, cwd=directory, stdout=log, stderr=subprocess.STDOUT, env=env)
        try:
            serial = directory / "serial.log"
            trace = b""
            while time.monotonic() < deadline:
                trace = serial.read_bytes() if serial.exists() else b""
                if b"Unrecoverable HMI Error" in trace:
                    raise RuntimeError(f"HMI requested a reset; see {directory}")
                if all(m in trace for m in markers.values()):
                    if args.mode != "menu" or screendump(directory, monitor):
                        return round(time.monotonic() - start, 2)
                if proc.poll() is not None or b"MHI2Q_PROBE_RETURNED" in trace:
                    raise RuntimeError(f"Guest exited before acceptance; see {directory}")
                time.sleep(.25)
            missing = [key for key, marker in markers.items() if marker not in trace]
            if args.mode == "menu" and not missing:
                missing.append("visible menu labels")
            raise TimeoutError(f"Timed out waiting for {missing}; see {directory}")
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
    ap.add_argument("mode", choices=("fast", "menu"))
    ap.add_argument("--installer", required=True, type=Path)
    ap.add_argument("--profile", default=profiles.DEFAULT_PROFILE, choices=profiles.names())
    ap.add_argument("--kit", type=Path, help="default: ~/.local/share/mhi2-carplay/<profile>")
    ap.add_argument("--qemu", help="explicit executable override for comparing a development build")
    ap.add_argument("--out", type=Path, default=ROOT / "build/mhi2q-lab")
    ap.add_argument("--timeout", type=int)
    args = ap.parse_args()
    if args.timeout is None:
        args.timeout = 300 if args.mode == "menu" else 120
    if args.timeout <= 0:
        ap.error("timeout must be positive")
    engine = shutil.which(args.qemu or str(BINARY))
    if not engine:
        ap.error("Missing MU1316 engine. Run tests/carplay_lab/mhi2q/lab.sh build first"
                 if not args.qemu else f"Cannot execute {args.qemu}")
    if args.mode == "menu":
        probe = subprocess.run([engine, "-device", "virt-gpu,help"], capture_output=True)
        if probe.returncode != 0:
            ap.error("this profile requires the MU1316 virt-gpu device on the virt machine")
    kit = (args.kit or profiles.DATA / args.profile).expanduser().resolve()
    profile = validate(kit, args.profile)
    args.out.mkdir(parents=True, exist_ok=True)
    directory = Path(tempfile.mkdtemp(prefix=args.mode + "-", dir=args.out)).resolve()
    hashes = payload(args.installer, directory / "patch.tar")
    print(f"{profile.train} {args.mode}: {directory}", flush=True)
    # UNIX domain socket paths on macOS are limited to 104 bytes.
    with tempfile.TemporaryDirectory(prefix="mu1316-", dir="/tmp") as control:
        elapsed = boot(args, directory, kit, str(Path(engine).resolve()), Path(control) / "qmp")
    report = {"machine": "virt", "train": profile.train, "pins_source": profile.pins_source, "qemu_sha256": digest(Path(engine)), "mode": args.mode, "elapsed_seconds": elapsed, "payload_sha256": hashes,
              "guest_j9_patch": True, "stock_dio_preload": True, "menu_label_check": args.mode == "menu"}
    (directory / "result.json").write_text(json.dumps(report, indent=2) + "\n")
    print(json.dumps(report))


if __name__ == "__main__":
    main()
