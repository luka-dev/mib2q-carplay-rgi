#!/bin/sh
# M.I.B. -> Advanced Settings -> Run Custom Script.  QNX 6.5 /bin/sh is ksh.
# Standalone install-time CarPlay pairing reset (zero Java runtime hooks):
#   - wipes persisted Wireless CarPlay keys, policy, peer names, and runtime markers
#     (preserving AP config wireless_carplay.env, wifi_internet, and Bluetooth pairings);
#   - clears stock TerminalMode / CarPlay persisted device list (namespace 1008, key 1)
#     directly through stock /mnt/app/eso/bin/dumb_persistence_writer.
# Safe and idempotent.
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

WIRELESS_DIR=/mnt/persist/carplay

wipe_wireless_pairings() {
    slay -f wireless-daemon 2>/dev/null || true
    rm -f "$WIRELESS_DIR/wireless_policy.conf" "$WIRELESS_DIR/wireless_policy.conf.tmp" \
          "$WIRELESS_DIR/wireless_peer_names.conf" "$WIRELESS_DIR/wireless_peer_names.tmp" \
          "$WIRELESS_DIR/peer_names" "$WIRELESS_DIR/peer_names.tmp" \
          "$WIRELESS_DIR/last_connected" \
          "$WIRELESS_DIR/reset_bt_once" "$WIRELESS_DIR/reset_tm_once"
    rm -rf "$WIRELESS_DIR/pairing" "$WIRELESS_DIR/keychains"
    mkdir -p "$WIRELESS_DIR/pairing" && chmod 700 "$WIRELESS_DIR/pairing" || return 1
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

echo "custom.sh: CarPlay pairing reset (install-time)"
mount -uw /mnt/persist 2>/dev/null || true

mkdir -p "$WIRELESS_DIR/pairing" || { echo "FAILED: cannot create $WIRELESS_DIR/pairing"; exit 1; }
chmod 700 "$WIRELESS_DIR" "$WIRELESS_DIR/pairing" || { echo "FAILED: chmod $WIRELESS_DIR"; exit 1; }

wipe_wireless_pairings || { echo "FAILED: wipe wireless pairings"; exit 1; }
PERSIST_OK=1
clear_stock_carplay_persistence || PERSIST_OK=0

sync
echo "Making sure it is saved (5 s)..."
sleep "${CARPLAY_SAVE_WAIT:-5}"   # host tests set 0
wipe_wireless_pairings || true
sync
if [ "$PERSIST_OK" = 1 ]; then
    echo "DONE (reset-pairings). Reboot the HU."
else
    echo "DONE (reset-pairings: wireless wiped, WARN stock persistence NOT fully cleared). Reboot the HU."
fi
