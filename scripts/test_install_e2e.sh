#!/bin/bash
# The whole M.I.B. installer (the staged mod/custom.sh) on a fake unit built from the real
# MU1316 P5087 system files, with /mnt and /tmp redirected into a temp dir and the
# E2P train fed through E2P_READ.  Checks: the firmware gate (only Audi MHI2Q proceeds,
# nothing is touched otherwise, also when E2P cannot be read; an unverified train is refused once,
# untouched, and installed on the second run), exactly one Java variant
# stays per E2P region (the other is removed), and the 6-channel audio path stays on only
# when the amplifier coding (E2P 0xFC, fed through E2P_AMP_READ) says external.  Needs the staged install tree
# (scripts/prepare_install.sh) and the unpacked firmware; skips without them.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
MOD=${MOD:-$ROOT/build/release/install/mod}
UNPACKED=${CARPLAY_UNPACKED_ROOT:-$ROOT/../../Tools/mhi2q-qemu/out/unpacked}
FW=$UNPACKED/MHI2Q_US_AUG22_P5087_MU1316/qnx6/MMX2QC/efs-sys/10/default/system
APP_SI=qnx6/MMX2QC/app/10/default/app/eso/bin/apps/smartphone_integrator
US_SI=$UNPACKED/MHI2Q_US_AUG22_P5087_MU1316/$APP_SI
APP_AIRPLAY=qnx6/MMX2QC/app/10/default/app/eso/lib/libairplay.so
US_AIRPLAY=$UNPACKED/MHI2Q_US_AUG22_P5087_MU1316/$APP_AIRPLAY
CN_AIRPLAY=$UNPACKED/MHI2Q_CN_AUG22_K1004_MU1003_4M0906961EG/$APP_AIRPLAY
CN_SI=$UNPACKED/MHI2Q_CN_AUG22_K1004_MU1003_4M0906961EG/$APP_SI
APP_DEVA=qnx6/MMX2QC/app/10/default/app/armle/lib/dll/deva-ctrl-qc.so
US_DEVA=$UNPACKED/MHI2Q_US_AUG22_P5087_MU1316/$APP_DEVA
CN_DEVA=$UNPACKED/MHI2Q_CN_AUG22_K1004_MU1003_4M0906961EG/$APP_DEVA
CN_WIFI=$UNPACKED/MHI2Q_CN_AUG22_K1004_MU1003_4M0906961EG/qnx6/MMX2QC/app/10/default/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so
CN_STACK=$UNPACKED/MHI2Q_CN_AUG22_K1004_MU1003_4M0906961EG/qnx6/MMX2QC/app/10/default/app/armle/sbin/io-pkt-v6-hc
[ -f "$MOD/custom.sh" ] && [ -d "$FW" ] && [ -f "$US_SI" ] && [ -f "$CN_SI" ] ||
    { echo "SKIP (no staged install tree or unpacked P5087/K1004)"; exit "${CARPLAY_REQUIRE_FIRMWARE_TESTS:-0}"; }
MP=$(command -v micropython || command -v python3)
SH=$(command -v mksh || command -v ksh) || { echo "FAIL: installer test requires mksh or ksh" >&2; exit 1; }
T=$(mktemp -d); trap '[ -n "${KEEP:-}" ] && echo "kept $T" || rm -rf "$T"' EXIT
JARS=mnt/app/eso/hmi/lsd/jars
fail() { echo "FAIL ($1): $2"; sed -n '1,60p' "$T/log"; exit 1; }

