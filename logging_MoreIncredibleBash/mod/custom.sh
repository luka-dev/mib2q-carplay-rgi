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
# The marker lives in RAM and is gone after a reboot.
#
# Opt-in diagnostics (Waze cluster build): an empty trigger file at the top of the card arms
# its RAM marker, and a missing one removes it (disarm without a reboot).  The hook reads the
# URL marker at the next SETUP or cluster setting change and the advert marker at the next
# phone connect; the renderer reads its two at the next stream.  info.txt records the armed
# set before and after the run.
#   alt_url_diag.txt  -> /tmp/carplay_alt_url_diag       advert_legacy.txt -> /tmp/carplay_alt_advert_legacy
#   luma_probe.txt    -> /tmp/carplay_luma_probe         capture111.txt    -> /tmp/carplay_cap111
#   card_display.txt  -> /tmp/carplay_alt_card_display  (hook, next phone connect: a third,
#                        card-only cluster display; its stream goes to /tmp/carplay_cap111b.h264.
#                        The hook holds the marker while that session runs (.active) and puts it
#                        back only after a good one (20 s or more, map keyframe); otherwise it
#                        stays removed and the reason is in carplay_alt_card_display.disarmed.
#                        Then this script does not re-arm: it renames the trigger to
#                        card_display.disarmed - rename it back to card_display.txt to arm again)
# Apart from those markers and a finished capture (capture111 / card_display) this run already
# saved, nothing is changed on the unit.
# Opt-in MIBSI removal, by an empty trigger file at the top of the card (one of the two):
#   mibsi_uninstall.txt -> runs MIBSI's own uninstaller from its uninstall card, once (mibsi_uninstall)
#   mibsi_stock_restore.txt -> removes MIBSI with the firmware's stock files (mibsi_stock_restore.sh)
# Apart from the marker and what MIBSI's uninstaller or mibsi_stock_restore.sh change when
# their trigger asks for it, nothing is changed on the unit.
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

# The card may be mounted read-only: remount the mount point that holds it.
can_write() { : > "$1/.carplay_write_test" 2>/dev/null && rm -f "$1/.carplay_write_test"; }
if ! can_write "$CARD"; then
    for m in "$CARD" /fs/sda0 /fs/sdb0 /fs/usb0_0 /net/mmx/fs/sda0 /net/mmx/fs/sdb0 /net/mmx/fs/usb0_0; do
        [ -d "$m/mod" ] || continue
        mount -uw "$m" 2>/dev/null
        can_write "$m" && { CARD=$m; break; }
    done
fi
can_write "$CARD" || { echo "FAILED: card at $CARD is not writable"; exit 1; }

BASE=$CARD/carplay_logs
mkdir -p "$BASE" || { echo "FAILED mkdir $BASE"; exit 1; }
# Next number = highest existing save + 1 (a deleted older folder is never reused).
last=0
for d in "$BASE"/*; do
    v=${d##*/}
    case $v in ''|*[!0-9]*) continue ;; esac
    while :; do case $v in 0?*) v=${v#0} ;; *) break ;; esac; done   # 008 is octal to ksh
    [ "$v" -gt "$last" ] && last=$v
done
n=$((last+1))
case $n in ?) NN=00$n ;; ??) NN=0$n ;; *) NN=$n ;; esac
OUT=$BASE/$NN
mkdir "$OUT" || { echo "FAILED mkdir $OUT"; exit 1; }
echo "custom.sh: saving CarPlay logs to $OUT"

run() {   # run <file> <command...>: best effort, output and errors into <file>
    f=$OUT/$1; shift
    "$@" > "$f" 2>&1 || echo "(exit $?)" >> "$f"
}

# <card trigger file without .txt>:<marker in $SRC>, see the header
DIAG="alt_url_diag:carplay_alt_url_diag advert_legacy:carplay_alt_advert_legacy"
DIAG="$DIAG luma_probe:carplay_luma_probe capture111:carplay_cap111"
DIAG="$DIAG card_display:carplay_alt_card_display"
diag_state() {   # the armed set as the hook and the renderers will see it: name=1|0 ...
    ds=
    for dp in $DIAG; do
        if [ -e "$SRC/${dp#*:}" ]; then ds="$ds ${dp%%:*}=1"; else ds="$ds ${dp%%:*}=0"; fi
    done
    echo "${ds# }"
}

