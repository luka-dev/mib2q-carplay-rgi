#!/bin/bash
# Shared Docker QNX 6.5 ARMv7 toolchain resolver.
# Honors explicit QNX_TOOLCHAIN_VARIANT / QNX_RUST_IMAGE; otherwise prefers
# qnx65-armv7-toolchain:latest (GCC 15.3) when present and falls back to :15 / :8.5.

resolve_qnx_toolchain_variant() {
  if [ -n "${QNX_TOOLCHAIN_VARIANT:-}" ]; then
    printf '%s\n' "$QNX_TOOLCHAIN_VARIANT"
    return 0
  fi
  if docker image inspect "qnx65-armv7-toolchain:latest" >/dev/null 2>&1; then
    printf '%s\n' "latest"
  elif docker image inspect "qnx65-armv7-toolchain:15" >/dev/null 2>&1; then
    printf '%s\n' "15"
  else
    printf '%s\n' "8.5"
  fi
}

resolve_qnx_rust_image() {
  if [ -n "${QNX_RUST_IMAGE:-}" ]; then
    printf '%s\n' "$QNX_RUST_IMAGE"
    return 0
  fi
  if docker image inspect "qnx65-armv7-toolchain:rust" >/dev/null 2>&1; then
    printf '%s\n' "qnx65-armv7-toolchain:rust"
  else
    printf '%s\n' "qnx65-armv7-toolchain:8.5-rust"
  fi
}

# Print Docker --user value so host-mounted build outputs stay owned by the
# invoking user on Linux instead of root:root.  Empty on macOS (Docker Desktop
# maps UIDs automatically) or when DOCKER_BUILD_USER=none.
resolve_docker_build_user() {
  if [ "${DOCKER_BUILD_USER:-}" = "none" ]; then
    return 0
  fi
  if [ -n "${DOCKER_BUILD_USER:-}" ]; then
    printf '%s\n' "$DOCKER_BUILD_USER"
    return 0
  fi
  if [ "$(uname -s)" = "Linux" ]; then
    printf '%s:%s\n' "$(id -u)" "$(id -g)"
  fi
}
