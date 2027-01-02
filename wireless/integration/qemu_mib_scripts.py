#!/usr/bin/env python3
"""Run M.I.B. shell scripts (install, uninstall, logging, rescue, stock_guard)
inside real QNX 6.5 ARMv7 QEMU with the real MU1316 /bin/sh (pdksh 5.2.14),
real MU1316 /usr/bin/awk (GNU Awk 3.1.5), real /tmp -> /dev/shmem, real QNX4
/ramdisk, and NO rmdir binary in PATH.
"""

from __future__ import annotations

import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import time


HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
AUDI = HERE.parents[3]
TOOLS = AUDI / "Tools"
SDP = TOOLS / "qnx-65-sdp-docker"
BSP = TOOLS / "bsp-qemu-arm/extract"
FW = AUDI / (
    "Firmwares/HU/MU1316-MHI2Q_US_AUG22_P5087-JTB-07426.03.1811930398/"
    "advanced/MU1316-appimg/armle"
)
_DEFAULT_QEMU = TOOLS / "qemu-src/build/qemu-system-arm"
_LAB_QEMU = REPO / "build/mhi2q-lab/engine/qemu-9.1.0/build/qemu-system-arm"
QEMU = Path(os.environ.get("MHI2Q_QEMU_ARM", str(_DEFAULT_QEMU if _DEFAULT_QEMU.is_file() else _LAB_QEMU)))
IMAGE = "qnx65-armv7-toolchain:" + os.environ.get("QNX_TOOLCHAIN_VARIANT", "latest")
OUT = HERE / "out"
LOG = OUT / "qemu_mib_scripts.log"
DONE_MARKER = "=== mib-scripts-qemu done ==="


