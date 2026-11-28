#!/bin/sh
# M.I.B. -> Advanced Settings -> Run Custom Script.  QNX 6.5 /bin/sh is ksh.
# Standalone Bluetooth + CarPlay pairing reset:
#   - wipes persisted Wireless CarPlay keys, policy, peer names, and runtime markers
#     (preserving AP config wireless_carplay.env and wifi_internet);
#   - plants one-shot boot markers (/mnt/persist/carplay/reset_bt_once and
#     /mnt/persist/carplay/reset_tm_once) so the HMI cleanly forgets all stock
#     Bluetooth trusted devices (DSIBluetooth.requestRemoveAuthentication) and all
#     persisted CarPlay/TerminalMode phones on next boot without resetting BT name/power.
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
    exec on -f mmx /bin/sh "$D/custom.sh" "$@"
fi

WIRELESS_DIR=/mnt/persist/carplay

wipe_wireless_pairings() {
    rm -f "$WIRELESS_DIR/wireless_policy.conf" "$WIRELESS_DIR/wireless_policy.conf.tmp" \
          "$WIRELESS_DIR/wireless_peer_names.conf" "$WIRELESS_DIR/wireless_peer_names.tmp" \
          "$WIRELESS_DIR/peer_names" "$WIRELESS_DIR/peer_names.tmp" \
          "$WIRELESS_DIR/last_connected"
    rm -rf "$WIRELESS_DIR/pairing" "$WIRELESS_DIR/keychains"
    mkdir -p "$WIRELESS_DIR/pairing" && chmod 700 "$WIRELESS_DIR/pairing" || return 1
    rm -f /tmp/carplay_manual_peer /tmp/carplay_bt_fallback /tmp/carplay_rfcomm_active \
          /tmp/carplay_bt_wake /tmp/carplay_bt_probe
}

echo "custom.sh: CarPlay + Bluetooth pairing reset"
mount -uw /mnt/persist 2>/dev/null || true

if [ ! -f /mnt/app/eso/hmi/lsd/jars/carplay_hook.jar ] &&
   [ ! -f /mnt/app/eso/hmi/lsd/jars/carplay_hook_cn.jar ]; then
    echo "  WARN carplay_hook*.jar is not installed; wireless keys will be wiped and"
    echo "       reset markers armed, but stock BT/CarPlay HMI reset needs the CarPlay patch."
fi

mkdir -p "$WIRELESS_DIR/pairing" || { echo "FAILED: cannot create $WIRELESS_DIR/pairing"; exit 1; }
chmod 700 "$WIRELESS_DIR" "$WIRELESS_DIR/pairing" || { echo "FAILED: chmod $WIRELESS_DIR"; exit 1; }

wipe_wireless_pairings || { echo "FAILED: wipe wireless pairings"; exit 1; }

: > "$WIRELESS_DIR/reset_bt_once" && chmod 600 "$WIRELESS_DIR/reset_bt_once" || { echo "FAILED: write reset_bt_once"; exit 1; }
: > "$WIRELESS_DIR/reset_tm_once" && chmod 600 "$WIRELESS_DIR/reset_tm_once" || { echo "FAILED: write reset_tm_once"; exit 1; }

sync
echo "Making sure it is saved (5 s)..."
sleep "${CARPLAY_SAVE_WAIT:-5}"   # host tests set 0
wipe_wireless_pairings || true
sync
echo "DONE (reset-pairings). Reboot the HU to forget all BT and CarPlay phones."
