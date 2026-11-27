#!/bin/bash
# Real MU1316 resource policy, reactive properties and commands; fake physical HMI.
set -euo pipefail
PROJECT_DIR=$(cd "$(dirname "$0")/.." && pwd)
. "$PROJECT_DIR/scripts/java_env.sh"; TOOLS_DIR=$JXE2JAR
JDK="$JAVA8_HOME"
# Ignore macOS AppleDouble ._*.jar files in jre/lib/ext on SMB shares.
JAVAC() { "$JDK/bin/javac" -extdirs "" "$@"; }
JAVA() { "$JDK/bin/java" -Djava.ext.dirs="" "$@"; }
# combined retains executable stock accessors. final's decompiler-only
# AccessInline pass breaks private accesses in stock anonymous classes;
# audit_java_stock.sh separately verifies linkage against both inventories.
STOCK="$PROJECT_DIR/java_stock/US_MU1316_lsd.jar"
LIBS="$OSGI_CP"
PATCH="${PDC_PATCH_JAR:-$PROJECT_DIR/build/carplay_hook.jar}"
ASM="$ASM_CP"
TEST_DIR=$(mktemp -d)
trap 'rm -rf "$TEST_DIR"' EXIT
mkdir -p "$TEST_DIR/stubs" "$TEST_DIR/test"
JAVAC -cp "$STOCK:$LIBS" -d "$TEST_DIR/stubs" \
    "$PROJECT_DIR/tests/stubs/pdc/com/luka/carplay/core/CarPlayApp.java" \
    "$PROJECT_DIR/tests/stubs/app-lifecycle/com/luka/carplay/framework/Log.java" \
    "$PROJECT_DIR/tests/stubs/pdc/de/audi/atip/hmi/view/Screen.java" \
    "$PROJECT_DIR/tests/stubs/pdc/de/esolutions/hmi/widgets/audi/base/AbstractScreenWidget.java"
CP="$TEST_DIR/stubs:$PATCH:$STOCK:$LIBS:$ASM"
JAVAC -cp "$CP" -d "$TEST_DIR/test" "$PROJECT_DIR/tests/PdcResourcePolicyTest.java" \
    "$PROJECT_DIR/tests/PdcExternalEventsTest.java" "$PROJECT_DIR/tests/OpsAudioDrawerTest.java" \
    "$PROJECT_DIR/tests/OpsStatusLineTest.java"
JAVA -cp "$TEST_DIR/test:$CP" PdcResourcePolicyTest
JAVA -cp "$TEST_DIR/test:$CP" PdcExternalEventsTest
JAVA -cp "$TEST_DIR/test:$CP" OpsAudioDrawerTest
JAVA -cp "$TEST_DIR/test:$CP" OpsStatusLineTest
# The isolated PDC tests fake CarPlayApp.active. Also run the real lifecycle
# worker with only external modules/transport substituted, so disconnect does
# not depend on a later HMI callback to release the presentation policy.
mkdir -p "$TEST_DIR/lifecycle"
JAVAC -encoding UTF-8 -cp "$CP" -d "$TEST_DIR/lifecycle" \
    "$PROJECT_DIR/java_patch/com/luka/carplay/core/CarPlayApp.java" \
    "$PROJECT_DIR/java_patch/com/luka/carplay/core/Module.java" \
    "$PROJECT_DIR/tests/stubs/app-lifecycle/com/luka/carplay/core/LifecycleFixtures.java" \
    "$PROJECT_DIR/tests/stubs/app-lifecycle/com/luka/carplay/bus/CarplayBus.java" \
    "$PROJECT_DIR/tests/stubs/app-lifecycle/com/luka/carplay/framework/Log.java"
JAVAC -cp "$TEST_DIR/lifecycle:$TEST_DIR/test:$CP" -d "$TEST_DIR/test" \
    "$PROJECT_DIR/tests/CarPlayPdcLifecycleTest.java"
JAVA -cp "$TEST_DIR/lifecycle:$TEST_DIR/test:$CP" CarPlayPdcLifecycleTest
# Same scenario with the original tracker must reproduce the reported failure.
if JAVA -cp "$TEST_DIR/test:$TEST_DIR/stubs:$STOCK:$PATCH:$LIBS:$ASM" \
    PdcResourcePolicyTest > "$TEST_DIR/stock.log" 2>&1; then
    echo "ERROR: unpatched stock tracker unexpectedly passed"; exit 1
fi
if ! grep -q 'pure OPS 108 toggled Main Wizard' "$TEST_DIR/stock.log"; then
    cat "$TEST_DIR/stock.log"; exit 1
fi
echo "PDC stock regression: reproduced Main Wizard takeover"

# Separate negative control for the screenshot's actual APS drawer source.
if JAVA -cp "$TEST_DIR/test:$TEST_DIR/stubs:$STOCK:$PATCH:$LIBS:$ASM" \
    OpsAudioDrawerTest > "$TEST_DIR/stock-drawer.log" 2>&1; then
    echo "ERROR: unpatched stock APS drawer unexpectedly passed"; exit 1
fi
if ! grep -q 'APS drawer still selected over CarPlay + side OPS' "$TEST_DIR/stock-drawer.log"; then
    cat "$TEST_DIR/stock-drawer.log"; exit 1
fi
echo "PDC stock regression: reproduced APS warning content 6001 over CarPlay"

if JAVA -cp "$TEST_DIR/test:$TEST_DIR/stubs:$STOCK:$PATCH:$LIBS:$ASM" \
    OpsStatusLineTest > "$TEST_DIR/stock-statusline.log" 2>&1; then
    echo "ERROR: unpatched stock footer unexpectedly passed"; exit 1
fi
if ! grep -q 'MMI status line 62 remained over CarPlay' "$TEST_DIR/stock-statusline.log"; then
    cat "$TEST_DIR/stock-statusline.log"; exit 1
fi
echo "PDC stock regression: reproduced MMI status line 62 over CarPlay"
