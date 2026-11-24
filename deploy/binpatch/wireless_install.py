"""Compatibility and integrity verifier for MHI2Q Wireless CarPlay payloads.

Runs under either CPython or M.I.B. MicroPython on QNX 6.5.
Exit codes:
  0 - compatible / verified
  3 - already matched (for is-si-launcher)
  4 - foreign firmware btstack/SI (skip wireless cleanly; keep wired CarPlay)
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


def verify_stage(wdir, meta):
    files = meta.get('files') or {}
    if not files:
        raise ValueError('empty wireless manifest')
    for rel, expected in files.items():
        if sha256_file(wdir + '/' + rel) != expected:
            raise ValueError('staged wireless payload SHA mismatch: ' + rel)


def check_compat(wdir, bt_path, si_path):
    meta = load_manifest(wdir)
    verify_stage(wdir, meta)

    if stat_reg(bt_path) is None or stat_reg(si_path) is None:
        return 4, {'status': 'skipped', 'reason': 'missing btstack or smartphone_integrator'}

    bt_stock = meta['btstack_stock_sha256']
    bt_known_grafts = set(meta.get('btstack_graft_sha256s') or ())
    bt_known_grafts.add(meta['files']['btstack'])

    si_stocks = set(meta.get('si_stock_sha256s') or ())
    si_rearms = set(meta.get('si_rearm_sha256s') or ())
    si_launchers = set(meta.get('si_launcher_sha256s') or ())
    si_launchers.add(meta['files']['si_startup'])

    bt_sha = sha256_file(bt_path)
    bt_bak = bt_path + '.carplay-stock'
    bt_bak_sha = sha256_file(bt_bak) if stat_reg(bt_bak) is not None else None
    if bt_sha == bt_stock:
        bt_ok = True
    elif bt_sha in bt_known_grafts:
        if bt_bak_sha is not None and bt_bak_sha != bt_stock:
            raise ValueError('btstack.carplay-stock does not match stock MU1316')
        bt_ok = True
    elif bt_bak_sha == bt_stock:
        # Upgrading from an earlier CarPlay btstack graft on a verified stock MU1316 unit.
        bt_ok = True
    else:
        bt_ok = False

    si_sha = sha256_file(si_path)
    si_bak = si_path + '.carplay-stock'
    si_bak_sha = sha256_file(si_bak) if stat_reg(si_bak) is not None else None
    if si_sha in si_stocks or si_sha in si_rearms:
        if si_bak_sha is not None and si_bak_sha not in si_stocks:
            raise ValueError('smartphone_integrator.carplay-stock does not match stock MU1316')
        si_ok = True
    elif si_sha in si_launchers:
        if si_bak_sha is not None and si_bak_sha not in si_stocks:
            raise ValueError('smartphone_integrator.carplay-stock does not match stock MU1316')
        si_ok = True
    elif si_bak_sha in si_stocks:
        # Upgrading from an earlier CarPlay SI launcher on a verified stock MU1316 unit.
        si_ok = True
    else:
        si_ok = False

    if not (bt_ok and si_ok):
        return 4, {
            'status': 'skipped',
            'reason': 'firmware btstack/SI differs from supported MU1316 layout',
            'bt_ok': bt_ok,
            'si_ok': si_ok,
        }
    return 0, {'status': 'ready', 'bt_sha256': bt_sha, 'si_sha256': si_sha}


def is_si_launcher(wdir, si_path):
    if stat_reg(si_path) is None:
        return 1, {'launcher': False}
    meta = load_manifest(wdir)
    launchers = set(meta.get('si_launcher_sha256s') or ())
    launchers.add(meta['files']['si_startup'])
    if sha256_file(si_path) in launchers:
        return 0, {'launcher': True}
    return 3, {'launcher': False}


def main(argv):
    try:
        if len(argv) == 5 and argv[1] == 'check':
            code, info = check_compat(argv[2], argv[3], argv[4])
        elif len(argv) == 4 and argv[1] == 'is-si-launcher':
            code, info = is_si_launcher(argv[2], argv[3])
        else:
            print('usage: wireless_install.py check WDIR BT_BIN SI_BIN | is-si-launcher WDIR SI_BIN')
            return 1
        print(json.dumps(info))
        return code
    except Exception as err:
        print('wireless_install error: ' + str(err))
        return 1


if __name__ == '__main__':
    sys.exit(main(sys.argv))
