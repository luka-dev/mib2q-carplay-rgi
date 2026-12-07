#!/bin/sh
# SOLO el parche de 1 byte en libSdCarplay.so (no toca el init ni instala el relay).
# Deja el /info con las 2 pantallas para que el iPhone vea el Virtual Cockpit.
set -eu
HOST=192.168.1.101
SERIAL="$HOST:5555"
HERE=$(cd "$(dirname "$0")" && pwd)
DEV_LIB=/usr/lib/libSdCarplay.so
DEV_BAK=/mnt/UDISK/libSdCarplay.so.orig
STOCK_MD5=9db6ab705e00a82cdbf07ae852458795
PATCHED_MD5=8474cc18822c04e1786d6c8131d6dde5

trigger() { curl -s --max-time 3 -X POST --data x "http://$HOST/cgi-bin/submition.cgi?filename=a;adbd&" >/dev/null 2>&1 || true; }
ensure() {
  i=0
  while [ $i -lt 8 ]; do
    adb -s "$SERIAL" shell "echo up" 2>/dev/null | grep -q up && return 0
    adb disconnect "$SERIAL" >/dev/null 2>&1 || true
    trigger; sleep 2; adb connect "$SERIAL" >/dev/null 2>&1 || true; sleep 1
    i=$((i+1))
  done
  echo "!! ADB no responde: conectá la Mac al Wi-Fi del dongle (192.168.1.x)"; exit 1
}
run() { ensure; adb -s "$SERIAL" shell "$1"; }
push() { ensure; adb -s "$SERIAL" push "$1" "$2"; }

[ -f "$HERE/patched/libSdCarplay.so" ] || { echo "!! falta patched/libSdCarplay.so"; exit 1; }
ping -c1 -t2 "$HOST" >/dev/null 2>&1 || { echo "!! no llego a $HOST"; exit 1; }

MD5=$(run "md5sum $DEV_LIB | cut -d' ' -f1" | tr -d '\r')
echo ">> actual: $MD5"
[ "$MD5" = "$STOCK_MD5" ] || { echo "!! la lib del dongle no es la stock esperada; no toco nada"; exit 1; }

echo ">> backup en $DEV_BAK"
run "[ -f $DEV_BAK ] || cp $DEV_LIB $DEV_BAK; md5sum $DEV_BAK"

echo ">> subiendo el parche"
push "$HERE/patched/libSdCarplay.so" "$DEV_LIB"
NEW=$(run "md5sum $DEV_LIB | cut -d' ' -f1" | tr -d '\r')
echo ">> después: $NEW"
[ "$NEW" = "$PATCHED_MD5" ] || { echo "!! el push no quedó; restauro"; run "cp $DEV_BAK $DEV_LIB"; exit 1; }
run "sync"
echo "OK. Reiniciá el dongle (desenchufar/enchufar)."
echo "Revertir: cp $DEV_BAK $DEV_LIB  (o sh rollback.sh)"