# E2P dumps as modifyE2P prints them (0x19 = 25 bytes, as M.I.B. reads 0x3A0: the train, NUL-padded)
e2p() { printf '0x000003a0 '; { printf '%s' "$1"; head -c $((25 - ${#1})) /dev/zero; } | od -An -tx1 | tr -s ' \n' ' '; echo; }

unit() {   # unit [stock SI file] [stock deva size]: a fresh fake unit, BOTH jars left over from an older install
    U=$T/u; rm -rf "$U" "$T/mod"; mkdir -p "$U/$JARS" "$U/mnt/app/eso/bin/apps" "$U/mnt/app/armle/lib/dll" \
        "$U/sbin" "$U/mnt/app/armle/usr/sbin" "$U/mnt/app/root/hooks" "$U/mnt/app/eso/lib" "$U/mnt/system/etc/scripts" "$U/mnt/system/etc/eso/production" "$U/tmp" "$U/ramdisk"
    cp "$FW/etc/eso/production/smartphone_integrator.json" "$FW/etc/eso/production/dio_manager.json" "$U/mnt/system/etc/eso/production/"
    cp "$FW"/etc/pf.*conf "$FW/etc/usblauncher_otg.lua" "$U/mnt/system/etc/"
    cp "$FW/etc/scripts/startncm.sh" "$FW/etc/scripts/stopncm.sh" "$U/mnt/system/etc/scripts/"
    cp "${1:-$US_SI}" "$U/mnt/app/eso/bin/apps/smartphone_integrator"
    cp "${3:-$US_AIRPLAY}" "$U/mnt/app/eso/lib/libairplay.so"
    cp "$ROOT/deploy/wifi/runtime/stock.so" "$U/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so"
    cp "$UNPACKED/MHI2Q_US_AUG22_P5087_MU1316/qnx6/MMX2QC/app/10/default/app/armle/sbin/io-pkt-v6-hc" "$U/sbin/io-pkt-v6-hc"
    cp "$UNPACKED/MHI2Q_US_AUG22_P5087_MU1316/qnx6/MMX2QC/app/10/default/app/armle/usr/sbin/mcd" "$U/mnt/app/armle/usr/sbin/mcd"
    cp "$FW/etc/mcd.conf" "$U/mnt/system/etc/mcd.conf"
    cp "${2:-$US_DEVA}" "$U/mnt/app/armle/lib/dll/deva-ctrl-qc.so"
    echo old > "$U/$JARS/carplay_hook.jar"; echo old > "$U/$JARS/carplay_hook_cn.jar"
    cp -R "$MOD" "$T/mod"
    # the installer, carplay.env and startup are sources: test the checked-in ones, binaries come from the stage
    cp "$ROOT/deploy/smartphone_integrator/carplay.env" "$T/mod/carplay/root/mnt/app/root/hooks/carplay.env"
    cp "$ROOT/deploy/smartphone_integrator/carplay_startup.sh" "$T/mod/carplay/root/mnt/app/root/hooks/carplay_startup.sh"
    cp "$ROOT/deploy/binpatch/binpatch.py" "$T/mod/carplay/"
    cp "$ROOT/deploy/binpatch/wifi_runtime.py" "$T/mod/carplay/"
    rm -f "$T/mod/carplay/root/mnt/app/eso/bin/apps/smartphone_integrator" "$T/mod/carplay/root/mnt/app/armle/lib/dll/deva-ctrl-qc.so"
    grep -Ev '/(eso/bin/apps/smartphone_integrator|armle/lib/dll/deva-ctrl-qc\.so)$' "$MOD/carplay/manifest.txt" > "$T/mod/carplay/manifest.txt"
    grep -qx './mnt/app/root/hooks/carplay.env' "$T/mod/carplay/manifest.txt" || echo './mnt/app/root/hooks/carplay.env' >> "$T/mod/carplay/manifest.txt"
    sed -e "s#/mnt/#@UNIT@/mnt/#g" \
        -e "s#WIFI_STACK=/sbin/#WIFI_STACK=@UNIT@/sbin/#" -e "s#dest=/\${f\#./}#dest=@UNIT@/\${f\#./}#" -e "/carlife_active/!s#/tmp/#@UNIT@/tmp/#g" -e "s#/ramdisk/#@UNIT@/ramdisk/#g" -e "s#@UNIT@#$U#g" "$ROOT/install_MoreIncredibleBash/mod/custom.sh" > "$T/mod/custom.sh"
    grep -q "dest=$U/" "$T/mod/custom.sh" || { echo "FAIL: harness could not redirect the install root"; exit 1; }
}
run() { CARPLAY_SAVE_WAIT=0 CARPLAY_MICROPYTHON=$MP E2P_READ="$1" E2P_AMP_READ="${2:-echo 0x000000fc 02}" E2P_USB_READ="${E2P_USB_READ:-echo 0x00000104 e4}" "$SH" "$T/mod/custom.sh" install > "$T/log" 2>&1; }
spatial() { "$SH" -c ". '$U/mnt/app/root/hooks/carplay.env'; echo export AUDIO_SPATIAL=\$AUDIO_SPATIAL"; }
# exactly one profile line in carplay.env, derived AUDIO_EXTERNAL_AMP matches, and startup stays pristine
amp_policy() {
    want_mode=internal; [ "$1" = 1 ] && want_mode=external
    [ "$(grep '^export AUDIO_AMP_MODE=' "$U/mnt/app/root/hooks/carplay.env")" = "export AUDIO_AMP_MODE=$want_mode" ] &&
    [ "$("$SH" -c ". '$U/mnt/app/root/hooks/carplay.env'; echo \$AUDIO_EXTERNAL_AMP")" = "$1" ] &&
    cmp -s "$U/mnt/app/root/hooks/carplay_startup.sh" "$ROOT/deploy/smartphone_integrator/carplay_startup.sh"
}
check_wifi_runtime() {
    local rc=0
    "$MP" -X heapsize=16M "$T/mod/carplay/wifi_runtime.py" check "$T/mod/carplay/wifi/runtime" \
        "$W" "$U/sbin/io-pkt-v6-hc" > "$T/wifi-check" || rc=$?
    [ "$rc" = 3 ] && grep -aq MWLX "$W" && cmp -s "$W.carplay-stock" "$1" && ! cmp -s "$W" "$1"
}
has() { [ -f "$U/$JARS/$1" ] && ! grep -qx old "$U/$JARS/$1"; }

e2p MHI2Q_US_AUG22_P5087 > "$T/us"; e2p MHI2Q_CN_AUG22_K1004 > "$T/cn"
e2p MHI2Q_JP_AUG22_P1017 > "$T/jp"; e2p MHI2Q_KR_AUG22_P5000 > "$T/kr"
e2p MHI2_ER_VWG13_P4521 > "$T/vw"; e2p MHI2Q_ER_POG24_P5000 > "$T/po"; e2p MHI2Q_US_AUG22_P4246 > "$T/old"

unit; run "cat $T/us" || fail us "install failed"
grep -q 'Firmware: MHI2Q_US_AUG22_P5087 (platform MHI2Q, region US, brand AU)' "$T/log" || fail us "train not read"
has carplay_hook.jar && [ ! -e "$U/$JARS/carplay_hook_cn.jar" ] || fail us "want only carplay_hook.jar"
grep -q DONE "$T/log" || fail us "no DONE"
cmp -s "$U/mnt/app/eso/bin/apps/smartphone_integrator" "$ROOT/deploy/smartphone_integrator/smartphone_integrator" &&
    cmp -s "$U/mnt/app/eso/bin/apps/smartphone_integrator.carplay-stock" "$US_SI" || fail us "SI not patched in place"
W=$U/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so
cp "$W" "$T/wifi-first"
run "cat $T/us" && cmp -s "$U/mnt/app/eso/bin/apps/smartphone_integrator" "$ROOT/deploy/smartphone_integrator/smartphone_integrator" &&
    cmp -s "$U/mnt/app/eso/bin/apps/smartphone_integrator.carplay-stock" "$US_SI" || fail us-again "reinstall changed the SI or its stock copy"

check_wifi_runtime "$ROOT/deploy/wifi/runtime/stock.so" && cmp -s "$W" "$T/wifi-first" ||
    fail wifi "dynamic runtime missing or changed on reinstall"
for profile in pf.conf pf.ecm0.conf pf.mlan0.conf pf.ppp0.conf; do
    grep -q ' 6030:6032,' "$U/mnt/system/etc/$profile" || fail pf-ports "required AltScreen/audio ports missing"
done
cmp -s "$U/mnt/app/armle/usr/sbin/mcd" "$ROOT/mcd/mcd.custom" || fail mcd "detector patch missing"
cmp -s "$U/mnt/system/etc/mcd.conf" "$ROOT/mcd/mcd.conf.custom" || fail mcd "priority patch missing"
# An old card must not reinstall the retired IP/QoS marker or watcher.
PF_STAGE=$T/mod/carplay/root/mnt/app/root/hooks
cp "$T/mod/carplay/manifest.txt" "$T/static-manifest"
echo 1 > "$PF_STAGE/carplay_pf_dynamic.enabled"
printf '#!/bin/sh\nexit 0\n' > "$PF_STAGE/carplay_pf_watch"
printf '%s\n' './mnt/app/root/hooks/carplay_pf_dynamic.enabled' './mnt/app/root/hooks/carplay_pf_watch' >> "$T/mod/carplay/manifest.txt"
run "cat $T/us" || fail pf-dynamic "old-card compatibility install failed"
[ ! -e "$U/mnt/app/root/hooks/carplay_pf_dynamic.enabled" ] && [ ! -e "$U/mnt/app/root/hooks/carplay_pf_watch" ] || fail pf-retired "retired QoS updater installed from old card"
rm "$PF_STAGE/carplay_pf_dynamic.enabled" "$PF_STAGE/carplay_pf_watch"
cp "$T/static-manifest" "$T/mod/carplay/manifest.txt"
run "cat $T/us" || fail pf-static "static reinstall failed"
[ ! -e "$U/mnt/app/root/hooks/carplay_pf_dynamic.enabled" ] && [ ! -e "$U/mnt/app/root/hooks/carplay_pf_watch" ] || fail pf-static "stale dynamic updater retained"
# Decoder library install is byte-exact, keeps the original across reinstall,
# and uninstall restores that original rather than deleting a firmware library.
LIB=mnt/app/eso/lib/libairplay.so
check_decoder() {
    python3 - "$1" "$U/$LIB" "$2" "$3" "$4" <<'PY'
import sys
from pathlib import Path
expected = bytearray(Path(sys.argv[1]).read_bytes())
present, feed, depth = (int(s, 0) for s in sys.argv[3:])
assert expected[present] == expected[feed] == depth
expected[present] = expected[feed] = 2
assert Path(sys.argv[2]).read_bytes() == expected
PY
}
check_decoder "$US_AIRPLAY" 0x8c694 0x8c6f4 4 || fail decoder "wrong queue patch"
cmp -s "$U/$LIB.carplay-stock" "$US_AIRPLAY" || fail decoder "original backup changed"
cp "$U/$LIB" "$T/decoder-installed"
E2P_READ="cat $T/us" CARPLAY_SAVE_WAIT=0 CARPLAY_MICROPYTHON=$MP "$SH" "$T/mod/custom.sh" uninstall > "$T/log" 2>&1 || fail decoder "uninstall failed"
cmp -s "$U/$LIB" "$US_AIRPLAY" && [ ! -e "$U/$LIB.carplay-stock" ] || fail decoder "uninstall did not restore original"
run "cat $T/us" || fail decoder "reinstall after uninstall failed"
cmp -s "$U/$LIB" "$T/decoder-installed" || fail decoder "reinstall differs"
# Restore the original reinstall log for existing idempotence assertions below.
run "cat $T/us" || fail decoder "second reinstall failed"

# usblauncher_otg.lua: only its two NCM command lines are patched - stock, an older fence of ours
# (start line only) and the current one all end as the payload; a file without the lines is left alone
LUA=mnt/system/etc/usblauncher_otg.lua; PAY=$MOD/carplay/ncm/payload/usblauncher_otg.lua
cmp -s "$U/$LUA" "$PAY" && cmp -s "$U/$LUA.carplay-stock" "$FW/etc/usblauncher_otg.lua" || fail lua-stock "stock lua not fenced or backup wrong"
cmp -s "$U/$LUA" "$PAY" && grep -q "$LUA already fenced" "$T/log" || fail lua-again "reinstall changed the fenced lua"
unit; sed 's#iopkt_instance)$#iopkt_instance .. " $(busno) $(devno) $(iface)")#' "$FW/etc/usblauncher_otg.lua" > "$U/$LUA"
cmp -s "$U/$LUA" "$FW/etc/usblauncher_otg.lua" && fail lua-old "harness: the older fence equals the stock"
run "cat $T/us" || fail lua-old "install failed"
cmp -s "$U/$LUA" "$PAY" && cmp -s "$U/$LUA.carplay-stock" "$FW/etc/usblauncher_otg.lua" || fail lua-old "older fence not brought to the payload or backup not the stock"
unit; grep -v 'startncm.sh' "$FW/etc/usblauncher_otg.lua" > "$U/$LUA"; cp "$U/$LUA" "$T/lua.before"
run "cat $T/us" || fail lua-unknown "install failed"
cmp -s "$U/$LUA" "$T/lua.before" && [ ! -e "$U/$LUA.carplay-stock" ] && grep -q 'its fence skipped' "$T/log" || fail lua-unknown "an unknown lua was touched"

# amplifier gate: only an external amp (E2P 0xFC = 02) keeps the 6-channel path
spatial | grep -qx 'export AUDIO_SPATIAL=1' && grep -q 'Amplifier: external' "$T/log" || fail amp-ext "external amp lost AUDIO_SPATIAL=1"
amp_policy 1 || fail amp-ext "external amp not exported as AUDIO_EXTERNAL_AMP=1 in carplay.env"
unit; run "cat $T/us" "echo 0x000000fc 01" || fail amp-int "install failed"
spatial | grep -qx 'export AUDIO_SPATIAL=0' && grep -q 'Amplifier: internal' "$T/log" || fail amp-int "internal amp kept the 6-channel path"
amp_policy 0 || fail amp-int "internal amp not exported as AUDIO_EXTERNAL_AMP=0"
unit; run "cat $T/us" false || fail amp-none "install failed"
spatial | grep -qx 'export AUDIO_SPATIAL=0' && grep -q 'amplifier coding unreadable' "$T/log" || fail amp-none "unreadable coding kept the 6-channel path"
amp_policy 0 || fail amp-none "unreadable coding not exported as AUDIO_EXTERNAL_AMP=0"

unit "$CN_SI" "$CN_DEVA" "$CN_AIRPLAY"
cp "$CN_WIFI" "$U/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so"
cp "$CN_STACK" "$U/sbin/io-pkt-v6-hc"
run "cat $T/cn" || fail cn "install failed"
check_decoder "$CN_AIRPLAY" 0x8c0ac 0x8c10c 16 || fail decoder-cn "wrong queue patch"
cmp -s "$U/$LIB.carplay-stock" "$CN_AIRPLAY" || fail decoder-cn "original backup changed"
check_wifi_runtime "$CN_WIFI" ||
    fail wifi-cn "CN runtime missing or stock backup wrong"
grep -q 'region CN, brand AU' "$T/log" || fail cn "train not read"
[ "$(cmp -l "$U/mnt/app/eso/bin/apps/smartphone_integrator" "$CN_SI" | wc -l | tr -d ' ')" = 4 ] &&
    [ -f "$U/mnt/app/eso/bin/apps/smartphone_integrator.carplay-stock" ] || fail cn "CN SI not patched in place"
[ "$(cmp -l "$U/mnt/app/armle/lib/dll/deva-ctrl-qc.so" "$CN_DEVA" | wc -l | tr -d ' ')" = 140 ] &&
    cmp -s "$U/mnt/app/armle/lib/dll/deva-ctrl-qc.so.carplay-stock" "$CN_DEVA" &&
    spatial | grep -qx 'export AUDIO_SPATIAL=1' || fail cn "CN deva not patched in place or 5.1 off"
has carplay_hook_cn.jar && [ ! -e "$U/$JARS/carplay_hook.jar" ] || fail cn "want only carplay_hook_cn.jar"

unit; run "cat $T/jp" || fail jp "install failed"
has carplay_hook.jar && [ ! -e "$U/$JARS/carplay_hook_cn.jar" ] || fail jp "JP: want carplay_hook.jar"

unit; mkdir "$U/mnt/app/root/mibsi"
run "cat $T/us" || fail mibsi-empty "an empty MIBSI directory blocked installation"
grep -q 'DONE' "$T/log" && [ ! -e "$U/tmp/carplay_foreign_mod_ok" ] ||
    fail mibsi-empty "unexpected foreign-mod warning"

# another CarPlay mod on the unit (MIBSI, the yuedizhibo AltScreen, mibr): the first run only
# warns and changes nothing, the second installs
for mod in mnt/app/root/mibsi/version mnt/app/eso/lib/libmhi2qcarplaycluster.so mnt/app/root/carplay-altscreen \
           mnt/app/root/hooks/libaltscreen111_mhi2q.so mnt/app/mibr-carplay111.noadvertise; do
    unit; mkdir -p "$U/${mod%/*}"
    case $mod in */carplay-altscreen) mkdir "$U/$mod" ;; *) : > "$U/$mod" ;; esac
    cp -R "$U" "$T/before"
    run "cat $T/us" && fail "$mod" "installer did not stop on another CarPlay mod"
    grep -q 'ANOTHER CARPLAY MOD IS INSTALLED' "$T/log" && grep -q 'RUN THE INSTALL AGAIN' "$T/log" || fail "$mod" "no warning"
    rm "$U/tmp/carplay_foreign_mod_ok" || fail "$mod" "no marker"
    diff -r "$T/before" "$U" > /dev/null || fail "$mod" "the unit was changed"
    rm -rf "$T/before"; : > "$U/tmp/carplay_foreign_mod_ok"
    run "cat $T/us" || fail "$mod" "second run failed"
    grep -q 'another CarPlay mod is installed (.*) - installing anyway' "$T/log" && grep -q DONE "$T/log" || fail "$mod" "second run did not install"
done

# an unverified train (an older US one, or KR): the first run only warns, the second installs
for f in old kr; do
    unit; cp -R "$U" "$T/before"
    run "cat $T/$f" && fail $f "installer did not stop on an unverified train"
    grep -q 'IS NOT VERIFIED WITH THIS PATCH' "$T/log" && grep -q 'RUN THE INSTALL AGAIN' "$T/log" || fail $f "no warning"
    rm "$U/tmp/carplay_unverified_fw_ok" || fail $f "no marker"
    diff -r "$T/before" "$U" > /dev/null || fail $f "the unit was changed"
    rm -rf "$T/before"; : > "$U/tmp/carplay_unverified_fw_ok"
    run "cat $T/$f" || fail $f "second run failed"
    grep -q 'not verified - installing anyway' "$T/log" && grep -q DONE "$T/log" || fail $f "second run did not install"
    check_decoder "$US_AIRPLAY" 0x8c694 0x8c6f4 4 || fail "$f" "matching decoder skipped on an unverified train"
    case $f in
    old) has carplay_hook.jar && [ ! -e "$U/$JARS/carplay_hook_cn.jar" ] || fail old "US: want carplay_hook.jar" ;;
    kr)  [ ! -e "$U/$JARS/carplay_hook.jar" ] && [ ! -e "$U/$JARS/carplay_hook_cn.jar" ] || fail kr "a jar stayed on an unverified region"
         grep -q 'no Java patch is installed' "$T/log" || fail kr "no Java warning" ;;
    esac
done

for brand in vw po none; do
    unit; cp -R "$U" "$T/before"
    if [ $brand = none ]; then run false && fail none "installer did not stop without E2P"
        grep -q 'could not read the firmware version' "$T/log" || fail none "no refusal message"
    else run "cat $T/$brand" && fail $brand "installer did not stop"
        grep -q 'Audi MHI2Q units only' "$T/log" || fail $brand "no refusal message"; fi
    diff -r "$T/before" "$U" > /dev/null || fail $brand "the unit was changed"
    rm -rf "$T/before"
done


# Unknown Wi-Fi components skip only Wi-Fi. A conflicting backup blocks the install.
for issue in unknown-stack missing-stack unknown-driver stale-backup; do
    unit
    W=$U/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so
    case $issue in
        unknown-stack) echo changed > "$U/sbin/io-pkt-v6-hc" ;;
        missing-stack) rm "$U/sbin/io-pkt-v6-hc" ;;
        unknown-driver) echo future-runtime > "$W" ;;
        stale-backup) echo stale-backup > "$W.carplay-stock" ;;
    esac
    cp -R "$U" "$T/before"
    if [ "$issue" = stale-backup ]; then
        run "cat $T/us" && fail "$issue" "unsafe install did not stop"
        diff -r "$T/before" "$U" >/dev/null || fail "$issue" "preflight changed unit files"
    else
        run "cat $T/us" || fail "$issue" "wired install failed"
        cmp -s "$W" "$T/before/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so" &&
            [ ! -e "$W.carplay-stock" ] && has carplay_hook.jar || fail "$issue" "unsafe Wi-Fi change"
    fi
    rm -rf "$T/before"
