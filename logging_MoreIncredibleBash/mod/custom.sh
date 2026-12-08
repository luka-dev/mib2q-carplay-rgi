#!/bin/sh
# M.I.B. -> Advanced Settings -> Run Custom Script: save every CarPlay log to the SD card.
# QNX 6.5 /bin/sh is ksh (pdksh) - this script stays inside its portable subset.
#
# Each run writes <card>/carplay_logs/NNN/ (001, 002, ... - numbered, because the unit's
# clock is often wrong; info.txt records what the clock said) and then creates
# /tmp/carplay_verbose, which turns on the full hook and renderer diagnostics.
#
#   1. run it once        -> saves what is there now, switches verbose on
#   2. reconnect the phone and use CarPlay (the hook reads the marker per session)
#   3. run it again       -> saves the verbose session into the next folder
#
# The marker lives in RAM and is gone after a reboot.  Nothing is deleted on the unit.
# Copyright (c) 2026 LuKa (@LuKa_dev)
set -u
PATH=/proc/boot:/bin:/usr/bin:/usr/sbin:/sbin:/mnt/app/armle/bin:/mnt/app/armle/usr/bin:/mnt/app/armle/sbin:/mnt/app/armle/usr/sbin
export PATH
unset LD_PRELOAD

case $0 in */*) D=${0%/*} ;; *) D=. ;; esac
D=$(cd "$D" && pwd) || exit 1

# The logs live in the MMX's /tmp.  Forward a manual RCC launch.
if [ ! -d /mnt/app/eso/hmi/lsd ] && [ -d /net/mmx/mnt/app/eso/hmi/lsd ]; then
    exec on -f mmx /bin/sh "$D/custom.sh" "$@"
fi

SRC=${CP_LOG_SRC:-/tmp}                  # override only for a host test
CARD=${D%/mod}                           # this script sits in <card>/mod/

# MMX can see the launch card at a local and a network path. Only try
# aliases of this slot, even if another card also contains a mod folder.
LOCAL=$CARD
NET=$CARD
case $CARD in
    /fs/*|/net/mmx/fs/*|/net/mmx.mibhigh.net/fs/*)
        slot=${CARD##*/}
        case $slot in
            sda0|sdb0|usb0_0)
                LOCAL=/fs/$slot
                NET=/net/mmx/fs/$slot ;;
        esac ;;
esac

# Creating the actual numbered directory tests write access without a
# shell redirection that can abort a noninteractive QNX shell on EROFS.
prepare_save() {
    [ -f "$1/mod/custom.sh" ] || return 1
    BASE=$1/carplay_logs
    if [ -e "$BASE" ] && [ ! -d "$BASE" ]; then
        echo "FAILED: $BASE is not a directory"
        exit 1
    fi
    ERR=$(mkdir -p "$BASE" 2>&1) || return 1
    # Highest existing number + 1. Keep last for the core comparison below.
    last=0
    for d in "$BASE"/*; do
        v=${d##*/}
        case $v in ''|*[!0-9]*) continue ;; esac
        while :; do case $v in 0?*) v=${v#0} ;; *) break ;; esac; done
        [ "$v" -gt "$last" ] && last=$v
    done
    n=$((last+1))
    case $n in ?) NN=00$n ;; ??) NN=0$n ;; *) NN=$n ;; esac
    OUT=$BASE/$NN
    ERR=$(mkdir "$OUT" 2>&1) || return 1
    CARD=$1
}

try_save() {
    if prepare_save "$LOCAL"; then return 0; fi
    if [ "$NET" != "$LOCAL" ] && prepare_save "$NET"; then return 0; fi
    if [ "$CARD" != "$LOCAL" ] && [ "$CARD" != "$NET" ] && prepare_save "$CARD"; then return 0; fi
    return 1
}

ERR="cannot find mod/custom.sh on $CARD"
if ! try_save; then
    saved=0
    if [ "$LOCAL" != "$NET" ]; then
        for m in "$LOCAL" "$NET"; do
            [ -f "$m/mod/custom.sh" ] || continue
            echo "Retrying SD card read/write: $m"
            mount -uw "$m" 2>&1 || :
            if try_save; then saved=1; break; fi
        done
    fi
    if [ "$saved" != 1 ]; then
        echo "FAILED: cannot save logs to $CARD ($ERR)"
        exit 1
    fi
