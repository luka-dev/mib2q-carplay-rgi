#!/bin/bash
# libcarplay_usb_upmix.so (preloaded into the unit's media player) -> build/wireless/.
# Same toolchain and DSP flags as the CarPlay hook, so the two sound the same.
set -euo pipefail
D="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
P="$(cd "$D/.." && pwd)"
. "$D/qnx_toolchain.sh"
. "$D/apac_flags.sh"
OUTDIR_REL="${OUTDIR_REL:-build/wireless}"
IMG="qnx65-armv7-toolchain:$(resolve_qnx_toolchain_variant)"
mkdir -p "$P/$OUTDIR_REL"
USER_ARGS=(); U="$(resolve_docker_build_user)"; [ -z "$U" ] || USER_ARGS=(--user "$U")
echo "=== USB upmix (Docker $IMG) -> $OUTDIR_REL ==="
docker run --rm --platform=linux/amd64 ${USER_ARGS[@]+"${USER_ARGS[@]}"} -v "$P":/src "$IMG" bash -c '
  set -e
  export PATH=/opt/qnx650/host/linux/x86/usr/bin:$PATH
  export QNX_HOST=/opt/qnx650/host/linux/x86 QNX_TARGET=/opt/qnx650/target/qnx6
  T=arm-unknown-nto-qnx6.5.0eabi
  O=/tmp/usbobj; mkdir -p $O; OUT=/src/'"$OUTDIR_REL"'
  F="-D__QNX__ -mfpu=neon -mfloat-abi=softfp -fPIC -O2 -std=gnu99 -Wall -Wextra -fvisibility=hidden -fdata-sections -ffunction-sections -I/src/hook"
  cd /src/hook
  for f in '"$UPMIX_DSP_SRCS"'; do
      $T-gcc $F '"$UPMIX_DSP_CFLAGS"' -c $f -o $O/$(basename $f .c).o &
  done
  wait
  $T-gcc $F -Werror -shared usb_upmix/usb_upmix.c usb_upmix/usb_upmix_start.c $O/*.o -o $OUT/libcarplay_usb_upmix.so \
      -Wl,--gc-sections -Wl,-soname,libcarplay_usb_upmix.so \
      -Wl,--version-script=usb_upmix/usb_upmix.exports.map -lm

  # media loads this at start: whatever it needs must be in media already.
  bad() { echo "REJECTED: $*"; rm -f $OUT/libcarplay_usb_upmix.so; exit 1; }
  L=$OUT/libcarplay_usb_upmix.so
  [ "$($T-nm $L | grep -ci emutls || true)" = 0 ] || bad "emutls"
  need=$($T-readelf -d $L | sed -n "s/.*NEEDED.*\[\(.*\)\]/\1/p" | sort | tr "\n" " ")
  for n in $need; do case $n in libc.so.3|libm.so.2|libgcc_s.so.1) ;; *) bad "needs $n" ;; esac; done
  sed -n "s/^ *\([a-z_]*\);$/\1/p" usb_upmix/usb_upmix.exports.map | sort > $O/want
  $T-nm -D --defined-only $L | awk "NF >= 3 { print \$3 }" | sort > $O/have
  diff -u $O/want $O/have || bad "exports differ from usb_upmix.exports.map"
  i=$($T-readelf -W -S $L | awk "\$2 == \".init_array\" { print \$6 }")
  [ "$i" = 000008 ] || bad ".init_array size=$i (expected 000008: the compiler and usb_upmix_start)"
  echo "  undefined: $($T-nm -D --undefined-only $L | awk "{ print \$NF }" | tr "\n" " ")"
  echo "  library needs: $need"
'
ls -l "$P/$OUTDIR_REL/libcarplay_usb_upmix.so"
