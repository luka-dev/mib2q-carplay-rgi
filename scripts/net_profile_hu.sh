#!/bin/sh
# Live CarPlay Wi-Fi & network bottleneck profiler for MHI2Q MU1316.
#
# Read-only diagnostics across every layer of the wireless CarPlay stack:
#   1. Marvell uap0 Wi-Fi (11n, aggrpriotbl, addbapara, sta_list RSSI/SNR, wmm, channel, coex)
#   2. PF ALTQ queue counters before/after (passed & dropped per queue!)
#   3. io-pkt TCP/UDP stack deltas (netstat -s retransmits, OOQ, buffer drops)
#   4. 1 Hz uap0 throughput/errors (netstat -I uap0 -b), socket Recv-Q/Send-Q (6030/6031/5000/6200)
#   5. Background 5 Hz ping RTT/jitter/loss to the connected iPhone on uap0
#   6. CPU/prio snapshot + CarPlay 110 stats / 111 pace / WMEDIA / WAUDIO log slice
#
# Usage:
#   From PC (SSH to HU, pulls results & runs tools/analyze_net_profile.py):
#     ./scripts/net_profile_hu.sh [duration_sec=25] [hu_host=root@100.127.17.86]
#   Directly on the HU:
#     sh /fs/tmpfs/net_profile_hu.sh --local [duration_sec=25] [outdir=/fs/tmpfs/net_profile]
set -eu

