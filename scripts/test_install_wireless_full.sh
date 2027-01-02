#!/bin/bash
# End-to-end verification of the unified full M.I.B. package (wired + wireless):
#   1) Fresh MU1316 P5087 install (stock btstack/SI/pf/boot.sh, NO rc.local)
#   2) Idempotent upgrade re-run on already-installed wireless unit
#   3) Standalone uninstall_MoreIncredibleBash back to byte-exact stock
#   4) Pre-existing custom rc.local preserved across install + uninstall
#   5) Upgrade from legacy wired-only install (already-widened PF + re-arm SI)
#   6) CN K1004 with an unsupported btstack skips wireless cleanly and keeps wired CarPlay
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
PKG_OUT=${PKG_OUT:-$ROOT/build/release}
MOD=$PKG_OUT/install/mod
UMOD=$PKG_OUT/uninstall/mod
LMOD=$PKG_OUT/logging/mod

UNPACKED=${CARPLAY_UNPACKED_ROOT:-$ROOT/../../Tools/mhi2q-qemu/out/unpacked}
APP_PATH=qnx6/MMX2QC/app/10/default/app
if [ -d "$UNPACKED/MHI2Q_US_AUG22_P5087_MU1316/$APP_PATH" ]; then
    US_APP=${CARPLAY_US_APP:-$UNPACKED/MHI2Q_US_AUG22_P5087_MU1316/$APP_PATH}
else
    US_APP=${CARPLAY_US_APP:-$ROOT/../../Firmwares/HU/MU1316-MHI2Q_US_AUG22_P5087-JTB-07426.03.1811930398/advanced/MU1316-appimg}
fi
ER_DIR=${CARPLAY_ER_DIR:-$ROOT/build/profile-audit/ER_P5092}
CN_DIR=${CARPLAY_CN_DIR:-$ROOT/build/profile-audit/CN_K1004}
NCM_STOCK=$ROOT/deploy/experimental/usb_replug_recovery/bundle_mu1316_p5087/stock
PF_STOCK=$ROOT/deploy/pf/stock
MCD_STOCK=$ROOT/mcd/mcd.conf.stock
MP=$(command -v micropython || command -v python3)
SH=$(command -v mksh || command -v ksh || command -v bash)

[ -f "$MOD/custom.sh" ] && [ -f "$UMOD/custom.sh" ] && [ -f "$LMOD/custom.sh" ] && [ -d "$MOD/carplay/wireless" ] || {
    echo "FAIL: missing staged release package at $PKG_OUT (run scripts/prepare_install.sh)"
    exit 1
}
[ -f "$US_APP/eso/bin/apps/btstack" ] && [ -f "$US_APP/eso/bin/apps/smartphone_integrator" ] || {
    echo "SKIP (missing stock MU1316-appimg fixtures)"
    exit "${CARPLAY_REQUIRE_FIRMWARE_TESTS:-0}"
}

T=$(mktemp -d)
trap '[ -n "${KEEP:-}" ] && echo "kept $T" || rm -rf "$T"' EXIT
fail() { echo "FAIL ($1): $2"; tail -n 60 "$T/log" 2>/dev/null || true; exit 1; }

# Compare the installed files against the independent reference generator.
# A clean build has no firewall/out tree. Keep this run independent of QEMU.
PF_REFERENCE="$T/pf-reference"
python3 - "$ROOT/wireless/firewall" "$PF_REFERENCE" > "$T/pf-reference.json" <<'PYREF'
import sys
from pathlib import Path
sys.path.insert(0, sys.argv[1])
import build_offline
build_offline.OUTPUT = Path(sys.argv[2])
build_offline.main()
PYREF

# Accept the same unpacked trees as the binpatch and decoder suites.
# Older profile audits use a flat directory of stock files.
fixture_dir() {
    local app=$UNPACKED/$1/$APP_PATH flat=$T/$1 path
    if [ -n "$2" ]; then echo "$2"; return; fi
    if [ ! -d "$app" ]; then echo "$3"; return; fi
    mkdir -p "$flat"
    for path in eso/bin/apps/{btstack,smartphone_integrator} eso/lib/libairplay.so \
        armle/lib/dll/{devnp-mrvl_wlan-sdiorm.so,deva-ctrl-qc.so} armle/{usr/sbin/mcd,sbin/io-pkt-v6-hc}; do
        ln -s "$(cd "$app" && pwd)/$path" "$flat/"
    done
    echo "$flat"
}
ER_DIR=$(fixture_dir MHI2Q_ER_AUG22_P5092_MU1329 "${CARPLAY_ER_DIR:-}" "$ER_DIR")
CN_DIR=$(fixture_dir MHI2Q_CN_AUG22_K1004_MU1003_4M0906961EG "${CARPLAY_CN_DIR:-}" "$CN_DIR")
if [ "${CARPLAY_REQUIRE_FIRMWARE_TESTS:-0}" = 1 ]; then
    for file in "$ER_DIR"/{btstack,io-pkt-v6-hc} "$CN_DIR"/{btstack,io-pkt-v6-hc}; do
        [ -f "$file" ] || { echo "FAIL missing regional fixture $file"; exit 1; }
    done
fi

