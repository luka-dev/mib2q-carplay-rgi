#!/usr/bin/env python3
"""wireless_si_runtime.sh: saved DHCP leases go back before dnsmasq starts, and only then."""
import os
import subprocess
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SAVED = "120 02:00:5e:10:00:01 10.173.189.88 iPhone 01:02:00:5e:10:00:01\n"


def wait_for(check, seconds=4.0):
    end = time.time() + seconds
    while time.time() < end:
        if check():
            return True
        time.sleep(0.05)
    return False


def main():
    shell = os.environ.get("TEST_SH", "/bin/sh")
    with tempfile.TemporaryDirectory() as raw:
        def run(name, saved=SAVED, leases=None, pid=False, late=None, **extra):
            d = Path(raw) / name
            d.mkdir()
            if saved is not None:
                (d / "saved").write_text(saved)
            if leases is not None:
                (d / "leases").write_text(leases)
            if pid:
                (d / "pid").write_text("1\n")
            env = dict(
                os.environ, H=str(d), TMPDIR=str(d), CP_WIRELESS_LOG=str(d / "log"),
                CP_MDNS_LOCK=str(d / "lock"), CP_ENV_FILE=str(d / "absent.env"),
                CP_DHCP_LEASES=str(d / "leases"), CP_DHCP_SAVED=str(d / "saved"),
                CP_DHCP_PID_FILE=str(d / "pid"),
            )
            env.update(extra)
            # No cached Wi-Fi env, so the wrapper itself ends at once with 78.
            r = subprocess.run([shell, str(ROOT / "wireless/integration/wireless_si_runtime.sh")],
                               env=env, capture_output=True, text=True, timeout=5)
            assert r.returncode == 78, r
            if late:
                time.sleep(0.3)
                late(d)
            # The leases go back beside the wrapper: wait for its verdict, if it gives one.
            wait_for(lambda: "DHCP leases" in (d / "log").read_text(), 2.5 if late else 0.6)
            now = Path(env["CP_DHCP_LEASES"])
            return now.read_text() if now.exists() else None

        assert run("absent") == SAVED
        assert "DHCP leases put back" in (Path(raw) / "absent/log").read_text()
        assert run("empty", leases="") == SAVED
        assert run("live", leases="other\n") == "other\n", "live leases are never touched"
        assert run("running", pid=True) is None, "never once the server runs"
        assert run("first_drive", saved=None) is None
        assert run("off", CP_DHCP_FAST_REJOIN="0") is None
        # As in the car: /ramdisk appears after the wrapper has started.
        ram = str(Path(raw) / "late/ram/leases")
        assert run("late", late=lambda d: (d / "ram").mkdir(), CP_DHCP_LEASES=ram) == SAVED

        def server_first(d):
            (d / "pid").write_text("1\n")
            (d / "ram").mkdir()
        ram = str(Path(raw) / "too_late/ram/leases")
        assert run("too_late", late=server_first, CP_DHCP_LEASES=ram) is None
    print("DHCP fast rejoin tests: PASS")


if __name__ == "__main__":
    main()
