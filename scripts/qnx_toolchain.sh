#!/bin/bash
# Shared Docker QNX 6.5 ARMv7 toolchain resolver.
# Honors explicit QNX_TOOLCHAIN_VARIANT / QNX_RUST_IMAGE; otherwise prefers
# qnx65-armv7-toolchain:8.5 when present and falls back to :latest.

resolve_qnx_toolchain_variant() {
  if [ -n "${QNX_TOOLCHAIN_VARIANT:-}" ]; then
    printf '%s\n' "$QNX_TOOLCHAIN_VARIANT"
    return 0
  fi
  if docker image inspect "qnx65-armv7-toolchain:8.5" >/dev/null 2>&1; then
    printf '%s\n' "8.5"
  else
    printf '%s\n' "latest"
  fi
}

resolve_qnx_rust_image() {
  if [ -n "${QNX_RUST_IMAGE:-}" ]; then
    printf '%s\n' "$QNX_RUST_IMAGE"
    return 0
  fi
  printf '%s\n' "qnx65-armv7-toolchain:8.5-rust"
}
