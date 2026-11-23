#!/bin/sh
# Idempotent manager for the Wireless CarPlay autostart block in /mnt/app/root/rc.local.
# Preserves all existing user daemons (wlan_watchdog, ecm_watch, tailscale, etc.).
# Usage: rc_local_manage.sh install|rollback|check [rc_local_path]
set -eu

ACTION=${1:-}
RC_PATH=${2:-/mnt/app/root/rc.local}
BACKUP="${RC_PATH}.si-wireless-prev"
BEGIN_MARK="# >>> mhi2q-wireless-carplay-autostart >>>"
END_MARK="# <<< mhi2q-wireless-carplay-autostart <<<"

case "$ACTION" in
    install|rollback|check) ;;
    *) echo "usage: $0 install|rollback|check [rc_local_path]" >&2; exit 2 ;;
esac

emit_block() {
    cat <<'BLOCK'
# >>> mhi2q-wireless-carplay-autostart >>>
# Wireless CarPlay SI-owned bootstrap + mDNS + PF reload (single-instance via wireless_runtime)
if [ -x /mnt/app/root/hooks/wireless_si_runtime.sh ]; then
    if [ -x /mnt/app/root/hooks/pf_reload_wireless.sh ]; then
        /bin/sh /mnt/app/root/hooks/pf_reload_wireless.sh >> "$LOG" 2>&1
    fi
    respawn /bin/sh /mnt/app/root/hooks/wireless_si_runtime.sh
fi
# <<< mhi2q-wireless-carplay-autostart <<<
BLOCK
}

strip_block() {
    awk -v b="$BEGIN_MARK" -v e="$END_MARK" '
        $0 == b { skip = 1; just_ended = 0; next }
        $0 == e { skip = 0; just_ended = 1; next }
        skip { next }
        just_ended && $0 == "" { just_ended = 0; next }
        { just_ended = 0; print }
    ' "$1"
}

if [ "$ACTION" = check ]; then
    [ -f "$RC_PATH" ] && grep -Fq "$BEGIN_MARK" "$RC_PATH" && grep -Fq "$END_MARK" "$RC_PATH"
    exit $?
fi

PARENT=$(dirname "$RC_PATH")
[ -d "$PARENT" ] || mkdir -p "$PARENT"
TMP="${RC_PATH}.mhi2q-tmp.$$"
trap 'rm -f "$TMP"' 0 1 2 15

if [ "$ACTION" = install ]; then
    if [ -f "$RC_PATH" ]; then
        if [ ! -e "$BACKUP" ] && ! grep -Fq "$BEGIN_MARK" "$RC_PATH"; then
            cp -p "$RC_PATH" "$BACKUP"
        fi
        CLEAN="${RC_PATH}.mhi2q-clean.$$"
        strip_block "$RC_PATH" > "$CLEAN"
        if grep -Fq 'echo "rc.local: done"' "$CLEAN"; then
            awk -v block="$(emit_block)" '
                !inserted && index($0, "echo \"rc.local: done\"") > 0 {
                    print block
                    print ""
                    inserted = 1
                }
                { print }
            ' "$CLEAN" > "$TMP"
        else
            cat "$CLEAN" > "$TMP"
            printf '\n' >> "$TMP"
            emit_block >> "$TMP"
        fi
        rm -f "$CLEAN"
    else
        cat > "$TMP" <<'SCAFFOLD'
#!/bin/sh
# /mnt/app/root/rc.local — persistent HU autostart.
PATH=/proc/boot:/bin:/sbin:/usr/bin:/usr/sbin:/armle/sbin:/armle/bin:/armle/usr/sbin:/armle/usr/bin:/eso/bin:/eso/bin/apps
export PATH
LOG=/tmp/rc.local.log
echo "rc.local: start" >> "$LOG"

respawn() { ( while true; do "$@" >>"$LOG" 2>&1; echo "rc.local: $1 exited, restart in 3s" >>"$LOG"; sleep 3; done ) & }

SCAFFOLD
        emit_block >> "$TMP"
        printf '\necho "rc.local: done" >> "$LOG"\n' >> "$TMP"
    fi
    sh -n "$TMP"
    chmod 755 "$TMP"
    mv -f "$TMP" "$RC_PATH"
    exit 0
fi

# rollback
if [ ! -f "$RC_PATH" ]; then
    rm -f "$BACKUP"
    exit 0
fi

if grep -Fq "$BEGIN_MARK" "$RC_PATH"; then
    # Remove the marker block AND any single blank separator line inserted directly before "rc.local: done"
    awk -v b="$BEGIN_MARK" -v e="$END_MARK" '
        $0 == b { skip = 1; just_ended = 0; next }
        $0 == e { skip = 0; just_ended = 1; next }
        skip { next }
        just_ended && $0 == "" { just_ended = 0; next }
        { just_ended = 0; print }
    ' "$RC_PATH" > "$TMP"
    sh -n "$TMP"
    if [ -f "$BACKUP" ] && cmp -s "$TMP" "$BACKUP"; then
        mv -f "$BACKUP" "$RC_PATH"
        rm -f "$TMP"
    else
        chmod 755 "$TMP"
        mv -f "$TMP" "$RC_PATH"
        rm -f "$BACKUP"
    fi
elif [ -f "$BACKUP" ]; then
    rm -f "$BACKUP"
fi
exit 0
