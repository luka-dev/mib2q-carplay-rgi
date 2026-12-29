#!/usr/bin/env bash
# Unified native QNX 6.5 ARMv7 QEMU test runner for mhi2-carplay.
#
# Usage:
#   ./scripts/test_qemu.sh                   # run all QEMU test groups
#   ./scripts/test_qemu.sh --fast            # skip slow stock210 full-stack runs
#   ./scripts/test_qemu.sh runtime si        # run only selected groups
#   ./scripts/test_qemu.sh --list            # show available groups
#
# Notes:
#   - owner_handoff --qnx6* diagnostic modes are excluded (known QNX 6.5 QEMU
#     fs-qnx6.so EROFS; production locks live on QNX4 /ramdisk/var/run).
#   - si positive DIO lifecycle (--carplay-coded --rcc-fec-fixture) and
#     qemu_full_cycle.py are excluded (require extracted inspect_ifs libraries).
set -uo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
AUDI="$(cd "$ROOT/../.." && pwd)"
cd "$ROOT"

ALL_GROUPS=(runtime owner supervisor pfctl wifi-ie install-prep mib-scripts daemon si stock210)
FAST=0
SELECTED_GROUPS=()

while [ "$#" -gt 0 ]; do
    case "$1" in
        --fast)
            FAST=1
            ;;
        --list|-h|--help)
            echo "Usage: $0 [--fast] [group ...]"
            echo "Groups: ${ALL_GROUPS[*]}"
            exit 0
            ;;
        -*)
            echo "error: unknown option '$1' (try --help)" >&2
            exit 2
            ;;
        *)
            SELECTED_GROUPS+=("$1")
            ;;
    esac
    shift
done

if [ "${#SELECTED_GROUPS[@]}" -eq 0 ]; then
    SELECTED_GROUPS=("${ALL_GROUPS[@]}")
else
    for g in "${SELECTED_GROUPS[@]}"; do
        valid=0
        for a in "${ALL_GROUPS[@]}"; do
            [ "$g" = "$a" ] && valid=1
        done
        if [ "$valid" -ne 1 ]; then
            echo "error: unknown test group '$g' (valid: ${ALL_GROUPS[*]})" >&2
            exit 2
        fi
    done
fi

DEFAULT_QEMU="$AUDI/Tools/qemu-src/build/qemu-system-arm"
LAB_QEMU="$ROOT/build/mhi2q-lab/engine/qemu-9.1.0/build/qemu-system-arm"
if [ -n "${MHI2Q_QEMU_ARM:-}" ]; then
    QEMU_BIN="$MHI2Q_QEMU_ARM"
elif [ -f "$DEFAULT_QEMU" ]; then
    QEMU_BIN="$DEFAULT_QEMU"
else
    QEMU_BIN="$LAB_QEMU"
fi
export MHI2Q_QEMU_ARM="$QEMU_BIN"

FW_DIR="$AUDI/Firmwares/HU/MU1316-MHI2Q_US_AUG22_P5087-JTB-07426.03.1811930398/advanced"
QNX_IMAGE="qnx65-armv7-toolchain:${QNX_TOOLCHAIN_VARIANT:-latest}"

if ! command -v docker >/dev/null 2>&1 || ! docker info >/dev/null 2>&1; then
    echo "error: docker daemon is required to build QNX 6.5 QEMU guests" >&2
    exit 2
fi
if [ ! -x "$QEMU_BIN" ]; then
    echo "error: qemu-system-arm not found (checked $QEMU_BIN; set MHI2Q_QEMU_ARM)" >&2
    exit 2
fi
if [ ! -d "$FW_DIR" ]; then
    echo "error: MU1316 firmware tree not found at $FW_DIR" >&2
    exit 2
fi

