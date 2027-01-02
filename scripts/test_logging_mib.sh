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
    [ -f "$L/001/tmp/carplay_hook.log" ] && [ -f "$L/002-private/tmp/spatial_apap_1.bin" ] && [ ! -e "$L/002/tmp/spatial_apap_1.bin" ] || fail "$sh" "logs not copied"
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

# Privacy: nothing personal is left in NNN/, for every awk here (the unit ships GNU Awk 3.1.5),
# and what a developer needs is still there.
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
[tcp] connected fe80::a6c3:f0ff:fe11:2233%uap0 and fe80::1:2:3 and 2a01:e0a:123:4560:8d3e:11aa:22bb:33cc stage=streaming lat=37 passive=1 bypass=2
[carplay-control] browse hit name=BobPhone type=_carplay-ctrl._tcp. domain=local. if=2
[carplay-control] resolved peer=a4:c3:f0:11:22:33 addr=10.0.0.5 host=BobPhone.local
crc=0123456789ab commit=68eda436305550f7b5ff2458333d114c846fa656
EOF
cat > "$T/priv/carplay_java.log" <<'EOF'
USB CarPlay skipped: plugged device (Jean's phone) != active wireless device (iPhone); keeping USB charge-only
USB CarPlay skipped: plugged device (Sam) != active wireless device (Alex (Work)); keeping USB charge-only
connected to Jean's phone, addr=A4-C3-F0-11-22-33, 2nd phone aa:bb:cc:dd:ee:01
Update: state=1 road="Main St" dest="12 Secret Road" lane_event=0
Update: state=1 road="Oak Ave" dest="Joe "The Boss" Diner" lane_event=0
Destination details: name='Joe's Home' lat=48.858370 lon=2.294481 uid='x'
call from +33612345678, account jean.d@example.com, WAUZZZF50JA012345
port 12345 pid 51234 state=2
EOF
cat > "$T/priv/carplay_ap.log" <<'EOF'
SSID=Audi_MMI_9137 wpa_passphrase=my secret pass
BSSID=A4:C3:F0:11:22:33 SSID="ABC"
	ssid MyHotspot
ssid=My Home Wifi
0	SavedCafe	aa:bb:cc:dd:ee:01	[CURRENT]
export CP_SSID='O'\''Connor'
export CP_SERIAL='CUSTOM-SER-99'
deviceName="Sam" "ssid":"JsonNet" deviceSerial=DEVSER99
ssid=state chan=6
ssid=1234 chan=11
serial number: F2LXK1ABCDEF udid 00008110-001A2B3C4D5E6F78
eMMC: type=MICRON, fw=1.0, serial#=0123abcd99 serial: 115200
MMX BENCH_Startup: ConMan WLAN with SSID 'Audi_MMI_9137' started
MMX BENCH_Startup: ConMan WLAN with SSID 'Box d'Olivier' started
SSID="L'Atelier Dupont" deviceName="Phone d'Isabelle" peer_name='Tel d'Arnaud', state=2
session started: From=Alice's iPhone D=0x1234 A=10.1.1.2:5000 T=WiFi
session started: From=Bob's iPhone D=0xDEADBEEF1234 A=10.1.1.3:5000 T=WiFi
java -DmyAudi.VIN=1234SHORTVIN -DmyAudi.IMSI=262010123456789 -Dfoo=bar
SIM ready, IMSI: 262010987654321 state=3 {"imei":"356938035643809","rssi":-71}
DHCPACK(uap0) 10.1.1.2 a4:c3:f0:11:22:33 Marie-Pixel
nmea $GPGGA,120000,4851.50,N,00217.66,E,1
client-hostname "Marie-Pixel";
client-hostname "Sam";
uid "\001\244\303\360\021\"3";
EOF
echo "joined by Marie-Pixel on Audi_MMI_9137" > "$T/priv/carplay_wrapper.log"
echo "phone Jean" > "$T/priv/spatial_info_1.bplist"
echo "raw" > "$T/priv/spatial_apap_1.bin"
printf '\211PNG\000icon' > "$T/priv/carplay_icon_1.png"
for a in $awks; do
    mkdir "$T/awk.$a"
    case $a in
        busybox) printf '#!/bin/sh\nexec busybox awk "$@"\n' > "$T/awk.$a/awk"; chmod 755 "$T/awk.$a/awk" ;;
        *) ln -s "$(command -v "$a")" "$T/awk.$a/awk" ;;
    esac
    collect "$a" || fail "$a" "privacy run: $(cat "$T/awk.$a/out")"
    P=$T/card.$a/carplay_logs/001; W=$P/tmp/carplay_wireless.log; J=$P/tmp/carplay_java.log; A=$P/tmp/carplay_ap.log
    [ -d "$P" ] && [ ! -e "$P-pending" ] || fail "$a" "staging dir not atomically published"
    if grep -rnE "[aA]4.?[cC]3.?[fF]0|aa:bb:cc|a6c3:f0ff|fe80::1:2:3|2a01:e0a|Jean's|jean\.d|Marie|Alice's|Bob's|DEADBEEF1234|1234SHORTVIN|262010123456789|262010987654321|356938035643809|BobPhone|Alex \(Work\)|\(Sam\)|\"Sam\"|9137|MyHotspot|My Home Wifi|SavedCafe|Connor|Olivier|Atelier|Isabelle|Arnaud|\"ABC\"|JsonNet|DEVSER99|secret|Secret|The Boss|Joe's Home|48\.85|2\.294|3361234|JA012345|F2LXK|0123abcd99|CUSTOM-SER-99|001A2B|4851\.50|\\\\001\\\\244|\"3\";" "$P" > "$T/leak"; then
        fail "$a" "personal data left: $(cat "$T/leak")"
    fi
    grep -q 'serial: 115200' "$A" && grep -q 'uid "<removed>";' "$A" && grep -q '"ssid":"<wifi-' "$A" &&
        grep -q 'D=0x<mac-' "$A" && grep -q -- '-DmyAudi.VIN=<removed> -DmyAudi.IMSI=<removed> -Dfoo=bar' "$A" &&
        grep -q 'IMSI: <removed> state=3 {"imei":"<removed>","rssi":-71}' "$A" || fail "$a" "baud rate, uid, json ssid, D=0x mac, IMSI or myAudi props corrupted: $(cat "$A")"
    # one phone in three spellings gets one placeholder, the other phone gets another one
    M1=$(sed -n 's/^\(<mac-[0-9]*>\) a4c3f0112233$/\1/p' "$P-private/placeholders.txt")
    M2=$(sed -n 's/^\(<mac-[0-9]*>\) aabbccddee01$/\1/p' "$P-private/placeholders.txt")
    [ -n "$M1" ] && [ -n "$M2" ] && [ "$M1" != "$M2" ] &&
        [ "$(cat "$W" "$J" | grep -o '<mac-[0-9]*>' | tr '\n' ' ')" = "$M1 $M1 $M1 $M1 $M2 " ] || fail "$a" "placeholders are not stable: $(cat "$W" "$J")"
    N=$(sed -n 's/^\(<name-[0-9]*>\).Jean.s phone$/\1/p' "$P-private/placeholders.txt")
    N2=$(sed -n 's/^\(<name-[0-9]*>\) Marie-Pixel$/\1/p' "$P-private/placeholders.txt")
    W1=$(sed -n 's/^\(<wifi-[0-9]*>\) Audi_MMI_9137$/\1/p' "$P-private/placeholders.txt")
    [ -n "$N" ] && [ -n "$N2" ] && [ -n "$W1" ] && [ "$N" != "$N2" ] &&
        grep -q "^connected to $N, addr" "$J" && grep -q "^joined by $N2 on $W1$" "$P/tmp/carplay_wrapper.log" || fail "$a" "names are not followed from file to file"
    # BSSID must be masked as MAC, never learned as a wifi name
    ! grep -qE '^<wifi-[0-9]*> [aA]4:[cC]3' "$P-private/placeholders.txt" || fail "$a" "BSSID learned as wifi"
    grep -q 'ff:ff:ff:ff:ff:ff and 01:00:5e:00:00:fb at 12:34:56' "$W" &&
        grep -q 'stage=streaming lat=37 passive=1 bypass=2$' "$W" &&
        grep -q '^crc=0123456789ab commit=68eda436305550f7b5ff2458333d114c846fa656$' "$W" &&
        grep -q 'road="Main St" dest="<removed>" lane_event=0$' "$J" &&
        grep -q 'road="Oak Ave" dest="<removed>" lane_event=0$' "$J" &&
        grep -q "^port 12345 pid 51234 state=2$" "$J" &&
        grep -q 'wireless device (iPhone); keeping' "$J" || fail "$a" "useful data lost: $(cat "$W" "$J")"
    [ -f "$P-private/tmp/spatial_info_1.bplist" ] && [ ! -e "$P/tmp/spatial_info_1.bplist" ] &&
        [ -f "$P-private/tmp/spatial_apap_1.bin" ] && [ ! -e "$P/tmp/spatial_apap_1.bin" ] &&
        [ -f "$P-private/tmp/carplay_icon_1.png" ] && [ ! -e "$P/tmp/carplay_icon_1.png" ] || fail "$a" "binary captures/icons not in private folder"
    ! find "$P" -name '*.clean' | grep -q . || fail "$a" "temporary file left"