# ---- what the unit looks like right now ----
{
    echo "save        $NN"
    echo "date        $(date 2>&1)"
    echo "verbose     $( [ -e /mnt/app/carplay_verbose ] || [ -e "$SRC/carplay_verbose" ] && echo on || echo off) (before this run)"
    echo "startupFlag $( [ -e "$SRC/startupFinishedFlag" ] && echo present || echo absent)"
    echo "diag        $(diag_state) (before this run)"
    echo "card        $CARD"
    echo "script      $D/custom.sh"
} > "$OUT/info.txt"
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
        cp "$_wdir/wireless_policy.conf" "$OUT/wireless_policy.conf" 2>/dev/null || true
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
run foreign_find.txt find /mnt/app /mnt/system -name 'mibr-*' -o -name '*altscreen*' -o -name '*carplaycluster*' \
    -o -name 'mhi2q*' -o -name '*mibsi*' -o -name '*carplay_loader*'
# MIBSI leftovers: its renderers, libraries and HMI jars, a dio_manager that loads its library
# as DT_NEEDED (dio_env.txt cannot show that, dio_mem.txt does), lsd.sh and dio_manager.json edits
MIBSI_FILES="/mnt/app/eso/bin/apps/mhi2q-aa-cluster-display /mnt/app/eso/bin/apps/mhi2q-aa-turn-card-renderer
    /mnt/app/eso/lib/libmhi2qcarplaycluster.so /mnt/app/eso/lib/libmhi2qaacluster.so
    /mnt/app/eso/hmi/lsd/jars/001_mhi2q_aa_observer.jar /mnt/app/eso/hmi/lsd/jars/002_mhi2q_aa_navigation_proxy.jar
    /mnt/app/root/mibsi /eso/bin/apps/dio_manager /eso/bin/apps/gal /eso/lib/libmhi2qaacluster.so
    /mnt/system/etc/eso/production/dio_manager.json /mnt/app/eso/bin/apps/dio_manager"
