#!/bin/bash
# Unpack an MHI2Q head-unit update into the layout the installer tests read:
#   $CARPLAY_UNPACKED_ROOT/<NAME>/qnx6/MMX2QC/app/10/default/app/...
#   $CARPLAY_UNPACKED_ROOT/<NAME>/qnx6/MMX2QC/efs-sys/10/default/system/...
# usage: scripts/unpack_firmware.sh SOURCE NAME
#   SOURCE  the update as downloaded: a .7z/.zip, or a folder that holds MMX2QC/
#   NAME    e.g. MHI2Q_ER_AUG22_P5092_MU1329 (train + MU, as the tests expect)
# Needs 7zz (brew install sevenzip) for archives.  Only app.img and system.img are taken.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
[ $# -eq 2 ] || { sed -n '2,8p' "$0" | sed 's/^# \{0,1\}//'; exit 1; }
SRC=$1; NAME=$2
UNPACKED=${CARPLAY_UNPACKED_ROOT:-$ROOT/../../Tools/mhi2q-qemu/out/unpacked}
DEST=$UNPACKED/$NAME/qnx6/MMX2QC
IMGS="MMX2QC/app/10/default/app.img MMX2QC/efs-sys/10/default/system.img MMX2QC/img_ver.txt"

if [ -d "$SRC" ]; then
    RAW=$SRC
else
    SEVEN=$(command -v 7zz || command -v 7z) || { echo "error: need 7zz (brew install sevenzip)" >&2; exit 1; }
    RAW=$(mktemp -d); trap 'rm -rf "$RAW"' EXIT
    # shellcheck disable=SC2086
    "$SEVEN" x -y -o"$RAW" "$SRC" $IMGS > /dev/null
    # some archives wrap everything in one top folder
    [ -d "$RAW/MMX2QC" ] || RAW=$(dirname "$(find "$RAW" -path '*/MMX2QC/img_ver.txt' | head -1)")/..
fi
[ -f "$RAW/MMX2QC/app/10/default/app.img" ] || { echo "error: no MMX2QC/app/10/default/app.img in $SRC" >&2; exit 1; }
echo "image: $(cat "$RAW/MMX2QC/img_ver.txt" 2>/dev/null || echo '?')"

rm -rf "$DEST"; mkdir -p "$DEST"
python3 -I "$ROOT/tools/qnx6_extract.py" "$RAW/MMX2QC/efs-sys/10/default/system.img" "$DEST/efs-sys/10/default/system"
python3 -I "$ROOT/tools/qnx6_extract.py" "$RAW/MMX2QC/app/10/default/app.img" "$DEST/app/10/default/app"
echo "unpacked to $UNPACKED/$NAME"
