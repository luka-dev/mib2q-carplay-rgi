#!/bin/bash
# The amplifier flash stays a separate package: the three M.I.B. cards neither carry it nor
# start it, prepare_install.sh checks the staged cards, and the check catches each violation.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.." && pwd); CHECK=$ROOT/scripts/check_no_amp_flash.sh
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
fail() { echo "FAIL: $1"; exit 1; }

"$CHECK" "$ROOT"/{install,uninstall,logging}_MoreIncredibleBash/mod "$ROOT/deploy/binpatch" "$ROOT/deploy/smartphone_integrator" "$ROOT/wireless/integration"
grep -q '^"$SCRIPT_DIR/check_no_amp_flash.sh" "$MOD" "$UMOD" "$LMOD"$' "$ROOT/scripts/prepare_install.sh" ||
    fail "prepare_install.sh does not check the staged cards"

card() { rm -rf "$T/mod"; cp -R "$ROOT/install_MoreIncredibleBash/mod" "$T/mod"; }
caught() { ! "$CHECK" "$T/mod" > "$T/log" 2>&1 && grep -q "$2" "$T/log" || fail "$1 not caught"; }
card; "$CHECK" "$T/mod" || fail "clean card refused"
card; cp -R "$ROOT/amp_upgrade_SWUP" "$T/mod/"; caught "upgrade package" 'amplifier package file'
card; cp "$ROOT/amp_rollback_SWUP/AMP16bAPN/AMP16bAPPL/11/default/PA00003_1420_Apl.bin" "$T/mod/data.bin"
caught "renamed firmware image" 'same content as amp_'
for line in 'on -f rcc /usr/apps/mib2_ioc_flash program amp.bin' 'sh "$D/amp_upgrade_SWUP/run.sh"' '/fs/sda0/apps/flashit amp.bin'; do
    card; echo "$line" >> "$T/mod/custom.sh"; caught "$line" 'custom.sh:'
done
echo "amplifier flash: absent from the install, uninstall and logging cards, never started, violations caught PASS"
