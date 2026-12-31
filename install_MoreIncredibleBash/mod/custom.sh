#!/bin/sh
# M.I.B. -> Advanced Settings -> Run Custom Script.
# QNX 6.5 /bin/sh is ksh (pdksh) - stays inside its portable subset.
#
# Architecture:
#   1. Static owned files (hooks, .so, .jar, carplay.env, static startup scripts)
#      are installed atomically from carplay/root -> "/".
#   2. System files & firmware binaries are ALWAYS backed up once to <file>.carplay-stock
#      and patched cleanly from that stock source into <file>.carplay-new.$$ before
#      atomic rename. Re-running is idempotent; uninstall restores every .carplay-stock.
#   3. All runtime env knobs live in /mnt/app/root/hooks/carplay.env; startup scripts
#      are static and never mutated by the installer.
# Copyright (c) 2026 LuKa (@LuKa_dev)
set -u
PATH=/proc/boot:/bin:/usr/bin:/usr/sbin:/sbin:/mnt/app/armle/bin:/mnt/app/armle/usr/bin
export PATH
unset LD_PRELOAD

case $0 in */*) D=${0%/*} ;; *) D=. ;; esac
D=$(cd "$D" && pwd) || exit 1

# GEM runs on MMX; forward a manual RCC launch once.
if [ ! -d /mnt/app/eso/hmi/lsd ] && [ -d /net/mmx/mnt/app/eso/hmi/lsd ]; then
    exec on -f mmx /bin/sh "$D/custom.sh" ${1+"$@"}
fi

RES=$D/carplay
ROOT=$RES/root
ACTION=${1:-install}
[ -d "$ROOT" ] || { echo "no payload tree at $ROOT"; exit 1; }

# ---- Paths -------------------------------------------------------------------
ENV_FILE=/mnt/app/root/hooks/carplay.env
CFG=/mnt/system/etc/eso/production/smartphone_integrator.json
DIO=/mnt/system/etc/eso/production/dio_manager.json
MEDIA_CFG=/mnt/system/etc/eso/production/medialauncher.json
LANG_ZIP=/mnt/app/eso/hmi/lsd/jars/lang_data.zip
SI_BIN=/mnt/app/eso/bin/apps/smartphone_integrator
BT_BIN=/mnt/app/eso/bin/apps/btstack
AIRPLAY_LIB=/mnt/app/eso/lib/libairplay.so
DM_LIB=/mnt/app/eso/lib/libdm_modMain.so
DEVA_LIB=/mnt/app/armle/lib/dll/deva-ctrl-qc.so
ACDB_FILE=/mnt/system/etc/acdb/mmx2_8064/Speaker_cal.acdb
MCD_BIN=/mnt/app/armle/usr/sbin/mcd
MCD_CONF=/mnt/system/etc/mcd.conf
WIFI_SO=/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so
WIFI_STACK=/sbin/io-pkt-v6-hc
PROFILES="pf.conf pf.ecm0.conf pf.mlan0.conf pf.ppp0.conf"
NCM_SCRIPTS="/mnt/system/etc/scripts/startncm.sh /mnt/system/etc/scripts/stopncm.sh"
NCM_LUA=/mnt/system/etc/usblauncher_otg.lua
OTG_CLEANUP=/mnt/app/root/hooks/carplay_ncm_cleanup.sh

SI_WIRELESS_DIR=/mnt/app/root/si-wireless
RC_LOCAL=/mnt/app/root/rc.local
BOOT_SH=/mnt/system/etc/boot/boot.sh
WIRELESS_DIR=/mnt/persist/carplay
WIRELESS_PAIRING_DIR=$WIRELESS_DIR/pairing
WIRELESS_ENV=$WIRELESS_DIR/wireless_carplay.env
AIRPLAY_PROFILE=/mnt/app/root/hooks/airplay210.profile
MFI_DIR=/mnt/app/root/hooks/mfi
WIRELESS_ACTIVE=0

OLD_FW_MARK=/tmp/carplay_unverified_fw_ok
FOREIGN_MARK=/tmp/carplay_foreign_mod_ok

STOCK_BACKUPS="
$SI_BIN
$BT_BIN
$AIRPLAY_LIB
$DM_LIB
$DEVA_LIB
$ACDB_FILE
$MCD_BIN
$MCD_CONF
$CFG
$DIO
$MEDIA_CFG
$LANG_ZIP
$WIFI_SO
$NCM_SCRIPTS
$NCM_LUA
/mnt/system/etc/pf.conf
/mnt/system/etc/pf.ecm0.conf
/mnt/system/etc/pf.mlan0.conf
/mnt/system/etc/pf.ppp0.conf
"

# ---- Core primitives ---------------------------------------------------------
mode_for() {
    case $1 in
        *.so|*.so.*|*.sh)                     echo 755 ;;
        */maneuver_render|*/altscreen_render) echo 755 ;;
        */eso/bin/apps/*)                     echo 755 ;;
        *)                                    echo 644 ;;
    esac
}

count_char() {
    n=0; rest=$1
    while :; do
        case $rest in *"$2"*) rest=${rest#*"$2"}; n=$((n+1)) ;; *) break ;; esac
    done
    echo "$n"
}

same_text() { [ -f "$1" ] && [ -f "$2" ] && [ "$(cat "$1")" = "$(cat "$2")" ]; }

backup_once() {
    [ -e "$2" ] && return 0
    _btmp=$2.tmp.$$
    cp -p "$1" "$_btmp" && mv -f "$_btmp" "$2" || { rm -f "$_btmp"; echo "FAILED backup $2"; return 1; }
}

install_one() {
    src=$1; dst=$2; mode=$3; dir=${dst%/*}
    mkdir -p "$dir" || { echo "FAILED mkdir $dir"; return 1; }
    tmp=$dst.carplay-new.$$
    cp -p "$src" "$tmp" && chmod "$mode" "$tmp" && mv -f "$tmp" "$dst" ||
        { rm -f "$tmp"; echo "FAILED install $dst"; return 1; }
}

# Activate a staged temp file over $dst after ensuring $dst.carplay-stock exists.
commit_patched() {
    tmp=$1; dst=$2; mode=$3
    backup_once "$dst" "$dst.carplay-stock" || { rm -f "$tmp"; return 1; }
    chmod "$mode" "$tmp" && mv -f "$tmp" "$dst" || { rm -f "$tmp"; echo "FAILED activate $dst"; return 1; }
}

# Clean stock input for text config patches: always read .carplay-stock when present.
stock_text_src() {
    if [ -f "$1.carplay-stock" ]; then echo "$1.carplay-stock"; else echo "$1"; fi
}

STOCK_TRAIN=/mnt/app/root/.carplay-stock-train
STOCK_TMP=/tmp/
APP_DIR=/mnt/app/
ETC_DIR=/mnt/system/etc/
RUN_DIR=/ramdisk/
. "$RES/stock_guard.sh" || exit 1

E2P_AMP_READ=${E2P_AMP_READ:-"on -f rcc /usr/apps/modifyE2P r FC 1"}
read_amp() {
    set -- $(e2p_bytes "$E2P_AMP_READ")
    case ${1:-} in 02) AMP=external ;; 01) AMP=internal ;; *) AMP=unknown ;; esac
}

# 5F long coding starts at E2P 0xF1 (byte 11 = 0xFC amp, byte 19 = 0x104 USB config).
# Bits 6-7 of byte 19 must be 3 (iPod, 0xC0..0xFF) for stock SI to admit CarPlay.
# Strict single-byte parser: requires exit 0, address 0x104 (any zero-padding),
# and exactly one complete 2-hex-digit byte (never accepts error words like "failed").
E2P_USB_READ=${E2P_USB_READ:-"on -f rcc /usr/apps/modifyE2P r 104 1"}
read_usb_coding() {
    USB_CODING=unknown
    USB_CODING_HEX=
    _uout=/tmp/carplay_e2p_usb.$$
    $E2P_USB_READ > "$_uout" 2>/dev/null &
    _up=$!; _ui=0; _urc=0
    while kill -0 "$_up" 2>/dev/null && [ "$_ui" -lt 10 ]; do
        sleep 1 & _us=$!; wait "$_us" 2>/dev/null || true
        _ui=$((_ui + 1))
    done
    if kill -0 "$_up" 2>/dev/null; then
        kill "$_up" 2>/dev/null || true
        sleep 1
        kill -9 "$_up" 2>/dev/null || true
        wait "$_up" 2>/dev/null || true
        rm -f "$_uout"
        return 0
    fi
    wait "$_up" 2>/dev/null || _urc=$?
    if [ "$_urc" -ne 0 ]; then
        rm -f "$_uout"
        return 0
    fi
    _ufound=0
    while read -r _uaddr _ubyte _uextra; do
        case $_uaddr in
            0x*|0X*)
                _ua=${_uaddr#??}; _ua=${_ua%:}
                while :; do case $_ua in 0?*) _ua=${_ua#0} ;; *) break ;; esac; done
                case $_ua in
                    104)
                        [ -z "${_uextra:-}" ] || { _ufound=2; break; }
                        case ${_ubyte:-} in
                            [0-9a-fA-F][0-9a-fA-F])
                                USB_CODING_HEX=$_ubyte
                                _ufound=$((_ufound + 1)) ;;
                            *)
                                _ufound=2; break ;;
                        esac ;;
                esac ;;
        esac
    done < "$_uout"
    rm -f "$_uout"
    [ "$_ufound" -eq 1 ] || { USB_CODING_HEX=; return 0; }
    case $USB_CODING_HEX in
        [cCdDeEfF][0-9a-fA-F]) USB_CODING=ipod ;;
        [89aAbB][0-9a-fA-F])   USB_CODING=usb_full ;;
        [4567][0-9a-fA-F])     USB_CODING=charging_only ;;
        [0123][0-9a-fA-F])     USB_CODING=off ;;
        *)                     USB_CODING=unknown; USB_CODING_HEX= ;;
    esac
}

check_usb_coding() {
    read_usb_coding
    case $USB_CODING in
        ipod)
            echo "  USB coding (5F byte 19 = 0x$USB_CODING_HEX): iPod (USB bits OK; CarPlay bit/FEC checked by SI)" ;;
        usb_full|charging_only|off)
            echo "  WARN: 5F coding byte 19 (E2P 0x104 = 0x$USB_CODING_HEX) has USB=$USB_CODING, not iPod!"
            echo "        Stock Smartphone Integrator refuses CarPlay (even wireless) unless USB=iPod."
            echo "        Fix in GEM: M.I.B. -> patch_unit_aio -> carplay_activation -> CarPlay & Android Auto activation"
            echo "        (writes coding only; no AIO flash needed if FEC 00060800 is already present)." ;;
        *)
            echo "  USB coding (5F byte 19): unreadable (verify USB=iPod in M.I.B. if CarPlay does not launch)" ;;
    esac
}

# 5F long coding bytes 0..2 at E2P 0xF1..0xF3 (CodingImpl / CarCodingHelper):
#   byte 0 low nibble  = carBrand (1 = Audi)
#   byte 1 low nibble  = carClass, high nibble = carGeneration
#   byte 2 low nibble  = carDerivate, high nibble = carDerivateSupplement (5=S, 6=RS)
E2P_CAR_READ=${E2P_CAR_READ:-"on -f rcc /usr/apps/modifyE2P r F1 3"}
read_car_name() {
    CAR_NAME=Audi
    CAR_CODING_HEX=
    _cout=/tmp/carplay_e2p_car.$$
    $E2P_CAR_READ > "$_cout" 2>/dev/null &
    _cp=$!; _ci=0; _crc=0
    while kill -0 "$_cp" 2>/dev/null && [ "$_ci" -lt 10 ]; do
        sleep 1 & _cs=$!; wait "$_cs" 2>/dev/null || true
        _ci=$((_ci + 1))
    done
    if kill -0 "$_cp" 2>/dev/null; then
        kill "$_cp" 2>/dev/null || true
        sleep 1
        kill -9 "$_cp" 2>/dev/null || true
        wait "$_cp" 2>/dev/null || true
        rm -f "$_cout"
        return 0
    fi
    wait "$_cp" 2>/dev/null || _crc=$?
    if [ "$_crc" -ne 0 ]; then
        rm -f "$_cout"
        return 0
    fi
    _cfound=0; _cb0=; _cb1=; _cb2=
    while read -r _caddr _crest || [ -n "${_caddr:-}" ]; do
        case $_caddr in
            0x*|0X*)
                _ca=${_caddr#??}; _ca=${_ca%:}
                while :; do case $_ca in 0?*) _ca=${_ca#0} ;; *) break ;; esac; done
                case $_ca in
                    f1|F1)
                        _cn=0; _cbad=0
                        _crest=${_crest%"$(printf '\r')"}
                        for _ctok in $_crest; do
                            _ctok=${_ctok%"$(printf '\r')"}
                            while [ -n "$_ctok" ]; do
                                _cb=${_ctok%"${_ctok#??}"}
                                [ "${#_cb}" -eq 2 ] || { _cbad=1; break; }
                                _ctok=${_ctok#??}
                                case $_cb in
                                    [0-9a-fA-F][0-9a-fA-F])
                                        _cn=$((_cn + 1))
                                        case $_cn in
                                            1) _cb0=$_cb ;;
                                            2) _cb1=$_cb ;;
                                            3) _cb2=$_cb ;;
                                            *) _cbad=1; break ;;
                                        esac ;;
                                    *) _cbad=1; break ;;
                                esac
                            done
                            [ "$_cbad" -eq 0 ] || break
                        done
                        if [ "$_cbad" -eq 0 ] && [ "$_cn" -eq 3 ]; then
                            _cfound=$((_cfound + 1))
                        else
                            _cfound=2; break
                        fi ;;
                esac ;;
        esac
    done < "$_cout"
    rm -f "$_cout"
    [ "$_cfound" -eq 1 ] || return 0
    CAR_CODING_HEX="$_cb0 $_cb1 $_cb2"
    _cbrand=${_cb0#?}
    _cgen=${_cb1%?}; _ccls=${_cb1#?}
    _csub=${_cb2%?}; _cder=${_cb2#?}
    [ "$_cbrand" = 1 ] || return 0
    case "$_ccls:$_cgen:$_cder:$_csub" in
        2:7:6:5)                   CAR_NAME="Audi SQ2" ;;
        2:7:6:*)                   CAR_NAME="Audi Q2" ;;
        3:3:4:5|3:3:5:5)           CAR_NAME="Audi TTS" ;;
        3:3:4:6|3:3:5:6)           CAR_NAME="Audi TT RS" ;;
        3:3:4:*|3:3:5:*)           CAR_NAME="Audi TT" ;;
        3:7:0:5|3:7:1:5|3:7:3:5|3:7:5:5) CAR_NAME="Audi S3" ;;
        3:7:0:6|3:7:1:6|3:7:3:6|3:7:5:6) CAR_NAME="Audi RS3" ;;
        3:7:0:*|3:7:1:*|3:7:3:*|3:7:5:*) CAR_NAME="Audi A3" ;;
        3:*:6:5)                   CAR_NAME="Audi SQ3" ;;
        3:*:6:6)                   CAR_NAME="Audi RS Q3" ;;
        3:*:6:*)                   CAR_NAME="Audi Q3" ;;
        4:2:6:5)                   CAR_NAME="Audi SQ5" ;;
        4:2:6:*)                   CAR_NAME="Audi Q5" ;;
        4:9:1:5|4:9:2:5)           CAR_NAME="Audi S4" ;;
        4:9:1:6|4:9:2:6)           CAR_NAME="Audi RS4" ;;
        4:9:1:*|4:9:2:*)           CAR_NAME="Audi A4" ;;
        4:9:3:5|4:9:4:5|4:9:5:5)   CAR_NAME="Audi S5" ;;
        4:9:3:6|4:9:4:6|4:9:5:6)   CAR_NAME="Audi RS5" ;;
        4:9:3:*|4:9:4:*|4:9:5:*)   CAR_NAME="Audi A5" ;;
        5:*:1:5|5:*:2:5)           CAR_NAME="Audi S6" ;;
        5:*:1:6|5:*:2:6)           CAR_NAME="Audi RS6" ;;
        5:*:1:*|5:*:2:*)           CAR_NAME="Audi A6" ;;
        5:*:3:5)                   CAR_NAME="Audi S7" ;;
        5:*:3:6)                   CAR_NAME="Audi RS7" ;;
        5:*:3:*)                   CAR_NAME="Audi A7" ;;
        6:*:*:5)                   CAR_NAME="Audi S8" ;;
        6:*:*:*)                   CAR_NAME="Audi A8" ;;
        7:2:4:*|7:2:5:*)           CAR_NAME="Audi R8" ;;
        7:3:6:5)                   CAR_NAME="Audi SQ7" ;;
        7:3:6:*)                   CAR_NAME="Audi Q7" ;;
        7:3:3:5)                   CAR_NAME="Audi SQ8" ;;
        7:3:3:6)                   CAR_NAME="Audi RS Q8" ;;
        7:3:3:*)                   CAR_NAME="Audi Q8" ;;
    esac
}

train_field() {
    t=${TRAIN:-}; i=1
    while [ $i -lt "$1" ]; do case $t in *_*) t=${t#*_} ;; *) t= ;; esac; i=$((i+1)); done
    echo "${t%%_*}"
}

java_jar() {
    case $(train_field 2) in
        US|ER|JP) echo carplay_hook.jar ;;
        CN)       echo carplay_hook_cn.jar ;;
    esac
}

train_verified() {
    case $TRAIN in
        MHI2Q_US_AUG22_P5087|MHI2Q_US_AUG22_P5145|MHI2Q_ER_AUG22_P5092|MHI2Q_ER_AUG22_P5152|MHI2Q_JP_AUG22_P1017|MHI2Q_CN_AUG22_K1004|MHI2Q_CN_AUG22_P1002|MHI2Q_CN_AUG22_P1301|MHI2Q_CN_AUG22_P1404) return 0 ;;
    esac
    return 1
}

foreign_mods() {
    m=
    for f in /mnt/app/eso/lib/libmhi2qcarplaycluster.so /mnt/app/root/mibsi/* \
             /mnt/app/root/mibsi/.[!.]* /mnt/app/root/mibsi/..?*; do
        [ -e "$f" ] && { m="$m MIBSI"; break; }
    done
    [ -e /mnt/app/root/carplay-altscreen ] && m="$m CarPlay-AltScreen"
    for f in /mnt/app/root/hooks/libaltscreen111_mhi2q.so /mnt/app/mibr-* /mnt/app/root/hooks/mibr-*; do
        [ -e "$f" ] && { m="$m mibr"; break; }
    done
    echo "${m# }"
}

list_payload() {
    if [ -f "$RES/manifest.txt" ]; then
        : > "$2" || { echo "FAILED create $2"; return 1; }
        while IFS= read -r f || [ -n "$f" ]; do
            case $f in ''|*/._*|*/.DS_Store) continue ;; esac
            [ -f "$1/${f#./}" ] || { echo "FAILED missing payload file $f (copy mod/ again)"; rm -f "$2"; return 1; }
            printf '%s\n' "$f" >> "$2"
        done < "$RES/manifest.txt"
        [ -s "$2" ] || { echo "FAILED empty manifest"; rm -f "$2"; return 1; }
        return 0
    fi
    ( cd "$1" && find . -type f > "$2" ) 2> "$2.err"
    if [ ! -s "$2" ] || grep -v '/\.\.: Filename too long' "$2.err" | grep -q .; then
        echo "FAILED listing payload"; cat "$2.err" 2>/dev/null
        rm -f "$2" "$2.err"; return 1
    fi
    rm -f "$2.err"
}

