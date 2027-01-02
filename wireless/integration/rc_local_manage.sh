#!/bin/sh
# Idempotent manager for the Wireless CarPlay autostart block in /mnt/app/root/rc.local
# and its guarded boot hook in /mnt/system/etc/boot/boot.sh (stock MHI2Q firmware has
# neither rc.local nor a boot.sh call to it).
# Preserves all existing user daemons (wlan_watchdog, ecm_watch, tailscale, etc.).
# Usage: rc_local_manage.sh install|rollback|check|preflight [rc_local_path] [boot_sh_path]
set -eu
PATH=/proc/boot:/bin:/sbin:/usr/bin:/usr/sbin:/mnt/app/armle/bin:/mnt/app/armle/usr/bin:${PATH:-}
export PATH

ACTION=${1:-}
RC_PATH=${2:-/mnt/app/root/rc.local}
BOOT_PATH=${3:-}
BACKUP="${RC_PATH}.carplay-stock"
CREATED_MARK="${RC_PATH}.carplay-created"
BEGIN_MARK="# >>> wireless-carplay-autostart >>>"
END_MARK="# <<< wireless-carplay-autostart <<<"
LEGACY_BEGIN_MARK="# >>> mhi2q-wireless-carplay-autostart >>>"
LEGACY_END_MARK="# <<< mhi2q-wireless-carplay-autostart <<<"
BOOT_HOOK='[ -x /mnt/app/root/rc.local ] && on -p 10 /mnt/app/root/rc.local &'

case "$ACTION" in
    install|rollback|check|preflight) ;;
    *) echo "usage: $0 install|rollback|check|preflight [rc_local_path] [boot_sh_path]" >&2; exit 2 ;;
esac

# Default boot.sh path only when caller omitted arg 3 and used default RC_PATH
if [ -z "$BOOT_PATH" ] && [ "$RC_PATH" = "/mnt/app/root/rc.local" ]; then
    if [ -f /mnt/system/etc/boot/boot.sh ]; then
        BOOT_PATH=/mnt/system/etc/boot/boot.sh
    elif [ -f /etc/boot/boot.sh ]; then
        BOOT_PATH=/etc/boot/boot.sh
    fi
fi
BOOT_BACKUP=""
if [ -n "$BOOT_PATH" ]; then
    BOOT_BACKUP="${BOOT_PATH}.carplay-stock"
fi

emit_block() {
    cat <<'BLOCK'
# >>> wireless-carplay-autostart >>>
# Wireless CarPlay SI-owned bootstrap + mDNS (single-instance via wireless_runtime)
if [ -x /mnt/app/root/hooks/wireless_si_runtime.sh ]; then
    _CP_LOG=${LOG:-/tmp/rc.local.log}
    if type respawn >/dev/null 2>&1; then
        respawn /bin/sh /mnt/app/root/hooks/wireless_si_runtime.sh
    else
        ( trap 'exit 0' 1 2 15; while true; do /bin/sh /mnt/app/root/hooks/wireless_si_runtime.sh >>"$_CP_LOG" 2>&1; sleep 3; done ) &
    fi
fi
# Runs what the CarPlay menu asks for (bug report); waits on a socket otherwise
if [ -x /mnt/app/root/hooks/carplay_companion.sh ]; then
    _CP_LOG=${LOG:-/tmp/rc.local.log}
    if type respawn >/dev/null 2>&1; then
        respawn /bin/sh /mnt/app/root/hooks/carplay_companion.sh
    else
        ( trap 'exit 0' 1 2 15; while true; do /bin/sh /mnt/app/root/hooks/carplay_companion.sh >>"$_CP_LOG" 2>&1; sleep 3; done ) &
    fi
fi
# <<< wireless-carplay-autostart <<<
BLOCK
}

emit_empty_scaffold() {
    cat <<'SCAFFOLD'
#!/bin/sh
# /mnt/app/root/rc.local — persistent HU autostart.
PATH=/proc/boot:/bin:/sbin:/usr/bin:/usr/sbin:/armle/sbin:/armle/bin:/armle/usr/sbin:/armle/usr/bin:/eso/bin:/eso/bin/apps
export PATH
LOG=/tmp/rc.local.log
echo "rc.local: start" >> "$LOG"

respawn() { ( trap 'exit 0' 1 2 15; while true; do "$@" >>"$LOG" 2>&1; echo "rc.local: $1 exited, restart in 3s" >>"$LOG"; sleep 3; done ) & }

echo "rc.local: done" >> "$LOG"
SCAFFOLD
}

