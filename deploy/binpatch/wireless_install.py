"""Firmware-agnostic verifier for MHI2Q Wireless CarPlay staged payloads.

Runs under CPython or M.I.B. MicroPython on QNX 6.5.
Exit codes:
  0 - verified / compatible / is launcher
  3 - not launcher (for is-si-launcher)
  4 - incompatible libairplay.so (skip wireless cleanly; keep wired CarPlay)
  1 - corrupt/missing staged payload or invalid state
"""
import os
import sys

try:
    import hashlib
except ImportError:
    import uhashlib as hashlib
try:
    import binascii
except ImportError:
    import ubinascii as binascii
try:
    import json
except ImportError:
    import ujson as json

# libairplay 210.81 prologues required by hook/wireless/stock210_abi.c (US/ER/JP)
AIRPLAY_210_CHECKS = (
    (0x6c324, binascii.unhexlify('f0452de90cd04de20140a0e100a0a0e1')),
    (0x302e0, binascii.unhexlify('f04f2de91c3002e3a1df4de2202002e3')),
)


def stat_reg(path):
    try:
        st = os.stat(path)
    except OSError as err:
        if err.args and err.args[0] == 2:
            return None
        raise
    if st[0] & 0xf000 != 0x8000:
        raise ValueError('not a regular file: ' + path)
    return st


def sha256_file(path):
    if stat_reg(path) is None:
        raise ValueError('missing file: ' + path)
    h = hashlib.sha256()
    with open(path, 'rb') as fp:
        while True:
            chunk = fp.read(16384)
            if not chunk:
                break
            h.update(chunk)
    return binascii.hexlify(h.digest()).decode()


def load_manifest(wdir):
    mpath = wdir + '/manifest.json'
    if stat_reg(mpath) is None:
        raise ValueError('missing wireless manifest: ' + mpath)
    with open(mpath) as fp:
        return json.load(fp)


def verify_stage(wdir):
    meta = load_manifest(wdir)
    files = meta.get('files') or {}
    if not files:
        raise ValueError('empty wireless manifest')
    for rel, expected in files.items():
        if sha256_file(wdir + '/' + rel) != expected:
            raise ValueError('staged wireless payload SHA mismatch: ' + rel)
    return 0, {'status': 'stage-verified', 'files': len(files)}


def check_airplay(airplay_path):
    if stat_reg(airplay_path) is None:
        return 4, {'status': 'skipped', 'reason': 'missing libairplay.so'}
    with open(airplay_path, 'rb') as fp:
        for off, expected in AIRPLAY_210_CHECKS:
            fp.seek(off)
            if fp.read(len(expected)) != expected:
                return 4, {'status': 'skipped', 'reason': 'libairplay.so differs from stock 210.81'}
    return 0, {'status': 'ready', 'airplay': '210.81'}


def is_si_launcher(wdir, si_path):
    st = stat_reg(si_path)
    if st is None:
        return 1, {'launcher': False}
    meta = load_manifest(wdir)
    expected = (meta.get('files') or {}).get('si_startup')
    if expected and sha256_file(si_path) == expected:
        return 0, {'launcher': True}
    # Also recognize any earlier si_startup launcher binary (< 128 KB with si-startup marker)
    if st[6] < 131072:
        with open(si_path, 'rb') as fp:
            data = fp.read()
        if b'si-startup:' in data and (
            b'/si-wireless/smartphone_integrator' in data
            or b'/si-wireless-stage2/smartphone_integrator' in data
        ):
            return 0, {'launcher': True, 'legacy': True}
    return 3, {'launcher': False}


def main(argv):
    try:
        if len(argv) == 3 and argv[1] == 'verify-stage':
            code, info = verify_stage(argv[2])
        elif len(argv) == 3 and argv[1] == 'check-airplay':
            code, info = check_airplay(argv[2])
        elif len(argv) == 4 and argv[1] == 'is-si-launcher':
            code, info = is_si_launcher(argv[2], argv[3])
        else:
            print('usage: wireless_install.py verify-stage WDIR | check-airplay LIBAIRPLAY | is-si-launcher WDIR SI_BIN')
            return 1
        print(json.dumps(info))
        return code
    except Exception as err:
        print('wireless_install error: ' + str(err))
        return 1


if __name__ == '__main__':
    sys.exit(main(sys.argv))
