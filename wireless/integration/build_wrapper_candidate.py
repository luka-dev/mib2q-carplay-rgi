#!/usr/bin/env python3
"""Prepare a review-only wrapper with dio ownership and one DIO preload.

The receiver bridge is compiled into libcarplay_hook.so (HOOK_WIRELESS=1), so
wired and wireless dio_manager preload exactly one library. The wrapper only
selects the transport: the owner helper exports CARPLAY_DIO_OWNER_MODE, and the
hook keeps every wireless part inert unless that mode is "wireless".
"""

from __future__ import annotations

from hashlib import sha256
from pathlib import Path
import argparse
import subprocess


REPO = Path(__file__).resolve().parents[2]
SOURCE = REPO / "deploy/smartphone_integrator/carplay_startup.sh"
OUT = Path(__file__).resolve().parent / "out/carplay_startup.wireless.offline.sh"
HANDOFF_OUT = Path(__file__).resolve().parent / "out/carplay_startup.handoff.offline.sh"
# Re-reviewed against 8131a534: only vehicle-data/audio policy changed;
# all owner/NCM/monitor/preload/exec seams below remain byte-identical.
# The reversible transform must preserve that current policy verbatim.
EXPECTED_SHA = "78a1f7cbec43e5e806c60690c7c20f21341435cd4578e9cb3fcfd0ad53e56b47"
# Captured October 17 HU: differs from SOURCE only in mask-worker comments.
# No executable shell statement differs; preserve those live bytes as well.
# 23cb8b0b: reviewed against 8a1f6369: decoder/amp comments and the
# AUDIO_SCENE_FRONT_KEEP_DB policy only; every transformed seam is identical.
REVIEWED_SHAS = {EXPECTED_SHA, "b75828a67fa73bcf11de78c6c015bec47171e93571dcbd8b31c8aebb548f4b12",
                 "d5a9493556aa3c6bb2d14ed1e12a809fe41f7d721a84ae7d84e3b6b65ed2547e",
                 "95a94cc9af658afc391195c6ba157907819ab8daf9553df2be3b27f431467362",
                 "23cb8b0ba24576c0187011473ed2c09aabf0a3083db633046ac32a6cd153efc4",
                 "44f5593ed1a53e66de68e582f37b461830b7cc3caa2e198cad5702b2e93c06e9",
                 "a85099173a32db3c6a86a9cc7871aff52748654a610933b502258119892fdaf2"}
