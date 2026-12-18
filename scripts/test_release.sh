#!/usr/bin/env bash
# Full pre-release verification gate for mhi2-carplay:
#   1. All host test groups via scripts/test_all.sh
#   2. ASan + UBSan checks on coverart_stream_test and audio_interposer_test
#   3. Optional MU1316 QEMU headless UI smoke test
#
# Usage:
#   ./scripts/test_release.sh                           # full host + ASan/UBSan
#   ./scripts/test_release.sh --fast                    # skip libFuzzer in test_all.sh
#   ./scripts/test_release.sh --installer build/install_*.zip  # also boot MU1316 QEMU ui-e2e
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

FAST_ARG=()
INSTALLER=""
SKIP_ASAN=0

while [ "$#" -gt 0 ]; do
    case "$1" in
        --fast)
            FAST_ARG=(--fast)
            ;;
        --installer)
            shift
            INSTALLER="${1:?--installer requires a ZIP path}"
            ;;
        --skip-asan)
            SKIP_ASAN=1
            ;;
        -h|--help)
            echo "Usage: $0 [--fast] [--skip-asan] [--installer <install.zip>]"
            exit 0
            ;;
        *)
            echo "error: unknown option '$1'" >&2
            exit 2
            ;;
    esac
    shift
done

# A release run must exercise the stock files, even on a clean checkout.
export CARPLAY_REQUIRE_FIRMWARE_TESTS=1
export CARPLAY_UNPACKED_ROOT="${CARPLAY_UNPACKED_ROOT:-$ROOT/../../Tools/mhi2q-qemu/out/unpacked}"
for fw in MHI2Q_US_AUG22_P5087_MU1316 MHI2Q_ER_AUG22_P5092_MU1329 MHI2Q_CN_AUG22_K1004_MU1003_4M0906961EG; do
    if [ ! -d "$CARPLAY_UNPACKED_ROOT/$fw" ]; then
        echo "Missing $fw under CARPLAY_UNPACKED_ROOT=$CARPLAY_UNPACKED_ROOT" >&2
        exit 1
    fi
done
[ -f build/release/install/mod/custom.sh ] || { echo "Run make build before test-release" >&2; exit 1; }

echo "=== [release 1/3] Unified host test suite ==="
./scripts/test_all.sh "${FAST_ARG[@]}"

if [ "$SKIP_ASAN" -eq 0 ]; then
    echo "=== [release 2/3] ASan + UBSan C DSP & CoverArt stream tests ==="
    TMP_BIN="$(mktemp -d)"
    trap 'rm -rf "$TMP_BIN"' EXIT
    cc -std=gnu99 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
        -Ihook -Ihook/framework -Ihook/coverart \
        tests/coverart_stream_test.c hook/coverart/coverart_stream.c hook/framework/iap2_protocol.c \
        -o "$TMP_BIN/coverart_stream_asan"
    "$TMP_BIN/coverart_stream_asan"
    SANITIZE=address,undefined sh scripts/test_audio_interposers.sh
else
    echo "=== [release 2/3] ASan + UBSan skipped (--skip-asan) ==="
fi

if [ -n "$INSTALLER" ]; then
    echo "=== [release 3/3] MU1316 QEMU headless ui-e2e ==="
    ./tests/carplay_lab/mhi2q/lab.sh ui-e2e --installer "$INSTALLER"
else
    echo "=== [release 3/3] MU1316 QEMU ui-e2e skipped (pass --installer <zip> to enable) ==="
fi

echo "=== RELEASE GATE PASSED ==="
