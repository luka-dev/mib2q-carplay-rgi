#!/usr/bin/env python3
"""Host unit tests for wireless_autoconf.c."""
from __future__ import annotations

import hashlib
import os
from pathlib import Path
import sqlite3
import stat
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
SRC = ROOT / "wireless/integration/wireless_autoconf.c"
PARTITION = 0x01B800E1


def pack_type2(text: str) -> bytes:
    raw = text.encode("utf-8")
    return b"\x00" + len(raw).to_bytes(2, "big") + raw


def pack_type5(strings: list[str]) -> bytes:
    out = bytearray()
    for s in strings:
        raw = s.encode("utf-8")
        out += (8).to_bytes(4, "big") + len(raw).to_bytes(4, "big") + raw
    out += (0).to_bytes(4, "big")
    return bytes(out)


def make_db(path: Path, password: str, ip: str, bt_mac: str) -> None:
    if path.exists():
        path.unlink()
    with sqlite3.connect(path) as db:
        db.execute('CREATE TABLE "persistence-partitions" (id INTEGER PRIMARY KEY, name INTEGER)')
        db.execute('CREATE TABLE "persistence-data" (partition INTEGER, key INTEGER, type INTEGER, value BLOB)')
        db.execute('INSERT INTO "persistence-partitions" VALUES (44, ?)', (PARTITION,))
        db.execute('INSERT INTO "persistence-data" VALUES (44, 39, 2, ?)', (pack_type2(password),))
        db.execute('INSERT INTO "persistence-data" VALUES (44, 62, 2, ?)', (pack_type2(ip),))
        db.execute('INSERT INTO "persistence-data" VALUES (44, 60, 5, ?)',
                   (pack_type5(["Audi MMI 9137", bt_mac]),))


def make_uaputl_cfg(path: Path, ssid: str, password: str, channel: int, bad_psk: bool = False) -> None:
    psk = hashlib.pbkdf2_hmac("sha1", password.encode(), ssid.encode(), 4096, 32).hex()
    if bad_psk:
        psk = "0" * 64
    escaped = ssid.replace("\\", "\\\\").replace('"', '\\"')
    path.write_text(f'ap_config={{\n    SSID="{escaped}"\n    Channel={channel}\n    PSK={psk}\n}}\n')


def make_fake_uaputl(path: Path, body: str) -> None:
    path.write_text(f"#!/bin/sh\ncat <<'EOF'\n{body}\nEOF\n")
    path.chmod(0o755)


def read_sh_vars(env_file: Path, names: list[str]) -> dict[str, str]:
    script = f'. "{env_file}"\n' + "\n".join(f'printf "%s\\0" "${{{n}:-}}"' for n in names)
    out = subprocess.check_output(["/bin/sh", "-c", script])
    parts = out.split(b"\x00")[:-1]
    return {n: p.decode("utf-8") for n, p in zip(names, parts)}


