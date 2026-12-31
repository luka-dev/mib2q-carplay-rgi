#!/usr/bin/env python3
"""Host unit tests for wireless_autoconf.c."""
from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import sqlite3
import stat
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
SRC = ROOT / "wireless/integration/wireless_autoconf.c"
PARTITION = 0x01B800E1
CONMAN_PARTITION = 0x3F57B91D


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


def make_db(
    path: Path,
    password: str | None,
    ip: str | None,
    bt_mac: str,
    conman_json: dict | None = None,
) -> None:
    if path.exists():
        path.unlink()
    with sqlite3.connect(path) as db:
        db.execute('CREATE TABLE "persistence-partitions" (id INTEGER PRIMARY KEY, name INTEGER)')
        db.execute('CREATE TABLE "persistence-data" (partition INTEGER, key INTEGER, type INTEGER, value BLOB)')
        db.execute('INSERT INTO "persistence-partitions" VALUES (44, ?)', (PARTITION,))
        if password is not None:
            db.execute('INSERT INTO "persistence-data" VALUES (44, 39, 2, ?)', (pack_type2(password),))
        if ip is not None:
            db.execute('INSERT INTO "persistence-data" VALUES (44, 62, 2, ?)', (pack_type2(ip),))
        db.execute('INSERT INTO "persistence-data" VALUES (44, 60, 5, ?)',
                   (pack_type5(["Audi MMI 9137", bt_mac]),))
        if conman_json is not None:
            db.execute('INSERT INTO "persistence-partitions" VALUES (59, ?)', (CONMAN_PARTITION,))
            text = json.dumps(conman_json, indent=2)
            db.execute('INSERT INTO "persistence-data" VALUES (59, 2, 2, ?)', (pack_type2(text),))


def make_uaputl_cfg(path: Path, ssid: str, password: str, channel: int | str, bad_psk: bool = False) -> None:
    psk = hashlib.pbkdf2_hmac("sha1", password.encode(), ssid.encode(), 4096, 32).hex()
    if bad_psk:
        psk = "0" * 64
    escaped = ssid.replace("\\", "\\\\").replace('"', '\\"')
    path.write_text(f'ap_config={{\n    SSID="{escaped}"\n    Channel={channel}\n    PSK={psk}\n}}\n')


def make_fake_uaputl(path: Path, body: str) -> None:
    path.write_text(f"#!/bin/sh\ncat <<'EOF'\n{body}\nEOF\n")
    path.chmod(0o755)


