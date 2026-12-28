#!/bin/bash
# deploy/binpatch/binpatch.py on the real stock firmware binaries of three trains:
# SI re-arm + Cleanup-only onJob_switchPort fallback (75 differing bytes across 12 sites)
# on P5087, P5092 and K1004 (P5087 equals the shipped patched SI), legacy 4-byte upgrade,
# negative guard/mutation rejections, "already patched" idempotence, and untouched foreign files.
# Runs under MicroPython when installed (as on the unit) and CPython.  Skips without unpacked trees.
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
[ -f "$U/MHI2Q_US_AUG22_P5087_MU1316/$SI" ] || { echo "SKIP (no unpacked firmware)"; exit "${CARPLAY_REQUIRE_FIRMWARE_TESTS:-0}"; }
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
        [ "$(cmp -l "$U/$fw/$SI" "$T/out" | wc -l | tr -d ' ')" = 75 ] || { echo "FAIL ($py $fw): SI not exactly 75 differing bytes"; exit 1; }
        # Legacy upgrade path + negative guard mutations (direction=1 on dir0, frame size,
        # shifted stop BL, flag-only / half-patched states must all refuse).
        python3 - "$U/$fw/$SI" "$T/out" "$T" <<'PY'
import sys, struct, binascii
from pathlib import Path
stock = Path(sys.argv[1]).read_bytes()
full = Path(sys.argv[2]).read_bytes()
out = Path(sys.argv[3])
h = lambda s: binascii.unhexlify(s.replace(' ', ''))
rearm_pre = h('30 15 d6 e5 53 ce 86 e2 31 25 d6 e5 d8 00 84 e2')
rearm_old = h('00 30 a0 e3')
rearm_new = h('2e 33 09 e0')
ri = stock.index(rearm_pre + rearm_old) + len(rearm_pre)
legacy = bytearray(stock); legacy[ri:ri+4] = rearm_new
(out / 'si-legacy').write_bytes(legacy)
no_rearm = bytearray(full); no_rearm[ri:ri+4] = rearm_old
(out / 'si-no-rearm').write_bytes(no_rearm)
flag_only = bytearray(legacy); flag_only[ri-28:ri-16] = h('40 e0 a0 13 89 e3 8e 11 00 f0 20 e3')
(out / 'si-flag-only').write_bytes(flag_only)
anchor = h('01 00 5a e3 23 00 00 0a 06 10 a0 e1 07 20 a0 e1 08 30 a0 e1 05 00 a0 e1 00 b0 8d e5')
ai = stock.index(anchor)
half_sp = bytearray(legacy); half_sp[ai + 0x068:ai + 0x06c] = h('0a 70 c0 e1')
(out / 'si-half-sp').write_bytes(half_sp)
bad_dir0 = bytearray(stock); bad_dir0[ai + 0x02c:ai + 0x030] = h('01 20 a0 e3')
(out / 'si-bad-dir0').write_bytes(bad_dir0)
bad_frame = bytearray(stock); bad_frame[ai - 0x60:ai - 0x5c] = h('bd d0 4d e2')
(out / 'si-bad-frame').write_bytes(bad_frame)
bad_stop = bytearray(stock)
w = struct.unpack_from('<I', stock, ai + 0x064)[0]
struct.pack_into('<I', bad_stop, ai + 0x064, (w & 0xff000000) | ((w - 1) & 0xffffff))
(out / 'si-bad-stop').write_bytes(bad_stop)
bad_sw = bytearray(stock)
w = struct.unpack_from('<I', stock, ai + 0x030)[0]
struct.pack_into('<I', bad_sw, ai + 0x030, (w & 0xff000000) | ((w + 1) & 0xffffff))
(out / 'si-bad-sw').write_bytes(bad_sw)
PY
        "$py" "$P" smartphone_integrator "$T/si-legacy" "$T/si-upgraded" > /dev/null
        cmp -s "$T/si-upgraded" "$T/out" || { echo "FAIL ($py $fw): legacy SI upgrade mismatch"; exit 1; }
        for bad in "$T/si-no-rearm" "$T/si-flag-only" "$T/si-half-sp" "$T/si-bad-dir0" "$T/si-bad-frame" "$T/si-bad-stop" "$T/si-bad-sw"; do
            rc=0; "$py" "$P" smartphone_integrator "$bad" "$T/si-refused" > /dev/null || rc=$?
            [ "$rc" = 1 ] && [ ! -e "$T/si-refused" ] || { echo "FAIL ($py $fw): unsafe SI accepted: $bad"; exit 1; }
        done
        "$py" "$P" mcd "$U/$fw/$MCD" "$T/mout" > /dev/null
        [ "$(cmp -l "$U/$fw/$MCD" "$T/mout" | wc -l | tr -d ' ')" = 5 ] || { echo "FAIL ($py $fw): mcd not exactly 5 bytes"; exit 1; }
        "$py" "$P" deva "$U/$fw/$DEVA" "$T/dout" > /dev/null
        [ "$(cmp -l "$U/$fw/$DEVA" "$T/dout" | wc -l | tr -d ' ')" = 140 ] || { echo "FAIL ($py $fw): deva not 140 differing bytes"; exit 1; }
        if [ -f "$U/$fw/$DM" ]; then
            "$py" "$P" displaymanager "$U/$fw/$DM" "$T/dmout" > /dev/null
            [ "$(cmp -l "$U/$fw/$DM" "$T/dmout" | wc -l | tr -d ' ')" = 24 ] || { echo "FAIL ($py $fw): displaymanager not 24 differing bytes"; exit 1; }
            rc=0; "$py" "$P" displaymanager "$T/dmout" "$T/dmagain" > /dev/null || rc=$?
            [ "$rc" = 3 ] && [ ! -e "$T/dmagain" ] || { echo "FAIL ($py $fw): patched displaymanager not reported as already patched"; exit 1; }
            # Legacy upgrade path: stock binary carrying only the old 4-byte SRC_OVER patch
            # must upgrade cleanly to the full 24-byte patch; half-patched states must refuse.
            python3 - "$U/$fw/$DM" "$T" <<'PY'
