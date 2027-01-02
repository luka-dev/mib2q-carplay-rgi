#!/bin/sh
# The upmix for the unit's own media player: the library against a fake
# libasound, and the start/crash rules.
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd); cd "$ROOT"
CC=${CC:-cc}
OUT=$(mktemp -d); trap 'rm -rf "$OUT"' EXIT
fail() { echo "FAIL: $*"; exit 1; }

# ---- the library
mkdir "$OUT/hooks"
cp models/scene-masknet-v2/scene_masknet_v2.bin "$OUT/hooks/"
sed 's/^export AUDIO_AMP_MODE=.*/export AUDIO_AMP_MODE=external_512/' \
    deploy/smartphone_integrator/carplay.env > "$OUT/hooks/carplay.env"
. scripts/apac_flags.sh
DSP=; for f in $UPMIX_DSP_SRCS; do DSP="$DSP hook/$f"; done
$CC -std=gnu99 -D_GNU_SOURCE -O2 -g -Wall -Wextra -Werror ${SANITIZE:-} -Ihook -isystem tests/mocks \
    "-DUSB_UPMIX_HOOKS=\"$OUT/hooks/\"" tests/usb_upmix_test.c $DSP -lm -lpthread -ldl -o "$OUT/lib"
"$OUT/lib"

# ---- the start check, preloaded into a stand-in for media
cat > "$OUT/media.c" <<'M'
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
int main(int argc, char **argv)
{
    int *stock = dlsym(RTLD_DEFAULT, "usb_upmix_stock");
    printf("%s %d %s %s\n", stock ? *stock ? "passthrough" : "upmix" : "stock", argc, argv[0],
           getenv("LD_PRELOAD") ? "leaked" : "clean");
    return 0;
}
M
$CC -std=gnu99 -D_GNU_SOURCE -O2 -Wall -Wextra -Werror "$OUT/media.c" -ldl -o "$OUT/media"
start_lib() { # output media
    $CC -std=gnu99 -O2 -fPIC -shared -Wall -Wextra -Werror "-DMEDIA_BIN=\"$2\"" \
        "-DUSB_UPMIX_STATE_FILE=\"$OUT/state\"" "-DUSB_UPMIX_STRIKE_FILE=\"$OUT/strikes\"" \
        "-DUSB_UPMIX_LOG_FILE=\"$OUT/log\"" "-DUSB_UPMIX_WHY_FILE=\"$OUT/why\"" \
        hook/usb_upmix/usb_upmix_start.c -o "$1"
}
start_lib "$OUT/start.so" "$OUT/media"
expect() { # wanted description [reason in the note that survives the drive]
    rm -f "$OUT/why"
    got=$(LD_PRELOAD="${LIB:-$OUT/start.so}" "$OUT/media" 2>/dev/null)
    [ "$got" = "$1 1 $OUT/media clean" ] || fail "start, $2: got '$got'"
    if [ "$1" = upmix ]; then [ ! -e "$OUT/why" ] || fail "start, $2: noted a stock start"
    else grep -q "^stock start: ${3:-.}" "$OUT/why" || fail "start, $2: reason '$(cat "$OUT/why")'"; fi
}
boot() { rm -f "$OUT/state"; }
strikes() { wc -c < "$OUT/strikes" | tr -d ' '; }
expect upmix "first start"
[ "$(cat "$OUT/state")" = "s 1" ] || fail "state after first start"
grep -q "^loaded into media" "$OUT/log" || fail "nothing logged"
expect stock "died before answering" "media died"
expect stock "stays stock for this boot" "off for this drive"
[ "$(strikes)" = 1 ] || fail "one strike"
boot; expect upmix "next boot"
echo "i 1" > "$OUT/state"; expect upmix "a clean restart"
[ "$(cat "$OUT/state")" = "s 2" ] || fail "launch count"
echo "a 2" > "$OUT/state"; expect stock "died while upmixing" "media died"
[ "$(strikes)" = 2 ] || fail "two strikes"
boot; expect upmix "boot after two strikes"
echo "i 3" > "$OUT/state"; expect stock "restart loop" "media keeps restarting"
[ "$(strikes)" = 2 ] || fail "a restart loop is not a strike"
boot; expect upmix "boot"; expect stock "third crash" "media died"; boot
expect stock "off after three strikes" "off after repeated"
rm -f "$OUT/strikes"; boot
echo garbage > "$OUT/state"; expect stock "unreadable state" "state unreadable"; boot
mkdir "$OUT/state"; expect stock "state file cannot be written" "state "; rmdir "$OUT/state"
start_lib "$OUT/noexec.so" "$OUT/none"
echo garbage > "$OUT/state"; LIB=$OUT/noexec.so expect passthrough "media cannot be started again" "state unreadable"
echo "usb_upmix_start: all checks passed"
