"""Run the manual update bench. Python 3.11+, OpenSSL 3, optional macOS Swift."""
import argparse
from contextlib import contextmanager, ExitStack
import fcntl
import ipaddress
import os
from pathlib import Path
import stat
import tempfile
import time

from manager import Manager
from transport import Listener, phone_listener


def phone_address(value):
    ip = ipaddress.IPv4Address(value)
    if value == "127.0.0.1" or any(ip in ipaddress.ip_network(net) for net in
                                   ("10.0.0.0/8", "192.168.0.0/16", "172.16.0.0/12")):
        return value
    raise argparse.ArgumentTypeError("Use a single private IPv4 address on the Mac")


@contextmanager
def laboratory(stack, directory):
    if directory is None:
        root = Path(stack.enter_context(tempfile.TemporaryDirectory(prefix="update-lab-")))
        new = True
    else:
        root = directory.absolute()
        new = not root.exists()
        if new:
            root.mkdir(mode=0o700)
    info = root.lstat()
    if not stat.S_ISDIR(info.st_mode) or info.st_uid != os.getuid() or info.st_mode & 0o077:
        raise SystemExit("A private bench directory is required")
    marker = root / ".manual-update-lab"
    if new:
        marker.write_bytes(b"version 1\n")
    if marker.is_symlink() or not marker.is_file() or marker.read_bytes() != b"version 1\n":
        raise SystemExit("Choose a new directory or an existing update lab")
    with marker.open("rb") as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            raise SystemExit("Another bench is using this directory")
        yield root, new


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, default=8765, help="MMI on 127.0.0.1")
    parser.add_argument("--phone-bind", type=phone_address, default="127.0.0.1",
                        help="optional Mac Wi-Fi IPv4, for inert data on an isolated LAN only")
    parser.add_argument("--lab", type=Path, help="keep a private lab across runs (new directory)")
    parser.add_argument("--java", action="store_true", help="enable the loopback J9 test endpoint")
    args = parser.parse_args()
    with ExitStack() as stack:
        root, new = stack.enter_context(laboratory(stack, args.lab))
        manager = Manager(root, phone_listener(args.phone_bind), initialize=new)
        stack.callback(manager.close)
        if new:
            manager.seed_cards()
        if args.java:
            stack.callback(Listener(("127.0.0.1", 19872), manager, java=True).close)
        control = Listener(("127.0.0.1", args.port), manager)
        stack.callback(control.close)
        print(f"Manual mod update lab   {control.origin}/", flush=True)
        print(f"Lab SD slots           {root}/sd1  {root}/sd2", flush=True)
        print("Only synthetic resources can be installed. Ctrl+C to exit.", flush=True)
        try:
            while True:
                time.sleep(0.25)
                manager.tick()
        except KeyboardInterrupt:
            pass


if __name__ == "__main__":
    main()
