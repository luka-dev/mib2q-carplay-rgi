#!/bin/bash
# Real patched DomainHandler + DomainHandler$Domain + StartupDomainRetry across all 5 stock JARs,
# plus direct DomainStartPatch verification on both hash families and tamper rejection.
set -euo pipefail
P=$(cd "$(dirname "$0")/.." && pwd)
. "$P/scripts/java_env.sh"
JAVAC="$JAVA8_HOME/bin/javac"
JAVA="$JAVA8_HOME/bin/java"
W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT
mkdir -p "$W/test"

# Compile test once against US hook JAR (Java 1.4, empty extdirs).
"$JAVAC" -nowarn -Xlint:-options -extdirs "" -source 1.4 -target 1.4 \
    -cp "$P/build/carplay_hook.jar:$P/java_stock/US_MU1316_lsd.jar:$OSGI_CP" \
    -d "$W/test" "$P/tests/StartupDomainRetryTest.java"

# 1. Built hook JARs against all 5 stock firmware JARs (default verifier ON).
for variant in us eu cn cn1301 cn1404; do
    case "$variant" in
        us)     hook=carplay_hook.jar;    stock="$P/java_stock/US_MU1316_lsd.jar" ;;
        eu)     hook=carplay_hook.jar;    stock="$P/java_stock/EU_MU1329_lsd.jar" ;;
        cn)     hook=carplay_hook_cn.jar; stock="$P/java_stock/CN_MU1003_lsd.jar" ;;
        cn1301) hook=carplay_hook_cn.jar; stock="$P/java_stock/CN_MU1301_lsd.jar:$P/java_stock/CN_MU1003_lsd.jar" ;;
        cn1404) hook=carplay_hook_cn.jar; stock="$P/java_stock/CN_MU1404_lsd.jar" ;;
    esac
    echo "=== StartupDomainRetryTest: $variant ($hook) ==="
    "$JAVA" -Djava.ext.dirs="" -Dstartup.max.domain.wait=1500 \
        -cp "$W/test:$P/build/$hook:$stock:$OSGI_CP" \
        com.luka.carplay.core.StartupDomainRetryTest "$hook"
done

# 2. Separate JVM: production schedule ({4000,6000,9000,13000}) with 200 ms timeout -> 0 repeats.
echo "=== StartupDomainRetryTest: prod-timeout ==="
"$JAVA" -Djava.ext.dirs="" -Dstartup.max.domain.wait=200 \
    -cp "$W/test:$P/build/carplay_hook.jar:$P/java_stock/US_MU1316_lsd.jar:$OSGI_CP" \
    com.luka.carplay.core.StartupDomainRetryTest --prod-timeout

# 3. Direct DomainStartPatch pass on both hash families (including CN1301/CN1404) + tamper rejection.
mkdir -p "$W/tools"
"$JAVAC" -extdirs "" -cp "$ASM_CP" -d "$W/tools" \
    "$P/tools/java/TransportDevicePatch.java" \
    "$P/tools/java/DomainStartPatch.java"

for stock_name in US_MU1316_lsd.jar CN_MU1301_lsd.jar CN_MU1404_lsd.jar; do
    out_dir="$W/direct-$stock_name"
    mkdir -p "$out_dir"
    "$JAVA" -Djava.ext.dirs="" -cp "$W/tools:$ASM_CP" \
        DomainStartPatch "$P/java_stock/$stock_name" "$out_dir"
    extra_stock="$P/java_stock/$stock_name"
    [ "$stock_name" = CN_MU1301_lsd.jar ] && extra_stock="$extra_stock:$P/java_stock/CN_MU1003_lsd.jar"
    echo "=== StartupDomainRetryTest: direct patch $stock_name ==="
    "$JAVA" -Djava.ext.dirs="" -Dstartup.max.domain.wait=1500 \
        -cp "$W/test:$out_dir:$P/build/carplay_hook_cn.jar:$extra_stock:$OSGI_CP" \
        com.luka.carplay.core.StartupDomainRetryTest "direct-$stock_name"
done

# 4. Tampered stock JAR must be rejected before writing any output.
python3 - "$P/java_stock/US_MU1316_lsd.jar" "$W/tampered.jar" <<'PY'
import sys, zipfile
src, dst = sys.argv[1], sys.argv[2]
with zipfile.ZipFile(src) as zin, zipfile.ZipFile(dst, "w") as zout:
    for name in ("de/audi/atip/startup/DomainHandler.class", "de/audi/atip/startup/DomainHandler$Domain.class"):
        data = bytearray(zin.read(name))
        if name.endswith("Domain.class"):
            data[-1] ^= 0xFF
        zout.writestr(name, bytes(data))
PY
mkdir -p "$W/tampered-out"
if "$JAVA" -Djava.ext.dirs="" -cp "$W/tools:$ASM_CP" DomainStartPatch "$W/tampered.jar" "$W/tampered-out" >/dev/null 2>&1; then
    echo "FAIL: DomainStartPatch accepted tampered inner class" >&2
    exit 1
fi
[ ! -e "$W/tampered-out/de/audi/atip/startup/DomainHandler.class" ] || { echo "FAIL: wrote outer class on tampered inner"; exit 1; }
echo "ok tampered stock JAR rejected with zero output"
echo "StartupDomainRetryTest ALL PASS"
