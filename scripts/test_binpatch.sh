#!/bin/bash
# deploy/binpatch/binpatch.py on the real stock smartphone_integrator of three trains:
# exactly the 4-byte re-arm on P5087, P5092 and K1004 (P5087 equals the shipped patched SI),
# "already patched" on a patched file and no output for a file without the site.  Runs under
# MicroPython when installed (as on the unit) and CPython.  Skips without the unpacked trees.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
U=${CARPLAY_UNPACKED_ROOT:-$ROOT/../../Tools/mhi2q-qemu/out/unpacked}
SI=qnx6/MMX2QC/app/10/default/app/eso/bin/apps/smartphone_integrator
AIRPLAY=qnx6/MMX2QC/app/10/default/app/eso/lib/libairplay.so
MCD=qnx6/MMX2QC/app/10/default/app/armle/usr/sbin/mcd
DEVA=qnx6/MMX2QC/app/10/default/app/armle/lib/dll/deva-ctrl-qc.so
DM=qnx6/MMX2QC/app/10/default/app/eso/lib/libdm_modMain.so
P=$ROOT/deploy/binpatch/binpatch.py

# mcd.conf priority lever (mcd/README.md): shipped custom == stock with active Priority
# 11,10 -> 11,3, device list (incl. cd) untouched, idempotent.  No firmware needed.
C=$(mktemp)
sed 's/^\(Priority[[:space:]]*=[[:space:]]*11\),10$/\1,3/' "$ROOT/mcd/mcd.conf.stock" > "$C"
cmp -s "$C" "$ROOT/mcd/mcd.conf.custom" || { echo "FAIL: mcd.conf.custom != sed(stock)"; rm -f "$C"; exit 1; }
[ "$(grep -c '^Priority[[:space:]]*=[[:space:]]*11,10$' "$C")" = 0 ] || { echo "FAIL: active 11,10 remains"; rm -f "$C"; exit 1; }
grep -q '^\[/dev/cd\*\]' "$ROOT/mcd/mcd.conf.custom" || { echo "FAIL: cd section dropped"; rm -f "$C"; exit 1; }
sed 's/^\(Priority[[:space:]]*=[[:space:]]*11\),10$/\1,3/' "$C" | cmp -s - "$C" || { echo "FAIL: conf sed not idempotent"; rm -f "$C"; exit 1; }
rm -f "$C"
echo "binpatch: mcd.conf priority lever == shipped, cd kept, idempotent PASS"
[ -f "$U/MHI2Q_US_AUG22_P5087_MU1316/$SI" ] || { echo "SKIP (no unpacked firmware)"; exit 0; }
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
pys=python3; command -v micropython >/dev/null && pys="micropython python3"
check_decoder() {
    local lib=$1 present=$2 feed=$3 depth=$4
    rm -f "$T/decoder" "$T/decoder-again" "$T/decoder-refused"
    "$py" "$P" airplay_decoder "$lib" "$T/decoder" > /dev/null
    python3 - "$lib" "$T" "$present" "$feed" "$depth" <<'PY'
import sys
import struct
from pathlib import Path
stock = Path(sys.argv[1]).read_bytes()
out = Path(sys.argv[2])
present, feed, depth = (int(s, 0) for s in sys.argv[3:])
expected = bytearray(stock)
assert stock[present] == stock[feed] == depth
expected[present] = expected[feed] = 2
assert (out / 'decoder').read_bytes() == expected
for name, offset in [('partial-present', present), ('partial-feed', feed)]:
    partial = bytearray(stock)
    partial[offset] = 2
    (out / name).write_bytes(partial)
corrupt = bytearray(expected)
corrupt[feed + 1] ^= 1
(out / 'corrupt').write_bytes(corrupt)
for name, source in [('duplicate', stock), ('duplicate-patched', expected)]:
    (out / name).write_bytes(stock + source[present - 16:present + 28])
# Redirect the render BL to its preceding LogPrintF target. It remains a
# well-formed BL into the PLT with an otherwise identical instruction window.
wrong_call = bytearray(stock)
log_call = struct.unpack_from('<I', stock, present - 4)[0]
struct.pack_into('<I', wrong_call, present + 4, log_call - 2)
(out / 'wrong-call').write_bytes(wrong_call)
PY
    rc=0; "$py" "$P" airplay_decoder "$T/decoder" "$T/decoder-again" > /dev/null || rc=$?
    [ "$rc" = 3 ] && [ ! -e "$T/decoder-again" ] || { echo "FAIL ($py): decoder idempotence"; exit 1; }
    for bad in "$T/partial-present" "$T/partial-feed" "$T/corrupt" "$T/duplicate" "$T/duplicate-patched" "$T/wrong-call"; do
        rc=0; "$py" "$P" airplay_decoder "$bad" "$T/decoder-refused" > /dev/null || rc=$?
        [ "$rc" = 1 ] && [ ! -e "$T/decoder-refused" ] || { echo "FAIL ($py): decoder unsafe input accepted: $bad"; exit 1; }
    done
}