# ---- Audio hardware profile -> carplay.env (startup scripts stay static) -----
has_amp_512_marker() {
    [ -f /net/rcc/mnt/efs-persist/SWDL/amp_512 ] || [ -f /HBpersistence/SWDL/amp_512 ]
}

gate_audio() {
    [ -n "${AMP:-}" ] || read_amp
    amp_mode=internal
    case $AMP in
        external)
            if [ "${DEVA_CHANNELS:-6}" = 8 ] &&
               { has_amp_512_marker || [ "${PREV_AMP_MODE:-}" = external_512 ]; }; then
                amp_mode=external_512
                echo "  Amplifier: external (J525 5.1.2 + 8ch deva/ACDB) -> AUDIO_AMP_MODE=external_512"
            else
                amp_mode=external
                echo "  Amplifier: external (Sound_System 2, B&O/Bose 5.1) -> AUDIO_AMP_MODE=external"
            fi ;;
        internal) echo "  Amplifier: internal (Sound_System 1) -> AUDIO_AMP_MODE=internal (rate upgrades only)" ;;
        *)
            if [ "${DEVA_CHANNELS:-6}" = 8 ] &&
               { has_amp_512_marker || [ "${PREV_AMP_MODE:-}" = external_512 ]; }; then
                amp_mode=external_512
                echo "  WARN amplifier coding unreadable - preserving AUDIO_AMP_MODE=external_512"
            else
                echo "  WARN amplifier coding unreadable -> AUDIO_AMP_MODE=internal (rate upgrades only)"
            fi ;;
    esac
    if [ "${DEVA_PATCHED:-0}" != 1 ]; then
        amp_mode=stock
        echo "  WARN deva-ctrl-qc.so is stock -> AUDIO_AMP_MODE=stock (all upgrades off)"
    fi
    sds_ext_recog=0
    [ "$(train_field 2)" = ER ] && sds_ext_recog=1
    read_car_name
    if [ -n "${CAR_CODING_HEX:-}" ]; then
        echo "  Vehicle name (5F coding 0xF1=$CAR_CODING_HEX): $CAR_NAME"
    else
        echo "  Vehicle name (5F coding 0xF1): unreadable -> $CAR_NAME"
    fi
    [ -f "$ENV_FILE" ] || { echo "  WARN no $ENV_FILE to update audio profile"; return 0; }
    tmp=$ENV_FILE.carplay-new.$$
    : > "$tmp" || { echo "FAILED create $tmp"; return 1; }
    while IFS= read -r line || [ -n "$line" ]; do
        case $line in
            "export AUDIO_AMP_MODE="*) line="export AUDIO_AMP_MODE=$amp_mode" ;;
            "export SDS_EXT_RECOGNIZER="*) line="export SDS_EXT_RECOGNIZER=$sds_ext_recog" ;;
            "export CP_VEHICLE_DISPLAY_NAME="*) line="export CP_VEHICLE_DISPLAY_NAME=\"\${CP_VEHICLE_DISPLAY_NAME:-$CAR_NAME}\"" ;;
        esac
        printf '%s\n' "$line"
    done < "$ENV_FILE" > "$tmp" || { rm -f "$tmp"; return 1; }
    [ "$(grep -c '^export AUDIO_AMP_MODE=' "$tmp")" = 1 ] ||
        { rm -f "$tmp"; echo "FAILED: missing AUDIO_AMP_MODE in $ENV_FILE"; return 1; }
    if [ "$(grep -c '^export SDS_EXT_RECOGNIZER=' "$tmp")" = 0 ]; then
        printf 'export SDS_EXT_RECOGNIZER=%s\n' "$sds_ext_recog" >> "$tmp" || { rm -f "$tmp"; return 1; }
    fi
    if [ "$(grep -c '^export CP_VEHICLE_DISPLAY_NAME=' "$tmp")" = 0 ]; then
        printf 'export CP_VEHICLE_DISPLAY_NAME="${CP_VEHICLE_DISPLAY_NAME:-%s}"\n' "$CAR_NAME" >> "$tmp" || { rm -f "$tmp"; return 1; }
    fi
    chmod 644 "$tmp" && mv -f "$tmp" "$ENV_FILE" || { rm -f "$tmp"; echo "FAILED activate $ENV_FILE"; return 1; }
}

# ---- Unified binary patch helper (binpatch.py) -------------------------------
# Checks live $dst first so a firmware update (SWDL) that replaced $dst is never
# downgraded by a stale .carplay-stock. When live $dst is our own previous patch
# of an alternate variant (e.g. deva 6ch <-> 8ch), patches cleanly from .carplay-stock.
apply_binpatch() {
    target=$1; dst=$2; mode=$3; desc=$4; alt_target=${5:-}
    find_mp || { echo "  WARN no M.I.B. micropython - $dst stays stock"; return 2; }
    [ -f "$dst" ] || { echo "  WARN no $dst"; return 2; }
    src=$dst
    if [ -n "$alt_target" ] && [ -f "$dst.carplay-stock" ]; then
        rm -f "$dst.carplay-chk"
        "$mp" -X heapsize=8M "$RES/binpatch.py" "$alt_target" "$dst" "$dst.carplay-chk" >/dev/null 2>&1; alt_rc=$?
        rm -f "$dst.carplay-chk"
        [ "$alt_rc" = 3 ] && src="$dst.carplay-stock"
    fi
    rm -f "$dst.carplay-new"
    "$mp" -X heapsize=8M "$RES/binpatch.py" "$target" "$src" "$dst.carplay-new" >/dev/null; rc=$?
    case $rc in
        0) commit_patched "$dst.carplay-new" "$dst" "$mode" || return 1
           echo "  $dst ($desc patched in)"
           return 0 ;;
        3) rm -f "$dst.carplay-new"
           echo "  $dst already has $desc"
           return 3 ;;
        *) rm -f "$dst.carplay-new"
           echo "  WARN $dst stays stock ($desc unsupported on this firmware)"
           return 2 ;;
    esac
}

