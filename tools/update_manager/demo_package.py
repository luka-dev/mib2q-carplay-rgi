"""A data-only, signed test format. Nothing here can build a M.I.B. installer."""
import hashlib
import io
import json
import os
from pathlib import Path
import stat
import subprocess
import zipfile


class UpdateError(Exception):
    """Fixed, public messages only. Paths and OpenSSL diagnostics stay private."""


BUILDS = ("demo-1", "demo-2", "demo-3")
PROFILE = "host-fixture-v1"
MANIFEST = "mod/update/manifest.json"
SIGNATURE = "mod/update/manifest.sig"
BANNER = "mod/demo/banner.txt"
LIMITS = {MANIFEST: 2048, SIGNATURE: 64, BANNER: 256}
MAX_PACKAGE = 8192
# Offline fixtures. The private key used to sign these two manifests was discarded.
PUBLIC_KEY = b'-----BEGIN PUBLIC KEY-----\nMCowBQYDK2VwAyEAJLmFcp3Px0e7NezsPUfdNcb3Q9NoMhXlfCjJxz3K/yw=\n-----END PUBLIC KEY-----\n'
SIGNATURES = {
    "demo-1": bytes.fromhex(
        "1cdcce019056c40bb54c96210e159f58b65b7b86786cc5d01338a8a2508050bc"
        "db768c0eaa1621d13b43e7d2ea454895fe0606eb7331beb7badebb9aa5512e06"),
    "demo-2": bytes.fromhex(
        "32465cd87cdd8e0a0d36fd1696ef79c7c4eae8a4868ed93f28b7186b63b789db"
        "68b6d074e892c9e6d61cccce0bd32aa844b89ad7fc23fca1184c2c08d51def0d"),
}
OPENSSL = ("/opt/homebrew/opt/openssl@3/bin/openssl",
           "/usr/local/opt/openssl@3/bin/openssl", "/usr/bin/openssl")


def digest(data):
    return hashlib.sha256(data).hexdigest()


def banner(version):
    return f"CarPlay mod, offline demonstration {version}\n".encode("ascii")


def next_build(current):
    if current not in BUILDS[:-1]:
        raise UpdateError("No newer demo build")
    return BUILDS[BUILDS.index(current) + 1]


def manifest(current):
    target = next_build(current)
    payload = banner(target)
    fields = {
        "kind": "carplay-mod-demo", "format": 1, "key": "demo-ed25519-1",
        "minimum_engine": 1, "profile": PROFILE,
        "source": current, "source_sha256": digest(banner(current)),
        "target": target, "actions": ["replace-demo-banner"],
        "files": {BANNER: {"size": len(payload), "sha256": digest(payload)}}
    }
    return json.dumps(fields, sort_keys=True, separators=(",", ":")).encode("ascii")


def archive(entries):
    """The pilot accepts exactly one ZIP encoding, including metadata and order."""
    out = io.BytesIO()
    with zipfile.ZipFile(out, "w", allowZip64=False) as package:
        for name, data in entries.items():
            entry = zipfile.ZipInfo(name)
            entry.create_system = 3
            entry.external_attr = (stat.S_IFREG | 0o600) << 16
            package.writestr(entry, data)
    return out.getvalue()


def sample(current):
    target = next_build(current)
    return archive({MANIFEST: manifest(current), SIGNATURE: SIGNATURES[current],
                    BANNER: banner(target)})


def _input_file(directory, data):
    # Ed25519 pkeyutl needs a seekable input. Unlink before writing any bytes.
    fd = os.open(".verify", os.O_RDWR | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW,
                 0o600, dir_fd=directory)
    stream = os.fdopen(fd, "w+b")
    try:
        os.unlink(".verify", dir_fd=directory)
        stream.write(data)
        stream.seek(0)
        return stream
    except BaseException:
        stream.close()
        raise


def _authenticate(directory, message, signature):
    openssl = next((p for p in OPENSSL if os.access(p, os.X_OK)), None)
    if not openssl:
        raise UpdateError("OpenSSL 3 required")
    with _input_file(directory, message) as data, _input_file(directory, signature) as sig:
        result = subprocess.run(
            [openssl, "pkeyutl", "-verify", "-rawin", "-pubin", "-inkey", "/dev/stdin",
             "-in", f"/dev/fd/{data.fileno()}", "-sigfile", f"/dev/fd/{sig.fileno()}"],
            input=PUBLIC_KEY, pass_fds=(data.fileno(), sig.fileno()),
            env={"OPENSSL_CONF": "/dev/null"}, timeout=5,
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    if result.returncode:
        raise UpdateError("Signature verification failed (requires OpenSSL 3)")


def _entries(stream):
    try:
        with zipfile.ZipFile(stream, "r") as package:
            # Even the central directory is bounded by the small input limit.
            if package.namelist() != list(LIMITS):
                raise UpdateError("Unsupported package contents")
            entries = {}
            for entry in package.infolist():
                limit = LIMITS[entry.filename]
                if (entry.compress_type != zipfile.ZIP_STORED or entry.flag_bits
                        or entry.file_size != entry.compress_size
                        or not 0 < entry.file_size <= limit):
                    raise UpdateError("Unsupported ZIP entry")
                with package.open(entry) as src:
                    data = src.read(limit + 1)
                if len(data) != entry.file_size:
                    raise UpdateError("Incomplete ZIP entry")
                entries[entry.filename] = data
            return entries
    except (zipfile.BadZipFile, ValueError, NotImplementedError, OverflowError):
        raise UpdateError("Invalid ZIP") from None


def inspect(directory, path: Path | int, current):
    anonymous = type(path) is int
    fd = os.dup(path) if anonymous else os.open(path, os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW)
    with os.fdopen(fd, "rb") as stream:
        info = os.fstat(fd)
        if (not stat.S_ISREG(info.st_mode) or info.st_nlink != (0 if anonymous else 1)
                or not 0 < info.st_size <= MAX_PACKAGE):
            raise UpdateError("Unsupported package type or size")
        stream.seek(0)
        entries = _entries(stream)
        # Re-encode and compare every byte. Reject prefixes, trailers, symlinks,
        # alternate names, extra fields and contradictory local/central headers.
        canonical = archive(entries)
        stream.seek(0)
        if (info.st_size != len(canonical) or stream.read(len(canonical) + 1) != canonical
                or os.fstat(fd).st_ctime_ns != info.st_ctime_ns):
            raise UpdateError("Noncanonical or changed ZIP")
    signature = entries[SIGNATURE]
    if len(signature) != 64:
        raise UpdateError("Invalid signature size")
    _authenticate(directory, entries[MANIFEST], signature)
    # Exact schema and transition allowlist. No JSON or paths from untrusted input.
    if entries[MANIFEST] != manifest(current):
        raise UpdateError("Unsupported build, profile or update format")
    data = entries[BANNER]
    if data != banner(next_build(current)):
        raise UpdateError("Resource verification failed")
    return digest(canonical), data
