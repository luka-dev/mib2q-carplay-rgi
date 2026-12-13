#!/bin/sh
# M.I.B. -> Advanced Settings -> Run Custom Script: READ-ONLY dump of how the head unit
# feeds the instrument cluster (DisplayManager displays/contexts/displayables, cluster
# screenshot, video encoder, cluster map coding).  Made for cars WITHOUT a Virtual Cockpit
# whose analog cluster shows the stock navigation map ("Top-Kombi", map as H.264 over MOST),
# so the CarPlay cluster map can be adapted to that screen.  Works on any MHI2Q.
# QNX 6.5 /bin/sh is ksh (pdksh) - this script stays inside its portable subset.
#
# Nothing on the unit is changed: no file under /mnt/app or /mnt/system is written, no
# coding / persistence / EEPROM write, no service of the unit is started or stopped.  dmdt is used
# only with gs/gd/gc (print) and ts (screenshot to a temporary file in /tmp, which is RAM,
# removed after it is copied).  Never with dc/sc/sb/dm, which change the displays.
# Every command has a time limit, so a hung debug query cannot hold the script.
#
# Each run writes <card>/cluster_dump/NNN/ (001, 002, ...).  Run it in these situations:
#   1. stock navigation with a route, the cluster showing the map
#   2. CarPlay (USB) connected and a CarPlay map app open on the centre screen
# Copyright (c) 2026 LuKa (@LuKa_dev)
set -u
PATH=/proc/boot:/bin:/usr/bin:/usr/sbin:/sbin:/mnt/app/armle/bin:/mnt/app/armle/usr/bin:/mnt/app/armle/sbin:/mnt/app/armle/usr/sbin
export PATH
unset LD_PRELOAD

case $0 in */*) D=${0%/*} ;; *) D=. ;; esac
D=$(cd "$D" && pwd) || exit 1

# The DisplayManager and the video encoder run on the MMX.  Forward a manual RCC launch.
if [ ! -d /mnt/app/eso/hmi/lsd ] && [ -d /net/mmx/mnt/app/eso/hmi/lsd ]; then
    exec on -f mmx /bin/sh "$D/custom.sh" ${1+"$@"}
fi

ROOTFS=${CD_ROOT:-}                     # host test only: prefix for the unit's file system
TMPD=${CD_TMP:-/tmp}                    # host test only
DMDT=${CD_DMDT:-/eso/bin/apps/dmdt}
[ -x "$DMDT" ] || DMDT=$ROOTFS/mnt/app/eso/bin/apps/dmdt
PREADER=${CD_PREADER:-/eso/bin/dumb_persistence_reader}
[ -x "$PREADER" ] || PREADER=$ROOTFS/mnt/app/eso/bin/dumb_persistence_reader
LIMIT=${CD_LIMIT:-15}                   # seconds per command
CARD=${D%/mod}                          # this script sits in <card>/mod/

# The card may be mounted read-only: remount the mount point that holds it.
can_write() { : > "$1/.cluster_write_test" 2>/dev/null && rm -f "$1/.cluster_write_test"; }
if ! can_write "$CARD"; then
    for m in "$CARD" /fs/sda0 /fs/sdb0 /fs/usb0_0 /net/mmx/fs/sda0 /net/mmx/fs/sdb0 /net/mmx/fs/usb0_0; do
        [ -d "$m/mod" ] || continue
        mount -uw "$m" 2>/dev/null
        can_write "$m" && { CARD=$m; break; }
    done
fi
can_write "$CARD" || { echo "FAILED: card at $CARD is not writable"; exit 1; }

BASE=$CARD/cluster_dump
mkdir -p "$BASE" || { echo "FAILED mkdir $BASE"; exit 1; }
last=0
for d in "$BASE"/*; do
    v=${d##*/}
    case $v in ''|*[!0-9]*) continue ;; esac
    while :; do case $v in 0?*) v=${v#0} ;; *) break ;; esac; done   # 008 is octal to ksh
    [ "$v" -gt "$last" ] && last=$v
done
n=$((last+1))
case $n in ?) NN=00$n ;; ??) NN=0$n ;; *) NN=$n ;; esac
OUT=$BASE/$NN
mkdir "$OUT" || { echo "FAILED mkdir $OUT"; exit 1; }
echo "custom.sh: saving the cluster dump to $OUT"

