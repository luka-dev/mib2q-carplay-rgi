#!/usr/bin/env bash
# Unified host test runner for the entire mhi2-carplay repository.
#
# Usage:
#   ./scripts/test_all.sh                    # run all host test groups
#   ./scripts/test_all.sh --fast             # skip long libFuzzer runs (~2 min faster)
#   ./scripts/test_all.sh wireless           # run only the wireless group
#   ./scripts/test_all.sh --fast checks amp  # run selected groups in fast mode
#   ./scripts/test_all.sh --list             # show available groups
set -uo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

ALL_GROUPS=(checks amp hook renderers java wireless installer)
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

LOG_DIR="$(mktemp -d)"
trap 'rm -rf "$LOG_DIR"' EXIT

PASS=0
FAIL=0
SKIP=0
NESTED_SKIP=0
FAILED_NAMES=()

run_step() {
    local name="$1"
    shift
    local log="$LOG_DIR/$(printf '%s' "$name" | tr '/ :' '___').log"
    local t0 t1 dt
    t0=$(date +%s)
    if "$@" >"$log" 2>&1; then
        t1=$(date +%s)
        dt=$((t1 - t0))
        printf '  [PASS] %-44s (%2ds)\n' "$name" "$dt"
        PASS=$((PASS + 1))
        # Nested suites can pass with partial coverage. Preserve those details.
        while IFS= read -r line; do
            printf '         | %s\n' "$line"
            NESTED_SKIP=$((NESTED_SKIP + 1))
        done < <(grep -E '(^|[[:space:]])SKIP([[:space:]]|$)' "$log")
    else
        local rc=$?
        t1=$(date +%s)
        dt=$((t1 - t0))
        printf '  [FAIL] %-44s (rc=%d, %2ds)\n' "$name" "$rc" "$dt"
        tail -n 30 "$log" | sed 's/^/         | /'
        FAIL=$((FAIL + 1))
        FAILED_NAMES+=("$name")
    fi
}

skip_step() {
    local name="$1"
    local reason="$2"
    printf '  [SKIP] %-44s (%s)\n' "$name" "$reason"
    SKIP=$((SKIP + 1))
}

run_graft_dial_retry() {
    local out_asan="$LOG_DIR/test_dial_retry_asan"
    local out_gcc="$LOG_DIR/test_dial_retry_gcc"
    if command -v clang >/dev/null 2>&1; then
        clang -m32 -O1 -g -Wall -Wextra -fsanitize=address,undefined \
            -DMHI2Q_GRAFT_DYNAMIC -DMHI2Q_GRAFT_HOST_TEST \
            wireless/graft/test_dial_retry.c wireless/graft/eir.c -o "$out_asan" || return
        "$out_asan" || return
    fi
    gcc -m32 -O2 -Wall -Wextra -Werror -Wno-return-type \
        -DMHI2Q_GRAFT_DYNAMIC -DMHI2Q_GRAFT_HOST_TEST \
        wireless/graft/test_dial_retry.c wireless/graft/eir.c -o "$out_gcc" || return
    "$out_gcc" || return
    "$out_gcc" --bridge-trace > "$LOG_DIR/rfcomm-bridge.trace"
}

