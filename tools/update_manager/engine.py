"""One-resource update executor for an isolated host lab. See ENGINE.md."""
from dataclasses import asdict, dataclass, replace
import fcntl
import json
import os
from pathlib import Path
import re
import stat
import subprocess
import weakref

import demo_package as package
from demo_package import BUILDS, UpdateError, banner, digest

LIVE = "banner.txt"
STAGED = ".prepared"
SLOTS = ("journal.0", "journal.1")
MAX_RECORD = 4096
MAX_EVENTS = 4
IO_FAILURES = (OSError, subprocess.SubprocessError)
FAILURES = IO_FAILURES + (UpdateError,)


def _require(ok, message="Recovery required"):
    if not ok:
        raise UpdateError(message)


def _sync(fd):
    os.fsync(fd)
    if hasattr(fcntl, "F_FULLFSYNC"):
        fcntl.fcntl(fd, fcntl.F_FULLFSYNC)


def _backup(version):
    _require(version in BUILDS)
    return "rollback-" + version


def _guard(guard):
    try:
        ready = guard()
    except Exception:
        raise UpdateError("Conditions unavailable") from None
    _require(ready is True, "Conditions changed")


def _owned(info):
    _require(stat.S_ISREG(info.st_mode) and info.st_nlink == 1
             and info.st_uid == os.getuid() and stat.S_IMODE(info.st_mode) == 0o600)


@dataclass(frozen=True)
class Plan:
    source: str
    target: str
    generation: int
    package_hash: str


@dataclass(frozen=True)
class _Record:
    """Until boot, source and previous describe the pre-update state."""
    generation: int = 0
    phase: str = "idle"
    source: str = BUILDS[0]
    previous: str = ""
    target: str = ""
    plan: str = ""
    events: tuple = ()

    @property
    def forward(self):
        return self.target != self.previous

    @property
    def current(self):
        return self.target if self.phase == "reboot" else self.source

    def encode(self):
        body = json.dumps(asdict(self), sort_keys=True, separators=(",", ":")).encode("ascii")
        return digest(body).encode("ascii") + b"\n" + body

    @classmethod
    def decode(cls, raw, slot):
        checksum, _, body = raw.partition(b"\n")
        _require(checksum == digest(body).encode("ascii"))
        data = json.loads(body)
        data["events"] = tuple(data["events"])
        r = cls(**data)
        _require(r.encode() == raw and type(r.generation) is int
                 and r.generation > 0 and r.generation % 2 == slot)
        _require(r.source in BUILDS and (r.previous == "" or
                 (r.previous in BUILDS[:-1] and package.next_build(r.previous) == r.source)))
        _require(len(r.events) <= MAX_EVENTS and all(
            re.fullmatch(r"[a-z0-9 >-]{1,96}", event) for event in r.events))
        if r.phase in ("preparing", "intent", "reboot"):
            _require(r.target in BUILDS)
            if r.forward:
                _require(package.next_build(r.source) == r.target
                         and digest(package.sample(r.source)) == r.plan)
            else:
                _require(digest(banner(r.target)) == r.plan)
        else:
            _require(r.phase in ("idle", "complete", "failed") and r.target == r.plan == "")
        return r


