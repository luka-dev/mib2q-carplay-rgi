#!/bin/bash
# The one DIO preload for wired and wireless CarPlay: the wired feature hook,
# the stock-210 pairing/control/media module and the production receiver bridge
# (wireless/receiver_bridge, formerly libdio_receiver_bridge.so) in a single
# build/wireless/libcarplay_hook.so. Every wireless part is inert unless the
# owner helper exported MHI2Q_DIO_OWNER_MODE=wireless. No install or HU access.
set -e
[ "$#" -eq 0 ] || { echo "usage: ./scripts/build_hook_wireless.sh"; exit 2; }
. "$(cd "$(dirname "$0")" && pwd)/build_hook_common.sh"
TOUCH_CURSOR_BUILD=${TOUCH_CURSOR_BUILD:-1} HOOK_WIRELESS=1 OUTDIR_REL=build/wireless carplay_build_hook

# carplay_build_hook already proved the exact export allowlist, emutls=0 and a
# compiler-only .init_array. The checks below are specific to the merged
# bridge: its eight interposers are exported, its helpers stay private, and no
# capture-only / fake-media lab code was selected.
bridge_fail() { echo "REJECTED: $*"; exit 1; }
command -v readelf >/dev/null || bridge_fail "host readelf is required to verify the receiver bridge"
dynamic=$(readelf -Ws --dyn-syms "$OUT" | awk '$7 != "UND" && $5 == "GLOBAL" { print $8 }' | sort -u)
for symbol in kill bind CFObjectSetPropertyCString _ZnwjRKSt9nothrow_t _ZdlPv \
              AirPlayReceiverServerCreate AirPlayReceiverServerSetDelegate DNSServiceRegister; do
    echo "$dynamic" | grep -qx "$symbol" || bridge_fail "receiver-bridge interposer $symbol is not exported"
done
private=$(echo "$dynamic" | grep -E '^mhi2q_(bridge|probe|property|si|now_playing)_' || true)
[ -z "$private" ] || bridge_fail "receiver-bridge internals exported: $private"
all=$(readelf -Ws "$OUT" | awk '{ print $8 }')
for symbol in mhi2q_bridge_on_manager mhi2q_si_transport_install mhi2q_si_state_install \
              mhi2q_si_location_install mhi2q_now_playing_submit mhi2q_property_handoff_quiesce; do
    echo "$all" | grep -qx "$symbol" || bridge_fail "receiver-bridge function $symbol is missing"
done
lab=$(echo "$all" | grep -iE 'qemu|^mhi2q_lab_|^mhi2q_probe_alt_video$|^OMX_|^video_omx_|^si_qemu_' || true)
[ -z "$lab" ] || bridge_fail "lab-only symbols in the production hook: $lab"
if strings "$OUT" | grep -qE '\[(dio-capture|native-[a-z-]*qemu|audio-qemu|http-delegate-qemu|dio-crash-qemu)\]'; then
    bridge_fail "lab-only diagnostics in the production hook"
fi
strings "$OUT" | grep -q 'SI-bound wireless transport installed' || bridge_fail "SI transport adapter missing"
echo "  receiver bridge: 8 interposers exported, internals hidden, lab code absent"
