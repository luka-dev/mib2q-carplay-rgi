#!/bin/bash
#
# Build the CarPlay Java patch, one jar per firmware family.
#
#   ./scripts/build_java.sh
#
# Input:  java_patch/ (+ java_patch_cn/*.patch for the CN variant)
# Output: build/carplay_hook.jar     US/EU (MU1316 P5087, MU1329 P5092: identical stock classes)
#         build/carplay_hook_cn.jar  CN    (MU1003 K1004, MU1404 P1404)
#
# The jar replaces whole stock classes, and six of them differ on CN (other superclass,
# constructors, DSI resource API).  The CN variant is java_patch/ with the CN stock delta
# applied strictly (patch -F0: a hunk that no longer fits fails the build instead of
# landing in the wrong place).  Each variant compiles against its own firmware's classes
# from java_stock/, target 1.4 (jclfoun11 = Foundation 1.1).  The installer picks one.
set -e

CURSOR_BUILD=0
if [ "$#" -eq 1 ] && [ "$1" = --touch-cursor ]; then
    CURSOR_BUILD=1
elif [ "$#" -ne 0 ]; then
    echo "usage: ./scripts/build_java.sh [--touch-cursor]"
    exit 2
fi

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
. "$PROJECT_DIR/scripts/java_env.sh"; TOOLS_DIR=$JXE2JAR
JAVA_HOME="$JAVA8_HOME"
JAVAC="$JAVA_HOME/bin/javac"
JAR="$JAVA_HOME/bin/jar"

BUILD_DIR="$PROJECT_DIR/build"
echo "=== CarPlay Java Patch Build ==="
[ -x "$JAVAC" ] || { echo "ERROR: javac not found at $JAVAC"; exit 1; }
[ -d "$PROJECT_DIR/java_patch" ] || { echo "ERROR: java_patch not found"; exit 1; }
mkdir -p "$BUILD_DIR"
BUILD_ID_RAW=${CARPLAY_BUILD_ID:-$(git -C "$PROJECT_DIR" describe --always --dirty 2>/dev/null || echo unknown)}

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT HUP INT TERM

# Preserve the stock FSM and synthetic accessor ABI. These two pinned class
# edits add presentation/default-checkbox calls; all other instructions remain.
mkdir -p "$WORK/transport-tools"
"$JAVAC" -extdirs "" -cp "$ASM_CP" -d "$WORK/transport-tools" "$PROJECT_DIR/tools/java/TransportDevicePatch.java"