done
# Stale saved SI/MCD/DEVA/decoder inputs may never replace a newer current file.
unit
for F in mnt/app/armle/usr/sbin/mcd mnt/app/armle/lib/dll/deva-ctrl-qc.so mnt/app/eso/lib/libairplay.so; do
    cp "$U/$F" "$U/$F.carplay-stock"; echo future-current > "$U/$F"
done
run "cat $T/us" || fail current-input "install failed"
for F in mnt/app/armle/usr/sbin/mcd mnt/app/armle/lib/dll/deva-ctrl-qc.so mnt/app/eso/lib/libairplay.so; do
    grep -qx future-current "$U/$F" || fail current-input "stale backup downgraded $F"
done

# Even legacy backups without a recorded train must not overwrite newer SI.
unit "$CN_SI"
cp "$US_SI" "$U/mnt/app/eso/bin/apps/smartphone_integrator.carplay-stock"
cp -R "$U" "$T/before"
run "cat $T/cn" && fail current-input "accepted stale SI backup"
grep -q "cannot verify stock backup" "$T/log" || fail current-input "unexpected refusal"
diff -r "$T/before" "$U" >/dev/null || fail current-input "changed unit on refusal"
rm -rf "$T/before"

# Legacy pre-MWLX Wi-Fi driver (MHI2Q-2026-10-29 / 11-04) upgrades cleanly over matching stock backup (#241),
# while the same legacy driver over a mismatched (CN) backup or saved as .carplay-stock is refused untouched.
unit
W=$U/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so
cp "$W" "$W.carplay-stock"
cp "$ROOT/deploy/wifi/runtime/driver.so" "$W"
run "cat $T/us" || fail legacy-wifi "upgrade over legacy pre-MWLX Wi-Fi driver failed"
check_wifi_runtime "$ROOT/deploy/wifi/runtime/stock.so" || fail legacy-wifi "legacy Wi-Fi driver not upgraded to MWLX"