apply_binpatch_opt() {
    apply_binpatch "$@"
    case $? in 0|2|3) return 0 ;; *) return 1 ;; esac
}

# Read-only preflight when SI_BIN has no .carplay-stock yet: refuse already-modified
# binaries unless a verifiable stock source (.usb-replug-stock or unique legacy 4-byte
# re-arm site) can produce a clean .carplay-stock backup.
check_si_live_preflight() {
    if [ -L "$SI_BIN" ] || [ -L "$SI_BIN.usb-replug-stock" ]; then
        echo "FAILED: refusing symlink for $SI_BIN or $SI_BIN.usb-replug-stock. Files preserved."
        return 1
    fi
    if [ -e "$SI_BIN.carplay-stock" ] || [ -L "$SI_BIN.carplay-stock" ]; then
        return 0
    fi
    [ -f "$SI_BIN" ] || return 0
    find_mp || return 0
    "$mp" -X heapsize=32M "$RES/stock_guard.py" --preflight-si "$SI_BIN" || {
        echo "FAILED: $SI_BIN is already modified without a verifiable stock backup. Files preserved."
        return 1
    }
    return 0
}

backup_si_stock() {
    [ -e "$SI_BIN.carplay-stock" ] && return 0
    if [ -L "$SI_BIN" ] || [ -L "$SI_BIN.usb-replug-stock" ]; then
        echo "FAILED backup $SI_BIN.carplay-stock (refusing symlink)"
        return 1
    fi
    find_mp || { echo "FAILED: cannot create stock backup for $SI_BIN (no micropython)"; return 1; }
    _btmp=$SI_BIN.carplay-stock.tmp.$$
    rm -f "$_btmp"
    "$mp" -X heapsize=32M "$RES/stock_guard.py" --make-si-stock "$SI_BIN" "$_btmp" &&
        chmod 755 "$_btmp" && mv -f "$_btmp" "$SI_BIN.carplay-stock" || {
        rm -f "$_btmp"
        echo "FAILED backup $SI_BIN.carplay-stock"
        return 1
    }
}

patch_si() {
    [ -f "$SI_BIN" ] || { echo "  WARN no $SI_BIN"; return 0; }
    if find_mp && [ -d "$RES/wireless" ] && [ -f "$RES/wireless_install.py" ]; then
        if "$mp" -X heapsize=8M "$RES/wireless_install.py" is-si-launcher "$RES/wireless" "$SI_BIN" >/dev/null 2>&1; then
            echo "  $SI_BIN already has the wireless SI launcher"
            return 0
        fi
    fi
    find_mp || { echo "  WARN no M.I.B. micropython - $SI_BIN stays stock"; return 0; }
    rm -f "$SI_BIN.carplay-new"
    "$mp" -X heapsize=8M "$RES/binpatch.py" smartphone_integrator "$SI_BIN" "$SI_BIN.carplay-new" >/dev/null; rc=$?
    case $rc in
        0) backup_si_stock || { rm -f "$SI_BIN.carplay-new"; return 1; }
           chmod 755 "$SI_BIN.carplay-new" && mv -f "$SI_BIN.carplay-new" "$SI_BIN" || {
               rm -f "$SI_BIN.carplay-new"; echo "FAILED activate $SI_BIN"; return 1
           }
           echo "  $SI_BIN (USB reconnect fix patched in)"
           return 0 ;;
        3) rm -f "$SI_BIN.carplay-new"
           [ -e "$SI_BIN.carplay-stock" ] || backup_si_stock || return 1
           echo "  $SI_BIN already has USB reconnect fix"
           return 0 ;;
        *) rm -f "$SI_BIN.carplay-new"
           echo "  WARN $SI_BIN stays stock (USB reconnect fix unsupported on this firmware)"
           return 0 ;;
    esac
}

patch_airplay_decoder() { apply_binpatch_opt airplay_decoder "$AIRPLAY_LIB" 755 "depth-2 decoder queues"; }
patch_mcd()             { apply_binpatch_opt mcd "$MCD_BIN" 755 "detector fan-out coalescing"; }
patch_displaymanager()  { apply_binpatch_opt displaymanager "$DM_LIB" 755 "GLES2 SRC_OVER alpha blend + KDK follow annotation"; }

# ---- deva-ctrl-qc.so + Speaker_cal.acdb (5.1 or atomic 5.1.2 pair) -----------
patch_deva() {
    DEVA_PATCHED=0
    DEVA_CHANNELS=6
    [ -n "${AMP:-}" ] || read_amp
    want_512=0
    if [ "${AMP:-}" = external ]; then
        if has_amp_512_marker; then
            want_512=1
        elif [ "${PREV_AMP_MODE:-}" = external_512 ] &&
             [ ! -d /net/rcc/mnt/efs-persist/SWDL ] && [ ! -d /HBpersistence/SWDL ]; then
            echo "  WARN SWDL directory unreachable - preserving existing external_512"
            want_512=1
        fi
    elif [ "${AMP:-}" = unknown ]; then
        if has_amp_512_marker || [ "${PREV_AMP_MODE:-}" = external_512 ]; then
            echo "  WARN amplifier coding unreadable - preserving existing 8ch 5.1.2 setup"
            want_512=1
        fi
    fi
    find_mp || {
        if [ -f "$DEVA_LIB.carplay-stock" ]; then
            DEVA_PATCHED=1
            if { [ "$want_512" = 1 ] || [ "${PREV_AMP_MODE:-}" = external_512 ]; } &&
               [ -f "$ACDB_FILE.carplay-stock" ]; then
                DEVA_CHANNELS=8
            fi
            echo "  WARN no M.I.B. micropython - $DEVA_LIB left as patched earlier (${DEVA_CHANNELS}ch)"
        else
            echo "  WARN no M.I.B. micropython - deva-ctrl-qc.so stays stock"
        fi
        return 0
    }
    [ -f "$DEVA_LIB" ] || { echo "  WARN no $DEVA_LIB"; return 0; }
    # Never silently downgrade an existing deva_512 when RCC E2P coding read fails.
    if [ "$want_512" = 0 ] && [ "${AMP:-}" = unknown ]; then
        rm -f "$DEVA_LIB.carplay-chk"
        "$mp" -X heapsize=8M "$RES/binpatch.py" deva_512 "$DEVA_LIB" "$DEVA_LIB.carplay-chk" >/dev/null 2>&1; d8_rc=$?
        rm -f "$DEVA_LIB.carplay-chk"
        if [ "$d8_rc" = 3 ]; then
            echo "  WARN amplifier coding unreadable - keeping existing 8ch deva_512"
            want_512=1
        fi
    fi

    # For 5.1.2, stage BOTH acdb_512 and deva_512 before activating either.
    if [ "$want_512" = 1 ]; then
        acdb_state=0 # 0=unavailable, 1=staged, 3=already patched
        if [ -f "$ACDB_FILE" ]; then
            acdb_src=$ACDB_FILE
            rm -f "$ACDB_FILE.carplay-new"
            "$mp" -X heapsize=8M "$RES/binpatch.py" acdb_512 "$acdb_src" "$ACDB_FILE.carplay-new" >/dev/null; acdb_rc=$?
            case $acdb_rc in
                0) acdb_state=1 ;;
                3) acdb_state=3 ;;
                *) rm -f "$ACDB_FILE.carplay-new"; echo "  WARN $ACDB_FILE patch failed (rc=$acdb_rc) - falling back to 6ch 5.1" ;;
            esac
        else
            echo "  WARN $ACDB_FILE missing - falling back to 6ch 5.1"
        fi

        if [ "$acdb_state" != 0 ]; then
            deva_src=$DEVA_LIB
            if [ -f "$DEVA_LIB.carplay-stock" ]; then
                rm -f "$DEVA_LIB.carplay-chk"
                "$mp" -X heapsize=8M "$RES/binpatch.py" deva "$DEVA_LIB" "$DEVA_LIB.carplay-chk" >/dev/null 2>&1; d6_rc=$?
                rm -f "$DEVA_LIB.carplay-chk"
                [ "$d6_rc" = 3 ] && deva_src="$DEVA_LIB.carplay-stock"
            fi
            rm -f "$DEVA_LIB.carplay-new"
            "$mp" -X heapsize=8M "$RES/binpatch.py" deva_512 "$deva_src" "$DEVA_LIB.carplay-new" >/dev/null; rc=$?
            case $rc in
                0|3)
                    if [ "$acdb_state" = 1 ]; then
                        commit_patched "$ACDB_FILE.carplay-new" "$ACDB_FILE" 644 || { rm -f "$DEVA_LIB.carplay-new"; return 1; }
                        echo "  $ACDB_FILE (dev 78 TDM 8-slot 5.1.2 patched in)"
                    else
                        echo "  $ACDB_FILE already patched (8-slot 5.1.2)"
                    fi
                    if [ "$rc" = 0 ]; then
                        if ! commit_patched "$DEVA_LIB.carplay-new" "$DEVA_LIB" 755; then
                            [ "$acdb_state" = 1 ] && [ -f "$ACDB_FILE.carplay-stock" ] && mv -f "$ACDB_FILE.carplay-stock" "$ACDB_FILE"
                            return 1
                        fi
                        echo "  $DEVA_LIB (8ch 5.1.2 PCM + 48kHz nav + 24kHz voice/calls patched in)"
                    else
                        rm -f "$DEVA_LIB.carplay-new"
                        echo "  $DEVA_LIB already patched (8ch 5.1.2 PCM)"
                    fi
                    DEVA_PATCHED=1; DEVA_CHANNELS=8
                    return 0 ;;
                *) rm -f "$ACDB_FILE.carplay-new" "$DEVA_LIB.carplay-new"
                   echo "  WARN $DEVA_LIB deva_512 failed (rc=$rc) - falling back to 6ch" ;;
            esac
        fi
    fi

    # Preflight ACDB before switching deva from 8ch to 6ch so we never leave a
    # mixed 6ch deva + 8ch ACDB pair if the ACDB backup is missing or mv fails.
    deva_was_8=0
    acdb_was_8=0
    if find_mp 2>/dev/null; then
        if [ -f "$DEVA_LIB" ]; then
            rm -f "$DEVA_LIB.carplay-chk"
            "$mp" -X heapsize=8M "$RES/binpatch.py" deva_512 "$DEVA_LIB" "$DEVA_LIB.carplay-chk" >/dev/null 2>&1
            [ $? = 3 ] && deva_was_8=1
            rm -f "$DEVA_LIB.carplay-chk"
        fi
        if [ -f "$ACDB_FILE" ]; then
            rm -f "$ACDB_FILE.carplay-chk"
            "$mp" -X heapsize=8M "$RES/binpatch.py" acdb_512 "$ACDB_FILE" "$ACDB_FILE.carplay-chk" >/dev/null 2>&1; acdb_chk=$?
            rm -f "$ACDB_FILE.carplay-chk"
            if [ "$acdb_chk" = 3 ]; then
                acdb_was_8=1
                if [ ! -f "$ACDB_FILE.carplay-stock" ]; then
                    echo "FAILED rollback: $ACDB_FILE is 8ch (5.1.2) but $ACDB_FILE.carplay-stock is missing"
                    return 1
                fi
            elif [ "$acdb_chk" != 0 ] && [ -f "$ACDB_FILE.carplay-stock" ]; then
                echo "  WARN $ACDB_FILE check returned rc=$acdb_chk; leaving ACDB untouched"
            fi
        fi
    fi
    deva_prev_tmp=
    if [ "$deva_was_8" = 1 ] && [ "$acdb_was_8" = 1 ]; then
        deva_prev_tmp=$DEVA_LIB.carplay-prev8.$$
        cp -p "$DEVA_LIB" "$deva_prev_tmp" || { rm -f "$deva_prev_tmp"; echo "FAILED rollback: could not snapshot $DEVA_LIB"; return 1; }
    fi
    apply_binpatch deva "$DEVA_LIB" 755 "6ch PCM + 48kHz nav + 24kHz voice/calls" deva_512; rc=$?
    case $rc in
        0|3) DEVA_PATCHED=1; DEVA_CHANNELS=6 ;;
        1)   [ -n "$deva_prev_tmp" ] && rm -f "$deva_prev_tmp"; return 1 ;;
        *)
            [ -n "$deva_prev_tmp" ] && rm -f "$deva_prev_tmp"
            if [ "$deva_was_8" = 1 ]; then
                echo "FAILED rollback: $DEVA_LIB stays 8ch (5.1.2) while 6ch patch failed (rc=$rc)"
                return 1
            fi ;;
    esac
    if [ "$acdb_was_8" = 1 ]; then
        if ! mv -f "$ACDB_FILE.carplay-stock" "$ACDB_FILE"; then
            [ -n "$deva_prev_tmp" ] && { mv -f "$deva_prev_tmp" "$DEVA_LIB" 2>/dev/null || rm -f "$deva_prev_tmp"; }
            echo "FAILED rollback: could not restore stock $ACDB_FILE (5.1); restored prior $DEVA_LIB"
            return 1
        fi
        echo "  restored $ACDB_FILE (5.1)"
    fi
    [ -n "$deva_prev_tmp" ] && rm -f "$deva_prev_tmp"
    return 0
}