LOG_DIR="$(mktemp -d)"
SI_WORK_ROOT=""
cleanup() {
    rm -rf "$LOG_DIR"
    if [ -n "$SI_WORK_ROOT" ] && [ -d "$SI_WORK_ROOT" ]; then
        # qemu_stage1.py builds artifacts inside docker as root.
        docker run --rm --platform=linux/amd64 -v "$SI_WORK_ROOT:/cleanup" \
            "$QNX_IMAGE" find /cleanup -mindepth 1 -delete >/dev/null 2>&1 || true
        rm -rf "$SI_WORK_ROOT" >/dev/null 2>&1 || true
    fi
}
trap cleanup EXIT

PASS=0
FAIL=0
SKIP=0
FAILED_NAMES=()

run_step() {
    local name="$1"
    shift
    local log="$LOG_DIR/$(printf '%s' "$name" | tr '/ :=' '____').log"
    local t0 t1 dt
    t0=$(date +%s)
    if "$@" >"$log" 2>&1; then
        t1=$(date +%s)
        dt=$((t1 - t0))
        printf '  [PASS] %-50s (%3ds)\n' "$name" "$dt"
        PASS=$((PASS + 1))
    else
        local rc=$?
        t1=$(date +%s)
        dt=$((t1 - t0))
        printf '  [FAIL] %-50s (rc=%d, %3ds)\n' "$name" "$rc" "$dt"
        tail -n 30 "$log" | sed 's/^/         | /'
        FAIL=$((FAIL + 1))
        FAILED_NAMES+=("$name")
    fi
}

skip_step() {
    local name="$1"
    local reason="$2"
    printf '  [SKIP] %-50s (%s)\n' "$name" "$reason"
    SKIP=$((SKIP + 1))
}

STOCK210_BASE=(
    --mesh --start-experiment --mdnsd --seed-display --skip-hid-qemu
    --mock-mac-qemu --interface-lo0-qemu --wireless-hook-qemu
    --wireless-media-qemu --wireless-lifecycle-qemu
)

