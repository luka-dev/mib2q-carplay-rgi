#!/bin/sh
# Unified SI Stage 2 Wireless CarPlay installer with idempotent /mnt/app/root/rc.local
# autostart and full rollback. Safe offline with MHI2Q_TARGET_ROOT; live HU requires
# MHI2Q_ENABLE_HU_INSTALL=1.
set -eu
PATH=/proc/boot:/bin:/usr/bin:/usr/sbin:/sbin:/mnt/app/armle/usr/bin:${PATH:-}
export PATH
umask 077

ACTION=${1:-}
STAGE=${MHI2Q_STAGE:-}
TARGET_ROOT=${MHI2Q_TARGET_ROOT:-}
case $ACTION in preflight|install|rollback) ;; *)
    echo 'usage: install_si_wireless.sh preflight|install|rollback' >&2; exit 2 ;;
esac
[ -n "$TARGET_ROOT" ] || [ "${MHI2Q_ENABLE_HU_INSTALL:-0}" = 1 ] || {
    echo 'live filesystem requires MHI2Q_ENABLE_HU_INSTALL=1' >&2; exit 2;
}
[ -n "$STAGE" ] && [ -f "$STAGE/checksums.txt" ] || {
    echo 'missing extracted bundle in MHI2Q_STAGE' >&2; exit 2;
}

fail() { echo "si-wireless: $*" >&2; return 1; }
dest() { printf '%s%s' "$TARGET_ROOT" "$1"; }

replaced() {
    while read -r payload path reference mode; do
        [ -n "$payload" ] || continue
        "$1" "$payload" "$path" "$reference" "$mode" || return 1
    done <<'MAP'
bin/btstack /mnt/app/eso/bin/apps/btstack reference/btstack 755
si/si_startup /mnt/app/eso/bin/apps/smartphone_integrator reference/smartphone_integrator 755
pf/pf.conf /mnt/system/etc/pf.conf reference/pf.conf 644
pf/pf.ecm0.conf /mnt/system/etc/pf.ecm0.conf reference/pf.ecm0.conf 644
pf/pf.mlan0.conf /mnt/system/etc/pf.mlan0.conf reference/pf.mlan0.conf 644
pf/pf.ppp0.conf /mnt/system/etc/pf.ppp0.conf reference/pf.ppp0.conf 644
integration/carplay_startup.sh /mnt/app/root/hooks/carplay_startup.sh reference/carplay_startup.sh 755
MAP
}

owned() {
    while read -r payload path mode; do
        [ -n "$payload" ] || continue
        "$1" "$payload" "$path" "$mode" || return 1
    done <<'MAP'
si/smartphone_integrator /mnt/app/root/si-wireless-stage2/smartphone_integrator 755
si/libsi_adapter.so /mnt/app/root/si-wireless-stage2/libsi_adapter.so 755
bin/mhi2q-wireless-daemon /mnt/app/root/hooks/mhi2q-wireless-daemon 755
bin/dio_owner_exec /mnt/app/root/hooks/dio_owner_exec 755
bin/wireless_runtime /mnt/app/root/hooks/wireless_runtime 755
bin/mhi2q_mdns_probe /mnt/app/root/hooks/mhi2q_mdns_probe 755
lib/libdio_receiver_bridge.so /mnt/app/root/hooks/libdio_receiver_bridge.so 755
lib/libcarplay_wireless_stock210.so /mnt/app/root/hooks/libcarplay_wireless_stock210.so 755
lib/libcarplay_wireless_apac.so /mnt/app/root/hooks/libcarplay_wireless_apac.so 755
integration/wireless_si_runtime.sh /mnt/app/root/hooks/wireless_si_runtime.sh 755
integration/pf_reload_wireless.sh /mnt/app/root/hooks/pf_reload_wireless.sh 755
integration/wireless_carplay.env /mnt/app/root/hooks/wireless_carplay.env 600
MAP
}

verify_bundle() {
    while read -r expected relative; do
        [ -n "$expected" ] || continue
        case $relative in ''|/*|..|../*|*/../*|*/..) fail 'unsafe checksum path'; return 1;; esac
        [ -f "$STAGE/$relative" ] && [ ! -L "$STAGE/$relative" ] || { fail "missing payload: $relative"; return 1; }
        digest=$(openssl dgst -sha256 "$STAGE/$relative") || return 1
        [ "${digest##* }" = "$expected" ] || { fail "checksum mismatch: $relative"; return 1; }
    done < "$STAGE/checksums.txt"
}

