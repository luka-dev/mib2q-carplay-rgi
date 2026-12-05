#!/bin/bash
# Assemble the unified full M.I.B. install + uninstall package (wired + wireless CarPlay).
#
#   ./scripts/prepare_install.sh                    # defaults to build/wireless (full package)
#   ./scripts/prepare_install.sh build/wireless     # full wired + wireless package
#   SKIP_BUILD=1 ./scripts/prepare_install.sh       # reuse existing build/ jar + renderers + autoconf
#
# Takes libcarplay_hook.so (+ libcarplay_apac.so if the build has audio) from the
# given folder, rebuilds the jar, renderers and wireless_autoconf from the current tree,
# stages the wireless stack under mod/carplay/wireless/ (outside root/manifest so only
# verified MU1316 btstack/SI units activate it; other trains stay wired cleanly), and
# builds build/install_<name>/install_MoreIncredibleBash/, uninstall_MoreIncredibleBash/,
# and build/install_<name>.zip.
set -e
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"

if [ "$#" -eq 0 ]; then
  IN_ARG="$PROJECT_DIR/build/wireless"
elif [ "$#" -eq 1 ]; then
  IN_ARG="$1"
elif [ "$#" -eq 3 ] && [ "$2" = --network-stage ]; then
  IN_ARG="$1"
else
  echo "usage: $0 [hook build dir (default: build/wireless)] [--network-stage <verified network directory>]" >&2; exit 2
fi

mkdir -p "$IN_ARG"
IN="$(cd "$IN_ARG" && pwd)"
NETWORK_STAGE=
if [ "$#" -eq 3 ]; then
  NETWORK_STAGE="$(cd "$3" && pwd)"
  python3 "$SCRIPT_DIR/network_patcher.py" verify "$NETWORK_STAGE" > /dev/null
fi

INCLUDE_WIRELESS=${INCLUDE_WIRELESS:-1}
if [ "$(basename "$IN")" = unprotected ] && [ "${INCLUDE_WIRELESS_FORCE:-0}" != 1 ]; then
  INCLUDE_WIRELESS=0
fi

export CARPLAY_BUILD_DATE="${CARPLAY_BUILD_DATE:-$(date +%Y-%m-%d)}"
export CARPLAY_BUILD_STAMP="${CARPLAY_BUILD_STAMP:-$(date +%Y-%m-%d_%H%M)}"
export CARPLAY_BUILD_ISO="${CARPLAY_BUILD_ISO:-$(date -u +%Y-%m-%dT%H:%M:%SZ)}"
BUILD_HUMAN="$(date '+%Y-%m-%d %H:%M')"

if [ -z "${SKIP_BUILD:-}" ]; then
  "$SCRIPT_DIR/build_java.sh"
  "$SCRIPT_DIR/build_renderers.sh"
  if [ "$INCLUDE_WIRELESS" = 1 ]; then
    "$SCRIPT_DIR/build_wireless.sh"
  elif [ "$(basename "$IN")" = unprotected ]; then
    "$SCRIPT_DIR/build_hook.sh"
  fi
fi

[ -f "$IN/libcarplay_hook.so" ] || { echo "error: no libcarplay_hook.so in $IN" >&2; exit 1; }

if [ "$INCLUDE_WIRELESS" = 1 ]; then
  # The receiver bridge ships inside libcarplay_hook.so (no libdio_receiver_bridge.so). A wired-only
  # hook (HOOK_WIRELESS=0) has none of its interposers, so it must never be packaged with wireless.
  READELF=
  for tool in readelf llvm-readelf greadelf; do
    command -v "$tool" >/dev/null 2>&1 && { READELF=$tool; break; }
  done
  [ -n "$READELF" ] || { echo "error: readelf is required to verify the wireless hook" >&2; exit 1; }
  HOOK_EXPORTS=$("$READELF" -Ws --dyn-syms "$IN/libcarplay_hook.so" | awk '$7 != "UND" && $5 == "GLOBAL" { print $8 }')
  for sym in kill bind AirPlayReceiverServerCreate AirPlayReceiverServerSetDelegate; do
    printf '%s\n' "$HOOK_EXPORTS" | grep -qx "$sym" || {
      echo "error: $IN/libcarplay_hook.so does not export '$sym': it is a wired-only hook without the receiver bridge;" >&2
      echo "       build it with scripts/build_hook_wireless.sh or package with INCLUDE_WIRELESS=0" >&2
      exit 1
    }
  done
fi

