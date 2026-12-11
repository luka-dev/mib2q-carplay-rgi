#!/bin/sh
# Thin smartphone_integrator child wrapper.
# Sources carplay.env, claims dio ownership, publishes generation, starts the
# renderer monitor, and execs dio_manager so SI keeps exact PID/watchdog ownership.

H=${H:-/mnt/app/root/hooks}
WLOG=${WLOG:-/tmp/carplay_wrapper.log}
if [ -r "$H/carplay.env" ]; then
    . "$H/carplay.env"
elif [ -r "${0%/*}/carplay.env" ]; then
    . "${0%/*}/carplay.env"
else
    echo "[startup] WARN carplay.env missing under $H - running with stock defaults" >> "$WLOG"
fi
DIODIR=${DIODIR:-/mnt/app/eso/bin/apps}
OWNER_FILE=${OWNER_FILE:-/ramdisk/var/run/.carplay_dio_generation}
CP_ENV_FILE=${CP_ENV_FILE:-/mnt/persist/carplay/wireless_carplay.env}

# Claim dio ownership before publishing the generation or forking its monitor.
# dio_owner_exec holds the lock fds across this script and exec dio_manager.
if [ "${CARPLAY_DIO_OWNER_CLAIMED:-0}" != 1 ]; then
    OWNER_MODE=${CARPLAY_DIO_OWNER_MODE:-wired}
    case "$OWNER_MODE" in wired|wireless) ;; *) exit 78 ;; esac
    if [ -x "$H/dio_owner_exec" ]; then
        export CARPLAY_DIO_PUBLISH_OWNER=1
        exec "$H/dio_owner_exec" "$OWNER_MODE" "$H/carplay_startup.sh" "$@"
    elif [ "$OWNER_MODE" = wireless ]; then
        echo "[startup] missing $H/dio_owner_exec" >> "$WLOG"
        exit 127
    fi
fi

DIO_PID=$$
MONITOR_PID=
startup_fail()
{
    echo "[startup] abort pid=$DIO_PID" >> "$WLOG"
    [ -n "$MONITOR_PID" ] && kill -15 "$MONITOR_PID" 2>/dev/null
    exit 127
}
trap 'startup_fail' 1 2 15

for req in "$DIODIR/dio_manager" "$H/carplay_monitor.sh"; do
    [ -x "$req" ] || { echo "[startup] missing $req" >> "$WLOG"; exit 127; }
done
for req in "$H/libcarplay_hook.so" "$H/carplay_processes.sh"; do
    [ -r "$req" ] || { echo "[startup] missing $req" >> "$WLOG"; exit 127; }
done
cd "$DIODIR" 2>/dev/null || startup_fail

# Never expose a partially-written owner file to an older monitor.
if [ "${CARPLAY_DIO_GENERATION_PUBLISHED:-0}" != 1 ]; then
    OWNER_STAGE=${OWNER_FILE}.${DIO_PID}
    echo "$DIO_PID" > "$OWNER_STAGE" && mv "$OWNER_STAGE" "$OWNER_FILE" || startup_fail
fi
echo "===== CarPlay generation pid=$DIO_PID ppid=${PPID:-unknown} =====" >> "$WLOG"

# Record the NCM generation this wired session owns for carplay_ncm_cleanup.sh.
if [ "${CARPLAY_DIO_OWNER_MODE:-}" != wireless ]; then
    NCM_GEN=
    [ -r /tmp/ncm_generation_carplay0 ] && read NCM_GEN < /tmp/ncm_generation_carplay0
    if [ -n "$NCM_GEN" ]; then
        echo "$NCM_GEN" > "/tmp/ncm_session_generation.$DIO_PID" &&
            mv -f "/tmp/ncm_session_generation.$DIO_PID" /tmp/ncm_session_generation
    else
        rm -f /tmp/ncm_session_generation
    fi
fi

if [ "${CARPLAY_DIO_OWNER_MODE:-}" != wireless ] || [ -n "${CP_SI_EPOCH:-}" ]; then
    LD_PRELOAD= "$H/carplay_monitor.sh" "$DIO_PID" </dev/null >>"$WLOG" 2>&1 &
    MONITOR_PID=$!
fi

# Wireless mode overlays per-unit Wi-Fi AP credentials from /mnt/persist/carplay.
HOOK_LIB="$H/libcarplay_hook.so"
if [ "${CARPLAY_DIO_OWNER_MODE:-}" = wireless ]; then
    [ -r "$CP_ENV_FILE" ] || startup_fail
    . "$CP_ENV_FILE" || startup_fail
    export CARPLAY_DIO_OWNER_MODE=wireless
    [ -n "${CP_SI_EPOCH:-}" ] && export CP_MDNS_MANAGED=1
    [ -n "${CP_WIRELESS_HOOK:-}" ] && HOOK_LIB="$CP_WIRELESS_HOOK"
    [ -n "${CP_WIRELESS_APAC:-}" ] && export AUDIO_SPATIAL_CODEC_LIB="$CP_WIRELESS_APAC"
fi
[ -r "$HOOK_LIB" ] || startup_fail

echo "[startup] exec dio_manager pid=$DIO_PID monitor=$MONITOR_PID" >> "$WLOG"
export LD_PRELOAD="$HOOK_LIB"
export LD_LIBRARY_PATH="${CP_DIO_LIB_PATH:-/mnt/app/eso/lib}${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
exec "$DIODIR/dio_manager" "$@"

echo "[startup] exec dio_manager failed rc=$?" >> "$WLOG"
startup_fail