for py in $pys; do
    for fw in MHI2Q_US_AUG22_P5087_MU1316 MHI2Q_ER_AUG22_P5092_MU1329 MHI2Q_CN_AUG22_K1004_MU1003_4M0906961EG; do
        "$py" "$P" smartphone_integrator "$U/$fw/$SI" "$T/out" > /dev/null
        [ "$(cmp -l "$U/$fw/$SI" "$T/out" | wc -l | tr -d ' ')" = 4 ] || { echo "FAIL ($py $fw): not exactly 4 bytes"; exit 1; }
        "$py" "$P" mcd "$U/$fw/$MCD" "$T/mout" > /dev/null
        [ "$(cmp -l "$U/$fw/$MCD" "$T/mout" | wc -l | tr -d ' ')" = 5 ] || { echo "FAIL ($py $fw): mcd not exactly 5 bytes"; exit 1; }
        "$py" "$P" deva "$U/$fw/$DEVA" "$T/dout" > /dev/null
        [ "$(cmp -l "$U/$fw/$DEVA" "$T/dout" | wc -l | tr -d ' ')" = 140 ] || { echo "FAIL ($py $fw): deva not 140 differing bytes"; exit 1; }
        if [ -f "$U/$fw/$DM" ]; then
            "$py" "$P" displaymanager "$U/$fw/$DM" "$T/dmout" > /dev/null
            [ "$(cmp -l "$U/$fw/$DM" "$T/dmout" | wc -l | tr -d ' ')" = 4 ] || { echo "FAIL ($py $fw): displaymanager not 4 differing bytes"; exit 1; }
            rc=0; "$py" "$P" displaymanager "$T/dmout" "$T/dmagain" > /dev/null || rc=$?
            [ "$rc" = 3 ] && [ ! -e "$T/dmagain" ] || { echo "FAIL ($py $fw): patched displaymanager not reported as already patched"; exit 1; }
        fi
    done
    for fw in MHI2Q_US_AUG22_P5087_MU1316 MHI2Q_ER_AUG22_P5092_MU1329; do
        check_decoder "$U/$fw/$AIRPLAY" 0x8c694 0x8c6f4 4
    done
    check_decoder "$U/MHI2Q_CN_AUG22_K1004_MU1003_4M0906961EG/$AIRPLAY" 0x8c0ac 0x8c10c 16
    if [ -n "${CARPLAY_CN_P1404_AIRPLAY:-}" ]; then
        check_decoder "$CARPLAY_CN_P1404_AIRPLAY" 0x8c094 0x8c0f4 16
    fi
    echo "binpatch: decoder depth 2, idempotence, partial, corrupt and duplicate inputs ($py) PASS"
    "$py" "$P" smartphone_integrator "$U/MHI2Q_US_AUG22_P5087_MU1316/$SI" "$T/us" > /dev/null
    cmp -s "$T/us" "$ROOT/deploy/smartphone_integrator/smartphone_integrator" || { echo "FAIL ($py): P5087 differs from the shipped SI"; exit 1; }
    "$py" "$P" mcd "$U/MHI2Q_US_AUG22_P5087_MU1316/$MCD" "$T/mus" > /dev/null
    cmp -s "$T/mus" "$ROOT/mcd/mcd.custom" || { echo "FAIL ($py): P5087 mcd differs from the shipped mcd.custom"; exit 1; }
    "$py" "$P" deva "$U/MHI2Q_US_AUG22_P5087_MU1316/$DEVA" "$T/dus" > /dev/null
    cmp -s "$T/dus" "$ROOT/deploy/deva-ctrl-qc/deva-ctrl-qc.so.patched" || { echo "FAIL ($py): P5087 deva differs from the shipped deva-ctrl-qc.so.patched"; exit 1; }
    rc=0; "$py" "$P" deva "$T/dus" "$T/dagain" > /dev/null || rc=$?
    [ "$rc" = 3 ] && [ ! -e "$T/dagain" ] || { echo "FAIL ($py): patched deva not reported as already patched"; exit 1; }
    rc=0; "$py" "$P" mcd "$T/mus" "$T/magain" > /dev/null || rc=$?
    [ "$rc" = 3 ] && [ ! -e "$T/magain" ] || { echo "FAIL ($py): patched mcd not reported as already patched"; exit 1; }
    rc=0; "$py" "$P" smartphone_integrator "$T/us" "$T/again" > /dev/null || rc=$?
    [ "$rc" = 3 ] && [ ! -e "$T/again" ] || { echo "FAIL ($py): patched file not reported as already patched"; exit 1; }
    rc=0; "$py" "$P" smartphone_integrator "$ROOT/deploy/deva-ctrl-qc/deva-ctrl-qc.so.stock" "$T/no" > /dev/null || rc=$?
    [ "$rc" = 1 ] && [ ! -e "$T/no" ] || { echo "FAIL ($py): a file without the site was written"; exit 1; }
done
echo "binpatch: SI re-arm (4B) + mcd coalesce (5B) on P5087/P5092/K1004, P5087 == shipped, idempotent, foreign file untouched ($pys) PASS"