fi
echo "custom.sh: saving CarPlay logs to $OUT"

run() {   # run <file> <command...>: best effort, output and errors into <file>
    f=$OUT/$1; shift
    "$@" > "$f" 2>&1 || echo "(exit $?)" >> "$f"
}

# ---- what the unit looks like right now ----
{
    echo "save        $NN"
    echo "date        $(date 2>&1)"
    echo "verbose     $( [ -e /mnt/app/carplay_verbose ] || [ -e "$SRC/carplay_verbose" ] && echo on || echo off) (before this run)"
    echo "startupFlag $( [ -e "$SRC/startupFinishedFlag" ] && echo present || echo absent)"
    echo "siControl   $( [ -e "$SRC/carplay_si_control.sock" ] && echo present || echo absent)"
    echo "card        $CARD"
    echo "script      $D/custom.sh"
} > "$OUT/info.txt" || { echo "FAILED: cannot write $OUT/info.txt"; exit 1; }
run uname.txt uname -a
run pidin_ar.txt pidin ar
run pidin_info.txt pidin info
run mount.txt mount
run df.txt df -k
run ifconfig.txt ifconfig -a
run netstat_rn.txt netstat -rn
run netstat_an.txt netstat -an
run pf_rules.txt pfctl -sr
run sloginfo_mmx.txt sloginfo
run sloginfo_rcc.txt on -f rcc sloginfo
run hooks_ls.txt ls -la /mnt/app/root/hooks /mnt/app/eso/hmi/lsd/jars /mnt/app/eso/bin/apps/smartphone_integrator /mnt/app/armle/lib/dll/deva-ctrl-qc.so
run wireless_ls.txt ls -la /mnt/app/root/si-wireless /mnt/app/eso/bin/apps/btstack /mnt/app/eso/bin/apps/btstack.carplay-stock /mnt/app/eso/bin/apps/smartphone_integrator.carplay-stock /mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so /mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so.carplay-stock /sbin/io-pkt-v6-hc /mnt/app/eso/lib/libairplay.so /mnt/app/eso/lib/libdm_modMain.so /mnt/app/root/rc.local /mnt/app/root/rc.local.carplay-stock /mnt/app/root/rc.local.carplay-created /mnt/system/etc/boot/boot.sh /mnt/system/etc/boot/boot.sh.carplay-stock /mnt/persist/carplay /mnt/persist/carplay/pairing /ramdisk/var/run
run carplay_stock_ls.txt find /mnt/app /mnt/system -name '*.carplay-stock' -o -name '*.carplay-created' -o -name '*.si-wireless-*'
run tmp_ls.txt ls -la "$SRC/"     # /tmp is a symlink to /dev/shmem: list what it points at
run cores_ls.txt ls -la /mnt/ota/system/core
run e2p_train.txt on -f rcc /usr/apps/modifyE2P r 3A0 19     # firmware train, ASCII bytes
run e2p_amp.txt on -f rcc /usr/apps/modifyE2P r FC 1         # amplifier coding
run dio_env.txt pidin -p dio_manager env                       # the LD_PRELOAD dio really runs with
run si_env.txt pidin -p smartphone_integrator env
run si_mem.txt pidin -p smartphone_integrator mem
run btstack_mem.txt pidin -p btstack mem
run wireless_daemon.txt pidin -p wireless-daemon arguments
# Wireless AP state (read-only queries only; never scan channels; redact PSK)
{
    echo "=== bss_status ==="
    uaputl -i uap0 bss_status 2>&1 || true
    echo "=== sta_list ==="
    uaputl -i uap0 sta_list 2>&1 || true
    echo "=== sys_cfg_custom_ie ==="
    uaputl -i uap0 sys_cfg_custom_ie 2>&1 || true
    echo "=== sys_config (PSK redacted) ==="
    uaputl -i uap0 sys_config 2>&1 | sed -e 's/\([Pp]ass[^=]*=\).*/\1<redacted>/' -e 's/\(PSK[^=]*=\).*/\1<redacted>/' || true
} > "$OUT/uap0_state.txt" 2>&1
# Sanitized wireless_carplay.env (keep topology/MAC/IP/model, redact Wi-Fi passphrase)
for _wdir in /mnt/persist/carplay /mnt/persist/mhi2q-carplay; do
    if [ -f "$_wdir/wireless_carplay.env" ]; then
        sed -e 's/\(PASS[^=]*=\).*/\1<redacted>/' -e 's/\(PSK[^=]*=\).*/\1<redacted>/' -e 's/\(KEY[^=]*=\).*/\1<redacted>/' "$_wdir/wireless_carplay.env" > "$OUT/wireless_env_redacted.txt" 2>&1
        break
    fi
