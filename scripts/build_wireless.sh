#!/usr/bin/env bash
# Build the entire Wireless CarPlay QNX/ARMv7 stack fresh from source:
#   1. btstack universal PIC graft  (wireless/graft/out/btstack_graft.{bin,json})
#   2. SI stage2 adapter            (build/si-wireless-stage2/libsi_adapter.so)
#   3. SI exec-only launcher        (build/si-wireless-stage2/si_startup)
#   4. DIO owner + runtime + mDNS   (wireless/integration/out/{dio_owner_exec.handoff.offline,wireless_runtime,mdns_probe,carplay_startup.stock210.offline.sh})
#   5. Per-unit autoconf helper     (wireless/integration/out/wireless_autoconf)
#   6. Rust wireless-daemon         (wireless/daemon/target/armv7-unknown-nto-qnx650/release/wireless-daemon)
#   7. Rust carplay-companion       (wireless/companion/target/armv7-unknown-nto-qnx650/release/carplay-companion)
#   8. Unified CarPlay hook + APAC  (build/wireless/{libcarplay_hook.so,libcarplay_apac.so})
#
# No HU access or install is performed.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
. "$SCRIPT_DIR/qnx_toolchain.sh"

QNX_TOOLCHAIN_VARIANT="$(resolve_qnx_toolchain_variant)"
QNX_RUST_IMAGE="$(resolve_qnx_rust_image)"
export QNX_TOOLCHAIN_VARIANT QNX_RUST_IMAGE
IMG="qnx65-armv7-toolchain:$QNX_TOOLCHAIN_VARIANT"

echo "=== Full Wireless Stack Build (C=$IMG, Rust=$QNX_RUST_IMAGE) ==="

echo "--- 1/8 btstack universal PIC graft ---"
python3 "$PROJECT_DIR/wireless/graft/build_universal_blob.py"

echo "--- 2/8 SI stage2 adapter (libsi_adapter.so) ---"
bash "$PROJECT_DIR/wireless/si/build_si_adapter.sh" --stage2

DOCKER_USER_ARGS=()
DOCKER_UID="$(resolve_docker_build_user)"
[ -n "$DOCKER_UID" ] && DOCKER_USER_ARGS=(--user "$DOCKER_UID")

echo "--- 3/8 SI stage2 exec launcher (si_startup) ---"
SI_S2_OUT="$PROJECT_DIR/build/si-wireless-stage2"
mkdir -p "$SI_S2_OUT"
rm -f "$SI_S2_OUT/si_startup"
docker run --rm --platform=linux/amd64 \
    "${DOCKER_USER_ARGS[@]}" \
    -v "$PROJECT_DIR":/src -w /src "$IMG" \
    arm-unknown-nto-qnx6.5.0eabi-gcc -std=c99 -Os -Wall -Wextra -Werror \
    -DSI_STARTUP_DIR='"/mnt/app/root/si-wireless"' \
    -DSI_STARTUP_LOG='"/tmp/carplay_si_startup.log"' \
    -DSI_STARTUP_PID='"/tmp/carplay_si.pid"' \
    -DSI_STARTUP_STAGE2=1 \
    wireless/si/si_startup.c \
    -o /src/build/si-wireless-stage2/si_startup
chmod 755 "$SI_S2_OUT/si_startup"
sha256sum "$SI_S2_OUT/si_startup"

echo "--- 4/8 dio_owner_exec, wireless_runtime, mdns_probe, carplay_startup ---"
python3 "$PROJECT_DIR/wireless/integration/build_owner_offline.py" --property-handoff --stock210

echo "--- 5/8 wireless_autoconf ---"
python3 "$PROJECT_DIR/wireless/integration/build_autoconf.py"

echo "--- 6/8 Rust wireless-daemon (QNX ARMv7) ---"
# Keep container ownership compatible with any pre-existing target/release dir,
# run --frozen (offline + locked via the image's pre-warmed /opt/cargo cache),
# and restore host ownership on cross-target outputs afterwards on Linux.
build_rust() {   # build_rust <crate dir> <binary>
    local crate=$1 bin=$2 chown=""
    mkdir -p "$PROJECT_DIR/$crate/target"
    if [ -n "$DOCKER_UID" ]; then
        chown=" && chown $DOCKER_UID /src/$crate/target && { chown -R $DOCKER_UID /src/$crate/target/armv7-unknown-nto-qnx650 /src/$crate/target/release /src/$crate/target/.rustc_info.json /src/$crate/target/CACHEDIR.TAG 2>/dev/null || true; }"
    fi
    docker run --rm --platform=linux/amd64 \
        -v "$PROJECT_DIR":/src -w /src "$QNX_RUST_IMAGE" \
        bash -c "/opt/rust/qnx-cargo build --frozen --manifest-path /src/$crate/Cargo.toml --bin $bin$chown"
    bin="$PROJECT_DIR/$crate/target/armv7-unknown-nto-qnx650/release/$bin"
    [ -f "$bin" ] || { echo "error: build output missing: $bin" >&2; exit 1; }
    sha256sum "$bin"
}
build_rust wireless/daemon wireless-daemon

echo "--- 7/8 Rust carplay-companion (QNX ARMv7) ---"
build_rust wireless/companion carplay-companion

echo "--- 8/8 Unified CarPlay hook + APAC ---"
bash "$SCRIPT_DIR/build_hook.sh"

echo "=== Full Wireless Stack Build: DONE ==="
