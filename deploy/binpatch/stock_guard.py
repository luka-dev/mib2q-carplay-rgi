"""Read-only preflight for legacy and current M.I.B. backups (MicroPython)."""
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

# Legacy pre-MWLX static Wi-Fi driver shipped in MHI2Q-2026-10-29 and
# MHI2Q-2026-11-04 (deploy/wifi/runtime/manifest.json).
LEGACY_WIFI_STOCK_SIZE = 418361
LEGACY_WIFI_STOCK_SHA256 = (
    'd7fbf49b297665cbb8c6ba71b41ac892ccd062e0dcbd8339f3286555db1f394a'
)
LEGACY_WIFI_DRIVER_SIZE = 484052
LEGACY_WIFI_DRIVER_SHA256 = (
    '47a370bc30ca1b038fa5baee1c3eb6f3ef567788a70f57aed3957e98a35a1f05'
)


def _is_regular(path):
    stat_fn = os.lstat if hasattr(os, 'lstat') else os.stat
    try:
        st = stat_fn(path)
    except OSError:
        return False
    return (st[0] & 0xf000) == 0x8000


def _sha256_bytes(data):
    h = hashlib.sha256()
    h.update(data)
    return binascii.hexlify(h.digest()).decode()


def compatible(path):
    stock_path = path + '.carplay-stock'
    if not _is_regular(stock_path) or not _is_regular(path):
        return False
    with open(stock_path, 'rb') as f:
        stock = f.read()
    with open(path, 'rb') as f:
        live = f.read()
    if not stock.startswith(b'\x7fELF') or not live.startswith(b'\x7fELF'):
        return False
    if path.endswith('/smartphone_integrator'):
        launcher = b'/si-wireless/smartphone_integrator'
        old_launcher = b'/si-wireless-stage2/smartphone_integrator'
        if launcher in stock or old_launcher in stock:
            return False
        if live == stock or (launcher in live and b'si-startup:' in live):
            return True
        # Legacy wired SI is the original with just the re-arm instruction
        # from binpatch.py changed. Compare the entire rest of the file.
        old = b'\x00\x30\xa0\xe3'
        new = b'\x2e\x33\x09\xe0'
        pos = live.find(new)
        while pos >= 0:
            if stock[pos:pos+len(old)] == old and stock[:pos] == live[:pos]:
                return stock[pos+len(old):] == live[pos+len(new):]
            pos = live.find(new, pos + 1)
        return False

    # Stock firmware from a later update must never be treated as a mod
    # just because a previous installation left its backup on disk.
    if path.endswith('/btstack'):
        return b'BTGX' not in stock and (live == stock or b'BTGX' in live)

    if path.endswith('/devnp-mrvl_wlan-sdiorm.so'):
        if b'MWLX' in stock:
            return False
        if (
            len(stock) == LEGACY_WIFI_DRIVER_SIZE
            and _sha256_bytes(stock) == LEGACY_WIFI_DRIVER_SHA256
        ):
            return False
        if live == stock or b'MWLX' in live:
            return True
        return (
            len(stock) == LEGACY_WIFI_STOCK_SIZE
            and len(live) == LEGACY_WIFI_DRIVER_SIZE
            and _sha256_bytes(stock) == LEGACY_WIFI_STOCK_SHA256
            and _sha256_bytes(live) == LEGACY_WIFI_DRIVER_SHA256
        )

    return False


if __name__ == '__main__':
    sys.exit(0 if compatible(sys.argv[1]) else 1)