strip_block() {
    awk -v b="$BEGIN_MARK" -v e="$END_MARK" -v lb="$LEGACY_BEGIN_MARK" -v le="$LEGACY_END_MARK" '
        $0 == b || $0 == lb { skip = 1; just_ended = 0; next }
        $0 == e || $0 == le { skip = 0; just_ended = 1; next }
        skip { next }
        just_ended && $0 == "" { just_ended = 0; next }
        { just_ended = 0; print }
    ' "$1"
}

has_block() {
    [ -f "$1" ] || return 1
    { grep -Fq "$BEGIN_MARK" "$1" && grep -Fq "$END_MARK" "$1"; } ||
        { grep -Fq "$LEGACY_BEGIN_MARK" "$1" && grep -Fq "$LEGACY_END_MARK" "$1"; }
}

boot_has_rc_local() {
    [ -n "$BOOT_PATH" ] && [ -f "$BOOT_PATH" ] &&
        awk '!/^[[:space:]]*#/ && index($0, "rc.local") > 0 { found = 1; exit } END { exit(found ? 0 : 1) }' "$BOOT_PATH"
}

same_text() {
    [ -f "$1" ] && [ -f "$2" ] && [ "$(cat "$1")" = "$(cat "$2")" ]
}

atomic_backup() {
    [ -e "$2" ] && return 0
    _btmp="${2}.carplay-tmp.$$"
    cp -p "$1" "$_btmp" && mv -f "$_btmp" "$2" || { rm -f "$_btmp"; return 1; }
}

if [ "$ACTION" = preflight ]; then
    if [ -n "$BOOT_PATH" ]; then
        [ -f "$BOOT_PATH" ] && [ ! -L "$BOOT_PATH" ] || {
            echo "rc_local_manage: missing boot.sh at $BOOT_PATH" >&2
            exit 1
        }
        if ! boot_has_rc_local; then
            grep -Fq 'startup.sh &' "$BOOT_PATH" || {
                echo "rc_local_manage: cannot find startup.sh anchor in $BOOT_PATH" >&2
                exit 1
            }
        fi
    fi
    exit 0
fi

if [ "$ACTION" = check ]; then
    [ -f "$RC_PATH" ] && grep -Fq "$BEGIN_MARK" "$RC_PATH" && grep -Fq "$END_MARK" "$RC_PATH" || exit 1
    if [ -n "$BOOT_PATH" ]; then
        boot_has_rc_local || exit 1
    fi
    exit 0
fi

PARENT=$(dirname "$RC_PATH")
[ -d "$PARENT" ] || mkdir -p "$PARENT"
TMP="${RC_PATH}.carplay-tmp.$$"
BOOT_TMP=""
[ -z "$BOOT_PATH" ] || BOOT_TMP="${BOOT_PATH}.carplay-tmp.$$"
SCAFFOLD_TMP="${RC_PATH}.carplay-scaf.$$"
trap 'rm -f "$TMP" "$SCAFFOLD_TMP" ${BOOT_TMP:+"$BOOT_TMP"}' 0 1 2 15

install_boot_hook() {
    [ -n "$BOOT_PATH" ] || return 0
    [ -f "$BOOT_PATH" ] && [ ! -L "$BOOT_PATH" ] || {
        echo "rc_local_manage: missing boot.sh at $BOOT_PATH" >&2
        return 1
    }
    if boot_has_rc_local; then
        return 0
    fi
    # Explicit || return 1 on every step: POSIX suppresses set -e when called inside `if !`.
    atomic_backup "$BOOT_PATH" "$BOOT_BACKUP" || {
        echo "rc_local_manage: failed to back up $BOOT_PATH" >&2
        return 1
    }
    awk -v hook="$BOOT_HOOK" '
        { print }
        !inserted && /startup\.sh &/ { print hook; inserted = 1 }
        END { if (!inserted) exit 42 }
    ' "$BOOT_PATH" > "$BOOT_TMP" || {
        echo "rc_local_manage: cannot insert boot hook into $BOOT_PATH (missing startup.sh & anchor or write error)" >&2
        rm -f "$BOOT_TMP"
        return 1
    }
    [ -s "$BOOT_TMP" ] &&
        awk '!/^[[:space:]]*#/ && index($0, "rc.local") > 0 { found = 1; exit } END { exit(found ? 0 : 1) }' "$BOOT_TMP" || {
        echo "rc_local_manage: staged $BOOT_TMP missing rc.local hook" >&2
        rm -f "$BOOT_TMP"
        return 1
    }
    sh -n "$BOOT_TMP" || {
        echo "rc_local_manage: staged $BOOT_TMP failed syntax check" >&2
        rm -f "$BOOT_TMP"
        return 1
    }
    chmod 755 "$BOOT_TMP" && mv -f "$BOOT_TMP" "$BOOT_PATH" || {
        echo "rc_local_manage: failed to activate $BOOT_PATH" >&2
        rm -f "$BOOT_TMP"
        return 1
    }
}

