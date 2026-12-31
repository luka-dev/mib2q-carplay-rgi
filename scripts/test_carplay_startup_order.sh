#!/bin/bash
# Real patched StartupManager + CarPlayStartupOrder from build/carplay_hook.jar (run build_java.sh first).
set -e
P=$(cd "$(dirname "$0")/.." && pwd); . "$P/scripts/java_env.sh"
W=$(mktemp -d); trap 'rm -rf "$W"' EXIT
CP="$P/build/carplay_hook.jar:$P/java_stock/US_MU1316_lsd.jar:$OSGI_CP"
"$JAVA8_HOME/bin/javac" -nowarn -Xlint:-options -source 1.4 -target 1.4 -cp "$CP" -d "$W" "$P/tests/CarPlayStartupOrderTest.java"
"$JAVA8_HOME/bin/java" -cp "$W:$CP" de.audi.atip.startup.CarPlayStartupOrderTest
