#!/bin/bash
# Run from a checkout with JAVA8_HOME set. No stock HMI or network required.
set -euo pipefail
cd "$(dirname "$0")/.."
. scripts/java_env.sh
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
"$JAVA8_HOME/bin/javac" -extdirs "" -encoding UTF-8 -source 1.4 -target 1.4 \
    -d "$tmp" -sourcepath java_patch tests/PinchQueueTest.java
cc -std=c99 -D_DEFAULT_SOURCE -DENABLE_LOGGING=0 -fsanitize=address,undefined \
    tests/cursor_pinch_test.c -o "$tmp/hid" -lpthread
"$tmp/hid"
failed=0
for sample in 9 32 33 42 mixed heartbeat flood release audio reconnect state_protected state_boundaries stale_token continuous_switch; do
    "$JAVA8_HOME/bin/java" -cp "$tmp" com.luka.carplay.input.PinchQueueTest "$sample" "$tmp/$sample" || failed=1
    case "$sample" in
        audio|release|state_protected|state_boundaries|stale_token|continuous_switch) ;; # Verified directly in PinchQueueTest or uses rotated token.
        *) "$tmp/hid" "$tmp/$sample" || failed=1 ;;
    esac
done
exit "$failed"
