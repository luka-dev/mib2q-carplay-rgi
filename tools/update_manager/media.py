"""Unprivileged lab volumes. All lookups are relative to a pinned directory."""
from contextlib import contextmanager
import hashlib
import tempfile
import os
from pathlib import Path
import re
import secrets
import stat

LIMIT = 16 * 1024 * 1024
RESERVE = 1024 * 1024
MAX_ITEMS = 24
INSTALL_NAME = re.compile(r"install_[A-Za-z0-9._-]{1,94}\.zip", re.ASCII | re.I)


class Refused(Exception):
    """Public, bounded failure. Never include a path or a request body."""


def identity(st):
    return st.st_dev, st.st_ino


def fingerprint(st):
    return identity(st) + (st.st_size, st.st_mtime_ns, st.st_ctime_ns)


def available(fd):
    usage = os.fstatvfs(fd)
    return max(0, usage.f_bavail * usage.f_frsize - RESERVE)


class Volume:
    """Hold the original dirfd until cleanup, even when a slot is replaced."""

    def __init__(self, path: Path):
        self.path = path
        self.fd = os.open(path, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
        self.files = {}
        self.receive_fd = None
        self.clean = True
        self.name = None
        self.stamp = None
        self.digest = None

    def current(self):
        try:
            return identity(self.path.lstat()) == identity(os.fstat(self.fd))
        except OSError:
            return False

    def _stat(self, name):
        return os.stat(name, dir_fd=self.fd, follow_symlinks=False)

    def scan(self):
        self.files.clear()
        # The lab cards are private fixtures. Bound both the scan and the reply.
        with os.scandir(self.fd) as entries:
            for index, entry in enumerate(entries):
                if index >= 512:
                    raise Refused("Too many entries in the card root")
                name = entry.name
                if not INSTALL_NAME.fullmatch(name):
                    continue
                info = self._stat(name)
                if stat.S_ISREG(info.st_mode) and info.st_nlink == 1:
                    if len(self.files) == MAX_ITEMS:
                        raise Refused("Too many packages on the card")
                    self.files[secrets.token_hex(8)] = (name, fingerprint(info))
        return [{"id": key, "label": f"{name} ({stamp[2]} B)"}
                for key, (name, stamp) in sorted(self.files.items(), key=lambda p: p[1][0])]

    def select(self, key):
        if key not in self.files:
            raise Refused("Select a current file")
        self.name, self.stamp = self.files[key]
        if not 0 < self.stamp[2] <= LIMIT:
            raise Refused("File outside transfer size limit")
        self.check()

    def _source(self):
        if self.receive_fd is not None:
            return os.fstat(self.receive_fd)
        return self._stat(self.name)

    def check(self):
        if not self.current() or self.stamp != fingerprint(self._source()):
            raise Refused("Card or file changed")

    def create(self, size):
        if not 0 < size <= LIMIT or available(self.fd) < size:
            raise Refused("Insufficient workspace or invalid size")
        name = ".carplay-" + secrets.token_hex(16) + ".part"
        fd = os.open(name, os.O_RDWR | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW,
                     0o600, dir_fd=self.fd)
        # No pathname survives even if the process dies during reception.
        # This is a host filesystem assumption, to be checked on fs-dos.
        try:
            try:
                os.unlink(name, dir_fd=self.fd)
            except OSError:
                self.clean = False
                raise
            if os.fstat(fd).st_nlink:
                raise Refused("Workspace does not support private staging")
            stream = os.fdopen(os.dup(fd), "wb")
        except BaseException:
            os.close(fd)
            raise
        self.receive_fd = fd
        return stream

    def finish(self, size, digest):
        info = self._source()
        if info.st_size != size or info.st_nlink != 0:
            raise Refused("Transfer changed on disk")
        self.stamp, self.digest = fingerprint(info), digest
        self.check()

    @contextmanager
    def snapshot(self, root):
        """Keep Wi-Fi bytes on the chosen volume. Snapshot offline SD read-only."""
        self.check()
        if self.receive_fd is not None:
            with os.fdopen(os.dup(self.receive_fd), "rb") as src:
                src.seek(0)
                if hashlib.file_digest(src, "sha256").digest() != self.digest:
                    raise Refused("Source checksum changed")
            self.check()
            yield self.receive_fd
        else:
            with tempfile.TemporaryFile(dir=root) as private:
                self._copy(private)
                private.flush()
                yield private.fileno()

    def _copy(self, dst):
        if available(dst.fileno()) < self.stamp[2]:
            raise Refused("Insufficient internal verification space")
        digest = hashlib.sha256()
        fd = os.open(self.name, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK, dir_fd=self.fd)
        with os.fdopen(fd, "rb") as src:
            if fingerprint(os.fstat(fd)) != self.stamp:
                raise Refused("Source changed")
            remaining = self.stamp[2]
            while remaining:
                chunk = src.read(min(remaining, 65536))
                if not chunk:
                    raise Refused("Short source file")
                dst.write(chunk)
                digest.update(chunk)
                remaining -= len(chunk)
            if src.read(1):
                raise Refused("Source grew")
        self.check()
        if self.digest and self.digest != digest.digest():
            raise Refused("Source checksum changed")
        self.digest = digest.digest()

    def close(self):
        clean = self.clean
        for fd in (self.receive_fd, self.fd):
            if fd is not None:
                try:
                    os.close(fd)
                except OSError:
                    clean = False
        self.receive_fd = self.fd = None
        return clean
