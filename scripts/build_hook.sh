#!/bin/bash
# Build the CarPlay LD_PRELOAD hook (libcarplay_hook.so) for QNX/ARMv7 in Docker.
# Output lands in build/unprotected/. The compile+verify live in
# scripts/build_hook_common.sh.
#
#   ./scripts/build_hook.sh                        # the one image: WARN log, full
#                                                  # diagnostics with carplay_verbose
#   QNX_TOOLCHAIN_VARIANT=8.5 ./scripts/build_hook.sh
#   AUDIO_STATE_TRACE=1 ./scripts/build_hook.sh    # compact lifecycle trace only
#   ALTSCREEN_PACE_TRACE=1 ./scripts/build_hook.sh # stream-111 timing only
#   LOG_RGD_PACKET_RAW=1 ./scripts/build_hook.sh   # raw RGD logging
#   HOOK_AUDIO=0 ./scripts/build_hook.sh           # no type-103 audio module
set -e

TOUCH_CURSOR_BUILD=0
hook_output=build/unprotected
if [ "$#" -eq 1 ] && [ "$1" = --touch-cursor ]; then
    TOUCH_CURSOR_BUILD=1
    hook_output=build/touch-cursor
elif [ "$#" -ne 0 ]; then
    echo "usage: ./scripts/build_hook.sh [--touch-cursor]"; exit 2
fi

. "$(cd "$(dirname "$0")" && pwd)/build_hook_common.sh"

OUTDIR_REL="$hook_output" carplay_build_hook
