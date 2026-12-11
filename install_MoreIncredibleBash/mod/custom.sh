#!/bin/sh
# M.I.B. -> Advanced Settings -> Run Custom Script.
# QNX 6.5 /bin/sh is ksh (pdksh) - this script stays inside its portable subset.
# Copy into /mod/ on the M.I.B. SD; resources live in /mod/carplay/.
#
# Hybrid install:
#   - whole-file rootfs tree (carplay/root -> "/"): our hooks/.so/jar and the
#     already-mask-patched firmware binaries (smartphone_integrator, deva-ctrl-qc.so).
#   - in-place runtime patches (per-unit / stock-dependent), done here:
#       * smartphone_integrator.json  - replace the "carplay" child by path
#       * pf profiles                 - widen the CarPlay TCP rule (MANDATORY)
#       * dio_manager.json            - register every iAP2 message ID the hook relies on
#       * NCM start/stop + usblauncher_otg.lua - only over the exact stock they replace
#       * SI usb.otgStackCleanupScript -> our generation-aware NCM cleanup
# No CRC gymnastics, no lock dir. Atomic renames. Upgrade-safe: a stock backup is
# kept once so uninstall restores the original.
# Copyright (c) 2026 LuKa (@LuKa_dev)
set -u
PATH=/proc/boot:/bin:/usr/bin:/usr/sbin:/sbin:/mnt/app/armle/bin:/mnt/app/armle/usr/bin
export PATH
unset LD_PRELOAD

