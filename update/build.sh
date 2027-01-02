#!/bin/bash
# Build the standalone probe and the isolated atlas exercise. No deployment.
set -euo pipefail
source_dir=$(cd "$(dirname "$0")" && pwd)
if [ "$#" != 2 ]; then echo "usage: bash update/build.sh host|qnx OUTPUT_DIRECTORY" >&2; exit 2; fi
mkdir -p "$2"
out=$(cd "$2" && pwd)
mono=$(cd "${MONOCYPHER_DIR:?set MONOCYPHER_DIR to the Monocypher 4.0.2 checkout}/src" && pwd)
cd "$mono"
shasum -a 256 -c - <<'HASH'
02174117935699d418443c75a558a287deb06ef8cf7c1adced61d9047d2f323d  monocypher.c
fcaf6ed771358bb4f40fba016f6518ae86ec02b1b877d2cc35ad92d3a26fd7b3  monocypher.h
97d581639dfa72be08a6d57deb7d79b736be001cb416819cab196d22559d242b  optional/monocypher-ed25519.c
3a3035181f991a158d0e1c7567258f0bae8ba0f1f23c5512b4a1db1b3c9730ce  optional/monocypher-ed25519.h
HASH
cd "$source_dir"
case "$1" in
    qnx)
        source ../scripts/qnx_toolchain.sh
        image="qnx65-armv7-toolchain:$(resolve_qnx_toolchain_variant)"
        user=$(resolve_docker_build_user)
        args=(--network=none --pull=never)
        if [ -n "$user" ]; then args+=(--user "$user"); fi
        docker run --rm --platform linux/amd64 "${args[@]}" \
            -v "$source_dir:/src:ro" -v "$mono:/mono:ro" -v "$out:/out" \
            -w /src --entrypoint /bin/bash "$image" /src/compile.sh qnx /mono /out
        ;;
    host) bash compile.sh host "$mono" "$out" ;;
    *) exit 2 ;;
esac
