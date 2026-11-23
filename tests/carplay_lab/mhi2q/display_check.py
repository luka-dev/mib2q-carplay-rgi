"""Check QNX Screen's media plane on the central QEMU console and its removal."""
import argparse
import json
import os
from pathlib import Path
import shutil
import socket
import subprocess
import tempfile
import time

from .engine_build import BINARY, LAB
from .fixture import DEFAULT_KIT, digest, validate
from .run import LIMIT, capture_menu, guest_command, qmp_connection
from .wired import wired_payload


def pattern(frame):
    colors = [bytes.fromhex(value) for value in ("c16231", "4394d5", "982d45", "5ca926")]
    tiles = [colors[(quadrant + frame) % 4] * 512 for quadrant in range(4)]
    return b"P6\n1024 480\n255\n" + (tiles[0] + tiles[1]) * 240 + (tiles[2] + tiles[3]) * 240


def acknowledge(control, step):
    # Send the step in the final, reserved page of this VM's 16 MiB payload slot.
    with socket.socket(socket.AF_UNIX) as client:
        client.settimeout(5)
        client.connect(str(control))
        with client.makefile("rwb") as stream:
            stream.write(f"writeb {0xd1000000 + LIMIT - 4096:#x} {step}\n".encode())
            stream.flush()
            if stream.readline().strip() != b"OK":
                raise RuntimeError("QEMU did not acknowledge the display check step")


def check(args):
    validate(args.kit)
    directory = Path(tempfile.mkdtemp(prefix="display-", dir=LAB))
    print(directory, flush=True)
    image, persist = directory / "boot.ifs", directory / "boot.persist.img"
    for src, dest in ((args.image, image), (args.image.with_suffix(".persist.img"), persist)):
        try:
            os.link(src, dest)
        except OSError:
            shutil.copyfile(src, dest)
    wired_payload(args.installer, directory / "patch.tar", "", "display-check")
    frames = [False, False]
    patterns = [pattern(i) for i in range(2)]
    if (directory / "patch.tar").stat().st_size > LIMIT - 4096:
        raise ValueError("Payload overlaps the display check mailbox")
    initial_menu = menu = False
    trace = ""
    with tempfile.TemporaryDirectory(dir="/tmp", prefix="mhi-panel-") as temp:
        monitor = Path(temp) / "qmp"
        control = Path(temp) / "display-step"
        devices = ["-qtest", f"unix:{control},server=on,wait=off", "-qtest-log", "/dev/null","-netdev", "user,id=offline,restrict=on",
                   "-device", "usb-net,bus=usb-bus.0,netdev=offline", "-chardev", "null,id=keypad", "-device",
                   f"loader,file={str(persist).replace(',', ',,')},addr=0xd2200000,force-raw=on"]
        cmd = guest_command(directory, args.kit, BINARY, monitor, "virt,mhi2q-ehci=on", image, devices)
        env = os.environ.copy()
        for key, name in (("GLP_TEX_DUMP_DIR", "textures"), ("GLP_SHADER_DUMP_DIR", "shaders"),
                          ("GLP_TEXSWAP_DIR", "texswap")):
            (directory / name).mkdir()
            env[key] = str(directory / name)
        with (directory / "host.log").open("wb") as log, subprocess.Popen(
                cmd, cwd=directory, env=env, stdout=log, stderr=subprocess.STDOUT) as proc:
            try:
                deadline = time.monotonic() + args.timeout
                while proc.poll() is None and time.monotonic() < deadline:
                    serial = directory / "serial.log"
                    trace = serial.read_text(errors="replace") if serial.exists() else ""
                    if not initial_menu and "HMI STARTUP FINISHED" in trace:
                        with qmp_connection(monitor) as qmp:
                            initial_menu = capture_menu(directory, qmp)
                        if initial_menu:
                            (directory / "menu.ppm").replace(directory / "before.ppm")
                            acknowledge(control, 1)
                    exited = "MHI2Q_MEDIA_EXIT=" in trace
                    if exited and ("MHI2Q_MEDIA_EXIT=0" not in trace or not all(frames)):
                        break
                    for index, matched in enumerate(frames):
                        if matched or f"MHI2Q_MEDIA_FRAME {index}" not in trace:
                            continue
                        path = directory / f"media-{index}.ppm"
                        with qmp_connection(monitor) as qmp:
                            qmp("screendump", filename=str(path))
                        frames[index] = path.read_bytes() == patterns[index]
                        if frames[index]:
                            acknowledge(control, index + 2)
                    if exited and "HMI STARTUP FINISHED" in trace:
                        with qmp_connection(monitor) as qmp:
                            menu = capture_menu(directory, qmp)
                        if menu:
                            break
                    time.sleep(.1)
            finally:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
    result = {"image_sha256": digest(image), "qemu_sha256": digest(BINARY),
              "qnx_media_exit_ok": "MHI2Q_MEDIA_EXIT=0" in trace,
              "initial_menu_visible": initial_menu, "qmp_frames_match": frames, "stock_menu_restored": menu}
    result["pass"] = initial_menu and result["qnx_media_exit_ok"] and all(frames) and menu
    (directory / "result.json").write_text(json.dumps(result, indent=2) + "\n")
    print(json.dumps(result))
    return result["pass"]


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--installer", required=True, type=Path)
    parser.add_argument("--image", type=Path, default=LAB / "wired.ifs")
    parser.add_argument("--kit", type=Path, default=DEFAULT_KIT)
    parser.add_argument("--timeout", type=int, default=240)
    args = parser.parse_args()
    if args.timeout < 1:
        parser.error("timeout must be positive")
    args.image = args.image.resolve(strict=True)
    args.kit = args.kit.resolve(strict=True)
    raise SystemExit(0 if check(args) else 1)
