"""Read-only preflight and verified SI stock backup recovery (MicroPython)."""
import os
import sys

try:
    import struct
except ImportError:
    import ustruct as struct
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

SI_LAUNCHER = b'/si-wireless/smartphone_integrator'
SI_OLD_LAUNCHER = b'/si-wireless-stage2/smartphone_integrator'

# SI patch constants (must stay in sync with deploy/binpatch/binpatch.py and
# deploy/binpatch/si_wireless_patcher.py; asserted by tests/test_stock_guard.py).
SI_REARM_FLAG_GUARD = b'\x03\x00\x53\xe3\x00\xe0\xa0\x03'
SI_REARM_FLAG_OLD_TAIL = b'\x03\x30\x95\x17\x00\xe0\xd3\x15'
SI_REARM_FLAG_NEW = b'\x40\xe0\xa0\x13\x89\xe3\x8e\x11\x00\xf0\x20\xe3'
SI_REARM_PRE = b'\x30\x15\xd6\xe5\x53\xce\x86\xe2\x31\x25\xd6\xe5\xd8\x00\x84\xe2'
SI_REARM_OLD = b'\x00\x30\xa0\xe3'
SI_REARM_NEW = b'\x2e\x33\x09\xe0'
SI_REARM_POST = b'\x08\xc0\x8c\xe2\x04\xe0\x8d\xe5\x08\xb0\x8d\xe5\x00\xc0\x8d\xe5'

SI_SWITCHPORT_ANCHOR = (
    b'\x01\x00\x5a\xe3\x23\x00\x00\x0a\x06\x10\xa0\xe1\x07\x20\xa0\xe1'
    b'\x08\x30\xa0\xe1\x05\x00\xa0\xe1\x00\xb0\x8d\xe5'
)
SI_SWITCHPORT_SETUP_REL = 0x0a0
SI_SWITCHPORT_SETUP_OLD_TAIL = (
    b'\x48\xb0\x8d\xe2\xf4\x10\x9d\xe5\x0b\x00\xa0\xe1\x03\x30\x94\xe7'
    b'\x00\x30\xd3\xe5\x03\x00\x19\xe1\x00\x90\xa0\x03\x01\x90\xa0\x13'
)
SI_SWITCHPORT_SETUP_NEW = (
    b'\x48\xb0\x8d\xe2\xf4\x10\x9d\xe5\x0b\x00\xa0\xe1\x04\x00\x00\xea'
    b'\x80\x00\x19\xe3\xfc\xb0\x9d\x15\xd2\xff\xff\x1a\x00\x70\xa0\xe3\xe9\xff\xff\xea'
)
SI_SWITCHPORT_SITES = (
    (0x068, b'\x00\x70\xa0\xe1', b'\x0a\x70\xc0\xe1'),
    (0x0d4, b'\x09\x20\xa0\xe1', b'\x59\x23\xe0\xe7'),
    (0x110, b'\x00\x70\xa0\xe3\xd4\xff\xff\xea', b'\xe6\xff\xff\xea\x00\xf0\x20\xe3'),
    (0x13c, b'\x00\x70\xa0\xe3', b'\x00\xf0\x20\xe3'),
    (0x15c, b'\xc2\xff\xff\xea', b'\xd3\xff\xff\xea'),
    (0x218, b'\x00\x70\xa0\xe3', b'\x00\xf0\x20\xe3'),
    (0x238, b'\x8b\xff\xff\xea', b'\x9c\xff\xff\xea'),
    (0x274, b'\x00\x70\xa0\xe3', b'\x00\xf0\x20\xe3'),
    (0x288, b'\x77\xff\xff\xea\x09\x20\xa0\xe1', b'\x88\xff\xff\xea\x59\x23\xe0\xe7'),
)


def _find_once(data, needle):
    first = data.find(needle)
    if first < 0 or data.find(needle, first + 1) >= 0:
        return -1
    return first


def _eq_range(a, b, start, end):
    """Compare a[start:end] == b[start:end] in 64 KB chunks (MicroPython heap safe)."""
    pos = start
    while pos < end:
        nxt = pos + 65536
        if nxt > end:
            nxt = end
        if a[pos:nxt] != b[pos:nxt]:
            return False
        pos = nxt
    return True


