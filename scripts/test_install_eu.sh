#!/bin/bash
# The staged M.I.B. installer and uninstaller on a fake unit built only from the real
# EU firmware MHI2Q_ER_AUG22_P5092_MU1329 (system and app partitions, no US/CN files):
#   1) fresh install: firmware gate reads ER P5092 as verified, wired + wireless + Wi-Fi active,
#      every patched stock file keeps a byte-exact .carplay-stock copy;
#   2) re-run install: unit unchanged, backups untouched;
#   3) standalone uninstall: the whole unit back to the stock tree, byte for byte;
#   4) second uninstall is a no-op.
# Needs the staged packages (scripts/prepare_install.sh) and the unpacked P5092; skips without them.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
PKG_OUT=${PKG_OUT:-$ROOT/build/install_wireless}
MOD=$PKG_OUT/install_MoreIncredibleBash/mod
UMOD=$PKG_OUT/uninstall_MoreIncredibleBash/mod
UNPACKED=${CARPLAY_UNPACKED_ROOT:-$ROOT/../../Tools/mhi2q-qemu/out/unpacked}
ER=$UNPACKED/MHI2Q_ER_AUG22_P5092_MU1329/qnx6/MMX2QC
SYS=$ER/efs-sys/10/default/system
APP=$ER/app/10/default/app
TRAIN=MHI2Q_ER_AUG22_P5092

[ -f "$MOD/custom.sh" ] && [ -f "$UMOD/custom.sh" ] || { echo "SKIP (no staged packages in $PKG_OUT)"; exit 0; }
[ -d "$SYS/etc" ] && [ -f "$APP/eso/bin/apps/btstack" ] || { echo "SKIP (no unpacked P5092 at $ER)"; exit 0; }
MP=$(command -v micropython || command -v python3)
SH=$(command -v mksh || command -v ksh) || { echo "FAIL: installer test requires mksh or ksh" >&2; exit 1; }
T=$(mktemp -d); trap '[ -n "${KEEP:-}" ] && echo "kept $T" || rm -rf "$T"' EXIT
# The unit ships GNU awk and rc_local_manage.sh passes it multi-line -v values from /usr/bin;
# the BWK awk of macOS rejects them.  On macOS run this through scripts/run_linux_tests.sh.
awk -v x="$(printf 'a\nb')" 'BEGIN{}' 2>/dev/null ||
    { echo "FAIL: host awk is not GNU awk; run scripts/run_linux_tests.sh $0" >&2; exit 1; }
