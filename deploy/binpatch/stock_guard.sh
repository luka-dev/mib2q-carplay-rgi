# Shared by both M.I.B. cards. Keep the filesystem paths in custom.sh.
find_mp() {
    mp=${CARPLAY_MICROPYTHON:-}
    [ -n "$mp" ] && return 0
    for c in "$D/../apps/sbin/beta/micropython" /fs/sda0/apps/sbin/beta/micropython /fs/sdb0/apps/sbin/beta/micropython "$(command -v micropython 2>/dev/null)"; do
        [ -n "$c" ] && [ -f "$c" ] && { mp=$c; return 0; }
    done
    return 1
}

# One installer or uninstaller at a time: clean_leftovers would delete the other one's files.
# Use atomic mkdir so two concurrent runs cannot both pass a stale-PID check. RUN_DIR is
# /ramdisk: RAM, so a power cut never leaves this lock behind. It cannot be /tmp, which is
# /dev/shmem on the unit and has no mkdir. The unit has no rmdir binary either: use rm -rf.
_run_dir=${RUN_DIR:-/ramdisk}
RUN_LOCK=${_run_dir%/}/carplay_installer.lock
_LOCK_OWNED=0
_RECLAIM_OWNED=0
_cleanup_run_lock() {
    [ "$_RECLAIM_OWNED" = 1 ] && { rm -rf "${RUN_LOCK}.reclaim"; _RECLAIM_OWNED=0; }
    [ "$_LOCK_OWNED" = 1 ] && { rm -rf "$RUN_LOCK"; _LOCK_OWNED=0; }
}
single_run() {
    trap '_cleanup_run_lock' 0
    trap '_cleanup_run_lock; exit 130' 2
    trap '_cleanup_run_lock; exit 143' 15
    trap '_cleanup_run_lock; exit 129' 1
    _try=0
    while ! mkdir "$RUN_LOCK" 2>/dev/null; do
        if [ ! -d "$RUN_LOCK" ]; then
            echo "FAILED: cannot create installer lock $RUN_LOCK - nothing was changed"
            return 1
        fi
        if [ -f "$RUN_LOCK/pid" ]; then
            _pid=$(cat "$RUN_LOCK/pid" 2>/dev/null)
            if [ -n "$_pid" ]; then
                if [ "$_pid" != $$ ] && kill -0 "$_pid" 2>/dev/null; then
                    echo "FAILED: another CarPlay install or uninstall is still running - nothing was changed"
                    return 1
                fi
                if mkdir "${RUN_LOCK}.reclaim" 2>/dev/null; then
                    _RECLAIM_OWNED=1
                    _pid2=$(cat "$RUN_LOCK/pid" 2>/dev/null)
                    if [ -n "$_pid2" ] && { [ "$_pid2" = $$ ] || ! kill -0 "$_pid2" 2>/dev/null; }; then
                        rm -rf "$RUN_LOCK"
                    fi
                    rm -rf "${RUN_LOCK}.reclaim"
                    _RECLAIM_OWNED=0
                fi
            fi
        fi
        _try=$((_try + 1))
        if [ "$_try" -ge 5 ]; then
            echo "FAILED: another CarPlay install or uninstall is still running - nothing was changed"
            return 1
        fi
        sleep 1
    done
    _LOCK_OWNED=1
    if ! (echo $$ > "$RUN_LOCK/pid.$$" && mv -f "$RUN_LOCK/pid.$$" "$RUN_LOCK/pid"); then
        _cleanup_run_lock
        echo "FAILED: cannot write installer lock $RUN_LOCK/pid - nothing was changed"
        return 1
    fi
}

