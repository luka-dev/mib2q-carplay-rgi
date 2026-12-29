#!/bin/bash
# Pack the rescue card (rescue_MoreIncredibleBash/) as a release archive:
#
#   ./scripts/pack_rescue.sh <output.zip>
#
# The files sit at the ZIP root, so extracting over a prepared M.I.B. 3.7.1 card replaces
# M.I.B.'s own Launcher/stuff.sh. The archive holds no firmware file and no M.I.B. binary.
set -euo pipefail
[ "$#" -eq 1 ] || { echo "usage: $0 <output.zip>" >&2; exit 2; }
SRC=$(cd "$(dirname "$0")/../rescue_MoreIncredibleBash" && pwd)
case $1 in /*) ZIP_OUT=$1 ;; *) ZIP_OUT=$PWD/$1 ;; esac

[ -f "$SRC/Swdlautorun.txt" ] || { echo "error: missing rescue Swdlautorun.txt" >&2; exit 1; }
sh -n "$SRC/Launcher/stuff.sh" || { echo "error: rescue stuff.sh does not parse" >&2; exit 1; }
# A CR at a line end breaks every command of the script on the unit.
! LC_ALL=C grep -q $'\r' "$SRC/Launcher/stuff.sh" || { echo "error: rescue stuff.sh has CRLF line ends" >&2; exit 1; }
for jar in carplay_hook.jar carplay_hook_cn.jar; do
    grep -Eq "^CPF=.*[\" ]${jar}[\" ]" "$SRC/Launcher/stuff.sh" ||
        { echo "error: rescue stuff.sh does not remove $jar" >&2; exit 1; }
done

rm -f "$ZIP_OUT"
( cd "$SRC" && COPYFILE_DISABLE=1 zip -qrX "$ZIP_OUT" Swdlautorun.txt Launcher/stuff.sh README.md )
