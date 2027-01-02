#!/bin/bash
# Assemble the unified M.I.B. release packages (wired + wireless CarPlay, audio, UI):
#
#   ./scripts/prepare_install.sh                    # full rebuild + package
#   ./scripts/prepare_install.sh --no-build         # re-verify & repack existing build outputs
#   ./scripts/prepare_install.sh [hook_dir]         # optional custom hook dir (default: build/wireless)
#
# Stages build/release/{install,uninstall,logging}/mod/ and writes three flat
# M.I.B. release archives (each containing mod/ directly at the ZIP root), plus the
# rescue card for a unit stuck on the boot logo (its files at the ZIP root):
#   build/install_<stamp>.zip
#   build/uninstall_<stamp>.zip
#   build/logging_<stamp>.zip
#   build/rescue_<stamp>.zip
set -e
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"

# The release always builds the unified hook with normal logging and no lab/trace modes.
export LOG=1
export AUDIO_STATE_TRACE=0 ALTSCREEN_PACE_TRACE=0 LOG_RGD_PACKET_RAW=0
export WIRELESS_ALT_QEMU=0 HTTP210_LAB=0 CARPLAY_CABIN_LAB=0

SKIP_BUILD="${SKIP_BUILD:-0}"
IN_ARG=""
while [ "$#" -gt 0 ]; do
  case "$1" in
    --no-build) SKIP_BUILD=1 ;;
    -h|--help)
      echo "usage: $0 [--no-build] [hook build dir (default: build/wireless)]" >&2
      exit 0
      ;;
    -*)
      echo "usage: $0 [--no-build] [hook build dir (default: build/wireless)]" >&2
      exit 2
      ;;
    *)
      [ -z "$IN_ARG" ] || { echo "usage: $0 [--no-build] [hook build dir (default: build/wireless)]" >&2; exit 2; }
      IN_ARG="$1"
      ;;
  esac
  shift
done
[ -n "$IN_ARG" ] || IN_ARG="$PROJECT_DIR/build/wireless"

mkdir -p "$IN_ARG"
IN="$(cd "$IN_ARG" && pwd)"

export CARPLAY_BUILD_DATE="${CARPLAY_BUILD_DATE:-$(date +%Y-%m-%d)}"
export CARPLAY_BUILD_STAMP="${CARPLAY_BUILD_STAMP:-$(date +%Y-%m-%d_%H%M)}"
export CARPLAY_BUILD_ISO="${CARPLAY_BUILD_ISO:-$(date -u +%Y-%m-%dT%H:%M:%SZ)}"
BUILD_HUMAN="$(date '+%Y-%m-%d %H:%M')"

if [ "$SKIP_BUILD" != "1" ]; then
  "$SCRIPT_DIR/build_java.sh"
  "$SCRIPT_DIR/build_renderers.sh"
  OUTDIR_REL=build/wireless "$SCRIPT_DIR/build_wireless.sh"
fi

# A caller may supply a separately built hook, so check the artifacts selected
# for this ZIP as well as the standard hook verified by build_wireless.sh.
for lib in libcarplay_hook.so libcarplay_apac.so; do
  [ -f "$IN/$lib" ] || { echo "error: missing $IN/$lib" >&2; exit 1; }
done
READELF=
for tool in readelf llvm-readelf greadelf; do
  command -v "$tool" >/dev/null 2>&1 && { READELF=$tool; break; }
done
[ -n "$READELF" ] || { echo "error: readelf is required to verify the release libraries" >&2; exit 1; }
exports() {
  "$READELF" --dyn-syms --wide "$1" | awk '$7 != "UND" && $5 == "GLOBAL" { print $8 }'
}
if LC_ALL=C grep -aFq '/carplay-cabin-measure-v1' "$IN/libcarplay_hook.so"; then
  echo "error: cabin measurement hook is lab-only" >&2
  exit 1
fi
HOOK_EXPORTS=$(exports "$IN/libcarplay_hook.so")
for sym in kill bind AirPlayReceiverServerCreate AirPlayReceiverServerSetDelegate HIDDevicePostReport \
           APSMFiPlatform_CreateSignature APSMFiPlatform_CopyCertificate \
           SHA1_Init_compat SHA1_Update_compat SHA1_Final_compat \
           snd_pcm_open_name snd_pcm_plugin_params snd_pcm_plugin_setup snd_pcm_plugin_write snd_pcm_close; do
  grep -qx "$sym" <<< "$HOOK_EXPORTS" || { echo "error: release hook is missing $sym" >&2; exit 1; }
