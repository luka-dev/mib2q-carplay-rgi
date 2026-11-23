"""Build the MU1316 host engine from the official release and the lab-owned devices."""
import argparse
import fcntl
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

from .fixture import HERE, checked, digest

LAB = HERE.parents[2] / "build/mhi2q-lab"
OUT = LAB / "engine"
SOURCE = OUT / "qemu-9.1.0"
BINARY = SOURCE / "build/qemu-system-arm"
RELEASE = "qemu-9.1.0.tar.xz"
SHA256 = "816b7022a8ba7c2ac30e2e0cf973e826f6bcc8505339603212c5ede8e94d7834"
ENGINE = HERE / "engine"
PATCH = ENGINE / "qemu-9.1.0.patch"


def prepare_source(archive, stage):
    if not SOURCE.exists():
        if not archive.exists() and archive == LAB / RELEASE:
            download = stage / RELEASE
            subprocess.run(["curl", "--fail", "--location", "--retry", "2", "--output", download,
                            "https://download.qemu.org/" + RELEASE], check=True)
            checked(download, SHA256)
            download.replace(archive)
        checked(archive, SHA256)
        subprocess.run(["tar", "-xf", archive, "-C", stage], check=True)
        tree = stage / SOURCE.name
        (tree / ".release-sha256").write_text(SHA256)
        tree.rename(SOURCE)
    if (SOURCE / ".release-sha256").read_text() != SHA256:
        raise ValueError(f"Unexpected QEMU source release in {SOURCE}")

    # Reapply the current patch to pristine inputs. Only touch changed outputs so
    # edits to devices or the renderer keep the rest of the Ninja build cached.
    pristine = SOURCE / ".upstream"
    paths = [Path(line[6:]) for line in PATCH.read_text().splitlines() if line.startswith("--- a/")]
    for rel in paths:
        stock = pristine / rel
        if not stock.exists():
            # First edit to a previously untouched upstream file.
            stock.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(SOURCE / rel, stock)
    work = stage / "patch"
    shutil.copytree(pristine, work)
    subprocess.run(["patch", "-s", "-F", "0", "-p1", "-i", PATCH], cwd=work, check=True)
    for stock in pristine.rglob("*"):
        if stock.is_file():
            rel = stock.relative_to(pristine)
            dest, item = SOURCE / rel, work / rel
            if item.read_bytes() != dest.read_bytes():
                item.replace(dest)
    overlay = ENGINE / "qemu"
    receipt = SOURCE / ".mu1316-overlay"
    current = {path.relative_to(overlay).as_posix() for path in overlay.rglob("*") if path.is_file()}
    if receipt.exists():
        for removed in set(receipt.read_text().splitlines()) - current:
            (SOURCE / removed).unlink(missing_ok=True)
    for name in sorted(current):
        path, dest = overlay / name, SOURCE / name
        dest.parent.mkdir(parents=True, exist_ok=True)
        if not dest.exists() or path.read_bytes() != dest.read_bytes():
            shutil.copyfile(path, dest)
    receipt.write_text("\n".join(sorted(current)) + "\n")


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--archive", type=Path, default=LAB / RELEASE,
                    help="offline copy of the official qemu-9.1.0.tar.xz")
    args = ap.parse_args()
    OUT.mkdir(parents=True, exist_ok=True)
    with (OUT / ".build.lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        with tempfile.TemporaryDirectory(dir=OUT) as tmp:
            prepare_source(args.archive.expanduser().resolve(), Path(tmp))
        build = BINARY.parent
        build.mkdir(exist_ok=True)
        if not (build / "build.ninja").exists():
            default_python = "python3.12" if sys.platform == "darwin" else sys.executable
            python = os.environ.get("MHI2Q_BUILD_PYTHON", default_python)
            cfg = [SOURCE / "configure", "--target-list=arm-softmmu", "--enable-slirp",
                   "--disable-capstone", "--disable-docs", "--disable-fuse", "--disable-libnfs",
                   "--disable-werror", "--disable-debug-info", "--enable-fdt=system", "--disable-download",
                   "--python=" + python]
            env = dict(os.environ)
            if sys.platform == "darwin":
                dtc = subprocess.check_output(["brew", "--prefix", "dtc"], text=True).strip()
                cfg.extend([f"--extra-cflags=-I{dtc}/include", f"--extra-ldflags=-L{dtc}/lib"])
                env.update(AR="/usr/bin/ar", RANLIB="/usr/bin/ranlib")
            subprocess.run(cfg, env=env, cwd=build, check=True)
        default_jobs = "4" if sys.platform == "darwin" else str(min(os.cpu_count() or 8, 16))
        subprocess.run(["ninja", "-j", os.environ.get("MHI2Q_BUILD_JOBS", default_jobs), "qemu-system-arm"],
                       cwd=build, check=True)
        subprocess.run([BINARY, "--version"], check=True)
        print(f"{BINARY}\nSHA-256 {digest(BINARY)}")


if __name__ == "__main__":
    main()