def read_sh_vars(env_files: Path | list[Path], names: list[str]) -> dict[str, str]:
    files = [env_files] if isinstance(env_files, Path) else env_files
    sources = "\n".join(f'. "{f}"' for f in files)
    script = f"{sources}\n" + "\n".join(f'printf "%s\\0" "${{{n}:-}}"' for n in names)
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
        env = dict(os.environ, CARPLAY_AUTOCONF_DEVICE_ID="2c:dc:ad:56:64:3e")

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
            "CP_SSID", "CP_PASSPHRASE", "CP_CHANNEL", "CP_IP_ADDRESS",
            "CP_BT_MAC", "CP_DEVICE_ID", "CP_IE_INDEX",
            "CP_MODEL", "CP_SERIAL", "CP_HARDWARE",
            "CP_AIRPLAY_PORT", "CP_RECEIVER", "CP_SOURCE_VERSION",
            "CP_PAIRING_DIR", "CP_IE_MONITOR_SECONDS", "OWNER_FILE",
            "CP_SI_CONTROL", "CARPLAY_REQUIRE_BRIDGE_QUIESCE",
            "IAP2_VEHICLE_STATUS", "IAP2_VEHICLE_SPEED",
        ])
        assert got["CP_SSID"] == ssid, got
        assert got["CP_PASSPHRASE"] == secret, got
        assert got["CP_CHANNEL"] == "11"
        assert got["CP_IP_ADDRESS"] == "10.173.189.1"
        assert got["CP_BT_MAC"] == "D8:54:3A:01:02:03"
        assert got["CP_DEVICE_ID"] == "2C:DC:AD:56:64:3E"
        assert got["CP_IE_INDEX"] == "2"
        assert got["CP_SERIAL"] == "MHI2Q-D8543A010203"
        # Static runtime defaults belong in carplay.env, not per-unit wireless_carplay.env.
        for static_var in (
            "CP_AIRPLAY_PORT", "CP_RECEIVER", "CP_SOURCE_VERSION",
            "CP_PAIRING_DIR", "CP_IE_MONITOR_SECONDS", "OWNER_FILE",
            "CP_SI_CONTROL", "CARPLAY_REQUIRE_BRIDGE_QUIESCE",
            "IAP2_VEHICLE_STATUS", "IAP2_VEHICLE_SPEED",
        ):
            assert got[static_var] == "", (static_var, got[static_var])
        combined = read_sh_vars(
            [ROOT / "deploy/smartphone_integrator/carplay.env", out_env],
            [
                "CP_SSID", "CP_AIRPLAY_PORT", "CP_RECEIVER", "CP_SOURCE_VERSION",
                "CP_PAIRING_DIR", "CP_IE_MONITOR_SECONDS", "CP_SI_CONTROL",
                "CARPLAY_REQUIRE_BRIDGE_QUIESCE", "IAP2_VEHICLE_STATUS", "IAP2_VEHICLE_SPEED",
            ],
        )
        assert combined["CP_SSID"] == ssid
        assert combined["CP_AIRPLAY_PORT"] == "5000"
        assert combined["CP_RECEIVER"] == "stock210"
        assert combined["CP_SOURCE_VERSION"] == "210.81"
        assert combined["CP_PAIRING_DIR"] == "/mnt/persist/carplay/pairing"
        assert combined["CP_IE_MONITOR_SECONDS"] == "0"
        assert combined["CP_SI_CONTROL"] == "/tmp/carplay_si_control.sock"
        assert combined["CARPLAY_REQUIRE_BRIDGE_QUIESCE"] == "1"
        assert combined["IAP2_VEHICLE_STATUS"] == "on"
        assert combined["IAP2_VEHICLE_SPEED"] == "on"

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
        assert read_sh_vars(out_env, ["CP_IE_INDEX"])["CP_IE_INDEX"] == "1"

        # Old generated identity fields must be replaced by live identities.
        out_env.write_text(
            "export CP_BT_MAC='2C:DC:AD:56:64:3E'\n"
            "export CP_DEVICE_ID='00:05:04:03:02:01'\n"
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
        assert read_sh_vars(out_env, ["CP_BT_MAC", "CP_DEVICE_ID"]) == {
            "CP_BT_MAC": "2C:DC:AD:56:64:3E",
            "CP_DEVICE_ID": "2C:DC:AD:56:64:3E",
        }
        bt_path.write_text("D8:54:3A:01:02:03\n")
        subprocess.run(cmd, env=env, capture_output=True, check=True)
        assert read_sh_vars(out_env, ["CP_BT_MAC", "CP_DEVICE_ID"]) == {
            "CP_BT_MAC": "D8:54:3A:01:02:03",
            "CP_DEVICE_ID": "2C:DC:AD:56:64:3E",
        }

        # MHI2_TW_AU276_P0901 writes Channel=11,4. Only the first field is the channel.
        for value, expected in (
            ("11,4", "11"), ("6,2", "6"), (6, "6"), ("11,", "11"),
            ("1,2", "1"), ("13,4", "13"),
        ):
            make_uaputl_cfg(cfg, ssid, secret, value)
            original_cfg = cfg.read_bytes()
            res = subprocess.run(cmd, env=env, capture_output=True, text=True)
            assert res.returncode == 0, (value, res.returncode, res.stderr)
            assert read_sh_vars(out_env, ["CP_CHANNEL"])["CP_CHANNEL"] == expected, value
            assert cfg.read_bytes() == original_cfg, value

        original = out_env.read_bytes()
        for value in ("0,4", "14,4", ",4", "6x"):
            make_uaputl_cfg(cfg, ssid, secret, value)
            res = subprocess.run(cmd, env=env, capture_output=True, text=True)
            assert res.returncode == 75, (value, res.returncode, res.stderr)
            assert out_env.read_bytes() == original, value

        # 3. Refresh AP password while preserving user-pinned PAIR/MODEL/MONITOR/VEHICLE_DISPLAY_NAME
        out_env.write_text(
            "export CP_MODEL='CustomMHI2Q'\n"
            "export CP_PAIRING_ID='pin-123'\n"
            "export CP_IE_MONITOR_SECONDS='15'\n"
            "export CP_IE_INDEX='3'\n"
            "export CP_VEHICLE_DISPLAY_NAME='Audi RS5'\n"
            "export IAP2_MAPS_DISPLAY_NAME='Audi RS5 Nav'\n"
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
            "CP_SSID", "CP_PASSPHRASE", "CP_CHANNEL",
            "CP_MODEL", "CP_PAIRING_ID", "CP_IE_MONITOR_SECONDS", "CP_IE_INDEX",
            "CP_VEHICLE_DISPLAY_NAME", "IAP2_MAPS_DISPLAY_NAME",
        ])
        assert got["CP_SSID"] == "Audi_MMI_NEW"
        assert got["CP_PASSPHRASE"] == new_secret
        assert got["CP_CHANNEL"] == "6"
        assert got["CP_MODEL"] == "CustomMHI2Q"
        assert got["CP_PAIRING_ID"] == "pin-123"
        assert got["CP_IE_MONITOR_SECONDS"] == "15"
        assert got["CP_IE_INDEX"] == "3"
        assert got["CP_VEHICLE_DISPLAY_NAME"] == "Audi RS5"
        assert got["IAP2_MAPS_DISPLAY_NAME"] == "Audi RS5 Nav"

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

        # 6. CP_MANUAL=1 preserves file untouched even with bad PSK
        out_env.write_text("export CP_MANUAL=1\nexport CP_SSID='ManualOnly'\n")
        make_uaputl_cfg(cfg, "Audi_MMI_NEW", new_secret, 6, bad_psk=True)
        subprocess.run(
            [str(binary), "--output", str(out_env), "--db", str(db),
             "--uaputl-cfg", str(cfg), "--uaputl", str(uaputl), "--pending", str(pending), "--bt-address", str(bt_path)],
            env=env, capture_output=True, text=True, check=True,
        )
        assert "ManualOnly" in out_env.read_text()

        # 7. Stale 0x01B800E1 key=39 vs authoritative 0x3F57B91D key=2 JSON (with JSON escapes + newlines)
        out_env.unlink()
        conman_secret = 'RealConMan"Pass\\1'
        make_db(
            db,
            "OldStaleKey39Pass",
            "10.173.189.1",
            "2c:dc:ad:56:64:3e",
            conman_json={
                "Role": 1,
                "WLANAP": {
                    "Active": True,
                    "Channel": 11,
                    "CryptoModel": 7,
                    "Identifier": 1,
                    "Key0": conman_secret,
                    "KeyNumber": 0,
                    "SSID": "Audi_MMI_Q7",
                },
                "WLANActive": True,
                "WLANClient": [],
            },
        )
        make_uaputl_cfg(cfg, "Audi_MMI_Q7", conman_secret, 11)
        res7 = subprocess.run(cmd, env=env, capture_output=True, text=True, check=True)
        assert conman_secret not in res7.stdout and conman_secret not in res7.stderr
        assert read_sh_vars(out_env, ["CP_PASSPHRASE", "CP_SSID"]) == {
            "CP_PASSPHRASE": conman_secret,
            "CP_SSID": "Audi_MMI_Q7",
        }

        # 8. Missing 0x01B800E1 key=39 completely; 0x3F57B91D key=2 alone succeeds
        out_env.unlink()
        make_db(
            db,
            None,
            "10.173.189.1",
            "2c:dc:ad:56:64:3e",
            conman_json={
                "Role": 1,
                "WLANActive": True,
                "WLANAP": {"Active": True, "Key0": conman_secret},
            },
        )
        subprocess.run(cmd, env=env, capture_output=True, text=True, check=True)
        assert read_sh_vars(out_env, ["CP_PASSPHRASE"])["CP_PASSPHRASE"] == conman_secret

        # 9. Wi-Fi / AP disabled in ConMan JSON returns 76 (with or without uaputl.cfg)
        for wlan_active, ap_active in ((False, True), (True, False)):
            make_db(
                db,
                "OldStaleKey39Pass",
                "10.173.189.1",
                "2c:dc:ad:56:64:3e",
                conman_json={
                    "Role": 1,
                    "WLANActive": wlan_active,
                    "WLANAP": {"Active": ap_active, "Key0": conman_secret},
                },
            )
            assert subprocess.run(cmd, env=env, capture_output=True).returncode == 76
            cfg.unlink(missing_ok=True)
            assert subprocess.run(cmd, env=env, capture_output=True).returncode == 76
            make_uaputl_cfg(cfg, "Audi_MMI_Q7", conman_secret, 11)

        # 10. Missing uaputl.cfg while Wi-Fi is ON returns 75
        make_db(
            db,
            None,
            "10.173.189.1",
            "2c:dc:ad:56:64:3e",
            conman_json={
                "Role": 1,
                "WLANActive": True,
                "WLANAP": {"Active": True, "Key0": conman_secret},
            },
        )
        cfg.unlink()
        assert subprocess.run(cmd, env=env, capture_output=True).returncode == 75

        # 11. wireless_si_runtime.sh respects Wi-Fi OFF (76) even with cached .env,
        # and retries background autoconf until uaputl.cfg appears when rc == 75.
        rt_dir = tmp / "rt"
        hooks = rt_dir / "hooks"
        cfg_dir = rt_dir / "etc"
        hooks.mkdir(parents=True)
        cfg_dir.mkdir(parents=True)
        (cfg_dir / "framework.json").write_text("{}\n")
        (cfg_dir / "dio_manager.json").write_text("{}\n")
        (hooks / "wireless-daemon").write_text("#!/bin/sh\nexit 0\n")
        (hooks / "wireless-daemon").chmod(0o755)
        rt_flag = rt_dir / "runtime_ran"
        (hooks / "wireless_runtime").write_text(f"#!/bin/sh\n: > \"{rt_flag}\"\nexit 0\n")
        (hooks / "wireless_runtime").chmod(0o755)
        wrapper = hooks / "wireless_autoconf"
        wrapper.write_text(
            f"#!/bin/sh\nexec \"{binary}\" --db \"{db}\" --uaputl-cfg \"{cfg}\" "
            f"--uaputl \"{uaputl}\" --pending \"{pending}\" --bt-address \"{bt_path}\" \"$@\"\n"
        )
        wrapper.chmod(0o755)
        (hooks / "carplay.env").write_text(
            (ROOT / "deploy/smartphone_integrator/carplay.env").read_text()
        )
        si_rt = hooks / "wireless_si_runtime.sh"
        si_rt.write_text((ROOT / "wireless/integration/wireless_si_runtime.sh").read_text())
        si_rt.chmod(0o755)

        cached_env = rt_dir / "wireless_carplay.env"
        cached_env.write_text("export CP_PASSPHRASE='CachedOldPassword'\n")
        cached_env.chmod(0o600)
        make_db(
            db,
            None,
            "10.173.189.1",
            "2c:dc:ad:56:64:3e",
            conman_json={"Role": 1, "WLANActive": False, "WLANAP": {"Active": False, "Key0": conman_secret}},
        )
        rt_env = dict(
            env,
            H=str(hooks),
            TMPDIR=str(rt_dir),
            CP_ENV_FILE=str(cached_env),
            CP_WIRELESS_LOG="-",
            IPL_CONFIG_DIR=str(cfg_dir),
            CP_WIFI_IDLE_SECONDS="0",
            CP_WIFI_WAIT_SECONDS="0",
            CP_AUTOCONF_RETRY_SECONDS="1",
            CP_DHCP_LEASES=str(rt_dir / "unused.leases"),
            CP_DHCP_SAVED=str(rt_dir / "unused.saved"),
            CP_DHCP_PID_FILE=str(rt_dir / "unused.pid"),
        )
        r_off = subprocess.run(["/bin/sh", str(si_rt)], env=rt_env, capture_output=True, text=True)
        assert r_off.returncode == 76, r_off
        assert not rt_flag.exists(), "wireless_runtime must not start when Wi-Fi is disabled"

        # Now Wi-Fi is ON, uaputl.cfg not created yet, cached env exists -> runtime starts and
        # background autoconf refreshes cached_env once uaputl.cfg appears.
        make_db(
            db,
            None,
            "10.173.189.1",
            "2c:dc:ad:56:64:3e",
            conman_json={"Role": 1, "WLANActive": True, "WLANAP": {"Active": True, "Key0": conman_secret}},
        )
        cfg.unlink(missing_ok=True)
        # A saved channel change makes the previous boot's cache unsuitable.
        pending_channel = rt_dir / "wifi_channel_pending"
        pending_channel.touch()
        r_pending = subprocess.run(["/bin/sh", str(si_rt)], env=rt_env, capture_output=True, text=True)
        assert r_pending.returncode == 75 and not rt_flag.exists(), r_pending
        assert pending_channel.exists()
        pending_channel.unlink()
        r_wait = subprocess.run(["/bin/sh", str(si_rt)], env=rt_env, capture_output=True, text=True)
        assert r_wait.returncode == 0, r_wait
        assert rt_flag.exists(), "wireless_runtime should start from cached env while uaputl.cfg is pending"
        make_uaputl_cfg(cfg, "Audi_MMI_Q7", conman_secret, "11,4")
        for _ in range(30):
            if conman_secret in cached_env.read_text():
                break
            time.sleep(0.2)
        refreshed = read_sh_vars(cached_env, ["CP_PASSPHRASE", "CP_CHANNEL"])
        assert refreshed["CP_PASSPHRASE"] == conman_secret
        assert refreshed["CP_CHANNEL"] == "11"

        # A respawn before the install reboot still sees the old live channel.
        # Keep the cache blocked for the next boot until the new AP comes up.
        pending_channel.write_text("1\n")
        (hooks / "wireless_runtime").write_text(
            '#!/bin/sh\necho "$CP_CHANNEL ${CP_WIFI_TX_POWER:-unset}" > "' + str(rt_flag) + '"\n'
        )
        def boot_with_ap(expected, **overrides):
            boot_env = rt_env.copy()
            boot_env.pop("CP_WIFI_TX_POWER", None)
            boot_env.update(overrides)
            rt_flag.unlink(missing_ok=True)
            r_boot = subprocess.run(["/bin/sh", str(si_rt)], env=boot_env, capture_output=True, text=True)
            assert r_boot.returncode == 0 and rt_flag.read_text().strip() == expected, r_boot

        boot_with_ap("11 15")
        assert pending_channel.exists(), "pre-reboot respawn cleared the pending channel"
        make_uaputl_cfg(cfg, "Audi_MMI_Q7", conman_secret, 1)
        boot_with_ap("1 15")
        assert not pending_channel.exists()
        boot_with_ap("1 off", CP_WIFI_TX_POWER="off")

        # 12. Cached CP_PASSPHRASE in existing .env matches live uaputl PSK when persistence.sqlite
        # has stale/unflushed or missing passphrases; stale cached CP_PASSPHRASE still fails closed (78).
        out_env.write_text(f"export CP_PASSPHRASE='{conman_secret}'\nexport CP_MODEL='MHI2Q'\n")
        out_env.chmod(0o600)
        make_db(db, "UnflushedOldKey39", "10.173.189.1", "2c:dc:ad:56:64:3e",
                conman_json={"Role": 1, "WLANActive": True, "WLANAP": {"Active": True, "Key0": "UnflushedConMan"}})
        make_uaputl_cfg(cfg, "Audi_MMI_Q7", conman_secret, 11)
        subprocess.run(cmd, env=env, capture_output=True, text=True, check=True)
        assert read_sh_vars(out_env, ["CP_PASSPHRASE"])["CP_PASSPHRASE"] == conman_secret

        out_env.write_text(f"export CP_PASSPHRASE='{conman_secret}'\n")
        # DB missing passphrase completely (e.g. concurrent persistence busy/incomplete); cache matches PSK -> succeeds.
        make_db(db, None, "10.173.189.1", "2c:dc:ad:56:64:3e")
        subprocess.run(cmd, env=env, capture_output=True, text=True, check=True)
        assert read_sh_vars(out_env, ["CP_PASSPHRASE"])["CP_PASSPHRASE"] == conman_secret

        out_env.write_text("export CP_PASSPHRASE='WrongCachedPassword'\n")
        mismatch = subprocess.run(cmd, env=env, capture_output=True, text=True)
        assert mismatch.returncode == 78

        # 13. --install-cache pre-populates wireless_carplay.env without /tmp/carplay_bdaddr
        # (pre-reboot stock btstack); without --install-cache missing bt_address still returns 75.
        out_env.unlink(missing_ok=True)
        missing_bt = tmp / "no_such_bdaddr"
        cmd_no_bt = [cmd[0], "--output", str(out_env), "--db", str(db),
                     "--uaputl-cfg", str(cfg), "--uaputl", str(uaputl),
                     "--pending", str(pending), "--bt-address", str(missing_bt)]
        make_db(db, conman_secret, "10.173.189.1", "2c:dc:ad:56:64:3e",
                conman_json={"Role": 1, "WLANActive": True, "WLANAP": {"Active": True, "Key0": conman_secret}})
        r_nobt = subprocess.run(cmd_no_bt, env=env, capture_output=True, text=True)
        assert r_nobt.returncode == 75
        subprocess.run([*cmd_no_bt, "--install-cache"], env=env, capture_output=True, text=True, check=True)
        vars_ic = read_sh_vars(out_env, ["CP_PASSPHRASE", "CP_BT_MAC", "CP_DEVICE_ID"])
        assert vars_ic["CP_PASSPHRASE"] == conman_secret
        assert vars_ic["CP_BT_MAC"] == "2C:DC:AD:56:64:3E"

        # 14. Transient SQLITE_BUSY: brief write lock (<400ms) recovers via busy_timeout;
        # held lock (>1100ms) returns retryable 75 rather than failing closed with 78.
        out_env.unlink(missing_ok=True)
        import sqlite3
        locker = sqlite3.connect(str(db), isolation_level=None)
        locker.execute("BEGIN EXCLUSIVE")
        p_busy = subprocess.Popen(cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        time.sleep(0.25)
        locker.execute("ROLLBACK")
        _, _ = p_busy.communicate(timeout=10)
        assert p_busy.returncode == 0

        out_env.unlink(missing_ok=True)
        locker.execute("BEGIN EXCLUSIVE")
        p_timeout = subprocess.Popen(cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        _, _ = p_timeout.communicate(timeout=10)
        locker.execute("ROLLBACK")
        locker.close()
        assert p_timeout.returncode == 75

        # 15. BroadcastSSID=0 emits a clear warning to stderr without failing config generation.
        orig_cfg = cfg.read_text()
        cfg.write_text(orig_cfg + "BroadcastSSID=0\n")
        r_hidden = subprocess.run(cmd, env=env, capture_output=True, text=True, check=True)
        assert "BroadcastSSID=0" in r_hidden.stderr
        cfg.write_text(orig_cfg + "BroadcastSSID=1\n")
        r_visible = subprocess.run(cmd, env=env, capture_output=True, text=True, check=True)
        assert "BroadcastSSID=0" not in r_visible.stderr

        # 16. Identical re-run skips flash write and reports "unchanged" instead of "wrote".
        out_env.unlink(missing_ok=True)
        r_first = subprocess.run(cmd, env=env, capture_output=True, text=True, check=True)
        assert "wireless_autoconf: wrote " in r_first.stderr, r_first.stderr
        r_second = subprocess.run(cmd, env=env, capture_output=True, text=True, check=True)
        assert "wireless_autoconf: unchanged " in r_second.stderr, r_second.stderr
        # The same content with a loose mode is written again, back to 0600.
        out_env.chmod(0o644)
        r_loose = subprocess.run(cmd, env=env, capture_output=True, text=True, check=True)
        assert "wireless_autoconf: wrote " in r_loose.stderr, r_loose.stderr
        assert out_env.stat().st_mode & 0o777 == 0o600

        # 17. wireless_runtime --check-lock detects an active lock and wireless_si_runtime.sh
        # backs off cleanly before running wireless_autoconf.
        import fcntl
        runtime_bin = tmp / "wireless_runtime"
        subprocess.run(
            ["cc", "-O2", "-Wall", "-Wextra",
             str(ROOT / "wireless/integration/wireless_runtime.c"),
             "-o", str(runtime_bin)],
            check=True,
        )
        lock_file = rt_dir / ".carplay_mdns_runtime.lock"
        dup_log = rt_dir / "wireless_dup.log"
        lock_env = dict(
            rt_env,
            CP_MDNS_LOCK=str(lock_file),
            CP_WIRELESS_LOG=str(dup_log),
            CP_LOCK_WAIT_SECONDS="0",
        )
        assert subprocess.run([str(runtime_bin), "--check-lock"], env=lock_env).returncode == 0
        # Install real wireless_runtime and spy wireless_autoconf into hooks
        (hooks / "wireless_runtime").write_bytes(runtime_bin.read_bytes())
        (hooks / "wireless_runtime").chmod(0o755)
        ac_spy = rt_dir / "autoconf_called"
        (hooks / "wireless_autoconf").write_text(f"#!/bin/sh\n: > \"{ac_spy}\"\nexit 0\n")
        (hooks / "wireless_autoconf").chmod(0o755)
        with open(lock_file, "wb") as lf:
            # Acquire POSIX F_WRLCK (fcntl.lockf) matching wireless_runtime's F_SETLK/F_GETLK.
            fcntl.lockf(lf.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
            assert subprocess.run([str(runtime_bin), "--check-lock"], env=lock_env).returncode == 75
            r_dup1 = subprocess.run(["/bin/sh", str(si_rt)], env=lock_env, capture_output=True, text=True)
            assert r_dup1.returncode == 75, r_dup1
            r_dup2 = subprocess.run(["/bin/sh", str(si_rt)], env=lock_env, capture_output=True, text=True)
            assert r_dup2.returncode == 75, r_dup2
            assert not ac_spy.exists(), "wireless_autoconf must not run while runtime lock is already held"
            dup_lines = dup_log.read_text().splitlines()
            assert len(dup_lines) == 1 and "runtime already active" in dup_lines[0], dup_lines
        assert subprocess.run([str(runtime_bin), "--check-lock"], env=lock_env).returncode == 0

    print("wireless_autoconf host tests: PASS")


if __name__ == "__main__":
    main()
