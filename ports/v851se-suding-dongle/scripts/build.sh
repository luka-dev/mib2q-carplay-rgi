#!/bin/sh
set -eu
cd "$(dirname "$0")"
mkdir -p build out
zig cc -target arm-linux-musleabihf -mcpu=cortex_a7 -marm \
  -shared -fPIC -Os -fno-stack-protector -fno-asynchronous-unwind-tables \
  -Wl,-soname,libhook.so \
  -o build/libhook.so src/hook.c -lpthread
if command -v arm-linux-musleabihf-strip >/dev/null 2>&1; then
  arm-linux-musleabihf-strip build/libhook.so
fi
cp build/libhook.so out/libhook.so
echo "built: $(wc -c < build/libhook.so) bytes  md5 $(md5 -q build/libhook.so 2>/dev/null || md5sum build/libhook.so | cut -d' ' -f1)"
