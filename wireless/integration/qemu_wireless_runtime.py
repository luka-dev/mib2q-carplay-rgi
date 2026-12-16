#!/usr/bin/env python3
"""Run wireless_runtime's native QNX 6.5 built-in UDS and SI-mode fault matrix in QEMU.

Boots a minimal disposable QNX 6.5 ARMv7 IFS with real MU1316 mdnsd,
libdns_sd.so.1, io-pkt-v6-hc, and a QNX4 RAM disk (/ramdisk) so QNX4 F_SETLK,
io-pkt LOCAL_PEEREID, S_ISSOCK, fork-without-exec UDS worker isolation, and
SI-mode recovery are exercised directly against the stock responder.
"""

from __future__ import annotations

from hashlib import sha256
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import time


HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
AUDI = HERE.parents[3]
TOOLS = AUDI / "Tools"
SDP = TOOLS / "qnx-65-sdp-docker"
BSP = TOOLS / "bsp-qemu-arm/extract"
FW = AUDI / (
    "Firmwares/HU/MU1316-MHI2Q_US_AUG22_P5087-JTB-07426.03.1811930398/"
    "advanced/MU1316-appimg/armle"
)
MDNSD_SHA256 = "843581c874bf075854cb584e827117f609e8dc697ff22509d296444a413273f2"
_DEFAULT_QEMU = TOOLS / "qemu-src/build/qemu-system-arm"
_LAB_QEMU = REPO / "build/mhi2q-lab/engine/qemu-9.1.0/build/qemu-system-arm"
QEMU = Path(os.environ.get("MHI2Q_QEMU_ARM", str(_DEFAULT_QEMU if _DEFAULT_QEMU.is_file() else _LAB_QEMU)))
IMAGE = "qnx65-armv7-toolchain:" + os.environ.get("QNX_TOOLCHAIN_VARIANT", "latest")
OUT = HERE / "out"
LOG = OUT / "qemu_wireless_runtime.log"
DONE_MARKER = "=== runtime-uds-qemu done ==="


def docker(work: Path, *args: str) -> None:
    subprocess.run(
        [
            "docker", "run", "--rm", "--platform=linux/amd64",
            "-u", f"{os.getuid()}:{os.getgid()}",
            "-v", f"{AUDI}:/src:ro",
            "-v", f"{work}:/work",
            "-w", "/src/Patches/mhi2-carplay",
            IMAGE, *args,
        ],
        check=True,
        capture_output=True,
        text=True,
    )