NAME="install_$(basename "$IN")"
OUT="$PROJECT_DIR/build/$NAME"
ZIP_OUT="$PROJECT_DIR/build/${NAME}_${CARPLAY_BUILD_STAMP}.zip"
PKG="$OUT/install_MoreIncredibleBash"
MOD="$PKG/mod"
ROOT="$MOD/carplay/root"
HOOKS="$ROOT/mnt/app/root/hooks"
SI="$PROJECT_DIR/deploy/smartphone_integrator"

# Fail before replacing an existing output if any reviewed network resource changed.
python3 "$PROJECT_DIR/scripts/network_patcher.py" status > /dev/null
rm -rf "$OUT" "$ZIP_OUT"
mkdir -p "$HOOKS" "$ROOT/mnt/app/eso/hmi/lsd/jars" "$ROOT/mnt/app/eso/hmi/lsd/images/HMIEarlyAppsEvoHigh" "$ROOT/mnt/app/eso/bin/apps" "$ROOT/mnt/app/armle/lib/dll"

cp "$PROJECT_DIR/install_MoreIncredibleBash/mod/custom.sh" "$PROJECT_DIR/install_MoreIncredibleBash/mod/command.sh" "$MOD/"
cp "$SI/carplay_child.json" "$MOD/carplay/"
cp "$PROJECT_DIR/deploy/lang/ldzip.py" "$MOD/carplay/ldzip.py"
cp "$PROJECT_DIR/deploy/lang/upmix_lang.py" "$MOD/carplay/carplay_lang.py"   # CarPlay MMI texts (patch_lang)
cp "$PROJECT_DIR/deploy/binpatch/binpatch.py" "$MOD/carplay/"   # the unit's own SI re-arm (patch_si)

# Executable Wi-Fi runtime stays OUTSIDE root/manifest: universal PIC blobs patched on-device.
cp "$PROJECT_DIR/deploy/binpatch/wifi_runtime.py" "$MOD/carplay/"
mkdir -p "$MOD/carplay/wifi/runtime"
for wf in wifi_code.bin wifi_state.bin payload_manifest.json; do
  cp "$PROJECT_DIR/deploy/wifi/runtime/$wf" "$MOD/carplay/wifi/runtime/$wf"
done
python3 - "$MOD/carplay/wifi/runtime" <<'PYVERIFY'
import hashlib,json,sys
from pathlib import Path
p=Path(sys.argv[1]);m=json.loads((p/'payload_manifest.json').read_text())
for name,key in [('wifi_code.bin','code_sha256'),('wifi_state.bin','state_init_sha256')]:
    if hashlib.sha256((p/name).read_bytes()).hexdigest()!=m[key]: raise SystemExit('network resource SHA mismatch: '+name)
PYVERIFY
# Standalone uninstall has the same authenticated rollback path; unknown drivers are preserved.
cp -R "$PROJECT_DIR/uninstall_MoreIncredibleBash" "$OUT/"
UMOD="$OUT/uninstall_MoreIncredibleBash/mod"
mkdir -p "$UMOD/carplay/wifi/runtime"
cp "$PROJECT_DIR/deploy/binpatch/wifi_runtime.py" "$UMOD/carplay/"
for wf in wifi_code.bin wifi_state.bin payload_manifest.json; do
  cp "$PROJECT_DIR/deploy/wifi/runtime/$wf" "$UMOD/carplay/wifi/runtime/$wf"
done
cp "$PROJECT_DIR/wireless/integration/rc_local_manage.sh" "$UMOD/carplay/"
cp -R "$PROJECT_DIR/reset_pairings_MoreIncredibleBash" "$OUT/"
chmod 755 "$OUT/reset_pairings_MoreIncredibleBash/mod/custom.sh" "$OUT/reset_pairings_MoreIncredibleBash/mod/command.sh"