# Remove the temporary files of a run that lost power. They carry our own suffixes, and
# no patched or backed-up file does. A left Wi-Fi lock would block every later install.
clean_leftovers() {
    _a=${APP_DIR%/}; _e=${ETC_DIR%/}
    for _d in $_a/root $_a/root/hooks $_a/root/hooks/mfi $_a/root/si-wireless $_a/eso/bin/apps $_a/eso/lib \
              $_a/eso/hmi/lsd/jars $_a/eso/hmi/lsd/images $_a/eso/hmi/lsd/images/HMIEarlyAppsEvoHigh \
              $_a/armle/lib/dll $_a/armle/usr/sbin $_e $_e/boot $_e/scripts $_e/eso/production $_e/acdb/mmx2_8064; do
        for _l in $_d/*.carplay-staged $_d/*.carplay-new $_d/*.carplay-new.* $_d/*.carplay-chk $_d/*.carplay-prev8.* \
                  $_d/*.carplay-stock.tmp.* $_d/*.carplay-stock.repair.* $_d/.carplay-stock-train.tmp.* \
                  $_d/*.carplay-tmp.* $_d/*.carplay-scaf.* $_d/*.carplay-clean.*; do
            [ -f "$_l" ] || continue
            rm -f "$_l" && echo "  removed $_l (left by an interrupted run)"
        done
        for _l in $_d/*.carplay-install-lock; do
            [ -d "$_l" ] || continue
            rm -rf "$_l" && echo "  removed $_l (left by an interrupted run)"
        done
    done
    return 0
}

# ---- E2P / firmware / foreign-mod gates --------------------------------------
e2p_bytes() {
    out=$STOCK_TMP/carplay_e2p.$$
    $1 > "$out" 2>/dev/null &
    p=$!; i=0
    while kill -0 $p 2>/dev/null && [ $i -lt 10 ]; do sleep 1; i=$((i+1)); done
    kill $p 2>/dev/null
    while read -r addr rest; do
        case $addr in 0x*|0X*) ;; *) continue ;; esac
        for tok in $rest; do
            while [ -n "$tok" ]; do
                b=${tok%"${tok#??}"}; tok=${tok#??}
                case $b in [0-9a-fA-F][0-9a-fA-F]) echo "$b" ;; *) break ;; esac
            done
        done
    done < "$out"
    rm -f "$out"
}

E2P_READ=${E2P_READ:-"on -f rcc /usr/apps/modifyE2P r 3A0 19"}
read_train() {
    TRAIN=
    for b in $(e2p_bytes "$E2P_READ"); do
        d=$((16#$b))
        c=$(printf "\\$((d/64))$((d/8%8))$((d%8))")
        case $c in
            [A-Za-z0-9_]) TRAIN=$TRAIN$c ;;
            *) [ -z "$TRAIN" ] || break ;;
        esac
    done
}

# Heal a legacy 4-byte re-arm SI that an earlier release backed up as .carplay-stock
# (e.g. bundle_mu1316_p5087 followed by an older wireless install) back to exact pure
# stock before check_stock verifies backups. Strictly no-op unless STOCK_TRAIN matches
# (if present) and stock_guard.py proves .carplay-stock is uniquely legacy 4-byte SI
# compatible with live SI_BIN.
repair_legacy_si_stock() {
    if [ -e "$STOCK_TRAIN" ]; then
        [ -n "$TRAIN" ] && [ "$(cat "$STOCK_TRAIN")" = "$TRAIN" ] || return 0
    fi
    [ -f "$SI_BIN" ] && [ ! -L "$SI_BIN" ] &&
        [ -f "$SI_BIN.carplay-stock" ] && [ ! -L "$SI_BIN.carplay-stock" ] || return 0
    find_mp || return 0
    "$mp" -X heapsize=32M "$RES/stock_guard.py" --is-legacy-si-stock "$SI_BIN" || return 0
    mount -uw /mnt/app 2>/dev/null || true
    _rtmp=$SI_BIN.carplay-stock.repair.$$
    rm -f "$_rtmp"
    if "$mp" -X heapsize=32M "$RES/stock_guard.py" --repair-legacy-si-stock "$SI_BIN" "$_rtmp" &&
       chmod 755 "$_rtmp" && mv -f "$_rtmp" "$SI_BIN.carplay-stock"; then
        echo "  repaired legacy 4-byte stock backup $SI_BIN.carplay-stock to pure stock"
        return 0
    fi
    rm -f "$_rtmp"
    echo "FAILED: could not repair legacy stock backup $SI_BIN.carplay-stock. Files preserved."
    return 1
}

# The train must be read before the first payload change or restore, including
# rollback of the wireless autostart. Never rebase an existing set of backups.
check_stock() {
    if [ -e "$STOCK_TRAIN" ]; then
        [ -n "$TRAIN" ] && [ "$(cat "$STOCK_TRAIN")" = "$TRAIN" ] || {
            echo "FAILED: stock backups belong to a different or unreadable firmware train. Files preserved."
            return 1
        }
    fi
    for _live in "$BT_BIN" "$SI_BIN" "$WIFI_SO"; do
        [ -e "$_live.carplay-stock" ] || [ -L "$_live.carplay-stock" ] || continue
        [ -f "$_live" ] && [ ! -L "$_live" ] &&
            [ -f "$_live.carplay-stock" ] && [ ! -L "$_live.carplay-stock" ] &&
            find_mp && "$mp" -X heapsize=32M "$RES/stock_guard.py" "$_live" || {
            echo "FAILED: cannot verify stock backup for $_live. Files preserved."
            return 1
        }
    done
    return 0
}

record_train() {
    [ -e "$STOCK_TRAIN" ] && return 0
    printf '%s\n' "$TRAIN" > "$STOCK_TRAIN.tmp.$$" &&
        mv -f "$STOCK_TRAIN.tmp.$$" "$STOCK_TRAIN" && return 0
    rm -f "$STOCK_TRAIN.tmp.$$"
    echo "FAILED: could not record firmware train for stock backups"
    return 1
}