check_original() {
    path=$(dest "$2")
    [ -f "$path" ] && [ ! -L "$path" ] && [ ! -e "$path.si-wireless-prev" ] && [ ! -L "$path.si-wireless-prev" ] || {
        fail "missing source or existing backup: $2"; return 1;
    }
    cmp -s "$path" "$STAGE/$3" || { fail "unexpected current bytes: $2"; return 1; }
}

check_owned() {
    path=$(dest "$2")
    [ ! -e "$path" ] && [ ! -L "$path" ] || { fail "owned path exists: $2"; return 1; }
    [ -f "$STAGE/$1" ] || { fail "missing staged owned file: $1"; return 1; }
}

check_untouched() {
    [ -f "$STAGE/untouched.txt" ] || return 0
    while read -r expected path; do
        [ -n "$expected" ] || continue
        file=$(dest "$path")
        [ -f "$file" ] && [ ! -L "$file" ] || { fail "missing dependency: $path"; return 1; }
        digest=$(openssl dgst -sha256 "$file") || return 1
        [ "${digest##* }" = "$expected" ] || { fail "dependency differs: $path"; return 1; }
    done < "$STAGE/untouched.txt"
}

check_config() {
    (
        set -a
        . "$STAGE/integration/wireless_carplay.env"
        [ "${MHI2Q_CP_RECEIVER:-}" = stock210 ] &&
        [ "${MHI2Q_CP_SOURCE_VERSION:-}" = 210.81 ] &&
        [ "${MHI2Q_CP_AIRPLAY_PORT:-}" = 5000 ] &&
        [ "${MHI2Q_CP_SI_CONTROL:-}" = /tmp/mhi2q_si_control.sock ] &&
        [ "${MHI2Q_CP_WIRELESS_HOOK:-}" = /mnt/app/root/hooks/libcarplay_wireless_stock210.so ] &&
        [ "${MHI2Q_CP_WIRELESS_APAC:-}" = /mnt/app/root/hooks/libcarplay_wireless_apac.so ] &&
        [ "${MHI2Q_CP_PAIRING_DIR:-}" = /mnt/persist/mhi2q-carplay/pairing ] || exit 1
        "$STAGE/bin/mhi2q-wireless-daemon" --check-config
    ) || { fail 'invalid or incomplete SI wireless configuration'; return 1; }
}

check_pending() {
    [ ! -e "$(dest /tmp/mhi2q_wifi_control.pending)" ] || { fail 'radio control pending; verify HU recovery'; return 1; }
}

backup_one() {
    path=$(dest "$2")
    cp -p "$path" "$path.si-wireless-prev" && cmp -s "$path.si-wireless-prev" "$STAGE/$3"
}

drop_backup() { rm -f "$(dest "$2").si-wireless-prev"; }

