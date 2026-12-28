# Standard M.I.B. wireless install and upgrade. ConMan 0x3F57B91D is the
# partition behind M.I.B. wlan_channel (integer keys 3, 4 and optional 5:
# default channel, default TX power, and ETSI ED-MAC / LBT enable).
wifi_read_int() {
    value=$("$reader" -t int 1062713629 "$1" 2>/dev/null) || return 1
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
    edmac=0
    reader=${CARPLAY_PERSIST_READER:-/mnt/app/eso/bin/dumb_persistence_reader}
    writer=${CARPLAY_PERSIST_WRITER:-/mnt/app/eso/bin/dumb_persistence_writer}
    [ -x "$reader" ] || reader=/eso/bin/dumb_persistence_reader
    [ -x "$writer" ] || writer=/eso/bin/dumb_persistence_writer

    # Unknown firmware may lack these tools or the ConMan partition. Leave
    # all keys alone unless we can read and restore the original channel/power pair.
    if [ ! -x "$reader" ] || [ ! -x "$writer" ] ||
       ! old_channel=$(wifi_read_int 3) || ! old_power=$(wifi_read_int 4); then
        echo "  WARN Wi-Fi persistence unavailable, skipping saved channel, TX power and ED-MAC"
        exit 0
    fi
    # Key 5 (WLAN::edMacEnable) is optional: ConMan treats an absent key as 0.
    old_edmac=
    has_edmac=
    if old_edmac=$(wifi_read_int 5); then
        has_edmac=1
        echo "  Wi-Fi channel: $old_channel -> $channel, TX power: $old_power -> $power dBm, ED-MAC: $old_edmac -> $edmac"
    else
        echo "  Wi-Fi channel: $old_channel -> $channel, TX power: $old_power -> $power dBm, ED-MAC: absent (already off)"
    fi
    pending=$WIRELESS_DIR/wifi_channel_pending
    created_pending=
    restore_wifi() {
        echo "  ERROR Wi-Fi settings failed, restoring previous values"
        if [ "$1" = edmac ] && [ -n "$has_edmac" ] && [ "$old_edmac" != "$edmac" ]; then
            wifi_write_int 5 "$old_edmac" || echo "  ERROR restore ED-MAC to $old_edmac manually"
        fi
        if [ "$1" = power ] || { [ "$1" = edmac ] && [ "$old_power" != "$power" ]; }; then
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
    if [ -n "$has_edmac" ] && [ "$old_edmac" != "$edmac" ]; then
        wifi_write_int 5 "$edmac" || restore_wifi edmac
    fi
    echo "  Wi-Fi settings verified. Reboot to apply."
)