# ---- Text configs: ALWAYS patched cleanly from .carplay-stock ----------------
patch_mcd_conf() {
    [ -f "$MCD_CONF" ] || { echo "  WARN no $MCD_CONF"; return 0; }
    src_in=$(stock_text_src "$MCD_CONF")
    tmp=$MCD_CONF.carplay-new.$$
    sed 's/^\(Priority[[:space:]]*=[[:space:]]*11\),10$/\1,3/' "$src_in" > "$tmp" || { rm -f "$tmp"; return 1; }
    if same_text "$tmp" "$MCD_CONF"; then
        rm -f "$tmp"; echo "  $MCD_CONF already at lowered detector priority"; return 0
    fi
    commit_patched "$tmp" "$MCD_CONF" 644 && echo "  $MCD_CONF (detector priority 11,10 -> 11,3)"
}

patch_json() {
    FRAG=$RES/carplay_child.json
    [ -f "$CFG" ]  || { echo "  WARN no SI config at $CFG - skipping json"; return 0; }
    [ -f "$FRAG" ] || { echo "  WARN no carplay_child.json resource - skipping json"; return 0; }
    src_in=$(stock_text_src "$CFG")
    tmp=$CFG.carplay-new.$$; : > "$tmp" || { echo "FAILED create $tmp"; return 1; }
    state=copy; hits=0; depth=0
    while IFS= read -r line || [ -n "$line" ]; do
        if [ "$state" = copy ]; then
            case $line in
                *'"otgStackCleanupScript":"/etc/scripts/stopncm.sh"'*)
                    line=${line%%/etc/scripts/stopncm.sh*}$OTG_CLEANUP${line#*/etc/scripts/stopncm.sh} ;;
                *'"carplay"'*:*)
                    set -f; set -- $line; set +f
                    compact=; for part in "$@"; do compact=$compact$part; done
                    [ "$compact" = '"carplay":{' ] || { echo "  WARN unsupported carplay layout"; rm -f "$tmp"; return 1; }
                    hits=$((hits+1)); state=skip; depth=0 ;;
            esac
            if [ "$state" = copy ]; then printf '%s\n' "$line" >> "$tmp"; continue; fi
        fi
        opens=$(count_char "$line" '{'); closes=$(count_char "$line" '}')
        depth=$((depth + opens - closes))
        if [ "$depth" -le 0 ]; then
            printf '        "carplay": ' >> "$tmp"
            cat "$FRAG" >> "$tmp"
            printf '%s\n' "${line##*\}}" >> "$tmp"
            state=copy
        fi
    done < "$src_in"
    [ "$hits" = 1 ] && [ "$state" = copy ] || { echo "  WARN expected one carplay child (hits=$hits)"; rm -f "$tmp"; return 1; }
    o=$(grep -c '"exec"' "$src_in"); n=$(grep -c '"exec"' "$tmp")
    [ "$o" = "$n" ] || { echo "  WARN SI child count changed ($o->$n)"; rm -f "$tmp"; return 1; }
    if same_text "$tmp" "$CFG"; then
        rm -f "$tmp"; echo "  SI json already up to date"; return 0
    fi
    commit_patched "$tmp" "$CFG" 644 && echo "  SI json patched (carplay child + otg cleanup)"
}

# ---- Upmix for the unit's own player (USB, SD, CD, Bluetooth audio) ----------
# medialauncher preloads libcarplay_usb_upmix.so into eso/bin/apps/media, which goes back
# to a stock start on any doubt (hook/usb_upmix/usb_upmix_start.c). It takes the "envs" of
# media_app from this file, but not "executable" and "path": those are built into it.
# A preload library that is missing stops media, so the file names it only once it is saved.
# Only with an external amplifier; mod/no_usb_upmix(.txt) on the card keeps it stock.
# media is vital to the unit: an unknown file is left alone, never half edited.
USB_UPMIX_DIR=/mnt/app/root/hooks
USB_UPMIX_STATE_DIR=/mnt/persist/carplay
patch_medialauncher() {
    [ -f "$MEDIA_CFG" ] || { echo "  no $MEDIA_CFG - USB upmix skipped"; return 0; }
    why=
    case $(sed -n 's/^export AUDIO_AMP_MODE=//p' "$ENV_FILE" 2>/dev/null) in
        external|external_512) ;; *) why="no external amplifier" ;;
    esac
    [ -s "$USB_UPMIX_DIR/libcarplay_usb_upmix.so" ] || why="library missing"
    { [ -e "$D/no_usb_upmix" ] || [ -e "$D/no_usb_upmix.txt" ]; } && why="switched off on the card"
    src_in=$(stock_text_src "$MEDIA_CFG")
    tmp=$MEDIA_CFG.carplay-new.$$
    if [ -z "$why" ]; then
        : > "$tmp" || { echo "FAILED create $tmp"; return 1; }
        in_app=0; envs=0
        while IFS= read -r line || [ -n "$line" ]; do
            case $line in
                *'"media_app":{'*) in_app=1 ;;
                *'}'*) in_app=0 ;;
                *LD_PRELOAD*) envs=9 ;;
                *'"envs":["'*'"]'*)
                    [ "$in_app" = 1 ] && envs=$((envs+1)) &&
                        line=${line%\"]*}'", "LD_PRELOAD='$USB_UPMIX_DIR/libcarplay_usb_upmix.so'"]'${line##*\"]} ;;
            esac
            printf '%s\n' "$line" >> "$tmp"
        done < "$src_in"
        [ "$envs" = 1 ] || { rm -f "$tmp"; why="medialauncher.json is not the known one"; }
    fi
    if [ -n "$why" ]; then
        if [ -f "$MEDIA_CFG.carplay-stock" ]; then
            mv -f "$MEDIA_CFG.carplay-stock" "$MEDIA_CFG" || { echo "FAILED restore $MEDIA_CFG"; return 1; }
        fi
        echo "  USB upmix off: $why"
        return 0
    fi
    mkdir -p "$USB_UPMIX_STATE_DIR" 2>/dev/null
    rm -f "$USB_UPMIX_STATE_DIR/usb_upmix_strikes" "$USB_UPMIX_STATE_DIR/usb_upmix_stock_start" \
        "$USB_UPMIX_DIR/carplay_usb_media"      # an earlier way in, never used by the unit
    if same_text "$tmp" "$MEDIA_CFG"; then
        rm -f "$tmp"; echo "  USB upmix already on"; return 0
    fi
    sync
    commit_patched "$tmp" "$MEDIA_CFG" 644 && echo "  USB upmix on (medialauncher.json)"
}

# ---- NCM fence: generation-aware startncm/stopncm + usblauncher_otg.lua ------
NCM_MARK='Generation-aware replacement for the stock MU1316'
ncm_known() {
    same_text "$1" "$RES/ncm/stock/${1##*/}" || same_text "$1" "$RES/ncm/payload/${1##*/}" ||
        grep -q "$NCM_MARK" "$1" 2>/dev/null
}
ncm_lua() {
    n_start=0; n_stop=0; block=0
    grep -q 'stopncm.sh carplay0' "$1" && block=1
    while IFS= read -r line || [ -n "$line" ]; do
        ind=${line%%[! ]*}
        case ${line#"$ind"} in
            'return ("/etc/scripts/startncm.sh " .. Device_Stack.path .. " " .. interface .. " " .. iopkt_instance)'|\
            'return ("/etc/scripts/startncm.sh " .. Device_Stack.path .. " " .. interface .. " " .. iopkt_instance .. " $(busno) $(devno) $(iface)")')
                n_start=$((n_start + 1))
                line=$ind'return ("/etc/scripts/startncm.sh " .. Device_Stack.path .. " " .. interface .. " " .. iopkt_instance .. " $(busno) $(devno) $(iface)")' ;;
            'return "/etc/scripts/stopncm.sh"')
                if [ $block = 0 ]; then
                    n_stop=$((n_stop + 1))
                    printf '%s\n%s\n%s\n%s\n%s\n' "${ind}if not posix.stat(\"/tmp/carlife_active\") then" \
                        "$ind    "'return "/etc/scripts/stopncm.sh carplay0 $(busno) $(devno) $(iface)"' \
                        "${ind}else" "$ind    "'return "/etc/scripts/stopncm.sh"' "${ind}end"
                    continue
                fi ;;
        esac
        printf '%s\n' "$line"
    done < "$1" > "$2" || return 1
    [ $n_start = 1 ] && { [ $block = 1 ] || [ $n_stop = 1 ]; }
}
# Backup from a known stock copy. The rename keeps a power cut from leaving half a backup,
# which the uninstaller would then restore.
backup_from() {
    _btmp=$2.carplay-stock.tmp.$$
    cp "$1" "$_btmp" && chmod $(mode_for "$2") "$_btmp" && sync && mv -f "$_btmp" "$2.carplay-stock" ||
        { rm -f "$_btmp"; echo "FAILED backup $2"; return 1; }
}
patch_ncm() {
    ok=1
    for dest in $NCM_SCRIPTS; do
        n=${dest##*/}
        [ -f "$RES/ncm/stock/$n" ] && [ -f "$RES/ncm/payload/$n" ] || { echo "  WARN no NCM resources - NCM scripts skipped"; ok=0; break; }
        sh -n "$RES/ncm/payload/$n" || { echo "  WARN $n on the card is damaged - NCM scripts skipped (copy mod/ again)"; ok=0; break; }
        ncm_known "$dest" || { echo "  WARN $dest is not the known stock - NCM scripts skipped (firmware differs)"; ok=0; break; }
    done
    [ $ok = 1 ] && for dest in $NCM_SCRIPTS; do
        n=${dest##*/}
        if [ ! -e "$dest.carplay-stock" ]; then
            backup_from "$RES/ncm/stock/$n" "$dest" || return 1
        fi
        if same_text "$dest" "$RES/ncm/payload/$n"; then echo "  $dest already fenced"; continue; fi
        tmp=$dest.carplay-new.$$
        cp "$RES/ncm/payload/$n" "$tmp" && chmod $(mode_for "$dest") "$tmp" && mv -f "$tmp" "$dest" ||
            { echo "FAILED install $dest"; rm -f "$tmp"; return 1; }
        echo "  $dest"
    done
    dest=$NCM_LUA; tmp=$dest.carplay-new.$$
    # Prefer clean .carplay-stock when present (repairs any prior partial edit automatically).
    { [ -f "$dest.carplay-stock" ] && ncm_lua "$dest.carplay-stock" "$tmp"; } ||
    { [ -f "$dest" ] && ncm_lua "$dest" "$tmp"; } ||
        { rm -f "$tmp"; echo "  WARN $dest has no single NCM start/stop command - its fence skipped (firmware differs)"; return 0; }
    if same_text "$tmp" "$dest"; then rm -f "$tmp"; echo "  $dest already fenced"; return 0; fi
    if [ ! -e "$dest.carplay-stock" ]; then
        src=$dest
        grep -q 'stopncm.sh carplay0' "$dest" && src=$RES/ncm/stock/${dest##*/}
        grep -q 'iopkt_instance .. " $(busno)' "$dest" && src=$RES/ncm/stock/${dest##*/}
        backup_from "$src" "$dest" || { rm -f "$tmp"; return 1; }
    fi
    chmod $(mode_for "$dest") "$tmp" && mv -f "$tmp" "$dest" || { echo "FAILED install $dest"; rm -f "$tmp"; return 1; }
    echo "  $dest (NCM commands patched)"
}

# ---- pf profiles: single clean pass from .carplay-stock ----------------------
patch_pf() {
    seen=0
    for profile in $PROFILES; do
        dst=/mnt/system/etc/$profile
        [ -f "$dst" ] || continue
        seen=$((seen+1))
        src_in=$(stock_text_src "$dst")
        add_wlan=0
        if [ "${WIRELESS_ACTIVE:-0}" = 1 ] &&
           grep -q '^# WLAN to WLAN traffic$' "$src_in" &&
           grep -q '^block in quick on \$wlan_if from any to (\$wlan_if)$' "$src_in"; then
            add_wlan=1
        fi
        tmp=$dst.carplay-new.$$; : > "$tmp"; hits=0; wlan_hits=0; skip_wlan=0
        while IFS= read -r line || [ -n "$line" ]; do
            if [ "$skip_wlan" = 1 ]; then
                case $line in
                    '# WLAN to WLAN traffic') skip_wlan=0 ;;
                    *) continue ;;
                esac
            fi
            case $line in
                '# Wireless CarPlay on the local access point'*)
                    skip_wlan=1; continue ;;
                'pass in quick on carplay0 proto tcp from any to any port {'*)
                    for tok in ' 6030,' ' 6030:6031,' ' 6030:6032,' ' 6030:6033,'; do
                        case $line in *"$tok"*) line=${line%%"$tok"*}' 6030:6032,'${line#*"$tok"}; hits=$((hits+1)); break ;; esac
                    done ;;
            esac
            if [ "$add_wlan" = 1 ] && [ "$line" = '# WLAN to WLAN traffic' ]; then
                wlan_hits=$((wlan_hits+1))
                cat <<'PFWLAN' >> "$tmp"
# Wireless CarPlay on the local access point (adapted from MH2p PF)
pass in quick on $wlan_if inet proto udp from any to 224.0.0.251 port 5353 allow-opts queue(control_out, control_ack)
pass in quick on $wlan_if inet6 proto udp from any to FF02::FB port 5353 allow-opts queue(control_out, control_ack)
pass in quick on $wlan_if proto tcp from any to ($wlan_if) port { 5000:5001, 5010, 6000:6001, 6032, 6200 } keep state allow-opts queue(control_out, control_ack)
pass in quick on $wlan_if proto tcp from any to ($wlan_if) port { 6030:6031, 6100, 7000:7001, 7100 } keep state allow-opts queue(video_out, video_ack)
pass in quick on $wlan_if proto udp from any to ($wlan_if) port { 5001, 5020, 5353, 6000:6003, 6010:6011, 6020:6021, 7010:7011, 7070:7071 } keep state allow-opts queue(audio_out, audio_ack)
pass out quick on $wlan_if inet proto udp from any to 224.0.0.251 port 5353 allow-opts queue(control_out, control_ack)
pass out quick on $wlan_if inet6 proto udp from any to FF02::FB port 5353 allow-opts queue(control_out, control_ack)
pass out quick on $wlan_if proto tcp from ($wlan_if) to any port { 5000:5001, 5010, 6000:6001, 6032, 6200, 7000:7001 } keep state allow-opts queue(control_out, control_ack)

PFWLAN
            fi
            printf '%s\n' "$line" >> "$tmp"
        done < "$src_in"
        if [ "$hits" != 1 ]; then
            echo "  WARN pf $profile: rule hits=$hits (expected 1); left as-is"; rm -f "$tmp"; continue
        fi
        if [ "$add_wlan" = 1 ] && [ "$wlan_hits" != 1 ]; then
            echo "  WARN pf $profile: WLAN anchor hits=$wlan_hits (expected 1); left as-is"; rm -f "$tmp"; continue
        fi
        if same_text "$tmp" "$dst"; then
            rm -f "$tmp"; echo "  pf $profile already up to date"; continue
        fi
        commit_patched "$tmp" "$dst" 644 || return 1
        echo "  pf $profile updated (wireless=$add_wlan)"
    done
    [ "$seen" -gt 0 ] || echo "  WARN no pf profiles found"
}

