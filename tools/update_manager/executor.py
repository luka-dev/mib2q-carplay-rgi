"""Short-lived local executor. The network endpoint never dispatches these messages."""
from dataclasses import asdict
import json
from pathlib import Path
import socket
import subprocess
import sys

from engine import Engine, UpdateError


def send(channel, obj):
    channel.sendall(json.dumps(obj).encode("ascii") + b"\n")


def receive(channel):
    # This channel is an alternating request/reply protocol. One message per turn.
    line = bytearray()
    while len(line) < 2048:
        part = channel.recv(2048 - len(line))
        if not part:
            break
        line.extend(part)
        if line.endswith(b"\n"):
            return json.loads(line)
    raise UpdateError("Executor connection lost")


def execute(root, action, guard, *, fd=None, plan=None, version=None):
    """Pass only an inherited anonymous descriptor and the exact approved plan."""
    parent, child = socket.socketpair()
    with parent, child:
        parent.settimeout(15)
        descriptors = (child.fileno(),) if fd is None else (child.fileno(), fd)
        worker = subprocess.Popen(
            [sys.executable, "-B", "-E", "-s", __file__, str(child.fileno()), str(root)],
            pass_fds=descriptors, stdin=subprocess.DEVNULL)
        child.close()
        try:
            send(parent, dict(action=action, fd=fd, plan=asdict(plan) if plan else None,
                              version=version))
            while True:
                result = receive(parent)
                if result != "guard":
                    break
                send(parent, guard() is True)
            if worker.wait(timeout=3) or result != "done":
                raise UpdateError(result.get("error", "Executor failed")
                                  if isinstance(result, dict) else "Executor failed")
        except (ValueError, OSError, subprocess.SubprocessError) as exc:
            raise UpdateError("Executor interrupted") from exc
        finally:
            if worker.poll() is None:
                worker.kill()
                worker.wait()


def run(channel, root):
    def guard():
        send(channel, "guard")
        return receive(channel) is True

    request = receive(channel)
    engine = Engine(root / "state", initialize=False)
    if engine.version != request["version"]:
        raise UpdateError("Installed build changed")
    if request["action"] == "INSTALL":
        fd = request["fd"]
        plan = engine.verify(fd)
        if asdict(plan) != request["plan"]:
            raise UpdateError("Package or plan changed")
        engine.install(fd, plan, guard)
    elif request["action"] == "ROLLBACK":
        engine.rollback(guard)
    elif request["action"] == "BOOT":
        engine.boot()
    else:
        raise UpdateError("Unknown operation")


if __name__ == "__main__":
    with socket.socket(fileno=int(sys.argv[1])) as channel:
        channel.settimeout(10)
        try:
            run(channel, Path(sys.argv[2]))
        except UpdateError as exc:
            send(channel, {"error": str(exc)})
        except OSError:
            send(channel, {"error": "Local storage unavailable"})
        else:
            send(channel, "done")
