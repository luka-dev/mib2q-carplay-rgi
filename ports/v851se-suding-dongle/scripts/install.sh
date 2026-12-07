#!/bin/sh
# Install the CarPlay Virtual Cockpit relay on the dongle.
#
#   1. 1-byte libSdCarplay patch (keep the cluster display in /info)
#   2. /mnt/UDISK/lib/libhook.so (LD_PRELOAD relay)
#   3. /etc/init.d/S11carplay_init with the preload + a load-failure fallback
#
# The device is rooted through the update CGI (command injection); adbd is
# fragile, so every step re-triggers it and retries.
#
# Usage:  sh install.sh
# Revert: sh rollback.sh
set -eu

HOST=192.168.1.101
SERIAL="$HOST:5555"
HERE=$(cd "$(dirname "$0")" && pwd)
DEV_LIB=/usr/lib/libSdCarplay.so
DEV_BAK=/mnt/UDISK/libSdCarplay.so.orig
DEV_INIT=/etc/init.d/S11carplay_init
DEV_INIT_BAK=/mnt/UDISK/S11carplay_init.orig
STOCK_MD5=9db6ab705e00a82cdbf07ae852458795
PATCHED_MD5=8474cc18822c04e1786d6c8131d6dde5

[ -f "$HERE/patched/libSdCarplay.so" ] || { echo "!! missing $HERE/patched/libSdCarplay.so"; exit 1; }
[ -f "$HERE/patched/S11carplay_init" ] || { echo "!! missing $HERE/patched/S11carplay_init"; exit 1; }
[ -f "$HERE/out/libhook.so" ] || { echo "!! missing $HERE/out/libhook.so (run ./build.sh)"; exit 1; }

trigger() {
    curl -s --max-time 3 -X POST --data x \
        "http://$HOST/cgi-bin/submition.cgi?filename=a;adbd&" >/dev/null 2>&1 || true
}
ensure() {
    i=0
    while [ $i -lt 8 ]; do
        if adb -s "$SERIAL" shell "echo up" 2>/dev/null | grep -q up; then return 0; fi
        adb disconnect "$SERIAL" >/dev/null 2>&1 || true
        trigger
        sleep 2
        adb connect "$SERIAL" >/dev/null 2>&1 || true
        sleep 1
        i=$((i+1))
    done
    echo "!! ADB does not answer. Is the Mac on the dongle Wi-Fi (192.168.1.x)?"
    exit 1
}
run()   { ensure; adb -s "$SERIAL" shell "$1"; }
push()  {
    ensure
    i=0
    while [ $i -lt 3 ]; do
        if adb -s "$SERIAL" push "$1" "$2" 2>&1 | grep -qiE 'pushed|bytes'; then return 0; fi
        sleep 1; i=$((i+1))
    done
    echo "!! push failed: $1"; exit 1
}

ping -c1 -t2 "$HOST" >/dev/null 2>&1 || {
    echo "!! Cannot reach $HOST. Connect the Mac to the dongle's Wi-Fi first."
    exit 1
}

echo ">> device library state"
CUR_MD5=$(run "md5sum $DEV_LIB 2>/dev/null | cut -d' ' -f1" | tr -d '\r')
echo "   $DEV_LIB md5=$CUR_MD5"
case "$CUR_MD5" in
    "$STOCK_MD5")   echo "   stock -> will patch" ;;
    "$PATCHED_MD5") echo "   already patched" ;;
    *) echo "!! unexpected md5; refusing to touch the device (use rollback.sh to restore)"
       exit 1 ;;
esac

echo ">> 1/4 back up the stock library on the device (once)"
if [ "$CUR_MD5" = "$STOCK_MD5" ]; then
    run "[ -f $DEV_BAK ] || cp $DEV_LIB $DEV_BAK"
else
    # device is already patched: make sure the backup is really stock
    if ! run "[ -f $DEV_BAK ] && md5sum $DEV_BAK | grep -q $STOCK_MD5 && echo yes" | grep -q yes; then
        push "$HERE/stock/libSdCarplay.so" "$DEV_BAK"
    fi
fi
run "ls -l $DEV_BAK; md5sum $DEV_BAK"

if [ "$CUR_MD5" != "$PATCHED_MD5" ]; then
    echo ">> 2/4 push the 1-byte patched libSdCarplay.so"
    push "$HERE/patched/libSdCarplay.so" "$DEV_LIB"
    NEW_MD5=$(run "md5sum $DEV_LIB | cut -d' ' -f1" | tr -d '\r')
    [ "$NEW_MD5" = "$PATCHED_MD5" ] || { echo "!! post-patch md5=$NEW_MD5"; exit 1; }
else
    echo ">> 2/4 library already patched"
fi

echo ">> 3/4 relay library + musl libc symlink"
run "mkdir -p /mnt/UDISK/lib /mnt/UDISK/log"
run "ln -sf /lib/ld-musl-armhf.so.1 /mnt/UDISK/lib/libc.so; ls -l /mnt/UDISK/lib/libc.so"
push "$HERE/out/libhook.so" /mnt/UDISK/lib/libhook.so
run "chmod 755 /mnt/UDISK/lib/libhook.so; ls -l /mnt/UDISK/lib/libhook.so"

echo ">> preflight: does the preload library really load?"
run "echo -n > /mnt/UDISK/log/hook.log"
run "LD_LIBRARY_PATH=/mnt/UDISK/lib LD_PRELOAD=/mnt/UDISK/lib/libhook.so /bin/busybox true" || true
if run "grep -q 'loaded (pid=' /mnt/UDISK/log/hook.log && echo HOOK_LOAD_OK" | grep -q HOOK_LOAD_OK; then
    echo "   preload OK (hook constructor ran)"
else
    echo "!! preload did not run; leaving the init untouched (device stays stock)"
    exit 1
fi

echo ">> 4/4 install the init script (with automatic stock fallback)"
if run "grep -q LD_PRELOAD $DEV_INIT && echo hooked" | grep -q hooked; then
    # already hooked: back up the PC stock script, not the hooked one
    push "$HERE/stock/S11carplay_init" "$DEV_INIT_BAK"
else
    run "[ -f $DEV_INIT_BAK ] || cp $DEV_INIT $DEV_INIT_BAK"
fi
push "$HERE/patched/S11carplay_init" "$DEV_INIT"
run "chmod 755 $DEV_INIT; echo -n > /mnt/UDISK/log/hook.log; sync"
run "grep -n 'LD_PRELOAD' $DEV_INIT || true"

echo
echo "OK. Reboot the dongle (unplug/replug) and connect the iPhone."
echo "Then run:  sh verify.sh   (pulls /mnt/UDISK/log/hook.log)"
echo "Rollback:  sh rollback.sh"
