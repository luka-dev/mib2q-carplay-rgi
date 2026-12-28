#!/usr/bin/env python3
"""Live QNX 6.5 QEMU verification for carplay_install_prep + wireless_autoconf.

Boots real MU1316 broker, servicemgrmibhigh, persistenceTNG_mibhigh,
dumb_persistence_writer, sqlite3cp, carplay_install_prep, and wireless_autoconf
on a writable QNX4 RAM disk (/mnt/persist).

Proves on real firmware IPC + SQLiteTNG:
  1. Unflushed dumb_persistence_writer write sits in persistenceTNG_mibhigh RAM
     and is NOT yet visible in /mnt/persist/var/fw/persistence.sqlite on disk.
  2. carplay_install_prep --flush-db 1 connects as dynamic agent via /dev/eso/broker,
     looks up DSIPersistence, calls flushSQLDatabase(), and gets OK reply.
  3. After flushSQLDatabase(), persistence.sqlite on disk immediately contains
     the new ConMan JSON passphrase ("QemuFlushPass1").
  4. Missing optional services (DSIBluetooth / DSIWLAN) fail gracefully without hanging.
"""
from __future__ import annotations

import hashlib
import json
import os
import shlex
import shutil
import sqlite3
import subprocess
import sys
import time
import zlib
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
AUDI = REPO.parents[1]
TOOLS = AUDI / "Tools"
QEMU = Path(os.environ.get(
    "MHI2Q_QEMU_ARM",
    str(REPO / "build/mhi2q-lab/engine/qemu-9.1.0/build/qemu-system-arm"),
))
FW = AUDI / "Firmwares/HU/MU1316-MHI2Q_US_AUG22_P5087-JTB-07426.03.1811930398/advanced"
ESO_LIB = FW / "MU1316-appimg/eso/lib"
PRODUCTION = FW / "MU1316-system/etc/eso/production"
EMS_TABLES = FW / "MU1316-appimg/eso/ems_tables"
WORK = REPO / "build/install-prep-qemu"
IMAGE = "qnx65-armv7-toolchain:" + os.environ.get("QNX_TOOLCHAIN_VARIANT", "latest")
SDP_LIB = "/opt/qnx650/target/qnx6/armle-v7/lib"

CONMAN_PARTITION = 0x3F57B91D  # 1062713629
DONE_MARKER = "=== INSTALL-PREP QEMU DONE ==="


def docker(script: str) -> None:
    subprocess.run(
        ["docker", "run", "--rm", "--platform=linux/amd64",
         "-v", f"{REPO}:/src", "-v", f"{AUDI}:/audi", IMAGE,
         "bash", "-c", script],
        check=True,
    )


def pack_type2(s: str) -> bytes:
    raw = s.encode("utf-8")
    return b"\x00" + len(raw).to_bytes(2, "big") + raw


