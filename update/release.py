"""Offline publisher for the standalone atlas profile. No installer or signing key included."""
import argparse
import hashlib
import io
import json
from pathlib import Path
import stat
import subprocess
import tempfile
import zipfile

SIZE = 14 * 128 * 128 * 4
ATLAS = "flag_atlas.rgba"
NAMES = ("mod/update/manifest.json", "mod/update/manifest.sig",
         "mod/carplay/root/mnt/app/root/hooks/" + ATLAS)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def profile(directory):
    hashes = [sha((directory / f).read_bytes()) for f in ("carplay_hook.jar", "maneuver_render")]
    return sha("".join(hashes).encode("ascii"))


def public_key(key):
    der = subprocess.check_output(["openssl", "pkey", "-in", key, "-pubout", "-outform", "DER"])
    prefix = bytes.fromhex("302a300506032b6570032100")
    if len(der) != len(prefix) + 32 or not der.startswith(prefix):
        raise ValueError("expected an Ed25519 signing key")
    return der[len(prefix):]


def sign(key, message):
    # OpenSSL requires a seekable input for this one-shot signature.
    with tempfile.TemporaryDirectory() as temp:
        path = Path(temp, "manifest.json")
        path.write_bytes(message)
        return subprocess.check_output(["openssl", "pkeyutl", "-sign", "-inkey", key,
                                        "-rawin", "-in", path])


def encode(entries):
    data = io.BytesIO()
    with zipfile.ZipFile(data, "w", allowZip64=False) as archive:
        for name, body in entries:
            info = zipfile.ZipInfo(name)
            info.create_system = 3
            info.external_attr = (stat.S_IFREG | 0o600) << 16
            archive.writestr(info, body)
    return data.getvalue()


def build(key, base, sequence, target):
    if not 1 <= sequence < 99999999:
        raise ValueError("invalid atlas revision")
    current = (base / ATLAS).read_bytes()
    if len(current) != SIZE or len(target) != SIZE or current == target:
        raise ValueError("expected two distinct 14-frame RGBA atlases")
    public_key(key)
    manifest = {"engine": 1, "from": f"atlas-{sequence}", "from_sha256": sha(current),
                "profile": profile(base), "role": ATLAS, "sha256": sha(target),
                "size": SIZE, "to": f"atlas-{sequence + 1}"}
    message = (json.dumps(manifest, separators=(",", ":"), sort_keys=True) + "\n").encode()
    return encode(zip(NAMES, (message, sign(key, message), target)))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--key", required=True, type=Path)
    parser.add_argument("--base", required=True, type=Path,
                        help="trusted directory with current atlas, carplay_hook.jar and maneuver_render")
    parser.add_argument("--sequence", required=True, type=int)
    parser.add_argument("--atlas", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path, help="new install_*.zip file")
    args = parser.parse_args()
    package = build(args.key, args.base, args.sequence, args.atlas.read_bytes())
    with args.output.open("xb") as file:
        file.write(package)
    print("Package SHA-256", sha(package))


if __name__ == "__main__":
    main()
