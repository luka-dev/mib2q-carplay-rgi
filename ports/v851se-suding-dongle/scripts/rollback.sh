#!/bin/sh
# Restore the dongle to stock firmware state.
#   - original libSdCarplay.so (from /mnt/UDISK backup, or the PC copy)
#   - original /etc/init.d/S11carplay_init
#   - removes the preload library
set -eu

HOST=192.168.1.101
SERIAL="$HOST:5555"
HERE=$(cd "$(dirname "$0")" && pwd)
DEV_LIB=/usr/lib/libSdCarplay.so
DEV_BAK=/mnt/UDISK/libSdCarplay.so.orig
DEV_INIT=/etc/init.d/S11carplay_init
DEV_INIT_BAK=/mnt/UDISK/S11carplay_init.orig
STOCK_MD5=9db6ab705e00a82cdbf07ae852458795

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
run()  { ensure; adb -s "$SERIAL" shell "$1"; }
push() { ensure; adb -s "$SERIAL" push "$1" "$2"; }

ping -c1 -t2 "$HOST" >/dev/null 2>&1 || { echo "!! cannot reach $HOST"; exit 1; }

echo ">> restore libSdCarplay.so"
if run "[ -f $DEV_BAK ] && echo yes" | grep -q yes; then
    run "cp $DEV_BAK $DEV_LIB"
else
    echo "   no device backup; pushing PC stock copy"
    push "$HERE/stock/libSdCarplay.so" "$DEV_LIB"
fi

echo ">> restore init script"
if run "[ -f $DEV_INIT_BAK ] && echo yes" | grep -q yes; then
    run "cp $DEV_INIT_BAK $DEV_INIT; chmod 755 $DEV_INIT"
else
    echo "   no device backup; pushing PC stock copy"
    push "$HERE/stock/S11carplay_init" "$DEV_INIT"
    run "chmod 755 $DEV_INIT"
fi

echo ">> remove relay library"
run "rm -f /mnt/UDISK/lib/libhook.so; sync"

echo ">> verify"
run "md5sum $DEV_LIB; grep -c LD_PRELOAD $DEV_INIT || true"
echo "OK. Reboot the dongle. Expected md5: $STOCK_MD5"