run mibsi_ls.txt ls -la $MIBSI_FILES
run lsd_mibsi.txt grep -n MIBSI /mnt/app/eso/hmi/lsd/lsd.sh
run dio_mem.txt pidin -p dio_manager mem
dio_sums() {   # sizes always, a sum when a checksum tool is on PATH (cksum was, on P5092 runs)
    ck=
    for t in cksum md5 md5sum sha1sum sha256sum; do
        command -v "$t" > /dev/null 2>&1 && { ck=$t; break; }
    done
    echo "checksum tool: ${ck:-none, sizes only}"
    for x in /mnt/app/eso/bin/apps/dio_manager /eso/bin/apps/dio_manager /mnt/system/etc/eso/production/dio_manager.json*; do
        [ -f "$x" ] || { echo "$x: missing"; continue; }
        echo "$x: $(wc -c < "$x") bytes"
        # No text search works inside a binary on the unit (grep -c and tr both reported 0
        # for the MIBSI loader, which links libmhi2qcarplaycluster.so): match its checksum.
        case $x in *.json*) ;; *)
            [ "$ck" = cksum ] && case $(cksum < "$x" 2>/dev/null) in
                2388818448*695420*) echo "$x: MIBSI P5092 CarPlay loader (known cksum; loads libmhi2qcarplaycluster.so)" ;;
            esac ;;
        esac
        [ -z "$ck" ] || "$ck" "$x"
    done
    :
}
run dio_cksum.txt dio_sums
# Red-menu software update (SWDL) state, kept by RCC in efs-persist (the path M.I.B. itself
# backs up and cleans): FileCopyInfo/<name>.info records installed components, update.txt.*
# the last aborted/cancelled update with each step's status, Log/<user|service>/<n>/*.z (zlib)
# every session's steps and error codes.  Saved only on a unit with MIBSI or with a MIBSI
# trigger on the card: the red menu is how MIBSI is installed and removed, and a CarPlay bug
# report does not need these logs.
SWDL_DIR=${CP_SWDL_DIR:-/net/rcc/mnt/efs-persist/SWDL}   # override only for a host test
MIBSI_DIR=${CP_MIBSI_DIR:-/mnt/app/root/mibsi}           # override only for a host test
swdl_state() {
    echo "--- $SWDL_DIR/FileCopyInfo"
    ls -la "$SWDL_DIR/FileCopyInfo"
    for x in "$SWDL_DIR"/FileCopyInfo/*.info "$SWDL_DIR"/update.txt*; do
        [ -f "$x" ] || continue
        echo "--- $x"; cat "$x"; echo
    done
    for x in /mnt/app/eso/hmi/engdefs/mibsi-main.esd.new.fileinfo /mnt/app/eso/hmi/engdefs/mibsi-main.esd.new.checksum; do
        [ -f "$x" ] || continue
        echo "--- $x"; cat "$x"; echo
    done
    echo "--- /mnt/app/root/mibsi"
    ls -laR /mnt/app/root/mibsi
    for x in version installed.release origin; do
        [ -f "/mnt/app/root/mibsi/$x" ] || continue
        echo "--- /mnt/app/root/mibsi/$x"; cat "/mnt/app/root/mibsi/$x"; echo
    done
    :
}
if [ -d "$MIBSI_DIR" ] || [ -f "$CARD/mibsi_uninstall.txt" ] || [ -f "$CARD/mibsi_stock_restore.txt" ]; then
    run swdl_state.txt swdl_state
    # The whole SWDL folder (about 0.5 MB): Log/user/<n>/ holds every red-menu session, failed
    # ones included, and survives a reboot.
    mkdir "$OUT/swdl"
    run swdl_copy.txt cp -R "$SWDL_DIR/FileCopyInfo" "$SWDL_DIR/Log" "$OUT/swdl/"
fi

# Opt-in (mibsi_uninstall.txt at the top of the card, next to MIBSI's uninstall card files):
# run MIBSI's own uninstaller, Bootstrap/final/product/install_product.sh, from here.  The red
# menu runs it as its final script with a 30 s limit (FinalScriptMaxTime) and keeps no output;
# on this unit every red-menu try copied the card, ran the final script ({Final}=DONE in
# update.txt.Abort.old), then logged error 113 for "MIBSI bootstrap", and MIBSI-Logs never
# reached the card.  Here it runs unchanged, without a time limit, with its output saved.  It
# checks the firmware, its dependencies and its payload first and refuses before any write.
# One dependency is the stock libairplay.so: while this CarPlay patch has it patched, MIBSI's
# uninstaller refuses here too, until this patch's uninstaller has put it back.
# The trigger is renamed to mibsi_uninstall.done first, so it runs once per card.
mibsi_uninstall() {
    p=$CARD/Bootstrap/final/product/install_product.sh
    if [ ! -d "$MIBSI_DIR" ]; then
        echo "mibsi uninstall: $MIBSI_DIR absent (MIBSI not installed); nothing run"; return 0
    fi
    if [ ! -f "$p" ] || [ ! -f "$CARD/MIBSI-UNINSTALL" ]; then
        echo "mibsi uninstall: MIBSI's uninstall card files missing ($p, $CARD/MIBSI-UNINSTALL); nothing run"; return 0
    fi
    mv -f "$CARD/mibsi_uninstall.txt" "$CARD/mibsi_uninstall.done" ||
        { echo "mibsi uninstall: could not rename the trigger; nothing run"; return 0; }
    echo "mibsi uninstall: sh $p $CARD"
    sh "$p" "$CARD" > "$OUT/mibsi_uninstall.txt" 2>&1
    rc=$?
    MIBSI_UN_RC=$rc   # for the screen summary (a function with a redirection runs in this shell)
    echo "mibsi uninstall: exit $rc (0 = uninstalled; then restart the MMI) - output in mibsi_uninstall.txt"
    sync
    # the same checks as above, after the uninstall
    run mibsi_ls_after.txt ls -la $MIBSI_FILES
    run lsd_mibsi_after.txt grep -n MIBSI /mnt/app/eso/hmi/lsd/lsd.sh
    run dio_cksum_after.txt dio_sums
}
# Opt-in (mibsi_stock_restore.txt, with the stock files in mod/stock_p5092/): remove MIBSI by
# restoring the four stock files it replaced and deleting what it added; the steps and checks
# are in mibsi_stock_restore.sh.  Output: mibsi_stock_restore.txt; backup: <card>/mibsi_backup/NNN/
# (not in carplay_logs/).  The trigger becomes .done only when it finished; a refusal changes
# nothing and keeps it.
mibsi_stock_restore() {
    echo "mibsi stock restore: sh $D/mibsi_stock_restore.sh $CARD $OUT"
    sh "$D/mibsi_stock_restore.sh" "$CARD" "$OUT" > "$OUT/mibsi_stock_restore.txt" 2>&1
    rc=$?
    MIBSI_RC=$rc      # for the screen summary
    tail -1 "$OUT/mibsi_stock_restore.txt"
    echo "mibsi stock restore: exit $rc (0 done, 1 refused - nothing changed, 2 stopped partway - rerun)"
    [ "$rc" = 0 ] && mv -f "$CARD/mibsi_stock_restore.txt" "$CARD/mibsi_stock_restore.done"
    run mibsi_ls_after.txt ls -la $MIBSI_FILES
    run lsd_mibsi_after.txt grep -n MIBSI /mnt/app/eso/hmi/lsd/lsd.sh
    run dio_cksum_after.txt dio_sums
}
if [ -f "$CARD/mibsi_uninstall.txt" ] && [ -f "$CARD/mibsi_stock_restore.txt" ]; then
    m="mibsi: both mibsi_uninstall.txt and mibsi_stock_restore.txt on the card; neither run (keep one)"
    echo "$m"; echo "$m" >> "$OUT/info.txt"
elif [ -f "$CARD/mibsi_uninstall.txt" ]; then
    mibsi_uninstall >> "$OUT/info.txt" 2>&1
elif [ -f "$CARD/mibsi_stock_restore.txt" ]; then
    mibsi_stock_restore >> "$OUT/info.txt" 2>&1
fi

# ---- logs and captures from /tmp (never the shared-memory objects also living there) ----
mkdir "$OUT/tmp"
for f in "$SRC"/*.log "$SRC"/*.log.* "$SRC"/carplay_* "$SRC"/spatial_* "$SRC"/*.pid "$SRC"/mhi2q_* "$SRC"/dhcpd.leases; do
    [ -f "$f" ] || continue
    cp "$f" "$OUT/tmp/" 2>/dev/null || echo "copy failed: $f" >> "$OUT/info.txt"
done

# ---- configs we patch ----
mkdir "$OUT/config"
for f in /mnt/system/etc/eso/production/dio_manager.json \
         /mnt/system/etc/eso/production/smartphone_integrator.json \
         /mnt/system/etc/pf.conf /mnt/system/etc/pf.ecm0.conf \
         /mnt/system/etc/pf.mlan0.conf /mnt/system/etc/pf.ppp0.conf \
         /mnt/system/etc/usblauncher_otg.lua* \
         /mnt/system/etc/scripts/startncm.sh* /mnt/system/etc/scripts/stopncm.sh* \
         /mnt/app/root/rc.local /mnt/system/etc/boot/boot.sh \
         /mnt/app/root/hooks/carplay_startup.sh \
         /mnt/app/root/hooks/wireless_si_runtime.sh \
         /mnt/app/root/hooks/pf_reload_wireless.sh \
         /mnt/app/root/hooks/airplay210.profile; do
    [ -f "$f" ] && cp "$f" "$OUT/config/" 2>/dev/null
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

# ---- opt-in diagnostics for the next CarPlay session: card trigger file -> RAM marker ----
# Present on the card: create the marker.  Gone from the card: remove it.  The renderer
# removes /tmp/carplay_cap111 when it takes its single capture, so every run re-arms it
# while capture111.txt stays on the card.  The re-arm also drops the RAM copy of the last
# capture, but only once tmp/ above holds all of it and the renderer has closed it, so a
# new capture starts from empty.  A capture still being written stays: the renderer keeps
# appending until its 12 MB cap or the end of that hook connection, and a later run saves
# the rest.
cap111_closed() {   # the saved renderer log shows 'cap111 wrote' after its last 'cap111 armed'
    rl=$OUT/tmp/altscreen_render.log
    [ -f "$rl" ] || return 1
    ev=$(grep -e 'cap111 armed' -e 'cap111 wrote' "$rl" 2>/dev/null)
    case ${ev##*cap111?armed} in
        *cap111?wrote*) return 0 ;;
    esac
    # No capture event: closed when the log is whole since this renderer started (an
    # earlier process wrote it and its exit closed it); unknown after a log truncation.
    [ -z "$ev" ] && grep 'altscreen_render: process start' "$rl" > /dev/null 2>&1
}
cap=$SRC/carplay_cap111.h264
if [ -e "$CARD/capture111.txt" ] && [ -f "$cap" ] && [ -f "$OUT/tmp/${cap##*/}" ]; then
    if ! cap111_closed; then
        echo "diag: $cap not closed per the renderer log; kept (a later run saves the rest)" >> "$OUT/info.txt"
    elif [ "$(wc -c < "$cap")" = "$(wc -c < "$OUT/tmp/${cap##*/}")" ]; then
        rm -f "$cap" && echo "diag: $cap saved to tmp/ and removed for the re-arm" >> "$OUT/info.txt"
    fi
fi
# The card-display capture is written by the hook (appended across sessions, 12 MB cap).
# Drop the RAM copy once tmp/ holds all of it and the saved hook log shows it closed.
cap111b_closed() {   # 'cap111b wrote' after the last 'cap111b armed' (rotated log first)
    ev=$(cat "$OUT/tmp/carplay_hook.log.1" "$OUT/tmp/carplay_hook.log" 2>/dev/null |
         grep -e 'cap111b armed' -e 'cap111b wrote')
    case ${ev##*cap111b?armed} in
        *cap111b?wrote*) return 0 ;;
    esac
    return 1
}
capb=$SRC/carplay_cap111b.h264
if [ -e "$CARD/card_display.txt" ] && [ -f "$capb" ] && [ -f "$OUT/tmp/${capb##*/}" ]; then
    if ! cap111b_closed; then
        echo "diag: $capb not closed per the hook log; kept (a later run saves the rest)" >> "$OUT/info.txt"
    elif [ "$(wc -c < "$capb")" = "$(wc -c < "$OUT/tmp/${capb##*/}")" ]; then
        rm -f "$capb" && echo "diag: $capb saved to tmp/ and removed" >> "$OUT/info.txt"
    fi
fi
# The hook's rollback wins over the trigger: after a self-disarm (its reason file was saved
# to tmp/ above) this run does not re-arm card_display, and the trigger is renamed so the
# next run does not either.  The reason file goes once the trigger is renamed or gone.
CARD_OFF=
cdis=$SRC/carplay_alt_card_display.disarmed
if [ -f "$cdis" ]; then
    CARD_OFF=$(cat "$cdis" 2>/dev/null)
    [ -n "$CARD_OFF" ] || CARD_OFF="no reason recorded"
    echo "CARD DISPLAY self-disarmed by the hook: $CARD_OFF"
    echo "diag: card_display self-disarmed by the hook: $CARD_OFF" >> "$OUT/info.txt"
    if [ ! -e "$CARD/card_display.txt" ]; then
        rm -f "$cdis"
    elif mv -f "$CARD/card_display.txt" "$CARD/card_display.disarmed"; then
        rm -f "$cdis"
        m="diag: card_display.txt renamed to card_display.disarmed (rename it back to card_display.txt to arm again)"
        echo "$m"; echo "$m" >> "$OUT/info.txt"
    else
        echo "diag: could not rename card_display.txt; card_display stays disarmed" >> "$OUT/info.txt"
    fi
fi
[ -e "$SRC/carplay_alt_card_display.active" ] &&
    echo "diag: card_display session running (the hook holds the marker until it ends)" >> "$OUT/info.txt"
# ( : > ) in a subshell: a failed redirection on ':' ends ksh93/dash, not only the command.
for dp in $DIAG; do
    mk=$SRC/${dp#*:}
    trig=$CARD/${dp%%:*}.txt
    case ${dp%%:*}:$CARD_OFF in card_display:?*) trig= ;; esac   # self-disarmed: never re-armed here
    if [ -n "$trig" ] && [ -e "$trig" ]; then
        ( : > "$mk" ) 2>/dev/null || { echo "WARN could not create $mk"; echo "diag: could not create $mk" >> "$OUT/info.txt"; }
    else
        rm -f "$mk" 2>/dev/null || { echo "WARN could not remove $mk"; echo "diag: could not remove $mk" >> "$OUT/info.txt"; }
    fi
done
# No card_display trigger: a card session still running must not put the marker back.
[ -e "$CARD/card_display.txt" ] || rm -f "$SRC/carplay_alt_card_display.active"
DIAG_NOW=$(diag_state)
echo "diag markers: $DIAG_NOW (after this run)" >> "$OUT/info.txt"
echo "diag markers: $DIAG_NOW"

sync

# ---- switch the full diagnostics on for the next CarPlay session ----
if : > "$SRC/carplay_verbose" 2>/dev/null; then
    echo "verbose on: $SRC/carplay_verbose (hook: next phone connect; cluster renderer: now)"
else
    echo "WARN could not create $SRC/carplay_verbose"
fi
# ---- Waze test switch: card file bare_root_url.txt -> RAM marker the hook reads at each showUI ----
# Present on the card: the marker is created (the hook asks for the bare root cluster URL).
# Gone from the card: the marker is removed (back to the normal URL) on the next run.
if [ -f "$CARD/bare_root_url.txt" ]; then
    if : > "$SRC/carplay_bare_root_url" 2>/dev/null; then
        echo "bare root URL: on ($SRC/carplay_bare_root_url, next showUI)"
    else
        echo "WARN could not create $SRC/carplay_bare_root_url"
    fi
else
    rm -f "$SRC/carplay_bare_root_url"
    echo "bare root URL: off"
fi
# A MIBSI removal's result goes on screen as well (its details are in info.txt): the old
# processes keep running until the restart, so after a removal the next step is the restart.
case ${MIBSI_RC-} in
0) echo "MIBSI REMOVED: the four files are stock. Restart the MMI now, before using CarPlay."
   echo "If this CarPlay patch is installed, run its installer again afterwards (dio_manager.json is stock)." ;;
1) echo "MIBSI NOT removed (refused, nothing changed): see $OUT/mibsi_stock_restore.txt" ;;
2) echo "MIBSI removal STOPPED partway: see $OUT/mibsi_stock_restore.txt, then run this again" ;;
esac
case ${MIBSI_UN_RC-} in
'') ;;
0) echo "MIBSI uninstalled by its own uninstaller. Restart the MMI now, before using CarPlay." ;;
*) echo "MIBSI's uninstaller failed (exit $MIBSI_UN_RC): see $OUT/mibsi_uninstall.txt" ;;
esac
echo "DONE: $OUT"
if [ "${MIBSI_RC-}" = 2 ]; then
    echo "Run this again now to finish the MIBSI removal (do not use CarPlay yet)."
elif [ "${MIBSI_RC-}" = 0 ] || [ "${MIBSI_UN_RC-}" = 0 ]; then
    echo "Restart the MMI, then run this again to save the state after the restart."
else
    echo "Reconnect the phone, use CarPlay, then run this again to save the verbose session."
fi