done
if [ -f /tmp/uaputl.cfg ]; then
    sed -e 's/\([Pp]ass[^=]*=\).*/\1<redacted>/' -e 's/\(PSK[^=]*=\).*/\1<redacted>/' /tmp/uaputl.cfg > "$OUT/uaputl_cfg_redacted.txt" 2>&1
fi
for _wdir in /mnt/persist/carplay /mnt/persist/mhi2q-carplay; do
    if [ -f "$_wdir/wireless_policy.conf" ]; then
        # Keep the global SI switches without paired or denied phone IDs.
        grep -E '^(version=[0-9]+|(wireless|usb|auto|bt_guard)=[01])$' "$_wdir/wireless_policy.conf" > "$OUT/wireless_policy.conf" 2>/dev/null || :
        break
    fi
done
if [ -f /mnt/persist/carplay/wifi_internet ]; then
    cp /mnt/persist/carplay/wifi_internet "$OUT/wifi_internet.txt" 2>/dev/null || true
fi
# Binary fingerprints so we can reproduce exact firmware and mod binaries offline
{
    for b in /mnt/app/eso/bin/apps/btstack \
             /mnt/app/eso/bin/apps/btstack.carplay-stock \
             /mnt/app/eso/bin/apps/smartphone_integrator \
             /mnt/app/eso/bin/apps/smartphone_integrator.carplay-stock \
             /mnt/app/root/si-wireless/smartphone_integrator \
             /mnt/app/root/si-wireless/libsi_adapter.so \
             /mnt/app/root/si-wireless/si_startup \
             /mnt/app/root/hooks/libcarplay_hook.so \
             /mnt/app/root/hooks/libcarplay_apac.so \
             /mnt/app/root/hooks/wireless-daemon \
             /mnt/app/root/hooks/wireless_runtime \
             /mnt/app/root/hooks/dio_owner_exec \
             /mnt/app/root/hooks/mdns_probe \
             /mnt/app/root/hooks/wireless_autoconf \
             /mnt/app/root/hooks/maneuver_render \
             /mnt/app/root/hooks/altscreen_render \
             /mnt/app/eso/hmi/lsd/jars/carplay_hook.jar \
             /mnt/app/eso/hmi/lsd/jars/carplay_hook_cn.jar \
             /mnt/app/eso/lib/libairplay.so \
             /mnt/app/eso/lib/libairplay.so.carplay-stock \
             /mnt/app/eso/lib/libdm_modMain.so \
             /mnt/app/eso/lib/libdm_modMain.so.carplay-stock \
             /mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so \
             /mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so.carplay-stock \
             /sbin/io-pkt-v6-hc \
             /mnt/app/armle/lib/dll/deva-ctrl-qc.so \
             /mnt/app/armle/usr/sbin/mcd; do
        [ -f "$b" ] || continue
        if command -v openssl >/dev/null 2>&1; then
            openssl dgst -sha256 "$b" 2>&1
        else
            cksum "$b" 2>&1
        fi
    done
} > "$OUT/binary_hashes.txt" 2>&1
# leftovers of other CarPlay mods: they preload their own libraries into dio
run foreign_ls.txt ls -la /mnt/app /mnt/app/root
run foreign_find.txt find /mnt/app /mnt/system -name 'mibr-*' -o -name '*altscreen*' -o -name '*carplaycluster*'

