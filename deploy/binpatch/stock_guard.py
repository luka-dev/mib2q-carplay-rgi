"""Read-only preflight for legacy and current M.I.B. backups (MicroPython)."""
import sys


def compatible(path):
    with open(path + '.carplay-stock', 'rb') as f:
        stock = f.read()
    with open(path, 'rb') as f:
        live = f.read()
    if not stock.startswith(b'\x7fELF') or not live.startswith(b'\x7fELF'):
        return False
    if path.endswith('/smartphone_integrator'):
        launcher = b'/si-wireless/smartphone_integrator'
        if launcher in stock:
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
    marker = b'BTGX' if path.endswith('/btstack') else b'MWLX'
    return marker not in stock and (live == stock or marker in live)


if __name__ == '__main__':
    sys.exit(0 if compatible(sys.argv[1]) else 1)
