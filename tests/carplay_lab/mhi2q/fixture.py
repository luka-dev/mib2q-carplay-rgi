"""Prepare portable, patch-independent MU1316 runtime inputs from the pinned donor."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
from zipfile import ZipFile

HERE = Path(__file__).resolve().parent
DEFAULT_KIT = Path.home() / ".local/share/mhi2-carplay/mu1316"
PINS = json.loads((HERE / "mu1316.json").read_text())
IMAGES = ("app.img", "hmi.img", "system.img")


def digest(path):
    h = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            h.update(block)
    return h.hexdigest()


def checked(path, expected):
    if digest(path) != expected:
        raise ValueError(f"SHA-256 mismatch: {path}")


def recipe_hash():
    h = hashlib.sha256()
    for name in ("fixture.py", "mu1316.json", "console.boot", "mount.boot", "services.boot",
                 "probe.sh", "menu.sh", "HmiProbe.java"):
        h.update(bytes.fromhex(digest(HERE / name)))
    return h.hexdigest()


def validate(kit):
    manifest = json.loads((kit / "manifest.json").read_text())
    files = manifest["files"]
    if manifest.get("schema") != 1 or set(files) != {*IMAGES, "fast.ifs", "menu.ifs"}:
        raise ValueError("Unsupported MU1316 fixture manifest")
    if manifest.get("recipe") != recipe_hash():
        raise ValueError("Fixture recipe changed; prepare a new --kit directory with this checkout")
    for name, value in files.items():
        checked(kit / name, PINS.get(name, value))


def docker(work, image, *args):
    subprocess.run(["docker", "run", "--rm", "--platform", "linux/amd64", "--network", "none",
                    "-v", f"{work}:/work", "-w", "/work", "--entrypoint", "sh", image,
                    "-ec", *args], check=True)


def build(args, work, kit):
    with ZipFile(args.bsp) as z:
        for name, member in (("startup-virt", "guest/startup-virt"), ("libstartup.a", "guest/libstartup.a"),
                             ("boot.build", "boot.build"), ("boot.ifs", "boot.ifs")):
            p = work / name
            p.write_bytes(z.read("mhi2q-qemu/out/" + member))
            checked(p, PINS[name])
    for name in IMAGES:
        shutil.copyfile(args.images / name, kit / name)
        checked(kit / name, PINS[name])
    for name in PINS:
        if name.startswith("ifs2/"):
            dst = work / Path(name).name
            shutil.copyfile(args.firmware / name, dst)
            checked(dst, PINS[name])

    docker(work, args.toolchain, "dumpifs boot.ifs > offsets")
    data = (work / "boot.ifs").read_bytes()
    # The pinned raw IFS has uncompressed payloads. Preserve the original file
    # map and links, extracting only regular files referenced by that map.
    rom = {name: (int(offset, 16), int(size, 16)) for offset, size, name in
           re.findall(r"^\s*([0-9a-f]+)\s+([0-9a-f]+)\s+(\S+)$",
                      (work / "offsets").read_text(), re.MULTILINE)}
    head, body = (work / "boot.build").read_text().split("[+script] .script = {", 1)
    mapping = body.split("\n}\n", 1)[1]
    def map_file(match):
        guest = match[1]
        offset, size = rom[guest.lstrip("/")]
        target = work / "files" / guest.lstrip("/")
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(data[offset:offset + size])
        target.chmod(0o755)
        return f"[data=copy] {guest}=/work/files{guest}"
    mapping = re.sub(r"^(/[^=\s]+)=.+$", map_file, mapping, flags=re.MULTILINE)
    shutil.copyfile(HERE / "HmiProbe.java", work / "HmiProbe.java")
    for command in ("javac", "jar"):
        executable = args.jdk / "bin" / command
        options = ["-source", "1.4", "-target", "1.4", "HmiProbe.java"] if command == "javac" else [
            "cf", "probe.jar", "HmiProbe.class"]
        subprocess.run([executable.resolve(), *options], cwd=work, check=True)
    for name in ("probe.sh", "menu.sh"):
        shutil.copyfile(HERE / name, work / name)
    extra = [
        "[data=copy] /proc/boot/shmphys4=/work/files/proc/boot/shmphys",
        "[data=copy] /lab/pidin=/work/files/proc/boot/pidin",
        "/lab/probe.jar=/work/probe.jar", "/lab/probe.sh=/work/probe.sh", "/lab/menu.sh=/work/menu.sh",
    ]
    extra.extend(f"/lab/lib/{Path(n).name}=/work/{Path(n).name}" for n in PINS if n.startswith("ifs2/"))
    for mode in ("fast", "menu"):
        script = (HERE / "console.boot").read_text() + (HERE / "mount.boot").read_text()
        if mode == "menu":
            script += (HERE / "services.boot").read_text()
        else:
            script += "/proc/boot/slogger\n/proc/boot/io-pkt-v6-hc\nwaitfor /dev/socket 5\n/proc/boot/pipe &\nwaitfor /dev/pipe 5\n"
        script += f"/proc/boot/sh /lab/probe.sh {mode}\ndisplay_msg MHI2Q_PROBE_RETURNED\n"
        (work / (mode + ".build")).write_text(head + "[+script] .script = {\n" + script + "}\n"
                                             + mapping + "\n" + "\n".join(extra) + "\n")
    docker(work, args.toolchain, "mkifs fast.build fast.ifs && mkifs menu.build menu.ifs")
    for name in ("fast.ifs", "menu.ifs"):
        shutil.copyfile(work / name, kit / name)
    files = {p.name: digest(p) for p in kit.iterdir()}
    (kit / "manifest.json").write_text(json.dumps({"schema": 1, "recipe": recipe_hash(), "files": files}, indent=2) + "\n")


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--bsp", required=True, type=Path, help="original mhi2q-qemu.zip")
    ap.add_argument("--images", required=True, type=Path, help="MU1316 split image directory")
    ap.add_argument("--firmware", required=True, type=Path, help="MU1316 extracted firmware root")
    ap.add_argument("--jdk", required=True, type=Path, help="JDK 8 home")
    ap.add_argument("--toolchain", default="qnx65-armv7-toolchain:latest")
    ap.add_argument("--kit", type=Path, default=DEFAULT_KIT)
    args = ap.parse_args()
    kit = args.kit.resolve()
    if kit.exists():
        validate(kit)
        print(f"Verified existing kit: {kit}")
        return
    kit.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=kit.parent) as stage:
        work, result = Path(stage) / "build", Path(stage) / "kit"
        work.mkdir()
        result.mkdir()
        build(args, work, result)
        os.rename(result, kit)
    print(f"MU1316 kit ready: {kit}")


if __name__ == "__main__":
    main()