if [ "${1:-}" = "--local" ]; then
    DUR=${2:-25}
    OUT=${3:-/fs/tmpfs/net_profile}
    PATH=/proc/boot:/bin:/sbin:/usr/bin:/usr/sbin:/mnt/app/armle/sbin:/mnt/app/armle/bin:/mnt/app/armle/usr/sbin:/mnt/app/armle/usr/bin:$PATH
    export PATH
    rm -rf "$OUT"
    mkdir -p "$OUT"

    UAPUTL=/mnt/app/armle/sbin/uaputl
    [ -x "$UAPUTL" ] || UAPUTL=$(command -v uaputl 2>/dev/null || echo "")

    snap_wifi() {
        f=$1
        : > "$f"
        if [ -n "$UAPUTL" ]; then
            for cmd in "sys_cfg_channel" "sys_cfg_11n" "aggrpriotbl" "addbapara" "sys_cfg_wmm" "sys_cfg_tx_power" "sta_list" "coex_config"; do
                echo "=== uaputl $cmd ===" >> "$f"
                "$UAPUTL" -i uap0 $cmd >> "$f" 2>&1 || true
            done
        else
            echo "uaputl not found" >> "$f"
        fi
    }

    # Discover iPhone IP on uap0 subnet from ARP table (excluding our own uap0 IP).
    UAP_IP=$(ifconfig uap0 2>/dev/null | awk '/inet /{print $2; exit}')
    IPHONE_IP=$(arp -an 2>/dev/null | awk -v self="$UAP_IP" '
        /uap0/ {
            ip=$2; gsub(/[()]/, "", ip);
            if (ip != self && ip !~ /\.255$/ && ip != "") { print ip; exit }
        }')
    {
        echo "start_epoch=$(date +%s 2>/dev/null || echo 0)"
        echo "duration=$DUR"
        echo "uap_ip=${UAP_IP:-unknown}"
        echo "iphone_ip=${IPHONE_IP:-unknown}"
    } > "$OUT/meta.txt"

    echo "[net-profile] start dur=${DUR}s uap_ip=${UAP_IP:-?} iphone_ip=${IPHONE_IP:-?}"
    snap_wifi "$OUT/wifi_before.txt"
    pfctl -s queue -v > "$OUT/pf_before.txt" 2>&1 || true
    pfctl -s rules > "$OUT/pf_rules.txt" 2>&1 || true
    netstat -s > "$OUT/netstat_before.txt" 2>&1 || true
    ifconfig uap0 > "$OUT/ifconfig_uap0.txt" 2>&1 || true

    HOOK_LOG=/tmp/carplay_hook.log
    RENDER_LOG=/tmp/altscreen_render.log
    RENDER_LINE0=0
    [ -f "$RENDER_LOG" ] && RENDER_LINE0=$(wc -l < "$RENDER_LOG" 2>/dev/null || echo 0)
    W_LOG=/tmp/carplay_wireless.log
    HOOK_LINE0=0
    [ -f "$HOOK_LOG" ] && HOOK_LINE0=$(wc -l < "$HOOK_LOG" 2>/dev/null || echo 0)
    W_LINE0=0
    [ -f "$W_LOG" ] && W_LINE0=$(wc -l < "$W_LOG" 2>/dev/null || echo 0)

    PING_PID=""
    if [ -n "${IPHONE_IP:-}" ]; then
        PING_CNT=$((DUR * 5))
        ping -c "$PING_CNT" -i 0.2 "$IPHONE_IP" > "$OUT/ping_iphone.txt" 2>&1 &
        PING_PID=$!
    fi

    : > "$OUT/uap0_samples.txt"
    : > "$OUT/sock_samples.txt"
    : > "$OUT/cpu_samples.txt"
    i=0
    while [ "$i" -lt "$DUR" ]; do
        echo "=== SAMPLE $i $(date +%s 2>/dev/null || echo $i) ===" >> "$OUT/uap0_samples.txt"
        netstat -I uap0 -b >> "$OUT/uap0_samples.txt" 2>&1 || true
        echo "=== SAMPLE $i ===" >> "$OUT/sock_samples.txt"
        netstat -an 2>&1 | grep -E '(:6030|:6031|:5000|:6200|\.6030|\.6031|\.5000|\.6200)' >> "$OUT/sock_samples.txt" || true
        if [ $((i % 5)) -eq 0 ]; then
            echo "=== SAMPLE $i ===" >> "$OUT/cpu_samples.txt"
            pidin -F "%a %b %p %J %N" 2>&1 | grep -E 'dio_manager|io-pkt|altscreen_render|wireless-daemon|btstack' >> "$OUT/cpu_samples.txt" || true
        fi
        sleep 1
        i=$((i + 1))
    done

    if [ -n "$PING_PID" ]; then
        wait "$PING_PID" 2>/dev/null || true
    fi

    pfctl -s queue -v > "$OUT/pf_after.txt" 2>&1 || true
    netstat -s > "$OUT/netstat_after.txt" 2>&1 || true
    snap_wifi "$OUT/wifi_after.txt"

    if [ -f "$HOOK_LOG" ]; then
        tail -n "+$((HOOK_LINE0 + 1))" "$HOOK_LOG" 2>/dev/null | grep -E '110 stats|111 pace|111 sender|forward pace|WMEDIA|WAUDIO|screen|jitter' > "$OUT/media_logs.txt" || true
    fi
    if [ -f "$RENDER_LOG" ]; then
        tail -n "+$((RENDER_LINE0 + 1))" "$RENDER_LOG" 2>/dev/null | grep -E 'altscreen_render.* timing ' > "$OUT/altscreen_render.txt" || true
    fi
    if [ -f "$W_LOG" ]; then
        tail -n "+$((W_LINE0 + 1))" "$W_LOG" 2>/dev/null > "$OUT/wireless_logs.txt" || true
    fi
    # Grab touchpad trace if present too (bonus!)
    [ -f /tmp/carplay_pad_trace.csv ] && cp /tmp/carplay_pad_trace.csv "$OUT/carplay_pad_trace.csv" 2>/dev/null || true

    echo "[net-profile] done -> $OUT"
    exit 0
fi

# ---- Host wrapper: push script to HU, run profiler, pull results, analyze ----
DUR=${1:-25}
HOST=${2:-root@100.127.17.86}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
TS=$(date +%Y%m%d_%H%M%S)
LOCAL_OUT="$ROOT/build/net_profiles/net_profile_$TS"
mkdir -p "$LOCAL_OUT"

SSH_OPTS="-o ConnectTimeout=8 -o StrictHostKeyChecking=no"
ASKPASS_TMP=""
cleanup_askpass() { [ -n "$ASKPASS_TMP" ] && rm -f "$ASKPASS_TMP"; }
trap cleanup_askpass EXIT
if [ -n "${HU_PASS:-}" ]; then
    if command -v sshpass >/dev/null 2>&1; then
        SSH="sshpass -p $HU_PASS ssh $SSH_OPTS"
    else
        ASKPASS_TMP=$(mktemp)
        printf '#!/bin/sh\nprintf "%%s\\n" "$HU_PASS"\n' > "$ASKPASS_TMP"
        chmod 700 "$ASKPASS_TMP"
        export DISPLAY=none
        export SSH_ASKPASS="$ASKPASS_TMP"
        export SSH_ASKPASS_REQUIRE=force
        SSH="ssh $SSH_OPTS"
    fi
else
    SSH="ssh $SSH_OPTS"
fi

echo "=== Pushing profiler to $HOST (${DUR}s window) ==="
$SSH "$HOST" 'cat > /fs/tmpfs/net_profile_hu.sh && chmod 755 /fs/tmpfs/net_profile_hu.sh' < "$0"
$SSH "$HOST" "sh /fs/tmpfs/net_profile_hu.sh --local $DUR /fs/tmpfs/net_profile_out"
echo "=== Pulling profile to $LOCAL_OUT ==="
$SSH "$HOST" 'PATH=/mnt/app/armle/usr/bin:/usr/bin:/bin tar -C /fs/tmpfs/net_profile_out -cf - .' | tar -C "$LOCAL_OUT" -xf -
echo "=== Analyzing $LOCAL_OUT ==="
python3 "$ROOT/tools/analyze_net_profile.py" "$LOCAL_OUT"
if [ -f "$LOCAL_OUT/carplay_pad_trace.csv" ]; then
    python3 "$ROOT/tools/plot_pad_trace.py" "$LOCAL_OUT/carplay_pad_trace.csv" "$LOCAL_OUT/pad_trace.svg"
fi
