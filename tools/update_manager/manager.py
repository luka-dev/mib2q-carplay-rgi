"""Manual commands shared by the browser bench and the optional J9 menu."""
from contextlib import contextmanager
import hashlib
import hmac
import os
from pathlib import Path
import secrets
import threading
import time

from engine import Engine, UpdateError
from executor import execute
from media import LIMIT, Refused, Volume, available

SESSION_SECONDS = 300
VOLUMES = ("internal", "sd1", "sd2")
ERRORS = (UpdateError, Refused, OSError)


def public(exc):
    return "Storage unavailable" if isinstance(exc, OSError) else str(exc)


class BenchVehicle:
    """Synthetic observations only. There is deliberately no QNX write backend."""

    def __init__(self):
        self.safe = self.online = self.ack = self.fresh = True
        self.usb = self.pending = self.owner = self.inhibit = False
        self.epoch = 1

    def eligible(self):
        return self.safe and self.fresh and not (self.usb or self.pending or self.owner)

    @contextmanager
    def pause(self):
        if self.inhibit or not self.eligible():
            raise Refused("Check parking, power and receiver state")
        epoch = self.epoch
        was_online = self.online
        self.inhibit = True
        try:
            if not self.ack:
                raise Refused("Receiver did not confirm shutdown")
            self.online = False

            def guard():
                return (self.inhibit and self.ack and self.epoch == epoch
                        and not self.online and self.eligible())

            yield guard
        except BaseException:
            self.online = was_online
            raise
        finally:
            self.inhibit = False


class Session:
    def __init__(self, readonly):
        self.readonly = readonly
        self.secret = secrets.token_urlsafe(24)
        self.code = f"{secrets.randbelow(1000000):06d}"
        self.token = None
        self.attempts = 0
        self.url = ""
        self.listener = None