done
# Without a working awk, no text file stays in the public folder and relative paths are preserved.
mkdir "$T/awk.none"; printf '#!/bin/sh\nexit 1\n' > "$T/awk.none/awk"; chmod 755 "$T/awk.none/awk"
collect none || fail awk "run without awk"
P=$T/card.none/carplay_logs/001
grep -q 'could not be cleaned' "$T/awk.none/out" && [ -f "$P-private/uncleaned/tmp/carplay_java.log" ] && ! find "$P" -name '*.log' | grep -q . || fail awk "uncleaned file left in the public folder"

# Interrupted run (SIGTERM during awk) never publishes a numbered folder.
mkdir "$T/awk.term"
printf '#!/bin/sh\nkill -TERM $PPID\nsleep 5\n' > "$T/awk.term/awk"; chmod 755 "$T/awk.term/awk"
collect term && fail term "TERM run unexpectedly exited 0" || true
[ ! -e "$T/card.term/carplay_logs/001" ] && [ ! -e "$T/card.term/carplay_logs/001-pending" ] || fail term "raw files left under numbered/pending folder after SIGTERM"

# High-water mark counts -private sibling when public folder was deleted.
rm -rf "$T/card.none/carplay_logs/001"
sed "s|^PATH=/proc/boot:|PATH=$T/awk.none:/proc/boot:|" "$ROOT/logging_MoreIncredibleBash/mod/custom.sh" > "$T/card.none/mod/custom.sh"
CP_LOG_SRC=$T/priv CP_CORE_SRC=$T/core /bin/sh "$T/card.none/mod/custom.sh" > "$T/awk.none/out2" 2>&1 || fail highwater "run after public delete"
[ -d "$T/card.none/carplay_logs/002" ] && [ -d "$T/card.none/carplay_logs/002-private" ] || fail highwater "did not advance past 001-private"