for group in "${SELECTED_GROUPS[@]}"; do
    echo "=== [$group] ==="
    case "$group" in
        runtime)
            run_step "wireless_runtime (15 UDS/SI cases)" \
                python3 wireless/integration/qemu_wireless_runtime.py
            ;;
        owner)
            run_step "owner_handoff (qnx4)" \
                python3 wireless/integration/qemu_owner_handoff.py
            ;;
        supervisor)
            run_step "wireless_supervisor (default)" \
                python3 wireless/integration/qemu_wireless_supervisor.py
            run_step "wireless_supervisor (--require-quiesce)" \
                python3 wireless/integration/qemu_wireless_supervisor.py --require-quiesce
            ;;
        pfctl)
            run_step "firewall pfctl" \
                python3 wireless/firewall/qemu_pfctl.py
            ;;
        wifi-ie)
            run_step "wifi_ie (default)" \
                python3 wireless/daemon/probes/qemu_wifi_ie.py
            run_step "wifi_ie (--delayed-ap-qemu)" \
                python3 wireless/daemon/probes/qemu_wifi_ie.py --delayed-ap-qemu
            run_step "wifi_ie (--timeout-qemu)" \
                python3 wireless/daemon/probes/qemu_wifi_ie.py --timeout-qemu
            ;;
        install-prep)
            run_step "carplay_install_prep" \
                python3 wireless/integration/qemu_install_prep_test.py
            ;;
        mib-scripts)
            run_step "mib_scripts (MU1316 pdksh 5.2.14 + gawk 3.1.5)" \
                python3 wireless/integration/qemu_mib_scripts.py
            ;;
        daemon)
            run_step "daemon_bridge (marker/SYN)" \
                python3 wireless/daemon/probes/qemu_daemon_bridge.py
            run_step "daemon_bridge (--ie-lifecycle)" \
                python3 wireless/daemon/probes/qemu_daemon_bridge.py --ie-lifecycle
            run_step "daemon_bridge (--openssl-check)" \
                python3 wireless/daemon/probes/qemu_daemon_bridge.py --openssl-check
            run_step "daemon_bridge (--phone-probe)" \
                python3 wireless/daemon/probes/qemu_daemon_bridge.py --phone-probe
            run_step "daemon_bridge (--phone-probe --control-probe)" \
                python3 wireless/daemon/probes/qemu_daemon_bridge.py --phone-probe --control-probe
            run_step "daemon_bridge (--recovery-qemu)" \
                python3 wireless/daemon/probes/qemu_daemon_bridge.py --phone-probe --control-probe --recovery-qemu
            run_step "daemon_bridge (--mfi-retry-qemu)" \
                python3 wireless/daemon/probes/qemu_daemon_bridge.py --phone-probe --mfi-retry-qemu
            run_step "daemon_bridge (--reject-once)" \
                python3 wireless/daemon/probes/qemu_daemon_bridge.py --phone-probe --reject-once
            run_step "daemon_bridge (--repeat-phone-qemu)" \
                python3 wireless/daemon/probes/qemu_daemon_bridge.py --phone-probe --repeat-phone-qemu
            run_step "daemon_bridge (--mfi-timeout-recovery-qemu)" \
                python3 wireless/daemon/probes/qemu_daemon_bridge.py --phone-probe --repeat-phone-qemu --mfi-timeout-recovery-qemu
            run_step "daemon_bridge (--software-mfi-qemu)" \
                python3 wireless/daemon/probes/qemu_daemon_bridge.py --phone-probe --control-probe --software-mfi-qemu
            run_step "daemon_bridge (--software-mfi-tamper-qemu)" \
                python3 wireless/daemon/probes/qemu_daemon_bridge.py --phone-probe --control-probe --software-mfi-qemu --software-mfi-tamper-qemu
            ;;
        si)
            if [ ! -f "$ROOT/build/si-wireless-stage2/libsi_adapter.so" ]; then
                skip_step "si stage2 profiles" "run bash wireless/si/build_si_adapter.sh --stage2 first"
            else
                mkdir -p "$ROOT/build"
                SI_WORK_ROOT="$(mktemp -d "$ROOT/build/si-qemu-runner-XXXXXX")"
                run_step "si (--stage2 baseline)" \
                    python3 wireless/si/qemu_stage1.py --stage2 --timeout 100 \
                    --workdir "$SI_WORK_ROOT/baseline"
                run_step "si (--stage2 --no-adapter)" \
                    python3 wireless/si/qemu_stage1.py --stage2 --no-adapter --timeout 100 \
                    --workdir "$SI_WORK_ROOT/no-adapter"
                run_step "si (--stage2 --vehicle-providers)" \
                    python3 wireless/si/qemu_stage1.py --stage2 --vehicle-providers --timeout 150 \
                    --workdir "$SI_WORK_ROOT/veh-strict"
                run_step "si (--stage2 --vehicle-providers --carplay-coded)" \
                    python3 wireless/si/qemu_stage1.py --stage2 --vehicle-providers --carplay-coded --timeout 150 \
                    --workdir "$SI_WORK_ROOT/veh-coded"
                run_step "si (--stage2 --vehicle-providers --rcc-fec-fixture)" \
                    python3 wireless/si/qemu_stage1.py --stage2 --vehicle-providers --rcc-fec-fixture --timeout 150 \
                    --workdir "$SI_WORK_ROOT/veh-fec-only"
            fi
            ;;
        stock210)
            if [ "$FAST" -eq 1 ]; then
                skip_step "stock210 lifecycle + active-stop" "--fast"
            else
                run_step "stock210 (--wireless-lifecycle-qemu)" \
                    python3 tests/carplay_lab/qnx/qemu_capture.py "${STOCK210_BASE[@]}"
                run_step "stock210 (--wireless-active-stop-qemu)" \
                    python3 tests/carplay_lab/qnx/qemu_capture.py "${STOCK210_BASE[@]}" --wireless-active-stop-qemu
            fi
            ;;
    esac
done

echo "============================================================"
printf 'Summary: %d passed, %d failed, %d skipped\n' "$PASS" "$FAIL" "$SKIP"
if [ "$FAIL" -ne 0 ]; then
    echo "Failed steps:"
    for name in "${FAILED_NAMES[@]}"; do
        echo "  - $name"
    done
    exit 1
fi