GUEST_RUNNER = r'''#!/bin/sh
set -u
PATH=/proc/boot:/bin:/usr/bin:/usr/sbin:/sbin
export PATH

fail() {
    echo "[mib-scripts-qemu] FAIL ($1): $2"
    exit 1
}

echo "[mib-scripts-qemu] shell: $(sh -c 'echo $KSH_VERSION' 2>&1)"
echo "[mib-scripts-qemu] awk: $(awk --version 2>&1 | head -n 1)"

mkdir -p /ramdisk/scripts || fail setup "mkdir /ramdisk/scripts"
cp /proc/boot/stock_guard.sh /ramdisk/scripts/stock_guard.sh || fail setup "cp stock_guard.sh"
cp /proc/boot/install_custom.sh /ramdisk/scripts/install_custom.sh || fail setup "cp install_custom.sh"
cp /proc/boot/logging_custom.sh /ramdisk/scripts/logging_custom.sh || fail setup "cp logging_custom.sh"
cp /proc/boot/rescue_stuff.sh /ramdisk/scripts/rescue_stuff.sh || fail setup "cp rescue_stuff.sh"

# ---------------------------------------------------------------------------
# 1. Environment sanity: real /tmp=/dev/shmem, real pdksh (no 0x), no rmdir
# ---------------------------------------------------------------------------
if mkdir /tmp/should_fail_shmem 2>/dev/null; then
    fail env "mkdir /tmp/... succeeded; /tmp is not /dev/shmem"
fi
if rmdir /ramdisk/nonexistent 2>/dev/null; then
    fail env "rmdir unexpectedly present"
fi
case $(sh -c 'echo $KSH_VERSION') in
    *'PD KSH v5.2.14'*) ;;
    *) fail env "unexpected shell version: $(sh -c 'echo $KSH_VERSION')" ;;
esac
echo "[mib-scripts-qemu] PASS 1/6 env sanity (/tmp=/dev/shmem, pdksh 5.2.14, no rmdir)"

# ---------------------------------------------------------------------------
# 2. stock_guard.sh (#303): set -u default RUN_DIR=/ramdisk, single_run, reclaim, clean_leftovers
# ---------------------------------------------------------------------------
sh -c '
    set -u
    . /ramdisk/scripts/stock_guard.sh || exit 1
    [ "$RUN_LOCK" = "/ramdisk/carplay_installer.lock" ] || { echo "bad RUN_LOCK=$RUN_LOCK"; exit 1; }
    single_run || exit 1
    [ -d "$RUN_LOCK" ] && [ -f "$RUN_LOCK/pid" ] || { echo "lock missing"; exit 1; }
' || fail stock_guard "single_run with unset RUN_DIR failed"
[ ! -d /ramdisk/carplay_installer.lock ] || fail stock_guard "lock not removed on exit"

# Stale dead-PID lock reclaimed cleanly
mkdir /ramdisk/carplay_installer.lock || fail stock_guard "mkdir stale lock"
echo 999999 > /ramdisk/carplay_installer.lock/pid
sh -c '
    set -u
    RUN_DIR=/ramdisk/
    . /ramdisk/scripts/stock_guard.sh || exit 1
    single_run || exit 1
' || fail stock_guard "stale lock reclaim failed"
[ ! -d /ramdisk/carplay_installer.lock ] || fail stock_guard "reclaimed lock leaked"

# Live contender rejected without touching lock
sh -c '
    set -u
    RUN_DIR=/ramdisk/
    . /ramdisk/scripts/stock_guard.sh || exit 1
    single_run || exit 1
    sleep 4
' &
_holder=$!
sleep 1
if sh -c '
    set -u
    RUN_DIR=/ramdisk/
    . /ramdisk/scripts/stock_guard.sh || exit 1
    single_run
' >/ramdisk/contender.out 2>&1; then
    kill "$_holder" 2>/dev/null || true
    wait "$_holder" 2>/dev/null || true
    fail stock_guard "second concurrent installer was allowed"
fi
wait "$_holder" 2>/dev/null || true
grep -q 'still running' /ramdisk/contender.out || fail stock_guard "wrong contender message"
[ ! -d /ramdisk/carplay_installer.lock ] || fail stock_guard "holder lock remained"

# clean_leftovers removes temp files and .carplay-install-lock dirs without rmdir
mkdir -p /ramdisk/cl_app/root /ramdisk/cl_etc/boot
: > /ramdisk/cl_app/root/foo.carplay-new
mkdir /ramdisk/cl_app/root/wifi.carplay-install-lock
sh -c '
    set -u
    RUN_DIR=/ramdisk/
    APP_DIR=/ramdisk/cl_app/
    ETC_DIR=/ramdisk/cl_etc/
    . /ramdisk/scripts/stock_guard.sh || exit 1
    clean_leftovers
' >/dev/null || fail stock_guard "clean_leftovers failed"
[ ! -e /ramdisk/cl_app/root/foo.carplay-new ] && [ ! -d /ramdisk/cl_app/root/wifi.carplay-install-lock ] || fail stock_guard "clean_leftovers missed leftovers"
echo "[mib-scripts-qemu] PASS 2/6 stock_guard.sh (single_run, reclaim, contention, clean_leftovers)"

# ---------------------------------------------------------------------------
# 3. install_MoreIncredibleBash/mod/custom.sh (#304 add_nmea_speed, patch_dio, E2P gates, car name)
# ---------------------------------------------------------------------------
SRC=/ramdisk/scripts/install_custom.sh
{
    echo 'set -u'
    echo 'STOCK_TMP=/tmp'
    echo 'RUN_DIR=/ramdisk/'
    sed -n '/^SWITCH=$/p;/^MADE=/p;/^activate()/,/^}/p;/^made()/p' "$SRC"
    sed -n '/^backup_once()/,/^}/p' "$SRC"
    sed -n '/^DIO_SENT_IDS=/p;/^DIO_RECV_IDS=/p' "$SRC"
    sed -n '/^add_ids()/,/^}/p;/^del_ids()/,/^}/p;/^add_nmea_speed()/,/^}/p;/^patch_dio()/,/^}/p' "$SRC"
    sed -n '/^java_jar()/,/^}/p;/^train_verified()/,/^}/p;/^e2p_bytes()/,/^}/p;/^read_train()/,/^}/p;/^train_field()/,/^}/p;/^read_amp()/,/^}/p;/^read_car_name()/,/^}/p' "$SRC" /ramdisk/scripts/stock_guard.sh
} > /ramdisk/install_funcs.sh

# 3a. Exhaustive add_nmea_speed under real pdksh 5.2.14
NMEA_IN='0x0000 0x0001 0x0002 0x0003 0x0004 0x0005 0x0006 0x0007 0x0008 0x0009 0x000A 0x000B 0x000C 0x000D 0x000E 0x000F 0x000f 0x3 0x01F3 0x 0x00G3 3'
NMEA_OUT='0x0008 0x0009 0x000A 0x000B 0x000C 0x000D 0x000E 0x000F 0x0008 0x0009 0x000A 0x000B 0x000C 0x000D 0x000E 0x000F 0x000f 0xB 0x01FB 0x 0x00G3 3'
: > /ramdisk/nmea_want
for v in $NMEA_OUT; do echo "    \"nmea\":\"$v\", x" >> /ramdisk/nmea_want; done
sh -c ". /ramdisk/install_funcs.sh; for v in $NMEA_IN; do add_nmea_speed \"    \\\"nmea\\\":\\\"\$v\\\", x\"; done" > /ramdisk/nmea_got || fail dio "add_nmea_speed non-zero"
cmp -s /ramdisk/nmea_got /ramdisk/nmea_want || fail dio "add_nmea_speed mismatch: $(diff /ramdisk/nmea_want /ramdisk/nmea_got | head -n 6)"

# 3b. patch_dio on stock dio_manager.json, idempotence, and lost-nmea repair
cat > /ramdisk/dio_stock <<'EOF'
        "nmea":"0x0003",
        ## 0x5000/* StartNowPlayingUpdates */
        "MessagesSentByAccessory":["0x5000", "0x5002", "0x4C05"],
        ## 0x5001/* NowPlayingUpdate */
        "MessagesReceivedFromDevice":["0x4E09", "0x5001", "0x4C04"],
EOF
cp /ramdisk/dio_stock /ramdisk/dio_live
sh -c '. /ramdisk/install_funcs.sh; DIO=/ramdisk/dio_live; patch_dio' >/ramdisk/dio.out 2>&1 || fail dio "patch_dio failed: $(cat /ramdisk/dio.out)"
grep -q '"nmea":"0x000B",' /ramdisk/dio_live || fail dio "nmea not patched to 0x000B"
grep -q '"0xAD00"' /ramdisk/dio_live && grep -q '"0x10DB"' /ramdisk/dio_live || fail dio "hook IDs missing"
grep -q '## 0x5000' /ramdisk/dio_live || fail dio "comments dropped"
cp /ramdisk/dio_live /ramdisk/dio_patched
sh -c '. /ramdisk/install_funcs.sh; DIO=/ramdisk/dio_live; patch_dio' >/ramdisk/dio2.out 2>&1 || fail dio "re-run failed"
cmp -s /ramdisk/dio_live /ramdisk/dio_patched || fail dio "patch_dio not idempotent"
sed 's/.*"nmea".*//' /ramdisk/dio_patched > /ramdisk/dio_live
sh -c '. /ramdisk/install_funcs.sh; DIO=/ramdisk/dio_live; patch_dio' >/ramdisk/dio3.out 2>&1 || fail dio "repair lost nmea failed"
cmp -s /ramdisk/dio_live /ramdisk/dio_patched || fail dio "lost nmea not repaired"

# 3c. read_train + java_jar + read_car_name (Audi S5 = 01 94 53 -> byte0=01, byte1=94 gen9 cls4, byte2=53 sub5 der3)
sh -c '
    . /ramdisk/install_funcs.sh
    E2P_READ="echo 0x000003a0 4d 48 49 32 51 5f 55 53 5f 41 55 47 32 32 5f 50 35 30 38 37 00 00 00 00 00"
    read_train
    [ "$TRAIN" = "MHI2Q_US_AUG22_P5087" ] || { echo "bad TRAIN=$TRAIN"; exit 1; }
    train_verified "$TRAIN" || { echo "P5087 not verified"; exit 1; }
    [ "$(java_jar "$TRAIN")" = "carplay_hook.jar" ] || { echo "bad jar"; exit 1; }
    E2P_CAR_READ="echo 0x000000f1 01 94 53"
    read_car_name
    [ "$CAR_NAME" = "Audi S5" ] || { echo "bad CAR_NAME=$CAR_NAME"; exit 1; }
' || fail install_funcs "E2P train/car_name parsing failed under pdksh"
echo "[mib-scripts-qemu] PASS 3/6 install_custom.sh (add_nmea_speed, patch_dio, E2P train + car_name)"

# ---------------------------------------------------------------------------
# 4. logging_MoreIncredibleBash/mod/custom.sh (#301) under REAL QNX pdksh + GNU Awk 3.1.5
# ---------------------------------------------------------------------------
mkdir -p /ramdisk/logcard/mod /ramdisk/logsrc /ramdisk/logcore
cp /ramdisk/scripts/logging_custom.sh /ramdisk/logcard/mod/custom.sh
cat > /ramdisk/logsrc/carplay_wireless.log <<'EOF'
[wireless] forgetting peer deleted from MMI: a4c3f0112233
[wifi-ie] deauth A4:C3:F0:11:22:33 after car WAN uplink became active
[wifi-ie] beacon to ff:ff:ff:ff:ff:ff and 01:00:5e:00:00:fb at 12:34:56
[tcp] connected fe80::a6c3:f0ff:fe11:2233%uap0 and fe80::1:2:3 and 2a01:e0a:123:4560:8d3e:11aa:22bb:33cc stage=streaming lat=37 passive=1 bypass=2
[carplay-control] browse hit name=BobPhone type=_carplay-ctrl._tcp. domain=local. if=2
[carplay-control] resolved peer=a4:c3:f0:11:22:33 addr=10.0.0.5 host=BobPhone.local
crc=0123456789ab commit=68eda436305550f7b5ff2458333d114c846fa656
EOF
cat > /ramdisk/logsrc/carplay_java.log <<'EOF'
USB CarPlay skipped: plugged device (Jean's phone) != active wireless device (iPhone); keeping USB charge-only
USB CarPlay skipped: plugged device (Sam) != active wireless device (Alex (Work)); keeping USB charge-only
connected to Jean's phone, addr=A4-C3-F0-11-22-33, 2nd phone aa:bb:cc:dd:ee:01
Update: state=1 road="Main St" dest="12 Secret Road" lane_event=0
Update: state=1 road="Oak Ave" dest="Joe "The Boss" Diner" lane_event=0
Destination details: name='Joe's Home' lat=48.858370 lon=2.294481 uid='x'
call from +33612345678, account jean.d@example.com, WAUZZZF50JA012345
port 12345 pid 51234 state=2
EOF
cat > /ramdisk/logsrc/carplay_ap.log <<'EOF'
SSID=Audi_MMI_9137 wpa_passphrase=my secret pass
BSSID=A4:C3:F0:11:22:33 SSID="ABC"
	ssid MyHotspot
ssid=My Home Wifi
0	SavedCafe	aa:bb:cc:dd:ee:01	[CURRENT]
export CP_SSID='O'\''Connor'
export CP_SERIAL='CUSTOM-SER-99'
deviceName="Sam" "ssid":"JsonNet" deviceSerial=DEVSER99
ssid=state chan=6
ssid=1234 chan=11
serial number: F2LXK1ABCDEF udid 00008110-001A2B3C4D5E6F78
eMMC: type=MICRON, fw=1.0, serial#=0123abcd99 serial: 115200
MMX BENCH_Startup: ConMan WLAN with SSID 'Audi_MMI_9137' started
MMX BENCH_Startup: ConMan WLAN with SSID 'Box d'Olivier' started
SSID="L'Atelier Dupont" deviceName="Phone d'Isabelle" peer_name='Tel d'Arnaud', state=2
session started: From=Alice's iPhone D=0x1234 A=10.1.1.2:5000 T=WiFi
session started: From=Bob's iPhone D=0xDEADBEEF1234 A=10.1.1.3:5000 T=WiFi
java -DmyAudi.VIN=1234SHORTVIN -DmyAudi.IMSI=262010123456789 -Dfoo=bar
SIM ready, IMSI: 262010987654321 state=3 {"imei":"356938035643809","rssi":-71}
DHCPACK(uap0) 10.1.1.2 a4:c3:f0:11:22:33 Marie-Pixel
nmea $GPGGA,120000,4851.50,N,00217.66,E,1
client-hostname "Marie-Pixel";
client-hostname "Sam";
uid "\001\244\303\360\021\"3";
EOF
echo "joined by Marie-Pixel on Audi_MMI_9137" > /ramdisk/logsrc/carplay_wrapper.log
echo "phone Jean" > /ramdisk/logsrc/spatial_info_1.bplist
echo "raw" > /ramdisk/logsrc/spatial_apap_1.bin
echo "png" > /ramdisk/logsrc/carplay_icon_1.png
echo "coredata" > /ramdisk/logcore/j9.core.gz

CP_LOG_SRC=/ramdisk/logsrc CP_CORE_SRC=/ramdisk/logcore sh /ramdisk/logcard/mod/custom.sh >/ramdisk/log1.out 2>&1 || fail logging "run 1 failed: $(cat /ramdisk/log1.out)"
P=/ramdisk/logcard/carplay_logs/001
[ -d "$P" ] && [ ! -e "$P-pending" ] || fail logging "atomic publish failed"
[ -f "$P-private/core/j9.core.gz" ] && [ -f "$P-private/tmp/spatial_info_1.bplist" ] && [ -f "$P-private/tmp/spatial_apap_1.bin" ] && [ -f "$P-private/tmp/carplay_icon_1.png" ] || fail logging "private files missing"
[ ! -e "$P/tmp/spatial_apap_1.bin" ] && [ ! -e "$P/tmp/carplay_icon_1.png" ] || fail logging "binary leaked to public"
if grep -E "[aA]4.?[cC]3.?[fF]0|aa:bb:cc|a6c3:f0ff|fe80::1:2:3|2a01:e0a|Jean's|jean\.d|Marie|Alice's|Bob's|DEADBEEF1234|1234SHORTVIN|262010123456789|262010987654321|356938035643809|BobPhone|Alex \(Work\)|\(Sam\)|\"Sam\"|9137|MyHotspot|My Home Wifi|SavedCafe|Connor|Olivier|Atelier|Isabelle|Arnaud|\"ABC\"|JsonNet|DEVSER99|secret|Secret|The Boss|Joe's Home|48\.85|2\.294|3361234|JA012345|F2LXK|0123abcd99|CUSTOM-SER-99|001A2B|4851\.50|\\\\001\\\\244|\"3\";" "$P"/tmp/*.log "$P"/*.txt >/ramdisk/leak 2>/dev/null; then
    fail logging "personal data leaked under real QNX gawk 3.1.5: $(cat /ramdisk/leak)"
fi
grep -q 'road="Oak Ave" dest="<removed>" lane_event=0' "$P/tmp/carplay_java.log" || fail logging "road/dest damaged"
grep -q 'port 12345 pid 51234 state=2' "$P/tmp/carplay_java.log" || fail logging "word/key boundary broken"
grep -q 'serial: 115200' "$P/tmp/carplay_ap.log" && grep -q 'uid "<removed>";' "$P/tmp/carplay_ap.log" && grep -q '"ssid":"<wifi-' "$P/tmp/carplay_ap.log" && grep -q 'D=0x<mac-' "$P/tmp/carplay_ap.log" && grep -q -- '-DmyAudi.VIN=<removed> -DmyAudi.IMSI=<removed> -Dfoo=bar' "$P/tmp/carplay_ap.log" && grep -q 'IMSI: <removed> state=3 {"imei":"<removed>","rssi":-71}' "$P/tmp/carplay_ap.log" || fail logging "useful fields corrupted"
grep -q 'ff:ff:ff:ff:ff:ff and 01:00:5e:00:00:fb at 12:34:56' "$P/tmp/carplay_wireless.log" || fail logging "broadcast/time damaged"
[ -e /ramdisk/logsrc/carplay_verbose ] || fail logging "verbose marker not created"

# Second run advances to 002 and deduplicates core
CP_LOG_SRC=/ramdisk/logsrc CP_CORE_SRC=/ramdisk/logcore sh /ramdisk/logcard/mod/custom.sh >/ramdisk/log2.out 2>&1 || fail logging "run 2 failed"
[ -d /ramdisk/logcard/carplay_logs/002 ] && [ ! -e /ramdisk/logcard/carplay_logs/002-private/core/j9.core.gz ] || fail logging "run 2 numbering or core dedup failed"
echo "[mib-scripts-qemu] PASS 4/6 logging_custom.sh (pdksh 5.2.14 + real QNX ARM GNU Awk 3.1.5)"

# ---------------------------------------------------------------------------
# 5. rescue_MoreIncredibleBash/Launcher/stuff.sh (#292) under real QNX pdksh 5.2.14
# ---------------------------------------------------------------------------
mkdir -p /ramdisk/ru/net/mmx/fs/sda0/config /ramdisk/ru/net/mmx/mnt/app/eso/hmi/lsd/jars /ramdisk/ru/net/mmx/mnt/system/etc /ramdisk/ru/mnt/app/eso/hmi/lsd/jars /ramdisk/ru/mnt/system/etc /ramdisk/ru/sd/apps /ramdisk/ru/bin
printf 'TEE=/ramdisk/ru/bin/tee\nLOG=/ramdisk/ru/rescue.log\n' > /ramdisk/ru/net/mmx/fs/sda0/config/BASICS
printf '#!/bin/sh\ncat > /dev/null\n' > /ramdisk/ru/bin/tee
printf '#!/bin/sh\nshift; shift; exec "$@"\n' > /ramdisk/ru/bin/on
printf '#!/bin/sh\nexit 0\n' > /ramdisk/ru/sd/apps/showimage
printf '#!/bin/sh\nexit 0\n' > /ramdisk/ru/sd/apps/backup
printf '#!/bin/sh\nexit 0\n' > /ramdisk/ru/sd/apps/launcher
chmod 755 /ramdisk/ru/bin/tee /ramdisk/ru/bin/on /ramdisk/ru/sd/apps/showimage /ramdisk/ru/sd/apps/backup /ramdisk/ru/sd/apps/launcher
echo "jar" > /ramdisk/ru/net/mmx/mnt/app/eso/hmi/lsd/jars/carplay_hook.jar
echo "cn" > /ramdisk/ru/net/mmx/mnt/app/eso/hmi/lsd/jars/carplay_hook_cn.jar
echo "patched_lua" > /ramdisk/ru/net/mmx/mnt/system/etc/usblauncher_otg.lua
echo "stock_lua" > /ramdisk/ru/net/mmx/mnt/system/etc/usblauncher_otg.lua.carplay-stock
echo "patched_lua" > /ramdisk/ru/mnt/system/etc/usblauncher_otg.lua
echo "stock_lua" > /ramdisk/ru/mnt/system/etc/usblauncher_otg.lua.carplay-stock
sed -e 's#mount -uw#true#g' -e 's#/net/mmx#/ramdisk/ru/net/mmx#g' -e 's# \$CPJ# /ramdisk/ru$CPJ#g' -e 's# \$CPL# /ramdisk/ru$CPL#g' -e 's# \$CPT# /ramdisk/ru$CPT#g' /ramdisk/scripts/rescue_stuff.sh > /ramdisk/rescue_run.sh
PATH=/ramdisk/ru/bin:$PATH sh /ramdisk/rescue_run.sh arg1 /ramdisk/ru/sd >/ramdisk/rescue.out 2>&1 || fail rescue "stuff.sh failed: $(cat /ramdisk/rescue.out)"
[ ! -e /ramdisk/ru/net/mmx/mnt/app/eso/hmi/lsd/jars/carplay_hook.jar ] && [ ! -e /ramdisk/ru/net/mmx/mnt/app/eso/hmi/lsd/jars/carplay_hook_cn.jar ] || fail rescue "jars not removed"
[ "$(cat /ramdisk/ru/net/mmx/mnt/system/etc/usblauncher_otg.lua)" = "stock_lua" ] && [ "$(cat /ramdisk/ru/mnt/system/etc/usblauncher_otg.lua)" = "stock_lua" ] || fail rescue "stock lua not restored"
echo "[mib-scripts-qemu] PASS 5/6 rescue stuff.sh (atomic lua restore + jar cleanup)"

# ---------------------------------------------------------------------------
# 6. si-wireless-stage2 pure-glob empty-dir rollback check under real pdksh
# ---------------------------------------------------------------------------
check_rm_empty() {
    _s2=$1
    if [ -d "$_s2" ]; then
        _empty=1
        for _e in "$_s2"/* "$_s2"/.[!.]* "$_s2"/..?*; do
            if [ -e "$_e" ] || [ -L "$_e" ]; then _empty=0; break; fi
        done
        [ "$_empty" = 1 ] && rm -rf "$_s2"
    fi
}
mkdir /ramdisk/s2_empty /ramdisk/s2_reg /ramdisk/s2_dot
: > /ramdisk/s2_reg/keep
: > /ramdisk/s2_dot/.hidden
check_rm_empty /ramdisk/s2_empty
check_rm_empty /ramdisk/s2_reg
check_rm_empty /ramdisk/s2_dot
[ ! -d /ramdisk/s2_empty ] && [ -f /ramdisk/s2_reg/keep ] && [ -f /ramdisk/s2_dot/.hidden ] || fail glob_rm "empty-dir check misbehaved under pdksh"
echo "[mib-scripts-qemu] PASS 6/6 pure-glob empty-dir rollback check under pdksh"

echo "[mib-scripts-qemu] ALL 6 NATIVE QNX MIB-SCRIPTS SUITES PASSED"
'''


