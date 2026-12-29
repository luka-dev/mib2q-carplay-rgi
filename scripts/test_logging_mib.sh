#!/bin/sh
# logging_MoreIncredibleBash/mod/custom.sh on a fake card: numbered saves 001/002,
# /tmp logs and captures copied, shared-memory objects skipped, verbose marker made
# by run 1 and reported by run 2.  Every POSIX/ksh shell here (QNX 6.5 /bin/sh is pdksh).
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
fail() { echo "FAIL ($1): $2"; exit 1; }
shells=
for s in /usr/bin/pdksh /bin/ksh /bin/mksh "$(command -v mksh 2>/dev/null)" /bin/dash /bin/sh; do [ -x "$s" ] && shells="$shells $s"; done
for sh in $shells; do
    rm -rf "$T/card" "$T/src"; mkdir -p "$T/card" "$T/src"
    cp -R "$ROOT/logging_MoreIncredibleBash/mod" "$T/card/"
    echo h > "$T/src/carplay_hook.log"; echo a > "$T/src/spatial_apap_1.bin"; echo s > "$T/src/shmem_obj"
    rm -rf "$T/core"; mkdir "$T/core"; echo j > "$T/core/j9.core.gz"; : > "$T/core/EBNavFreezeLog.9"
    for k in 1 2 3 4 5 6 7; do echo e > "$T/src/smartphone_integrator_error_$k.tar.gz"; done
    CP_LOG_SRC=$T/src CP_CORE_SRC=$T/core "$sh" "$T/card/mod/custom.sh" > /dev/null || fail "$sh" "run 1"
    CP_LOG_SRC=$T/src CP_CORE_SRC=$T/core "$sh" "$T/card/mod/custom.sh" > /dev/null || fail "$sh" "run 2"
    L=$T/card/carplay_logs
    [ -f "$L/001/tmp/carplay_hook.log" ] && [ -f "$L/002/tmp/spatial_apap_1.bin" ] || fail "$sh" "logs not copied"
    [ ! -e "$L/001/tmp/shmem_obj" ] || fail "$sh" "shared-memory object copied"
    [ "$(ls "$L/001-private/si_errors" | wc -l | tr -d ' ')" = 5 ] || fail "$sh" "SI error dumps: not the newest five"
    [ -f "$L/001/e2p_train.txt" ] && [ -f "$L/001/e2p_amp.txt" ] && [ -f "$L/001/e2p_coding.txt" ] && [ -f "$L/001/foreign_find.txt" ] && [ -f "$L/001/dio_env.txt" ] || fail "$sh" "train/amp/coding/foreign/env lists missing"
    [ -f "$L/001-private/core/j9.core.gz" ] && [ ! -e "$L/001-private/core/EBNavFreezeLog.9" ] || fail "$sh" "core dir not copied (or empty file copied)"
    [ ! -e "$L/002-private/core/j9.core.gz" ] || fail "$sh" "unchanged core copied again"
    [ -e "$T/src/carplay_verbose" ] || fail "$sh" "no verbose marker"
    grep -q 'verbose     off' "$L/001/info.txt" && grep -q 'verbose     on' "$L/002/info.txt" || fail "$sh" "verbose state not recorded"
    # numbering continues after the highest save, even with gaps and past 008/009
    rm -rf "$L/001"; mkdir -p "$L/009/core"
    cp "$T/core/j9.core.gz" "$L/009/core/"       # where a save kept its cores before NNN-private
    CP_LOG_SRC=$T/src CP_CORE_SRC=$T/core "$sh" "$T/card/mod/custom.sh" > /dev/null || fail "$sh" "run 3"
    [ -d "$L/010" ] && [ ! -e "$L/001" ] || fail "$sh" "next save is not highest+1: $(ls "$L" | tr '\n' ' ')"
    [ ! -e "$L/010-private/core/j9.core.gz" ] || fail "$sh" "core of an older save copied again"
    # run_timed must terminate hung commands (including TERM-ignoring children), record exit/timeout,
    # and never orphan sleep processes (tracked via test-local sleep wrapper, never host-wide ps).
    { echo 'set -u'
      sed -n '/^run_timed()/,/^}/p' "$ROOT/logging_MoreIncredibleBash/mod/custom.sh"
    } > "$T/rt.sh"
    REAL_SLEEP=$(command -v sleep)
    mkdir -p "$T/bin"
    cat > "$T/bin/sleep" <<EOF