class Engine:
    """Caller owns the exclusive lock. Pin one private directory for all writes."""

    def __init__(self, root: Path, *, initialize=True):
        self._plan = self._record = None
        self._blocked = True
        self._root = root
        try:
            if initialize:
                root.mkdir(mode=0o700, exist_ok=True)
            self._fd = os.open(root, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
            weakref.finalize(self, os.close, self._fd)
            self._check_root()
            if initialize and not os.listdir(self._fd):
                self._put(LIVE, banner(BUILDS[0]))
                self._save(_Record())
                self._save(self._record)
            self._recover()
        except FileNotFoundError:
            if initialize:
                raise UpdateError("Local storage unavailable") from None
            self.invalidate()
        except IO_FAILURES:
            raise UpdateError("Local storage unavailable") from None

    def invalidate(self):
        # A worker may have switched the resource while our directory was
        # inaccessible. No cached version or approval survives that ambiguity.
        self._blocked = True
        self._plan = None

    def _check_root(self):
        info = os.fstat(self._fd)
        _require(os.path.samestat(info, self._root.lstat())
                 and info.st_uid == os.getuid() and stat.S_IMODE(info.st_mode) == 0o700,
                 "Private state directory required")

    def _space(self):
        usage = os.fstatvfs(self._fd)
        block = usage.f_frsize or usage.f_bsize
        # Reserve blocks for staging, backups, both records, scratch and metadata.
        required = 8 * max(block, MAX_RECORD) + 65536
        short = required - usage.f_bavail * block
        _require(short <= 0, f"Internal storage needs {short} more bytes")

    def _read(self, name):
        fd = os.open(name, os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW, dir_fd=self._fd)
        with os.fdopen(fd, "rb") as stream:
            info = os.fstat(fd)
            _owned(info)
            _require(info.st_size <= MAX_RECORD)
            data = stream.read(MAX_RECORD + 1)
            _require(len(data) == info.st_size)
            return data

    def _move(self, src, dst, expected):
        os.replace(src, dst, src_dir_fd=self._fd, dst_dir_fd=self._fd)
        _sync(self._fd)
        _require(self._read(dst) == expected, "Write verification failed")

    def _put(self, name, data):
        fd = os.open(".writing", os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW,
                     0o600, dir_fd=self._fd)
        with os.fdopen(fd, "wb") as stream:
            stream.write(data)
            stream.flush()
            _sync(fd)
        self._move(".writing", name, data)

    def _save(self, record, event=""):
        if event:
            record = replace(record, events=(record.events + (event,))[-MAX_EVENTS:])
        record = replace(record, generation=record.generation + 1)
        self._put(SLOTS[record.generation % 2], record.encode())
        self._record = record

    def _latest(self):
        records = []
        for slot, name in enumerate(SLOTS):
            try:
                records.append(_Record.decode(self._read(name), slot))
            except (FileNotFoundError, UpdateError, ValueError, TypeError, KeyError, RecursionError):
                continue
        _require(records)
        if len(records) == 2:
            _require(abs(records[0].generation - records[1].generation) == 1)
        return max(records, key=lambda record: record.generation)

    def _discard(self, name):
        try:
            _owned(os.stat(name, dir_fd=self._fd, follow_symlinks=False))
            os.unlink(name, dir_fd=self._fd)
        except FileNotFoundError:
            pass

    def _cleanup(self):
        keep = {self._record.previous}
        if self._record.phase == "reboot" and self._record.forward:
            keep.add(self._record.source)
        leftovers = [".verify", ".writing", STAGED]
        leftovers.extend(_backup(v) for v in BUILDS if v not in keep)
        for name in leftovers:
            self._discard(name)
        _sync(self._fd)

    def _check(self):
        self._check_root()
        r = self._record
        _require(r and self._latest() == r and self._read(LIVE) == banner(r.current))
        if r.previous:
            _require(self._read(_backup(r.previous)) == banner(r.previous))
        if r.phase == "reboot" and r.forward:
            _require(self._read(_backup(r.source)) == banner(r.source))

    def _recover(self):
        """Reconcile the only ambiguous cut, between rename and recording reboot."""
        self._blocked = True
        try:
            self._check_root()
            r = self._record = self._latest()
            if r.phase in ("preparing", "intent"):
                actual = self._read(LIVE)
                _require(actual == banner(r.source)
                         or (r.phase == "intent" and actual == banner(r.target)))
                # Discard only an incomplete journal write before publishing recovery.
                self._discard(".writing")
                if actual == banner(r.target):
                    _sync(self._fd)
                    self._save(replace(r, phase="reboot"))
                else:
                    self._save(replace(r, phase="failed", target="", plan=""),
                               f"interrupted {r.source} -> {r.target}")
            self._check()
            self._cleanup()
            self._blocked = False
        except FAILURES:
            # Unknown bytes, untrusted journal or failed cleanup. Preserve evidence.
            return

    @property
    def version(self):
        return "unknown" if self._blocked else self._record.current

    @property
    def status(self):
        return "recovery" if self._blocked else self._record.phase

    def history(self):
        events = list(self._record.events) if self._record else []
        if self._blocked:
            events.append("recovery required")
        elif self.status == "reboot":
            events.append(f"files verified - restart pending {self.version}")
        return events[-MAX_EVENTS:]

    @property
    def can_rollback(self):
        return (self.status in ("complete", "failed") and bool(self._record.previous)
                and self.healthy())

    def healthy(self):
        if self._blocked:
            return False
        try:
            self._check()
            return True
        except FAILURES:
            self._blocked = True
            return False

    def _ready(self):
        _require(self.status in ("idle", "complete", "failed"), "Update unavailable")
        try:
            self._check()
        except FAILURES:
            self._blocked = True
            raise UpdateError("Recovery required") from None

    def sample(self):
        self._ready()
        return package.sample(self.version)

    def _inspect(self, path):
        self._ready()
        self._space()
        fingerprint, data = package.inspect(self._fd, path, self.version)
        target = package.next_build(self.version)
        return Plan(self.version, target, self._record.generation, fingerprint), data

    def verify(self, path: Path | int):
        self._plan = None
        try:
            self._plan, _ = self._inspect(path)
            return self._plan
        except IO_FAILURES:
            raise UpdateError("Cannot verify package") from None

    def install(self, path: Path | int, plan, guard):
        approved, self._plan = self._plan, None
        _require(approved is not None and approved is plan, "Review the package again")
        try:
            current, data = self._inspect(path)
            _require(current == approved, "Package or installation changed")
            self._switch(current.target, data, current.package_hash, guard)
        except IO_FAILURES:
            raise UpdateError("Installation failed") from None

    def rollback(self, guard):
        self._plan = None
        _require(self.can_rollback, "No verified rollback available")
        target = self._record.previous
        try:
            data = self._read(_backup(target))
            self._switch(target, data, digest(data), guard)
        except IO_FAILURES:
            raise UpdateError("Rollback failed") from None

    def _switch(self, target, data, fingerprint, guard):
        self._ready()
        r = self._record
        preparing = replace(r, phase="preparing", target=target, plan=fingerprint)
        _require(data == banner(target))
        self._space()
        _guard(guard)
        try:
            self._save(preparing)
            if preparing.forward:
                self._put(_backup(r.source), self._read(LIVE))
            self._put(STAGED, data)
            self._save(replace(self._record, phase="intent"))
            self._space()
            # Enter the short critical section only on fresh consent. The
            # callback may block, so reread all local inputs after it returns.
            _guard(guard)
            self._check()
            _require(self._read(STAGED) == data, "Staged resource changed")
            if preparing.forward:
                _require(self._read(_backup(r.source)) == banner(r.source))
            self._move(STAGED, LIVE, data)
            self._save(replace(self._record, phase="reboot"))
            self._check()
        except FAILURES:
            self._recover()
            raise

    def boot(self):
        """Explicit simulated restart. Reopen and load the resource, no phone needed."""
        _require(self.status == "reboot", "No restart pending")
        try:
            self._check()
            r = self._record
            old = r.source if r.forward else ""
            finished = replace(r, source=r.target, previous=old, phase="complete",
                               target="", plan="")
            action = "installed" if r.forward else "rolled back"
            self._save(finished, f"{action} {r.source} -> {r.target}")
            # Retire the older journal's references before pruning old backups.
            self._save(self._record)
            self._cleanup()
            self._check()
        except FAILURES:
            self._blocked = True
            raise UpdateError("Boot verification or cleanup failed") from None