def main() -> None:
    mdnsd = FW / "usr/sbin/mdnsd"
    if sha256(mdnsd.read_bytes()).hexdigest() != MDNSD_SHA256:
        raise SystemExit(f"factory mdnsd SHA-256 mismatch: {mdnsd}")
    OUT.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="mhi2q-runtime-uds-qemu-") as temp:
        work = Path(temp)
        for name, source in {
            "startup-virt": SDP / "tests/qemu/startup-virt",
            "libstartup.a": SDP / "tests/qemu/libstartup.a",
            "devc-serdebug": SDP / "tests/qemu/devc-serdebug",
            "procnto-smp": BSP / "procnto-smp",
            "mdnsd": mdnsd,
            "libdns_sd.so.1": FW / "usr/lib/libdns_sd.so.1",
            "libc.so.3": FW / "lib/libc.so.3",
            "libm.so.2": FW / "lib/libm.so.2",
            "io-pkt-v6-hc": FW / "sbin/io-pkt-v6-hc",
        }.items():
            shutil.copyfile(source, work / name)

        for src, dst in (
            ("wireless/integration/wireless_runtime.c", "wireless_runtime"),
            ("wireless/integration/mdns_probe.c", "mdns_probe"),
            ("wireless/integration/runtime_uds_qemu_probe.c", "runtime_uds_qemu_probe"),
        ):
            try:
                docker(
                    work,
                    "arm-unknown-nto-qnx6.5.0eabi-gcc",
                    "-std=c11", "-Os", "-Wall", "-Wextra", "-Werror",
                    "-o", f"/work/{dst}", src, "-lsocket",
                )
            except subprocess.CalledProcessError as exc:
                raise SystemExit(f"compile failed for {src}:\n{exc.stderr}") from exc

        manifest = r'''[linker="(40;1;)qcc -bootstrap -nostdlib -Wl,--no-keep-memory -Vgcc_ntoarmv7%(m!=3,%(m!=6,%(e==0, -EL%)%(e==1, -EB%)%)%)%(h!=0, -Wl,-Ttext -Wl,0x%t%)%(d!=0, -Wl,-Tdata -Wl,0x%d%) -o%o %i %[M -L%^i -Wl,-uinit_%n -lmod_%n%] /work/libstartup.a -L/opt/qnx650/target/qnx6/armle-v7/lib -L/opt/qnx650/target/qnx6/armle-v7/usr/lib -llzo -lucl -ldrvr"]
[linker="(40;2;)cp %i %o"]
[image=0x40200000]
[virtual=armle-v7,raw] .bootstrap = {
    /work/startup-virt -S
    PATH=/proc/boot LD_LIBRARY_PATH=/proc/boot /work/procnto-smp
}
[+script] .script = {
    procmgr_symlink ../../proc/boot/libc.so.3 /usr/lib/ldqnx.so.2
    /proc/boot/devc-serdebug -F -S
    waitfor /dev/ser1 4
    reopen /dev/ser1
    CACHE_NOP=1 /proc/boot/devb-ram ram capacity=8192 blk cache=256k
    waitfor /dev/hd0t77 4
    /proc/boot/mount -t qnx4 /dev/hd0t77 /ramdisk
    /proc/boot/cp /proc/boot/runtime_uds_qemu_probe /ramdisk/runtime_uds_qemu_probe
    CACHE_NOP=1 /proc/boot/io-pkt-v6-hc
    waitfor /dev/socket 8
    /proc/boot/ifconfig lo0 up
    display_msg "=== runtime-uds-qemu start ==="
    /ramdisk/runtime_uds_qemu_probe
    display_msg "=== runtime-uds-qemu done ==="
}
[type=link] /usr/lib/ldqnx.so.2=/proc/boot/libc.so.3
[type=link] /tmp=/dev/shmem
[type=link] /var/run=/ramdisk/var/run
[uid=0 gid=0 perms=+r,+x]
/proc/boot/libc.so.3=/work/libc.so.3
/proc/boot/libm.so.2=/work/libm.so.2
/proc/boot/libcam.so.2=/opt/qnx650/target/qnx6/armle-v7/lib/libcam.so.2
/proc/boot/io-blk.so=/opt/qnx650/target/qnx6/armle-v7/lib/dll/io-blk.so
/proc/boot/cam-disk.so=/opt/qnx650/target/qnx6/armle-v7/lib/dll/cam-disk.so
/proc/boot/fs-qnx4.so=/opt/qnx650/target/qnx6/armle-v7/lib/dll/fs-qnx4.so
/proc/boot/devb-ram=/opt/qnx650/target/qnx6/armle-v7/sbin/devb-ram
/proc/boot/mount=/opt/qnx650/target/qnx6/armle-v7/bin/mount
/proc/boot/cp=/opt/qnx650/target/qnx6/armle-v7/bin/cp
/proc/boot/procnto-smp=/work/procnto-smp
/proc/boot/devc-serdebug=/work/devc-serdebug
/proc/boot/waitfor=/opt/qnx650/target/qnx6/armle-v7/bin/waitfor
/proc/boot/io-pkt-v6-hc=/work/io-pkt-v6-hc
/proc/boot/ifconfig=/opt/qnx650/target/qnx6/armle-v7/sbin/ifconfig
/proc/boot/libsocket.so.3=/opt/qnx650/target/qnx6/armle-v7/lib/libsocket.so.3
/proc/boot/mdnsd=/work/mdnsd
/proc/boot/libdns_sd.so.1=/work/libdns_sd.so.1
/proc/boot/wireless_runtime=/work/wireless_runtime
/proc/boot/mdns_probe=/work/mdns_probe
/proc/boot/idle_daemon=/work/runtime_uds_qemu_probe
/proc/boot/runtime_uds_qemu_probe=/work/runtime_uds_qemu_probe
'''
        (work / "runtime.build").write_text(manifest)
        docker(work, "mkifs", "/work/runtime.build", "/work/runtime.bin")

        with LOG.open("w") as sink:
            proc = subprocess.Popen(
                [
                    str(QEMU), "-M", "virt", "-m", "512", "-cpu", "cortex-a15",
                    "-device", f"loader,file={work / 'runtime.bin'},addr=0x40200000,force-raw=on,cpu-num=0",
                    "-display", "none", "-serial", "stdio", "-monitor", "none",
                ],
                stdout=sink,
                stderr=subprocess.STDOUT,
            )
            deadline = time.monotonic() + 120.0
            try:
                while time.monotonic() < deadline:
                    text = LOG.read_text(errors="replace")
                    if DONE_MARKER in text or "[runtime-uds-qemu] FAIL " in text:
                        break
                    if proc.poll() is not None:
                        break
                    time.sleep(0.25)
            finally:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()

        output = LOG.read_text(errors="replace")
        if "[runtime-uds-qemu] ALL 15 NATIVE QNX UDS CASES PASSED" not in output:
            tail = "\n".join(output.splitlines()[-40:])
            raise SystemExit(f"runtime UDS QEMU suite failed; log: {LOG}\n{tail}")
        for line in output.splitlines():
            if line.startswith("[runtime-uds-qemu] "):
                print(line)
        print(f"log: {LOG}")


if __name__ == "__main__":
    main()
