#!/usr/bin/env python3
"""Build wireless_autoconf for QNX 6.5 ARMv7 using the Docker SDP toolchain."""
from __future__ import annotations

import hashlib
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[2]
SRC = ROOT / "wireless/integration/wireless_autoconf.c"
OUT = ROOT / "wireless/integration/out/wireless_autoconf"
PREP_SRC = ROOT / "wireless/integration/carplay_install_prep.c"
PREP_OUT = ROOT / "wireless/integration/out/carplay_install_prep"


def main() -> None:
    OUT.parent.mkdir(parents=True, exist_ok=True)
    variant = os.environ.get("QNX_TOOLCHAIN_VARIANT", "latest")
    image = f"qnx65-armv7-toolchain:{variant}"
    for p in (OUT, PREP_OUT):
        if p.exists():
            p.unlink()
    subprocess.run([
        "docker", "run", "--rm", "--platform=linux/amd64",
        "-u", f"{os.getuid()}:{os.getgid()}",
        "-v", f"{ROOT}:/src", "-w", "/src", image,
        "bash", "-c",
        "set -e; "
        "arm-unknown-nto-qnx6.5.0eabi-gcc -std=c99 -Os -Wall -Wextra -Werror "
        "wireless/integration/wireless_autoconf.c -lsqlite3 -lz -lsocket "
        "-o wireless/integration/out/wireless_autoconf; "
        "arm-unknown-nto-qnx6.5.0eabi-gcc -std=c99 -Os -Wall -Wextra -Werror "
        "wireless/integration/carplay_install_prep.c -lsocket "
        "-o wireless/integration/out/carplay_install_prep",
    ], check=True)
    for p in (OUT, PREP_OUT):
        p.chmod(0o755)
        sha = hashlib.sha256(p.read_bytes()).hexdigest()
        print(f"{p} ({p.stat().st_size} bytes) SHA-256 {sha}")


if __name__ == "__main__":
    main()