case $0 in */*) D=${0%/*} ;; *) D=. ;; esac
D=$(cd "$D" && pwd) || exit 1

# GEM runs on MMX. Forward a manual RCC launch (the MMX-local check below is false
# once we are on MMX, so this never loops).
if [ ! -d /mnt/app/eso/hmi/lsd ] && [ -d /net/mmx/mnt/app/eso/hmi/lsd ]; then
    exec on -f mmx /bin/sh "$D/custom.sh" ${1+"$@"}
fi

RES=$D/carplay                 # resources (carplay_child.json)
ROOT=$RES/root                 # the "/" tree
ACTION=${1:-install}
[ -d "$ROOT" ] || { echo "no payload tree at $ROOT"; exit 1; }

CFG=/mnt/system/etc/eso/production/smartphone_integrator.json
PROFILES="pf.conf pf.ecm0.conf pf.mlan0.conf pf.ppp0.conf"
DIO=/mnt/system/etc/eso/production/dio_manager.json

mode_for() {
    case $1 in
        *.so|*.so.*)                          echo 755 ;;
        */maneuver_render|*/altscreen_render) echo 755 ;;
        */eso/bin/apps/*)                     echo 755 ;;  # firmware exec (smartphone_integrator)
        *.sh)                                 echo 755 ;;
        *)                                    echo 644 ;;  # models, atlas, .jar
    esac
}
# STOCK replacement (back up once, restore on uninstall) vs OWNED file (remove).
is_replaced() { case $1 in */eso/bin/apps/*|*/armle/lib/dll/*) return 0 ;; *) return 1 ;; esac; }
# count occurrences of $2 in $1 (ksh-safe, no external tools)
count_char() { n=0; rest=$1; while :; do case $rest in *"$2"*) rest=${rest#*"$2"}; n=$((n+1)) ;; *) break ;; esac; done; echo "$n"; }

file_size() { set -- $(ls -l "$1" 2>/dev/null); echo "${5:-}"; }

# RCC EEPROM reads go through modifyE2P, which prints "0x<addr> <hex>" lines (bytes spaced or
# not) and can block until the RCC E2P service is up, so each read runs with a 10 s limit.
# e2p_bytes <command>: the data bytes as two-digit hex, one per line.
e2p_bytes() {
    out=/tmp/carplay_e2p.$$
    $1 > "$out" 2>/dev/null &
    p=$!; i=0
    while kill -0 $p 2>/dev/null && [ $i -lt 10 ]; do sleep 1; i=$((i+1)); done
    kill $p 2>/dev/null
    while read -r addr rest; do
        case $addr in 0x*|0X*) ;; *) continue ;; esac
        for tok in $rest; do
            while [ -n "$tok" ]; do
                b=${tok%"${tok#??}"}; tok=${tok#??}
                case $b in [0-9a-fA-F][0-9a-fA-F]) echo "$b" ;; *) break ;; esac
            done
        done
    done < "$out"
    rm -f "$out"
}

# Firmware train, read like M.I.B. (config/GLOBALS: modifyE2P r 3A0 19),
# e.g. MHI2Q_CN_AUG22_K1004 = platform _ region _ brand(AU=Audi)+platform-generation _ version.
# Sets TRAIN (empty if unreadable).  The train is letters, digits and '_'; it ends at the first
# other byte (NUL, space or 0xFF padding: a space-padded train printed fine but failed the
# verified-train match).
E2P_READ=${E2P_READ:-"on -f rcc /usr/apps/modifyE2P r 3A0 19"}
read_train() {
    TRAIN=
    for b in $(e2p_bytes "$E2P_READ"); do
        d=$((16#$b))
        c=$(printf "\\$((d/64))$((d/8%8))$((d%8))")
        case $c in
            [A-Za-z0-9_]) TRAIN=$TRAIN$c ;;
            *) [ -z "$TRAIN" ] || break ;;
        esac
    done
}

# Amplifier coding: RCC E2P 0xFC (block 0xF1 byte 11, Sound_System) is 02 for an external
# MOST amplifier (B&O, Bose) and 01 for the head unit's internal amplifier; the RCC treats
# anything else as internal.  Only the external branch has a 6-channel route for CarPlay
# media; on the internal amp a PCM6 stream plays as L/R only (docs/audio/INTERNAL_AMP_PATH.md).
# Sets AMP to external, internal or unknown.
E2P_AMP_READ=${E2P_AMP_READ:-"on -f rcc /usr/apps/modifyE2P r FC 1"}
read_amp() {
    set -- $(e2p_bytes "$E2P_AMP_READ")
    case ${1:-} in 02) AMP=external ;; 01) AMP=internal ;; *) AMP=unknown ;; esac
}
train_field() {   # $1 = field number (1 platform, 2 region, 3 brand+gen, 4 version)
    t=$TRAIN; i=1
    while [ $i -lt "$1" ]; do case $t in *_*) t=${t#*_} ;; *) t= ;; esac; i=$((i+1)); done
    echo "${t%%_*}"
}
# The Java patch replaces whole stock HMI classes, so each jar fits one firmware family:
# on any other the HMI fails at boot and RCC reboots MMX in a loop (issue #24, the US jar
# on MHI2Q_CN_AUG22_K1004).  US, ER and JP share every class we replace (byte-identical),
# CN differs in six (java_patch_cn/); scripts/audit_java_variants.sh proves each jar links
# cleanly on its firmware.  Chosen by the E2P region; any other region gets no jar.
java_jar() {
    case $(train_field 2) in
        US|ER|JP) echo carplay_hook.jar ;;
        CN)       echo carplay_hook_cn.jar ;;
    esac
}

# Firmware with reviewed stock layouts and patch compatibility. Much older trains can keep
# the HMI on the Audi logo after the reboot (issue #24 on US P4171, #50 on US P4246).  An
# unverified train is refused once with a loud warning; a second run in the same power
# cycle (marker in /tmp, which is RAM) installs anyway.
# P5152 is an ER train with the same main unit software as P5092 (MU1329; #61).
train_verified() {
    case $TRAIN in
        MHI2Q_US_AUG22_P5087|MHI2Q_US_AUG22_P5145|MHI2Q_ER_AUG22_P5092|MHI2Q_ER_AUG22_P5152|MHI2Q_JP_AUG22_P1017|MHI2Q_CN_AUG22_K1004|MHI2Q_CN_AUG22_P1404) return 0 ;;
    esac
    return 1
}
OLD_FW_MARK=/tmp/carplay_unverified_fw_ok

# Another CarPlay cluster mod takes the cluster video and rewrites the CarPlay configuration,
# so this patch cannot work next to it (#39 mibr, #53 MIBSI).  Refused once like an
# unverified train; a second run in the same power cycle installs anyway.
foreign_mods() {   # names of the other CarPlay mods found on the unit, space-separated
    m=
    # The MIBSI uninstaller can leave the directory behind after removing its files.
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
FOREIGN_MARK=/tmp/carplay_foreign_mod_ok

backup_once() {
    [ -e "$2" ] && return 0
    _btmp=$2.tmp.$$
    cp -p "$1" "$_btmp" && mv -f "$_btmp" "$2" || { rm -f "$_btmp"; echo "FAILED backup $2"; return 1; }
}

# List every payload file into $2.  Normally from manifest.txt (written by
# prepare_install.sh), checking each file on its own: no walk of the card at all, and a
# partly copied card fails by name.  Without a manifest (hand-staged card) fall back to
# find.  QNX fs-dos cannot stat ".." inside the folders of some FAT cards: find then
# reports "./dir/..: Filename too long" and exits 1 although the list is complete.
# Tolerate exactly that error; anything else (or an empty list) still fails.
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

# ---- 5.1 / UpMix only on an amplifier with the 6-channel route ----------------
# The startup ships with AUDIO_SPATIAL=1 (the whole PCM6 path: 5.1, Spatial Audio, UpMix).
# Without an external amplifier it is rewritten to stock stereo; AUDIO_STEREO_UPMIX=off alone
# would not do, the bypass still rides the six-channel path.
STARTUP=/mnt/app/root/hooks/carplay_startup.sh
gate_audio() {
    read_amp
    amp_external=0
    case $AMP in
        external)
            echo "  Amplifier: external (Sound_System 2, B&O/Bose over MOST) - CarPlay 5.1 and UpMix on"
            amp_external=1 ;;
        internal) echo "  Amplifier: internal (Sound_System 1) - rate upgrades only; no boost or sample processing" ;;
        *)        echo "  WARN amplifier coding unreadable - rate upgrades only; no boost or sample processing" ;;
    esac
    [ -f "$STARTUP" ] || { echo "  WARN no $STARTUP to switch to stereo"; return 0; }
    tmp=$STARTUP.carplay-new.$$
    : > "$tmp" || { echo "FAILED create $tmp"; return 1; }
    amp_policy_written=0
    deva_patched=${DEVA_PATCHED:-0}
    deva_channels=${DEVA_CHANNELS:-6}
    # a stock driver has no 6-channel geometry either
    if [ "$deva_patched" != 1 ] && [ "$amp_external" = 1 ]; then
        amp_external=0; deva_channels=2; AMP="$AMP, stock deva"
        echo "  WARN deva-ctrl-qc.so is stock - CarPlay 5.1 and UpMix stay off"
    fi
    amp_512=0
    if [ "$amp_external" = 1 ] && { [ -f /net/rcc/mnt/efs-persist/SWDL/amp_512 ] || [ -f /HBpersistence/SWDL/amp_512 ]; }; then
        amp_512=1
        if [ "$deva_channels" = 8 ]; then
            echo "  Amplifier firmware: J525 5.1.2 marker detected + 8ch deva/acdb - Atmos 5.1.2 passthrough + clear_512 UpMix on"
        else
            echo "  Amplifier firmware: J525 5.1.2 marker detected (6ch driver) - clear_512 UpMix, Atmos downmix"
        fi
    fi
    while IFS= read -r line || [ -n "$line" ]; do
        if [ "$amp_policy_written" = 0 ]; then
            amp_policy_written=1
            case $line in
                '#!'*) printf '%s\nexport AUDIO_EXTERNAL_AMP=%s\nexport AUDIO_DEVA_PATCHED=%s\nexport AUDIO_DEVA_CHANNELS=%s\n' "$line" "$amp_external" "$deva_patched" "$deva_channels"; continue ;;
            esac
            printf 'export AUDIO_EXTERNAL_AMP=%s\nexport AUDIO_DEVA_PATCHED=%s\nexport AUDIO_DEVA_CHANNELS=%s\n' "$amp_external" "$deva_patched" "$deva_channels"
        fi
        case $line in
            "export AUDIO_EXTERNAL_AMP="*) continue ;;
            "export AUDIO_DEVA_PATCHED="*) continue ;;
            "export AUDIO_DEVA_CHANNELS="*) continue ;;
            "export AUDIO_SPATIAL="*)
                [ "$amp_external" = 1 ] || line="export AUDIO_SPATIAL=0  # set by the installer: $AMP amplifier" ;;
            "export AUDIO_SPATIAL_ATMOS="*)
                [ "$amp_external" = 1 ] || line="export AUDIO_SPATIAL_ATMOS=0" ;;
            "export AUDIO_SPATIAL_ATMOS_MODE="*)
                [ "$amp_external" = 1 ] || line="export AUDIO_SPATIAL_ATMOS_MODE=downmix" ;;
            "export AUDIO_UPMIX_PROFILE="*)
                [ "$amp_external" = 1 ] || line="export AUDIO_UPMIX_PROFILE=stock_51" ;;
            "export AUDIO_UPMIX_BLEED_CANCEL="*)
                continue ;;
        esac
        printf '%s\n' "$line"
    done < "$STARTUP" >> "$tmp"
    [ "$(grep -c '^export AUDIO_EXTERNAL_AMP=' "$tmp")" = 1 ] || { rm -f "$tmp"; echo "FAILED: duplicate amplifier policy in $STARTUP"; return 1; }
    [ "$(grep -c '^export AUDIO_DEVA_PATCHED=' "$tmp")" = 1 ] || { rm -f "$tmp"; echo "FAILED: duplicate driver policy in $STARTUP"; return 1; }
    [ "$(grep -c '^export AUDIO_DEVA_CHANNELS=' "$tmp")" = 1 ] || { rm -f "$tmp"; echo "FAILED: duplicate channel policy in $STARTUP"; return 1; }
    if [ "$amp_external" = 0 ]; then
        grep -q '^export AUDIO_SPATIAL=0 ' "$tmp" || { rm -f "$tmp"; echo "FAILED: no AUDIO_SPATIAL line in $STARTUP"; return 1; }
    fi
    chmod 755 "$tmp" && mv -f "$tmp" "$STARTUP" || { rm -f "$tmp"; echo "FAILED activate $STARTUP"; return 1; }
}

# ---- smartphone_integrator.json: replace the "carplay" child by path ----------
patch_json() {
    FRAG=$RES/carplay_child.json
    [ -f "$CFG" ]  || { echo "  WARN no SI config at $CFG - skipping json"; return 0; }
    [ -f "$FRAG" ] || { echo "  WARN no carplay_child.json resource - skipping json"; return 0; }
    tmp=$CFG.carplay-new.$$
    : > "$tmp" || { echo "FAILED create $tmp"; return 1; }
    state=copy; hits=0; depth=0
    while IFS= read -r line || [ -n "$line" ]; do
        if [ "$state" = copy ]; then
            case $line in
                *'"carplay"'*:*)
                    set -f; set -- $line; set +f
                    compact=; for part in "$@"; do compact=$compact$part; done
                    [ "$compact" = '"carplay":{' ] || { echo "  WARN unsupported carplay layout"; rm -f "$tmp"; return 1; }
                    hits=$((hits+1)); state=skip; depth=0 ;;
                *) printf '%s\n' "$line" >> "$tmp"; continue ;;
            esac
        fi
        opens=$(count_char "$line" '{'); closes=$(count_char "$line" '}')
        depth=$((depth + opens - closes))
        if [ "$depth" -le 0 ]; then
            printf '        "carplay": ' >> "$tmp"
            cat "$FRAG" >> "$tmp"
            printf '%s\n' "${line##*\}}" >> "$tmp"       # keep the trailing comma
            state=copy
        fi
    done < "$CFG"
    [ "$hits" = 1 ] && [ "$state" = copy ] || { echo "  WARN expected one carplay child (hits=$hits)"; rm -f "$tmp"; return 1; }
    o=$(grep -c '"exec"' "$CFG"); n=$(grep -c '"exec"' "$tmp")
    [ "$o" = "$n" ] || { echo "  WARN SI child count changed ($o->$n)"; rm -f "$tmp"; return 1; }
    grep -q 'carplay_startup.sh' "$CFG" || backup_once "$CFG" "$CFG.carplay-stock" || { rm -f "$tmp"; return 1; }
    chmod 644 "$tmp"; mv -f "$tmp" "$CFG" && echo "  SI json patched" || return 1
    patch_otg_cleanup
}

# SI's usb.otgStackCleanupScript tears NCM down after every session with no identity;
# point it at our wrapper, which passes the ended session's NCM generation to stopncm.sh.
OTG_CLEANUP=/mnt/app/root/hooks/carplay_ncm_cleanup.sh
patch_otg_cleanup() {
    grep -q "\"otgStackCleanupScript\":\"$OTG_CLEANUP\"" "$CFG" && { echo "  SI otg cleanup already ours"; return 0; }
    [ "$(grep -c '"otgStackCleanupScript":"/etc/scripts/stopncm.sh"' "$CFG")" = 1 ] ||
        { echo "  WARN SI otgStackCleanupScript not the stock stopncm.sh - left as-is"; return 0; }
    tmp=$CFG.carplay-new.$$; : > "$tmp" || { echo "FAILED create $tmp"; return 1; }
    while IFS= read -r line || [ -n "$line" ]; do
        case $line in *'"otgStackCleanupScript":"/etc/scripts/stopncm.sh"'*)
            line=${line%%/etc/scripts/stopncm.sh*}$OTG_CLEANUP${line#*/etc/scripts/stopncm.sh} ;;
        esac
        printf '%s\n' "$line" >> "$tmp"
    done < "$CFG"
    grep -q "\"otgStackCleanupScript\":\"$OTG_CLEANUP\"" "$tmp" || { echo "  WARN SI otg cleanup edit failed"; rm -f "$tmp"; return 1; }
    chmod 644 "$tmp"; mv -f "$tmp" "$CFG" && echo "  SI otg cleanup -> $OTG_CLEANUP"
}

