"""Build the EHCI boot image for an existing MU1316 kit."""
import argparse
import json
from pathlib import Path
import re
import shutil
import tempfile
from zipfile import ZipFile

from .fixture import DEFAULT_KIT, HERE, PINS, checked, digest, docker, validate


def build(bsp, kit, target, toolchain):
    validate(kit)
    target.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=target.parent) as tmp:
        work = Path(tmp)
        with ZipFile(bsp) as archive:
            for name, member in (("boot.build", "boot.build"), ("startup-virt", "guest/startup-virt"),
                                 ("libstartup.a", "guest/libstartup.a")):
                item = work / name
                item.write_bytes(archive.read("mhi2q-qemu/out/" + member))
                checked(item, PINS[name])
        shutil.copyfile(kit / "fast.ifs", work / "base.ifs")
        docker(work, toolchain, "dumpifs base.ifs > offsets")
        data = (work / "base.ifs").read_bytes()
        entries = {name: (int(offset, 16), int(size, 16)) for offset, size, name in re.findall(
            r"^\s*([0-9a-f]+)\s+([0-9a-f]+)\s+(\S+)$", (work / "offsets").read_text(), re.M)}
        header, body = (work / "boot.build").read_text().split("[+script] .script = {", 1)
        mapping = body.split("\n}\n", 1)[1]

        def entry(guest):
            relative = guest.lstrip("/")
            offset, size = entries[relative]
            dest = work / "files" / relative
            dest.parent.mkdir(parents=True, exist_ok=True)
            dest.write_bytes(data[offset:offset + size])
            dest.chmod(0o755)
            return f"[data=copy] {guest}=/work/files/{relative}"

        mapping = re.sub(r"^(/[^=\s]+)=.+$", lambda m: entry(m[1]), mapping, flags=re.M)
        extras = [entry("/proc/boot/shmphys4")]
        extras.extend(entry("/" + n) for n in entries if n.startswith("lab/") and entries[n][1])
        extras += ["[type=link] /proc/boot/devu-ehci.so=/mnt/app/armle/lib/dll/devu-ehci.so",
                   "/lab/wired.sh=/work/wired.sh"]
        # fs-qnx6 also backs the three stock images. Give this disposable guest
        # its own formatted writable volume for framework databases and PID files.
        (work / "persist.build").write_text("[num_sectors=16384]\n[type=dir] var/fw\n[type=dir] ramdisk/var/run\n")
        docker(work, toolchain, "mkqnx6fsimg persist.build persist.img")
        shutil.copyfile(HERE / "wired.sh", work / "wired.sh")
        services = (HERE / "services.boot").read_text()
        usb = "/proc/boot/io-usb -vvv -d ohci ioport=0x090d0000,irq=44 &"
        if services.count(usb) != 1:
            raise ValueError("unexpected MU1316 USB startup")
        services = services.replace(usb, "/proc/boot/io-usb -d ehci ioport=0x090d0000,irq=44,int_thresh=1 &")
        services = services.replace("sysbus-OHCI", "platform-EHCI")
        marker = 'display_msg "=== honest Adreno'
        offset = services.index(marker)
        services = services[:offset] + "/proc/boot/sh /lab/wired.sh\n" + services[offset:]
        start = services.index("/proc/boot/devb-ram ")
        end = services.index("/proc/boot/mkdir -p /mnt/persist/var/fw", start)
        ram = ("/proc/boot/devb-ram ram nodinit,address=0xd2200000,capacity=16384 blk cache=512k,noatime &\n"
               "waitfor /dev/hd0 10\n/proc/boot/mount4 -t qnx6 -o sync=none /dev/hd0 /mnt/persist\n")
        services = services[:start] + ram + services[end:]
        services = services.replace("(qnx4 ramdisk)", "(QNX6 in guest RAM)")
        script = (HERE / "console.boot").read_text() + (HERE / "mount.boot").read_text() + services
        script += "procmgr_symlink /mnt/persist/ramdisk /ramdisk\n"
        script += "IPL_CONFIG_DIR_SMARTPHONE-VERSIONS=/config\n"
        script += "/proc/boot/sh /lab/wired.sh services &\n/proc/boot/sh /lab/probe.sh menu\n"
        (work / "wired.build").write_text(header + "[+script] .script = {\n" + script + "}\n" +
                                          mapping + "\n" + "\n".join(extras) + "\n")
        docker(work, toolchain, "mkifs wired.build wired.ifs")
        image = work / "wired.ifs"
        fingerprint = digest(image)
        (work / "persist.img").replace(target.with_suffix(".persist.img"))
        image.replace(target)
        print(json.dumps({"image": str(target), "sha256": fingerprint}))


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--bsp", required=True, type=Path)
    ap.add_argument("--kit", default=DEFAULT_KIT, type=Path)
    ap.add_argument("--out", type=Path, default=HERE.parents[2] / "build/mhi2q-lab/wired.ifs")
    ap.add_argument("--toolchain", default="qnx65-armv7-toolchain:8.5")
    args = ap.parse_args()
    build(args.bsp, args.kit, args.out.resolve(), args.toolchain)
