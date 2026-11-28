#!/bin/bash
# End-to-end verification of the unified full M.I.B. package (wired + wireless):
#   1) Fresh MU1316 P5087 install (stock btstack/SI/pf/boot.sh, NO rc.local)
#   2) Idempotent upgrade re-run on already-installed wireless unit
#   3) Standalone uninstall_MoreIncredibleBash back to byte-exact stock
#   4) Pre-existing custom rc.local preserved across install + uninstall
#   5) Upgrade from legacy wired-only install (already-widened PF + re-arm SI)
#   6) Non-MU1316 firmware (CN K1004) skips wireless cleanly and keeps wired CarPlay
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
PKG_OUT=${PKG_OUT:-$ROOT/build/install_wireless}
MOD=$PKG_OUT/install_MoreIncredibleBash/mod
UMOD=$PKG_OUT/uninstall_MoreIncredibleBash/mod

US_APP=${CARPLAY_US_APP:-$ROOT/../../Firmwares/HU/MU1316-MHI2Q_US_AUG22_P5087-JTB-07426.03.1811930398/advanced/MU1316-appimg}
CN_DIR=${CARPLAY_CN_DIR:-$ROOT/build/profile-audit/CN_K1004}
NCM_STOCK=$ROOT/deploy/experimental/usb_replug_recovery/bundle_mu1316_p5087/stock
PF_STOCK=$ROOT/deploy/pf/stock
MCD_STOCK=$ROOT/mcd/mcd.conf.stock
MP=$(command -v micropython || command -v python3)
SH=$(command -v mksh || command -v ksh || command -v bash)

[ -f "$MOD/custom.sh" ] && [ -f "$UMOD/custom.sh" ] && [ -d "$MOD/carplay/wireless" ] || {
    echo "FAIL: missing staged wireless package at $PKG_OUT (run prepare_install.sh build/wireless)"
    exit 1
}
[ -f "$US_APP/eso/bin/apps/btstack" ] && [ -f "$US_APP/eso/bin/apps/smartphone_integrator" ] && [ -d "$CN_DIR" ] || {
    echo "SKIP (missing stock MU1316-appimg or CN_K1004 fixtures)"
    exit 0
}

T=$(mktemp -d)
trap '[ -n "${KEEP:-}" ] && echo "kept $T" || rm -rf "$T"' EXIT
fail() { echo "FAIL ($1): $2"; tail -n 60 "$T/log" 2>/dev/null || true; exit 1; }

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
             "$U/tmp"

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
        ER_AUDIT=/tmp/fw_audit/ER_P5092
        ER_DIR="$ROOT/build/profile-audit/ER_P5092"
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
        printf 'foreign-cn-btstack\n' > "$U/mnt/app/eso/bin/apps/btstack"
        cp "$CN_DIR/smartphone_integrator" "$U/mnt/app/eso/bin/apps/smartphone_integrator"
        cp "$CN_DIR/libairplay.so" "$U/mnt/app/eso/lib/libairplay.so"
        cp "$CN_DIR/devnp-mrvl_wlan-sdiorm.so" "$U/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so"
        if [ -f /tmp/fw_audit/CN_K1004/io-pkt-v6-hc ]; then
            cp /tmp/fw_audit/CN_K1004/io-pkt-v6-hc "$U/sbin/io-pkt-v6-hc"
        else
            cp "$US_APP/armle/sbin/io-pkt-v6-hc" "$U/sbin/io-pkt-v6-hc"
        fi
        cp "$CN_DIR/mcd" "$U/mnt/app/armle/usr/sbin/mcd"
        cp "$CN_DIR/deva-ctrl-qc.so" "$U/mnt/app/armle/lib/dll/deva-ctrl-qc.so"
    fi

    cp -R "$MOD" "$T/mod"
    cp -R "$UMOD" "$T/umod"
    sed -e "/carlife_active/!s#/tmp/#$U/tmp/#g" \
        -e "s#/mnt/#$U/mnt/#g" \
        -e "s#WIFI_STACK=/sbin/#WIFI_STACK=$U/sbin/#" \
        -e "s#dest=/\${f\#./}#dest=$U/\${f\#./}#" \
        "$MOD/custom.sh" > "$T/mod/custom.sh"
    sed -e "s#/tmp/#$U/tmp/#g" \
        -e "s#/mnt/#$U/mnt/#g" \
        "$UMOD/custom.sh" > "$T/umod/custom.sh"
    chmod 755 "$T/mod/custom.sh" "$T/umod/custom.sh"
}

