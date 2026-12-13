#!/bin/sh
# clusterdump_MoreIncredibleBash/mod/custom.sh on a fake card and unit: numbered saves,
# MOST map mode detected, dmdt only queried with gs/gd/gc/ts, async screenshots copied and
# the temporary PNG removed, a hanging dmdt stopped by the time limit, and nothing written
# outside the card and the temporary dir.  Every POSIX/ksh shell here (QNX 6.5 /bin/sh is pdksh).
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
fail() { echo "FAIL ($1): $2"; exit 1; }

cat > "$T/dmdt" <<'EOF'
#!/bin/sh
echo "$*" >> "$CD_TEST_LOG"
case $1 in
    gs) echo "terminal: LVDS2"; echo "context id: 72" ;;
    gd) echo "displaymanager knows 7 displayables:" ;;
    gc) echo "displaymanager knows 87 contexts:" ;;
    ts) case $2 in
            0) (sleep 1; echo png0 > "$3") & ;;      # written async, after dmdt returns
            1) echo png1 > "$3" ;;
            4) sleep 30 ;;                           # hangs: must be stopped
        esac ;;
    *) echo "forbidden command $1"; exit 9 ;;
esac
EOF
printf '#!/bin/sh\necho "reader $*"\n' > "$T/reader"
chmod +x "$T/dmdt" "$T/reader"

shells=
for s in /bin/ksh /bin/mksh "$(command -v mksh 2>/dev/null)" /bin/dash /bin/sh; do [ -x "$s" ] && shells="$shells $s"; done
for sh in $shells; do
    rm -rf "$T/card" "$T/unit" "$T/tmp" "$T/log"; mkdir -p "$T/card" "$T/tmp" "$T/unit/mnt/app/eso/hmi" "$T/unit/mnt/system/etc/eso/production"
    cp -R "$ROOT/clusterdump_MoreIncredibleBash/mod" "$T/card/"
    : > "$T/unit/mnt/app/eso/hmi/enableKombiMapMOST"
    echo v > "$T/unit/mnt/app/eso/hmi/version.properties"
    echo '{}' > "$T/unit/mnt/system/etc/eso/production/displaymanager.json"
    before=$(find "$T/unit" -type f | sort | xargs cksum)
    env CD_ROOT="$T/unit" CD_TMP="$T/tmp" CD_DMDT="$T/dmdt" CD_PREADER="$T/reader" CD_LIMIT=2 CD_TEST_LOG="$T/log" \
        "$sh" "$T/card/mod/custom.sh" > /dev/null || fail "$sh" "run 1"
    env CD_ROOT="$T/unit" CD_TMP="$T/tmp" CD_DMDT="$T/dmdt" CD_PREADER="$T/reader" CD_LIMIT=2 CD_TEST_LOG="$T/log" \
        "$sh" "$T/card/mod/custom.sh" > /dev/null || fail "$sh" "run 2"
    O=$T/card/cluster_dump/001
    [ -d "$T/card/cluster_dump/002" ] || fail "$sh" "second save not numbered 002"
    grep -q 'clustermap  MOST' "$O/info.txt" || fail "$sh" "MOST map mode not detected"
    grep -q 'context id: 72' "$O/dmdt_gs.txt" && grep -q 'reader 0 3221356656' "$O/cluster_coding.txt" || fail "$sh" "queries missing"
    [ "$(cat "$O/screen_0.png")" = png0 ] && [ "$(cat "$O/screen_1.png")" = png1 ] || fail "$sh" "screenshots not saved"
    [ ! -e "$O/screen_4.png" ] && grep -q 'stopped after 2s' "$O/dmdt_ts_4.txt" || fail "$sh" "hanging dmdt not stopped"
    [ -f "$O/files/mnt_app_eso_hmi_version.properties" ] && [ -f "$O/files/mnt_system_etc_eso_production_displaymanager.json" ] || fail "$sh" "configs not copied"
    ! grep -vqE '^(gs|gd|gc|ts [014] .*)$' "$T/log" || fail "$sh" "dmdt called with: $(grep -vE '^(gs|gd|gc|ts)' "$T/log" | head -1)"
    [ "$before" = "$(find "$T/unit" -type f | sort | xargs cksum)" ] || fail "$sh" "unit files changed"
    sleep 1
    [ -z "$(ls "$T/tmp")" ] || fail "$sh" "temporary files left: $(ls "$T/tmp")"
done
echo "cluster dump M.I.B.: read-only, numbered saves, MOST mode, async screenshots, time limit:$shells PASS"
