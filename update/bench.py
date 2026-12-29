"""Prepare a private bench exercise from a trusted reference build. No binaries or installer."""
import argparse
from pathlib import Path
import subprocess
import tempfile

import release

ASSETS = ("phone.html", "phone.js", "ui.js", "messages.js", "style.css")


def prepare(reference, output):
    original = (reference / release.ATLAS).read_bytes()
    if len(original) != release.SIZE:
        raise ValueError("unexpected atlas length")
    # This transparent, inert fixture is never intended for a running renderer.
    target = bytes(release.SIZE)
    if original == target:
        target = b"\x7f" * release.SIZE
    assets = Path(__file__).resolve().parents[1] / "tools/update_manager/web"
    with tempfile.TemporaryDirectory() as temp:
        key = Path(temp, "fixture.pem")
        subprocess.run(["openssl", "genpkey", "-algorithm", "Ed25519", "-out", key], check=True)
        package = release.build(key, reference, 1, target)
        public = release.public_key(key)
    output.mkdir(mode=0o700)
    unit = output / "private"
    unit.mkdir(mode=0o700)
    (unit / "public.key").write_bytes(public)
    (unit / release.ATLAS).write_bytes(original)
    (unit / release.ATLAS).chmod(0o600)
    (unit / "web").mkdir(mode=0o700)
    for name in ASSETS:
        (unit / "web" / name).write_bytes((assets / name).read_bytes())
    (output / "install_atlas_fixture.zip").write_bytes(package)
    print("Source SHA-256", release.sha(original))
    print("Target SHA-256", release.sha(target))
    print("Package SHA-256", release.sha(package))
    print("Reference profile", release.profile(reference))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("reference", type=Path, help="trusted atlas, carplay_hook.jar, maneuver_render")
    parser.add_argument("output", type=Path, help="new directory outside the source tree")
    args = parser.parse_args()
    prepare(args.reference, args.output)
