#!/bin/sh
# Thin smartphone_integrator child wrapper.
# Publish this generation, start the renderer monitor, then immediately become
# dio_manager so SI retains exact PID/watchdog ownership.

DIODIR=${DIODIR:-/mnt/app/eso/bin/apps}
H=${H:-/mnt/app/root/hooks}
WLOG=${WLOG:-/tmp/carplay_wrapper.log}
# Native owner publication needs filesystem rename (qnx4 /ramdisk/var/run; QNX /tmp lacks it).
if [ -d /ramdisk/var/run ] && [ -w /ramdisk/var/run ]; then
    export OWNER_FILE=${OWNER_FILE:-/ramdisk/var/run/.carplay_dio_generation}
else
    export OWNER_FILE=${OWNER_FILE:-/mnt/persist/.carplay_dio_generation}
fi
export CP_AIRPLAY_PORT=5000
export CARPLAY_REQUIRE_BRIDGE_QUIESCE=1
# Claim dio ownership before publishing the generation or forking its monitor.
# The helper keeps both lock descriptors across this script and exec dio_manager.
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

[ -x "$DIODIR/dio_manager" ] || {
    echo "[startup] missing $DIODIR/dio_manager" >> "$WLOG"
    exit 127
}
[ -r "$H/libcarplay_hook.so" ] || {
    echo "[startup] missing $H/libcarplay_hook.so" >> "$WLOG"
    exit 127
}
[ -x "$H/carplay_monitor.sh" ] || {
    echo "[startup] missing $H/carplay_monitor.sh" >> "$WLOG"
    exit 127
}
[ -r "$H/carplay_processes.sh" ] || {
    echo "[startup] missing $H/carplay_processes.sh" >> "$WLOG"
    exit 127
}
cd "$DIODIR" 2>/dev/null || startup_fail

# Never expose a partially-written owner file to an older monitor.
if [ "${CARPLAY_DIO_GENERATION_PUBLISHED:-0}" != 1 ]; then
    OWNER_STAGE=${OWNER_FILE}.${DIO_PID}
    echo "$DIO_PID" > "$OWNER_STAGE" || startup_fail
    mv "$OWNER_STAGE" "$OWNER_FILE" || startup_fail
fi
echo "===== CarPlay generation pid=$DIO_PID ppid=${PPID:-unknown} =====" >> "$WLOG"

# The NCM generation this session starts on, for carplay_ncm_cleanup.sh (SI's
# otgStackCleanupScript): only that carplay0 may be destroyed after this session.
NCM_GEN=
if [ "${CARPLAY_DIO_OWNER_MODE:-}" != wireless ]; then
    [ -r /tmp/ncm_generation_carplay0 ] && read NCM_GEN < /tmp/ncm_generation_carplay0
    if [ -n "$NCM_GEN" ]; then
        echo "$NCM_GEN" > /tmp/ncm_session_generation.$DIO_PID && mv -f /tmp/ncm_session_generation.$DIO_PID /tmp/ncm_session_generation
    else
        rm -f /tmp/ncm_session_generation
    fi
fi

if [ "${CARPLAY_DIO_OWNER_MODE:-}" != wireless ] || [ -n "${CP_SI_EPOCH:-}" ]; then
    LD_PRELOAD= "$H/carplay_monitor.sh" "$DIO_PID" </dev/null >>"$WLOG" 2>&1 &
    MONITOR_PID=$!
fi

# Only dio_manager receives the hook. The monitor and both renderers explicitly
# clear LD_PRELOAD.
if [ "${CARPLAY_DIO_OWNER_MODE:-}" = wireless ]; then
    CP_ENV=${CP_ENV_FILE:-${CP_CONFIG:-/mnt/persist/carplay/wireless_carplay.env}}
    [ -r "$CP_ENV" ] || CP_ENV=$H/wireless_carplay.env
    [ -r "$CP_ENV" ] || startup_fail
    . "$CP_ENV" || startup_fail
    export CARPLAY_DIO_OWNER_MODE=wireless
    if [ -n "${CP_SI_EPOCH:-}" ]; then
        export CP_MDNS_MANAGED=1
        export CP_MDNS_BINARY=${CP_MDNS_BINARY:-/mnt/app/armle/usr/sbin/mdnsd}
    fi
    WIRELESS_HOOK=${CP_WIRELESS_HOOK:-$H/libcarplay_hook.so}
    [ -r "$WIRELESS_HOOK" ] || startup_fail
    export LD_PRELOAD="$WIRELESS_HOOK"
else
    export LD_PRELOAD="$H/libcarplay_hook.so"
fi

# Native cluster altScreen (stream 111).
export ALTSCREEN_HANDLE_ALT=1
export ALTSCREEN_ADVERT_DISPLAYS=1

# Video decode feed tuning (hook module "decoder_optimize"; reversed facts in
# dio_asm_to_c/_legacy_attempt/libairplay-mhi2q/reversed/04_video_decoder_optimization.md).
# The hook automatically reduces the decode-feed and present queues from 4 to 2
# after verifying the stock libairplay and both patch signatures.
# Optional thread priority, read natively by stock libairplay
# (OmxVideoImpl::initialize); default 17.
# export SCREEN_RECEIVER_THREAD_PRIO=32

