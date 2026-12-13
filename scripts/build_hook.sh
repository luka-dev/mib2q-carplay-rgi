#!/bin/bash
# Build the unified CarPlay LD_PRELOAD hook (libcarplay_hook.so + libcarplay_apac.so)
# for QNX/ARMv7 in Docker.
#
# By default builds the unified wired + wireless + audio production hook into
# build/wireless/ (every wireless path stays inert unless CARPLAY_DIO_OWNER_MODE=wireless).
# Pass HOOK_WIRELESS=0 for a wired-only diagnostic/development build (build/unprotected/).
#
#   ./scripts/build_hook.sh                        # unified wired + wireless hook
#   HOOK_WIRELESS=0 ./scripts/build_hook.sh        # wired-only dev build
#   QNX_TOOLCHAIN_VARIANT=8.5 ./scripts/build_hook.sh
#   AUDIO_STATE_TRACE=1 ./scripts/build_hook.sh    # compact lifecycle trace only
#   ALTSCREEN_PACE_TRACE=1 ./scripts/build_hook.sh # stream-111 timing only
#   LOG_RGD_PACKET_RAW=1 ./scripts/build_hook.sh   # raw RGD logging
#   HOOK_AUDIO=0 ./scripts/build_hook.sh           # no type-103 audio module
set -e
[ "$#" -eq 0 ] || { echo "usage: ./scripts/build_hook.sh"; exit 2; }

. "$(cd "$(dirname "$0")" && pwd)/build_hook_common.sh"

HOOK_WIRELESS="${HOOK_WIRELESS:-1}"
if [ -z "${OUTDIR_REL:-}" ]; then
    if [ "$HOOK_WIRELESS" = "1" ]; then
        OUTDIR_REL=build/wireless
    else
        OUTDIR_REL=build/unprotected
    fi
fi

HOOK_WIRELESS="$HOOK_WIRELESS" OUTDIR_REL="$OUTDIR_REL" carplay_build_hook

if [ "$HOOK_WIRELESS" = "1" ]; then
    # carplay_build_hook already proved the exact export allowlist, emutls=0 and a
    # compiler-only .init_array.  Verify the merged wireless receiver bridge too:
    # its 8 interposers are exported, its helpers stay private, and no lab code leaked.
    bridge_fail() { echo "REJECTED: $*"; exit 1; }
    command -v readelf >/dev/null || bridge_fail "host readelf is required to verify the receiver bridge"
    dynamic=$(readelf -Ws --dyn-syms "$OUT" | awk '$7 != "UND" && $5 == "GLOBAL" { print $8 }' | sort -u)
    for symbol in kill bind CFObjectSetPropertyCString _ZnwjRKSt9nothrow_t _ZdlPv \
                  AirPlayReceiverServerCreate AirPlayReceiverServerSetDelegate DNSServiceRegister; do
        echo "$dynamic" | grep -qx "$symbol" || bridge_fail "receiver-bridge interposer $symbol is not exported"
    done
    private=$(echo "$dynamic" | grep -E '^(bridge|probe|property_handoff|si|now_playing)_' || true)
    [ -z "$private" ] || bridge_fail "receiver-bridge internals exported: $private"
    all=$(readelf -Ws "$OUT" | awk '{ print $8 }')
    for symbol in bridge_on_manager si_transport_install si_state_install \
                  si_location_install now_playing_submit property_handoff_quiesce; do
        echo "$all" | grep -qx "$symbol" || bridge_fail "receiver-bridge function $symbol is missing"
    done
    lab=$(echo "$all" | grep -iE 'qemu|^lab_|^probe_alt_video$|^OMX_|^video_omx_|^si_qemu_' || true)
    [ -z "$lab" ] || bridge_fail "lab-only symbols in the production hook: $lab"
    if strings "$OUT" | grep -qE '\[(dio-capture|native-[a-z-]*qemu|audio-qemu|http-delegate-qemu|dio-crash-qemu)\]'; then
        bridge_fail "lab-only diagnostics in the production hook"
    fi
    strings "$OUT" | grep -q 'SI-bound wireless transport installed' || bridge_fail "SI transport adapter missing"
    echo "  receiver bridge: 8 interposers exported, internals hidden, lab code absent"
fi
