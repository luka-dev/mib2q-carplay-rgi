#!/bin/sh
# Static sanity check of the deliverable (no device needed).
set -eu
cd "$(dirname "$0")"

STOCK_MD5=9db6ab705e00a82cdbf07ae852458795
PATCHED_MD5=8474cc18822c04e1786d6c8131d6dde5
CORE=../rootfs_sq/usr/lib/libCoreUtils.so
[ -f "$CORE" ] || CORE=../carplay_bins/usr/lib/libCoreUtils.so

fail=0
say() { printf '%-52s %s\n' "$1" "$2"; }

md5_of() { md5 -q "$1" 2>/dev/null || md5sum "$1" | cut -d' ' -f1; }

if [ "$(md5_of stock/libSdCarplay.so)" = "$STOCK_MD5" ]; then say "stock libSdCarplay md5" OK; else say "stock libSdCarplay md5" FAIL; fail=1; fi
if [ "$(md5_of patched/libSdCarplay.so)" = "$PATCHED_MD5" ]; then say "patched libSdCarplay md5" OK; else say "patched libSdCarplay md5" FAIL; fail=1; fi

if [ -f out/libhook.so ]; then
    say "libhook.so exists" OK
else
    say "libhook.so exists" "FAIL (run ./build.sh)"; fail=1
fi

if [ -f out/libhook.so ]; then
    for sym in AirPlayReceiverSessionSetup AirPlayCopyServerInfo; do
        if objdump -T out/libhook.so | grep -q " $sym\$"; then say "exports $sym" OK; else say "exports $sym" FAIL; fail=1; fi
    done
    needed=$(objdump -p out/libhook.so | awk '/NEEDED/{print $2}' | tr '\n' ' ')
    case "$needed" in
        "libc.so ") say "DT_NEEDED" "$needed" ;;
        *) say "DT_NEEDED" "unexpected: $needed"; fail=1 ;;
    esac
fi

# The three binaries the hook relies on must export the symbols it interposes.
for pair in \
    "../carplay_bins/usr/lib/libAirPlay.so:AirPlayReceiverSessionSetup" \
    "../carplay_bins/usr/lib/libAirPlay.so:AirPlayCopyServerInfo" \
    "../carplay_bins/usr/lib/libSdCarplay.so:gAirPlayClient" \
    "../carplay_bins/usr/lib/libSdCarplay.so:sessionAesKey" \
    "../carplay_bins/usr/lib/libSdCarplay.so:gPeerAddr" \
    "../carplay_bins/usr/lib/libSdCarplay.so:pairVerifySessionHomeKit" \
    "../carplay_bins/usr/lib/libSdCarplay.so:g_http_cseq"; do
    f=${pair%%:*}; s=${pair##*:}
    if objdump -T "$f" 2>/dev/null | grep -q " $s\$"; then say "export $s" OK; else say "export $s" FAIL; fail=1; fi
done

if [ -f "$CORE" ]; then
    for s in CFDictionaryGetInt64 CFDictionarySetInt64 CFDictionaryGetTypedValue \
             CFArrayEnsureCreatedAndAppend CFBinaryPlistV0Create CFBinaryPlistV0CreateWithData \
             kCFLDictionaryKeyCallBacksCFLTypes kCFLDictionaryValueCallBacksCFLTypes; do
        if objdump -T "$CORE" | grep -q " $s\$"; then say "core exports $s" OK; else say "core exports $s" FAIL; fail=1; fi
    done
else
    say "libCoreUtils.so" "SKIP (not extracted in this tree)"
fi


# rename patch sanity
if [ -f patched/sdsdk ]; then
    python3 - <<'PY'
d=open('patched/sdsdk','rb').read()
ok = d[0xc488:0xc48c] == bytes.fromhex('0000a0e1')
fmt = d[0xbe580:0xbe5b4]
ok2 = b'wifiManager ' in fmt and b'"%s"' in fmt
print("sdsdk suffix-NOP patch" + (" OK" if ok else " FAIL"))
print("sdsdk quoted wifiManager format" + (" OK" if ok2 else " FAIL"))
raise SystemExit(0 if (ok and ok2) else 1)
PY
else
    say "patched/sdsdk" "missing (rename script will not work)"
fi

if [ $fail -eq 0 ]; then echo "ALL STATIC CHECKS PASSED"; else echo "FAILURES"; exit 1; fi