def _match_edits(stock, live, edits):
    """True iff live equals stock everywhere except each (offset, old, new) edit."""
    if len(stock) != len(live):
        return False
    pos = 0
    for off, old, new in sorted(edits):
        if off < pos or off + len(old) > len(stock):
            return False
        if not _eq_range(stock, live, pos, off):
            return False
        if stock[off:off + len(old)] != old or live[off:off + len(new)] != new:
            return False
        pos = off + len(old)
    return _eq_range(stock, live, pos, len(stock))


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


def _si_has_our_patch(data):
    """True if data carries any CarPlay SI launcher, re-arm, fallback, or torn patched word.

    Uses positive word-level detection of our patched instructions rather than
    rejecting arbitrary stock mismatches, so untested pure-stock MHI2Q builds
    with a different branch offset or register layout still pass preflight.
    """
    if SI_LAUNCHER in data or SI_OLD_LAUNCHER in data:
        return True
    if (SI_REARM_PRE + SI_REARM_NEW + SI_REARM_POST) in data:
        return True
    if (SI_REARM_FLAG_GUARD + SI_REARM_FLAG_NEW + SI_REARM_PRE) in data:
        return True
    ra = _find_once(data, SI_REARM_PRE + SI_REARM_OLD + SI_REARM_POST)
    if ra >= 20 and (ra & 3) == 0 and data[ra - 20:ra - 12] == SI_REARM_FLAG_GUARD:
        for k in range(0, len(SI_REARM_FLAG_NEW), 4):
            if data[ra - 12 + k:ra - 8 + k] == SI_REARM_FLAG_NEW[k:k + 4]:
                return True
    sp_at = _find_once(data, SI_SWITCHPORT_ANCHOR)
    if sp_at >= 0x74 and (sp_at & 3) == 0 and sp_at + 0x2a4 <= len(data):
        setup_at = sp_at + SI_SWITCHPORT_SETUP_REL
        # Words 3..8 of SI_SWITCHPORT_SETUP_NEW are unique patched instructions.
        for k in range(12, len(SI_SWITCHPORT_SETUP_NEW), 4):
            if data[setup_at + k:setup_at + k + 4] == SI_SWITCHPORT_SETUP_NEW[k:k + 4]:
                return True
        # Words 0..2 are stock words 1..3 shifted down by 4B; any torn subset
        # touching only words 0..2 leaves an adjacent duplicate at its highest index.
        for k in (0, 4, 8):
            w = SI_SWITCHPORT_SETUP_NEW[k:k + 4]
            if (data[setup_at + k:setup_at + k + 4] == w
                    and data[setup_at + k + 4:setup_at + k + 8] == w):
                return True
        # Round-1 fallback words at +0x110..+0x117
        if (data[sp_at + 0x110:sp_at + 0x114] == b'\xfc\xb0\x9d\xe5'
                or data[sp_at + 0x114:sp_at + 0x118] == b'\xbb\xff\xff\xea'):
            return True
        for rel, _, s_new in SI_SWITCHPORT_SITES:
            for k in range(0, len(s_new), 4):
                if data[sp_at + rel + k:sp_at + rel + k + 4] == s_new[k:k + 4]:
                    return True
    return False


def _si_stock_flag_old(data, ra):
    if ra < 20 or (ra & 3) != 0:
        return None
    if data[ra - 20:ra - 12] != SI_REARM_FLAG_GUARD:
        return None
    w0 = struct.unpack_from('<I', data, ra - 12)[0]
    if (w0 & 0xfffff000) != 0x159f3000:
        return None
    if data[ra - 8:ra] != SI_REARM_FLAG_OLD_TAIL:
        return None
    return data[ra - 12:ra]


def _si_stock_setup_old(data, sp_at):
    setup_at = sp_at + SI_SWITCHPORT_SETUP_REL
    w0 = struct.unpack_from('<I', data, setup_at)[0]
    if (w0 & 0xfffff000) != 0xe59f3000:
        return None
    if data[setup_at + 4:setup_at + len(SI_SWITCHPORT_SETUP_NEW)] != SI_SWITCHPORT_SETUP_OLD_TAIL:
        return None
    return data[setup_at:setup_at + len(SI_SWITCHPORT_SETUP_NEW)]


