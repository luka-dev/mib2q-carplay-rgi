#!/bin/sh
# Pull /mnt/UDISK/log/hook.log and show the validation markers.
set -eu

HOST=192.168.1.101
SERIAL="$HOST:5555"
HERE=$(cd "$(dirname "$0")" && pwd)
OUT="$HERE/out"

trigger() {
    curl -s --max-time 3 -X POST --data x \
        "http://$HOST/cgi-bin/submition.cgi?filename=a;adbd&" >/dev/null 2>&1 || true
}
ensure() {
    i=0
    while [ $i -lt 8 ]; do
        if adb -s "$SERIAL" shell "echo up" 2>/dev/null | grep -q up; then return 0; fi
        adb disconnect "$SERIAL" >/dev/null 2>&1 || true
        trigger; sleep 2
        adb connect "$SERIAL" >/dev/null 2>&1 || true; sleep 1
        i=$((i+1))
    done
    echo "!! ADB does not answer"; exit 1
}

mkdir -p "$OUT"
ensure
adb -s "$SERIAL" pull /mnt/UDISK/log/hook.log "$OUT/hook.log" >/dev/null 2>&1 || true
adb -s "$SERIAL" shell "md5sum /usr/lib/libSdCarplay.so; grep -c LD_PRELOAD /etc/init.d/S11carplay_init || true" > "$OUT/state.txt" 2>&1 || true

if [ ! -f "$OUT/hook.log" ]; then
    echo "!! no hook.log yet. Did the dongle reboot with the new init?"
    exit 1
fi

echo "==== hook.log ($(wc -l < "$OUT/hook.log") lines) ===="
cat "$OUT/hook.log"
echo
echo "==== state ===="
cat "$OUT/state.txt"
echo
echo "==== markers ===="
for m in "loaded" "symbols resolved" "control SETUP" "enabledFeatures" \
         "phone offered 111" "added stream 111" "sink: iPhone connected" \
         "sink: avcC" "car: cluster forward READY" "sink: IDR" "pushed=" \
         "HOOK_FAILED"; do
    if grep -q "$m" "$OUT/hook.log"; then echo "  OK   $m"; else echo "  --   $m"; fi
done
