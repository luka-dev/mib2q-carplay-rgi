#!/bin/sh
# Bootstrap/mDNS daemon wrapper. SI owns every media child and its watchdog.
# Shared runtime settings live in /mnt/app/root/hooks/carplay.env; per-unit
# Wi-Fi AP credentials live only in /mnt/persist/carplay/wireless_carplay.env.

H=${H:-/mnt/app/root/hooks}
export H
unset LD_PRELOAD
if [ -r "$H/carplay.env" ]; then
    . "$H/carplay.env"
elif [ -r "${0%/*}/carplay.env" ]; then
    . "${0%/*}/carplay.env"
fi
export IPL_CONFIG_DIR="${IPL_CONFIG_DIR:-/etc/eso/production}"
export IPL_CONFIG_DIR_DIO_MANAGER="${IPL_CONFIG_DIR_DIO_MANAGER:-$IPL_CONFIG_DIR}"
export CP_SI_CONTROL="${CP_SI_CONTROL:-/tmp/carplay_si_control.sock}"
export LD_LIBRARY_PATH="${LD_LIBRARY_PATH:-${CP_WIRELESS_LIB_PATH:-/mnt/app/root/lib-target:/eso/lib:/mnt/app/usr/lib:/mnt/app/armle/lib:/mnt/app/armle/lib/dll:/mnt/app/armle/usr/lib}}"

WLOG=${CP_WIRELESS_LOG:-/tmp/carplay_wireless.log}
_WTMP=${TMPDIR:-/tmp}
_LOCK=${CP_MDNS_LOCK:-}
if [ -z "$_LOCK" ]; then
    if [ -d /ramdisk/var/run ] && [ -w /ramdisk/var/run ]; then
        _LOCK=/ramdisk/var/run/.carplay_mdns_runtime.lock
    else
        _LOCK=/mnt/persist/.carplay_mdns_runtime.lock
    fi
fi
# If another instance already owns the runtime lock (e.g. duplicate rc.local),
# back off cleanly before running wireless_autoconf/sysctl or spamming logs.
if [ -f "$_LOCK" ] && [ -x "$H/wireless_runtime" ]; then
    _LCK_RC=0
    "$H/wireless_runtime" --check-lock >/dev/null 2>&1 || _LCK_RC=$?
    if [ "$_LCK_RC" -eq 75 ]; then
        if [ "$WLOG" != "-" ] && [ ! -f "$_WTMP/.carplay_runtime_dup_logged" ]; then
            echo "[wireless-si-runtime] runtime already active (pid=$$); backing off" >> "$WLOG" 2>&1
            : > "$_WTMP/.carplay_runtime_dup_logged" 2>/dev/null || true
        fi
        sleep "${CP_LOCK_WAIT_SECONDS:-30}"
        exit 75
    fi
fi
rm -f "$_WTMP/.carplay_runtime_dup_logged" 2>/dev/null || true

if [ "$WLOG" != "-" ]; then
    if [ -f "$WLOG" ]; then
        WLOG_SZ=$(wc -c < "$WLOG" 2>/dev/null || echo 0)
        if [ "${WLOG_SZ:-0}" -gt 262144 ] 2>/dev/null; then
            mv -f "$WLOG" "${WLOG}.prev" 2>/dev/null || : > "$WLOG"
        fi
    fi
    exec >> "$WLOG" 2>&1
    echo "[wireless-si-runtime] start pid=$$ $(date 2>/dev/null || true)"
fi

# Faster Wi-Fi address on a cold start. The stock DHCP server keeps its leases in
# RAM, so after a boot it silently ignores a phone asking for its old address and
# the phone waits about 4 s before it starts over. Put back the leases that the
# daemon saved (dhcp_lease.rs) before the server starts, about 5 s after us. Never
# touch the file when it has content or once the server runs.
# /ramdisk itself is mounted at about the time we start, so wait for it aside.
_DHCP_LEASES=${CP_DHCP_LEASES:-/ramdisk/dnsmasq.leases}
_DHCP_SAVED=${CP_DHCP_SAVED:-/mnt/persist/carplay/dnsmasq.leases}
_DHCP_PID=${CP_DHCP_PID_FILE:-/var/run/dnsmasq.pid}
_dhcp_note() {
    [ "$WLOG" = "-" ] || echo "[wireless-si-runtime] DHCP leases $1" >> "$WLOG"
}
if [ "${CP_DHCP_FAST_REJOIN:-1}" = 1 ] && [ ! -f "$_DHCP_PID" ] && [ -s "$_DHCP_SAVED" ]; then
    (
        _i=0
        while [ ! -d "${_DHCP_LEASES%/*}" ] && [ "$_i" -lt 10 ]; do
            sleep 1
            _i=$((_i + 1))
        done
        if [ -f "$_DHCP_PID" ] || [ -s "$_DHCP_LEASES" ]; then
            _dhcp_note "not put back: server already up (waited $_i)"
        elif cat "$_DHCP_SAVED" > "$_DHCP_LEASES"; then
            _dhcp_note "put back (waited $_i)"
        else
            _dhcp_note "not put back (waited $_i)"
        fi
    ) >/dev/null 2>&1 &
