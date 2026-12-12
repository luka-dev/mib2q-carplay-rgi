#!/bin/bash
# Run the host-side tests in a Debian container: they need Linux (GNU awk and a Korn /bin/sh
# like the unit, pthread_condattr_setclock, GNU stat), which a macOS host does not give.
# usage: scripts/run_linux_tests.sh [TEST ...]
#   default: the EU installer test and scripts/run_tests.sh (hook, installer-gate and fixture tests).
#   Debian has no JDK 8, so run_tests.sh stops at java_variants_link_test here; the tests from
#   there on run natively on macOS with JDK 8 (see docs/build-and-deploy/BUILD_SYSTEM.md).
# The unpacked firmware root ($CARPLAY_UNPACKED_ROOT, default ../../Tools/mhi2q-qemu/out/unpacked)
# is mounted read-only at the same relative place.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
UNPACKED=${CARPLAY_UNPACKED_ROOT:-$ROOT/../../Tools/mhi2q-qemu/out/unpacked}
[ $# -gt 0 ] || set -- scripts/test_install_eu.sh scripts/run_tests.sh
MOUNTS=(-v "$ROOT:/w/Projects/repo")
[ -d "$UNPACKED" ] && MOUNTS+=(-v "$(cd "$UNPACKED" && pwd):/w/Tools/mhi2q-qemu/out/unpacked:ro")
docker run --rm "${MOUNTS[@]}" -w /w/Projects/repo debian:bookworm-slim bash -c '
    set -e
    apt-get update -qq > /dev/null
    apt-get install -y -qq --no-install-recommends mksh gawk clang libclang-rt-14-dev libc6-dev zlib1g-dev python3 perl > /dev/null 2>&1
    # /bin/sh is a Korn shell as on the unit (dash lacks 16#NN arithmetic); cc is clang
    # (gcc 12 -Werror trips on a maybe-uninitialized false positive in tests/media_route_test.c)
    ln -sf mksh /usr/bin/sh; ln -sf /usr/bin/clang /usr/local/bin/cc
    rc=0
    for t in "$@"; do
        echo "=== $t"
        if [ -x "$t" ]; then "./$t"; else sh "$t"; fi || { echo "=== $t FAILED"; rc=1; }
    done
    exit $rc' _ "$@"