done
if ! exports "$IN/libcarplay_apac.so" | grep -qx spa_apac_codec_get_api; then
  echo "error: missing APAC codec API in $IN/libcarplay_apac.so" >&2; exit 1
fi
if grep -aEq '/tmp/carplay_(state_trace|alt_pace)\.log|RGD 0x5201 raw|lab_http_request|CP_WIRELESS_ALT_QEMU' "$IN/libcarplay_hook.so"; then
  echo "error: diagnostic hook in $IN; a release requires the production profile" >&2; exit 1
fi
if [ -f "$PROJECT_DIR/build/maneuver_render" ]; then
  if grep -aFq 'CR_DEBUG_GRID_BUILD' "$PROJECT_DIR/build/maneuver_render" ||
     ! grep -aFq 'CR_RENDER_PROD_BUILD' "$PROJECT_DIR/build/maneuver_render"; then
    echo "error: non-production or debug-grid maneuver_render in build/; rebuild with ./scripts/build_renderers.sh before packing" >&2; exit 1
  fi
fi

OUT="$PROJECT_DIR/build/release"
ZIP_OUT="$PROJECT_DIR/build/install_${CARPLAY_BUILD_STAMP}.zip"
UNINSTALL_ZIP_OUT="$PROJECT_DIR/build/uninstall_${CARPLAY_BUILD_STAMP}.zip"
LOGGING_ZIP_OUT="$PROJECT_DIR/build/logging_${CARPLAY_BUILD_STAMP}.zip"
RESCUE_ZIP_OUT="$PROJECT_DIR/build/rescue_${CARPLAY_BUILD_STAMP}.zip"
PKG="$OUT/install"
MOD="$PKG/mod"
UPKG="$OUT/uninstall"
UMOD="$UPKG/mod"
LPKG="$OUT/logging"
LMOD="$LPKG/mod"
ROOT="$MOD/carplay/root"
HOOKS="$ROOT/mnt/app/root/hooks"
SI="$PROJECT_DIR/deploy/smartphone_integrator"

# Fail before replacing an existing output if any reviewed network resource changed.
python3 "$PROJECT_DIR/scripts/network_patcher.py" status > /dev/null
rm -rf "$OUT" "$ZIP_OUT" "$UNINSTALL_ZIP_OUT" "$LOGGING_ZIP_OUT" "$RESCUE_ZIP_OUT"
mkdir -p "$HOOKS" "$ROOT/mnt/app/eso/hmi/lsd/jars" "$ROOT/mnt/app/eso/hmi/lsd/images/HMIEarlyAppsEvoHigh"

cp "$PROJECT_DIR/install_MoreIncredibleBash/mod/custom.sh" "$PROJECT_DIR/install_MoreIncredibleBash/mod/command.sh" "$MOD/"
cp "$PROJECT_DIR/wireless/integration/installer_wifi.sh" "$MOD/carplay/"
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
mkdir -p "$UMOD/carplay" "$LMOD"
for card in "$MOD" "$UMOD"; do
    cp "$PROJECT_DIR"/deploy/binpatch/stock_guard.{py,sh} "$card/carplay/"
done
cp "$PROJECT_DIR/uninstall_MoreIncredibleBash/mod/"{command,custom}.sh "$UMOD/"
cp "$PROJECT_DIR/wireless/integration/rc_local_manage.sh" "$UMOD/carplay/"
chmod 755 "$UMOD/custom.sh" "$UMOD/command.sh" "$UMOD/carplay/rc_local_manage.sh"
cp "$PROJECT_DIR/logging_MoreIncredibleBash/mod/"{command,custom}.sh "$LMOD/"
chmod 755 "$LMOD/custom.sh" "$LMOD/command.sh"

