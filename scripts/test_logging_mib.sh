#!/bin/sh
# logging_MoreIncredibleBash/mod/custom.sh on a fake card: numbered saves 001/002,
# /tmp logs and captures copied, shared-memory objects skipped, verbose marker made
# by run 1 and reported by run 2.  Every POSIX/ksh shell here (QNX 6.5 /bin/sh is pdksh).
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
fail() { echo "FAIL ($1): $2"; exit 1; }
shells=
for s in /bin/ksh /bin/mksh "$(command -v mksh 2>/dev/null)" /bin/dash /bin/sh; do [ -x "$s" ] && shells="$shells $s"; done
for sh in $shells; do
    rm -rf "$T/card" "$T/src"; mkdir -p "$T/card" "$T/src"
    cp -R "$ROOT/logging_MoreIncredibleBash/mod" "$T/card/"
    # Keep all firmware fixtures on the temporary card's simulated MMX.
    sed "s|/mnt/|$T/mnt/|g" "$ROOT/logging_MoreIncredibleBash/mod/custom.sh" > "$T/card/mod/custom.sh"
    cfg=$T/mnt/system/etc/eso/production
    policy=$T/mnt/persist/carplay
    mkdir -p "$cfg" "$policy" "$T/mnt/app/root/si-wireless"
    for json in smartphone_integrator.json dio_manager.json; do
        echo "active $json" > "$cfg/$json"
        echo "stock $json" > "$cfg/$json.carplay-stock"
    done
    echo binary > "$T/mnt/app/root/si-wireless/smartphone_integrator"
    printf 'version=1\nwireless=1\nusb=1\nauto=0\nbt_guard=1\n' > "$T/switches"
    { cat "$T/switches"; printf 'last_used=PHONE\nknown=PHONE\ndenied=OTHER\n'; } > "$policy/wireless_policy.conf"
    echo startup > "$T/src/carplay_si_startup.log"
    echo h > "$T/src/carplay_hook.log"; echo a > "$T/src/spatial_apap_1.bin"; echo s > "$T/src/shmem_obj"
    rm -rf "$T/core"; mkdir "$T/core"; echo j > "$T/core/j9.core.gz"; : > "$T/core/EBNavFreezeLog.9"
    for k in 1 2 3 4 5 6 7; do echo e > "$T/src/smartphone_integrator_error_$k.tar.gz"; done
    CP_LOG_SRC=$T/src CP_CORE_SRC=$T/core "$sh" "$T/card/mod/custom.sh" > /dev/null || fail "$sh" "run 1"
    : > "$T/src/carplay_si_control.sock"
    rm "$cfg/dio_manager.json.carplay-stock"
    CP_LOG_SRC=$T/src CP_CORE_SRC=$T/core "$sh" "$T/card/mod/custom.sh" > /dev/null || fail "$sh" "run 2"
    L=$T/card/carplay_logs
    for json in smartphone_integrator.json dio_manager.json; do
        grep -qx "active $json" "$L/001/config/$json" && grep -qx "stock $json" "$L/001/config/$json.carplay-stock" || fail "$sh" "active/stock $json"
    done
    grep -q 'missing: .*dio_manager.json.carplay-stock' "$L/002/info.txt" || fail "$sh" "missing backup not recorded"
    grep -q 'siControl   absent' "$L/001/info.txt" && grep -q 'siControl   present' "$L/002/info.txt" || fail "$sh" "SI socket state"
    [ ! -e "$L/002/tmp/carplay_si_control.sock" ] && [ -s "$L/002/tmp/carplay_si_startup.log" ] || fail "$sh" "SI log/socket copy"
    [ ! -e "$T/card/carplay_si_detail" ] && [ -z "$(find "$L" -name smartphone_integrator)" ] || fail "$sh" "unexpected SI binary export"
    cmp -s "$T/switches" "$L/001/wireless_policy.conf" || fail "$sh" "wireless switches/phone IDs"
    [ -f "$L/001/tmp/carplay_hook.log" ] && [ -f "$L/002/tmp/spatial_apap_1.bin" ] || fail "$sh" "logs not copied"
    [ ! -e "$L/001/tmp/shmem_obj" ] || fail "$sh" "shared-memory object copied"
    [ "$(ls "$L/001/si_errors" | wc -l | tr -d ' ')" = 5 ] || fail "$sh" "SI error dumps: not the newest five"
    [ -f "$L/001/e2p_train.txt" ] && [ -f "$L/001/foreign_find.txt" ] && [ -f "$L/001/dio_env.txt" ] || fail "$sh" "train/foreign/env lists missing"
    [ -f "$L/001/core/j9.core.gz" ] && [ ! -e "$L/001/core/EBNavFreezeLog.9" ] || fail "$sh" "core dir not copied (or empty file copied)"
    [ ! -e "$L/002/core/j9.core.gz" ] || fail "$sh" "unchanged core copied again"
    [ -e "$T/src/carplay_verbose" ] || fail "$sh" "no verbose marker"
    grep -q 'verbose     off' "$L/001/info.txt" && grep -q 'verbose     on' "$L/002/info.txt" || fail "$sh" "verbose state not recorded"
    # numbering continues after the highest save, even with gaps and past 008/009
    rm -rf "$L/001"; mkdir "$L/009"
    CP_LOG_SRC=$T/src CP_CORE_SRC=$T/core "$sh" "$T/card/mod/custom.sh" > /dev/null || fail "$sh" "run 3"
    [ -d "$L/010" ] && [ ! -e "$L/001" ] || fail "$sh" "next save is not highest+1: $(ls "$L" | tr '\n' ' ')"

    # Launch through the MMX alias. Simulate EROFS even as root and only
    # allow the local path of the launch slot to become writable.
    slot=$T/fs/sda0
    rm -rf "$T/fs" "$T/net"
    mkdir -p "$slot/mod" "$slot/carplay_logs/009" "$T/net/mmx/fs" "$T/fs/sdb0/mod"
    ln -s "$slot" "$T/net/mmx/fs/sda0"
    cp "$T/card/mod/command.sh" "$slot/mod/"
    : > "$T/fs/sdb0/mod/custom.sh"
    {
        cat <<'MOCK'
mkdir() {
    if [ ! -e "$SIM/writable" ]; then echo "Read-only file system" >&2; return 1; fi
    command mkdir "$@"
}
mount() {
    [ "${1:-}" = -uw ] || return 0
    echo "$2" >> "$SIM/mounts"
    [ "$2" = "$SIM/fs/sda0" ] && [ -e "$SIM/unlocked" ] && : > "$SIM/writable"
}
MOCK
        sed -E "s|(/net/mmx(\.mibhigh\.net)?)?/fs/|$T&|g" "$T/card/mod/custom.sh"
    } > "$slot/mod/custom.sh"
    rm -f "$T/unlocked" "$T/writable" "$T/mounts" "$T/src/carplay_verbose"
    launch=$T/net/mmx/fs/sda0/mod
    if SIM=$T CP_LOG_SRC=$T/src CP_CORE_SRC=$T/core "$sh" "$launch/custom.sh" > "$T/locked" 2>&1; then
        fail "$sh" "locked card reported success"
    fi
    [ ! -e "$T/src/carplay_verbose" ] && [ ! -e "$T/fs/sdb0/carplay_logs" ] || fail "$sh" "locked card side effects"
    grep -q 'Read-only file system' "$T/locked" || fail "$sh" "missing SD error"
    : > "$T/unlocked"
    SIM=$T CP_LOG_SRC=$T/src CP_CORE_SRC=$T/core "$sh" "$launch/command.sh" > /dev/null || fail "$sh" "remount"
    [ -f "$slot/carplay_logs/010/info.txt" ] && [ -e "$T/src/carplay_verbose" ] || fail "$sh" "save after remount"
    if grep -qv '/fs/sda0$' "$T/mounts"; then fail "$sh" "attempted remount of another slot"; fi
done
echo "logging M.I.B.: numbering, SI configs, logs, cores once, verbose marker, launch card retry:$shells PASS"
