#!/bin/bash
# Called by build.sh after dependency verification.
set -euo pipefail
mono=$2
out=$3
flags=(-O2 -std=c99 -Wall -Wextra -Werror -I"$mono" -I"$mono/optional")
sources=(main.c manager.c platform.c media.c http.c digest.c package.c
         "$mono/monocypher.c" "$mono/optional/monocypher-ed25519.c")
if [ "$1" = qnx ]; then
    cc=arm-unknown-nto-qnx6.5.0eabi-gcc
    flags+=(-D_QNX_SOURCE -fstack-protector-strong)
    libdir=$QNX_TARGET/armle-v7/usr/lib
    libs=("$libdir/libcrypto.a" "$libdir/libz.a" -lsocket)
elif [ "$1" = host ]; then
    cc=${CC:-cc}
    ssl=${OPENSSL_DIR:-/opt/homebrew/opt/openssl@3}
    flags+=(-D_DARWIN_C_SOURCE -I"$ssl/include")
    libs=(-L"$ssl/lib" -lcrypto -lz -pthread)
    if [ -n "${SANITIZE:-}" ]; then
        flags+=(-O1 -g -fno-omit-frame-pointer "-fsanitize=$SANITIZE" -fno-sanitize-recover=all)
    fi
else
    exit 2
fi
"$cc" "${flags[@]}" -DUPDATE_PROBE "${sources[@]}" "${libs[@]}" -o "$out/probe"
"$cc" "${flags[@]}" "${sources[@]}" transaction.c "${libs[@]}" -o "$out/shadow"
if [ "$1" = host ]; then
    "$cc" "${flags[@]}" test_http.c http.c -o "$out/test_http"
    "$cc" "${flags[@]}" -DTX_TEST test_transaction.c transaction.c digest.c "${libs[@]}" -o "$out/test_transaction"
    "$cc" "${flags[@]}" test_media.c media.c -o "$out/test_media"
else
    for target in probe shadow; do
        arm-unknown-nto-qnx6.5.0eabi-readelf -h -l -d "$out/$target"
    done
fi