fail() { echo "FAIL ($1): $2"; tail -n 60 "$T/log" 2>/dev/null || true; exit 1; }
e2p() { printf '0x000003a0 '; { printf '%s' "$1"; head -c $((25 - ${#1})) /dev/zero; } | od -An -tx1 | tr -s ' \n' ' '; echo; }
e2p "$TRAIN" > "$T/er"

# unit path -> stock source
APP_FILES="
mnt/app/eso/bin/apps/btstack:$APP/eso/bin/apps/btstack
mnt/app/eso/bin/apps/smartphone_integrator:$APP/eso/bin/apps/smartphone_integrator
mnt/app/eso/lib/libairplay.so:$APP/eso/lib/libairplay.so
mnt/app/eso/lib/libdm_modMain.so:$APP/eso/lib/libdm_modMain.so
mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so:$APP/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so
mnt/app/armle/lib/dll/deva-ctrl-qc.so:$APP/armle/lib/dll/deva-ctrl-qc.so
mnt/app/armle/usr/sbin/mcd:$APP/armle/usr/sbin/mcd
sbin/io-pkt-v6-hc:$APP/armle/sbin/io-pkt-v6-hc
"
SYS_FILES="eso/production/smartphone_integrator.json eso/production/dio_manager.json
pf.conf pf.ecm0.conf pf.mlan0.conf pf.ppp0.conf usblauncher_otg.lua
scripts/startncm.sh scripts/stopncm.sh mcd.conf boot/boot.sh"

U=$T/u
make_unit() {
    rm -rf "$U" "$T/mod" "$T/umod"
    mkdir -p "$U/mnt/app/eso/hmi/lsd/jars" "$U/mnt/app/root/hooks" "$U/mnt/persist" "$U/tmp"
    for e in $APP_FILES; do
        mkdir -p "$U/$(dirname "${e%%:*}")"; cp "${e#*:}" "$U/${e%%:*}"; chmod 755 "$U/${e%%:*}"
    done
    for f in $SYS_FILES; do
        [ -f "$SYS/etc/$f" ] || fail unit "P5092 has no etc/$f"
        mkdir -p "$U/mnt/system/etc/$(dirname "$f")"; cp "$SYS/etc/$f" "$U/mnt/system/etc/$f"
    done
    cp -R "$MOD" "$T/mod"; cp -R "$UMOD" "$T/umod"
    sed -e "/carlife_active/!s#/tmp/#$U/tmp/#g" -e "s#/mnt/#$U/mnt/#g" \
        -e "s#/HBpersistence/#$U/HBpersistence/#g" -e "s#WIFI_STACK=/sbin/#WIFI_STACK=$U/sbin/#" \
        -e "s#dest=/\${f\#./}#dest=$U/\${f\#./}#" "$MOD/custom.sh" > "$T/mod/custom.sh"
    sed -e "s#/tmp/#$U/tmp/#g" -e "s#/mnt/#$U/mnt/#g" "$UMOD/custom.sh" > "$T/umod/custom.sh"
    grep -q "dest=$U/" "$T/mod/custom.sh" || fail unit "harness could not redirect the install root"
    chmod 755 "$T/mod/custom.sh" "$T/umod/custom.sh"
}
run_install() {
    ( umask 000; CARPLAY_SAVE_WAIT=0 CARPLAY_MICROPYTHON=$MP E2P_READ="cat $T/er" \
        E2P_AMP_READ="${1:-echo 0x000000fc 02}" "$SH" "$T/mod/custom.sh" install ) > "$T/log" 2>&1
}
run_uninstall() { CARPLAY_SAVE_WAIT=0 CARPLAY_MICROPYTHON=$MP "$SH" "$T/umod/custom.sh" > "$T/log" 2>&1; }
# the unit tree without volatile runtime state (tmp, logs)
tree_sum() { (cd "$U" && find mnt sbin -type f ! -path '*/tmp/*' ! -name '*.log' -print0 | sort -z | xargs -0 shasum -a 256); }

# ---- 1. Fresh install ----
make_unit
tree_sum > "$T/stock.sum"
run_install || fail install "install failed"
grep -q "Firmware: $TRAIN (platform MHI2Q, region ER, brand AU)" "$T/log" || fail install "train not read as ER P5092"
! grep -q 'IS NOT VERIFIED' "$T/log" || fail install "P5092 treated as unverified"
grep -q DONE "$T/log" || fail install "no DONE"
grep -q "Wireless CarPlay installed" "$T/log" || fail install "wireless did not activate"
J=$U/mnt/app/eso/hmi/lsd/jars
[ -f "$J/carplay_hook.jar" ] && [ ! -e "$J/carplay_hook_cn.jar" ] || fail install "want only carplay_hook.jar"
for e in $APP_FILES; do
    f=$U/${e%%:*}; src=${e#*:}
    case ${e%%:*} in sbin/io-pkt-v6-hc) cmp -s "$f" "$src" || fail install "io-pkt-v6-hc changed"; continue ;; esac
    ! cmp -s "$f" "$src" || fail install "${e%%:*} not patched"
    cmp -s "$f.carplay-stock" "$src" || fail install "${e%%:*}.carplay-stock is not the stock file"
done
grep -a -q BTGX "$U/mnt/app/eso/bin/apps/btstack" || fail install "btstack missing BTGX graft"
cmp -s "$U/mnt/app/eso/bin/apps/smartphone_integrator" "$MOD/carplay/wireless/si_startup" || fail install "si_startup not installed"
grep -a -q SIHX "$U/mnt/app/root/si-wireless/smartphone_integrator" || fail install "wireless SI missing SIHX"
grep -a -q MWLX "$U/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so" || fail install "Wi-Fi driver missing MWLX"
grep -qx 'airplay210-profile 1' "$U/mnt/app/root/hooks/airplay210.profile" || fail install "receiver profile missing"
for p in pf.conf pf.ecm0.conf pf.mlan0.conf pf.ppp0.conf; do
    grep -q ' 6030:6032,' "$U/mnt/system/etc/$p" || fail install "$p lacks AltScreen/audio ports"
done
[ -x "$U/mnt/app/root/rc.local" ] && grep -q rc.local "$U/mnt/system/etc/boot/boot.sh" || fail install "autostart missing"
cmp -s "$U/mnt/system/etc/boot/boot.sh.carplay-stock" "$SYS/etc/boot/boot.sh" || fail install "boot.sh backup wrong"
grep -qx 'export AUDIO_AMP_MODE=external' "$U/mnt/app/root/hooks/carplay.env" || fail install "external amp not set"

# ---- 2. Re-run install changes nothing ----
tree_sum > "$T/installed.sum"
run_install || fail rerun "re-run install failed"
grep -q DONE "$T/log" || fail rerun "no DONE"
tree_sum > "$T/rerun.sum"
diff "$T/installed.sum" "$T/rerun.sum" > "$T/rerun.diff" || { cat "$T/rerun.diff"; fail rerun "re-run changed the unit"; }

# ---- 3. Uninstall restores the stock unit byte for byte ----
run_uninstall || fail uninstall "uninstall failed"
tree_sum > "$T/after.sum"
diff "$T/stock.sum" "$T/after.sum" > "$T/uninstall.diff" || { cat "$T/uninstall.diff"; fail uninstall "unit differs from stock"; }
[ ! -e "$U/mnt/app/root/si-wireless" ] && [ ! -e "$U/mnt/app/root/rc.local" ] && [ ! -e "$U/mnt/persist/carplay" ] ||
    fail uninstall "wireless dirs or rc.local left behind"
[ -z "$(find "$U/mnt/app/root/hooks" -type f 2>/dev/null)" ] || fail uninstall "hooks left behind"

# ---- 4. Second uninstall is a no-op ----
run_uninstall || fail uninstall-again "second uninstall failed"
tree_sum > "$T/after2.sum"
cmp -s "$T/after.sum" "$T/after2.sum" || fail uninstall-again "second uninstall changed the unit"

echo "installer EU $TRAIN (MU1329): verified train, wired + wireless + Wi-Fi installed with stock backups, idempotent re-run, uninstall back to byte-exact stock ($SH) PASS"
