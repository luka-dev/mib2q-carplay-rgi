#!/bin/bash
# The rescue card: scripts/pack_rescue.sh ships exactly the three card files, at the ZIP root
# and unchanged; the packed stuff.sh takes both CarPlay jars off a fake unit, restores the
# stock usblauncher_otg.lua and medialauncher.json when a backup exists, and leaves every other file alone.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
fail() { echo "FAIL: $1"; exit 1; }

bash "$ROOT/scripts/pack_rescue.sh" "$T/rescue.zip"
python3 - "$T/rescue.zip" "$ROOT/rescue_MoreIncredibleBash" <<'PY'
import sys
from pathlib import Path
from zipfile import ZipFile
with ZipFile(sys.argv[1]) as z:
    names = sorted(n for n in z.namelist() if not n.endswith('/'))
    assert names == ['Launcher/stuff.sh', 'README.md', 'Swdlautorun.txt'], names
    for n in names:
        assert z.read(n) == (Path(sys.argv[2]) / n).read_bytes(), n
    z.extractall(Path(sys.argv[1]).with_name('card'))
PY
grep -q 'pack_rescue.sh' "$ROOT/scripts/prepare_install.sh" || fail "prepare_install.sh does not build the rescue archive"

JARS=mnt/app/eso/hmi/lsd/jars; LUA=mnt/system/etc/usblauncher_otg.lua
MEDIA=mnt/system/etc/eso/production/medialauncher.json
mkdir -p "$T/bin" "$T/card/config" "$T/card/apps"
# M.I.B.'s own tools and the QNX commands the script calls
echo 'LOG=/dev/null; TEE=tee' > "$T/card/config/BASICS"
for tool in card/apps/showimage card/apps/backup card/apps/launcher bin/mount bin/on bin/sync; do
    printf '#!/bin/sh\nexit 0\n' > "$T/$tool"; chmod +x "$T/$tool"
done
for sh in $(command -v mksh || true) $(command -v ksh || true) $(command -v bash); do
    for backup in with without; do
        U=$T/unit; rm -rf "$U"; mkdir -p "$U/$JARS" "$U/${MEDIA%/*}"
        echo stock > "$U/$JARS/lang_data.zip"
        for jar in carplay_hook.jar carplay_hook_cn.jar ._carplay_hook.jar; do echo mod > "$U/$JARS/$jar"; done
        want=patched; [ "$backup" = without ] || want=stock
        for f in $LUA $MEDIA; do
            echo "patched ${f##*/}" > "$U/$f"
            [ "$backup" = without ] || echo "stock ${f##*/}" > "$U/$f.carplay-stock"
        done
        sed -e "s#/net/mmx/fs/sda0/#$T/card/#g" -e "s#/net/mmx##g" -e "s#/mnt/#$U/mnt/#g" \
            "$T/card/Launcher/stuff.sh" > "$T/stuff.sh"
        ! grep -qE '(^|[[:space:]"=])/mnt/' "$T/stuff.sh" || fail "$sh: un-rewritten host /mnt/ path"
        PATH="$T/bin:$PATH" "$sh" "$T/stuff.sh" x "$T/card" > "$T/log" 2>&1 || fail "$sh: stuff.sh failed"
        [ -z "$(find "$U/$JARS" -name '*carplay_hook*')" ] || fail "$sh: a CarPlay jar is left"
        [ "$(cat "$U/$JARS/lang_data.zip")" = stock ] || fail "$sh: a stock file was changed"
        for f in $LUA $MEDIA; do
            [ "$(cat "$U/$f")" = "$want ${f##*/}" ] || fail "$sh: ${f##*/} is not $want ($backup backup)"
        done
    done
done
echo "rescue card: release archive content, both jars removed, stock Lua and medialauncher.json restored PASS"