#!/bin/sh
echo "\$\$" >> "$T/sleep.pids"
exec "$REAL_SLEEP" "\$@"
EOF
    chmod 755 "$T/bin/sleep"
    rm -rf "$T/rtout" "$T/sleep.pids"; mkdir "$T/rtout"; : > "$T/sleep.pids"
    PATH="$T/bin:$PATH" "$sh" -c ". $T/rt.sh; OUT=$T/rtout; run_timed 1 hang.txt sleep 30; run_timed 1 noterm.txt sh -c 'trap \"\" TERM; exec $REAL_SLEEP 30'; run_timed 5 ok.txt echo hi; run_timed 5 err.txt false" || fail "$sh" "run_timed failed"
    grep -q 'timed out after 1s' "$T/rtout/hang.txt" || fail "$sh" "run_timed did not record timeout"
    grep -q 'timed out after 1s' "$T/rtout/noterm.txt" || fail "$sh" "run_timed did not SIGKILL TERM-ignoring child"
    grep -qx 'hi' "$T/rtout/ok.txt" && ! grep -Eq 'exit|timed out' "$T/rtout/ok.txt" || fail "$sh" "run_timed ok output wrong"
    grep -q '(exit ' "$T/rtout/err.txt" || fail "$sh" "run_timed did not record non-zero exit"
    # Fast loop with large limit (87s) must complete quickly without stalling or leaving live sleep PIDs
    t0=$(date +%s)
    PATH="$T/bin:$PATH" "$sh" -c ". $T/rt.sh; OUT=$T/rtout; i=0; while [ \$i -lt 5 ]; do run_timed 87 fast.txt true; i=\$((i+1)); done" || fail "$sh" "run_timed fast loop failed"
    t1=$(date +%s)
    [ $((t1 - t0)) -lt 15 ] || fail "$sh" "run_timed fast loop stalled ($((t1 - t0))s)"
    while read -r spid; do
        [ -n "$spid" ] || continue
        if kill -0 "$spid" 2>/dev/null; then
            fail "$sh" "run_timed orphaned sleep pid $spid"
        fi
    done < "$T/sleep.pids"
done

