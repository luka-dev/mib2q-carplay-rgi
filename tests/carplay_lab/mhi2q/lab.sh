#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "$0")/../../.." && pwd)
export PYTHONPATH="$root${PYTHONPATH:+:$PYTHONPATH}"
case "${1:-}" in
    build) shift; exec python3 -m tests.carplay_lab.mhi2q.engine_build "$@" ;;
    pin) shift; exec python3 -m tests.carplay_lab.mhi2q.profiles "$@" ;;
    prepare) shift; exec python3 -m tests.carplay_lab.mhi2q.fixture "$@" ;;
    wired-prepare) shift; exec python3 -m tests.carplay_lab.mhi2q.wired_guest "$@" ;;
    display-check) shift; exec python3 -m tests.carplay_lab.mhi2q.display_check "$@" ;;
    usb-capture) shift; exec python3 -m tests.carplay_lab.mhi2q.usb_capture "$@" ;;
    wired) shift; exec python3 -m tests.carplay_lab.mhi2q.wired "$@" ;;
    live) shift; exec python3 -m tests.carplay_lab.mhi2q.live_viewer "$@" ;;
    ui-e2e) shift; exec python3 -m tests.carplay_lab.mhi2q.ui_e2e "$@" ;;
    fast|menu) exec python3 -m tests.carplay_lab.mhi2q.run "$@" ;;
    *) echo "usage: $0 {build|pin|prepare|fast|menu|ui-e2e|wired-prepare|wired|live|display-check|usb-capture} [options]" >&2; exit 2 ;;
esac
