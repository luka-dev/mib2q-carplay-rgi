#!/bin/bash
# Build the standalone MU1316 candidate and exercise its Java and firmware ABI.
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
. "$root/scripts/java_env.sh"
bash "$root/scripts/build_java.sh" --touch-cursor
jar="$root/build/touch-cursor/carplay_hook.jar"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
"$JAVA8_HOME/bin/javac" -extdirs "" -cp "$jar" -d "$tmp" "$root/tests/PadGesturesTest.java" "$root/tests/TouchpadControllerTest.java"
"$JAVA8_HOME/bin/java" -cp "$tmp:$jar" PadGesturesTest
"$JAVA8_HOME/bin/java" -cp "$tmp:$jar" TouchpadControllerTest
cursor_cp="$jar:$root/java_stock/US_MU1316_lsd.jar:$OSGI_CP"
"$JAVA8_HOME/bin/javac" -extdirs "" -cp "$cursor_cp" -d "$tmp" "$root/tests/CursorClickTest.java"
"$JAVA8_HOME/bin/java" -Xverify:none -cp "$tmp:$cursor_cp" CursorClickTest
cc -std=c99 -D_DEFAULT_SOURCE -DENABLE_LOGGING=0 -fsanitize=address,undefined \
    "$root/tests/cursor_pinch_test.c" -o "$tmp/pinch-test" -lpthread
"$tmp/pinch-test"
cc -std=c99 -D_DEFAULT_SOURCE -DENABLE_LOGGING=0 -fsanitize=address,undefined \
    "$root/tests/cursor_overlay_test.c" -o "$tmp/overlay-test" -lpthread -lm
"$tmp/overlay-test"
cc -std=c99 -D_DEFAULT_SOURCE -DENABLE_LOGGING=0 -fsanitize=address,undefined \
    "$root/tests/cursor_magnet_test.c" -o "$tmp/magnet-test"
if [ -f "$root/build/mhi2q-lab/proof-frames/interactive/main-before.png" ] && [ -f "$root/build/mhi2q-lab/proof-frames/interactive/main-after-touch.png" ]; then
    python3 -c "
from PIL import Image
for src, dst in [
    ('$root/build/mhi2q-lab/proof-frames/interactive/main-before.png', '$tmp/home.rgba'),
    ('$root/build/mhi2q-lab/proof-frames/interactive/main-after-touch.png', '$tmp/maps.rgba'),
]:
    open(dst, 'wb').write(Image.open(src).convert('RGBA').resize((256, 120), Image.Resampling.BILINEAR).tobytes())
"
    "$tmp/magnet-test" "$tmp/home.rgba" "$tmp/maps.rgba"
else
    "$tmp/magnet-test"
fi
if [ -n "${MU1316_AIRPLAY:-}" ]; then
    python3 "$root/tests/test_cursor_firmware_hid.py" "$MU1316_AIRPLAY"
fi
java_need_jxe2jar test_touch_cursor
"$JAVA8_HOME/bin/javac" -extdirs "" -cp "$ASM_CP" -d "$tmp" "$root/tests/JavaStockLinkageAudit.java"
for stock in MU1316-final.jar MU1316-combined.jar; do
    "$JAVA8_HOME/bin/java" -Xmx1g -cp "$tmp:$ASM_CP" JavaStockLinkageAudit "$jar" \
        "$JXE2JAR/out/$stock" "$JXE2JAR/libs/jcl/MHI2Q_US_AUG22_P5087_MU1316/jcl.jar" \
        "$root/toolchain/java/org.osgi.framework-1.10.0.jar" "$root/toolchain/java/org.osgi.util.tracker-1.5.4.jar"
done
