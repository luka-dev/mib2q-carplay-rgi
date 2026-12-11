#!/bin/sh
# smartphone_integrator usb.otgStackCleanupScript (stock: /etc/scripts/stopncm.sh).
#
# SI runs it with no arguments after a CarPlay or CarLife session, so the stock script
# destroys carplay0 by name one second later - also a carplay0 that a phone replugged
# in the meantime has already brought up.  carplay_startup.sh and startncm.sh record
# the NCM generation each CarPlay session started on; hand it to stopncm.sh so only
# that one is destroyed, and run the teardown in the background with NCM_STOP_DELAY=0
# so SI can immediately send CMD: start_stack none before the OTG hardware re-enumerates
# a replugged phone.  CarLife keeps the stock call.
#
# SI has logged this hook as rc=-1 errno=9 (EBADF).  Nothing here may depend on the
# descriptors SI happens to pass: stdin always comes from /dev/null, a closed stdout or
# stderr is replaced, and the background teardown gets its own.  The probes run in a
# subshell because a failed redirection on a special builtin ends a POSIX shell.
exec </dev/null
( : >&1 ) 2>/dev/null || exec >/dev/null
( : >&2 ) 2>/dev/null || exec 2>/dev/null

# One line per decision and one per finished teardown, keyed by this pid and the
# generation, so a capture shows whether the hook ran at all and what it destroyed.
H=${H:-/mnt/app/root/hooks}
if [ -r "$H/carplay.env" ]; then
    . "$H/carplay.env"
elif [ -r "${0%/*}/carplay.env" ]; then
    . "${0%/*}/carplay.env"
fi
WLOG=${WLOG:-/tmp/carplay_wrapper.log}
log() { echo "[ncm-cleanup] pid=$$ $*" >> "$WLOG" 2>/dev/null; }

if [ -f /tmp/carlife_active ]; then
    log "carlife active; stock stopncm"
    exec /etc/scripts/stopncm.sh
fi
NCM_EXPECT_GENERATION=
NCM_SOURCE=none
if [ -r /tmp/ncm_session_generation ]; then
    read NCM_EXPECT_GENERATION < /tmp/ncm_session_generation
    NCM_SOURCE=session
elif [ -r /tmp/ncm_generation_carplay0 ]; then
    read NCM_EXPECT_GENERATION < /tmp/ncm_generation_carplay0
    NCM_SOURCE=interface
fi
rm -f /tmp/ncm_session_generation
if [ -n "$NCM_EXPECT_GENERATION" ]; then
    export NCM_EXPECT_GENERATION
    (
        NCM_STOP_DELAY=0 /etc/scripts/stopncm.sh
        log "generation=$NCM_EXPECT_GENERATION teardown rc=$?"
    ) </dev/null >/dev/null 2>&1 &
    log "generation=$NCM_EXPECT_GENERATION source=$NCM_SOURCE teardown_pid=$! rc=0"
    exit 0
fi
if grep -q 'NCM_EXPECT_GENERATION' /etc/scripts/stopncm.sh 2>/dev/null; then
    log "generation=none; interface already gone rc=0"
    exit 0
fi
log "generation=none; stock stopncm"
exec /etc/scripts/stopncm.sh
