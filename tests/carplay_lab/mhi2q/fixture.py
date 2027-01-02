"""Prepare portable, patch-independent guest kits from pinned stock firmware."""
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

from . import profiles
from .profiles import IMAGES, LIBRARIES, digest

HERE = Path(__file__).resolve().parent
DEFAULT_KIT = profiles.DATA / profiles.DEFAULT_PROFILE
# The wired, live and display profiles still target MU1316 only.
PINS = profiles.load(profiles.DEFAULT_PROFILE).pins | profiles.bsp_pins()


def checked(path, expected):
    if digest(path) != expected:
        raise ValueError(f"SHA-256 mismatch: {path}")


def recipe_hash(profile):
    h = hashlib.sha256()
    for name in ("fixture.py", "profiles.py", "profiles/bsp.json", "console.boot", "mount.boot", "services.boot",
                 "probe.sh", "menu.sh", "HmiProbe.java"):
        h.update(bytes.fromhex(digest(HERE / name)))
    h.update(json.dumps([profile.name, profile.train, profile.pins], sort_keys=True).encode())
    return h.hexdigest()


def validate(kit, name=profiles.DEFAULT_PROFILE):
    """Check a kit against its firmware profile and this checkout; return the profile."""
    manifest = json.loads((kit / "manifest.json").read_text())
    files = manifest["files"]
    if manifest.get("schema") != 2 or set(files) != {*IMAGES, "fast.ifs", "menu.ifs"}:
        raise ValueError("Unsupported fixture manifest; prepare a new --kit directory with this checkout")
    if manifest["profile"] != name:
        raise ValueError(f"{kit} was prepared for {manifest['profile']}, not {name}")
    profile = profiles.load(manifest["profile"])
    if manifest.get("recipe") != recipe_hash(profile):
        raise ValueError("Fixture recipe changed; prepare a new --kit directory with this checkout")
    for item, value in files.items():
        checked(kit / item, profile.pins.get(item, value))
    return profile


def docker(work, image, *args):
    command = ["docker", "run", "--rm", "--platform", "linux/amd64", "--network", "none"]
    if os.uname().sysname != "Darwin":
        # Docker Desktop maps ownership; on Linux the outputs would belong to root.
        command.extend(["-u", f"{os.getuid()}:{os.getgid()}"])
    command.extend(["-v", f"{work}:/work", "-w", "/work", "--entrypoint", "sh", image, "-ec", *args])
    subprocess.run(command, check=True)


def build(args, profile, work, kit):
    bsp = profiles.bsp_pins()
    with ZipFile(args.bsp) as z:
        for name, member in (("startup-virt", "guest/startup-virt"), ("libstartup.a", "guest/libstartup.a"),
                             ("boot.build", "boot.build"), ("boot.ifs", "boot.ifs")):
            p = work / name
            p.write_bytes(z.read("mhi2q-qemu/out/" + member))
            checked(p, bsp[name])
    for name in IMAGES:
        shutil.copyfile(args.images / name, kit / name)
        checked(kit / name, profile.pins[name])
    for name in LIBRARIES:
        dst = work / Path(name).name
        shutil.copyfile(args.firmware / name, dst)
        checked(dst, profile.pins[name])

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
    extra.extend(f"/lab/lib/{Path(n).name}=/work/{Path(n).name}" for n in LIBRARIES)
    mounts = profiles.mount_script((HERE / "mount.boot").read_text(),
                                   {name: (kit / name).stat().st_size for name in IMAGES})
    for mode in ("fast", "menu"):
        script = (HERE / "console.boot").read_text() + mounts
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
    (kit / "manifest.json").write_text(json.dumps(
        {"schema": 2, "profile": profile.name, "train": profile.train, "recipe": recipe_hash(profile), "files": files},
        indent=2) + "\n")


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--bsp", required=True, type=Path, help="original mhi2q-qemu.zip")
    ap.add_argument("--images", required=True, type=Path, help="directory with app.img, hmi.img and system.img")
    ap.add_argument("--firmware", required=True, type=Path, help="extracted firmware root (contains ifs2/)")
    ap.add_argument("--jdk", required=True, type=Path, help="JDK 8 home")
    ap.add_argument("--toolchain", default="qnx65-armv7-toolchain:latest")
    ap.add_argument("--profile", default=profiles.DEFAULT_PROFILE, choices=profiles.names())
    ap.add_argument("--kit", type=Path, help="default: ~/.local/share/mhi2-carplay/<profile>")
    args = ap.parse_args()
    profile = profiles.load(args.profile)
    kit = (args.kit or profiles.DATA / args.profile).expanduser().resolve()
    if kit.exists():
        validate(kit, args.profile)
        print(f"Verified existing kit: {kit}")
        return
    kit.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=kit.parent) as stage:
        work, result = Path(stage) / "build", Path(stage) / "kit"
        work.mkdir()
        result.mkdir()
        build(args, profile, work, result)
        os.rename(result, kit)
    print(f"{profile.unit} {profile.train} kit ready: {kit}")


if __name__ == "__main__":
    main()