# ---- NCM fence: generation-aware startncm/stopncm + usblauncher_otg.lua ------
# Fixes the fast-replug race where a late teardown destroys the new carplay0
# (docs/connect-and-usb/USB_REPLUG_RECOVERY.md).  The two scripts are whole files, so only over
# the exact stock they were written against (MU1316 P5087) or our own copy; usblauncher_otg.lua
# gets only its two NCM command lines patched, so stock, our current fence and any older one
# all end the same.  Anything else is left alone - the scripts and the Lua work independently,
# so a skip is never half-broken.  The unit has no cmp: compare as text.  An older copy of our
# own scripts (marker line) counts as ours, so a script update still installs.  The scripts'
# stock copy for uninstall comes from the bundled original with the file's mode, so it is exact
# and executable even if an older install already replaced the file.
NCM_SCRIPTS="/mnt/system/etc/scripts/startncm.sh /mnt/system/etc/scripts/stopncm.sh"
NCM_LUA=/mnt/system/etc/usblauncher_otg.lua
NCM_FILES="$NCM_SCRIPTS $NCM_LUA"
NCM_MARK='Generation-aware replacement for the stock MU1316'
same_text() { [ -f "$1" ] && [ -f "$2" ] && [ "$(cat "$1")" = "$(cat "$2")" ]; }
ncm_known() {   # $1 = on-unit script: stock, current payload, or an older copy of ours
    same_text "$1" "$RES/ncm/stock/${1##*/}" || same_text "$1" "$RES/ncm/payload/${1##*/}" ||
        grep -q "$NCM_MARK" "$1" 2>/dev/null
}
# ncm_lua <in> <out>: the start command gets the USB generation args, the stop command the
# CarLife-aware block (kept if already there).  Fails unless each line is found exactly once.
ncm_lua() {
    n_start=0; n_stop=0; block=0
    grep -q 'stopncm.sh carplay0' "$1" && block=1
    while IFS= read -r line || [ -n "$line" ]; do
        ind=${line%%[! ]*}
        case ${line#"$ind"} in      # the whole statement only: anything else on the line is not ours to edit
            'return ("/etc/scripts/startncm.sh " .. Device_Stack.path .. " " .. interface .. " " .. iopkt_instance)'|\
            'return ("/etc/scripts/startncm.sh " .. Device_Stack.path .. " " .. interface .. " " .. iopkt_instance .. " $(busno) $(devno) $(iface)")')
                n_start=$((n_start + 1))
                line=$ind'return ("/etc/scripts/startncm.sh " .. Device_Stack.path .. " " .. interface .. " " .. iopkt_instance .. " $(busno) $(devno) $(iface)")' ;;
            'return "/etc/scripts/stopncm.sh"')
                if [ $block = 0 ]; then
                    n_stop=$((n_stop + 1))
                    # one %s per line: the unit's printf does not reuse the format for extra args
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
            cp "$RES/ncm/stock/$n" "$dest.carplay-stock" && chmod $(mode_for "$dest") "$dest.carplay-stock" ||
                { echo "FAILED backup $dest"; rm -f "$dest.carplay-stock"; return 1; }
        fi
        if same_text "$dest" "$RES/ncm/payload/$n"; then echo "  $dest already fenced"; continue; fi
        tmp=$dest.carplay-new.$$
        cp "$RES/ncm/payload/$n" "$tmp" && chmod $(mode_for "$dest") "$tmp" && mv -f "$tmp" "$dest" ||
            { echo "FAILED install $dest"; rm -f "$tmp"; return 1; }
        echo "  $dest"
    done
    dest=$NCM_LUA; tmp=$dest.carplay-new.$$
    # the stock backup when the unit's copy does not patch: the 10-14 release left a broken one (#39)
    { [ -f "$dest" ] && ncm_lua "$dest" "$tmp"; } || { [ -f "$dest.carplay-stock" ] && ncm_lua "$dest.carplay-stock" "$tmp"; } ||
        { rm -f "$tmp"; echo "  WARN $dest has no single NCM start/stop command - its fence skipped (firmware differs)"; return 0; }
    if same_text "$tmp" "$dest"; then rm -f "$tmp"; echo "  $dest already fenced"; return 0; fi
    if [ ! -e "$dest.carplay-stock" ]; then
        # the unit's own file when untouched; a fence of ours was only ever made over the bundled stock
        src=$dest   # (QNX grep has no alternation: one pattern per call)
        grep -q 'stopncm.sh carplay0' "$dest" && src=$RES/ncm/stock/${dest##*/}
        grep -q 'iopkt_instance .. " $(busno)' "$dest" && src=$RES/ncm/stock/${dest##*/}
        cp "$src" "$dest.carplay-stock" && chmod $(mode_for "$dest") "$dest.carplay-stock" ||
            { echo "FAILED backup $dest"; rm -f "$tmp" "$dest.carplay-stock"; return 1; }
    fi
    chmod $(mode_for "$dest") "$tmp" && mv -f "$tmp" "$dest" || { echo "FAILED install $dest"; rm -f "$tmp"; return 1; }
    echo "  $dest (NCM commands patched)"
}

# ---- pf: widen the CarPlay TCP rule in every profile (MANDATORY) --------------
# When WIRELESS_ACTIVE=1, also insert the 4 uap0 ($wlan_if) rules before
# "# WLAN to WLAN traffic" (identical to wireless/firewall/build_offline.py).
patch_pf() {
    seen=0
    for profile in $PROFILES; do
        src=/mnt/system/etc/$profile
        [ -f "$src" ] || continue
        seen=$((seen+1))
        need_widen=1
        grep -q ' 6030:6032,' "$src" && need_widen=0
        need_wlan=0
        need_wlan_q=0
        if [ "${WIRELESS_ACTIVE:-0}" = 1 ]; then
            if ! grep -q 'Wireless CarPlay on the local access point' "$src" &&
               grep -q '^# WLAN to WLAN traffic$' "$src" &&
               grep -q '^block in quick on \$wlan_if from any to (\$wlan_if)$' "$src"; then
                need_wlan=1
            elif grep -q 'Wireless CarPlay on the local access point' "$src" &&
                 grep -q '^# WLAN to WLAN traffic$' "$src" &&
                 { ! grep -q 'port { 6030:6031, 6100, 7000:7001, 7100 } keep state allow-opts queue(video_out, video_ack)' "$src" ||
                   ! grep -q '^pass out quick on \$wlan_if inet proto udp from any to 224\.0\.0\.251 port 5353 allow-opts queue(control_out, control_ack)$' "$src"; }; then
                need_wlan_q=1
            fi
        fi
        if [ "$need_widen" = 0 ] && [ "$need_wlan" = 0 ] && [ "$need_wlan_q" = 0 ]; then
            echo "  pf $profile already up to date"
            continue
        fi
        tmp=$src.carplay-new.$$; : > "$tmp"; hits=0; wlan_hits=0; skip_wlan=0
        while IFS= read -r line || [ -n "$line" ]; do
            if [ "$need_widen" = 1 ]; then
                case $line in 'pass in quick on carplay0 proto tcp from any to any port {'*)
                    for tok in ' 6030,' ' 6030:6031,' ' 6030:6033,'; do
                        case $line in *"$tok"*) line=${line%%"$tok"*}' 6030:6032,'${line#*"$tok"}; hits=$((hits+1)); break ;; esac
                    done ;;
                esac
            fi
            if [ "$need_wlan_q" = 1 ]; then
                if [ "$skip_wlan" = 0 ]; then
                    case $line in '# Wireless CarPlay on the local access point'*)
                        skip_wlan=1; continue ;;
                    esac
                elif [ "$line" = '# WLAN to WLAN traffic' ]; then
                    skip_wlan=0
                else
                    continue
                fi
            fi
            if { [ "$need_wlan" = 1 ] || [ "$need_wlan_q" = 1 ]; } && [ "$line" = '# WLAN to WLAN traffic' ]; then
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
        done < "$src"
        if [ "$need_widen" = 1 ] && [ "$hits" != 1 ]; then
            echo "  WARN pf $profile: rule hits=$hits (expected 1); left as-is"; rm -f "$tmp"; continue
        fi
        if { [ "$need_wlan" = 1 ] || [ "$need_wlan_q" = 1 ]; } && [ "$wlan_hits" != 1 ]; then
            echo "  WARN pf $profile: WLAN anchor hits=$wlan_hits (expected 1); left as-is"; rm -f "$tmp"; continue
        fi
        backup_once "$src" "$src.carplay-stock" || { rm -f "$tmp"; continue; }
        chmod 644 "$tmp"; mv -f "$tmp" "$src" &&
            echo "  pf $profile updated (widen=$need_widen wireless=$need_wlan)"
    done
    [ "$seen" -gt 0 ] || echo "  WARN no pf profiles found"
}