# ---- dio_manager.json: register every iAP2 ID + PASCD nmea bit ---------------
add_ids() {
    l=$1; shift
    for id in "$@"; do
        case $l in *"\"$id\""*) continue ;; esac
        head=${l%%]*}; tail=${l#*]}
        case $head in *'[') l=$head'"'$id'"]'$tail ;; *) l=$head', "'$id'"]'$tail ;; esac
    done
    printf '%s\n' "$l"
}
del_ids() {
    l=$1; shift
    for id in "$@"; do
        q="\"$id\""
        case $l in
            *", $q"*) l=${l%%", $q"*}${l#*", $q"} ;;
            *"$q, "*) l=${l%%"$q, "*}${l#*"$q, "} ;;
            *"$q"*)   l=${l%%"$q"*}${l#*"$q"} ;;
        esac
    done
    printf '%s\n' "$l"
}
DIO_SENT_IDS="0x5000 0x5002 0xAE00 0xAE02 0xFFFB 0x4154 0x4157 0x415B 0x415C 0x415D 0x415F 0x4160 0x4170 0x5200 0x5203 0xA101 0xAD00 0xAD02 0xAD03 0x10DA 0x10DC 0x10DD"
DIO_RECV_IDS="0x5001 0xAE01 0xFFFA 0xFFFC 0x4155 0x4158 0x4171 0x5201 0x5202 0x5204 0xA100 0xA102 0xAD01 0xAD04 0x10DB"
add_nmea_speed() {
    # Only the last hex digit changes. No $((0x...)): the unit's shell rejects hex numbers.
    l=$1; pre=${l%%\"nmea\":\"*}; v=${l#*\"nmea\":\"}; rest=${v#*\"}; v=${v%%\"*}
    case $v in
        0x|0x*[!0-9A-Fa-f]*) ;;
        0x*)
            d=${v#"${v%?}"}; v=${v%?}
            case $d in 0) d=8 ;; 1) d=9 ;; 2) d=A ;; 3) d=B ;; 4) d=C ;; 5) d=D ;; 6) d=E ;; 7) d=F ;; esac
            l=$pre'"nmea":"'$v$d'"'$rest ;;
    esac
    printf '%s\n' "$l"
}
patch_dio() {
    [ -f "$DIO" ] || { echo "  WARN no $DIO - route guidance will not arrive"; return 0; }
    src_in=$DIO
    [ -f "$DIO.carplay-stock" ] && src_in=$DIO.carplay-stock
    tmp=$DIO.carplay-new.$$; : > "$tmp" || { echo "FAILED create $tmp"; return 1; }
    sent=0; recv=0
    while IFS= read -r line || [ -n "$line" ]; do
        case $line in
            *'##'*) new=$line ;;
            *'"MessagesSentByAccessory":'*'['*']'*)
                sent=$((sent+1)); new=$(add_ids "$(del_ids "$line" $DIO_RECV_IDS)" $DIO_SENT_IDS) ;;
            *'"MessagesReceivedFromDevice":'*'['*']'*)
                recv=$((recv+1)); new=$(add_ids "$(del_ids "$line" $DIO_SENT_IDS)" $DIO_RECV_IDS) ;;
            *'"nmea":"0x'*)
                new=$(add_nmea_speed "$line") ;;
            *) new=$line ;;
        esac
        printf '%s\n' "$new" >> "$tmp"
    done < "$src_in"
    if [ "$sent" != 1 ] || [ "$recv" != 1 ]; then
        echo "  WARN dio_manager.json: lists sent=$sent recv=$recv (expected 1/1); left as-is"; rm -f "$tmp"; return 1
    fi
    n=0; want=0
    for id in $DIO_SENT_IDS $DIO_RECV_IDS; do want=$((want+1)); grep -q "\"$id\"" "$tmp" && n=$((n+1)); done
    [ "$n" = "$want" ] || { echo "  WARN dio_manager.json: only $n/$want IDs after edit; left as-is"; rm -f "$tmp"; return 1; }
    nmea_note=" (nmea +PASCD)"
    if ! grep -q '"nmea":"0x[0-9A-Fa-f]*[89A-Fa-f]"' "$tmp"; then
        echo "  WARN dio_manager.json: nmea PASCD bit not set (missing or unexpected nmea line)"
        nmea_note=""
    fi
    if [ "$(cat "$tmp")" = "$(cat "$DIO")" ]; then
        rm -f "$tmp"; echo "  dio_manager.json IDs already registered"; return 0
    fi
    backup_once "$DIO" "$DIO.carplay-stock" || { rm -f "$tmp"; return 1; }
    chmod 644 "$tmp" && mv -f "$tmp" "$DIO" && echo "  dio_manager.json: all hook message IDs registered$nmea_note"
}

# ---- lang_data.zip: CarPlay MMI labels (preserves foreign slots; idempotent) -
patch_lang() {
    find_mp || { echo "  WARN no M.I.B. micropython - CarPlay settings rows will have NO labels"; return 0; }
    [ -f "$LANG_ZIP" ] || { echo "  WARN no $LANG_ZIP - CarPlay settings rows will have NO labels"; return 0; }
    backup_once "$LANG_ZIP" "$LANG_ZIP.carplay-stock" || return 0
    rm -f "$LANG_ZIP.carplay-new"
    if "$mp" -X heapsize=32M "$RES/carplay_lang.py" "$LANG_ZIP" || "$mp" "$RES/carplay_lang.py" "$LANG_ZIP"; then
        chmod 644 "$LANG_ZIP" 2>/dev/null || true
    else
        rm -f "$LANG_ZIP.carplay-new"
        chmod 644 "$LANG_ZIP" 2>/dev/null || true
        echo "  WARN CarPlay texts not added - settings rows will have NO labels"
    fi
}

# ---- Wi-Fi runtime latency patcher -------------------------------------------
wifi_runtime_action() {
    [ -f "$WIFI_SO" ] || { echo "  WARN no $WIFI_SO; Wi-Fi skipped"; return 0; }
    find_mp || { echo "  FAILED no MicroPython for verified Wi-Fi operation"; return 1; }
    [ -f "$RES/wifi_runtime.py" ] || { echo "  FAILED missing verified Wi-Fi helper"; return 1; }
    "$mp" -X heapsize=16M "$RES/wifi_runtime.py" "$1" "$RES/wifi/runtime" "$WIFI_SO" "$WIFI_STACK"; rc=$?
    case $rc in 0|3|4) return 0 ;; *) echo "  FAILED verified Wi-Fi operation; file preserved"; return 1 ;; esac
}
patch_wifi() { wifi_runtime_action install; }

# ---- Optional imported MFi identity for hub-less units (/mnt/app/root/hooks/mfi)
MFI_LIB_PATH=/mnt/app/root/lib-target:/eso/lib:/mnt/app/usr/lib:/mnt/app/armle/lib:/mnt/app/armle/lib/dll:/mnt/app/armle/usr/lib

# Sets MFI_CHIP=present | absent | unknown.
probe_hardware_mfi() {
    MFI_CHIP=unknown
    if [ -n "${CARPLAY_MFI_PROBE:-}" ]; then
        "$CARPLAY_MFI_PROBE" --probe-mfi >/dev/null 2>&1; _prc=$?
        if [ "$_prc" -eq 0 ]; then
            MFI_CHIP=present
        elif [ "$_prc" -eq 1 ]; then
            MFI_CHIP=absent
        fi
        return 0
    fi
    [ "$(uname -s 2>/dev/null)" = QNX ] || return 0
    _wd=
    for _c in /mnt/app/root/hooks/wireless-daemon "$RES/wireless/hooks/wireless-daemon"; do
        [ -x "$_c" ] && { _wd=$_c; break; }
    done
    [ -n "$_wd" ] || return 0
    LD_LIBRARY_PATH="$MFI_LIB_PATH" "$_wd" --probe-mfi >/dev/null 2>&1; _prc=$?
    if [ "$_prc" -eq 0 ]; then
        MFI_CHIP=present
    elif [ "$_prc" -eq 1 ]; then
        MFI_CHIP=absent
    else
        echo "  WARN MFi probe exited with status $_prc; leaving MFi mode unchanged"
    fi
}

verify_mfi_pair() {
    _vcert=$1; _vkey=$2
    _chk=${CARPLAY_MFI_CHECK:-}
    if [ -z "$_chk" ] && [ "$(uname -s 2>/dev/null)" = QNX ]; then
        for _c in /mnt/app/root/hooks/wireless-daemon "$RES/wireless/hooks/wireless-daemon"; do
            [ -x "$_c" ] && { _chk=$_c; break; }
        done
    fi
    [ -n "$_chk" ] || return 0
    LD_LIBRARY_PATH="$MFI_LIB_PATH" \
        CP_MFI_CERT_FILE="$_vcert" CP_MFI_KEY_FILE="$_vkey" \
        "$_chk" --check-mfi >/dev/null 2>&1
}

mfi_file_ok() {
    _f=$1; _cap=$2
    [ -f "$_f" ] && [ -s "$_f" ] || return 1
    set -- $(wc -c < "$_f" 2>/dev/null)
    [ -n "${1:-}" ] && [ "$1" -ge 1 ] && [ "$1" -le "$_cap" ] 2>/dev/null
}

install_mfi_pair() {
    _src=$1; _had=0
    [ -f "$MFI_DIR/certificate.p7b" ] && [ -f "$MFI_DIR/identity.pk8" ] && _had=1
    if ! mfi_file_ok "$_src/certificate.p7b" 1280 || ! mfi_file_ok "$_src/identity.pk8" 2048; then
        echo "FAILED invalid MFi file size in $_src (cert <=1280B, key <=2048B)"
        return 1
    fi
    if ! verify_mfi_pair "$_src/certificate.p7b" "$_src/identity.pk8"; then
        echo "FAILED invalid or mismatched MFi identity in $_src (check DER cert/key pair)"
        return 1
    fi
    _ctmp=$MFI_DIR/certificate.p7b.carplay-new.$$
    _ktmp=$MFI_DIR/identity.pk8.carplay-new.$$
    mkdir -p "$MFI_DIR" && chmod 700 "$MFI_DIR" &&
        cp "$_src/certificate.p7b" "$_ctmp" && chmod 600 "$_ctmp" &&
        cp "$_src/identity.pk8" "$_ktmp" && chmod 600 "$_ktmp" &&
        mv -f "$_ctmp" "$MFI_DIR/certificate.p7b" &&
        mv -f "$_ktmp" "$MFI_DIR/identity.pk8" || {
        rm -f "$_ctmp" "$_ktmp"
        [ "$_had" = 0 ] && rm -rf "$MFI_DIR"
        echo "FAILED import MFi identity from $_src"
        return 1
    }
    return 0
}

