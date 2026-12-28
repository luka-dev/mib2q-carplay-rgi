# Shared by both M.I.B. cards. Keep the filesystem paths in custom.sh.
find_mp() {
    mp=${CARPLAY_MICROPYTHON:-}
    [ -n "$mp" ] && return 0
    for c in "$D/../apps/sbin/beta/micropython" /fs/sda0/apps/sbin/beta/micropython /fs/sdb0/apps/sbin/beta/micropython "$(command -v micropython 2>/dev/null)"; do
        [ -n "$c" ] && [ -f "$c" ] && { mp=$c; return 0; }
    done
    return 1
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