import sys, binascii
from pathlib import Path
stock = Path(sys.argv[1]).read_bytes()
out = Path(sys.argv[2])
h = lambda s: binascii.unhexlify(s.replace(' ', ''))
b_pre = h('b4 30 9d e5 01 00 53 e3 a3 ff ff 1a 03 00 a0 e1 03 13 00 e3')
b_old = h('00 20 a0 e3 c1 3f a0 e3')
b_new = h('01 20 a0 e3 03 33 00 e3')
a_pre = h('06 30 99 e7 00 40 93 e5 00 00 54 e3 0e 00 00 0a ec 20 9d e5')
a_old = h('04 30 94 e5 03 00 52 e1 06 00 00 aa')
a_new = h('62 00 52 e3 14 20 a0 03 03 00 00 ea')
a_post = h('18 30 94 e5 00 00 53 e3 07 00 00 0a 03 40 a0 e1'
           '04 30 94 e5 03 00 52 e1 f8 ff ff ba 48 00 00 da'
           '1c 30 94 e5 00 00 53 e3 f7 ff ff 1a')
bi = stock.index(b_pre + b_old) + len(b_pre)
a1 = stock.index(a_pre + a_old + a_post) + len(a_pre)
a2 = stock.index(a_pre + a_old + a_post, a1) + len(a_pre)
legacy = bytearray(stock); legacy[bi:bi+len(b_new)] = b_new
(out / 'dm-legacy').write_bytes(legacy)
half_c1 = bytearray(legacy); half_c1[a1:a1+len(a_new)] = a_new
(out / 'dm-half-c1').write_bytes(half_c1)
annot_only = bytearray(stock)
annot_only[a1:a1+len(a_new)] = a_new; annot_only[a2:a2+len(a_new)] = a_new
(out / 'dm-annot-only').write_bytes(annot_only)
PY
            "$py" "$P" displaymanager "$T/dm-legacy" "$T/dm-upgraded" > /dev/null
            cmp -s "$T/dm-upgraded" "$T/dmout" || { echo "FAIL ($py $fw): legacy displaymanager upgrade mismatch"; exit 1; }
            for bad in "$T/dm-half-c1" "$T/dm-annot-only"; do
                rc=0; "$py" "$P" displaymanager "$bad" "$T/dm-refused" > /dev/null || rc=$?
                [ "$rc" = 1 ] && [ ! -e "$T/dm-refused" ] || { echo "FAIL ($py $fw): unsafe displaymanager accepted: $bad"; exit 1; }
            done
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
echo "binpatch: SI re-arm+Cleanup-only switchPort fallback (75B) + mcd coalesce (5B) on P5087/P5092/K1004, P5087 == shipped, idempotent, legacy upgrade, guard mutations rejected, foreign file untouched ($pys) PASS"