install_mfi_identity() {
    MFI_SRC=$D/mfi
    MFI_BUNDLED=$WDIR/mfi
    probe_hardware_mfi
    if [ "$MFI_CHIP" = present ]; then
        if [ -d "$MFI_DIR" ]; then
            rm -rf "$MFI_DIR"
            echo "  MFi: hardware coprocessor detected -> removed unused file MFi identity (using stock MFi chip)"
        elif [ -e "$MFI_SRC/certificate.p7b" ] || [ -e "$MFI_SRC/identity.pk8" ]; then
            echo "  MFi: hardware coprocessor detected -> skipped $MFI_SRC (file MFi not needed)"
        else
            echo "  MFi: hardware coprocessor detected -> using stock MFi chip"
        fi
        return 0
    fi
    if [ -f "$MFI_SRC/certificate.p7b" ] && [ -f "$MFI_SRC/identity.pk8" ]; then
        install_mfi_pair "$MFI_SRC" || return 1
        echo "  MFi: no hardware coprocessor -> imported custom MFi identity from $MFI_SRC -> $MFI_DIR (via carplay.env)"
    elif [ -e "$MFI_SRC/certificate.p7b" ] || [ -e "$MFI_SRC/identity.pk8" ]; then
        echo "  WARN $MFI_SRC holds only one MFi file (need both certificate.p7b and identity.pk8); existing MFi config kept"
    elif [ -f "$MFI_DIR/certificate.p7b" ] && [ -f "$MFI_DIR/identity.pk8" ] &&
         mfi_file_ok "$MFI_DIR/certificate.p7b" 1280 && mfi_file_ok "$MFI_DIR/identity.pk8" 2048 &&
         verify_mfi_pair "$MFI_DIR/certificate.p7b" "$MFI_DIR/identity.pk8"; then
        echo "  MFi: no hardware coprocessor -> kept existing file MFi identity in $MFI_DIR"
    elif [ "$MFI_CHIP" = absent ] &&
         [ -f "$MFI_BUNDLED/certificate.p7b" ] && [ -f "$MFI_BUNDLED/identity.pk8" ]; then
        install_mfi_pair "$MFI_BUNDLED" || return 1
        echo "  MFi: no hardware coprocessor -> installed bundled file MFi identity -> $MFI_DIR (via carplay.env)"
    elif [ "$MFI_CHIP" = absent ]; then
        echo "  WARN: no hardware MFi coprocessor detected and no MFi identity files found"
        echo "        Wireless CarPlay auth needs a CarPlay USB hub or /mod/mfi/{certificate.p7b,identity.pk8}"
    fi
    return 0
}

# ---- Wireless CarPlay stack (btstack graft + wireless SI + daemon + rc.local)
patch_wireless() {
    WIRELESS_ACTIVE=0
    WDIR=$RES/wireless
    [ -d "$WDIR" ] && [ -f "$WDIR/manifest.json" ] || return 0
    find_mp || { echo "  WARN no M.I.B. micropython - wireless CarPlay skipped (wired stays active)"; return 0; }
    for helper in wireless_install.py btstack_patcher.py si_wireless_patcher.py; do
        [ -f "$RES/$helper" ] || { echo "FAILED missing $helper"; return 1; }
    done
    "$mp" -X heapsize=16M "$RES/wireless_install.py" verify-stage "$WDIR" ||
        { echo "FAILED wireless payload verification"; return 1; }

    ap_profile=/tmp/airplay210.profile.$$; rm -f "$ap_profile"
    "$mp" -X heapsize=16M "$RES/wireless_install.py" check-airplay "$AIRPLAY_LIB" "$ap_profile"; rc=$?
    case $rc in
        0) [ -s "$ap_profile" ] || { rm -f "$ap_profile"; echo "FAILED wireless AirPlay receiver profile was not written"; return 1; } ;;
        4) rm -f "$ap_profile"; echo "  WARN wireless CarPlay skipped for ${TRAIN:-unknown train} (AirPlay receiver check) - wired CarPlay active"; return 0 ;;
        *) rm -f "$ap_profile"; echo "FAILED wireless libairplay compatibility check"; return 1 ;;
    esac
    [ -f "$BT_BIN" ] || { rm -f "$ap_profile"; echo "  WARN no $BT_BIN - wireless CarPlay skipped (wired stays active)"; return 0; }
    "$mp" -X heapsize=32M "$RES/btstack_patcher.py" check "$WDIR" "$BT_BIN"; rc=$?
    case $rc in
        0|3) ;;
        4) rm -f "$ap_profile"; echo "  WARN wireless CarPlay skipped (btstack layout unsupported) - wired CarPlay active"; return 0 ;;
        *) rm -f "$ap_profile"; echo "FAILED wireless btstack compatibility check"; return 1 ;;
    esac
    "$mp" -X heapsize=32M "$RES/si_wireless_patcher.py" check "$SI_BIN"; rc=$?
    case $rc in
        0|3) ;;
        4) rm -f "$ap_profile"; echo "  WARN wireless CarPlay skipped (smartphone_integrator layout unsupported) - wired CarPlay active"; return 0 ;;
        *) rm -f "$ap_profile"; echo "FAILED wireless SI compatibility check"; return 1 ;;
    esac
    if [ -f "$BOOT_SH" ]; then
        /bin/sh "$WDIR/hooks/rc_local_manage.sh" preflight "$RC_LOCAL" "$BOOT_SH" ||
            { rm -f "$ap_profile"; echo "  WARN wireless CarPlay skipped ($BOOT_SH lacks startup.sh anchor) - wired CarPlay active"; return 0; }
    fi

    install_one "$ap_profile" "$AIRPLAY_PROFILE" 644; rc=$?; rm -f "$ap_profile"
    [ "$rc" -eq 0 ] || return 1

    # Always patch wireless btstack & SI from clean .carplay-stock backups when
    # present, deferring backup creation until activation so a failed first-time
    # staging never leaves .carplay-stock behind and suppresses the retry reset.
    bt_src=$BT_BIN; [ -e "$BT_BIN.carplay-stock" ] && bt_src=$BT_BIN.carplay-stock
    si_src=$SI_BIN; [ -e "$SI_BIN.carplay-stock" ] && si_src=$SI_BIN.carplay-stock
    mkdir -p "$SI_WIRELESS_DIR" || { echo "FAILED mkdir $SI_WIRELESS_DIR"; return 1; }
    rm -f "$BT_BIN.carplay-new" "$SI_WIRELESS_DIR/smartphone_integrator.carplay-new"

    # Stage all dependencies BEFORE activating live btstack or SI launcher.
    "$mp" -X heapsize=32M "$RES/btstack_patcher.py" patch "$WDIR" "$bt_src" "$BT_BIN.carplay-new" ||
        { rm -f "$BT_BIN.carplay-new"; echo "FAILED on-device btstack graft"; return 1; }
    chmod 755 "$BT_BIN.carplay-new" || { rm -f "$BT_BIN.carplay-new"; return 1; }
    "$mp" -X heapsize=32M "$RES/si_wireless_patcher.py" patch "$si_src" "$SI_WIRELESS_DIR/smartphone_integrator.carplay-new" ||
        { rm -f "$BT_BIN.carplay-new" "$SI_WIRELESS_DIR/smartphone_integrator.carplay-new"; echo "FAILED on-device wireless SI patch"; return 1; }
    chmod 755 "$SI_WIRELESS_DIR/smartphone_integrator.carplay-new" &&
        mv -f "$SI_WIRELESS_DIR/smartphone_integrator.carplay-new" "$SI_WIRELESS_DIR/smartphone_integrator" ||
        { rm -f "$BT_BIN.carplay-new" "$SI_WIRELESS_DIR/smartphone_integrator.carplay-new"; echo "FAILED stage wireless SI"; return 1; }
    install_one "$WDIR/si/libsi_adapter.so" "$SI_WIRELESS_DIR/libsi_adapter.so" 755 ||
        { rm -f "$BT_BIN.carplay-new"; return 1; }
    for name in wireless-daemon dio_owner_exec wireless_runtime mdns_probe \
                wireless_autoconf carplay_install_prep wireless_si_runtime.sh rc_local_manage.sh; do
        install_one "$WDIR/hooks/$name" "/mnt/app/root/hooks/$name" 755 ||
            { rm -f "$BT_BIN.carplay-new"; return 1; }
    done
    mkdir -p "$WIRELESS_PAIRING_DIR" && chmod 700 "$WIRELESS_DIR" "$WIRELESS_PAIRING_DIR" ||
        { rm -f "$BT_BIN.carplay-new"; echo "FAILED prepare $WIRELESS_PAIRING_DIR"; return 1; }
    install_mfi_identity || { rm -f "$BT_BIN.carplay-new"; return 1; }
    bt_had_backup=0; [ -e "$BT_BIN.carplay-stock" ] && bt_had_backup=1
    si_had_backup=0; [ -e "$SI_BIN.carplay-stock" ] && si_had_backup=1
    backup_once "$BT_BIN" "$BT_BIN.carplay-stock" || { rm -f "$BT_BIN.carplay-new"; return 1; }
    backup_si_stock || {
        [ "$bt_had_backup" = 0 ] && rm -f "$BT_BIN.carplay-stock"
        rm -f "$BT_BIN.carplay-new"
        return 1
    }
    if [ -f "$BOOT_SH" ]; then
        /bin/sh "$WDIR/hooks/rc_local_manage.sh" install "$RC_LOCAL" "$BOOT_SH" || {
            [ "$bt_had_backup" = 0 ] && rm -f "$BT_BIN.carplay-stock"
            [ "$si_had_backup" = 0 ] && rm -f "$SI_BIN.carplay-stock"
            rm -f "$BT_BIN.carplay-new"
            echo "FAILED wireless autostart install ($RC_LOCAL / $BOOT_SH)"
            return 1
        }
    else
        /bin/sh "$WDIR/hooks/rc_local_manage.sh" install "$RC_LOCAL" || {
            [ "$bt_had_backup" = 0 ] && rm -f "$BT_BIN.carplay-stock"
            [ "$si_had_backup" = 0 ] && rm -f "$SI_BIN.carplay-stock"
            rm -f "$BT_BIN.carplay-new"
            echo "FAILED wireless autostart install ($RC_LOCAL)"
            return 1
        }
    fi
    mv -f "$BT_BIN.carplay-new" "$BT_BIN" || {
        [ "$bt_had_backup" = 0 ] && rm -f "$BT_BIN.carplay-stock"
        [ "$si_had_backup" = 0 ] && rm -f "$SI_BIN.carplay-stock"
        rm -f "$BT_BIN.carplay-new"
        if [ -f "$BOOT_SH" ]; then
            /bin/sh "$WDIR/hooks/rc_local_manage.sh" rollback "$RC_LOCAL" "$BOOT_SH" 2>/dev/null || true
        else
            /bin/sh "$WDIR/hooks/rc_local_manage.sh" rollback "$RC_LOCAL" 2>/dev/null || true
        fi
        echo "FAILED activate $BT_BIN (rolled back autostart)"
        return 1
    }
    install_one "$WDIR/si_startup" "$SI_BIN" 755 || {
        [ -e "$BT_BIN.carplay-stock" ] && cp -p "$BT_BIN.carplay-stock" "$BT_BIN" 2>/dev/null &&
            [ "$bt_had_backup" = 0 ] && rm -f "$BT_BIN.carplay-stock"
        [ "$si_had_backup" = 0 ] && rm -f "$SI_BIN.carplay-stock"
        if [ -f "$BOOT_SH" ]; then
            /bin/sh "$WDIR/hooks/rc_local_manage.sh" rollback "$RC_LOCAL" "$BOOT_SH" 2>/dev/null || true
        else
            /bin/sh "$WDIR/hooks/rc_local_manage.sh" rollback "$RC_LOCAL" 2>/dev/null || true
        fi
        echo "FAILED activate wireless SI launcher (rolled back btstack/autostart)"
        return 1
    }
    rm -rf /mnt/app/root/si-wireless-stage2 /mnt/app/root/hooks/mhi2q_mdns_probe /mnt/app/root/hooks/pf_reload_wireless.sh
    WIRELESS_ACTIVE=1
    echo "  Wireless CarPlay installed (btstack + SI + daemon + rc.local autostart)"
}