class Manager:
    def __init__(self, root: Path, listen, clock=time.monotonic, *, initialize=True):
        self.lock = threading.RLock()
        self.finished = threading.Condition(self.lock)
        self.job = self.abort = None
        self.switching = False
        self.operation = secrets.token_hex(16)
        self.listen = listen
        self.clock = clock
        self.last_tick = (clock(), time.time())
        self.vehicle = BenchVehicle()
        self.root = root
        self.engine = Engine(root / "state", initialize=initialize)
        if self.engine.status != "idle":
            self.vehicle.online = False
        self.paths = {name: root / name for name in VOLUMES}
        for path in self.paths.values():
            path.mkdir(mode=0o700, exist_ok=True)
        self.session = self.volume = self.plan = None
        self.plan_epoch = None
        self.storage = self.source = ""
        self.items = []
        self.progress = self.filesize = 0
        self.deadline = None
        self.cleanup = True
        self._phase(self.engine.status)

    def seed_cards(self):
        """Populate newly allocated lab cards, never overwrite a user file."""
        data = self.engine.sample()
        for slot in ("sd1", "sd2"):
            with (self.paths[slot] / "install_sample.zip").open("xb") as f:
                f.write(data)

    def _phase(self, phase, message="", *, rotate=True, phone_event=False):
        self.phase, self.message = phase, message
        if rotate:
            # Back on the MMI may race an unsolicited phone event before the
            # next local STATE poll. Preserve only cancellation of that visit.
            self.cancel_nonce = self.nonce if phone_event else None
            self.nonce = secrets.token_hex(16)

    def _disconnect(self):
        session, self.session = self.session, None
        if session and session.listener:
            session.listener.close()

    def _reset(self, phase=None, message=""):
        self.operation = secrets.token_hex(16)
        self._disconnect()
        if self.volume:
            self.cleanup &= self.volume.close()
        self.volume = self.plan = self.deadline = None
        self.storage = self.source = ""
        self.items = []
        self.progress = self.filesize = 0
        self.plan_epoch = None
        if self.engine.status in ("reboot", "recovery"):
            phase = self.engine.status
        self._phase(phase or self.engine.status, message)

    def close(self):
        with self.lock:
            if self.job and not self.switching:
                self.abort = "Bench closing"
            self.finished.wait_for(lambda: self.job is None)
            self._reset()

    def tick(self):
        with self.lock:
            now, wall = self.clock(), time.time()
            missed = now - self.last_tick[0] > 10 or abs(wall - self.last_tick[1]) > 10
            self.last_tick = now, wall
            if self.job:
                if not self.switching and (missed or self.deadline is not None and now >= self.deadline):
                    self.abort = "Session interrupted"
                return
            if self.deadline is not None and now >= self.deadline:
                self._reset("failed", "Session expired")
            elif missed and (self.deadline is not None or self.phase == "history"):
                self.vehicle.epoch += 1
                self._reset("failed", "Observations interrupted. Start again")
            elif self.phase == "verified" and self.plan_epoch != self.vehicle.epoch:
                self._reset("failed", "Receiver restarted. Review the package again")
            elif self.volume:
                try:
                    if not self.volume.current():
                        raise Refused("Card changed")
                    if self.volume.stamp:
                        self.volume.check()
                except ERRORS as exc:
                    self._reset("failed", public(exc))

    def _space(self, path):
        try:
            volume = Volume(path)
            try:
                return available(volume.fd)
            finally:
                volume.close()
        except OSError:
            return 0

    def state(self):
        with self.lock:
            self.tick()
            if not self.job and self.phase in ("failed", "history", "complete", "reboot"):
                if not self.engine.healthy():
                    self.vehicle.online = False
                    if self.phase != "history":
                        self._reset("recovery", "Recovery required")
            s = self.session
            history = self.engine.history() if self.phase in (
                "history", "recovery", "complete", "failed", "reboot") else []
            return dict(phase=self.phase, message=self.message, version=self.engine.version,
                        mmi="LAB / virtual MMX", simulation=True, nonce=self.nonce,
                        recovery=self.engine.status == "recovery", operation=self.operation,
                        abortable=self.job is not None and not self.switching and self.abort is None,
                        url=s.url if s and not s.token else "", code=s.code if s else "",
                        readonly=bool(s and s.readonly), items=self.items, history=history,
                        progress=self.progress, target=self.plan.target if self.plan else "",
                        source=self.source, storage=self.storage, filesize=self.filesize,
                        rollback=not self.job and self.engine.can_rollback, safe=self.vehicle.eligible(),
                        carplay=self.vehicle.online, cleanup=self.cleanup and self.engine.status != "recovery",
                        space={key: self._space(path) for key, path in self.paths.items()})

    def _open(self, storage=None):
        self._reset()
        if storage:
            self.storage = storage
            self.source = "Wi-Fi"
            self.volume = Volume(self.paths[storage])
        self.deadline = self.clock() + SESSION_SECONDS
        s = self.session = Session(not storage)
        try:
            s.listener = self.listen(self, s)
        except OSError as exc:
            raise Refused("Phone listener unavailable") from exc
        s.url = s.listener.origin + "/#" + s.secret
        self._phase("pairing")

    def _reconcile(self):
        try:
            self.engine = Engine(self.root / "state", initialize=False)
        except ERRORS:
            self.engine.invalidate()
        if self.engine.status in ("reboot", "recovery"):
            self.vehicle.online = False

    def _commit(self, action):
        # The menu and safety events must remain usable while the child stages
        # and verifies its private copy. Only a granted final gate is irreversible.
        error = None
        try:
            with self.vehicle.pause() as guard:
                def current():
                    with self.lock:
                        self.tick()
                        if (self.abort or not guard()
                                or self.plan_epoch is not None and self.vehicle.epoch != self.plan_epoch):
                            return False
                        if self.volume:
                            try:
                                self.volume.check()
                            except ERRORS as exc:
                                self.abort = public(exc)
                                return False
                        if self.progress == 0:
                            self.progress = 40
                        elif self.progress == 40:
                            self.switching = True
                            self.progress = 80
                        else:
                            return False
                        return True

                if action == "INSTALL":
                    with self.volume.snapshot(self.root) as package:
                        execute(self.root, action, current, version=self.engine.version,
                                fd=package, plan=self.plan)
                else:
                    execute(self.root, action, current, version=self.engine.version)
        except ERRORS as exc:
            error = public(exc)
        finally:
            with self.lock:
                try:
                    # Reconcile even if the worker died after rename.
                    self._reconcile()
                    error = self.abort or error
                    self._reset("failed" if error else None, error or "")
                finally:
                    self.switching = False
                    self.job = None
                    self.finished.notify_all()

    def _begin(self, action, background):
        self.progress = 0
        self.abort = None
        self._phase("installing", rotate=False)
        self.job = threading.Thread(target=self._commit, args=(action,), daemon=False)
        try:
            self.job.start()
        except RuntimeError as exc:
            self.job = None
            self._reset("failed", "Cannot start executor")
            raise Refused(self.message) from exc
        if not background:
            self.finished.wait_for(lambda: self.job is None)
            if self.phase != "reboot" or self.message:
                raise Refused(self.message or "Installation stopped")
        return self.state()

    def command(self, action, nonce, *, background=False):
        with self.lock:
            self.tick()
            if nonce != self.nonce and not (action == "CANCEL" and nonce and nonce == self.cancel_nonce):
                raise Refused("Screen changed. Review the current status")
            if self.job:
                if not self.switching and action in ("CANCEL", "SAFE 0"):
                    if action == "SAFE 0":
                        self.vehicle.safe = False
                        self.vehicle.epoch += 1
                    self.abort = "Cancelled" if action == "CANCEL" else "Conditions changed"
                    return self.state()
                raise Refused("Switch in progress")
            if action == "CARPLAY 1" and self.engine.status in ("reboot", "recovery"):
                raise Refused("Waiting for a confirmed restart")
            if ((action == "INSTALL" and self.phase == "verified") or
                    (action == "ROLLBACK" and self.phase == "history" and self.engine.can_rollback)):
                return self._begin(action, background)
            try:
                self._command(action)
            except ERRORS as exc:
                self._reset("failed", public(exc))
                raise Refused(public(exc)) from exc
            return self.state()

    def _command(self, action):
        phase = self.phase
        home = phase in ("idle", "history", "complete", "failed", "recovery")
        mutable = home and self.engine.status not in ("reboot", "recovery")
        if action == "CANCEL" and phase not in ("installing", "reboot"):
            self._reset("idle")
        elif action in ("SAFE 1", "SAFE 0", "CARPLAY 1", "CARPLAY 0"):
            if action.startswith("SAFE"):
                self.vehicle.safe = action.endswith("1")
                self.vehicle.epoch += 1
            else:
                self.vehicle.online = action.endswith("1")
            if phase == "verified":
                self._reset("failed", "Conditions changed. Select the package again")
            else:
                self._phase(phase, self.message)
        elif home and action == "HISTORY":
            self._reset()
            self._phase("history")
        elif home and action == "RESULT":
            self._open()
        elif mutable and action in ("OPEN internal", "OPEN sd1", "OPEN sd2"):
            self._open(action.split()[1])
        elif (mutable or phase == "browse") and action in ("SD 1", "SD 2"):
            self._reset()
            self.storage = "sd" + action[-1]
            self.volume = Volume(self.paths[self.storage])
            self.items = self.volume.scan()
            self.deadline = self.clock() + SESSION_SECONDS
            self._phase("browse")
        elif phase == "browse" and action.startswith("SELECT "):
            self.volume.select(action[7:])
            self.source = self.storage.upper() + " / " + self.volume.name
            self.filesize = self.volume.stamp[2]
            self.items = []
            self._phase("selected")
        elif phase == "approve" and action == "PAIR":
            self._phase("ready")
        elif phase == "selected" and action == "CHECK":
            with self.volume.snapshot(self.root) as package:
                self.plan_epoch = self.vehicle.epoch
                self.plan = self.engine.verify(package)
                self.volume.check()
                self._phase("verified")
        elif phase == "reboot" and action == "BOOT":
            try:
                execute(self.root, "BOOT", lambda: False, version=self.engine.version)
            finally:
                self._reconcile()
            self._reset()
        else:
            raise Refused("Action unavailable in this state")

    def _require(self, session, token):
        self.tick()
        if (self.session is not session or not session.token or not token.isascii()
                or not hmac.compare_digest(token, session.token)):
            raise Refused("Invalid session")

    def pair(self, session, code):
        with self.lock:
            self.tick()
            if self.session is not session or session.token:
                raise Refused("Session unavailable")
            if not code.isascii() or not (hmac.compare_digest(code, session.code)
                                         or hmac.compare_digest(code, session.secret)):
                session.attempts += 1
                if session.attempts >= 5:
                    self._reset("failed", "Too many pairing attempts")
                raise Refused("Invalid code")
            session.token = secrets.token_urlsafe(32)
            self._phase("approve", phone_event=True)
            return dict(token=session.token, code=session.code)

    def phone(self, session, token, action):
        with self.lock:
            self._require(session, token)
            if action == "cancel":
                self._reset("idle")
                return {}
            sample = (self.phase == "ready" and not session.readonly
                      and self.engine.version in ("demo-1", "demo-2"))
            if action == "sample":
                if not sample:
                    raise Refused("Sample unavailable")
                return self.engine.sample()
            history = self.engine.history() if session.readonly and self.phase == "ready" else []
            return dict(phase=self.phase, code=session.code, progress=self.progress,
                        version=self.engine.version, readonly=session.readonly, sample=sample,
                        limit=LIMIT, history=history, cleanup=self.cleanup)

    def upload(self, session, token, size, read):
        with self.lock:
            self._require(session, token)
            if session.readonly or self.phase != "ready" or not 0 < size <= LIMIT:
                raise Refused("Transfer unavailable")
            volume = self.volume
            self._phase("receiving", rotate=False)
            self.filesize = size
        try:
            with self.lock:
                self._require(session, token)
                target = volume.create(size)
            with target:
                digest = hashlib.sha256()
                count = 0
                while count < size:
                    try:
                        chunk = read(min(65536, size - count))
                    except TimeoutError as exc:
                        raise Refused("Transfer timed out") from exc
                    except ConnectionError as exc:
                        raise Refused("Incomplete transfer") from exc
                    if not chunk:
                        raise Refused("Incomplete transfer")
                    with self.lock:
                        self._require(session, token)
                        target.write(chunk)
                        digest.update(chunk)
                        count += len(chunk)
                        self.progress = 100 * count // size
                target.flush()
                os.fsync(target.fileno())
            with self.lock:
                self._require(session, token)
                volume.finish(size, digest.digest())
                self._disconnect()
                self.deadline = self.clock() + SESSION_SECONDS
                self._phase("selected", phone_event=True)
                return {"received": True}
        except ERRORS as exc:
            with self.lock:
                if session is self.session:
                    self._reset("failed", public(exc))
            raise Refused(public(exc)) from exc
