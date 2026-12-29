"""Run an ephemeral localhost server for the macOS WebKit acceptance test."""
from pathlib import Path
import subprocess
import sys
import tempfile

from manager import Manager
from transport import Listener, phone_listener


def main():
    with tempfile.TemporaryDirectory() as root:
        manager = Manager(Path(root), phone_listener("127.0.0.1"))
        manager.seed_cards()
        listener = Listener(("127.0.0.1", 0), manager)
        try:
            subprocess.run(["/usr/bin/swift", Path(__file__).with_suffix(".swift"),
                            str(listener.server_address[1]), *sys.argv[1:]], check=True, timeout=100)
        finally:
            listener.close()
            manager.close()


if __name__ == "__main__":
    main()
