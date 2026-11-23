"""Run a bounded direct USB enumeration with macOS administrator authorization."""
import argparse
import fcntl
import json
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile
import time

from ..vphone import ethernet, lab
from .engine_build import BINARY, LAB
from .fixture import DEFAULT_KIT, IMAGES, validate
from .run import guest_command
from .wired import ENABLED_TRANSPORTS, direct_device, evidence, wired_payload

# HMP receives only these fixed commands. Release the captured USB device
# before shutting down so the macOS drivers can bind again.
SUPERVISOR = """
cd "$1" || exit 1
shift
(
    for n in $(/usr/bin/jot 60); do
        /usr/bin/grep -q MHI2Q_PING_END serial.log && break
        /bin/sleep 1
    done
    printf 'info usb\\ndevice_del labphone\\n'
    /bin/sleep 3
    printf 'quit\\n'
) | "$@" > host.log 2>&1
"""
AUTHORIZE = """on run argv
with timeout of 180 seconds
do shell script (item 1 of argv) with administrator privileges with prompt "Проверить прямое USB-подключение виртуального iPhone к MU1316"
end timeout
end run"""


def run(installer, kit, image):
    validate(kit)
    vm = lab.require_machine(lab.profile(), "running")
    ethernet.discovery(vm["udid"])
    directory = Path(tempfile.mkdtemp(prefix="wired-usb-capture-", dir=LAB))
    print(directory, flush=True)
    with tempfile.TemporaryDirectory(prefix="mu1316-usb-", dir="/tmp") as tmp:
        stage = Path(tmp)
        # Stage only the test inputs. Each invocation starts with fresh guest RAM.
        for src in [*(kit / n for n in IMAGES), image, image.with_suffix(".persist.img")]:
            dst = stage / src.name
            if subprocess.run(["/bin/cp", "-c", src, dst], capture_output=True).returncode:
                shutil.copyfile(src, dst)
        for name in ("serial.log", "host.log"):
            (stage / name).touch(mode=0o600)
        hashes = wired_payload(installer, stage / "patch.tar", "")
        devices = ["-chardev", "null,id=keypad", "-nic", "none", "-device",
                   direct_device(vm["udid"]) + ",id=labphone", "-device",
                   f"loader,file={stage / image.with_suffix('.persist.img').name},addr=0xd2200000,force-raw=on"]
        qemu = guest_command(stage, stage, BINARY, None, "virt,mhi2q-ehci=on", stage / image.name, devices)
        command = shlex.join(["/bin/sh", "-c", SUPERVISOR, "usb-capture", str(stage), *map(str, qemu)])
        authorization = subprocess.run(["/usr/bin/osascript", "-e", AUTHORIZE, command],
                                       capture_output=True, text=True, timeout=240)
        for name in ("serial.log", "host.log"):
            shutil.copyfile(stage / name, directory / name)
    trace = (directory / "serial.log").read_text(errors="replace")
    result = dict(evidence(trace, ""), guest_probe_finished="MHI2Q_PING_END" in trace,
                  installer_payload=hashes, authorization_exit=authorization.returncode)
    if authorization.returncode:
        result["authorization_error"] = authorization.stderr.strip()
    for _ in range(25):
        try:
            result["restored_ncm"] = ethernet.discovery(vm["udid"])["interface"]
            break
        except (RuntimeError, subprocess.SubprocessError):
            time.sleep(1)
    result["pass"] = bool(result["guest_probe_finished"] and result["ehci"] and result["iphone_on_guest_usb"]
                          and result.get("restored_ncm") and authorization.returncode == 0)
    (directory / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result))
    return result["pass"]


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--installer", required=True, type=Path)
    parser.add_argument("--kit", type=Path, default=DEFAULT_KIT)
    parser.add_argument("--image", type=Path, default=LAB / "wired.ifs")
    args = parser.parse_args()
    if "usb" not in ENABLED_TRANSPORTS:
        parser.error("direct USB capture is disabled in the wired NCM profile")
    with (LAB / ".vphone-link.lock").open("a") as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            parser.exit(2, "Another wired test owns the vphone USB link.\n")
        raise SystemExit(0 if run(args.installer, args.kit, args.image) else 1)
