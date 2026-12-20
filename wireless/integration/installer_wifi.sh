# Standard M.I.B. wireless install and upgrade. ConMan 0x3F57B91D is the
# partition behind M.I.B. wlan_channel (integer keys 3 and 4).
wifi_read_int() {
    value=$("$reader" -t int 1062713629 "$1") || return 1
    case "$value" in ''|*[!0-9]*) return 1 ;; esac
    echo "$value"
}

wifi_write_int() {
    "$writer" --flush -t int 1062713629 "$1" "$2" &&
        [ "$(wifi_read_int "$1")" = "$2" ]
}

wifi_apply_defaults() (
    channel=1
    power=15
    reader=${CARPLAY_PERSIST_READER:-/mnt/app/eso/bin/dumb_persistence_reader}
    writer=${CARPLAY_PERSIST_WRITER:-/mnt/app/eso/bin/dumb_persistence_writer}
    [ -x "$reader" ] || reader=/eso/bin/dumb_persistence_reader
    [ -x "$writer" ] || writer=/eso/bin/dumb_persistence_writer

    # Unknown firmware may lack these tools or the ConMan partition. Leave
    # both keys alone unless we can read and restore the original pair.
    if [ ! -x "$reader" ] || [ ! -x "$writer" ] ||
       ! old_channel=$(wifi_read_int 3) || ! old_power=$(wifi_read_int 4); then
        echo "  WARN Wi-Fi persistence unavailable, skipping saved channel and TX power"
        exit 0
    fi
    echo "  Wi-Fi channel: $old_channel -> $channel, TX power: $old_power -> $power dBm"
    pending=$WIRELESS_DIR/wifi_channel_pending
    created_pending=
    restore_wifi() {
        echo "  ERROR Wi-Fi settings failed, restoring previous values"
        if [ "$1" = power ]; then
            wifi_write_int 4 "$old_power" || echo "  ERROR restore TX power to $old_power dBm manually"
        fi
        if [ "$old_channel" != "$channel" ]; then
            if wifi_write_int 3 "$old_channel"; then
                if [ -n "$created_pending" ]; then rm -f "$pending"; fi
            else
                echo "  ERROR restore channel $old_channel manually"
            fi
        fi
        exit 1
    }
    if [ "$old_channel" != "$channel" ]; then
        # The current boot's uaputl.cfg and install cache still have the old channel.
        if [ ! -f "$pending" ]; then
            echo "$channel" > "$pending" || exit 1
            created_pending=1
        fi
        wifi_write_int 3 "$channel" || restore_wifi channel
    fi
    if [ "$old_power" != "$power" ]; then
        wifi_write_int 4 "$power" || restore_wifi power
    fi
    echo "  Wi-Fi settings verified. Reboot to apply."
)