uninstall_wireless() {
    rcm=
    for c in "$RES/wireless/hooks/rc_local_manage.sh" "$RES/rc_local_manage.sh" /mnt/app/root/hooks/rc_local_manage.sh; do
        [ -f "$c" ] && { rcm=$c; break; }
    done
    if [ -n "$rcm" ]; then
        if [ -f "$BOOT_SH" ]; then
            /bin/sh "$rcm" rollback "$RC_LOCAL" "$BOOT_SH" || echo "  WARN rc.local/boot.sh rollback failed"
        else
            /bin/sh "$rcm" rollback "$RC_LOCAL" || echo "  WARN rc.local rollback failed"
        fi
    fi
    [ -e "$BT_BIN.carplay-stock" ] && mv -f "$BT_BIN.carplay-stock" "$BT_BIN" && echo "  restored $BT_BIN"
    for f in /mnt/app/root/hooks/wireless-daemon /mnt/app/root/hooks/dio_owner_exec \
             /mnt/app/root/hooks/wireless_runtime /mnt/app/root/hooks/mdns_probe \
             /mnt/app/root/hooks/mhi2q_mdns_probe /mnt/app/root/hooks/wireless_autoconf \
             /mnt/app/root/hooks/carplay_install_prep /mnt/app/root/hooks/wireless_si_runtime.sh \
             /mnt/app/root/hooks/pf_reload_wireless.sh /mnt/app/root/hooks/rc_local_manage.sh \
             "$AIRPLAY_PROFILE"; do
        [ -e "$f" ] && rm -f "$f"
    done
    rm -rf "$SI_WIRELESS_DIR" /mnt/app/root/si-wireless-stage2 "$MFI_DIR" "$WIRELESS_DIR"
    rm -f /mnt/persist/.carplay_dio_generation /mnt/persist/.carplay_dio_owner.lock \
          /mnt/persist/.carplay_dio_wired_priority.lock /mnt/persist/.carplay_mdns_runtime.lock \
          /mnt/persist/.carplay_si_adapter.lock \
          /ramdisk/var/run/.carplay_dio_generation /ramdisk/var/run/.carplay_dio_owner.lock \
          /ramdisk/var/run/.carplay_dio_wired_priority.lock /ramdisk/var/run/.carplay_mdns_runtime.lock \
          /ramdisk/var/run/.carplay_si_adapter.lock \
          /tmp/carplay_wifi_control.pending /tmp/carplay_si_control.sock \
          /tmp/carplay_bdaddr /tmp/carplay_mdns_managed \
          /tmp/carplay_si.pid /tmp/carplay_si_startup.log
}

# ---- Pairing reset, Wi-Fi AP enable, persistence flush & env pre-cache -------
wipe_wireless_pairings() {
    slay -f wireless-daemon 2>/dev/null || true
    rm -f "$WIRELESS_DIR/wireless_policy.conf" "$WIRELESS_DIR/wireless_policy.conf.tmp" \
          "$WIRELESS_DIR/wireless_peer_names.conf" "$WIRELESS_DIR/wireless_peer_names.tmp" \
          "$WIRELESS_DIR/peer_names" "$WIRELESS_DIR/peer_names.tmp" \
          "$WIRELESS_DIR/last_connected" "$WIRELESS_DIR/reset_bt_once" "$WIRELESS_DIR/reset_tm_once"
    rm -rf "$WIRELESS_DIR/pairing" "$WIRELESS_DIR/keychains"
    mkdir -p "$WIRELESS_DIR/pairing" && chmod 700 "$WIRELESS_DIR" "$WIRELESS_DIR/pairing" ||
        { echo "  ERROR recreate pairing dir"; return 1; }
    rm -f /tmp/carplay_manual_peer /tmp/carplay_bt_fallback /tmp/carplay_rfcomm_active \
          /tmp/carplay_bt_wake /tmp/carplay_bt_probe
}

clear_stock_carplay_persistence() {
    dpw=${CARPLAY_PERSIST_WRITER:-/mnt/app/eso/bin/dumb_persistence_writer}
    [ -x "$dpw" ] || dpw=/eso/bin/dumb_persistence_writer
    [ -x "$dpw" ] || { echo "  WARN dumb_persistence_writer not found; skipped stock 1008:1 / 1303:10 clear"; return 1; }
    ok=0
    if LD_LIBRARY_PATH=/mnt/app/eso/lib:/eso/lib:/mnt/app/usr/lib:/mnt/app/armle/lib:/mnt/app/armle/usr/lib \
       IPL_CONFIG_DIR=/mnt/system/etc/eso/production \
       "$dpw" --flush -t blob 1008 1 000000005842f6d90000000100000000; then
        echo "  cleared stock CarPlay/TerminalMode device list (persistence 1008:1)"
    else
        echo "  WARN could not clear stock CarPlay/TerminalMode list via $dpw"; ok=1
    fi
    if LD_LIBRARY_PATH=/mnt/app/eso/lib:/eso/lib:/mnt/app/usr/lib:/mnt/app/armle/lib:/mnt/app/armle/usr/lib \
       IPL_CONFIG_DIR=/mnt/system/etc/eso/production \
       "$dpw" --version-tag smartphone_integration_v0.1 --flush -t blob 1303 10 00; then
        echo "  cleared stock smartphone_integrator uniqueIDs (persistence 1303:10)"
    else
        echo "  WARN could not clear stock smartphone_integrator uniqueIDs (1303:10) via $dpw"; ok=1
    fi
    return $ok
}

reset_pairings() {
    echo "  resetting paired CarPlay phones (install-time, no BT wipe)..."
    mount -uw /mnt/persist 2>/dev/null || true
    mkdir -p "$WIRELESS_DIR/pairing" && chmod 700 "$WIRELESS_DIR" "$WIRELESS_DIR/pairing" ||
        { echo "  ERROR prepare $WIRELESS_DIR/pairing"; return 1; }
    wipe_wireless_pairings || return 1
    if clear_stock_carplay_persistence; then
        echo "  CarPlay pairings cleared (wireless keys + stock 1008:1 & 1303:10 wiped; Bluetooth kept intact)"
    else
        echo "  CarPlay wireless pairings cleared (WARN: stock persistence NOT fully wiped; Bluetooth kept intact)"
    fi
}

resolve_install_prep() {
    PREP_BIN=
    if [ -n "${CARPLAY_PREP_BIN:-}" ]; then
        [ -x "$CARPLAY_PREP_BIN" ] && PREP_BIN=$CARPLAY_PREP_BIN
        return 0
    fi
    [ "$(uname -s 2>/dev/null)" = QNX ] || return 0
    for c in /mnt/app/root/hooks/carplay_install_prep "$RES/wireless/hooks/carplay_install_prep"; do
        [ -x "$c" ] && { PREP_BIN=$c; break; }
    done
}

run_install_prep() {
    resolve_install_prep
    [ -n "$PREP_BIN" ] || return 1
    LD_LIBRARY_PATH=/mnt/app/eso/lib:/eso/lib:/mnt/app/usr/lib:/mnt/app/armle/lib:/mnt/app/armle/usr/lib \
        IPL_CONFIG_DIR=/mnt/system/etc/eso/production \
        "$PREP_BIN" "$@"
}

prepopulate_wireless_env() {
    ac_bin=${CARPLAY_AUTOCONF_BIN:-}
    if [ -z "$ac_bin" ] && [ "$(uname -s 2>/dev/null)" = QNX ] && [ -x /mnt/app/root/hooks/wireless_autoconf ]; then
        ac_bin=/mnt/app/root/hooks/wireless_autoconf
    fi
    if [ -z "$ac_bin" ] || [ ! -x "$ac_bin" ]; then
        echo "  wireless_carplay.env will be auto-generated on boot by wireless_si_runtime.sh"
        return 0
    fi
    db_file=${CARPLAY_PERSIST_DB:-/mnt/persist/var/fw/persistence.sqlite}
    cfg_file=${CARPLAY_UAPUTL_CFG:-/tmp/uaputl.cfg}
    if [ -r "$cfg_file" ] && [ -r "$db_file" ]; then
        if LD_LIBRARY_PATH=/mnt/app/armle/usr/lib:/mnt/app/eso/lib \
               "$ac_bin" --db "$db_file" --uaputl-cfg "$cfg_file" \
               --install-cache --output "$WIRELESS_ENV"; then
            echo "  cached Wi-Fi AP passphrase in $WIRELESS_ENV"
        else
            echo "  wireless_carplay.env will be auto-generated on boot by wireless_si_runtime.sh"
        fi
    else
        echo "  wireless_carplay.env deferred until AP config is ready ($cfg_file)"
    fi
}

prepare_wireless_and_flush() {
    want_reset=$1
    if [ "$want_reset" = 1 ]; then
        reset_pairings || return 1
        if run_install_prep --timeout 5000 --reset-bt 1; then
            echo "  cleared Bluetooth paired device list via DSIBluetooth"
        else
            resolve_install_prep
            [ -n "$PREP_BIN" ] && echo "  WARN could not clear Bluetooth devices automatically (non-fatal)"
        fi
    fi
    if [ "$WIRELESS_ACTIVE" = 1 ]; then
        cfg_file=${CARPLAY_UAPUTL_CFG:-/tmp/uaputl.cfg}
        if run_install_prep --timeout 5000 --enable-wifi 1; then
            echo "  enabled Wi-Fi AP hotspot via DSIWLAN (role=AP, RF=on, SSID broadcast=on)"
            cfg_wait=${CARPLAY_WIFI_WAIT:-8}; w_i=0
            while [ ! -r "$cfg_file" ] && [ "$w_i" -lt "$cfg_wait" ]; do sleep 1; w_i=$((w_i + 1)); done
            [ "$cfg_wait" -gt 0 ] && [ -r "$cfg_file" ] && sleep 1
        else
            resolve_install_prep
            [ -n "$PREP_BIN" ] && echo "  WARN could not enable Wi-Fi AP / SSID broadcast via DSIWLAN (check MMI Wi-Fi hotspot settings)"
        fi
        if [ -r "$cfg_file" ] && awk -F= '
            /^[ \t]*BroadcastSSID[ \t]*=/ { v = $2; gsub(/["'\'' \t]/, "", v); if (v == "0") found = 1 }
            END { exit !found }
        ' "$cfg_file" 2>/dev/null; then
            echo "  WARN: $cfg_file has BroadcastSSID=0 (hidden SSID); enable SSID broadcast in MMI Wi-Fi settings for Wireless CarPlay"
        fi
        LD_LIBRARY_PATH=/mnt/app/eso/lib:/eso/lib:/mnt/app/usr/lib:/mnt/app/armle/lib:/mnt/app/armle/usr/lib \
            IPL_CONFIG_DIR=/mnt/system/etc/eso/production \
            wifi_apply_defaults || { echo "  ERROR could not apply Wi-Fi defaults"; return 1; }
    fi
    if run_install_prep --timeout 8000 --flush-db 1; then
        echo "  flushed Persistence database via DSIPersistence.flushSQLDatabase()"
    else
        resolve_install_prep
        [ -n "$PREP_BIN" ] && echo "  WARN DSIPersistence.flushSQLDatabase() did not complete (relying on save wait + sync)"
    fi
    [ "$WIRELESS_ACTIVE" = 1 ] && prepopulate_wireless_env
    return 0
}

# ---- Main --------------------------------------------------------------------
echo "custom.sh: CarPlay $ACTION"
if [ "$ACTION" = install ]; then
    . "$RES/installer_wifi.sh" || exit 1
fi
if [ -f "$RES/build_info.txt" ]; then
    while IFS='=' read -r _k _v; do
        case $_k in
            built_at) echo "  Build date: $_v" ;;
            commit)   echo "  Commit:     $_v" ;;
        esac
    done < "$RES/build_info.txt"
fi
single_run || exit 1
echo "Remounting app and system read-write..."
mount -uw /mnt/app    2>/dev/null || true
mount -uw /mnt/system 2>/dev/null || true

LIST=/tmp/carplay_files.$$
list_payload "$ROOT" "$LIST" || exit 1

case $ACTION in
install)
    read_train
    if [ -z "$TRAIN" ]; then
        echo "FAILED: could not read the firmware version from E2P - nothing was changed"
        rm -f "$LIST"; exit 1
    fi
    brand=$(train_field 3); brand=${brand%"${brand#??}"}
    echo "  Firmware: $TRAIN (platform $(train_field 1), region $(train_field 2), brand $brand)"
    if [ "$(train_field 1)" != MHI2Q ] || [ "$brand" != AU ]; then
        echo "FAILED: this patch is for Audi MHI2Q units only - nothing was changed"
        rm -f "$LIST"; exit 1
    fi
    repair_legacy_si_stock || { rm -f "$LIST"; exit 1; }
    check_stock || { rm -f "$LIST"; exit 1; }
    check_si_live_preflight || { rm -f "$LIST"; exit 1; }
    if ! train_verified; then
        if [ ! -f "$OLD_FW_MARK" ]; then
            : > "$OLD_FW_MARK"
            cat <<EOF