fi

CP_ENV=${CP_ENV_FILE:-/mnt/persist/carplay/wireless_carplay.env}
case "$CP_ENV" in
    */*) _CHANNEL_PENDING=${CP_ENV%/*}/wifi_channel_pending ;;
    *)   _CHANNEL_PENDING=./wifi_channel_pending ;;
esac

if [ -x "$H/wireless_autoconf" ]; then
    mkdir -p /mnt/persist/carplay 2>/dev/null || true
    chmod 700 /mnt/persist/carplay 2>/dev/null || true
    _AC_RC=0
    "$H/wireless_autoconf" --output "$CP_ENV" || _AC_RC=$?
    if [ "$_AC_RC" -eq 0 ]; then
        rm -f "$_WTMP/.carplay_wifi_disabled_logged" "$_WTMP/.carplay_wifi_wait_logged" 2>/dev/null || true
    elif [ "$_AC_RC" -eq 76 ]; then
        if [ ! -f "$_WTMP/.carplay_wifi_disabled_logged" ]; then
            echo "[wireless-si-runtime] Wi-Fi AP disabled; staying idle"
            : > "$_WTMP/.carplay_wifi_disabled_logged" 2>/dev/null || true
        fi
        sleep "${CP_WIFI_IDLE_SECONDS:-15}"
        exit 76
    elif [ "$_AC_RC" -eq 75 ]; then
        # After a channel change the install cache describes the previous AP.
        if [ ! -f "$_CHANNEL_PENDING" ] &&
           [ -r "$CP_ENV" ] && ! grep -q 'MHI2Q_CP_' "$CP_ENV" 2>/dev/null; then
            # Start daemon early from cached wireless_carplay.env while /tmp/uaputl.cfg comes up.
            (
                _i=0
                while [ "$_i" -lt 30 ]; do
                    sleep "${CP_AUTOCONF_RETRY_SECONDS:-3}"
                    _bg_rc=0
                    "$H/wireless_autoconf" --output "$CP_ENV" || _bg_rc=$?
                    case "$_bg_rc" in 0|76|78) break ;; esac
                    _i=$((_i + 1))
                done
            ) >/dev/null 2>&1 &
        else
            sleep "${CP_WIFI_WAIT_SECONDS:-3}"
            exit 75
        fi
    else
        exit "$_AC_RC"
    fi
fi

[ -r "$CP_ENV" ] || exit 78
. "$CP_ENV" || exit 78
# A respawn before the install reboot can successfully refresh the cache
# from the old AP. Only release the cache once we see the requested channel.
if [ "${_AC_RC:-}" = 0 ] && [ -f "$_CHANNEL_PENDING" ] &&
   IFS= read -r _target_channel < "$_CHANNEL_PENDING" &&
   [ "${CP_CHANNEL:-}" = "$_target_channel" ]; then
    rm -f "$_CHANNEL_PENDING"
fi
# Match the installer's saved power on AP resets and on units without a
# writable ConMan partition. The daemon skips the write if already at target.
export CP_WIFI_TX_POWER="${CP_WIFI_TX_POWER:-15}"
[ -r "$IPL_CONFIG_DIR/framework.json" ] &&
[ -r "$IPL_CONFIG_DIR_DIO_MANAGER/dio_manager.json" ] || exit 78
case "${CP_SI_CONTROL:-}" in /*) ;; *) exit 78 ;; esac
[ -x "$H/wireless-daemon" ] && [ -x "$H/wireless_runtime" ] || exit 78
"$H/wireless-daemon" --check-config || exit 78

# Low-latency QNX TCP stack tuning for Wireless CarPlay video streams (110/111).
for _sysctl in /bin/sysctl /sbin/sysctl /mnt/app/armle/sbin/sysctl; do
    if [ -x "$_sysctl" ]; then
        "$_sysctl" -w net.inet.tcp.ack_on_push=1 net.inet.tcp.delack_ticks=1 \
            net.inet.tcp.recvspace=262144 net.inet.tcp.mss_ifmtu=1 2>&1 || true
        break
    fi
done
exec "$H/wireless_runtime" "$H/wireless-daemon"