# build_variant <name> <stock jar> <output jar> [patch dir]
build_variant() {
VARIANT=$1; STOCK_JAR=$2; OUTPUT_JAR=$3; PATCH_DIR=${4:-}
[ -f "$STOCK_JAR" ] || { echo "ERROR: $STOCK_JAR not found"; exit 1; }
echo "--- $VARIANT: against $(basename "$STOCK_JAR")"
SRC_DIR="$WORK/$VARIANT-src"
OUTPUT_DIR="$WORK/$VARIANT-classes"
mkdir -p "$SRC_DIR" "$OUTPUT_DIR"
if git -C "$PROJECT_DIR" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    (cd "$PROJECT_DIR" && git ls-files -z java_patch/ | tar --null -T - -cf -) | (cd "$WORK" && tar -xf - && cp -R "$WORK/java_patch/." "$SRC_DIR/" && rm -rf "$WORK/java_patch")
else
    cp -R "$PROJECT_DIR/java_patch/." "$SRC_DIR/"
fi
if [ -n "$PATCH_DIR" ]; then
    for p in "$PATCH_DIR"/*.patch; do
        patch -p1 -F0 -s -d "$SRC_DIR" < "$p" ||
            { echo "ERROR: $p no longer applies to java_patch/ - update it (java_patch_cn/README.md)"; exit 1; }
    done
fi
if [ "$CURSOR_BUILD" -eq 1 ]; then
    BUILD_ID_RAW="$BUILD_ID_RAW-touch-cursor"
fi
CLASSPATH="$STOCK_JAR:$OSGI_CP"
SOURCES_LIST="$WORK/$VARIANT-sources"
find "$SRC_DIR" -name '*.java' -type f > "$SOURCES_LIST"
echo "Compiling $(wc -l < "$SOURCES_LIST" | tr -d ' ') files (target 1.4)..."

# Compile a generated CarPlayApp copy with a real, reproducible build identity. Never edit the
# source tree: replace only the explicit source-list entry for this build.
BUILD_ID=$(printf '%s' "$BUILD_ID_RAW" | tr -cd 'A-Za-z0-9._-')
[ "$VARIANT" = us ] || BUILD_ID="$BUILD_ID-$VARIANT"
GEN_SRC_DIR="$WORK/$VARIANT-gen"
GEN_APP="$GEN_SRC_DIR/com/luka/carplay/core/CarPlayApp.java"
mkdir -p "$(dirname "$GEN_APP")"
cursor_enabled=false
[ "$CURSOR_BUILD" -eq 0 ] || cursor_enabled=true
sed -e "s/@BUILD_ID@/$BUILD_ID/g" \
    -e "s/public static final boolean TOUCH_CURSOR_ENABLED = false;/public static final boolean TOUCH_CURSOR_ENABLED = $cursor_enabled;/" \
    "$SRC_DIR/com/luka/carplay/core/CarPlayApp.java" > "$GEN_APP"
grep -v '/com/luka/carplay/core/CarPlayApp.java$' "$SOURCES_LIST" > "$SOURCES_LIST.tmp"
mv "$SOURCES_LIST.tmp" "$SOURCES_LIST"
printf '%s\n' "$GEN_APP" >> "$SOURCES_LIST"

"$JAVAC" -extdirs "" -source 1.4 -target 1.4 \
    -cp "$CLASSPATH" \
    -sourcepath "$GEN_SRC_DIR:$SRC_DIR" \
    -d "$OUTPUT_DIR" \
    -Xlint:-options \
    @"$SOURCES_LIST"
"$JAVA_HOME/bin/java" -cp "$WORK/transport-tools:$ASM_CP" TransportDevicePatch "$STOCK_JAR" "$OUTPUT_DIR"
if [ "$CURSOR_BUILD" -eq 1 ]; then
    "$JAVAC" -extdirs "" -cp "$WORK/transport-tools:$ASM_CP" -d "$WORK/transport-tools" "$PROJECT_DIR/tools/java/TouchpadWidgetPatch.java"
    "$JAVA_HOME/bin/java" -cp "$WORK/transport-tools:$ASM_CP" TouchpadWidgetPatch "$STOCK_JAR" "$OUTPUT_DIR"
fi
# Compact generated metrics/Unicode tables live inside the hook JAR. Ordinary
# builds never read firmware fonts or invoke the offline generator.
cp -R "$PROJECT_DIR/java_resources/." "$OUTPUT_DIR/"
cd "$OUTPUT_DIR"; "$JAR" cf "$OUTPUT_JAR" .; cd "$PROJECT_DIR"
echo "Output: $OUTPUT_JAR"
echo "Build ID: $BUILD_ID"
write_receipt
}

write_receipt() {
python3 - "$OUTPUT_JAR" "$BUILD_ID" "$PROJECT_DIR" "$STOCK_JAR" <<'PY'
import hashlib, json, pathlib, subprocess, sys
from zipfile import ZipFile
jar, build_id, root = pathlib.Path(sys.argv[1]), sys.argv[2], sys.argv[3]
stock = pathlib.Path(sys.argv[4])
digest = lambda b: hashlib.sha256(b).hexdigest()
with ZipFile(stock) as original, ZipFile(jar) as patch:
    transport_classes = {
        name: {"stock_sha256": digest(original.read(name)),
               "patch_sha256": digest(patch.read(name))}
        for name in ("de/audi/app/terminalmode/device/PhysicalDevice.class",
                     "de/audi/app/terminalmode/hmi/NewDeviceHMIHandler.class",
                     "de/audi/app/terminalmode/AutomaticDeviceActivator$EventListener.class")
    }
receipt = {
    "jar": str(jar), "bytes": jar.stat().st_size,
    "sha256": hashlib.sha256(jar.read_bytes()).hexdigest(), "build_id": build_id,
    "commit": subprocess.check_output(["git", "-C", root, "rev-parse", "HEAD"], text=True).strip(),
    "source_dirty": bool(subprocess.check_output([
        "git", "-C", root, "status", "--porcelain", "--", "java_patch", "java_patch_cn", "java_resources",
        "scripts/build_java.sh", "tools/java/TransportDevicePatch.java", "tools/java/TouchpadWidgetPatch.java"])),
    "transport_ui": {
        "stock_jar_sha256": digest(stock.read_bytes()), "classes": transport_classes,
        "sources": {name: digest((pathlib.Path(root) / name).read_bytes()) for name in (
            "scripts/build_java.sh", "tools/java/TransportDevicePatch.java",
            "java_patch/com/luka/carplay/core/TransportDevicePolicy.java")},
    },
    "deployed": False,
}
jar.with_name(jar.stem + "-build.json").write_text(json.dumps(receipt, indent=2) + "\n")
PY
}

if [ "$CURSOR_BUILD" -eq 1 ]; then
    mkdir -p "$BUILD_DIR/touch-cursor"
    build_variant us "$PROJECT_DIR/java_stock/US_MU1316_lsd.jar" "$BUILD_DIR/touch-cursor/carplay_hook.jar"
    exit 0
fi
build_variant us "$PROJECT_DIR/java_stock/US_MU1316_lsd.jar" "$BUILD_DIR/carplay_hook.jar"
build_variant cn "$PROJECT_DIR/java_stock/CN_MU1003_lsd.jar" "$BUILD_DIR/carplay_hook_cn.jar" "$PROJECT_DIR/java_patch_cn"
