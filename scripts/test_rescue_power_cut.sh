#!/bin/bash
# Cut the power at every file operation of the rescue card's stuff.sh, on a fake unit: the live
# usblauncher_otg.lua and medialauncher.json are always complete files, and running the card again finishes the job.
# cp, mv, rm and sync are replaced: number CUT_AT is the last one (a cp writes half), and nothing
# after it has any effect. A rename of a file that no sync followed counts as a fault.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
U=$T/unit; JARS=$U/mnt/app/eso/hmi/lsd/jars; LUA=$U/mnt/system/etc/usblauncher_otg.lua
MEDIA=$U/mnt/system/etc/eso/production/medialauncher.json
fail() { echo "FAIL ($sh, cut at operation $cut): $1"; exit 1; }

mkdir -p "$T/bin" "$T/card/config" "$T/card/apps"
echo 'LOG=/dev/null; TEE=tee' > "$T/card/config/BASICS"
for tool in card/apps/showimage card/apps/backup card/apps/launcher bin/mount; do
    printf '#!/bin/sh\nexit 0\n' > "$T/$tool"
done
cat > "$T/bin/op" <<'EOF'
#!/bin/bash
tool=${0##*/}
for last in "$@"; do :; done
# paths outside the fake unit belong to the machine that runs the test
case $tool:$last in sync:*|*:"$U"/*|rm:carplay_*) ;; *) exit 0 ;; esac
n=$(($(cat "$T/count") + 1)); echo $n > "$T/count"
[ "$n" -le "$CUT_AT" ] || exit 1
case $tool in
    sync) : > "$T/unsaved" ;;
    cp)
        echo "$last" >> "$T/unsaved"
        [ "$n" -lt "$CUT_AT" ] || { from=${@: -2:1}; head -c $(($(wc -c < "$from") / 2)) "$from" > "$last"; exit 1; } ;;
    mv) ! grep -qxF "${@: -2:1}" "$T/unsaved" || echo "$*" >> "$T/faults" ;;
esac
PATH=/bin:/usr/bin exec "$tool" "$@"
EOF
for tool in cp mv rm sync; do cp "$T/bin/op" "$T/bin/$tool"; done
# "on -f mmx <command>" runs the command on the fake unit
cat > "$T/bin/on" <<'EOF'
#!/bin/bash
shift 2
exec "${@//\/mnt\//$U/mnt/}"
EOF
chmod +x "$T"/bin/* "$T"/card/apps/*
sed -e "s#/net/mmx/fs/sda0/#$T/card/#" -e "s#/net/mmx#$U#g" "$ROOT/rescue_MoreIncredibleBash/Launcher/stuff.sh" > "$T/stuff.sh"
export T U

run() {   # run <last operation>
    echo 0 > "$T/count"; : > "$T/unsaved"
    CUT_AT=$1 PATH=$T/bin:$PATH "$sh" "$T/stuff.sh" x "$T/card" > "$T/log" 2>&1 || true
}
patched=$(seq 200); stock=$(seq 300 600)
patch_unit() {   # as an install leaves it; the two files differ, so a mix-up shows
    for u in "$LUA" "$MEDIA"; do
        { echo "${u##*/}"; echo "$patched"; } > "$u"; { echo "${u##*/}"; echo "$stock"; } > "$u.carplay-stock"
    done
    echo mod > "$JARS/carplay_hook.jar"
}
is() { [ "$(cat "$1")" = "${1##*/}
$2" ]; }
files() { ls -A "${1%/*}" | grep -c "^${1##*/}"; }
shells=
for sh in $(command -v mksh || true) $(command -v ksh || true) $(command -v bash); do
    shells="$shells ${sh##*/}"
    cut=1; total=1
    while [ "$cut" -le "$total" ]; do
        rm -rf "$U"; mkdir -p "$JARS" "${MEDIA%/*}"; : > "$T/faults"
        echo stock > "$JARS/lang_data.zip"
        patch_unit
        if [ "$total" = 1 ]; then   # count the operations first
            run 9999; total=$(cat "$T/count")
            [ "$total" -gt 10 ] || fail "only $total file operations seen"
            patch_unit
        fi
        run "$cut"
        for f in "$LUA" "$MEDIA"; do
            is "$f" "$patched" || is "$f" "$stock" || fail "${f##*/} is cut short"
        done
        run 9999
        for f in "$LUA" "$MEDIA"; do
            is "$f" "$stock" && { echo "${f##*/}"; echo "$stock"; } | cmp -s - "$f.carplay-stock" || fail "the second run does not restore ${f##*/}"
            [ "$(files "$f")" -eq 2 ] || fail "a temporary file of ${f##*/} is left"
        done
        [ "$(ls -A "$JARS")" = lang_data.zip ] || fail "the CarPlay jar is left"
        [ ! -s "$T/faults" ] || fail "renamed before it was saved: $(cat "$T/faults")"
        cut=$((cut + 1))
    done
    # no backup of one file: the installer never patched it; the other is still restored
    for f in "$LUA" "$MEDIA"; do
        [ "$f" = "$LUA" ] && other=$MEDIA || other=$LUA
        cut=none; patch_unit; rm "$f.carplay-stock"; run 9999
        is "$f" "$patched" && [ "$(files "$f")" -eq 1 ] || fail "${f##*/} changed without a backup"
        is "$other" "$stock" || fail "${other##*/} not restored when ${f##*/} has no backup"
    done
    # remote exec unavailable: must not rename without sync and must clean up staging temp
    cut=no-on; patch_unit; : > "$T/faults"
    mv "$T/bin/on" "$T/bin/on.real"; printf '#!/bin/sh\nexit 1\n' > "$T/bin/on"; chmod +x "$T/bin/on"
    run 9999
    mv "$T/bin/on.real" "$T/bin/on"
    [ ! -s "$T/faults" ] || fail "renamed without sync when on failed: $(cat "$T/faults")"
    [ "$(files "$LUA")" -eq 2 ] && [ "$(files "$MEDIA")" -eq 2 ] || fail "orphaned temp left when on failed"
done
echo "rescue card: power cut at each of $total file operations:$shells PASS"
