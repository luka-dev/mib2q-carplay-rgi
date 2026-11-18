#!/usr/bin/env bash
# Build the October split-image graphics/USB engine from its preserved source archive.
set -euo pipefail
if [[ $# != 2 ]]; then echo "usage: $0 mhi2q-qemu.zip NEW_BUILD_DIRECTORY" >&2; exit 2; fi
archive=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
expected=662834d113a4089d9394c616c4817b2bb81278c3ce84578ef6adbb18f50cac97
actual=$(shasum -a 256 "$archive" | cut -d ' ' -f 1)
[[ "$actual" == "$expected" ]] || { echo "Unexpected MU1316 BSP archive SHA-256" >&2; exit 1; }
if [[ -d "$2" ]]; then
    [[ -f "$2/.source-sha256" && "$(cat "$2/.source-sha256")" == "$expected" ]] ||
        { echo "Choose a new build directory" >&2; exit 1; }
else
    mkdir -p "$(dirname "$2")"
    mkdir "$2"
    printf '%s\n' "$expected" > "$2/.source-sha256"
fi
out=$(cd "$2" && pwd)
cd "$out"
/usr/bin/unzip -qo "$archive" 'mhi2q-qemu/host/*' 'mhi2q-qemu/shared/*' \
    'mhi2q-qemu/scripts/common.sh' 'mhi2q-qemu/scripts/build/30_host_renderer.sh'
cd mhi2q-qemu
# The renderer only needs its source and the default project-relative output.
touch config.env
sh scripts/build/30_host_renderer.sh
export GLPASS_RENDER_LIB="$PWD/out/libglpassrender_gl.a"
cd host/qemu
mkdir -p build
cd build
AR=/usr/bin/ar RANLIB=/usr/bin/ranlib ../configure --target-list=arm-softmmu \
    --disable-capstone --disable-docs --disable-fuse --disable-werror --disable-debug-info \
    --enable-fdt=internal --disable-download --python="${MHI2Q_BUILD_PYTHON:-$(command -v python3.12)}"
ninja -j "${MHI2Q_BUILD_JOBS:-4}" qemu-system-arm
./qemu-system-arm --version
echo "$PWD/qemu-system-arm"
