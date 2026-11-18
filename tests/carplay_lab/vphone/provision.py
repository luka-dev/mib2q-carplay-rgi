"""Create or reuse the pinned Launchpad guest, preserving its identity across clean checkouts."""
import fcntl
import json
from pathlib import Path

from . import lab


def check_profile(machine, settings):
    expected = {
        "name": settings["machine"], "libraryRoot": str(lab.LIBRARY), "bundle": settings["bundle"],
        "ios": f"{settings['ios']} ({settings['ios_build']})",
        "cloudOS": f"{settings['cloudos']} ({settings['cloudos_build']})",
        "cpuCount": settings["cpu"], "memoryMB": settings["memory_mb"], "network": settings["network"],
    }
    for key, value in expected.items():
        if machine.get(key) != value:
            raise ValueError(f"Existing guest differs from the pinned profile at {key}")
    if not machine.get("udid"):
        raise ValueError("Launchpad did not report a guest identity")


def ensure():
    settings = lab.profile()
    directory = lab.LIBRARY.parent / "carplay-lab"
    directory.mkdir(parents=True, exist_ok=True, mode=0o700)
    with (directory / "provision.lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        report = lab.doctor(settings)
        if not report["ready"]:
            raise RuntimeError(", ".join(report["blockers"]))
        # Re-read the authoritative inventory. Launchpad's startup status may
        # briefly report zero guests while the on-disk library is being indexed.
        machine = lab.owned_machine(settings, lab.client("vm", "list"))
        durable = directory / (settings["machine"] + ".json")
        legacy = lab.OUT / "machine.json"
        receipts = [json.loads(p.read_text()) for p in (durable, legacy) if p.is_file()]
        if machine is None:
            if receipts:
                raise ValueError("The recorded guest is missing from the Launchpad library")
            machine = lab.create(settings)
        check_profile(machine, settings)
        for record in receipts:
            if any(record.get(k) != machine[k] for k in ("udid", "name", "libraryRoot", "bundle")):
                raise ValueError("Stored guest identity differs from Launchpad")
        if machine["state"] == "stopped":
            lab.client("vm", "start", *lab.machine_arguments(settings), "--wait", "--timeout", "300",
                       "--headless", timeout=None)
        elif machine["state"] != "running":
            raise RuntimeError(f"Launchpad guest is {machine['state']}")
        running = lab.owned_machine(settings, lab.client("vm", "list"))
        if not running or running["state"] != "running" or running["udid"] != machine["udid"]:
            raise RuntimeError("Guest identity or running state changed during startup")
        response = lab.client("guest", "rpc", settings["machine"], "device.info", "{}",
                              "--root", str(lab.LIBRARY), timeout=60)
        if response.get("result", {}).get("ios_version") != settings["ios"]:
            raise RuntimeError("Live guest did not confirm the expected iOS version")
        temp = durable.with_suffix(".tmp")
        temp.write_text(json.dumps({k: running[k] for k in ("udid", "name", "libraryRoot", "bundle")}))
        temp.replace(durable)
        lab.save("machine.json", running)
        return {"machine": running["name"], "state": running["state"], "ios": running["ios"]}


if __name__ == "__main__":
    print(json.dumps(ensure(), indent=2))