def docker(work: Path, *args: str) -> None:
    subprocess.run(
        [
            "docker", "run", "--rm", "--platform=linux/amd64",
            "-u", f"{os.getuid()}:{os.getgid()}",
            "-v", f"{AUDI}:/src:ro",
            "-v", f"{work}:/work",
            "-w", "/src/Patches/mhi2-carplay",
            IMAGE, *args,
        ],
        check=True,
        capture_output=True,
        text=True,
    )


def main() -> None:
    OUT.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="mhi2q-mib-scripts-qemu-") as temp:
        work = Path(temp)
        for name, source in {
            "startup-virt": SDP / "tests/qemu/startup-virt",
            "libstartup.a": SDP / "tests/qemu/libstartup.a",
            "devc-serdebug": SDP / "tests/qemu/devc-serdebug",
            "procnto-smp": BSP / "procnto-smp",
            "libc.so.3": FW / "lib/libc.so.3",
            "libm.so.2": FW / "lib/libm.so.2",
            # Real MU1316 shell + GNU Awk 3.1.5 + text/file tools
            "sh": FW / "bin/sh",
            "awk": FW / "usr/bin/awk",
            "sed": FW / "usr/bin/sed",
            "wc": FW / "usr/bin/wc",
            "tr": FW / "usr/bin/tr",
            "rm": FW / "bin/rm",
            "find": FW / "usr/bin/find",
            "kill": FW / "bin/kill",
            "cmp": FW / "usr/bin/cmp",
            "diff": FW / "usr/bin/diff",
            "uniq": FW / "usr/bin/uniq",
            "tail": FW / "usr/bin/tail",
            "date": FW / "usr/bin/date",
            # Maintained repo M.I.B. scripts under test
            "stock_guard.sh": REPO / "deploy/binpatch/stock_guard.sh",
            "install_custom.sh": REPO / "install_MoreIncredibleBash/mod/custom.sh",
            "logging_custom.sh": REPO / "logging_MoreIncredibleBash/mod/custom.sh",
            "rescue_stuff.sh": REPO / "rescue_MoreIncredibleBash/Launcher/stuff.sh",
        }.items():
            shutil.copyfile(source, work / name)

        (work / "guest_runner.sh").write_text(GUEST_RUNNER)
        (work / "guest_runner.sh").chmod(0o755)

        manifest = r'''[linker="(40;1;)qcc -bootstrap -nostdlib -Wl,--no-keep-memory -Vgcc_ntoarmv7%(m!=3,%(m!=6,%(e==0, -EL%)%(e==1, -EB%)%)%)%(h!=0, -Wl,-Ttext -Wl,0x%t%)%(d!=0, -Wl,-Tdata -Wl,0x%d%) -o%o %i %[M -L%^i -Wl,-uinit_%n -lmod_%n%] /work/libstartup.a -L/opt/qnx650/target/qnx6/armle-v7/lib -L/opt/qnx650/target/qnx6/armle-v7/usr/lib -llzo -lucl -ldrvr"]
[linker="(40;2;)cp %i %o"]
[image=0x40200000]
[virtual=armle-v7,raw] .bootstrap = {
    /work/startup-virt -S
    PATH=/proc/boot:/bin:/usr/bin LD_LIBRARY_PATH=/proc/boot /work/procnto-smp
}
[+script] .script = {
    procmgr_symlink ../../proc/boot/libc.so.3 /usr/lib/ldqnx.so.2
    /proc/boot/devc-serdebug -F -S
    waitfor /dev/ser1 4
    reopen /dev/ser1
    /proc/boot/pipe &
    waitfor /dev/pipe 4
    CACHE_NOP=1 /proc/boot/devb-ram ram capacity=16384 blk cache=256k
    waitfor /dev/hd0t77 4
    /proc/boot/mount -t qnx4 /dev/hd0t77 /ramdisk
    display_msg "=== mib-scripts-qemu start ==="
    /bin/sh /proc/boot/guest_runner.sh
    display_msg "=== mib-scripts-qemu done ==="
}
[type=link] /usr/lib/ldqnx.so.2=/proc/boot/libc.so.3
[type=link] /tmp=/dev/shmem
[type=link] /bin/sh=/proc/boot/sh
[type=link] /bin/ksh=/proc/boot/sh
[type=link] /usr/bin/awk=/proc/boot/awk
[uid=0 gid=0 perms=+r,+x]
/proc/boot/libc.so.3=/work/libc.so.3
/proc/boot/libm.so.2=/work/libm.so.2
/proc/boot/libsocket.so.3=/opt/qnx650/target/qnx6/armle-v7/lib/libsocket.so.3
/proc/boot/libcam.so.2=/opt/qnx650/target/qnx6/armle-v7/lib/libcam.so.2
/proc/boot/io-blk.so=/opt/qnx650/target/qnx6/armle-v7/lib/dll/io-blk.so
/proc/boot/cam-disk.so=/opt/qnx650/target/qnx6/armle-v7/lib/dll/cam-disk.so
/proc/boot/fs-qnx4.so=/opt/qnx650/target/qnx6/armle-v7/lib/dll/fs-qnx4.so
/proc/boot/devb-ram=/opt/qnx650/target/qnx6/armle-v7/sbin/devb-ram
/proc/boot/mount=/opt/qnx650/target/qnx6/armle-v7/bin/mount
/proc/boot/procnto-smp=/work/procnto-smp
/proc/boot/devc-serdebug=/work/devc-serdebug
/proc/boot/pipe=/opt/qnx650/target/qnx6/armle-v7/sbin/pipe
/proc/boot/waitfor=/opt/qnx650/target/qnx6/armle-v7/bin/waitfor
# Real MU1316 binaries (data=copy so mkifs preserves stripped firmware ELFs intact; NO rmdir)
[type=file data=copy uid=0 gid=0 perms=0755]
/proc/boot/sh=/work/sh
/proc/boot/awk=/work/awk
/proc/boot/sed=/work/sed
/proc/boot/wc=/work/wc
/proc/boot/tr=/work/tr
/proc/boot/rm=/work/rm
/proc/boot/find=/work/find
/proc/boot/kill=/work/kill
/proc/boot/cmp=/work/cmp
/proc/boot/diff=/work/diff
/proc/boot/uniq=/work/uniq
/proc/boot/tail=/work/tail
/proc/boot/date=/work/date
# QNX 6.5 SDP utilities not present in MU1316-appimg/armle (still NO rmdir)
/proc/boot/cat=/opt/qnx650/target/qnx6/armle-v7/bin/cat
/proc/boot/cp=/opt/qnx650/target/qnx6/armle-v7/bin/cp
/proc/boot/mv=/opt/qnx650/target/qnx6/armle-v7/bin/mv
/proc/boot/mkdir=/opt/qnx650/target/qnx6/armle-v7/bin/mkdir
/proc/boot/chmod=/opt/qnx650/target/qnx6/armle-v7/bin/chmod
/proc/boot/ls=/opt/qnx650/target/qnx6/armle-v7/bin/ls
/proc/boot/grep=/opt/qnx650/target/qnx6/armle-v7/usr/bin/grep
/proc/boot/sleep=/opt/qnx650/target/qnx6/armle-v7/usr/bin/sleep
/proc/boot/sync=/opt/qnx650/target/qnx6/armle-v7/bin/sync
/proc/boot/head=/opt/qnx650/target/qnx6/armle-v7/usr/bin/head
/proc/boot/sort=/opt/qnx650/target/qnx6/armle-v7/usr/bin/sort
/proc/boot/cut=/opt/qnx650/target/qnx6/armle-v7/usr/bin/cut
/proc/boot/echo=/opt/qnx650/target/qnx6/armle-v7/bin/echo
/proc/boot/printf=/opt/qnx650/target/qnx6/armle-v7/usr/bin/printf
/proc/boot/touch=/opt/qnx650/target/qnx6/armle-v7/usr/bin/touch
/proc/boot/true=/opt/qnx650/target/qnx6/armle-v7/bin/true
/proc/boot/false=/opt/qnx650/target/qnx6/armle-v7/bin/false
# Scripts under test
[uid=0 gid=0 perms=0644]
/proc/boot/stock_guard.sh=/work/stock_guard.sh
/proc/boot/install_custom.sh=/work/install_custom.sh
/proc/boot/logging_custom.sh=/work/logging_custom.sh
/proc/boot/rescue_stuff.sh=/work/rescue_stuff.sh
[uid=0 gid=0 perms=0755]
/proc/boot/guest_runner.sh=/work/guest_runner.sh
'''
        (work / "mib.build").write_text(manifest)
        docker(work, "mkifs", "/work/mib.build", "/work/mib.bin")

        with LOG.open("w") as sink:
            proc = subprocess.Popen(
                [
                    str(QEMU), "-M", "virt", "-m", "512", "-cpu", "cortex-a15",
                    "-device", f"loader,file={work / 'mib.bin'},addr=0x40200000,force-raw=on,cpu-num=0",
                    "-display", "none", "-serial", "stdio", "-monitor", "none",
                ],
                stdout=sink,
                stderr=subprocess.STDOUT,
            )
            deadline = time.monotonic() + 120.0
            try:
                while time.monotonic() < deadline:
                    text = LOG.read_text(errors="replace")
                    if DONE_MARKER in text or "[mib-scripts-qemu] FAIL " in text:
                        break
                    if proc.poll() is not None:
                        break
                    time.sleep(0.25)
            finally:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()

        output = LOG.read_text(errors="replace")
        if "[mib-scripts-qemu] ALL 6 NATIVE QNX MIB-SCRIPTS SUITES PASSED" not in output:
            tail = "\n".join(output.splitlines()[-50:])
            raise SystemExit(f"MIB scripts QNX QEMU suite failed; log: {LOG}\n{tail}")
        for line in output.splitlines():
            if line.startswith("[mib-scripts-qemu] "):
                print(line)
        print(f"log: {LOG}")


if __name__ == "__main__":
    main()