run_install() {
    (
        umask 000
        CARPLAY_SAVE_WAIT=0 CARPLAY_MICROPYTHON=$MP E2P_READ="$1" \
            E2P_AMP_READ="${2:-echo 0x000000fc 02}" \
            "$SH" "$T/mod/custom.sh" install
    ) > "$T/log" 2>&1
}

run_uninstall() {
    CARPLAY_SAVE_WAIT=0 CARPLAY_MICROPYTHON=$MP \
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
cmp -s "$U/mnt/app/root/si-wireless/libsi_adapter.so" "$MOD/carplay/wireless/si_stage2/libsi_adapter.so" || fail fresh "wireless SI adapter missing"
grep -a -q 'MWLX' "$U/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so" || fail fresh "Wi-Fi driver missing MWLX payload"
cmp -s "$U/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so.carplay-stock" "$US_APP/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so" || fail fresh "Wi-Fi stock backup wrong"
[ "$(cmp -l "$U/mnt/app/eso/lib/libdm_modMain.so" "$US_APP/eso/lib/libdm_modMain.so" | wc -l | tr -d ' ')" = 4 ] ||
    fail fresh "libdm_modMain.so did not get the 4 differing bytes of the GLES2 SRC_OVER patch"
cmp -s "$U/mnt/app/eso/lib/libdm_modMain.so.carplay-stock" "$US_APP/eso/lib/libdm_modMain.so" ||
    fail fresh "libdm_modMain.so stock backup wrong"
for h in libcarplay_hook.so libcarplay_apac.so wireless-daemon dio_owner_exec wireless_runtime \
         mdns_probe wireless_autoconf carplay_startup.sh \
         wireless_si_runtime.sh pf_reload_wireless.sh rc_local_manage.sh; do
    [ -x "$U/mnt/app/root/hooks/$h" ] || fail fresh "missing executable hook $h"
done
# one hook (bridge merged), one daemon name, settings only under /mnt/persist/carplay
for h in libdio_receiver_bridge.so mhi2q-wireless-daemon mhi2q-wireless-daemon.conf mhi2q_mdns_probe wireless_carplay.env; do
    [ ! -e "$U/mnt/app/root/hooks/$h" ] || fail fresh "legacy $h installed"
done
[ ! -e "$MOD/carplay/wireless/hooks/libdio_receiver_bridge.so" ] || fail fresh "kit still ships the separate bridge"
grep -q 'wireless-daemon' "$U/mnt/app/root/hooks/wireless_si_runtime.sh" &&
    ! grep -q 'mhi2q-wireless-daemon\|\$H/wireless_carplay.env' "$U/mnt/app/root/hooks/wireless_si_runtime.sh" ||
    fail fresh "wireless_si_runtime.sh still uses the legacy daemon name or hooks env"
grep -qx 'export AUDIO_EXTERNAL_AMP=1' "$U/mnt/app/root/hooks/carplay_startup.sh" || fail fresh "gate_audio did not run on wireless carplay_startup.sh"
grep -q 'CARPLAY_DIO_OWNER_CLAIMED' "$U/mnt/app/root/hooks/carplay_startup.sh" || fail fresh "carplay_startup.sh is not wireless-capable"
[ -d "$U/mnt/persist/carplay/pairing" ] || fail fresh "pairing dir missing"
[ "$(stat -c '%a' "$U/mnt/persist/carplay")" = "700" ] || fail fresh "persist dir mode != 700"
[ "$(stat -c '%a' "$U/mnt/persist/carplay/pairing")" = "700" ] || fail fresh "pairing dir mode != 700 (pairing_sdk rejects group/other bits)"
[ -x "$U/mnt/app/root/rc.local" ] || fail fresh "rc.local not created"
[ -f "$U/mnt/app/root/rc.local.carplay-created" ] || fail fresh "rc.local.carplay-created marker missing"
grep -q 'wireless_si_runtime.sh' "$U/mnt/app/root/rc.local" || fail fresh "rc.local missing wireless block"
grep -q 'pf_reload_wireless.sh' "$U/mnt/app/root/rc.local" || fail fresh "rc.local missing pf reload"
grep -q 'rc.local' "$U/mnt/system/etc/boot/boot.sh" || fail fresh "boot.sh not hooked"
cmp -s "$U/mnt/system/etc/boot/boot.sh.carplay-stock" "$STOCK_BOOT" || fail fresh "boot.sh.carplay-stock backup wrong"
for profile in pf.conf pf.ecm0.conf pf.mlan0.conf pf.ppp0.conf; do
    cmp -s "$U/mnt/system/etc/$profile" "$ROOT/wireless/firewall/out/$profile" ||
        fail fresh "pf $profile does not match reviewed wireless/firewall/out/$profile"
    cmp -s "$U/mnt/system/etc/$profile.carplay-stock" "$PF_STOCK/$profile" ||
        fail fresh "pf $profile stock backup wrong"
done

# ---- 2. Idempotent upgrade re-run (over the leftovers of an older kit) ----
for h in libdio_receiver_bridge.so mhi2q-wireless-daemon mhi2q-wireless-daemon.conf mhi2q_mdns_probe; do
    printf 'legacy\n' > "$U/mnt/app/root/hooks/$h"
done
printf "export CP_IE_INDEX='2'\n" > "$U/mnt/app/root/hooks/wireless_carplay.env"
# Simulate legacy /mnt/app/root/si-wireless-stage2 directory from older kit
mkdir -p "$U/mnt/app/root/si-wireless-stage2"
printf 'legacy\n' > "$U/mnt/app/root/si-wireless-stage2/libsi_adapter.so"
# Simulate legacy /mnt/persist/mhi2q-carplay pairing + policy + loose 0777 mode
rm -rf "$U/mnt/persist/carplay"
mkdir -p "$U/mnt/persist/mhi2q-carplay/pairing"
printf 'paired-phone\n' > "$U/mnt/persist/mhi2q-carplay/pairing/key1"
printf 'wireless=1\n' > "$U/mnt/persist/mhi2q-carplay/wireless_policy.conf"
chmod 777 "$U/mnt/persist/mhi2q-carplay" "$U/mnt/persist/mhi2q-carplay/pairing"
# Simulate legacy mhi2q-wireless-carplay-autostart markers in rc.local
sed -i 's/wireless-carplay-autostart/mhi2q-wireless-carplay-autostart/g' "$U/mnt/app/root/rc.local"
# Simulate an older grafted btstack + older med_out wireless pf.conf (exact live-HU upgrade shape)
printf 'older-pre-diag-btstack-graft\n' > "$U/mnt/app/eso/bin/apps/btstack"
for profile in pf.conf pf.ecm0.conf pf.mlan0.conf pf.ppp0.conf; do
    sed -e 's#port { 6030:6031, 6100, 7000:7001, 7100 } keep state allow-opts queue(video_out, video_ack)#port { 6030:6031, 6100, 6200, 7000:7001, 7100 } keep state allow-opts queue(med_out, med_ack)#' \
        -e '/^pass out quick on \$wlan_if.*\(5353\|6200\)/d' \
        "$U/mnt/system/etc/$profile" > "$U/mnt/system/etc/$profile.old"
    mv -f "$U/mnt/system/etc/$profile.old" "$U/mnt/system/etc/$profile"
done
run_install "cat $T/us" || fail upgrade "re-run install failed"
[ ! -e "$U/mnt/app/root/si-wireless-stage2" ] || fail upgrade "legacy /mnt/app/root/si-wireless-stage2 not removed"
[ ! -e "$U/mnt/persist/mhi2q-carplay" ] || fail upgrade "legacy /mnt/persist/mhi2q-carplay not migrated away"
[ "$(cat "$U/mnt/persist/carplay/pairing/key1")" = "paired-phone" ] || fail upgrade "pairing key lost during migration"
[ "$(cat "$U/mnt/persist/carplay/wireless_policy.conf")" = "wireless=1" ] || fail upgrade "policy lost during migration"
[ "$(stat -c '%a' "$U/mnt/persist/carplay")" = "700" ] || fail upgrade "persist dir mode not tightened to 700"
[ "$(stat -c '%a' "$U/mnt/persist/carplay/pairing")" = "700" ] || fail upgrade "pairing dir mode not tightened to 700"
grep -a -q 'BTGX' "$U/mnt/app/eso/bin/apps/btstack" || fail upgrade "older btstack graft not upgraded"
for h in libdio_receiver_bridge.so mhi2q-wireless-daemon mhi2q-wireless-daemon.conf mhi2q_mdns_probe wireless_carplay.env; do
    [ ! -e "$U/mnt/app/root/hooks/$h" ] || fail upgrade "stale $h not removed"
done
[ -x "$U/mnt/app/root/hooks/wireless-daemon" ] || fail upgrade "wireless-daemon missing after upgrade"
[ -x "$U/mnt/app/root/hooks/mdns_probe" ] || fail upgrade "mdns_probe missing after upgrade"
grep -qx "export CP_IE_INDEX='2'" "$U/mnt/persist/carplay/wireless_carplay.env" ||
    fail upgrade "legacy hooks env not migrated to persist"
# a later upgrade must never overwrite the persisted settings with a stray hooks copy
printf "export CP_IE_INDEX='3'\n" > "$U/mnt/app/root/hooks/wireless_carplay.env"
run_install "cat $T/us" || fail upgrade "third install failed"
grep -qx "export CP_IE_INDEX='2'" "$U/mnt/persist/carplay/wireless_carplay.env" &&
    [ ! -e "$U/mnt/app/root/hooks/wireless_carplay.env" ] || fail upgrade "persisted settings overwritten by hooks copy"
grep -q "already has the wireless SI launcher" "$T/log" || fail upgrade "patch_si did not recognize si_startup"
grep -q "already has GLES2 SRC_OVER alpha blend" "$T/log" || fail upgrade "patch_displaymanager not idempotent"
cmp -s "$U/mnt/app/eso/lib/libdm_modMain.so.carplay-stock" "$US_APP/eso/lib/libdm_modMain.so" || fail upgrade "libdm_modMain.so backup clobbered"
cmp -s "$U/mnt/app/eso/bin/apps/btstack.carplay-stock" "$US_APP/eso/bin/apps/btstack" || fail upgrade "btstack backup clobbered"
cmp -s "$U/mnt/app/eso/bin/apps/smartphone_integrator.carplay-stock" "$US_APP/eso/bin/apps/smartphone_integrator" || fail upgrade "SI backup clobbered"
! grep -q 'mhi2q-wireless-carplay-autostart' "$U/mnt/app/root/rc.local" || fail upgrade "legacy rc.local markers left behind"
[ "$(grep -c 'wireless-carplay-autostart' "$U/mnt/app/root/rc.local")" = 2 ] || fail upgrade "duplicate rc.local markers"
[ "$(grep -c 'rc.local' "$U/mnt/system/etc/boot/boot.sh")" = 1 ] || fail upgrade "duplicate boot.sh hook"
for profile in pf.conf pf.ecm0.conf pf.mlan0.conf pf.ppp0.conf; do
    cmp -s "$U/mnt/system/etc/$profile" "$ROOT/wireless/firewall/out/$profile" || fail upgrade "pf $profile changed on re-run"
done

# ---- 3. Standalone uninstall back to byte-exact stock (also clears older kits' names) ----
for h in libdio_receiver_bridge.so mhi2q-wireless-daemon mhi2q-wireless-daemon.conf mhi2q_mdns_probe wireless_carplay.env; do
    printf 'legacy\n' > "$U/mnt/app/root/hooks/$h"
done
mkdir -p "$U/mnt/persist/mhi2q-carplay"
run_uninstall || fail uninstall "uninstall failed"
for h in wireless-daemon mdns_probe libdio_receiver_bridge.so mhi2q-wireless-daemon mhi2q-wireless-daemon.conf mhi2q_mdns_probe wireless_carplay.env; do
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

# ---- 5. Upgrade from legacy wired-only install ----
make_unit us
cp "$U/mnt/app/eso/bin/apps/smartphone_integrator" "$U/mnt/app/eso/bin/apps/smartphone_integrator.carplay-stock"
cp "$ROOT/deploy/smartphone_integrator/smartphone_integrator" "$U/mnt/app/eso/bin/apps/smartphone_integrator"
for profile in pf.conf pf.ecm0.conf pf.mlan0.conf pf.ppp0.conf; do
    cp "$U/mnt/system/etc/$profile" "$U/mnt/system/etc/$profile.carplay-stock"
    cp "$ROOT/deploy/pf/patched/$profile" "$U/mnt/system/etc/$profile"
done
run_install "cat $T/us" || fail wired-upgrade "upgrade from wired failed"
cmp -s "$U/mnt/app/eso/bin/apps/smartphone_integrator" "$MOD/carplay/wireless/si_startup" || fail wired-upgrade "SI not upgraded to si_startup"
cmp -s "$U/mnt/app/eso/bin/apps/smartphone_integrator.carplay-stock" "$US_APP/eso/bin/apps/smartphone_integrator" || fail wired-upgrade "stock SI backup lost"
for profile in pf.conf pf.ecm0.conf pf.mlan0.conf pf.ppp0.conf; do
    cmp -s "$U/mnt/system/etc/$profile" "$ROOT/wireless/firewall/out/$profile" || fail wired-upgrade "pf $profile not upgraded to wireless"
    cmp -s "$U/mnt/system/etc/$profile.carplay-stock" "$PF_STOCK/$profile" || fail wired-upgrade "pf stock backup lost"
done

# ---- 6. ER P5092 (MU1329) full wireless + Wi-Fi + wired install & uninstall ----
make_unit er
run_install "cat $T/er" || fail er-p5092 "ER P5092 install failed"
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
cmp -s "$U/mnt/app/eso/bin/apps/smartphone_integrator" "$ROOT/build/profile-audit/ER_P5092/smartphone_integrator" || fail er-p5092-uninstall "ER SI not restored"
cmp -s "$U/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so" "$ROOT/build/profile-audit/ER_P5092/devnp-mrvl_wlan-sdiorm.so" || fail er-p5092-uninstall "ER Wi-Fi not restored"
cmp -s "$U/mnt/system/etc/boot/boot.sh" "$STOCK_BOOT" || fail er-p5092-uninstall "ER boot.sh not restored"
[ ! -e "$U/mnt/app/root/rc.local" ] || fail er-p5092-uninstall "ER rc.local not removed"

# ---- 7. CN K1004 (MU1003): Wi-Fi patches dynamically; wireless skips cleanly (libairplay != 210.81) ----
make_unit cn
run_install "cat $T/cn" || fail cn-fallback "CN install failed"
grep -q 'wireless CarPlay skipped' "$T/log" || fail cn-fallback "no wireless skip warning"
grep -qx 'foreign-cn-btstack' "$U/mnt/app/eso/bin/apps/btstack" || fail cn-fallback "CN btstack touched"
[ ! -e "$U/mnt/app/root/rc.local" ] || fail cn-fallback "rc.local created on CN"
cmp -s "$U/mnt/system/etc/boot/boot.sh" "$STOCK_BOOT" || fail cn-fallback "boot.sh touched on CN"
[ ! -e "$U/mnt/app/root/hooks/wireless-daemon" ] || fail cn-fallback "wireless daemon installed on CN"
[ -f "$U/mnt/app/eso/hmi/lsd/jars/carplay_hook_cn.jar" ] || fail cn-fallback "CN jar missing"
grep -a -q 'MWLX' "$U/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so" || fail cn-fallback "CN Wi-Fi driver not dynamically patched"
for profile in pf.conf pf.ecm0.conf pf.mlan0.conf pf.ppp0.conf; do
    grep -q ' 6030:6032,' "$U/mnt/system/etc/$profile" || fail cn-fallback "wired PF rule missing on CN"
    ! grep -q 'Wireless CarPlay on the local access point' "$U/mnt/system/etc/$profile" || fail cn-fallback "wireless PF rule leaked on CN"
done
run_uninstall || fail cn-uninstall "CN uninstall failed"
cmp -s "$U/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so" "$CN_DIR/devnp-mrvl_wlan-sdiorm.so" || fail cn-uninstall "CN Wi-Fi not restored"

echo "Unified full M.I.B. wireless+wired installer/uninstaller E2E ($SH): PASS"