!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!

WARNING: FIRMWARE $TRAIN
IS NOT VERIFIED WITH THIS PATCH!

UPDATE THE HEAD UNIT TO THE LATEST
FIRMWARE FOR YOUR REGION FIRST:
  MHI2Q_US_AUG22_P5087 (MU1316)
  MHI2Q_ER_AUG22_P5092 / P5152 (MU1329)
  MHI2Q_CN_AUG22_K1004 (MU1003) / P1002 (MU1002)
  MHI2Q_CN_AUG22_P1301 (MU1301) / P1404 (MU1404)
  MHI2Q_JP_AUG22_P1017 (MU1017)

ON OLDER FIRMWARE THE MMI CAN STAY
ON THE AUDI LOGO AFTER THE REBOOT.

NOTHING WAS CHANGED.

IF YOU ARE SURE: RUN THE INSTALL AGAIN.
GOOD LUCK!

!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!



EOF
            rm -f "$LIST"; exit 1
        fi
        echo "  WARN firmware $TRAIN is not verified - installing anyway (second run)"
    fi
    MODS=$(foreign_mods)
    if [ -n "$MODS" ]; then
        if [ ! -f "$FOREIGN_MARK" ]; then
            : > "$FOREIGN_MARK"
            cat <<EOF



!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!

WARNING: ANOTHER CARPLAY MOD IS INSTALLED:
  $MODS

IT TAKES OVER THE CLUSTER AND THE
CARPLAY CONFIGURATION, SO THIS PATCH
CANNOT WORK NEXT TO IT.

REMOVE IT WITH ITS OWN UNINSTALLER
(OR REFLASH THE STOCK FIRMWARE),
THEN RUN THIS INSTALL AGAIN.

NOTHING WAS CHANGED.

IF YOU ARE SURE: RUN THE INSTALL AGAIN.

!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!!



EOF
            rm -f "$LIST"; exit 1
        fi
        echo "  WARN another CarPlay mod is installed ($MODS) - installing anyway (second run)"
    fi
    clean_leftovers
    wifi_runtime_action check && record_train || { rm -f "$LIST"; exit 1; }
    rm -f /mnt/app/root/hooks/carplay_pf_dynamic.enabled /mnt/app/root/hooks/carplay_pf_watch

    JAVA_JAR=$(java_jar)
    if [ -n "$JAVA_JAR" ]; then echo "  Java: $JAVA_JAR"; else
        echo "  WARN region $(train_field 2) is not verified for the Java part:"
        echo "       no Java patch is installed - CarPlay runs without cluster/HUD features."
    fi

    # Capture prior AUDIO_AMP_MODE before Step 1 overwrites carplay.env with the default template.
    PREV_AMP_MODE=
    if [ -f "$ENV_FILE" ]; then
        PREV_AMP_MODE=$(sed -n 's/^export AUDIO_AMP_MODE=//p' "$ENV_FILE" 2>/dev/null | head -n 1)
    fi

    # 1. Install static owned payload files (hooks, .so, .jar, carplay.env, startup scripts).
    cd "$ROOT" || { rm -f "$LIST"; exit 1; }
    while IFS= read -r f; do
        dest=/${f#./}
        case $f in */._*|*/.DS_Store) rm -f "$dest"; continue ;; esac
        case $dest in
            */carplay_pf_dynamic.enabled|*/carplay_pf_watch)
                rm -f "$dest"; echo "  skipped retired PF updater $dest"; continue ;;
            */armle/sbin/io-sdiorm-mib2-qc|*/proc/boot/io-sdiorm-mib2-qc|*/etc/pf.conf|*/etc/pf.ecm0.conf|*/etc/pf.mlan0.conf|*/etc/pf.ppp0.conf)
                echo "  skipped excluded network replacement $dest"; continue ;;
            */armle/lib/dll/deva-ctrl-qc.so|*/eso/bin/apps/smartphone_integrator)
                echo "  skipped legacy whole-file binary $dest (patched in place by binpatch.py)"; continue ;;
            */lsd/jars/carplay_hook.jar|*/lsd/jars/carplay_hook_cn.jar)
                [ "${dest##*/}" = "$JAVA_JAR" ] || { rm -f "$dest"; echo "  skipped $dest (removed any copy)"; continue; } ;;
        esac
        install_one "$f" "$dest" "$(mode_for "$dest")" || { rm -f "$LIST"; exit 1; }
        echo "  $dest"
    done < "$LIST"
    rm -f "$LIST"

    # Remove obsolete scene_masknet_c.bin superseded by unified scene_masknet_v2.bin.
    if [ -e /mnt/app/root/hooks/scene_masknet_c.bin ]; then
        rm -f /mnt/app/root/hooks/scene_masknet_c.bin &&
            echo "  removed obsolete /mnt/app/root/hooks/scene_masknet_c.bin"
    fi

    # Remove conflicting M.I.B. NavActiveIgnore jars (zeroes CarPlay AppState ownership).
    for j in NavActiveIgnore.jar navignore_audi.jar navignore_vw.jar; do
        j=/mnt/app/eso/hmi/lsd/jars/$j
        [ -e "$j" ] || continue
        rm -f "$j" && echo "  removed $j (M.I.B. NavActiveIgnore conflicts with CarPlay app state)" ||
            echo "  WARN could not remove $j"
    done

    # 2. Patch system binaries & configs cleanly from .carplay-stock.
    patch_si || { sync; exit 1; }
    patch_airplay_decoder || { sync; exit 1; }
    patch_deva || { sync; exit 1; }
    gate_audio || { sync; exit 1; }
    patch_displaymanager || { sync; exit 1; }
    patch_wifi || { sync; exit 1; }
    patch_mcd || { sync; exit 1; }
    patch_mcd_conf || { sync; exit 1; }

    PENDING_RESET_MARK="$WIRELESS_DIR/.pending-reset"
    FRESH_WIRELESS=0
    if [ ! -e "$BT_BIN.carplay-stock" ] || [ -e "$PENDING_RESET_MARK" ]; then
        FRESH_WIRELESS=1
    fi
    patch_wireless || { sync; exit 1; }
    if [ "$FRESH_WIRELESS" = 1 ] && [ "$WIRELESS_ACTIVE" = 1 ]; then
        : > "$PENDING_RESET_MARK" 2>/dev/null || true
    fi
    patch_json || { sync; exit 1; }
    patch_ncm || { sync; exit 1; }
    patch_pf || { sync; exit 1; }
    patch_dio || { sync; exit 1; }
    patch_medialauncher || { sync; exit 1; }
    patch_lang

    # 3. Prepare wireless AP, optional pairing reset, and persistence flush.
    case "${CARPLAY_RESET_PAIRINGS:-auto}" in
        1|yes|true|YES|TRUE) WANT_RESET_PAIRINGS=1 ;;
        0|no|false|NO|FALSE) WANT_RESET_PAIRINGS=0 ;;
        *)
            if [ "$FRESH_WIRELESS" = 1 ] && [ "$WIRELESS_ACTIVE" = 1 ]; then
                WANT_RESET_PAIRINGS=1
            else
                WANT_RESET_PAIRINGS=0
            fi ;;
    esac
    case "${2:-}" in --reset-pairings) WANT_RESET_PAIRINGS=1 ;; esac
    [ -e "$D/reset_pairings" ] || [ -e "$D/reset_pairings.txt" ] && WANT_RESET_PAIRINGS=1
    prepare_wireless_and_flush "$WANT_RESET_PAIRINGS" || { sync; exit 1; }
    rm -f "$PENDING_RESET_MARK"
    check_usb_coding

    sync
    echo "========================================"
    echo "CarPlay installation SUCCESSFUL!"
    echo "Waiting ${CARPLAY_SAVE_WAIT:-20}s to commit filesystem and persistence..."
    echo "========================================"
    sleep "${CARPLAY_SAVE_WAIT:-20}"
    [ "$WANT_RESET_PAIRINGS" = 1 ] && { wipe_wireless_pairings || true; }
    sync; sync
    if [ "$(uname -s 2>/dev/null)" = QNX ] && [ "${CARPLAY_AUTO_REBOOT:-1}" = 1 ]; then
        if [ -x /net/rcc/usr/apps/mib2_ioc_flash ] && command -v on >/dev/null 2>&1; then
            echo "Flushing persistence and triggering clean soft reboot via IOC..."
            on -f rcc /usr/apps/mib2_ioc_flash reboot &&
                echo "Soft reboot initiated (all settings saved cleanly). Wait ~60s for HU restart." ||
                echo "WARN: clean IOC reboot command failed; please reboot the HU cleanly."
        else
            echo "DONE (install). /net/rcc/usr/apps/mib2_ioc_flash unavailable; reboot the HU cleanly."
        fi
    else
        echo "DONE (install). Reboot the HU to load."
    fi
    ;;

reset-pairings)
    rm -f "$LIST"
    reset_pairings || { sync; exit 1; }
    sync
    echo "Making sure it is saved (5 s)..."
    sleep "${CARPLAY_SAVE_WAIT:-5}"
    wipe_wireless_pairings || true
    sync
    echo "DONE (reset-pairings). Reboot the HU."
    ;;

uninstall)
    read_train
    repair_legacy_si_stock || { rm -f "$LIST"; exit 1; }
    check_stock || { rm -f "$LIST"; exit 1; }
    clean_leftovers
    RESTORE_FAIL=0
    # Restore stock SI first before uninstall_wireless removes $SI_WIRELESS_DIR.
    if [ -e "$SI_BIN.carplay-stock" ]; then
        mv -f "$SI_BIN.carplay-stock" "$SI_BIN" && echo "  restored $SI_BIN" ||
            { echo "  ERROR restore $SI_BIN"; RESTORE_FAIL=1; }
    fi
    for orig in $STOCK_BACKUPS; do
        [ "$orig" = "$SI_BIN" ] && continue
        [ -e "$orig.carplay-stock" ] || continue
        mv -f "$orig.carplay-stock" "$orig" && echo "  restored $orig" ||
            { echo "  ERROR restore $orig"; RESTORE_FAIL=1; }
    done
    if [ -e "$SI_BIN.carplay-stock" ]; then
        echo "  ERROR could not restore $SI_BIN; keeping $SI_WIRELESS_DIR intact"
        RESTORE_FAIL=1
    fi
    if [ "$RESTORE_FAIL" = 0 ]; then
        sync      # the stock files first: medialauncher.json must not outlive the library it names
        uninstall_wireless
        rm -f "$STOCK_TRAIN"
        rm -f /mnt/app/root/hooks/carplay_pf_dynamic.enabled /mnt/app/root/hooks/carplay_pf_watch \
              /mnt/app/eso/hmi/lsd/images/carplay_dolby_atmos.png \
              /mnt/app/eso/hmi/lsd/images/carplay_badge_20.png \
              /mnt/app/eso/hmi/lsd/images/carplay_badge_51.png
        cd "$ROOT" || { rm -f "$LIST"; sync; exit 1; }
        while IFS= read -r f; do
            case $f in *.DS_Store|*/._*) continue ;; esac
            dest=/${f#./}
            case $dest in
                */armle/sbin/io-sdiorm-mib2-qc|*/proc/boot/io-sdiorm-mib2-qc|*/etc/pf.conf|*/etc/pf.ecm0.conf|*/etc/pf.mlan0.conf|*/etc/pf.ppp0.conf|"$WIFI_SO"|*/armle/lib/dll/deva-ctrl-qc.so|*/eso/bin/apps/smartphone_integrator)
                    continue ;;
            esac
            rm -f "$dest" "$dest.carplay-stock"
        done < "$LIST"
        rm -f "$USB_UPMIX_STATE_DIR/usb_upmix_strikes" "$USB_UPMIX_STATE_DIR/usb_upmix_level" \
              "$USB_UPMIX_STATE_DIR/usb_upmix_stock_start" "$USB_UPMIX_DIR/carplay_usb_media"
        rm -rf /mnt/persist/var/app/carplay_altscreen /mnt/persist/var/app/carplay_maneuver
    fi
    rm -f "$LIST"
    sync
    echo "Making sure it is saved (20 s)..."
    sleep "${CARPLAY_SAVE_WAIT:-20}"
    sync
    if [ "$RESTORE_FAIL" != 0 ]; then
        echo "FAILED (uninstall): one or more stock files could not be restored; runtime preserved for retry"
        exit 1
    fi
    echo "DONE (uninstall). Reboot the HU."
    ;;

*)
    rm -f "$LIST"
    echo "usage: custom.sh [install [--reset-pairings]|uninstall|reset-pairings]"; exit 2
    ;;
esac