# ---- dio_manager.json: register the route-guidance message IDs ----------------
# The Cinemo iAP2 SDK passes only listed messages. The hook's Identify patch makes
# iOS offer route guidance but does not touch these lists. The file carries "##"
# comment lines, so it is edited as text: IDs are appended before the list's "]".
add_ids() {   # $1 = line holding one list, rest = IDs; prints the new line
    l=$1; shift
    for id in "$@"; do
        case $l in *"\"$id\""*) continue ;; esac
        head=${l%%]*}; tail=${l#*]}
        case $head in *'[') l=$head'"'$id'"]'$tail ;; *) l=$head', "'$id'"]'$tail ;; esac
    done
    printf '%s\n' "$l"
}
del_ids() {   # $1 = line holding one list, rest = IDs that belong to the other list; prints the new line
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
# Every iAP2 message the hook relies on, stock ones included: each is added only when missing,
# so a dio_manager.json that something else trimmed is repaired too; an ID found in the wrong
# list is moved (0x5203 among the received IDs kept CarPlay from starting, issue #23).  iOS identifies a feature
# only when every REQUIRED message of its group is declared, and rejects the group otherwise
# (accessoryd 27.0 __checkIdentificationInfo.kMsg*List, same rule in 26.1); required = *:
#   now playing (cover art)  sent 0x5000* 0x5002*          received 0x5001*
#   power (phone battery)    sent 0xAE00* 0xAE02*          received 0xAE01*
#   location (PASCD)         sent 0xFFFB*                  received 0xFFFA* 0xFFFC*
#   call state / comms       sent 0x4154* 0x4157*          received 0x4155* 0x4158*
#   call control             sent 0x415B 0x415C 0x415D 0x415F 0x4160 (Accept/End/Swap/Hold/Mute)
#   list updates             sent 0x4170*                  received 0x4171*
#   route guidance           sent 0x5200* 0x5203*          received 0x5201* 0x5202* 0x5204
#   vehicle status           sent 0xA101*                  received 0xA100* 0xA102*
#   app links (1-8 buttons)  sent 0xAD00* 0xAD02* 0xAD03   received 0xAD01* 0xAD04
DIO_SENT_IDS="0x5000 0x5002 0xAE00 0xAE02 0xFFFB 0x4154 0x4157 0x415B 0x415C 0x415D 0x415F 0x4160 0x4170 0x5200 0x5203 0xA101 0xAD00 0xAD02 0xAD03"
DIO_RECV_IDS="0x5001 0xAE01 0xFFFA 0xFFFC 0x4155 0x4158 0x4171 0x5201 0x5202 0x5204 0xA100 0xA102 0xAD01 0xAD04"
# "nmea":"0xNNNN" is the NMEA bitmask dio advertises in Identify (LocationInformationComponent).
# Bit 0x08 = PASCD (VehicleSpeedData): the hook supplies the wheel-speed sentences.
add_nmea_speed() {   # $1 = line; prints the new line
    l=$1; pre=${l%%\"nmea\":\"*}; v=${l#*\"nmea\":\"}; rest=${v#*\"}; v=${v%%\"*}
    case $v in 0x[0-9A-Fa-f]*) printf '%s"nmea":"0x%04X"%s\n' "$pre" $((v | 8)) "$rest" ;; *) printf '%s\n' "$l" ;; esac
}
patch_dio() {
    [ -f "$DIO" ] || { echo "  WARN no $DIO - route guidance will not arrive"; return 0; }
    tmp=$DIO.carplay-new.$$; : > "$tmp" || { echo "FAILED create $tmp"; return 1; }
    sent=0; recv=0; changed=0
    while IFS= read -r line || [ -n "$line" ]; do
        case $line in
            *'##'*) new=$line ;;
            *'"MessagesSentByAccessory":['*']'*)
                sent=$((sent+1)); new=$(add_ids "$(del_ids "$line" $DIO_RECV_IDS)" $DIO_SENT_IDS) ;;
            *'"MessagesReceivedFromDevice":['*']'*)
                recv=$((recv+1)); new=$(add_ids "$(del_ids "$line" $DIO_SENT_IDS)" $DIO_RECV_IDS) ;;
            *'"nmea":"0x'*)
                new=$(add_nmea_speed "$line") ;;
            *) new=$line ;;
        esac
        [ "$new" = "$line" ] || { line=$new; changed=1; }
        printf '%s\n' "$line" >> "$tmp"
    done < "$DIO"
    if [ "$sent" != 1 ] || [ "$recv" != 1 ]; then
        echo "  WARN dio_manager.json: lists sent=$sent recv=$recv (expected 1/1); left as-is"; rm -f "$tmp"; return 1
    fi
    n=0; want=0
    for id in $DIO_SENT_IDS $DIO_RECV_IDS; do want=$((want+1)); grep -q "\"$id\"" "$tmp" && n=$((n+1)); done
    [ "$n" = "$want" ] || { echo "  WARN dio_manager.json: only $n/$want IDs after edit; left as-is"; rm -f "$tmp"; return 1; }
    if [ "$changed" = 0 ]; then echo "  dio_manager.json IDs already registered"; rm -f "$tmp"; return 0; fi
    backup_once "$DIO" "$DIO.carplay-stock" || { rm -f "$tmp"; return 1; }
    chmod 644 "$tmp"; mv -f "$tmp" "$DIO" && echo "  dio_manager.json: all hook message IDs registered (nmea +PASCD)"
}

# ---- lang_data.zip: the Sound effects "CarPlay UpMix" row texts --------------------------
# carplay/carplay_lang.py (with our ldzip.py) puts the CarPlay settings texts into
# every HMIToneEvoHigh locale; idempotent, atomic.  It needs M.I.B.'s micropython
# (apps/sbin/beta on the SD, or one installed by M.I.B. tools).  The jar has no copy of
# the texts: without this step the row has empty labels, so a failure is loud.  The first
# install keeps the zip as .carplay-stock (an upgrade keeps that first copy) and uninstall
# puts it back - which also drops any OTHER patch's text edits made after our install
# (e.g. luka-collection): re-apply those after an uninstall.
LANG_ZIP=/mnt/app/eso/hmi/lsd/jars/lang_data.zip
find_mp() {   # M.I.B.'s micropython (apps/sbin/beta on the SD, or one M.I.B. tools installed)
    mp=${CARPLAY_MICROPYTHON:-}
    [ -n "$mp" ] && return 0
    for c in "$D/../apps/sbin/beta/micropython" /fs/sda0/apps/sbin/beta/micropython /fs/sdb0/apps/sbin/beta/micropython "$(command -v micropython 2>/dev/null)"; do
        [ -n "$c" ] && [ -f "$c" ] && { mp=$c; return 0; }
    done
    return 1
}
patch_lang() {
    find_mp || { echo "  WARN no M.I.B. micropython - CarPlay UpMix row will have NO labels"; return 0; }
    [ -f "$LANG_ZIP" ] || { echo "  WARN no $LANG_ZIP - CarPlay UpMix row will have NO labels"; return 0; }
    backup_once "$LANG_ZIP" "$LANG_ZIP.carplay-stock" || return 0
    rm -f "$LANG_ZIP.carplay-new"
    # the zip is read whole (US 0.5 MB, EU 4.2 MB, 16 MB heap measured); default micropython
    # heaps are smaller.  A build without -X support gets one plain try.
    if "$mp" -X heapsize=32M "$RES/carplay_lang.py" "$LANG_ZIP" || "$mp" "$RES/carplay_lang.py" "$LANG_ZIP"; then
        chmod 644 "$LANG_ZIP" 2>/dev/null || true
    else
        rm -f "$LANG_ZIP.carplay-new"
        chmod 644 "$LANG_ZIP" 2>/dev/null || true
        echo "  WARN CarPlay texts not added - the settings rows will have NO labels"
    fi
}

# ---- smartphone_integrator: SI error re-arm, patched into THIS unit's own binary --------
# carplay/binpatch.py (deploy/binpatch/ in the repo) finds the one instruction by its surrounding code, so every train
# whose SI has that code gets the fix (P5087, P5092 and K1004 do) and anything else keeps
# its stock SI.  It always patches the stock copy (.carplay-stock once it exists).
SI_BIN=/mnt/app/eso/bin/apps/smartphone_integrator
patch_si() {
    find_mp || { echo "  smartphone_integrator left stock (the USB reconnect fix needs M.I.B. micropython)"; return 0; }
    [ -f "$SI_BIN" ] || { echo "  WARN no $SI_BIN"; return 0; }
    if [ -d "$RES/wireless" ] && [ -f "$RES/wireless_install.py" ]; then
        if "$mp" -X heapsize=8M "$RES/wireless_install.py" is-si-launcher "$RES/wireless" "$SI_BIN" > /dev/null 2>&1; then
            echo "  $SI_BIN already has the wireless SI launcher"
            return 0
        fi
    fi
    src=$SI_BIN
    rm -f "$SI_BIN.carplay-new"
    # the SI is read whole (0.8 MB): default micropython heaps are smaller (MemoryError on the unit)
    # binpatch's own messages are for a manual run; the lines below say the same in plain words
    "$mp" -X heapsize=8M "$RES/binpatch.py" smartphone_integrator "$src" "$SI_BIN.carplay-new" > /dev/null; rc=$?
    case $rc in
        0) backup_once "$SI_BIN" "$SI_BIN.carplay-stock" || { rm -f "$SI_BIN.carplay-new"; return 1; }
           chmod 755 "$SI_BIN.carplay-new" && mv -f "$SI_BIN.carplay-new" "$SI_BIN" ||
               { rm -f "$SI_BIN.carplay-new"; echo "FAILED activate $SI_BIN"; return 1; }
           echo "  $SI_BIN (USB reconnect fix added)" ;;
        3) echo "  $SI_BIN already has the USB reconnect fix" ;;
        *) rm -f "$SI_BIN.carplay-new"; echo "  smartphone_integrator left stock (no USB reconnect fix for this firmware)" ;;
    esac
    return 0
}

# ---- libairplay: set both decoder command queues to 2 on the unit's own library -----
# Shared text cannot be made writable on production QNX. Patch on disk instead;
# existing mappings keep their old inode until the next CarPlay process starts.
AIRPLAY_LIB=/mnt/app/eso/lib/libairplay.so
patch_airplay_decoder() {
    find_mp || { echo "  WARN no M.I.B. micropython - decoder queues stay stock"; return 0; }
    [ -f "$AIRPLAY_LIB" ] || { echo "  WARN no $AIRPLAY_LIB"; return 0; }
    src=$AIRPLAY_LIB
    rm -f "$AIRPLAY_LIB.carplay-new"
    "$mp" -X heapsize=8M "$RES/binpatch.py" airplay_decoder "$src" "$AIRPLAY_LIB.carplay-new"; rc=$?
    case $rc in
        0) backup_once "$AIRPLAY_LIB" "$AIRPLAY_LIB.carplay-stock" || { rm -f "$AIRPLAY_LIB.carplay-new"; return 1; }
           chmod 755 "$AIRPLAY_LIB.carplay-new" && mv -f "$AIRPLAY_LIB.carplay-new" "$AIRPLAY_LIB" ||
               { rm -f "$AIRPLAY_LIB.carplay-new"; echo "FAILED activate $AIRPLAY_LIB"; return 1; }
           echo "  $AIRPLAY_LIB (both decoder queues set to 2)" ;;
        3) echo "  $AIRPLAY_LIB already has depth-2 decoder queues" ;;
        *) rm -f "$AIRPLAY_LIB.carplay-new"; echo "  WARN decoder queues unchanged (unsupported library)" ;;
    esac
    return 0
}

