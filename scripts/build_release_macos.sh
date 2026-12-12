#!/bin/bash
# Build the release packages on macOS (Apple Silicon): check the host tools, build the
# missing QNX toolchain images, then run scripts/prepare_install.sh.
# Output: build/install_wireless_<stamp>.zip and build/uninstall_wireless_<stamp>.zip.
#
# One-time host setup (the script stops and names whatever is missing):
#   brew install binutils lld sevenzip     # readelf for the library checks, ld.lld for the wireless graft
#   brew install --cask zulu@8             # JDK 8: the Java patch compiles with -source/-target 1.4 (asks for sudo)
#   Python 3.10+ (python3)                 # scripts/network_patcher.py
#   Docker Desktop, running
#   git clone <toolchain fork> ../qnx65-armv7-toolchain   (or set QNX_TOOLCHAIN_DIR)
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
TOOLCHAIN_DIR=${QNX_TOOLCHAIN_DIR:-$ROOT/../qnx65-armv7-toolchain}
missing=0
need() { echo "missing: $1"; echo "    $2"; missing=1; }

# readelf / ld.lld from Homebrew (binutils is keg-only)
BREW=$(command -v brew >/dev/null && brew --prefix || echo /opt/homebrew)
for d in "$BREW/opt/binutils/bin" "$BREW/opt/lld/bin" "$BREW/opt/llvm/bin"; do
    [ -d "$d" ] && PATH=$PATH:$d
done
export PATH
command -v readelf >/dev/null || command -v llvm-readelf >/dev/null || need readelf "brew install binutils"
command -v ld.lld >/dev/null || need ld.lld "brew install lld"
python3 -c 'import sys; sys.exit(sys.version_info < (3, 10))' 2>/dev/null || need "Python 3.10+" "brew install python"
if [ -z "${JAVA8_HOME:-}" ]; then
    J=$(/usr/libexec/java_home -v 1.8 2>/dev/null || true)
    [ -n "$J" ] && "$J/bin/javac" -version 2>&1 | grep -q ' 1\.8\.' && export JAVA8_HOME=$J ||
        need "JDK 8" "brew install --cask zulu@8   (or set JAVA8_HOME)"
fi
docker info >/dev/null 2>&1 || need "a running Docker" "start Docker Desktop"
[ $missing = 0 ] || exit 1

# QNX toolchain images; an image build sometimes drops with 'error reading from server: EOF'
# under amd64 emulation: it is retried once.
for tag in 8.5 8.5-rust; do
    docker image inspect "qnx65-armv7-toolchain:$tag" >/dev/null 2>&1 && continue
    [ -x "$TOOLCHAIN_DIR/host-scripts/qnx-run.sh" ] ||
        { echo "missing: image qnx65-armv7-toolchain:$tag and no toolchain checkout at $TOOLCHAIN_DIR (set QNX_TOOLCHAIN_DIR)"; exit 1; }
    echo "=== building qnx65-armv7-toolchain:$tag"
    (cd "$TOOLCHAIN_DIR" && { ./host-scripts/qnx-run.sh build "$tag" || ./host-scripts/qnx-run.sh build "$tag"; })
done

cd "$ROOT"
./scripts/prepare_install.sh "$@"
echo
ls -la build/install_wireless_*.zip build/uninstall_wireless_*.zip | tail -2
for z in $(ls -t build/install_wireless_*.zip | head -1) $(ls -t build/uninstall_wireless_*.zip | head -1); do
    unzip -tq "$z" >/dev/null && echo "zip ok: $z" || { echo "zip BROKEN: $z"; exit 1; }
done