def main() -> None:
    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)
        binary = tmp / "wireless_autoconf"
        subprocess.run([
            "gcc", "-std=c99", "-O2", "-Wall", "-Wextra", "-Werror",
            str(SRC), "-lsqlite3", "-o", str(binary),
        ], check=True)

        db = tmp / "persistence.sqlite"
        cfg = tmp / "uaputl.cfg"
        uaputl = tmp / "fake_uaputl"
        pending = tmp / "pending"
        out_env = tmp / "wireless_carplay.env"
        bt_path = tmp / "bt_addr"
        bt_path.write_text("D8:54:3A:01:02:03\n")
        env = dict(os.environ, MHI2Q_AUTOCONF_DEVICE_ID="2c:dc:ad:56:64:3e")

        # 1. Fresh generation with shell metacharacters in SSID and passphrase
        secret = "P@ss'w$rd \"1;2`3`"
        ssid = "Audi's $MMI 9137"
        make_db(db, secret, "10.173.189.1", "2c:dc:ad:56:64:3e")
        make_uaputl_cfg(cfg, ssid, secret, 11)
        make_fake_uaputl(
            uaputl,
            "Querying custom IE successful\n"
            "Index [0]\nManagement Subtype Mask = 0x100\nIE Buffer: len=4\n01 02 03 04\n"
            "Index [1]\nManagement Subtype Mask = 0x100\nIE Buffer: len=4\n05 06 07 08\n"
            "Index [2]\nManagement Subtype Mask = 0x00\nIE Buffer: len=0\n",
        )
        res = subprocess.run(
            [str(binary), "--output", str(out_env), "--db", str(db),
             "--uaputl-cfg", str(cfg), "--uaputl", str(uaputl), "--pending", str(pending), "--bt-address", str(bt_path)],
            env=env, capture_output=True, text=True, check=True,
        )
        assert secret not in res.stdout and secret not in res.stderr, "passphrase leaked to logs!"
        assert stat.S_IMODE(out_env.stat().st_mode) == 0o600
        got = read_sh_vars(out_env, [
            "MHI2Q_CP_SSID", "MHI2Q_CP_PASSPHRASE", "MHI2Q_CP_CHANNEL", "MHI2Q_CP_IP_ADDRESS",
            "MHI2Q_CP_BT_MAC", "MHI2Q_CP_DEVICE_ID", "MHI2Q_CP_IE_INDEX",
            "MHI2Q_CP_MODEL", "MHI2Q_CP_SERIAL", "MHI2Q_CP_HARDWARE",
            "MHI2Q_CP_AIRPLAY_PORT", "MHI2Q_CP_RECEIVER", "MHI2Q_CP_SOURCE_VERSION",
        ])
        assert got["MHI2Q_CP_SSID"] == ssid, got
        assert got["MHI2Q_CP_PASSPHRASE"] == secret, got
        assert got["MHI2Q_CP_CHANNEL"] == "11"
        assert got["MHI2Q_CP_IP_ADDRESS"] == "10.173.189.1"
        assert got["MHI2Q_CP_BT_MAC"] == "D8:54:3A:01:02:03"
        assert got["MHI2Q_CP_DEVICE_ID"] == "2C:DC:AD:56:64:3E"
        assert got["MHI2Q_CP_IE_INDEX"] == "2"
        assert got["MHI2Q_CP_SERIAL"] == "MHI2Q-D8543A010203"
        assert got["MHI2Q_CP_AIRPLAY_PORT"] == "5000"

        # 2. Existing Apple Device IE slot reuse (slot 1 has dd 18 00 a0 40 00)
        out_env.unlink()
        make_fake_uaputl(
            uaputl,
            "Querying custom IE successful\n"
            "Index [1]\nManagement Subtype Mask = 0x12a\nIE Buffer: len=26\n"
            "dd 18 00 a0 40 00 00 02 80 22 06 06 2c dc ad 56\n"
            "Index [2]\nManagement Subtype Mask = 0x00\nIE Buffer: len=0\n",
        )
        subprocess.run(
            [str(binary), "--output", str(out_env), "--db", str(db),
             "--uaputl-cfg", str(cfg), "--uaputl", str(uaputl), "--pending", str(pending), "--bt-address", str(bt_path)],
            env=env, capture_output=True, text=True, check=True,
        )
        assert read_sh_vars(out_env, ["MHI2Q_CP_IE_INDEX"])["MHI2Q_CP_IE_INDEX"] == "1"

        # Old generated identity fields must be replaced by live identities.
        out_env.write_text(
            "export MHI2Q_CP_BT_MAC='2C:DC:AD:56:64:3E'\n"
            "export MHI2Q_CP_DEVICE_ID='00:05:04:03:02:01'\n"
        )
        cmd = [str(binary), "--output", str(out_env), "--db", str(db),
               "--uaputl-cfg", str(cfg), "--uaputl", str(uaputl),
               "--pending", str(pending), "--bt-address", str(bt_path)]
        original = out_env.read_bytes()
        bt_path.unlink()
        assert subprocess.run(cmd, env=env, capture_output=True).returncode == 75
        for bad_address in ("D8:54:3A", "00:00:00:00:00:00\n", "FF:FF:FF:FF:FF:FF\n"):
            bt_path.write_text(bad_address)
            assert subprocess.run(cmd, env=env, capture_output=True).returncode == 75
            assert out_env.read_bytes() == original
        # Combo Wi-Fi/BT chips (Marvell SD8787) legitimately share the uap0 MAC as BD_ADDR.
        bt_path.write_text("2C:DC:AD:56:64:3E\n")
        subprocess.run(cmd, env=env, capture_output=True, check=True)
        assert read_sh_vars(out_env, ["MHI2Q_CP_BT_MAC", "MHI2Q_CP_DEVICE_ID"]) == {
            "MHI2Q_CP_BT_MAC": "2C:DC:AD:56:64:3E",
            "MHI2Q_CP_DEVICE_ID": "2C:DC:AD:56:64:3E",
        }
        bt_path.write_text("D8:54:3A:01:02:03\n")
        subprocess.run(cmd, env=env, capture_output=True, check=True)
        assert read_sh_vars(out_env, ["MHI2Q_CP_BT_MAC", "MHI2Q_CP_DEVICE_ID"]) == {
            "MHI2Q_CP_BT_MAC": "D8:54:3A:01:02:03",
            "MHI2Q_CP_DEVICE_ID": "2C:DC:AD:56:64:3E",
        }

        # 3. Refresh AP password while preserving user-pinned PAIR/MODEL/MONITOR
        out_env.write_text(
            "export MHI2Q_CP_MODEL='CustomMHI2Q'\n"
            "export MHI2Q_CP_PAIRING_ID='pin-123'\n"
            "export MHI2Q_CP_IE_MONITOR_SECONDS='0'\n"
            "export MHI2Q_CP_IE_INDEX='3'\n"
        )
        new_secret = "NewStrongPass2026"
        make_db(db, new_secret, "10.173.189.1", "2c:dc:ad:56:64:3e")
        make_uaputl_cfg(cfg, "Audi_MMI_NEW", new_secret, 6)
        subprocess.run(
            [str(binary), "--output", str(out_env), "--db", str(db),
             "--uaputl-cfg", str(cfg), "--uaputl", str(uaputl), "--pending", str(pending), "--bt-address", str(bt_path)],
            env=env, capture_output=True, text=True, check=True,
        )
        got = read_sh_vars(out_env, [
            "MHI2Q_CP_SSID", "MHI2Q_CP_PASSPHRASE", "MHI2Q_CP_CHANNEL",
            "MHI2Q_CP_MODEL", "MHI2Q_CP_PAIRING_ID", "MHI2Q_CP_IE_MONITOR_SECONDS", "MHI2Q_CP_IE_INDEX",
        ])
        assert got["MHI2Q_CP_SSID"] == "Audi_MMI_NEW"
        assert got["MHI2Q_CP_PASSPHRASE"] == new_secret
        assert got["MHI2Q_CP_CHANNEL"] == "6"
        assert got["MHI2Q_CP_MODEL"] == "CustomMHI2Q"
        assert got["MHI2Q_CP_PAIRING_ID"] == "pin-123"
        assert got["MHI2Q_CP_IE_MONITOR_SECONDS"] == "0"
        assert got["MHI2Q_CP_IE_INDEX"] == "3"

        # 4. PBKDF2 mismatch fails closed
        make_uaputl_cfg(cfg, "Audi_MMI_NEW", new_secret, 6, bad_psk=True)
        bad = subprocess.run(
            [str(binary), "--output", str(out_env), "--db", str(db),
             "--uaputl-cfg", str(cfg), "--uaputl", str(uaputl), "--pending", str(pending), "--bt-address", str(bt_path)],
            env=env, capture_output=True, text=True,
        )
        assert bad.returncode == 78

        # 5. Pending radio marker blocks uaputl query when IE index is not pinned
        out_env.unlink()
        make_uaputl_cfg(cfg, "Audi_MMI_NEW", new_secret, 6)
        pending.write_text("pending\n")
        pend = subprocess.run(
            [str(binary), "--output", str(out_env), "--db", str(db),
             "--uaputl-cfg", str(cfg), "--uaputl", str(uaputl), "--pending", str(pending), "--bt-address", str(bt_path)],
            env=env, capture_output=True, text=True,
        )
        assert pend.returncode == 75
        pending.unlink()

        # 6. MHI2Q_CP_MANUAL=1 preserves file untouched even with bad PSK
        out_env.write_text("export MHI2Q_CP_MANUAL=1\nexport MHI2Q_CP_SSID='ManualOnly'\n")
        make_uaputl_cfg(cfg, "Audi_MMI_NEW", new_secret, 6, bad_psk=True)
        subprocess.run(
            [str(binary), "--output", str(out_env), "--db", str(db),
             "--uaputl-cfg", str(cfg), "--uaputl", str(uaputl), "--pending", str(pending), "--bt-address", str(bt_path)],
            env=env, capture_output=True, text=True, check=True,
        )
        assert "ManualOnly" in out_env.read_text()

    print("wireless_autoconf host tests: PASS")


if __name__ == "__main__":
    main()