# ---- mcd: detector fan-out coalescing, patched into THIS unit's own binary ------------
# Same signature patcher as the SI fix; mcd is byte-identical on P5087/P5092/K1004, so one
# patch covers all three.  Replaces the detector loop's sigwaitinfo wait with delay(200),
# capping media-watch scans at ~5 Hz/thread.  Non-fatal: mcd stays stock if it does not match.
MCD_BIN=/mnt/app/armle/usr/sbin/mcd
patch_mcd() {
    find_mp || { echo "  WARN no M.I.B. micropython - mcd stays stock (no fan-out coalescing)"; return 0; }
    [ -f "$MCD_BIN" ] || { echo "  WARN no $MCD_BIN"; return 0; }
    src=$MCD_BIN
    rm -f "$MCD_BIN.carplay-new"
    "$mp" -X heapsize=8M "$RES/binpatch.py" mcd "$src" "$MCD_BIN.carplay-new"; rc=$?
    case $rc in
        0) backup_once "$MCD_BIN" "$MCD_BIN.carplay-stock" || { rm -f "$MCD_BIN.carplay-new"; return 1; }
           chmod 755 "$MCD_BIN.carplay-new" && mv -f "$MCD_BIN.carplay-new" "$MCD_BIN" ||
               { rm -f "$MCD_BIN.carplay-new"; echo "FAILED activate $MCD_BIN"; return 1; }
           echo "  $MCD_BIN (detector fan-out coalescing patched in)" ;;
        3) echo "  $MCD_BIN already carries the fan-out coalescing" ;;
        *) rm -f "$MCD_BIN.carplay-new"; echo "  WARN mcd stays stock (no fan-out coalescing)" ;;
    esac
    return 0
}

# ---- mcd.conf: lower detector-thread priority (11,10 -> 11,3) so media-watch scans run on
# slack CPU.  In-place sed, idempotent, train-agnostic: only the active Priority lines are
# rewritten; the device list, commented lines and everything else stay exactly stock.
MCD_CONF=/mnt/system/etc/mcd.conf
patch_mcd_conf() {
    [ -f "$MCD_CONF" ] || { echo "  WARN no $MCD_CONF"; return 0; }
    grep -q '^Priority[[:space:]]*=[[:space:]]*11,10$' "$MCD_CONF" ||
        { echo "  $MCD_CONF already at lowered detector priority"; return 0; }
    backup_once "$MCD_CONF" "$MCD_CONF.carplay-stock" || return 1
    tmp=$MCD_CONF.carplay-new.$$
    sed 's/^\(Priority[[:space:]]*=[[:space:]]*11\),10$/\1,3/' "$MCD_CONF" > "$tmp" &&
        chmod 644 "$tmp" && mv -f "$tmp" "$MCD_CONF" ||
        { rm -f "$tmp"; echo "FAILED patch $MCD_CONF"; return 1; }
    echo "  $MCD_CONF (detector priority 11,10 -> 11,3)"
}


# ---- deva-ctrl-qc.so: 6-channel (or 8-channel 5.1.2) PCM + 48 kHz nav + 24 kHz voice/calls ----
DEVA_LIB=/mnt/app/armle/lib/dll/deva-ctrl-qc.so
ACDB_FILE=/mnt/system/etc/acdb/mmx2_8064/Speaker_cal.acdb
# Sets DEVA_PATCHED (1 = the driver has the 6ch/8ch / 48 kHz / 24 kHz geometry) and DEVA_CHANNELS (6 or 8);
# gate_audio hands them to the hook, which otherwise would offer formats a stock driver cannot play.
patch_deva() {
    DEVA_PATCHED=0
    DEVA_CHANNELS=6
    [ -n "${AMP:-}" ] || read_amp
    want_512=0
    if [ "${AMP:-}" = external ] && { [ -f /net/rcc/mnt/efs-persist/SWDL/amp_512 ] || [ -f /HBpersistence/SWDL/amp_512 ]; }; then
        want_512=1
    fi
    find_mp || {
        if [ -f "$DEVA_LIB.carplay-stock" ]; then
            DEVA_PATCHED=1; echo "  WARN no M.I.B. micropython - $DEVA_LIB left as patched earlier"
        else
            echo "  WARN no M.I.B. micropython - deva-ctrl-qc.so stays stock, CarPlay keeps stock voice/nav formats"
        fi
        return 0
    }
    [ -f "$DEVA_LIB" ] || { echo "  WARN no $DEVA_LIB"; return 0; }
    # Always patch from stock backup when present so 5.1 <-> 5.1.2 switches cleanly.
    src=$DEVA_LIB
    [ -f "$DEVA_LIB.carplay-stock" ] && src="$DEVA_LIB.carplay-stock"

    # For 5.1.2, stage BOTH acdb_512 and deva_512 before activating either; never pair 8ch deva with 6-slot stock ACDB.
    if [ "$want_512" = 1 ]; then
        acdb_state=0 # 0=unavailable, 1=staged in .carplay-new, 3=already patched
        if [ -f "$ACDB_FILE" ]; then
            acdb_src=$ACDB_FILE
            [ -f "$ACDB_FILE.carplay-stock" ] && acdb_src="$ACDB_FILE.carplay-stock"
            rm -f "$ACDB_FILE.carplay-new"
            "$mp" -X heapsize=8M "$RES/binpatch.py" acdb_512 "$acdb_src" "$ACDB_FILE.carplay-new"; acdb_rc=$?
            case $acdb_rc in
                0) acdb_state=1 ;;
                3) acdb_state=3 ;;
                *) rm -f "$ACDB_FILE.carplay-new"; echo "  WARN $ACDB_FILE patch failed (rc=$acdb_rc) - falling back to 6ch 5.1" ;;
            esac
        else
            echo "  WARN $ACDB_FILE missing - falling back to 6ch 5.1"
        fi

        if [ "$acdb_state" != 0 ]; then
            rm -f "$DEVA_LIB.carplay-new"
            "$mp" -X heapsize=8M "$RES/binpatch.py" deva_512 "$src" "$DEVA_LIB.carplay-new"; rc=$?
            case $rc in
                0|3)
                    if [ "$acdb_state" = 1 ]; then
                        backup_once "$ACDB_FILE" "$ACDB_FILE.carplay-stock" || { rm -f "$ACDB_FILE.carplay-new" "$DEVA_LIB.carplay-new"; return 1; }
                        chmod 644 "$ACDB_FILE.carplay-new" && mv -f "$ACDB_FILE.carplay-new" "$ACDB_FILE" ||
                            { rm -f "$ACDB_FILE.carplay-new" "$DEVA_LIB.carplay-new"; echo "FAILED activate $ACDB_FILE"; return 1; }
                        echo "  $ACDB_FILE (dev 78 TDM 8-slot 5.1.2 patched in)"
                    else
                        echo "  $ACDB_FILE already patched (8-slot 5.1.2)"
                    fi
                    if [ "$rc" = 0 ]; then
                        if ! backup_once "$DEVA_LIB" "$DEVA_LIB.carplay-stock" ||
                           ! (chmod 755 "$DEVA_LIB.carplay-new" && mv -f "$DEVA_LIB.carplay-new" "$DEVA_LIB"); then
                            rm -f "$DEVA_LIB.carplay-new"
                            [ "$acdb_state" = 1 ] && [ -f "$ACDB_FILE.carplay-stock" ] && mv -f "$ACDB_FILE.carplay-stock" "$ACDB_FILE"
                            echo "FAILED activate $DEVA_LIB"
                            return 1
                        fi
                        echo "  $DEVA_LIB (8ch 5.1.2 PCM + 48kHz nav + 24kHz voice/calls patched in)"
                    else
                        echo "  $DEVA_LIB already patched (8ch 5.1.2 PCM)"
                    fi
                    DEVA_PATCHED=1; DEVA_CHANNELS=8
                    return 0 ;;
                *) rm -f "$ACDB_FILE.carplay-new" "$DEVA_LIB.carplay-new"
                   echo "  WARN $DEVA_LIB deva_512 failed (rc=$rc) - falling back to 6ch" ;;
            esac
        fi
    fi

    # Standard 6ch 5.1 path (also fallback if 5.1.2 ACDB/deva unavailable).
    rm -f "$DEVA_LIB.carplay-new"
    "$mp" -X heapsize=8M "$RES/binpatch.py" deva "$src" "$DEVA_LIB.carplay-new"; rc=$?
    case $rc in
        0) backup_once "$DEVA_LIB" "$DEVA_LIB.carplay-stock" || { rm -f "$DEVA_LIB.carplay-new"; return 1; }
           chmod 755 "$DEVA_LIB.carplay-new" && mv -f "$DEVA_LIB.carplay-new" "$DEVA_LIB" ||
               { rm -f "$DEVA_LIB.carplay-new"; echo "FAILED activate $DEVA_LIB"; return 1; }
           DEVA_PATCHED=1; DEVA_CHANNELS=6
           echo "  $DEVA_LIB (6ch PCM + 48kHz nav + 24kHz voice/calls patched in)" ;;
        3) DEVA_PATCHED=1; DEVA_CHANNELS=6
           echo "  $DEVA_LIB already patched (6ch PCM)" ;;
        *) rm -f "$DEVA_LIB.carplay-new"; echo "  WARN $DEVA_LIB stays stock (unsupported library), CarPlay keeps stock voice/nav formats" ;;
    esac
    if [ -f "$ACDB_FILE.carplay-stock" ]; then
        mv -f "$ACDB_FILE.carplay-stock" "$ACDB_FILE" && echo "  restored $ACDB_FILE (5.1)"
    fi
    return 0
}