# Wireless CarPlay stack stays OUTSIDE root/manifest and patches THIS unit's own btstack + SI
# dynamically on-device (firmware-agnostic across US/ER/JP/etc.; unsupported trains stay wired).
WIRELESS_STAGED=no
if [ "$INCLUDE_WIRELESS" = 1 ]; then
  WSTAGE="$MOD/carplay/wireless"
  mkdir -p "$WSTAGE/si" "$WSTAGE/hooks"
  cp "$PROJECT_DIR/deploy/binpatch/wireless_install.py" \
     "$PROJECT_DIR/deploy/binpatch/btstack_patcher.py" \
     "$PROJECT_DIR/deploy/binpatch/si_wireless_patcher.py" \
     "$MOD/carplay/"
  SI_S2="$PROJECT_DIR/build/si-wireless-stage2"
  SI_STARTUP_BIN="$SI_S2/si_startup"
  for req in \
      "$PROJECT_DIR/wireless/graft/out/btstack_graft.bin" \
      "$PROJECT_DIR/wireless/graft/out/btstack_graft.json" \
      "$SI_STARTUP_BIN" \
      "$SI_S2/libsi_adapter.so" \
      "$PROJECT_DIR/wireless/daemon/target/armv7-unknown-nto-qnx650/release/wireless-daemon" \
      "$PROJECT_DIR/wireless/integration/out/dio_owner_exec.handoff.offline" \
      "$PROJECT_DIR/wireless/integration/out/wireless_runtime" \
      "$PROJECT_DIR/wireless/integration/out/mdns_probe" \
      "$PROJECT_DIR/wireless/integration/out/wireless_autoconf" \
      "$PROJECT_DIR/wireless/integration/out/carplay_install_prep" \
      "$PROJECT_DIR/wireless/integration/out/carplay_startup.stock210.offline.sh" \
      "$PROJECT_DIR/wireless/integration/wireless_si_runtime.sh" \
      "$PROJECT_DIR/wireless/integration/pf_reload_wireless.sh" \
      "$PROJECT_DIR/wireless/integration/rc_local_manage.sh"; do
    [ -f "$req" ] || { echo "error: missing wireless build artifact: $req" >&2; exit 1; }
  done
  grep -a -q '/mnt/app/root/si-wireless/smartphone_integrator' "$SI_STARTUP_BIN" || {
    echo "error: $SI_STARTUP_BIN does not target /mnt/app/root/si-wireless/smartphone_integrator" >&2
    exit 1
  }
  cp "$PROJECT_DIR/wireless/graft/out/btstack_graft.bin" "$WSTAGE/btstack_graft.bin"
  cp "$PROJECT_DIR/wireless/graft/out/btstack_graft.json" "$WSTAGE/btstack_graft.json"
  cp "$SI_STARTUP_BIN" "$WSTAGE/si_startup"
  cp "$SI_S2/libsi_adapter.so" "$WSTAGE/si/libsi_adapter.so"
  cp "$PROJECT_DIR/wireless/daemon/target/armv7-unknown-nto-qnx650/release/wireless-daemon" "$WSTAGE/hooks/wireless-daemon"
  cp "$PROJECT_DIR/wireless/integration/out/dio_owner_exec.handoff.offline" "$WSTAGE/hooks/dio_owner_exec"
  cp "$PROJECT_DIR/wireless/integration/out/wireless_runtime" "$WSTAGE/hooks/wireless_runtime"
  cp "$PROJECT_DIR/wireless/integration/out/mdns_probe" "$WSTAGE/hooks/mdns_probe"
  cp "$PROJECT_DIR/wireless/integration/out/wireless_autoconf" "$WSTAGE/hooks/wireless_autoconf"
  cp "$PROJECT_DIR/wireless/integration/out/carplay_install_prep" "$WSTAGE/hooks/carplay_install_prep"
  cp "$PROJECT_DIR/wireless/integration/out/carplay_startup.stock210.offline.sh" "$WSTAGE/hooks/carplay_startup.sh"
  cp "$PROJECT_DIR/wireless/integration/wireless_si_runtime.sh" "$WSTAGE/hooks/wireless_si_runtime.sh"
  cp "$PROJECT_DIR/wireless/integration/pf_reload_wireless.sh" "$WSTAGE/hooks/pf_reload_wireless.sh"
  cp "$PROJECT_DIR/wireless/integration/rc_local_manage.sh" "$WSTAGE/hooks/rc_local_manage.sh"
  chmod 755 "$WSTAGE/si_startup" "$WSTAGE/si"/* "$WSTAGE/hooks"/*
  chmod 644 "$WSTAGE/btstack_graft.bin" "$WSTAGE/btstack_graft.json"
  python3 - "$WSTAGE" <<'PYWMAN'
import hashlib, json, sys
from pathlib import Path
wdir = Path(sys.argv[1])
files = {}
for p in sorted(wdir.rglob('*')):
    if p.is_file() and p.name != 'manifest.json':
        files[str(p.relative_to(wdir))] = hashlib.sha256(p.read_bytes()).hexdigest()
manifest = {
    'profile': 'si-stage2-wireless-universal',
    'si_abi_version': 3,
    'btstack_graft_abi': 2,
    'files': files,
}
(wdir / 'manifest.json').write_text(json.dumps(manifest, indent=2, sort_keys=True) + '\n')
PYWMAN
  WIRELESS_STAGED=yes
fi
# the knob values recorded beside each model must be the ones the startup script ships
python3 "$PROJECT_DIR/scripts/check_model_settings.py" "$SI/carplay_startup.sh" "$PROJECT_DIR"/models/*/settings.json

