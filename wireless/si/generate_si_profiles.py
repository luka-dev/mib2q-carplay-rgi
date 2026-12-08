#!/usr/bin/env python3
"""Generate the read-only CN runtime table from the installer's firmware registry."""
from pathlib import Path
import re
import sys

IDENTITY = ('controller_ptr', 'registration_array', 'listener_dispatch', 'job_vtable')
ADDRESSES = IDENTITY + ('listener_vtable',)
FIELDS = ADDRESSES + ('dispatch_off', 'job_slots', 'wait_seconds')


def render(profiles):
    rows = []
    seen = set()
    for train, p in sorted(profiles.items()):
        if p is None:
            continue
        if not re.fullmatch(r'MHI2Q_CN_AU[A-Z0-9]+_[A-Z0-9]+', train):
            raise ValueError('invalid CN train ' + train)
        if set(p) != set(FIELDS + ('stock_sha256',)) or not re.fullmatch('[a-f0-9]{64}', p['stock_sha256']):
            raise ValueError('incomplete profile or invalid stock SHA-256 for ' + train)
        if any(type(p[k]) is not int for k in FIELDS):
            raise ValueError('non-integer layout field for ' + train)
        if any(not 0x100000 <= p[k] <= 0xfffffffc or p[k] % 4 for k in ADDRESSES):
            raise ValueError('invalid or unaligned address for ' + train)
        if not 0 < p['dispatch_off'] <= 0xffc or p['dispatch_off'] % 4:
            raise ValueError('invalid A32 dispatch offset for ' + train)
        if not 3 <= p['job_slots'] <= 6 or not 1 <= p['wait_seconds'] <= 90:
            raise ValueError('unsupported job table size or timeout for ' + train)
        key = tuple(p[k] for k in IDENTITY)
        if key in seen:
            raise ValueError('ambiguous ABI 3 identity for ' + train)
        seen.add(key)
        fields = ['.train = "' + train + '"']
        fields.extend('.%s = %#xu' % (k, p[k]) for k in FIELDS)
        rows.append('    {\n        ' + ',\n        '.join(fields) + ',\n    },\n')
    if not rows:
        raise ValueError('no enabled CN firmware profiles')
    return ''.join(rows)


if __name__ == '__main__':
    sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'deploy/binpatch'))
    from wireless_install import SI_PROFILES

    if len(sys.argv) != 2:
        raise SystemExit('usage: generate_si_profiles.py OUTPUT.inc')
    Path(sys.argv[1]).write_text(render(SI_PROFILES))
