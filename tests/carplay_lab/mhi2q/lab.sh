#!/usr/bin/env bash
set -euo pipefail
root=$(cd "$(dirname "$0")/../../.." && pwd)
export PYTHONPATH="$root${PYTHONPATH:+:$PYTHONPATH}"
case "${1:-}" in
    build) shift; exec python3 -m tests.carplay_lab.mhi2q.engine_build "$@" ;;
    prepare) shift; exec python3 -m tests.carplay_lab.mhi2q.fixture "$@" ;;
    wired-prepare) shift; exec python3 -m tests.carplay_lab.mhi2q.wired_guest "$@" ;;
    wired) shift; exec python3 -m tests.carplay_lab.mhi2q.wired "$@" ;;
    fast|menu) exec python3 -m tests.carplay_lab.mhi2q.run "$@" ;;
    *) echo "usage: $0 {build|prepare|fast|menu|wired-prepare|wired} [options]" >&2; exit 2 ;;
esac
