#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/../.."
source scripts/qnx_toolchain.sh
out=build/cabin-test/mmi
mkdir -p "$out"
image=qnx65-armv7-toolchain:$(resolve_qnx_toolchain_variant)
docker run --rm --platform=linux/amd64 -u "$(id -u):$(id -g)" -v "$PWD:/src" -w /src "$image" \
    arm-unknown-nto-qnx6.5.0eabi-gcc -std=gnu99 -Wall -Wextra -Werror -O2 \
    tools/cabin-lab/capture.c -o "$out/cabin-rec"
CARPLAY_CABIN_LAB=1 OUTDIR_REL=$out bash scripts/build_hook.sh
LC_ALL=C grep -aFq '/carplay-cabin-measure-v1' "$out/libcarplay_hook.so"
echo "Lab only. No connection or deployment performed."