e2p() { printf '0x000003a0 '; { printf '%s' "$1"; head -c $((25 - ${#1})) /dev/zero; } | od -An -tx1 | tr -s ' \n' ' '; echo; }
e2p MHI2Q_US_AUG22_P5087 > "$T/us"
e2p MHI2Q_ER_AUG22_P5092 > "$T/er"
e2p MHI2Q_CN_AUG22_K1004 > "$T/cn"

STOCK_BOOT="$T/stock_boot.sh"
cat > "$STOCK_BOOT" <<'BOOT'
#!/bin/sh
export PATH=/proc/boot:/bin:/sbin:/usr/bin:/usr/sbin
sh /etc/boot/startup.sh &
BOOT
chmod 755 "$STOCK_BOOT"

STOCK_SI_JSON="$T/smartphone_integrator.json"
cat > "$STOCK_SI_JSON" <<'SIJSON'
{
    "usb": {
        "otgStackCleanupScript":"/etc/scripts/stopncm.sh"
    },
    "children": {
        "carplay": {
            "exec": "dio_manager",
            "args": []
        }
    }
}
SIJSON

STOCK_DIO_JSON="$T/dio_manager.json"
cat > "$STOCK_DIO_JSON" <<'DIOJSON'
{
    "iap2": {
        "MessagesSentByAccessory": ["0x5000"],
        "MessagesReceivedFromDevice": ["0x5001"],
        "nmea":"0x0003"
    }
}
DIOJSON

make_unit() {
    local kind=${1:-us}
    unit_train=$T/${kind%w}
    U=$T/u
    rm -rf "$U" "$T/mod" "$T/umod"
    mkdir -p "$U/mnt/app/eso/hmi/lsd/jars" \
             "$U/mnt/app/eso/bin/apps" \
             "$U/mnt/app/armle/lib/dll" \
             "$U/sbin" \
             "$U/mnt/app/armle/usr/sbin" \
             "$U/mnt/app/root/hooks" \
             "$U/mnt/app/eso/lib" \
             "$U/mnt/system/etc/scripts" \
             "$U/mnt/system/etc/eso/production" \
             "$U/mnt/system/etc/boot" \
             "$U/mnt/persist" \
             "$U/tmp" "$U/ramdisk"

    cp "$STOCK_SI_JSON" "$U/mnt/system/etc/eso/production/smartphone_integrator.json"
    cp "$STOCK_DIO_JSON" "$U/mnt/system/etc/eso/production/dio_manager.json"
    cp "$PF_STOCK"/pf.*conf "$U/mnt/system/etc/"
    cp "$NCM_STOCK/usblauncher_otg.lua" "$U/mnt/system/etc/"
    cp "$NCM_STOCK/startncm.sh" "$NCM_STOCK/stopncm.sh" "$U/mnt/system/etc/scripts/"
    cp "$MCD_STOCK" "$U/mnt/system/etc/mcd.conf"
    cp "$STOCK_BOOT" "$U/mnt/system/etc/boot/boot.sh"

    if [ "$kind" = us ]; then
        cp "$US_APP/eso/bin/apps/btstack" "$U/mnt/app/eso/bin/apps/btstack"
        cp "$US_APP/eso/bin/apps/smartphone_integrator" "$U/mnt/app/eso/bin/apps/smartphone_integrator"
        cp "$US_APP/eso/lib/libairplay.so" "$U/mnt/app/eso/lib/libairplay.so"
        cp "$US_APP/eso/lib/libdm_modMain.so" "$U/mnt/app/eso/lib/libdm_modMain.so"
        cp "$US_APP/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so" "$U/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so"
        cp "$US_APP/armle/sbin/io-pkt-v6-hc" "$U/sbin/io-pkt-v6-hc"
        cp "$US_APP/armle/usr/sbin/mcd" "$U/mnt/app/armle/usr/sbin/mcd"
        cp "$US_APP/armle/lib/dll/deva-ctrl-qc.so" "$U/mnt/app/armle/lib/dll/deva-ctrl-qc.so"
    elif [ "$kind" = er ]; then
        ER_AUDIT=$ER_DIR
        [ -f "$ER_AUDIT/btstack" ] || ER_AUDIT=/tmp/fw_audit/ER_P5092
        if [ -f "$ER_AUDIT/btstack" ]; then
            cp "$ER_AUDIT/btstack" "$U/mnt/app/eso/bin/apps/btstack"
            cp "$ER_AUDIT/io-pkt-v6-hc" "$U/sbin/io-pkt-v6-hc"
        else
            cp "$US_APP/eso/bin/apps/btstack" "$U/mnt/app/eso/bin/apps/btstack"
            cp "$US_APP/armle/sbin/io-pkt-v6-hc" "$U/sbin/io-pkt-v6-hc"
        fi
        cp "$ER_DIR/smartphone_integrator" "$U/mnt/app/eso/bin/apps/smartphone_integrator"
        cp "$ER_DIR/libairplay.so" "$U/mnt/app/eso/lib/libairplay.so"
        cp "$ER_DIR/devnp-mrvl_wlan-sdiorm.so" "$U/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so"
        cp "$ER_DIR/mcd" "$U/mnt/app/armle/usr/sbin/mcd"
        cp "$ER_DIR/deva-ctrl-qc.so" "$U/mnt/app/armle/lib/dll/deva-ctrl-qc.so"
    else
        if [ "$kind" = cnw ]; then
            cp "$CN_DIR/btstack" "$U/mnt/app/eso/bin/apps/btstack"
        else
            printf 'foreign-cn-btstack\n' > "$U/mnt/app/eso/bin/apps/btstack"
        fi
        cp "$CN_DIR/smartphone_integrator" "$U/mnt/app/eso/bin/apps/smartphone_integrator"
        cp "$CN_DIR/libairplay.so" "$U/mnt/app/eso/lib/libairplay.so"
        cp "$CN_DIR/devnp-mrvl_wlan-sdiorm.so" "$U/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so"
        if [ -f "$CN_DIR/io-pkt-v6-hc" ]; then
            cp "$CN_DIR/io-pkt-v6-hc" "$U/sbin/io-pkt-v6-hc"
        elif [ -f /tmp/fw_audit/CN_K1004/io-pkt-v6-hc ]; then
            cp /tmp/fw_audit/CN_K1004/io-pkt-v6-hc "$U/sbin/io-pkt-v6-hc"
        else
            cp "$US_APP/armle/sbin/io-pkt-v6-hc" "$U/sbin/io-pkt-v6-hc"
        fi
        cp "$CN_DIR/mcd" "$U/mnt/app/armle/usr/sbin/mcd"
        cp "$CN_DIR/deva-ctrl-qc.so" "$U/mnt/app/armle/lib/dll/deva-ctrl-qc.so"
    fi

    cp -R "$MOD" "$T/mod"
    cp -R "$UMOD" "$T/umod"
    sed -e "/carlife_active/!s#/tmp/#@UNIT@/tmp/#g" \
        -e "s#/ramdisk/#@UNIT@/ramdisk/#g" \
        -e "s#/mnt/#@UNIT@/mnt/#g" \
        -e "s#/HBpersistence/#@UNIT@/HBpersistence/#g" \
        -e "s#WIFI_STACK=/sbin/#WIFI_STACK=@UNIT@/sbin/#" \
        -e "s#dest=/\${f\#./}#dest=@UNIT@/\${f\#./}#" \
        -e "s#@UNIT@#$U#g" "$MOD/custom.sh" > "$T/mod/custom.sh"
    sed -e "s#/tmp/#@UNIT@/tmp/#g" \
        -e "s#/ramdisk/#@UNIT@/ramdisk/#g" \
        -e "s#/mnt/#@UNIT@/mnt/#g" \
        -e "s#@UNIT@#$U#g" "$UMOD/custom.sh" > "$T/umod/custom.sh"
    chmod 755 "$T/mod/custom.sh" "$T/umod/custom.sh"
}

run_install() {
    (
        umask 000
        CARPLAY_SAVE_WAIT=0 CARPLAY_MICROPYTHON=$MP E2P_READ="$1" \
            E2P_AMP_READ="${2:-echo 0x000000fc 02}" \
            E2P_USB_READ="${E2P_USB_READ:-echo 0x00000104 e4}" \
            "$SH" "$T/mod/custom.sh" install
    ) > "$T/log" 2>&1
}

run_uninstall() {
    E2P_READ="${1:-cat $unit_train}" CARPLAY_SAVE_WAIT=0 CARPLAY_MICROPYTHON=$MP \
        "$SH" "$T/umod/custom.sh" > "$T/log" 2>&1
}

# ---- 1. Fresh MU1316 install (no rc.local) ----
make_unit us
run_install "cat $T/us" || fail fresh "install failed"
grep -q "Wireless CarPlay installed" "$T/log" || fail fresh "wireless install message missing"
! cmp -s "$U/mnt/app/eso/bin/apps/btstack" "$US_APP/eso/bin/apps/btstack" || fail fresh "btstack was not dynamically grafted"
grep -a -q 'BTGX' "$U/mnt/app/eso/bin/apps/btstack" || fail fresh "btstack missing BTGX graft header"
cmp -s "$U/mnt/app/eso/bin/apps/btstack.carplay-stock" "$US_APP/eso/bin/apps/btstack" || fail fresh "btstack stock backup wrong"
cmp -s "$U/mnt/app/eso/bin/apps/smartphone_integrator" "$MOD/carplay/wireless/si_startup" || fail fresh "si_startup not installed"
cmp -s "$U/mnt/app/eso/bin/apps/smartphone_integrator.carplay-stock" "$US_APP/eso/bin/apps/smartphone_integrator" || fail fresh "SI stock backup wrong"
[ -x "$U/mnt/app/root/si-wireless/smartphone_integrator" ] || fail fresh "wireless SI missing"
grep -a -q 'SIHX' "$U/mnt/app/root/si-wireless/smartphone_integrator" || fail fresh "wireless SI missing SIHX cave"
cmp -s "$U/mnt/app/root/si-wireless/libsi_adapter.so" "$MOD/carplay/wireless/si/libsi_adapter.so" || fail fresh "wireless SI adapter missing"
grep -a -q 'MWLX' "$U/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so" || fail fresh "Wi-Fi driver missing MWLX payload"
cmp -s "$U/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so.carplay-stock" "$US_APP/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so" || fail fresh "Wi-Fi stock backup wrong"
[ "$(cmp -l "$U/mnt/app/eso/lib/libdm_modMain.so" "$US_APP/eso/lib/libdm_modMain.so" | wc -l | tr -d ' ')" = 24 ] ||
    fail fresh "libdm_modMain.so did not get the 24 differing bytes of the GLES2 SRC_OVER + KDK annotation patch"
cmp -s "$U/mnt/app/eso/lib/libdm_modMain.so.carplay-stock" "$US_APP/eso/lib/libdm_modMain.so" ||
    fail fresh "libdm_modMain.so stock backup wrong"
for h in libcarplay_hook.so libcarplay_apac.so wireless-daemon dio_owner_exec wireless_runtime \
         mdns_probe wireless_autoconf carplay_install_prep carplay_startup.sh \
         wireless_si_runtime.sh rc_local_manage.sh \
         carplay-companion carplay_companion.sh carplay_report.sh; do
    [ -x "$U/mnt/app/root/hooks/$h" ] || fail fresh "missing executable hook $h"
done
[ -f "$U/mnt/app/root/hooks/carplay.env" ] || fail fresh "missing shared carplay.env"
# the receiver layout found in this unit's own libairplay.so, for the hook's load-time check
grep -qx 'airplay210-profile 1' "$U/mnt/app/root/hooks/airplay210.profile" || fail fresh "receiver profile missing"
grep -qx 'fp=0x6c324' "$U/mnt/app/root/hooks/airplay210.profile" &&
    grep -qx 'callsite_srcvers=0x211cc' "$U/mnt/app/root/hooks/airplay210.profile" || fail fresh "receiver profile is not the US layout"
[ "$(grep -c '^fp=' "$U/mnt/app/root/hooks/airplay210.profile")" = 23 ] || fail fresh "receiver profile entry count"
# one hook (bridge merged), one daemon name, settings only under /mnt/persist/carplay
for h in libdio_receiver_bridge.so mhi2q-wireless-daemon mhi2q-wireless-daemon.conf mhi2q_mdns_probe wireless_carplay.env; do
    [ ! -e "$U/mnt/app/root/hooks/$h" ] || fail fresh "legacy $h installed"
done
[ ! -e "$MOD/carplay/wireless/hooks/libdio_receiver_bridge.so" ] || fail fresh "kit still ships the separate bridge"
grep -q 'wireless-daemon' "$U/mnt/app/root/hooks/wireless_si_runtime.sh" &&
    ! grep -q 'mhi2q-wireless-daemon\|\$H/wireless_carplay.env' "$U/mnt/app/root/hooks/wireless_si_runtime.sh" ||
    fail fresh "wireless_si_runtime.sh still uses the legacy daemon name or hooks env"
grep -qx 'export AUDIO_AMP_MODE=external' "$U/mnt/app/root/hooks/carplay.env" || fail fresh "gate_audio did not set AUDIO_AMP_MODE=external in carplay.env"
cmp -s "$U/mnt/app/root/hooks/carplay_startup.sh" "$ROOT/deploy/smartphone_integrator/carplay_startup.sh" || fail fresh "carplay_startup.sh was mutated by installer"
grep -q 'CARPLAY_DIO_OWNER_CLAIMED' "$U/mnt/app/root/hooks/carplay_startup.sh" || fail fresh "carplay_startup.sh is not wireless-capable"
[ -d "$U/mnt/persist/carplay/pairing" ] || fail fresh "pairing dir missing"
[ "$(stat -c '%a' "$U/mnt/persist/carplay")" = "700" ] || fail fresh "persist dir mode != 700"
[ "$(stat -c '%a' "$U/mnt/persist/carplay/pairing")" = "700" ] || fail fresh "pairing dir mode != 700 (pairing_sdk rejects group/other bits)"
[ -x "$U/mnt/app/root/rc.local" ] || fail fresh "rc.local not created"
[ -f "$U/mnt/app/root/rc.local.carplay-created" ] || fail fresh "rc.local.carplay-created marker missing"
grep -q 'wireless_si_runtime.sh' "$U/mnt/app/root/rc.local" || fail fresh "rc.local missing wireless block"
grep -q 'rc.local' "$U/mnt/system/etc/boot/boot.sh" || fail fresh "boot.sh not hooked"
cmp -s "$U/mnt/system/etc/boot/boot.sh.carplay-stock" "$STOCK_BOOT" || fail fresh "boot.sh.carplay-stock backup wrong"
for profile in pf.conf pf.ecm0.conf pf.mlan0.conf pf.ppp0.conf; do
    cmp -s "$U/mnt/system/etc/$profile" "$PF_REFERENCE/$profile" ||
        fail fresh "pf $profile does not match the wireless reference"
    cmp -s "$U/mnt/system/etc/$profile.carplay-stock" "$PF_STOCK/$profile" ||
        fail fresh "pf $profile stock backup wrong"
done

# ---- 2. Idempotent upgrade re-run ----
# Simulate existing pairing + policy + loose 0777 mode + older grafted btstack + older pf.conf
mkdir -p "$U/mnt/persist/carplay/pairing"
printf 'paired-phone\n' > "$U/mnt/persist/carplay/pairing/key1"
printf 'wireless=1\n' > "$U/mnt/persist/carplay/wireless_policy.conf"
chmod 777 "$U/mnt/persist/carplay" "$U/mnt/persist/carplay/pairing"
printf 'older-pre-diag-btstack-graft\n' >> "$U/mnt/app/eso/bin/apps/btstack"
for profile in pf.conf pf.ecm0.conf pf.mlan0.conf pf.ppp0.conf; do
    sed -e 's#port { 6030:6031, 6100, 7000:7001, 7100 } keep state allow-opts queue(video_out, video_ack)#port { 6030:6031, 6100, 6200, 7000:7001, 7100 } keep state allow-opts queue(med_out, med_ack)#' \
        -e '/^pass out quick on \$wlan_if.*\(5353\|6200\)/d' \
        "$U/mnt/system/etc/$profile" > "$U/mnt/system/etc/$profile.old"
    mv -f "$U/mnt/system/etc/$profile.old" "$U/mnt/system/etc/$profile"
done
run_install "cat $T/us" || fail upgrade "re-run install failed"
[ "$(cat "$U/mnt/persist/carplay/pairing/key1")" = "paired-phone" ] || fail upgrade "pairing key lost on re-run"
[ "$(cat "$U/mnt/persist/carplay/wireless_policy.conf")" = "wireless=1" ] || fail upgrade "policy lost on re-run"
[ "$(stat -c '%a' "$U/mnt/persist/carplay")" = "700" ] || fail upgrade "persist dir mode not tightened to 700"
[ "$(stat -c '%a' "$U/mnt/persist/carplay/pairing")" = "700" ] || fail upgrade "pairing dir mode not tightened to 700"
grep -a -q 'BTGX' "$U/mnt/app/eso/bin/apps/btstack" || fail upgrade "older btstack graft not upgraded"
[ -x "$U/mnt/app/root/hooks/wireless-daemon" ] || fail upgrade "wireless-daemon missing after upgrade"
[ -x "$U/mnt/app/root/hooks/mdns_probe" ] || fail upgrade "mdns_probe missing after upgrade"
grep -q "already has the wireless SI launcher" "$T/log" || fail upgrade "patch_si did not recognize si_startup"
grep -q "already has GLES2 SRC_OVER alpha blend + KDK follow annotation" "$T/log" || fail upgrade "patch_displaymanager not idempotent"
cmp -s "$U/mnt/app/eso/lib/libdm_modMain.so.carplay-stock" "$US_APP/eso/lib/libdm_modMain.so" || fail upgrade "libdm_modMain.so backup clobbered"
cmp -s "$U/mnt/app/eso/bin/apps/btstack.carplay-stock" "$US_APP/eso/bin/apps/btstack" || fail upgrade "btstack backup clobbered"
cmp -s "$U/mnt/app/eso/bin/apps/smartphone_integrator.carplay-stock" "$US_APP/eso/bin/apps/smartphone_integrator" || fail upgrade "SI backup clobbered"
[ "$(grep -c 'wireless-carplay-autostart' "$U/mnt/app/root/rc.local")" = 2 ] || fail upgrade "duplicate rc.local markers"
[ "$(grep -c 'rc.local' "$U/mnt/system/etc/boot/boot.sh")" = 1 ] || fail upgrade "duplicate boot.sh hook"
for profile in pf.conf pf.ecm0.conf pf.mlan0.conf pf.ppp0.conf; do
    cmp -s "$U/mnt/system/etc/$profile" "$PF_REFERENCE/$profile" || fail upgrade "pf $profile changed on re-run"
done

# A firmware change or an overwritten native binary must stop all three
# entry points before even rc.local, pairing state or the backups change.
for mismatch in train btstack smartphone_integrator; do
    read_cmd="cat $T/us"
    if [ "$mismatch" = train ]; then
        read_cmd="cat $T/er"
    else
        native=$U/mnt/app/eso/bin/apps/$mismatch
        mv "$native" "$T/installed"
        cp "$US_APP/eso/bin/apps/$mismatch" "$native"
        printf 'new firmware' >> "$native"
    fi
    cp -R "$U" "$T/before"
    run_install "$read_cmd" && fail "$mismatch" "unsafe upgrade"
    run_uninstall "$read_cmd" && fail "$mismatch" "unsafe standalone restore"
    E2P_READ="$read_cmd" CARPLAY_SAVE_WAIT=0 CARPLAY_MICROPYTHON=$MP "$SH" "$T/mod/custom.sh" uninstall > "$T/log" 2>&1 &&
        fail "$mismatch" "unsafe inline restore"
    diff -r "$T/before" "$U" >/dev/null || fail "$mismatch" "unit changed during refusal"
    rm -rf "$T/before"
    if [ "$mismatch" != train ]; then mv "$T/installed" "$native"; fi
done
run_uninstall false && fail uninstall "accepted unreadable firmware train"

# ---- 3. Standalone uninstall back to byte-exact stock ----
run_uninstall || fail uninstall "uninstall failed"
[ ! -e "$U/mnt/app/root/.carplay-stock-train" ] || fail uninstall "train marker retained"
for h in carplay.env wireless-daemon mdns_probe dio_owner_exec wireless_runtime wireless_autoconf carplay_install_prep wireless_si_runtime.sh pf_reload_wireless.sh rc_local_manage.sh airplay210.profile carplay-companion carplay_companion.sh carplay_report.sh; do
    [ ! -e "$U/mnt/app/root/hooks/$h" ] || fail uninstall "$h not removed"
done
cmp -s "$U/mnt/app/eso/bin/apps/btstack" "$US_APP/eso/bin/apps/btstack" || fail uninstall "btstack not restored"
cmp -s "$U/mnt/app/eso/bin/apps/smartphone_integrator" "$US_APP/eso/bin/apps/smartphone_integrator" || fail uninstall "SI not restored"
cmp -s "$U/mnt/app/eso/lib/libairplay.so" "$US_APP/eso/lib/libairplay.so" || fail uninstall "libairplay not restored"
cmp -s "$U/mnt/app/eso/lib/libdm_modMain.so" "$US_APP/eso/lib/libdm_modMain.so" || fail uninstall "libdm_modMain.so not restored"
cmp -s "$U/mnt/app/armle/lib/dll/deva-ctrl-qc.so" "$US_APP/armle/lib/dll/deva-ctrl-qc.so" || fail uninstall "deva not restored"
cmp -s "$U/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so" "$US_APP/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so" || fail uninstall "wifi driver not restored"
cmp -s "$U/mnt/system/etc/boot/boot.sh" "$STOCK_BOOT" || fail uninstall "boot.sh not restored"
[ ! -e "$U/mnt/system/etc/boot/boot.sh.carplay-stock" ] || fail uninstall "boot.sh.carplay-stock left behind"
[ ! -e "$U/mnt/app/root/rc.local" ] || fail uninstall "created rc.local not removed"
[ ! -e "$U/mnt/app/root/rc.local.carplay-created" ] || fail uninstall "rc.local.carplay-created left behind"
[ -z "$(find "$U/mnt" \( -name '*.carplay-stock' -o -name '*.carplay-created' -o -name '*.si-wireless-*' \) 2>/dev/null)" ] ||
    fail uninstall "leftover backup/marker files after uninstall"
[ ! -e "$U/mnt/app/root/si-wireless" ] && [ ! -e "$U/mnt/app/root/si-wireless-stage2" ] || fail uninstall "si-wireless dir not removed"
[ ! -e "$U/mnt/persist/carplay" ] && [ ! -e "$U/mnt/persist/mhi2q-carplay" ] || fail uninstall "pairing dir not removed"
[ ! -e "$U/mnt/app/root/hooks/libcarplay_hook.so" ] || fail uninstall "hook not removed"
for profile in pf.conf pf.ecm0.conf pf.mlan0.conf pf.ppp0.conf; do
    cmp -s "$U/mnt/system/etc/$profile" "$PF_STOCK/$profile" || fail uninstall "pf $profile not restored"
done
# Second uninstall is an idempotent no-op
run_uninstall || fail uninstall-again "second uninstall failed"

# ---- 4. Pre-existing custom rc.local preserved across install + uninstall ----
make_unit us
cat > "$U/mnt/app/root/rc.local" <<'CUSTOMRC'
#!/bin/sh
LOG=/tmp/rc.local.log
respawn() { ( while true; do "$@" >>"$LOG" 2>&1; sleep 3; done ) & }
/mnt/app/root/my_custom_daemon &
echo "rc.local: done" >> "$LOG"
CUSTOMRC
chmod 755 "$U/mnt/app/root/rc.local"
cp "$U/mnt/app/root/rc.local" "$T/orig_rc.local"
printf '[ -x /mnt/app/root/rc.local ] && on -p 10 /mnt/app/root/rc.local &\n' >> "$U/mnt/system/etc/boot/boot.sh"
run_install "cat $T/us" || fail custom-rc "install failed"
cmp -s "$U/mnt/app/root/rc.local.carplay-stock" "$T/orig_rc.local" || fail custom-rc "rc.local.carplay-stock backup wrong"
grep -q 'my_custom_daemon' "$U/mnt/app/root/rc.local" && grep -q 'wireless_si_runtime.sh' "$U/mnt/app/root/rc.local" ||
    fail custom-rc "custom rc.local not merged"
run_uninstall || fail custom-rc "uninstall failed"
cmp -s "$U/mnt/app/root/rc.local" "$T/orig_rc.local" || fail custom-rc "custom rc.local not restored cleanly"
[ ! -e "$U/mnt/app/root/rc.local.carplay-stock" ] || fail custom-rc "rc.local.carplay-stock left behind"

# ---- 4b. User edits rc.local AFTER install -> uninstall preserves user edits (Step 1 must not clobber) ----
run_install "cat $T/us" || fail custom-rc-edit "install failed"
printf '/mnt/app/root/added_after_install &\n' >> "$U/mnt/app/root/rc.local"
run_uninstall || fail custom-rc-edit "uninstall failed"
grep -q 'added_after_install' "$U/mnt/app/root/rc.local" && grep -q 'my_custom_daemon' "$U/mnt/app/root/rc.local" ||
    fail custom-rc-edit "post-install user edit in rc.local lost on uninstall"
! grep -q 'wireless_si_runtime.sh' "$U/mnt/app/root/rc.local" || fail custom-rc-edit "wireless block left in rc.local"
[ ! -e "$U/mnt/app/root/rc.local.carplay-stock" ] || fail custom-rc-edit "rc.local.carplay-stock left behind"

# ---- 5. Upgrade from legacy wired-only install (incl. old 4-byte SRC_OVER-only libdm_modMain.so
#          and legacy pre-MWLX static devnp-mrvl_wlan-sdiorm.so from MHI2Q-2026-10-29 / 11-04, #241) ----
make_unit us
cp "$U/mnt/app/eso/bin/apps/smartphone_integrator" "$U/mnt/app/eso/bin/apps/smartphone_integrator.carplay-stock"
cp "$ROOT/deploy/smartphone_integrator/smartphone_integrator" "$U/mnt/app/eso/bin/apps/smartphone_integrator"
cp "$U/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so" "$U/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so.carplay-stock"
cp "$ROOT/deploy/wifi/runtime/driver.so" "$U/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so"
cp "$U/mnt/app/eso/lib/libdm_modMain.so" "$U/mnt/app/eso/lib/libdm_modMain.so.carplay-stock"
python3 - "$U/mnt/app/eso/lib/libdm_modMain.so" <<'PY'
import sys, binascii
from pathlib import Path
p = Path(sys.argv[1])
d = bytearray(p.read_bytes())
pre = binascii.unhexlify('b4309de5010053e3a3ffff1a0300a0e1031300e3')
old = binascii.unhexlify('0020a0e3c13fa0e3')
new = binascii.unhexlify('0120a0e3033300e3')
i = d.index(pre + old) + len(pre)
d[i:i+len(new)] = new
p.write_bytes(d)
PY
for profile in pf.conf pf.ecm0.conf pf.mlan0.conf pf.ppp0.conf; do
    cp "$U/mnt/system/etc/$profile" "$U/mnt/system/etc/$profile.carplay-stock"
    cp "$ROOT/deploy/pf/patched/$profile" "$U/mnt/system/etc/$profile"
done
run_install "cat $T/us" || fail wired-upgrade "upgrade from wired + legacy pre-MWLX Wi-Fi failed"
cmp -s "$U/mnt/app/eso/bin/apps/smartphone_integrator" "$MOD/carplay/wireless/si_startup" || fail wired-upgrade "SI not upgraded to si_startup"
cmp -s "$U/mnt/app/eso/bin/apps/smartphone_integrator.carplay-stock" "$US_APP/eso/bin/apps/smartphone_integrator" || fail wired-upgrade "stock SI backup lost"
grep -a -q 'MWLX' "$U/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so" || fail wired-upgrade "legacy pre-MWLX Wi-Fi driver not upgraded to MWLX"
cmp -s "$U/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so.carplay-stock" "$US_APP/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so" ||
    fail wired-upgrade "Wi-Fi stock backup lost on legacy upgrade"
[ "$(cmp -l "$U/mnt/app/eso/lib/libdm_modMain.so" "$US_APP/eso/lib/libdm_modMain.so" | wc -l | tr -d ' ')" = 24 ] ||
    fail wired-upgrade "legacy 4-byte libdm_modMain.so was not upgraded to 24-byte patch"
cmp -s "$U/mnt/app/eso/lib/libdm_modMain.so.carplay-stock" "$US_APP/eso/lib/libdm_modMain.so" ||
    fail wired-upgrade "libdm_modMain.so stock backup lost on legacy upgrade"
for profile in pf.conf pf.ecm0.conf pf.mlan0.conf pf.ppp0.conf; do
    cmp -s "$U/mnt/system/etc/$profile" "$PF_REFERENCE/$profile" || fail wired-upgrade "pf $profile not upgraded to wireless"
    cmp -s "$U/mnt/system/etc/$profile.carplay-stock" "$PF_STOCK/$profile" || fail wired-upgrade "pf stock backup lost"
done
# Standalone AND inline uninstall from legacy pre-MWLX Wi-Fi driver restore byte-exact stock (#241)
for mode in standalone inline; do
    make_unit us
    cp "$U/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so" "$U/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so.carplay-stock"
    cp "$ROOT/deploy/wifi/runtime/driver.so" "$U/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so"
    if [ "$mode" = standalone ]; then
        run_uninstall || fail "legacy-wifi-$mode" "standalone uninstall from legacy pre-MWLX Wi-Fi driver failed"
    else
        E2P_READ="cat $unit_train" CARPLAY_SAVE_WAIT=0 CARPLAY_MICROPYTHON=$MP "$SH" "$T/mod/custom.sh" uninstall > "$T/log" 2>&1 ||
            fail "legacy-wifi-$mode" "inline uninstall from legacy pre-MWLX Wi-Fi driver failed"
    fi
    cmp -s "$U/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so" "$US_APP/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so" ||
        fail "legacy-wifi-$mode" "stock Wi-Fi driver not restored from legacy driver"
    [ ! -e "$U/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so.carplay-stock" ] ||
        fail "legacy-wifi-$mode" "Wi-Fi stock backup left behind"
done
# ER P5092 (MU1329) exact #241 scenario: legacy pre-MWLX Wi-Fi driver upgrades cleanly to MWLX
if [ -d "$ER_DIR" ]; then
    make_unit er
    cp "$U/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so" "$U/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so.carplay-stock"
    cp "$ROOT/deploy/wifi/runtime/driver.so" "$U/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so"
    run_install "cat $T/er" || fail er-legacy-wifi "ER P5092 upgrade over legacy pre-MWLX Wi-Fi failed"
    grep -a -q 'MWLX' "$U/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so" || fail er-legacy-wifi "ER P5092 Wi-Fi not upgraded to MWLX"
    cmp -s "$U/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so.carplay-stock" "$ER_DIR/devnp-mrvl_wlan-sdiorm.so" ||
        fail er-legacy-wifi "ER P5092 Wi-Fi stock backup lost"
fi

# Native integer reader/writer stand-ins for firmware fixtures.
cat > "$T/wifi-reader" <<'EOF'
#!/bin/sh
[ "$*" = "-t int 1062713629 $4" ] || exit 1
cat "$WIFI_TEST/$4"
EOF
cat > "$T/wifi-writer" <<'EOF'
#!/bin/sh
case " $* " in *" -t blob "*) exit 0 ;; esac
[ "$*" = "--flush -t int 1062713629 $5 $6" ] || exit 1
echo "$5=$6" >> "$WIFI_TEST/writes"
[ "$5=$6" = "${IGNORE_WRITE:-}" ] || echo "$6" > "$WIFI_TEST/$5"
EOF
chmod 755 "$T/wifi-reader" "$T/wifi-writer"
wifi_install() {
    WIFI_TEST="$U/tmp" CARPLAY_PERSIST_READER="$T/wifi-reader" CARPLAY_PERSIST_WRITER="$T/wifi-writer" \
        CARPLAY_WIFI_WAIT=0 run_install "cat $unit_train"
}

# ---- 6. ER P5092 (MU1329) full wireless + Wi-Fi + wired install & uninstall ----
if [ -d "$ER_DIR" ]; then
make_unit er
echo 11 > "$U/tmp/3"
echo 8 > "$U/tmp/4"
echo 1 > "$U/tmp/5"
wifi_install || fail er-p5092 "ER P5092 install failed"
[ "$(cat "$U/tmp/writes")" = $'3=1\n4=15\n5=0' ] || fail er-p5092 "missing fresh Wi-Fi defaults"
[ "$(cat "$U/tmp/5")" = 0 ] || fail er-p5092 "ED-MAC not disabled on ER P5092"
grep -q "Wireless CarPlay installed" "$T/log" || fail er-p5092 "wireless did not activate on ER P5092"
grep -a -q 'BTGX' "$U/mnt/app/eso/bin/apps/btstack" || fail er-p5092 "ER btstack not grafted"
grep -a -q 'SIHX' "$U/mnt/app/root/si-wireless/smartphone_integrator" || fail er-p5092 "ER wireless SI not patched"
grep -a -q 'MWLX' "$U/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so" || fail er-p5092 "ER Wi-Fi driver not patched"
[ -x "$U/mnt/app/root/rc.local" ] && grep -q 'rc.local' "$U/mnt/system/etc/boot/boot.sh" || fail er-p5092 "ER autostart missing"
# Idempotent re-run on ER P5092
run_install "cat $T/er" || fail er-p5092-rerun "ER P5092 re-run install failed"
grep -q "Wireless CarPlay installed" "$T/log" || fail er-p5092-rerun "ER P5092 re-run wireless failed"
# Full uninstall on ER P5092 back to byte-exact stock
run_uninstall || fail er-p5092-uninstall "ER P5092 uninstall failed"
cmp -s "$U/mnt/app/eso/bin/apps/smartphone_integrator" "$ER_DIR/smartphone_integrator" || fail er-p5092-uninstall "ER SI not restored"
cmp -s "$U/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so" "$ER_DIR/devnp-mrvl_wlan-sdiorm.so" || fail er-p5092-uninstall "ER Wi-Fi not restored"
cmp -s "$U/mnt/system/etc/boot/boot.sh" "$STOCK_BOOT" || fail er-p5092-uninstall "ER boot.sh not restored"
[ ! -e "$U/mnt/app/root/rc.local" ] || fail er-p5092-uninstall "ER rc.local not removed"
else
    echo "SKIP #6 ER_P5092 (missing $ER_DIR)"
fi

# ---- 7. CN K1004 (MU1003): Wi-Fi patches dynamically; the receiver layout is detected, and the
#         placeholder btstack makes wireless skip cleanly without leaving a profile behind ----
if [ -d "$CN_DIR" ]; then
make_unit cn
echo 11 > "$U/tmp/3"
echo 8 > "$U/tmp/4"
wifi_install || fail cn-fallback "CN install failed"
[ ! -f "$U/tmp/writes" ] || fail cn-fallback "wired-only install changed Wi-Fi"
grep -q 'wireless CarPlay skipped' "$T/log" || fail cn-fallback "no wireless skip warning"
grep -qx 'foreign-cn-btstack' "$U/mnt/app/eso/bin/apps/btstack" || fail cn-fallback "CN btstack touched"
[ ! -e "$U/mnt/app/root/rc.local" ] || fail cn-fallback "rc.local created on CN"
cmp -s "$U/mnt/system/etc/boot/boot.sh" "$STOCK_BOOT" || fail cn-fallback "boot.sh touched on CN"
[ ! -e "$U/mnt/app/root/hooks/wireless-daemon" ] || fail cn-fallback "wireless daemon installed on CN"
[ ! -e "$U/mnt/app/root/hooks/airplay210.profile" ] || fail cn-fallback "receiver profile installed without wireless"
[ -f "$U/mnt/app/eso/hmi/lsd/jars/carplay_hook_cn.jar" ] || fail cn-fallback "CN jar missing"
grep -a -q 'MWLX' "$U/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so" || fail cn-fallback "CN Wi-Fi driver not dynamically patched"
for profile in pf.conf pf.ecm0.conf pf.mlan0.conf pf.ppp0.conf; do
    grep -q ' 6030:6032,' "$U/mnt/system/etc/$profile" || fail cn-fallback "wired PF rule missing on CN"
    ! grep -q 'Wireless CarPlay on the local access point' "$U/mnt/system/etc/$profile" || fail cn-fallback "wireless PF rule leaked on CN"
done
run_uninstall || fail cn-uninstall "CN uninstall failed"
cmp -s "$U/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so" "$CN_DIR/devnp-mrvl_wlan-sdiorm.so" || fail cn-uninstall "CN Wi-Fi not restored"
else
    echo "SKIP #7 CN_K1004 (missing $CN_DIR)"
fi

# ---- 7b. CN K1004 with its own btstack: every on-device check passes, so wireless installs with
#          the receiver addresses of the CN layout, and uninstall returns the unit to stock ----
if [ -f "$CN_DIR/btstack" ]; then
make_unit cnw
echo 1 > "$U/tmp/3"
echo 9 > "$U/tmp/4"
wifi_install || fail cn-wireless "CN wireless install failed"
[ "$(cat "$U/tmp/writes")" = '4=15' ] || fail cn-wireless "expected power-only update"
grep -q 'Wireless CarPlay installed' "$T/log" || fail cn-wireless "wireless not installed on CN"
! grep -q 'wireless CarPlay skipped' "$T/log" || fail cn-wireless "wireless skipped on CN"
grep -q '"layout": "detected"' "$T/log" || fail cn-wireless "CN receiver layout not reported as detected"
CN_PROFILE="$U/mnt/app/root/hooks/airplay210.profile"
# The installer checks the library after its decoder-queue patch, so only the SHA line may differ.
grep -v '^sha256=' "$CN_PROFILE" > "$T/cn_profile"
grep -v '^sha256=' "$ROOT/tests/fixtures/airplay210_cn_k1004.profile" | cmp -s - "$T/cn_profile" ||
    fail cn-wireless "CN receiver profile differs from the reviewed K1004 layout"
[ -x "$U/mnt/app/root/hooks/wireless-daemon" ] || fail cn-wireless "wireless daemon missing on CN"
cmp -s "$U/mnt/app/eso/bin/apps/btstack.carplay-stock" "$CN_DIR/btstack" || fail cn-wireless "CN stock btstack backup missing"
! cmp -s "$U/mnt/app/eso/bin/apps/btstack" "$CN_DIR/btstack" || fail cn-wireless "CN btstack not grafted"
run_uninstall || fail cn-wireless-uninstall "CN uninstall failed"
cmp -s "$U/mnt/app/eso/bin/apps/btstack" "$CN_DIR/btstack" || fail cn-wireless-uninstall "CN btstack not restored"
cmp -s "$U/mnt/app/eso/bin/apps/smartphone_integrator" "$CN_DIR/smartphone_integrator" || fail cn-wireless-uninstall "CN SI not restored"
cmp -s "$U/mnt/app/eso/lib/libairplay.so" "$CN_DIR/libairplay.so" || fail cn-wireless-uninstall "CN libairplay not restored"
[ ! -e "$CN_PROFILE" ] || fail cn-wireless-uninstall "CN receiver profile left behind"
[ ! -e "$U/mnt/app/root/hooks/wireless-daemon" ] || fail cn-wireless-uninstall "wireless daemon left behind on CN"
else
    echo "SKIP #7b CN_K1004 wireless (missing $CN_DIR/btstack)"
fi

# ---- 8. rc_local_manage.sh boot.sh anchor + comment-only rc.local guard ----
BAD_BOOT="$T/bad_boot.sh"
printf '#!/bin/sh\n# rc.local is intentionally disabled\necho boot\n' > "$BAD_BOOT"
cp "$BAD_BOOT" "$BAD_BOOT.orig"
if "$SH" "$ROOT/wireless/integration/rc_local_manage.sh" preflight "$T/rc_bad" "$BAD_BOOT" 2>/dev/null; then
    fail rc-preflight "commented rc.local fooled preflight"
fi
if "$SH" "$ROOT/wireless/integration/rc_local_manage.sh" install "$T/rc_bad" "$BAD_BOOT" 2>/dev/null; then
    fail rc-install "install succeeded without startup.sh anchor"
fi
cmp -s "$BAD_BOOT" "$BAD_BOOT.orig" || fail rc-install "failed install modified boot.sh"
[ ! -e "$T/rc_bad" ] || fail rc-install "failed install left rc.local behind"

# ---- 8b. rc_local_manage.sh strips legacy mhi2q-wireless-carplay-autostart block on upgrade/rollback ----
cat > "$T/rc_legacy" <<'RC_LEGACY'
#!/bin/sh
echo "rc.local: start" >> /tmp/rc.local.log
# >>> mhi2q-wireless-carplay-autostart >>>
respawn /bin/sh /mnt/app/root/hooks/wireless_si_runtime.sh
# <<< mhi2q-wireless-carplay-autostart <<<

# >>> wireless-carplay-autostart >>>
respawn /bin/sh /mnt/app/root/hooks/wireless_si_runtime.sh
# <<< wireless-carplay-autostart <<<

/mnt/app/root/tailscale up &
echo "rc.local: done" >> /tmp/rc.local.log
RC_LEGACY
"$SH" "$ROOT/wireless/integration/rc_local_manage.sh" install "$T/rc_legacy" ||
    fail rc-legacy "install over legacy+current rc.local failed"
if grep -Fq "mhi2q-wireless-carplay-autostart" "$T/rc_legacy"; then
    fail rc-legacy "legacy autostart block survived upgrade"
fi
[ "$(grep -Fc '# >>> wireless-carplay-autostart >>>' "$T/rc_legacy")" -eq 1 ] ||
    fail rc-legacy "expected exactly one current autostart block"
grep -Fq "/mnt/app/root/tailscale up &" "$T/rc_legacy" ||
    fail rc-legacy "unrelated rc.local line lost"
"$SH" "$ROOT/wireless/integration/rc_local_manage.sh" rollback "$T/rc_legacy" ||
    fail rc-legacy "rollback failed"
if grep -Fq "wireless-carplay-autostart" "$T/rc_legacy"; then
    fail rc-legacy "autostart block survived rollback"
fi
grep -Fq "/mnt/app/root/tailscale up &" "$T/rc_legacy" ||
    fail rc-legacy "unrelated rc.local line lost on rollback"

# ---- 9. Standalone uninstall survives unreadable dir (non-zero find) without losing SI ----
make_unit us
run_install "cat $T/us" || fail find-err "install failed"
mkdir -p "$U/mnt/app/unreadable_dir"
chmod 000 "$U/mnt/app/unreadable_dir"
run_uninstall || { chmod 755 "$U/mnt/app/unreadable_dir"; fail find-err "uninstall failed with unreadable dir"; }
chmod 755 "$U/mnt/app/unreadable_dir"
cmp -s "$U/mnt/app/eso/bin/apps/smartphone_integrator" "$US_APP/eso/bin/apps/smartphone_integrator" ||
    fail find-err "stock SI not restored when find exited non-zero"
cmp -s "$U/mnt/app/eso/bin/apps/btstack" "$US_APP/eso/bin/apps/btstack" ||
    fail find-err "stock btstack not restored when find exited non-zero"

# ---- 10. Pairing reset (installer action and drop-in flag) ----
make_unit us
run_install "cat $T/us" || fail reset-setup "install failed"
mkdir -p "$U/mnt/persist/carplay/pairing" "$U/mnt/persist/carplay/keychains"
DPW_STUB="$T/stub_dpw.sh"
DPW_LOG="$T/dpw.log"
cat > "$DPW_STUB" <<'STUB'
#!/bin/sh
printf '%s\n' "$*" >> "$DPW_LOG"
STUB
chmod 755 "$DPW_STUB"
printf 'wireless=1\nknown=bt:01:02:03:04:05:06\n' > "$U/mnt/persist/carplay/wireless_policy.conf"
printf 'bt:01:02:03:04:05:06=Artem iPhone\n' > "$U/mnt/persist/carplay/wireless_peer_names.conf"
printf 'bt:01:02:03:04:05:06=legacy\n' > "$U/mnt/persist/carplay/peer_names"
printf 'secret-key\n' > "$U/mnt/persist/carplay/pairing/key1"
printf 'kc\n' > "$U/mnt/persist/carplay/keychains/kc1"
printf 'AP_SSID=Audi_CarPlay\n' > "$U/mnt/persist/carplay/wireless_carplay.env"
printf '1\n' > "$U/mnt/persist/carplay/wifi_internet"
printf 'AA:BB:CC:DD:EE:FF 1\n' > "$U/tmp/carplay_bt_probe"
printf 'AA:BB:CC:DD:EE:FF 1\n' > "$U/tmp/carplay_bt_wake"
printf 'AA:BB:CC:DD:EE:FF\n' > "$U/tmp/carplay_rfcomm_active"

# 10a. Pairing reset through the main installer
rm -f "$DPW_LOG"
DPW_LOG="$DPW_LOG" CARPLAY_PERSIST_WRITER="$DPW_STUB" CARPLAY_SAVE_WAIT=0 "$SH" "$T/mod/custom.sh" reset-pairings > "$T/log" 2>&1 || fail reset-action "installer reset failed"
[ ! -e "$U/mnt/persist/carplay/wireless_policy.conf" ] || fail reset-action "policy not wiped"
[ ! -e "$U/mnt/persist/carplay/wireless_peer_names.conf" ] || fail reset-action "wireless_peer_names.conf not wiped"
[ ! -e "$U/mnt/persist/carplay/peer_names" ] || fail reset-action "peer_names not wiped"
[ ! -e "$U/mnt/persist/carplay/pairing/key1" ] || fail reset-action "pairing key not wiped"
[ ! -e "$U/mnt/persist/carplay/keychains" ] || fail reset-action "keychains not wiped"
[ ! -e "$U/tmp/carplay_bt_probe" ] && [ ! -e "$U/tmp/carplay_bt_wake" ] && [ ! -e "$U/tmp/carplay_rfcomm_active" ] ||
    fail reset-action "tmp markers not wiped"
[ "$(cat "$U/mnt/persist/carplay/wireless_carplay.env")" = "AP_SSID=Audi_CarPlay" ] ||
    fail reset-action "wireless_carplay.env clobbered"
[ "$(cat "$U/mnt/persist/carplay/wifi_internet")" = "1" ] || fail reset-action "wifi_internet clobbered"
[ ! -e "$U/mnt/persist/carplay/reset_bt_once" ] && [ ! -e "$U/mnt/persist/carplay/reset_tm_once" ] ||
    fail reset-action "unexpected Java runtime reset markers left behind"
grep -qx -- '--flush -t blob 1008 1 000000005842f6d90000000100000000' "$DPW_LOG" ||
    fail reset-action "dumb_persistence_writer not invoked with exact empty 1008:1 blob"
grep -qx -- '--version-tag smartphone_integration_v0.1 --flush -t blob 1303 10 00' "$DPW_LOG" ||
    fail reset-action "dumb_persistence_writer not invoked for SI 1303:10 uniqueIDs"
[ "$(stat -c '%a' "$U/mnt/persist/carplay")" = "700" ] && [ "$(stat -c '%a' "$U/mnt/persist/carplay/pairing")" = "700" ] ||
    fail reset-action "persist/pairing dir modes != 700"

# 10b. Drop-in mod/reset_pairings flag file triggers reset during install
rm -f "$DPW_LOG"
printf 'key3\n' > "$U/mnt/persist/carplay/pairing/key3"
printf 'wireless=1\nknown=bt:01:02:03:04:05:06\n' > "$U/mnt/persist/carplay/wireless_policy.conf"
: > "$T/mod/reset_pairings"
DPW_LOG="$DPW_LOG" CARPLAY_PERSIST_WRITER="$DPW_STUB" run_install "cat $T/us" || fail reset-dropin "install with reset_pairings flag failed"
[ ! -e "$U/mnt/persist/carplay/pairing/key3" ] || fail reset-dropin "pairing key3 not wiped by drop-in flag"
[ ! -e "$U/mnt/persist/carplay/wireless_policy.conf" ] || fail reset-dropin "policy not wiped by drop-in flag"
grep -qx -- '--flush -t blob 1008 1 000000005842f6d90000000100000000' "$DPW_LOG" ||
    fail reset-dropin "dumb_persistence_writer not invoked on drop-in install reset"
grep -qx -- '--version-tag smartphone_integration_v0.1 --flush -t blob 1303 10 00' "$DPW_LOG" ||
    fail reset-dropin "dumb_persistence_writer not invoked for SI 1303:10 on drop-in install reset"

# ---- 11. Automatic fresh-install clear + BT reset + Wi-Fi AP + DB flush + install-cache ----
make_unit us
mkdir -p "$U/mnt/persist/carplay/pairing" "$U/mnt/persist/var/fw"
printf 'stale-key\n' > "$U/mnt/persist/carplay/pairing/key4"
: > "$U/mnt/persist/var/fw/persistence.sqlite"
printf 'ap_config={\n}\n' > "$U/tmp/uaputl.cfg"
PREP_STUB="$T/stub_prep.sh"
PREP_LOG="$T/prep.log"
cat > "$PREP_STUB" <<'PSTUB'
#!/bin/sh
printf 'prep:%s\n' "$*" >> "$PREP_LOG"
PSTUB
AC_STUB="$T/stub_ac.sh"
cat > "$AC_STUB" <<'ASTUB'
#!/bin/sh
printf 'ac:%s\n' "$*" >> "$PREP_LOG"
case " $* " in *" --install-cache "*)
    out=""
    prev=""
    for a in "$@"; do
        [ "$prev" = "--output" ] && out=$a
        prev=$a
    done
    [ -n "$out" ] && printf 'CP_PASSPHRASE=TestCache\n' > "$out"
;; esac
ASTUB
chmod 755 "$PREP_STUB" "$AC_STUB"
rm -f "$DPW_LOG" "$PREP_LOG"
DPW_LOG="$DPW_LOG" PREP_LOG="$PREP_LOG" CARPLAY_WIFI_WAIT=0 \
    CARPLAY_PERSIST_WRITER="$DPW_STUB" CARPLAY_PREP_BIN="$PREP_STUB" CARPLAY_AUTOCONF_BIN="$AC_STUB" \
    run_install "cat $T/us" || fail auto-prep "fresh auto prep install failed"
[ ! -e "$U/mnt/persist/carplay/pairing/key4" ] || fail auto-prep "fresh install did not auto-wipe pairing"
grep -qx -- '--flush -t blob 1008 1 000000005842f6d90000000100000000' "$DPW_LOG" ||
    fail auto-prep "fresh install did not auto-wipe 1008:1"
grep -qx -- 'prep:--timeout 5000 --reset-bt 1' "$PREP_LOG" || fail auto-prep "missing --reset-bt 1"
grep -qx -- 'prep:--timeout 5000 --enable-wifi 1' "$PREP_LOG" || fail auto-prep "missing --enable-wifi 1"
grep -qx -- 'prep:--timeout 8000 --flush-db 1' "$PREP_LOG" || fail auto-prep "missing --flush-db 1"
grep -q -- '--install-cache' "$PREP_LOG" || fail auto-prep "missing --install-cache"
[ "$(cat "$U/mnt/persist/carplay/wireless_carplay.env")" = "CP_PASSPHRASE=TestCache" ] ||
    fail auto-prep "wireless_carplay.env not pre-populated during install"
# Ensure flush runs AFTER enable-wifi and autoconf runs AFTER flush
line_wifi=$(grep -n -- '--enable-wifi 1' "$PREP_LOG" | cut -d: -f1)
line_flush=$(grep -n -- '--flush-db 1' "$PREP_LOG" | cut -d: -f1)
line_ac=$(grep -n -- '--install-cache' "$PREP_LOG" | cut -d: -f1)
[ "$line_wifi" -lt "$line_flush" ] && [ "$line_flush" -lt "$line_ac" ] ||
    fail auto-prep "wrong step ordering (wifi=$line_wifi flush=$line_flush ac=$line_ac)"

# Upgrade re-run: preserves pairings & skips BT reset, still enables Wi-Fi + flushes DB + refreshes cache
printf 'keep-key\n' > "$U/mnt/persist/carplay/pairing/key4"
rm -f "$DPW_LOG" "$PREP_LOG"
DPW_LOG="$DPW_LOG" PREP_LOG="$PREP_LOG" CARPLAY_WIFI_WAIT=0 \
    CARPLAY_PERSIST_WRITER="$DPW_STUB" CARPLAY_PREP_BIN="$PREP_STUB" CARPLAY_AUTOCONF_BIN="$AC_STUB" \
    run_install "cat $T/us" || fail auto-upgrade "upgrade install failed"
[ "$(cat "$U/mnt/persist/carplay/pairing/key4")" = "keep-key" ] || fail auto-upgrade "upgrade wiped existing pairing"
[ ! -e "$DPW_LOG" ] || fail auto-upgrade "upgrade should not wipe stock persistence"
! grep -q -- '--reset-bt 1' "$PREP_LOG" || fail auto-upgrade "upgrade should not reset Bluetooth"
grep -qx -- 'prep:--timeout 5000 --enable-wifi 1' "$PREP_LOG" || fail auto-upgrade "upgrade missing --enable-wifi 1"
grep -qx -- 'prep:--timeout 8000 --flush-db 1' "$PREP_LOG" || fail auto-upgrade "upgrade missing --flush-db 1"
grep -q -- '--install-cache' "$PREP_LOG" || fail auto-upgrade "upgrade missing --install-cache"

# Default ConMan writes on an upgrade, even without a card config.
# Simulate a successful command whose power readback did not change.
echo 11 > "$U/tmp/3"
echo 8 > "$U/tmp/4"
echo 1 > "$U/tmp/5"
if IGNORE_WRITE=4=15 wifi_install; then fail wifi-settings "accepted failed readback"; fi
[ "$(cat "$U/tmp/3")" = 11 ] && [ "$(cat "$U/tmp/4")" = 8 ] && [ "$(cat "$U/tmp/5")" = 1 ] ||
    fail wifi-settings "rollback failed on power error"
[ ! -f "$U/mnt/persist/carplay/wifi_channel_pending" ] || fail wifi-settings "stale channel flag after rollback"
rm "$U/tmp/writes"
# Simulate ED-MAC readback failure: must roll back channel, power, and ED-MAC.
if IGNORE_WRITE=5=0 wifi_install; then fail wifi-settings "accepted failed ED-MAC readback"; fi
[ "$(cat "$U/tmp/3")" = 11 ] && [ "$(cat "$U/tmp/4")" = 8 ] && [ "$(cat "$U/tmp/5")" = 1 ] ||
    fail wifi-settings "rollback failed on ED-MAC error"
[ ! -f "$U/mnt/persist/carplay/wifi_channel_pending" ] || fail wifi-settings "stale channel flag after ED-MAC rollback"
rm "$U/tmp/writes"
wifi_install || fail wifi-settings "upgrade failed"
[ "$(cat "$U/tmp/writes")" = $'3=1\n4=15\n5=0' ] || fail wifi-settings "wrong integer writes"
[ "$(cat "$U/mnt/persist/carplay/wifi_channel_pending")" = 1 ] || fail wifi-settings "wrong pending channel"
[ "$(cat "$U/mnt/persist/carplay/pairing/key4")" = keep-key ] || fail wifi-settings "pairing lost"
rm "$U/tmp/writes"
wifi_install || fail wifi-settings "repeat request failed"
[ ! -f "$U/tmp/writes" ] || fail wifi-settings "redundant writes"
# Absent key 5 (e.g. US/CN) must NOT block channel/power updates or create key 5.
echo 11 > "$U/tmp/3"
echo 9 > "$U/tmp/4"
rm -f "$U/tmp/5"
wifi_install || fail wifi-settings "absent ED-MAC key broke upgrade"
[ "$(cat "$U/tmp/writes")" = $'3=1\n4=15' ] && [ ! -e "$U/tmp/5" ] ||
    fail wifi-settings "unexpected ED-MAC write when key 5 absent"
rm "$U/tmp/writes"
echo 11 > "$U/tmp/3"
rm "$U/tmp/4"
wifi_install || fail wifi-settings "missing persistence broke upgrade"
grep -q 'Wi-Fi persistence unavailable' "$T/log" && [ ! -f "$U/tmp/writes" ] ||
    fail wifi-settings "partial update with missing key"

# Hidden SSID check: if --enable-wifi switches BroadcastSSID=0 -> 1, no false WARN; if still 0, WARN is printed
printf 'SSID="ION"\nBroadcastSSID=0\n' > "$U/tmp/uaputl.cfg"
PREP_FIX_SSID="$T/stub_prep_ssid.sh"
cat > "$PREP_FIX_SSID" <<'PSTUB2'
#!/bin/sh
case " $* " in *" --enable-wifi 1 "*)
    [ -n "${CFG_TO_FIX:-}" ] && printf 'SSID="ION"\nBroadcastSSID=1\n' > "$CFG_TO_FIX"
;; esac
PSTUB2
chmod 755 "$PREP_FIX_SSID"
CFG_TO_FIX="$U/tmp/uaputl.cfg" PREP_LOG="$PREP_LOG" CARPLAY_WIFI_WAIT=0 \
    CARPLAY_PREP_BIN="$PREP_FIX_SSID" CARPLAY_AUTOCONF_BIN="$AC_STUB" \
    run_install "cat $T/us" || fail auto-ssid "install with SSID fix failed"
grep -q "SSID broadcast=on" "$T/log" || fail auto-ssid "missing SSID broadcast=on log"
! grep -q "BroadcastSSID=0" "$T/log" || fail auto-ssid "unexpected BroadcastSSID=0 WARN after fix"

printf 'SSID="ION"\nBroadcastSSID=0\n' > "$U/tmp/uaputl.cfg"
PREP_LOG="$PREP_LOG" CARPLAY_WIFI_WAIT=0 CARPLAY_PREP_BIN=/bin/false CARPLAY_AUTOCONF_BIN="$AC_STUB" \
    run_install "cat $T/us" || fail auto-ssid-warn "install with failed prep should remain non-fatal"
grep -q "BroadcastSSID=0" "$T/log" || fail auto-ssid-warn "missing BroadcastSSID=0 WARN when SSID stays hidden"

# ---- 12. 5.1 <-> 5.1.2 clean switching from .carplay-stock (deva + ACDB + carplay.env) ----
ACDB_STOCK="$ROOT/docs/sources/acdb/Speaker_cal.acdb"
if [ -f "$ACDB_STOCK" ]; then
    make_unit us
    mkdir -p "$U/mnt/system/etc/acdb/mmx2_8064" "$U/HBpersistence/SWDL"
    cp "$ACDB_STOCK" "$U/mnt/system/etc/acdb/mmx2_8064/Speaker_cal.acdb"
    # 12a. Install without amp_512 -> 6ch deva, stock ACDB, AUDIO_AMP_MODE=external
    run_install "cat $T/us" || fail amp512 "6ch install failed"
    grep -qx 'export AUDIO_AMP_MODE=external' "$U/mnt/app/root/hooks/carplay.env" || fail amp512 "expected AUDIO_AMP_MODE=external"
    cmp -s "$U/mnt/system/etc/acdb/mmx2_8064/Speaker_cal.acdb" "$ACDB_STOCK" || fail amp512 "ACDB modified without amp_512"
    # 12b. Add amp_512 marker -> switches cleanly from 6ch to 8ch via deva.carplay-stock + patches ACDB + AUDIO_AMP_MODE=external_512
    : > "$U/HBpersistence/SWDL/amp_512"
    run_install "cat $T/us" || fail amp512 "5.1.2 upgrade install failed"
    grep -qx 'export AUDIO_AMP_MODE=external_512' "$U/mnt/app/root/hooks/carplay.env" || fail amp512 "expected AUDIO_AMP_MODE=external_512"
    ! cmp -s "$U/mnt/system/etc/acdb/mmx2_8064/Speaker_cal.acdb" "$ACDB_STOCK" || fail amp512 "ACDB not patched for 5.1.2"
    cmp -s "$U/mnt/system/etc/acdb/mmx2_8064/Speaker_cal.acdb.carplay-stock" "$ACDB_STOCK" || fail amp512 "ACDB stock backup wrong"
    cmp -s "$U/mnt/app/armle/lib/dll/deva-ctrl-qc.so.carplay-stock" "$US_APP/armle/lib/dll/deva-ctrl-qc.so" || fail amp512 "deva stock backup lost"
    "$SH" -c ". '$U/mnt/app/root/hooks/carplay.env'; env" > "$T/env512"
    grep -qx 'AUDIO_SPATIAL=1' "$T/env512" && grep -qx 'AUDIO_SPATIAL_ATMOS=1' "$T/env512" &&
        grep -qx 'AUDIO_SPATIAL_ATMOS_MODE=passthrough' "$T/env512" && grep -qx 'AUDIO_UPMIX_PROFILE=clear_512' "$T/env512" ||
        fail amp512 "carplay.env did not derive 5.1.2 Atmos passthrough + clear_512"
    # 12c. Remove amp_512 -> reverts cleanly from 8ch back to 6ch via deva.carplay-stock + restores stock ACDB + AUDIO_AMP_MODE=external
    rm -f "$U/HBpersistence/SWDL/amp_512"
    run_install "cat $T/us" || fail amp512 "revert 5.1.2 -> 5.1 failed"
    grep -qx 'export AUDIO_AMP_MODE=external' "$U/mnt/app/root/hooks/carplay.env" || fail amp512 "expected AUDIO_AMP_MODE=external after revert"
    cmp -s "$U/mnt/system/etc/acdb/mmx2_8064/Speaker_cal.acdb" "$ACDB_STOCK" || fail amp512 "ACDB not restored on 5.1 revert"
    [ ! -e "$U/mnt/system/etc/acdb/mmx2_8064/Speaker_cal.acdb.carplay-stock" ] || fail amp512 "ACDB backup left after 5.1 revert"
    "$SH" -c ". '$U/mnt/app/root/hooks/carplay.env'; env" > "$T/env51"
    grep -qx 'AUDIO_SPATIAL=1' "$T/env51" && grep -qx 'AUDIO_SPATIAL_ATMOS=0' "$T/env51" &&
        grep -qx 'AUDIO_UPMIX_PROFILE=stock_51' "$T/env51" ||
        fail amp512 "carplay.env did not revert to 5.1 + stock_51"
    run_uninstall || fail amp512 "uninstall after 5.1.2 cycle failed"
    cmp -s "$U/mnt/app/armle/lib/dll/deva-ctrl-qc.so" "$US_APP/armle/lib/dll/deva-ctrl-qc.so" || fail amp512 "deva not restored"
    cmp -s "$U/mnt/system/etc/acdb/mmx2_8064/Speaker_cal.acdb" "$ACDB_STOCK" || fail amp512 "ACDB not restored"
fi

# ---- 13. Hardware MFi probe + bundled/custom file MFi (/mnt/app/root/hooks/mfi + carplay.env) ----
MFI_FIX="$ROOT/deploy/mfi"
if [ -f "$MFI_FIX/certificate.p7b" ] && [ -f "$MFI_FIX/identity.pk8" ]; then
    make_unit us
    # 13a. Hardware MFi chip PRESENT + NO /mod/mfi/ -> bundled wireless/mfi is NOT installed!
    CARPLAY_MFI_PROBE=/bin/true run_install "cat $T/us" || fail mfi "install with hardware MFi chip failed"
    grep -q "hardware coprocessor detected -> using stock MFi chip" "$T/log" || fail mfi "expected hardware chip log"
    [ ! -e "$U/mnt/app/root/hooks/mfi" ] || fail mfi "bundled file MFi installed despite hardware MFi chip"
    [ ! -e "$U/mnt/persist/carplay/mfi" ] || fail mfi "unexpected /mnt/persist/carplay/mfi"
    "$SH" -c "unset CP_MFI_CERT_FILE CP_MFI_KEY_FILE; H='$U/mnt/app/root/hooks' . '$U/mnt/app/root/hooks/carplay.env'; env" > "$T/env_nomfi"
    ! grep -q '^CP_MFI_CERT_FILE=' "$T/env_nomfi" && ! grep -q '^CP_MFI_KEY_FILE=' "$T/env_nomfi" ||
        fail mfi "carplay.env exported CP_MFI_* on hardware-chip unit"

    # 13b. Hardware MFi chip PRESENT + /mod/mfi/ PRESENT -> skipped, still not installed!
    mkdir -p "$T/mod/mfi"
    cp "$MFI_FIX/certificate.p7b" "$MFI_FIX/identity.pk8" "$T/mod/mfi/"
    CARPLAY_MFI_PROBE=/bin/true run_install "cat $T/us" || fail mfi "hardware-chip install with /mod/mfi failed"
    grep -q "hardware coprocessor detected -> skipped" "$T/log" || fail mfi "expected hardware chip skip message"
    [ ! -e "$U/mnt/app/root/hooks/mfi" ] || fail mfi "custom file MFi installed despite hardware MFi chip"
    rm -rf "$T/mod/mfi"

    # 13c. Hardware MFi chip ABSENT + NO /mod/mfi/ -> bundled wireless/mfi auto-installed 0700/0600!
    CARPLAY_MFI_PROBE=/bin/false CARPLAY_MFI_CHECK=/bin/true run_install "cat $T/us" ||
        fail mfi "hub-less install with bundled MFi failed"
    grep -q "no hardware coprocessor -> installed bundled file MFi identity" "$T/log" ||
        fail mfi "expected bundled file MFi auto-install log"
    [ "$(stat -c '%a' "$U/mnt/app/root/hooks/mfi")" = "700" ] || fail mfi "mfi dir mode != 700"
    [ "$(stat -c '%a' "$U/mnt/app/root/hooks/mfi/certificate.p7b")" = "600" ] || fail mfi "cert mode != 600"
    [ "$(stat -c '%a' "$U/mnt/app/root/hooks/mfi/identity.pk8")" = "600" ] || fail mfi "key mode != 600"
    cmp -s "$U/mnt/app/root/hooks/mfi/certificate.p7b" "$MFI_FIX/certificate.p7b" || fail mfi "bundled cert mismatch"
    cmp -s "$U/mnt/app/root/hooks/mfi/identity.pk8" "$MFI_FIX/identity.pk8" || fail mfi "bundled key mismatch"
    [ ! -e "$U/mnt/persist/carplay/mfi" ] || fail mfi "MFi files leaked into /mnt/persist/carplay/mfi"
    "$SH" -c "unset CP_MFI_CERT_FILE CP_MFI_KEY_FILE; H='$U/mnt/app/root/hooks' . '$U/mnt/app/root/hooks/carplay.env'; env" > "$T/env_mfi"
    grep -qx "CP_MFI_CERT_FILE=$U/mnt/app/root/hooks/mfi/certificate.p7b" "$T/env_mfi" &&
        grep -qx "CP_MFI_KEY_FILE=$U/mnt/app/root/hooks/mfi/identity.pk8" "$T/env_mfi" ||
        fail mfi "carplay.env did not auto-export CP_MFI_* from /mnt/app/root/hooks/mfi"

    # 13d. Hardware MFi chip ABSENT + custom /mod/mfi/ overrides bundled pair
    mkdir -p "$T/mod/mfi"
    printf 'custom-cert' > "$T/mod/mfi/certificate.p7b"
    printf 'custom-key' > "$T/mod/mfi/identity.pk8"
    CARPLAY_MFI_PROBE=/bin/false CARPLAY_MFI_CHECK=/bin/true run_install "cat $T/us" ||
        fail mfi "hub-less custom /mod/mfi override failed"
    grep -q "imported custom MFi identity" "$T/log" || fail mfi "expected custom import log"
    [ "$(cat "$U/mnt/app/root/hooks/mfi/certificate.p7b")" = "custom-cert" ] || fail mfi "custom cert not installed"

    # 13e. Invalid /mod/mfi/ rejected by --check-mfi without clobbering working pair
    if CARPLAY_MFI_PROBE=/bin/false CARPLAY_MFI_CHECK=/bin/false run_install "cat $T/us"; then
        fail mfi "invalid /mod/mfi pair should have been rejected"
    fi
    grep -q "FAILED invalid or mismatched MFi identity" "$T/log" || fail mfi "expected check-mfi failure message"
    [ "$(cat "$U/mnt/app/root/hooks/mfi/certificate.p7b")" = "custom-cert" ] || fail mfi "failed import clobbered cert"
    rm -rf "$T/mod/mfi"

    # 13f. Hub-less reinstall without /mod/mfi/ and reset-pairings preserve existing custom pair
    CARPLAY_MFI_PROBE=/bin/false run_install "cat $T/us" || fail mfi "hub-less reinstall without /mod/mfi failed"
    [ "$(cat "$U/mnt/app/root/hooks/mfi/certificate.p7b")" = "custom-cert" ] || fail mfi "reinstall overwrote custom cert"
    CARPLAY_PERSIST_WRITER=/bin/true CARPLAY_SAVE_WAIT=0 "$SH" "$T/mod/custom.sh" reset-pairings > "$T/log" 2>&1 ||
        fail mfi "reset-pairings failed"
    [ "$(cat "$U/mnt/app/root/hooks/mfi/certificate.p7b")" = "custom-cert" ] || fail mfi "reset-pairings wiped cert"

    # 13g. Half-pair /mod/mfi/ warns without overwriting working pair
    mkdir -p "$T/mod/mfi"
    cp "$MFI_FIX/certificate.p7b" "$T/mod/mfi/"
    CARPLAY_MFI_PROBE=/bin/false run_install "cat $T/us" || fail mfi "half-pair install failed"
    grep -q "holds only one MFi file" "$T/log" || fail mfi "half-pair WARN missing"
    [ "$(cat "$U/mnt/app/root/hooks/mfi/identity.pk8")" = "custom-key" ] || fail mfi "half-pair clobbered key"
    rm -rf "$T/mod/mfi"

    # 13h. Hardware MFi chip later retrofitted -> removes old /mnt/app/root/hooks/mfi and uses stock chip!
    CARPLAY_MFI_PROBE=/bin/true run_install "cat $T/us" || fail mfi "retrofit hardware chip install failed"
    grep -q "removed unused file MFi identity" "$T/log" || fail mfi "expected cleanup log on hardware chip retrofit"
    [ ! -e "$U/mnt/app/root/hooks/mfi" ] || fail mfi "stale /mnt/app/root/hooks/mfi survived hardware chip detection"

    # 13i. Standalone uninstall removes /mnt/app/root/hooks/mfi completely
    CARPLAY_MFI_PROBE=/bin/false CARPLAY_MFI_CHECK=/bin/true run_install "cat $T/us" ||
        fail mfi "setup for standalone uninstall failed"
    [ -f "$U/mnt/app/root/hooks/mfi/certificate.p7b" ] || fail mfi "setup bundled cert missing"
    run_uninstall || fail mfi "standalone uninstall failed"
    [ ! -e "$U/mnt/app/root/hooks/mfi" ] || fail mfi "standalone uninstall left /mnt/app/root/hooks/mfi"

    # 13j. Main installer uninstall action also removes /mnt/app/root/hooks/mfi
    make_unit us
    CARPLAY_MFI_PROBE=/bin/false CARPLAY_MFI_CHECK=/bin/true run_install "cat $T/us" ||
        fail mfi "setup for main uninstall failed"
    [ -f "$U/mnt/app/root/hooks/mfi/certificate.p7b" ] || fail mfi "setup bundled cert missing"
    E2P_READ="cat $unit_train" CARPLAY_SAVE_WAIT=0 CARPLAY_MICROPYTHON=$MP "$SH" "$T/mod/custom.sh" uninstall > "$T/log" 2>&1 ||
        fail mfi "main installer uninstall failed"
    [ ! -e "$U/mnt/app/root/hooks/mfi" ] || fail mfi "main installer uninstall left /mnt/app/root/hooks/mfi"

    # 13k. Probe exec failure (rc 127) stays unknown and must NOT auto-install file MFi
    make_unit us
    CARPLAY_MFI_PROBE=/nonexistent/mfi_probe CARPLAY_MFI_CHECK=/bin/true run_install "cat $T/us" ||
        fail mfi "install with unreadable probe failed"
    [ ! -e "$U/mnt/app/root/hooks/mfi" ] || fail mfi "rc 127 probe wrongly installed bundled file MFi"

    # 13l. Corrupted existing /mnt/app/root/hooks/mfi on hub-less unit is auto-healed from bundled pair
    mkdir -p "$U/mnt/app/root/hooks/mfi"
    printf 'corrupt-cert' > "$U/mnt/app/root/hooks/mfi/certificate.p7b"
    printf 'corrupt-key' > "$U/mnt/app/root/hooks/mfi/identity.pk8"
    cat > "$T/check_mfi_real.sh" <<EOF
#!/bin/sh
cmp -s "\$CP_MFI_CERT_FILE" "$MFI_FIX/certificate.p7b" && cmp -s "\$CP_MFI_KEY_FILE" "$MFI_FIX/identity.pk8"
EOF
    chmod 755 "$T/check_mfi_real.sh"
    CARPLAY_MFI_PROBE=/bin/false CARPLAY_MFI_CHECK="$T/check_mfi_real.sh" run_install "cat $T/us" ||
        fail mfi "hub-less auto-heal of corrupted MFi pair failed"
    cmp -s "$U/mnt/app/root/hooks/mfi/certificate.p7b" "$MFI_FIX/certificate.p7b" ||
        fail mfi "corrupted cert was not replaced by bundled pair"
    cmp -s "$U/mnt/app/root/hooks/mfi/identity.pk8" "$MFI_FIX/identity.pk8" ||
        fail mfi "corrupted key was not replaced by bundled pair"
    rm -f "$T/check_mfi_real.sh"
fi

# ---- 14. 5F byte 19 USB coding check (issue #193) ----
make_unit us
E2P_USB_READ="echo 0x00000104 a4" run_install "cat $T/us" || fail usb-coding "install with usb_full failed"
grep -q "WARN: 5F coding byte 19 .*USB=usb_full" "$T/log" &&
    grep -q "carplay_activation" "$T/log" ||
    fail usb-coding "usb_full warning missing from installer output"
E2P_USB_READ="echo 0x00000104 e4" run_install "cat $T/us" || fail usb-coding "install with ipod failed"
grep -q "USB coding (5F byte 19 = 0xe4): iPod" "$T/log" ||
    fail usb-coding "ipod status line missing from installer output"
! grep -q "WARN: 5F coding byte 19" "$T/log" ||
    fail usb-coding "unexpected USB coding warning when byte 19 is iPod"

# ---- 14b. Legacy 4-byte SI migration without .carplay-stock (#175) ----
BUNDLE_DIR="$ROOT/deploy/experimental/usb_replug_recovery/bundle_mu1316_p5087"
if [ -f "$BUNDLE_DIR/payload/smartphone_integrator" ] && [ -f "$BUNDLE_DIR/stock/smartphone_integrator" ]; then
    # Case A: legacy 4-byte SI + .usb-replug-stock, NO .carplay-stock -> install -> reinstall -> both uninstalls
    for uninst_kind in main card; do
        make_unit us
        cp "$BUNDLE_DIR/payload/smartphone_integrator" "$U/mnt/app/eso/bin/apps/smartphone_integrator"
        cp "$BUNDLE_DIR/stock/smartphone_integrator" "$U/mnt/app/eso/bin/apps/smartphone_integrator.usb-replug-stock"
        rm -f "$U/mnt/app/eso/bin/apps/smartphone_integrator.carplay-stock"
        run_install "cat $T/us" || fail si-legacy-bundle "install ($uninst_kind) failed"
        cmp -s "$U/mnt/app/eso/bin/apps/smartphone_integrator.carplay-stock" "$BUNDLE_DIR/stock/smartphone_integrator" ||
            fail si-legacy-bundle ".carplay-stock is not pure stock ($uninst_kind)"
        run_install "cat $T/us" || fail si-legacy-bundle "reinstall ($uninst_kind) failed"
        if [ "$uninst_kind" = main ]; then
            E2P_READ="cat $T/us" CARPLAY_SAVE_WAIT=0 CARPLAY_MICROPYTHON="$MP" "$SH" "$T/mod/custom.sh" uninstall > "$T/log" 2>&1 ||
                fail si-legacy-bundle "main uninstall failed"
        else
            run_uninstall "cat $T/us" || fail si-legacy-bundle "card uninstall failed"
        fi
        cmp -s "$U/mnt/app/eso/bin/apps/smartphone_integrator" "$BUNDLE_DIR/stock/smartphone_integrator" ||
            fail si-legacy-bundle "restored SI is not exact pure stock ($uninst_kind)"
    done

    # Case B: legacy 4-byte SI with NO .carplay-stock AND NO .usb-replug-stock -> lossless stock recovery
    make_unit us
    cp "$BUNDLE_DIR/payload/smartphone_integrator" "$U/mnt/app/eso/bin/apps/smartphone_integrator"
    rm -f "$U/mnt/app/eso/bin/apps/smartphone_integrator.carplay-stock" "$U/mnt/app/eso/bin/apps/smartphone_integrator.usb-replug-stock"
    run_install "cat $T/us" || fail si-legacy-nobak "install without any backup failed"
    cmp -s "$U/mnt/app/eso/bin/apps/smartphone_integrator.carplay-stock" "$BUNDLE_DIR/stock/smartphone_integrator" ||
        fail si-legacy-nobak "reconstructed .carplay-stock is not exact pure stock"
    run_install "cat $T/us" || fail si-legacy-nobak "reinstall failed"
    run_uninstall "cat $T/us" || fail si-legacy-nobak "card uninstall failed"
    cmp -s "$U/mnt/app/eso/bin/apps/smartphone_integrator" "$BUNDLE_DIR/stock/smartphone_integrator" ||
        fail si-legacy-nobak "restored SI is not exact pure stock"

    # Case C: already Round-2 full SI without any backup -> preflight must refuse cleanly
    make_unit us
    cp "$ROOT/deploy/smartphone_integrator/smartphone_integrator" "$U/mnt/app/eso/bin/apps/smartphone_integrator"
    rm -f "$U/mnt/app/eso/bin/apps/smartphone_integrator.carplay-stock" "$U/mnt/app/eso/bin/apps/smartphone_integrator.usb-replug-stock"
    if run_install "cat $T/us"; then
        fail si-full-nobak "install wrongly accepted unbacked-up full SI"
    fi
    grep -q "already modified without a verifiable stock backup" "$T/log" ||
        fail si-full-nobak "missing preflight refusal message"
    [ ! -e "$U/mnt/app/eso/bin/apps/smartphone_integrator.carplay-stock" ] ||
        fail si-full-nobak "refused install created .carplay-stock"

    # Case D: HEAD-era legacy 4-byte .carplay-stock + wireless launcher -> auto-repaired on install & both uninstalls
    for action_kind in install main card; do
        make_unit us
        run_install "cat $T/us" || fail si-legacy-bak "seed install ($action_kind) failed"
        cp "$BUNDLE_DIR/payload/smartphone_integrator" "$U/mnt/app/eso/bin/apps/smartphone_integrator.carplay-stock"
        if [ "$action_kind" = install ]; then
            run_install "cat $T/us" || fail si-legacy-bak "install repair failed"
            cmp -s "$U/mnt/app/eso/bin/apps/smartphone_integrator.carplay-stock" "$BUNDLE_DIR/stock/smartphone_integrator" ||
                fail si-legacy-bak "repaired .carplay-stock is not pure stock"
        elif [ "$action_kind" = main ]; then
            E2P_READ="cat $T/us" CARPLAY_SAVE_WAIT=0 CARPLAY_MICROPYTHON="$MP" "$SH" "$T/mod/custom.sh" uninstall > "$T/log" 2>&1 ||
                fail si-legacy-bak "main uninstall repair failed"
            cmp -s "$U/mnt/app/eso/bin/apps/smartphone_integrator" "$BUNDLE_DIR/stock/smartphone_integrator" ||
                fail si-legacy-bak "main uninstall did not restore exact pure stock"
        else
            run_uninstall "cat $T/us" || fail si-legacy-bak "card uninstall repair failed"
            cmp -s "$U/mnt/app/eso/bin/apps/smartphone_integrator" "$BUNDLE_DIR/stock/smartphone_integrator" ||
                fail si-legacy-bak "card uninstall did not restore exact pure stock"
        fi
    done

    # Case E: Symlinked live SI or .usb-replug-stock refused at preflight
    make_unit us
    mv "$U/mnt/app/eso/bin/apps/smartphone_integrator" "$U/mnt/app/eso/bin/apps/smartphone_integrator.orig"
    ln -s "$U/mnt/app/eso/bin/apps/smartphone_integrator.orig" "$U/mnt/app/eso/bin/apps/smartphone_integrator"
    if run_install "cat $T/us"; then
        fail si-symlink "install wrongly accepted symlinked live SI"
    fi
    make_unit us
    cp "$ROOT/deploy/smartphone_integrator/smartphone_integrator" "$U/mnt/app/eso/bin/apps/smartphone_integrator"
    ln -s "$BUNDLE_DIR/stock/smartphone_integrator" "$U/mnt/app/eso/bin/apps/smartphone_integrator.usb-replug-stock"
    if run_install "cat $T/us"; then
        fail si-symlink "install wrongly accepted symlinked .usb-replug-stock"
    fi
fi

# Verify release ZIP archives have flat mod/ at root (no outer *_MoreIncredibleBash wrapper)
STAMP=$(sed -n 's/^stamp=//p' "$MOD/carplay/build_info.txt")
if [ -n "$STAMP" ] && [ -f "$ROOT/build/install_${STAMP}.zip" ]; then
    python3 - "$ROOT/build" "$STAMP" <<'PYZIP'
import sys, zipfile
from pathlib import Path
bdir, stamp = Path(sys.argv[1]), sys.argv[2]
for kind in ("install", "uninstall", "logging"):
    zp = bdir / f"{kind}_{stamp}.zip"
    assert zp.is_file(), f"missing {zp}"
    with zipfile.ZipFile(zp) as z:
        names = z.namelist()
    assert "mod/custom.sh" in names and "mod/command.sh" in names, (kind, names[:10])
    if kind == "install":
        assert "mod/carplay/installer_wifi.sh" in names and "mod/wifi.txt" not in names
    assert all(n.startswith("mod/") for n in names), (kind, [n for n in names if not n.startswith("mod/")][:5])
PYZIP
elif [ "${CARPLAY_REQUIRE_FIRMWARE_TESTS:-0}" = 1 ]; then
    fail archives "missing release stamp or archive"
fi

echo "Unified full M.I.B. wireless+wired installer/uninstaller E2E ($SH): PASS"
