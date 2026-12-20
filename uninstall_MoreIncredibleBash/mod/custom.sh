#!/bin/sh
# M.I.B. -> Advanced Settings -> Run Custom Script.  QNX 6.5 /bin/sh is ksh.
# CarPlay uninstaller.
#   - restore every *.carplay-stock the installer left (firmware binaries,
#     smartphone_integrator.json, all pf profiles, dio_manager.json, lang_data.zip) by renaming
#     the backup back;
#   - remove the files we added and own (hooks/.so/jar), which have no backup.
# Upgrade-safe and idempotent: re-running is a no-op once everything is restored.
# Copyright (c) 2026 LuKa (@LuKa_dev)
set -u
PATH=/proc/boot:/bin:/usr/bin:/usr/sbin:/sbin:/mnt/app/armle/bin:/mnt/app/armle/usr/bin
export PATH
unset LD_PRELOAD

case $0 in */*) D=${0%/*} ;; *) D=. ;; esac
D=$(cd "$D" && pwd) || exit 1

# GEM runs on MMX. Forward a manual RCC launch (false once on MMX -> no loop).
if [ ! -d /mnt/app/eso/hmi/lsd ] && [ -d /net/mmx/mnt/app/eso/hmi/lsd ]; then
    exec on -f mmx /bin/sh "$D/custom.sh" ${1+"$@"}
fi

# Files we OWN (added at install; no stock backup exists for these).
OWNED="/mnt/app/root/hooks/libcarplay_hook.so
/mnt/app/root/hooks/libcarplay_apac.so
/mnt/app/root/hooks/scene_masknet_c.bin
/mnt/app/root/hooks/scene_masknet_v2.bin
/mnt/app/root/hooks/maneuver_render
/mnt/app/root/hooks/altscreen_render
/mnt/app/root/hooks/flag_atlas.rgba
/mnt/app/root/hooks/carplay.env
/mnt/app/root/hooks/carplay_startup.sh
/mnt/app/root/hooks/carplay_monitor.sh
/mnt/app/root/hooks/carplay_processes.sh
/mnt/app/root/hooks/carplay_cleanup.sh
/mnt/app/root/hooks/carplay_ncm_cleanup.sh
/mnt/app/root/hooks/wireless-daemon
/mnt/app/root/hooks/dio_owner_exec
/mnt/app/root/hooks/wireless_runtime
/mnt/app/root/hooks/mdns_probe
/mnt/app/root/hooks/mhi2q_mdns_probe
/mnt/app/root/hooks/wireless_autoconf
/mnt/app/root/hooks/carplay_install_prep
/mnt/app/root/hooks/wireless_si_runtime.sh
/mnt/app/root/hooks/pf_reload_wireless.sh
/mnt/app/root/hooks/airplay210.profile
/mnt/app/root/hooks/rc_local_manage.sh
/mnt/app/root/hooks/carplay_pf_dynamic.enabled
/mnt/app/root/hooks/carplay_pf_watch
/mnt/app/root/hooks/carplay_vehicle_card_legacy
/mnt/app/eso/hmi/lsd/jars/carplay_hook.jar
/mnt/app/eso/hmi/lsd/jars/carplay_hook_cn.jar
/mnt/app/eso/hmi/lsd/images/HMIEarlyAppsEvoHigh/2199999.png
/mnt/app/eso/hmi/lsd/images/carplay_dolby_atmos.png
/mnt/app/eso/hmi/lsd/images/carplay_badge_20.png
/mnt/app/eso/hmi/lsd/images/carplay_badge_51.png
/mnt/app/carplay_verbose
/tmp/carplay_verbose"

echo "custom.sh: CarPlay uninstall"
RES=$D/carplay
SI_BIN=/mnt/app/eso/bin/apps/smartphone_integrator
BT_BIN=/mnt/app/eso/bin/apps/btstack
WIFI_SO=/mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so
STOCK_TRAIN=/mnt/app/root/.carplay-stock-train
STOCK_TMP=/tmp/
. "$RES/stock_guard.sh" || exit 1
read_train
check_stock || exit 1
echo "Remounting app and system read-write..."
mount -uw /mnt/app    2>/dev/null || true
mount -uw /mnt/system 2>/dev/null || true

# 0. roll back Wireless CarPlay autostart in rc.local + boot.sh before removing helpers.
RCM=
for candidate in "$D/carplay/rc_local_manage.sh" /mnt/app/root/hooks/rc_local_manage.sh; do
    [ -f "$candidate" ] && { RCM=$candidate; break; }
done
if [ -n "$RCM" ]; then
    if [ -f /mnt/system/etc/boot/boot.sh ]; then
        /bin/sh "$RCM" rollback /mnt/app/root/rc.local /mnt/system/etc/boot/boot.sh &&
            echo "  rolled back wireless autostart (rc.local / boot.sh)" ||
            echo "  WARN rc.local/boot.sh rollback failed"
    else
        /bin/sh "$RCM" rollback /mnt/app/root/rc.local &&
            echo "  rolled back wireless autostart (rc.local)" ||
            echo "  WARN rc.local rollback failed"
    fi
fi

# 1. restore critical firmware/system backups explicitly first (never depend solely on recursive
#    find succeeding on every unrelated subdirectory under /mnt/app or /mnt/system).
RESTORE_FAIL=0
for orig in \
    "$SI_BIN" \
    /mnt/app/eso/bin/apps/btstack \
    /mnt/app/eso/lib/libairplay.so \
    /mnt/app/eso/lib/libdm_modMain.so \
    /mnt/app/armle/lib/dll/deva-ctrl-qc.so \
    /mnt/system/etc/acdb/mmx2_8064/Speaker_cal.acdb \
    /mnt/app/armle/usr/sbin/mcd \
    /mnt/system/etc/mcd.conf \
    /mnt/system/etc/eso/production/smartphone_integrator.json \
    /mnt/system/etc/eso/production/dio_manager.json \
    /mnt/app/eso/hmi/lsd/jars/lang_data.zip \
    /mnt/app/armle/lib/dll/devnp-mrvl_wlan-sdiorm.so \
    /mnt/system/etc/scripts/startncm.sh \
    /mnt/system/etc/scripts/stopncm.sh \
    /mnt/system/etc/usblauncher_otg.lua \
    /mnt/system/etc/pf.conf \
    /mnt/system/etc/pf.ecm0.conf \
    /mnt/system/etc/pf.mlan0.conf \
    /mnt/system/etc/pf.ppp0.conf; do
    bak=$orig.carplay-stock
    [ -e "$bak" ] || continue
    mv -f "$bak" "$orig" && echo "  restored $orig" || { echo "  ERROR restore $orig"; RESTORE_FAIL=1; }
done

# 1b. sweep any remaining *.carplay-stock backups (NCM scripts/Lua, etc.); keep partial find output.
LIST=/tmp/carplay_stock.$$
: > "$LIST"
find /mnt/app /mnt/system -name '*.carplay-stock' > "$LIST" 2>/dev/null || true
while IFS= read -r bak; do
    [ -n "$bak" ] && [ -e "$bak" ] || continue
    orig=${bak%.carplay-stock}
    mv -f "$bak" "$orig" && echo "  restored $orig" || { echo "  ERROR restore $orig"; RESTORE_FAIL=1; }
done < "$LIST"
rm -f "$LIST"

if [ -e "$SI_BIN.carplay-stock" ]; then
    echo "  ERROR stock $SI_BIN could not be restored; preserving /mnt/app/root/si-wireless so SI still boots"
    RESTORE_FAIL=1
fi

# 2. remove the files we own (no stock backup for these) only when critical restores succeeded.
if [ "$RESTORE_FAIL" = 0 ]; then
    rm -f "$STOCK_TRAIN"
    for f in $OWNED; do
        [ -e "$f" ] && rm -f "$f" && echo "  removed $f"
    done
    # wireless SI directory, imported MFi identity, pairing store, kernel lock/generation markers,
    # and renderers' GL program-binary cache (common/gl_program_cache.h)
    rm -rf /mnt/app/root/si-wireless /mnt/app/root/si-wireless-stage2 /mnt/app/root/hooks/mfi \
           /mnt/persist/carplay /mnt/persist/var/app/carplay_altscreen /mnt/persist/var/app/carplay_maneuver
    rm -f "$SI_BIN.carplay-new" /mnt/app/eso/bin/apps/btstack.carplay-new \
          /mnt/app/eso/lib/libairplay.so.carplay-new /mnt/app/eso/lib/libdm_modMain.so.carplay-new \
          /mnt/app/armle/lib/dll/deva-ctrl-qc.so.carplay-new /mnt/system/etc/acdb/mmx2_8064/Speaker_cal.acdb.carplay-new \
          /mnt/app/armle/usr/sbin/mcd.carplay-new \
          /mnt/app/eso/hmi/lsd/jars/lang_data.zip.carplay-new \
          /mnt/persist/.carplay_dio_generation /mnt/persist/.carplay_dio_owner.lock \
          /mnt/persist/.carplay_dio_wired_priority.lock /mnt/persist/.carplay_mdns_runtime.lock \
          /mnt/persist/.carplay_si_adapter.lock \
          /ramdisk/var/run/.carplay_dio_generation /ramdisk/var/run/.carplay_dio_owner.lock \
          /ramdisk/var/run/.carplay_dio_wired_priority.lock /ramdisk/var/run/.carplay_mdns_runtime.lock \
          /ramdisk/var/run/.carplay_si_adapter.lock \
          /tmp/carplay_wifi_control.pending /tmp/carplay_si_control.sock \
          /tmp/carplay_bdaddr /tmp/carplay_mdns_managed \
          /tmp/carplay_si.pid /tmp/carplay_si_startup.log
fi

sync
echo "Making sure it is saved (20 s)..."
sleep "${CARPLAY_SAVE_WAIT:-20}"
sync
if [ "$RESTORE_FAIL" != 0 ]; then
    echo "FAILED (uninstall): one or more stock files could not be restored; runtime preserved for retry"
    exit 1
fi
echo "DONE (uninstall). Reboot the HU."