# Vehicle data to the phone and phone data to the cluster over iAP2 (docs/connect-and-usb/VEHICLE_DATA_TO_PHONE.md).
# IAP2_VEHICLE_STATUS: VehicleStatusUpdate 0xA101 (range, outside temperature, low-range warning) plus the Identify
#   components VehicleInformation (20) and VehicleStatus (21); needs the 0xA100-0xA102 IDs in dio_manager.json (installer).
# IAP2_VEHICLE_ENGINE: engine type advertised in VehicleInformationComponent: gasoline | diesel | electric | cng.
# IAP2_VEHICLE_SPEED: $PASCD wheel-speed sentences (0xFFFB) once the phone asks for them; needs "nmea":"0x000B"
#   in dio_manager.json (installer) so dio advertises VehicleSpeedData.
# IAP2_PHONE_BATTERY: iPhone battery and charging state (PowerUpdate 0xAE01) to the cluster phone tab.
# Values are read by value (on/off), never by presence.
export IAP2_VEHICLE_STATUS=on
export IAP2_VEHICLE_ENGINE="${IAP2_VEHICLE_ENGINE:-gasoline}"
export IAP2_VEHICLE_SPEED=on
export IAP2_PHONE_BATTERY=on

# Buffered CarPlay audio policy.
# 1 = the 6-channel path (external MOST amp: B&O J525 on this unit). The installer reads the amplifier
# coding (RCC E2P 0xFC) and rewrites this line to 0 unless it is 02 (external): the internal amp has no
# 6-channel route (docs/audio/INTERNAL_AMP_PATH.md).
#
# Baked-in runtime defaults (no env needed beyond AUDIO_EXTERNAL_AMP=1; with 0 or without the
# line the hook bypasses all of them and logs why):
#   - SCENE stereo-to-5.1 upmixer armed on both buffered (type 103) and realtime (type 100) media;
#     user-facing bypass and level (OFF / NORMAL / INTENSE) controlled from MMI.
#   - Phase-coherent LFE assist (11585 Q15) + 45-65 Hz front-door woofer relief + J525 cabin guard.
#   - Variant J scene defaults (alpha=0.7, inst_alpha=0.9, inst_gamma=1, duck_depth=0.25,
#     side_lp_hz=7000, rear_delay_ms=0, front_keep_db=1.5) on the SCHED_RR 17 worker;
#     AUDIO_UPMIX_PROFILE=stock_51 (default) or clear_512 (auto-selected when amp_512 marker exists).
#   - Apple SoundCheck loudness metadata enabled; voice/nav announcement gain +5.0 dB;
#     type-103 secondary format index 23 (AAC-LC/48k/stereo); APAP receiver thread SCHED_RR 18.
#   - Optional ring/diagnostic overrides in code: AUDIO_RING_MS (500), AUDIO_HIGH_MS (250),
#     AUDIO_REPRIME_MS (160), AUDIO_SPATIAL_TAP.
# Written to 1 by the installer only for verified Sound_System=02. Fail closed
# for internal/unknown amps; the 48 kHz nav / 24 kHz voice rate upgrades remain.
export AUDIO_EXTERNAL_AMP=0
export AUDIO_SPATIAL=1
export AUDIO_SPATIAL_ATMOS=0
export AUDIO_SPATIAL_ATMOS_MODE=downmix
export AUDIO_UPMIX_PROFILE=stock_51
if [ "${AUDIO_EXTERNAL_AMP:-0}" = "1" ] && { [ -f /net/rcc/mnt/efs-persist/SWDL/amp_512 ] || [ -f /HBpersistence/SWDL/amp_512 ]; }; then
    export AUDIO_UPMIX_PROFILE=clear_512
    if [ "${AUDIO_DEVA_CHANNELS:-6}" = "8" ]; then
        export AUDIO_SPATIAL_ATMOS=1
        export AUDIO_SPATIAL_ATMOS_MODE=passthrough
    fi
fi
export AUDIO_SCENE_MASK_BLOB="$H/scene_masknet_c.bin"
export AUDIO_SPATIAL_CODEC_LIB="$H/libcarplay_apac.so"

echo "[startup] exec dio_manager pid=$DIO_PID monitor=$MONITOR_PID" >> "$WLOG"
# Resolve dio_manager's libairplay.so from the installed MU1316 app image.
if [ "${CARPLAY_DIO_OWNER_MODE:-}" = wireless ] && [ -n "${CP_WIRELESS_APAC:-}" ]; then
    export AUDIO_SPATIAL_CODEC_LIB="$CP_WIRELESS_APAC"
fi
export LD_LIBRARY_PATH=/mnt/app/eso/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}
exec "$DIODIR/dio_manager" "$@"

# Preflight makes this reachable only for an exec/runtime loader failure.
STARTUP_EXEC_RC=$?
echo "[startup] exec dio_manager failed rc=$STARTUP_EXEC_RC" >> "$WLOG"
startup_fail