cp "$IN/libcarplay_hook.so" "$HOOKS/"
if [ -f "$IN/libcarplay_apac.so" ]; then
  cp "$IN/libcarplay_apac.so" "$HOOKS/"
  # the scene renderer's fine mask net (docs/build-and-deploy/SCENE_BACKEND_DEPLOY.md), read
  # once at audio init from AUDIO_SCENE_MASK_BLOB (carplay_startup.sh)
  cp "$PROJECT_DIR/models/scene-masknet-c/scene_masknet_c.bin" "$HOOKS/"
  AUDIO=yes
else
  AUDIO=no
fi
cp "$PROJECT_DIR/build/maneuver_render" "$PROJECT_DIR/build/altscreen_render" "$HOOKS/"
cp "$PROJECT_DIR/maneuver_render/resources/flag_atlas.rgba" "$HOOKS/"
cp "$SI"/carplay_{startup,monitor,processes,cleanup,ncm_cleanup}.sh "$HOOKS/"
# NCM fence: the installer replaces the scripts only over the exact stock copy and patches the two
# command lines of the Lua in place (patch_ncm); the Lua pair is the uninstall copy and the test reference.
NCM=$PROJECT_DIR/deploy/experimental/usb_replug_recovery/bundle_mu1316_p5087
mkdir -p "$MOD/carplay/ncm/stock" "$MOD/carplay/ncm/payload"
for f in startncm.sh stopncm.sh usblauncher_otg.lua; do
  cp "$NCM/stock/$f" "$MOD/carplay/ncm/stock/"
  cp "$NCM/payload/$f" "$MOD/carplay/ncm/payload/"
done
# Both Java variants ship; custom.sh keeps the one for the E2P region and removes the other.
cp "$PROJECT_DIR/build/carplay_hook.jar" "$ROOT/mnt/app/eso/hmi/lsd/jars/carplay_hook.jar"
cp "$PROJECT_DIR/build/carplay_hook_cn.jar" "$ROOT/mnt/app/eso/hmi/lsd/jars/"
cp "$PROJECT_DIR/deploy/hmi/HMIEarlyAppsEvoHigh/2199999.png" "$ROOT/mnt/app/eso/hmi/lsd/images/HMIEarlyAppsEvoHigh/"

# custom.sh sets the on-unit modes; make the card copy match anyway.
find "$ROOT" -type f -exec chmod 644 {} +
chmod 755 "$MOD/custom.sh" "$MOD/command.sh" "$HOOKS"/*.so "$HOOKS"/*_render "$HOOKS"/*.sh

# The installer checks these files one by one instead of walking the card (QNX fs-dos
# fails to walk some FAT cards, and a partly copied card is caught by name).
( cd "$ROOT" && find . -type f | sort ) > "$MOD/carplay/manifest.txt"

GIT_REV="$(git -C "$PROJECT_DIR" rev-parse --short HEAD 2>/dev/null || echo unknown)"
GIT_DIRTY=""
git -C "$PROJECT_DIR" diff --quiet HEAD 2>/dev/null || GIT_DIRTY=" (dirty)"
cat > "$MOD/carplay/build_info.txt" <<EOF
built_at=$BUILD_HUMAN ($CARPLAY_BUILD_ISO)
stamp=$CARPLAY_BUILD_STAMP
commit=$GIT_REV$GIT_DIRTY
audio=$AUDIO
wireless=$WIRELESS_STAGED
EOF

( cd "$OUT" && set -- install_MoreIncredibleBash uninstall_MoreIncredibleBash reset_pairings_MoreIncredibleBash
  COPYFILE_DISABLE=1 zip -qrX "$ZIP_OUT" "$@" )

echo "Built $BUILD_HUMAN from $GIT_REV$GIT_DIRTY, audio: $AUDIO, wireless: $WIRELESS_STAGED"
( cd "$PKG" && find . -type f | sort )
echo "Folder: build/$NAME/install_MoreIncredibleBash"
echo "Zip:    build/$(basename "$ZIP_OUT")  (copy mod/ onto the M.I.B. SD card)"