for group in "${SELECTED_GROUPS[@]}"; do
    echo "=== [$group] ==="
    case "$group" in
        checks)
            run_step "check_docs" python3 scripts/check_docs.py
            run_step "test_check_docs" python3 scripts/test_check_docs.py
            run_step "check_local_protocols" python3 scripts/check_local_protocols.py
            run_step "check_model_settings" python3 scripts/check_model_settings.py \
                deploy/smartphone_integrator/carplay.env models/*/settings.json
            run_step "mhi2q_lab_installer_zip" python3 -m unittest tests/carplay_lab/mhi2q/test_run.py
            run_step "mhi2q_lab_ui_e2e_unit" python3 -m unittest tests.carplay_lab.mhi2q.test_ui_e2e
            ;;
        amp)
            for t in \
                tests/test_amp_control_contract.py \
                tests/test_inspect_amp_visa.py \
                tests/test_audit_amp_b_config_control.py \
                tests/test_audit_amp_b_indexed_control.py \
                tests/test_audit_amp_b_mode_control.py \
                tests/test_audit_amp_b_outer_control.py \
                tests/test_audit_amp_level_control.py \
                tests/test_audit_amp_matrix_control.py \
                tests/test_audit_amp_output_bindings.py \
                tests/test_audit_amp_remaining_blocks.py
            do
                run_step "$t" python3 "$t"
            done
            ;;
        hook)
            run_step "run_tests.sh (hook + audio + installers)" sh scripts/run_tests.sh
            run_step "apac_decoder check" make -C apac_decoder check
            run_step "test_hook_audio" bash scripts/test_hook_audio.sh
            run_step "test_decoder_optimize_site" bash scripts/test_decoder_optimize_site.sh
            ;;
        renderers)
            if [ "$FAST" -eq 1 ]; then
                run_step "test_altscreen_pacing (fast)" bash scripts/test_altscreen_pacing.sh --skip-fuzz
            else
                run_step "test_altscreen_pacing" bash scripts/test_altscreen_pacing.sh
            fi
            run_step "test_maneuver_native" bash scripts/test_maneuver_native.sh
            run_step "test_lane_guidance_e2e" bash scripts/test_lane_guidance_e2e.sh
            run_step "test_route_info" bash scripts/test_route_info.sh
            run_step "test_rgd_timeout" bash scripts/test_rgd_timeout.sh
            run_step "test_route_context_fuzz" bash scripts/test_route_context_fuzz.sh
            run_step "test_rgd_native_contract" python3 tests/test_rgd_native_contract.py
            run_step "test_altscreen_validation_report" python3 tests/test_altscreen_validation_report.py
            ;;
        java)
            run_step "test_java_transports" bash scripts/test_java_transports.sh
            run_step "test_startup_domain_retry" bash scripts/test_startup_domain_retry.sh
            run_step "test_carplay_startup_order" bash scripts/test_carplay_startup_order.sh
            run_step "test_pdc" bash scripts/test_pdc.sh
            run_step "test_partial360_preflight" bash scripts/test_partial360_preflight.sh
            run_step "test_touch_cursor" bash scripts/test_touch_cursor.sh
            ;;
        wireless)
            run_step "graft test_dial_retry (ASan+GCC)" run_graft_dial_retry
            bridge_trace=""
            if [ -s "$LOG_DIR/rfcomm-bridge.trace" ]; then
                bridge_trace="$LOG_DIR/rfcomm-bridge.trace"
            fi
            run_step "daemon cargo check + test" env "CP_RFCOMM_BRIDGE_TRACE=$bridge_trace" bash -c \
                'cargo check --manifest-path wireless/daemon/Cargo.toml --all-targets --features software-mfi-test && cargo test --manifest-path wireless/daemon/Cargo.toml --features software-mfi-test'
            run_step "test_software_mfi" python3 scripts/test_software_mfi.py --out "$LOG_DIR/software-mfi-validation"
            run_step "graft test_eir" python3 wireless/graft/test_eir.py
            run_step "test_wireless_hook_contract" python3 tests/test_wireless_hook_contract.py
            run_step "test_wireless_audio_codec" python3 tests/test_wireless_audio_codec.py
            run_step "wireless test_perf_guard" python3 wireless/test_perf_guard.py
            for t in \
                wireless/integration/test_bridge_quiesce.py \
                wireless/integration/test_carplay_install_prep.py \
                wireless/integration/test_dhcp_fast_rejoin.py \
                wireless/integration/test_dio_owner_exec.py \
                wireless/integration/test_hu_ap_config.py \
                wireless/integration/test_install_si_wireless.py \
                wireless/integration/test_launch_candidate.py \
                wireless/integration/test_supervisor_env.py \
                wireless/integration/test_wireless_autoconf.py \
                wireless/integration/test_wireless_runtime.py \
                wireless/integration/test_wireless_supervisor.py \
                wireless/si/test_qemu_vehicle_providers.py \
                wireless/si/test_si_guard_layout.py \
                wireless/si/test_si_media_watch.py \
                wireless/si/test_si_payload.py \
                wireless/si/test_si_runtime_guard.py \
                wireless/si/test_si_startup.py
            do
                run_step "$t" python3 "$t"
            done
            ;;
        installer)
            run_step "test_install_power_cut" python3 tests/test_install_power_cut.py
            run_step "test_usb_replug_bundle" bash scripts/test_usb_replug_bundle.sh
            run_step "test_usb_replug_recovery" bash scripts/test_usb_replug_recovery.sh
            run_step "test_rescue_package" bash scripts/test_rescue_package.sh
            if [ -f "$ROOT/build/release/install/mod/custom.sh" ] || [ "${CARPLAY_REQUIRE_FIRMWARE_TESTS:-0}" = 1 ]; then
                run_step "test_install_wireless_full" bash scripts/test_install_wireless_full.sh
            else
                skip_step "test_install_wireless_full" "run scripts/prepare_install.sh first"
            fi
            run_step "test_rescue_power_cut" bash scripts/test_rescue_power_cut.sh
            ;;
    esac
done

echo "============================================================"
printf 'Summary: %d passed, %d failed, %d skipped, %d nested skips\n' "$PASS" "$FAIL" "$SKIP" "$NESTED_SKIP"
if [ "$FAIL" -ne 0 ]; then
    echo "Failed steps:"
    for name in "${FAILED_NAMES[@]}"; do
        echo "  - $name"
    done
    exit 1
fi