# Wireless CarPlay stack stays OUTSIDE root/manifest and patches THIS unit's own btstack + SI
# dynamically on-device (firmware-agnostic across US/ER/JP/etc.; unsupported trains stay wired).
WSTAGE="$MOD/carplay/wireless"
mkdir -p "$WSTAGE/si" "$WSTAGE/hooks" "$WSTAGE/mfi"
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
    "$PROJECT_DIR/wireless/companion/target/armv7-unknown-nto-qnx650/release/carplay-companion" \
    "$PROJECT_DIR/wireless/integration/out/dio_owner_exec.handoff.offline" \
    "$PROJECT_DIR/wireless/integration/out/wireless_runtime" \
    "$PROJECT_DIR/wireless/integration/out/mdns_probe" \
    "$PROJECT_DIR/wireless/integration/out/wireless_autoconf" \
    "$PROJECT_DIR/wireless/integration/out/carplay_install_prep" \
    "$PROJECT_DIR/wireless/integration/wireless_si_runtime.sh" \
    "$PROJECT_DIR/wireless/integration/rc_local_manage.sh" \
    "$PROJECT_DIR/deploy/mfi/certificate.p7b" \
    "$PROJECT_DIR/deploy/mfi/identity.pk8"; do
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
cp "$PROJECT_DIR/wireless/integration/wireless_si_runtime.sh" "$WSTAGE/hooks/wireless_si_runtime.sh"
cp "$PROJECT_DIR/wireless/integration/rc_local_manage.sh" "$WSTAGE/hooks/rc_local_manage.sh"
cp "$PROJECT_DIR/wireless/companion/target/armv7-unknown-nto-qnx650/release/carplay-companion" "$WSTAGE/hooks/carplay-companion"
cp "$PROJECT_DIR/wireless/companion/carplay_companion.sh" "$WSTAGE/hooks/carplay_companion.sh"
cp "$PROJECT_DIR/logging_MoreIncredibleBash/mod/custom.sh" "$WSTAGE/hooks/carplay_report.sh"
cp "$PROJECT_DIR/deploy/mfi/certificate.p7b" "$WSTAGE/mfi/certificate.p7b"
cp "$PROJECT_DIR/deploy/mfi/identity.pk8" "$WSTAGE/mfi/identity.pk8"
chmod 755 "$WSTAGE/si_startup" "$WSTAGE/si"/* "$WSTAGE/hooks"/*
chmod 644 "$WSTAGE/btstack_graft.bin" "$WSTAGE/btstack_graft.json" "$WSTAGE/mfi/certificate.p7b" "$WSTAGE/mfi/identity.pk8"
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

# the knob values recorded beside each model must be the ones carplay.env ships
python3 "$PROJECT_DIR/scripts/check_model_settings.py" "$SI/carplay.env" "$PROJECT_DIR"/models/*/settings.json

cp "$IN/libcarplay_hook.so" "$HOOKS/"
cp "$IN/libcarplay_apac.so" "$HOOKS/"
cp "$PROJECT_DIR/models/scene-masknet-v2/scene_masknet_v2.bin" "$HOOKS/"
cp "$PROJECT_DIR/build/maneuver_render" "$PROJECT_DIR/build/altscreen_render" "$HOOKS/"
cp "$PROJECT_DIR/maneuver_render/resources/flag_atlas.rgba" "$HOOKS/"
cp "$SI/carplay.env" "$SI"/carplay_{startup,monitor,processes,cleanup,ncm_cleanup}.sh "$HOOKS/"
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
cp "$PROJECT_DIR/deploy/hmi/carplay_dolby_atmos.png" \
   "$PROJECT_DIR/deploy/hmi/carplay_badge_20.png" \
   "$PROJECT_DIR/deploy/hmi/carplay_badge_51.png" \
   "$ROOT/mnt/app/eso/hmi/lsd/images/"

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
audio=yes
wireless=yes
EOF

# Flat M.I.B. archives: mod/ sits directly at each ZIP root so extracting onto
# the SD card root works without stripping an extra wrapper folder.
rm -f "$ZIP_OUT" "$UNINSTALL_ZIP_OUT" "$LOGGING_ZIP_OUT"
( cd "$PKG"  && COPYFILE_DISABLE=1 zip -qrX "$ZIP_OUT" mod )
( cd "$UPKG" && COPYFILE_DISABLE=1 zip -qrX "$UNINSTALL_ZIP_OUT" mod )
( cd "$LPKG" && COPYFILE_DISABLE=1 zip -qrX "$LOGGING_ZIP_OUT" mod )
"$SCRIPT_DIR/pack_rescue.sh" "$RESCUE_ZIP_OUT"

echo "Built $BUILD_HUMAN from $GIT_REV$GIT_DIRTY, audio: yes, wireless: yes"
( cd "$PKG" && find . -type f | sort )
echo "Staged:        build/release/{install,uninstall,logging}/mod"
echo "Install zip:   build/$(basename "$ZIP_OUT")  (extract mod/ onto M.I.B. SD card root)"
echo "Uninstall zip: build/$(basename "$UNINSTALL_ZIP_OUT")"
echo "Logging zip:   build/$(basename "$LOGGING_ZIP_OUT")"
echo "Rescue zip:    build/$(basename "$RESCUE_ZIP_OUT")  (extract over an M.I.B. 3.7.1 SD card)"
