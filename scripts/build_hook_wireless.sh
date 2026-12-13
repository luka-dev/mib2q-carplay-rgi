#!/bin/bash
# Backwards-compatible alias for the unified hook build (scripts/build_hook.sh).
set -e
[ "$#" -eq 0 ] || { echo "usage: ./scripts/build_hook_wireless.sh"; exit 2; }
HOOK_WIRELESS=1 OUTDIR_REL=build/wireless exec "$(cd "$(dirname "$0")" && pwd)/build_hook.sh"