rollback_boot_hook() {
    [ -n "$BOOT_PATH" ] || return 0
    if [ -f "$BOOT_BACKUP" ]; then
        if [ -f "$BOOT_PATH" ] && grep -Fq "$BOOT_HOOK" "$BOOT_PATH"; then
            # Strip only our exact managed hook line so unrelated post-install boot.sh edits survive.
            awk -v hook="$BOOT_HOOK" '$0 != hook { print }' "$BOOT_PATH" > "$BOOT_TMP" &&
                [ -s "$BOOT_TMP" ] && sh -n "$BOOT_TMP" &&
                chmod 755 "$BOOT_TMP" && mv -f "$BOOT_TMP" "$BOOT_PATH" &&
                rm -f "$BOOT_BACKUP" && return 0
            rm -f "$BOOT_TMP"
        fi
        mv -f "$BOOT_BACKUP" "$BOOT_PATH" || return 1
    fi
}

if [ "$ACTION" = install ]; then
    if [ -f "$RC_PATH" ]; then
        if [ ! -e "$BACKUP" ] && [ ! -e "$CREATED_MARK" ] && ! has_block "$RC_PATH"; then
            atomic_backup "$RC_PATH" "$BACKUP"
        fi
        CLEAN="${RC_PATH}.carplay-clean.$$"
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

respawn() { ( trap 'exit 0' 1 2 15; while true; do "$@" >>"$LOG" 2>&1; echo "rc.local: $1 exited, restart in 3s" >>"$LOG"; sleep 3; done ) & }

SCAFFOLD
        emit_block >> "$TMP"
        printf '\necho "rc.local: done" >> "$LOG"\n' >> "$TMP"
        rm -f "$BACKUP"
        : > "$CREATED_MARK"
    fi
    sh -n "$TMP"
    chmod 755 "$TMP"
    mv -f "$TMP" "$RC_PATH"
    if ! install_boot_hook; then
        # Undo rc.local change if boot.sh hook failed
        if [ -f "$CREATED_MARK" ]; then
            rm -f "$RC_PATH" "$CREATED_MARK"
        elif [ -f "$BACKUP" ]; then
            mv -f "$BACKUP" "$RC_PATH"
        fi
        exit 1
    fi
    exit 0
fi

# rollback
if [ ! -f "$RC_PATH" ]; then
    rm -f "$BACKUP" "$CREATED_MARK"
    rollback_boot_hook
    exit 0
fi

KEEP_BOOT_HOOK=0
if has_block "$RC_PATH"; then
    strip_block "$RC_PATH" > "$TMP"
    sh -n "$TMP"
    if [ -f "$CREATED_MARK" ]; then
        emit_empty_scaffold > "$SCAFFOLD_TMP"
        if same_text "$TMP" "$SCAFFOLD_TMP"; then
            # rc.local was created solely by us and user made no custom edits: remove cleanly
            rm -f "$RC_PATH" "$TMP" "$CREATED_MARK" "$BACKUP"
        else
            # User added custom lines after install: preserve rc.local and keep boot hook working
            chmod 755 "$TMP"
            mv -f "$TMP" "$RC_PATH"
            rm -f "$CREATED_MARK" "$BACKUP"
            KEEP_BOOT_HOOK=1
        fi
    elif [ -f "$BACKUP" ] && same_text "$TMP" "$BACKUP"; then
        mv -f "$BACKUP" "$RC_PATH"
        rm -f "$TMP"
    else
        chmod 755 "$TMP"
        mv -f "$TMP" "$RC_PATH"
        rm -f "$BACKUP"
    fi
else
    rm -f "$BACKUP" "$CREATED_MARK"
fi

if [ "$KEEP_BOOT_HOOK" = 1 ]; then
    [ -z "$BOOT_BACKUP" ] || rm -f "$BOOT_BACKUP"
else
    rollback_boot_hook
fi
exit 0
