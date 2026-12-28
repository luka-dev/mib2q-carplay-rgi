#!/bin/bash
# The amplifier (J525) firmware is a separate, manually started SWUP download: a failed flash
# there cannot be undone by the CarPlay uninstaller. Fail when an M.I.B. card folder
# carries that package, any of its firmware images, or a command that starts a flash.
#
#   ./scripts/check_no_amp_flash.sh <card dir> [card dir ...]
set -euo pipefail
[ "$#" -gt 0 ] || { echo "usage: $0 <card dir> [card dir ...]" >&2; exit 2; }
ROOT=$(cd "$(dirname "$0")/.." && pwd)
python3 - "$ROOT" "$@" <<'PY'
import hashlib, re, sys
from pathlib import Path

root = Path(sys.argv[1])
images = {}
for package in ('amp_upgrade_SWUP', 'amp_rollback_SWUP'):
    found = list((root / package).rglob('*.bin'))
    if not found:
        sys.exit(f'error: no firmware image under {package}/, nothing to compare with')
    for p in found:
        images[hashlib.sha256(p.read_bytes()).hexdigest()] = p.relative_to(root)

NAME = re.compile(r'(?i)^(AMP16.*|amp_(upgrade|rollback).*|.*SWUP.*|metainfo2\.txt|finalScript\.sh)$')
# Tools that write firmware. mib2_ioc_flash is allowed for its clean restart only.
FLASH = re.compile(r'(?i)mib2_ioc_flash(?! +(reboot\b|unavailable;)| *\])|\bflash(it|unlock|er)\b|\bswdl(download|update|install|_?cli)\b'
                   r'|AMP16[bq]|amp_(upgrade|rollback)|metainfo2|\b[bq]?SWUP\b')
bad = []
for card in map(Path, sys.argv[2:]):
    files = [p for p in card.rglob('*') if p.is_file()]
    if not files:
        sys.exit(f'error: {card} holds no file')
    for p in files:
        rel = p.relative_to(card)
        if any(NAME.match(part) for part in rel.parts):
            bad.append(f'{p}: amplifier package file')
        data = p.read_bytes()
        image = images.get(hashlib.sha256(data).hexdigest())
        if image:
            bad.append(f'{p}: same content as {image}')
        if p.suffix == '.sh':
            for n, line in enumerate(data.decode('utf-8', 'replace').splitlines(), 1):
                if not line.lstrip().startswith('#') and FLASH.search(line):
                    bad.append(f'{p}:{n}: {line.strip()}')
if bad:
    print('error: the amplifier flash must stay a separate download:', *bad, sep='\n  ', file=sys.stderr)
    sys.exit(1)
PY