# Privacy: nothing personal is left in NNN/, for every awk here (the unit's version is not
# known), and what a developer needs is still there.
awks=
for a in mawk gawk original-awk busybox; do command -v "$a" >/dev/null 2>&1 && awks="$awks $a"; done
[ -n "$awks" ] || awks=" awk"
REAL_SLEEP=$(command -v sleep)
collect() {   # collect <n>: run the script on a fresh card $T/card.n, with $T/awk.n/awk in front of the unit's PATH
    mkdir -p "$T/card.$1/mod"
    printf '#!/bin/sh\nexec %s 0.02\n' "$REAL_SLEEP" > "$T/awk.$1/sleep"; chmod 755 "$T/awk.$1/sleep"
    sed "s|^PATH=/proc/boot:|PATH=$T/awk.$1:/proc/boot:|" "$ROOT/logging_MoreIncredibleBash/mod/custom.sh" > "$T/card.$1/mod/custom.sh"
    CP_LOG_SRC=$T/priv CP_CORE_SRC=$T/core /bin/sh "$T/card.$1/mod/custom.sh" > "$T/awk.$1/out" 2>&1
}
mkdir "$T/priv"
cat > "$T/priv/carplay_wireless.log" <<'EOF'
[wireless] forgetting peer deleted from MMI: a4c3f0112233
[wifi-ie] deauth A4:C3:F0:11:22:33 after car WAN uplink became active
[wifi-ie] beacon to ff:ff:ff:ff:ff:ff and 01:00:5e:00:00:fb at 12:34:56
[tcp] connected fe80::a6c3:f0ff:fe11:2233%uap0 stage=streaming lat=37 passive=1 bypass=2
crc=0123456789ab commit=68eda436305550f7b5ff2458333d114c846fa656
EOF
cat > "$T/priv/carplay_java.log" <<'EOF'
USB CarPlay skipped: plugged device (Jean's phone) != active wireless device (iPhone); keeping USB charge-only
connected to Jean's phone, addr=A4-C3-F0-11-22-33, 2nd phone aa:bb:cc:dd:ee:01
Update: state=1 road="Main St" dest="12 Secret Road" lane_event=0
Destination details: name='Home' lat=48.858370 lon=2.294481 uid='x'
call from +33612345678, account jean.d@example.com, WAUZZZF50JA012345
EOF
cat > "$T/priv/carplay_ap.log" <<'EOF'
SSID=Audi_MMI_9137 wpa_passphrase=hunter2hunter2
serial number: F2LXK1ABCDEF udid 00008110-001A2B3C4D5E6F78
nmea $GPGGA,120000,4851.50,N,00217.66,E,1
client-hostname "Marie-Pixel";
EOF
echo "joined by Marie-Pixel on Audi_MMI_9137" > "$T/priv/carplay_wrapper.log"
echo "phone Jean" > "$T/priv/spatial_info_1.bplist"
echo "raw" > "$T/priv/spatial_apap_1.bin"
for a in $awks; do
    mkdir "$T/awk.$a"
    case $a in
        busybox) printf '#!/bin/sh\nexec busybox awk "$@"\n' > "$T/awk.$a/awk"; chmod 755 "$T/awk.$a/awk" ;;
        *) ln -s "$(command -v "$a")" "$T/awk.$a/awk" ;;
    esac
    collect "$a" || fail "$a" "privacy run: $(cat "$T/awk.$a/out")"
    P=$T/card.$a/carplay_logs/001; W=$P/tmp/carplay_wireless.log; J=$P/tmp/carplay_java.log
    if grep -rnE "[aA]4.?[cC]3.?[fF]0|aa:bb:cc|a6c3:f0ff|Jean's|jean\.d|Marie|9137|hunter2|Secret|Home|48\.85|2\.294|3361234|JA012345|F2LXK|001A2B|4851\.50" "$P" --include='*.log' > "$T/leak"; then
        fail "$a" "personal data left: $(cat "$T/leak")"
    fi
    # one phone in three spellings gets one placeholder, the other phone gets another one
    [ "$(cat "$W" "$J" | grep -o '<mac-[0-9]*>' | tr '\n' ' ')" = '<mac-1> <mac-1> <mac-1> <mac-2> ' ] || fail "$a" "placeholders are not stable: $(cat "$W" "$J")"
    N=$(sed -n 's/^\(<name-[0-9]*>\).Jean.s phone$/\1/p' "$P-private/placeholders.txt")
    [ -n "$N" ] && grep -q "^connected to $N, addr" "$J" && grep -Eq '^joined by <name-[0-9]> on <wifi-1>$' "$P/tmp/carplay_wrapper.log" || fail "$a" "names are not followed from file to file"
    grep -q 'ff:ff:ff:ff:ff:ff and 01:00:5e:00:00:fb at 12:34:56' "$W" &&
        grep -q 'stage=streaming lat=37 passive=1 bypass=2$' "$W" &&
        grep -q '^crc=0123456789ab commit=68eda436305550f7b5ff2458333d114c846fa656$' "$W" &&
        grep -q 'road="Main St" dest="<removed>" lane_event=0$' "$J" &&
        grep -q 'wireless device (iPhone); keeping' "$J" || fail "$a" "useful data lost: $(cat "$W" "$J")"
    [ -f "$P-private/tmp/spatial_info_1.bplist" ] && [ ! -e "$P/tmp/spatial_info_1.bplist" ] && [ -f "$P/tmp/spatial_apap_1.bin" ] || fail "$a" "property list not in the private folder"
    ! find "$P" -name '*.clean' | grep -q . || fail "$a" "temporary file left"
done
# Without a working awk, no text file stays in the public folder.
mkdir "$T/awk.none"; printf '#!/bin/sh\nexit 1\n' > "$T/awk.none/awk"; chmod 755 "$T/awk.none/awk"
collect none || fail awk "run without awk"
P=$T/card.none/carplay_logs/001
grep -q 'could not be cleaned' "$T/awk.none/out" && [ -f "$P-private/carplay_java.log" ] && ! find "$P" -name '*.log' | grep -q . || fail awk "uncleaned file left in the public folder"

echo "logging M.I.B.: highest+1 numbering, /tmp logs, SI dumps, cores once, verbose marker:$shells; private data:$awks PASS"