# ---- libdm_modMain.so: fix GLES2 SRC_OVER alpha blend for multi-layer main contexts ----
# Stock CGLRenderer::drawDisplayable (BlendMode==1) uses glBlendFuncSeparate alpha factors
# (GL_ZERO, GL_DST_ALPHA), which zeroes HMI alpha over a transparent cursor layer (97) and
# corrupts dark translucent popups over video 59.  Patching to (GL_ONE, GL_ONE_MINUS_SRC_ALPHA)
# restores standard Porter-Duff SRC_OVER alpha without touching opaque contexts (1.0 -> 1.0).
DM_LIB=/mnt/app/eso/lib/libdm_modMain.so
patch_displaymanager() {
    find_mp || { echo "  WARN no M.I.B. micropython - $DM_LIB stays stock"; return 0; }
    [ -f "$DM_LIB" ] || { echo "  WARN no $DM_LIB"; return 0; }
    src=$DM_LIB
    rm -f "$DM_LIB.carplay-new"
    "$mp" -X heapsize=8M "$RES/binpatch.py" displaymanager "$src" "$DM_LIB.carplay-new"; rc=$?
    case $rc in
        0) backup_once "$DM_LIB" "$DM_LIB.carplay-stock" || { rm -f "$DM_LIB.carplay-new"; return 1; }
           chmod 755 "$DM_LIB.carplay-new" && mv -f "$DM_LIB.carplay-new" "$DM_LIB" ||
               { rm -f "$DM_LIB.carplay-new"; echo "FAILED activate $DM_LIB"; return 1; }
           echo "  $DM_LIB (GLES2 SRC_OVER alpha blend patched in)" ;;
        3) echo "  $DM_LIB already has GLES2 SRC_OVER alpha blend" ;;
        *) rm -f "$DM_LIB.carplay-new"; echo "  WARN $DM_LIB stays stock (unsupported library)" ;;
    esac
    return 0
}


# Firmware-agnostic Wi-Fi latency patcher (resolves io-pkt + driver symbols on-device).
WIFI_SO=/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so
WIFI_STACK=/sbin/io-pkt-v6-hc
wifi_runtime_action() {
    [ -f "$WIFI_SO" ] || { echo "  WARN no $WIFI_SO; Wi-Fi skipped"; return 0; }
    find_mp || { echo "  FAILED no MicroPython for verified Wi-Fi operation"; return 1; }
    [ -f "$RES/wifi_runtime.py" ] || { echo "  FAILED missing verified Wi-Fi helper"; return 1; }
    "$mp" -X heapsize=16M "$RES/wifi_runtime.py" "$1" "$RES/wifi/runtime" "$WIFI_SO" "$WIFI_STACK"; rc=$?
    case $rc in 0|3|4) return 0 ;; *) echo "  FAILED verified Wi-Fi operation; file preserved"; return 1 ;; esac
}
patch_wifi() { wifi_runtime_action install; }

# ---- Wireless CarPlay stack (firmware-agnostic btstack + SI + daemon + autostart) ----
# Patches THIS unit's own btstack and smartphone_integrator on-device using verified
# symbol/signature patchers (works on US, ER, JP, and any compatible MHI2Q train).
# The AirPlay receiver's functions are located in THIS unit's libairplay.so (exported ones
# by name, internal ones by unique signature) and their addresses handed to the hook.
# Foreign/unsupported binaries skip wireless cleanly (rc=4) and keep full wired CarPlay.
BT_BIN=/mnt/app/eso/bin/apps/btstack
SI_WIRELESS_DIR=/mnt/app/root/si-wireless
RC_LOCAL=/mnt/app/root/rc.local
BOOT_SH=/mnt/system/etc/boot/boot.sh
WIRELESS_DIR=/mnt/persist/carplay
WIRELESS_PAIRING_DIR=$WIRELESS_DIR/pairing
WIRELESS_ENV=$WIRELESS_DIR/wireless_carplay.env
AIRPLAY_PROFILE=/mnt/app/root/hooks/airplay210.profile
WIRELESS_ACTIVE=0