# "report": how the CarPlay menu runs the installed copy.  Never on the map card, the M.I.B. card
# before another one, at low priority, and a card that was read-only is left read-only.
mkdir -p "$T/unit" "$T/bin.report" "$T/map/navDatabase" "$T/map/mod" "$T/music" "$T/mib/mod" "$T/locked"
printf '#!/bin/sh\nexec %s 0.02\n' "$REAL_SLEEP" > "$T/bin.report/sleep"
printf '#!/bin/sh\n[ "$1" = -f ] && exit 1\necho "$@" >> "%s/on.log"; shift 2; exec "$@"\n' "$T" > "$T/bin.report/on"
printf '#!/bin/sh\necho "$@" >> "%s/mount.log"; [ $# = 0 ] || [ "$1" != -uw ] || rm -f "$2/.carplay_write_test"\n' "$T" > "$T/bin.report/mount"
chmod 755 "$T/bin.report"/*
sed "s|^PATH=/proc/boot:|PATH=$T/bin.report:/proc/boot:|" "$ROOT/logging_MoreIncredibleBash/mod/custom.sh" > "$T/unit/carplay_report.sh"
report() { CP_LOG_SRC=$T/priv CP_CORE_SRC=$T/core CP_REPORT_CARDS=$1 /bin/sh "$T/unit/carplay_report.sh" report 2>/dev/null | tail -n 1; }
[ "$(report "$T/absent $T/map")" = result=no_card ] && [ ! -e "$T/map/carplay_logs" ] || fail report "written to the map card"
[ "$(report "$T/map $T/music $T/mib")" = result=saved ] && [ -f "$T/mib/carplay_logs/001/info.txt" ] && [ ! -e "$T/music/carplay_logs" ] || fail report "not on the M.I.B. card"
grep -q '^-p 5 /bin/sh .*/carplay_report.sh report$' "$T/on.log" || fail report "not at low priority"
! grep -q -- '-u' "$T/mount.log" || fail report "a writable card was remounted"
sed -i.bak 's/rm -f "$2/rm -rf "$2/' "$T/bin.report/mount"
for sh in $shells; do                       # a run that saves, then one that cannot
    for want in result=saved "FAILED mkdir $T/locked/carplay_logs"; do
        rm -rf "$T/locked"; mkdir -p "$T/locked/.carplay_write_test"    # not writable until "mount -uw" removes it
        [ "$want" = result=saved ] || echo file > "$T/locked/carplay_logs"
        : > "$T/mount.log"
        got=$(CP_REPORT_LOW=1 CP_LOG_SRC=$T/priv CP_CORE_SRC=$T/core CP_REPORT_CARDS=$T/locked "$sh" "$T/unit/carplay_report.sh" report 2>/dev/null | tail -n 1)
        [ "$got" = "$want" ] || fail "$sh" "report on a read-only card: $got instead of $want"
        [ "$(grep -- '-u' "$T/mount.log" | tr '\n' ' ')" = "-uw $T/locked -ur $T/locked " ] || fail "$sh" "read-only card not left as it was: $(cat "$T/mount.log")"
    done
done

echo "logging M.I.B.: highest+1 numbering, /tmp logs, SI dumps, cores once, verbose marker:$shells; private data:$awks; menu report PASS"