# ---- logs and captures from /tmp (never the shared-memory objects also living there) ----
mkdir "$OUT/tmp"
for f in "$SRC"/*.log "$SRC"/*.log.* "$SRC"/carplay_* "$SRC"/spatial_* "$SRC"/*.pid "$SRC"/mhi2q_* "$SRC"/dhcpd.leases; do
    [ -f "$f" ] || continue
    [ "${f##*/}" != carplay_si_control.sock ] || continue
    cp "$f" "$OUT/tmp/" 2>/dev/null || echo "copy failed: $f" >> "$OUT/info.txt"
done

# ---- configs we patch ----
mkdir "$OUT/config"
# Compare the active SI and DIO configuration with the installer's
# adjacent stock backups. Neither the launcher nor the SI ELF is copied.
for name in smartphone_integrator.json dio_manager.json; do
    for suffix in "" .carplay-stock; do
        f=/mnt/system/etc/eso/production/$name$suffix
        if [ -f "$f" ]; then
            cp "$f" "$OUT/config/" 2>/dev/null || echo "copy failed: $f" >> "$OUT/info.txt"
        else
            echo "missing: $f" >> "$OUT/info.txt"
        fi
    done
done
for f in /mnt/system/etc/pf.conf /mnt/system/etc/pf.ecm0.conf \
         /mnt/system/etc/pf.mlan0.conf /mnt/system/etc/pf.ppp0.conf \
         /mnt/system/etc/usblauncher_otg.lua* \
         /mnt/system/etc/scripts/startncm.sh* /mnt/system/etc/scripts/stopncm.sh* \
         /mnt/app/root/rc.local /mnt/system/etc/boot/boot.sh \
         /mnt/app/root/hooks/carplay_cleanup.sh \
         /mnt/app/root/hooks/carplay_ncm_cleanup.sh \
         /mnt/app/root/hooks/carplay_startup.sh \
         /mnt/app/root/hooks/wireless_si_runtime.sh \
         /mnt/app/root/hooks/pf_reload_wireless.sh \
         /mnt/app/root/hooks/airplay210.profile; do
    [ -f "$f" ] || continue
    cp "$f" "$OUT/config/" 2>/dev/null || echo "copy failed: $f" >> "$OUT/info.txt"
done
for f in config/airplay210.profile wireless_policy.conf; do
    [ -s "$OUT/$f" ] || echo "not collected: $f" >> "$OUT/info.txt"
done

# ---- SI's own dumps at a CarPlay failure (sloginfo of that moment): the newest five ----
mkdir "$OUT/si_errors"
i=0
for f in $(ls -t "$SRC"/smartphone_integrator_error_*.tar.gz 2>/dev/null); do
    [ $i -lt 5 ] || break
    cp "$f" "$OUT/si_errors/" 2>/dev/null && i=$((i+1))
done

# ---- every crash dump and freeze log (the dumper writes them to /mnt/ota/system/core) ----
# A whole-MMI freeze needs j9/gemib/pc too, not only ours.  The dir survives reboots and
# fills up to ~16 MB, so a file the previous save already holds (same name and size) is
# skipped: two saves still fit one GitHub attachment.  The unit has no cmp.
CORE=${CP_CORE_SRC:-/mnt/ota/system/core}
case $last in ?) PREV=$BASE/00$last ;; ??) PREV=$BASE/0$last ;; *) PREV=$BASE/$last ;; esac
mkdir "$OUT/core"
for f in "$CORE"/*; do
    [ -f "$f" ] && [ -s "$f" ] || continue          # also skips the empty EBNavFreezeLog.N slots
    p=$PREV/core/${f##*/}
    [ -f "$p" ] && [ "$(wc -c < "$p")" = "$(wc -c < "$f")" ] && continue
    cp "$f" "$OUT/core/" 2>/dev/null
done

sync

# ---- switch the full diagnostics on for the next CarPlay session ----
if : > "$SRC/carplay_verbose" 2>/dev/null; then
    echo "verbose on: $SRC/carplay_verbose (hook: next phone connect; cluster renderer: now)"
else
    echo "WARN could not create $SRC/carplay_verbose"
fi
echo "DONE: $OUT"
echo "Reconnect the phone, use CarPlay, then run this again to save the verbose session."