install_one() {
    src=$1; dst=$2; mode=$3; dir=${dst%/*}
    mkdir -p "$dir" || { echo "FAILED mkdir $dir"; return 1; }
    tmp=$dst.carplay-new.$$
    cp -p "$src" "$tmp" && chmod "$mode" "$tmp" && mv -f "$tmp" "$dst" ||
        { rm -f "$tmp"; echo "FAILED install $dst"; return 1; }
}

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
    ap_profile=/tmp/airplay210.profile.$$
    rm -f "$ap_profile"
    "$mp" -X heapsize=16M "$RES/wireless_install.py" check-airplay "$AIRPLAY_LIB" "$ap_profile"; rc=$?
    case $rc in
        0) [ -s "$ap_profile" ] || { rm -f "$ap_profile"; echo "FAILED wireless AirPlay receiver profile was not written"; return 1; } ;;
        4) rm -f "$ap_profile"
           echo "  WARN wireless CarPlay skipped for ${TRAIN:-unknown train} (AirPlay receiver check, see result above) - wired CarPlay active"; return 0 ;;
        *) rm -f "$ap_profile"; echo "FAILED wireless libairplay compatibility check"; return 1 ;;
    esac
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
    # The hook reads this before it touches the receiver; it must be in place before activation.
    install_one "$ap_profile" "$AIRPLAY_PROFILE" 644; rc=$?
    rm -f "$ap_profile"
    [ "$rc" -eq 0 ] || return 1
    backup_once "$BT_BIN" "$BT_BIN.carplay-stock" || return 1
    backup_once "$SI_BIN" "$SI_BIN.carplay-stock" || return 1
    mkdir -p "$SI_WIRELESS_DIR" || { echo "FAILED mkdir $SI_WIRELESS_DIR"; return 1; }
    rm -f "$BT_BIN.carplay-new" "$SI_WIRELESS_DIR/smartphone_integrator.carplay-new"
    # Stage ALL wireless binaries, helpers, pairing dir, and autostart BEFORE replacing live
    # btstack or SI_BIN so a mid-step failure can never expose a launcher with missing targets.
    "$mp" -X heapsize=32M "$RES/btstack_patcher.py" patch "$WDIR" "$BT_BIN.carplay-stock" "$BT_BIN.carplay-new" ||
        { rm -f "$BT_BIN.carplay-new"; echo "FAILED on-device btstack graft"; return 1; }
    chmod 755 "$BT_BIN.carplay-new" ||
        { rm -f "$BT_BIN.carplay-new"; echo "FAILED chmod $BT_BIN.carplay-new"; return 1; }
    "$mp" -X heapsize=32M "$RES/si_wireless_patcher.py" patch "$SI_BIN.carplay-stock" "$SI_WIRELESS_DIR/smartphone_integrator.carplay-new" ||
        { rm -f "$BT_BIN.carplay-new" "$SI_WIRELESS_DIR/smartphone_integrator.carplay-new"; echo "FAILED on-device wireless SI patch"; return 1; }
    chmod 755 "$SI_WIRELESS_DIR/smartphone_integrator.carplay-new" &&
        mv -f "$SI_WIRELESS_DIR/smartphone_integrator.carplay-new" "$SI_WIRELESS_DIR/smartphone_integrator" ||
        { rm -f "$BT_BIN.carplay-new" "$SI_WIRELESS_DIR/smartphone_integrator.carplay-new"; echo "FAILED stage wireless SI"; return 1; }
    install_one "$WDIR/si/libsi_adapter.so" "$SI_WIRELESS_DIR/libsi_adapter.so" 755 ||
        { rm -f "$BT_BIN.carplay-new"; return 1; }
    for name in wireless-daemon dio_owner_exec wireless_runtime mdns_probe \
                wireless_autoconf carplay_install_prep carplay_startup.sh \
                wireless_si_runtime.sh rc_local_manage.sh; do
        install_one "$WDIR/hooks/$name" "/mnt/app/root/hooks/$name" 755 ||
            { rm -f "$BT_BIN.carplay-new"; return 1; }
    done
    mkdir -p "$WIRELESS_PAIRING_DIR" && chmod 700 "$WIRELESS_DIR" "$WIRELESS_PAIRING_DIR" ||
        { rm -f "$BT_BIN.carplay-new"; echo "FAILED prepare $WIRELESS_PAIRING_DIR"; return 1; }
    if [ -f "$BOOT_SH" ]; then
        /bin/sh "$WDIR/hooks/rc_local_manage.sh" install "$RC_LOCAL" "$BOOT_SH" ||
            { rm -f "$BT_BIN.carplay-new"; echo "FAILED wireless autostart install ($RC_LOCAL / $BOOT_SH)"; return 1; }
    else
        /bin/sh "$WDIR/hooks/rc_local_manage.sh" install "$RC_LOCAL" ||
            { rm -f "$BT_BIN.carplay-new"; echo "FAILED wireless autostart install ($RC_LOCAL)"; return 1; }
    fi
    # Final activation: live btstack + SI launcher only once every staged dependency is in place.
    mv -f "$BT_BIN.carplay-new" "$BT_BIN" || {
        rm -f "$BT_BIN.carplay-new"
        echo "FAILED activate $BT_BIN"
        return 1
    }
    install_one "$WDIR/si_startup" "$SI_BIN" 755 || {
        [ -e "$BT_BIN.carplay-stock" ] && cp -p "$BT_BIN.carplay-stock" "$BT_BIN" 2>/dev/null || true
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
    if [ -r /tmp/uaputl.cfg ] && awk -F= '
        /^[ \t]*BroadcastSSID[ \t]*=/ {
            v = $2; gsub(/["'\'' \t]/, "", v); if (v == "0") found = 1
        }
        END { exit !found }
    ' /tmp/uaputl.cfg 2>/dev/null; then
        echo "  WARN: /tmp/uaputl.cfg has BroadcastSSID=0 (hidden SSID); enable SSID broadcast in MMI Wi-Fi settings for Wireless CarPlay"
    fi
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
    for f in /mnt/app/root/hooks/wireless-daemon \
             /mnt/app/root/hooks/dio_owner_exec \
             /mnt/app/root/hooks/wireless_runtime \
             /mnt/app/root/hooks/mdns_probe \
             /mnt/app/root/hooks/mhi2q_mdns_probe \
             /mnt/app/root/hooks/wireless_autoconf \
             /mnt/app/root/hooks/carplay_install_prep \
             /mnt/app/root/hooks/wireless_si_runtime.sh \
             /mnt/app/root/hooks/pf_reload_wireless.sh \
             /mnt/app/root/hooks/rc_local_manage.sh \
             "$AIRPLAY_PROFILE"; do
        [ -e "$f" ] && rm -f "$f"
    done
    rm -rf "$SI_WIRELESS_DIR" /mnt/app/root/si-wireless-stage2 "$WIRELESS_DIR"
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

wipe_wireless_pairings() {
    slay -f wireless-daemon 2>/dev/null || true
    rm -f "$WIRELESS_DIR/wireless_policy.conf" "$WIRELESS_DIR/wireless_policy.conf.tmp" \
          "$WIRELESS_DIR/wireless_peer_names.conf" "$WIRELESS_DIR/wireless_peer_names.tmp" \
          "$WIRELESS_DIR/peer_names" "$WIRELESS_DIR/peer_names.tmp" \
          "$WIRELESS_DIR/last_connected" \
          "$WIRELESS_DIR/reset_bt_once" "$WIRELESS_DIR/reset_tm_once"
    # Wipe pairing keys and AirPlay keychains while preserving wireless_carplay.env / wifi_internet.
    rm -rf "$WIRELESS_DIR/pairing" "$WIRELESS_DIR/keychains"
    mkdir -p "$WIRELESS_DIR/pairing" && chmod 700 "$WIRELESS_DIR/pairing" || { echo "  ERROR recreate pairing dir"; return 1; }
    rm -f /tmp/carplay_manual_peer /tmp/carplay_bt_fallback /tmp/carplay_rfcomm_active \
          /tmp/carplay_bt_wake /tmp/carplay_bt_probe
}

clear_stock_carplay_persistence() {
    # Empty stock TerminalMode StreamableStorageContainer (namespace=1008, key=1):
    # 8-byte CRC32(00000001 00000000) = 0x5842f6d9 + version=1 + count=0 (verified against stock JAR).
    # Also reset stock smartphone_integrator uniqueIDs blob (partition=1303, key=10,
    # version-tag=smartphone_integration_v0.1; leaves key 100 version info untouched).
    # Verified in MU1316/ER_P5092/CN_K1004 SI: len<=3 fails CRC in CPersistencyContainer::deserialize
    # and onUniqueIDsRead initializes an empty uniqueID map with PersistenceRead=1.
    dpw=${CARPLAY_PERSIST_WRITER:-/mnt/app/eso/bin/dumb_persistence_writer}
    [ -x "$dpw" ] || dpw=/eso/bin/dumb_persistence_writer
    if [ -x "$dpw" ]; then
        ok=0
        if LD_LIBRARY_PATH=/mnt/app/eso/lib:/eso/lib:/mnt/app/usr/lib:/mnt/app/armle/lib:/mnt/app/armle/usr/lib \
           IPL_CONFIG_DIR=/mnt/system/etc/eso/production \
           "$dpw" --flush -t blob 1008 1 000000005842f6d90000000100000000; then
            echo "  cleared stock CarPlay/TerminalMode device list (persistence 1008:1)"
        else
            echo "  WARN could not clear stock CarPlay/TerminalMode list via $dpw"
            ok=1
        fi
        if LD_LIBRARY_PATH=/mnt/app/eso/lib:/eso/lib:/mnt/app/usr/lib:/mnt/app/armle/lib:/mnt/app/armle/usr/lib \
           IPL_CONFIG_DIR=/mnt/system/etc/eso/production \
           "$dpw" --version-tag smartphone_integration_v0.1 --flush -t blob 1303 10 00; then
            echo "  cleared stock smartphone_integrator uniqueIDs (persistence 1303:10)"
        else
            echo "  WARN could not clear stock smartphone_integrator uniqueIDs (1303:10) via $dpw"
            ok=1
        fi
        return $ok
    else
        echo "  WARN dumb_persistence_writer not found; skipped stock 1008:1 / 1303:10 clear"
        return 1
    fi
}

reset_pairings() {
    echo "  resetting paired CarPlay phones (install-time, no BT wipe)..."
    mount -uw /mnt/persist 2>/dev/null || true
    mkdir -p "$WIRELESS_DIR/pairing" || { echo "  ERROR cannot create $WIRELESS_DIR/pairing"; return 1; }
    chmod 700 "$WIRELESS_DIR" "$WIRELESS_DIR/pairing" || { echo "  ERROR chmod $WIRELESS_DIR"; return 1; }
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
        if run_install_prep --timeout 5000 --enable-wifi 1; then
            echo "  enabled Wi-Fi AP hotspot via DSIWLAN (role=AP, RF=on)"
            # Give ConnectionManager a moment to apply AP config and flush ConMan JSON to persistence.
            cfg_wait=${CARPLAY_WIFI_WAIT:-8}
            cfg_file=${CARPLAY_UAPUTL_CFG:-/tmp/uaputl.cfg}
            w_i=0
            while [ ! -r "$cfg_file" ] && [ "$w_i" -lt "$cfg_wait" ]; do
                sleep 1
                w_i=$((w_i + 1))
            done
            if [ "$cfg_wait" -gt 0 ] && [ -r "$cfg_file" ]; then
                sleep 1
            fi
        else
            resolve_install_prep
            [ -n "$PREP_BIN" ] && echo "  WARN could not enable Wi-Fi AP via DSIWLAN (check MMI Wi-Fi hotspot setting)"
        fi
    fi

    if run_install_prep --timeout 8000 --flush-db 1; then
        echo "  flushed Persistence database via DSIPersistence.flushSQLDatabase()"
    else
        resolve_install_prep
        [ -n "$PREP_BIN" ] && echo "  WARN DSIPersistence.flushSQLDatabase() did not complete (relying on save wait + sync)"
    fi

    if [ "$WIRELESS_ACTIVE" = 1 ]; then
        prepopulate_wireless_env
    fi
    return 0
}

echo "custom.sh: CarPlay $ACTION"
if [ -f "$RES/build_info.txt" ]; then
    while IFS='=' read -r _k _v; do
        case $_k in
            built_at) echo "  Build date: $_v" ;;
            commit)   echo "  Commit:     $_v" ;;
        esac
    done < "$RES/build_info.txt"
fi
echo "Remounting app and system read-write..."
mount -uw /mnt/app    2>/dev/null || true
mount -uw /mnt/system 2>/dev/null || true

LIST=/tmp/carplay_files.$$
list_payload "$ROOT" "$LIST" || exit 1

case $ACTION in
install)
    # Everything below depends on the firmware, so no E2P train = no install.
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
  MHI2Q_CN_AUG22_K1004 (MU1003) / P1404 (MU1404)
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
    wifi_runtime_action check || { rm -f "$LIST"; exit 1; }
    # Retired IP-priority/QoS updater: disable leftovers from older packages.
    rm -f /mnt/app/root/hooks/carplay_pf_dynamic.enabled /mnt/app/root/hooks/carplay_pf_watch
    JAVA_JAR=$(java_jar)
    if [ -n "$JAVA_JAR" ]; then echo "  Java: $JAVA_JAR"; else
        echo "  WARN region $(train_field 2) is not verified for the Java part:"
        echo "       no Java patch is installed - it could keep the HMI from booting."
        echo "       CarPlay runs without the cluster/HUD features. Report your firmware version."
    fi
    cd "$ROOT" || { rm -f "$LIST"; exit 1; }
    while IFS= read -r f; do
        dest=/${f#./}; dir=${dest%/*}
        # macOS junk from a Mac-written card: AppleDouble "._name" and .DS_Store.
        # Never install it, and drop copies an older install put on the unit
        # (a "._carplay_hook.jar" in lsd/jars would land on j9's bootclasspath).
        case $f in */._*|*/.DS_Store) rm -f "$dest"; continue ;; esac
        # Old cards must not re-enable QoS or replace SDIO/PF profiles.
        # Required CarPlay port opening remains the narrow patch_pf step below.
        case $dest in
            */carplay_pf_dynamic.enabled|*/carplay_pf_watch)
                rm -f "$dest"; echo "  skipped retired PF updater $dest"; continue ;;
            */armle/sbin/io-sdiorm-mib2-qc|*/proc/boot/io-sdiorm-mib2-qc|*/etc/pf.conf|*/etc/pf.ecm0.conf|*/etc/pf.mlan0.conf|*/etc/pf.ppp0.conf)
                echo "  skipped excluded network replacement $dest"; continue ;;
            */armle/lib/dll/deva-ctrl-qc.so|*/eso/bin/apps/smartphone_integrator)
                echo "  skipped legacy whole-file binary $dest (patched in place by binpatch.py)"; continue ;;
        esac
        case $dest in */lsd/jars/carplay_hook.jar|*/lsd/jars/carplay_hook_cn.jar)
            # lsd.sh loads every jar in that folder: exactly one variant may stay, and the
            # other (or any jar on an unverified firmware) keeps the HMI from booting.
            [ "${dest##*/}" = "$JAVA_JAR" ] || { rm -f "$dest"; echo "  skipped $dest (removed any copy)"; continue; } ;;
        esac
        mkdir -p "$dir" || { echo "FAILED mkdir $dir"; rm -f "$LIST"; exit 1; }
        if is_replaced "$dest"; then
            backup_once "$dest" "$dest.carplay-stock" || { rm -f "$LIST"; exit 1; }
        fi
        tmp=$dest.carplay-new.$$
        cp -p "$f" "$tmp" || { echo "FAILED copy $tmp"; rm -f "$tmp" "$LIST"; exit 1; }
        chmod $(mode_for "$dest") "$tmp" || { echo "FAILED chmod $tmp"; rm -f "$tmp" "$LIST"; exit 1; }
        mv -f "$tmp" "$dest" || { echo "FAILED activate $dest"; rm -f "$tmp" "$LIST"; exit 1; }
        echo "  $dest"
    done < "$LIST"
    rm -f "$LIST"
    # M.I.B.'s "NavActiveIgnore" (navignore_audi/_vw.jar, installed as NavActiveIgnore.jar)
    # replaces org.dsi.ifc.carplay.AppState so getAppStateID()/getOwner() always return 0:
    # the HMI no longer sees which resources CarPlay owns, which our lifecycle relies on.
    # Not ours and not stock: removed, no backup.
    for j in NavActiveIgnore.jar navignore_audi.jar navignore_vw.jar; do
        j=/mnt/app/eso/hmi/lsd/jars/$j
        [ -e "$j" ] || continue
        if rm -f "$j"; then echo "  removed $j (M.I.B. NavActiveIgnore conflicts with CarPlay app state)"
        else echo "  WARN could not remove $j"; fi
    done
    patch_si || { sync; exit 1; }
    patch_airplay_decoder || { sync; exit 1; }
    patch_deva || { sync; exit 1; }
    patch_displaymanager || { sync; exit 1; }
    patch_wifi || { sync; exit 1; }
    patch_mcd || { sync; exit 1; }
    patch_mcd_conf || { sync; exit 1; }
    FRESH_WIRELESS=0
    [ ! -e "$BT_BIN.carplay-stock" ] && FRESH_WIRELESS=1
    patch_wireless || { sync; exit 1; }
    gate_audio || { sync; exit 1; }
    patch_json
    patch_ncm
    patch_pf
    patch_dio
    patch_lang
    case "${CARPLAY_RESET_PAIRINGS:-auto}" in
        1|yes|true|YES|TRUE) WANT_RESET_PAIRINGS=1 ;;
        0|no|false|NO|FALSE) WANT_RESET_PAIRINGS=0 ;;
        *)
            if [ "$FRESH_WIRELESS" = 1 ] && [ "$WIRELESS_ACTIVE" = 1 ]; then
                WANT_RESET_PAIRINGS=1
            else
                WANT_RESET_PAIRINGS=0
            fi
            ;;
    esac
    case "${2:-}" in --reset-pairings) WANT_RESET_PAIRINGS=1 ;; esac
    if [ -e "$D/reset_pairings" ] || [ -e "$D/reset_pairings.txt" ]; then
        WANT_RESET_PAIRINGS=1
    fi
    prepare_wireless_and_flush "$WANT_RESET_PAIRINGS" || { sync; exit 1; }
    sync
    echo "========================================"
    echo "CarPlay installation SUCCESSFUL!"
    echo "Waiting ${CARPLAY_SAVE_WAIT:-20}s to commit filesystem and persistence..."
    echo "========================================"
    sleep "${CARPLAY_SAVE_WAIT:-20}"   # host tests set 0
    if [ "$WANT_RESET_PAIRINGS" = 1 ]; then
        wipe_wireless_pairings || true
    fi
    sync; sync
    if [ "$(uname -s 2>/dev/null)" = QNX ] && [ "${CARPLAY_AUTO_REBOOT:-1}" = 1 ]; then
        if [ -x /net/rcc/usr/apps/mib2_ioc_flash ] && command -v on >/dev/null 2>&1; then
            echo "Flushing persistence and triggering clean soft reboot via IOC..."
            if on -f rcc /usr/apps/mib2_ioc_flash reboot; then
                echo "Soft reboot initiated (all settings saved cleanly). Wait ~60s for HU restart."
            else
                echo "WARN: clean IOC reboot command failed; please reboot the HU cleanly."
            fi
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
    sleep "${CARPLAY_SAVE_WAIT:-5}"   # host tests set 0
    wipe_wireless_pairings || true
    sync
    echo "DONE (reset-pairings). Reboot the HU."
    ;;
