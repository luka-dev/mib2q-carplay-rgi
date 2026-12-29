#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/.."
. scripts/java_env.sh
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cp="java_stock/EU_MU1329_lsd.jar:$OSGI_CP"
"$JAVA8_HOME/bin/javac" -extdirs "" -encoding UTF-8 -source 1.4 -target 1.4 \
    -d "$tmp" -sourcepath java_patch -cp "$cp" tests/AppLinksPersistenceTest.java
# Stock HMI classes were reconstructed from J9. Use the same verifier exception as AppLinksPresetTest.
run_test() {
    "$JAVA8_HOME/bin/java" -Djava.ext.dirs="" -Xverify:none -cp "$tmp:$cp" AppLinksPersistenceTest "$@"
}
failed=0
for sample in normal slow retry; do
    mkdir "$tmp/$sample"
    run_test "$tmp/$sample" "$sample" || failed=1
    run_test "$tmp/$sample" restart || failed=1
done
mkdir "$tmp/handover"
run_test "$tmp/handover" handover || failed=1
exit "$failed"
