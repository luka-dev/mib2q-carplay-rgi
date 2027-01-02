#!/bin/sh
# patch_medialauncher() from the M.I.B. installer on a stock-shaped medialauncher.json:
# only media_app gets the preload, once, from the backup; every doubt leaves or restores stock.
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
SRC=$ROOT/install_MoreIncredibleBash/mod/custom.sh
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
fail() { echo "FAIL ($sh): $*"; exit 1; }
{ echo 'set -u'
  sed -n '/^backup_once()/,/^}/p;/^commit_patched()/,/^}/p;/^stock_text_src()/,/^}/p;/^same_text()/p' "$SRC"
  sed -n '/^patch_medialauncher()/,/^}/p' "$SRC"
  echo 'D=$1; MEDIA_CFG=$1/ml.json; ENV_FILE=$1/env; USB_UPMIX_DIR=$1/hooks; USB_UPMIX_STATE_DIR=$1/persist; patch_medialauncher'
} > "$T/h.sh"
cat > "$T/stock" <<'J'
#<composition>MediaLauncher</composition>
{
    "service":{
        "drive_handler":{
            "executable":"cdpub",
            "path":"/mnt/app/armle/bin",
            "envs":["LD_LIBRARY_PATH=/mnt/app/armle/lib"]
        }
    },
    "controller":{
        "general":{
            "vital":true
        },
        "media_app":{
            "executable":"media",
            "path":"/mnt/app/eso/bin/apps",
            "parameter":"",
            "envs":["LD_LIBRARY_PATH=/eso/lib:/mnt/app/usr/lib", "GRAPHICS_ROOT=/proc/boot"]
        },
        "diagnosis":{
            "watchdogEnabled":false
        }
    }
}
J
shells=
for s in /bin/ksh /bin/mksh /bin/dash /bin/sh; do [ -x "$s" ] && shells="$shells $s"; done
for sh in $shells; do
    U=$T/u; rm -rf "$U"; mkdir -p "$U/hooks" "$U/persist"
    J=$U/ml.json; cp "$T/stock" "$J"
    echo 'export AUDIO_AMP_MODE=external_512' > "$U/env"
    echo lib > "$U/hooks/libcarplay_usb_upmix.so"; : > "$U/hooks/carplay_usb_media"
    echo xxx > "$U/persist/usb_upmix_strikes"
    run() { "$sh" "$T/h.sh" "$U" > "$U/out" || fail "$1: non-zero"; }
    is_stock() { cmp -s "$J" "$T/stock" && [ ! -e "$J.carplay-stock" ] || fail "$1: not stock"; }
    sed 's#"GRAPHICS_ROOT=/proc/boot"#&, "LD_PRELOAD='"$U"'/hooks/libcarplay_usb_upmix.so"#' "$T/stock" > "$T/want"
    ! cmp -s "$T/stock" "$T/want" || fail "nothing to look for"
    run install; cmp -s "$J" "$T/want" || fail "patched file"
    cmp -s "$J.carplay-stock" "$T/stock" || fail "backup"
    [ ! -e "$U/hooks/carplay_usb_media" ] || fail "the unused starter was left behind"
    [ ! -e "$U/persist/usb_upmix_strikes" ] || fail "an install gives the upmix a fresh chance"
    run again; cmp -s "$J" "$T/want" && cmp -s "$J.carplay-stock" "$T/stock" || fail "second run"
    : > "$U/no_usb_upmix.txt"; run "switched off"; is_stock "switched off"; rm "$U/no_usb_upmix.txt"
    run on; echo 'export AUDIO_AMP_MODE=internal' > "$U/env"; run "internal amp"; is_stock "internal amp"
    echo 'export AUDIO_AMP_MODE=external' > "$U/env"
    run on; rm "$U/hooks/libcarplay_usb_upmix.so"; run "library missing"; is_stock "library missing"
    : > "$U/hooks/libcarplay_usb_upmix.so"; run "library empty"; is_stock "library empty"
    echo lib > "$U/hooks/libcarplay_usb_upmix.so"
    sed 's/"GRAPHICS_ROOT.*/"GRAPHICS_ROOT=x",/' "$T/stock" > "$J"; cp "$J" "$U/odd"
    run "unknown layout"; cmp -s "$J" "$U/odd" && [ ! -e "$J.carplay-stock" ] || fail "unknown layout was touched"
    rm "$J"; run "no file"; [ ! -e "$J" ] || fail "file created"
    [ -z "$(ls "$U" | grep carplay-new || true)" ] || fail "temp file left"
done
echo "test_install_usb_upmix:$shells OK"