for bad_wifi in wrong-backup patched-as-stock symlink-backup; do
    unit
    W=$U/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so
    if [ "$bad_wifi" = wrong-backup ]; then
        cp "$CN_WIFI" "$W.carplay-stock"
        cp "$ROOT/deploy/wifi/runtime/driver.so" "$W"
    elif [ "$bad_wifi" = patched-as-stock ]; then
        cp "$ROOT/deploy/wifi/runtime/driver.so" "$W.carplay-stock"
        cp "$ROOT/deploy/wifi/runtime/driver.so" "$W"
    else
        ln -s /nonexistent/dangling "$W.carplay-stock"
        cp "$ROOT/deploy/wifi/runtime/driver.so" "$W"
    fi
    rm -rf "$T/before"
    cp -RP "$U" "$T/before"
    run "cat $T/us" && fail "$bad_wifi" "accepted unsafe legacy Wi-Fi backup"
    grep -q "cannot verify stock backup" "$T/log" || fail "$bad_wifi" "unexpected refusal"
    diff -r --no-dereference "$T/before" "$U" >/dev/null || fail "$bad_wifi" "changed unit on refusal"
    rm -rf "$T/before"
done

echo "installer end-to-end: US/JP -> carplay_hook.jar, CN -> carplay_hook_cn.jar, SI patched in place on US and CN, NCM lua line-patched (stock/old fence/unknown), deva always replaced, other jar removed, unverified train and another CarPlay mod (MIBSI/AltScreen/mibr) refused untouched then installed on the second run, other region -> none, VW/Porsche/no E2P refused untouched, 5.1 only on an external amp ($SH) PASS"
