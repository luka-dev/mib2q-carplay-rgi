"""Firmware-agnostic verifier for MHI2Q Wireless CarPlay staged payloads.

Runs under CPython or M.I.B. MicroPython on QNX 6.5.

check-airplay locates the stock AirPlay 210.81 receiver functions the wireless
hook depends on in the unit's own libairplay.so: exported ones by symbol name,
internal ones by a unique instruction signature. With a PROFILE argument it
writes their addresses for hook/wireless/stock210_abi.c, which checks the same
bytes again at load.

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

try:
    import struct
except ImportError:
    import ustruct as struct

# Stock AirPlay 210.81 functions pinned by hook/wireless/stock210_fingerprint.h,
# in the same order: (reference address, exported name or None, first 16 bytes).
# Entry 0 is HTTPServerCreate and entry 1 the stock HTTP request handler.
AIRPLAY_210_FUNCS = (
    (0x6c324, 'HTTPServerCreate', 'f0452de90cd04de20140a0e100a0a0e1'),
    (0x302e0, None, 'f04f2de91c3002e3a1df4de2202002e3'),
    (0x6a3cc, 'HTTPMessageReadMessage', 'f0412de9986002e30140a0e10050a0e1'),
    (0x7d208, 'SocketWriteData', 'f0412de90260a0e1002092e50050a0e1'),
    (0x6b9a4, None, 'f04f2de9c0b090e514d04de2f0319fe5'),
    (0x2ebc4, None, 'f0402de9084090e59c519fe514d04de2'),
    (0x272b8, 'AirPlayReceiverSessionSetup', 'f04f2de9028b2ded008050e243df4de2'),
    (0x26b60, 'AirPlayReceiverSessionTearDown', 'f04f2de9028b2ded006050e244d04de2'),
    (0x26f9c, None, 'f04f2de94cd04de234708de224a08de2'),
    (0x25278, 'AirPlayReceiverSessionStart', 'f04f2de9028b2ded306a9fe5308a9fe5'),
    (0x6a1d0, 'HTTPClientCreateWithSocket', '30402de90cd04de20040a0e104008de2'),
    (0x2a9d8, 'AirPlayReceiverSessionScreen_SetSecurityInfo', '70402de9e431d0e5bc409fe510d04de2'),
    (0x2b154, 'AirPlayReceiverSessionScreen_ProcessFrames', 'f04f2de9dcd04de20060a0e10100a0e1'),
    (0x261c4, None, 'f04f2de9ec149fe584d04de2e8649fe5'),
    (0x23948, 'AirPlayReceiverSessionWriteAudio', 'f04f2de90040a0e15fde4de260339fe5'),
    (0x7dbac, 'SocketRecvFrom', 'f04f2de94bdf4de20360a0e10040a0e1'),
    (0x7da2c, 'NetSocket_ReadInternal', 'f84f2de9006050e20190a0e128a09de5'),
    (0x69b50, None, '1c3090e5f0402de9000053e394639fe5'),
    (0x31764, 'AirTunesServer_StopAllConnections', '0c309fe50c209fe503308fe0020093e7'),
    (0x220d0, 'AirPlayReceiverServerControl', 'f04f2de964419fe564719fe504d04de2'),
    (0x201e4, 'AirPlayReceiverServerSetDelegate', '04402de50140a0e110c080e20f00b4e8'),
    (0x6c094, 'HTTPServerSetDispatchQueue', '70402de9005051e20040a0e10700000a'),
    (0x20d24, 'AirPlayGetFeatures', '68009fe500c0a0e364209fe50c10a0e1'),
)
# The TXTRecordSetValue("srcvers") call: 16 bytes before the BL, then the 8
# bytes at its return address. The BL word itself depends on the layout.
AIRPLAY_210_SRCVERS_PRE = 'd4339fe50620a0e3011084e0033084e0'
AIRPLAY_210_SRCVERS_POST = '006050e28b00001a'
AIRPLAY_210_REF_CALLSITE = 0x211cc
AIRPLAY_PROFILE_MAGIC = 'airplay210-profile 1'
AIRPLAY_MAX_BYTES = 4 * 1024 * 1024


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


# The installer and the CN runtime table share this registry. A reserved
# train has no stock match and contributes no entry to the generated C table.
SI_DEFAULT = 'si/libsi_adapter.so'
SI_CN = 'si/libsi_adapter.cn.so'
SI_PROFILES = {
    'MHI2Q_CN_AUG22_P1404': {
        'stock_sha256': 'c19250821f8d251e145e0eb242ee8f2b5184a266b947e8408b3746d0e4515d52',
        'controller_ptr': 0x1C3938,
        'registration_array': 0x1C1CC8,
        'listener_dispatch': 0x164600,
        'job_vtable': 0x1BD6C0,
        'listener_vtable': 0x1BF420,
        'dispatch_off': 0x10,  # byte offset, checked against the native ARM call
        'job_slots': 6,        # excludes the two vtable prefix words
        'wait_seconds': 90,
    },
    'MHI2Q_CN_AUG22_K1004': None,  # #126
    'MHI2Q_CN_AUG22_P1002': None,  # separate layout under review in #143
}


def select_si_adapter(train, si_path):
    profile = SI_PROFILES.get(train)
    if profile:
        stock = si_path + '.carplay-stock'
        if stat_reg(stock) is None:
            stock = si_path
        if stat_reg(stock) is not None and sha256_file(stock) == profile['stock_sha256']:
            return SI_CN
    return SI_DEFAULT


def verify_stage(wdir, adapter=None):
    meta = load_manifest(wdir)
    files = meta.get('files') or {}
    if not files:
        raise ValueError('empty wireless manifest')
    if adapter is not None and adapter not in files:
        raise ValueError('missing or invalid SI adapter in manifest: ' + adapter)
    verified = 0
    for rel, expected in files.items():
        # A damaged optional adapter must not break an unrelated train.
        # With no selection (offline verification), check the entire package.
        if adapter == SI_DEFAULT and rel == SI_CN:
            continue
        if sha256_file(wdir + '/' + rel) != expected:
            raise ValueError('staged wireless payload SHA mismatch: ' + rel)
        verified += 1
    return 0, {'status': 'stage-verified', 'files': verified}


class Unsupported(Exception):
    pass


def aligned_hits(data, needle, start, end):
    hits = []
    at = data.find(needle, start, end)
    while at >= 0:
        if not at & 3:
            hits.append(at)
        at = data.find(needle, at + 1, end)
    return hits


def airplay_text(data):
    """Return (start, end) of the executable segment; file offset equals address."""
    if len(data) < 52 or data[:6] != b'\x7fELF\x01\x01':
        raise Unsupported('not a 32-bit little-endian ELF')
    e_type, e_machine = struct.unpack_from('<HH', data, 16)
    if e_type != 3 or e_machine != 40:
        raise Unsupported('not an ARM shared object')
    e_phoff = struct.unpack_from('<I', data, 28)[0]
    e_phentsize, e_phnum = struct.unpack_from('<HH', data, 42)
    if e_phentsize != 32 or not e_phnum or e_phoff + e_phnum * 32 > len(data):
        raise Unsupported('unexpected program headers')
    for i in range(e_phnum):
        p_type, p_offset, p_vaddr, _, p_filesz, _, p_flags, _ = struct.unpack_from('<8I', data, e_phoff + i * 32)
        if p_type == 1 and p_flags & 1:
            if p_offset or p_vaddr or p_filesz > len(data):
                raise Unsupported('executable segment is not mapped at file offset 0')
            return 0, p_filesz
    raise Unsupported('no executable segment')


def airplay_exports(data, wanted):
    """Resolve the wanted function names through .dynsym."""
    e_shoff = struct.unpack_from('<I', data, 32)[0]
    e_shentsize, e_shnum = struct.unpack_from('<HH', data, 46)
    if not e_shoff or e_shentsize != 40 or not e_shnum or e_shoff + e_shnum * 40 > len(data):
        raise Unsupported('no section headers')
    found = {}
    for i in range(e_shnum):
        sh = struct.unpack_from('<10I', data, e_shoff + i * 40)
        if sh[1] != 11:  # SHT_DYNSYM
            continue
        if sh[6] >= e_shnum or sh[9] != 16 or sh[4] + sh[5] > len(data):
            raise Unsupported('unexpected .dynsym')
        strtab = struct.unpack_from('<10I', data, e_shoff + sh[6] * 40)
        str_off, str_end = strtab[4], strtab[4] + strtab[5]
        if str_end > len(data):
            raise Unsupported('unexpected .dynstr')
        for off in range(sh[4], sh[4] + sh[5], 16):
            name_off, value, _, info, _, shndx = struct.unpack_from('<IIIBBH', data, off)
            if not value or not shndx or info & 15 != 2:
                continue
            start = str_off + name_off
            end = data.find(b'\x00', start, str_end)
            if end < 0:
                continue
            name = data[start:end] if end - start < 64 else b''
            if name in wanted:
                name = wanted[name]
                if name in found:
                    raise Unsupported('duplicate symbol ' + name)
                found[name] = value
        return found
    raise Unsupported('no .dynsym')


def locate_airplay(data):
    """Find every pinned function and the srcvers call site. Fail closed."""
    start, end = airplay_text(data)
    wanted = {}
    for _, name, _ in AIRPLAY_210_FUNCS:
        if name:
            wanted[name.encode()] = name
    exports = airplay_exports(data, wanted)
    addresses = []
    for ref, name, prologue in AIRPLAY_210_FUNCS:
        needle = binascii.unhexlify(prologue)
        if name:
            address = exports.get(name)
            if address is None:
                raise Unsupported('missing symbol ' + name)
            if address & 3 or address < start or address + 16 > end or data[address:address + 16] != needle:
                raise Unsupported('changed function ' + name)
        else:
            hits = aligned_hits(data, needle, start, end)
            if len(hits) != 1:
                raise Unsupported('%d matches for the internal function at reference 0x%x' % (len(hits), ref))
            address = hits[0]
        addresses.append(address)
    if len(set(addresses)) != len(addresses):
        raise Unsupported('ambiguous function addresses')
    pre = binascii.unhexlify(AIRPLAY_210_SRCVERS_PRE)
    post = binascii.unhexlify(AIRPLAY_210_SRCVERS_POST)
    sites = []
    for hit in aligned_hits(data, pre, start, end):
        site = hit + len(pre) + 4
        if site + len(post) <= end and data[site - 1] == 0xeb and data[site:site + len(post)] == post:
            sites.append(site)
    if len(sites) != 1:
        raise Unsupported('%d matches for the srcvers call site' % len(sites))
    return addresses, sites[0]


def format_profile(addresses, callsite, digest):
    lines = [AIRPLAY_PROFILE_MAGIC, 'sha256=' + digest]
    for address in addresses:
        lines.append('fp=0x%x' % address)
    lines.append('callsite_srcvers=0x%x' % callsite)
    return '\n'.join(lines) + '\n'


def check_airplay(airplay_path, profile_path=None):
    st = stat_reg(airplay_path)
    if st is None:
        return 4, {'status': 'skipped', 'reason': 'missing libairplay.so'}
    digest = sha256_file(airplay_path)
    if st[6] > AIRPLAY_MAX_BYTES:
        return 4, {'status': 'skipped', 'reason': 'libairplay.so is too large', 'sha256': digest}
    with open(airplay_path, 'rb') as fp:
        data = fp.read()
    try:
        addresses, callsite = locate_airplay(data)
    except Unsupported as err:
        return 4, {'status': 'skipped', 'reason': 'no matching wireless AirPlay receiver layout: ' + str(err),
                   'sha256': digest}
    reference = callsite == AIRPLAY_210_REF_CALLSITE
    for (ref, _, _), address in zip(AIRPLAY_210_FUNCS, addresses):
        reference = reference and ref == address
    if profile_path:
        # Written in place: the installer points this at /tmp, which is
        # /dev/shmem on the unit and refuses rename (OSError 18). The installer
        # moves the file into place itself, and the hook rejects a short file.
        with open(profile_path, 'w') as fp:
            fp.write(format_profile(addresses, callsite, digest))
    return 0, {'status': 'ready', 'airplay': '210.81',
               'layout': 'reference' if reference else 'detected',
               'create': '0x%x' % addresses[0], 'request': '0x%x' % addresses[1],
               'callsite_srcvers': '0x%x' % callsite, 'sha256': digest}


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
        if b'si-startup:' in data and b'/si-wireless/smartphone_integrator' in data:
            return 0, {'launcher': True}
    return 3, {'launcher': False}


def main(argv):
    try:
        if len(argv) == 5 and argv[1] == 'select-stage':
            adapter = select_si_adapter(argv[3], argv[4])
            verify_stage(argv[2], adapter)
            print(adapter, end="")  # ksh captures exactly one relative path
            return 0
        if len(argv) == 3 and argv[1] == 'verify-stage':
            code, info = verify_stage(argv[2])
        elif len(argv) in (3, 4) and argv[1] == 'check-airplay':
            code, info = check_airplay(argv[2], argv[3] if len(argv) == 4 else None)
        elif len(argv) == 4 and argv[1] == 'is-si-launcher':
            code, info = is_si_launcher(argv[2], argv[3])
        else:
            print('usage: wireless_install.py verify-stage WDIR | select-stage WDIR TRAIN SI_BIN | check-airplay LIBAIRPLAY [PROFILE] | is-si-launcher WDIR SI_BIN')
            return 1
        print(json.dumps(info))
        return code
    except Exception as err:
        print('wireless_install error: ' + str(err))
        return 1


if __name__ == '__main__':
    sys.exit(main(sys.argv))