write_one() {
    path=$(dest "$2")
    mode=$3
    [ "$#" = 3 ] || mode=$4
    if [ -n "$TARGET_ROOT" ] && [ "${MHI2Q_TEST_FAIL_PATH:-}" = "$2" ]; then return 1; fi
    parent=${path%/*}
    [ -d "$parent" ] || mkdir -p "$parent" || return 1
    temporary=${parent}/.mhi2q-si-new.$$
    [ ! -e "$temporary" ] && [ ! -L "$temporary" ] || return 1
    if cp "$STAGE/$1" "$temporary" && chmod "$mode" "$temporary" &&
       cmp -s "$temporary" "$STAGE/$1" && mv -f "$temporary" "$path" &&
       cmp -s "$path" "$STAGE/$1"; then return 0; fi
    rm -f "$temporary"
    return 1
}

check_restore() {
    path=$(dest "$2")
    [ ! -L "$path" ] && [ ! -L "$path.si-wireless-prev" ] || { fail "symlink in rollback path: $2"; return 1; }
    if [ -f "$path.si-wireless-prev" ]; then
        cmp -s "$path.si-wireless-prev" "$STAGE/$3" || { fail "backup differs: $2"; return 1; }
    else
        cmp -s "$path" "$STAGE/$3" || { fail "missing backup: $2"; return 1; }
    fi
    cmp -s "$path" "$STAGE/$1" || cmp -s "$path" "$STAGE/$3" || {
        fail "changed since installation: $2"; return 1;
    }
}

check_remove() {
    path=$(dest "$2")
    [ ! -e "$path" ] && [ ! -L "$path" ] && return 0
    cmp -s "$path" "$STAGE/$1" && [ ! -L "$path" ] || { fail "changed owned file: $2"; return 1; }
}

restore_one() {
    path=$(dest "$2")
    [ ! -f "$path.si-wireless-prev" ] || mv -f "$path.si-wireless-prev" "$path"
}

remove_one() { rm -f "$(dest "$2")"; }

restore_all() {
    replaced check_restore && owned check_remove &&
        replaced restore_one && owned remove_one &&
        sh "$STAGE/integration/rc_local_manage.sh" rollback "$(dest /mnt/app/root/rc.local)" "$(dest /mnt/system/etc/boot/boot.sh)" &&
        rmdir "$(dest /mnt/app/root/si-wireless-stage2)" 2>/dev/null || true
    # Re-verify rc.local rollback succeeded cleanly
    ! sh "$STAGE/integration/rc_local_manage.sh" check "$(dest /mnt/app/root/rc.local)" "$(dest /mnt/system/etc/boot/boot.sh)"
}

prepare_writable() {
    [ -n "$TARGET_ROOT" ] || { mount -uw /mnt/app && mount -uw /mnt/system; }
}

LOCK_HELD=0
INSTALLING=0
finish() {
    code=$1
    trap - 0
    if [ "$INSTALLING" = 1 ]; then
        restore_all || echo 'si-wireless: rollback incomplete; retain bundle and backups' >&2
    fi
    [ "$LOCK_HELD" = 0 ] || rmdir "$(dest /mnt/persist/.mhi2q_si_wireless_install.lock)"
    exit "$code"
}
trap 'finish $?' 0
trap 'exit 1' 1 2 15

verify_bundle
if [ "$ACTION" != rollback ]; then
    read -r baseline_status < "$STAGE/baseline-status.txt"
    [ "$baseline_status" = verified ] || { fail 'HU baseline not captured; rebuild with --baseline'; exit 1; }
    check_pending
    check_untouched
    replaced check_original
    owned check_owned
    check_config
    sh "$STAGE/integration/rc_local_manage.sh" preflight "$(dest /mnt/app/root/rc.local)" "$(dest /mnt/system/etc/boot/boot.sh)" || {
        fail 'boot.sh preflight failed'; exit 1
    }
    if [ "$ACTION" = preflight ]; then
        echo 'si-wireless: preflight passed; no target files changed'
        exit 0
    fi
fi

mkdir "$(dest /mnt/persist/.mhi2q_si_wireless_install.lock)" || { fail 'cannot acquire installer lock'; exit 1; }
LOCK_HELD=1

if [ "$ACTION" = rollback ]; then
    replaced check_restore
    owned check_remove
    prepare_writable
    restore_all
    echo 'si-wireless: original files and rc.local restored; running processes were not changed'
    exit 0
fi

check_pending
check_untouched
replaced check_original
owned check_owned
prepare_writable
mkdir -p "$(dest /mnt/persist/mhi2q-carplay/pairing)" &&
    chmod 700 "$(dest /mnt/persist/mhi2q-carplay)" "$(dest /mnt/persist/mhi2q-carplay/pairing)" ||
    { fail 'cannot prepare pairing directory'; exit 1; }
if ! replaced backup_one; then
    replaced drop_backup
    fail 'backup failed; no payload applied'; exit 1
fi
INSTALLING=1
if ! owned write_one || ! replaced write_one; then
    fail 'installation failed; attempting automatic rollback'; exit 1
fi
if [ -n "$TARGET_ROOT" ] && [ "${MHI2Q_TEST_FAIL_PATH:-}" = "/mnt/app/root/rc.local" ]; then
    fail 'rc.local update failed; attempting automatic rollback'; exit 1
fi
if [ -n "$TARGET_ROOT" ] && [ "${MHI2Q_TEST_FAIL_PATH:-}" = "/mnt/system/etc/boot/boot.sh" ]; then
    fail 'boot.sh hook update failed; attempting automatic rollback'; exit 1
fi
if ! sh "$STAGE/integration/rc_local_manage.sh" install "$(dest /mnt/app/root/rc.local)" "$(dest /mnt/system/etc/boot/boot.sh)"; then
    fail 'rc.local/boot.sh autostart install failed; attempting automatic rollback'; exit 1
fi
INSTALLING=0
echo 'si-wireless: SI Stage 2 payloads and idempotent rc.local + boot.sh autostart installed'