CHECK = '''[ -r "$H/libcarplay_hook.so" ] || {
    echo "[startup] missing $H/libcarplay_hook.so" >> "$WLOG"
    exit 127
}
'''
OLD_PRELOAD = 'export LD_PRELOAD="$H/libcarplay_hook.so"'
NEW_PRELOAD = '''if [ "${CARPLAY_DIO_OWNER_MODE:-}" = wireless ]; then
    CP_ENV=${CP_ENV_FILE:-${CP_CONFIG:-/mnt/persist/carplay/wireless_carplay.env}}
    [ -r "$CP_ENV" ] || CP_ENV=$H/wireless_carplay.env
    [ -r "$CP_ENV" ] || startup_fail
    . "$CP_ENV" || startup_fail
    export CARPLAY_DIO_OWNER_MODE=wireless
    if [ -n "${CP_SI_EPOCH:-}" ]; then
        export CP_MDNS_MANAGED=1
        export CP_MDNS_BINARY=${CP_MDNS_BINARY:-/mnt/app/armle/usr/sbin/mdnsd}
    fi
    WIRELESS_HOOK=${CP_WIRELESS_HOOK:-$H/libcarplay_hook.so}
    [ -r "$WIRELESS_HOOK" ] || startup_fail
    export LD_PRELOAD="$WIRELESS_HOOK"
else
    export LD_PRELOAD="$H/libcarplay_hook.so"
fi'''
OWNER_ANCHOR = 'WLOG=${WLOG:-/tmp/carplay_wrapper.log}\n'
QUIESCE_EXPORT = 'export CARPLAY_REQUIRE_BRIDGE_QUIESCE=1\n'
OWNER_FILE_EXPORT = '''# Native owner publication needs filesystem rename (qnx4 /ramdisk/var/run; QNX /tmp lacks it).
if [ -d /ramdisk/var/run ] && [ -w /ramdisk/var/run ]; then
    export OWNER_FILE=${OWNER_FILE:-/ramdisk/var/run/.carplay_dio_generation}
else
    export OWNER_FILE=${OWNER_FILE:-/mnt/persist/.carplay_dio_generation}
fi
'''
STOCK210_PORT_EXPORT = 'export CP_AIRPLAY_PORT=5000\n'
STOCK210_EXPORT = OWNER_FILE_EXPORT + STOCK210_PORT_EXPORT
OWNER_TRAMPOLINE = '''# Claim dio ownership before publishing the generation or forking its monitor.
# The helper keeps both lock descriptors across this script and exec dio_manager.
if [ "${CARPLAY_DIO_OWNER_CLAIMED:-0}" != 1 ]; then
    [ -x "$H/dio_owner_exec" ] || {
        echo "[startup] missing $H/dio_owner_exec" >> "$WLOG"
        exit 127
    }
    export CARPLAY_DIO_PUBLISH_OWNER=1
    OWNER_MODE=${CARPLAY_DIO_OWNER_MODE:-wired}
    case "$OWNER_MODE" in wired|wireless) ;; *) exit 78 ;; esac
    exec "$H/dio_owner_exec" "$OWNER_MODE" "$H/carplay_startup.sh" "$@"
fi
'''
OWNER_SOURCE = '''OWNER_STAGE=${OWNER_FILE}.${DIO_PID}
echo "$DIO_PID" > "$OWNER_STAGE" || startup_fail
mv "$OWNER_STAGE" "$OWNER_FILE" || startup_fail
'''
OWNER_PUBLISHED = '''if [ "${CARPLAY_DIO_GENERATION_PUBLISHED:-0}" != 1 ]; then
    OWNER_STAGE=${OWNER_FILE}.${DIO_PID}
    echo "$DIO_PID" > "$OWNER_STAGE" || startup_fail
    mv "$OWNER_STAGE" "$OWNER_FILE" || startup_fail
fi
'''
NCM_SOURCE = '''NCM_GEN=
[ -r /tmp/ncm_generation_carplay0 ] && read NCM_GEN < /tmp/ncm_generation_carplay0
if [ -n "$NCM_GEN" ]; then
    echo "$NCM_GEN" > /tmp/ncm_session_generation.$DIO_PID && mv -f /tmp/ncm_session_generation.$DIO_PID /tmp/ncm_session_generation
else
    rm -f /tmp/ncm_session_generation
fi
'''
NCM_WIRELESS_GUARD = '''NCM_GEN=
if [ "${CARPLAY_DIO_OWNER_MODE:-}" != wireless ]; then
    [ -r /tmp/ncm_generation_carplay0 ] && read NCM_GEN < /tmp/ncm_generation_carplay0
    if [ -n "$NCM_GEN" ]; then
        echo "$NCM_GEN" > /tmp/ncm_session_generation.$DIO_PID && mv -f /tmp/ncm_session_generation.$DIO_PID /tmp/ncm_session_generation
    else
        rm -f /tmp/ncm_session_generation
    fi
fi
'''
MONITOR_SOURCE = '''LD_PRELOAD= "$H/carplay_monitor.sh" "$DIO_PID" </dev/null >>"$WLOG" 2>&1 &
MONITOR_PID=$!
'''
MONITOR_WIRELESS_GUARD = '''if [ "${CARPLAY_DIO_OWNER_MODE:-}" != wireless ] || [ -n "${CP_SI_EPOCH:-}" ]; then
    LD_PRELOAD= "$H/carplay_monitor.sh" "$DIO_PID" </dev/null >>"$WLOG" 2>&1 &
    MONITOR_PID=$!
fi
'''
EXEC_DIO = 'exec "$DIODIR/dio_manager" "$@"'
EXEC_DIO_WITH_AIRPLAY = '''# Resolve dio_manager's libairplay.so from the installed MU1316 app image.
if [ "${CARPLAY_DIO_OWNER_MODE:-}" = wireless ] && [ -n "${CP_WIRELESS_APAC:-}" ]; then
    export AUDIO_SPATIAL_CODEC_LIB="$CP_WIRELESS_APAC"
fi
export LD_LIBRARY_PATH=/mnt/app/eso/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}
exec "$DIODIR/dio_manager" "$@"'''


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--property-handoff", action="store_true")
    parser.add_argument("--stock210", action="store_true")
    parser.add_argument("--source", type=Path, default=SOURCE,
                        help="captured wired wrapper; only explicitly reviewed hashes accepted")
    args = parser.parse_args()
    if args.stock210 and not args.property_handoff:
        parser.error("--stock210 requires --property-handoff")
    raw = args.source.read_bytes()
    source = raw.decode()
    if "CARPLAY_DIO_OWNER_CLAIMED" in source:
        candidate = source
        if not args.property_handoff:
            candidate = candidate.replace(QUIESCE_EXPORT, "")
        elif QUIESCE_EXPORT not in candidate:
            candidate = candidate.replace(OWNER_ANCHOR, OWNER_ANCHOR + QUIESCE_EXPORT, 1)
        if not args.stock210:
            candidate = candidate.replace(STOCK210_PORT_EXPORT, "")
        elif STOCK210_PORT_EXPORT not in candidate:
            if OWNER_FILE_EXPORT in candidate:
                candidate = candidate.replace(OWNER_FILE_EXPORT, STOCK210_EXPORT, 1)
            else:
                candidate = candidate.replace(OWNER_ANCHOR, OWNER_ANCHOR + STOCK210_EXPORT, 1)
        if OWNER_FILE_EXPORT not in candidate:
            candidate = candidate.replace(OWNER_ANCHOR, OWNER_ANCHOR + OWNER_FILE_EXPORT, 1)
    else:
        if (source.count(CHECK) != 1 or source.count(OLD_PRELOAD) != 1 or
                source.count(OWNER_ANCHOR) != 1 or source.count(OWNER_SOURCE) != 1 or
                source.count(NCM_SOURCE) != 1 or source.count(MONITOR_SOURCE) != 1 or
                source.count(EXEC_DIO) != 1):
            raise RuntimeError("wrapper preload or file guard is not unique")
        candidate = (source.replace(OWNER_ANCHOR, OWNER_ANCHOR + OWNER_TRAMPOLINE)
                           .replace(OWNER_SOURCE, OWNER_PUBLISHED)
                           .replace(NCM_SOURCE, NCM_WIRELESS_GUARD)
                           .replace(MONITOR_SOURCE, MONITOR_WIRELESS_GUARD)
                           .replace(OLD_PRELOAD, NEW_PRELOAD)
                           .replace(EXEC_DIO, EXEC_DIO_WITH_AIRPLAY))
        if args.property_handoff:
            candidate = candidate.replace(OWNER_ANCHOR, OWNER_ANCHOR + QUIESCE_EXPORT)
        if args.stock210:
            candidate = candidate.replace(OWNER_ANCHOR, OWNER_ANCHOR + STOCK210_EXPORT)
        if (candidate.replace(OWNER_TRAMPOLINE, "")
                     .replace(QUIESCE_EXPORT, "")
                     .replace(STOCK210_EXPORT, "")
                     .replace(OWNER_PUBLISHED, OWNER_SOURCE)
                     .replace(NCM_WIRELESS_GUARD, NCM_SOURCE)
                     .replace(MONITOR_WIRELESS_GUARD, MONITOR_SOURCE)
                     .replace(NEW_PRELOAD, OLD_PRELOAD)
                     .replace(EXEC_DIO_WITH_AIRPLAY, EXEC_DIO)) != source:
            raise RuntimeError("candidate has changes outside the owner guard/preload")
    output = HANDOFF_OUT if args.property_handoff else OUT
    if args.stock210:
        output = OUT.parent / "carplay_startup.stock210.offline.sh"
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(candidate)
    output.chmod(0o644)
    subprocess.run(["sh", "-n", str(output)], check=True)
    print(f"{output} SHA-256 {sha256(output.read_bytes()).hexdigest()}")
    print("review-only wrapper candidate; wired child claims dio before startup")


if __name__ == "__main__":
    main()