def _si_compatible_pair(stock, live, allow_launcher=True):
    """True iff stock is unpatched ELF and live is stock, launcher, legacy re-arm, or full SI."""
    if not stock.startswith(b'\x7fELF') or not live.startswith(b'\x7fELF'):
        return False
    if _si_has_our_patch(stock):
        return False
    if live == stock:
        return True
    if allow_launcher and SI_LAUNCHER in live and b'si-startup:' in live:
        return True

    # Wired SI is stock with either:
    #   (a) legacy 4-byte re-arm at Cleanup (ra + 16), OR
    #   (b) full Round-2 patch (Cleanup flag-bit + re-arm + onJob_switchPort sites).
    ra = _find_once(stock, SI_REARM_PRE + SI_REARM_OLD + SI_REARM_POST)
    if ra < 0:
        return False
    rearm_off = ra + len(SI_REARM_PRE)
    if _match_edits(stock, live, [(rearm_off, SI_REARM_OLD, SI_REARM_NEW)]):
        return True

    flag_old = _si_stock_flag_old(stock, ra)
    sp_at = _find_once(stock, SI_SWITCHPORT_ANCHOR)
    if flag_old is None or sp_at < 0x74 or (sp_at & 3) != 0 or sp_at + 0x2a4 > len(stock):
        return False
    setup_old = _si_stock_setup_old(stock, sp_at)
    if setup_old is None:
        return False

    edits = [
        (ra - 12, flag_old, SI_REARM_FLAG_NEW),
        (rearm_off, SI_REARM_OLD, SI_REARM_NEW),
        (sp_at + SI_SWITCHPORT_SETUP_REL, setup_old, SI_SWITCHPORT_SETUP_NEW),
    ]
    for rel, s_old, s_new in SI_SWITCHPORT_SITES:
        edits.append((sp_at + rel, s_old, s_new))
    return _match_edits(stock, live, edits)


def _legacy_rearm_offset(data):
    """Return re-arm offset iff data is uniquely a legacy 4-byte re-arm SI, else -1."""
    if not data.startswith(b'\x7fELF'):
        return -1
    if SI_LAUNCHER in data or SI_OLD_LAUNCHER in data:
        return -1
    ra = _find_once(data, SI_REARM_PRE + SI_REARM_NEW + SI_REARM_POST)
    if ra < 0 or _si_stock_flag_old(data, ra) is None:
        return -1
    sp_at = _find_once(data, SI_SWITCHPORT_ANCHOR)
    if sp_at >= 0:
        if sp_at < 0x74 or (sp_at & 3) != 0 or sp_at + 0x2a4 > len(data):
            return -1
        if _si_stock_setup_old(data, sp_at) is None:
            return -1
        for rel, s_old, _ in SI_SWITCHPORT_SITES:
            if data[sp_at + rel:sp_at + rel + len(s_old)] != s_old:
                return -1
    return ra + len(SI_REARM_PRE)


def _resolve_si_stock_source(si_path):
    """Decide how to obtain a verified pure-stock SI backup when .carplay-stock is absent.

    Returns:
      ('copy', src_path)       - live is already pure stock, or .usb-replug-stock matches live
      ('revert_rearm', offset) - live is a uniquely verified legacy 4-byte re-arm SI
      (None, None)             - unrecoverable modified SI (refuse before altering anything)
    """
    if not _is_regular(si_path):
        return None, None
    with open(si_path, 'rb') as f:
        live = f.read()
    if not live.startswith(b'\x7fELF'):
        return None, None
    if not _si_has_our_patch(live):
        return 'copy', si_path

    # 1. Check sibling .usb-replug-stock (experimental bundle migration path).
    # Require byte-exact wired match (allow_launcher=False) so a random ELF cannot pass.
    bundle_bak = si_path + '.usb-replug-stock'
    if _is_regular(bundle_bak):
        with open(bundle_bak, 'rb') as f:
            cand = f.read()
        if _si_compatible_pair(cand, live, allow_launcher=False):
            return 'copy', bundle_bak

    # 2. Lossless reconstruction ONLY for a uniquely verified legacy 4-byte re-arm SI.
    off = _legacy_rearm_offset(live)
    if off < 0:
        return None, None
    return 'revert_rearm', off