# run <file> <command...>: best effort with a time limit; output and errors into <file>.
run() {
    f=$OUT/$1; shift
    "$@" > "$f" 2>&1 &
    p=$!
    t=0
    stopped=0
    while kill -0 "$p" 2>/dev/null; do
        if [ "$t" -ge "$LIMIT" ]; then
            kill "$p" 2>/dev/null
            stopped=1
            echo "(stopped after ${LIMIT}s)" >> "$f"
            break
        fi
        sleep 1
        t=$((t+1))
    done
    wait "$p" 2>/dev/null
    rc=$?
    [ "$rc" -eq 0 ] || echo "(exit $rc)" >> "$f"
}

copy() {   # copy <file...>: whatever exists, into $OUT/files/
    for f in "$@"; do
        [ -f "$ROOTFS$f" ] || continue
        cp "$ROOTFS$f" "$OUT/files/$(echo "${f#/}" | tr / _)" 2>/dev/null
    done
}

HMI=$ROOTFS/mnt/app/eso/hmi
if [ -e "$HMI/enableKombiMapFPK" ]; then MAPMODE="FPK (LVDS cluster map, Virtual Cockpit)"
elif [ -e "$HMI/enableKombiMapMOST" ]; then MAPMODE="MOST (cluster map over MOST, Top-Kombi)"
else MAPMODE="none (no cluster map, RGI-/MMI-Kombi)"
fi
{
    echo "save        $NN"
    echo "date        $(date 2>&1)"
    echo "clustermap  $MAPMODE"
    echo "card        $CARD"
    echo "script      $D/custom.sh"
} > "$OUT/info.txt"

# ---- DisplayManager: what is declared and what each display shows now (read-only) ----
run dmdt_gs.txt "$DMDT" gs
run dmdt_gd.txt "$DMDT" gd
run dmdt_gc.txt "$DMDT" gc

# ---- screenshots of each display the DM may have (0 = centre, 1/4 = cluster) ----
for id in 0 1 4; do
    png=$TMPD/cluster_dump_ts_$id.png
    rm -f "$png"
    run "dmdt_ts_$id.txt" "$DMDT" ts "$id" "$png"
    t=0
    while [ "$stopped" = 0 ] && [ ! -s "$png" ] && [ "$t" -lt 3 ]; do sleep 1; t=$((t+1)); done   # the DM writes it async
    if [ -s "$png" ]; then
        cp "$png" "$OUT/screen_$id.png" 2>/dev/null
        echo "saved screen_$id.png" >> "$OUT/dmdt_ts_$id.txt"
    fi
    rm -f "$png"
done

# ---- cluster coding and the processes that feed the cluster ----
run cluster_coding.txt "$PREADER" 0 3221356656
run hmi_ls.txt ls -la "$HMI"
run mlb_ls.txt ls -la /dev/mlb
run pidin_ar.txt pidin ar
run pidin_info.txt pidin info
run ves_args.txt pidin -p videoencoderservice arguments
run ves_mem.txt pidin -p videoencoderservice mem
run sloginfo.txt sloginfo
run tmp_ls.txt ls -la "$TMPD/"

mkdir "$OUT/files"
copy /mnt/app/eso/hmi/version.properties \
     /mnt/app/eso/hmi/TTVersion.properties \
     /mnt/system/etc/eso/production/displaymanager.json \
     /mnt/system/etc/eso/presets/displaymanager.json \
     /mnt/system/etc/eso/production/videoencoderservice.json \
     /mnt/system/etc/eso/presets/videoencoderservice.json \
     /mnt/system/etc/eso/production/videoovermost.json \
     /mnt/system/etc/eso/production/dio_manager.json

sync
echo "DONE: $OUT"
echo "Nothing on the unit was changed.  Run again in the next situation (stock nav map / CarPlay)."
