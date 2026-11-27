#!/bin/sh
# Reload PF rules for Wireless CarPlay at boot without blocking rc.local.
# Safe no-op if pfctl or pf.conf is absent or PF is not enabled.
PATH=/proc/boot:/bin:/sbin:/usr/bin:/usr/sbin:/mnt/app/armle/sbin:/mnt/app/armle/usr/sbin:${PATH:-}
export PATH

PF_CONF=${CARPLAY_PF_CONF:-/mnt/system/etc/pf.conf}
[ -r "$PF_CONF" ] || exit 0
command -v pfctl >/dev/null 2>&1 || exit 0

if pfctl -f "$PF_CONF" >/dev/null 2>&1; then
    echo "pf_reload_wireless: reloaded $PF_CONF"
else
    echo "pf_reload_wireless: reload skipped or failed for $PF_CONF"
fi
exit 0