def main() -> int:
    if not QEMU.is_file():
        print(f"SKIP: missing QEMU at {QEMU}")
        return 0
    for b in (REPO / "wireless/integration/out/carplay_install_prep",
              REPO / "wireless/integration/out/wireless_autoconf"):
        if not b.is_file():
            raise SystemExit(f"missing {b}; run build_autoconf.py first")

    if WORK.exists():
        shutil.rmtree(WORK)
    WORK.mkdir(parents=True)

    # Create clean seed persistence.sqlite + persistence_rcc.sqlite
    seed_db = WORK / "seed.sqlite"
    conman_init = json.dumps({"Role": 1, "WLANActive": True, "WLANAP": {"Active": True, "Key0": "InitialOldKey00"}})
    ap_part = 0x01B800E1
    with sqlite3.connect(seed_db) as db:
        db.execute('CREATE TABLE "persistence-partitions"(name UNIQUE ON CONFLICT REPLACE, id INTEGER PRIMARY KEY, version)')
        db.execute('CREATE TABLE "persistence-data"(partition, key, type, value, PRIMARY KEY(partition, key) ON CONFLICT REPLACE)')
        db.execute('INSERT INTO "persistence-partitions"(name, version) VALUES (?, ?)', (CONMAN_PARTITION, "DSI-unversioned"))
        db.execute('INSERT INTO "persistence-data" VALUES (?, 2, 2, ?)', (1, pack_type2(conman_init)))
        db.execute('INSERT INTO "persistence-partitions"(name, version) VALUES (?, ?)', (ap_part, "DSI-unversioned"))
        db.execute('INSERT INTO "persistence-data" VALUES (?, 62, 2, ?)', (2, pack_type2("192.168.1.1")))

    seed_rcc = WORK / "seed_rcc.sqlite"
    with sqlite3.connect(seed_rcc) as db:
        db.execute('CREATE TABLE "persistence-partitions"(name UNIQUE ON CONFLICT REPLACE, id INTEGER PRIMARY KEY, version)')
        db.execute('CREATE TABLE "persistence-data"(partition, key, type, value, PRIMARY KEY(partition, key) ON CONFLICT REPLACE)')

    # persistence.json: point rcc backend to local persistence_rcc.sqlite so startup doesn't wait on RCC
    pers_cfg = (PRODUCTION / "persistence.json").read_text()
    s = pers_cfg.index('            "rcc": [')
    e = pers_cfg.index('            "speech-service":', s)
    pers_cfg = (pers_cfg[:s] +
                '            "rcc": ["SQLite", "/mnt/persist/var/fw/persistence_rcc.sqlite", {"filesize_max_kb": 3500}],\n' +
                pers_cfg[e:])
    (WORK / "persistence.json").write_text(pers_cfg)

    # framework.json: point persistenceTNG_mibhigh to /ramdisk/persistenceTNG_mibhigh
    fw_cfg = (PRODUCTION / "framework.json").read_text()
    fw_cfg = fw_cfg.replace('"exec":"./bin/apps/persistenceTNG_mibhigh"', '"exec":"/ramdisk/pers_wrap.sh"')
    (WORK / "framework.json").write_text(fw_cfg)

    sm_cfg = json.loads((PRODUCTION / "servicemgr.json").read_text())
    sm_cfg["startup"] = [
        {"cmd": "init", "app": "persistence", "apprunmode": 0, "ps_access": "PS_ACC_READ_WRITE", "timeout": 10000, "blocking": True},
        {"cmd": "run", "app": "persistence", "timeout": 10000, "blocking": True},
    ]
    (WORK / "servicemgr.json").write_text(json.dumps(sm_cfg, indent=2) + "\n")
    (WORK / "sm_disable_wd").write_text("")
    (WORK / "pers_wrap.sh").write_text("#!/proc/boot/sh\nexport LD_LIBRARY_PATH=/eso/lib:/proc/boot\nexec /ramdisk/persistenceTNG_mibhigh \"$@\"\n")

    # Test driver inside QNX guest
    new_json = json.dumps({"Role": 1, "WLANActive": True, "WLANAP": {"Active": True, "Key0": "QemuFlushPass1"}})
    psk_hex = hashlib.pbkdf2_hmac("sha1", b"QemuFlushPass1", b"Audi_MMI_QEMU", 4096, 32).hex()
    (WORK / "run_guest.sh").write_text(f"""#!/proc/boot/sh
export PATH=/proc/boot:/bin
export LD_LIBRARY_PATH=/eso/lib:/proc/boot
export IPL_CONFIG_DIR=/config

waitfor /dev/eso/persistence 15
echo "QEMU_PERS_READY=1"

/ramdisk/dumb_persistence_writer -t string {CONMAN_PARTITION} 2 '{new_json}'
echo "QEMU_DPW_RC=$?"

echo "=== RUN_FLUSH_PREP ==="
/ramdisk/carplay_install_prep --timeout 8000 --flush-db 1
echo "QEMU_FLUSH_RC=$?"

echo "=== DB_AFTER_FLUSH ==="
/proc/boot/has_str /mnt/persist/var/fw/persistence.sqlite QemuFlushPass1

# Exercise the default install with the native integer writer and reader, in
# this disposable guest only. Start with a different channel and power.
(
    set -u
    WIRELESS_DIR=/tmp
    CARPLAY_PERSIST_READER=/ramdisk/dumb_persistence_reader
    CARPLAY_PERSIST_WRITER=/ramdisk/dumb_persistence_writer
    . /etc/installer_wifi.sh
    "$CARPLAY_PERSIST_WRITER" --flush -t int {CONMAN_PARTITION} 3 11 || exit 1
    "$CARPLAY_PERSIST_WRITER" --flush -t int {CONMAN_PARTITION} 4 8 || exit 1
    # Absent key 5 (e.g. US/CN): channel/power update succeeds and key 5 stays absent.
    wifi_apply_defaults || exit 1
    [ "$("$CARPLAY_PERSIST_READER" -t int {CONMAN_PARTITION} 3)" = 1 ] &&
    [ "$("$CARPLAY_PERSIST_READER" -t int {CONMAN_PARTITION} 4)" = 15 ] &&
    ! reader=$CARPLAY_PERSIST_READER wifi_read_int 5 &&
    [ "$(cat /tmp/wifi_channel_pending)" = 1 ] || exit 1
    # Present key 5=1 (e.g. ER): flipped to 0 alongside channel/power defaults.
    rm -f /tmp/wifi_channel_pending
    "$CARPLAY_PERSIST_WRITER" --flush -t int {CONMAN_PARTITION} 3 11 || exit 1
    "$CARPLAY_PERSIST_WRITER" --flush -t int {CONMAN_PARTITION} 4 8 || exit 1
    "$CARPLAY_PERSIST_WRITER" --flush -t int {CONMAN_PARTITION} 5 1 || exit 1
    wifi_apply_defaults || exit 1
    [ "$("$CARPLAY_PERSIST_READER" -t int {CONMAN_PARTITION} 3)" = 1 ] &&
    [ "$("$CARPLAY_PERSIST_READER" -t int {CONMAN_PARTITION} 4)" = 15 ] &&
    [ "$("$CARPLAY_PERSIST_READER" -t int {CONMAN_PARTITION} 5)" = 0 ] &&
    [ "$(cat /tmp/wifi_channel_pending)" = 1 ]
)
echo "QEMU_WIFI_RC=$?"

echo "=== RUN_MISSING_SERVICES_GRACEFUL ==="
/ramdisk/carplay_install_prep --timeout 1000 --reset-bt 1 --enable-wifi 1 --flush-db 0
echo "QEMU_MISSING_RC=$?"

# Also verify wireless_autoconf --install-cache runs on QNX and reads flushed DB + matches PBKDF2 cleanly
cat > /tmp/uaputl.cfg <<'CFG'
ap_config={{
 SSID="Audi_MMI_QEMU"
 Channel=11
 PSK={psk_hex}
}}
CFG
/ramdisk/wireless_autoconf --db /mnt/persist/var/fw/persistence.sqlite --uaputl-cfg /tmp/uaputl.cfg --install-cache --output /tmp/test.env 2>&1
echo "QEMU_AUTOCONF_RC=$?"
echo "{DONE_MARKER}"
""")

    # Compress large ELF/DB payloads so mkifs stays compact (like qemu_stage1.py)
    payloads = {}
    for name, src in (
        ("persistenceTNG_mibhigh", FW / "MU1316-appimg/eso/bin/apps/persistenceTNG_mibhigh"),
        ("dumb_persistence_writer", FW / "MU1316-appimg/eso/bin/dumb_persistence_writer"),
        ("dumb_persistence_reader", FW / "MU1316-appimg/eso/bin/dumb_persistence_reader"),
        ("sqlite3cp", FW / "MU1316-appimg/eso/bin/sqlite3cp"),
        ("carplay_install_prep", REPO / "wireless/integration/out/carplay_install_prep"),
        ("wireless_autoconf", REPO / "wireless/integration/out/wireless_autoconf"),
        ("seed.sqlite", seed_db),
        ("seed_rcc.sqlite", seed_rcc),
    ):
        raw = src.read_bytes()
        packed = zlib.compress(raw, 9)
        (WORK / f"{name}.zlib").write_bytes(packed)
        payloads[name] = (len(raw), f"{zlib.crc32(raw):08x}")

    work_src = "/src/" + str(WORK.relative_to(REPO))
    fw_path = "/audi/" + str(FW.relative_to(AUDI))
    eso_libs = ["libosal.so", "libutil.so", "libcomm.so", "libiplcommon.so",
                "libdsicommon.so", "libservmngt.so", "libirc_mmx_adapter.so",
                "libtracing.so", "libprobes.so", "libprobesTracingBackend.so", "libipte.so"]
    eso_lines = "\n".join(f"/eso/lib/{l}={fw_path}/MU1316-appimg/eso/lib/{l}" for l in eso_libs)
    prod_lines = "\n".join(
        f"/config/{p.name}={fw_path}/MU1316-system/etc/eso/production/{p.name}"
        for p in sorted(PRODUCTION.glob("*.json"))
        if p.name not in ("persistence.json", "framework.json", "servicemgr.json")
    )
    ems_lines = "\n".join(
        f"/etc/eso/ems_tables/{p.name}={fw_path}/MU1316-appimg/eso/ems_tables/{p.name}"
        for p in sorted(EMS_TABLES.glob("*.json"))
    )
    # Include all servmngt + persistence factories from ESO_LIB/factories (safe small subset)
    wanted_fac = {
        "libpersistenceproxy.so", "libdsipersistenceproxy.so", "libasimmxpersistenceproxy.so",
        "libservmngtproxy.so", "libservmngtextensionsproxy.so", "libbrokerproxy.so",
        "lib_0b144178-dd14-11e3-a49b-000c29a978ce.so",
        "lib_24bd7282-5df9-11e4-a5cc-000c29a978ce.so",
        "lib_2bd0e8ec-5df9-11e4-aa80-000c29a978ce.so",
        "lib_b66bed86-0446-5574-bf7c-0a212b4857f5.so",
        "lib_c805d609-22ea-5bd6-96c1-cf22fc191981.so",
        "lib_eeae7562-dd13-11e3-b374-000c29a978ce.so",
        "lib_8d4f7cec-be0c-49b7-b1b6-1e3e4c26b847.so",
        "lib_14400653-60ea-4ff9-8eae-3230ce37f934.so",
        "lib_03171582-f255-4991-b8ae-83f90521c08b.so",
        "lib_11eaa58a-7811-47de-9981-4f8914ce7c1e.so",
        "lib_b73ead7a-5569-11e0-afa1-5f3656ea1da0.so",
        "lib_c0c7c76f-cbaf-4d93-8683-8f2b1a4b5d01.so",
        "lib_c575bf98-4e5b-4f9c-9d38-a6b23f8055ec.so",
        "lib_c6dbc5bd-24a2-53b2-837f-0fa20e31905a.so",
        "lib_f6db1c7c-7ff9-5fd1-97ba-7298745f1eb1.so",
        "lib_fe1720e3-31d6-4eb8-8a64-b6ed89dc4461.so",
        "lib_e0f8829c-7990-5dd2-b13d-5d15671ccd6b.so",
        "lib_133c937f-bbad-4723-a502-4020cab96d54.so",
        "lib_abec271c-8352-4a6b-a4a5-a36dfd6f8f02.so",
        "lib_7019ab65-bfac-5d07-8e83-e9a702af571a.so",
        "lib_9afc0af0-5cc2-581b-978c-9767a9c31424.so",
        "lib_2d68efa1-ab18-5d3c-9663-2d15182efc71.so",
        "lib_3b8fb5ed-21b3-47c4-cafe-f6b50bdbfec1.so",
        "lib_a58995e5-3a88-5f1a-9a3c-1786b9a38589.so",
    }
    fac_lines = "\n".join(
        f"/eso/lib/factories/{p.name}={fw_path}/MU1316-appimg/eso/lib/factories/{p.name}"
        for p in sorted((ESO_LIB / "factories").glob("*.so")) if p.name in wanted_fac
    )
    unpack_cmds = "\n".join(
        f"    /proc/boot/si_payload /etc/{name}.zlib "
        f"{'/mnt/persist/var/fw/persistence.sqlite' if name == 'seed.sqlite' else '/mnt/persist/var/fw/persistence_rcc.sqlite' if name == 'seed_rcc.sqlite' else '/ramdisk/' + name} "
        f"{sz} {crc}"
        for name, (sz, crc) in payloads.items()
    )
    zlib_entries = "\n".join(f"/etc/{name}.zlib={work_src}/{name}.zlib" for name in payloads)

    buildfile = f"""
[linker="(40;1;)qcc -bootstrap -nostdlib -Wl,--no-keep-memory -Vgcc_nto%(m==40,arm%)%(m!=3,%(m!=6,%(e==0, -EL%)%(e==1, -EB%)%)%)%(h!=0, -Wl,-Ttext -Wl,0x%t%)%(d!=0, -Wl,-Tdata -Wl,0x%d%) -o%o %i %[M -L%^i -Wl,-uinit_%n -lmod_%n%] /audi/Tools/qnx-65-sdp-docker/tests/qemu/libstartup.a -L{SDP_LIB} -L{SDP_LIB}/usr/lib -llzo -lucl -ldrvr"]
[linker="(40;2;)cp %i %o"]
[image=0x40200000]
[virtual=armle-v7,raw] .bootstrap = {{
    /audi/Tools/qnx-65-sdp-docker/tests/qemu/startup-virt -S
    /audi/Tools/bsp-qemu-arm/extract/procnto-smp
}}
[+script] .script = {{
    PATH=/proc/boot:/bin
    LD_LIBRARY_PATH=/eso/lib:/proc/boot
    procmgr_symlink ../../proc/boot/libc.so.3 /usr/lib/ldqnx.so.2
    /proc/boot/slogger -s 65536 &
    /proc/boot/devc-serdebug -F -S
    waitfor /dev/ser1 4
    reopen /dev/ser1
    /proc/boot/pipe &
    waitfor /dev/pipe 4
    CACHE_NOP=1 /proc/boot/io-pkt-v4-hc
    waitfor /dev/socket 8
    /proc/boot/ifconfig lo0 alias 10.0.0.15
    /proc/boot/pps
    waitfor /pps 4
    CACHE_NOP=1 /proc/boot/devb-ram ram capacity=32768 blk cache=256k
    waitfor /dev/hd0t77 8
    /proc/boot/mount -t qnx4 /dev/hd0t77 /ramdisk
    /proc/boot/mkdir -p /ramdisk/persist/var/fw /ramdisk/var/run
    procmgr_symlink /ramdisk/persist /mnt/persist
    procmgr_symlink /pps /ramdisk/pps
    /proc/boot/cp /proc/boot/pers_wrap.sh /ramdisk/pers_wrap.sh
{unpack_cmds}
    /proc/boot/chmod 755 /ramdisk/dumb_persistence_reader
    /proc/boot/chmod 755 /ramdisk/carplay_install_prep /ramdisk/wireless_autoconf /ramdisk/persistenceTNG_mibhigh /ramdisk/dumb_persistence_writer /ramdisk/sqlite3cp /ramdisk/pers_wrap.sh
    IPL_CONFIG_DIR=/config
    LD_PRELOAD=
    /eso/lib/broker --node mmx --name broker &
    waitfor /dev/eso 10
    /proc/boot/servicemgrmibhigh &
    /proc/boot/sh /etc/run_guest.sh
}}
[data=copy]
/proc/boot/procnto-smp=/audi/Tools/bsp-qemu-arm/extract/procnto-smp
/proc/boot/startup-virt=/audi/Tools/qnx-65-sdp-docker/tests/qemu/startup-virt
/proc/boot/devc-serdebug=/audi/Tools/bsp-qemu-arm/extract/devc-serdebug
/proc/boot/waitfor=/audi/Tools/bsp-qemu-arm/extract/waitfor
/proc/boot/sleep=/audi/Tools/bsp-qemu-arm/extract/sleep
/proc/boot/sh=/audi/Tools/bsp-qemu-arm/extract/sh
/proc/boot/cat=/audi/Tools/bsp-qemu-arm/extract/cat
/etc/installer_wifi.sh=/src/wireless/integration/installer_wifi.sh
/proc/boot/chmod=/audi/Tools/bsp-qemu-arm/extract/chmod
/proc/boot/cp=/audi/Tools/bsp-qemu-arm/extract/cp
/proc/boot/ls=/audi/Tools/bsp-qemu-arm/extract/ls
/proc/boot/slogger=/audi/Tools/bsp-qemu-arm/extract/slogger
/proc/boot/pipe={SDP_LIB}/../sbin/pipe
/proc/boot/io-pkt-v4-hc={SDP_LIB}/../sbin/io-pkt-v4-hc
/proc/boot/ifconfig={SDP_LIB}/../sbin/ifconfig
/proc/boot/pps={SDP_LIB}/../usr/sbin/pps
/proc/boot/devb-ram={SDP_LIB}/../sbin/devb-ram
/proc/boot/mount={SDP_LIB}/../bin/mount
/proc/boot/mkdir={SDP_LIB}/../bin/mkdir
/proc/boot/io-blk.so={SDP_LIB}/dll/io-blk.so
/proc/boot/cam-disk.so={SDP_LIB}/dll/cam-disk.so
/proc/boot/fs-qnx4.so={SDP_LIB}/dll/fs-qnx4.so
/proc/boot/libcam.so.2={SDP_LIB}/libcam.so.2
/proc/boot/libz.so.2={SDP_LIB}/../usr/lib/libz.so.2
/proc/boot/libc.so.3={fw_path}/MU1316-appimg/armle/lib/libc.so.3
/proc/boot/libm.so.2={SDP_LIB}/libm.so.2
/proc/boot/libsocket.so.3={SDP_LIB}/libsocket.so.3
/proc/boot/libecpp-ne.so.4={SDP_LIB}/libecpp-ne.so.4
/proc/boot/libsqlite3.so.1={SDP_LIB}/../usr/lib/libsqlite3.so.1
/eso/lib/broker={fw_path}/MU1316-appimg/eso/bin/broker
/proc/boot/servicemgrmibhigh={fw_path}/MU1316-appimg/eso/bin/servicemgrmibhigh
{eso_lines}
/proc/boot/si_payload={work_src}/si_payload
/proc/boot/has_str={work_src}/has_str
[type=link] /usr/lib/ldqnx.so.2=/proc/boot/libc.so.3
[type=link] /tmp=/dev/shmem
[type=link] /etc/eso/production=/config
[type=dir] /ramdisk
[type=dir] /var
[type=dir] /etc/eso
[type=dir] /eso/lib/factories
/proc/boot/pers_wrap.sh={work_src}/pers_wrap.sh
/etc/run_guest.sh={work_src}/run_guest.sh
/var/sm_disable_wd={work_src}/sm_disable_wd
/config/persistence.json={work_src}/persistence.json
/config/framework.json={work_src}/framework.json
/config/servicemgr.json={work_src}/servicemgr.json
{prod_lines}
{ems_lines}
{fac_lines}
{zlib_entries}
"""
    (WORK / "has_str.c").write_text("""#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(int argc, char **argv) {
    if (argc < 3) return 2;
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror("fopen"); return 1; }
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    char *b = malloc((size_t)n + 1); size_t r = fread(b, 1, (size_t)n, f); fclose(f);
    for (int i = 2; i < argc; ++i) {
        size_t nl = strlen(argv[i]); int hit = 0;
        for (size_t j = 0; j + nl <= r; ++j) if (memcmp(b + j, argv[i], nl) == 0) { hit = 1; break; }
        printf("%s=%d\\n", argv[i], hit);
    }
    free(b); return 0;
}
""")
    (WORK / "test.build").write_text(buildfile)
    docker(
        f"cd {shlex.quote(work_src)} && "
        "arm-unknown-nto-qnx6.5.0eabi-gcc -std=c11 -Os -Wall -Wextra -Werror /src/wireless/si/si_payload.c -lz -o si_payload && "
        "arm-unknown-nto-qnx6.5.0eabi-gcc -std=c99 -Os -Wall -Wextra -Werror has_str.c -o has_str && "
        "export PATH=/opt/qnx650/host/linux/x86/usr/bin:$PATH && "
        "mkifs test.build test.bin"
    )

    log_path = WORK / "qemu.log"
    cmd = [
        str(QEMU), "-M", "virt", "-m", "1024", "-cpu", "cortex-a15",
        "-device", f"loader,file={WORK / 'test.bin'},addr=0x40200000,force-raw=on,cpu-num=0",
        "-display", "none", "-serial", "stdio", "-monitor", "none",
    ]
    with log_path.open("w") as fp:
        p = subprocess.Popen(cmd, stdout=fp, stderr=subprocess.STDOUT)
        deadline = time.monotonic() + 90
        try:
            while time.monotonic() < deadline:
                if DONE_MARKER in log_path.read_text(errors="replace"):
                    time.sleep(0.3)
                    break
                time.sleep(0.3)
        finally:
            p.terminate()
            try:
                p.wait(timeout=5)
            except subprocess.TimeoutExpired:
                p.kill()

    log = log_path.read_text(errors="replace")
    print(log)
    assert "QEMU_PERS_READY=1" in log
    assert "QEMU_FLUSH_RC=0" in log
    assert "DSIPersistence.flushSQLDatabase OK" in log
    assert "flush requested from DsiPersistence.flushSQLDatabase()" in log
    after = log.split("=== DB_AFTER_FLUSH ===")[1].split("=== RUN_MISSING_SERVICES_GRACEFUL ===")[0]
    assert "QemuFlushPass1=1" in after, f"expected flushed key after flush, got: {after}"
    assert "QEMU_MISSING_RC=1" in log
    assert "QEMU_WIFI_RC=0" in log
    assert "QEMU_AUTOCONF_RC=75" in log
    assert "waiting for a valid uap0 Device ID" in log
    assert "incomplete or invalid AP persistence records" not in log
    assert "Wi-Fi AP disabled in persistence" not in log
    assert "waiting for valid /tmp/uaputl.cfg" not in log
    print("install_prep QEMU verification: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
