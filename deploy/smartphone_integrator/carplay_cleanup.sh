#!/bin/sh
# smartphone_integrator children.carplay cleanupScript.
#
# This script is identity-less: smartphone_integrator does not tell it WHICH
# dio_manager generation it is cleaning up for.  So it must NOT touch anything shared
# across generations, or it can damage a replacement generation that has already
# started:
#   - it does NOT create the global stop marker — a late write would make a freshly
#     started replacement monitor observe it and kill the NEW dio_manager;
#   - it does NOT stop renderers by the shared PID files — those may already name the
#     replacement generation's renderers.
# Renderers are process-persistent services and survive ordinary dio replacement;
# they clear their session state and accept the next hook/Java connection. Here
# we only run Audi's stock mdnsd/PPS cleanup. Renderers exit on their own failure,
# reboot, or an explicit maintenance action outside this identity-less callback.
#
# The stock cleanup ends with `slay mdnsd`.  While wireless_runtime supervises the
# responder, that kill takes discovery away from the wireless daemon in the middle of
# a wired teardown and invalidates its DNS-SD registrations.  The runtime publishes
# its pid in a marker for exactly this callback; a marker naming a dead process is
# ignored, so a crashed runtime restores the stock behaviour.

# Same descriptor hygiene as carplay_ncm_cleanup.sh: SI's are not to be trusted.
exec </dev/null
( : >&1 ) 2>/dev/null || exec >/dev/null
( : >&2 ) 2>/dev/null || exec 2>/dev/null

H=${H:-/mnt/app/root/hooks}
if [ -r "$H/carplay.env" ]; then
    . "$H/carplay.env"
elif [ -r "${0%/*}/carplay.env" ]; then
    . "${0%/*}/carplay.env"
fi
WLOG=${WLOG:-/tmp/carplay_wrapper.log}
MDNS_MARKER=${CP_MDNS_MARKER:-/tmp/carplay_mdns_managed}

MDNS_OWNER=
[ -r "$MDNS_MARKER" ] && read MDNS_OWNER < "$MDNS_MARKER"
case "$MDNS_OWNER" in
    ''|*[!0-9]*) MDNS_OWNER= ;;
    *) kill -0 "$MDNS_OWNER" 2>/dev/null || MDNS_OWNER= ;;
esac

if [ -n "$MDNS_OWNER" ]; then
    echo "[cleanup] CarPlay cleanup requested; mdnsd managed by wireless_runtime pid=$MDNS_OWNER, left running" >> "$WLOG"
    # The rest of the stock script: clear RouteGuidance PPS so the HUD/cluster
    # does not keep stale data after a force-kill.
    mkdir -p /ramdisk/pps/iap2
    printf "msgId::0x0000\npayloadLen::0\npayloadHex::\n" > /ramdisk/pps/iap2/routeguidance
    exit 0
fi

echo "[cleanup] CarPlay cleanup requested (persistent renderers left alive)" >> "$WLOG"

# Must live under /mnt/app/root/hooks; the stock script below is a different file.
[ -x /etc/scripts/carplay_cleanup.sh ] && /etc/scripts/carplay_cleanup.sh
exit 0