uninstall)
    # Restore stock SI before uninstall_wireless deletes $SI_WIRELESS_DIR (the launcher's target).
    [ -e "$SI_BIN.carplay-stock" ] && mv -f "$SI_BIN.carplay-stock" "$SI_BIN" && echo "  restored $SI_BIN"
    if [ ! -e "$SI_BIN.carplay-stock" ]; then
        uninstall_wireless
    else
        echo "  ERROR could not restore $SI_BIN; keeping $SI_WIRELESS_DIR intact"
    fi
    rm -f /mnt/app/root/hooks/carplay_pf_dynamic.enabled /mnt/app/root/hooks/carplay_pf_watch
    cd "$ROOT" || { rm -f "$LIST"; exit 1; }
    while IFS= read -r f; do
        case $f in *.DS_Store|*/._*) continue ;; esac
        dest=/${f#./}
        # Mirror the install exclusions so repeat uninstall with an old manifest never deletes
        # live stock firmware binaries or network profiles.
        case $dest in
            */armle/sbin/io-sdiorm-mib2-qc|*/proc/boot/io-sdiorm-mib2-qc|*/etc/pf.conf|*/etc/pf.ecm0.conf|*/etc/pf.mlan0.conf|*/etc/pf.ppp0.conf|"$WIFI_SO"|*/armle/lib/dll/deva-ctrl-qc.so|*/eso/bin/apps/smartphone_integrator)
                continue ;;
        esac
        if is_replaced "$dest"; then
            [ -e "$dest.carplay-stock" ] && { mv -f "$dest.carplay-stock" "$dest" || echo "WARN restore $dest"; }
        else
            rm -f "$dest" "$dest.carplay-stock"
        fi
    done < "$LIST"
    rm -f "$LIST"
    # restore in-place patched configs
    [ -e "$CFG.carplay-stock" ] && mv -f "$CFG.carplay-stock" "$CFG"
    [ -e "$DIO.carplay-stock" ] && mv -f "$DIO.carplay-stock" "$DIO"
    [ -e "$SI_BIN.carplay-stock" ] && mv -f "$SI_BIN.carplay-stock" "$SI_BIN"
    if [ -e "$WIFI_SO.carplay-stock" ]; then
        mv -f "$WIFI_SO.carplay-stock" "$WIFI_SO" || { echo "ERROR restore $WIFI_SO"; exit 1; }
    fi
    [ -e "$AIRPLAY_LIB.carplay-stock" ] && mv -f "$AIRPLAY_LIB.carplay-stock" "$AIRPLAY_LIB"
    [ -e "$DEVA_LIB.carplay-stock" ] && mv -f "$DEVA_LIB.carplay-stock" "$DEVA_LIB"
    [ -e "$ACDB_FILE.carplay-stock" ] && mv -f "$ACDB_FILE.carplay-stock" "$ACDB_FILE"
    [ -e "$DM_LIB.carplay-stock" ] && mv -f "$DM_LIB.carplay-stock" "$DM_LIB"
    [ -e "$MCD_BIN.carplay-stock" ] && mv -f "$MCD_BIN.carplay-stock" "$MCD_BIN"
    [ -e "$MCD_CONF.carplay-stock" ] && mv -f "$MCD_CONF.carplay-stock" "$MCD_CONF"
    [ -e "$LANG_ZIP.carplay-stock" ] && mv -f "$LANG_ZIP.carplay-stock" "$LANG_ZIP" && echo "  restored $LANG_ZIP"
    for f in $NCM_FILES; do
        [ -e "$f.carplay-stock" ] && mv -f "$f.carplay-stock" "$f"
    done
    for profile in $PROFILES; do
        s=/mnt/system/etc/$profile
        [ -e "$s.carplay-stock" ] && mv -f "$s.carplay-stock" "$s"
    done
    rm -f "$SI_BIN.carplay-new" "$BT_BIN.carplay-new" "$AIRPLAY_LIB.carplay-new" \
          "$DEVA_LIB.carplay-new" "$ACDB_FILE.carplay-new" "$DM_LIB.carplay-new" "$MCD_BIN.carplay-new" \
          "$LANG_ZIP.carplay-new"
    # renderers' GL program-binary cache (common/gl_program_cache.h)
    rm -rf /mnt/persist/var/app/carplay_altscreen /mnt/persist/var/app/carplay_maneuver
    sync
    echo "Making sure it is saved (20 s)..."
    sleep "${CARPLAY_SAVE_WAIT:-20}"   # host tests set 0
    sync
    if [ -e "$SI_BIN.carplay-stock" ]; then
        echo "FAILED (uninstall): stock $SI_BIN could not be restored"
        exit 1
    fi
    echo "DONE (uninstall). Reboot the HU."
    ;;
*)
    rm -f "$LIST"
    echo "usage: custom.sh [install [--reset-pairings]|uninstall|reset-pairings]"; exit 2
    ;;
esac
