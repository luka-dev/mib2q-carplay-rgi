#!/usr/bin/env bash
#
# Which UpMix levels play differently from a git ref?  For a change meant for one level, this is
# the check that the others still give the same samples.
#
#   ./scripts/upmix_level_diff.sh [-r REF] song.wav [song.wav ...]     (REF defaults to HEAD)
#
# Renders each 48 kHz / 16-bit stereo WAV with the car's calibration and LFE assist (--vehicle on)
# and the shipped mask net at OFF, NORMAL and INTENSE, once from the working tree and once from REF, and prints
# SAME or DIFF per level.  Exit status 0 either way; it reports, the change's author judges.
# Host compiler only: equal samples here are strong evidence, not proof, for the unit's build.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
REF=HEAD
if [ "${1:-}" = "-r" ]; then REF="$2"; shift 2; fi
[ "$#" -ge 1 ] || { echo "usage: $0 [-r REF] song.wav [song.wav ...]"; exit 2; }

OUT="$ROOT/build/upmix_level_diff"
MASK="$ROOT/models/scene-masknet-v2/scene_masknet_v2.bin"
SOURCES=(stereo_upmix soundcheck scene_engine_math scene_clusters scene_engine scene_mask scene_voc scene_mask_worker)
rm -rf "$OUT"; mkdir -p "$OUT/ref"
git -C "$ROOT" archive "$REF" hook/audio tools/stereo-upmix-render/scene_render_hook.c | tar -x -C "$OUT/ref"

build() {   # source root, output binary
    local files=() s
    for s in "${SOURCES[@]}"; do [ -f "$1/hook/audio/$s.c" ] && files+=("$1/hook/audio/$s.c"); done   # a REF from before a file existed builds without it
    "${CC:-cc}" -std=gnu99 -O2 -ffp-contract=off -I"$1/hook" -I"$1/hook/audio" \
        "$1/tools/stereo-upmix-render/scene_render_hook.c" "${files[@]}" -lm -lpthread -o "$2"
}
build "$ROOT" "$OUT/render_tree"
build "$OUT/ref" "$OUT/render_ref"

for wav in "$@"; do
    for level in off normal intense; do
        for side in tree ref; do
            "$OUT/render_$side" --vehicle on --level "$level" --mask-blob "$MASK" "$wav" "$OUT/$side.wav" 2>"$OUT/err.txt" ||
                { echo "error: the $side render failed:"; tail -3 "$OUT/err.txt"
                  [ "$side" = ref ] && echo "(a REF from before the --vehicle/--level options cannot be compared)"
                  exit 1; }
        done
        cmp -s "$OUT/tree.wav" "$OUT/ref.wav" && verdict=SAME || verdict=DIFF
        printf '%-8s %s  %s\n' "$level" "$verdict" "$(basename "$wav")"
    done
done
