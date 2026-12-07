#!/bin/bash
# The installer's AirPlay receiver detection and the hook's own receiver check,
# end to end: wireless_install.py writes a profile for each unpacked stock
# libairplay.so, and the hook code (built for 32-bit, as on the unit) must
# accept that image with that profile and refuse every mismatch.
#
# Needs unpacked firmware under CARPLAY_FIRMWARE_HU (never committed) and a
# compiler that can build -m32; it skips without either.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
HU=${CARPLAY_FIRMWARE_HU:-$ROOT/../../Firmwares/HU}
LIB=extracted/app/eso/lib/libairplay.so
US=$HU/MHI2Q_US_AUG22_P5087_MU1316/$LIB
K1004=$HU/MHI2Q_CN_AUG22_K1004_MU1003_4M0906961EG/$LIB
P1404=$HU/MU1404-MHI2Q_CN_AUG22_P1404-AW7-MON01.10.2000060446/$LIB
[ -f "$US" ] || { echo "SKIP (no unpacked firmware)"; exit 0; }
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
cc -m32 -std=gnu99 -O1 -Wall -Wextra -Werror -I"$ROOT/hook" \
    "$ROOT/tests/stock210_layout_test.c" -ldl -o "$T/layout" 2>"$T/cc.log" ||
    { echo "SKIP (no 32-bit host toolchain)"; exit 0; }
PY=python3; command -v micropython >/dev/null && PY="micropython python3"
field() { sed -n "s/.*\"$2\": \"0x\([0-9a-f]*\)\".*/\1/p" "$1"; }

n=0
for lib in "$US" "$K1004" "$P1404"; do
    [ -f "$lib" ] || continue
    n=$((n + 1))
    for py in $PY; do
        rm -f "$T/profile"
        "$py" "$ROOT/deploy/binpatch/wireless_install.py" check-airplay "$lib" "$T/profile" > "$T/info"
        create=$(field "$T/info" create); request=$(field "$T/info" request)
        callsite=$(field "$T/info" callsite_srcvers)
        [ -n "$create" ] && [ -n "$request" ] && [ -n "$callsite" ] || { echo "FAIL: no addresses for $lib"; exit 1; }
        # The unit's own profile is accepted.
        "$T/layout" "$lib" "$T/profile" "$create" "$request" 1 "$callsite"
        # Handed the wrong create or request pointer, the hook stays out.
        "$T/layout" "$lib" "$T/profile" "$(printf %x $((0x$create + 4)))" "$request" 0
        "$T/layout" "$lib" "$T/profile" "$create" "$(printf %x $((0x$request + 4)))" 0
        # No profile, a truncated one or a corrupt one: the hook stays out on
        # every layout. There is no built-in address table to fall back to.
        head -n 10 "$T/profile" > "$T/short"
        sed 's/^callsite_srcvers=.*/callsite_srcvers=0x211cd/' "$T/profile" > "$T/bad"
        "$T/layout" "$lib" - "$create" "$request" 0
        "$T/layout" "$lib" "$T/short" "$create" "$request" 0
        "$T/layout" "$lib" "$T/bad" "$create" "$request" 0
    done
done

# A profile from one layout never validates another layout's image.
if [ -f "$K1004" ]; then
    python3 "$ROOT/deploy/binpatch/wireless_install.py" check-airplay "$K1004" "$T/k" > "$T/info"
    kc=$(field "$T/info" create); kr=$(field "$T/info" request)
    "$T/layout" "$US" "$T/k" 6c324 302e0 0
    "$T/layout" "$US" "$T/k" "$kc" "$kr" 0
    if [ -f "$P1404" ]; then
        python3 "$ROOT/deploy/binpatch/wireless_install.py" check-airplay "$P1404" "$T/p" > "$T/info"
        "$T/layout" "$K1004" "$T/p" "$kc" "$kr" 0
        "$T/layout" "$P1404" "$T/k" "$(field "$T/info" create)" "$(field "$T/info" request)" 0
    fi
fi
echo "airplay layout: $n stock receiver(s), installer profile accepted by the hook check, mismatches refused PASS"