def is_legacy_si_stock(si_path):
    """True iff si_path.carplay-stock is a uniquely verified legacy 4-byte SI compatible with live."""
    stock_path = si_path + '.carplay-stock'
    if not _is_regular(stock_path) or not _is_regular(si_path):
        return False
    with open(stock_path, 'rb') as f:
        bak = f.read()
    off = _legacy_rearm_offset(bak)
    if off < 0:
        return False
    with open(si_path, 'rb') as f:
        live = f.read()
    if not live.startswith(b'\x7fELF'):
        return False
    if SI_LAUNCHER in live and b'si-startup:' in live:
        return True
    # For non-launcher live, live must match the pure stock reconstructed from bak
    # (pure stock, same legacy 4-byte SI, or Round-2 full SI).
    rebuilt = bak[:off] + SI_REARM_OLD + bak[off + len(SI_REARM_OLD):]
    return _si_compatible_pair(rebuilt, live, allow_launcher=False)


def repair_legacy_si_stock(si_path, out_path):
    """Write exact pure stock reconstructed from a legacy 4-byte .carplay-stock and verify."""
    if not is_legacy_si_stock(si_path):
        return False
    stock_path = si_path + '.carplay-stock'
    try:
        with open(stock_path, 'rb') as f:
            bak = f.read()
        off = _legacy_rearm_offset(bak)
        if off < 0:
            return False
        view = memoryview(bak)
        with open(out_path, 'wb') as dst:
            dst.write(view[:off])
            dst.write(SI_REARM_OLD)
            dst.write(view[off + len(SI_REARM_OLD):])
        del view, bak

        with open(out_path, 'rb') as f:
            stock = f.read()
        with open(stock_path, 'rb') as f:
            old_bak = f.read()
        with open(si_path, 'rb') as f:
            live = f.read()
        if (not _si_compatible_pair(stock, old_bak, allow_launcher=False)
                or not _si_compatible_pair(stock, live, allow_launcher=True)):
            try:
                os.unlink(out_path)
            except OSError:
                pass
            return False
        return True
    except OSError:
        try:
            os.unlink(out_path)
        except OSError:
            pass
        return False


def preflight_si(si_path):
    """Read-only preflight when si_path.carplay-stock does not yet exist."""
    mode, _ = _resolve_si_stock_source(si_path)
    return mode is not None


def make_si_stock(si_path, out_path):
    """Materialize a verified pure-stock SI backup at out_path and verify round-trip."""
    mode, arg = _resolve_si_stock_source(si_path)
    if mode is None:
        return False
    try:
        if mode == 'copy':
            with open(arg, 'rb') as src, open(out_path, 'wb') as dst:
                while True:
                    chunk = src.read(65536)
                    if not chunk:
                        break
                    dst.write(chunk)
        else:
            with open(si_path, 'rb') as f:
                live = f.read()
            view = memoryview(live)
            with open(out_path, 'wb') as dst:
                dst.write(view[:arg])
                dst.write(SI_REARM_OLD)
                dst.write(view[arg + len(SI_REARM_OLD):])
            del view, live

        # Read-back round-trip verification against live.
        with open(out_path, 'rb') as f:
            stock = f.read()
        with open(si_path, 'rb') as f:
            live = f.read()
        if not _si_compatible_pair(stock, live, allow_launcher=False):
            try:
                os.unlink(out_path)
            except OSError:
                pass
            return False
        return True
    except OSError:
        try:
            os.unlink(out_path)
        except OSError:
            pass
        return False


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
        return _si_compatible_pair(stock, live, allow_launcher=True)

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
    if len(sys.argv) == 3 and sys.argv[1] == '--preflight-si':
        sys.exit(0 if preflight_si(sys.argv[2]) else 1)
    if len(sys.argv) == 4 and sys.argv[1] == '--make-si-stock':
        sys.exit(0 if make_si_stock(sys.argv[2], sys.argv[3]) else 1)
    if len(sys.argv) == 3 and sys.argv[1] == '--is-legacy-si-stock':
        sys.exit(0 if is_legacy_si_stock(sys.argv[2]) else 1)
    if len(sys.argv) == 4 and sys.argv[1] == '--repair-legacy-si-stock':
        sys.exit(0 if repair_legacy_si_stock(sys.argv[2], sys.argv[3]) else 1)
    if len(sys.argv) == 2:
        sys.exit(0 if compatible(sys.argv[1]) else 1)
    sys.exit(1)
