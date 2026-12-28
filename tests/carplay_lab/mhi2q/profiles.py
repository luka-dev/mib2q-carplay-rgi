"""Head-unit firmware profiles: which stock images a kit is made of, and where they load.

A profile is a JSON file in profiles/. When the maintainers have a firmware, its
SHA-256 pins are in the profile. Otherwise ("pins": null) the first person who owns
that firmware records the pins of their own copy with `lab.sh pin`. Pins are
hashes only: the firmware itself never enters the repository.
"""
import argparse
from dataclasses import dataclass
import hashlib
import json
from pathlib import Path
import re

HERE = Path(__file__).resolve().parent
PROFILES = HERE / "profiles"
DATA = Path.home() / ".local/share/mhi2-carplay"
DEFAULT_PROFILE = "mu1316"
IMAGES = ("app.img", "hmi.img", "system.img")
LIBRARIES = (
    "ifs2/ifs_coreservices3/lib/libasound.so.2",
    "ifs2/ifs_coreservices3/lib/libbacktrace.so.1",
    "ifs2/ifs_display/proc/boot/libcommonUtils.so",
)
LSD_JXE = "ifs2/ifs_hmi/ifs/lsd.jxe"
# Guest-physical windows used by run.guest_command and mount.boot: (start, end).
SLOTS = {
    "app.img": (0x80000000, 0xc0000000),
    "hmi.img": (0xc0000000, 0xd0000000),
    "system.img": (0xd0000000, 0xd1000000),
}


def digest(path):
    h = hashlib.sha256()
    with Path(path).open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            h.update(block)
    return h.hexdigest()


def names():
    return sorted(p.stem for p in PROFILES.glob("*.json") if p.stem != "bsp")


@dataclass(frozen=True)
class Profile:
    name: str
    unit: str
    train: str
    lsd_jxe_size: int | None
    pins: dict
    pins_source: str     # "repository" or "local"


def local_pins(name, data=DATA):
    return data / "pins" / f"{name}.json"


def load(name, data=DATA):
    """Return the profile, or raise if nobody has recorded pins for it yet."""
    if name not in names():
        raise ValueError(f"Unknown firmware profile {name!r}; choose from {', '.join(names())}")
    spec = json.loads((PROFILES / f"{name}.json").read_text())
    pins, source = spec["pins"], "repository"
    if pins is None:
        path = local_pins(name, data)
        if not path.is_file():
            raise ValueError(f"No pins for {spec['train']}. Record them from your own firmware: lab.sh pin --profile {name}")
        recorded = json.loads(path.read_text())
        if recorded.get("train") != spec["train"]:
            raise ValueError(f"{path} was recorded for another train")
        pins, source = recorded["pins"], "local"
    if set(pins) != {*IMAGES, *LIBRARIES}:
        raise ValueError(f"Incomplete pins for {spec['train']}")
    return Profile(name, spec["unit"], spec["train"], spec["lsd_jxe_size"], pins, source)


def bsp_pins():
    return json.loads((PROFILES / "bsp.json").read_text())


def mount_script(text, sizes):
    """Put the real image sizes in mount.boot; its addresses are the SLOTS above."""
    for name, (start, end) in SLOTS.items():
        size = sizes[name]
        if not 0 < size <= end - start:
            raise ValueError(f"{name} is {size} bytes; its guest window holds at most {end - start}")
        text, count = re.subn(rf"(/proc/boot/shmphys\d* {start:#x}) \d+ (/{re.escape(name)} &)",
                              rf"\g<1> {size} \g<2>", text)
        if count != 1:
            raise ValueError(f"mount.boot has no single mapping for {name}")
    return text


def pin(name, images, firmware, data=DATA):
    spec = json.loads((PROFILES / f"{name}.json").read_text())
    if spec["pins"] is not None:
        raise ValueError(f"{name} is already pinned in the repository")
    # The one identity check that needs no parsing: the size of the stock HMI
    # archive differs between trains (java_stock/README.md).
    jxe = (firmware / LSD_JXE).stat().st_size
    if spec["lsd_jxe_size"] is not None and jxe != spec["lsd_jxe_size"]:
        raise ValueError(f"{LSD_JXE} is {jxe} bytes, expected {spec['lsd_jxe_size']} for {spec['train']}")
    mount_script((HERE / "mount.boot").read_text(), {n: (images / n).stat().st_size for n in IMAGES})
    pins = {n: digest(images / n) for n in IMAGES} | {n: digest(firmware / n) for n in LIBRARIES}
    record = {"train": spec["train"], "lsd_jxe_size": jxe, "pins": pins}
    target = local_pins(name, data)
    if target.exists():
        if json.loads(target.read_text()) != record:
            raise ValueError(f"{target} already records different files; remove it to start over")
        return target
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_text(json.dumps(record, indent=2) + "\n")
    return target


def main():
    ap = argparse.ArgumentParser(description="Record the SHA-256 pins of a firmware you own.")
    ap.add_argument("--profile", required=True, choices=names())
    ap.add_argument("--images", required=True, type=Path, help="directory with app.img, hmi.img and system.img")
    ap.add_argument("--firmware", required=True, type=Path, help="extracted firmware root (contains ifs2/)")
    args = ap.parse_args()
    target = pin(args.profile, args.images, args.firmware)
    print(f"{target}\n{target.read_text()}", end="")


if __name__ == "__main__":
    main()
